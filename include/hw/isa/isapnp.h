/*
 * ISA Plug and Play (ISA PnP 1.0a) configuration bus.
 *
 * One "isapnp" device per ISA bus owns the three PnP ports - ADDRESS (279h,
 * write), WRITE_DATA (A79h, write) and the relocatable READ_DATA port - and
 * runs the protocol for the cards plugged into it: initiation key, the
 * Wait for Key / Sleep / Isolation / Configuration states, serial isolation,
 * CSN assignment and the per-card register file. Cards embed an ISAPnPCard,
 * fill in its identity and resource data and register it; the core keeps
 * their registers 30h-FFh per logical device and tells them when a logical
 * device's activation or resources change.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_ISA_ISAPNP_H
#define HW_ISA_ISAPNP_H

#include "hw/isa/isa.h"
#include "qemu/queue.h"

#define TYPE_ISAPNP "isapnp"

#define ISAPNP_MAX_LDN      8
#define ISAPNP_LDN_REGS     (0x100 - 0x30)     /* 30h-FFh */

enum {
    ISAPNP_WAIT_FOR_KEY = 0,
    ISAPNP_SLEEP,
    ISAPNP_ISOLATION,
    ISAPNP_CONFIG,
};

typedef struct ISAPnPCard ISAPnPCard;

typedef struct ISAPnPCardOps {
    /*
     * Card-level vendor registers (20h-2Fh) and logical device registers
     * (30h-FFh of card->ldn). Return true when the card handled the access;
     * otherwise the core reads/writes its stored copy (30h-FFh) or reads
     * 00h (20h-2Fh).
     */
    bool (*read)(ISAPnPCard *card, uint8_t reg, uint8_t *val);
    bool (*write)(ISAPnPCard *card, uint8_t reg, uint8_t val);
    /* logical device @ldn: activate (30h) or a resource register changed */
    void (*changed)(ISAPnPCard *card, int ldn);
    /* RESET (config control bit 0) or a bus reset: restore 30h-FFh */
    void (*reset)(ISAPnPCard *card);
    /* every byte written to the ADDRESS port, for vendor bypass keys */
    void (*address_write)(ISAPnPCard *card, uint8_t val);
} ISAPnPCardOps;

struct ISAPnPCard {
    /* set up by the card before isapnp_register_card() */
    const ISAPnPCardOps *ops;
    void *opaque;
    uint8_t id[9];              /* vendor ID, serial number, checksum */
    const uint8_t *res;         /* resource data following the 9-byte ID */
    uint32_t res_len;
    int nldn;

    /* run-time state, migrated by VMSTATE_ISAPNP_CARD */
    uint8_t state;
    uint8_t csn;
    uint8_t ldn;
    uint32_t res_pos;           /* 0..8 = ID bytes, then res[] */
    uint8_t regs[ISAPNP_MAX_LDN][ISAPNP_LDN_REGS];

    QTAILQ_ENTRY(ISAPnPCard) next;
};

/* Fill in id[8] (the serial identifier checksum) from id[0..7]. */
void isapnp_id_checksum(uint8_t id[9]);

/*
 * Register @card on the ISA PnP bus of @bus, creating the bus device on the
 * first call. Call from the card's realize, after setting its identity.
 */
void isapnp_register_card(ISABus *bus, ISAPnPCard *card);

/* Register access as through WRITE_DATA/READ_DATA in Configuration state,
 * for cards that expose their register file through their own ports. */
uint8_t isapnp_card_read(ISAPnPCard *card, uint8_t reg);
void isapnp_card_write(ISAPnPCard *card, uint8_t reg, uint8_t val);

/* Stored logical device register 30h-FFh of @ldn. */
static inline uint8_t isapnp_ldn_reg(ISAPnPCard *card, int ldn, uint8_t reg)
{
    return card->regs[ldn][reg - 0x30];
}

static inline void isapnp_set_ldn_reg(ISAPnPCard *card, int ldn, uint8_t reg,
                                      uint8_t val)
{
    card->regs[ldn][reg - 0x30] = val;
}

/* 16-bit I/O base from register pair @reg/@reg+1 (60h/61h, 62h/63h...) */
static inline uint16_t isapnp_ldn_io(ISAPnPCard *card, int ldn, uint8_t reg)
{
    return (isapnp_ldn_reg(card, ldn, reg) << 8) |
           isapnp_ldn_reg(card, ldn, reg + 1);
}

static inline bool isapnp_ldn_active(ISAPnPCard *card, int ldn)
{
    return isapnp_ldn_reg(card, ldn, 0x30) & 1;
}

extern const VMStateDescription vmstate_isapnp_card;

#define VMSTATE_ISAPNP_CARD(_field, _state) \
    VMSTATE_STRUCT(_field, _state, 1, vmstate_isapnp_card, ISAPnPCard)

#endif
