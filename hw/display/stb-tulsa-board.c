/*
 * STB Tulsa: the i960RP's local address map and board peripherals (lle=on).
 *
 * Ported from the harness PrevueWork/hollywood_work/vm/i960/run.c, which
 * ran the real firmware to completion of all 24 commands (ref/i960.md).
 * What is left out is the harness's instrumentation - CLI switches, rings,
 * watchpoints, snapshots, the fake doorbell queue and the host feeder and
 * drain - because here the host side is the real guest (or a qtest playing
 * it).  What is kept is every peripheral the firmware touches, with the
 * harness's reasoning, because each of those models was paid for.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/bswap.h"
#include "qemu/host-utils.h"
#include "qemu/main-loop.h"
#include "system/qtest.h"
#include "hw/pci/pci_device.h"
#include "trace.h"
#include "stb-tulsa.h"
#include "stb-tulsa-board.h"

/*
 * Service 245 hands the firmware a pointer to something the board ROM
 * owns.  The ROM (TMBU7 1.6, PLCC-32) has never been dumped, so its layout
 * is unknown: hand back a zeroed block at a deliberately recognisable
 * address.  DESC2 is whatever [DESC+0x10] points at, and the firmware
 * treats it as the ROM's interrupt table ([[0xa02e8c70] + 0x10]), so it is
 * also `intbase`.  Exactly as the harness does (section 116.5, 118.4).
 */
#define DESC_BASE   STB_BRD_DESC_BASE
#define DESC2_BASE  STB_BRD_DESC2_BASE

/*
 * The interrupt stack.  The real value comes from the PRCB, which the ROM
 * builds and the harness fabricates along with the interrupt table, so pick
 * a DRAM page nothing else uses: above the bottom frame, well below the
 * firmware image (0xa02d8000) and the task stacks (section 130.7).
 */
#define ISTACK      0xa0210000u
/*
 * The bottom frame.  It once sat at 0xa0350000, inside the seeded segment at
 * 0xa0340000 - the planted stack overwrote the firmware's own data before it
 * ran.  Free DRAM, clear of both the shared window and the image (117.2).
 */
#define BOTTOM_FP   0xa0200000u
/*
 * Where the bottom frame returns to: a one-instruction idle loop standing in
 * for whatever the ROM does after the firmware's init returns.  The harness
 * keeps it at 0xa0400000, which is inside an 8 MiB DRAM, where DRAM would
 * shadow it (and the host could clear it).  So it is a tiny board-owned stub
 * in the ROM stand-in area next to the descriptor blocks, outside any DRAM,
 * and it is checked before DRAM anyway.
 */
#define IDLE_ADDR   STB_BRD_IDLE_ADDR

/* PMMR registers this file models (ref/i960.md section 6). */
#define PMMR_PIATVR 0x1244u     /* ATU inbound translate value          */
#define PMMR_MU     0x1300u     /* MU block; host BAR +0x00 == 0x1300    */
#define PMMR_X7ISR  0x1704u     /* XINT7 interrupt status; bit 2 = MU    */
#define X7ISR_MU    (1u << 2)
#define I2C_ICR     0x1680u
#define I2C_ISR     0x1684u
#define I2C_IDBR    0x168cu
#define I2C_ICCR    0x1690u

/* Jx interrupt controller, 0xff008500.. */
#define MMR_IPND    0x500u
#define MMR_IMSK    0x504u
#define MMR_IMAP0   0x520u
#define MMR_IMAP1   0x524u
#define MMR_IMAP2   0x528u

#define SRC_XINT7   7           /* the Messaging Unit's line (section 119.1) */
#define SRC_TINT0   12
#define SRC_TINT1   13

/* Jx timer mode bits (believed; the firmware only ever writes 6). */
#define TMR_TC      (1u << 0)   /* terminal count reached                   */
#define TMR_ENABLE  (1u << 1)
#define TMR_RELOAD  (1u << 2)
#define TMR_CSEL(m) (((m) >> 4) & 3)   /* prescale 1/2/4/8                  */

/* How often the core is stepped, in virtual time. */
#define SLICE_NS    (1000 * 1000)       /* 1 ms */
#define SLICE_CAP   (50 * SLICE_NS)     /* never catch up more than 50 ms   */

static inline STBTulsaATU *ATU(STBTulsaBoard *b)
{
    return b->atu;
}

static uint32_t ld_le(const void *buf, unsigned len)
{
    const uint8_t *p = buf;
    uint32_t v = 0;

    for (unsigned i = 0; i < len && i < 4; i++) {
        v |= (uint32_t)p[i] << (i * 8);
    }
    return v;
}

static void st_le(void *buf, unsigned len, uint32_t v)
{
    uint8_t *p = buf;

    for (unsigned i = 0; i < len; i++) {
        p[i] = i < 4 ? (uint8_t)(v >> (i * 8)) : 0;
    }
}

/* ================================================================== *
 * Interrupts
 * ================================================================== */

/*
 * A dedicated-mode source's vector is (IMAP field << 4) | 2, field 0
 * meaning "not mapped".  XINT0-3 are the nibbles of IMAP0, XINT4-7 those
 * of IMAP1, and the timers TINT0/TINT1 sit in IMAP2 bits 16-19 / 20-23.
 * Checked against the firmware's own values (IMAP0 0xbc6, IMAP1 0x78f0,
 * IMAP2 0xed0000) and ref/i960.md section 5: bit 7 -> 0x72, bit 12 ->
 * 0xd2, bit 13 -> 0xe2, bit 2 -> 0xb2, bit 6 -> 0x82, bit 1 -> 0xc2.
 */
static unsigned stb_board_vector(STBTulsaBoard *b, unsigned bit)
{
    unsigned field;

    if (bit < 4) {
        field = (b->imap[0] >> (bit * 4)) & 0xf;
    } else if (bit < 8) {
        field = (b->imap[1] >> ((bit - 4) * 4)) & 0xf;
    } else if (bit == SRC_TINT0) {
        field = (b->imap[2] >> 16) & 0xf;
    } else if (bit == SRC_TINT1) {
        field = (b->imap[2] >> 20) & 0xf;
    } else {
        return 0;
    }
    return field ? (field << 4) | 2 : 0;
}

static void stb_board_halt(STBTulsaBoard *b, const char *why)
{
    I960Core *c = &b->core;

    if (b->halted) {
        return;
    }
    b->halted = true;
    if (b->slice_timer) {
        timer_del(b->slice_timer);
    }
    trace_stb_board_halt(why, c->halt_ip, c->halt_word, c->icount);
    qemu_log_mask(LOG_GUEST_ERROR,
                  "stb-tulsa: i960 halted: %s at ip 0x%08x word 0x%08x "
                  "after %" PRIu64 " instructions\n",
                  why, c->halt_ip, c->halt_word, c->icount);
}

/*
 * Deliver the highest-priority pending, unmasked source the current
 * process priority admits.  A source the priority holds off stays pending
 * in IPND, exactly as the hardware holds it; the bit is cleared only on
 * delivery.  Returns false if delivery stopped the core.
 */
static bool stb_board_take_irq(STBTulsaBoard *b)
{
    I960Core *c = &b->core;
    uint32_t pend = b->ipnd & b->imsk;
    unsigned best_bit = 0, best_vec = 0;

    if (!pend || !c->irq_enabled) {
        return true;
    }
    for (unsigned bit = 0; bit < 16; bit++) {
        unsigned vec;

        if (!(pend & (1u << bit))) {
            continue;
        }
        vec = stb_board_vector(b, bit);
        if (vec > best_vec) {
            best_vec = vec;
            best_bit = bit;
        }
    }
    if (!best_vec) {
        return true;            /* pending, but mapped to nothing */
    }
    if ((best_vec >> 3) != 31 &&
        (best_vec >> 3) <= i960_pc_priority(c->pc)) {
        return true;            /* masked by priority: stays pending */
    }
    switch (i960_interrupt(c, best_vec)) {
    case I960_IRQ_DELIVERED:
        b->ipnd &= ~(1u << best_bit);
        b->delivered[best_bit]++;
        trace_stb_board_irq(best_bit, best_vec, b->ipnd, c->ip);
        return true;
    case I960_IRQ_MASKED:
        return true;
    case I960_IRQ_NO_HANDLER:
        c->halt_ip = c->ip;
        c->halt_word = best_vec;
        stb_board_halt(b, "interrupt vector has no handler (word = vector)");
        return false;
    case I960_IRQ_FAULT:
    default:
        c->halt_ip = c->ip;
        c->halt_word = best_vec;
        stb_board_halt(b, "fault delivering interrupt (word = vector)");
        return false;
    }
}

/*
 * The MU's line into the i960 (XINT7, IPND bit 7) is asserted while an
 * inbound status bit is set and unmasked.  The bit is set whenever that is
 * true at an MU register change and is cleared only by delivery or by the
 * firmware itself (its LISR masks IIMR with 0x1ff and then clears the bit
 * through atmod on IPND, a02e43bc..d0 in the 1999 build).  Believed from the
 * i960RP MU architecture; the firmware's accesses agree.
 */
static bool stb_board_mu_level(STBTulsaBoard *b)
{
    return (stb_atu_iisr(ATU(b)) & ~ATU(b)->iimr) != 0;
}

void stb_board_mu_changed(STBTulsaBoard *b)
{
    if (b->running && stb_board_mu_level(b)) {
        b->ipnd |= 1u << SRC_XINT7;
    }
}

/* ================================================================== *
 * Timers
 * ================================================================== */

/*
 * The timer clock is the 33 MHz i960 bus clock.  The firmware's own busy
 * wait (0xa02e46b8 in the 1999 build) converts microseconds to counts as
 * arg * 33, so that is what its author took the timers to run at.  With
 * TRR0 = 16,500 and TRR1 = 33,000 (both mode 6), timer 0 is a 2 kHz system
 * tick and timer 1 a 1 kHz tick; SHM + 0x15c, which timer 1's LISR
 * (0xa02e4294) increments, is therefore a millisecond counter, not a field
 * counter.  An earlier default (1,978,022 Hz, making TRR1 one NTSC field)
 * was a hypothesis the delay loop refutes (sections 166.4, 167).  Still a
 * property, because nobody has measured the board.
 *
 * The NTSC field clock (60000/1001 Hz) is kept separately, because the
 * field is a video-timing fact, not an i960 one: the bit-buffer model drains
 * once per field.
 */
/*
 * Per NTSC field.  The bit-buffer model drains once per field (section
 * 131.3): 8342 bytes of video and 401 of audio, the harness's per-field
 * defaults.
 */
static void stb_board_sti_eval(STBTulsaBoard *b);

/* Per NTSC field: the STi3520A's vertical sync and bit-buffer drain. */
static void stb_board_fields(STBTulsaBoard *b, uint64_t nf)
{
    b->fields += nf;
    sti_fields(&b->sti, nf);
    stb_board_sti_eval(b);
}



static void stb_board_timers_advance(STBTulsaBoard *b, int64_t elapsed_ns)
{
    uint64_t ticks;

    if (elapsed_ns <= 0) {
        return;
    }
    if (elapsed_ns > SLICE_CAP) {
        elapsed_ns = SLICE_CAP;
    }
    b->tick_frac += (uint64_t)elapsed_ns * b->timer_hz;
    ticks = b->tick_frac / NANOSECONDS_PER_SECOND;
    b->tick_frac %= NANOSECONDS_PER_SECOND;

    for (unsigned t = 0; t < 2; t++) {
        unsigned shift = TMR_CSEL(b->tmr[t]);
        uint64_t counts, fires = 0;

        if (!(b->tmr[t] & TMR_ENABLE)) {
            continue;
        }
        counts = (b->psc[t] + ticks) >> shift;
        b->psc[t] = (b->psc[t] + ticks) & ((1u << shift) - 1);
        if (!counts) {
            continue;
        }
        if (counts < b->tcr[t]) {
            b->tcr[t] -= counts;
            continue;
        }
        /* Reached terminal count at least once. */
        counts -= b->tcr[t];
        fires = 1;
        if ((b->tmr[t] & TMR_RELOAD) && b->trr[t]) {
            fires += counts / b->trr[t];
            b->tcr[t] = b->trr[t] - (uint32_t)(counts % b->trr[t]);
        } else {
            b->tcr[t] = 0;
            b->tmr[t] &= ~TMR_ENABLE;
        }
        b->tmr[t] |= TMR_TC;
        b->ipnd |= 1u << (t ? SRC_TINT1 : SRC_TINT0);
        b->expiries[t] += fires;
    }

    /* Fields elapsed on the 59.94 Hz clock. */
    b->field_frac += (uint64_t)elapsed_ns * STB_FIELD_DEN;
    {
        uint64_t per = (uint64_t)NANOSECONDS_PER_SECOND * STB_FIELD_NUM;
        uint64_t nf = b->field_frac / per;

        b->field_frac %= per;
        if (nf) {
            stb_board_fields(b, nf);
        }
    }
}

/*
 * The time an instruction executes at.  A slice runs the instructions for
 * the interval (last_ns, now], so instruction i of the slice is at
 * last_ns + i / mips.  Timer state is settled lazily to that time whenever
 * the firmware touches a timer register, and to the slice's end otherwise.
 *
 * Why not just per slice: the firmware's busy-wait (0xa02e46b8 in the 1999
 * build, +0x40 in the Apr 2000 one) reads TCR0, then re-reads it until the
 * difference reaches 33 counts per microsecond - or, since TRR0 (16,500) is
 * smaller than the 33,000 counts a 1 ms delay asks for, until the counter
 * wraps past its starting value.  A TCR frozen for a whole slice reads
 * exactly TRR0 straight after the init's TCR0 := 0x4074 store, and a start
 * of TRR0 can never be wrapped past: the Control task sat in delay(1000)
 * for ever (section 166).
 */
static int64_t stb_board_insn_ns(STBTulsaBoard *b)
{
    uint64_t n = b->core.icount - b->slice_ic0;

    return b->last_ns + (int64_t)muldiv64(n, NANOSECONDS_PER_SECOND,
                                          (uint64_t)b->mips * 1000000);
}

/*
 * The instruction count at which the earliest running timer reaches zero.
 * At 33 MHz timer 0 expires every 0.5 ms, twice per 1 ms slice; settling
 * only at slice ends would merge the two into one IPND bit and lose half the
 * system ticks, so the slice loop settles again when this count is reached.
 */
static void stb_board_next_event(STBTulsaBoard *b)
{
    uint64_t best = UINT64_MAX;

    for (unsigned t = 0; t < 2; t++) {
        unsigned shift = TMR_CSEL(b->tmr[t]);
        uint64_t ticks, ns;

        if (!(b->tmr[t] & TMR_ENABLE)) {
            continue;
        }
        ticks = ((uint64_t)MAX(b->tcr[t], 1u) << shift) - b->psc[t];
        /*
         * ticks can reach 2^35 with prescale /8, so ticks * 1e9 does not fit
         * 64 bits.  Ignoring the sub-tick remainder (tick_frac) and adding
         * one makes this an upper bound: the settle lands at or just after
         * the expiry, never before it.
         */
        ns = muldiv64(ticks, NANOSECONDS_PER_SECOND, b->timer_hz) + 1;
        best = MIN(best, ns);
    }
    if (best == UINT64_MAX) {
        b->next_ic = UINT64_MAX;
        return;
    }
    /* instruction index of time timer_ns + best, relative to this slice */
    b->next_ic = b->slice_ic0 +
        muldiv64((uint64_t)MAX(b->timer_ns - b->last_ns, 0) + best,
                 (uint64_t)b->mips * 1000000, NANOSECONDS_PER_SECOND) + 1;
}

static void stb_board_timers_settle(STBTulsaBoard *b, int64_t t)
{
    if (t > b->timer_ns) {
        stb_board_timers_advance(b, t - b->timer_ns);
        b->timer_ns = t;
    }
    stb_board_next_event(b);
}

/* ================================================================== *
 * The i960RP I2C unit, enough of it to run (from run.c)
 * ================================================================== */

/*
 * The firmware's byte send (0xa02e1134) is: IDBR = b; ICR |= TB; poll ICR
 * until TB clears; then check ISR for ALD (bit 5) and BED (bit 10, cleared
 * by writing 0x7ff).  So the hardware side of a transfer is one bit the unit
 * clears when the byte has gone.  The slaves are modelled at transaction
 * level - a register file per 7-bit address, acking everything - because the
 * point is the byte stream the firmware produces, not open-drain lines.
 */
#define ICR_START 0x001u
#define ICR_STOP  0x002u
#define ICR_TB    0x008u
#define ISR_RWM   0x001u
#define ISR_ACK   0x002u
#define ISR_UB    0x004u
#define ISR_ITE   0x040u
#define ISR_IRF   0x080u

/*
 * Two address shapes (sections 18.3, 19.3): the TMC2193 (0x55) and TMC22x5y
 * (0x5a) take a page byte then an offset byte; the TMC2072 (0x44) a single
 * offset byte.  Flattening the first into the second makes the probe read
 * its own zero back, which looks exactly like a hardware fault.
 */
static bool i2c_twobyte(unsigned dev)
{
    return dev == 0x55 || dev == 0x5a;
}

static void i2c_seed(STBTulsaBoard *b)
{
    /*
     * Section 19.2: device 0x55 answers 21 93 97 at registers 0..2, and the
     * TMC2193's own default image begins with those same three bytes because
     * the first four are its read-only ID registers.
     */
    b->i2c.regs[0x55][0] = 0x21;
    b->i2c.regs[0x55][1] = 0x93;
    b->i2c.regs[0x55][2] = 0x97;
    /*
     * TMC22153 (0x5a): ProbeEncoder (Apr 2000 0xa02f0c18) reads page 0,
     * offset 0x46 and wants 0xCD (sections 19.2, 118.5; ref/board.md 6.2).
     *
     */
    b->i2c.regs[0x5a][0x046] = 0xcd;
    /*
     * TMC2072 (0x44), offsets 0..2 = 97 20 72.  FROM THE FIRMWARE PROBE, NOT
     * HARDWARE: the Apr 2000 probe at 0xa02f099c reads three bytes from
     * offset 0 and compares them with these values; no datasheet or capture
     * confirms them (main-chat decision, section 168).
     */
    b->i2c.regs[0x44][0] = 0x97;
    b->i2c.regs[0x44][1] = 0x20;
    b->i2c.regs[0x44][2] = 0x72;
}

static void i2c_transfer(STBTulsaBoard *b)
{
    unsigned dev = (b->i2c.addr >> 1) & 0x7f;

    b->i2c.xfers++;
    if (b->i2c.icr & ICR_START) {
        /* The byte in IDBR is the address: a new transaction. */
        b->i2c.addr = (uint8_t)b->i2c.idbr;
        dev = (b->i2c.addr >> 1) & 0x7f;
        b->i2c.isr = (b->i2c.isr & ~ISR_RWM) |
                     ((b->i2c.addr & 1) ? ISR_RWM : 0) | ISR_UB;
        /*
         * START is consumed by the address phase.  The firmware's multi-byte
         * read (I2cRead2, Apr 0xa02e1544) writes ICR = 0xe1 for the read
         * address and then reads each byte with ICR |= TB, rewriting ICR only
         * for the last byte; if START stayed armed every byte would be a
         * fresh address phase and the TMC2072 probe could never pass.  Its
         * working in the field is the evidence (believed, section 168).
         */
        b->i2c.icr &= ~ICR_START;
        if (!(b->i2c.addr & 1)) {
            b->i2c.addrbytes[dev] = 0;
        }
        trace_stb_board_i2c_start(b->i2c.addr, b->core.ip);
    } else if (b->i2c.isr & ISR_RWM) {
        uint16_t off = b->i2c.subaddr[dev];
        b->i2c.idbr = b->i2c.regs[dev][off & 0x1ff];
        b->i2c.subaddr[dev] = (uint16_t)(off + 1);
        b->i2c.isr |= ISR_IRF;
    } else {
        uint8_t v = (uint8_t)b->i2c.idbr;
        unsigned want = i2c_twobyte(dev) ? 2 : 1;

        if (b->i2c.addrbytes[dev] < want) {
            if (b->i2c.addrbytes[dev] == 0) {
                b->i2c.subaddr[dev] = want == 2 ? (uint16_t)((v & 1) << 8) : v;
            } else {
                b->i2c.subaddr[dev] =
                    (uint16_t)((b->i2c.subaddr[dev] & 0x100) | v);
            }
            b->i2c.addrbytes[dev]++;
        } else {
            b->i2c.regs[dev][b->i2c.subaddr[dev]++ & 0x1ff] = v;
        }
        b->i2c.isr |= ISR_ITE;
    }
    b->i2c.isr &= ~ISR_ACK;             /* ACK received */
    b->i2c.icr &= ~ICR_TB;              /* the unit clears TB when done */
    if (b->i2c.icr & ICR_STOP) {
        b->i2c.isr &= ~ISR_UB;
    }
}

static bool i2c_read(STBTulsaBoard *b, uint32_t a, uint32_t *v)
{
    switch (a) {
    case I2C_ICR:  *v = b->i2c.icr;  return true;
    case I2C_ISR:  *v = b->i2c.isr;  return true;
    case I2C_IDBR: *v = b->i2c.idbr; return true;
    case I2C_ICCR: *v = b->i2c.iccr; return true;
    default: return false;
    }
}

static bool i2c_write(STBTulsaBoard *b, uint32_t a, uint32_t v)
{
    switch (a) {
    case I2C_ICR:
        b->i2c.icr = v;
        if (v & ICR_TB) {
            i2c_transfer(b);
        }
        return true;
    case I2C_ISR:
        b->i2c.isr &= ~(v & 0x7ff);     /* write-1-to-clear */
        return true;
    case I2C_IDBR: b->i2c.idbr = v & 0xff; return true;
    case I2C_ICCR: b->i2c.iccr = v;        return true;
    default: return false;
    }
}

/* ================================================================== *
 * PMMR block, 0x1000..0x1fff
 * ================================================================== */

static const char *mu_name(uint32_t off)
{
    switch (off) {
    case STB_MU_IMR0: return "IMR0";
    case STB_MU_IMR1: return "IMR1";
    case STB_MU_OMR0: return "OMR0";
    case STB_MU_OMR1: return "OMR1";
    case STB_MU_IDR:  return "IDR";
    case STB_MU_IISR: return "IISR";
    case STB_MU_IIMR: return "IIMR";
    case STB_MU_ODR:  return "ODR";
    case STB_MU_OISR: return "OISR";
    case STB_MU_OIMR: return "OIMR";
    default:          return "?";
    }
}

static bool mu_is_reg(uint32_t a)
{
    return a >= PMMR_MU + STB_MU_IMR0 && a <= PMMR_MU + STB_MU_OIMR &&
           !(a & 3);
}

static uint32_t mu_read(STBTulsaBoard *b, uint32_t off)
{
    STBTulsaATU *s = ATU(b);

    switch (off) {
    case STB_MU_IMR0: return s->imr[0];
    case STB_MU_IMR1: return s->imr[1];
    case STB_MU_OMR0: return s->omr[0];
    case STB_MU_OMR1: return s->omr[1];
    case STB_MU_IDR:  return s->idr;
    case STB_MU_IISR: return stb_atu_iisr(s);
    case STB_MU_IIMR: return s->iimr;
    case STB_MU_ODR:  return s->odr;
    case STB_MU_OISR: return s->oisr;
    case STB_MU_OIMR: return s->oimr;
    default:          return 0;
    }
}

/*
 * The i960 side of the Messaging Unit.  Semantics are believed from the
 * i960RP MU architecture and checked against the firmware's own accesses
 * (ref/i960.md sections 6-8): ODR is OR-in from this side (the firmware
 * writes 0x80000000 at init and 0x40 << chan etc. later) and W1C from the
 * host; OMR0/OMR1 set the host's OISR bits 0/1, which the host retires by
 * reading; IISR is W1C from this side (the HISR writes 0x1ff); IIMR, IMR0
 * and IMR1 are plain.
 */
static void mu_write(STBTulsaBoard *b, uint32_t off, uint32_t v)
{
    STBTulsaATU *s = ATU(b);

    trace_stb_board_mu_write(mu_name(off), v, b->core.ip);
    switch (off) {
    case STB_MU_IMR0: s->imr[0] = v; break;
    case STB_MU_IMR1: s->imr[1] = v; break;
    case STB_MU_OMR0:
        s->omr[0] = v;
        s->oisr |= STB_OISR_OMR0;
        stb_atu_update_irq(s);
        break;
    case STB_MU_OMR1:
        s->omr[1] = v;
        s->oisr |= STB_OISR_OMR1;
        stb_atu_update_irq(s);
        break;
    case STB_MU_IDR:
        s->idr &= ~v;               /* the i960 acknowledges doorbell bits */
        break;
    case STB_MU_IISR:
        /*
         * W1C.  The doorbell bit is not stored: it follows IDR (see
         * stb_atu_iisr), so clearing IISR cannot lose a pending doorbell;
         * only the i960 clearing IDR bits retires it.
         */
        s->iisr &= ~v;
        break;
    case STB_MU_IIMR:
        s->iimr = v;
        break;
    case STB_MU_ODR:
        s->odr |= v;
        if (s->odr) {
            s->oisr |= STB_OISR_DOORBELL;
        }
        trace_stb_tulsa_ring(v, s->odr);
        stb_atu_update_irq(s);
        break;
    case STB_MU_OISR:
    case STB_MU_OIMR:
        /* Host-side registers; nothing the firmware is known to write. */
        break;
    }
    stb_board_mu_changed(b);
}

static void pmmr_note(STBTulsaBoard *b, uint32_t a, bool wr, uint32_t v)
{
    uint32_t off = a - STB_BRD_PMMR_BASE;
    uint8_t bit = wr ? 2 : 1;

    if (!(b->pmmr_seen[off] & bit)) {
        b->pmmr_seen[off] |= bit;
        trace_stb_board_unknown("pmmr", wr ? "wr" : "rd", a, v, b->core.ip);
    }
}

/*
 * An access that touches a modelled PMMR register but did not match its
 * width or alignment above.  Backing it with RAM would hide it, so it is
 * logged and refused (the core halts with the reason).  The firmware's own
 * accesses are all aligned words (bytes or words for the I2C unit).
 */
static bool pmmr_misfit(STBTulsaBoard *b, uint32_t a, unsigned len, bool wr)
{
    static const struct { uint32_t lo, hi; const char *what; } regs[] = {
        { PMMR_PIATVR, PMMR_PIATVR + 4, "PIATVR" },
        { PMMR_MU + STB_MU_IMR0, PMMR_MU + STB_MU_OIMR + 4, "MU" },
        { I2C_ICR, I2C_ICR + 4, "I2C ICR" },
        { I2C_ISR, I2C_ISR + 4, "I2C ISR" },
        { I2C_IDBR, I2C_IDBR + 4, "I2C IDBR" },
        { I2C_ICCR, I2C_ICCR + 4, "I2C ICCR" },
        { PMMR_X7ISR, PMMR_X7ISR + 4, "X7ISR" },
    };

    for (unsigned i = 0; i < ARRAY_SIZE(regs); i++) {
        if (a < regs[i].hi && a + len > regs[i].lo) {
            qemu_log_mask(LOG_GUEST_ERROR, "stb-tulsa: i960 %s %s access at "
                          "0x%04x size %u (ip 0x%08x) refused\n", regs[i].what,
                          wr ? "write" : "read", a, len, b->core.ip);
            return true;
        }
    }
    return false;
}

static bool pmmr_read(STBTulsaBoard *b, uint32_t a, void *buf, unsigned len)
{
    uint32_t v;

    if (len == 4 && mu_is_reg(a)) {
        st_le(buf, 4, mu_read(b, a - PMMR_MU));
        return true;
    }
    if (len == 4 && a == PMMR_PIATVR) {
        st_le(buf, 4, ATU(b)->window);
        return true;
    }
    if (len == 4 && a == PMMR_X7ISR) {
        st_le(buf, 4, stb_board_mu_level(b) ? X7ISR_MU : 0);
        return true;
    }
    if ((len == 4 || len == 1) && i2c_read(b, a, &v)) {
        st_le(buf, len, v);
        return true;
    }
    if (a + len > STB_BRD_PMMR_BASE + STB_BRD_PMMR_SIZE ||
        pmmr_misfit(b, a, len, false)) {
        return false;
    }
    pmmr_note(b, a, false, 0);
    memcpy(buf, b->pmmr + (a - STB_BRD_PMMR_BASE), len);
    return true;
}

static bool pmmr_write(STBTulsaBoard *b, uint32_t a, const void *buf,
                       unsigned len)
{
    uint32_t v = ld_le(buf, len);

    if (len == 4 && mu_is_reg(a)) {
        mu_write(b, a - PMMR_MU, v);
        return true;
    }
    if (len == 4 && a == PMMR_PIATVR) {
        /*
         * The i960 re-aims the host's window (section 118.1): the HISR
         * writes any non-mailbox IMR0 value here and echoes it in OMR1.
         */
        ATU(b)->window = v;
        ATU(b)->window_valid = true;
        trace_stb_tulsa_window(v);
        return true;
    }
    if (len == 4 && a == PMMR_X7ISR) {
        return true;            /* status, derived from the MU */
    }
    if ((len == 4 || len == 1) && i2c_write(b, a, v)) {
        return true;
    }
    if (a + len > STB_BRD_PMMR_BASE + STB_BRD_PMMR_SIZE ||
        pmmr_misfit(b, a, len, true)) {
        return false;
    }
    pmmr_note(b, a, true, v);
    memcpy(b->pmmr + (a - STB_BRD_PMMR_BASE), buf, len);
    return true;
}

/* ================================================================== *
 * Jx MMRs: timers at 0xff000300, interrupt controller at 0xff008500
 * ================================================================== */

static uint32_t *tmr_reg(STBTulsaBoard *b, uint32_t a)
{
    uint32_t off = a - STB_BRD_TMR_BASE;
    unsigned t = off / 0x10;

    if (off >= STB_BRD_TMR_SIZE || (off & 3) || (off & 0xf) > 8) {
        return NULL;
    }
    switch (off & 0xf) {
    case 0: return &b->trr[t];
    case 4: return &b->tcr[t];
    case 8: return &b->tmr[t];
    }
    return NULL;
}

static uint32_t *mmr_reg(STBTulsaBoard *b, uint32_t off)
{
    switch (off) {
    case MMR_IPND:  return &b->ipnd;
    case MMR_IMSK:  return &b->imsk;
    case MMR_IMAP0: return &b->imap[0];
    case MMR_IMAP1: return &b->imap[1];
    case MMR_IMAP2: return &b->imap[2];
    default:        return NULL;
    }
}

/* ================================================================== *
 * Device window 0xe0000000 and the CD ports
 * ================================================================== */

/*
 * Select 11 - the mixer, almost certainly the TMC2081 (section 123.2).  Its
 * self-test at 0xa02f16c0 shows the whole interface: +0x1c000 index,
 * +0x14000 indexed data, +0x00000 control (0xff before a LUT fill),
 * +0x04000 a 256-byte auto-incrementing LUT port, +0x0c000 rewind.  The
 * firmware's own write-then-verify loops are the test of this model.
 */
#define SEL11_CTL  0xe02c0000u
#define SEL11_LUT  0xe02c4000u
#define SEL11_RWND 0xe02cc000u
#define SEL11_DATA 0xe02d4000u
#define SEL11_IDX  0xe02dc000u

static bool sel11_read(STBTulsaBoard *b, uint32_t a, uint32_t *v)
{
    switch (a) {
    case SEL11_LUT:  *v = b->s11_lut[b->s11_pos++ & 0xff]; return true;
    case SEL11_DATA: *v = b->s11_reg[b->s11_idx & 0xff];   return true;
    case SEL11_IDX:  *v = b->s11_idx;                      return true;
    case SEL11_CTL:  *v = b->s11_ctl;                      return true;
    case SEL11_RWND: *v = 0;                               return true;
    default: return false;
    }
}

static bool sel11_write(STBTulsaBoard *b, uint32_t a, uint32_t v)
{
    switch (a) {
    case SEL11_LUT:  b->s11_lut[b->s11_pos++ & 0xff] = (uint8_t)v; return true;
    case SEL11_DATA: b->s11_reg[b->s11_idx & 0xff] = (uint8_t)v;   return true;
    case SEL11_IDX:  b->s11_idx = v & 0xff;                        return true;
    case SEL11_CTL:  b->s11_ctl = (uint8_t)v; b->s11_pos = 0;      return true;
    case SEL11_RWND: b->s11_pos = 0;                               return true;
    default: return false;
    }
}

/*
 * The two compressed-data buffer levels (section 131): select 9 +0x16/+0x17
 * is the video CD buffer level and +0x1e/+0x1f the audio one, 14 bits,
 * ((hi & 0x3f) << 8) | lo, in 256-byte units.  Filling on a port write and
 * draining on the field tick makes the feed paced by the decoder, as on the
 * board.
 */
/* The STi3520A on selects 9 and 10: see stb-sti3520a.c. */
static void stb_board_sti_eval(STBTulsaBoard *b)
{
    if (sti_irq_video(&b->sti)) {
        b->ipnd |= 1u << 2;         /* XINT2 -> 0xb2; the LISR clears it */
    }
    if (sti_irq_audio(&b->sti)) {
        b->ipnd |= 1u << 6;         /* XINT6 -> 0x82 */
    }
}

static int sti_half(uint32_t a, unsigned *reg)
{
    if (a - 0xe0240000u < 0x40000u) {
        *reg = (a - 0xe0240000u) & 0x7f;    /* 7 address lines, A6-A0 */
        return (a - 0xe0240000u) < 0x80 ? 0 : -1;
    }
    if (a - 0xe0280000u < 0x40000u) {
        *reg = (a - 0xe0280000u) & 0x7f;
        return (a - 0xe0280000u) < 0x80 ? 1 : -1;
    }
    return -1;
}

/*
 * First-access trace for the device window, bounded: a fixed open-addressing
 * table of addresses (STB_BRD_DEV_SEEN entries) and a cap on trace events.
 * Firmware - which is guest-supplied - can sweep the whole 16 MiB window; an
 * unbounded set (one entry per address) would let it exhaust host memory.
 * Once the table is full, accesses are simply no longer reported.
 */
static void dev_note(STBTulsaBoard *b, uint32_t a, bool wr, uint32_t v)
{
    uint8_t bit = wr ? 2 : 1;
    uint32_t h = (a * 2654435761u) >> (32 - STB_BRD_DEV_SEEN_BITS);

    /* Address 0 marks a free slot: it is never inside the device window. */
    for (unsigned n = 0; n < STB_BRD_DEV_SEEN; n++) {
        unsigned i = (h + n) & (STB_BRD_DEV_SEEN - 1);

        if (b->dev_seen_addr[i] == 0) {
            if (b->dev_seen_n >= STB_BRD_DEV_SEEN / 2) {
                return;                     /* half full: stop recording */
            }
            b->dev_seen_addr[i] = a;
            b->dev_seen_n++;
        } else if (b->dev_seen_addr[i] != a) {
            continue;
        }
        if (b->dev_seen[i] & bit) {
            return;
        }
        b->dev_seen[i] |= bit;
        if (b->dev_traces < STB_BRD_DEV_TRACE_MAX) {
            b->dev_traces++;
            trace_stb_board_unknown("dev", wr ? "wr" : "rd", a, v, b->core.ip);
        }
        return;
    }
}

static bool sti_is_modelled_b(STBTulsaBoard *b, uint32_t a)
{
    unsigned reg = 0;
    int half = sti_half(a, &reg);

    return half >= 0 && sti_modelled(&b->sti, half, reg);
}

static bool sti_overlaps(STBTulsaBoard *b, uint32_t a, unsigned len)
{
    for (unsigned i = 0; i < len; i++) {
        if (sti_is_modelled_b(b, a + i)) {
            return true;
        }
    }
    return false;
}

static uint8_t sti_read_byte(STBTulsaBoard *b, uint32_t a)
{
    unsigned reg = 0;
    int half = sti_half(a, &reg);
    uint8_t v = 0;

    sti_read(&b->sti, half, reg, &v);
    return v;
}

static void sti_write_byte(STBTulsaBoard *b, uint32_t a, uint8_t v)
{
    unsigned reg = 0;
    int half = sti_half(a, &reg);

    sti_write(&b->sti, half, reg, v);
    if (half == 0 && (reg == 0x60 || reg == 0x61 || reg == 0x3c)) {
        trace_stb_board_sti_mask(reg == 0x60 ? 0 : reg == 0x61 ? 1 : 2, v,
                                 (b->sti.mask[0] << 8) | b->sti.mask[1],
                                 b->sti.mask[2], b->core.ip);
    }
}

/*
 * The device window, with the harness's --stub-dev semantics: every read of
 * an unmodelled register answers ZERO.  That zero is explicit fiction:
 * nothing here models the rest of the STi3520A or the GPIO input ports, and
 * a firmware path that depends on a non-zero value will simply not run.  It
 * is a stand-in so the firmware can get past its device init, not a claim
 * about the hardware.  Unmodelled writes are dropped (they used to be kept
 * byte by byte in an unbounded table that nothing read).
 *
 * The firmware only ever touches select 9 with byte accesses (ldob/stob).
 * A wider access that covers a modelled byte is split into bytes, so a
 * halfword read of +0x62 still clears both status bytes and the interrupt
 * line is re-evaluated once afterwards.
 */
static bool dev_read_inner(STBTulsaBoard *b, uint32_t a, void *buf,
                           unsigned len);

/* Every select 9/10 access, for following the decoder driver (off by default). */
static inline bool is_sti(uint32_t a)
{
    return a - 0xe0240000u < 0x80000u;
}

static bool dev_read(STBTulsaBoard *b, uint32_t a, void *buf, unsigned len)
{
    bool ok = dev_read_inner(b, a, buf, len);

    if (is_sti(a) && trace_event_get_state_backends(TRACE_STB_BOARD_STI_ACCESS)) {
        trace_stb_board_sti_access("rd", a, ld_le(buf, len), b->core.ip);
    }
    return ok;
}

static bool dev_read_inner(STBTulsaBoard *b, uint32_t a, void *buf,
                           unsigned len)
{
    uint32_t v = 0;

    if (sti_overlaps(b, a, len)) {
        uint8_t *p = buf;

        for (unsigned i = 0; i < len; i++) {
            p[i] = sti_is_modelled_b(b, a + i) ? sti_read_byte(b, a + i) : 0;
        }
        stb_board_sti_eval(b);
        return true;
    }
    if (sel11_read(b, a, &v)) {
        st_le(buf, len, v);
        return true;
    }
    dev_note(b, a, false, 0);
    memset(buf, 0, len);
    return true;
}

static bool dev_write(STBTulsaBoard *b, uint32_t a, const void *buf,
                      unsigned len)
{
    uint32_t v = ld_le(buf, len);

    if (is_sti(a)) {
        trace_stb_board_sti_access("wr", a, v, b->core.ip);
    }

    if (sti_overlaps(b, a, len)) {
        for (unsigned i = 0; i < len; i++) {
            if (sti_is_modelled_b(b, a + i)) {
                sti_write_byte(b, a + i, ((const uint8_t *)buf)[i]);
            }
        }
        stb_board_sti_eval(b);
        return true;
    }
    if (sel11_write(b, a, v)) {
        return true;
    }
    dev_note(b, a, true, v);
    return true;
}

/*
 * The compressed-data ports (section 130.4): 0xfe000000 | (audio << 19) |
 * (32-bit port << 18), write-only FIFOs whose address never increments.
 * Mapped as plain memory the whole elementary stream disappeared into a
 * page nobody read, which is why the stream path once looked dead.
 *
 * The dump files are opened once per device lifetime and kept across core
 * restarts (InitBoard restarts the core on every service bounce), so a
 * restart appends rather than truncating what was captured.
 */
static void cd_write(STBTulsaBoard *b, uint32_t a, const void *buf,
                     unsigned len)
{
    unsigned which = (a & 0x00080000u) ? 1 : 0;      /* bit 19: audio */

    sti_cd_write(&b->sti, which, buf, len);
    stb_board_sti_eval(b);
    b->cd_bytes[which] += len;
    if (b->cd_out && *b->cd_out && !b->cd_fp[which] && !b->cd_failed[which]) {
        g_autofree char *path = g_strdup_printf("%s.%s", b->cd_out,
                                                which ? "audio" : "video");
        b->cd_fp[which] = fopen(path, "wb");
        if (!b->cd_fp[which]) {
            qemu_log_mask(LOG_GUEST_ERROR, "stb-tulsa: cd-out: cannot open "
                          "%s: %s; that stream is not dumped\n", path,
                          strerror(errno));
            b->cd_failed[which] = true;
        }
    }
    if (b->cd_fp[which] && fwrite(buf, 1, len, b->cd_fp[which]) != len) {
        qemu_log_mask(LOG_GUEST_ERROR, "stb-tulsa: cd-out: write failed "
                      "(%s stream); dump stopped\n", which ? "audio" : "video");
        fclose(b->cd_fp[which]);
        b->cd_fp[which] = NULL;
        b->cd_failed[which] = true;
    }
}

/* ================================================================== *
 * The core's memory callbacks
 * ================================================================== */

static bool in(uint32_t a, unsigned len, uint32_t base, uint32_t size)
{
    return a - base < size && (uint64_t)(a - base) + len <= size;
}

static bool stb_board_read_map(void *opaque, uint32_t a, void *buf,
                               unsigned len)
{
    STBTulsaBoard *b = opaque;
    STBTulsaATU *s = ATU(b);

    if (in(a, len, IDLE_ADDR, sizeof(b->idle))) {
        memcpy(buf, b->idle + (a - IDLE_ADDR), len);
        return true;
    }
    if (in(a, len, STB_I960_DRAM_BASE, s->dram_size)) {
        memcpy(buf, s->dram + (a - STB_I960_DRAM_BASE), len);
        return true;
    }
    if (in(a, len, 0, STB_BRD_LOWMEM_SIZE)) {
        memcpy(buf, b->lowmem + a, len);
        return true;
    }
    if (in(a, len, DESC_BASE, STB_BRD_DESC_SIZE)) {
        memcpy(buf, b->desc + (a - DESC_BASE), len);
        return true;
    }
    if (in(a, len, DESC2_BASE, STB_BRD_DESC2_SIZE)) {
        memcpy(buf, b->desc2 + (a - DESC2_BASE), len);
        return true;
    }
    if (in(a, len, STB_BRD_PMMR_BASE, STB_BRD_PMMR_SIZE)) {
        return pmmr_read(b, a, buf, len);
    }
    if (in(a, len, STB_BRD_TMR_BASE, STB_BRD_TMR_SIZE)) {
        uint32_t *r = len == 4 ? tmr_reg(b, a) : NULL;
        if (!r) {
            return false;
        }
        if (b->running) {
            stb_board_timers_settle(b, stb_board_insn_ns(b));
        }
        st_le(buf, 4, *r);
        return true;
    }
    if (in(a, len, STB_BRD_MMR_BASE, STB_BRD_MMR_SIZE)) {
        uint32_t *r = len == 4 ? mmr_reg(b, a - STB_BRD_MMR_BASE) : NULL;
        if (r) {
            st_le(buf, 4, *r);
        } else {
            memcpy(buf, b->mmr + (a - STB_BRD_MMR_BASE), len);
        }
        return true;
    }
    if (in(a, len, STB_BRD_DEV_BASE, STB_BRD_DEV_SIZE)) {
        return dev_read(b, a, buf, len);
    }
    /* The CD ports are write-only; everything else is unmapped: refuse. */
    return false;
}

static bool stb_board_write_map(void *opaque, uint32_t a, const void *buf,
                                unsigned len)
{
    STBTulsaBoard *b = opaque;
    STBTulsaATU *s = ATU(b);

    if (in(a, len, IDLE_ADDR, sizeof(b->idle))) {
        memcpy(b->idle + (a - IDLE_ADDR), buf, len);
        return true;
    }
    if (in(a, len, STB_I960_DRAM_BASE, s->dram_size)) {
        memcpy(s->dram + (a - STB_I960_DRAM_BASE), buf, len);
        if (b->watch && b->watch - a < len) {
            /* i960-watch: an instrument, one DRAM address */
            trace_stb_board_watch(a, len, ld_le(buf, len), b->core.ip);
        }
        return true;
    }
    if (in(a, len, 0, STB_BRD_LOWMEM_SIZE)) {
        memcpy(b->lowmem + a, buf, len);
        return true;
    }
    if (in(a, len, DESC_BASE, STB_BRD_DESC_SIZE)) {
        memcpy(b->desc + (a - DESC_BASE), buf, len);
        return true;
    }
    if (in(a, len, DESC2_BASE, STB_BRD_DESC2_SIZE)) {
        memcpy(b->desc2 + (a - DESC2_BASE), buf, len);
        return true;
    }
    if (in(a, len, STB_BRD_PMMR_BASE, STB_BRD_PMMR_SIZE)) {
        return pmmr_write(b, a, buf, len);
    }
    if (in(a, len, STB_BRD_TMR_BASE, STB_BRD_TMR_SIZE)) {
        uint32_t *r = len == 4 ? tmr_reg(b, a) : NULL;
        if (!r) {
            return false;
        }
        if (b->running) {
            stb_board_timers_settle(b, stb_board_insn_ns(b));
        }
        *r = ld_le(buf, 4);
        if (b->running) {
            stb_board_next_event(b);
        }
        return true;
    }
    if (in(a, len, STB_BRD_MMR_BASE, STB_BRD_MMR_SIZE)) {
        uint32_t *r = len == 4 ? mmr_reg(b, a - STB_BRD_MMR_BASE) : NULL;
        if (r) {
            *r = ld_le(buf, 4);
        } else {
            memcpy(b->mmr + (a - STB_BRD_MMR_BASE), buf, len);
        }
        return true;
    }
    if (in(a, len, STB_BRD_DEV_BASE, STB_BRD_DEV_SIZE)) {
        return dev_write(b, a, buf, len);
    }
    if (in(a, len, STB_BRD_CD_BASE, STB_BRD_CD_SIZE)) {
        cd_write(b, a, buf, len);
        return true;
    }
    return false;
}

/* True if [a, a+len) lies in no region the board decodes at all. */
static bool stb_board_unmapped(STBTulsaBoard *b, uint32_t a, unsigned len)
{
    STBTulsaATU *s = ATU(b);

    return !in(a, len, IDLE_ADDR, sizeof(b->idle)) &&
           !in(a, len, STB_I960_DRAM_BASE, s->dram_size) &&
           !in(a, len, 0, STB_BRD_LOWMEM_SIZE) &&
           !in(a, len, DESC_BASE, STB_BRD_DESC_SIZE) &&
           !in(a, len, DESC2_BASE, STB_BRD_DESC2_SIZE) &&
           !in(a, len, STB_BRD_PMMR_BASE, STB_BRD_PMMR_SIZE) &&
           !in(a, len, STB_BRD_TMR_BASE, STB_BRD_TMR_SIZE) &&
           !in(a, len, STB_BRD_MMR_BASE, STB_BRD_MMR_SIZE) &&
           !in(a, len, STB_BRD_DEV_BASE, STB_BRD_DEV_SIZE) &&
           !in(a, len, STB_BRD_CD_BASE, STB_BRD_CD_SIZE);
}

/* LOG_GUEST_ERROR once per distinct address (bounded). */
static void stb_board_unmapped_log(STBTulsaBoard *b, const char *what,
                                   uint32_t a, unsigned len)
{
    for (unsigned i = 0; i < b->unmapped_n; i++) {
        if (b->unmapped_seen[i] == a) {
            return;
        }
    }
    if (b->unmapped_n < ARRAY_SIZE(b->unmapped_seen)) {
        b->unmapped_seen[b->unmapped_n++] = a;
    } else {
        return;
    }
    qemu_log_mask(LOG_GUEST_ERROR, "stb-tulsa: i960 %s unmapped local "
                  "address 0x%08x x%u (ip 0x%08x)\n", what, a, len,
                  b->core.ip);
}

/*
 * Accesses the board does not satisfy, all counted in i960-refused and
 * traced by stb_board_refused (address, size, ip, outcome):
 *
 * - A data read of an address in no decoded region is ANSWERED WITH 0.
 *   Model choice (TULSA.md section 175): a real local bus returns
 *   something undefined there; the firmware's only such read, the
 *   self-test's free of its own code address (0xa02eabac reads
 *   0x0a000014), then fails Nucleus's pool-id check and returns -15
 *   instead of halting the core.
 * - A write to such an address is dropped.
 * - Everything else stays a refusal and halts the core: instruction
 *   fetches (a read at the current ip or ip+4), and accesses a modelled
 *   region rejects (wrong size, a read of the write-only CD ports), so
 *   model gaps stay loud.
 */
static bool stb_board_read(void *opaque, uint32_t a, void *buf, unsigned len)
{
    STBTulsaBoard *b = opaque;
    bool fetch = a == b->core.ip || a == b->core.ip + 4;

    if (stb_board_read_map(opaque, a, buf, len)) {
        return true;
    }
    b->refused++;
    if (!fetch && stb_board_unmapped(b, a, len)) {
        memset(buf, 0, len);
        trace_stb_board_refused("rd", a, len, b->core.ip, "answered 0");
        stb_board_unmapped_log(b, "read (answered 0) of", a, len);
        return true;
    }
    trace_stb_board_refused("rd", a, len, b->core.ip, "refused");
    return false;
}

static bool stb_board_write(void *opaque, uint32_t a, const void *buf,
                            unsigned len)
{
    STBTulsaBoard *b = opaque;

    if (stb_board_write_map(opaque, a, buf, len)) {
        return true;
    }
    b->refused++;
    if (stb_board_unmapped(b, a, len)) {
        trace_stb_board_refused("wr", a, len, b->core.ip, "dropped");
        stb_board_unmapped_log(b, "write (dropped) to", a, len);
        return true;
    }
    trace_stb_board_refused("wr", a, len, b->core.ip, "refused");
    return false;
}

/*
 * Board ROM services.  Only four `calls` sites exist (indices 243, 245, 246,
 * 249) and over a 400M-instruction soak only 245 fires, once (section
 * 132.4).  245 returns the board descriptor in g0; the others succeed.  Any
 * other index is refused, and the core halts naming it - which is correct,
 * because the firmware would otherwise run on with a result it never got.
 */
static bool stb_board_syscall(void *opaque, I960Core *c, unsigned index)
{
    trace_stb_board_syscall(index, c->ip);
    switch (index) {
    case 245:
        c->reg[I960_G0] = DESC_BASE;
        return true;
    case 243:
    case 246:
    case 249:
        return true;
    default:
        return false;
    }
}

/* ================================================================== *
 * Stepping
 * ================================================================== */

/*
 * One slice: the instruction budget for the virtual time elapsed since the
 * last one.  Split so the board thread can run it in chunks and let the
 * MU in between: begin (returns the budget), steps (false once the core
 * stopped), end.  Called with b->lock held.
 */
static uint64_t stb_board_slice_begin(STBTulsaBoard *b, int64_t now,
                                      int64_t elapsed)
{
    if (elapsed > SLICE_CAP) {
        /* Fell far behind: drop the backlog rather than run a burst. */
        b->last_ns = now - SLICE_CAP;
        b->timer_ns = MAX(b->timer_ns, b->last_ns);
        elapsed = SLICE_CAP;
    }
    b->slices++;
    b->slice_ic0 = b->core.icount;
    stb_board_timers_settle(b, b->last_ns);
    return muldiv64(elapsed, (uint64_t)b->mips * 1000000,
                    NANOSECONDS_PER_SECOND);
}

/*
 * Section 200: the Apr 2000 firmware spends ~97% of its time in Nucleus's
 * scheduler idle loop (ref/i960.md, section 172):
 *
 *   a02e9718  ld       0xa033cc24, g0      HISR list head
 *   a02e9720  cmpobne  0, g0, 0xa02e9730
 *   a02e9724  ld       0xa033cc30, g0      ready-task list head
 *   a02e972c  cmpobe   0, g0, 0xa02e9718
 *
 * Only an interrupt can make either head non-zero, and interrupts are
 * taken only between instructions here, so while both are zero and nothing
 * is pending the next N iterations are pure time: g0 = 0, cc = equal, ip
 * back at the head.  Account whole iterations up to the next timer event
 * (or the end of the chunk, where a host access may land) without stepping
 * them.  The instruction words are checked, so another firmware build just
 * runs normally.
 */
#define FW_IDLE_HEAD   0xa02e9718u
#define FW_IDLE_INSNS  4u

static bool stb_board_fw_idle(STBTulsaBoard *b)
{
    static const uint32_t code[6] = {
        0x90803000, 0xa033cc24, 0x35042010, 0x90803000, 0xa033cc30, 0x32043fec,
    };
    I960Core *c = &b->core;
    uint32_t w[6], h0 = 1, h1 = 1;

    if (!c->read(c->opaque, FW_IDLE_HEAD, w, sizeof(w))) {
        return false;
    }
    for (unsigned k = 0; k < 6; k++) {
        if (le32_to_cpu(w[k]) != code[k]) {
            return false;
        }
    }
    if (!c->read(c->opaque, 0xa033cc24u, &h0, 4) ||
        !c->read(c->opaque, 0xa033cc30u, &h1, 4)) {
        return false;
    }
    return h0 == 0 && h1 == 0;
}

static bool stb_board_slice_steps(STBTulsaBoard *b, uint64_t n)
{
    I960Core *c = &b->core;

    for (uint64_t i = 0; i < n; i++) {
        if (c->icount >= b->next_ic) {
            stb_board_timers_settle(b, stb_board_insn_ns(b));
        }
        if ((b->ipnd & b->imsk) && !stb_board_take_irq(b)) {
            return false;
        }
        if (b->idle_skip && c->ip == FW_IDLE_HEAD && !(b->ipnd & b->imsk) &&
            stb_board_fw_idle(b)) {
            uint64_t room = n - i;
            uint64_t to_evt = b->next_ic > c->icount ? b->next_ic - c->icount
                                                     : 0;
            uint64_t k = MIN(room, to_evt) / FW_IDLE_INSNS;

            if (k) {
                k *= FW_IDLE_INSNS;
                c->icount += k;
                c->reg[I960_G0] = 0;
                c->ac = (c->ac & ~(uint32_t)I960_CC_MASK) | I960_CC_EQUAL;
                b->idle_skipped += k;
                i += k - 1;
                continue;
            }
        }
        if (!i960_step(c)) {
            stb_board_halt(b, c->halt_reason ? c->halt_reason : "stopped");
            return false;
        }
    }
    return true;
}

static void stb_board_slice_end(STBTulsaBoard *b, int64_t now)
{
    b->last_ns = now;
    stb_board_timers_settle(b, now);
}

/* The qtest (synchronous) path: a main-loop timer, BQL held. */
static void stb_board_slice(void *opaque)
{
    STBTulsaBoard *b = opaque;
    int64_t h0 = get_clock();
    int64_t now;

    qemu_mutex_lock(&b->lock);
    now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    if (b->running && !b->halted &&
        stb_board_slice_steps(b, stb_board_slice_begin(b, now,
                                                       now - b->last_ns))) {
        stb_board_slice_end(b, now);
        timer_mod(b->slice_timer, now + SLICE_NS);
    }
    qemu_mutex_unlock(&b->lock);
    qatomic_add(&b->prof_slice_ns, get_clock() - h0);
}

/*
 * The board thread (real accelerators).  It holds b->lock only while it
 * steps, in chunks of STB_BRD_CHUNK instructions, and yields between them
 * so a vCPU's MU access waits microseconds, not a slice.  When it is ahead
 * of the virtual clock, or the VM is stopped (the clock is frozen), or the
 * core is not running, it sleeps on b->cond.  It never takes the BQL.
 */
#define STB_BRD_CHUNK 4096

static void *stb_board_thread(void *opaque)
{
    STBTulsaBoard *b = opaque;

    rcu_register_thread();
    qemu_mutex_lock(&b->lock);
    while (!b->thread_quit) {
        int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        int64_t elapsed = now - b->last_ns;
        uint64_t left, gen;
        int64_t h0;

        if (!b->running || b->halted) {
            qemu_cond_timedwait(&b->cond, &b->lock, 20);
            continue;
        }
        if (elapsed < SLICE_NS) {
            qemu_cond_timedwait(&b->cond, &b->lock,
                                MAX(1, (SLICE_NS - elapsed) / SCALE_MS));
            continue;
        }
        h0 = get_clock();
        gen = b->gen;
        left = stb_board_slice_begin(b, now, elapsed);
        while (left) {
            uint64_t n = MIN(left, STB_BRD_CHUNK);

            if (!stb_board_slice_steps(b, n)) {
                break;
            }
            left -= n;
            if (left) {
                qemu_mutex_unlock(&b->lock);
                g_thread_yield();
                qemu_mutex_lock(&b->lock);
                if (b->gen != gen || !b->running || b->halted) {
                    break;          /* reset or stopped meanwhile */
                }
            }
        }
        if (!left && b->gen == gen && b->running && !b->halted) {
            stb_board_slice_end(b, now);
        }
        qatomic_add(&b->prof_slice_ns, get_clock() - h0);
    }
    qemu_mutex_unlock(&b->lock);
    rcu_unregister_thread();
    return NULL;
}

static void stb_board_clear(STBTulsaBoard *b)
{
    memset(b->lowmem, 0, sizeof(b->lowmem));
    memset(b->desc, 0, sizeof(b->desc));
    memset(b->desc2, 0, sizeof(b->desc2));
    memset(b->pmmr, 0, sizeof(b->pmmr));
    memset(b->pmmr_seen, 0, sizeof(b->pmmr_seen));
    memset(b->mmr, 0, sizeof(b->mmr));
    memset(b->idle, 0, sizeof(b->idle));
    memset(b->trr, 0, sizeof(b->trr));
    memset(b->tcr, 0, sizeof(b->tcr));
    memset(b->tmr, 0, sizeof(b->tmr));
    memset(b->psc, 0, sizeof(b->psc));
    memset(b->expiries, 0, sizeof(b->expiries));
    memset(b->delivered, 0, sizeof(b->delivered));
    b->ipnd = b->imsk = 0;
    memset(b->imap, 0, sizeof(b->imap));
    memset(&b->i2c, 0, sizeof(b->i2c));
    i2c_seed(b);
    memset(b->dev_seen, 0, sizeof(b->dev_seen));
    memset(b->dev_seen_addr, 0, sizeof(b->dev_seen_addr));
    b->dev_seen_n = b->dev_traces = 0;
    sti_reset(&b->sti);
    memset(b->s11_lut, 0, sizeof(b->s11_lut));
    memset(b->s11_reg, 0, sizeof(b->s11_reg));
    b->s11_ctl = 0;
    b->s11_pos = b->s11_idx = 0;
    memset(b->cd_bytes, 0, sizeof(b->cd_bytes));
    b->refused = 0;
    b->unmapped_n = 0;
    /* cd_fp stays open across restarts; closed in stb_board_finalize. */
    b->tick_frac = 0;
    b->field_frac = 0;
    b->fields = 0;
    b->slices = 0;
}

void stb_board_reset(STBTulsaBoard *b)
{
    if (b->slice_timer) {
        timer_del(b->slice_timer);
    }
    if (b->running) {
        trace_stb_board_reset(b->core.icount);
    }
    b->running = false;
    b->halted = false;
    b->entry = 0;
    b->gen++;
    memset(&b->core, 0, sizeof(b->core));
    stb_board_clear(b);
}

void stb_board_start(STBTulsaBoard *b, uint32_t entry)
{
    STBTulsaATU *s = ATU(b);
    I960Core *c = &b->core;
    /* b . */
    static const uint8_t idle[4] = { 0x00, 0x00, 0x00, 0x08 };
    uint8_t z[64];

    stb_board_reset(b);

    c->read = stb_board_read;
    c->write = stb_board_write;
    c->syscall = stb_board_syscall;
    c->opaque = b;
    c->intbase = DESC2_BASE;
    c->isp = ISTACK;
    c->irq_enabled = true;
    i960_reset(c, entry);

    /* [DESC + 0x10] is a pointer; point it at the second block. */
    stl_le_p(b->desc + 0x10, DESC2_BASE);

    /*
     * The real core takes FP and SP from the initial memory image the board
     * ROM points it at.  Nothing here has set one up, so plant a stack
     * somewhere writable; if the firmware cares about the exact value, it
     * will say so by faulting.
     */
    c->reg[I960_FP] = BOTTOM_FP;
    c->reg[I960_SP] = BOTTOM_FP + 0x40;
    /*
     * A sentinel frame beneath the entry point.  The firmware is reached
     * from the board ROM, which leaves a real frame chain below it, and the
     * firmware unwinds into that chain - it enters its kernel by branch, not
     * call, so it rets more often than it calls.  Without something here
     * those rets read uninitialised memory.
     *
     * The ROM calls the firmware's init, init brings the system up and
     * returns, and from then on a Nucleus system runs entirely off the timer
     * tick.  So the bottom frame needs somewhere real to return TO: the idle
     * loop.  Returning into nothing made the harness run end exactly where
     * the real board would start working.  Same words as run.c main():
     * r0 = BOTTOM_FP, r1 = BOTTOM_FP + 0x40, r2 (RIP) = IDLE_ADDR.
     */
    memcpy(b->idle, idle, sizeof(idle));
    memset(z, 0, sizeof(z));
    stl_le_p(z + 0, BOTTOM_FP);
    stl_le_p(z + 4, BOTTOM_FP + 0x40);
    stl_le_p(z + 8, IDLE_ADDR);
    if (BOTTOM_FP - STB_I960_DRAM_BASE + sizeof(z) <= s->dram_size) {
        memcpy(s->dram + (BOTTOM_FP - STB_I960_DRAM_BASE), z, sizeof(z));
    }

    b->entry = entry;
    b->running = true;
    b->last_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    b->timer_ns = b->last_ns;
    b->slice_ic0 = 0;
    trace_stb_board_start(entry, b->timer_hz, b->mips);
    if (b->threaded) {
        qemu_cond_signal(&b->cond);     /* the board thread picks it up */
    } else {
        timer_mod(b->slice_timer, b->last_ns + SLICE_NS);
    }
}

/*
 * The call chain, innermost first: the current ip, then each caller's
 * return address.  The core's register cache is write-through, so every
 * caller's save area is in memory: PFP at [fp+0], RIP at [fp+8].  An
 * instrument for "where is it stuck" that costs nothing until asked.
 */
/*
 * A host BAR access under lle=on, at i960 local address `local` (window base
 * + BAR offset).  The host sees the same map the i960 does: DRAM, and the
 * device window through the same dev_read/dev_write (so a host read of a
 * status register clears it, as on the board).  Anything else is refused:
 * the caller logs it and reads 0.  The MU registers never reach here; they
 * are the overlay at BAR +0x00..+0x3f.
 */
bool stb_board_host_access(STBTulsaBoard *b, uint32_t local, void *buf,
                           unsigned len, bool write)
{
    STBTulsaATU *s = ATU(b);

    if (in(local, len, STB_I960_DRAM_BASE, s->dram_size)) {
        uint8_t *p = s->dram + (local - STB_I960_DRAM_BASE);

        if (write) {
            memcpy(p, buf, len);
        } else {
            memcpy(buf, p, len);
        }
        return true;
    }
    if (in(local, len, STB_BRD_DEV_BASE, STB_BRD_DEV_SIZE)) {
        return write ? dev_write(b, local, buf, len)
                     : dev_read(b, local, buf, len);
    }
    return false;
}

/*
 * Side-effect-free read for instruments: RAM ranges only (DRAM, low memory,
 * the descriptor blocks, the idle stub).  The core's own read callback must
 * not be used here, because a device-window read can clear status.
 */
static bool stb_board_peek(STBTulsaBoard *b, uint32_t a, void *buf,
                           unsigned len)
{
    STBTulsaATU *s = ATU(b);

    if (in(a, len, IDLE_ADDR, sizeof(b->idle))) {
        memcpy(buf, b->idle + (a - IDLE_ADDR), len);
    } else if (in(a, len, STB_I960_DRAM_BASE, s->dram_size)) {
        memcpy(buf, s->dram + (a - STB_I960_DRAM_BASE), len);
    } else if (in(a, len, 0, STB_BRD_LOWMEM_SIZE)) {
        memcpy(buf, b->lowmem + a, len);
    } else if (in(a, len, DESC_BASE, STB_BRD_DESC_SIZE)) {
        memcpy(buf, b->desc + (a - DESC_BASE), len);
    } else if (in(a, len, DESC2_BASE, STB_BRD_DESC2_SIZE)) {
        memcpy(buf, b->desc2 + (a - DESC2_BASE), len);
    } else {
        return false;
    }
    return true;
}

char *stb_board_backtrace(STBTulsaBoard *b)
{
    I960Core *c = &b->core;
    GString *s = g_string_new(NULL);
    uint32_t pfp = c->reg[I960_R0] & ~0xfu;

    g_string_append_printf(s, "pc %08x ac %08x tcr %08x/%08x tmr %x/%x "
                           "ipnd %08x imsk %08x g:", c->pc, c->ac,
                           b->tcr[0], b->tcr[1], b->tmr[0], b->tmr[1],
                           b->ipnd, b->imsk);
    for (int i = 0; i < 16; i++) {
        g_string_append_printf(s, " %08x", c->reg[I960_G0 + i]);
    }
    g_string_append_printf(s, " | sti mask %02x%02x/%02x status %02x%02x/%02x",
                           b->sti.mask[0], b->sti.mask[1], b->sti.mask[2],
                           b->sti.status[0], b->sti.status[1],
                           b->sti.status[2]);
    g_string_append_printf(s, " | ip %08x fp %08x", c->ip, c->reg[I960_FP]);
    for (int i = 0; i < 24 && pfp; i++) {
        uint8_t w[16];

        if (!stb_board_peek(b, pfp, w, sizeof(w))) {
            g_string_append_printf(s, " <not RAM %08x>", pfp);
            break;
        }
        g_string_append_printf(s, " <- %08x", ldl_le_p(w + 8));
        if ((ldl_le_p(w) & ~0xfu) == pfp) {
            break;
        }
        pfp = ldl_le_p(w) & ~0xfu;
    }
    return g_string_free(s, false);
}

void stb_board_init(STBTulsaBoard *b, STBTulsaATU *atu)
{
    b->atu = atu;
    b->timer_hz = atu->timer_hz ? atu->timer_hz : STB_BRD_TIMER_HZ_DEFAULT;
    b->mips = atu->i960_mips ? atu->i960_mips : STB_BRD_MIPS_DEFAULT;
    b->idle_skip = atu->i960_idle_skip;
    b->watch = atu->i960_watch;
    sti_init(&b->sti);
    b->sti.readback25 = atu->sti_readback;
    b->cd_out = g_strdup(atu->cd_out);
    b->slice_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, stb_board_slice, b);
    qemu_mutex_init(&b->lock);
    qemu_cond_init(&b->cond);
    stb_board_reset(b);
    /*
     * The core gets its own thread only under the i960 LLE with a real
     * accelerator; under qtest the slice timer keeps clock_step exact.
     */
    b->threaded = atu->lle &&
                  (atu->i960_thread == ON_OFF_AUTO_ON ||
                   (atu->i960_thread == ON_OFF_AUTO_AUTO && !qtest_enabled()));
    if (b->threaded) {
        qemu_thread_create(&b->thread, "stb-i960", stb_board_thread, b,
                           QEMU_THREAD_JOINABLE);
    }
}

void stb_board_finalize(STBTulsaBoard *b)
{
    if (b->threaded) {
        qemu_mutex_lock(&b->lock);
        b->thread_quit = true;
        qemu_cond_signal(&b->cond);
        qemu_mutex_unlock(&b->lock);
        qemu_thread_join(&b->thread);
        b->threaded = false;
    }
    stb_board_reset(b);
    if (b->slice_timer) {
        timer_free(b->slice_timer);
        b->slice_timer = NULL;
    }
    for (unsigned i = 0; i < 2; i++) {
        if (b->cd_fp[i]) {
            fclose(b->cd_fp[i]);
            b->cd_fp[i] = NULL;
        }
    }
    g_free(b->cd_out);
    b->cd_out = NULL;
    sti_free(&b->sti);
    qemu_cond_destroy(&b->cond);
    qemu_mutex_destroy(&b->lock);
}
