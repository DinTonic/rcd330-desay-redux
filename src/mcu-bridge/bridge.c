/* SPDX-License-Identifier: GPL-3.0-or-later */
/* bridge.c: a CAN bridge for the radio MCU (SW0317 PQ). The SoC subscribes to CAN IDs and gets their frames;
   the SoC sends frames on allowed IDs. All protocol logic (BAP, NavSD, ...) then lives on the SoC.

   SoC -> MCU (canservice SendCanServiceMessage, 0x72E1-0x72FE):
     0x72F0 {id_hi, id_lo, dlc, data[dlc]}   transmit on MCAN0, allowed IDs only (TX_ALLOW_LIST), each at most
                                             TX_RATE frames/s after a burst of TX_BURST (a frame over the limit
                                             waits in the queue; a full queue refuses with 2)
     0x72F1 {n, id_hi, id_lo, ...}           forward these RX IDs (n <= NSUB; 0 clears). Cleared on every BAP start.
     0x72F2 {}                               status -> 0x73F2
     0x72F3 {n, id_hi, id_lo, ...}           M2: forward these car frames (n <= NCAR, IDs from car_ids only; 0
                                             clears). Cleared on every BAP start.
     0x72F4 {on}                             M3: forward the raw RDS bitstream (1) or stop (0). Works without the BAP
                                             stack (the radio plays with the ignition off); kept across BAP starts.
   MCU -> SoC (OnCanServiceMessage, 0x73E1-0x73FE):
     0x73F0 {id_hi, id_lo, dlc, data[dlc]}   a forwarded RX frame
     0x73F1 {code, id_hi, id_lo}             a refused command: 1 not allowed, 2 queue full, 3 bad length, 4 not
                                             active, 5 not a car frame this image forwards (0x72F3)
     0x73F2 {version, active, nsub, fwd(2), sent(2), dropped, features, held(2), ncar, rds}
                                             version 4; bytes 0-7 as in version 1. features: bit 0 TX, bit 1 RX
                                             forwarding (BAP path), bit 2 car frames (M2), bit 3 RDS (M3), bit 4 the
                                             AudioSD source patch (M4) is in the image. held: ticks
                                             a frame waited for the rate limit. ncar: car-frame subscriptions. rds: 1
                                             while the RDS bitstream is forwarded.
     0x73F3 {id_hi, id_lo, flags, dlc, data[dlc]}
                                             a car frame, when it changes and at least once a second, never
                                             before the first one. flags: bit 1 stale (nothing new for 1 s).
     0x73F4 {n, (status_hi, status_lo, b0, b1, b2, b3) x n}
                                             M3: n (8) tuner reads in order, as the stock poll got them: the tuner's
                                             RDS status word and 32 raw RDS bits (b0 bit 7 first). About 37 reads a
                                             second on a station with RDS, so a batch every ~216 ms. The SoC syncs the
                                             blocks and decodes everything (PS, RT, RT+, PTY, PI, TA/TP, AF, CT).

   Where it runs (all thread context, hooks set by tools/radio-bin/ext_build.py):
     bridge_start  BAP start (0x41ea6a -> 0x440c7c)             resets the state
     bridge_tick   BAP main, every 10 ms (0x441f90 -> 0x43f9b8)  sends one queued frame on MCAN0 TX buffer 1
     bridge_rx     BAP consumer (0x43fa18 -> 0x4404d4)           forwards subscribed frames, then the stock stack
     bridge_cmd    the 0x7266 handler's entry (stub.s)           0x72F0-0x72F2
     ext_put_entry the BAP queue put (0x41e9ce -> 0x447ec0)     notes each frame's real DLC (stub.s)
     bridge_rds_read  the RDS poll (0x434ec0 -> 0x42abb0),       the stock read, then a copy of its 6 bytes
                   in the tuner task                            (batched); the stock decoder carries on as before
     ext_precopy   precopy[handle] of the 8 car frames         bridge_capture copies the frame (receive path, a
                   (data words in the table at 0x44F540)        few stores), then that handle's stock precopy (stub.s)
   Inert until the SoC subscribes or transmits. Only the RX IDs the stock driver already receives into the BAP
   queue can be forwarded. On PQ that is what the stock stack queues (0x67C, 0x655, ...); 0x629/0x62B/0x62D/0x555
   use the BAP precopy but are dropped before the queue (seen in the emulator), so they need a precopy hook (M2). */
#include "stock_pq0317.h"

/* The IDs the SoC may send on, and each one's limit. Compile-time on purpose: a new ID means a new image.
   PQ: only 0x67D, BAP_NAVI (NavSD server -> cluster). A NavSD server needs at most about 22 frames/s on it. */
#ifndef TX_ALLOW_LIST
#define TX_ALLOW_LIST 0x67D
#define TX_RATE_LIST  30               /* frames per second, long-run */
#define TX_BURST_LIST 10               /* frames sent back to back (one per tick) before the rate applies */
#endif
#define VERSION 4
/* bit 0 TX, bit 1 RX forwarding (BAP path), bit 2 car frames, bit 3 RDS, bit 4 the AudioSD patch is in this image
   (0x72DF mode 4 -> a player source, not PHONE; ext_build.py --audio-source) */
#ifdef AUDIO_SOURCE_PATCH
#define FEATURES 0x1F
#else
#define FEATURES 0x0F
#endif
#define MAGIC 0xB71D6E03u
#define QLEN 8                         /* power of two */
#define NSUB 8
#define TICKS_PER_S 100                /* bridge_tick runs every 10 ms */
#define NALLOW (sizeof tx_allow / sizeof tx_allow[0])
#define NALLOW_MAX 4

typedef int (*send_fn)(int x, int cmd, int n, const void *data);
typedef void (*fn_p)(void *);
typedef void (*fn_v)(void);
#define soc_send ((send_fn)STOCK_SOC_SEND)

struct frame { uint16_t id; uint8_t dlc; uint8_t pad; uint8_t d[8]; };
struct state {
    uint32_t magic;
    volatile uint8_t head, tail;       /* queue: bridge_cmd writes head, bridge_tick writes tail */
    uint8_t nsub, pad;
    uint16_t sub[NSUB];
    uint16_t fwd, sent;
    uint8_t dropped, pad2[3];
    uint16_t tokens[NALLOW_MAX];       /* per allowed ID, in 1/TICKS_PER_S of a frame; written by bridge_tick only */
    uint16_t held;                     /* ticks the head frame waited for its rate limit */
    uint16_t pad3;
    struct frame q[QLEN];
};
#define S ((struct state *)EXT_STATE_ADDR)
#define REG(o) (*(volatile uint32_t *)(MCAN0 + (o)))

static const uint16_t tx_allow[] = { TX_ALLOW_LIST };
static const uint16_t tx_rate[] = { TX_RATE_LIST };
static const uint16_t tx_burst[] = { TX_BURST_LIST };
_Static_assert(sizeof tx_allow == sizeof tx_rate && sizeof tx_allow == sizeof tx_burst,
               "TX_ALLOW_LIST, TX_RATE_LIST and TX_BURST_LIST need one entry per ID");
_Static_assert(sizeof tx_allow / sizeof tx_allow[0] <= NALLOW_MAX, "too many allowed IDs");
_Static_assert(sizeof(struct state) <= 256, "the state must fit EXT_STATE_ADDR's 256 bytes");

static int allowed(uint16_t id) {
    for (unsigned i = 0; i < NALLOW; i++)
        if (tx_allow[i] == id) return (int)i;
    return -1;
}

void *memset(void *p, int v, unsigned n) { uint8_t *b = p; while (n--) *b++ = (uint8_t)v; return p; }
/* No struct assignment or partly initialised arrays in this file: clang turns them into __aeabi_* calls, and there
   is no C library to link them from. */
static void copy_bytes(void *d, const void *s, unsigned n) { uint8_t *o = d; const uint8_t *i = s; while (n--) *o++ = *i++; }

static int active(void) { return S->magic == MAGIC; }

static uint16_t rx_id(uint8_t handle) {
    for (int i = 0; i < STOCK_RX_COUNT; i++)
        if (STOCK_RX_HANDLES[i] == handle)
            return (uint16_t)((STOCK_RX_IDS[i] >> 18) & 0x7FF);
    return 0xFFFF;
}

/* ---- M2: car frames ---------------------------------------------------------------------------------------- */
/* Every car frame is caught in the receive path: ext_precopy (stub.s) sits in precopy[handle] for these handles,
   bridge_capture copies the frame into its slot and returns the handle's own stock precopy, which then runs with
   the same record (so the stock code still buffers or drops the frame exactly as before). */
#define NCAR 8
#define CAR_REFRESH 100                /* ticks: a frame goes out at least once a second */
struct carid { uint16_t id; uint8_t handle; uint8_t pad; uint32_t stock; };
static const struct carid car_ids[] = {
    { 0x621, 8,  0, 0x0040AA43u },     /* fuel: byte 3 litres */
    { 0x35B, 21, 0, 0x0040A9FDu },     /* rpm (bytes 1-2 / 4), coolant (byte 3) */
    { 0x60E, 9,  0, 0x0040A995u },     /* unit settings */
    { 0x527, 15, 0, 0x0040A9E3u },     /* outside temperature: byte 5 */
    { 0x629, STOCK_H_629, 0, STOCK_PRECOPY_BAP },   /* current consumption, range, odometer (dropped by stock) */
    { 0x62B, STOCK_H_62B, 0, STOCK_PRECOPY_BAP },   /* trip memory: since start (dropped by stock) */
    { 0x62D, STOCK_H_62D, 0, STOCK_PRECOPY_BAP },   /* trip memory: long term (dropped by stock) */
    { 0x555, STOCK_H_555, 0, STOCK_PRECOPY_BAP },   /* (dropped by stock) */
};
#define NCARID (sizeof car_ids / sizeof car_ids[0])

struct slot { volatile uint8_t seq; uint8_t dlc; uint8_t pad[2]; uint8_t d[8]; };   /* written by bridge_capture */
struct carsub {
    uint16_t id;
    uint8_t slot, age, seen, quiet;    /* age: ticks since sent; seen: slot seq last read; quiet: ticks without one */
    uint8_t lastdlc, lastflags;
    uint8_t last[8];
};
struct carstate {
    struct slot slot[NCARID];
    uint8_t nsub, rr, pad[2];
    uint16_t sent, pad2;
    struct carsub sub[NCAR];
};
#define C ((struct carstate *)EXT_CAR_ADDR)
_Static_assert(sizeof(struct carstate) <= 512, "the car state must fit EXT_CAR_ADDR's 512 bytes");

/* The receive path, from ext_precopy (stub.s): copies the frame (a seqlock: the tick takes a slot only when its seq
   is even and unchanged across the read; a handful of stores, no calls) and returns the stock precopy to run next.
   Always returns a valid stock precopy, bridge running or not. */
uint32_t bridge_capture(const uint8_t *rec) {
    uint16_t h = *(const uint16_t *)(rec + 12);
    int k = -1;
    for (unsigned i = 0; i < NCARID; i++)
        if (car_ids[i].handle == h) k = (int)i;
    if (k < 0)
        return STOCK_PRECOPY_BAP;      /* not reached: only these handles' entries point here */
    if (S->magic == MAGIC) {
        const uint8_t *desc = *(const uint8_t *const *)(rec + 4);
        const uint8_t *d = *(const uint8_t *const *)(rec + 8);
        uint8_t n = desc[6] & 0xF;
        if (n > 8) n = 8;
        struct slot *sl = &C->slot[k];
        sl->seq++;
        __asm volatile ("dmb" ::: "memory");
        for (int i = 0; i < 8; i++) sl->d[i] = i < n ? d[i] : 0;
        sl->dlc = n;
        __asm volatile ("dmb" ::: "memory");
        sl->seq++;
    }
    return car_ids[k].stock;
}

/* The frame in a subscription's slot: 1 if there is one (copied to out), with its dlc and flags. */
static int car_read(struct carsub *c, uint8_t *out, uint8_t *dlc, uint8_t *flags) {
    struct slot *sl = &C->slot[c->slot];
    for (int tries = 0; tries < 3; tries++) {
        uint8_t s1 = sl->seq;
        if (s1 == 0)
            return 0;                  /* nothing caught yet */
        if (s1 & 1)
            continue;                  /* the receive path is writing it */
        __asm volatile ("dmb" ::: "memory");
        for (int i = 0; i < 8; i++) out[i] = sl->d[i];
        uint8_t n = sl->dlc;
        __asm volatile ("dmb" ::: "memory");
        if (sl->seq != s1)
            continue;
        if (s1 != c->seen) { c->seen = s1; c->quiet = 0; }
        else if (c->quiet < 255) c->quiet++;
        *dlc = n;
        *flags = c->quiet >= CAR_REFRESH ? 2 : 0;
        return 1;
    }
    return 0;
}

/* One car frame per tick at most: the first subscription, round robin, whose data or flags changed, or that has not
   gone out for CAR_REFRESH ticks. */
static void car_tick(void) {
    int n = C->nsub;
    for (int i = 0; i < n; i++)
        if (C->sub[i].age < 255) C->sub[i].age++;
    for (int j = 0; j < n; j++) {
        int i = (C->rr + j) % n;
        struct carsub *c = &C->sub[i];
        uint8_t cur[8], dlc, flags;
        if (!car_read(c, cur, &dlc, &flags))
            continue;
        int same = dlc == c->lastdlc && flags == c->lastflags;
        for (int k = 0; k < 8 && same; k++) same = cur[k] == c->last[k];
        if (same && c->age < CAR_REFRESH)
            continue;
        uint8_t m[12];
        m[0] = (uint8_t)(c->id >> 8); m[1] = (uint8_t)c->id; m[2] = flags; m[3] = dlc;
        for (int k = 0; k < dlc; k++) m[4 + k] = cur[k];
        soc_send(1, 0x73F3, 4 + dlc, m);
        for (int k = 0; k < 8; k++) c->last[k] = cur[k];
        c->lastdlc = dlc;
        c->lastflags = flags;
        c->age = 0;
        C->sent++;
        C->rr = (uint8_t)((i + 1) % n);
        return;
    }
}

/* ---- M3: the raw RDS bitstream ------------------------------------------------------------------------------ */
#define RDS_BATCH 8
#define RDS_MAGIC 0xB71D5D01u
struct rdsstate {
    uint32_t magic;
    volatile uint8_t on;               /* written by bridge_cmd (SoC-link task), read in the tuner task */
    uint8_t n, pad[2];
    uint16_t sent, pad2;
    uint8_t chunk[RDS_BATCH][6];
};
#define R ((struct rdsstate *)EXT_RDS_ADDR)
_Static_assert(sizeof(struct rdsstate) <= 256, "the RDS state must fit EXT_RDS_ADDR's 256 bytes");
typedef int (*rds_read_fn)(uint8_t *buf);

/* In the tuner task, in place of the stock poll's call to the tuner read: the read itself, unchanged, then a copy of
   its 6 bytes when forwarding is on. The send path (0x42e99c) takes a mutex; the tuner code uses it too. */
int bridge_rds_read(uint8_t *buf) {
    int r = ((rds_read_fn)STOCK_RDS_READ)(buf);
    if (r && R->magic == RDS_MAGIC && R->on) {
        copy_bytes(R->chunk[R->n], buf, 6);
        if (++R->n >= RDS_BATCH) {     /* always a full batch: constant sizes */
            uint8_t m[1 + 6 * RDS_BATCH];
            m[0] = RDS_BATCH;
            copy_bytes(m + 1, R->chunk, sizeof R->chunk);
            soc_send(1, 0x73F4, sizeof m, m);
            R->n = 0;
            R->sent++;
        }
    }
    return r;
}

#ifdef TEST_RDS_PUMP
/* TEST HARNESS ONLY (tests/radio-bin/test_bridge.py builds it with -DTEST_RDS_PUMP; never in an image for a radio). The
   emulator can't bring the tuner up (that needs the whole source manager and the tuner's start-up), so this runs the
   stock RDS service from the tick with the tuner state forced to playing and RDS decoding on. */
void bridge_test_rds_pump(void) {
    *(volatile uint8_t *)STOCK_TUNER_STATE = 4;
    *(volatile uint8_t *)STOCK_RDS_FLAGS |= 8;
    ((fn_v)STOCK_RDS_SERVICE)();
}
#endif

void bridge_start(void) {
    memset(C, 0, sizeof *C);
    memset(S, 0, sizeof *S);
    for (unsigned i = 0; i < NALLOW; i++)
        S->tokens[i] = (uint16_t)(tx_burst[i] * TICKS_PER_S);
    S->magic = MAGIC;
    ((fn_v)STOCK_BAP_START)();
}

/* Token buckets: each allowed ID gains tx_rate tokens per tick (TICKS_PER_S tokens = one frame), up to
   tx_burst frames' worth. A frame goes out only with a whole frame's worth; otherwise it waits at the head. */
static void refill(void) {
    for (unsigned i = 0; i < NALLOW; i++) {
        uint32_t t = S->tokens[i] + tx_rate[i], cap = (uint32_t)tx_burst[i] * TICKS_PER_S;
        S->tokens[i] = (uint16_t)(t > cap ? cap : t);
    }
}

void bridge_tick(void) {
    if (active()) {
        refill();
        car_tick();
    }
#ifdef TEST_RDS_PUMP
    bridge_test_rds_pump();
#endif
    if (active() && S->tail != S->head && !(REG(MCAN_TXBRP) & 2)) {
        struct frame *f = &S->q[S->tail & (QLEN - 1)];
        int a = allowed(f->id);
        if (a < 0 || S->tokens[a] < TICKS_PER_S) {   /* a < 0 can't happen: bridge_cmd only queues allowed IDs */
            S->held++;
            ((fn_v)STOCK_BAP_CYCLE)();
            return;
        }
        S->tokens[a] -= TICKS_PER_S;
        volatile uint32_t *e = (volatile uint32_t *)EXT_TXBUF_ADDR;
        uint32_t w0 = 0, w1 = 0;
        for (int i = 0; i < 4; i++) w0 |= (uint32_t)f->d[i] << (8 * i);
        for (int i = 0; i < 4; i++) w1 |= (uint32_t)f->d[4 + i] << (8 * i);
        e[0] = (uint32_t)f->id << 18;   /* standard ID, data frame */
        e[1] = (uint32_t)f->dlc << 16;  /* no event FIFO, classic CAN */
        e[2] = w0;
        e[3] = w1;
        __asm volatile ("dmb" ::: "memory");
        REG(MCAN_TXBAR) = 2;            /* our buffer only; never read-modify-write */
        S->tail++;
        S->sent++;
    }
    ((fn_v)STOCK_BAP_CYCLE)();
}

static uint8_t real_dlc(const uint8_t *entry) {
    uint32_t off = (uint32_t)entry - STOCK_BAPQ_BASE;
    uint8_t n = 8;
    if (off < 11 * STOCK_BAPQ_SLOTS && off % 11 == 0)
        n = ((volatile const uint8_t *)EXT_DLC_ADDR)[off / 11];
    return n >= 1 && n <= 8 ? n : 8;
}

void bridge_rx(uint8_t *entry) {
    if (active() && S->nsub) {
        uint16_t id = rx_id(entry[1]);
        for (int i = 0; i < S->nsub; i++) {
            if (S->sub[i] == id) {
                uint8_t m[11];
                uint8_t n = real_dlc(entry);
                m[0] = (uint8_t)(id >> 8); m[1] = (uint8_t)id; m[2] = n;
                for (int k = 0; k < n; k++) m[3 + k] = entry[2 + k];
                soc_send(1, 0x73F0, 3 + n, m);
                S->fwd++;
                break;
            }
        }
    }
    ((fn_p)STOCK_BAP_FRAME)(entry);
}

static void refuse(int code, uint16_t id) {
    uint8_t m[3] = { (uint8_t)code, (uint8_t)(id >> 8), (uint8_t)id };
    soc_send(1, 0x73F1, 3, m);
}

/* Returns 1 when the command was ours. rec: the router's command record. */
int bridge_cmd(const uint8_t *rec) {
    uint16_t cmd = *(const uint16_t *)(rec + 2);
    int len = rec[4] - 1;
    const uint8_t *d = *(const uint8_t *const *)(rec + 8);
    if (cmd < 0x72F0 || cmd > 0x72F4)
        return 0;
    if (cmd == 0x72F4) {               /* RDS: independent of the BAP stack */
        if (len < 1) { refuse(3, 0); return 1; }
        if (R->magic != RDS_MAGIC) { memset(R, 0, sizeof *R); R->magic = RDS_MAGIC; }
        R->on = 0;
        R->n = 0;
        __asm volatile ("dmb" ::: "memory");
        R->on = d[0] ? 1 : 0;
        return 1;
    }
    if (cmd == 0x72F2) {
        uint8_t m[13] = { VERSION, (uint8_t)active(), active() ? S->nsub : 0,
                          (uint8_t)S->fwd, (uint8_t)(S->fwd >> 8), (uint8_t)S->sent, (uint8_t)(S->sent >> 8), S->dropped,
                          FEATURES, (uint8_t)S->held, (uint8_t)(S->held >> 8), active() ? C->nsub : 0,
                          (uint8_t)(R->magic == RDS_MAGIC && R->on) };
        if (!active()) { m[3] = m[4] = m[5] = m[6] = m[7] = m[9] = m[10] = 0; }
        soc_send(1, 0x73F2, sizeof m, m);
        return 1;
    }
    if (!active()) {
        refuse(4, len >= 2 ? (uint16_t)(d[0] << 8 | d[1]) : 0);
        return 1;
    }
    if (cmd == 0x72F3) {
        int n = len >= 1 ? d[0] : 0;
        if (n > NCAR || len < 1 + 2 * n) { refuse(3, 0); return 1; }
        struct carsub tmp[NCAR];
        for (int i = 0; i < n; i++) {
            uint16_t id = (uint16_t)(d[1 + 2 * i] << 8 | d[2 + 2 * i]);
            int k = -1;
            for (unsigned j = 0; j < NCARID; j++)
                if (car_ids[j].id == id) k = (int)j;
            if (k < 0) { refuse(5, id); return 1; }
            memset(&tmp[i], 0, sizeof tmp[i]);
            tmp[i].id = id;
            tmp[i].slot = (uint8_t)k;
            tmp[i].seen = C->slot[k].seq;
            tmp[i].age = 255;              /* due as soon as there is a frame */
            tmp[i].lastflags = 0xFF;
        }
        C->nsub = 0;                       /* the tick runs in another task: never let it see a half-written list */
        __asm volatile ("dmb" ::: "memory");
        copy_bytes(C->sub, tmp, (unsigned)n * sizeof tmp[0]);
        C->rr = 0;
        __asm volatile ("dmb" ::: "memory");
        C->nsub = (uint8_t)n;
        return 1;
    }
    if (cmd == 0x72F1) {
        int n = len >= 1 ? d[0] : 0;
        if (n > NSUB || len < 1 + 2 * n) { refuse(3, 0); return 1; }
        S->nsub = 0;
        for (int i = 0; i < n; i++) S->sub[i] = (uint16_t)(d[1 + 2 * i] << 8 | d[2 + 2 * i]);
        S->nsub = (uint8_t)n;
        return 1;
    }
    /* 0x72F0: transmit */
    if (len < 3 || d[2] > 8 || len < 3 + d[2]) { refuse(3, len >= 2 ? (uint16_t)(d[0] << 8 | d[1]) : 0); return 1; }
    uint16_t id = (uint16_t)(d[0] << 8 | d[1]);
    if (allowed(id) < 0) { refuse(1, id); return 1; }
    if ((uint8_t)(S->head - S->tail) >= QLEN) { S->dropped++; refuse(2, id); return 1; }
    struct frame *f = &S->q[S->head & (QLEN - 1)];
    f->id = id;
    f->dlc = d[2];
    for (int i = 0; i < 8; i++) f->d[i] = i < d[2] ? d[3 + i] : 0;
    __asm volatile ("dmb" ::: "memory");
    S->head++;
    return 1;
}
