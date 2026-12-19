/*
 * libFuzzer target for everything that parses bytes from a display:
 * reply frames, capabilities fragments and strings, and EDID.
 *
 *   make fuzz && ./build/fuzz_parse -max_total_time=60
 */

#include "ddcci.h"
#include "ddcci_priv.h"

#include <stdlib.h>
#include <string.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    ddcci_feature f;
    ddcci_info info;
    ddcci_edid e;
    ddcci_caps_asm a;
    const uint8_t *frag;
    size_t dlen, flen, pos;
    uint16_t off;
    bool is_null, done = false;
    char *str;

    (void)ddcci_frame_split(data, size, &flen, &is_null);
    (void)ddcci_unpack_getvcp(data, size, size ? data[0] : 0, &f);
    (void)ddcci_unpack_caps_any(data, size, &frag, &dlen, &off);
    (void)ddcci_parse_edid(data, size, &e);

    /* The input as a capabilities string. */
    str = malloc(size + 1);
    if (!str)
        return 0;
    memcpy(str, data, size);
    str[size] = '\0';
    ddcci_info_reset(&info);
    (void)ddcci_parse_capabilities(str, &info);
    {
        double x = 0.0;
        unsigned long v = 0;

        (void)ddcci_parse_decimal(str, &x);
        (void)ddcci_parse_uint(str, size & 0xFFu, &v, NULL);
    }
    free(str);

    /* The input as a stream of fragments: [offset hi, offset lo, len, bytes]. */
    ddcci_caps_asm_init(&a);
    for (pos = 0; pos + 3 <= size && !done;) {
        uint16_t got = (uint16_t)((data[pos] << 8) | data[pos + 1]);
        size_t n = data[pos + 2];

        pos += 3;
        if (n > size - pos)
            n = size - pos;
        if (ddcci_caps_feed(&a, got, data + pos, n, &done) != DDCCI_OK)
            break;
        pos += n;
    }
    if (a.buf) {
        ddcci_info_reset(&info);
        (void)ddcci_parse_capabilities(a.buf, &info);
    }
    ddcci_caps_asm_free(&a);
    return 0;
}
