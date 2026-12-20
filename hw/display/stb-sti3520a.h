/*
 * STB Tulsa: a stubbed STi3520A (MPEG video + audio decoder) on the i960's
 * device window - select 9 (video half, STi3500A core) and select 10 (audio
 * half, STi4500 core).
 *
 * There is no register map on disk.  Every register here is DERIVED FROM
 * THE FIRMWARE (STBT960.hex, Apr 2000 field build): how the decoder driver
 * reads, writes and polls it.  The STi3520A brief datasheet
 * (ref/previous-chat/inputs/STI3520ACV.PDF) gives the behaviour in words
 * only (start-code search p.9 III.3.2, picture decoding p.9 III.3.3).  See
 * ref/board.md 3.2/3.3 for the table, with derived/believed markings.
 *
 * Decoding is STUBBED: compressed bytes are accepted on the CD ports and
 * the chip reports what a decoding chip would report, but nothing is
 * decoded.  The seam for a real decoder is STBStiDecoderOps: it receives
 * the video ES and the audio PES exactly as they arrive.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_DISPLAY_STB_STI3520A_H
#define HW_DISPLAY_STB_STI3520A_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

/* Where a real decoder plugs in later.  Both may be NULL. */
typedef struct STBStiDecoderOps {
    void (*video_es)(void *opaque, const uint8_t *buf, size_t len);
    void (*audio_es)(void *opaque, const uint8_t *buf, size_t len);
    void *opaque;
} STBStiDecoderOps;

#define STB_STI_ES_SIZE   (1u << 20)        /* video ES history, power of 2 */

typedef struct STBSti {
    /* Video half (select 9) interrupt unit. */
    uint8_t  status[3], mask[3];            /* bytes: +0x62/+0x63/+0x3d     */
    uint8_t  r25;                           /* +0x25 read/write              */
    uint8_t  ctl01;                         /* +0x01, bit 5 = decode enable  */
    uint8_t  ctl03;                         /* +0x03, bit 0 = decode next    */
    uint64_t pictures;                      /* decode commands taken         */
    uint16_t bbt;                           /* +0x1a/+0x1b threshold, 256 B  */
    bool     bbf_above;
    bool     readback25;
    uint64_t vsyncs;

    /* Bit-buffer levels, bytes held (video, audio). */
    uint64_t bb_level[2], bb_peak[2];
    /*
     * Audio half (select 10), derived from the audio LISR 0xa02d93d8 and
     * the play start 0xa02d8c90: status +0x1a (bits 7-0) / +0x1b (15-8),
     * little-endian, read-to-clear; mask +0x1c / +0x1d; +0x2e bit 0 runs
     * the decoder (1 at start/resume, 0 at init/stop).
     */
    uint16_t a_status, a_mask;
    bool     a_run;
    uint64_t a_frames;                      /* bit-14 events raised         */
    /* Audio pacing from the first MPEG audio header seen (stub timing). */
    uint32_t a_frame_bytes, a_frame_ns;     /* 0 until a header is found    */
    uint64_t a_clock_ns;                    /* field time not yet consumed  */
    uint8_t  a_sync[3];                     /* last bytes, for split headers */
    unsigned a_sync_n;

    /*
     * Start-code detector and header FIFO (video).  `es` keeps the last
     * STB_STI_ES_SIZE bytes of video ES, indexed by absolute ES offset.
     */
    uint8_t *es;
    uint64_t es_w;          /* ES bytes received                         */
    uint64_t scan;          /* next ES offset the detector looks at      */
    uint64_t hdr;           /* next ES offset +0x66 returns              */
    bool     searching;     /* detector armed                            */
    bool     hdr_pending;   /* hit reported, header FIFO not read yet    */
    uint64_t hits;          /* start codes reported                      */
    uint8_t  last_code;

    STBStiDecoderOps ops;
} STBSti;

void sti_init(STBSti *s);
void sti_reset(STBSti *s);
void sti_free(STBSti *s);
/* reg is the 7-bit register offset; half 0 = select 9 video, 1 = select 10. */
bool sti_read(STBSti *s, unsigned half, unsigned reg, uint8_t *val);
bool sti_write(STBSti *s, unsigned half, unsigned reg, uint8_t val);
bool sti_modelled(STBSti *s, unsigned half, unsigned reg);
void sti_cd_write(STBSti *s, unsigned which, const uint8_t *buf, size_t len);
void sti_fields(STBSti *s, uint64_t n);
/* Interrupt request lines: video (XINT2), audio (XINT6). */
bool sti_irq_video(const STBSti *s);
bool sti_irq_audio(const STBSti *s);

#endif
