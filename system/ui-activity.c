/*
 * Activity counters for frontends' indicators
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/atomic.h"
#include "qemu/thread.h"
#include "qemu/timer.h"
#include "system/ui-activity.h"

#define POST_NONE 0x100u
#define POST_HISTORY 256

static uint32_t post_code = POST_NONE;

/*
 * The latest POST entries, a ring written by the vCPU threads and read by
 * a frontend's UI thread.  A run of one code at one port is one entry.
 */
static QemuSpin post_lock;      /* zero = unlocked */
static QemuUiPostEntry post_ring[POST_HISTORY];
static unsigned post_head, post_len;
static int64_t post_reset_ns;   /* the last reset */

static QemuUiPostEntry *post_last(void)
{
    return post_len ? &post_ring[(post_head + POST_HISTORY - 1) % POST_HISTORY]
                    : NULL;
}

static QemuUiPostEntry *post_push(void)
{
    QemuUiPostEntry *e = &post_ring[post_head];

    post_head = (post_head + 1) % POST_HISTORY;
    if (post_len < POST_HISTORY) {
        post_len++;
    }
    memset(e, 0, sizeof(*e));
    return e;
}

void qemu_ui_post_code(uint16_t port, uint8_t code)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    QemuUiPostEntry *e;

    qatomic_set(&post_code, code);
    qemu_spin_lock(&post_lock);
    e = post_last();
    if (e && !e->reset && e->port == port && e->code == code) {
        e->count++;
        e->last_ns = now;
    } else {
        e = post_push();
        e->when_ns = e->last_ns = now;
        e->base_ns = post_reset_ns;
        e->count = 1;
        e->port = port;
        e->code = code;
    }
    qemu_spin_unlock(&post_lock);
}

void qemu_ui_post_reset(void)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    QemuUiPostEntry *e;

    qemu_spin_lock(&post_lock);
    e = post_last();
    if (e && !e->reset) {
        e = post_push();
        e->reset = true;
        e->base_ns = post_reset_ns;
    }
    /*
     * One marker per run of resets with no code between them (each card
     * reports the same reset; a reset of a machine that wrote nothing
     * moves the marker), and none before the first code.
     */
    if (e) {
        e->when_ns = e->last_ns = now;
    }
    post_reset_ns = now;
    qemu_spin_unlock(&post_lock);
}

size_t qemu_ui_post_history(QemuUiPostEntry *out, size_t max)
{
    size_t n, i;

    qemu_spin_lock(&post_lock);
    n = MIN(max, post_len);
    for (i = 0; i < n; i++) {
        out[i] = post_ring[(post_head + POST_HISTORY - 1 - i) % POST_HISTORY];
    }
    qemu_spin_unlock(&post_lock);
    return n;
}

bool qemu_ui_get_post_code(uint8_t *code)
{
    uint32_t v = qatomic_read(&post_code);

    if (v == POST_NONE) {
        return false;
    }
    *code = v;
    return true;
}
