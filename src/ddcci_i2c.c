#define _GNU_SOURCE

#include "ddcci_priv.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#define DDCCI_I2C_DEV_MAJOR 89u /* i2c-dev character devices; minor = adapter */

int ddcci_i2c_open(const char *path, int *err_out, int *bus_out)
{
    int fd;
    unsigned long funcs = 0;
    struct stat sb;

    if (err_out)
        *err_out = 0;
    if (bus_out)
        *bus_out = -1;
    if (!path) {
        if (err_out)
            *err_out = EINVAL;
        return -1;
    }

    fd = open(path, O_RDWR | O_CLOEXEC | O_NOCTTY);
    if (fd < 0) {
        if (err_out)
            *err_out = errno;
        return -1;
    }

    /* Confirms this fd is an i2c-dev node. Do not call I2C_TIMEOUT or
     * I2C_RETRIES: both write the adapter's global timeout/retry count
     * and change kernel and other processes' behaviour on this bus. */
    if (ioctl(fd, I2C_FUNCS, &funcs) < 0) {
        int e = errno;

        close(fd);
        if (err_out)
            *err_out = e;
        return -1;
    }
    /* DDC/CI needs plain I2C transfers. An adapter without them is an
     * SMBus-only controller (memory SPD, motherboard sensors): no monitor
     * is behind it, and a stray write to 0x37 there is not harmless. */
    if ((funcs & I2C_FUNC_I2C) == 0) {
        close(fd);
        if (err_out)
            *err_out = EOPNOTSUPP;
        return -1;
    }
    /* The node may be reached through any name (udev symlink); the device
     * number is what identifies the adapter. */
    if (bus_out && fstat(fd, &sb) == 0 && S_ISCHR(sb.st_mode) &&
        major(sb.st_rdev) == DDCCI_I2C_DEV_MAJOR)
        *bus_out = (int)minor(sb.st_rdev);
    return fd;
}

static ddcci_status_t map_errno(int e)
{
    switch (e) {
    case EAGAIN:
#if EAGAIN != EWOULDBLOCK
    case EWOULDBLOCK:
#endif
    case EBUSY:
        return DDCCI_ERR_BUSY;
    case ETIMEDOUT:
        return DDCCI_ERR_TIMEOUT;
    case ENXIO:
    case ENODEV:
    case EREMOTEIO:
        return DDCCI_ERR_NO_DEVICE;
    default:
        return DDCCI_ERR_IO;
    }
}

static bool rdwr_is_unsupported(int err)
{
    return err == EOPNOTSUPP || err == ENOTTY || err == EPROTONOSUPPORT;
}

/* ---------- locking ---------- */

/* Exclusive flock with a deadline. A plain blocking flock() would hang the
 * caller for as long as another program (ddcutil keeps the lock while a
 * display is open) sits on the node. */
static ddcci_status_t bus_lock(int fd)
{
    long long deadline = 0;

    for (;;) {
        long long now;

        if (flock(fd, LOCK_EX | LOCK_NB) == 0)
            return DDCCI_OK;
        if (errno == EINTR)
            continue;
        if (errno != EWOULDBLOCK)
            return DDCCI_ERR_IO;
        now = ddcci_mono_ms();
        if (deadline == 0)
            deadline = now + (long long)DDCCI_LOCK_WAIT_MS;
        else if (now == 0 || now >= deadline)
            return DDCCI_ERR_BUSY;
        ddcci_sleep_ms(DDCCI_LOCK_POLL_MS);
    }
}

static void bus_unlock(int fd)
{
    if (fd < 0)
        return;
    while (flock(fd, LOCK_UN) != 0 && errno == EINTR)
        ;
}

/* ---------- raw transfers (caller holds the lock) ---------- */

static ddcci_status_t rdwr_msgs(struct ddcci_display *d, struct i2c_msg *msgs,
                                __u32 nmsgs)
{
    struct i2c_rdwr_ioctl_data rdwr;

    if (d->use_rdwr < 0)
        return DDCCI_ERR_UNSUPPORTED;

    rdwr.msgs = msgs;
    rdwr.nmsgs = nmsgs;
    if (ioctl(d->fd, I2C_RDWR, &rdwr) < 0) {
        int err = errno;

        if (rdwr_is_unsupported(err)) {
            d->use_rdwr = -1;
            return DDCCI_ERR_UNSUPPORTED;
        }
        return map_errno(err);
    }
    d->use_rdwr = 1;
    return DDCCI_OK;
}

static ddcci_status_t slave_select(int fd, uint8_t addr)
{
    if (ioctl(fd, I2C_SLAVE, (unsigned long)addr) == 0)
        return DDCCI_OK;
    /* EBUSY: a kernel driver (e.g. ddcci-backlight) is bound to the address.
     * FORCE shares it with that driver; the flock below is what keeps our
     * own transactions whole. Never the first attempt. */
    if (errno == EBUSY && ioctl(fd, I2C_SLAVE_FORCE, (unsigned long)addr) == 0)
        return DDCCI_OK;
    return map_errno(errno);
}

static ddcci_status_t slave_write(int fd, uint8_t addr, const uint8_t *buf, size_t n)
{
    ddcci_status_t st;
    ssize_t w;

    st = slave_select(fd, addr);
    if (st != DDCCI_OK)
        return st;
    w = write(fd, buf, n);
    if (w < 0)
        return map_errno(errno);
    if ((size_t)w != n)
        return DDCCI_ERR_IO;
    return DDCCI_OK;
}

static ddcci_status_t slave_read(int fd, uint8_t addr, uint8_t *buf, size_t n)
{
    ddcci_status_t st;
    ssize_t r;

    st = slave_select(fd, addr);
    if (st != DDCCI_OK)
        return st;
    r = read(fd, buf, n);
    if (r < 0)
        return map_errno(errno);
    if (r == 0)
        return DDCCI_ERR_NO_DEVICE;
    /* A short read leaves the tail zeroed, so a stale byte can never look
     * like the rest of a frame. */
    if ((size_t)r < n)
        memset(buf + r, 0, n - (size_t)r);
    return DDCCI_OK;
}

static ddcci_status_t i2c_write(struct ddcci_display *d, uint8_t addr,
                                const uint8_t *buf, size_t n)
{
    uint8_t tmp[DDCCI_PACKET_MAX];
    struct i2c_msg msg;
    ddcci_status_t st;

    if (n == 0 || n > sizeof(tmp))
        return DDCCI_ERR_INVALID_ARG;
    /* i2c_msg.buf is not const; give the kernel a private copy. */
    memcpy(tmp, buf, n);
    memset(&msg, 0, sizeof(msg));
    msg.addr = addr;
    msg.flags = 0;
    msg.len = (__u16)n;
    msg.buf = tmp;

    st = rdwr_msgs(d, &msg, 1);
    if (st != DDCCI_ERR_UNSUPPORTED)
        return st;
    return slave_write(d->fd, addr, tmp, n);
}

static ddcci_status_t i2c_read(struct ddcci_display *d, uint8_t addr,
                               uint8_t *buf, size_t n)
{
    struct i2c_msg msg;
    ddcci_status_t st;

    if (n == 0 || n > DDCCI_READ_MAX)
        return DDCCI_ERR_INVALID_ARG;
    memset(buf, 0, n);
    memset(&msg, 0, sizeof(msg));
    msg.addr = addr;
    msg.flags = I2C_M_RD;
    msg.len = (__u16)n;
    msg.buf = buf;

    st = rdwr_msgs(d, &msg, 1);
    if (st != DDCCI_ERR_UNSUPPORTED)
        return st;
    return slave_read(d->fd, addr, buf, n);
}

/* ---------- timing ---------- */

static void sleep_until(long long deadline_ms)
{
    int spins;

    /* nanosleep can return early on a signal; re-check against the clock. */
    for (spins = 0; spins < 1000; spins++) {
        long long now = ddcci_mono_ms();
        long long left;

        if (now == 0 || now >= deadline_ms)
            return;
        left = deadline_ms - now;
        if (left > 10000)
            left = 10000;
        ddcci_sleep_ms((unsigned)left);
    }
}

static void wait_gap(const struct ddcci_display *d)
{
    if (d->next_cmd_ms > 0)
        sleep_until(d->next_cmd_ms);
}

static void schedule_gap(struct ddcci_display *d, long long from_ms, unsigned gap_unscaled)
{
    long long now = ddcci_mono_ms();
    long long ready;

    if (from_ms <= 0)
        from_ms = now;
    ready = from_ms + (long long)ddcci_scale_ms(d, gap_unscaled);
    if (ready < now)
        ready = now;
    if (ready > d->next_cmd_ms)
        d->next_cmd_ms = ready;
}

/* ---------- adaptive write-to-read wait ---------- */

static unsigned *wait_slot(struct ddcci_display *d, ddcci_kind kind)
{
    return kind == DDCCI_KIND_CAPS ? &d->caps_wait_ms : &d->get_wait_ms;
}

static unsigned *streak_slot(struct ddcci_display *d, ddcci_kind kind)
{
    return kind == DDCCI_KIND_CAPS ? &d->caps_streak : &d->get_streak;
}

static void adapt_success(struct ddcci_display *d, ddcci_kind kind, bool first_try,
                          unsigned elapsed_ms)
{
    unsigned *wait = wait_slot(d, kind);
    unsigned *streak = streak_slot(d, kind);

    if (!first_try) {
        unsigned long unscaled;

        /* The panel needed longer than we waited: start there next time. */
        *streak = 0;
        unscaled = d->scale_num
            ? ((unsigned long)elapsed_ms * 100ul) / d->scale_num
            : elapsed_ms;
        if (unscaled < DDCCI_WAIT_MIN_MS)
            unscaled = DDCCI_WAIT_MIN_MS;
        if (unscaled > DDCCI_WAIT_MAX_MS)
            unscaled = DDCCI_WAIT_MAX_MS;
        if (unscaled > *wait)
            *wait = (unsigned)unscaled;
        return;
    }

    if (*streak < 100u)
        (*streak)++;
    /* Two clean first-try replies before shaving the wait, so one lucky
     * fast answer does not push the next command into null-message retries. */
    if (*streak >= 2u && *wait > DDCCI_WAIT_MIN_MS) {
        const unsigned step = 3u;

        if (*wait - DDCCI_WAIT_MIN_MS < step)
            *wait = DDCCI_WAIT_MIN_MS;
        else
            *wait -= step;
    }
}

static void adapt_failure(struct ddcci_display *d, ddcci_kind kind)
{
    unsigned *wait = wait_slot(d, kind);
    unsigned bumped = *wait + (*wait / 2u) + 5u;

    *streak_slot(d, kind) = 0;
    if (bumped > DDCCI_WAIT_MAX_MS)
        bumped = DDCCI_WAIT_MAX_MS;
    if (bumped > *wait)
        *wait = bumped;
}

static void note_no_ddc(struct ddcci_display *d)
{
    /* Once a frame has arrived, a later NACK is a glitch, not "no DDC". */
    if (!d->ddc_ok)
        d->ddc_checked = true;
}

static void note_ddc_ok(struct ddcci_display *d)
{
    d->ddc_checked = true;
    d->ddc_ok = true;
}

/* ---------- transactions ---------- */

/* How many address NACKs end a command. A panel that has answered before is
 * only busy (standby, input switch, still settling after another process's
 * write) and gets every retry. One that never answered gets
 * DDCCI_NACK_TRIES before "no DDC/CI" is cached, so a port with no DDC
 * slave stays cheap to rule out. */
static int nack_limit(const struct ddcci_display *d)
{
    return d->ddc_ok ? DDCCI_RETRY_MAX : DDCCI_NACK_TRIES;
}

/* Set VCP and Save are idempotent, so a write the bus rejected is sent again. */
static ddcci_status_t transact_write_only(struct ddcci_display *d,
                                          const uint8_t *w, size_t wn,
                                          ddcci_kind kind)
{
    unsigned gap = kind == DDCCI_KIND_SAVE ? DDCCI_SAVE_GAP_MS : DDCCI_SET_GAP_MS;
    ddcci_status_t st = DDCCI_ERR_IO;
    int tries, nacks = 0;

    for (tries = 0; tries < DDCCI_RETRY_MAX; tries++) {
        if (tries > 0)
            ddcci_sleep_ms(ddcci_scale_ms(d, DDCCI_REPLY_GAP_MS));

        st = bus_lock(d->fd);
        if (st != DDCCI_OK)
            return st;
        st = i2c_write(d, DDCCI_ADDR_DDC, w, wn);
        bus_unlock(d->fd);

        if (st == DDCCI_OK) {
            note_ddc_ok(d);
            schedule_gap(d, ddcci_mono_ms(), gap);
            return DDCCI_OK;
        }
        if (st == DDCCI_ERR_INVALID_ARG)
            return st;
        if (st == DDCCI_ERR_NO_DEVICE && ++nacks >= nack_limit(d))
            break;
    }
    if (st == DDCCI_ERR_NO_DEVICE) {
        note_no_ddc(d);
        return DDCCI_ERR_NO_DDC;
    }
    return st;
}

typedef enum read_outcome {
    READ_DONE,     /* st is final for this attempt */
    READ_GROW,     /* retry once with a larger read */
} read_outcome;

/*
 * Read until a checksummed, non-null frame arrives, the panel stops
 * answering, or the budget runs out. Called with the lock held, after the
 * request was written at t_write.
 */
static read_outcome read_reply(struct ddcci_display *d, ddcci_kind kind,
                               long long t_write, uint8_t *r, size_t rcap,
                               size_t *read_n, size_t *rgot, bool *grew,
                               ddcci_status_t *st_out)
{
    unsigned budget = ddcci_scale_ms(d, kind == DDCCI_KIND_CAPS
                                        ? DDCCI_CAPS_BUDGET_MS : DDCCI_GET_BUDGET_MS);
    unsigned first = ddcci_scale_ms(d, *wait_slot(d, kind));
    bool saw_null = false;
    int bad_frames = 0;
    int spins;
    ddcci_status_t st = DDCCI_OK;

    if (first > budget)
        first = budget;
    if (t_write > 0)
        sleep_until(t_write + (long long)first);
    else
        ddcci_sleep_ms(first);

    for (spins = 1; spins <= DDCCI_READ_SPIN_MAX; spins++) {
        size_t flen = 0;
        bool is_null = false;
        long long now;
        unsigned elapsed;

        st = i2c_read(d, DDCCI_ADDR_DDC, r, *read_n);
        if (st != DDCCI_OK)
            break;

        if (ddcci_frame_split(r, *read_n, &flen, &is_null) && !is_null) {
            now = ddcci_mono_ms();
            elapsed = (t_write > 0 && now > t_write) ? (unsigned)(now - t_write) : first;
            adapt_success(d, kind, spins == 1 && !saw_null, elapsed);
            note_ddc_ok(d);
            schedule_gap(d, t_write > 0 ? t_write : now, DDCCI_REPLY_GAP_MS);
            if (rgot)
                *rgot = flen;
            *st_out = DDCCI_OK;
            return READ_DONE;
        }

        if (is_null) {
            saw_null = true;
        } else if (r[0] == DDCCI_DISP_WRITE && (r[1] & DDCCI_LENGTH_FLAG) != 0) {
            /* A real header announcing more bytes than we read. */
            size_t need = 2u + (size_t)(r[1] & DDCCI_LENGTH_MASK) + 1u;

            if (!*grew && need > *read_n && need <= rcap) {
                *read_n = need;
                *grew = true;
                return READ_GROW;
            }
            bad_frames++;
        } else {
            bad_frames++;
        }

        now = ddcci_mono_ms();
        elapsed = (t_write > 0 && now > t_write) ? (unsigned)(now - t_write) : budget;
        if (elapsed >= budget || (!saw_null && bad_frames >= 2))
            break;
        ddcci_sleep_ms(ddcci_scale_ms(d, DDCCI_NULL_STEP_MS));
    }

    /* Ran out on null messages or garbage: the last read itself succeeded. */
    if (st == DDCCI_OK)
        st = saw_null ? DDCCI_ERR_TIMEOUT : DDCCI_ERR_CHECKSUM;
    *st_out = st;
    return READ_DONE;
}

ddcci_status_t ddcci_transact(struct ddcci_display *d, const uint8_t *w, size_t wn,
                              uint8_t *r, size_t rcap, size_t read_n, size_t *rgot,
                              ddcci_kind kind)
{
    ddcci_status_t st = DDCCI_ERR_IO;
    bool grew = false;
    bool write_nack = false;  /* the last attempt ended in an address NACK */
    bool reply_failed = false; /* the last attempt wrote, then got no frame */
    int tries = 0, nacks = 0;

    if (!d || d->fd < 0 || !w || wn == 0 || wn > DDCCI_PACKET_MAX)
        return DDCCI_ERR_INVALID_ARG;
    if (r && (rcap < 3 || read_n < 3))
        return DDCCI_ERR_INVALID_ARG;
    if (rcap > DDCCI_READ_MAX)
        rcap = DDCCI_READ_MAX;
    if (read_n > rcap)
        read_n = rcap;
    if (rgot)
        *rgot = 0;

    /* Settle time belongs to the previous command. Sleep before taking the
     * bus so another process can use it during our gap. */
    wait_gap(d);

    if (!r)
        return transact_write_only(d, w, wn, kind);

    while (tries < DDCCI_RETRY_MAX) {
        long long t_write;
        read_outcome out;

        if (tries > 0) {
            /* Only a missing reply says the wait was too short. A write the
             * bus rejected says nothing about the panel's timing. */
            if (reply_failed)
                adapt_failure(d, kind);
            ddcci_sleep_ms(ddcci_scale_ms(d, write_nack ? DDCCI_REPLY_GAP_MS
                                                        : DDCCI_NULL_STEP_MS));
        }
        write_nack = false;
        reply_failed = false;

        st = bus_lock(d->fd);
        if (st != DDCCI_OK)
            return st;

        st = i2c_write(d, DDCCI_ADDR_DDC, w, wn);
        if (st != DDCCI_OK) {
            bus_unlock(d->fd);
            if (st == DDCCI_ERR_INVALID_ARG)
                return st;
            tries++;
            if (st == DDCCI_ERR_NO_DEVICE) {
                write_nack = true;
                if (++nacks >= nack_limit(d))
                    break;
            }
            continue;
        }

        t_write = ddcci_mono_ms();
        out = read_reply(d, kind, t_write, r, rcap, &read_n, rgot, &grew, &st);
        bus_unlock(d->fd);

        if (out == READ_GROW) {
            /* Rewrite once with a buffer large enough for the length byte.
             * The abandoned request still needs its gap before the next. */
            if (t_write > 0)
                sleep_until(t_write + (long long)ddcci_scale_ms(d, DDCCI_REPLY_GAP_MS));
            else
                ddcci_sleep_ms(ddcci_scale_ms(d, DDCCI_REPLY_GAP_MS));
            continue;
        }
        if (st == DDCCI_OK)
            return DDCCI_OK;
        reply_failed = true;
        tries++;
    }
    if (write_nack) {
        note_no_ddc(d);
        return DDCCI_ERR_NO_DDC;
    }
    return st;
}

/* ---------- EDID over I2C ---------- */

static ddcci_status_t edid_chunk(struct ddcci_display *d, uint8_t offset,
                                 uint8_t *dst, uint16_t n)
{
    uint8_t off = offset;
    struct i2c_msg msgs[2];
    ddcci_status_t st;

    memset(dst, 0, n);
    memset(msgs, 0, sizeof(msgs));
    msgs[0].addr = DDCCI_ADDR_EDID;
    msgs[0].flags = 0;
    msgs[0].len = 1;
    msgs[0].buf = &off;
    msgs[1].addr = DDCCI_ADDR_EDID;
    msgs[1].flags = I2C_M_RD;
    msgs[1].len = n;
    msgs[1].buf = dst;

    /* Repeated start: the EEPROM address pointer is only reliable when the
     * offset write and the read share one I2C transaction. */
    st = rdwr_msgs(d, msgs, 2);
    if (st != DDCCI_ERR_UNSUPPORTED)
        return st;

    st = slave_write(d->fd, DDCCI_ADDR_EDID, &off, 1);
    if (st != DDCCI_OK)
        return st;
    return slave_read(d->fd, DDCCI_ADDR_EDID, dst, n);
}

static bool edid_sum_ok(const uint8_t *block)
{
    unsigned sum = 0;
    size_t i;

    for (i = 0; i < 128u; i++)
        sum += block[i];
    return (sum & 0xFFu) == 0;
}

/* One 128-byte block into block[0..127], read at EEPROM offset base. */
static ddcci_status_t edid_read_block(struct ddcci_display *d, uint8_t block[128],
                                      unsigned base)
{
    unsigned off = 0;
    unsigned prefer = d->edid_chunk ? d->edid_chunk : DDCCI_EDID_CHUNK;

    while (off < 128u) {
        unsigned remaining = 128u - off;
        unsigned size = prefer > remaining ? remaining : prefer;
        bool reduced = false;
        int attempts = 0;
        ddcci_status_t st = DDCCI_ERR_IO;

        while (size >= DDCCI_EDID_CHUNK_MIN && attempts < 3) {
            st = edid_chunk(d, (uint8_t)(base + off), block + off, (uint16_t)size);
            if (st == DDCCI_OK)
                break;
            if (st == DDCCI_ERR_NO_DEVICE)
                return st;
            reduced = true;
            attempts++;
            size /= 2u;
        }
        if (st != DDCCI_OK)
            return st;
        /* Remember a smaller size only when a full attempt failed, so the
         * next chunk does not pay a kernel timeout on DP-AUX's 16-byte cap. */
        if (reduced)
            d->edid_chunk = prefer = size;
        off += size;
    }
    return DDCCI_OK;
}

ddcci_status_t ddcci_read_edid_i2c(struct ddcci_display *d, ddcci_edid *out)
{
    uint8_t raw[DDCCI_EDID_LEN_MAX];
    size_t len = DDCCI_EDID_LEN_MIN;
    ddcci_status_t st;

    if (!d || d->fd < 0 || !out)
        return DDCCI_ERR_INVALID_ARG;

    memset(raw, 0, sizeof(raw));
    st = bus_lock(d->fd);
    if (st != DDCCI_OK)
        return st;

    st = edid_read_block(d, raw, 0);
    /* Extension count is only meaningful when block 0's checksum matches.
     * A garbage count would otherwise cost another slow I2C read. */
    if (st == DDCCI_OK && edid_sum_ok(raw) && raw[126] >= 1 && raw[126] <= 3) {
        if (edid_read_block(d, raw + 128, 128) == DDCCI_OK)
            len = DDCCI_EDID_LEN_MAX;
    }
    bus_unlock(d->fd);
    if (st != DDCCI_OK)
        return st;

    /* Some panels ignore DDC/CI if it follows EDID with no gap. */
    schedule_gap(d, ddcci_mono_ms(), DDCCI_EDID_GAP_MS);
    return ddcci_parse_edid(raw, len, out);
}
