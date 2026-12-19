#define _GNU_SOURCE

#include "ddcci_priv.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const uint8_t BRI_OPS[] = {
    DDCCI_VCP_BRIGHTNESS,
    DDCCI_VCP_BACKLIGHT,
    DDCCI_VCP_BACKLIGHT_WHITE
};
static const uint8_t CON_OPS[] = { DDCCI_VCP_CONTRAST };

static bool ddc_known_absent(const ddcci_display *d)
{
    return d->ddc_checked && !d->ddc_ok;
}

/* ---------- open / close ---------- */

static ddcci_display *display_new(void)
{
    ddcci_display *d = calloc(1, sizeof(*d));

    if (!d)
        return NULL;
    d->fd = -1;
    d->bus = -1;
    d->scale_num = ddcci_default_scale_num();
    d->get_wait_ms = DDCCI_GET_WAIT_MS;
    d->caps_wait_ms = DDCCI_CAPS_WAIT_MS;
    ddcci_info_reset(&d->info);
    return d;
}

static ddcci_status_t display_open_path(ddcci_display *d, const char *path)
{
    int err = 0;
    int bus = -1;

    if (!ddcci_strlcpy(d->path, path, sizeof(d->path)))
        return DDCCI_ERR_INVALID_ARG;
    d->fd = ddcci_i2c_open(path, &err, &bus);
    if (d->fd < 0) {
        /* ENOTTY: not an i2c-dev node. EOPNOTSUPP: SMBus-only adapter. */
        if (err == ENOENT || err == ENXIO || err == ENODEV || err == ENOTTY ||
            err == EOPNOTSUPP)
            return DDCCI_ERR_NO_DEVICE;
        return DDCCI_ERR_IO;
    }
    d->bus = bus >= 0 ? bus : ddcci_bus_from_devnode(path);
    ddcci_note_identity(d);
    return DDCCI_OK;
}

ddcci_status_t ddcci_find_displays(ddcci_info **list, size_t *count)
{
    return ddcci_enum_displays(list, count);
}

void ddcci_free_info_list(ddcci_info *list)
{
    free(list);
}

ddcci_status_t ddcci_open(int bus, ddcci_display **out)
{
    char path[64];

    if (out)
        *out = NULL;
    if (bus < 0 || !out)
        return DDCCI_ERR_INVALID_ARG;
    snprintf(path, sizeof(path), "/dev/i2c-%d", bus);
    return ddcci_open_path(path, out);
}

ddcci_status_t ddcci_open_path(const char *dev_path, ddcci_display **out)
{
    ddcci_display *d;
    ddcci_status_t st;

    if (out)
        *out = NULL;
    if (!dev_path || !dev_path[0] || !out)
        return DDCCI_ERR_INVALID_ARG;

    d = display_new();
    if (!d)
        return DDCCI_ERR_NOMEM;
    st = display_open_path(d, dev_path);
    if (st != DDCCI_OK) {
        ddcci_close(d);
        return st;
    }
    *out = d;
    return DDCCI_OK;
}

ddcci_status_t ddcci_open_connector(const char *drm_connector, ddcci_display **out)
{
    char short_name[64] = "";
    ddcci_display *d = NULL;
    ddcci_status_t st;
    int bus;

    if (out)
        *out = NULL;
    if (!drm_connector || !drm_connector[0] || !out)
        return DDCCI_ERR_INVALID_ARG;

    bus = ddcci_bus_from_connector(drm_connector, short_name, sizeof(short_name));
    if (bus < 0)
        return DDCCI_ERR_NO_DEVICE;

    st = ddcci_open(bus, &d);
    if (st != DDCCI_OK)
        return st;
    if (short_name[0])
        ddcci_strlcpy(d->connector, short_name, sizeof(d->connector));
    *out = d;
    return DDCCI_OK;
}

void ddcci_close(ddcci_display *d)
{
    if (!d)
        return;
    if (d->fd >= 0)
        close(d->fd);
    free(d->caps);
    free(d);
}

void ddcci_set_sleep_scale(ddcci_display *d, double scale)
{
    if (d)
        (void)ddcci_scale_from_double(scale, &d->scale_num);
}

/* ---------- Get VCP ---------- */

ddcci_status_t ddcci_get_vcp_raw(ddcci_display *d, uint8_t opcode, ddcci_feature *out)
{
    uint8_t w[DDCCI_PACKET_MAX];
    uint8_t r[DDCCI_READ_MAX];
    size_t wn, got = 0;
    ddcci_status_t st;

    if (!d || d->fd < 0 || !out)
        return DDCCI_ERR_INVALID_ARG;
    if (ddc_known_absent(d))
        return DDCCI_ERR_NO_DDC;

    wn = ddcci_pack_getvcp(opcode, w);
    st = ddcci_transact(d, w, wn, r, sizeof(r), DDCCI_READ_GET, &got, DDCCI_KIND_GET);
    if (st != DDCCI_OK)
        return st;
    return ddcci_unpack_getvcp(r, got, opcode, out);
}

/* Try each candidate opcode until one answers. *known is set once the
 * answer is definitive (found, every candidate unsupported, or no DDC);
 * a timeout leaves it alone so a later call can retry. */
static ddcci_status_t probe_ops(ddcci_display *d, ddcci_feature *slot,
                                const uint8_t *ops, size_t nops, bool *known)
{
    size_t i;

    for (i = 0; i < nops; i++) {
        ddcci_feature got;
        ddcci_status_t st;
        bool in_caps = ddcci_info_has_vcp(&d->info, ops[i]);

        st = ddcci_get_vcp_raw(d, ops[i], &got);
        if (st == DDCCI_OK) {
            bool from_caps = in_caps || (slot->from_caps && slot->opcode == ops[i]);

            *slot = got;
            slot->opcode = ops[i];
            slot->from_caps = from_caps;
            slot->from_probe = true;
            slot->present = true;
            *known = true;
            return DDCCI_OK;
        }
        /* Only an address NACK on the write is "no DDC/CI". A read that
         * failed after the slave took the request falls through as a bus
         * error, which is not cached. */
        if (st == DDCCI_ERR_NO_DDC) {
            *known = true;
            return DDCCI_ERR_NO_DDC;
        }
        if (st == DDCCI_ERR_UNSUPPORTED) {
            if (in_caps && !slot->from_probe) {
                slot->opcode = ops[i];
                slot->from_caps = true;
                slot->present = true;
            }
            continue;
        }
        /* Timeout or a bus error: do not cache, so the caller can retry. */
        return st;
    }

    *known = true;
    return slot->present ? DDCCI_OK : DDCCI_ERR_UNSUPPORTED;
}

/* ---------- capabilities ---------- */

static bool caps_error_is_transient(ddcci_status_t st)
{
    return st == DDCCI_ERR_TIMEOUT || st == DDCCI_ERR_BUSY ||
           st == DDCCI_ERR_IO || st == DDCCI_ERR_CHECKSUM;
}

static ddcci_status_t load_caps(ddcci_display *d)
{
    ddcci_caps_asm a;
    bool done = false;

    if (d->caps_loaded && !d->caps_retryable)
        return d->caps ? DDCCI_OK : DDCCI_ERR_UNSUPPORTED;
    if (ddc_known_absent(d))
        return DDCCI_ERR_NO_DDC;

    free(d->caps);
    d->caps = NULL;
    d->caps_len = 0;
    d->caps_loaded = false;
    d->caps_retryable = false;

    ddcci_caps_asm_init(&a);
    while (!done) {
        uint8_t w[DDCCI_PACKET_MAX];
        uint8_t r[DDCCI_READ_MAX];
        const uint8_t *data = NULL;
        size_t wn, dlen = 0, got = 0;
        uint16_t got_off = 0;
        ddcci_status_t st;

        wn = ddcci_pack_caps((uint16_t)a.offset, w);
        st = ddcci_transact(d, w, wn, r, sizeof(r), DDCCI_READ_CAPS, &got,
                            DDCCI_KIND_CAPS);
        if (st == DDCCI_OK)
            st = ddcci_unpack_caps_any(r, got, &data, &dlen, &got_off);
        if (st != DDCCI_OK) {
            /* A transient failure, even mid-string, is not cached: a
             * truncated string would hide VCP codes for the handle's life. */
            if (caps_error_is_transient(st)) {
                ddcci_caps_asm_free(&a);
                d->caps_retryable = true;
                return st;
            }
            /* Some panels NACK or send a non-capabilities frame past the
             * end instead of an empty fragment. */
            if (a.len > 0)
                break;
            ddcci_caps_asm_free(&a);
            d->caps_loaded = true;
            return st == DDCCI_ERR_PARSE ? DDCCI_ERR_UNSUPPORTED : st;
        }

        st = ddcci_caps_feed(&a, got_off, data, dlen, &done);
        if (st != DDCCI_OK) {
            ddcci_caps_asm_free(&a);
            return st;
        }
    }

    d->caps_loaded = true;
    if (a.len == 0) {
        ddcci_caps_asm_free(&a);
        return DDCCI_ERR_UNSUPPORTED;
    }
    /* Ownership of a.buf moves to the handle. */
    d->caps = a.buf;
    d->caps_len = a.len;
    return DDCCI_OK;
}

static ddcci_status_t note_caps(ddcci_display *d)
{
    uint8_t maj, min;
    ddcci_status_t st;

    st = load_caps(d);
    if (st != DDCCI_OK)
        return st;
    maj = d->info.mccs_major;
    min = d->info.mccs_minor;
    st = ddcci_parse_capabilities(d->caps, &d->info);
    /* Keep a version from VCP 0xDF if the string does not carry one. */
    if (d->info.mccs_major == 0 && maj != 0) {
        d->info.mccs_major = maj;
        d->info.mccs_minor = min;
    }
    return st;
}

/* ---------- snapshot ---------- */

static ddcci_status_t refresh_slot(ddcci_display *d, ddcci_feature *slot, bool *fresh)
{
    ddcci_feature got;
    bool from_caps;
    ddcci_status_t st;

    if (!slot->from_probe || slot->opcode == 0) {
        *fresh = true;
        return DDCCI_OK;
    }
    from_caps = slot->from_caps;
    st = ddcci_get_vcp_raw(d, slot->opcode, &got);
    if (st != DDCCI_OK)
        return st;
    *slot = got;
    slot->from_caps = from_caps;
    *fresh = true;
    return DDCCI_OK;
}

static void read_version_if_needed(ddcci_display *d)
{
    ddcci_feature ver;

    if (d->info.mccs_major != 0 || !d->ddc_ok)
        return;
    if (ddcci_get_vcp_raw(d, DDCCI_VCP_VERSION, &ver) == DDCCI_OK) {
        d->info.mccs_major = (uint8_t)(ver.current >> 8);
        d->info.mccs_minor = (uint8_t)(ver.current & 0xFFu);
    }
}

static void fill_identity(ddcci_display *d)
{
    d->info.bus = d->bus;
    ddcci_strlcpy(d->info.path, d->path, sizeof(d->info.path));
    ddcci_strlcpy(d->info.connector, d->connector, sizeof(d->info.connector));
    ddcci_strlcpy(d->info.adapter_name, d->adapter_name, sizeof(d->info.adapter_name));
    d->info.accessible = d->fd >= 0;
}

static void ensure_edid(ddcci_display *d)
{
    if (d->edid_loaded || d->fd < 0)
        return;
    /* EDID is informational here; a panel without it still gets a snapshot. */
    if (ddcci_read_edid_i2c(d, &d->info.edid) == DDCCI_OK) {
        d->info.edid_ok = true;
        d->edid_loaded = true;
    }
}

static ddcci_status_t finish_without_ddc(ddcci_display *d)
{
    d->info.ddc_supported = false;
    d->info_loaded = true;
    return DDCCI_OK;
}

static ddcci_status_t load_info(ddcci_display *d)
{
    ddcci_status_t st;

    if (d->info_loaded)
        return DDCCI_OK;

    fill_identity(d);
    ensure_edid(d);

    if (!d->brightness_known) {
        st = probe_ops(d, &d->info.brightness, BRI_OPS, DDCCI_ARRAY_SIZE(BRI_OPS),
                       &d->brightness_known);
        if (st == DDCCI_ERR_NO_DDC) {
            d->brightness_fresh = true;
            return finish_without_ddc(d);
        }
        /* The slave took the request and then refused the read. Report the
         * identity and EDID without DDC/CI, and look again on the next
         * query instead of remembering it. */
        if (st == DDCCI_ERR_NO_DEVICE) {
            d->info.ddc_supported = false;
            return DDCCI_OK;
        }
        if (st != DDCCI_OK && st != DDCCI_ERR_UNSUPPORTED)
            return st;
        d->brightness_fresh = true;
    } else if (!d->brightness_fresh) {
        st = refresh_slot(d, &d->info.brightness, &d->brightness_fresh);
        if (st == DDCCI_ERR_NO_DDC)
            return finish_without_ddc(d);
        if (st != DDCCI_OK && st != DDCCI_ERR_UNSUPPORTED)
            return st;
    }

    /* Only a frame that actually arrived proves DDC/CI. */
    if (!d->ddc_ok)
        return finish_without_ddc(d);

    d->info.ddc_supported = true;

    /* A missing or slow capabilities string does not fail the snapshot. */
    st = note_caps(d);
    if (st == DDCCI_ERR_NOMEM)
        return st;

    if (!d->contrast_known) {
        st = probe_ops(d, &d->info.contrast, CON_OPS, DDCCI_ARRAY_SIZE(CON_OPS),
                       &d->contrast_known);
        if (st == DDCCI_OK || st == DDCCI_ERR_UNSUPPORTED)
            d->contrast_fresh = true;
        else if (st == DDCCI_ERR_NO_DDC)
            d->info.ddc_supported = false;
    } else if (!d->contrast_fresh) {
        (void)refresh_slot(d, &d->info.contrast, &d->contrast_fresh);
    }

    read_version_if_needed(d);
    d->info_loaded = true;
    return DDCCI_OK;
}

ddcci_status_t ddcci_query(ddcci_display *d, ddcci_info *info)
{
    ddcci_status_t st;
    bool cached;

    if (!d || !info)
        return DDCCI_ERR_INVALID_ARG;
    cached = d->info_loaded;
    st = load_info(d);
    if (st != DDCCI_OK)
        return st;

    if (cached && d->info.ddc_supported) {
        /* What a transient failure left out of the first snapshot is tried
         * again here, once per query, instead of staying empty for the life
         * of the handle. */
        if (d->caps_retryable && note_caps(d) == DDCCI_ERR_NOMEM)
            return DDCCI_ERR_NOMEM;
        if (!d->contrast_known &&
            probe_ops(d, &d->info.contrast, CON_OPS, DDCCI_ARRAY_SIZE(CON_OPS),
                      &d->contrast_known) == DDCCI_OK)
            d->contrast_fresh = true;

        /* The rest stays cached, except currents invalidated by
         * ddcci_set_vcp(). */
        if (d->brightness_known && !d->brightness_fresh)
            (void)refresh_slot(d, &d->info.brightness, &d->brightness_fresh);
        if (d->contrast_known && !d->contrast_fresh)
            (void)refresh_slot(d, &d->info.contrast, &d->contrast_fresh);
    }

    *info = d->info;
    return DDCCI_OK;
}

bool ddcci_has_ddc(ddcci_display *d)
{
    ddcci_feature f;
    ddcci_status_t st;

    if (!d || d->fd < 0)
        return false;
    if (d->ddc_checked)
        return d->ddc_ok;

    /* One Get VCP. A NACK is cached as "no DDC"; a timeout is not, so the
     * next call tries again instead of burning a second opcode first. */
    st = ddcci_get_vcp_raw(d, DDCCI_VCP_BRIGHTNESS, &f);
    return st == DDCCI_OK || st == DDCCI_ERR_UNSUPPORTED;
}

/* ---------- brightness / contrast ---------- */

static ddcci_status_t resolve_feature(ddcci_display *d, ddcci_feature *slot,
                                      bool *known, bool *fresh,
                                      const uint8_t *ops, size_t nops,
                                      ddcci_feature *out)
{
    ddcci_status_t st;

    if (*known) {
        if (ddc_known_absent(d))
            return DDCCI_ERR_NO_DDC;
        if (slot->from_probe && slot->opcode != 0) {
            st = refresh_slot(d, slot, fresh);
            if (st != DDCCI_OK)
                return st;
        }
        *out = *slot;
        return slot->present ? DDCCI_OK : DDCCI_ERR_UNSUPPORTED;
    }

    st = probe_ops(d, slot, ops, nops, known);
    if (st == DDCCI_OK) {
        *fresh = true;
        d->info.ddc_supported = true;
        *out = *slot;
        return DDCCI_OK;
    }
    if (st == DDCCI_ERR_NO_DDC) {
        d->info.ddc_supported = false;
        *fresh = true;
        ddcci_feature_clear(out);
        return DDCCI_ERR_NO_DDC;
    }
    if (st != DDCCI_ERR_UNSUPPORTED)
        return st;

    /* Every candidate said unsupported. Capabilities are the last resort
     * and the only reason this path reads more than a few transactions. */
    if (!slot->present) {
        ddcci_status_t caps = note_caps(d);

        if (caps == DDCCI_ERR_NOMEM || caps == DDCCI_ERR_NO_DDC)
            return caps;
    }

    *fresh = true;
    *out = *slot;
    if (d->ddc_ok)
        d->info.ddc_supported = true;
    return slot->present ? DDCCI_OK : DDCCI_ERR_UNSUPPORTED;
}

ddcci_status_t ddcci_find_brightness(ddcci_display *d, ddcci_feature *out)
{
    if (!d || !out)
        return DDCCI_ERR_INVALID_ARG;
    return resolve_feature(d, &d->info.brightness, &d->brightness_known,
                           &d->brightness_fresh, BRI_OPS, DDCCI_ARRAY_SIZE(BRI_OPS),
                           out);
}

ddcci_status_t ddcci_find_contrast(ddcci_display *d, ddcci_feature *out)
{
    if (!d || !out)
        return DDCCI_ERR_INVALID_ARG;
    return resolve_feature(d, &d->info.contrast, &d->contrast_known,
                           &d->contrast_fresh, CON_OPS, DDCCI_ARRAY_SIZE(CON_OPS),
                           out);
}

/* A live reading of a tracked feature also refreshes the snapshot. */
static void absorb_reading(ddcci_feature *slot, bool *fresh, const ddcci_feature *got)
{
    bool from_caps = slot->from_caps;

    *slot = *got;
    slot->from_caps = from_caps;
    *fresh = true;
}

ddcci_status_t ddcci_get_vcp(ddcci_display *d, uint8_t opcode, ddcci_feature *out)
{
    ddcci_feature got;
    ddcci_status_t st;

    if (!d || !out)
        return DDCCI_ERR_INVALID_ARG;

    st = ddcci_get_vcp_raw(d, opcode, &got);
    if (st != DDCCI_OK)
        return st;

    if (d->info.brightness.opcode == opcode)
        got.from_caps = d->info.brightness.from_caps;
    else if (d->info.contrast.opcode == opcode)
        got.from_caps = d->info.contrast.from_caps;
    *out = got;

    if (d->info.brightness.opcode == opcode && d->info.brightness.present)
        absorb_reading(&d->info.brightness, &d->brightness_fresh, &got);
    if (d->info.contrast.opcode == opcode && d->info.contrast.present)
        absorb_reading(&d->info.contrast, &d->contrast_fresh, &got);
    return DDCCI_OK;
}

/* ---------- writes ---------- */

ddcci_status_t ddcci_set_vcp(ddcci_display *d, uint8_t opcode, uint16_t value)
{
    uint8_t w[DDCCI_PACKET_MAX];
    size_t wn;
    ddcci_status_t st;

    if (!d || d->fd < 0)
        return DDCCI_ERR_INVALID_ARG;
    if (ddc_known_absent(d))
        return DDCCI_ERR_NO_DDC;

    wn = ddcci_pack_setvcp(opcode, value, w);
    st = ddcci_transact(d, w, wn, NULL, 0, 0, NULL, DDCCI_KIND_SET);
    if (st != DDCCI_OK)
        return st;

    /* The snapshot shows the written value until the next read confirms it. */
    if (d->info.brightness.present && d->info.brightness.opcode == opcode) {
        d->info.brightness.current = value;
        d->brightness_fresh = false;
    }
    if (d->info.contrast.present && d->info.contrast.opcode == opcode) {
        d->info.contrast.current = value;
        d->contrast_fresh = false;
    }
    return DDCCI_OK;
}

ddcci_status_t ddcci_save_settings(ddcci_display *d)
{
    uint8_t w[DDCCI_PACKET_MAX];
    size_t wn;

    if (!d || d->fd < 0)
        return DDCCI_ERR_INVALID_ARG;
    if (ddc_known_absent(d))
        return DDCCI_ERR_NO_DDC;

    /* Command 0x0C with no payload. Not Set VCP 0x0C: that VCP code is
     * Color Temperature Request and would change the panel's setting. */
    wn = ddcci_pack_save(w);
    return ddcci_transact(d, w, wn, NULL, 0, 0, NULL, DDCCI_KIND_SAVE);
}

ddcci_status_t ddcci_get_capabilities(ddcci_display *d, char **ascii, size_t *len)
{
    ddcci_status_t st;
    char *copy;

    if (ascii)
        *ascii = NULL;
    if (len)
        *len = 0;
    if (!d || !ascii)
        return DDCCI_ERR_INVALID_ARG;

    st = load_caps(d);
    if (st != DDCCI_OK)
        return st;
    copy = malloc(d->caps_len + 1);
    if (!copy)
        return DDCCI_ERR_NOMEM;
    memcpy(copy, d->caps, d->caps_len);
    copy[d->caps_len] = '\0';
    *ascii = copy;
    if (len)
        *len = d->caps_len;
    return DDCCI_OK;
}
