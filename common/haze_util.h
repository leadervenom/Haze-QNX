/*
 * haze_util.h - Small helpers shared by every program: priorities, the
 * --mode baseline|fixed switch, monotonic time and SCHED_FIFO threads.
 */
#ifndef HAZE_UTIL_H
#define HAZE_UTIL_H

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

/* ---- Thread priorities (QNX: higher number wins; Technical Design section 3) ----
 * Inversion needs: reporter (10) < hog (25) < alarm (50). Give the VM 1 CPU. */
#define HAZE_PRIO_ALARM      50
#define HAZE_PRIO_WATCHDOG   45
#define HAZE_PRIO_SENSOR     40
#define HAZE_PRIO_BROKER     35
#define HAZE_PRIO_HOG        25
#define HAZE_PRIO_REPORTER   10
#define HAZE_PRIO_TELEMETRY  10

/* ---- The one switch: --mode baseline | fixed ---- */
typedef enum { HAZE_MODE_BASELINE = 0, HAZE_MODE_FIXED = 1 } haze_mode_t;

static inline const char *haze_mode_name(haze_mode_t m)
{
    return m == HAZE_MODE_FIXED ? "fixed" : "baseline";
}

/* Value after `flag` on the command line, or `def`. */
static inline const char *haze_arg(int argc, char **argv, const char *flag, const char *def)
{
    for (int i = 1; i < argc - 1; i++) {
        if (strcmp(argv[i], flag) == 0) {
            return argv[i + 1];
        }
    }
    return def;
}

static inline haze_mode_t haze_parse_mode(int argc, char **argv)
{
    const char *m = haze_arg(argc, argv, "--mode", NULL);
    if (m == NULL) {
        fprintf(stderr, "no --mode given, using baseline\n");
        return HAZE_MODE_BASELINE;
    }
    if (strcmp(m, "fixed") == 0) {
        return HAZE_MODE_FIXED;
    }
    if (strcmp(m, "baseline") != 0) {
        fprintf(stderr, "unknown --mode '%s', using baseline\n", m);
    }
    return HAZE_MODE_BASELINE;
}

/* ---- Time ---- */
static inline uint64_t haze_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static inline void haze_sleep_ms(unsigned ms)
{
    struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000L };
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {
    }
}

/* Burn CPU for `ms` without sleeping (simulates slow work / a CPU hog). */
static inline void haze_spin_ms(unsigned ms)
{
    uint64_t end = haze_now_ns() + (uint64_t)ms * 1000000ull;
    while (haze_now_ns() < end) {
    }
}

/* ---- Scheduling ---- */

/* Put the calling thread on SCHED_FIFO at `prio`. Returns 0 or an errno value. */
static inline int haze_set_self_fifo(int prio)
{
    struct sched_param sp;
    memset(&sp, 0, sizeof sp);
    sp.sched_priority = prio;
    int rc = pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
    if (rc != 0) {
        fprintf(stderr, "pthread_setschedparam(%d): %s\n", prio, strerror(rc));
    }
    return rc;
}

/* Create a SCHED_FIFO thread at `prio`. Returns 0 or an errno value. */
static inline int haze_thread_create(pthread_t *tid, int prio, void *(*fn)(void *), void *arg)
{
    pthread_attr_t a;
    struct sched_param sp;

    pthread_attr_init(&a);
    pthread_attr_setinheritsched(&a, PTHREAD_EXPLICIT_SCHED);
    pthread_attr_setschedpolicy(&a, SCHED_FIFO);
    memset(&sp, 0, sizeof sp);
    sp.sched_priority = prio;
    pthread_attr_setschedparam(&a, &sp);

    int rc = pthread_create(tid, &a, fn, arg);
    pthread_attr_destroy(&a);
    if (rc != 0) {
        fprintf(stderr, "pthread_create(prio %d): %s\n", prio, strerror(rc));
    }
    return rc;
}

#endif /* HAZE_UTIL_H */
