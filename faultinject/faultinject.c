/*
 * faultinject.c - Test tool.                            Owner: Mahathevan
 *
 * Deliberately stresses the system so the two timing problems appear:
 *   --hog <seconds>    CPU hog thread at P25 (above reporter 10, below alarm 50)
 *                      -> starves the reporter while it holds the buffer lock
 *   --forge <kind>     send forged readings to the broker:
 *                      magic | checksum | token | replay | sensor | all
 *   --count <n>        how many forgeries (default 10)
 *
 * Every forgery pretends to come from the real sensor (id 0) and carries a fake
 * PM2.5 of 999 ug/m3, so an accepted forgery would raise a false DANGER alarm.
 * The broker must reject all of them (Luo et al. 2018 attack, our checks fix it).
 *
 * Run with the VM on 1 CPU, otherwise the hog runs on another core and the
 * inversion does not show. Start it while the sensor is running, so the broker
 * has already seen real sequence numbers (needed for the replay check).
 *
 * Usage: faultinject [--hog 30] [--forge all] [--count 10]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>

#include "haze_util.h"
#include "msg.h"

#define FORGER_SENSOR_ID 0u      /* pretend to be the real sensor */
#define FAKE_PM25        999.0f  /* would trigger a false DANGER alarm if accepted */

static const char *const k_kinds[] = { "magic", "checksum", "token", "replay", "sensor" };
#define KIND_COUNT (sizeof k_kinds / sizeof k_kinds[0])

static void *hog_thread(void *arg)
{
    unsigned secs = *(unsigned *)arg;
    printf("[faultinject] CPU hog at P%d for %u s\n", HAZE_PRIO_HOG, secs);
    haze_spin_ms(secs * 1000u);
    printf("[faultinject] CPU hog done\n");
    return NULL;
}

/* Build one forged reading of the given kind. Returns the verdict the broker
 * should give, or -1 if the kind is unknown. Patterns follow tools/broker_ping. */
static int build_forgery(haze_reading_msg_t *m, const char *kind, uint32_t i)
{
    /* Start from a correctly sealed reading, then break exactly one thing. */
    haze_build_reading(m, FORGER_SENSOR_ID, 1u + i, haze_now_ns(), FAKE_PM25);

    if (strcmp(kind, "magic") == 0) {
        m->magic = 0xBADBAD00u;                 /* not a HAZE message at all */
        return HAZE_REJ_MAGIC;
    }
    if (strcmp(kind, "checksum") == 0) {
        m->pm25 = 500.0f;                       /* tampered in transit after sealing */
        return HAZE_REJ_CHECKSUM;
    }
    if (strcmp(kind, "token") == 0) {
        m->token ^= 0x1u;                       /* attacker lacks the shared secret... */
        m->checksum = haze_make_checksum(m);    /* ...but recomputes the checksum */
        return HAZE_REJ_TOKEN;
    }
    if (strcmp(kind, "replay") == 0) {
        /* Valid in every way, but re-uses an old sequence number (seq 1).
         * The real sensor is already past it, so the broker sees a replay. */
        haze_build_reading(m, FORGER_SENSOR_ID, 1u, haze_now_ns(), FAKE_PM25);
        return HAZE_REJ_REPLAY;
    }
    if (strcmp(kind, "sensor") == 0) {
        haze_build_reading(m, HAZE_MAX_SENSORS + 3u, 1u + i, haze_now_ns(), FAKE_PM25);
        return HAZE_REJ_SENSOR;                 /* unknown device id */
    }
    return -1;
}

/* Send one forgery. Returns 1 if the broker rejected it as expected, 0 if not,
 * -1 on error. */
static int forge_one(int coid, const char *kind, uint32_t i)
{
    haze_reading_msg_t m;
    haze_reading_reply_t r;

    int expected = build_forgery(&m, kind, i);
    if (expected < 0) {
        fprintf(stderr, "[faultinject] unknown forge kind '%s'\n", kind);
        return -1;
    }

    if (MsgSend(coid, &m, sizeof m, &r, sizeof r) == -1) {
        perror("[faultinject] MsgSend");
        return -1;
    }
    int ok = (r.verdict == expected);
    printf("[faultinject] forged %-8s seq=%-6u -> %-12s %s\n", kind, m.seq,
           haze_verdict_name(r.verdict), ok ? "BLOCKED" : "NOT BLOCKED!");
    return ok;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    const char *hog = haze_arg(argc, argv, "--hog", NULL);
    const char *forge = haze_arg(argc, argv, "--forge", NULL);
    unsigned count = (unsigned)atoi(haze_arg(argc, argv, "--count", "10"));

    if (hog == NULL && forge == NULL) {
        fprintf(stderr, "usage: faultinject [--hog <seconds>] "
                        "[--forge magic|checksum|token|replay|sensor|all] [--count n]\n");
        return EXIT_FAILURE;
    }

    pthread_t hog_tid;
    unsigned hog_secs = 0;
    int hog_started = 0;
    if (hog != NULL) {
        hog_secs = (unsigned)atoi(hog);
        hog_started = (haze_thread_create(&hog_tid, HAZE_PRIO_HOG, hog_thread, &hog_secs) == 0);
    }

    if (forge != NULL) {
        int coid = name_open(HAZE_BROKER_NAME, 0);
        if (coid == -1) {
            perror("[faultinject] name_open " HAZE_BROKER_NAME " (is the broker running?)");
        } else {
            int all = (strcmp(forge, "all") == 0);
            unsigned sent = 0, blocked = 0;
            for (unsigned i = 0; i < count; i++) {
                const char *kind = all ? k_kinds[i % KIND_COUNT] : forge;
                int rc = forge_one(coid, kind, i);
                if (rc < 0 && !all) {
                    break;              /* unknown kind or broker gone: stop */
                }
                if (rc >= 0) {
                    sent++;
                    blocked += (unsigned)rc;
                }
                haze_sleep_ms(200);
            }
            printf("[faultinject] %u/%u forged messages blocked by the broker\n", blocked, sent);
            name_close(coid);
        }
    }

    if (hog_started) {
        pthread_join(hog_tid, NULL);
    }
    return EXIT_SUCCESS;
}