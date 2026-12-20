/*
 * MSN TV 2: the Conexant CX81801 Hayes modem on COM2, as a chardev.
 *
 * A placeholder: just enough of a Hayes command set for the BIOS's POST.
 * A real modem model goes here later; keep this minimal until then.
 *
 * The box's modem is a controller-based ("hardware") modem behind the
 * LPC47M192's second UART; the BIOS's POST (sub_818B18, POST error 133)
 * sends ATE0V1 and wants the echo or OK back, and the stock and NXT dialers
 * speak plain AT commands. -M msntv2 puts this backend on COM2 unless a
 * second -serial is given (then that chardev is the modem line, e.g. a
 * TCP bridge to a TouchPPP / cmodem server).
 *
 * Commands: E0/1 echo, V0/1 verbose, Q0/1 quiet, Z / &F defaults, Sn=v /
 * Sn? registers, I (identity); anything else in the command line is
 * accepted. D and A answer NO CARRIER: there is no line behind this yet.
 * CTS and DSR are asserted (the modem is powered and ready), DCD is not.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/timer.h"
#include "qemu/ctype.h"
#include "qapi/qapi-types-char.h"
#include "qapi/error.h"
#include "chardev/char.h"
#include "chardev/char-serial.h"
#include "qom/object.h"
#include "msntv2.h"
#include "trace.h"

#define MODEM_LINE_MAX      256
#define MODEM_OUT_MAX       1024
#define MODEM_BYTE_NS       (1000000000LL / 11520)  /* 115200 8N1 */

OBJECT_DECLARE_SIMPLE_TYPE(MSNTV2ModemChardev, MSNTV2_MODEM_CHARDEV)

struct MSNTV2ModemChardev {
    Chardev parent_obj;

    QEMUTimer *timer;
    char line[MODEM_LINE_MAX];
    int line_len;
    uint8_t out[MODEM_OUT_MAX];
    int out_head, out_len;
    bool echo, verbose, quiet;
    uint8_t sreg[100];
};

enum {
    RESULT_OK = 0,
    RESULT_NO_CARRIER = 3,
    RESULT_ERROR = 4,
};

static const char *const modem_result_text[] = {
    [RESULT_OK] = "OK",
    [RESULT_NO_CARRIER] = "NO CARRIER",
    [RESULT_ERROR] = "ERROR",
};

static void modem_kick(MSNTV2ModemChardev *m)
{
    if (m->out_len && !timer_pending(m->timer)) {
        timer_mod(m->timer,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + MODEM_BYTE_NS);
    }
}

static void modem_put(MSNTV2ModemChardev *m, const char *s, int len)
{
    while (len-- > 0 && m->out_len < MODEM_OUT_MAX) {
        m->out[(m->out_head + m->out_len) % MODEM_OUT_MAX] = *s++;
        m->out_len++;
    }
    modem_kick(m);
}

static void modem_puts(MSNTV2ModemChardev *m, const char *s)
{
    modem_put(m, s, strlen(s));
}

/* drain to the UART one byte time at a time, as far as it takes them */
static void modem_drain(void *opaque)
{
    MSNTV2ModemChardev *m = opaque;
    Chardev *chr = CHARDEV(m);

    if (m->out_len && qemu_chr_be_can_write(chr) > 0) {
        uint8_t b = m->out[m->out_head];

        m->out_head = (m->out_head + 1) % MODEM_OUT_MAX;
        m->out_len--;
        qemu_chr_be_write(chr, &b, 1);
    }
    if (m->out_len) {
        timer_mod(m->timer,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + MODEM_BYTE_NS);
    }
}

static void modem_result(MSNTV2ModemChardev *m, int code)
{
    char buf[32];

    if (m->quiet) {
        return;
    }
    if (m->verbose) {
        snprintf(buf, sizeof(buf), "\r\n%s\r\n", modem_result_text[code]);
    } else {
        snprintf(buf, sizeof(buf), "%d\r", code);
    }
    modem_puts(m, buf);
}

static void modem_defaults(MSNTV2ModemChardev *m)
{
    m->echo = true;
    m->verbose = true;
    m->quiet = false;
    memset(m->sreg, 0, sizeof(m->sreg));
    m->sreg[3] = '\r';
    m->sreg[4] = '\n';
    m->sreg[5] = '\b';
}

static int modem_number(const char **p)
{
    int n = 0;

    while (qemu_isdigit(**p)) {
        n = n * 10 + (*(*p)++ - '0');
    }
    return n;
}

static void modem_command(MSNTV2ModemChardev *m, const char *cmd)
{
    const char *p = cmd + 2;
    int result = RESULT_OK;

    trace_msntv2_modem_command(cmd);
    while (*p) {
        char c = *p++;
        int n;

        switch (c) {
        case ' ':
            break;
        case 'E':
            m->echo = modem_number(&p) != 0;
            break;
        case 'V':
            m->verbose = modem_number(&p) != 0;
            break;
        case 'Q':
            m->quiet = modem_number(&p) != 0;
            break;
        case 'Z':
            modem_number(&p);
            modem_defaults(m);
            break;
        case '&':
            if (*p == 'F') {
                modem_defaults(m);
            }
            if (*p) {
                p++;
            }
            modem_number(&p);
            break;
        case 'S':
            n = modem_number(&p);
            if (*p == '=') {
                p++;
                if (n < ARRAY_SIZE(m->sreg)) {
                    m->sreg[n] = modem_number(&p);
                } else {
                    modem_number(&p);
                }
            } else if (*p == '?') {
                char buf[16];

                p++;
                snprintf(buf, sizeof(buf), "\r\n%03d",
                         n < ARRAY_SIZE(m->sreg) ? m->sreg[n] : 0);
                modem_puts(m, buf);
            }
            break;
        case 'I':
            n = modem_number(&p);
            modem_puts(m, n == 3 ? "\r\nCX81801-MSNTV2" : "\r\n56000");
            break;
        case 'D':
        case 'A':
            /* nothing behind the line yet */
            modem_result(m, RESULT_NO_CARRIER);
            return;
        default:
            /* other settings (H, L, M, X, \N, %C, +MS, ...): accepted */
            if (c == '\\' || c == '%' || c == '+' || c == '#' || c == '-') {
                while (*p && !qemu_isdigit(*p) && *p != '=' && *p != ' ') {
                    p++;
                }
                if (*p == '=') {
                    p++;
                    while (*p && *p != ';') {
                        p++;
                    }
                    if (*p == ';') {
                        p++;
                    }
                }
            }
            modem_number(&p);
            break;
        }
    }
    modem_result(m, result);
}

static int modem_chr_write(Chardev *chr, const uint8_t *buf, int len)
{
    MSNTV2ModemChardev *m = MSNTV2_MODEM_CHARDEV(chr);
    int i;

    for (i = 0; i < len; i++) {
        char c = buf[i];

        if (m->echo) {
            modem_put(m, &c, 1);
        }
        if (c == m->sreg[3]) {
            m->line[m->line_len] = 0;
            if (m->line_len >= 2 && qemu_toupper(m->line[0]) == 'A' &&
                qemu_toupper(m->line[1]) == 'T') {
                int k;

                for (k = 0; k < m->line_len; k++) {
                    m->line[k] = qemu_toupper(m->line[k]);
                }
                modem_command(m, m->line);
            }
            m->line_len = 0;
        } else if (c == m->sreg[5]) {
            if (m->line_len) {
                m->line_len--;
            }
        } else if (c != m->sreg[4] && m->line_len < MODEM_LINE_MAX - 1) {
            m->line[m->line_len++] = c;
        }
    }
    return len;
}

static int modem_chr_ioctl(Chardev *chr, int cmd, void *arg)
{
    switch (cmd) {
    case CHR_IOCTL_SERIAL_GET_TIOCM:
        *(int *)arg = CHR_TIOCM_CTS | CHR_TIOCM_DSR;
        return 0;
    case CHR_IOCTL_SERIAL_SET_TIOCM:
    case CHR_IOCTL_SERIAL_SET_PARAMS:
    case CHR_IOCTL_SERIAL_SET_BREAK:
        return 0;
    }
    return -ENOTSUP;
}

static void modem_chr_accept_input(Chardev *chr)
{
    modem_kick(MSNTV2_MODEM_CHARDEV(chr));
}

static bool modem_chr_open(Chardev *chr, ChardevBackend *backend,
                           Error **errp)
{
    MSNTV2ModemChardev *m = MSNTV2_MODEM_CHARDEV(chr);

    m->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, modem_drain, m);
    modem_defaults(m);
    return true;
}

static void modem_chr_finalize(Object *obj)
{
    MSNTV2ModemChardev *m = MSNTV2_MODEM_CHARDEV(obj);

    if (m->timer) {
        timer_free(m->timer);
    }
}

static void modem_chr_class_init(ObjectClass *oc, const void *data)
{
    ChardevClass *cc = CHARDEV_CLASS(oc);

    cc->chr_open = modem_chr_open;
    cc->chr_write = modem_chr_write;
    cc->chr_ioctl = modem_chr_ioctl;
    cc->chr_accept_input = modem_chr_accept_input;
}

static const TypeInfo modem_chr_info = {
    .name = TYPE_MSNTV2_MODEM_CHARDEV,
    .parent = TYPE_CHARDEV,
    .instance_size = sizeof(MSNTV2ModemChardev),
    .instance_finalize = modem_chr_finalize,
    .class_init = modem_chr_class_init,
};

Chardev *msntv2_modem_new(Error **errp)
{
    ChardevBackend *backend = g_new0(ChardevBackend, 1);
    Chardev *chr;

    backend->type = CHARDEV_BACKEND_KIND_NULL;
    backend->u.null.data = g_new0(ChardevCommon, 1);
    chr = qemu_chardev_new("msntv2-modem", TYPE_MSNTV2_MODEM_CHARDEV, backend,
                           NULL, errp);
    qapi_free_ChardevBackend(backend);
    return chr;
}

static void modem_register_types(void)
{
    type_register_static(&modem_chr_info);
}

type_init(modem_register_types)
