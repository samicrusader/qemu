/*
 * ESS ES1869 Plug and Play AudioDrive.
 *
 * An ISA PnP card (hw/isa/isapnp.c) with, after ESS's ES1869 data sheet
 * (SAM0023-121997) and its Appendix A PnP ROM:
 *   LDN 0  ESS0006  configuration device, 8 ports (100h-FF8h)
 *   LDN 1  ESS1869  audio: 16 ports (audio, mixer, FM, DSP), FM alias
 *                   (4, normally 388h), MPU-401 (2), one IRQ, two DMA
 *   LDN 2  ESS0005  joystick (PNPB02F), 1 port
 * The data sheet's example uses ESS0000/ESS0001 (ES1868 IDs); ESS's own
 * Windows INF calls the ES1869 control interface ESS0006, which is what is
 * used here. The CD-ROM, modem and general-purpose devices are not wired on
 * the boards modelled so far and are left out of the resource data.
 *
 * The ESS vendor bypass key on 279h (register 25h bits 6:5 pick one of four
 * keys), followed by the configuration address, activates the
 * configuration device without PnP isolation; ports +0/+1 of that device
 * then reach the PnP register file directly.
 *
 * Audio:
 * - The DSP: Sound Blaster Pro command set (compatibility mode: 8-bit and
 *   16-bit unsigned DMA, normal/auto-initialize/high-speed, the 40h/41h
 *   time constant, mixer 0Eh stereo with the right channel first for
 *   8-bit), C6h/C7h extended mode with the A0h-BFh controller registers
 *   (A1h rate, A4h/A5h two's complement transfer count, A8h mono/stereo,
 *   B1h/B2h IRQ/DRQ enables, B7h format, B8h direction/auto-init/run),
 *   C0h register read, D0h/D4h pause, D1h/D3h/D8h Audio 1 DAC enable.
 * - Audio 2: a second DAC run from mixer registers 70h-7Ah on the second
 *   DMA channel, with its own interrupt latch (7Ah bit 7, masked by bit 6).
 * - The ESS mixer with SB Pro register emulation, mixed in software into
 *   one 44.1 kHz stereo voice; each channel is resampled linearly from its
 *   own rate. DMA is paced by the virtual clock at the programmed rate,
 *   ahead of it by no more than the chip's FIFO (256 bytes for Audio 1 in
 *   extended mode, 64 otherwise), so block interrupts and the DMA position
 *   the driver reads come when they would on the chip; a ring between that
 *   timeline and the host's audio clock absorbs the difference.
 * - Recording returns silence at the programmed rate.
 * - MPU-401: reset (FFh) and enter-UART (3Fh) acknowledged with FEh in the
 *   receive buffer; its receive interrupt is mixer 64h bit 6 / config +6
 *   bit 3. Drivers' MPU-401 init waits for that FEh: the Windows Me ESS.SYS
 *   MPU miniport fails without it and disconnects the card's shared IRQ.
 *   In UART mode the data port is MIDI out and in on the "midi" chardev.
 * FM is ESFMu (hw/audio/esfmu, LGPL-2.1-or-later), clocked by the
 * virtual clock.
 *
 * Recording reads the audiodev input, silence where it has none.
 *
 * Compatibility mode plays Creative ADPCM; ESPCM is not documented.
 *
 * Not yet: ESPCM, hardware volume.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <math.h>
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "hw/isa/isa.h"
#include "hw/isa/isapnp.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "chardev/char-fe.h"
#include "hw/audio/model.h"
#include "qemu/audio.h"
#include "migration/vmstate.h"
#include "qom/object.h"
#include "system/memory.h"
#include "trace.h"
#include "esfmu/esfm.h"

#define TYPE_ES1869 "es1869"
OBJECT_DECLARE_SIMPLE_TYPE(ES1869State, ES1869)

enum {
    ES_LDN_CONFIG = 0,
    ES_LDN_AUDIO,
    ES_LDN_JOY,
    ES_NLDN,
};

#define ES_OUT_RATE     44100
#define ES_FM_RATE      49716   /* 14.31818 MHz / 288 */
#define ES_FM_RING      16384   /* stereo frames, a power of two */
#define ES_FM_IDLE_NS   (5 * NANOSECONDS_PER_SECOND)
#define ES_CAP_RING     8192    /* captured stereo frames, a power of two */
/*
 * ESFM waveforms are lopsided (half and absolute sines...), so the raw
 * chip output carries a DC level that jumps as notes start and stop. A
 * card's analog output is AC-coupled; a one-pole high-pass at about 7 Hz
 * stands in for the coupling capacitor (exp(-2 pi 7 / 49716)).
 */
#define ES_FM_HP_POLE   0.999116f
/*
 * Not ESFM_REV_ES1869_ES19XX_ESSSOLO: at commit 5b2324e its overflow
 * emulation (ESFM_overflow_clip_sample) maps every in-range negative
 * sample to +32767, and the chip list in its comment does not name the
 * ES1869 anyway. The older revision clips properly.
 */
#define ES_FM_REV       ESFM_REV_ES16XX_ES17XX_ES1868
#define ES_RING         65536   /* per channel, a power of two */
#define ES_PACE_NS      (NANOSECONDS_PER_SECOND / 1000)
#define ES_FIFO_SIZE    256     /* the chip's Audio 1 FIFO, for status */

typedef struct ESPortMap {
    MemoryRegion mr;
    uint16_t base;              /* 0 = not mapped */
} ESPortMap;

/* One DMA-fed DAC (or ADC) channel: Audio 1 or Audio 2. */
typedef struct ESChan {
    uint8_t ring[ES_RING];
    uint32_t rd, fill;
    bool running;               /* transfer enabled */
    bool paused;                /* D0h */
    bool autoinit;
    bool adc;                   /* record: DMA writes memory */
    bool bits16, is_signed, stereo, swap;  /* swap: right sample first */
    uint32_t rate;              /* frames per second */
    uint32_t block;             /* bytes per block (counter period) */
    uint32_t left;              /* bytes left in this block */
    uint32_t phase;             /* resampler position, 16.16 frames */
    int16_t prev[2], cur[2];
    int8_t dma;                 /* ISA channel, -1 none */
    bool dreq;
    bool primed;                /* enough buffered to start output */
    uint32_t lead;              /* FIFO depth: bytes DMA may run ahead */
    int64_t t0;                 /* virtual ns the pacing counts from */
    uint64_t x0;                /* bytes moved before t0 */
    uint64_t xfer;              /* bytes moved since the transfer began */
    int64_t paused_at;
    /* compressed DMA (compatibility mode): 0 = PCM, else 2/3/4 bits */
    uint8_t adpcm;
    bool adpcm_ref;             /* the next DMA byte seeds the predictor */
    uint8_t adpcm_sample;
    uint8_t adpcm_step;
} ESChan;

struct ES1869State {
    ISADevice parent_obj;

    ISAPnPCard pnp;

    ESPortMap cfg_io;
    ESPortMap audio_io;
    ESPortMap fm_io;
    ESPortMap mpu_io;
    ESPortMap joy_io;

    AudioBackend *audio_be;
    SWVoiceOut *voice;
    int16_t out_pend[2 * 512];  /* rendered, not yet taken */
    uint32_t out_pend_pos, out_pend_len;   /* bytes */

    /* ESFM, run on the virtual clock; see es_fm_catchup() */
    esfm_chip *fm;
    bool fm_on;                 /* generating samples */
    bool fm_primed;
    int64_t fm_t0;              /* virtual ns of sample 0 */
    uint64_t fm_done;           /* samples generated since fm_t0 */
    int64_t fm_last_io;
    uint64_t fm_quiet;          /* consecutive silent samples */
    int16_t fm_ring[ES_FM_RING][2];
    uint32_t fm_rd, fm_fill, fm_phase;
    int16_t fm_prev[2], fm_cur[2];
    float fm_hp_x[2], fm_hp_y[2];   /* output coupling high-pass */
    uint8_t fm_emu[0x200];      /* emulation-mode registers, for loadvm */
    uint8_t fm_native[0x800];   /* native-mode registers, filled at save */
    uint8_t fm_native_mode;

    CharFrontend midi;          /* MPU-401 UART: MIDI out and in */

    /* recording: host input at ES_OUT_RATE, resampled for the ADC channel */
    SWVoiceIn *voice_in;
    int16_t cap_ring[ES_CAP_RING][2];
    uint32_t cap_rd, cap_fill, cap_phase;
    int16_t cap_prev[2], cap_cur[2];
    uint8_t cap_stage[4];       /* one frame in the channel's format */
    uint8_t cap_stage_pos, cap_stage_len;
    qemu_irq irq;
    int irq_num;
    IsaDma *isa_dma[4];
    QEMUTimer *silence_timer;
    QEMUTimer *pace_timer;

    /* configuration device */
    uint8_t cfg_index;
    uint8_t irq_mask;

    /* ESS bypass key on the PnP ADDRESS port */
    uint8_t bkey_pos;           /* 0..31 key bytes, 32/33 address bytes */
    uint8_t bkey_addr_lo;

    /* DSP */
    uint8_t reset_state;        /* reset bit written, waiting for 0 */
    uint8_t out_fifo[16];
    uint8_t out_len;
    uint8_t out_pos;
    uint8_t cmd;
    uint8_t cmd_need;
    uint8_t cmd_have;
    uint8_t cmd_args[4];
    bool extended;
    bool speaker;               /* Audio 1 DAC input to the mixer */
    uint8_t ctl[32];            /* controller registers A0h-BFh */
    uint8_t tconst;             /* compatibility mode time constant */
    bool tconst_15;             /* 41h: 1.5 MHz base */
    uint16_t blksize;           /* 48h: block size - 1 */
    uint8_t gain;               /* DCh/DDh */
    uint8_t test_reg;           /* E4h/E8h */
    uint8_t pm_gpo;             /* CEh/CFh */
    uint8_t power;              /* Audio_Base+7h */
    bool a1_irq_compat;         /* +Ch bit 2 */
    bool a1_irq_ext;            /* +Ch bit 0 */

    /* mixer */
    uint8_t mixer_index;
    uint8_t mixer_id_pos;
    uint8_t mixer[256];

    ESChan a1, a2;

    /* MPU-401 (UART mode only, like the chip) */
    uint8_t mpu_rx[16];
    uint8_t mpu_rx_len;
    uint8_t mpu_rx_pos;
    bool mpu_uart;


    /* properties */
    uint8_t e7_version;         /* low nibble of DSP E7h's second byte */
};

/* Vendor card-level registers loaded from the ROM header (20h-26h) */
static const uint8_t es_header[8] = {
    0xa5,           /* PNPOK */
    0x59,           /* 20h: IRQB 5, IRQA 9 */
    0xa7,           /* 21h: IRQD 10, IRQC 7 */
    0xcb,           /* 22h: IRQF 12, IRQE 11 */
    0x10,           /* 23h: DRQB 1, DRQA 0 */
    0x53,           /* 24h: DRQD 5, DRQC 3 */
    0x00,           /* 25h: card, no GP/modem/CD-ROM, MPU-401 in LDN 1 */
    0x0c,           /* 26h: audio 1 and audio 2 DMA masks */
};

static const uint8_t es_bypass_key0[32] = {
    0x66, 0xa1, 0xc2, 0xf1, 0xea, 0xe7, 0x71, 0xaa,
    0xc7, 0x63, 0x33, 0x1b, 0x0d, 0x96, 0xdb, 0x6d,
    0xa4, 0x50, 0x28, 0x16, 0x9b, 0x4d, 0xb6, 0xc9,
    0xf4, 0x78, 0x3e, 0x8d, 0xd6, 0xfb, 0x7f, 0x3d,
};

/*
 * Resource data after the 9-byte serial identifier: the data sheet's
 * Appendix A, with the IDs above, the CD-ROM device dropped and its typo
 * (002H for 02AH in audio configuration 3) fixed.
 */
static const uint8_t es_resources[] = {
    0x0a, 0x10, 0x10,                               /* PnP 1.0, ver 1.0 */
    0x82, 0x23, 0x00,                               /* ANSI identifier */
    'E', 'S', 'S', ' ', 'E', 'S', '1', '8', '6', '9', ' ',
    'P', 'l', 'u', 'g', ' ', 'a', 'n', 'd', ' ', 'P', 'l', 'a', 'y', ' ',
    'A', 'u', 'd', 'i', 'o', 'D', 'r', 'i', 'v', 'e',

    /* LDN 0: configuration ports, 8 at any multiple of 8 in 800h-FF8h */
    0x15, 0x16, 0x73, 0x00, 0x06, 0x00,             /* ESS0006 */
    0x47, 0x01, 0x00, 0x08, 0xf8, 0x0f, 0x08, 0x08,

    /* LDN 1: audio, FM, MPU-401 */
    0x15, 0x16, 0x73, 0x18, 0x69, 0x00,             /* ESS1869 */
    0x31, 0x00,
    0x2a, 0x02, 0x08,                               /* DMA 1 */
    0x2a, 0x09, 0x08,                               /* DMA 0, 3 */
    0x22, 0x20, 0x00,                               /* IRQ 5 */
    0x47, 0x01, 0x20, 0x02, 0x20, 0x02, 0x00, 0x10, /* 220h, 16 */
    0x47, 0x01, 0x88, 0x03, 0x88, 0x03, 0x00, 0x04, /* 388h, 4 */
    0x47, 0x01, 0x30, 0x03, 0x30, 0x03, 0x00, 0x02, /* 330h, 2 */
    0x31, 0x01,
    0x2a, 0x02, 0x08,
    0x2a, 0x09, 0x08,
    0x22, 0xa0, 0x06,                               /* IRQ 5, 7, 9, 10 */
    0x47, 0x01, 0x20, 0x02, 0x40, 0x02, 0x20, 0x10, /* 220h/240h */
    0x47, 0x01, 0x88, 0x03, 0x88, 0x03, 0x00, 0x04,
    0x47, 0x01, 0x00, 0x03, 0x30, 0x03, 0x30, 0x02, /* 300h/330h */
    0x31, 0x01,
    0x2a, 0x0b, 0x08,                               /* DMA 0, 1, 3 */
    0x2a, 0x0b, 0x08,
    0x22, 0xa0, 0x1e,                               /* IRQ 5,7,9,10,11,12 */
    0x47, 0x01, 0x20, 0x02, 0x80, 0x02, 0x20, 0x10, /* 220h-280h */
    0x47, 0x01, 0x88, 0x03, 0x88, 0x03, 0x00, 0x04,
    0x47, 0x01, 0x00, 0x03, 0x30, 0x03, 0x30, 0x02,
    0x31, 0x01,
    0x2a, 0x0b, 0x08,
    0x2a, 0x0b, 0x08,
    0x22, 0xa0, 0x1e,
    0x47, 0x01, 0x20, 0x02, 0x80, 0x02, 0x20, 0x10,
    0x47, 0x01, 0x88, 0x03, 0x88, 0x03, 0x00, 0x04,
    0x47, 0x01, 0x00, 0x08, 0xfe, 0x0f, 0x02, 0x02, /* MPU 800h-FFEh */
    0x31, 0x02,
    0x2a, 0x0b, 0x08,
    0x2a, 0x0b, 0x08,
    0x22, 0xa0, 0x1e,
    0x47, 0x01, 0x20, 0x02, 0x80, 0x02, 0x20, 0x10,
    0x47, 0x01, 0x00, 0x08, 0xfc, 0x0f, 0x04, 0x04, /* FM 800h-FFCh */
    0x47, 0x01, 0x00, 0x08, 0xfe, 0x0f, 0x02, 0x02,
    0x38,

    /* LDN 2: joystick at 201h (Win95 joystick.vxd: 200h-20Fh only) */
    0x15, 0x16, 0x73, 0x00, 0x05, 0x00,             /* ESS0005 */
    0x31, 0x00,
    0x47, 0x01, 0x01, 0x02, 0x01, 0x02, 0x00, 0x01,
    0x31, 0x01,
    0x47, 0x01, 0x00, 0x02, 0x0f, 0x02, 0x01, 0x01,
    0x38,
    0x1c, 0x41, 0xd0, 0xb0, 0x2f,                   /* PNPB02F */

    0x79, 0x00,                                     /* end, checksum ok */
};

/* ---- IRQ ----------------------------------------------------------- */

static uint8_t es_irq_status(ES1869State *s)
{
    uint8_t st = 0;

    if (s->a1_irq_compat || s->a1_irq_ext) {
        st |= 0x01;
    }
    if ((s->mixer[0x7a] & 0xc0) == 0xc0) {
        st |= 0x02;
    }
    if (s->mpu_rx_pos < s->mpu_rx_len && (s->mixer[0x64] & 0x40)) {
        st |= 0x08;
    }
    return st;
}

static void es_update_irq(ES1869State *s)
{
    bool level = es_irq_status(s) & s->irq_mask;

    if (s->irq) {
        qemu_set_irq(s->irq, level);
    }
}

/* ---- port, IRQ and DMA mapping ----------------------------------------- */

static void es_map(ES1869State *s, ESPortMap *m, uint16_t base)
{
    MemoryRegion *io = isa_address_space_io(ISA_DEVICE(s));

    if (m->base == base) {
        return;
    }
    if (m->base) {
        memory_region_del_subregion(io, &m->mr);
    }
    m->base = base;
    if (base) {
        memory_region_add_subregion_overlap(io, base, &m->mr, 1);
    }
}

static int es_dma_handler(void *opaque, int nchan, int pos, int len);

static void es_chan_set_dreq(ES1869State *s, ESChan *c, bool on)
{
    IsaDmaClass *k;

    if (c->dma < 0 || !s->isa_dma[c->dma] || c->dreq == on) {
        c->dreq = on;
        return;
    }
    k = ISADMA_GET_CLASS(s->isa_dma[c->dma]);
    if (on) {
        k->hold_DREQ(s->isa_dma[c->dma], c->dma);
    } else {
        k->release_DREQ(s->isa_dma[c->dma], c->dma);
    }
    c->dreq = on;
}

static void es_chan_set_dma(ES1869State *s, ESChan *c, uint8_t ch)
{
    int8_t n = (ch < 4) ? ch : -1;
    ISABus *bus = isa_bus_from_device(ISA_DEVICE(s));

    if (c->dma == n) {
        return;
    }
    es_chan_set_dreq(s, c, false);
    c->dma = n;
    if (n >= 0) {
        if (!s->isa_dma[n]) {
            s->isa_dma[n] = isa_bus_get_dma(bus, n);
        }
        if (s->isa_dma[n]) {
            ISADMA_GET_CLASS(s->isa_dma[n])->register_channel(
                s->isa_dma[n], n, es_dma_handler, s);
        }
    }
}

static void es_remap(ES1869State *s, int ldn)
{
    ISAPnPCard *c = &s->pnp;
    bool on = isapnp_ldn_active(c, ldn);

    switch (ldn) {
    case ES_LDN_CONFIG:
        es_map(s, &s->cfg_io, on ? isapnp_ldn_io(c, ldn, 0x60) & 0xff8 : 0);
        break;
    case ES_LDN_AUDIO: {
        int irq = on ? isapnp_ldn_reg(c, ldn, 0x70) & 0x0f : 0;

        es_map(s, &s->audio_io, on ? isapnp_ldn_io(c, ldn, 0x60) & 0xff0 : 0);
        es_map(s, &s->fm_io, on ? isapnp_ldn_io(c, ldn, 0x62) & 0xffc : 0);
        es_map(s, &s->mpu_io, on ? isapnp_ldn_io(c, ldn, 0x64) & 0xffe : 0);
        if (irq != s->irq_num) {
            if (s->irq) {
                qemu_set_irq(s->irq, 0);
            }
            s->irq_num = irq;
            s->irq = (irq && irq != 2) ?
                isa_bus_get_irq(isa_bus_from_device(ISA_DEVICE(s)), irq) :
                NULL;
            es_update_irq(s);
        }
        es_chan_set_dma(s, &s->a1, on ? isapnp_ldn_reg(c, ldn, 0x74) : 4);
        es_chan_set_dma(s, &s->a2, on ? isapnp_ldn_reg(c, ldn, 0x75) : 4);
        break;
    }
    case ES_LDN_JOY:
        es_map(s, &s->joy_io, on ? isapnp_ldn_io(c, ldn, 0x60) & 0xfff : 0);
        break;
    }
}

/* ---- channels ------------------------------------------------------- */

static unsigned es_frame_bytes(ESChan *c)
{
    return (c->bits16 ? 2 : 1) * (c->stereo ? 2 : 1);
}

static void es_chan_flush(ESChan *c)
{
    c->rd = c->fill = 0;
    c->phase = 0;
    c->prev[0] = c->prev[1] = c->cur[0] = c->cur[1] = 0;
}

static void es_voice_active(ES1869State *s);
static void es_cap_active(ES1869State *s, bool on);

/* bytes this channel may move now: the clock's position plus the FIFO */
static uint32_t es_chan_allow(ESChan *c)
{
    int64_t now, el;
    uint64_t due;

    if (!c->running || c->paused || !c->rate) {
        return 0;
    }
    now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    el = MAX(0, now - c->t0);
    if (c->adpcm) {
        /* DMA carries 4, 3 or 2 samples a byte (2, 2.6 or 4 bits) */
        due = c->x0 + muldiv64(el, c->rate,
                               NANOSECONDS_PER_SECOND * (8 / c->adpcm)) +
              c->lead;
    } else {
        due = c->x0 + muldiv64(el, (uint64_t)c->rate * es_frame_bytes(c),
                               NANOSECONDS_PER_SECOND) + c->lead;
    }
    if (due <= c->xfer) {
        return 0;
    }
    /*
     * Whole frames only: the guest can stop the channel between any two
     * calls and restart it without reloading the 8237, and a stop in the
     * middle of a frame would leave every later sample byte-shifted.
     */
    due = MIN(due - c->xfer, (uint64_t)ES_RING / 2);
    return (uint32_t)(due - due % es_frame_bytes(c));
}

/* restart the pacing from now, e.g. after a rate change */
static void es_chan_rebase(ESChan *c)
{
    c->t0 = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    c->x0 = c->xfer;
}

static void es_chan_kick(ES1869State *s, ESChan *c)
{
    bool want = c->dma >= 0 && es_chan_allow(c) > 0;

    es_chan_set_dreq(s, c, want);
    if (c->running && !c->paused && !timer_pending(s->pace_timer)) {
        timer_mod(s->pace_timer,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + ES_PACE_NS);
    }
}

static void es_pace_timer(void *opaque)
{
    ES1869State *s = opaque;

    es_chan_kick(s, &s->a1);
    es_chan_kick(s, &s->a2);
}

static void es_chan_start(ES1869State *s, ESChan *c, uint32_t block,
                          bool autoinit, bool adc)
{
    c->block = block ? block : 0x10000;
    c->left = c->block;
    c->autoinit = autoinit;
    c->adc = adc;
    c->running = true;
    c->paused = false;
    c->primed = false;
    /* the FIFO starts empty: nothing from an earlier transfer carries over */
    c->rd = 0;
    c->fill = 0;
    c->phase = 0;
    c->xfer = 0;
    c->x0 = 0;
    c->t0 = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    c->lead = (c == &s->a1 && s->extended) ? ES_FIFO_SIZE : 64;
    trace_es1869_chan_start(c == &s->a1 ? 1 : 2, c->block, c->rate, autoinit,
                            adc, c->bits16, c->is_signed, c->stereo, c->dma);
    if (adc) {
        es_cap_active(s, true);
    }
    es_voice_active(s);
    es_chan_kick(s, c);
}

static void es_chan_stop(ES1869State *s, ESChan *c)
{
    if (c->running) {
        trace_es1869_chan_stop(c == &s->a1 ? 1 : 2);
        if (c->adc) {
            es_cap_active(s, false);
        }
    }
    c->running = false;
    es_chan_set_dreq(s, c, false);
    es_voice_active(s);
}

/*
 * A transfer count reload register (A4h/A5h, 74h/76h) as a block length in
 * bytes. The counter steps once per sample (a word in 16-bit mode) and the
 * Windows driver loads 10001h minus the samples it wants per interrupt.
 */
static uint32_t es_count_bytes(uint16_t reload, bool bits16)
{
    return (0x10001u - reload) << (bits16 ? 1 : 0);
}

/* the counter rolled over: interrupt, and stop unless auto-initializing */
static void es_block_done(ES1869State *s, ESChan *c)
{
    if (c == &s->a1) {
        if (s->extended) {
            if (s->ctl[0x11] & 0x40) {      /* B1h: IRQ on counter ovf */
                s->a1_irq_ext = true;
            }
        } else {
            s->a1_irq_compat = true;
        }
    } else {
        s->mixer[0x7a] |= 0x80;
        if (!c->autoinit) {
            s->mixer[0x78] &= ~0x02;
        }
    }
    trace_es1869_block_done(c == &s->a1 ? 1 : 2, es_irq_status(s));
    if (c->autoinit) {
        c->left = c->block;
    } else {
        es_chan_stop(s, c);
    }
    es_update_irq(s);
}

/* ---- recording -------------------------------------------------------- */

static void es_capture_callback(void *opaque, int avail)
{
    ES1869State *s = opaque;
    int16_t buf[2 * 256];

    while (avail >= 4) {
        size_t got = audio_be_read(s->audio_be, s->voice_in, buf,
                                   MIN((size_t)avail, sizeof(buf)));
        unsigned frames = got / 4;

        if (!got) {
            break;
        }
        avail -= got;
        for (unsigned i = 0; i < frames; i++) {
            uint32_t wr;

            if (s->cap_fill == ES_CAP_RING) {
                s->cap_rd = (s->cap_rd + 1) & (ES_CAP_RING - 1);
                s->cap_fill--;
            }
            wr = (s->cap_rd + s->cap_fill) & (ES_CAP_RING - 1);
            s->cap_ring[wr][0] = buf[2 * i];
            s->cap_ring[wr][1] = buf[2 * i + 1];
            s->cap_fill++;
        }
    }
}

static void es_cap_active(ES1869State *s, bool on)
{
    if (s->voice_in) {
        audio_be_set_active_in(s->audio_be, s->voice_in, on);
    }
    if (on) {
        s->cap_rd = s->cap_fill = 0;
        s->cap_phase = 0x10000;
        s->cap_prev[0] = s->cap_prev[1] = s->cap_cur[0] = s->cap_cur[1] = 0;
        s->cap_stage_pos = s->cap_stage_len = 0;
    }
}

/* the next byte of the ADC stream, in @c's rate and format */
static uint8_t es_cap_byte(ES1869State *s, ESChan *c)
{
    if (s->cap_stage_pos == s->cap_stage_len) {
        uint32_t step = c->rate ?
            (uint32_t)(((uint64_t)ES_OUT_RATE << 16) / c->rate) : 0x10000;
        uint32_t fr;
        int32_t v[2];
        unsigned n = 0;

        while (s->cap_phase >= 0x10000) {
            s->cap_prev[0] = s->cap_cur[0];
            s->cap_prev[1] = s->cap_cur[1];
            if (s->cap_fill) {  /* else hold the last frame */
                s->cap_cur[0] = s->cap_ring[s->cap_rd][0];
                s->cap_cur[1] = s->cap_ring[s->cap_rd][1];
                s->cap_rd = (s->cap_rd + 1) & (ES_CAP_RING - 1);
                s->cap_fill--;
            }
            s->cap_phase -= 0x10000;
        }
        fr = s->cap_phase;
        for (int ch = 0; ch < 2; ch++) {
            v[ch] = s->cap_prev[ch] +
                    (((s->cap_cur[ch] - s->cap_prev[ch]) * (int32_t)fr) >> 16);
        }
        s->cap_phase += step;
        if (!c->stereo) {
            v[0] = (v[0] + v[1]) / 2;
        }
        for (int ch = 0; ch < (c->stereo ? 2 : 1); ch++) {
            uint16_t u = (uint16_t)v[ch] ^ (c->is_signed ? 0 : 0x8000);

            if (c->bits16) {
                s->cap_stage[n++] = u;
                s->cap_stage[n++] = u >> 8;
            } else {
                s->cap_stage[n++] = u >> 8;
            }
        }
        s->cap_stage_pos = 0;
        s->cap_stage_len = n;
    }
    return s->cap_stage[s->cap_stage_pos++];
}

/*
 * Creative ADPCM, as the ES1869's compatibility mode decodes it: tables
 * as in DOSBox Staging (src/hardware/audio/soundblaster.cpp).
 */
static uint8_t es_adpcm_step(ESChan *c, int code, const int8_t *scale,
                             const uint8_t *adjust, int last)
{
    int i = MIN(MAX(code + c->adpcm_step, 0), last);

    c->adpcm_step = (c->adpcm_step + adjust[i]) & 0xff;
    c->adpcm_sample = MIN(MAX(c->adpcm_sample + scale[i], 0), 255);
    return c->adpcm_sample;
}

/* decode one DMA byte into 8-bit unsigned samples; returns how many */
static int es_adpcm_byte(ESChan *c, uint8_t b, uint8_t *out)
{
    static const int8_t s2[24] = {
        0,  1,  0,  -1, 1,  3,  -1,  -3,
        2,  6, -2,  -6, 4, 12,  -4, -12,
        8, 24, -8, -24, 6, 48, -16, -48,
    };
    static const uint8_t a2[24] = {
        0, 4, 0, 4, 252, 4, 252, 4, 252, 4, 252, 4,
        252, 4, 252, 4, 252, 4, 252, 4, 252, 0, 252, 0,
    };
    static const int8_t s3[40] = {
        0,  1,  2,  3,  0,  -1,  -2,  -3,
        1,  3,  5,  7, -1,  -3,  -5,  -7,
        2,  6, 10, 14, -2,  -6, -10, -14,
        4, 12, 20, 28, -4, -12, -20, -28,
        5, 15, 25, 35, -5, -15, -25, -35,
    };
    static const uint8_t a3[40] = {
        0, 0, 0, 8, 0, 0, 0, 8, 248, 0, 0, 8, 248, 0, 0, 8,
        248, 0, 0, 8, 248, 0, 0, 8, 248, 0, 0, 8, 248, 0, 0, 8,
        248, 0, 0, 0, 248, 0, 0, 0,
    };
    static const int8_t s4[64] = {
        0,  1,  2,  3,  4,  5,  6,  7,  0,  -1,  -2,  -3,  -4,  -5,  -6,  -7,
        1,  3,  5,  7,  9, 11, 13, 15, -1,  -3,  -5,  -7,  -9, -11, -13, -15,
        2,  6, 10, 14, 18, 22, 26, 30, -2,  -6, -10, -14, -18, -22, -26, -30,
        4, 12, 20, 28, 36, 44, 52, 60, -4, -12, -20, -28, -36, -44, -52, -60,
    };
    static const uint8_t a4[64] = {
        0, 0, 0, 0, 0, 16, 16, 16, 0, 0, 0, 0, 0, 16, 16, 16,
        240, 0, 0, 0, 0, 16, 16, 16, 240, 0, 0, 0, 0, 16, 16, 16,
        240, 0, 0, 0, 0, 16, 16, 16, 240, 0, 0, 0, 0, 16, 16, 16,
        240, 0, 0, 0, 0, 0, 0, 0, 240, 0, 0, 0, 0, 0, 0, 0,
    };

    if (c->adpcm_ref) {
        c->adpcm_ref = false;
        c->adpcm_sample = b;
        c->adpcm_step = 0;
        return 0;
    }
    switch (c->adpcm) {
    case 2:
        for (int i = 0; i < 4; i++) {
            out[i] = es_adpcm_step(c, (b >> (6 - 2 * i)) & 3, s2, a2, 23);
        }
        return 4;
    case 3:
        out[0] = es_adpcm_step(c, (b >> 5) & 7, s3, a3, 39);
        out[1] = es_adpcm_step(c, (b >> 2) & 7, s3, a3, 39);
        out[2] = es_adpcm_step(c, (b & 3) << 1, s3, a3, 39);
        return 3;
    default:
        out[0] = es_adpcm_step(c, b >> 4, s4, a4, 63);
        out[1] = es_adpcm_step(c, b & 15, s4, a4, 63);
        return 2;
    }
}

/* move @n bytes between the guest buffer at @pos and the channel */
static uint32_t es_dma_move(ES1869State *s, ESChan *c, int nchan, int pos,
                            uint32_t n)
{
    IsaDma *dma = s->isa_dma[nchan];
    IsaDmaClass *k = ISADMA_GET_CLASS(dma);
    uint32_t done = 0;

    if (c->adc) {
        uint8_t buf[256];

        while (done < n) {
            uint32_t chunk = MIN(n - done, (uint32_t)sizeof(buf));

            for (uint32_t i = 0; i < chunk; i++) {
                buf[i] = es_cap_byte(s, c);
            }
            k->write_memory(dma, nchan, buf, pos + done, chunk);
            done += chunk;
        }
        return done;
    }
    if (c->adpcm) {
        uint8_t in[64], pcm[4];

        while (done < n) {
            uint32_t chunk = MIN(n - done, (uint32_t)sizeof(in));
            int got = k->read_memory(dma, nchan, in, pos + done, chunk);

            if (got <= 0) {
                break;
            }
            for (int i = 0; i < got; i++) {
                int m = es_adpcm_byte(c, in[i], pcm);

                for (int j = 0; j < m; j++) {
                    if (c->fill == ES_RING) {
                        c->rd = (c->rd + 1) & (ES_RING - 1);
                        c->fill--;
                    }
                    c->ring[(c->rd + c->fill) & (ES_RING - 1)] = pcm[j];
                    c->fill++;
                }
            }
            done += got;
        }
        return done;
    }
    if (c->fill + n > ES_RING) {
        /*
         * The host fell behind: drop the oldest audio, keep the timing.
         * Whole frames only, or every later sample comes out byte-swapped.
         */
        unsigned fb = es_frame_bytes(c);
        uint32_t drop = QEMU_ALIGN_UP(c->fill + n - ES_RING, fb);

        drop = MIN(drop, c->fill - c->fill % fb);
        trace_es1869_overrun(c == &s->a1 ? 1 : 2, drop);

        c->rd = (c->rd + drop) & (ES_RING - 1);
        c->fill -= drop;
    }
    while (done < n) {
        uint32_t wr = (c->rd + c->fill) & (ES_RING - 1);
        uint32_t chunk = MIN(n - done, ES_RING - wr);
        int got = k->read_memory(dma, nchan, c->ring + wr, pos + done, chunk);

        if (got <= 0) {
            break;
        }
        c->fill += got;
        done += got;
    }
    return done;
}

/*
 * The i8257 calls this while DREQ is held. QEMU's 8237 leaves the
 * auto-initialize wrap to the device: at the end of the buffer go back to
 * the start if the channel was programmed for auto-initialize, else stop
 * at terminal count until the guest reprograms it.
 */
static int es_dma_handler(void *opaque, int nchan, int pos, int len)
{
    ES1869State *s = opaque;
    ESChan *c = (s->a1.dma == nchan) ? &s->a1 :
                (s->a2.dma == nchan) ? &s->a2 : NULL;
    IsaDmaClass *k;
    bool autoinit;
    uint32_t budget, total = 0;

    if (!c || !c->running || c->paused || !s->isa_dma[nchan]) {
        if (c) {
            es_chan_set_dreq(s, c, false);
        }
        return pos;
    }
    k = ISADMA_GET_CLASS(s->isa_dma[nchan]);
    autoinit = k->has_autoinitialization(s->isa_dma[nchan], nchan);
    if (pos >= len) {
        if (!autoinit) {
            es_chan_set_dreq(s, c, false);
            return pos;
        }
        pos = 0;
    }
    budget = es_chan_allow(c);
    while (budget && c->running && !c->paused) {
        uint32_t n = MIN(budget, MIN((uint32_t)(len - pos), c->left));
        uint32_t moved = es_dma_move(s, c, nchan, pos, n);

        if (!moved) {
            break;
        }
        pos += moved;
        budget -= moved;
        total += moved;
        c->xfer += moved;
        c->left -= moved;
        if (!c->left) {
            es_block_done(s, c);
        }
        if (pos >= len) {
            if (!autoinit) {
                break;
            }
            pos = 0;
        }
    }
    trace_es1869_dma(nchan, pos, len, total);
    es_chan_kick(s, c);
    return pos;
}

static int16_t es_sample(ESChan *c, uint32_t at)
{
    uint8_t lo = c->ring[at & (ES_RING - 1)];

    if (c->bits16) {
        uint16_t v = lo | (c->ring[(at + 1) & (ES_RING - 1)] << 8);

        return c->is_signed ? (int16_t)v : (int16_t)(v ^ 0x8000);
    }
    return c->is_signed ? (int16_t)((int8_t)lo << 8) :
                          (int16_t)((lo ^ 0x80) << 8);
}

/* next frame from the ring into c->cur; false on underrun */
static bool es_next_frame(ESChan *c)
{
    unsigned fb = es_frame_bytes(c);
    unsigned sb = c->bits16 ? 2 : 1;

    if (c->fill < fb) {
        return false;
    }
    c->prev[0] = c->cur[0];
    c->prev[1] = c->cur[1];
    if (c->stereo) {
        int16_t a = es_sample(c, c->rd), b = es_sample(c, c->rd + sb);

        c->cur[0] = c->swap ? b : a;
        c->cur[1] = c->swap ? a : b;
    } else {
        c->cur[0] = c->cur[1] = es_sample(c, c->rd);
    }
    c->rd = (c->rd + fb) & (ES_RING - 1);
    c->fill -= fb;
    return true;
}

/* mix @frames output frames of channel @c into @acc (L, R interleaved) */
static void es_chan_render(ES1869State *s, ESChan *c, int32_t *acc,
                           unsigned frames, int gl, int gr)
{
    uint32_t step;

    if (!c->rate) {
        return;
    }
    step = (uint32_t)(((uint64_t)c->rate << 16) / ES_OUT_RATE);
    if (c->adc || (!c->running && !c->fill)) {
        return;
    }
    if (!c->primed) {
        /*
         * Start output, and restart it after an underrun, with about 60 ms
         * in hand: host backends take large chunks at a time, and the
         * guest's DMA arrives in bursts of the DMA engine's schedule.
         */
        uint32_t want = MAX(c->rate * es_frame_bytes(c) * 3 / 50, c->lead);

        if (c->fill < want && c->running) {
            return;
        }
        c->primed = true;
    }
    for (unsigned i = 0; i < frames; i++) {
        int32_t f = c->phase & 0xffff;
        int32_t l = c->prev[0] + (((c->cur[0] - c->prev[0]) * f) >> 16);
        int32_t r = c->prev[1] + (((c->cur[1] - c->prev[1]) * f) >> 16);

        acc[2 * i] += (l * gl) >> 8;
        acc[2 * i + 1] += (r * gr) >> 8;
        c->phase += step;
        while (c->phase >= 0x10000) {
            c->phase -= 0x10000;
            if (!es_next_frame(c)) {
                /* underrun: hold the last value, and re-prime */
                c->prev[0] = c->cur[0];
                c->prev[1] = c->cur[1];
                c->phase &= 0xffff;
                if (c->running) {
                    trace_es1869_underrun(c == &s->a1 ? 1 : 2, frames - i);
                    c->primed = false;
                    return;
                }
                break;
            }
        }
    }
}

/* ---- mixer -------------------------------------------------------------- */

/* 4-bit ESS volume step (about 2 dB) as gain/256; 0 mutes */
static int es_vol4(unsigned v)
{
    static const uint16_t g[16] = {
        0, 13, 16, 20, 26, 32, 40, 51, 64, 81, 102, 128, 161, 203, 256, 256,
    };
    return g[v & 15];
}

/* 6-bit master volume (60h/62h): 63 = 0 dB, about 1.5 dB a step; bit 6 mutes */
static int es_vol6(uint8_t v)
{
    unsigned atten = 63 - (v & 0x3f);

    if (v & 0x40) {
        return 0;
    }
    return (int)(256.0 * pow(10.0, -1.5 * atten / 20.0));
}

static void es_mixer_reset(ES1869State *s)
{
    memset(s->mixer, 0, sizeof(s->mixer));
    s->mixer[0x14] = 0x88;
    s->mixer[0x32] = 0x88;
    s->mixer[0x36] = 0x88;
    s->mixer[0x60] = 0x2c;
    s->mixer[0x62] = 0x2c;
    s->mixer[0x7d] = 0x08;
}

static uint8_t es_sbpro_reg(uint8_t r)
{
    switch (r) {
    case 0x04: return 0x14;
    case 0x0a: return 0x1a;
    case 0x22: return 0x32;
    case 0x26: return 0x36;
    case 0x28: return 0x38;
    case 0x2e: return 0x3e;
    }
    return 0;
}

static void es_mixer_write(ES1869State *s, uint8_t r, uint8_t v)
{
    uint8_t ess = es_sbpro_reg(r);

    trace_es1869_mixer_write(r, v);
    if (ess) {
        /* SB Pro's 3-bit volumes in bits 7:5 and 3:1 */
        es_mixer_write(s, ess, (v & 0xee) | ((v >> 3) & 0x11));
        return;
    }
    switch (r) {
    case 0x00:
        es_mixer_reset(s);
        return;
    case 0x0e:
        s->mixer[r] = v;
        return;
    case 0x32:
        s->mixer[r] = v;
        if (!(s->mixer[0x64] & 0x01)) {
            s->mixer[0x60] = ((v >> 4) * 4) | ((v >> 4) ? 3 : 0x40);
            s->mixer[0x62] = ((v & 15) * 4) | ((v & 15) ? 3 : 0x40);
        }
        return;
    case 0x40:
        return;                 /* identification, read-only */
    case 0x66:
        s->mixer[0x64] &= ~0x10;    /* clear hardware volume IRQ */
        return;
    case 0x70:
        s->mixer[r] = v;
        s->a2.rate = (v & 0x80) ? 768000 / (256 - v) : 793800 / (128 - v);
        es_chan_rebase(&s->a2);
        return;
    case 0x78: {
        uint8_t old = s->mixer[r];

        s->mixer[r] = v;
        if ((v & 0x03) == 0x03 && !((old & 0x03) == 0x03)) {
            uint32_t cnt;

            s->a2.stereo = s->mixer[0x7a] & 0x02;
            s->a2.bits16 = s->mixer[0x7a] & 0x01;
            s->a2.is_signed = s->mixer[0x7a] & 0x04;
            s->a2.swap = false;
            cnt = es_count_bytes(s->mixer[0x74] | (s->mixer[0x76] << 8),
                                 s->a2.bits16);
            es_chan_start(s, &s->a2, cnt, v & 0x10, false);
        } else if ((old & 0x03) == 0x03 && (v & 0x03) != 0x03) {
            es_chan_stop(s, &s->a2);
        } else {
            s->a2.autoinit = v & 0x10;
        }
        return;
    }
    case 0x7a:
        /* bit 7 is a latch: writing 0 clears it, writing 1 sets it */
        s->mixer[r] = v;
        if (s->a2.running) {
            s->a2.stereo = v & 0x02;
            s->a2.bits16 = v & 0x01;
            s->a2.is_signed = v & 0x04;
        }
        es_update_irq(s);
        return;
    }
    s->mixer[r] = v;
}

static uint8_t es_mixer_read(ES1869State *s)
{
    uint8_t r = s->mixer_index, ess = es_sbpro_reg(r);

    if (ess) {
        return (s->mixer[ess] & 0xee) | 0x11;
    }
    if (r == 0x40) {
        uint16_t cfg = s->cfg_io.base;

        switch (s->mixer_id_pos++ & 3) {
        case 0:
            return 0x18;
        case 1:
            return 0x69;
        case 2:
            return cfg >> 8;
        default:
            return cfg & 0xff;
        }
    }
    if (r == 0x32 && !(s->mixer[0x64] & 0x01)) {
        return ((s->mixer[0x60] & 0x3c) << 2) | ((s->mixer[0x62] & 0x3c) >> 2);
    }
    return s->mixer[r];
}

/* ---- output ------------------------------------------------------------- */

/* ---- FM (ESFM through ESFMu) --------------------------------------------- */

/*
 * The synthesizer runs on the virtual clock: before every FM port access
 * and every host callback it is brought up to "now". Timer status reads
 * (AdLib detection) and register writes land at the right sample whether
 * or not the host is pulling audio. It sleeps after ES_FM_IDLE_NS of
 * silence with no port access and no timer running.
 */
static void es_fm_wake(ES1869State *s)
{
    if (!s->fm_on) {
        trace_es1869_fm_state(1);
        s->fm_on = true;
        s->fm_primed = false;
        s->fm_t0 = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        s->fm_done = 0;
        s->fm_quiet = 0;
        s->fm_rd = s->fm_fill = 0;
        s->fm_phase = 0x10000;  /* load a frame before the first output */
        s->fm_prev[0] = s->fm_prev[1] = s->fm_cur[0] = s->fm_cur[1] = 0;
        s->fm_hp_x[0] = s->fm_hp_x[1] = s->fm_hp_y[0] = s->fm_hp_y[1] = 0;
        es_voice_active(s);
    }
}

static void es_fm_catchup(ES1869State *s)
{
    int64_t now, el;
    uint64_t due, n;

    if (!s->fm_on) {
        return;
    }
    now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    el = MAX(0, now - s->fm_t0);
    due = muldiv64(el, ES_FM_RATE, NANOSECONDS_PER_SECOND);
    if (due <= s->fm_done) {
        return;
    }
    n = due - s->fm_done;
    if (n > ES_FM_RATE) {
        /* a long stall (VM stopped): skip ahead rather than catch up */
        s->fm_done = due - ES_FM_RATE;
        n = ES_FM_RATE;
    }
    s->fm_done += n;
    while (n--) {
        uint32_t wr;
        int16_t f[2];

        ESFM_generate(s->fm, f);
        s->fm_quiet = (f[0] | f[1]) ? 0 : s->fm_quiet + 1;
        for (int ch = 0; ch < 2; ch++) {
            float y = f[ch] - s->fm_hp_x[ch] + ES_FM_HP_POLE * s->fm_hp_y[ch];

            s->fm_hp_x[ch] = f[ch];
            s->fm_hp_y[ch] = y;
            f[ch] = (int16_t)MAX(-32768.0f, MIN(32767.0f, y));
        }
        if (s->fm_fill == ES_FM_RING) {
            s->fm_rd = (s->fm_rd + 1) & (ES_FM_RING - 1);
            s->fm_fill--;
        }
        wr = (s->fm_rd + s->fm_fill) & (ES_FM_RING - 1);
        s->fm_ring[wr][0] = f[0];
        s->fm_ring[wr][1] = f[1];
        s->fm_fill++;
    }
    if (s->fm_quiet > ES_FM_RATE && now - s->fm_last_io > ES_FM_IDLE_NS &&
        !s->fm->timer_enable[0] && !s->fm->timer_enable[1]) {
        trace_es1869_fm_state(0);
        s->fm_on = false;
        s->fm_fill = 0;
        es_voice_active(s);
    }
}

static void es_fm_reset(ES1869State *s)
{
    ESFM_init_with_rev(s->fm, ES_FM_REV);
    memset(s->fm_emu, 0, sizeof(s->fm_emu));
    memset(s->fm_native, 0, sizeof(s->fm_native));
    s->fm_native_mode = 0;
    s->fm_on = false;
    s->fm_fill = 0;
}

/* @off is the chip's own port: 0/1 low bank, 2/3 high bank */
static void es_fm_write(ES1869State *s, unsigned off, uint8_t v)
{
    if (s->power & 0x20) {
        return;                 /* held in reset (Audio_Base+7h bit 5) */
    }
    es_fm_wake(s);
    es_fm_catchup(s);
    trace_es1869_fm_write(s->fm_done, off, v, s->fm->addr_latch,
                          s->fm->native_mode);
    s->fm_last_io = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    if (!s->fm->native_mode && (off == 1 || off == 3)) {
        s->fm_emu[s->fm->addr_latch & 0x1ff] = v;
    }
    ESFM_write_port(s->fm, off, v);
}

static uint8_t es_fm_read(ES1869State *s, unsigned off)
{
    if (s->fm_on) {
        es_fm_catchup(s);
        s->fm_last_io = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    }
    return ESFM_read_port(s->fm, off);
}

/* mix @frames output frames of FM into @acc, resampled to ES_OUT_RATE */
static void es_fm_render(ES1869State *s, int32_t *acc, unsigned frames)
{
    const uint32_t step = ((uint64_t)ES_FM_RATE << 16) / ES_OUT_RATE;
    int gl = es_vol4(s->mixer[0x36] >> 4), gr = es_vol4(s->mixer[0x36]);

    if (!s->fm_on) {
        return;
    }
    if (!s->fm_primed) {
        /*
         * Generation is pinned to the virtual clock, so the ring only ever
         * holds what has elapsed: keep about 60 ms in hand (as for PCM)
         * or host backends that take large chunks drain it every time.
         */
        if (s->fm_fill < ES_FM_RATE * 6 / 100) {
            return;
        }
        s->fm_primed = true;
    }
    for (unsigned i = 0; i < frames; i++) {
        uint32_t fr = s->fm_phase & 0xffff;

        while (s->fm_phase >= 0x10000) {
            if (!s->fm_fill) {
                trace_es1869_underrun(3, frames - i);
                s->fm_primed = false;
                return;
            }
            s->fm_prev[0] = s->fm_cur[0];
            s->fm_prev[1] = s->fm_cur[1];
            s->fm_cur[0] = s->fm_ring[s->fm_rd][0];
            s->fm_cur[1] = s->fm_ring[s->fm_rd][1];
            s->fm_rd = (s->fm_rd + 1) & (ES_FM_RING - 1);
            s->fm_fill--;
            s->fm_phase -= 0x10000;
            fr = s->fm_phase & 0xffff;
        }
        for (int ch = 0; ch < 2; ch++) {
            int32_t v = s->fm_prev[ch] +
                        (((s->fm_cur[ch] - s->fm_prev[ch]) * (int32_t)fr) >> 16);

            acc[2 * i + ch] += (v * (ch ? gr : gl)) >> 8;
        }
        s->fm_phase += step;
    }
}

static void es_audio_callback(void *opaque, int avail)
{
    ES1869State *s = opaque;
    int32_t acc[2 * 512];
    int16_t *out = s->out_pend;

    es_fm_catchup(s);
    /* what the backend did not take last time goes first */
    while (s->out_pend_len && avail > 0) {
        size_t wrote = audio_be_write(s->audio_be, s->voice,
                                      (uint8_t *)out + s->out_pend_pos,
                                      s->out_pend_len);
        if (!wrote) {
            goto done;
        }
        s->out_pend_pos += wrote;
        s->out_pend_len -= wrote;
        avail -= wrote;
    }
    while (avail >= 4) {
        unsigned frames = MIN((unsigned)avail / 4, 512u);
        int ml = es_vol6(s->mixer[0x60]), mr = es_vol6(s->mixer[0x62]);
        size_t wrote;

        memset(acc, 0, frames * 2 * sizeof(acc[0]));
        if (s->speaker) {
            es_chan_render(s, &s->a1, acc, frames,
                           es_vol4(s->mixer[0x14] >> 4),
                           es_vol4(s->mixer[0x14]));
        } else {
            es_chan_render(s, &s->a1, acc, frames, 0, 0);
        }
        es_chan_render(s, &s->a2, acc, frames,
                       es_vol4(s->mixer[0x7c] >> 4), es_vol4(s->mixer[0x7c]));
        es_fm_render(s, acc, frames);
        for (unsigned i = 0; i < frames; i++) {
            int32_t l = (acc[2 * i] * ml) >> 8;
            int32_t r = (acc[2 * i + 1] * mr) >> 8;

            out[2 * i] = MAX(-32768, MIN(32767, l));
            out[2 * i + 1] = MAX(-32768, MIN(32767, r));
        }
        wrote = audio_be_write(s->audio_be, s->voice, out, frames * 4);
        avail -= wrote;
        if (wrote < frames * 4) {
            /* keep the rest: these frames are already gone from the FIFO */
            s->out_pend_pos = wrote;
            s->out_pend_len = frames * 4 - wrote;
            break;
        }
    }
done:
    es_chan_kick(s, &s->a1);
    es_chan_kick(s, &s->a2);
}

static void es_voice_active(ES1869State *s)
{
    if (s->voice) {
        audio_be_set_active_out(s->audio_be, s->voice,
                                s->a1.running || s->a2.running ||
                                s->a1.fill || s->a2.fill || s->fm_on);
    }
}

/* ---- DSP ---------------------------------------------------------------- */

static void es_out_reset(ES1869State *s)
{
    s->out_len = 0;
    s->out_pos = 0;
}

static void es_out(ES1869State *s, uint8_t v)
{
    if (s->out_len < sizeof(s->out_fifo)) {
        s->out_fifo[s->out_len++] = v;
    }
}

/* the rate for Audio 1: extended mode A1h, else the SB time constant */
static void es_a1_rate(ES1869State *s)
{
    uint8_t v = s->ctl[0x01];

    es_chan_rebase(&s->a1);
    if (s->extended) {
        if (s->mixer[0x71] & 0x20) {
            s->a1.rate = (v & 0x80) ? 768000 / (256 - v) : 793800 / (128 - v);
        } else {
            s->a1.rate = (v & 0x80) ? 795500 / (256 - v) : 397700 / (128 - v);
        }
    } else {
        uint32_t base = s->tconst_15 ? 1500000 : 1000000;

        s->a1.rate = base / (256 - s->tconst);
        if (s->a1.stereo) {
            s->a1.rate /= 2;
        }
    }
}

static void es_dsp_soft_reset(ES1869State *s, bool fifo)
{
    trace_es1869_dsp_reset(fifo);
    es_chan_stop(s, &s->a1);
    if (fifo) {
        es_chan_flush(&s->a1);
    }
    es_out_reset(s);
    s->cmd_need = 0;
    s->cmd_have = 0;
    s->extended = false;
    s->speaker = false;
    s->a1_irq_compat = s->a1_irq_ext = false;
    s->tconst = 256 - 125;      /* 8 kHz */
    s->tconst_15 = false;
    s->blksize = 0x7ff;         /* counters to 2048 bytes */
    s->ctl[0x01] = 128 - 397700 / 8000;
    s->ctl[0x04] = 0x00;
    s->ctl[0x05] = 0xf8;
    s->ctl[0x18] = 0x00;        /* B8h: DAC, stopped */
    s->gain = 8;
    s->mixer[0x7a] = 0;
    s->mixer[0x78] &= ~0x03;
    es_chan_stop(s, &s->a2);
    es_a1_rate(s);
    es_update_irq(s);
    es_out(s, 0xaa);
}

/* compatibility mode transfer: 8 or 16-bit unsigned, SB Pro stereo */
static void es_compat_start(ES1869State *s, uint32_t bytes, bool autoinit,
                            bool bits16, bool adc)
{
    s->a1.adpcm = 0;
    s->a1.bits16 = bits16;
    s->a1.is_signed = false;
    s->a1.stereo = (s->mixer[0x0e] & 0x02) && !adc;
    s->a1.swap = s->a1.stereo && !bits16;
    es_a1_rate(s);
    es_chan_start(s, &s->a1, bytes, autoinit, adc);
}

/*
 * ADPCM playback: mono 8-bit after decoding, @bytes of compressed data. A
 * reference start seeds the predictor from the first byte; later blocks
 * continue from where the last one ended.
 */
static void es_adpcm_start(ES1869State *s, uint32_t bytes, int bits, bool ref)
{
    s->a1.bits16 = s->a1.is_signed = false;
    s->a1.stereo = s->a1.swap = false;
    s->a1.adpcm = bits;
    if (ref) {
        s->a1.adpcm_ref = true;
    }
    es_a1_rate(s);
    es_chan_start(s, &s->a1, bytes, false, false);
}

/* B8h written in extended mode */
static void es_ext_control(ES1869State *s, uint8_t old, uint8_t v)
{
    if ((v & 1) && !(old & 1)) {
        uint8_t b7 = s->ctl[0x17];
        uint32_t cnt = es_count_bytes(s->ctl[0x04] | (s->ctl[0x05] << 8),
                                      b7 & 0x04);

        s->a1.bits16 = b7 & 0x04;
        s->a1.is_signed = b7 & 0x20;
        s->a1.stereo = (s->ctl[0x08] & 0x03) == 0x01;
        s->a1.swap = false;
        es_a1_rate(s);
        es_chan_start(s, &s->a1, cnt, v & 0x04, v & 0x08);
    } else if (!(v & 1) && (old & 1)) {
        es_chan_stop(s, &s->a1);
    } else {
        s->a1.autoinit = v & 0x04;
    }
}

static void es_silence_timer(void *opaque)
{
    ES1869State *s = opaque;

    s->a1_irq_compat = true;
    es_update_irq(s);
}

static uint8_t es_ctl_read(ES1869State *s, uint8_t reg)
{
    static const uint8_t irqbits[16] = {
        [5] = 0x5, [7] = 0xa, [10] = 0xf,
    };
    static const uint8_t drqbits[4] = { 0x5, 0xa, 0x0, 0xf };
    uint8_t v = s->ctl[reg & 0x1f];

    switch (reg) {
    case 0xb1:
        return (v & 0xf0) | irqbits[s->irq_num & 15];
    case 0xb2:
        return (v & 0xf0) | (s->a1.dma >= 0 ? drqbits[s->a1.dma] : 0);
    }
    return v;
}

static void es_ctl_write(ES1869State *s, uint8_t reg, uint8_t v)
{
    uint8_t old = s->ctl[reg & 0x1f];

    trace_es1869_ctl_write(reg, v);
    s->ctl[reg & 0x1f] = v;
    switch (reg) {
    case 0xa1:
        es_a1_rate(s);
        break;
    case 0xb7:
        s->ctl[0x17] = v & ~0x01;   /* the load bit self-clears */
        break;
    case 0xb8:
        es_ext_control(s, old, v);
        break;
    }
}

static void es_dsp_command(ES1869State *s)
{
    uint8_t *a = s->cmd_args;
    uint16_t w = a[0] | (a[1] << 8);

    trace_es1869_dsp_cmd(s->cmd, a[0], a[1]);

    if (s->extended && s->cmd >= 0xa0 && s->cmd <= 0xbf) {
        es_ctl_write(s, s->cmd, a[0]);
        return;
    }
    switch (s->cmd) {
    case 0x10:                  /* direct 8-bit DAC */
    case 0x11:
        break;
    case 0x14:
        es_compat_start(s, w + 1, false, false, false);
        break;
    case 0x15:
        es_compat_start(s, w + 1, false, true, false);
        break;
    case 0x1c:
    case 0x90:
        es_compat_start(s, s->blksize + 1, true, false, false);
        break;
    case 0x1d:
        es_compat_start(s, s->blksize + 1, true, true, false);
        break;
    case 0x91:
        es_compat_start(s, s->blksize + 1, false, false, false);
        break;
    case 0x74:                  /* ADPCM 4-bit (75h: reference byte) */
    case 0x75:
        es_adpcm_start(s, w + 1, 4, s->cmd & 1);
        break;
    case 0x76:                  /* ADPCM 2.6-bit (77h: reference byte) */
    case 0x77:
        es_adpcm_start(s, w + 1, 3, s->cmd & 1);
        break;
    case 0x7a:                  /* ADPCM 2-bit (7Bh: reference byte) */
    case 0x7b:
    case 0x16:                  /* Creative's numbers for the same */
    case 0x17:
        es_adpcm_start(s, w + 1, 2, s->cmd & 1);
        break;
    case 0x64 ... 0x6f:         /* ESPCM: undocumented format */
        qemu_log_mask(LOG_UNIMP, "es1869: ESPCM command 0x%02x\n", s->cmd);
        break;
    case 0x20:                  /* direct ADC: silence */
        es_out(s, 0x80);
        break;
    case 0x21:
        es_out(s, 0x00);
        es_out(s, 0x80);
        break;
    case 0x24:
        es_compat_start(s, w + 1, false, false, true);
        break;
    case 0x25:
        es_compat_start(s, w + 1, false, true, true);
        break;
    case 0x2c:
    case 0x98:
        es_compat_start(s, s->blksize + 1, true, false, true);
        break;
    case 0x2d:
        es_compat_start(s, s->blksize + 1, true, true, true);
        break;
    case 0x99:
        es_compat_start(s, s->blksize + 1, false, false, true);
        break;
    case 0x40:
        s->tconst = a[0];
        s->tconst_15 = false;
        es_a1_rate(s);
        break;
    case 0x41:
        s->tconst = a[0];
        s->tconst_15 = true;
        es_a1_rate(s);
        break;
    case 0x42:                  /* filter clock */
        break;
    case 0x48:
        s->blksize = w;
        break;
    case 0x80: {                /* silence period, then an interrupt */
        uint32_t rate = s->a1.rate ? s->a1.rate : 8000;

        timer_mod(s->silence_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                  (int64_t)(w + 1) * NANOSECONDS_PER_SECOND / rate);
        break;
    }
    case 0xc0:
        es_out(s, es_ctl_read(s, a[0]));
        break;
    case 0xc1:                  /* resume after suspend */
        break;
    case 0xc6:
        s->extended = true;
        break;
    case 0xc7:
        s->extended = false;
        break;
    case 0xce:
        es_out(s, s->pm_gpo);
        break;
    case 0xcf:
        s->pm_gpo = a[0];
        break;
    case 0xd0:
        if (!s->a1.paused) {
            s->a1.paused_at = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        }
        s->a1.paused = true;
        es_chan_kick(s, &s->a1);
        break;
    case 0xd1:
        s->speaker = true;
        break;
    case 0xd3:
        s->speaker = false;
        break;
    case 0xd4:
        if (s->a1.paused) {
            s->a1.t0 += qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) -
                        s->a1.paused_at;
        }
        s->a1.paused = false;
        es_chan_kick(s, &s->a1);
        break;
    case 0xd8:
        es_out(s, s->speaker ? 0xff : 0x00);
        break;
    case 0xdc:
        es_out(s, s->gain);
        break;
    case 0xdd:
        s->gain = a[0] & 15;
        break;
    case 0xe0:                  /* DSP identification: complement */
        es_out(s, ~a[0]);
        break;
    case 0xe1:                  /* version: SB Pro 3.01 */
        es_out(s, 3);
        es_out(s, 1);
        break;
    case 0xe4:
        s->test_reg = a[0];
        break;
    case 0xe7:                  /* ESS identify */
        es_out(s, 0x68);
        es_out(s, 0x80 | (s->e7_version & 0x0f));
        break;
    case 0xe8:
        es_out(s, s->test_reg);
        break;
    case 0xf2:                  /* interrupt test */
        s->a1_irq_compat = true;
        es_update_irq(s);
        break;
    case 0xfd:                  /* force power-down */
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "es1869: DSP command %02x\n", s->cmd);
    }
}

static uint8_t es_dsp_args(ES1869State *s, uint8_t cmd)
{
    if (s->extended && cmd >= 0xa0 && cmd <= 0xbf) {
        return 1;
    }
    switch (cmd) {
    case 0x10:
    case 0x38:
    case 0x40:
    case 0x41:
    case 0x42:
    case 0xc0:
    case 0xcf:
    case 0xdd:
    case 0xe0:
    case 0xe4:
        return 1;
    case 0x11:
    case 0x14:
    case 0x15:
    case 0x16:
    case 0x17:
    case 0x24:
    case 0x25:
    case 0x48:
    case 0x64 ... 0x6f:
    case 0x74 ... 0x7b:
    case 0x80:
        return 2;
    }
    return 0;
}

static void es_dsp_write(ES1869State *s, uint8_t v)
{
    if (s->cmd_need) {
        s->cmd_args[s->cmd_have++] = v;
        if (s->cmd_have < s->cmd_need) {
            return;
        }
        s->cmd_need = 0;
        es_dsp_command(s);
        return;
    }
    s->cmd = v;
    s->cmd_have = 0;
    s->cmd_need = es_dsp_args(s, v);
    if (!s->cmd_need) {
        es_dsp_command(s);
    }
}

/* ---- audio device ports ------------------------------------------------- */

static uint8_t es_status(ES1869State *s)
{
    uint8_t st = 0;

    if (s->out_pos < s->out_len) {
        st |= 0x40;
    }
    if (s->a1.fill >= ES_FIFO_SIZE) {
        st |= 0x20;
    }
    if (!s->a1.fill) {
        st |= 0x10;
    }
    if (s->a1.fill < ES_FIFO_SIZE / 2) {
        st |= 0x08;
    }
    if (s->a1_irq_compat) {
        st |= 0x04;
    }
    if (s->a1_irq_ext) {
        st |= 0x01;
    }
    return st;
}

static uint64_t es_audio_read_(void *opaque, hwaddr a, unsigned size)
{
    ES1869State *s = opaque;

    switch (a) {
    case 0x0 ... 0x3:           /* 20-voice FM, as FM_Base */
        return es_fm_read(s, a);
    case 0x8 ... 0x9:           /* 11-voice FM: the low bank */
        return es_fm_read(s, a - 8);
    case 0x4:
        return s->mixer_index;
    case 0x5:
        return es_mixer_read(s);
    case 0x6:                   /* activity flags */
        return 0xe0;
    case 0x7:
        return s->power;
    case 0xa:
        if (s->out_pos < s->out_len) {
            uint8_t v = s->out_fifo[s->out_pos++];

            if (s->out_pos == s->out_len) {
                es_out_reset(s);
            }
            return v;
        }
        return 0xff;
    case 0xc:
        return es_status(s);
    case 0xe:
        /* any read here acknowledges the Audio 1 interrupt */
        if (s->a1_irq_compat || s->a1_irq_ext) {
            s->a1_irq_compat = s->a1_irq_ext = false;
            es_update_irq(s);
        }
        return (s->out_pos < s->out_len) ? 0xff : 0x7f;
    case 0xf:
        return 0x00;
    }
    return 0xff;
}

static void es_audio_write_(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    ES1869State *s = opaque;

    switch (a) {
    case 0x0 ... 0x3:
        es_fm_write(s, a, v);
        break;
    case 0x8 ... 0x9:
        es_fm_write(s, a - 8, v);
        break;
    case 0x4:
        s->mixer_index = v;
        s->mixer_id_pos = 0;
        break;
    case 0x5:
        es_mixer_write(s, s->mixer_index, v);
        break;
    case 0x6:
        if (v & 1) {
            s->reset_state = (v & 2) ? 3 : 1;
        } else if (s->reset_state) {
            es_dsp_soft_reset(s, s->reset_state & 2);
            s->reset_state = 0;
        }
        break;
    case 0x7:
        if ((v & 0x20) && !(s->power & 0x20)) {
            es_fm_reset(s);     /* bit 5: hold the FM synthesizer in reset */
        }
        s->power = v & ~0x84;   /* request bits are pulses */
        break;
    case 0xc:
        es_dsp_write(s, v);
        break;
    case 0xf:                   /* programmed I/O into the Audio 1 FIFO */
        if (s->a1.fill < ES_RING) {
            s->a1.ring[(s->a1.rd + s->a1.fill) & (ES_RING - 1)] = v;
            s->a1.fill++;
        }
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "es1869: audio +%x <- %02x\n",
                      (unsigned)a, (unsigned)v);
    }
}

static uint64_t es_audio_read(void *opaque, hwaddr a, unsigned size)
{
    uint64_t v = es_audio_read_(opaque, a, size);

    trace_es1869_io("audio", a, v, 0);
    return v;
}

static void es_audio_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    trace_es1869_io("audio", a, v, 1);
    es_audio_write_(opaque, a, v, size);
}

static const MemoryRegionOps es_audio_ops = {
    .read = es_audio_read,
    .write = es_audio_write,
    .impl = { .min_access_size = 1, .max_access_size = 1 },
    .endianness = DEVICE_LITTLE_ENDIAN,
};

/* FM_Base (388h): the same 20-voice FM as Audio_Base+0h-3h */
static uint64_t es_fm_io_read(void *opaque, hwaddr a, unsigned size)
{
    return es_fm_read(opaque, a);
}

static void es_fm_io_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    es_fm_write(opaque, a, v);
}

static const MemoryRegionOps es_fm_ops = {
    .read = es_fm_io_read,
    .write = es_fm_io_write,
    .impl = { .min_access_size = 1, .max_access_size = 1 },
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static void es_mpu_put(ES1869State *s, uint8_t v)
{
    if (s->mpu_rx_pos == s->mpu_rx_len) {
        s->mpu_rx_pos = s->mpu_rx_len = 0;
    }
    if (s->mpu_rx_len < sizeof(s->mpu_rx)) {
        s->mpu_rx[s->mpu_rx_len++] = v;
    }
    es_update_irq(s);
}

/*
 * +0 data, +1 status (read) / command (write). Status bit 7 clear = data in
 * the receive buffer (DSR), bit 6 clear = ready for a command or data (DRR).
 */
static uint64_t es_mpu_read(void *opaque, hwaddr a, unsigned size)
{
    ES1869State *s = opaque;
    bool rx = s->mpu_rx_pos < s->mpu_rx_len;

    if (a || rx) {
        trace_es1869_mpu(0, a, a ? (rx ? 0x3f : 0xbf) : s->mpu_rx[s->mpu_rx_pos],
                         s->mpu_uart);
    }

    if (a) {
        return rx ? 0x3f : 0xbf;
    }
    if (!rx) {
        return 0xff;
    }
    {
        uint8_t v = s->mpu_rx[s->mpu_rx_pos++];

        es_update_irq(s);
        qemu_chr_fe_accept_input(&s->midi);
        return v;
    }
}

static void es_mpu_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    ES1869State *s = opaque;

    trace_es1869_mpu(1, a, v, s->mpu_uart);

    if (!a) {
        uint8_t b = v;

        /* UART mode passes data bytes straight to MIDI out */
        if (s->mpu_uart && qemu_chr_fe_backend_connected(&s->midi)) {
            qemu_chr_fe_write_all(&s->midi, &b, 1);
        }
        return;
    }
    switch (v) {
    case 0xff:                  /* reset: back to intelligent mode, ACK */
        s->mpu_uart = false;
        s->mpu_rx_pos = s->mpu_rx_len = 0;
        es_mpu_put(s, 0xfe);
        break;
    case 0x3f:                  /* enter UART mode, ACK */
        if (!s->mpu_uart) {
            s->mpu_uart = true;
            es_mpu_put(s, 0xfe);
            qemu_chr_fe_accept_input(&s->midi);
        }
        break;
    default:
        /* intelligent-mode commands are not supported by the chip; ACK */
        if (!s->mpu_uart) {
            es_mpu_put(s, 0xfe);
        }
    }
}

/* MIDI in: only UART mode receives, into the 16-byte FIFO */
static int es_midi_can_receive(void *opaque)
{
    ES1869State *s = opaque;

    if (!s->mpu_uart) {
        return 0;
    }
    if (s->mpu_rx_pos == s->mpu_rx_len) {
        return sizeof(s->mpu_rx);
    }
    return sizeof(s->mpu_rx) - s->mpu_rx_len;
}

static void es_midi_receive(void *opaque, const uint8_t *buf, int size)
{
    ES1869State *s = opaque;

    for (int i = 0; i < size; i++) {
        es_mpu_put(s, buf[i]);
    }
}

static const MemoryRegionOps es_mpu_ops = {
    .read = es_mpu_read,
    .write = es_mpu_write,
    .impl = { .min_access_size = 1, .max_access_size = 1 },
    .endianness = DEVICE_LITTLE_ENDIAN,
};

/* Game port: no joystick - buttons up, every axis one-shot timed out */
static uint64_t es_joy_read(void *opaque, hwaddr a, unsigned size)
{
    return 0xf0;
}

static void es_joy_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
}

static const MemoryRegionOps es_joy_ops = {
    .read = es_joy_read,
    .write = es_joy_write,
    .impl = { .min_access_size = 1, .max_access_size = 1 },
    .endianness = DEVICE_LITTLE_ENDIAN,
};

/* ---- PnP card callbacks ---------------------------------------------- */

static bool es_pnp_read(ISAPnPCard *c, uint8_t reg, uint8_t *val)
{
    if (reg >= 0x20 && reg <= 0x26) {
        *val = es_header[reg - 0x20 + 1];
        return true;
    }
    switch (reg) {
    case 0x27:                  /* hardware volume IRQ */
    case 0x28:                  /* MPU-401 IRQ */
        *val = 0;
        return true;
    case 0x29:                  /* PnP enable */
        *val = 1;
        return true;
    }
    return false;
}

static bool es_pnp_write(ISAPnPCard *c, uint8_t reg, uint8_t val)
{
    if (reg >= 0x20 && reg <= 0x2f) {
        return true;            /* read-only */
    }
    /* IRQ type and unused DMA selects read back fixed values */
    if (reg == 0x71 || reg == 0x73) {
        return true;
    }
    return false;
}

static void es_pnp_reset(ISAPnPCard *c)
{
    int ldn;

    for (ldn = 0; ldn < ES_NLDN; ldn++) {
        isapnp_set_ldn_reg(c, ldn, 0x71, 0x02);
        isapnp_set_ldn_reg(c, ldn, 0x73, 0x02);
        isapnp_set_ldn_reg(c, ldn, 0x74, 0x04);
        isapnp_set_ldn_reg(c, ldn, 0x75, 0x04);
    }
}

static void es_pnp_changed(ISAPnPCard *c, int ldn)
{
    es_remap(ES1869(c->opaque), ldn);
}

static void es_pnp_address_write(ISAPnPCard *c, uint8_t val)
{
    ES1869State *s = ES1869(c->opaque);
    uint8_t x = (es_header[6] >> 5) & 3;        /* register 25h bits 6:5 */

    if (s->bkey_pos < 32) {
        if (val == (es_bypass_key0[s->bkey_pos] ^ x)) {
            s->bkey_pos++;
        } else {
            s->bkey_pos = (val == (es_bypass_key0[0] ^ x)) ? 1 : 0;
        }
        return;
    }
    if (s->bkey_pos == 32) {
        s->bkey_addr_lo = val;
        s->bkey_pos++;
        return;
    }
    /* configuration address high byte: place and activate LDN 0 */
    isapnp_set_ldn_reg(c, ES_LDN_CONFIG, 0x60, val & 0x0f);
    isapnp_set_ldn_reg(c, ES_LDN_CONFIG, 0x61, s->bkey_addr_lo & 0xf8);
    isapnp_set_ldn_reg(c, ES_LDN_CONFIG, 0x30, 0x01);
    es_remap(s, ES_LDN_CONFIG);
    s->bkey_pos = 0;
}

static const ISAPnPCardOps es_pnp_ops = {
    .read = es_pnp_read,
    .write = es_pnp_write,
    .changed = es_pnp_changed,
    .reset = es_pnp_reset,
    .address_write = es_pnp_address_write,
};

/* ---- configuration device -------------------------------------------- */

static uint64_t es_cfg_read_(void *opaque, hwaddr a, unsigned size)
{
    ES1869State *s = opaque;

    switch (a) {
    case 0:
        return s->cfg_index;
    case 1:
        return isapnp_card_read(&s->pnp, s->cfg_index);
    case 5:                     /* status: state, PNPOK, internal ROM */
        return (s->pnp.state << 2) | 0x02;
    case 6:                     /* interrupt status */
        return es_irq_status(s);
    case 7:
        return s->irq_mask;
    }
    return 0x00;
}

static void es_cfg_write_(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    ES1869State *s = opaque;

    switch (a) {
    case 0:
        s->cfg_index = v;
        break;
    case 1:
        isapnp_card_write(&s->pnp, s->cfg_index, v);
        break;
    case 7:
        s->irq_mask = v;
        es_update_irq(s);
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "es1869: config +%u <- %02x\n",
                      (unsigned)a, (unsigned)v);
    }
}

static uint64_t es_cfg_read(void *opaque, hwaddr a, unsigned size)
{
    uint64_t v = es_cfg_read_(opaque, a, size);

    trace_es1869_io("config", a, v, 0);
    return v;
}

static void es_cfg_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    trace_es1869_io("config", a, v, 1);
    es_cfg_write_(opaque, a, v, size);
}

static const MemoryRegionOps es_cfg_ops = {
    .read = es_cfg_read,
    .write = es_cfg_write,
    .impl = { .min_access_size = 1, .max_access_size = 1 },
    .endianness = DEVICE_LITTLE_ENDIAN,
};

/* ---- device ------------------------------------------------------------ */

static void es1869_reset_hold(Object *obj, ResetType type)
{
    ES1869State *s = ES1869(obj);

    s->cfg_index = 0;
    s->irq_mask = 0xff;
    s->bkey_pos = 0;
    s->reset_state = 0;
    s->mixer_index = 0;
    s->mixer_id_pos = 0;
    s->power = 0x02;            /* GPO1 high */
    s->mpu_rx_pos = s->mpu_rx_len = 0;
    s->mpu_uart = false;
    s->out_pend_pos = s->out_pend_len = 0;
    memset(s->ctl, 0, sizeof(s->ctl));
    es_mixer_reset(s);
    timer_del(s->silence_timer);
    timer_del(s->pace_timer);
    es_chan_flush(&s->a1);
    es_chan_flush(&s->a2);
    es_dsp_soft_reset(s, true);
    es_out_reset(s);            /* no AAh after a hardware reset */
    es_fm_reset(s);
}

/*
 * esfm_chip points into itself, so it is not saved as is: emulation mode
 * keeps a shadow of every register written, native mode is read back from
 * the chip at save time, and loading replays them into a fresh chip.
 */
static int es1869_fm_pre_save(void *opaque)
{
    ES1869State *s = opaque;

    s->fm_native_mode = s->fm->native_mode;
    if (s->fm_native_mode) {
        for (unsigned a = 0; a < sizeof(s->fm_native); a++) {
            s->fm_native[a] = ESFM_readback_reg(s->fm, a);
        }
    }
    return 0;
}

static bool es_fm_key_reg(unsigned r)
{
    r &= 0xff;
    return (r >= 0xb0 && r <= 0xb8) || r == 0xbd;
}

static int es1869_fm_post_load(void *opaque, int version_id)
{
    ES1869State *s = opaque;
    bool on = s->fm_on;

    ESFM_init_with_rev(s->fm, ES_FM_REV);
    s->fm_on = false;
    s->fm_fill = 0;
    if (s->fm_native_mode) {
        ESFM_write_reg(s->fm, 0x105, 0x80);     /* into native mode */
        for (unsigned a = 0; a < sizeof(s->fm_native); a++) {
            ESFM_write_reg(s->fm, a, s->fm_native[a]);
        }
    } else {
        /* 105h (OPL3 mode) first, the key-on registers last */
        ESFM_write_reg(s->fm, 0x105, s->fm_emu[0x105] & 0x7f);
        for (int pass = 0; pass < 2; pass++) {
            for (unsigned a = 0; a < sizeof(s->fm_emu); a++) {
                if (a != 0x105 && es_fm_key_reg(a) == pass) {
                    ESFM_write_reg(s->fm, a, s->fm_emu[a]);
                }
            }
        }
    }
    if (on) {
        es_fm_wake(s);
    }
    return 0;
}

static const VMStateDescription vmstate_es1869_adpcm = {
    .name = "es1869/adpcm",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(a1.adpcm, ES1869State),
        VMSTATE_BOOL(a1.adpcm_ref, ES1869State),
        VMSTATE_UINT8(a1.adpcm_sample, ES1869State),
        VMSTATE_UINT8(a1.adpcm_step, ES1869State),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_es1869_fm = {
    .name = "es1869/fm",
    .version_id = 1,
    .minimum_version_id = 1,
    .pre_save = es1869_fm_pre_save,
    .post_load = es1869_fm_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_BUFFER(fm_emu, ES1869State),
        VMSTATE_BUFFER(fm_native, ES1869State),
        VMSTATE_UINT8(fm_native_mode, ES1869State),
        VMSTATE_BOOL(fm_on, ES1869State),
        VMSTATE_END_OF_LIST()
    }
};

static int es1869_post_load(void *opaque, int version_id)
{
    ES1869State *s = opaque;
    int ldn;

    s->cfg_io.base = s->audio_io.base = s->fm_io.base = 0;
    s->mpu_io.base = s->joy_io.base = 0;
    s->irq_num = -1;
    s->a1.dma = s->a2.dma = -1;
    s->a1.dreq = s->a2.dreq = false;
    for (ldn = 0; ldn < ES_NLDN; ldn++) {
        es_remap(s, ldn);
    }
    es_voice_active(s);
    es_cap_active(s, (s->a1.running && s->a1.adc) ||
                     (s->a2.running && s->a2.adc));
    es_chan_kick(s, &s->a1);
    es_chan_kick(s, &s->a2);
    return 0;
}

static void es1869_realize(DeviceState *dev, Error **errp)
{
    ES1869State *s = ES1869(dev);
    ISADevice *isa = ISA_DEVICE(dev);
    struct audsettings as = {
        .freq = ES_OUT_RATE,
        .nchannels = 2,
        .fmt = AUDIO_FORMAT_S16,
        .big_endian = false,
    };
    static const uint8_t id[9] = {
        0x16, 0x73, 0x18, 0x69,         /* ESS1869 */
        0xff, 0xff, 0xff, 0xff,         /* no serial number */
        0x00,
    };

    if (!audio_be_check(&s->audio_be, errp)) {
        return;
    }
    s->voice = audio_be_open_out(s->audio_be, NULL, "es1869", s,
                                 es_audio_callback, &as);
    /* recording is optional: some backends (wav, none) have no input */
    s->voice_in = audio_be_open_in(s->audio_be, NULL, "es1869.in", s,
                                   es_capture_callback, &as);
    s->silence_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, es_silence_timer, s);
    s->pace_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, es_pace_timer, s);
    s->fm = g_new0(esfm_chip, 1);
    es_fm_reset(s);
    qemu_chr_fe_set_handlers(&s->midi, es_midi_can_receive, es_midi_receive,
                             NULL, NULL, s, NULL, true);
    s->irq_num = 0;
    s->a1.dma = s->a2.dma = -1;

    memory_region_init_io(&s->cfg_io.mr, OBJECT(s), &es_cfg_ops, s,
                          "es1869-config", 8);
    memory_region_init_io(&s->audio_io.mr, OBJECT(s), &es_audio_ops, s,
                          "es1869-audio", 16);
    memory_region_init_io(&s->fm_io.mr, OBJECT(s), &es_fm_ops, s,
                          "es1869-fm", 4);
    memory_region_init_io(&s->mpu_io.mr, OBJECT(s), &es_mpu_ops, s,
                          "es1869-mpu401", 2);
    memory_region_init_io(&s->joy_io.mr, OBJECT(s), &es_joy_ops, s,
                          "es1869-joystick", 1);

    s->pnp.ops = &es_pnp_ops;
    s->pnp.opaque = s;
    memcpy(s->pnp.id, id, sizeof(id));
    s->pnp.res = es_resources;
    s->pnp.res_len = sizeof(es_resources);
    s->pnp.nldn = ES_NLDN;
    isapnp_register_card(isa_bus_from_device(isa), &s->pnp);
}

static const VMStateDescription vmstate_es_chan = {
    .name = "es1869-chan",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_BUFFER(ring, ESChan),
        VMSTATE_UINT32(rd, ESChan),
        VMSTATE_UINT32(fill, ESChan),
        VMSTATE_BOOL(running, ESChan),
        VMSTATE_BOOL(paused, ESChan),
        VMSTATE_BOOL(autoinit, ESChan),
        VMSTATE_BOOL(adc, ESChan),
        VMSTATE_BOOL(bits16, ESChan),
        VMSTATE_BOOL(is_signed, ESChan),
        VMSTATE_BOOL(stereo, ESChan),
        VMSTATE_BOOL(swap, ESChan),
        VMSTATE_UINT32(rate, ESChan),
        VMSTATE_UINT32(block, ESChan),
        VMSTATE_UINT32(left, ESChan),
        VMSTATE_UINT32(phase, ESChan),
        VMSTATE_INT16_ARRAY(prev, ESChan, 2),
        VMSTATE_INT16_ARRAY(cur, ESChan, 2),
        VMSTATE_BOOL(primed, ESChan),
        VMSTATE_UINT32(lead, ESChan),
        VMSTATE_INT64(t0, ESChan),
        VMSTATE_UINT64(x0, ESChan),
        VMSTATE_UINT64(xfer, ESChan),
        VMSTATE_INT64(paused_at, ESChan),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_es1869 = {
    .name = "es1869",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = es1869_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_ISAPNP_CARD(pnp, ES1869State),
        VMSTATE_UINT8(cfg_index, ES1869State),
        VMSTATE_UINT8(irq_mask, ES1869State),
        VMSTATE_UINT8(bkey_pos, ES1869State),
        VMSTATE_UINT8(bkey_addr_lo, ES1869State),
        VMSTATE_UINT8(reset_state, ES1869State),
        VMSTATE_BUFFER(out_fifo, ES1869State),
        VMSTATE_UINT8(out_len, ES1869State),
        VMSTATE_UINT8(out_pos, ES1869State),
        VMSTATE_UINT8(cmd, ES1869State),
        VMSTATE_UINT8(cmd_need, ES1869State),
        VMSTATE_UINT8(cmd_have, ES1869State),
        VMSTATE_BUFFER(cmd_args, ES1869State),
        VMSTATE_BOOL(extended, ES1869State),
        VMSTATE_BOOL(speaker, ES1869State),
        VMSTATE_BUFFER(ctl, ES1869State),
        VMSTATE_UINT8(tconst, ES1869State),
        VMSTATE_BOOL(tconst_15, ES1869State),
        VMSTATE_UINT16(blksize, ES1869State),
        VMSTATE_UINT8(gain, ES1869State),
        VMSTATE_UINT8(test_reg, ES1869State),
        VMSTATE_UINT8(pm_gpo, ES1869State),
        VMSTATE_UINT8(power, ES1869State),
        VMSTATE_BOOL(a1_irq_compat, ES1869State),
        VMSTATE_BOOL(a1_irq_ext, ES1869State),
        VMSTATE_UINT8(mixer_index, ES1869State),
        VMSTATE_UINT8(mixer_id_pos, ES1869State),
        VMSTATE_BUFFER(mixer, ES1869State),
        VMSTATE_STRUCT(a1, ES1869State, 1, vmstate_es_chan, ESChan),
        VMSTATE_STRUCT(a2, ES1869State, 1, vmstate_es_chan, ESChan),
        VMSTATE_TIMER_PTR(silence_timer, ES1869State),
        VMSTATE_TIMER_PTR(pace_timer, ES1869State),
        VMSTATE_BUFFER(mpu_rx, ES1869State),
        VMSTATE_UINT8(mpu_rx_len, ES1869State),
        VMSTATE_UINT8(mpu_rx_pos, ES1869State),
        VMSTATE_BOOL(mpu_uart, ES1869State),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_es1869_fm,
        &vmstate_es1869_adpcm,
        NULL
    }
};

static const Property es1869_properties[] = {
    DEFINE_AUDIO_PROPERTIES(ES1869State, audio_be),
    DEFINE_PROP_CHR("midi", ES1869State, midi),
    DEFINE_PROP_UINT8("x-e7-version", ES1869State, e7_version, 0x0b),
};

static void es1869_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->realize = es1869_realize;
    dc->vmsd = &vmstate_es1869;
    dc->desc = "ESS ES1869 Plug and Play AudioDrive";
    set_bit(DEVICE_CATEGORY_SOUND, dc->categories);
    device_class_set_props(dc, es1869_properties);
    rc->phases.hold = es1869_reset_hold;
}

static const TypeInfo es1869_info = {
    .name          = TYPE_ES1869,
    .parent        = TYPE_ISA_DEVICE,
    .instance_size = sizeof(ES1869State),
    .class_init    = es1869_class_init,
};

static void es1869_register_types(void)
{
    type_register_static(&es1869_info);
    audio_register_model("es1869", "ESS ES1869", TYPE_ES1869);
}

type_init(es1869_register_types)
