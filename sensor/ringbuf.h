/*
 * ringbuf.h - Ring buffer of PM2.5 samples shared by the sensor, alarm and
 * reporter threads.                                     Owner: Kesava
 *
 * Locking is decided by the CALLER (see sensor.c), because the baseline mode
 * deliberately skips the lock on some paths to show the race condition.
 */
#ifndef HAZE_RINGBUF_H
#define HAZE_RINGBUF_H

#include <pthread.h>
#include <stdint.h>

#include "haze_util.h"

#define RB_SIZE 64u

typedef struct {
    uint32_t seq;
    uint64_t detect_ns;   /* when the reading was taken */
    float    pm25;
    uint32_t check;       /* rb_sample_check(); recomputed on read to spot torn reads */
} rb_sample_t;

typedef struct {
    rb_sample_t     slots[RB_SIZE];
    volatile uint32_t count;   /* total samples ever written; latest = (count-1) % RB_SIZE */
    pthread_mutex_t lock;
} ringbuf_t;

/* Sets the mutex protocol EXPLICITLY for both modes:
 * baseline -> PTHREAD_PRIO_NONE, fixed -> PTHREAD_PRIO_INHERIT. */
int  rb_init(ringbuf_t *rb, haze_mode_t mode);
void rb_destroy(ringbuf_t *rb);

uint32_t rb_sample_check(const rb_sample_t *s);
int      rb_sample_ok(const rb_sample_t *s);

/* No locking inside these; caller locks rb->lock when the mode requires it. */
void rb_write(ringbuf_t *rb, const rb_sample_t *s);
int  rb_read_latest(const ringbuf_t *rb, rb_sample_t *out);   /* 0 if empty */

#endif /* HAZE_RINGBUF_H */
