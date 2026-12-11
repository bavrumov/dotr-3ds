/* The render queue: the game on one thread (the 3DS's core 0), the whole graphics path (gs.c's
 * VIF / GIF / GS emulation, vu1_hle, gs_hw and the GPU backend) on another (core 1).
 *
 * The game only ever pushes data to the graphics side (host_dma), and reuses its packet buffers
 * as soon as a kick returns, so each kick's chain is walked here and its packets copied into a
 * ring; the render thread replays them through gs_send / gs_vif_word in order. A FRAME record
 * ends a frame: the render thread finishes it (gs_hw_frame when drawn) and takes the next
 * frame's draw flag from it. The game may run at most one frame ahead of the renderer.
 *
 * Deferred uploads (gs.c trx_defer) may keep pointing into the ring after their packet was
 * replayed; ring space is released lazily (when the ring is getting full, or the producer waits
 * for room), and only after gs_flush_pending_range has written out what still points there.
 *
 * Modes: off (gs_dma straight from the game thread), inline (copy and replay on the game thread:
 * checks the queue path on one thread), threaded. */
#include "gs_thread.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gs.h"
#include "segmem.h"
#include "watchdog.h"

#ifdef __3DS__
#include <3ds.h>
typedef LightLock lock_t;
typedef CondVar cond_t;
#define LOCK_INIT(l) LightLock_Init(l)
#define LOCK(l) LightLock_Lock(l)
#define UNLOCK(l) LightLock_Unlock(l)
#define COND_INIT(c) CondVar_Init(c)
#define COND_WAIT(c, l) CondVar_Wait(c, l)
#define COND_BCAST(c) CondVar_Broadcast(c)
static uint64_t now_us(void) { return svcGetSystemTick() / (SYSCLOCK_ARM11 / 1000000); }
#else
#include <pthread.h>
#include <time.h>
typedef pthread_mutex_t lock_t;
typedef pthread_cond_t cond_t;
#define LOCK_INIT(l) pthread_mutex_init(l, NULL)
#define LOCK(l) pthread_mutex_lock(l)
#define UNLOCK(l) pthread_mutex_unlock(l)
#define COND_INIT(c) pthread_cond_init(c, NULL)
#define COND_WAIT(c, l) pthread_cond_wait(c, l)
#define COND_BCAST(c) pthread_cond_broadcast(c)
static uint64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}
#endif

enum { R_GIF = 1, R_VIF, R_VIFW, R_FRAME, R_DRAW, R_WRAP, R_STOP };
struct rec {
    uint32_t type, qwc, a, b; /* then qwc quadwords of packet */
};

int gs_thread_mode;
static uint8_t *ring;
static uint32_t ring_size;
/* byte positions, increasing (mod 2^32): the producer's write position (published: head), the
 * consumer's next record (rd), the oldest byte not yet released (tail) */
static uint32_t wpos;
static volatile uint32_t head, rd, tail;
static volatile uint32_t frames_pushed, frames_done;
static volatile int producer_waiting, consumer_idle;
static lock_t lk;
static cond_t cv_prod, cv_cons;
static gs_thread_frame_fn frame_fn;
static gs_thread_draw_fn draw_fn;
static gs_thread_init_fn init_fn;

/* statistics (read by the game thread for the perf line; approximate) */
volatile uint64_t gs_thread_busy_us; /* render thread time spent replaying and finishing frames */
static uint64_t wait_us_total;      /* game thread time spent waiting for the renderer */
static uint64_t copy_us_total;      /* game thread time spent copying packets */
static uint64_t bytes_total;
static unsigned long long waits_room, waits_frame;

uint64_t gs_thread_wait_us(void) { return wait_us_total; }
uint64_t gs_thread_copy_us(void) { return copy_us_total; }

static int src_in_ring(const void *p, size_t bytes)
{
    const uint8_t *b = p;
    return ring && b >= ring && b + bytes <= ring + ring_size;
}

static inline uint32_t used(void) { return wpos - tail; }

/* ---- consumer (render thread) ---- */

/* Release everything replayed so far (or, if not forced, only while the ring is over half full),
 * writing out deferred uploads that still read it first. */
static void release(int force)
{
    uint32_t t = tail, r = rd;
    if (t == r)
        return;
    if (!force && head - t < ring_size / 2)
        return;
    uint32_t pt = t % ring_size, pr = r % ring_size;
    if (pt < pr || (pt == pr && t == r)) {
        gs_flush_pending_range(ring + pt, ring + pr);
    } else {
        gs_flush_pending_range(ring + pt, ring + ring_size);
        gs_flush_pending_range(ring, ring + pr);
    }
    __atomic_store_n(&tail, r, __ATOMIC_RELEASE);
}

/* Replay the records published so far. Returns 0 on a STOP record. */
static int consume(void)
{
    uint32_t h = __atomic_load_n(&head, __ATOMIC_ACQUIRE);
    int going = 1;
    while (rd != h) {
        struct rec *r = (struct rec *)(ring + rd % ring_size);
        uint32_t len = 16;
        switch (r->type) {
        case R_GIF: gs_send(0, (const uint32_t *)(r + 1), r->qwc); len += r->qwc * 16; break;
        case R_VIF: gs_send(1, (const uint32_t *)(r + 1), r->qwc); len += r->qwc * 16; break;
        case R_VIFW: gs_vif_word(r->a); gs_vif_word(r->b); break;
        case R_FRAME:
            frame_fn();
            __atomic_store_n(&frames_done, frames_done + 1, __ATOMIC_RELEASE);
            break;
        case R_DRAW: draw_fn((int)r->a, (int)r->b); break;
        case R_WRAP: len = ring_size - rd % ring_size; break;
        case R_STOP: going = 0; break;
        default: fprintf(stderr, "[gsq] bad record %u\n", (unsigned)r->type); abort();
        }
        __atomic_store_n(&rd, rd + len, __ATOMIC_RELEASE);
        if (r->type == R_FRAME || producer_waiting) {
            release(producer_waiting);
            if (gs_thread_mode == GS_THREAD_ON) {
                LOCK(&lk);
                COND_BCAST(&cv_prod);
                UNLOCK(&lk);
            }
        }
        if (!going)
            break;
    }
    return going;
}

#ifdef __3DS__
static Thread thread;
static void thread_main(void *arg)
#else
static pthread_t thread;
static void *thread_main(void *arg)
#endif
{
    (void)arg;
    if (init_fn)
        init_fn();
    for (;;) {
        LOCK(&lk);
        while (rd == head) {
            if (!consumer_idle) { /* caught up: a drain may be waiting for that */
                consumer_idle = 1;
                COND_BCAST(&cv_prod);
            }
            wd_where_r = "idle";
            if (producer_waiting) { /* nothing left to replay: let it have the space */
                UNLOCK(&lk);
                release(1);
                LOCK(&lk);
                COND_BCAST(&cv_prod);
                if (rd != head)
                    break;
            }
            COND_WAIT(&cv_cons, &lk);
        }
        consumer_idle = 0;
        UNLOCK(&lk);
        uint64_t t0 = now_us();
        int going = consume();
        gs_thread_busy_us += now_us() - t0;
        if (!going)
            break;
    }
#ifndef __3DS__
    return NULL;
#endif
}

/* ---- producer (game thread) ---- */

static void publish(void)
{
    if (wpos == head)
        return;
    if (gs_thread_mode == GS_THREAD_INLINE) {
        __atomic_store_n(&head, wpos, __ATOMIC_RELEASE);
        WD("gs");
        consume();
        WD("game");
        return;
    }
    LOCK(&lk);
    __atomic_store_n(&head, wpos, __ATOMIC_RELEASE);
    COND_BCAST(&cv_cons);
    UNLOCK(&lk);
}

/* Room for n contiguous bytes at wpos (wrapping if needed); returns where to write them. */
static uint8_t *reserve(uint32_t n)
{
    uint32_t p = wpos % ring_size, need = n + (p + n > ring_size ? ring_size - p : 0);
    if (n + 16 > ring_size / 2) {
        fprintf(stderr, "[gsq] packet of %u bytes does not fit the ring\n", (unsigned)n);
        abort();
    }
    if (ring_size - used() < need + 16) { /* (+16: never fill the ring exactly) */
        publish();
        if (gs_thread_mode == GS_THREAD_INLINE) {
            release(1);
        } else {
            uint64_t t0 = now_us();
            waits_room++;
            LOCK(&lk);
            producer_waiting = 1;
            COND_BCAST(&cv_cons);
            while (ring_size - (wpos - tail) < need + 16)
                COND_WAIT(&cv_prod, &lk);
            producer_waiting = 0;
            UNLOCK(&lk);
            wait_us_total += now_us() - t0;
        }
    }
    if (p + n > ring_size) {
        struct rec *w = (struct rec *)(ring + p);
        w->type = R_WRAP;
        wpos += ring_size - p;
        p = 0;
    }
    return ring + p;
}

static void put(uint32_t type, const uint32_t *q, uint32_t qwc, uint32_t a, uint32_t b)
{
    uint32_t n = 16 + qwc * 16;
    struct rec *r = (struct rec *)reserve(n);
    r->type = type;
    r->qwc = qwc;
    r->a = a;
    r->b = b;
    if (qwc)
        memcpy(r + 1, q, (size_t)qwc * 16);
    wpos += n;
    bytes_total += n;
}

static const uint32_t *qp(uint32_t addr, uint32_t qwc) /* as gs.c's qptr */
{
    if (addr & 0x80000000u) /* scratchpad */
        addr = 0x70000000u | (addr & 0x3ff0);
    else
        addr &= 0x01fffff0u;
    return (const uint32_t *)dotr_ptr(addr, qwc * 16);
}

/* gs_dma's chain walk, copying instead of sending */
void gs_thread_dma(uint32_t chan, uint32_t addr, uint32_t qwc)
{
    uint64_t t0 = now_us();
    int vif1 = chan == 0x10009000u;
    uint32_t type = vif1 ? R_VIF : R_GIF;
    if (qwc) {
        put(type, qp(addr, qwc), qwc, 0, 0);
    } else {
        uint32_t tadr = addr, stack[2];
        int sp = 0;
        for (int guard = 0; guard < 1 << 20; guard++) {
            const uint32_t *tag = qp(tadr, 1);
            uint32_t t0w = tag[0], taddr = tag[1];
            uint32_t n = t0w & 0xffff, id = (t0w >> 28) & 7;
            if (vif1)
                put(R_VIFW, NULL, 0, tag[2], tag[3]);
            uint32_t next = tadr + 16;
            int end = 0;
            switch (id) {
            case 0: put(type, qp(taddr, n), n, 0, 0); end = 1; break;
            case 1: put(type, qp(tadr + 16, n), n, 0, 0); next = tadr + 16 + n * 16; break;
            case 2: put(type, qp(tadr + 16, n), n, 0, 0); next = taddr; break;
            case 3: case 4: put(type, qp(taddr, n), n, 0, 0); break;
            case 5:
                put(type, qp(tadr + 16, n), n, 0, 0);
                if (sp < 2)
                    stack[sp++] = tadr + 16 + n * 16;
                next = taddr;
                break;
            case 6:
                put(type, qp(tadr + 16, n), n, 0, 0);
                if (sp)
                    next = stack[--sp];
                else
                    end = 1;
                break;
            default: put(type, qp(tadr + 16, n), n, 0, 0); end = 1; break;
            }
            if (end || ((t0w >> 31) & 1))
                break;
            tadr = next;
        }
    }
    copy_us_total += now_us() - t0;
    if (gs_thread_mode == GS_THREAD_INLINE || wpos - head > ring_size / 8)
        publish();
}

void gs_thread_set_draw(int draw, int trace)
{
    put(R_DRAW, NULL, 0, (uint32_t)draw, (uint32_t)trace);
    publish();
}

void gs_thread_frame(void)
{
    put(R_FRAME, NULL, 0, 0, 0);
    frames_pushed++;
    publish();
    if (gs_thread_mode != GS_THREAD_ON)
        return;
    /* at most one frame ahead: wait for the frame before this one */
    if (frames_done + 1 < frames_pushed) {
        uint64_t t0 = now_us();
        waits_frame++;
        WD("wait renderer");
        LOCK(&lk);
        while (__atomic_load_n(&frames_done, __ATOMIC_ACQUIRE) + 1 < frames_pushed)
            COND_WAIT(&cv_prod, &lk);
        UNLOCK(&lk);
        WD("game");
        wait_us_total += now_us() - t0;
    }
}

void gs_thread_drain(void)
{
    publish();
    if (gs_thread_mode != GS_THREAD_ON)
        return;
    uint64_t t0 = now_us();
    LOCK(&lk);
    while (__atomic_load_n(&rd, __ATOMIC_ACQUIRE) != wpos)
        COND_WAIT(&cv_prod, &lk);
    UNLOCK(&lk);
    wait_us_total += now_us() - t0;
}

int gs_thread_start(int mode, uint32_t bytes, gs_thread_frame_fn fn, gs_thread_draw_fn dfn, gs_thread_init_fn init)
{
    frame_fn = fn;
    draw_fn = dfn;
    init_fn = init;
    ring = malloc(bytes);
    if (!ring) {
        printf("[gsq] no memory for a %u KB render queue: graphics stay on the game thread\n", (unsigned)(bytes >> 10));
        if (init)
            init();
        return 0;
    }
    ring_size = bytes;
    gs_defer_src_ok = src_in_ring;
    LOCK_INIT(&lk);
    COND_INIT(&cv_prod);
    COND_INIT(&cv_cons);
    gs_thread_mode = mode;
    if (mode == GS_THREAD_INLINE) {
        if (init)
            init();
        printf("[gsq] render queue %u KB, replayed on the game thread\n", (unsigned)(bytes >> 10));
        return 1;
    }
#ifdef __3DS__
    /* the second core: an application may use up to 80% of it (the rest is the system's) */
    Result rc = APT_SetAppCpuTimeLimit(80);
    thread = threadCreate(thread_main, NULL, 256 * 1024, 0x30, 1, false);
    if (!thread) {
        printf("[gsq] no thread on core 1 (cpu limit rc %08lx): replaying on the game thread\n", (unsigned long)rc);
        gs_thread_mode = GS_THREAD_INLINE;
        if (init)
            init();
        return 1;
    }
    printf("[gsq] render queue %u KB; graphics on core 1 (cpu limit rc %08lx)\n", (unsigned)(bytes >> 10),
           (unsigned long)rc);
#else
    if (pthread_create(&thread, NULL, thread_main, NULL)) {
        gs_thread_mode = GS_THREAD_INLINE;
        if (init)
            init();
        return 1;
    }
    printf("[gsq] render queue %u KB; graphics on a second thread\n", (unsigned)(bytes >> 10));
#endif
    return 1;
}

void gs_thread_stop(void)
{
    if (!gs_thread_mode)
        return;
    gs_thread_drain();
    if (gs_thread_mode == GS_THREAD_ON) {
        put(R_STOP, NULL, 0, 0, 0);
        publish();
#ifdef __3DS__
        threadJoin(thread, U64_MAX);
        threadFree(thread);
#else
        pthread_join(thread, NULL);
#endif
    }
    printf("[gsq] %.1f MB queued; game thread copied for %.1f ms, waited for %.1f ms (room %llu, frame %llu times)\n",
           bytes_total / 1048576.0, copy_us_total / 1000.0, wait_us_total / 1000.0, waits_room, waits_frame);
    gs_thread_mode = GS_THREAD_OFF;
}
