/*
 * QEMU MC146818 RTC emulation
 *
 * Copyright (c) 2003-2004 Fabrice Bellard
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef HW_RTC_MC146818RTC_H
#define HW_RTC_MC146818RTC_H

#include "qapi/qapi-types-machine.h"
#include "qemu/queue.h"
#include "qemu/timer.h"
#include "hw/isa/isa.h"
#include "qom/object.h"

#define TYPE_MC146818_RTC "mc146818rtc"
OBJECT_DECLARE_SIMPLE_TYPE(MC146818RtcState, MC146818_RTC)

#define RTC_NVRAM_FIRST 0x0e

struct MC146818RtcState {
    ISADevice parent_obj;

    MemoryRegion io;
    MemoryRegion coalesced_io;
    uint8_t cmos_data[128];
    uint8_t cmos_index;
    uint8_t isairq;
    uint16_t io_base;
    int32_t base_year;
    uint64_t base_rtc;
    uint64_t last_update;
    int64_t offset;
    qemu_irq irq;
    int it_shift;
    /* periodic timer */
    QEMUTimer *periodic_timer;
    int64_t next_periodic_time;
    /* update-ended timer */
    QEMUTimer *update_timer;
    uint64_t next_alarm_time;
    uint16_t irq_reinject_on_ack_count;
    bool slew_by_ack;           /* x-slew-by-ack: see rtc_slew_raise() */
    /*
     * x-dow-counter: day-of-week is a free-running 1-7 counter, as on the real
     * part, not recomputed from the date. dow_offset is (register - 1 - real
     * weekday) mod 7, latched whenever the guest sets the time. Not migrated.
     */
    bool dow_counter;
    int dow_offset;
    /*
     * x-upper128: the PIIX4's extended bank, 128 bytes behind 72h/73h (RTCCFG
     * U128E). Kept at x-nvram offset 80h when that file is >= 256 bytes.
     */
    /*
     * x-ds-banks: DS1287A/DS17x87-style banks. Register A bit 4 (DV0)
     * selects bank 1, where 40h-7Fh are extended registers and 48h is the
     * century counter; DV = 011 (bank 1, oscillator on) keeps time. 32h and
     * 37h are then plain battery-backed RAM. The AP500 BIOS writes the
     * century to both 32h and bank-1 48h; its Diagnostics pattern-test 32h.
     */
    bool ds_banks;
    uint8_t century;            /* bank-1 48h, BCD/binary per register B */
    uint8_t bank1[64];          /* bank-1 40h-7Fh other than 48h */
    bool upper128;
    uint8_t upper_index;
    uint8_t upper[128];
    MemoryRegion upper_io;
    BlockBackend *nvram_blk;    /* x-nvram: persistent CMOS 0Eh-7Fh */
    uint8_t nvram[128];
    bool nvram_writeback;       /* a loaded state still to go to the file */
    VMChangeStateEntry *nvram_vmse;
    uint32_t irq_coalesced;
    uint32_t period;
    QEMUTimer *coalesced_timer;
    Notifier clock_reset_notifier;
    LostTickPolicy lost_tick_policy;
    Notifier suspend_notifier;
    QLIST_ENTRY(MC146818RtcState) link;
};

#define RTC_ISA_IRQ 8

MC146818RtcState *mc146818_rtc_init(ISABus *bus, int base_year,
                                    qemu_irq intercept_irq);
void mc146818rtc_set_cmos_data(MC146818RtcState *s, int addr, int val);
int mc146818rtc_get_cmos_data(MC146818RtcState *s, int addr);
void rtc_reset_reinjection(MC146818RtcState *rtc);

#endif /* HW_RTC_MC146818RTC_H */
