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
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "hw/isa/isa.h"
#include "hw/isa/isapnp.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/audio/model.h"
#include "migration/vmstate.h"
#include "qom/object.h"
#include "system/memory.h"

#define TYPE_ES1869 "es1869"
OBJECT_DECLARE_SIMPLE_TYPE(ES1869State, ES1869)

enum {
    ES_LDN_CONFIG = 0,
    ES_LDN_AUDIO,
    ES_LDN_JOY,
    ES_NLDN,
};

typedef struct ESPortMap {
    MemoryRegion mr;
    uint16_t base;              /* 0 = not mapped */
} ESPortMap;

struct ES1869State {
    ISADevice parent_obj;

    ISAPnPCard pnp;

    ESPortMap cfg_io;
    ESPortMap audio_io;
    ESPortMap fm_io;
    ESPortMap mpu_io;
    ESPortMap joy_io;

    /* configuration device */
    uint8_t cfg_index;
    uint8_t irq_mask;

    /* ESS bypass key on the PnP ADDRESS port */
    uint8_t bkey_pos;           /* 0..31 key bytes, 32/33 address bytes */
    uint8_t bkey_addr_lo;

    /* audio: the small part needed for detection, grown in later steps */
    uint8_t reset_state;        /* 0 idle, 1 reset bit written */
    uint8_t mixer_index;
    uint8_t mixer_id_pos;
    uint8_t out_fifo[16];
    uint8_t out_len;
    uint8_t out_pos;
    uint8_t cmd;
    uint8_t cmd_need;
    uint8_t cmd_have;
    uint8_t cmd_args[4];
    bool extended;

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

/* ---- port mapping ----------------------------------------------------- */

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

static void es_remap(ES1869State *s, int ldn)
{
    ISAPnPCard *c = &s->pnp;
    bool on = isapnp_ldn_active(c, ldn);

    switch (ldn) {
    case ES_LDN_CONFIG:
        es_map(s, &s->cfg_io, on ? isapnp_ldn_io(c, ldn, 0x60) & 0xff8 : 0);
        break;
    case ES_LDN_AUDIO:
        es_map(s, &s->audio_io, on ? isapnp_ldn_io(c, ldn, 0x60) & 0xff0 : 0);
        es_map(s, &s->fm_io, on ? isapnp_ldn_io(c, ldn, 0x62) & 0xffc : 0);
        es_map(s, &s->mpu_io, on ? isapnp_ldn_io(c, ldn, 0x64) & 0xffe : 0);
        break;
    case ES_LDN_JOY:
        es_map(s, &s->joy_io, on ? isapnp_ldn_io(c, ldn, 0x60) & 0xfff : 0);
        break;
    }
}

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

static uint64_t es_cfg_read(void *opaque, hwaddr a, unsigned size)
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
        return 0;
    case 7:
        return s->irq_mask;
    }
    return 0x00;
}

static void es_cfg_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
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
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "es1869: config +%u <- %02x\n",
                      (unsigned)a, (unsigned)v);
    }
}

static const MemoryRegionOps es_cfg_ops = {
    .read = es_cfg_read,
    .write = es_cfg_write,
    .impl = { .min_access_size = 1, .max_access_size = 1 },
    .endianness = DEVICE_LITTLE_ENDIAN,
};

/* ---- audio device ------------------------------------------------------ */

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

static void es_dsp_reset(ES1869State *s)
{
    es_out_reset(s);
    s->cmd_need = 0;
    s->cmd_have = 0;
    s->extended = false;
    es_out(s, 0xaa);
}

static void es_dsp_command(ES1869State *s)
{
    switch (s->cmd) {
    case 0xe1:                  /* version: SB Pro 3.01 */
        es_out(s, 3);
        es_out(s, 1);
        break;
    case 0xe7:                  /* ESS identify */
        es_out(s, 0x68);
        es_out(s, 0x80 | (s->e7_version & 0x0f));
        break;
    case 0xc6:                  /* enable extended mode */
        s->extended = true;
        break;
    case 0xc7:
        s->extended = false;
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "es1869: DSP command %02x\n", s->cmd);
    }
}

static uint8_t es_dsp_args(uint8_t cmd)
{
    switch (cmd) {
    case 0xe0:
    case 0xe4:
    case 0x40:
    case 0x10:
        return 1;
    case 0x14:
    case 0x16:
    case 0x17:
    case 0x48:
    case 0x74:
    case 0x75:
    case 0x76:
    case 0x77:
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
    s->cmd_need = es_dsp_args(v);
    if (!s->cmd_need) {
        es_dsp_command(s);
    }
}

static uint8_t es_mixer_read(ES1869State *s)
{
    if (s->mixer_index == 0x40) {
        uint16_t cfg = s->cfg_io.base;
        uint8_t v;

        switch (s->mixer_id_pos++ & 3) {
        case 0:
            v = 0x18;
            break;
        case 1:
            v = 0x69;
            break;
        case 2:
            v = cfg >> 8;
            break;
        default:
            v = cfg & 0xff;
        }
        return v;
    }
    return 0x00;
}

static uint64_t es_audio_read(void *opaque, hwaddr a, unsigned size)
{
    ES1869State *s = opaque;

    switch (a) {
    case 0x4:
        return s->mixer_index;
    case 0x5:
        return es_mixer_read(s);
    case 0xa:                   /* read data */
        if (s->out_pos < s->out_len) {
            uint8_t v = s->out_fifo[s->out_pos++];

            if (s->out_pos == s->out_len) {
                es_out_reset(s);
            }
            return v;
        }
        return 0xff;
    case 0xc:                   /* write status: bit 7 = busy */
        return 0x00;
    case 0xe:                   /* read data available */
        return (s->out_pos < s->out_len) ? 0x80 : 0x00;
    }
    return 0xff;
}

static void es_audio_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    ES1869State *s = opaque;

    switch (a) {
    case 0x4:
        s->mixer_index = v;
        s->mixer_id_pos = 0;
        break;
    case 0x5:
        break;
    case 0x6:
        if (v & 1) {
            s->reset_state = 1;
        } else if (s->reset_state) {
            s->reset_state = 0;
            es_dsp_reset(s);
        }
        break;
    case 0xc:
        es_dsp_write(s, v);
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "es1869: audio +%x <- %02x\n",
                      (unsigned)a, (unsigned)v);
    }
}

static const MemoryRegionOps es_audio_ops = {
    .read = es_audio_read,
    .write = es_audio_write,
    .impl = { .min_access_size = 1, .max_access_size = 1 },
    .endianness = DEVICE_LITTLE_ENDIAN,
};

/* FM alias and MPU-401: present but silent for now */
static uint64_t es_fm_read(void *opaque, hwaddr a, unsigned size)
{
    return 0x00;
}

static void es_fm_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
}

static const MemoryRegionOps es_fm_ops = {
    .read = es_fm_read,
    .write = es_fm_write,
    .impl = { .min_access_size = 1, .max_access_size = 1 },
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static uint64_t es_mpu_read(void *opaque, hwaddr a, unsigned size)
{
    /* status: bit 7 = no data to read, bit 6 = ready for a command */
    return a ? 0x80 : 0xfe;
}

static void es_mpu_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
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
    es_out_reset(s);
    s->cmd_need = 0;
    s->extended = false;
}

static int es1869_post_load(void *opaque, int version_id)
{
    ES1869State *s = opaque;
    int ldn;

    s->cfg_io.base = s->audio_io.base = s->fm_io.base = 0;
    s->mpu_io.base = s->joy_io.base = 0;
    for (ldn = 0; ldn < ES_NLDN; ldn++) {
        es_remap(s, ldn);
    }
    return 0;
}

static void es1869_realize(DeviceState *dev, Error **errp)
{
    ES1869State *s = ES1869(dev);
    ISADevice *isa = ISA_DEVICE(dev);
    static const uint8_t id[9] = {
        0x16, 0x73, 0x18, 0x69,         /* ESS1869 */
        0xff, 0xff, 0xff, 0xff,         /* no serial number */
        0x00,
    };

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
        VMSTATE_UINT8(mixer_index, ES1869State),
        VMSTATE_UINT8(mixer_id_pos, ES1869State),
        VMSTATE_BUFFER(out_fifo, ES1869State),
        VMSTATE_UINT8(out_len, ES1869State),
        VMSTATE_UINT8(out_pos, ES1869State),
        VMSTATE_UINT8(cmd, ES1869State),
        VMSTATE_UINT8(cmd_need, ES1869State),
        VMSTATE_UINT8(cmd_have, ES1869State),
        VMSTATE_BUFFER(cmd_args, ES1869State),
        VMSTATE_BOOL(extended, ES1869State),
        VMSTATE_END_OF_LIST()
    }
};

static const Property es1869_properties[] = {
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
