/*
 * broker_ping.c - Integration test for the broker.     Owner: Sai Vajhra
 *
 * Sends one valid reading, then one forgery of each kind, and prints the
 * broker's verdict for each. Expected output: ok, bad_magic, bad_checksum,
 * bad_token, bad_sensor, replay.
 *
 * Uses sensor_id 7 so it never collides with the real sensor (id 0).
 */
#include <stdio.h>
#include <stdlib.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>

#include "haze_util.h"
#include "msg.h"

#define PING_SENSOR_ID 7u

static int send_one(int coid, const char *label, const haze_reading_msg_t *m, int expected)
{
    haze_reading_reply_t reply;
    if (MsgSend(coid, m, sizeof *m, &reply, sizeof reply) == -1) {
        perror("MsgSend");
        return 0;
    }
    int pass = (reply.verdict == expected);
    printf("%-14s -> %-12s %s\n", label, haze_verdict_name(reply.verdict), pass ? "PASS" : "FAIL");
    return pass;
}

int main(void)
{
    int coid = name_open(HAZE_BROKER_NAME, 0);
    if (coid == -1) {
        perror("name_open " HAZE_BROKER_NAME " (is the broker running?)");
        return EXIT_FAILURE;
    }

    /* Start from a seq the broker has not seen for this sensor_id. */
    uint32_t seq = (uint32_t)(haze_now_ns() / 1000000ull);
    haze_reading_msg_t m;
    int passed = 0, total = 0;

    haze_build_reading(&m, PING_SENSOR_ID, seq, haze_now_ns(), 12.5f);
    total++; passed += send_one(coid, "valid", &m, HAZE_OK);

    haze_build_reading(&m, PING_SENSOR_ID, seq + 1, haze_now_ns(), 12.5f);
    m.magic = 0xDEADBEEF;
    total++; passed += send_one(coid, "bad magic", &m, HAZE_REJ_MAGIC);

    haze_build_reading(&m, PING_SENSOR_ID, seq + 1, haze_now_ns(), 12.5f);
    m.pm25 = 500.0f;   /* tampered after sealing */
    total++; passed += send_one(coid, "bad checksum", &m, HAZE_REJ_CHECKSUM);

    haze_build_reading(&m, PING_SENSOR_ID, seq + 1, haze_now_ns(), 12.5f);
    m.token ^= 0x1;
    m.checksum = haze_make_checksum(&m);   /* attacker fixes checksum but lacks secret */
    total++; passed += send_one(coid, "bad token", &m, HAZE_REJ_TOKEN);

    haze_build_reading(&m, HAZE_MAX_SENSORS + 3, seq + 1, haze_now_ns(), 12.5f);
    total++; passed += send_one(coid, "bad sensor", &m, HAZE_REJ_SENSOR);

    haze_build_reading(&m, PING_SENSOR_ID, seq, haze_now_ns(), 12.5f);   /* same seq again */
    total++; passed += send_one(coid, "replay", &m, HAZE_REJ_REPLAY);

    haze_get_counters_msg_t req = { .type = HAZE_MSG_GET_COUNTERS };
    haze_counters_t c;
    if (MsgSend(coid, &req, sizeof req, &c, sizeof c) != -1) {
        printf("counters: accepted=%u rejected=%u last_seq=%u last_pm25=%.1f\n",
               c.accepted, c.rejected_total, c.last_seq, c.last_pm25);
    }

    printf("%d/%d checks passed\n", passed, total);
    name_close(coid);
    return passed == total ? EXIT_SUCCESS : EXIT_FAILURE;
}
