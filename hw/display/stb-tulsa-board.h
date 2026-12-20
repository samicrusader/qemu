/*
 * STB Tulsa: the i960RP's own side of the board, for lle=on.
 *
 * This is the i960's local address map and the board peripherals the
 * firmware (STBT960.hex) drives, ported from the instrumented harness
 * PrevueWork/hollywood_work/vm/i960/run.c without its instrumentation.
 * The core itself is stb-i960.c; this file owns one I960Core and answers
 * its memory and supervisor-call callbacks.
 *
 * The board DRAM is the ATU's s->dram - the same bytes the host sees
 * through the BAR - and the Messaging Unit registers are the ATU's own
 * register file, so nothing here duplicates host-visible state.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_DISPLAY_STB_TULSA_BOARD_H
#define HW_DISPLAY_STB_TULSA_BOARD_H

#include "qemu/timer.h"
#include "qemu/thread.h"
#include "stb-i960.h"
#include "stb-sti3520a.h"

struct STBTulsaATU;

/* i960 local address map (ref/i960.md section 4). */
#define STB_BRD_LOWMEM_SIZE   0x400u
#define STB_BRD_PMMR_BASE     0x00001000u
#define STB_BRD_PMMR_SIZE     0x00001000u
#define STB_BRD_DESC_BASE     0xb0000000u
#define STB_BRD_DESC_SIZE     0x00001000u
#define STB_BRD_DESC2_BASE    0xb0010000u
#define STB_BRD_DESC2_SIZE    0x00002000u
#define STB_BRD_IDLE_ADDR     0xb0020000u   /* idle-return stub, not DRAM */
/*
 * The smallest DRAM the board model can run in: the bottom frame
 * (0xa0200000) and the interrupt stack (0xa0210000) are planted in DRAM.
 */
#define STB_BRD_DRAM_MIN      0x00220000u
#define STB_BRD_DEV_BASE      0xe0000000u
#define STB_BRD_DEV_SIZE      0x01000000u
#define STB_BRD_CD_BASE       0xfe000000u
#define STB_BRD_CD_SIZE       0x00100000u
#define STB_BRD_TMR_BASE      0xff000300u
#define STB_BRD_TMR_SIZE      0x1cu      /* TRR0..TMR1, 0x300..0x31b */
#define STB_BRD_MMR_BASE      0xff008000u
#define STB_BRD_MMR_SIZE      0x00001000u

/* Default for the timer-hz property; see stb-tulsa-board.c. */
#define STB_BRD_TIMER_HZ_DEFAULT  33000000u  /* the 33 MHz i960 bus clock */
#define STB_BRD_MIPS_DEFAULT      25u

typedef struct STBTulsaBoard {
    struct STBTulsaATU *atu;
    I960Core    core;
    bool        running;        /* started by the host's IMR1 store       */
    bool        halted;         /* i960_step returned false               */
    uint32_t    entry;
    QEMUTimer  *slice_timer;
    int64_t     last_ns;        /* virtual time the last slice ran up to   */
    int64_t     timer_ns;       /* time the timers are settled to          */
    uint64_t    slice_ic0;      /* icount at the start of this slice       */
    uint64_t    next_ic;        /* icount at which a timer next expires    */
    uint64_t    tick_frac;      /* ns*hz remainder, so no tick is lost     */
    uint64_t    field_frac;     /* ns*60000 remainder of the field clock   */
    uint64_t    fields;         /* NTSC fields elapsed since start         */
    uint64_t    slices;
    /*
     * Threading (section 177).  `lock` guards the whole board and the
     * ATU's MU registers whenever the ATU is lle; lock order is BQL ->
     * lock, and nothing that holds `lock` takes the BQL.  With a real
     * accelerator the core runs on `thread`, paced on QEMU_CLOCK_VIRTUAL;
     * under qtest it stays on the slice timer so clock_step is exact.
     */
    QemuMutex   lock;
    QemuCond    cond;
    QemuThread  thread;
    bool        threaded;
    bool        thread_quit;
    uint64_t    gen;            /* bumped by reset: a slice in flight ends */

    /* Small RAMs. */
    uint8_t     lowmem[STB_BRD_LOWMEM_SIZE];
    uint8_t     desc[STB_BRD_DESC_SIZE];
    uint8_t     desc2[STB_BRD_DESC2_SIZE];
    uint8_t     pmmr[STB_BRD_PMMR_SIZE];       /* PMMR offsets not modelled */
    uint8_t     pmmr_seen[STB_BRD_PMMR_SIZE];  /* first-access trace        */
    uint8_t     mmr[STB_BRD_MMR_SIZE];         /* rest of 0xff008000's page */
    uint8_t     idle[16];                      /* idle-return stub          */

    /* Jx timers and interrupt controller. */
    uint32_t    trr[2], tcr[2], tmr[2];
    uint32_t    psc[2];                        /* prescaler remainders      */
    uint64_t    expiries[2];
    uint32_t    ipnd, imsk, imap[3];
    uint64_t    delivered[16];

    /* i960RP I2C unit (PMMR 0x1680). */
    struct {
        uint32_t icr, isr, idbr, iccr;
        uint8_t  addr;
        uint8_t  regs[128][512];
        uint16_t subaddr[128];
        uint8_t  addrbytes[128];
        uint64_t xfers;
    } i2c;

    /* Device window 0xe0000000: bounded first-access set (see dev_note). */
#define STB_BRD_DEV_SEEN_BITS  12
#define STB_BRD_DEV_SEEN       (1u << STB_BRD_DEV_SEEN_BITS)
#define STB_BRD_DEV_TRACE_MAX  1024
    uint8_t     dev_seen[STB_BRD_DEV_SEEN];       /* flags: 1 rd, 2 wr      */
    uint32_t    dev_seen_addr[STB_BRD_DEV_SEEN];
    unsigned    dev_seen_n, dev_traces;

    /* Selects 9 and 10: the STi3520A (stb-sti3520a.c). */
    STBSti      sti;

    /* Select 11, the mixer. */
    uint8_t     s11_lut[256], s11_reg[256], s11_ctl;
    unsigned    s11_pos, s11_idx;

    /* Compressed-data ports and the bit-buffer model. */
    uint64_t    cd_bytes[2];    /* video, audio */
    FILE       *cd_fp[2];       /* open for the device's lifetime          */
    bool        cd_failed[2];

    /* Properties, copied from the ATU at init. */
    uint32_t    timer_hz;
    uint32_t    mips;
    bool        idle_skip;      /* i960-idle-skip: fast-forward the Nucleus idle loop (s. 200) */
    uint64_t    idle_skipped;   /* instructions accounted without stepping */
    uint32_t    watch;          /* i960-watch: trace writes to this address */
    uint64_t    prof_slice_ns;  /* host ns inside stb_board_slice (BQL held) */
    uint64_t    refused;        /* i960 accesses not satisfied (incl. 0-reads) */
    uint32_t    unmapped_seen[32];  /* addresses already logged            */
    unsigned    unmapped_n;
    char       *cd_out;
} STBTulsaBoard;

void stb_board_init(STBTulsaBoard *b, struct STBTulsaATU *atu);
void stb_board_finalize(STBTulsaBoard *b);
/* Reset the core at `entry` and start stepping it. */
void stb_board_start(STBTulsaBoard *b, uint32_t entry);
/* Stop the core and clear all board-side state (ATU reset, EBCR bit 5). */
void stb_board_reset(STBTulsaBoard *b);
/*
 * The host changed an inbound MU register (IMR0, IDR, IISR, IIMR):
 * re-evaluate the MU's interrupt line to the i960.
 */
void stb_board_mu_changed(STBTulsaBoard *b);
/*
 * A host BAR access under lle=on at i960 local address `local`: DRAM or the
 * device window, as the i960 sees them.  False means unmapped (refuse).
 */
bool stb_board_host_access(STBTulsaBoard *b, uint32_t local, void *buf,
                           unsigned len, bool write);
/* Current ip and the caller chain, as text (g_free it). */
char *stb_board_backtrace(STBTulsaBoard *b);

#endif
