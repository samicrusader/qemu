/*
 * What a frontend's indicators show that no device model reports on its
 * own: the POST codes a post-card has seen, and whether the guest is
 * putting sound (not silence) out.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef SYSTEM_UI_ACTIVITY_H
#define SYSTEM_UI_ACTIVITY_H

/* A code a post-card saw written to its port (hw/misc/post-card.c) */
void qemu_ui_post_code(uint16_t port, uint8_t code);
/* the machine was reset: later codes' times count from here */
void qemu_ui_post_reset(void);
/* false until the guest has written a POST code */
bool qemu_ui_get_post_code(uint8_t *code);

typedef struct QemuUiPostEntry {
    int64_t when_ns;    /* QEMU_CLOCK_VIRTUAL at the first write */
    int64_t last_ns;    /* ... and at the last one of a run of repeats */
    int64_t base_ns;    /* the reset before it (0 = QEMU's start) */
    uint32_t count;     /* writes of this code in a row (1 = once) */
    uint16_t port;
    uint8_t code;
    bool reset;         /* a machine reset, not a code */
} QemuUiPostEntry;

/* Up to max of the latest entries, newest first; returns how many */
size_t qemu_ui_post_history(QemuUiPostEntry *out, size_t max);

/* a buffer of sound going to an audio backend */
void qemu_ui_audio_out(const void *buf, size_t size);
/* bytes of audio out so far that were not silence */
uint64_t qemu_ui_audio_audible(void);

#endif
