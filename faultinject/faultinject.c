/*
 * faultinject.c - Test tool.                            Owner: Mahathevan
 *
 * Deliberately stresses the system so the two timing problems appear:
 *   --hog <seconds>    CPU hog thread at P25 (above reporter 10, below alarm 50)
 *                      -> starves the reporter while it holds the buffer lock
 *   --forge <kind>     send forged readings to the broker:
 *                      magic | checksum | token | replay | all
 *   --count <n>        how many forgeries (default 10)
 *
 * Run with the VM on 1 CPU, otherwise the hog runs on another core and the
 * inversion does not show.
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

#define FORGER_SENSOR_ID 0u   /* pretend to be the real sensor */

static void *hog_thread(void *arg)
{
    unsigned secs = *(unsigned *)arg;
    printf("[faultinject] CPU hog at P%d for %u s\n", HAZE_PRIO_HOG, secs);
    haze_spin_ms(secs * 1000u);
    printf("[faultinject] CPU hog done\n");
    return NULL;
}

/* TODO(Mahathevan): build each forgery kind. See tools/broker_ping for how
 * each one is made with haze_build_reading() and then broken. */
static int forge_one(int coid, const char *kind, uint32_t i)
{
    haze_reading_msg_t m;
    haze_reading_reply_t r;

    haze_build_reading(&m, FORGER_SENSOR_ID, 1u + i, haze_now_ns(), 999.0f);
    if (strcmp(kind, "magic") == 0) {
        m.magic = 0xBADBAD00u;
    } else {
        /* TODO: checksum, token, replay */
        fprintf(stderr, "[faultinject] forge kind '%s' not implemented yet\n", kind);
        return -1;
    }

    if (MsgSend(coid, &m, sizeof m, &r, sizeof r) == -1) {
        perror("[faultinject] MsgSend");
        return -1;
    }
    printf("[faultinject] forged %-8s seq=%u -> %s\n", kind, m.seq, haze_verdict_name(r.verdict));
    return 0;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    const char *hog = haze_arg(argc, argv, "--hog", NULL);
    const char *forge = haze_arg(argc, argv, "--forge", NULL);
    unsigned count = (unsigned)atoi(haze_arg(argc, argv, "--count", "10"));

    if (hog == NULL && forge == NULL) {
        fprintf(stderr, "usage: faultinject [--hog <seconds>] [--forge magic|checksum|token|replay|all] [--count n]\n");
        return EXIT_FAILURE;
    }

    pthread_t hog_tid;
    unsigned hog_secs = 0;
    if (hog != NULL) {
        hog_secs = (unsigned)atoi(hog);
        haze_thread_create(&hog_tid, HAZE_PRIO_HOG, hog_thread, &hog_secs);
    }

    if (forge != NULL) {
        int coid = name_open(HAZE_BROKER_NAME, 0);
        if (coid == -1) {
            perror("[faultinject] name_open " HAZE_BROKER_NAME);
        } else {
            for (unsigned i = 0; i < count; i++) {
                /* TODO(Mahathevan): "all" should cycle through every kind */
                forge_one(coid, forge, i);
                haze_sleep_ms(200);
            }
            name_close(coid);
        }
    }

    if (hog != NULL) {
        pthread_join(hog_tid, NULL);
    }
    return EXIT_SUCCESS;
}
