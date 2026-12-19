#define _GNU_SOURCE

#include "ddcci_priv.h"

#include <dirent.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define DDCCI_MAX_DISPLAYS 64
#define DRM_DIR "/sys/class/drm"
#define I2C_DEV_DIR "/sys/class/i2c-dev"

/* ---------- sysfs helpers ---------- */

/* snprintf that reports truncation instead of silently using a short path. */
static bool fmt_path(char *dst, size_t n, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

static bool fmt_path(char *dst, size_t n, const char *fmt, ...)
{
    va_list ap;
    int r;

    va_start(ap, fmt);
    r = vsnprintf(dst, n, fmt, ap);
    va_end(ap);
    return r >= 0 && (size_t)r < n;
}

static void trim_trailing_space(char *s)
{
    size_t n = strlen(s);

    while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' '))
        s[--n] = '\0';
}

/* Small sysfs text attribute. Returns the trimmed length, or -1. */
static int read_text(const char *path, char *buf, size_t n)
{
    FILE *f;
    size_t r;

    if (!path || !buf || n == 0)
        return -1;
    buf[0] = '\0';
    f = fopen(path, "re");
    if (!f)
        return -1;
    r = fread(buf, 1, n - 1, f);
    fclose(f);
    buf[r] = '\0';
    trim_trailing_space(buf);
    return (int)strlen(buf);
}

static ssize_t read_bin(const char *path, uint8_t *buf, size_t n)
{
    FILE *f;
    size_t r;

    f = fopen(path, "rbe");
    if (!f)
        return -1;
    r = fread(buf, 1, n, f);
    fclose(f);
    return (ssize_t)r;
}

static bool connector_is_connected(const char *base)
{
    char path[PATH_MAX];
    char status[32];

    return fmt_path(path, sizeof(path), "%s/status", base) &&
           read_text(path, status, sizeof(status)) > 0 &&
           strcmp(status, "connected") == 0;
}

/* A DRM connector directory name: "card0-DP-1", never "card0" or "version". */
static bool is_connector_entry(const char *name)
{
    return name[0] != '.' && strchr(name, '-') != NULL;
}

/* ---------- bus numbers and names ---------- */

int ddcci_i2c_number_in(const char *s)
{
    const char *p;
    int bus = -1;

    if (!s)
        return -1;
    /* The last i2c-<number> is the device. A parent adapter earlier in the
     * path (…/i2c-3/i2c-8) is not the bus to open. "i2c-dev" has no number.
     * "DP-3" has none either: that digit is a connector index. */
    for (p = strstr(s, "i2c-"); p; p = strstr(p + 4, "i2c-")) {
        unsigned long n;

        if (ddcci_parse_uint(p + 4, INT_MAX, &n, NULL))
            bus = (int)n;
    }
    return bus;
}

int ddcci_bus_from_devnode(const char *path)
{
    const char *base;

    if (!path)
        return -1;
    base = strrchr(path, '/');
    base = base ? base + 1 : path;
    return ddcci_i2c_number_in(base);
}

static void fill_adapter_name(int bus, char *dst, size_t n)
{
    static const char *const dirs[] = {
        "/sys/class/i2c-adapter",
        "/sys/class/i2c-dev",
        "/sys/bus/i2c/devices",
    };
    size_t i;

    if (!dst || n == 0)
        return;
    dst[0] = '\0';
    if (bus < 0)
        return;
    for (i = 0; i < DDCCI_ARRAY_SIZE(dirs); i++) {
        char path[128];

        if (fmt_path(path, sizeof(path), "%s/i2c-%d/name", dirs[i], bus) &&
            read_text(path, dst, n) > 0)
            return;
    }
}

bool ddcci_adapter_name_ignorable(const char *name)
{
    /* SMBus is memory SPD and motherboard sensors. "bit bus OEM" is an AMD
     * display engine bus with no connector behind it; "AMDGPU SMU" is the
     * card's power-management bus. DesignWare controllers carry touchpads
     * and sensors; i2cdsi is the Raspberry Pi DSI panel bus. */
    static const char *const words[] = {
        "smbus", "bit bus oem", "amdgpu smu", "synopsys designware", "i2cdsi",
    };
    size_t i;

    if (!name)
        return false;
    for (i = 0; i < DDCCI_ARRAY_SIZE(words); i++) {
        if (ddcci_ascii_icontains(name, words[i]))
            return true;
    }
    return false;
}

bool ddcci_pci_class_may_carry_ddc(const char *pci_class)
{
    const char *p = pci_class;
    unsigned long v = 0;
    int digits = 0;

    if (!p || !p[0])
        return true;
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X'))
        p += 2;
    for (; *p; p++, digits++) {
        unsigned long nib;

        if (*p >= '0' && *p <= '9')
            nib = (unsigned long)(*p - '0');
        else if (*p >= 'a' && *p <= 'f')
            nib = (unsigned long)(*p - 'a') + 10ul;
        else if (*p >= 'A' && *p <= 'F')
            nib = (unsigned long)(*p - 'A') + 10ul;
        else
            return true;
        if (digits >= 6)
            return true;
        v = (v << 4) | nib;
    }
    /* Not the six-digit class/subclass/prog-if form: do not guess. */
    if (digits != 6)
        return true;
    /* 0x03 display controller, 0x0a docking station. */
    return (v >> 16) == 0x03ul || (v >> 16) == 0x0aul;
}

/* True unless sysfs shows the adapter hanging off a PCI device that is not
 * a display controller (USB, audio, serial-bus and sensor hubs). */
static bool adapter_may_carry_ddc(int bus)
{
    char link[128];
    char real[PATH_MAX];
    char *slash;

    if (!fmt_path(link, sizeof(link), "/sys/bus/i2c/devices/i2c-%d", bus) ||
        !realpath(link, real))
        return true;
    /* Walk up from the adapter to the nearest ancestor with a "class"
     * attribute; that is its PCI device. */
    while ((slash = strrchr(real, '/')) != NULL && slash != real) {
        char path[PATH_MAX];
        char cls[32];

        *slash = '\0';
        if (strcmp(real, "/sys/devices") == 0 || strcmp(real, "/sys") == 0)
            break;
        if (fmt_path(path, sizeof(path), "%s/class", real) &&
            read_text(path, cls, sizeof(cls)) > 0)
            return ddcci_pci_class_may_carry_ddc(cls);
    }
    return true;
}

/* "card0-DP-1" → "DP-1". A name without a card prefix is kept as is. */
static void connector_short(const char *sysname, char *dst, size_t n)
{
    const char *dash;

    if (!dst || n == 0)
        return;
    if (!sysname)
        sysname = "";
    dash = strchr(sysname, '-');
    ddcci_strlcpy(dst, (dash && dash[1]) ? dash + 1 : sysname, n);
}

static bool name_prefers_aux(const char *s)
{
    /* DRM connector index, not an I2C adapter number. */
    return s && (strncmp(s, "DP-", 3) == 0 || strncmp(s, "eDP-", 4) == 0 ||
                 strncmp(s, "USB-", 4) == 0);
}

static bool connector_prefers_aux(const char *sysname)
{
    char short_name[64];

    if (name_prefers_aux(sysname))
        return true;
    connector_short(sysname, short_name, sizeof(short_name));
    return name_prefers_aux(short_name);
}

void ddcci_order_connector_buses(const char *connector,
                                 int ddc_bus, const char *ddc_name,
                                 int child_bus, const char *child_name,
                                 int *primary, int *secondary)
{
    bool ddc_aux, child_aux;

    if (!primary || !secondary)
        return;
    *primary = -1;
    *secondary = -1;
    if (ddc_bus < 0)
        ddc_bus = -1;
    if (child_bus < 0 || child_bus == ddc_bus)
        child_bus = -1;

    if (ddc_bus < 0 || child_bus < 0) {
        *primary = ddc_bus >= 0 ? ddc_bus : child_bus;
        return;
    }

    ddc_aux = ddcci_ascii_icontains(ddc_name, "aux");
    child_aux = ddcci_ascii_icontains(child_name, "aux");

    /* Two different adapters. On DP-style links the one whose name contains
     * "aux" is the AUX channel. With no names, the i2c-* child of the
     * connector is that channel on amdgpu; the ddc symlink is the hw bus. */
    if (connector_prefers_aux(connector) && !(ddc_aux && !child_aux)) {
        *primary = child_bus;
        *secondary = ddc_bus;
        return;
    }
    *primary = ddc_bus;
    *secondary = child_bus;
}

/* First i2c-<n> entry in a directory, or -1. If avoid >= 0, an entry equal
 * to it is only used when nothing else is there. */
static int first_i2c_entry(const char *dirpath, int avoid)
{
    DIR *dir;
    struct dirent *de;
    int found = -1;

    dir = opendir(dirpath);
    if (!dir)
        return -1;
    while ((de = readdir(dir)) != NULL) {
        int bus;

        if (strncmp(de->d_name, "i2c-", 4) != 0)
            continue;
        bus = ddcci_i2c_number_in(de->d_name);
        if (bus < 0)
            continue;
        if (found < 0 || (found == avoid && bus != avoid))
            found = bus;
        if (found != avoid)
            break;
    }
    closedir(dir);
    return found;
}

/* ddc_bus: "ddc" symlink target. child_bus: i2c-* entry in the connector
 * directory (the AUX adapter when it is not the symlink target). */
static void buses_from_connector_sys(const char *base, int *ddc_bus, int *child_bus)
{
    char path[PATH_MAX];
    char link[PATH_MAX];
    ssize_t n;

    *ddc_bus = -1;
    *child_bus = -1;
    if (!fmt_path(path, sizeof(path), "%s/ddc", base))
        return;

    n = readlink(path, link, sizeof(link) - 1);
    if (n > 0) {
        link[n] = '\0';
        *ddc_bus = ddcci_i2c_number_in(link);
    }
    if (*ddc_bus < 0)
        *ddc_bus = first_i2c_entry(path, -1);

    *child_bus = first_i2c_entry(base, *ddc_bus);
}

static void connector_bus_candidates(const char *base, const char *sysname,
                                     int *primary, int *secondary)
{
    int ddc_bus = -1, child_bus = -1;
    char ddc_name[128];
    char child_name[128];

    buses_from_connector_sys(base, &ddc_bus, &child_bus);
    fill_adapter_name(ddc_bus, ddc_name, sizeof(ddc_name));
    fill_adapter_name(child_bus, child_name, sizeof(child_name));
    ddcci_order_connector_buses(sysname, ddc_bus, ddc_name, child_bus, child_name,
                                primary, secondary);
}

/* ---------- picking between two adapters ---------- */

static bool edid_on_bus_matches(int bus, const uint8_t *edid, size_t n)
{
    ddcci_display *d = NULL;
    ddcci_edid got;
    bool match;

    if (bus < 0 || !edid || n < DDCCI_EDID_LEN_MIN)
        return false;
    if (ddcci_open(bus, &d) != DDCCI_OK)
        return false;
    match = ddcci_read_edid_i2c(d, &got) == DDCCI_OK &&
            got.len >= DDCCI_EDID_LEN_MIN &&
            memcmp(got.raw, edid, DDCCI_EDID_LEN_MIN) == 0;
    ddcci_close(d);
    return match;
}

static bool bus_answers_ddc(int bus)
{
    ddcci_display *d = NULL;
    bool ok;

    if (bus < 0 || ddcci_open(bus, &d) != DDCCI_OK)
        return false;
    ok = ddcci_has_ddc(d);
    ddcci_close(d);
    return ok;
}

/* primary was ordered first. When both exist, keep the one whose EDID matches
 * the connector, else the one where slave 0x37 answers. Neither match: primary,
 * so a panel with EDID but no DDC/CI (eDP) stays on the AUX adapter. */
static int choose_connector_bus(int primary, int secondary,
                                const uint8_t *sysfs_edid, size_t edid_n)
{
    if (primary < 0)
        return secondary;
    if (secondary < 0 || secondary == primary)
        return primary;

    if (sysfs_edid && edid_n >= DDCCI_EDID_LEN_MIN) {
        if (edid_on_bus_matches(primary, sysfs_edid, edid_n))
            return primary;
        if (edid_on_bus_matches(secondary, sysfs_edid, edid_n))
            return secondary;
    }
    if (bus_answers_ddc(primary))
        return primary;
    if (bus_answers_ddc(secondary))
        return secondary;
    return primary;
}

/* Read the connector's sysfs EDID. Returns the byte count when it is at
 * least one full block, else 0. */
static size_t read_sysfs_edid(const char *base, uint8_t edid[DDCCI_EDID_LEN_MAX])
{
    char path[PATH_MAX];
    ssize_t n;

    if (!fmt_path(path, sizeof(path), "%s/edid", base))
        return 0;
    n = read_bin(path, edid, DDCCI_EDID_LEN_MAX);
    return n >= (ssize_t)DDCCI_EDID_LEN_MIN ? (size_t)n : 0;
}

/* ---------- connector lookup ---------- */

static int match_rank(const char *sysname, const char *want, bool connected)
{
    char short_name[64];
    int score;

    if (strcmp(sysname, want) == 0) {
        score = 3;
    } else {
        connector_short(sysname, short_name, sizeof(short_name));
        if (strcmp(short_name, want) != 0)
            return 0;
        score = 2;
    }
    return (score << 1) | (connected ? 1 : 0);
}

int ddcci_bus_from_connector(const char *drm_connector, char *short_name, size_t short_n)
{
    DIR *dir;
    struct dirent *de;
    int best_rank = 0;
    int best_primary = -1;
    int best_secondary = -1;
    bool best_connected = false;
    char best_short[64] = "";
    char best_base[PATH_MAX] = "";
    uint8_t edid[DDCCI_EDID_LEN_MAX];
    size_t edid_n;

    if (short_name && short_n)
        short_name[0] = '\0';
    if (!drm_connector || !drm_connector[0])
        return -1;

    dir = opendir(DRM_DIR);
    if (!dir)
        return -1;

    while ((de = readdir(dir)) != NULL) {
        char base[PATH_MAX];
        bool connected;
        int primary = -1, secondary = -1;
        int rank;

        if (!is_connector_entry(de->d_name) || match_rank(de->d_name, drm_connector, false) == 0)
            continue;
        if (!fmt_path(base, sizeof(base), DRM_DIR "/%s", de->d_name))
            continue;

        connected = connector_is_connected(base);
        rank = match_rank(de->d_name, drm_connector, connected);
        if (rank <= best_rank)
            continue;
        connector_bus_candidates(base, de->d_name, &primary, &secondary);
        if (primary < 0)
            continue;
        best_rank = rank;
        best_primary = primary;
        best_secondary = secondary;
        best_connected = connected;
        ddcci_strlcpy(best_base, base, sizeof(best_base));
        connector_short(de->d_name, best_short, sizeof(best_short));
    }
    closedir(dir);

    if (best_primary < 0)
        return -1;
    if (short_name && short_n)
        ddcci_strlcpy(short_name, best_short, short_n);
    /* A disconnected port is not probed. Two adapters on a live port are:
     * the ddc symlink alone is the wrong node for native DisplayPort. */
    if (!best_connected || best_secondary < 0)
        return best_primary;

    edid_n = read_sysfs_edid(best_base, edid);
    return choose_connector_bus(best_primary, best_secondary,
                                edid_n ? edid : NULL, edid_n);
}

static void find_connector_for_bus(int bus, char *dst, size_t n)
{
    DIR *dir;
    struct dirent *de;
    char fallback[64] = "";

    if (!dst || n == 0)
        return;
    dst[0] = '\0';
    dir = opendir(DRM_DIR);
    if (!dir)
        return;

    while ((de = readdir(dir)) != NULL) {
        char base[PATH_MAX];
        int ddc_bus = -1, child_bus = -1;

        if (!is_connector_entry(de->d_name) ||
            !fmt_path(base, sizeof(base), DRM_DIR "/%s", de->d_name))
            continue;
        buses_from_connector_sys(base, &ddc_bus, &child_bus);
        if (ddc_bus != bus && child_bus != bus)
            continue;
        connector_short(de->d_name, fallback, sizeof(fallback));
        if (connector_is_connected(base))
            break;
    }
    closedir(dir);
    ddcci_strlcpy(dst, fallback, n);
}

void ddcci_note_identity(ddcci_display *d)
{
    if (!d)
        return;
    if (d->bus < 0)
        d->bus = ddcci_bus_from_devnode(d->path);
    if (d->adapter_name[0] == '\0')
        fill_adapter_name(d->bus, d->adapter_name, sizeof(d->adapter_name));
    if (d->connector[0] == '\0' && d->bus >= 0)
        find_connector_for_bus(d->bus, d->connector, sizeof(d->connector));
}

/* ---------- enumeration state ---------- */

/* I2C adapters DRM references. The fallback scan skips all of them. */
typedef struct bus_set {
    int *items;
    size_t n;
    size_t cap;
} bus_set;

static bool bus_set_has(const bus_set *s, int bus)
{
    size_t i;

    for (i = 0; i < s->n; i++) {
        if (s->items[i] == bus)
            return true;
    }
    return false;
}

static ddcci_status_t bus_set_add(bus_set *s, int bus)
{
    if (bus < 0 || bus_set_has(s, bus))
        return DDCCI_OK;
    if (s->n == s->cap) {
        size_t nc = s->cap ? s->cap * 2u : 16u;
        int *grow = realloc(s->items, nc * sizeof(*grow));

        if (!grow)
            return DDCCI_ERR_NOMEM;
        s->items = grow;
        s->cap = nc;
    }
    s->items[s->n++] = bus;
    return DDCCI_OK;
}

static ddcci_status_t bus_set_add_children(bus_set *s, const char *dirpath)
{
    DIR *dir;
    struct dirent *de;
    ddcci_status_t st = DDCCI_OK;

    dir = opendir(dirpath);
    if (!dir)
        return DDCCI_OK;
    while (st == DDCCI_OK && (de = readdir(dir)) != NULL) {
        /* "i2c-dev" is a directory, not an adapter number. */
        if (strncmp(de->d_name, "i2c-", 4) == 0)
            st = bus_set_add(s, ddcci_i2c_number_in(de->d_name));
    }
    closedir(dir);
    return st;
}

typedef struct info_vec {
    ddcci_info *items;
    size_t n;
    size_t cap;
} info_vec;

static bool vec_has_bus(const info_vec *v, int bus)
{
    size_t i;

    if (bus < 0)
        return false;
    for (i = 0; i < v->n; i++) {
        if (v->items[i].bus == bus)
            return true;
    }
    return false;
}

static ddcci_status_t vec_push(info_vec *v, const ddcci_info *item)
{
    if (v->n >= DDCCI_MAX_DISPLAYS)
        return DDCCI_OK;
    if (v->n == v->cap) {
        size_t nc = v->cap ? v->cap * 2u : 4u;
        ddcci_info *grow;

        if (nc > DDCCI_MAX_DISPLAYS)
            nc = DDCCI_MAX_DISPLAYS;
        grow = realloc(v->items, nc * sizeof(*grow));
        if (!grow)
            return DDCCI_ERR_NOMEM;
        v->items = grow;
        v->cap = nc;
    }
    v->items[v->n++] = *item;
    return DDCCI_OK;
}

static int info_cmp(const void *a, const void *b)
{
    const ddcci_info *x = a;
    const ddcci_info *y = b;
    unsigned bx = x->bus < 0 ? UINT_MAX : (unsigned)x->bus;
    unsigned by = y->bus < 0 ? UINT_MAX : (unsigned)y->bus;

    if (bx != by)
        return bx < by ? -1 : 1;
    return strcmp(x->connector, y->connector);
}

/* ---------- probing ---------- */

/* Fill info from an open handle on info->bus. Whatever sysfs already put in
 * info (connector, adapter name, EDID) is handed to the handle first so it
 * is not read again over I2C. Only NOMEM fails the scan. */
static ddcci_status_t probe_bus(ddcci_info *info)
{
    ddcci_display *d = NULL;
    ddcci_info got;
    ddcci_status_t st;

    if (info->bus < 0 || info->path[0] == '\0') {
        info->accessible = false;
        return DDCCI_OK;
    }

    st = ddcci_open(info->bus, &d);
    if (st != DDCCI_OK) {
        info->accessible = false;
        return st == DDCCI_ERR_NOMEM ? st : DDCCI_OK;
    }

    if (info->connector[0])
        ddcci_strlcpy(d->connector, info->connector, sizeof(d->connector));
    if (info->adapter_name[0] && d->adapter_name[0] == '\0')
        ddcci_strlcpy(d->adapter_name, info->adapter_name, sizeof(d->adapter_name));
    if (info->edid_ok) {
        d->info.edid = info->edid;
        d->info.edid_ok = true;
        d->edid_loaded = true;
    }

    st = ddcci_query(d, &got);
    ddcci_close(d);
    if (st == DDCCI_ERR_NOMEM)
        return st;
    if (st != DDCCI_OK) {
        /* Keep the sysfs identity. One flaky panel must not fail the scan. */
        info->accessible = true;
        info->ddc_supported = false;
        return DDCCI_OK;
    }
    *info = got;
    return DDCCI_OK;
}

static ddcci_status_t scan_connector(info_vec *v, bus_set *drm_buses,
                                     const char *sysname)
{
    char base[PATH_MAX];
    uint8_t edid[DDCCI_EDID_LEN_MAX];
    size_t edid_n;
    ddcci_info info;
    int primary = -1, secondary = -1;
    bool connected;
    ddcci_status_t st;

    if (!fmt_path(base, sizeof(base), DRM_DIR "/%s", sysname))
        return DDCCI_OK;
    {
        char status_path[PATH_MAX];
        char status[32];

        /* A connector without a status attribute is not an output. */
        if (!fmt_path(status_path, sizeof(status_path), "%s/status", base) ||
            read_text(status_path, status, sizeof(status)) < 0)
            return DDCCI_OK;
        connected = strcmp(status, "connected") == 0;
    }

    /* primary is the first adapter to try, not "whatever the ddc symlink
     * says". On AMD DisplayPort that symlink is the non-AUX hw bus (often
     * numbered like the connector) and does not carry DDC/CI. The i2c-*
     * child is the AUX adapter that does. Every adapter is recorded so the
     * fallback scan does not open the loser or a disconnected port. */
    connector_bus_candidates(base, sysname, &primary, &secondary);
    st = bus_set_add(drm_buses, primary);
    if (st == DDCCI_OK)
        st = bus_set_add(drm_buses, secondary);
    if (st == DDCCI_OK)
        st = bus_set_add_children(drm_buses, base);
    if (st != DDCCI_OK || !connected)
        return st;

    ddcci_info_reset(&info);
    edid_n = read_sysfs_edid(base, edid);
    info.bus = choose_connector_bus(primary, secondary, edid_n ? edid : NULL, edid_n);
    if (vec_has_bus(v, info.bus))
        return DDCCI_OK;

    connector_short(sysname, info.connector, sizeof(info.connector));
    if (info.bus >= 0)
        fmt_path(info.path, sizeof(info.path), "/dev/i2c-%d", info.bus);
    fill_adapter_name(info.bus, info.adapter_name, sizeof(info.adapter_name));
    if (edid_n && ddcci_parse_edid(edid, edid_n, &info.edid) == DDCCI_OK)
        info.edid_ok = true;

    if (!info.edid_ok && info.bus < 0)
        return DDCCI_OK;

    st = probe_bus(&info);
    if (st != DDCCI_OK)
        return st;
    /* A connected panel with EDID but no DDC (typical laptop eDP) is kept. */
    if (!info.edid_ok && !info.ddc_supported)
        return DDCCI_OK;
    return vec_push(v, &info);
}

static ddcci_status_t scan_drm(info_vec *v, bus_set *drm_buses)
{
    DIR *dir;
    struct dirent *de;
    ddcci_status_t st = DDCCI_OK;

    dir = opendir(DRM_DIR);
    if (!dir)
        return DDCCI_OK;
    while (st == DDCCI_OK && (de = readdir(dir)) != NULL) {
        if (is_connector_entry(de->d_name))
            st = scan_connector(v, drm_buses, de->d_name);
    }
    closedir(dir);
    return st;
}

static ddcci_status_t scan_i2c_fallback(info_vec *v, const bus_set *drm_buses)
{
    DIR *dir;
    struct dirent *de;
    ddcci_status_t st = DDCCI_OK;

    dir = opendir(I2C_DEV_DIR);
    if (!dir)
        return DDCCI_OK;

    while (st == DDCCI_OK && (de = readdir(dir)) != NULL) {
        ddcci_info info;
        int bus;

        if (strncmp(de->d_name, "i2c-", 4) != 0)
            continue;
        bus = ddcci_i2c_number_in(de->d_name);
        /* DRM already owns this adapter. Disconnected ports are not probed;
         * connected ones were handled in scan_drm. */
        if (bus < 0 || bus_set_has(drm_buses, bus) || vec_has_bus(v, bus))
            continue;

        ddcci_info_reset(&info);
        info.bus = bus;
        fmt_path(info.path, sizeof(info.path), "/dev/i2c-%d", bus);
        fill_adapter_name(bus, info.adapter_name, sizeof(info.adapter_name));
        /* Nothing is written to a bus that cannot have a monitor on it. */
        if (ddcci_adapter_name_ignorable(info.adapter_name) ||
            !adapter_may_carry_ddc(bus))
            continue;

        st = probe_bus(&info);
        if (st == DDCCI_OK && (info.edid_ok || info.ddc_supported))
            st = vec_push(v, &info);
    }
    closedir(dir);
    return st;
}

ddcci_status_t ddcci_enum_displays(ddcci_info **list, size_t *count)
{
    info_vec v = { NULL, 0, 0 };
    bus_set drm_buses = { NULL, 0, 0 };
    ddcci_status_t st;

    if (!list || !count)
        return DDCCI_ERR_INVALID_ARG;

    st = scan_drm(&v, &drm_buses);
    if (st == DDCCI_OK)
        st = scan_i2c_fallback(&v, &drm_buses);
    free(drm_buses.items);
    if (st != DDCCI_OK) {
        free(v.items);
        return st;
    }
    /* readdir order is arbitrary; give callers a stable list. */
    if (v.n > 1)
        qsort(v.items, v.n, sizeof(*v.items), info_cmp);
    *list = v.items;
    *count = v.n;
    return DDCCI_OK;
}
