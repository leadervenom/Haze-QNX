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
static volatile sig_atomic_t g_stop;

/* ------------------------------------------------------------------ */
/* Fake PM2.5 model                                                    */
/* ------------------------------------------------------------------ */

/* TODO(Kesava): base level + noise + haze event (ramp up, plateau, down).
 * Base on the chosen paper's data ranges. */
static float generate_pm25(uint32_t tick)
{
    float base = 20.0f;
    float noise = ((float)rand() / (float)RAND_MAX - 0.5f) * 6.0f;
    float haze = (tick >= 100 && tick < 250) ? 90.0f : 0.0f;   /* placeholder event */
    return base + noise + haze;
}

/* TODO(Kesava): pick and justify a filter (moving average / EMA / median). */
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
        s.detect_ns = haze_now_ns();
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
        if (MsgSend(broker, &m, sizeof m, &r, sizeof r) == -1) {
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

/* TODO(Kesava): simulated purifier / ventilation action per state (Afrial et al.). */
static void drive_actuator(alarm_state_t st)
{
    static alarm_state_t prev = ALARM_NORMAL;
    if (st != prev) {
        printf("[alarm] state %s -> %s (purifier %s)\n", k_state_name[prev], k_state_name[st],
               st == ALARM_NORMAL ? "OFF" : (st == ALARM_WARNING ? "LOW" : "HIGH + ventilation"));
        prev = st;
    }
}

static void handle_alarm_event(uint32_t pulse_seq)
{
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
    drive_actuator(st);

    uint64_t done = haze_now_ns();
    uint64_t latency = done - s.detect_ns;
    int missed = latency > HAZE_ALARM_DEADLINE_NS;
    if (g_csv) {
        fprintf(g_csv, "%u,%llu,%llu,%llu,%d\n", pulse_seq, (unsigned long long)s.detect_ns,
                (unsigned long long)done, (unsigned long long)(latency / 1000), missed);
    }
    if (missed) {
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
    uint32_t last = g_heartbeat;
    while (!g_stop) {
        haze_sleep_ms(500);
        uint32_t now = g_heartbeat;
        if (now == last) {
            printf("[watchdog] STALE: sensor heartbeat not advancing (%u)\n", now);
            /* TODO(Kesava): what should the device do on a stale sensor? */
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
    while (!g_stop) {
        haze_sleep_ms(1000);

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
        for (uint32_t i = 0; i < n; i++) {
            if (!rb_sample_ok(&copy[i])) {
                bad++;
            } else {
                sum += copy[i].pm25;
            }
        }
        g_torn_reads += bad;
        /* TODO(Kesava): also count LOST readings (seq gaps) for the results table. */
        printf("[reporter] samples=%u avg_pm25=%.1f torn=%u (total torn %u)\n",
               n, n > bad ? sum / (float)(n - bad) : 0.0f, bad, g_torn_reads);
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
    printf("[sensor] stopping, torn reads=%u\n", g_torn_reads);
    if (g_csv) {
        fclose(g_csv);
    }
    return EXIT_SUCCESS;
}
