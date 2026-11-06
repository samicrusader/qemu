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
    uint32_t entry;
    bool ok;                /* boot reached the start store */
    int64_t vnow;           /* virtual ns since the start store */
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

static void step(Card *c, int64_t ns)
{
    qtest_clock_step(c->qts, ns);
    c->vnow += ns;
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
                   " t0=%" PRIu64 " t1=%" PRIu64 " cd v/a=%" PRIu64 "/%" PRIu64,
                   when, c->vnow / 1e9,
                   qtest_qom_get_bool(c->qts, ATU_PATH, "i960-running"),
                   halted, qdict_get_str(r, "return"),
                   qom_u64(c, "i960-ip"), qom_u64(c, "i960-icount"),
                   qom_u64(c, "i960-imsk"),
                   qom_u64(c, "i960-timer0-expiries"),
                   qom_u64(c, "i960-timer1-expiries"),
                   qom_u64(c, "i960-cd-video"), qom_u64(c, "i960-cd-audio"));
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
    c->bar = qpci_iomap(c->atu, 0, NULL);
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
 * i960-sti-readback=on (select 9 +0x25 read/write, section 168): a
 * measurement, not a pass/fail on the firmware.  It records how far the
 * decoder self-test gets and whether the core is still running; only the
 * read-back itself (+0x88 = 1) is asserted.
 */
static void test_lle_sti_readback(void)
{
    Card c2;
    QDict *r;

    memset(&c2, 0, sizeof(c2));
    if (!card_boot(&c2, ",lle-i960=on,i960-sti-readback=on")) {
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
    g_assert_cmphex(rd(&c2, 0x88), ==, 1);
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
    card_close(&c2);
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
