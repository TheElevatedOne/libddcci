#define _GNU_SOURCE

#include "ddcci_priv.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ---------- time ---------- */

void ddcci_sleep_ms(unsigned ms)
{
    struct timespec ts;

    if (ms == 0)
        return;
    ts.tv_sec = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)(ms % 1000u) * 1000000L;
    while (nanosleep(&ts, &ts) != 0) {
        if (errno != EINTR)
            break;
    }
}

long long ddcci_mono_ms(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    return (long long)ts.tv_sec * 1000LL + (long long)(ts.tv_nsec / 1000000L);
}

/* ---------- strings and numbers ---------- */

static bool ascii_is_digit(char c)
{
    return c >= '0' && c <= '9';
}

static bool ascii_is_alnum(char c)
{
    return ascii_is_digit(c) || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

static int ascii_hex_value(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

static char ascii_lower(char c)
{
    if (c >= 'A' && c <= 'Z')
        return (char)(c - 'A' + 'a');
    return c;
}

bool ddcci_strlcpy(char *dst, const char *src, size_t n)
{
    size_t len;

    if (!dst || n == 0)
        return false;
    if (!src)
        src = "";
    len = strnlen(src, n);
    if (len >= n) {
        memcpy(dst, src, n - 1);
        dst[n - 1] = '\0';
        return false;
    }
    memcpy(dst, src, len + 1);
    return true;
}

bool ddcci_parse_uint(const char *s, unsigned long max, unsigned long *out,
                      const char **end)
{
    unsigned long v = 0;

    if (!s || !out || !ascii_is_digit(*s))
        return false;
    for (; ascii_is_digit(*s); s++) {
        unsigned long digit = (unsigned long)(*s - '0');

        /* digit > max would wrap the subtraction below. */
        if (digit > max || v > (max - digit) / 10ul)
            return false;
        v = v * 10ul + digit;
    }
    *out = v;
    if (end)
        *end = s;
    return true;
}

bool ddcci_ascii_icontains(const char *hay, const char *needle)
{
    size_t n;

    if (!hay || !needle || !needle[0])
        return false;
    n = strlen(needle);
    for (; *hay; hay++) {
        size_t i;

        /* hay[i] == '\0' never matches a needle byte, so this stops at the
         * end of hay before reading past it. */
        for (i = 0; i < n; i++) {
            if (ascii_lower(hay[i]) != ascii_lower(needle[i]))
                break;
        }
        if (i == n)
            return true;
    }
    return false;
}

bool ddcci_parse_decimal(const char *s, double *out)
{
    double v = 0.0, place = 0.1;
    bool digits = false;

    if (!s || !out)
        return false;
    while (*s == ' ' || *s == '\t')
        s++;
    for (; ascii_is_digit(*s); s++) {
        digits = true;
        /* Far above any clamp already; stop before the double loses digits. */
        if (v < 1e9)
            v = v * 10.0 + (double)(*s - '0');
    }
    if (*s == '.' || *s == ',') {
        for (s++; ascii_is_digit(*s); s++) {
            digits = true;
            v += (double)(*s - '0') * place;
            place /= 10.0;
        }
    }
    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r')
        s++;
    if (!digits || *s)
        return false;
    *out = v;
    return true;
}

/* ---------- sleep scale ---------- */

bool ddcci_scale_from_double(double x, unsigned *num)
{
    /* !(x > 0) also rejects NaN, which would make the cast below undefined. */
    if (!num || !(x > 0.0))
        return false;
    if (x < DDCCI_SCALE_MIN / 100.0)
        x = DDCCI_SCALE_MIN / 100.0;
    if (x > DDCCI_SCALE_MAX / 100.0)
        x = DDCCI_SCALE_MAX / 100.0;
    *num = (unsigned)(x * 100.0 + 0.5);
    return true;
}

unsigned ddcci_default_scale_num(void)
{
    const char *env = getenv("DDCCI_SLEEP_MULTIPLIER");
    unsigned num = DDCCI_SCALE_DEFAULT;
    double x;

    /* Not strtod(): in a process that called setlocale() with a comma
     * locale, strtod("0.5") stops at the dot and yields 0. */
    if (!env || !ddcci_parse_decimal(env, &x))
        return num;
    (void)ddcci_scale_from_double(x, &num);
    return num;
}

unsigned ddcci_scale_ms(const struct ddcci_display *d, unsigned base_ms)
{
    unsigned num;
    unsigned long v;

    if (base_ms == 0)
        return 0;
    num = (d && d->scale_num) ? d->scale_num : DDCCI_SCALE_DEFAULT;
    v = ((unsigned long)base_ms * num) / 100ul;
    if (v == 0)
        v = 1;
    if (v > 60000ul)
        v = 60000ul;
    return (unsigned)v;
}

/* ---------- framing ---------- */

uint8_t ddcci_xor(uint8_t init, const uint8_t *p, size_t n)
{
    size_t i;

    if (!p)
        return init;
    for (i = 0; i < n; i++)
        init ^= p[i];
    return init;
}

uint8_t ddcci_write_checksum(const uint8_t *payload, size_t n)
{
    return ddcci_xor(DDCCI_DISP_WRITE, payload, n);
}

bool ddcci_read_checksum_ok(const uint8_t *frame, size_t n)
{
    if (!frame || n < 2)
        return false;
    /* VESA: seed 0x50, XOR every received byte including the checksum → 0. */
    return ddcci_xor(DDCCI_HOST_XOR, frame, n) == 0;
}

/* Declared frame length from the header, or 0 when the header is not a
 * display-to-host frame. */
static size_t frame_declared_len(const uint8_t *buf, size_t n)
{
    if (!buf || n < 3)
        return 0;
    if (buf[0] != DDCCI_DISP_WRITE || (buf[1] & DDCCI_LENGTH_FLAG) == 0)
        return 0;
    return 2u + (size_t)(buf[1] & DDCCI_LENGTH_MASK) + 1u;
}

bool ddcci_frame_split(const uint8_t *buf, size_t n, size_t *flen, bool *is_null)
{
    size_t need = frame_declared_len(buf, n);

    if (flen)
        *flen = 0;
    if (is_null)
        *is_null = false;
    if (need == 0 || need > n || !ddcci_read_checksum_ok(buf, need))
        return false;
    if (flen)
        *flen = need;
    if (is_null)
        *is_null = (need == 3u);
    return true;
}

static size_t pack_frame(const uint8_t *data, size_t n,
                         uint8_t out[static DDCCI_PACKET_MAX])
{
    /* Header (2) + data + checksum (1) must fit. */
    if (n == 0 || n + 3u > DDCCI_PACKET_MAX)
        return 0;

    out[0] = DDCCI_HOST_ADDR;
    out[1] = (uint8_t)(DDCCI_LENGTH_FLAG | n);
    memcpy(out + 2, data, n);
    out[2 + n] = ddcci_write_checksum(out, 2 + n);
    return 3 + n;
}

size_t ddcci_pack_getvcp(uint8_t opcode, uint8_t out[static DDCCI_PACKET_MAX])
{
    const uint8_t data[] = { DDCCI_CMD_GETVCP, opcode };

    return pack_frame(data, sizeof(data), out);
}

size_t ddcci_pack_setvcp(uint8_t opcode, uint16_t value,
                         uint8_t out[static DDCCI_PACKET_MAX])
{
    const uint8_t data[] = {
        DDCCI_CMD_SETVCP, opcode,
        (uint8_t)(value >> 8), (uint8_t)(value & 0xFFu)
    };

    return pack_frame(data, sizeof(data), out);
}

size_t ddcci_pack_caps(uint16_t offset, uint8_t out[static DDCCI_PACKET_MAX])
{
    const uint8_t data[] = {
        DDCCI_CMD_CAPS, (uint8_t)(offset >> 8), (uint8_t)(offset & 0xFFu)
    };

    return pack_frame(data, sizeof(data), out);
}

size_t ddcci_pack_save(uint8_t out[static DDCCI_PACKET_MAX])
{
    const uint8_t data[] = { DDCCI_CMD_SAVE };

    return pack_frame(data, sizeof(data), out);
}

/* A frame that did not split: tell a checksum error apart from garbage. */
static ddcci_status_t classify_bad_frame(const uint8_t *frame, size_t n)
{
    size_t need = frame_declared_len(frame, n);

    if (need != 0 && need <= n && !ddcci_read_checksum_ok(frame, need))
        return DDCCI_ERR_CHECKSUM;
    return DDCCI_ERR_PARSE;
}

/* Validated payload of a reply: p[0..len-1], len >= 1. */
static ddcci_status_t frame_payload(const uint8_t *frame, size_t n,
                                    const uint8_t **p, size_t *len)
{
    size_t flen = 0;
    bool is_null = false;

    if (!ddcci_frame_split(frame, n, &flen, &is_null))
        return classify_bad_frame(frame, n);
    if (is_null)
        return DDCCI_ERR_TIMEOUT;
    *p = frame + 2;
    *len = flen - 3u;
    return DDCCI_OK;
}

void ddcci_feature_clear(ddcci_feature *f)
{
    if (f)
        memset(f, 0, sizeof(*f));
}

ddcci_status_t ddcci_unpack_getvcp(const uint8_t *frame, size_t n,
                                   uint8_t opcode, ddcci_feature *out)
{
    const uint8_t *p = NULL;
    size_t len = 0;
    ddcci_status_t st;

    if (!frame || !out)
        return DDCCI_ERR_INVALID_ARG;
    ddcci_feature_clear(out);
    out->opcode = opcode;

    st = frame_payload(frame, n, &p, &len);
    if (st != DDCCI_OK)
        return st;

    /* p: 02 rc opcode type maxH maxL curH curL */
    if (p[0] != DDCCI_CMD_GETVCP_REP)
        return DDCCI_ERR_PARSE;
    /* A short "unsupported" reply is still a real answer, not a null message. */
    if (len >= 2 && p[1] == DDCCI_RC_UNSUPPORTED) {
        if (len >= 3 && p[2] != opcode)
            return DDCCI_ERR_PARSE;
        return DDCCI_ERR_UNSUPPORTED;
    }
    if (len < 8 || p[1] != DDCCI_RC_NO_ERROR || p[2] != opcode)
        return DDCCI_ERR_PARSE;

    out->present = true;
    out->from_probe = true;
    out->type = p[3];
    out->maximum = (uint16_t)(((unsigned)p[4] << 8) | p[5]);
    out->current = (uint16_t)(((unsigned)p[6] << 8) | p[7]);
    return DDCCI_OK;
}

ddcci_status_t ddcci_unpack_caps_any(const uint8_t *frame, size_t n,
                                     const uint8_t **data, size_t *dlen,
                                     uint16_t *got_off)
{
    const uint8_t *p = NULL;
    size_t len = 0;
    ddcci_status_t st;

    if (!frame || !data || !dlen || !got_off)
        return DDCCI_ERR_INVALID_ARG;
    *data = NULL;
    *dlen = 0;
    *got_off = 0;

    st = frame_payload(frame, n, &p, &len);
    if (st != DDCCI_OK)
        return st;

    /* p: E3 offH offL data... */
    if (len < 3 || p[0] != DDCCI_CMD_CAPS_REP)
        return DDCCI_ERR_PARSE;

    *got_off = (uint16_t)(((unsigned)p[1] << 8) | p[2]);
    *data = p + 3;
    *dlen = len - 3;
    return DDCCI_OK;
}

ddcci_status_t ddcci_unpack_caps(const uint8_t *frame, size_t n,
                                 uint16_t expect_off,
                                 const uint8_t **data, size_t *dlen)
{
    uint16_t got = 0;
    ddcci_status_t st;

    st = ddcci_unpack_caps_any(frame, n, data, dlen, &got);
    if (st != DDCCI_OK)
        return st;
    if (got != expect_off) {
        *data = NULL;
        *dlen = 0;
        return DDCCI_ERR_PARSE;
    }
    return DDCCI_OK;
}

/* ---------- capabilities assembly ---------- */

ddcci_status_t ddcci_caps_append(char **buf, size_t *len, size_t *cap,
                                 const uint8_t *data, size_t dlen, bool *done)
{
    const uint8_t *nul;
    size_t use, need;

    if (!buf || !len || !cap || !done)
        return DDCCI_ERR_INVALID_ARG;
    *done = false;
    if (dlen && !data)
        return DDCCI_ERR_INVALID_ARG;
    if (*len > DDCCI_CAPS_MAX || (*buf && *len >= *cap))
        return DDCCI_ERR_INVALID_ARG;
    /* No buffer yet: there is nothing to keep, whatever the caller passed. */
    if (!*buf) {
        *len = 0;
        *cap = 0;
    }

    nul = dlen ? memchr(data, 0, dlen) : NULL;
    use = nul ? (size_t)(nul - data) : dlen;
    if (nul)
        *done = true;
    if (use > DDCCI_CAPS_MAX - *len) {
        use = DDCCI_CAPS_MAX - *len;
        *done = true;
    }
    if (use == 0)
        return DDCCI_OK;

    need = *len + use + 1u;
    if (need > *cap) {
        size_t nc = *cap ? *cap : 256u;
        char *grow;

        while (nc < need)
            nc *= 2u;
        if (nc > DDCCI_CAPS_MAX + 1u)
            nc = DDCCI_CAPS_MAX + 1u;
        grow = realloc(*buf, nc);
        if (!grow)
            return DDCCI_ERR_NOMEM;
        *buf = grow;
        *cap = nc;
    }
    memcpy(*buf + *len, data, use);
    *len += use;
    (*buf)[*len] = '\0';
    return DDCCI_OK;
}

void ddcci_caps_asm_init(ddcci_caps_asm *a)
{
    if (a)
        memset(a, 0, sizeof(*a));
}

void ddcci_caps_asm_free(ddcci_caps_asm *a)
{
    if (!a)
        return;
    free(a->buf);
    ddcci_caps_asm_init(a);
}

ddcci_status_t ddcci_caps_feed(ddcci_caps_asm *a, uint16_t got_off,
                               const uint8_t *data, size_t dlen, bool *done)
{
    const uint8_t *nul;
    size_t step;
    bool saw_end = false;
    ddcci_status_t st;

    if (!a || !done || (dlen && !data))
        return DDCCI_ERR_INVALID_ARG;
    *done = false;

    /* An empty fragment is the end of the string. */
    if (dlen == 0) {
        *done = true;
        return DDCCI_OK;
    }

    if (got_off != a->offset) {
        /* The panel replayed the start of the string, or answered the wrong
         * offset twice. Keep what was assembled; never splice a fragment in
         * at the wrong place. */
        if ((got_off == 0 && a->offset != 0) || a->retried_offset) {
            *done = true;
            return DDCCI_OK;
        }
        a->retried_offset = true;
        return DDCCI_OK;
    }
    a->retried_offset = false;

    /* The next offset counts the NUL terminator too. */
    nul = memchr(data, 0, dlen);
    step = nul ? (size_t)(nul - data) + 1u : dlen;

    st = ddcci_caps_append(&a->buf, &a->len, &a->cap, data, dlen, &saw_end);
    if (st != DDCCI_OK)
        return st;

    a->offset += (unsigned)step;
    a->fragments++;
    if (saw_end || a->offset >= DDCCI_CAPS_MAX ||
        a->fragments >= DDCCI_CAPS_FRAGS_MAX)
        *done = true;
    return DDCCI_OK;
}

/* ---------- info helpers ---------- */

void ddcci_info_reset(ddcci_info *info)
{
    if (!info)
        return;
    memset(info, 0, sizeof(*info));
    info->bus = -1;
}

void ddcci_add_vcp(ddcci_info *info, uint8_t opcode)
{
    if (!info || ddcci_info_has_vcp(info, opcode))
        return;
    if (info->n_vcp < DDCCI_ARRAY_SIZE(info->vcp_opcodes))
        info->vcp_opcodes[info->n_vcp++] = opcode;
}

bool ddcci_info_has_vcp(const ddcci_info *info, uint8_t opcode)
{
    size_t i, n;

    if (!info)
        return false;
    n = info->n_vcp;
    if (n > DDCCI_ARRAY_SIZE(info->vcp_opcodes))
        n = DDCCI_ARRAY_SIZE(info->vcp_opcodes);
    for (i = 0; i < n; i++) {
        if (info->vcp_opcodes[i] == opcode)
            return true;
    }
    return false;
}

/* ---------- EDID ---------- */

static bool edid_header_ok(const uint8_t *raw)
{
    static const uint8_t magic[8] = {
        0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00
    };

    return memcmp(raw, magic, sizeof(magic)) == 0;
}

static bool edid_block_sum_ok(const uint8_t *block)
{
    unsigned sum = 0;
    size_t i;

    for (i = 0; i < 128u; i++)
        sum += block[i];
    return (sum & 0xFFu) == 0;
}

static char mfg_letter(unsigned v)
{
    if (v >= 1 && v <= 26)
        return (char)('A' + (int)v - 1);
    return '?';
}

static void edid_copy_text(char *dst, size_t dstsz, const uint8_t *src, size_t n)
{
    size_t i, o = 0;

    for (i = 0; i < n && o + 1 < dstsz; i++) {
        unsigned char c = src[i];

        if (c == 0x0A || c == 0x00)
            break;
        if (c < 0x20 || c > 0x7E)
            continue;
        dst[o++] = (char)c;
    }
    while (o > 0 && dst[o - 1] == ' ')
        o--;
    dst[o] = '\0';
}

static void edid_parse_descriptors(const uint8_t *raw, ddcci_edid *out)
{
    size_t d;

    /* Four 18-byte descriptors at 54, 72, 90, 108. Text is bytes 5..17. */
    for (d = 0; d < 4; d++) {
        const uint8_t *desc = raw + 54 + d * 18;

        if (desc[0] || desc[1] || desc[2])
            continue;
        switch (desc[3]) {
        case 0xFC: /* monitor name, wins over 0xFE */
            edid_copy_text(out->model, sizeof(out->model), desc + 5, 13);
            break;
        case 0xFF: /* serial number text */
            if (out->serial[0] == '\0')
                edid_copy_text(out->serial, sizeof(out->serial), desc + 5, 13);
            break;
        case 0xFE: /* unspecified text */
            if (out->model[0] == '\0')
                edid_copy_text(out->model, sizeof(out->model), desc + 5, 13);
            break;
        default:
            break;
        }
    }
}

ddcci_status_t ddcci_parse_edid(const uint8_t *raw, size_t len, ddcci_edid *out)
{
    unsigned mfg;
    size_t copy, block;

    if (!raw || !out)
        return DDCCI_ERR_INVALID_ARG;
    if (len < DDCCI_EDID_LEN_MIN || !edid_header_ok(raw))
        return DDCCI_ERR_PARSE;

    memset(out, 0, sizeof(*out));
    copy = len > DDCCI_EDID_LEN_MAX ? DDCCI_EDID_LEN_MAX : len;
    /* Keep only whole 128-byte blocks so a short tail cannot fail the sum. */
    copy -= copy % 128u;
    memcpy(out->raw, raw, copy);
    out->len = copy;
    out->checksum_ok = true;
    for (block = 0; block < copy; block += 128u) {
        if (!edid_block_sum_ok(raw + block))
            out->checksum_ok = false;
    }

    mfg = ((unsigned)raw[8] << 8) | raw[9];
    out->manufacturer[0] = mfg_letter((mfg >> 10) & 0x1Fu);
    out->manufacturer[1] = mfg_letter((mfg >> 5) & 0x1Fu);
    out->manufacturer[2] = mfg_letter(mfg & 0x1Fu);
    out->manufacturer[3] = '\0';

    out->product_code = (uint16_t)(raw[10] | ((unsigned)raw[11] << 8));
    out->serial_number = (uint32_t)raw[12]
                       | ((uint32_t)raw[13] << 8)
                       | ((uint32_t)raw[14] << 16)
                       | ((uint32_t)raw[15] << 24);
    out->week = raw[16];
    out->year = (uint16_t)(1990u + raw[17]);
    out->version_major = raw[18];
    out->version_minor = raw[19];
    edid_parse_descriptors(raw, out);
    return DDCCI_OK;
}

/* ---------- capabilities string ---------- */

static bool is_tag_char(char c)
{
    return ascii_is_alnum(c) || c == '_';
}

/* Body of "tag(" (case-insensitive), i.e. the byte after the '('.
 * The tag must not be the tail of a longer word ("xvcp(" is not "vcp("). */
static const char *find_tag(const char *s, const char *tag)
{
    size_t n = strlen(tag);
    const char *p;

    for (p = s; *p; p++) {
        size_t i;

        for (i = 0; i < n; i++) {
            if (ascii_lower(p[i]) != ascii_lower(tag[i]))
                break;
        }
        if (i != n || p[n] != '(')
            continue;
        if (p != s && is_tag_char(p[-1]))
            continue;
        return p + n + 1;
    }
    return NULL;
}

/* A run of hex digits at the top level of vcp(...). Normally two digits.
 * Some panels omit the blanks ("vcp(101214)"); an even-length run is read
 * as consecutive opcodes. An odd run longer than one digit is ambiguous
 * and skipped rather than guessed at. */
static void add_hex_run(ddcci_info *out, const char *p, size_t n)
{
    size_t i;

    if (n == 1) {
        ddcci_add_vcp(out, (uint8_t)ascii_hex_value(p[0]));
        return;
    }
    if (n % 2u != 0)
        return;
    for (i = 0; i < n; i += 2) {
        int hi = ascii_hex_value(p[i]);
        int lo = ascii_hex_value(p[i + 1]);

        ddcci_add_vcp(out, (uint8_t)((hi << 4) | lo));
    }
}

static void parse_vcp_body(const char *body, ddcci_info *out)
{
    const char *p = body;
    int depth = 1;

    while (*p && depth > 0) {
        if (*p == '(') {
            depth++;
            p++;
        } else if (*p == ')') {
            depth--;
            p++;
        } else if (depth == 1 && is_tag_char(*p)) {
            const char *start = p;
            bool all_hex = true;

            for (; is_tag_char(*p); p++) {
                if (ascii_hex_value(*p) < 0)
                    all_hex = false;
            }
            /* A word such as "Brightness" is not a run of opcodes. */
            if (all_hex)
                add_hex_run(out, start, (size_t)(p - start));
        } else {
            p++;
        }
    }
}

static void parse_mccs_ver(const char *body, ddcci_info *out)
{
    const char *p = body;
    unsigned long maj = 0, min = 0;

    while (*p && *p != ')' && !ascii_is_digit(*p))
        p++;
    if (!ddcci_parse_uint(p, 0xFFul, &maj, &p))
        return;
    if (*p == '.' && !ddcci_parse_uint(p + 1, 0xFFul, &min, &p))
        return;
    out->mccs_major = (uint8_t)maj;
    out->mccs_minor = (uint8_t)min;
}

static void apply_known_features_from_caps(ddcci_info *out)
{
    static const uint8_t bri_ops[] = {
        DDCCI_VCP_BRIGHTNESS, DDCCI_VCP_BACKLIGHT, DDCCI_VCP_BACKLIGHT_WHITE
    };
    size_t i;

    for (i = 0; out->brightness.opcode == 0 && i < DDCCI_ARRAY_SIZE(bri_ops); i++) {
        if (ddcci_info_has_vcp(out, bri_ops[i]))
            out->brightness.opcode = bri_ops[i];
    }
    out->brightness.from_caps = out->brightness.opcode != 0 &&
        ddcci_info_has_vcp(out, out->brightness.opcode);
    if (out->brightness.from_caps)
        out->brightness.present = true;

    if (out->contrast.opcode == 0 &&
        ddcci_info_has_vcp(out, DDCCI_VCP_CONTRAST))
        out->contrast.opcode = DDCCI_VCP_CONTRAST;
    out->contrast.from_caps = out->contrast.opcode != 0 &&
        ddcci_info_has_vcp(out, out->contrast.opcode);
    if (out->contrast.from_caps)
        out->contrast.present = true;
}

ddcci_status_t ddcci_parse_capabilities(const char *caps, ddcci_info *out)
{
    const char *body;

    if (!caps || !out)
        return DDCCI_ERR_INVALID_ARG;

    out->n_vcp = 0;
    memset(out->vcp_opcodes, 0, sizeof(out->vcp_opcodes));
    out->mccs_major = 0;
    out->mccs_minor = 0;
    out->brightness.from_caps = false;
    out->contrast.from_caps = false;

    body = find_tag(caps, "vcp");
    if (body)
        parse_vcp_body(body, out);

    body = find_tag(caps, "mccs_ver");
    if (body)
        parse_mccs_ver(body, out);

    apply_known_features_from_caps(out);
    return DDCCI_OK;
}

const char *ddcci_strerror(ddcci_status_t st)
{
    switch (st) {
    case DDCCI_OK:              return "success";
    case DDCCI_ERR_INVALID_ARG: return "invalid argument";
    case DDCCI_ERR_NOMEM:       return "out of memory";
    case DDCCI_ERR_IO:          return "I2C I/O error";
    case DDCCI_ERR_NO_DEVICE:   return "no such display";
    case DDCCI_ERR_NO_DDC:      return "display does not support DDC/CI";
    case DDCCI_ERR_CHECKSUM:    return "DDC/CI checksum mismatch";
    case DDCCI_ERR_TIMEOUT:     return "timeout waiting for DDC/CI reply";
    case DDCCI_ERR_UNSUPPORTED: return "VCP feature not supported";
    case DDCCI_ERR_PARSE:       return "malformed DDC/CI or EDID data";
    case DDCCI_ERR_BUSY:        return "I2C bus busy";
    }
    return "unknown error";
}
