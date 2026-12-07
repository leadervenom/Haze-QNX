/* ringbuf.c - see ringbuf.h.                             Owner: Kesava */
#include <stdio.h>
#include <string.h>

#include "msg.h"
#include "ringbuf.h"

int rb_init(ringbuf_t *rb, haze_mode_t mode)
{
    pthread_mutexattr_t a;
    int proto = (mode == HAZE_MODE_FIXED) ? PTHREAD_PRIO_INHERIT : PTHREAD_PRIO_NONE;

    memset(rb, 0, sizeof *rb);
    pthread_mutexattr_init(&a);
    int rc = pthread_mutexattr_setprotocol(&a, proto);
    if (rc != 0) {
        fprintf(stderr, "[sensor] mutexattr_setprotocol: %s\n", strerror(rc));
        pthread_mutexattr_destroy(&a);
        return rc;
    }
    rc = pthread_mutex_init(&rb->lock, &a);
    pthread_mutexattr_destroy(&a);
    printf("[sensor] ring buffer lock protocol: %s\n",
           proto == PTHREAD_PRIO_INHERIT ? "PTHREAD_PRIO_INHERIT" : "PTHREAD_PRIO_NONE");
    return rc;
}

void rb_destroy(ringbuf_t *rb)
{
    pthread_mutex_destroy(&rb->lock);
}

uint32_t rb_sample_check(const rb_sample_t *s)
{
    return haze_fnv1a(s, offsetof(rb_sample_t, check), HAZE_FNV_OFFSET);
}

int rb_sample_ok(const rb_sample_t *s)
{
    return s->check == rb_sample_check(s);
}

void rb_write(ringbuf_t *rb, const rb_sample_t *s)
{
    rb_sample_t *slot = &rb->slots[rb->count % RB_SIZE];
    /* Field-by-field on purpose: without the lock a reader can see a
     * half-written slot (torn read), which the checksum then catches. */
    slot->seq = s->seq;
    slot->detect_ns = s->detect_ns;
    slot->pm25 = s->pm25;
    slot->check = s->check;
    rb->count++;
}

int rb_read_latest(const ringbuf_t *rb, rb_sample_t *out)
{
    uint32_t n = rb->count;
    if (n == 0) {
        return 0;
    }
    *out = rb->slots[(n - 1) % RB_SIZE];
    return 1;
}
