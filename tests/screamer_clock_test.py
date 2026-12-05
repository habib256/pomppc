#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 VERHILLE Arnaud
"""Exercise the real DMA clock/transfer against virtual time and bursty output."""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parent.parent
source = (root / 'patches/screamer/screamer.c').read_text()
clock = source[source.index('#define SCREAMER_DMA_TICK_NS'):source.index('static void screamer_tx_copy(')]
transfer = source[source.index('static void screamer_tx_copy('):source.index('static void pmac_screamer_tx(')]
tick = source[source.index('static void screamer_dma_tick(void *opaque)\n{'):source.index('static int screamer_queued(')]
stub = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#define MIN(a,b) ((a)<(b)?(a):(b))
#define FRAME_CNT_REG 5
#define SCREAMER_DPRINTF(...) ((void)0)
#define MEMTXATTRS_UNSPECIFIED 0
#define QEMU_CLOCK_VIRTUAL 0
#define DBDMA_STATUS 0
#define RUN 0x8000
#define ACTIVE 0x0400
static int address_space_memory;
static int64_t now;
typedef struct { int64_t deadline; } QEMUTimer;
static int64_t qemu_clock_get_ns(int clock) { (void)clock; return now; }
static void timer_mod(QEMUTimer *t, int64_t deadline) { t->deadline = deadline; }
static void timer_del(QEMUTimer *t) { t->deadline = -1; }
typedef struct { uint32_t regs[1]; } DBDMA_channel;
typedef struct DBDMA_io DBDMA_io;
struct DBDMA_io {
    DBDMA_channel *channel;
    uint64_t addr;
    int len;
    void (*dma_end)(DBDMA_io *);
};
typedef struct {
    int samples, shift;
    uint32_t wpos, rpos, rate, regs[6];
    uint8_t *mixbuf;
    DBDMA_io io;
    bool io_ended, dma_clock_running;
    QEMUTimer *dma_timer;
    int64_t dma_epoch_ns;
    uint64_t dma_frames;
} ScreamerState;
static uint8_t guest[65536];
static int64_t irq[16];
static unsigned nirqs;
static void endfn(DBDMA_io *io)
{
    assert(nirqs < 16);
    irq[nirqs++] = now;
    io->addr = 0;
    io->len = sizeof(guest);
}
#define dma_memory_read(as, addr, buf, len, attr) do { \
    (void)(as); (void)(attr); \
    assert((addr) + (len) <= sizeof(guest)); \
    memcpy(buf, guest + (addr), (len)); \
} while (0)
'''
# DBDMA bookkeeping already has dedicated assertions in screamer_audio_test.py.
# This sink only supplies the pending transfer; the clock and copying are real.
pull = r'''
static void screamer_pull_deferred(ScreamerState *s)
{
    if (s->io.len) pmac_screamer_tx_transfer(s);
}
'''
test = r'''
int main(void)
{
    uint8_t mix[8192 * 4];
    QEMUTimer timer = {-1};
    DBDMA_channel ch = {{RUN | ACTIVE}};
    ScreamerState s = {.samples=8192, .shift=2, .rate=44100,
        .mixbuf=mix, .io={&ch, 0, sizeof(guest), endfn}, .dma_timer=&timer};
    memset(guest, 0x5a, sizeof(guest));
    memset(mix, 0, sizeof(mix));
    now = 1000000000;
    pmac_screamer_tx_transfer(&s);
    /* A large empty output ring must not prefetch 186 ms from guest memory. */
    assert(s.wpos == 0 && s.io.addr == 0 && s.regs[FRAME_CNT_REG] == 0);
    assert(timer.deadline == now + 1000000 && s.dma_clock_running);

    int64_t origin = now;
    int64_t next_output = origin + 10666667;  /* host consumes in coarse bursts */
    for (unsigned ms = 1; ms <= 1000; ms++) {
        now = origin + ms * 1000000LL;
        screamer_dma_tick(&s);
        /* DBDMA may submit the next descriptor within the same tick. */
        pmac_screamer_tx_transfer(&s);
        uint32_t before = s.regs[FRAME_CNT_REG];
        pmac_screamer_tx_transfer(&s);  /* no new credit at the SAME time */
        assert(s.regs[FRAME_CNT_REG] == before);
        assert(s.dma_frames == (uint64_t)ms * 44100 / 1000);
        assert(s.wpos - s.rpos <= 8192);
        if (now >= next_output) {
            s.rpos = s.wpos;
            next_output += 10666667;
        }
    }
    assert(s.regs[FRAME_CNT_REG] == 44100 && nirqs == 2);
    assert(irq[0] - origin >= 371519274 && irq[0] - origin <= 372519274);
    assert(irq[1] - irq[0] >= 370000000 && irq[1] - irq[0] <= 373000000);
    for (unsigned i = 0; i < sizeof(mix); i++) assert(mix[i] == 0x5a);

    /* PAUSE/STOP: the timer must cancel, and resume earns no credit for the pause. */
    ch.regs[DBDMA_STATUS] = RUN;
    uint64_t addr = s.io.addr;
    uint32_t fc = s.regs[FRAME_CNT_REG];
    now += 1000000;
    screamer_dma_tick(&s);
    assert(!s.dma_clock_running && timer.deadline == -1 && s.io.addr == addr);
    now += 9000000000LL;
    ch.regs[DBDMA_STATUS] = RUN | ACTIVE;
    s.rpos = s.wpos;
    pmac_screamer_tx_transfer(&s);
    assert(s.io.addr == addr && s.regs[FRAME_CNT_REG] == fc);
    now += 1000000;
    screamer_dma_tick(&s);
    assert(s.regs[FRAME_CNT_REG] == fc + 44);
    /* Writing the visible counter does not create DMA time credit. */
    s.regs[FRAME_CNT_REG] = 0;
    pmac_screamer_tx_transfer(&s);
    assert(s.regs[FRAME_CNT_REG] == 0);

    /* Full ring is backpressure, not permission to read or complete a descriptor. */
    s.rpos = s.wpos - s.samples;
    addr = s.io.addr;
    now += 1000000;
    pmac_screamer_tx_transfer(&s);
    assert(s.io.addr == addr && s.regs[FRAME_CNT_REG] == 0);
    s.rpos = s.wpos;
    pmac_screamer_tx_transfer(&s);
    assert(s.regs[FRAME_CNT_REG] == 44);

    /* Rate change/reset starts a new epoch; no fractional drift or ns overflow. */
    screamer_dma_clock_stop(&s);
    s.rate = 22050;
    pmac_screamer_tx_transfer(&s);
    now += 10000000;
    assert(screamer_dma_available(&s) == 220);
    now = s.dma_epoch_ns + 400000000000000LL;
    assert(screamer_dma_available(&s) == 8820000000ULL);
    now = s.dma_epoch_ns - 1;
    assert(screamer_dma_available(&s) == 0);
    return 0;
}
'''
with tempfile.TemporaryDirectory(prefix='screamer-clock-') as tmp:
    c = Path(tmp) / 'test.c'
    exe = Path(tmp) / 'test'
    c.write_text(stub + clock + transfer + pull + tick + test)
    subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-Wall', '-Wextra',
                    '-Werror', '-Wno-sign-compare', str(c), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
print('Screamer : DMA cadencé, IRQ indépendantes des blocs hôte, pause/reprise et crédit temporel OK')
