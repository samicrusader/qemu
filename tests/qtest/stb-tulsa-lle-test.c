/*
 * QTest for the STB Tulsa card with lle=on: the real i960 firmware, run by
 * the device model, driven exactly the way the NT host stack drives it
 * (PrevueWork/hollywood_work/ref/host-api.md sections 5, 7 and 8).
 *
 * The firmware is not embedded.  Point STB_TULSA_FW at an STBT960.hex
 * (Motorola S-records); the field build is the Apr 2000 one in the
 * Hollywood package, packagesetup15/SYS/STBT960.hex (md5 ebba9d42...).
 * Without it the LLE cases are skipped and only the lle=off check runs.
 *
 * Every check is non-fatal, so one failure does not hide the next: each
 * of them is a measurement of what the firmware does, not something to be
 * made to pass.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qobject/qdict.h"
#include "libqos/pci.h"
#include "libqos/pci-pc.h"
#include "qemu/bswap.h"

#define SLOT            5
#define ATU_PATH        "/machine/peripheral/tulsa/atu"
#define DRAM_BASE       0xa0000000u

/* Aperture (BAR0) offsets: the MU at the bottom, SHM above (host-api 7). */
#define MU_IMR0         0x10
#define MU_IMR1         0x14
#define MU_OMR1         0x1c
#define MU_ODR          0x2c
#define MU_OISR         0x30
#define MU_OIMR         0x34
#define SHM_READY       0x80        /* TULSA_TEST_STATUS.bDiagsFinished */
#define SHM_FIELD       0x15c       /* timer-1 millisecond counter       */
#define SHM_MAILBOX     0x450
#define SHM_DEVCTX      0x4c0       /* TULSA_CONFIG                     */
#define ODR_FIELDTICK   0x80000000u

#define MS              (1000 * 1000LL)

typedef struct {
    QTestState *qts;
    QPCIBus *bus;
    QPCIDevice *atu;
    QPCIBar bar;
    uint64_t bar_size;      /* BAR0 length: what user mode maps (host-api 7) */
    uint32_t entry;
    bool ok;                /* boot reached the start store */
    int64_t vnow;           /* virtual ns since the start store */
    bool threaded;          /* i960-thread=on: step() waits for the board */
} Card;

static Card card;

static uint32_t rd(Card *c, uint64_t off)
{
    return qpci_io_readl(c->atu, c->bar, off);
}

static void wr(Card *c, uint64_t off, uint32_t v)
{
    qpci_io_writel(c->atu, c->bar, off, v);
}

static uint64_t qom_u64(Card *c, const char *prop);

/*
 * With the board thread (section 178) the core runs on its own after the
 * clock moves; wait (wall time) until it has covered the new virtual time,
 * so a threaded run sees the same board progress per step as the timer.
 */
static void step(Card *c, int64_t ns)
{
    int64_t now = qtest_clock_step(c->qts, ns);

    c->vnow += ns;
    for (int i = 0; c->threaded && i < 20000; i++) {
        if (!qtest_qom_get_bool(c->qts, ATU_PATH, "i960-running") ||
            qtest_qom_get_bool(c->qts, ATU_PATH, "i960-halted") ||
            (int64_t)qom_u64(c, "i960-board-ns") >= now - 1 * MS) {
            break;
        }
        g_usleep(200);
    }
}

static QDict *qom_get(Card *c, const char *prop)
{
    return qtest_qmp(c->qts, "{'execute': 'qom-get', 'arguments':"
                     " {'path': %s, 'property': %s}}", ATU_PATH, prop);
}

static uint64_t qom_u64(Card *c, const char *prop)
{
    QDict *r = qom_get(c, prop);
    uint64_t v = qdict_get_int(r, "return");

    qobject_unref(r);
    return v;
}

static void report_core(Card *c, const char *when)
{
    QDict *r = qom_get(c, "i960-halt-reason");
    bool halted = qtest_qom_get_bool(c->qts, ATU_PATH, "i960-halted");

    g_test_message("[%s] t=%.3f s: running=%d halted=%d reason='%s' "
                   "ip=0x%08" PRIx64 " icount=%" PRIu64 " imsk=0x%08" PRIx64
                   " t0=%" PRIu64 " t1=%" PRIu64 " cd v/a=%" PRIu64 "/%" PRIu64
                   " refused=%" PRIu64,
                   when, c->vnow / 1e9,
                   qtest_qom_get_bool(c->qts, ATU_PATH, "i960-running"),
                   halted, qdict_get_str(r, "return"),
                   qom_u64(c, "i960-ip"), qom_u64(c, "i960-icount"),
                   qom_u64(c, "i960-imsk"),
                   qom_u64(c, "i960-timer0-expiries"),
                   qom_u64(c, "i960-timer1-expiries"),
                   qom_u64(c, "i960-cd-video"), qom_u64(c, "i960-cd-audio"),
                   qom_u64(c, "i960-refused"));
    qobject_unref(r);
    r = qom_get(c, "i960-backtrace");
    g_test_message("[%s] backtrace: %s", when, qdict_get_str(r, "return"));
    qobject_unref(r);
}

static Card *card_open(Card *c, const char *extra)
{
    memset(c, 0, sizeof(*c));
    c->qts = qtest_initf("-machine pc -device stb-tulsa,id=tulsa,addr=%02x.0%s",
                         SLOT, extra);
    c->bus = qpci_new_pc(c->qts, NULL);
    c->atu = qpci_device_find(c->bus, QPCI_DEVFN(SLOT, 1));
    g_assert(c->atu);
    qpci_device_enable(c->atu);
    c->bar = qpci_iomap(c->atu, 0, &c->bar_size);
    /* STB_TULSA_NOWAIT: let the host side race the board, as under WHPX */
    c->threaded = strstr(extra, "i960-thread=on") != NULL &&
                  !g_getenv("STB_TULSA_NOWAIT");
    return c;
}

static void card_close(Card *c)
{
    if (c->qts) {
        g_free(c->atu);
        qpci_free_pc(c->bus);
        qtest_quit(c->qts);
        c->qts = NULL;
    }
}

/*
 * The window setter, sub_100016FE: IMR0 = base, then poll OMR1 == base up
 * to ten times 10 ms.  Before the firmware runs this is answered by the
 * board ROM, which the model stands in for; after it, by the firmware's MU
 * HISR, which also zeroes IMR0 (`fw`).  OMR1 must not already hold `base`,
 * or the poll would pass without anything having answered.
 */
static bool window_select(Card *c, uint32_t base, bool fw)
{
    uint32_t before = rd(c, MU_OMR1);

    g_assert_cmphex(before, !=, base);
    if (before == base) {
        return false;
    }
    wr(c, MU_IMR0, base);
    for (int i = 0; i < 10; i++) {
        if (rd(c, MU_OMR1) == base && (!fw || rd(c, MU_IMR0) == 0)) {
            return true;
        }
        step(c, 10 * MS);
    }
    return false;
}

/* --- the LLE run -------------------------------------------------------- */

/* g_test_fail_printf needs a newer GLib than QEMU allows. */
static void G_GNUC_PRINTF(1, 2) fail_msg(const char *fmt, ...)
{
    va_list ap;
    g_autofree char *m = NULL;

    va_start(ap, fmt);
    m = g_strdup_vprintf(fmt, ap);
    va_end(ap);
    g_test_message("FAIL: %s", m);
    g_test_fail();
}

/*
 * InitBoard as STBTCtl does it (host-api 5): window, TULSA_CONFIG, clear
 * +0x80, S-record write pass, verify pass, start store.  Returns false (and
 * leaves c->ok false) at the first step that fails.
 */
static bool card_boot(Card *c, const char *opts)
{
    const char *fw = g_getenv("STB_TULSA_FW");
    g_autofree char *text = NULL;
    g_auto(GStrv) lines = NULL;
    gsize len = 0;
    unsigned recs = 0, bytes = 0, mism = 0;

    if (!fw) {
        g_test_skip("STB_TULSA_FW (path to STBT960.hex) not set");
        return false;
    }
    if (!g_file_get_contents(fw, &text, &len, NULL)) {
        g_test_skip("cannot read STB_TULSA_FW");
        return false;
    }
    card_open(c, opts);

    /* InitBoard step 4: window to DRAM, TULSA_CONFIG, clear +0x80. */
    if (!window_select(c, DRAM_BASE, false)) {
        fail_msg("pre-start window select not answered");
        return false;
    }
    for (int i = 0; i < 0x50; i += 4) {
        wr(c, SHM_DEVCTX + i, 0);
    }
    wr(c, SHM_DEVCTX + 0x00, 4);            /* ring slot count  */
    wr(c, SHM_DEVCTX + 0x04, 0x80000);      /* "Read Buffer Size" */
    g_test_message("+0x80 before handover = 0x%08x", rd(c, SHM_READY));
    wr(c, SHM_READY, 0);

    /*
     * Step 5: the S-record write pass, a plain store loop through the BAR
     * with the window not moved, then a verify pass.
     */
    lines = g_strsplit(text, "\n", -1);
    for (int pass = 0; pass < 2; pass++) {
        for (char **l = lines; *l; l++) {
            const char *s = g_strstrip(*l);
            unsigned n, a;
            uint8_t buf[256], back[256];

            if (s[0] != 'S') {
                continue;
            }
            if (s[1] == '7' && pass == 0) {
                sscanf(s + 4, "%8x", &c->entry);
                continue;
            }
            if (s[1] != '3' || sscanf(s + 2, "%2x%8x", &n, &a) != 2 || n < 5) {
                continue;
            }
            n -= 5;
            for (unsigned i = 0; i < n; i++) {
                unsigned v;
                sscanf(s + 12 + 2 * i, "%2x", &v);
                buf[i] = v;
            }
            if (pass == 0) {
                qpci_memwrite(c->atu, c->bar, a - DRAM_BASE, buf, n);
                recs++;
                bytes += n;
            } else {
                qpci_memread(c->atu, c->bar, a - DRAM_BASE, back, n);
                mism += memcmp(buf, back, n) != 0;
            }
        }
    }
    g_test_message("downloaded %u records, %u bytes, entry (S7) 0x%08x, "
                   "verify mismatches %u", recs, bytes, c->entry, mism);
    if (mism || c->entry < DRAM_BASE) {
        fail_msg("download: %u mismatches, entry 0x%08x",
                           mism, c->entry);
        return false;
    }

    /* Step 6: the start store, the S7 entry to IMR1. */
    wr(c, MU_IMR1, c->entry);
    c->vnow = 0;
    if (!qtest_qom_get_bool(c->qts, ATU_PATH, "i960-running")) {
        fail_msg("i960 not running after the IMR1 store");
        return false;
    }
    c->ok = true;
    return true;
}

static bool qom_bool(Card *c, const char *path, const char *prop)
{
    return qtest_qom_get_bool(c->qts, path, prop);
}

static void test_lle_boot(void)
{
    Card *c = &card;
    /* STB_TULSA_EXTRA: more -device options, for one-variable runs. */
    g_autofree char *opts = g_strdup_printf(",lle=on%s",
                                            g_getenv("STB_TULSA_EXTRA") ?: "");

    if (card_boot(c, opts)) {
        /* lle=on is the shorthand for both halves. */
        g_assert_true(qom_bool(c, ATU_PATH, "lle"));
        g_assert_true(qom_bool(c, "/machine/peripheral/tulsa/v2200-rgb", "lle"));
        g_assert_true(qom_bool(c, "/machine/peripheral/tulsa/v2200-yuv", "lle"));
        /* the BAR covers all of the default 8 MiB DRAM (section 171) */
        g_assert_cmphex(c->bar_size, ==, 0x800000);
    }
}

/* lle-i960=on alone: the i960 runs, both V2200s stay HLE. */
static void test_lle_i960_only(void)
{
    Card c2;
    uint32_t v = 0;

    memset(&c2, 0, sizeof(c2));
    if (!card_boot(&c2, ",lle-i960=on")) {
        card_close(&c2);
        return;
    }
    g_assert_true(qom_bool(&c2, ATU_PATH, "lle"));
    g_assert_false(qom_bool(&c2, "/machine/peripheral/tulsa/v2200-rgb", "lle"));
    g_assert_false(qom_bool(&c2, "/machine/peripheral/tulsa/v2200-yuv", "lle"));
    for (int i = 0; i < 100 && !v; i++) {
        step(&c2, 10 * MS);
        v = rd(&c2, SHM_READY);
    }
    g_test_message("lle-i960 only: +0x80 = 0x%08x at %.0f ms, i960 running %d",
                   v, c2.vnow / 1e6, qom_bool(&c2, ATU_PATH, "i960-running"));
    g_assert_cmphex(v, !=, 0);
    g_assert_true(qom_bool(&c2, ATU_PATH, "i960-running"));
    g_assert_false(qom_bool(&c2, ATU_PATH, "i960-halted"));
    card_close(&c2);
}

/*
 * (c) Step 7: GetBoardStatus promotes INITIALIZING to RUNNING once SHM
 * +0x80 is non-zero, polled up to 100 x Sleep(10).
 */
static void test_lle_ready(void)
{
    Card *c = &card;
    uint32_t v = 0;
    int i;

    if (!c->ok) {
        g_test_skip("no boot");
        return;
    }
    for (i = 0; i < 100; i++) {
        step(c, 10 * MS);
        v = rd(c, SHM_READY);
        if (v) {
            break;
        }
    }
    g_test_message("(c) +0x80 = 0x%08x after %d polls (%.0f ms)", v, i + 1,
                   c->vnow / 1e6);
    step(c, 200 * MS);              /* let the rest of Control's init land */
    for (int o = 0x80; o <= 0xa8; o += 4) {
        g_test_message("(c) self-test word SHM+0x%02x = 0x%08x", o, rd(c, o));
    }
    report_core(c, "after READY poll");
    g_assert_cmphex(v, !=, 0);
}

/* (a) The core is still running after 3 s of virtual time. */
static void test_lle_alive(void)
{
    Card *c = &card;

    if (!c->ok) {
        g_test_skip("no boot");
        return;
    }
    while (c->vnow < 3000 * MS) {
        step(c, 100 * MS);
    }
    report_core(c, "(a) at 3 s");
    g_assert_false(qtest_qom_get_bool(c->qts, ATU_PATH, "i960-halted"));
}

/*
 * (b) Timing.  The i960 timers run at the 33 MHz bus clock (the firmware's
 * delay loop counts 33 per microsecond), so TRR0 = 16,500 is a 2 kHz system
 * tick and TRR1 = 33,000 a 1 kHz tick whose LISR counts milliseconds at
 * SHM + 0x15c.  The per-field source is select 9's vertical interrupt: its
 * ISR increments SHM + 0x158 (STB_SHM_VERTICAL) and rings ODR bit 10, both
 * at 59.94 per second.  The driver's DPC ORs ODR into an accumulator and
 * clears it W1C (host-api 6); this polls it every millisecond instead.
 */
#define ODR_VERTICAL    (1u << 10)
#define SHM_VERTICAL    0x158

static bool within2pc(double v, double want)
{
    return v > want * 0.98 && v < want * 1.02;
}

static void test_lle_fieldtick(void)
{
    Card *c = &card;
    const int64_t window = 2000 * MS;
    const double secs = window / 1e9;
    uint32_t ms0, ms1, v0, v1;
    uint64_t t0a, t0b, t1a, t1b;
    unsigned vert = 0, b31 = 0;
    int64_t start;

    if (!c->ok) {
        g_test_skip("no boot");
        return;
    }
    wr(c, MU_OIMR, 0xfb);           /* STBTCtl: only the doorbell interrupts */
    wr(c, MU_ODR, 0xffffffffu);
    ms0 = rd(c, SHM_FIELD);
    v0 = rd(c, SHM_VERTICAL);
    /* delivered interrupts (vectors 0xd2/0xe2), not the model's own fires */
    t0a = qom_u64(c, "i960-irq-tint0");
    t1a = qom_u64(c, "i960-irq-tint1");
    start = c->vnow;
    while (c->vnow - start < window) {
        uint32_t odr;

        step(c, 1 * MS);
        odr = rd(c, MU_ODR);
        vert += !!(odr & ODR_VERTICAL);
        b31 += !!(odr & ODR_FIELDTICK);
        if (odr) {
            wr(c, MU_ODR, odr);     /* W1C, as TulsaDPC does */
        }
    }
    ms1 = rd(c, SHM_FIELD);
    v1 = rd(c, SHM_VERTICAL);
    t0b = qom_u64(c, "i960-irq-tint0");
    t1b = qom_u64(c, "i960-irq-tint1");
    g_test_message("(b) over %.1f s: delivered 0xd2 %.1f/s (want 2000), 0xe2 %.1f/s "
                   "(want 1000), SHM+0x15c %u -> %u = %.1f/s (want 1000), "
                   "SHM+0x158 %u -> %u = %.2f/s (want 59.94), ODR bit 10 "
                   "%.2f/s (want 59.94), ODR bit 31 seen %u times",
                   secs, (t0b - t0a) / secs, (t1b - t1a) / secs, ms0, ms1,
                   (ms1 - ms0) / secs, v0, v1, (v1 - v0) / secs, vert / secs,
                   b31);
    report_core(c, "(b) after timing window");
    g_assert_true(within2pc((t0b - t0a) / secs, 2000));
    g_assert_true(within2pc((t1b - t1a) / secs, 1000));
    g_assert_true(within2pc((ms1 - ms0) / secs, 1000));
    g_assert_true(within2pc((v1 - v0) / secs, 59.94));
    g_assert_true(within2pc(vert / secs, 59.94));
}

/*
 * Cost: host wall time for one second of emulated board time in a single
 * clock_step, so qtest round trips do not count.
 */
static void test_lle_cost(void)
{
    Card *c = &card;
    uint64_t ic0, ic1;
    gint64 w0, w1;

    if (!c->ok) {
        g_test_skip("no boot");
        return;
    }
    ic0 = qom_u64(c, "i960-icount");
    w0 = g_get_monotonic_time();
    step(c, 1000 * MS);
    w1 = g_get_monotonic_time();
    ic1 = qom_u64(c, "i960-icount");
    g_test_message("cost: 1.000 s emulated took %.3f s host; %" PRIu64
                   " instructions (%.1f M/s host)", (w1 - w0) / 1e6,
                   ic1 - ic0, (ic1 - ic0) / ((w1 - w0) / 1e6) / 1e6);
    g_assert_false(qtest_qom_get_bool(c->qts, ATU_PATH, "i960-halted"));
}

/*
 * (d) SendCommand: mailbox at +0x450 (cmd, chan, arg), IMR0 := 1, poll
 * IMR0 == 0 ten times 10 ms.  Command 18 (line21 passthru) is a documented
 * no-op: its table entry is the epilogue (ref/i960.md section 11).
 */
static void test_lle_mailbox(void)
{
    Card *c = &card;
    uint32_t v = 1;
    int i;

    if (!c->ok) {
        g_test_skip("no boot");
        return;
    }
    wr(c, SHM_MAILBOX + 0, 18);
    wr(c, SHM_MAILBOX + 4, 0);
    wr(c, SHM_MAILBOX + 8, 0);
    wr(c, MU_IMR0, 1);
    for (i = 0; i < 10; i++) {
        step(c, 10 * MS);
        v = rd(c, MU_IMR0);
        if (v == 0) {
            break;
        }
    }
    g_test_message("(d) cmd 18: IMR0 = 0x%08x after %d polls", v, i + 1);
    report_core(c, "(d) after mailbox");
    g_assert_cmphex(v, ==, 0);

    /*
     * And one with an observable effect: cmd 17 EnableBypass(FALSE) sets
     * latch 2 bit 2 (bypass is active low), which the firmware mirrors in
     * its GPIO shadow at SHM + 0x108f2 (ref/board.md 3.1): 0xeb -> 0xef.
     */
    {
        uint32_t before = rd(c, 0x108f0), after;

        wr(c, SHM_MAILBOX + 0, 17);
        wr(c, SHM_MAILBOX + 4, 0);
        wr(c, SHM_MAILBOX + 8, 0);
        wr(c, MU_IMR0, 1);
        for (i = 0; i < 10; i++) {
            step(c, 10 * MS);
            v = rd(c, MU_IMR0);
            if (v == 0) {
                break;
            }
        }
        step(c, 50 * MS);           /* let the Control task run it */
        after = rd(c, 0x108f0);
        g_test_message("(d) cmd 17(FALSE): IMR0 = 0x%08x after %d polls; "
                       "GPIO shadow +0x108f0 %08x -> %08x", v, i + 1,
                       before, after);
        g_assert_cmphex(v, ==, 0);
        g_assert_cmphex((after >> 16) & 0xff, ==, 0xef);
    }

    /*
     * After the start the same IMR0 is also the window register: the HISR
     * loads any value other than 1 into PIATVR and echoes it in OMR1.  So a
     * window select now has to be answered by the firmware, not the model.
     */
    g_test_message("(d) post-start window select: OMR1 before = 0x%08x",
                   rd(c, MU_OMR1));
    g_assert_true(window_select(c, 0, true));   /* the reset path's select */
    g_test_message("(d) post-start select 0: OMR1 = 0x%08x", rd(c, MU_OMR1));
    g_assert_true(window_select(c, DRAM_BASE, true));
    g_test_message("(d) post-start window select: OMR1 = 0x%08x, IMR0 = "
                   "0x%08x", rd(c, MU_OMR1), rd(c, MU_IMR0));
}

/*
 * The BAR is a window into the i960's local map, so with the window at
 * 0xE0000000 (STBTCtl's sub_10001796) a host access reaches the device
 * window - select 11's indexed register file and select 9's read/write
 * +0x25 - and must not land on DRAM[0].
 */
static void test_lle_devwindow(void)
{
    Card *c = &card;
    uint32_t d0, d1;
    uint8_t r11, r25;

    if (!c->ok) {
        g_test_skip("no boot");
        return;
    }
    d0 = rd(c, 0);                              /* DRAM[0], window 0xa0000000 */
    if (!window_select(c, 0xe0000000u, true)) {
        fail_msg("firmware did not answer the 0xE0000000 window select");
        return;
    }
    qpci_io_writeb(c->atu, c->bar, 0x2dc000, 0x07);     /* sel 11 index */
    qpci_io_writeb(c->atu, c->bar, 0x2d4000, 0x5a);     /* sel 11 data  */
    qpci_io_writeb(c->atu, c->bar, 0x2dc000, 0x07);
    r11 = qpci_io_readb(c->atu, c->bar, 0x2d4000);
    /* sel 9 +0x60, the interrupt-mask high byte: a modelled R/W register */
    {
        uint8_t m = qpci_io_readb(c->atu, c->bar, 0x240060);

        qpci_io_writeb(c->atu, c->bar, 0x240060, 0xa5);
        r25 = qpci_io_readb(c->atu, c->bar, 0x240060);
        qpci_io_writeb(c->atu, c->bar, 0x240060, m);    /* put it back */
    }
    g_assert_true(window_select(c, DRAM_BASE, true));
    d1 = rd(c, 0);
    g_test_message("window 0xE0000000: sel11 data[7] reads 0x%02x (wrote 5a), "
                   "sel9 +0x60 reads 0x%02x (wrote a5); DRAM[0] %08x -> %08x",
                   r11, r25, d0, d1);
    g_assert_cmphex(r11, ==, 0x5a);
    g_assert_cmphex(r25, ==, 0xa5);
    g_assert_cmphex(d1, ==, d0);
}

/*
 * i960-sti-readback (select 9 +0x25 read/write, section 168; default on
 * since section 175).  The decoder self-test reads back +0x25 (+0x88 = 1),
 * pushes 4 KiB through each CD port, and frees its own code address; the
 * free's pool read at 0x0a000014 is unmapped, answered with 0, and Nucleus
 * returns -15, so the core keeps running.  Asserted: no halt, +0x88 = 1,
 * the three I2C probe words, and the two answered-0 reads.
 */
static void test_lle_sti_readback(void)
{
    Card c2;
    QDict *r;

    memset(&c2, 0, sizeof(c2));
    if (!card_boot(&c2, ",lle-i960=on")  /* readback on by default */) {
        card_close(&c2);
        return;
    }
    step(&c2, 1200 * MS);
    for (int o = 0x80; o <= 0xa8; o += 4) {
        g_test_message("sti-readback: SHM+0x%02x = 0x%08x", o, rd(&c2, o));
    }
    r = qom_get(&c2, "i960-halt-reason");
    g_test_message("sti-readback: halted=%d reason='%s' ip=0x%08" PRIx64
                   " xint2 delivered %" PRIu64,
                   qom_bool(&c2, ATU_PATH, "i960-halted"),
                   qdict_get_str(r, "return"), qom_u64(&c2, "i960-ip"),
                   qom_u64(&c2, "i960-irq-xint2"));
    qobject_unref(r);
    g_assert_false(qom_bool(&c2, ATU_PATH, "i960-halted"));
    g_assert_cmphex(rd(&c2, 0x88), ==, 1);
    g_assert_cmphex(rd(&c2, 0x9c), ==, 1);
    g_assert_cmphex(rd(&c2, 0xa0), ==, 1);
    g_assert_cmphex(rd(&c2, 0xa4), ==, 1);
    g_assert_cmpuint(qom_u64(&c2, "i960-refused"), ==, 2);
    card_close(&c2);
}

/*
 * The host side of a stream, exactly as STBTCtl.dll does it (sections 170.1):
 *
 *   Play (sub_10003163): desc+0x04 := file size; channel block words 7..10
 *   := 0; host state := 6; SendCommand(chan, 2, handle, PLAY_OPTIONS, 0x38)
 *   - the filename is not sent; start the feeder.
 *   Feeder (sub_100036F5 / sub_1000388A): woken by ODR 0x40 << chan; fills
 *   until the ring is full or the file is at EOF.
 */
#define DESC(ch)        (0x8000 + (ch) * 0xc0)
#define CHBLK(ch)       (0x150 + (ch) * 0x68)
#define DS_PLAYING      2
#define DS_ERROR        4

typedef struct {
    const uint8_t *data;
    size_t size;
    size_t fpos;            /* the host file pointer */
    unsigned fills, fulls, wakes;
    uint64_t map;           /* bytes of the BAR the host process can reach */
    bool dead;              /* the feeder thread has exited (fill gave -1) */
    char *last_slots;                  /* debug: STB_TULSA_SLOTS */
} Feeder;

/*
 * ReadFile(hFile, slotVA, want): the slot's VA is the user view of BAR0 +
 * (i960 address - 0xa0000000).  NtReadFile probes the whole requested
 * buffer before reading (NT 4.0 ProbeForWrite touches every page), so a
 * request that leaves the view fails with nothing read, even at EOF.
 */
static bool feeder_read(Card *c, Feeder *f, uint32_t slot_i960, size_t want,
                        uint32_t *got)
{
    size_t n = f->fpos < f->size ? MIN(want, f->size - f->fpos) : 0;

    if ((uint64_t)(slot_i960 - DRAM_BASE) + want > f->map) {
        g_test_message("feeder: ReadFile into i960 0x%08x len 0x%zx leaves the "
                       "0x%" PRIx64 "-byte host view: fails, thread exits",
                       slot_i960, want, f->map);
        *got = 0;
        return false;
    }
    if (n) {
        qpci_memwrite(c->atu, c->bar, slot_i960 - DRAM_BASE, f->data + f->fpos, n);
    }
    f->fpos += n;
    *got = n;
    return true;
}

/* sub_1000388A: returns 1 when there is nothing to do (ring full / EOF). */
static int feeder_fill(Card *c, Feeder *f, unsigned ch)
{
    uint32_t d = DESC(ch);
    uint32_t n = rd(c, d + 0x10), size = rd(c, d + 0x0c);
    int32_t tail1 = (int32_t)rd(c, d + 0x1c) - 1;
    int32_t head = (int32_t)rd(c, d + 0x20);
    uint32_t base = rd(c, d + 0x08), got;

    if (tail1 < 0) {
        tail1 = n - 1;
    }
    if (head == -1) {
        uint32_t start = rd(c, d + 0x24), end = rd(c, d + 0x28);
        size_t want = MIN((uint32_t)(end - start), size);

        g_test_message("feeder: first fill: open %u base 0x%08x size 0x%x "
                       "n %u start 0x%x end 0x%x tail %d", rd(c, d),
                       base, size, n, start, end, tail1 + 1);
        f->fpos = start;
        wr(c, d + 0x2c, start);
        if (!feeder_read(c, f, base, want, &got)) {
            wr(c, d + 0x38, 0);
            return -1;
        }
        wr(c, d + 0x20, 1);
        wr(c, d + 0x38, got);
        wr(c, d + 0x2c, start + want);
        f->fills++;
        return 0;
    }
    if (head == tail1) {
        wr(c, d + 0xbc, rd(c, d + 0xbc) + 1);
        f->fulls++;
        return 1;
    }
    if (!rd(c, d + 0x30)) {
        /* as sub_1000388A: unsigned clamp, then a signed test */
        uint32_t left = rd(c, d + 0x28) - rd(c, d + 0x2c);
        int32_t req = size >= left ? (int32_t)left : (int32_t)size;
        size_t want;

        if (req <= 0) {
            wr(c, d + 0x30, 1);
            return 0;
        }
        want = req;
        if (!feeder_read(c, f, base + head * size, want, &got)) {
            wr(c, d + 0x38 + head * 4, 0);
            return -1;
        }
        wr(c, d + 0x38 + head * 4, got);
        if (got) {
            wr(c, d + 0x2c, rd(c, d + 0x2c) + got);
            wr(c, d + 0x20, (head + 1) % n);
        } else {
            wr(c, d + 0x30, 1);
        }
        f->fills++;
        return 0;
    }
    return 1;
}

/* One feeder thread pass; true while it would keep running without a wake. */
static bool feeder_pass(Card *c, Feeder *f, unsigned ch)
{
    uint32_t d = DESC(ch);

    if (!rd(c, d + 0x00)) {
        g_test_message("feeder: pass at t=%.3f ms: channel not open, waits "
                       "for ODR 0x%x", c->vnow / 1e6, 0x40u << ch);
        return false;                       /* channel not open: wait */
    }
    if (f->dead) {
        return false;
    }
    if (rd(c, d + 0x18)) {
        int r = feeder_fill(c, f, ch);

        if (r == 1) {
            wr(c, d + 0x18, 0);
            return false;
        }
        f->dead = r == -1;
        return r == 0;
    }
    {
        int r = feeder_fill(c, f, ch);

        f->dead = r == -1;
        return r == 0;
    }
}

/*
 * The firmware's own event log (logger 0xa02efe7c, Apr 2000 build): control
 * block [0xa02f8158] (+0 = last index), 1000 records of 7 words at
 * [0xa02f815c]: code, ms tick, vertical count, four arguments.  Debug view.
 */
static void fwlog_dump(Card *c, int n, const char *why)
{
    uint32_t cb = rd(c, 0x2f8158) - DRAM_BASE;
    uint32_t lbuf = rd(c, 0x2f815c) - DRAM_BASE;
    uint32_t last = rd(c, cb);

    for (int k = n - 1; k >= 0; k--) {
        uint32_t i = (last + 1000 - k) % 1000, r = lbuf + i * 28;

        g_test_message("fwlog(%s)[%3u] code %3u t %6u vert %4u  %08x %08x "
                       "%08x %08x", why, i, rd(c, r), rd(c, r + 4),
                       rd(c, r + 8), rd(c, r + 12), rd(c, r + 16),
                       rd(c, r + 20), rd(c, r + 24));
    }
}

/*
 * Play mpegtest.mpg on channel 0 as Hollywood's init does, and record what
 * the board reports.  STB_TULSA_CLIP = the clip.  Hollywood waits 500 ms for
 * STATE_PLAYING (ref/host-api.md 3, 17); 8494 "STB Card Reports An Error"
 * is the board reporting state 4.
 */
/*
 * Hollywood's self-test options (UVSTBCard.dll: the init test calls Load
 * with arg 2, which Load turns into PlayMode PLAY_AUDIO, StartOffset
 * {OFFSET_FRAME, 0}, EndOffset {OFFSET_POS, -1}; the guest's mailbox
 * after the test holds exactly these words, section 173).
 */
static bool play_hollywood;

static void test_lle_play(void)
{
    const char *clip = g_getenv("STB_TULSA_CLIP");
    g_autofree char *buf = NULL;
    gsize len = 0;
    Card c2;
    Feeder f = { 0 };
    int64_t t_play = -1, t_err = -1, t_stop = -1;
    uint32_t handle = 1, last_code = 0, codes = 0;
    uint32_t dec_err = 0;
    bool wake = false;
    /* STB_TULSA_PLAY_CHAN=1 plays on channel 1 (rings at 0xa0582000..) */
    const unsigned ch = g_getenv("STB_TULSA_PLAY_CHAN") ?
                        atoi(g_getenv("STB_TULSA_PLAY_CHAN")) & 1 : 0;

    if (!clip || !g_file_get_contents(clip, &buf, &len, NULL)) {
        g_test_skip("STB_TULSA_CLIP (mpegtest.mpg) not set or unreadable");
        return;
    }
    f.data = (const uint8_t *)buf;
    f.size = len;
    memset(&c2, 0, sizeof(c2));
    {
        g_autofree char *opts = g_strdup_printf(",lle-i960=on%s",
                                    g_getenv("STB_TULSA_EXTRA") ?: "");
        if (!card_boot(&c2, opts)) {
            card_close(&c2);
            return;
        }
    }
    /*
     * The host process sees the BAR through one view of its own length
     * (stbtulsa.sys MapToUser).  STB_TULSA_HOST_MAP_EXTRA adds bytes beyond
     * it, for a process where another view happens to follow (believed for
     * the guest: its fill 1 into slot 0 succeeded, fill 2 into slot 1 did not).
     */
    f.map = c2.bar_size + (g_getenv("STB_TULSA_HOST_MAP_EXTRA") ?
            g_ascii_strtoull(g_getenv("STB_TULSA_HOST_MAP_EXTRA"), NULL, 0) : 0);
    g_test_message("play: channel %u, BAR0 0x%" PRIx64 " bytes, host view 0x%"
                   PRIx64, ch, c2.bar_size, f.map);
    for (int i = 0; i < 100 && !rd(&c2, SHM_READY); i++) {
        step(&c2, 10 * MS);
    }
    step(&c2, 200 * MS);
    wr(&c2, MU_OIMR, 0xfb);
    wr(&c2, MU_ODR, 0xffffffffu);

    /* Play (sub_10003163) */
    wr(&c2, DESC(ch) + 0x04, len);
    for (int w = 7; w <= 10; w++) {
        wr(&c2, CHBLK(ch) + w * 4, 0);
    }
    wr(&c2, SHM_MAILBOX + 0, 2);
    wr(&c2, SHM_MAILBOX + 4, ch);
    wr(&c2, SHM_MAILBOX + 8, handle);
    for (int o = 0; o < 0x38; o += 4) {
        wr(&c2, SHM_MAILBOX + 12 + o, o == 0x24 ? 0xffffffffu : 0);
    }
    if (play_hollywood) {
        wr(&c2, SHM_MAILBOX + 12 + 0x00, 2);        /* PLAY_AUDIO       */
        wr(&c2, SHM_MAILBOX + 12 + 0x10, 2);        /* OFFSET_FRAME     */
    }
    if (g_getenv("STB_TULSA_PLAY_OPTS")) {
        /*
         * "off:val,...": PLAY_OPTIONS words as the caller passes them.
         * Hollywood's (guest mailbox after its play, §172): 0:2,0x10:2.
         */
        g_auto(GStrv) v = g_strsplit(g_getenv("STB_TULSA_PLAY_OPTS"), ",", 0);

        for (int k = 0; v[k]; k++) {
            g_auto(GStrv) kv = g_strsplit(v[k], ":", 2);

            if (kv[0] && kv[1]) {
                wr(&c2, SHM_MAILBOX + 12 + (g_ascii_strtoull(kv[0], NULL, 0) & 0x3c),
                   g_ascii_strtoull(kv[1], NULL, 0));
            }
        }
    }
    wr(&c2, MU_IMR0, 1);
    {
        int64_t t0 = c2.vnow;
        int i;

        /*
         * STB_TULSA_FASTPOLL: SendCommand's poll as a fast host sees it -
         * IMR0 checked every 100 us and the feeder started the moment it
         * clears, as STBTCtl's Play does (section 178).
         */
        int64_t pstep = g_getenv("STB_TULSA_FASTPOLL") ? MS / 10 : 10 * MS;

        for (i = 0; i < 1000 && rd(&c2, MU_IMR0); i++) {
            step(&c2, pstep);
            if (pstep == 10 * MS && i >= 9) {
                i++;
                break;
            }
        }
        g_test_message("play: cmd 2 accepted after %d polls (IMR0 0x%08x)",
                       i + 1, rd(&c2, MU_IMR0));
        wake = true;                        /* the feeder thread starts */
        /* STB_TULSA_PLAY_MS lengthens the window for a soak */
        int64_t window = (g_getenv("STB_TULSA_PLAY_MS") ?
                          g_ascii_strtoll(g_getenv("STB_TULSA_PLAY_MS"),
                                          NULL, 10) : 3500) * MS;

        while (c2.vnow - t0 < window) {
            uint32_t odr;

            while (wake) {
                wake = feeder_pass(&c2, &f, ch);
            }
            step(&c2, 1 * MS);
            {
                /* decoder error word, obj 0xa030a670 + 0x144 (debug view) */
                uint32_t e = rd(&c2, 0x30a7b4) & 0xffff;

                if (e != dec_err) {
                    g_test_message("play: t=%.0f ms  decoder error word "
                                   "0x%x -> 0x%x", (c2.vnow - t0) / 1e6,
                                   dec_err, e);
                    dec_err = e;
                }
            }
            if (g_getenv("STB_TULSA_SLOTS")) {
                /*
                 * Debug view: the frame slots at r3+0x140 (4 x 0x34; u16 +2
                 * stamp, u8 +4), the display counter u16 r3+0xfa and the
                 * slot pointers r3+0x210/0x214/0x218 (decode/?/display).
                 */
                const uint32_t r3 = 0x30a670 + 0x28;
                g_autofree char *sl = NULL;
                GString *g = g_string_new(NULL);

                g_string_append_printf(g, "fa=%03x",
                                       rd(&c2, r3 + 0xf8) >> 16);
                for (int k = 0; k < 4; k++) {
                    uint32_t b = r3 + 0x140 + k * 0x34;
                    g_string_append_printf(g, " s%d=%03x/%02x", k,
                                           rd(&c2, b) >> 16,
                                           rd(&c2, b + 4) & 0xff);
                }
                for (int k = 0; k < 3; k++) {
                    uint32_t q = rd(&c2, r3 + 0x210 + k * 4);
                    g_string_append_printf(g, " p%x=%d", 0x210 + k * 4,
                        q >= 0xa030a7d8 && q < 0xa030a7d8 + 4 * 0x34
                        ? (int)((q - 0xa030a7d8) / 0x34) : -1);
                }
                sl = g_string_free(g, false);
                if (!f.last_slots || strcmp(sl, f.last_slots)) {
                    g_test_message("play: t=%.0f ms slots %s",
                                   (c2.vnow - t0) / 1e6, sl);
                    g_free(f.last_slots);
                    f.last_slots = g_strdup(sl);
                }
            }
            odr = rd(&c2, MU_ODR);
            if (odr & (1u << ch)) {
                uint32_t code = rd(&c2, CHBLK(ch) + 0x10);
                uint32_t h = rd(&c2, CHBLK(ch) + 0x14);

                codes++;
                g_test_message("play: t=%.0f ms  chan %u code %u handle %u",
                               (c2.vnow - t0) / 1e6, ch, code, h);
                if (code == DS_PLAYING && t_play < 0) {
                    t_play = c2.vnow - t0;
                }
                if (code == 1 && t_stop < 0) {
                    t_stop = c2.vnow - t0;
                }
                if (code == DS_ERROR && t_err < 0) {
                    t_err = c2.vnow - t0;
                    fwlog_dump(&c2, 160, "error");
                }
                last_code = code;
            }
            if (odr & (0x40u << ch)) {
                if (!f.wakes++) {
                    g_test_message("play: t=%.3f ms first ODR 0x%x (feeder "
                                   "wake)", (c2.vnow - t0) / 1e6, 0x40u << ch);
                }
                wake = true;                /* sub_100037D6: SetEvent */
            }
            if (odr) {
                wr(&c2, MU_ODR, odr);
            }
        }
    }
    if (g_getenv("STB_TULSA_AFTER")) {
        /*
         * STB_TULSA_AFTER="cmd:chan:arg,...": commands the host sends after
         * the play (SendCommand, sub_1000188C; payload left as it was), each
         * followed by 300 ms of board time.  For the post-play halt (§172).
         */
        g_auto(GStrv) v = g_strsplit(g_getenv("STB_TULSA_AFTER"), ",", 0);

        for (int k = 0; v[k]; k++) {
            unsigned cmd = 0, cch = 0, arg = 0;
            int64_t t1;

            if (sscanf(v[k], "%u:%u:%u", &cmd, &cch, &arg) < 1) {
                continue;
            }
            wr(&c2, SHM_MAILBOX + 0, cmd);
            wr(&c2, SHM_MAILBOX + 4, cch);
            wr(&c2, SHM_MAILBOX + 8, arg);
            wr(&c2, MU_IMR0, 1);
            t1 = c2.vnow;
            while (c2.vnow - t1 < (g_getenv("STB_TULSA_AFTER_MS") ?
                   atoi(g_getenv("STB_TULSA_AFTER_MS")) : 300) * MS) {
                uint32_t odr;

                step(&c2, 1 * MS);
                odr = rd(&c2, MU_ODR);
                for (unsigned q = 0; q < 2; q++) {
                    if (odr & (1u << q)) {
                        g_test_message("after: cmd %u +%.0f ms chan %u code %u "
                                       "handle %u", cmd, (c2.vnow - t1) / 1e6,
                                       q, rd(&c2, CHBLK(q) + 0x10),
                                       rd(&c2, CHBLK(q) + 0x14));
                    }
                }
                if (odr) {
                    wr(&c2, MU_ODR, odr);
                }
                if (qtest_qom_get_bool(c2.qts, ATU_PATH, "i960-halted")) {
                    break;
                }
            }
            g_test_message("after: cmd %u:%u:%u accepted=%d IMR0 0x%x IISR 0x%x "
                           "IIMR 0x%x xint7 %" PRIu64, cmd, cch, arg,
                           !rd(&c2, MU_IMR0), rd(&c2, MU_IMR0), rd(&c2, 0x24),
                           rd(&c2, 0x28), qom_u64(&c2, "i960-irq-xint7"));
            report_core(&c2, "after");
            if (qtest_qom_get_bool(c2.qts, ATU_PATH, "i960-halted")) {
                break;
            }
        }
    }
    g_test_message("play: feeder fills %u, ring-full %u, file pos %zu of %zu; "
                   "desc open %u req %u tail %u head %d eos %u start %u end %u "
                   "pos %u; slot0 count %u",
                   f.fills, f.fulls, f.fpos, f.size, rd(&c2, DESC(ch)),
                   rd(&c2, DESC(ch) + 0x18), rd(&c2, DESC(ch) + 0x1c),
                   (int)rd(&c2, DESC(ch) + 0x20), rd(&c2, DESC(ch) + 0x30),
                   rd(&c2, DESC(ch) + 0x24), rd(&c2, DESC(ch) + 0x28),
                   rd(&c2, DESC(ch) + 0x2c), rd(&c2, DESC(ch) + 0x38));
    g_test_message("play: feeder thread %s", f.dead ? "EXITED (ReadFile failed)" : "alive");
    {
        /* host-time instruments (section 177) */
        uint64_t vs = c2.vnow;
        g_test_message("prof: virt %.3f s; slices %" PRIu64 " slice-ns %.3f s "
                       "(%.3f host s per emulated s); shm %" PRIu64 " acc "
                       "%.3f ms (%.0f ns/acc); mu %" PRIu64 " acc %.3f ms",
                       vs / 1e9, qom_u64(&c2, "prof-slices"),
                       qom_u64(&c2, "prof-slice-ns") / 1e9,
                       (double)qom_u64(&c2, "prof-slice-ns") / (vs ? vs : 1),
                       qom_u64(&c2, "prof-shm-n"),
                       qom_u64(&c2, "prof-shm-ns") / 1e6,
                       (double)qom_u64(&c2, "prof-shm-ns") /
                       (qom_u64(&c2, "prof-shm-n") ?: 1),
                       qom_u64(&c2, "prof-mu-n"),
                       qom_u64(&c2, "prof-mu-ns") / 1e6);
    }
    g_test_message("prof: icount %" PRIu64 ", board at %.3f s",
                   qom_u64(&c2, "i960-icount"),
                   qom_u64(&c2, "i960-board-ns") / 1e9);
    g_test_message("play: notifications %u, first PLAYING at %.0f ms, first "
                   "ERROR at %.0f ms, last code %u", codes,
                   t_play / 1e6, t_err / 1e6, last_code);
    report_core(&c2, "play");
    {
        /*
         * The video decoder object (0xa030a670 in the Apr 2000 build; the
         * driver's r3 = object + 0x28) is in DRAM, so the host can read it.
         * Debug view only: offsets from the field-build disassembly.
         */
        const uint32_t r3 = 0x30a670 + 0x28;
        g_test_message("play: dec state u16[+0x4c]=%u f4=%u 11c=0x%x 654=%08x "
                       "650=%u 668=%u 6c0=%d 694=%u 10=%u d4=%u e6=%u cd=%u",
                       rd(&c2, r3 + 0x4c) & 0xffff, rd(&c2, r3 + 0xf4) & 0xffff,
                       rd(&c2, r3 + 0x11c) & 0xffff, rd(&c2, r3 + 0x654),
                       rd(&c2, r3 + 0x650), rd(&c2, r3 + 0x668),
                       (int)rd(&c2, r3 + 0x6c0), rd(&c2, r3 + 0x694),
                       rd(&c2, r3 + 0x10), rd(&c2, r3 + 0xd4),
                       rd(&c2, r3 + 0xe4) >> 16 & 0xff, rd(&c2, r3 + 0xcc) >> 8 & 0xff);
        fwlog_dump(&c2, 48, "end");
        /* firmware block base is SHM+0x160 = host CHBLK + 0x10 */
        g_test_message("play: fw chan block +0x3c(bit4) %u +0x40(bit14) %u "
                       "+0x44(bit8) %u +0x48(bit3) %u",
                       rd(&c2, CHBLK(ch) + 0x4c), rd(&c2, CHBLK(ch) + 0x50),
                       rd(&c2, CHBLK(ch) + 0x54), rd(&c2, CHBLK(ch) + 0x58));
    }
    /* the host's feeder must reach every slot through its BAR view */
    g_assert_false(f.dead);
    g_assert_cmpint(t_err, <, 0);
    g_assert_cmpint(t_play, >=, 0);
    g_assert_cmpint(t_play, <=, 500 * MS);
    if (play_hollywood) {
        /*
         * Hollywood takes the play as good if GetDecodeStatus still says
         * PLAYING when its wait ends; a 3 s clip must not stop in 1 s.
         */
        g_test_message("play: STOPPED at %.0f ms", t_stop / 1e6);
        g_assert_true(t_stop < 0 || t_stop >= 2500 * MS);
    }
    if (!g_getenv("STB_TULSA_EXTRA")) {
        /*
         * Default board: the only unsatisfied accesses are the decoder
         * self-test's two frees of its own code address (it runs twice per
         * cold boot), each reading unmapped 0x0a000014, answered with 0
         * (section 175).  Nothing is refused, so the core runs on.
         */
        g_assert_cmpuint(qom_u64(&c2, "i960-refused"), ==, 2);
    }
    g_free(f.last_slots);
    card_close(&c2);
}

/* Design point 6: EBCR bit 5 stops the core. */
static void test_lle_reset(void)
{
    Card *c = &card;
    QPCIDevice *br;

    if (!c->ok) {
        g_test_skip("no boot");
        return;
    }
    report_core(c, "final, before reset");
    br = qpci_device_find(c->bus, QPCI_DEVFN(SLOT, 0));
    qpci_config_writeb(br, 0x40, 0x20);
    g_free(br);
    g_assert_false(qtest_qom_get_bool(c->qts, ATU_PATH, "i960-running"));
    card_close(c);
}

/* (e) lle=off: the HLE READY handover answers immediately, as before. */
static void test_hle_ready(void)
{
    Card c2;
    uint32_t before, after;

    card_open(&c2, "");
    g_assert_true(window_select(&c2, DRAM_BASE, false));
    before = rd(&c2, SHM_READY);
    wr(&c2, SHM_READY, 0);
    after = rd(&c2, SHM_READY);
    g_test_message("(e) lle=off: +0x80 = 0x%08x, cleared, reads 0x%08x "
                   "with no clock step; OMR0 0x%08x", before, after,
                   rd(&c2, 0x18));
    g_assert_cmphex(after, ==, 1);
    g_assert_false(qtest_qom_get_bool(c2.qts, ATU_PATH, "i960-running"));
    g_assert_cmphex(c2.bar_size, ==, 0x400000);    /* lle=off: unchanged */
    card_close(&c2);
}

/*
 * The board thread (section 177), forced on under qtest.  The thread runs
 * in host time against the virtual clock qtest advances, so each 10 ms
 * clock step is followed by 10 ms of host sleep for it to catch up.
 * Asserts: the firmware reaches READY, a mailbox command is accepted, no
 * halt, and slices ran on the thread.
 */
static void test_lle_thread(void)
{
    Card c2;
    int i;

    memset(&c2, 0, sizeof(c2));
    if (!card_boot(&c2, ",lle-i960=on -global stb-tulsa-atu.i960-thread=on")) {
        card_close(&c2);
        return;
    }
    for (i = 0; i < 300 && !rd(&c2, SHM_READY); i++) {
        step(&c2, 10 * MS);
        g_usleep(10 * 1000);
    }
    g_test_message("thread: READY after %d rounds, slices %" PRIu64
                   ", icount %" PRIu64, i, qom_u64(&c2, "prof-slices"),
                   qom_u64(&c2, "i960-icount"));
    g_assert_cmpuint(rd(&c2, SHM_READY), !=, 0);
    for (i = 0; i < 40; i++) {              /* let Control finish init */
        step(&c2, 10 * MS);
        g_usleep(10 * 1000);
    }
    wr(&c2, SHM_MAILBOX + 0, 18);
    wr(&c2, SHM_MAILBOX + 4, 0);
    wr(&c2, SHM_MAILBOX + 8, 0);
    wr(&c2, MU_IMR0, 1);
    for (i = 0; i < 100 && rd(&c2, MU_IMR0); i++) {
        step(&c2, 10 * MS);
        g_usleep(10 * 1000);
    }
    report_core(&c2, "thread");
    g_assert_cmphex(rd(&c2, MU_IMR0), ==, 0);
    g_assert_false(qom_bool(&c2, ATU_PATH, "i960-halted"));
    g_assert_cmpuint(qom_u64(&c2, "prof-slices"), >, 0);
    card_close(&c2);
}

/*
 * Section 178: slot fills in the shapes NT's ReadFile can produce into the
 * user view of BAR0 (bulk copies, odd starts and lengths, 2- and 4-byte
 * stores straddling alignment), with the board thread running and the BAR
 * lockless, all read back several ways.  The area is above the deployed
 * rings (0xa0381000..0xa0782000) and unused by the firmware.
 */
static void test_lle_fill_shapes(void)
{
    const uint64_t off = 0x7c0000;
    const size_t len = 0x20000;
    Card c2;
    g_autofree uint8_t *pat = g_malloc(len);
    g_autofree uint8_t *want = g_malloc0(len);
    g_autofree uint8_t *got = g_malloc0(len);
    uint64_t pa, n0, n1;
    int i;

    memset(&c2, 0, sizeof(c2));
    if (!card_boot(&c2, ",lle-i960=on -global stb-tulsa-atu.i960-thread=on"
                        " -global stb-tulsa-atu.i960-lockless=on")) {
        card_close(&c2);
        return;
    }
    for (i = 0; i < 300 && !rd(&c2, SHM_READY); i++) {
        step(&c2, 10 * MS);
    }
    g_assert_cmpuint(rd(&c2, SHM_READY), !=, 0);
    g_assert_false(c2.bar.is_io);
    pa = c2.bar.addr + off;
    for (size_t k = 0; k < len; k++) {
        pat[k] = (uint8_t)(k * 131 + 7 + (k >> 8));
    }
    n0 = qom_u64(&c2, "prof-shm-n");

    /* bulk, odd start and odd length, while the core runs */
    qpci_memwrite(c2.atu, c2.bar, off + 1, pat + 1, 0x10003);
    memcpy(want + 1, pat + 1, 0x10003);
    step(&c2, 5 * MS);
    qtest_bufwrite(c2.qts, pa + 0x10005, pat + 0x10005, 0x7ffb);
    memcpy(want + 0x10005, pat + 0x10005, 0x7ffb);
    step(&c2, 5 * MS);
    /* single stores straddling alignment */
    for (unsigned k = 0; k < 64; k++) {
        uint64_t o = 0x18100 + k * 8 + (k & 3);
        uint32_t v = 0x11223344u ^ (k * 0x01010101u);

        if (k & 1) {
            qtest_writel(c2.qts, pa + o, v);
            stl_le_p(want + o, v);
        } else {
            qtest_writew(c2.qts, pa + o, v);
            stw_le_p(want + o, v);
        }
    }
    step(&c2, 5 * MS);
    n1 = qom_u64(&c2, "prof-shm-n");

    qpci_memread(c2.atu, c2.bar, off, got, len);
    for (size_t k = 0; k < len; k++) {
        if (got[k] != want[k]) {
            g_test_message("fill-shapes: memread mismatch at +0x%zx: "
                           "0x%02x want 0x%02x", k, got[k], want[k]);
            g_assert_not_reached();
        }
    }
    memset(got, 0, len);
    qtest_bufread(c2.qts, pa, got, len);
    g_assert_cmpmem(got, len, want, len);
    for (unsigned k = 0; k < 64; k++) {
        uint64_t o = 0x18100 + k * 8 + (k & 3);

        g_assert_cmphex(qtest_readl(c2.qts, pa + o), ==, ldl_le_p(want + o));
    }
    g_test_message("fill-shapes: %" PRIu64 " window accesses for the fills; "
                   "0x%zx bytes intact", n1 - n0, len);
    report_core(&c2, "fill-shapes");
    g_assert_false(qom_bool(&c2, ATU_PATH, "i960-halted"));
    card_close(&c2);
}

/* The init self-test exactly as Hollywood sends it: audio only. */
static void test_lle_play_audio(void)
{
    play_hollywood = true;
    test_lle_play();
    play_hollywood = false;
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_set_nonfatal_assertions();

    qtest_add_func("/stb-tulsa/lle/boot", test_lle_boot);
    qtest_add_func("/stb-tulsa/lle/c-ready-handover", test_lle_ready);
    qtest_add_func("/stb-tulsa/lle/a-no-halt", test_lle_alive);
    qtest_add_func("/stb-tulsa/lle/b-field-tick", test_lle_fieldtick);
    qtest_add_func("/stb-tulsa/lle/cost", test_lle_cost);
    qtest_add_func("/stb-tulsa/lle/d-mailbox", test_lle_mailbox);
    qtest_add_func("/stb-tulsa/lle/devwindow", test_lle_devwindow);
    qtest_add_func("/stb-tulsa/lle/reset", test_lle_reset);
    qtest_add_func("/stb-tulsa/lle/i960-only", test_lle_i960_only);
    qtest_add_func("/stb-tulsa/lle/sti-readback", test_lle_sti_readback);
    qtest_add_func("/stb-tulsa/lle/play", test_lle_play);
    qtest_add_func("/stb-tulsa/lle/play-audio", test_lle_play_audio);
    qtest_add_func("/stb-tulsa/lle/thread", test_lle_thread);
    qtest_add_func("/stb-tulsa/lle/fill-shapes", test_lle_fill_shapes);
    qtest_add_func("/stb-tulsa/hle/e-ready-handover", test_hle_ready);
    {
        int rc = g_test_run();

        /*
         * A -p filtered run may skip the reset case that closes the card;
         * on Windows an unclosed qtest QEMU outlives the test and holds the
         * build output open, so the next link fails.
         */
        card_close(&card);
        return rc;
    }
}
