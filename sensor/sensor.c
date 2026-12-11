/*
 * sensor.c - Program 1: fake PM2.5 sensor + alarm.      Owner: Kesava
 *
 * Threads (priority, period):
 *   alarm    P50  event (pulse from broker), deadline 20 ms
 *   watchdog P45  500 ms  heartbeat check
 *   sensor   P40  100 ms  timer: fake PM2.5 + noise + haze event, filter,
 *                         write ring buffer, MsgSend to broker
 *   reporter P10  1000 ms slow reporting from the ring buffer
 *
 * --mode baseline | fixed (Technical Design section 5):
 *   Race condition    baseline: sensor writes WITHOUT the lock while the
 *                     reporter reads  -> torn/lost reads (checksum catches them)
 *                     fixed:    every read and write takes the lock
 *   Priority inversion baseline: PTHREAD_PRIO_NONE, reporter holds the lock
 *                     for a long time; alarm (50) waits; hog (25) starves reporter
 *                     fixed:    PTHREAD_PRIO_INHERIT + short critical section
 *
 * Evidence: results/<mode>/alarm.csv, one line per alarm event:
 *   seq,detect_ns,done_ns,latency_us,missed
 *
 * Usage: sensor --mode baseline|fixed [--csv /tmp/alarm.csv]
 */
#include <errno.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>

#include "haze_util.h"
#include "msg.h"
#include "ringbuf.h"

#define SENSOR_ID 0u
#define REPORTER_HOLD_MS_BASELINE 30   /* long critical section in baseline */

typedef enum { ALARM_NORMAL = 0, ALARM_WARNING, ALARM_DANGER } alarm_state_t;
static const char *const k_state_name[] = { "NORMAL", "WARNING", "DANGER" };

static haze_mode_t      g_mode;
static ringbuf_t        g_rb;
static name_attach_t   *g_alarm_att;
static FILE            *g_csv;
static volatile uint32_t g_heartbeat;
static volatile uint32_t g_torn_reads;
static volatile uint32_t g_lost_reads;
static volatile uint32_t g_deadline_misses;
static volatile int      g_failsafe;        /* 1 while the watchdog holds the fail-safe state */

/* Measured execution times for the timing table (T, C, D, P), in ns.
 * Each is written by one thread only and read by main at exit. They are wall-clock
 * times on a 1-CPU VM: in the FIXED run (little interference) they estimate the
 * worst-case execution time C; in the BASELINE run they also include time spent
 * blocked or pre-empted, which is exactly the damage we want to show. */
static volatile uint64_t g_max_sensor_ns;    /* sensor: read + filter + ring write */
static volatile uint64_t g_max_ipc_ns;       /* sensor: MsgSend round trip to broker */
static volatile uint64_t g_max_alarm_ns;     /* alarm: handler start -> actuator done */
static volatile uint64_t g_max_latency_ns;   /* alarm: reading taken -> actuator done */
static volatile uint64_t g_max_reporter_ns;  /* reporter: one report, excluding its sleep */

static inline void note_max(volatile uint64_t *max, uint64_t v)
{
    if (v > *max) {
        *max = v;
    }
}
static volatile sig_atomic_t g_stop;

/* ------------------------------------------------------------------ */
/* Fake PM2.5 model                                                    */
/* ------------------------------------------------------------------ */

/* Haze cycle, in sensor ticks (1 tick = 100 ms). It repeats every 40 s so a
 * haze episode is always visible during a demo, whenever it starts:
 *   0  - 99   clean air       (10 s)
 *   100 - 149 haze rolls in   (5 s, ramp up -> passes WARNING then DANGER)
 *   150 - 249 haze plateau    (10 s, DANGER)
 *   250 - 299 haze clears     (5 s, ramp down)
 *   300 - 399 clean air       (10 s)
 * Levels: clean urban air in Malaysia is typically ~10-25 ug/m3 PM2.5; during
 * transboundary haze episodes hourly PM2.5 rises well above 100 ug/m3.
 * Cite the real ranges from the base paper (Hawari 2019 / Moursi 2021). */
#define HAZE_CYCLE_TICKS   400u
#define HAZE_RAMP_UP_START 100u
#define HAZE_PLATEAU_START 150u
#define HAZE_RAMP_DN_START 250u
#define HAZE_CLEAR_START   300u
#define PM25_CLEAN         20.0f   /* ug/m3, clean-air base level */
#define PM25_HAZE_EXTRA    100.0f  /* ug/m3 added at the haze plateau (-> ~120) */
#define PM25_NOISE_PP      6.0f    /* +/-3 ug/m3 low-cost sensor noise */

static float generate_pm25(uint32_t tick)
{
    uint32_t t = tick % HAZE_CYCLE_TICKS;
    float haze;

    if (t < HAZE_RAMP_UP_START || t >= HAZE_CLEAR_START) {
        haze = 0.0f;
    } else if (t < HAZE_PLATEAU_START) {
        haze = PM25_HAZE_EXTRA * (float)(t - HAZE_RAMP_UP_START)
               / (float)(HAZE_PLATEAU_START - HAZE_RAMP_UP_START);
    } else if (t < HAZE_RAMP_DN_START) {
        haze = PM25_HAZE_EXTRA;
    } else {
        haze = PM25_HAZE_EXTRA * (float)(HAZE_CLEAR_START - t)
               / (float)(HAZE_CLEAR_START - HAZE_RAMP_DN_START);
    }

    float noise = ((float)rand() / (float)RAND_MAX - 0.5f) * PM25_NOISE_PP;
    float v = PM25_CLEAN + haze + noise;
    return v < 0.0f ? 0.0f : v;
}

/* Filter: exponential moving average (EMA), alpha = 0.3.
 * Why EMA: O(1) time and memory per sample (no window to sort or sum), so the
 * sensor thread's execution time C stays small and constant, which keeps the
 * timing analysis simple. It smooths the +/-3 ug/m3 noise so the alarm does not
 * flicker between bands, while alpha = 0.3 still follows a real haze ramp within
 * a few samples (~0.3-0.5 s at 100 ms). A median filter would remove spikes
 * better but needs a sorted window; a plain moving average lags more. */
static float filter_pm25(float raw)
{
    static float ema = -1.0f;
    const float alpha = 0.3f;
    ema = (ema < 0.0f) ? raw : alpha * raw + (1.0f - alpha) * ema;
    return ema;
}

/* ------------------------------------------------------------------ */
/* Sensor thread (P40, 100 ms timer)                                   */
/* ------------------------------------------------------------------ */
static void *sensor_thread(void *arg)
{
    (void)arg;

    /* Periodic timer delivering a pulse to a private channel. */
    int chid = ChannelCreate(0);
    int tcoid = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);
    struct sigevent ev;
    SIGEV_PULSE_INIT(&ev, tcoid, HAZE_PRIO_SENSOR, HAZE_PULSE_TICK, 0);

    timer_t timer;
    if (timer_create(CLOCK_MONOTONIC, &ev, &timer) == -1) {
        perror("[sensor] timer_create");
        return NULL;
    }
    struct itimerspec its;
    memset(&its, 0, sizeof its);
    its.it_value.tv_nsec = (long)HAZE_SENSOR_PERIOD_NS;
    its.it_interval.tv_nsec = (long)HAZE_SENSOR_PERIOD_NS;
    timer_settime(timer, 0, &its, NULL);

    int broker = -1;
    uint32_t seq = 0;

    for (uint32_t tick = 0; !g_stop; tick++) {
        struct _pulse p;
        if (MsgReceivePulse(chid, &p, sizeof p, NULL) == -1) {
            continue;
        }

        rb_sample_t s;
        s.seq = ++seq;
        s.detect_ns = haze_now_ns();     /* also the start of this job */
        s.pm25 = filter_pm25(generate_pm25(tick));
        s.check = rb_sample_check(&s);

        /* (1) write ring buffer: baseline = no lock (race condition) */
        if (g_mode == HAZE_MODE_FIXED) {
            pthread_mutex_lock(&g_rb.lock);
            rb_write(&g_rb, &s);
            pthread_mutex_unlock(&g_rb.lock);
        } else {
            rb_write(&g_rb, &s);
        }
        g_heartbeat++;
        note_max(&g_max_sensor_ns, haze_now_ns() - s.detect_ns);

        /* (2) send to broker */
        if (broker == -1) {
            broker = name_open(HAZE_BROKER_NAME, 0);
            if (broker == -1) {
                if (tick % 10 == 0) {
                    printf("[sensor] waiting for broker...\n");
                }
                continue;
            }
        }
        haze_reading_msg_t m;
        haze_reading_reply_t r;
        haze_build_reading(&m, SENSOR_ID, s.seq, s.detect_ns, s.pm25);
        uint64_t ipc_start = haze_now_ns();
        int sent = MsgSend(broker, &m, sizeof m, &r, sizeof r);
        note_max(&g_max_ipc_ns, haze_now_ns() - ipc_start);
        if (sent == -1) {
            perror("[sensor] MsgSend");
            name_close(broker);
            broker = -1;
        } else if (r.verdict != HAZE_OK) {
            printf("[sensor] broker rejected seq=%u: %s\n", s.seq, haze_verdict_name(r.verdict));
        }
    }

    timer_delete(timer);
    if (broker != -1) {
        name_close(broker);
    }
    ConnectDetach(tcoid);
    ChannelDestroy(chid);
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Alarm thread (P50, woken by broker pulse, deadline 20 ms)           */
/* ------------------------------------------------------------------ */

/* Simulated actuators, following Afrial et al.: the purifier switches on and off
 * automatically by pollution level. We add a ventilation damper: in haze, outside
 * air is worse than inside air, so the damper CLOSES and the room recirculates
 * through the purifier instead of bringing haze in.
 *   NORMAL  : purifier OFF,         damper OPEN   (fresh air)
 *   WARNING : purifier ON 50 %,     damper OPEN
 *   DANGER  : purifier ON 100 %,    damper CLOSED (recirculate)
 * Only state CHANGES are acted on and printed, so the alarm thread's normal path
 * stays short and its execution time stays bounded. Only the alarm thread calls
 * this, so `prev` needs no lock. */
typedef struct {
    int         purifier_pct;
    const char *damper;
} actuator_cmd_t;

static const actuator_cmd_t k_actuator[] = {
    [ALARM_NORMAL]  = { 0,   "OPEN"   },
    [ALARM_WARNING] = { 50,  "OPEN"   },
    [ALARM_DANGER]  = { 100, "CLOSED" },
};

static void drive_actuator(alarm_state_t st, float pm25)
{
    static alarm_state_t prev = ALARM_NORMAL;
    if (st != prev) {
        printf("[alarm] state %s -> %s at PM2.5=%.1f: purifier %d%%, damper %s\n",
               k_state_name[prev], k_state_name[st], pm25,
               k_actuator[st].purifier_pct, k_actuator[st].damper);
        prev = st;
    }
}

static void handle_alarm_event(uint32_t pulse_seq)
{
    uint64_t start = haze_now_ns();
    rb_sample_t s;

    pthread_mutex_lock(&g_rb.lock);   /* (4) needs the lock: inversion happens here */
    int have = rb_read_latest(&g_rb, &s);
    pthread_mutex_unlock(&g_rb.lock);
    if (!have) {
        return;
    }

    alarm_state_t st = ALARM_NORMAL;
    if (s.pm25 >= HAZE_PM25_DANGER) {
        st = ALARM_DANGER;
    } else if (s.pm25 >= HAZE_PM25_WARNING) {
        st = ALARM_WARNING;
    }
    drive_actuator(st, s.pm25);

    uint64_t done = haze_now_ns();
    uint64_t latency = done - s.detect_ns;
    note_max(&g_max_alarm_ns, done - start);
    note_max(&g_max_latency_ns, latency);
    int missed = latency > HAZE_ALARM_DEADLINE_NS;
    if (g_csv) {
        fprintf(g_csv, "%u,%llu,%llu,%llu,%d\n", pulse_seq, (unsigned long long)s.detect_ns,
                (unsigned long long)done, (unsigned long long)(latency / 1000), missed);
    }
    if (missed) {
        g_deadline_misses++;
        printf("[alarm] DEADLINE MISS seq=%u latency=%.2f ms\n", pulse_seq, latency / 1e6);
    }
}

static void *alarm_thread(void *arg)
{
    (void)arg;
    while (!g_stop) {
        union {
            uint16_t type;
            struct _pulse pulse;
        } msg;
        int rcvid = MsgReceive(g_alarm_att->chid, &msg, sizeof msg, NULL);
        if (rcvid == -1) {
            continue;
        }
        if (rcvid == 0) {
            if (msg.pulse.code == HAZE_PULSE_ALARM) {
                handle_alarm_event((uint32_t)msg.pulse.value.sival_int);
            } else if (msg.pulse.code == _PULSE_CODE_DISCONNECT) {
                ConnectDetach(msg.pulse.scoid);
            }
            continue;
        }
        if (msg.type == _IO_CONNECT) {   /* broker's name_open() */
            MsgReply(rcvid, EOK, NULL, 0);
        } else {
            MsgError(rcvid, ENOSYS);
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Watchdog (P45, 500 ms)                                              */
/* ------------------------------------------------------------------ */
static void *watchdog_thread(void *arg)
{
    (void)arg;
    /* Stale sensor = no fresh readings, so the device can no longer tell how bad
     * the air is. Fail safe: assume the worst and protect people. The watchdog
     * enters a FAIL-SAFE state (purifier 100 %, damper CLOSED, as for DANGER)
     * once, and leaves it when the heartbeat moves again. It does not call
     * drive_actuator(), which belongs to the alarm thread. */
    uint32_t last = g_heartbeat;
    uint32_t stale_events = 0;
    while (!g_stop) {
        haze_sleep_ms(500);
        uint32_t now = g_heartbeat;
        if (now == last) {
            if (!g_failsafe) {
                g_failsafe = 1;
                stale_events++;
                printf("[watchdog] STALE: sensor heartbeat stuck at %u -> FAIL-SAFE: "
                       "purifier %d%%, damper %s (event %u)\n", now,
                       k_actuator[ALARM_DANGER].purifier_pct, k_actuator[ALARM_DANGER].damper,
                       stale_events);
            }
        } else if (g_failsafe) {
            g_failsafe = 0;
            printf("[watchdog] sensor recovered (heartbeat %u), leaving FAIL-SAFE\n", now);
        }
        last = now;
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Reporter (P10, 1000 ms) - where both problems happen                */
/* ------------------------------------------------------------------ */
static void *reporter_thread(void *arg)
{
    (void)arg;
    uint32_t last_seen = 0;   /* highest seq seen in an earlier report */
    while (!g_stop) {
        haze_sleep_ms(1000);
        uint64_t start = haze_now_ns();

        rb_sample_t copy[RB_SIZE];
        uint32_t n;

        pthread_mutex_lock(&g_rb.lock);
        n = g_rb.count < RB_SIZE ? g_rb.count : RB_SIZE;
        if (g_mode == HAZE_MODE_BASELINE) {
            /* Slow work INSIDE the lock, reading slot by slot while the
             * sensor writes unlocked -> race + long hold for inversion. */
            for (uint32_t i = 0; i < n; i++) {
                copy[i] = g_rb.slots[i];
                haze_spin_ms(REPORTER_HOLD_MS_BASELINE / (n ? n : 1) + 1);
            }
        } else {
            memcpy(copy, g_rb.slots, sizeof copy);   /* short critical section */
        }
        pthread_mutex_unlock(&g_rb.lock);

        uint32_t bad = 0;
        float sum = 0.0f;
        uint32_t max_seq = last_seen;
        uint32_t fresh = 0;          /* valid samples newer than the last report */
        for (uint32_t i = 0; i < n; i++) {
            if (!rb_sample_ok(&copy[i])) {
                bad++;
            } else {
                sum += copy[i].pm25;
                if (copy[i].seq > last_seen) {
                    fresh++;
                    if (copy[i].seq > max_seq) {
                        max_seq = copy[i].seq;
                    }
                }
            }
        }
        g_torn_reads += bad;

        /* LOST readings: sequence numbers written since the last report that the
         * reporter never saw, because they were overwritten in the 64-slot ring
         * before it ran (e.g. while it was starved) or were torn. */
        uint32_t lost = (max_seq - last_seen > fresh) ? (max_seq - last_seen - fresh) : 0;
        g_lost_reads += lost;
        last_seen = max_seq;

        printf("[reporter] samples=%u avg_pm25=%.1f torn=%u lost=%u "
               "(total torn %u, lost %u, deadline misses %u)\n",
               n, n > bad ? sum / (float)(n - bad) : 0.0f, bad, lost,
               g_torn_reads, g_lost_reads, g_deadline_misses);
        note_max(&g_max_reporter_ns, haze_now_ns() - start);
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    g_mode = haze_parse_mode(argc, argv);

    /* Block SIGINT/SIGTERM in every thread; main waits for them with sigwait. */
    sigset_t sigs;
    sigemptyset(&sigs);
    sigaddset(&sigs, SIGINT);
    sigaddset(&sigs, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &sigs, NULL);

    const char *csv_path = haze_arg(argc, argv, "--csv", "/tmp/alarm.csv");
    g_csv = fopen(csv_path, "w");
    if (g_csv) {
        setvbuf(g_csv, NULL, _IOLBF, 0);
        fprintf(g_csv, "seq,detect_ns,done_ns,latency_us,missed\n");
    } else {
        perror("[sensor] fopen csv");
    }

    if (rb_init(&g_rb, g_mode) != 0) {
        return EXIT_FAILURE;
    }

    g_alarm_att = name_attach(NULL, HAZE_ALARM_NAME, 0);
    if (g_alarm_att == NULL) {
        perror("[sensor] name_attach " HAZE_ALARM_NAME);
        return EXIT_FAILURE;
    }

    pthread_t t_alarm, t_wd, t_sensor, t_rep;
    haze_thread_create(&t_alarm, HAZE_PRIO_ALARM, alarm_thread, NULL);
    haze_thread_create(&t_wd, HAZE_PRIO_WATCHDOG, watchdog_thread, NULL);
    haze_thread_create(&t_sensor, HAZE_PRIO_SENSOR, sensor_thread, NULL);
    haze_thread_create(&t_rep, HAZE_PRIO_REPORTER, reporter_thread, NULL);
    printf("[sensor] running, mode=%s, csv=%s\n", haze_mode_name(g_mode), csv_path);

    int sig;
    sigwait(&sigs, &sig);
    g_stop = 1;

    /* Threads see g_stop; we exit without joining (they may be blocked in receives). */
    printf("[sensor] stopping, mode=%s: deadline misses=%u, torn reads=%u, lost reads=%u\n",
           haze_mode_name(g_mode), g_deadline_misses, g_torn_reads, g_lost_reads);
    /* One machine-readable line for tools/timing_table.py (values in microseconds). */
    printf("[timing] mode=%s sensor_max_us=%llu ipc_max_us=%llu alarm_exec_max_us=%llu "
           "alarm_latency_max_us=%llu reporter_max_us=%llu misses=%u torn=%u lost=%u\n",
           haze_mode_name(g_mode),
           (unsigned long long)(g_max_sensor_ns / 1000), (unsigned long long)(g_max_ipc_ns / 1000),
           (unsigned long long)(g_max_alarm_ns / 1000), (unsigned long long)(g_max_latency_ns / 1000),
           (unsigned long long)(g_max_reporter_ns / 1000),
           g_deadline_misses, g_torn_reads, g_lost_reads);
    if (g_csv) {
        fclose(g_csv);
    }
    return EXIT_SUCCESS;
}
