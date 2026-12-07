/*
 * msg.h - Shared message format for Haze Early-Warning on QNX.
 *
 * Owner: Sai Vajhra (lead). Used by every program:
 *   sensor  -> broker     : haze_reading_msg_t   (MsgSend, reply haze_reading_reply_t)
 *   broker  -> alarm      : pulse HAZE_PULSE_ALARM, value = seq (MsgSendPulse)
 *   telemetry -> broker   : haze_get_counters_msg_t (MsgSend, reply haze_counters_t)
 *   faultinject -> broker : forged haze_reading_msg_t
 *
 * Security checks (Technical Design section 4, Luo 2018 problem / Bobulski 2024 fix):
 *   magic must match, checksum over all fields must match, token = hash(seq + secret),
 *   seq must strictly increase per sensor (replay protection).
 *
 * Change this file only with the whole team: every program must be rebuilt.
 */
#ifndef HAZE_MSG_H
#define HAZE_MSG_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <sys/iomsg.h>      /* _IO_MAX */
#include <sys/neutrino.h>   /* _PULSE_CODE_MINAVAIL */

/* ---- Names registered with name_attach() ---- */
#define HAZE_BROKER_NAME   "haze_broker"   /* Program 2: broker */
#define HAZE_ALARM_NAME    "haze_alarm"    /* Program 1: alarm thread channel */

/* ---- Message types (kept above _IO_MAX so they never clash with QNX I/O msgs) ---- */
#define HAZE_MSG_READING       (_IO_MAX + 1)
#define HAZE_MSG_GET_COUNTERS  (_IO_MAX + 2)

/* ---- Pulse codes ---- */
#define HAZE_PULSE_ALARM   (_PULSE_CODE_MINAVAIL + 1)   /* broker -> alarm, value = seq */
#define HAZE_PULSE_TICK    (_PULSE_CODE_MINAVAIL + 2)   /* private timer ticks */

/* ---- Security constants ---- */
#define HAZE_MAGIC          0x48415A45u   /* "HAZE" */
#define HAZE_SHARED_SECRET  0x53433134u   /* demo secret; a real device would provision this */
#define HAZE_MAX_SENSORS    8u            /* sensor_id must be < this */

/* ---- Timing (Technical Design section 3) ---- */
#define HAZE_ALARM_DEADLINE_NS   (20ull * 1000000ull)    /* D = 20 ms */
#define HAZE_SENSOR_PERIOD_NS    (100ull * 1000000ull)   /* T = 100 ms */

/* ---- PM2.5 alarm bands (ug/m3) ----
 * TODO(Kesava): align with the base paper's API / PM2.5 bands (Hawari 2019 or Moursi 2021). */
#define HAZE_PM25_WARNING   35.0f
#define HAZE_PM25_DANGER    75.0f

/* ---- Telemetry ---- */
#define HAZE_UDP_PORT  5005

/*
 * Sensor reading sent to the broker.
 * Layout is fixed and padding-free up to `checksum` so the checksum is the same on every build.
 */
typedef struct {
    uint16_t type;          /* HAZE_MSG_READING */
    uint16_t reserved;      /* 0 */
    uint32_t magic;         /* HAZE_MAGIC */
    uint32_t sensor_id;     /* 0 = real sensor program; faultinject/tests use others */
    uint32_t seq;           /* strictly increasing per sensor_id */
    uint64_t timestamp_ns;  /* CLOCK_MONOTONIC when the reading was taken (detect time) */
    float    pm25;          /* filtered PM2.5, ug/m3 */
    uint32_t token;         /* haze_make_token(seq) */
    uint32_t checksum;      /* haze_make_checksum(): over every byte before this field */
    uint32_t pad;           /* 0, keeps size a multiple of 8 */
} haze_reading_msg_t;

_Static_assert(offsetof(haze_reading_msg_t, timestamp_ns) == 16, "msg layout changed");
_Static_assert(offsetof(haze_reading_msg_t, checksum) == 32, "msg layout changed");
_Static_assert(sizeof(haze_reading_msg_t) == 40, "msg layout changed");

/* Broker verdicts. Index into haze_counters_t.rejected[]. */
typedef enum {
    HAZE_OK = 0,
    HAZE_REJ_MALFORMED,     /* wrong size / type */
    HAZE_REJ_MAGIC,
    HAZE_REJ_CHECKSUM,
    HAZE_REJ_TOKEN,
    HAZE_REJ_SENSOR,        /* sensor_id out of range */
    HAZE_REJ_REPLAY,        /* seq did not increase */
    HAZE_VERDICT_COUNT
} haze_verdict_t;

static inline const char *haze_verdict_name(int v)
{
    static const char *const names[HAZE_VERDICT_COUNT] = {
        "ok", "malformed", "bad_magic", "bad_checksum", "bad_token", "bad_sensor", "replay"
    };
    return (v >= 0 && v < HAZE_VERDICT_COUNT) ? names[v] : "unknown";
}

/* Broker reply to a reading. */
typedef struct {
    int32_t  verdict;       /* haze_verdict_t */
    uint32_t seq;           /* echo of the seq the broker judged */
} haze_reading_reply_t;

/* Telemetry request for counters. */
typedef struct {
    uint16_t type;          /* HAZE_MSG_GET_COUNTERS */
    uint16_t reserved;
} haze_get_counters_msg_t;

/* Broker reply to HAZE_MSG_GET_COUNTERS. */
typedef struct {
    uint32_t accepted;
    uint32_t rejected[HAZE_VERDICT_COUNT];   /* rejected[HAZE_OK] unused */
    uint32_t rejected_total;
    uint32_t last_seq;
    float    last_pm25;
    uint32_t alarm_pulses_sent;
    uint32_t alarm_pulses_failed;
} haze_counters_t;

/* ---- Hashing helpers (FNV-1a 32-bit) ---- */
#define HAZE_FNV_OFFSET 2166136261u
#define HAZE_FNV_PRIME  16777619u

static inline uint32_t haze_fnv1a(const void *data, size_t len, uint32_t h)
{
    const uint8_t *p = (const uint8_t *)data;
    for (size_t i = 0; i < len; i++) {
        h ^= p[i];
        h *= HAZE_FNV_PRIME;
    }
    return h;
}

/* token = hash(seq + shared secret) */
static inline uint32_t haze_make_token(uint32_t seq)
{
    uint32_t buf[2] = { seq, HAZE_SHARED_SECRET };
    return haze_fnv1a(buf, sizeof buf, HAZE_FNV_OFFSET);
}

/* checksum over every field before `checksum` (includes token) */
static inline uint32_t haze_make_checksum(const haze_reading_msg_t *m)
{
    return haze_fnv1a(m, offsetof(haze_reading_msg_t, checksum), HAZE_FNV_OFFSET);
}

/* Fill in a complete, valid reading. Senders call this; forgers then break one field. */
static inline void haze_build_reading(haze_reading_msg_t *m, uint32_t sensor_id,
                                      uint32_t seq, uint64_t timestamp_ns, float pm25)
{
    memset(m, 0, sizeof *m);
    m->type         = HAZE_MSG_READING;
    m->magic        = HAZE_MAGIC;
    m->sensor_id    = sensor_id;
    m->seq          = seq;
    m->timestamp_ns = timestamp_ns;
    m->pm25         = pm25;
    m->token        = haze_make_token(seq);
    m->checksum     = haze_make_checksum(m);
}

#endif /* HAZE_MSG_H */
