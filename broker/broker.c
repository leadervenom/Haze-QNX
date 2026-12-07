/*
 * broker.c - Program 2: security broker.            Owner: Sai Vajhra
 *
 * Receives readings (MsgReceive), checks magic / checksum / token / sequence,
 * rejects and counts fakes, forwards every valid reading to the alarm thread
 * as a pulse (MsgSendPulse), and serves counters to telemetry.
 *
 * Priority 35. A QNX server thread runs at the priority of the client it is
 * serving (priority inheritance through message passing), so a P40 sensor
 * message is handled at 40 and a P10 telemetry request at 10.
 *
 * Done when: prints 'ready', accepts a test message, rejects a forged one
 * (use tools/broker_ping).
 */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>

#include "haze_util.h"
#include "msg.h"

typedef union {
    uint16_t                type;
    struct _pulse           pulse;
    haze_reading_msg_t      reading;
    haze_get_counters_msg_t get_counters;
} broker_rx_t;

static haze_counters_t g_counters;
static uint32_t        g_last_seq[HAZE_MAX_SENSORS];
static int             g_seen[HAZE_MAX_SENSORS];
static int             g_alarm_coid = -1;
static volatile sig_atomic_t g_stop;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

static haze_verdict_t validate(const haze_reading_msg_t *m)
{
    if (m->magic != HAZE_MAGIC) {
        return HAZE_REJ_MAGIC;
    }
    if (m->checksum != haze_make_checksum(m)) {
        return HAZE_REJ_CHECKSUM;
    }
    if (m->token != haze_make_token(m->seq)) {
        return HAZE_REJ_TOKEN;
    }
    if (m->sensor_id >= HAZE_MAX_SENSORS) {
        return HAZE_REJ_SENSOR;
    }
    if (g_seen[m->sensor_id] && m->seq <= g_last_seq[m->sensor_id]) {
        return HAZE_REJ_REPLAY;
    }
    return HAZE_OK;
}

static void reject(haze_verdict_t v, uint32_t seq)
{
    g_counters.rejected[v]++;
    g_counters.rejected_total++;
    printf("[broker] REJECT seq=%u reason=%s (total rejected %u)\n",
           seq, haze_verdict_name(v), g_counters.rejected_total);
}

/* Forward a valid reading to the alarm thread. The alarm program may start
 * after us or restart, so (re)connect lazily. */
static void forward_to_alarm(const haze_reading_msg_t *m)
{
    if (g_alarm_coid == -1) {
        g_alarm_coid = name_open(HAZE_ALARM_NAME, 0);
        if (g_alarm_coid == -1) {
            g_counters.alarm_pulses_failed++;
            return;   /* sensor program not up yet */
        }
    }
    /* Pulse priority = alarm priority, so the alarm thread runs at 50. */
    if (MsgSendPulse(g_alarm_coid, HAZE_PRIO_ALARM, HAZE_PULSE_ALARM, (int)m->seq) == -1) {
        g_counters.alarm_pulses_failed++;
        name_close(g_alarm_coid);
        g_alarm_coid = -1;
        return;
    }
    g_counters.alarm_pulses_sent++;
}

static void handle_reading(int rcvid, const haze_reading_msg_t *m, size_t len)
{
    haze_reading_reply_t reply = { .verdict = HAZE_REJ_MALFORMED, .seq = 0 };

    if (len < sizeof *m) {
        reject(HAZE_REJ_MALFORMED, 0);
        MsgReply(rcvid, EOK, &reply, sizeof reply);
        return;
    }

    haze_verdict_t v = validate(m);
    reply.verdict = v;
    reply.seq = m->seq;

    if (v != HAZE_OK) {
        reject(v, m->seq);
        MsgReply(rcvid, EOK, &reply, sizeof reply);
        return;
    }

    g_seen[m->sensor_id] = 1;
    g_last_seq[m->sensor_id] = m->seq;
    g_counters.accepted++;
    g_counters.last_seq = m->seq;
    g_counters.last_pm25 = m->pm25;

    /* Route first (alert is time-critical), then unblock the sender. */
    forward_to_alarm(m);
    MsgReply(rcvid, EOK, &reply, sizeof reply);
}

int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    setvbuf(stdout, NULL, _IOLBF, 0);

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    haze_set_self_fifo(HAZE_PRIO_BROKER);

    name_attach_t *att = name_attach(NULL, HAZE_BROKER_NAME, 0);
    if (att == NULL) {
        perror("[broker] name_attach");
        return EXIT_FAILURE;
    }
    printf("[broker] ready, name '%s'\n", HAZE_BROKER_NAME);

    while (!g_stop) {
        broker_rx_t msg;
        struct _msg_info info;

        int rcvid = MsgReceive(att->chid, &msg, sizeof msg, &info);
        if (rcvid == -1) {
            if (errno == EINTR) {
                continue;
            }
            perror("[broker] MsgReceive");
            break;
        }

        if (rcvid == 0) {   /* pulse */
            if (msg.pulse.code == _PULSE_CODE_DISCONNECT) {
                ConnectDetach(msg.pulse.scoid);   /* a client went away */
            }
            continue;
        }

        if (msg.type == _IO_CONNECT) {   /* sent by name_open() */
            MsgReply(rcvid, EOK, NULL, 0);
            continue;
        }

        switch (msg.type) {
        case HAZE_MSG_READING:
            handle_reading(rcvid, &msg.reading, (size_t)info.srcmsglen);
            break;
        case HAZE_MSG_GET_COUNTERS:
            MsgReply(rcvid, EOK, &g_counters, sizeof g_counters);
            break;
        default:
            if (msg.type > _IO_BASE && msg.type <= _IO_MAX) {
                MsgError(rcvid, ENOSYS);   /* other QNX I/O messages */
            } else {
                reject(HAZE_REJ_MALFORMED, 0);
                MsgError(rcvid, EINVAL);
            }
            break;
        }
    }

    printf("[broker] stopping: accepted=%u rejected=%u\n",
           g_counters.accepted, g_counters.rejected_total);
    if (g_alarm_coid != -1) {
        name_close(g_alarm_coid);
    }
    name_detach(att, 0);
    return EXIT_SUCCESS;
}
