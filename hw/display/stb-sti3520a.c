/*
 * STB Tulsa: a stubbed STi3520A on select 9 (video) and select 10 (audio).
 * Registers DERIVED FROM THE FIRMWARE; see stb-sti3520a.h and ref/board.md.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "stb-sti3520a.h"

#define ES_MASK (STB_STI_ES_SIZE - 1)

/* Video status bits, low byte (+0x63), as the ISR (Apr 0xa02de0b8) uses them. */
#define ST_HEADER   0x01    /* start-code (header) hit: ISR arm 0xa02de548 */
#define ST_VSYNC_A  0x20    /* vertical sync, one field parity: 0xa02de2a8  */
#define ST_VSYNC_B  0x40    /* the other parity: 0xa02de340                 */
#define ST_BBF      0x08    /* bit-buffer level >= +0x1a/+0x1b: 0xa02de850  */
#define CTL01_DEC   0x20    /* +0x01 bit 5: decode enable (0xa02df56c)      */
/*
 * Audio status bit 14: the LISR 0xa02d93d8 counts it as a decoded frame
 * (advances the stream time by obj+0x40) and, when audio is the A/V
 * master (decoder obj +0x7b8, set for PLAY_AUDIO by the player 0xa02e7d24),
 * posts PLAYING on the first one (0xa02d9674).
 */
#define AST_FRAME   0x4000
#define STI_FIELD_NS 16683333ull         /* NTSC field, 1001/60000 s     */

void sti_init(STBSti *s)
{
    memset(s, 0, sizeof(*s));
    s->es = g_malloc0(STB_STI_ES_SIZE);
    sti_reset(s);
}

void sti_free(STBSti *s)
{
    g_free(s->es);
    s->es = NULL;
}

void sti_reset(STBSti *s)
{
    memset(s->status, 0, sizeof(s->status));
    memset(s->mask, 0, sizeof(s->mask));
    s->r25 = 0;
    s->ctl01 = 0;
    s->ctl03 = 0;
    s->pictures = 0;
    s->bbt = 0;
    s->bbf_above = false;
    s->vsyncs = 0;
    memset(s->bb_level, 0, sizeof(s->bb_level));
    memset(s->bb_peak, 0, sizeof(s->bb_peak));
    s->es_w = s->scan = s->hdr = 0;
    /*
     * The detector runs without being asked: the firmware never writes the
     * +0x69 search command before the first header interrupt it waits for
     * (vm/play-2.trace).  Datasheet p.9: it starts on user command and
     * "whenever the decoding of a new picture starts".
     */
    s->searching = true;
    s->hdr_pending = false;
    s->a_status = s->a_mask = 0;
    s->a_run = false;
    s->a_frames = 0;
    s->a_frame_bytes = s->a_frame_ns = 0;
    s->a_clock_ns = 0;
    s->a_sync_n = 0;
    s->hits = 0;
    s->last_code = 0;
}

/*
 * The start-code detector (datasheet p.9 III.3.2): parse the bitstream for
 * start codes of the picture layer and above - picture 0x00, user data 0xb2,
 * sequence 0xb3, sequence error 0xb4, extension 0xb5, sequence end 0xb7, GOP
 * 0xb8 (the values the ISR dispatches on) - stop, and raise the header
 * interrupt.  Slice start codes (0x01..0xaf) are below the picture layer and
 * are skipped.
 *
 * The header FIFO then returns the stream from the 16-bit word holding the
 * start-code value: the ISR's header-word reader (0xa02db32c) treats a first
 * byte of 0x01 as "the value is in the low byte" (obj+0x116 = 8), which is
 * the last byte of 00 00 01 when the value sits at an odd ES offset.
 */
/*
 * The header behind a start code is read out of the bit buffer, so it can
 * only be handed over once it has arrived.  Report the start code at ES
 * offset p only when the next start code (any value) is in the buffer, or
 * when STI_HDR_SPAN bytes follow it.  BELIEVED, not documented: without it
 * the firmware's header reader (0xa02db32c) polls +0x65 for words that the
 * Demux task, unable to run while the ISR spins, never delivers, and posts
 * error 0x10a (vm/play-3.log).
 */
#define STI_HDR_SPAN 256

static bool sti_header_complete(const STBSti *s, uint64_t p)
{
    if (s->es[p & ES_MASK] == 0xb7) {
        return true;    /* sequence_end_code has no header data behind it */
    }
    if (s->es_w >= p + STI_HDR_SPAN) {
        return true;
    }
    for (uint64_t q = p + 3; q < s->es_w; q++) {
        if (s->es[q & ES_MASK] == 1 && s->es[(q - 1) & ES_MASK] == 0 &&
            s->es[(q - 2) & ES_MASK] == 0) {
            return true;
        }
    }
    return false;
}

static void sti_scan(STBSti *s)
{
    uint64_t lo;

    if (!s->searching) {
        return;
    }
    lo = s->es_w > STB_STI_ES_SIZE ? s->es_w - STB_STI_ES_SIZE : 0;
    if (s->scan < lo + 3) {
        s->scan = lo + 3;
    }
    for (; s->scan < s->es_w; s->scan++) {
        uint64_t p = s->scan;
        uint8_t v = s->es[p & ES_MASK];

        if (s->es[(p - 1) & ES_MASK] != 1 || s->es[(p - 2) & ES_MASK] != 0 ||
            s->es[(p - 3) & ES_MASK] != 0) {
            continue;
        }
        if (v != 0x00 && (v < 0xb2 || v > 0xb8 || v == 0xb6)) {
            continue;               /* slice (or reserved): not a header */
        }
        if (!sti_header_complete(s, p)) {
            return;                 /* wait for the rest of the header */
        }
        s->hdr = p & ~1ull;
        s->scan = p + 1;
        s->searching = false;
        s->hdr_pending = true;
        s->last_code = v;
        s->hits++;
        s->status[1] |= ST_HEADER;
        return;
    }
}

/*
 * Bit 3: the video bit buffer has filled to the threshold in +0x1a/+0x1b
 * (256-byte units).  The firmware programs it from the sequence header's
 * VBV size (0x0190 for mpegtest.mpg), enables bit 3, and on the interrupt
 * enables decoding (+0x01 bit 5).  Edge on crossing (derived).
 */
static void sti_bbf(STBSti *s)
{
    bool above = s->bbt && s->bb_level[0] / 256 >= s->bbt;

    if (above && !s->bbf_above) {
        s->status[1] |= ST_BBF;
    }
    s->bbf_above = above;
}

static uint8_t bb_byte(const STBSti *s, unsigned which, bool lo)
{
    uint64_t u = s->bb_level[which] / 256;

    if (u > 0x3fff) {
        u = 0x3fff;
    }
    return lo ? (u & 0xff) : (u >> 8);
}

bool sti_modelled(STBSti *s, unsigned half, unsigned reg)
{
    if (half != 0) {
        return reg == 0x1a || reg == 0x1b || reg == 0x1c || reg == 0x1d ||
               reg == 0x2e;
    }
    switch (reg) {
    case 0x3c: case 0x3d: case 0x60: case 0x61: case 0x62: case 0x63:
    case 0x16: case 0x17: case 0x1e: case 0x1f:
    case 0x64: case 0x65: case 0x66: case 0x69:
    case 0x01: case 0x1a: case 0x1b: case 0x03:
        return true;
    case 0x25:
        return s->readback25;
    default:
        return false;
    }
}

static int status_index(unsigned reg)
{
    return reg == 0x62 ? 0 : reg == 0x63 ? 1 : reg == 0x3d ? 2 : -1;
}

static int mask_index(unsigned reg)
{
    return reg == 0x60 ? 0 : reg == 0x61 ? 1 : reg == 0x3c ? 2 : -1;
}

bool sti_read(STBSti *s, unsigned half, unsigned reg, uint8_t *val)
{
    int k;

    if (!sti_modelled(s, half, reg)) {
        return false;
    }
    if (half != 0) {
        switch (reg) {
        case 0x1a:
            *val = s->a_status & 0xff;
            s->a_status &= 0xff00;          /* read-to-clear, believed */
            return true;
        case 0x1b:
            *val = s->a_status >> 8;
            s->a_status &= 0x00ff;
            return true;
        case 0x1c: *val = s->a_mask & 0xff; return true;
        case 0x1d: *val = s->a_mask >> 8;   return true;
        case 0x2e: *val = s->a_run;         return true;
        }
        return false;
    }
    if ((k = status_index(reg)) >= 0) {
        *val = s->status[k];
        s->status[k] = 0;                   /* read-to-clear */
        return true;
    }
    if ((k = mask_index(reg)) >= 0) {
        *val = s->mask[k];
        return true;
    }
    switch (reg) {
    case 0x16: *val = bb_byte(s, 0, false); return true;
    case 0x17: *val = bb_byte(s, 0, true);  return true;
    case 0x1e: *val = bb_byte(s, 1, false); return true;
    case 0x1f: *val = bb_byte(s, 1, true);  return true;
    case 0x25: *val = s->r25;               return true;
    case 0x01: *val = s->ctl01;             return true;
    case 0x03: *val = s->ctl03;             return true;
    case 0x1a: *val = s->bbt >> 8;          return true;
    case 0x1b: *val = s->bbt & 0xff;        return true;
    case 0x64: *val = 0;                    return true;
    case 0x65:
        /* bit 2: header FIFO not ready (0xa02df310 waits while it is set) */
        *val = s->hdr < s->es_w ? 0 : 0x04;
        return true;
    case 0x66:
        s->hdr_pending = false;
        *val = s->hdr < s->es_w ? s->es[s->hdr++ & ES_MASK] : 0;
        return true;
    case 0x69:
        *val = 0;
        return true;
    }
    return false;
}

bool sti_write(STBSti *s, unsigned half, unsigned reg, uint8_t val)
{
    int k;

    if (!sti_modelled(s, half, reg)) {
        return false;
    }
    if (half != 0) {
        switch (reg) {
        case 0x1c: s->a_mask = (s->a_mask & 0xff00) | val;              break;
        case 0x1d: s->a_mask = (s->a_mask & 0x00ff) | (val << 8);       break;
        case 0x2e:
            /*
             * Stopping the decoder (init and stop write 0, start/resume 1)
             * flushes its bit buffer and forgets the stream's pace, so a
             * play is timed from its own first audio header and not from
             * the self-test's 4 KiB CD-port pattern (section 175).
             * Believed: no register map says which write flushes.
             */
            if (!(val & 1)) {
                s->bb_level[1] = 0;
                s->a_frame_bytes = s->a_frame_ns = 0;
                s->a_clock_ns = 0;
                s->a_sync_n = 0;
            }
            s->a_run = val & 1;
            break;
        }
        return true;                /* status: read-only, write ignored */
    }
    if ((k = mask_index(reg)) >= 0) {
        s->mask[k] = val;
        return true;
    }
    switch (reg) {
    case 0x25:
        s->r25 = val;
        return true;
    case 0x01:
        s->ctl01 = val;
        return true;
    case 0x03:
        /*
         * Bit 0: decode the next picture.  Written 1 (with the picture
         * pointers in +0x04..+0x07, 0xa02df14c) and back to 0 (0xa02df108).
         * Decoding a new picture restarts the start-code search (datasheet
         * p.9 III.3.2), so the next header is found one picture ahead.
         * A header already reported but not yet read out is kept: the ISR
         * can start a decode between seeing a GOP hit and reading it
         * (vm/play-13.trace), and losing that GOP leaves obj+0xf2 (the
         * display epoch) stale, so the frame-slot allocator 0xa02da6d0
         * finds no picture and posts error 0x105 (vm/play-12.log).
         * Derived from the firmware's sequence; believed.
         */
        if ((val & 1) && !(s->ctl03 & 1) && (s->ctl01 & CTL01_DEC)) {
            s->pictures++;
            if (!s->hdr_pending) {
                s->searching = true;
                sti_scan(s);
            }
        }
        s->ctl03 = val;
        return true;
    case 0x1a:
        s->bbt = (s->bbt & 0x00ff) | (val << 8);
        sti_bbf(s);
        return true;
    case 0x1b:
        s->bbt = (s->bbt & 0xff00) | val;
        sti_bbf(s);
        return true;
    case 0x69:
        /*
         * Bit 0: search for the next start code (0xa02df128 writes 1 after
         * every header it has read).  The quantiser-table loader also uses
         * this register (2 / 0 around 64 bytes to +0x76), so only bit 0 is
         * acted on.
         */
        if (val & 1) {
            s->searching = true;
            sti_scan(s);
        }
        return true;
    }
    return true;    /* status, levels: read-only, write ignored */
}

/*
 * The first MPEG-1 audio frame header in what reaches the audio port (whole
 * PES packets, i960.md 13) sets the stub decoder's pace: Layer II/III
 * 144*bitrate/fs bytes per 1152/fs s, Layer I 4*(12*bitrate/fs) per 384/fs.
 * Not a decoder: playback stays stubbed; this only times the bit buffer and
 * the frame interrupt.  MPEG-2 LSF headers are not recognised (believed
 * unneeded: the firmware's sample-rate switch at 0xa02d94b0 knows 44.1, 48
 * and 32 kHz only).
 */
static bool sti_audio_header(STBSti *s, uint8_t b0, uint8_t b1, uint8_t b2)
{
    static const uint16_t br[3][15] = {
        { 0, 32, 64, 96, 128, 160, 192, 224, 256, 288, 320, 352, 384, 416,
          448 },                                            /* Layer I   */
        { 0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320,
          384 },                                            /* Layer II  */
        { 0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256,
          320 },                                            /* Layer III */
    };
    static const uint32_t fs[3] = { 44100, 48000, 32000 };
    unsigned layer = (b1 >> 1) & 3, bri = b2 >> 4, fsi = (b2 >> 2) & 3;
    uint32_t rate, hz;

    if (b0 != 0xff || (b1 & 0xf8) != 0xf8 || layer == 0 || bri == 0 ||
        bri == 15 || fsi == 3) {
        return false;                   /* MPEG-1 only, see above */
    }
    rate = br[3 - layer][bri] * 1000;
    hz = fs[fsi];
    if (layer == 3) {                   /* Layer I */
        s->a_frame_bytes = 4 * (12 * rate / hz);
        s->a_frame_ns = (uint32_t)(384ull * 1000000000ull / hz);
    } else {
        s->a_frame_bytes = 144 * rate / hz;
        s->a_frame_ns = (uint32_t)(1152ull * 1000000000ull / hz);
    }
    return true;
}

void sti_cd_write(STBSti *s, unsigned which, const uint8_t *buf, size_t len)
{
    if (which == 1 && !s->a_frame_bytes) {
        for (size_t i = 0; i < len && !s->a_frame_bytes; i++) {
            s->a_sync[0] = s->a_sync[1];
            s->a_sync[1] = s->a_sync[2];
            s->a_sync[2] = buf[i];
            if (++s->a_sync_n >= 3) {
                sti_audio_header(s, s->a_sync[0], s->a_sync[1], s->a_sync[2]);
            }
        }
    }
    s->bb_level[which] += len;
    if (s->bb_level[which] > s->bb_peak[which]) {
        s->bb_peak[which] = s->bb_level[which];
    }
    if (which == 0) {
        sti_bbf(s);
        for (size_t i = 0; i < len; i++) {
            s->es[(s->es_w + i) & ES_MASK] = buf[i];
        }
        s->es_w += len;
        sti_scan(s);
        if (s->ops.video_es) {
            s->ops.video_es(s->ops.opaque, buf, len);
        }
    } else if (s->ops.audio_es) {
        s->ops.audio_es(s->ops.opaque, buf, len);
    }
}

/*
 * Per NTSC field: the bit buffers drain at the harness's per-field rates
 * (8342 B video, 401 B audio, section 131.3) and the vertical sync raises
 * status bit 5 or 6, alternating.
 */
void sti_fields(STBSti *s, uint64_t n)
{
    static const uint64_t drain[2] = { 8342, 401 };

    /*
     * Decoded-frame events (status bit 14) while the audio decoder runs:
     * the firmware counts them and starts PLAYING on the first.  The pace
     * comes from the stream's own audio header (sti_audio_header); the
     * mapping "one event per audio frame" is believed.
     */
    if (s->a_run && s->a_frame_bytes) {
        /* paced: one frame of bytes and one bit-14 event per frame time */
        s->a_clock_ns += n * STI_FIELD_NS;
        while (s->a_clock_ns >= s->a_frame_ns &&
               s->bb_level[1] >= s->a_frame_bytes) {
            s->a_clock_ns -= s->a_frame_ns;
            s->bb_level[1] -= s->a_frame_bytes;
            s->a_status |= AST_FRAME;
            s->a_frames++;
        }
        if (s->bb_level[1] < s->a_frame_bytes) {
            s->a_clock_ns = 0;          /* starved: no credit builds up */
        }
    }
    for (unsigned i = 0; i < 2; i++) {
        uint64_t d = drain[i] * n;

        if (i == 0 && !(s->ctl01 & CTL01_DEC)) {
            continue;       /* the video buffer drains only while decoding */
        }
        if (i == 1 && s->a_run && s->a_frame_bytes) {
            continue;       /* paced above */
        }
        s->bb_level[i] = s->bb_level[i] > d ? s->bb_level[i] - d : 0;
    }
    sti_bbf(s);
    for (uint64_t i = 0; i < n && i < 2; i++) {
        s->status[1] |= (s->vsyncs++ & 1) ? ST_VSYNC_B : ST_VSYNC_A;
    }
    s->vsyncs += n > 2 ? n - 2 : 0;
}

bool sti_irq_video(const STBSti *s)
{
    for (unsigned i = 0; i < 3; i++) {
        if (s->status[i] & s->mask[i]) {
            return true;
        }
    }
    return false;
}

bool sti_irq_audio(const STBSti *s)
{
    return (s->a_status & s->a_mask) != 0;
}
