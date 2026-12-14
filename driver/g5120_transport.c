#define G5120_LIB 1
#include "g5120_transport.h"

/* CLI-only helpers are unused when the file is built as the driver library. */
#define CLI_ONLY __attribute__((unused))
// cprobe.c — C port of the proven Go SPI/EC transport (B1 of the driver work).
//
// Byte-for-byte the same wire protocol as the Go probe:
//
//   write:  CC F2 <seq_lo> <seq_hi> <pack> <256 zero bytes>
//   read :  BB F1 00 00 <256 bytes>   (the first 4 rx bytes are status)
//   pack :  <flags> <len_lo> <len_hi> <sum(3)> <payload>
//   msg  :  <cmd> <len_lo> <len_hi> <payload...> <0xAA - sum(...)>
//
// Reads are paced by the EC's data-ready interrupt (ACPI GpioInt, line 279 on
// this machine): no pulse, no read. That is what made the image record arrive
// intact (30 windows, 0 restages, captured 2026-11-28).
//
// Modes:
//   --selftest            check the encoders against frames captured from the wire
//   --state               a8 health check + version, then ae MCU state
//   --capture out.pgm     d4 -> 32 arm -> wait touch -> 20 -> 0xC0 plaintext
//                         frame -> decode -> PGM -> 34 arm
//
// Build: make
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <time.h>
#include <unistd.h>

#include <linux/spi/spidev.h>

#include "native.h"   // OpenSSL PSK endpoint shared with the Go probe

#define PSK_LEN 32

// ---------------------------------------------------------------- constants

#define WINDOW 256

#define FLAG_MSG 0xa0
#define FLAG_TLS 0xb0
#define FLAG_TLS_ALT 0xb2
#define FLAG_PLAIN_FRAME 0xc0

#define CMD_FW_VERSION 0xa8
#define CMD_MCU_STATE 0xae
#define CMD_GET_IMAGE 0x20
#define CMD_TLS_UP 0xd4
#define CMD_FDT_DOWN 0x32
#define CMD_FDT_UP 0x34

#define IMG_W 64
#define IMG_H 80
#define IMG_SAMPLES (IMG_W * IMG_H)
#define IMG_PACKED_LEN (IMG_SAMPLES / 4 * 6)  // 7680
#define IMG_HEADER_LEN 8
#define IMG_WRAPPED_LEN (IMG_PACKED_LEN + IMG_HEADER_LEN + 5)  // 7693

// ---------------------------------------------------------------- transport

static int spi_fd = -1;
static int irq_fd = -1;
static uint32_t spi_hz = 10000000;
static int verbose = 1;

static void vlog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void vlog(const char *fmt, ...) {
    if (!verbose) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stdout, fmt, ap);
    va_end(ap);
    fflush(stdout);
}

static long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static int spi_open(const char *path) {
    spi_fd = open(path, O_RDWR | O_CLOEXEC);
    if (spi_fd < 0) {
        fprintf(stderr, "open %s: %s\n", path, strerror(errno));
        return -1;
    }
    uint8_t mode = SPI_MODE_0, bits = 8;
    if (ioctl(spi_fd, SPI_IOC_WR_MODE, &mode) < 0 ||
        ioctl(spi_fd, SPI_IOC_WR_BITS_PER_WORD, &bits) < 0 ||
        ioctl(spi_fd, SPI_IOC_WR_MAX_SPEED_HZ, &spi_hz) < 0) {
        fprintf(stderr, "spi config: %s\n", strerror(errno));
        return -1;
    }
    vlog("spi: %s mode0 8bit %u Hz\n", path, spi_hz);
    return 0;
}

static int spi_xfer(const uint8_t *tx, uint8_t *rx, size_t len) {
    struct spi_ioc_transfer tr;
    memset(&tr, 0, sizeof(tr));
    tr.tx_buf = (unsigned long)tx;
    tr.rx_buf = (unsigned long)rx;
    tr.len = (uint32_t)len;
    tr.speed_hz = spi_hz;
    tr.bits_per_word = 8;
    return ioctl(spi_fd, SPI_IOC_MESSAGE(1), &tr);
}

// ------------------------------------------------------------- IRQ pacing

struct gpio_event_request {
    uint32_t lineoffset;
    uint32_t handleflags;
    uint32_t eventflags;
    char consumer_label[32];
    int32_t fd;
};

#define GPIO_GET_LINEEVENT_IOCTL 0xC030B404u
#define GPIOHANDLE_REQUEST_INPUT 1u
#define GPIOHANDLE_REQUEST_BIAS_PULL_UP 32u
#define GPIOEVENT_REQUEST_RISING_EDGE 1u

static int gpio_open_irq(const char *chip, int line) {
    int cfd = open(chip, O_RDWR | O_CLOEXEC);
    if (cfd < 0) {
        fprintf(stderr, "open %s: %s\n", chip, strerror(errno));
        return -1;
    }
    int fd = -1;
    for (int attempt = 0; attempt < 2; attempt++) {
        struct gpio_event_request req;
        memset(&req, 0, sizeof(req));
        req.lineoffset = (uint32_t)line;
        req.handleflags = GPIOHANDLE_REQUEST_INPUT |
                          (attempt == 0 ? GPIOHANDLE_REQUEST_BIAS_PULL_UP : 0);
        req.eventflags = GPIOEVENT_REQUEST_RISING_EDGE;
        snprintf(req.consumer_label, sizeof(req.consumer_label), "g5120c");
        if (ioctl(cfd, GPIO_GET_LINEEVENT_IOCTL, &req) == 0) {
            fd = req.fd;
            break;
        }
    }
    if (fd < 0) {
        fprintf(stderr, "gpio line %d on %s: %s\n", line, chip, strerror(errno));
        close(cfd);
        return -1;
    }
    close(cfd);
    irq_fd = fd;
    vlog("irq: line %d on %s requested (input, rising edge)\n", line, chip);
    return 0;
}

// wait_irq returns 1 on a pulse, 0 on timeout, -1 on error.
static int wait_irq(int timeout_ms) {
    if (irq_fd < 0) return 1;  // no IRQ: unpaced fallback
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(irq_fd, &rfds);
    struct timeval tv;
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    int n = select(irq_fd + 1, &rfds, NULL, NULL, &tv);
    if (n < 0) {
        if (errno == EINTR) return 1;
        fprintf(stderr, "select: %s\n", strerror(errno));
        return -1;
    }
    if (n == 0) return 0;
    uint8_t buf[16];
    if (read(irq_fd, buf, sizeof(buf)) < 0) {
        fprintf(stderr, "read irq: %s\n", strerror(errno));
        return -1;
    }
    return 1;
}

// -------------------------------------------------------------- pack layer

static uint8_t pack_checksum(const uint8_t *h) { return (uint8_t)(h[0] + h[1] + h[2]); }

static uint8_t msg_checksum(const uint8_t *b, size_t n) {
    unsigned sum = 0;
    for (size_t i = 0; i < n; i++) sum += b[i];
    return (uint8_t)(0xaa - (sum & 0xff));
}

static size_t encode_pack(uint8_t *out, uint8_t flags, const uint8_t *payload, size_t n) {
    out[0] = flags;
    out[1] = (uint8_t)(n & 0xff);
    out[2] = (uint8_t)((n >> 8) & 0xff);
    out[3] = pack_checksum(out);
    memcpy(out + 4, payload, n);
    return 4 + n;
}

static size_t encode_message(uint8_t *out, uint8_t cmd, const uint8_t *payload, size_t n) {
    out[0] = cmd;
    out[1] = (uint8_t)((n + 1) & 0xff);
    out[2] = (uint8_t)(((n + 1) >> 8) & 0xff);
    memcpy(out + 3, payload, n);
    out[3 + n] = msg_checksum(out, 3 + n);
    return 4 + n;
}

// ------------------------------------------------------------- stream layer

#define STREAM_MAX (IMG_WRAPPED_LEN + 2048)
static uint8_t stream[STREAM_MAX];
static size_t stream_len;

static void stream_reset(void) { stream_len = 0; }

// stream_feed mirrors the Go ringAccumulator: find the longest overlap between
// the held suffix and the new window's prefix (k >= 4). Append only the new
// bytes; with no overlap, append the whole window.
static void stream_feed(const uint8_t *w, size_t n) {
    if (stream_len + n > STREAM_MAX) {
        size_t drop = stream_len + n - STREAM_MAX;
        memmove(stream, stream + drop, stream_len - drop);
        stream_len -= drop;
    }
    size_t maxk = n < stream_len ? n : stream_len;
    for (size_t k = maxk; k >= 4; k--) {
        if (memcmp(stream + stream_len - k, w, k) == 0) {
            memcpy(stream + stream_len, w + k, n - k);
            stream_len += n - k;
            return;
        }
    }
    memcpy(stream + stream_len, w, n);
    stream_len += n;
}

static int valid_flags(uint8_t f) {
    return f == FLAG_MSG || f == FLAG_TLS || f == FLAG_TLS_ALT || f == FLAG_PLAIN_FRAME;
}

static int stream_take(uint8_t *out, size_t cap, size_t *out_len) {
    for (size_t i = 0; i + 4 <= stream_len; i++) {
        uint8_t f = stream[i];
        if (!valid_flags(f)) continue;
        size_t l = (size_t)stream[i + 1] | ((size_t)stream[i + 2] << 8);
        if (l < 1 || l > 32768) continue;
        if (stream[i + 3] != pack_checksum(stream + i)) continue;
        if (i + 4 + l > stream_len) continue;
        if (4 + l > cap) return -1;
        memcpy(out, stream + i, 4 + l);
        *out_len = 4 + l;
        size_t drop = i + 4 + l;
        memmove(stream, stream + drop, stream_len - drop);
        stream_len -= drop;
        return 1;
    }
    return 0;
}

// ---------------------------------------------------------- retry stashes
//
// Two ordering hazards are handled here rather than by assuming a reply order:
//   pending_pack  a whole non-message pack read while waiting for an ACK (the
//                 EC can put the image frame in front of something else) is
//                 handed back to the next read_pack instead of being dropped.
//   early_msg     a data message (for example the 0xa8 version string) read
//                 while waiting for its ACK is kept for the next read_message.
static uint8_t pending_pack[32768];
static size_t pending_len;
static uint8_t early_msg[256];
static size_t early_len;
static uint8_t early_cmd;
static int early_valid;

static void stashes_reset(void) {
    pending_len = 0;
    early_valid = 0;
    early_len = 0;
}

// ------------------------------------------------------------ I/O helpers

static uint16_t g_seq;

// poll_fallback allows a read when the data-ready pulse does not come. It is
// enabled for small-message paths (state, arm probe, TLS handshake) but NOT
// for image capture, where unpaced reads corrupt the stream. This is the same
// poll-then-scan approach m0_tls_alert uses, kept only as a stall breaker.
static int poll_fallback;
static uint8_t *out_pix_ptr;
static volatile int lib_cancelled;  /* set by the driver on fprintd cancel */
static int g_session_warm;              /* TLS 会话已建立（跨 open/close 保留） */
static long g_last_frame_ms;           /* 上一次成功取到帧的时间（抬手门控） */
static int g_keepalive_ms;              /* >0: 等待手指超时后返回 -5（让 fprintd 重启验证） */
static double g_last_boot_off = -1.0;    /* CLOCK_BOOTTIME - CLOCK_MONOTONIC 基线（睡眠期间会增大） */

static double boottime_s(void) {
    struct timespec ts;
    clock_gettime (CLOCK_BOOTTIME, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}
/* 系统睡眠会使 BOOTTIME 与 MONOTONIC 的偏移增大；返回 1 表示检测到 resume。 */
static int consume_suspend_gap(void) {
    double off = boottime_s () - now_s ();
    int slept = (g_last_boot_off >= 0.0 && off - g_last_boot_off > 1.0);
    g_last_boot_off = off;
    return slept;
}

static int g_touch_timeout_s;           /* 长等待秒数（0=60s 默认） */
static int session_warm_get(void) { return __atomic_load_n (&g_session_warm, __ATOMIC_RELAXED); }
static void session_warm_set(int v) { __atomic_store_n (&g_session_warm, v, __ATOMIC_RELAXED); }

void g5120_lib_session_invalidate(void) {
    session_warm_set (0);
    g_last_boot_off = -1.0;
    g_last_frame_ms = 0;
}
static double poll_until;  // poll only for a short window after a write

static void write_frame(const uint8_t *pack, size_t n) {
    g_seq++;
    size_t total = 4 + n + WINDOW;
    uint8_t *tx = calloc(1, total);
    uint8_t *rx = calloc(1, total);
    if (!tx || !rx) {
        fprintf(stderr, "out of memory\n");
        exit(1);
    }
    tx[0] = 0xcc;
    tx[1] = 0xf2;
    tx[2] = (uint8_t)(g_seq & 0xff);
    tx[3] = (uint8_t)(g_seq >> 8);
    memcpy(tx + 4, pack, n);
    if (spi_xfer(tx, rx, total) < 0) fprintf(stderr, "spi write: %s\n", strerror(errno));
    free(tx);
    free(rx);
    stream_reset();
    stashes_reset();
    if (poll_fallback) poll_until = now_s() + 2.0;
    usleep(60000);  // the EC needs a moment before the ACK exists (Go does the same)
}

// read_pack_raw reads from the wire/stream, ignoring the pending stash.
static int read_pack_raw(uint8_t *pack, size_t cap, size_t *pack_len, double deadline) {
    uint8_t tx[4 + WINDOW];
    uint8_t rx[4 + WINDOW];
    memset(tx, 0, sizeof(tx));
    tx[0] = 0xbb;
    tx[1] = 0xf1;

    while (now_s() < deadline) {
        if (lib_cancelled) return -1;
        int w = stream_take(pack, cap, pack_len);
        if (w != 0) return w;
        int irq = wait_irq(100);
        if (irq < 0) return -1;
        if (irq == 0 && !(poll_fallback && now_s() < poll_until)) continue;  // no pulse: do not read
        memset(rx, 0, sizeof(rx));
        if (spi_xfer(tx, rx, sizeof(tx)) < 0) {
            fprintf(stderr, "spi read: %s\n", strerror(errno));
            return -1;
        }
        stream_feed(rx + 4, WINDOW);
    }
    return 0;
}

// read_pack returns the stashed pack first, then reads from the wire.
static int read_pack(uint8_t *pack, size_t cap, size_t *pack_len, double deadline) {
    if (pending_len > 0) {
        if (pending_len > cap) return -1;
        memcpy(pack, pending_pack, pending_len);
        *pack_len = pending_len;
        pending_len = 0;
        return 1;
    }
    return read_pack_raw(pack, cap, pack_len, deadline);
}

// parse_message validates a pack as a protocol message.
//   pack: <flags> <len16> <sum> | <cmd> <len16> <payload> <checksum>
// The message length field counts the payload plus the checksum byte.
static int parse_message(const uint8_t *pack, size_t plen, uint8_t *cmd,
                         const uint8_t **payload, size_t *payload_len) {
    if (plen < 8 || pack[0] != FLAG_MSG) return 0;
    size_t mlen = (size_t)pack[5] | ((size_t)pack[6] << 8);
    if (mlen < 2 || 7 + mlen > plen) return 0;
    size_t n = mlen - 1;
    if (msg_checksum(pack + 4, 3 + n) != pack[4 + 3 + n]) return 0;
    *cmd = pack[4];
    *payload = pack + 7;
    *payload_len = n;
    return 1;
}

// read_any_message returns the next well-formed protocol message, whatever its
// command byte. ACKs have command 0xb0 with payload[0] = the acknowledged
// command; data messages carry the command itself.
static int read_any_message(uint8_t *cmd, uint8_t *out, size_t cap, size_t *out_len,
                            double deadline) {
    uint8_t pack[65536];
    for (;;) {
        size_t plen = 0;
        int r = read_pack_raw(pack, sizeof(pack), &plen, deadline);
        if (r <= 0) return r;
        const uint8_t *payload = NULL;
        size_t n = 0;
        uint8_t c;
        if (!parse_message(pack, plen, &c, &payload, &n)) {
            if (pending_len == 0 && plen <= sizeof(pending_pack)) {
                memcpy(pending_pack, pack, plen);
                pending_len = plen;
                vlog("  (stash pack flags=0x%02x len=%zu for a later read)\n", pack[0], plen);
            } else {
                vlog("  (skip pack flags=0x%02x len=%zu)\n", pack[0], plen);
            }
            continue;
        }
        if (n > cap) n = cap;
        memcpy(out, payload, n);
        *cmd = c;
        *out_len = n;
        return 1;
    }
}

// read_message waits for a message whose command byte is want_cmd and whose
// payload length is in [min_len, max_len].
static int read_message(uint8_t want_cmd, size_t min_len, size_t max_len, uint8_t *out,
                        size_t *out_len, double deadline) {
    uint8_t msg[256];
    if (early_valid) {
        if (early_cmd == want_cmd && early_len >= min_len && early_len <= max_len) {
            early_valid = 0;
            if (early_len > *out_len) early_len = *out_len;
            memcpy(out, early_msg, early_len);
            *out_len = early_len;
            return 1;
        }
        early_valid = 0;  // not what this caller wants; drop it
    }
    for (;;) {
        size_t n = sizeof(msg);
        uint8_t cmd;
        int r = read_any_message(&cmd, msg, sizeof(msg), &n, deadline);
        if (r <= 0) return r;
        if (cmd != want_cmd || n < min_len || n > max_len) {
            vlog("  (skip message cmd=0x%02x payload=%zu)\n", cmd, n);
            continue;
        }
        if (n > *out_len) n = *out_len;
        memcpy(out, msg, n);
        *out_len = n;
        return 1;
    }
}

// send_pack writes an arbitrary pack (the TLS records go out as 0xb0 packs).
static void send_pack(uint8_t flags, const uint8_t *payload, size_t n) {
    uint8_t *pack = malloc(4 + n);
    if (!pack) {
        fprintf(stderr, "out of memory\n");
        exit(1);
    }
    size_t plen = encode_pack(pack, flags, payload, n);
    write_frame(pack, plen);
    free(pack);
}

static int send_cmd(uint8_t cmd, const uint8_t *payload, size_t n) {
    uint8_t msg[64];
    uint8_t pack[80];
    size_t mlen = encode_message(msg, cmd, payload, n);
    size_t plen = encode_pack(pack, FLAG_MSG, msg, mlen);
    write_frame(pack, plen);
    return 0;
}

static int last_ack_status = -1;

static int wait_ack(uint8_t acked, double deadline) {
    uint8_t p[256];
    for (;;) {
        size_t n = sizeof(p);
        uint8_t cmd;
        int r = read_any_message(&cmd, p, sizeof(p), &n, deadline);
        if (r <= 0) return r;
        if (cmd == 0xb0 && n >= 2 && p[0] == acked) {
            last_ack_status = p[1];
            vlog("  ack 0x%02x status 0x%02x\n", acked, p[1]);
            return 1;
        }
        if (cmd != 0xb0 && !early_valid && n <= sizeof(early_msg)) {
            memcpy(early_msg, p, n);
            early_len = n;
            early_cmd = cmd;
            early_valid = 1;
            vlog("  (stash early data cmd=0x%02x payload=%zu while waiting ack 0x%02x)\n",
                 cmd, n, acked);
            continue;
        }
        vlog("  (skip message cmd=0x%02x payload=%zu while waiting ack 0x%02x)\n",
             cmd, n, acked);
    }
}

// -------------------------------------------------------------- image path

static void decode12(const uint8_t *raw, uint8_t *out) {
    int n = 0;
    for (int i = 0; i < IMG_PACKED_LEN; i += 6) {
        const uint8_t *c = raw + i;
        out[n++] = (uint8_t)((((c[0] & 0x0f) << 8) | c[1]) >> 4);
        out[n++] = (uint8_t)(((c[3] << 4) | (c[0] >> 4)) >> 4);
        out[n++] = (uint8_t)((((c[5] & 0x0f) << 8) | c[2]) >> 4);
        out[n++] = (uint8_t)(((c[4] << 4) | (c[5] >> 4)) >> 4);
    }
}

static int write_pgm(const char *path, const uint8_t *pix) {
    FILE *f = fopen(path, "wb");
    if (!f) {
        fprintf(stderr, "create %s: %s\n", path, strerror(errno));
        return -1;
    }
    fprintf(f, "P5\n%d %d\n255\n", IMG_W, IMG_H);
    fwrite(pix, 1, IMG_SAMPLES, f);
    fclose(f);
    return 0;
}

// ----------------------------------------------------------- command modes

// vendor finger-down thresholds for this EC (docs/protocol.md)
static const uint8_t vendor_down_thr[6] = {0xb8, 0xc5, 0xab, 0xb9, 0xaa, 0xb9};

static int send_arm(uint8_t cmd, const uint8_t thr[6], uint16_t timestamp) {
    uint8_t payload[16];
    memset(payload, 0, sizeof(payload));
    payload[0] = (cmd == CMD_FDT_DOWN) ? 0x0c : 0x0e;
    payload[1] = 0x01;
    for (int i = 0; i < 6; i++) {
        payload[2 + 2 * i] = 0x80;
        payload[3 + 2 * i] = thr[i];
    }
    size_t n = 14;
    if (cmd == CMD_FDT_DOWN) {
        payload[14] = (uint8_t)(timestamp & 0xff);
        payload[15] = (uint8_t)(timestamp >> 8);
        n = 16;
    }
    return send_cmd(cmd, payload, n);
}

// request_state asks the EC for its MCU state. Two request forms are known:
// the historical fixed payload (0xae 55 a2 52 00 00) and the reference driver's
// timestamped form (0xaf 55 <ms16> 00 00). The EC can ignore a repeated fixed
// timestamp, which matches the "a8 answers, 0xae silent" wedge seen on
// 2026-11-28, so both are tried.
static int request_state(uint8_t *msg, size_t *mlen, double timeout_s) {
    *mlen = 256;
    double now = now_s();
    send_cmd(CMD_MCU_STATE, (const uint8_t[]){0x55, 0xa2, 0x52, 0x00, 0x00}, 5);
    if (read_message(CMD_MCU_STATE, 1, 64, msg, mlen, now + timeout_s) > 0) return 1;

    uint16_t ts = (uint16_t)(now_s() * 1000);
    uint8_t req[5] = {0x55, (uint8_t)(ts & 0xff), (uint8_t)(ts >> 8), 0x00, 0x00};
    *mlen = 256;
    now = now_s();
    send_cmd(0xaf, req, 5);
    if (read_message(CMD_MCU_STATE, 1, 64, msg, mlen, now + timeout_s) > 0) return 1;
    return 0;
}

static CLI_ONLY int mode_state(void) {
    poll_fallback = 1;
    uint8_t msg[256];
    size_t mlen;
    double now;

    now = now_s();
    send_cmd(CMD_FW_VERSION, (const uint8_t[]){0x00, 0x00}, 2);
    if (wait_ack(CMD_FW_VERSION, now + 2.0) <= 0) {
        fprintf(stderr, "no ack for 0xa8\n");
        return 1;
    }
    now = now_s();
    mlen = sizeof(msg);
    if (read_message(CMD_FW_VERSION, 5, 64, msg, &mlen, now + 3.0) <= 0) {
        fprintf(stderr, "no version data\n");
        return 1;
    }
    vlog("firmware: ");
    for (size_t i = 0; i < mlen; i++) {
        unsigned char c = msg[i];
        vlog("%c", (c >= 0x20 && c < 0x7f) ? c : '.');
    }
    vlog("  (");
    for (size_t i = 0; i < mlen; i++) vlog("%02x", msg[i]);
    vlog(")\n");

    if (request_state(msg, &mlen, 3.0) <= 0) {
        fprintf(stderr, "no 0xae reply (both the fixed 0xae and timestamped 0xaf forms)\n");
        return 1;
    }
    vlog("state: ");
    for (size_t i = 0; i < mlen; i++) vlog("%02x", msg[i]);
    vlog("\n");
    return 0;
}

// read_psk loads the raw 32-byte pre-shared key written by goodix-dpapi.
static int read_psk(const char *path, uint8_t psk[PSK_LEN]) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "open PSK %s: %s\n", path, strerror(errno));
        return -1;
    }
    size_t n = fread(psk, 1, PSK_LEN, f);
    fclose(f);
    if (n != PSK_LEN) {
        fprintf(stderr, "PSK %s is %zu bytes, want %d\n", path, n, PSK_LEN);
        return -1;
    }
    return 0;
}

// Host records are accumulated before being sent, one pack per TLS record (the
// EC expects one record per 0xb0 pack). A drain can end in the middle of a
// record, so the remainder is kept for the next drain instead of being dropped.
static uint8_t tls_out[65536];
static size_t tls_out_len;

static void tls_flush_records(void) {
    size_t off = 0;
    while (off + 5 <= tls_out_len) {
        size_t rl = ((size_t)tls_out[off + 3] << 8) | tls_out[off + 4];
        size_t total = 5 + rl;
        if (off + total > tls_out_len) break;
        vlog("  tls: host record type=%u len=%zu\n", tls_out[off], total);
        send_pack(FLAG_TLS, tls_out + off, total);
        off += total;
    }
    if (off > 0) {
        memmove(tls_out, tls_out + off, tls_out_len - off);
        tls_out_len -= off;
    }
}

static void tls_accumulate(const uint8_t *buf, size_t n) {
    if (tls_out_len + n > sizeof(tls_out)) {
        fprintf(stderr, "tls: output buffer overflow\n");
        return;
    }
    memcpy(tls_out + tls_out_len, buf, n);
    tls_out_len += n;
}

// drain_pending reads up to max packs with a short deadline each, discarding
// them. The Go transport's sendAndCollect reads several windows after every
// command; doing the same here stops staged leftovers from hiding the next
// reply (the EC's data-ready line would otherwise stay high and never pulse).
/* Drains until the EC has been quiet for a short while (or max packs). Used
 * before asking for an image so a replayed stale frame cannot be mistaken for
 * the new one. */
static int g_replay_hint = 20;   /* 观测到的重放包规模（自适应排空用） */
static int replay_hint_get(void) { return __atomic_load_n (&g_replay_hint, __ATOMIC_RELAXED); }
static void replay_hint_set(int v) { __atomic_store_n (&g_replay_hint, v, __ATOMIC_RELAXED); }
static void drain_until_quiet(int max_packs, int quiet_ms);

static void adaptive_drain(void) {
    int hint = replay_hint_get ();
    int q = 80 + hint * 5;
    if (q > 320) q = 320;
    int max = hint + 12;
    if (max < 20) max = 20;
    if (max > 72) max = 72;
    drain_until_quiet(max, q);
}

static void drain_until_quiet(int max_packs, int quiet_ms) {
    uint8_t p[65536];
    int quiet = 0, dropped = 0;
    for (int i = 0; i < max_packs; i++) {
        size_t n = 0;
        int r = read_pack(p, sizeof(p), &n, now_s() + quiet_ms / 1000.0);
        if (r <= 0) {
            if (++quiet >= 2) break;
            continue;
        }
        quiet = 0;
        dropped++;
        vlog("  (drain: dropped replayed pack flags=0x%02x len=%zu)\n", p[0], n);
    }
    if (dropped > 0) {
        int h = (replay_hint_get () * 3 + dropped) / 4;
        if (h < 4) h = 4;
        if (h > 80) h = 80;
        replay_hint_set (h);
    }
}

static void drain_pending(int max, double slice) {
    uint8_t p[65536];
    for (int i = 0; i < max; i++) {
        size_t n = 0;
        int r = read_pack(p, sizeof(p), &n, now_s() + slice);
        if (r <= 0) return;
        vlog("  (drain: skipped pack flags=0x%02x len=%zu)\n", p[0], n);
    }
}

// quiet_wait keeps reading until the EC has been silent for quiet_s. The Go
// probe's sendAndCollect does the same after every command, and on the
// successful 2026-11-28 run the arm was sent 1.5 s after the 0xd4 ACK; sending
// it sooner made this EC drop the command.
static void quiet_wait(double quiet_s, double max_s) {
    double start = now_s();
    double quiet_until = now_s() + quiet_s;
    double deadline = start + max_s;
    while (now_s() < quiet_until && now_s() < deadline) {
        uint8_t p[65536];
        size_t n = 0;
        int r = read_pack(p, sizeof(p), &n, now_s() + 0.2);
        if (r > 0) {
            vlog("  (quiet wait: skipped pack flags=0x%02x len=%zu)\n", p[0], n);
            quiet_until = now_s() + quiet_s;
        }
    }
}

// The EC sometimes encrypts its Finished without sending a ChangeCipherSpec
// (measured 2026-11-22 01:12; the Go bridge handles the same quirk). OpenSSL
// cannot decrypt a record it was never told was encrypted, so a synthetic CCS
// is fed to the local endpoint only; nothing extra goes to the device.
static int dev_ccs;      // the EC has sent a real ChangeCipherSpec
static int ccs_injected; // we supplied one locally

static const uint8_t synthetic_ccs[6] = {0x14, 0x03, 0x03, 0x00, 0x01, 0x01};

static int looks_like_encrypted_finished(const uint8_t *rec, size_t total) {
    if (total < 5 + 16 || rec[0] != 0x16) return 0;
    switch (rec[5]) {
    case 0x00: case 0x01: case 0x02: case 0x0b: case 0x0c: case 0x0d:
    case 0x0e: case 0x0f: case 0x10: case 0x14: case 0x16:
        return 0;  // a plaintext handshake message
    }
    return 1;
}

// The EC re-emits its output buffer instead of staging a new response. The Go
// transport drops such packs before the endpoint sees them: identical payload,
// or the same 4-byte pack header and length with a different body (a pack
// captured mid-rewrite). Reset on every new 0xd0 session.
struct tls_shape {
    uint8_t head[4];
    uint8_t *body;
    size_t body_len;
};
#define TLS_SHAPES_MAX 32
#define TLS_SHAPE_BODY_MAX 16384
static struct tls_shape tls_shapes[TLS_SHAPES_MAX];
static int tls_shape_count;

static void tls_shapes_reset(void) {
    for (int i = 0; i < tls_shape_count; i++) free(tls_shapes[i].body);
    tls_shape_count = 0;
}

static int tls_is_repeated(const uint8_t *pack, size_t plen) {
    const uint8_t *payload = pack + 4;
    size_t n = plen - 4;
    for (int i = 0; i < tls_shape_count; i++) {
        struct tls_shape *s = &tls_shapes[i];
        if (s->body_len == n && s->body && memcmp(s->body, payload, n) == 0) return 1;
        if (s->body_len == n && memcmp(s->head, pack, 4) == 0) return 1;
    }
    if (n <= TLS_SHAPE_BODY_MAX) {
        if (tls_shape_count == TLS_SHAPES_MAX) {
            free(tls_shapes[0].body);
            memmove(&tls_shapes[0], &tls_shapes[1],
                    sizeof(tls_shapes[0]) * (TLS_SHAPES_MAX - 1));
            tls_shape_count--;
        }
        struct tls_shape *s = &tls_shapes[tls_shape_count++];
        memcpy(s->head, pack, 4);
        s->body = malloc(n);
        if (s->body) {
            memcpy(s->body, payload, n);
            s->body_len = n;
        } else {
            s->body_len = 0;
        }
    }
    return 0;
}

static const char *tls_fail_name(int code) {
    switch (code) {
    case -1: return "endpoint error";
    case -2: return "local policy";
    case -3: return "PSK / record MAC mismatch";
    case -4: return "buffer overflow";
    case -5: return "closed by the EC";
    }
    return "unknown";
}

// feed_tls_payload hands one 0xb0 pack payload to the endpoint, applying the
// two device quirks the Go bridge learned: a missing CCS before an encrypted
// Finished, and a late CCS after one was already supplied locally.
static int feed_tls_payload(g5120_endpoint *e, const uint8_t *p, size_t n) {
    size_t off = 0, recs = 0;
    int split = 1;
    while (off < n) {
        if (off + 5 > n) { split = 0; break; }
        size_t rl = ((size_t)p[off + 3] << 8) | p[off + 4];
        if (off + 5 + rl > n) { split = 0; break; }
        off += 5 + rl;
        recs++;
    }
    if (!split || recs == 0) {
        // Not a whole number of records: TLS is a stream, forward verbatim.
        // The Go bridge still inspects the raw payload for the missing-CCS
        // quirk in this case, because the record may be split across packs.
        if (!dev_ccs && looks_like_encrypted_finished(p, n)) {
            if (g5120_feed(e, synthetic_ccs, sizeof(synthetic_ccs)) != 0) return -1;
            dev_ccs = 1;
            ccs_injected = 1;
            vlog("  tls: the EC encrypted its Finished without a ChangeCipherSpec; supplied one locally\n");
        }
        return g5120_feed(e, p, n) == 0 ? 0 : -1;
    }
    off = 0;
    while (off < n) {
        size_t rl = ((size_t)p[off + 3] << 8) | p[off + 4];
        size_t total = 5 + rl;
        const uint8_t *rec = p + off;
        if (rec[0] == 20) {  // ChangeCipherSpec
            if (ccs_injected) {
                vlog("  tls: dropping a late ChangeCipherSpec; one was supplied locally\n");
                off += total;
                continue;
            }
            dev_ccs = 1;
        } else if (rec[0] == 22 && !dev_ccs && looks_like_encrypted_finished(rec, total)) {
            if (g5120_feed(e, synthetic_ccs, sizeof(synthetic_ccs)) != 0) return -1;
            dev_ccs = 1;
            ccs_injected = 1;
            vlog("  tls: the EC encrypted its Finished without a ChangeCipherSpec; supplied one locally\n");
        }
        if (g5120_feed(e, rec, total) != 0) return -1;
        off += total;
    }
    return 0;
}

// do_handshake runs the TLS-PSK handshake with the EC as client and this host
// as server, using the same OpenSSL endpoint the Go probe validated.
// Returns 0 when the EC's Finished has been verified.
static int do_handshake_once(const char *psk_path) {
    poll_fallback = 1;
    uint8_t psk[PSK_LEN];
    if (read_psk(psk_path, psk) < 0) return 1;

    dev_ccs = 0;
    ccs_injected = 0;
    tls_shapes_reset();
    int err = 0;
    if (g5120_preflight() != 0) {
        fprintf(stderr, "tls: preflight rejected the local OpenSSL policy\n");
        return 1;
    }
    g5120_endpoint *e = g5120_new(psk, 0, &err);
    if (!e) {
        fprintf(stderr, "tls: endpoint creation failed (%d)\n", err);
        return 1;
    }

    // 0xd0 asks the EC to open the handshake; it sends no ACK, the ClientHello
    // is the answer.
    send_cmd(0xd0, (const uint8_t[]){0x00, 0x00}, 2);

    uint8_t out[65536];
    uint8_t pack[65536];
    double deadline = now_s() + 20.0;
    int rc = 0;
    for (;;) {
        if (lib_cancelled) { rc = 1; break; }
        int dn = g5120_drain(e, out, sizeof(out));
        if (dn < 0) {
            fprintf(stderr, "tls: output drain failed (%d)\n", dn);
            rc = 1;
            break;
        }
        if (dn > 0) {
            tls_accumulate(out, (size_t)dn);
            tls_flush_records();
        }
        if (g5120_ready(e)) break;
        if (now_s() > deadline) {
            fprintf(stderr, "tls: handshake timed out\n");
            rc = 1;
            break;
        }
        size_t plen = 0;
        double slice = now_s() + 1.0;
        if (slice > deadline) slice = deadline;
        int r = read_pack(pack, sizeof(pack), &plen, slice);
        if (r < 0) { rc = 1; break; }
        if (r > 0) {
            if (pack[0] == FLAG_TLS || pack[0] == FLAG_TLS_ALT) {
                if (tls_is_repeated(pack, plen)) {
                    vlog("  tls: dropping a replayed TLS pack (%zu bytes)\n", plen);
                } else {
                    vlog("  tls: ec record type=%u len=%zu\n", pack[4], plen - 4);
                    if (feed_tls_payload(e, pack + 4, plen - 4) != 0) {
                        fprintf(stderr, "tls: feed failed\n");
                        rc = 1;
                        break;
                    }
                }
            } else {
                vlog("  (handshake: skip pack flags=0x%02x len=%zu)\n", pack[0], plen);
            }
        }
        int step = g5120_step(e, out, sizeof(out));
        if (step < 0) {
            fprintf(stderr, "tls: handshake failed (%d: %s)\n", step, tls_fail_name(step));
            rc = 1;
            break;
        }
        if (step > 0) vlog("  (handshake: %d app byte(s))\n", step);
    }
    if (rc == 0) {
        // flush whatever the server still owes the EC
        for (;;) {
            int dn = g5120_drain(e, out, sizeof(out));
            if (dn <= 0) break;
            tls_accumulate(out, (size_t)dn);
            tls_flush_records();
        }
        fprintf(stderr, "tls: handshake complete (EC and host share the PSK)%s\n",
                ccs_injected ? " [EC CCS synthesised locally]" : "");
    }
    g5120_free(e);
    return rc;
}

// mode_probe_arm is the diagnostic that separates "the arm frame is wrong /
// rejected" from "the EC went silent because 0xd4 without a handshake put it
// into TLS mode". It sends 0x32 and only checks for the ACK; no finger needed.
static CLI_ONLY int mode_probe_arm(int skip_d4) {
    poll_fallback = 1;
    double now = now_s();
    if (!skip_d4) {
        send_cmd(CMD_TLS_UP, (const uint8_t[]){0x00, 0x00}, 2);
        if (wait_ack(CMD_TLS_UP, now + 3.0) <= 0) {
            fprintf(stderr, "probe-arm: no ack for 0xd4\n");
            return 1;
        }
        now = now_s();
    }
    send_arm(CMD_FDT_DOWN, vendor_down_thr, (uint16_t)(now_s() * 1000));
    if (wait_ack(CMD_FDT_DOWN, now + 3.0) <= 0) {
        fprintf(stderr, "probe-arm: no ack for 0x32 (skip_d4=%d)\n", skip_d4);
        return 1;
    }
    if (last_ack_status != 0x01) {
        fprintf(stderr, "probe-arm: 0x32 acked but status 0x%02x (want 0x01, skip_d4=%d)\n",
                last_ack_status, skip_d4);
        return 1;
    }
    fprintf(stderr, "probe-arm: 0x32 acked status 0x01 (skip_d4=%d)\n", skip_d4);
    return 0;
}

static int capture_core(const char *out_path, int touch_seconds, int do_d4) {
    long t_start = now_ms(), t_arm = 0, t_event = 0, t_req = 0;
    poll_fallback = 1;   // command replies may need the poll fallback
    uint8_t msg[256];
    size_t mlen;
    double now;

    if (do_d4) {
        now = now_s();
        send_cmd(CMD_TLS_UP, (const uint8_t[]){0x00, 0x00}, 2);
        if (wait_ack(CMD_TLS_UP, now + 2.0) <= 0) {
            fprintf(stderr, "no ack for 0xd4\n");
            return 1;
        }
        drain_pending(3, 0.15);
        quiet_wait(0.5, 1.5);
    }


    now = now_s();
    uint16_t ts = (uint16_t)(now_s() * 1000);
    send_arm(CMD_FDT_DOWN, vendor_down_thr, ts);
    if (wait_ack(CMD_FDT_DOWN, now + 1.5) <= 0) {
        fprintf(stderr, "no ack for 0x32; sending the arm once more after a quiet wait\n");
        quiet_wait(0.3, 0.8);
        send_arm(CMD_FDT_DOWN, vendor_down_thr, (uint16_t)(now_s() * 1000));
        if (wait_ack(CMD_FDT_DOWN, now_s() + 1.5) > 0) goto arm_done;
        fprintf(stderr, "no ack for 0x32 (second attempt); dumping anything pending in the EC buffer:\n");
        poll_fallback = 1;
        poll_until = now_s() + 3.0;
        double dump_deadline = now_s() + 2.0;
        while (now_s() < dump_deadline) {
            uint8_t dump[65536];
            size_t dn = 0;
            int r = read_pack(dump, sizeof(dump), &dn, now_s() + 0.3);
            if (r <= 0) continue;
            fprintf(stderr, "  pending %zu bytes: ", dn);
            for (size_t i = 0; i < dn && i < 40; i++) fprintf(stderr, "%02x", dump[i]);
            fprintf(stderr, "\n");
        }
        return 1;
    }
arm_done:
    t_arm = now_ms();
    fprintf(stderr, "\n>>> 请把手指轻放在传感器上（最多 %d 秒）<<<\n", touch_seconds);
    double touch_deadline = now_s() + touch_seconds;
    uint8_t best_msg[256];
    size_t best_len = 0;
    int have_event = 0, best_pop = -1;
    double coverage_deadline = 0;
    for (;;) {
        double until = touch_deadline;
        if (coverage_deadline > 0 && coverage_deadline < until) until = coverage_deadline;
        mlen = sizeof(msg);
        int r = read_message(CMD_FDT_DOWN, 10, 20, msg, &mlen, until);
        if (r <= 0) {
            if (have_event) break;                  // accept the best event seen
            if (now_s() >= touch_deadline) {
                fprintf(stderr, "no finger-down event\n");
                return 1;
            }
            if (coverage_deadline > 0) coverage_deadline = 0;
            continue;
        }
        if (msg[0] == 0x02 && msg[1] == 0x00) {
            int pop = 0;
            for (int i = 0; i < 6; i++) if (msg[2] & (1 << i)) pop++;
            if (pop > best_pop) {
                best_pop = pop;
                memcpy(best_msg, msg, mlen);
                best_len = mlen;
                have_event = 1;
            }
            if (pop == 6) break;                    // full coverage
            if (coverage_deadline == 0) {
                fprintf(stderr, "finger event covers %d/6 zones (flags 0x%02x); "
                                "waiting for firmer contact\n", pop, msg[2] & 0x3f);
                coverage_deadline = now_s() + 2.0;
            }
            if (now_s() < coverage_deadline) {
                /* Ask again while the finger is still down: the EC re-reports
                 * the zones, often with better coverage once the finger settles. */
                send_arm(CMD_FDT_DOWN, vendor_down_thr, (uint16_t)(now_s() * 1000));
                wait_ack(CMD_FDT_DOWN, now_s() + 2.0);
                continue;
            }
            break;                                  // accept best coverage
        }
        if (msg[0] == 0x80) {
            // base invalid: the EC reports its current untouched readings and
            // the vendor re-arms with half of them (docs/protocol.md).
            uint8_t thr[6];
            for (int i = 0; i < 6; i++) {
                uint16_t z = (uint16_t)msg[4 + 2 * i] | ((uint16_t)msg[5 + 2 * i] << 8);
                thr[i] = (uint8_t)(z >> 1);
            }
            fprintf(stderr, "base invalid: re-arming with ");
            for (int i = 0; i < 6; i++) fprintf(stderr, "%02x", thr[i]);
            fprintf(stderr, "\n");
            send_arm(CMD_FDT_DOWN, thr, (uint16_t)(now_s() * 1000));
            if (wait_ack(CMD_FDT_DOWN, now_s() + 3.0) <= 0) {
                fprintf(stderr, "no ack for re-arm\n");
                return 1;
            }
            continue;
        }
        vlog("  (unexpected fdt event header %02x %02x; still waiting)\n", msg[0], msg[1]);
    }
    if (!have_event) {
        fprintf(stderr, "no usable finger-down event\n");
        return 1;
    }
    memcpy(msg, best_msg, best_len);
    mlen = best_len;
    t_event = now_ms();
    vlog("finger down: flags=0x%02x  zones=", msg[2]);
    for (int i = 0; i < 6; i++)
        vlog("%u ", (unsigned)((uint16_t)msg[4 + 2 * i] | ((uint16_t)msg[5 + 2 * i] << 8)));
    vlog("\n");

    // The EC keeps replaying its buffer around the finger event, so the get-
    // image command can be swallowed. Drain first, then retry like the arm.
    drain_until_quiet(8, 80);
    now = now_s();
    send_cmd(CMD_GET_IMAGE, (const uint8_t[]){0x01, 0x00}, 2);
    if (wait_ack(CMD_GET_IMAGE, now + 2.0) <= 0) {
        fprintf(stderr, "no ack for 0x20; retrying after a drain\n");
        quiet_wait(0.3, 0.8);
        drain_until_quiet(8, 80);
        send_cmd(CMD_GET_IMAGE, (const uint8_t[]){0x01, 0x00}, 2);
        if (wait_ack(CMD_GET_IMAGE, now_s() + 2.0) <= 0) {
            fprintf(stderr, "no ack for 0x20 (second attempt)\n");
            return 1;
        }
    }

    t_req = now_ms();
    // While waiting for the 0x20 ACK the EC may replay an old frame; it was
    // stashed as "early data". A frame captured before the request cannot be
    // the answer, so drop the stash before collecting the real image.
    if (pending_len > 0) {
        vlog("  (discarding %zu bytes of pre-ACK data before the image)\n", pending_len);
        pending_len = 0;
    }

    // The image record must be read strictly on data-ready pulses: unpaced
    // reads are what corrupted long records before IRQ pacing was found.
    poll_fallback = 0;
    now = now_s();
    uint8_t pack[65536];
    size_t plen = 0;
    int got = 0;
    while (now_s() < now + 12.0) {
        int r = read_pack(pack, sizeof(pack), &plen, now + 12.0);
        if (r <= 0) break;
        if (pack[0] == FLAG_PLAIN_FRAME) {
            got = 1;
            break;
        }
        vlog("  (skip pack flags=0x%02x len=%zu)\n", pack[0], plen);
    }
    if (!got) {
        fprintf(stderr, "no plaintext frame pack\n");
        return 1;
    }
    size_t payload_len = plen - 4;
    vlog("frame pack: %zu bytes, payload %zu\n", plen, payload_len);
    if (payload_len != IMG_WRAPPED_LEN) {
        fprintf(stderr, "unexpected payload length %zu (want %d)\n", payload_len, IMG_WRAPPED_LEN);
        return 1;
    }
    long t_frame = now_ms();
    g_last_frame_ms = t_frame;
    fprintf(stderr, "timing: arm=%ldms event=%ldms req=%ldms frame=%ldms "
                    "(touch->frame %ldms, request->frame %ldms)\n",
            t_arm - t_start, t_event - t_start, t_req - t_start, t_frame - t_start,
            t_frame - t_event, t_frame - t_req);
    uint8_t pix[IMG_SAMPLES];
    decode12(pack + 4 + IMG_HEADER_LEN, pix);
    {
        const char *dumpdir = getenv("GXFP5120_DUMP_DIR");
        if (dumpdir && *dumpdir) {
            static int dump_seq;
            char path[512];
            snprintf(path, sizeof(path), "%s/cap%03d.pgm", dumpdir, ++dump_seq);
            if (write_pgm(path, pix) == 0) fprintf(stderr, "dump: wrote %s\n", path);
        }
    }
    if (out_pix_ptr) {
        memcpy(out_pix_ptr, pix, IMG_SAMPLES);
    } else if (out_path) {
        if (write_pgm(out_path, pix) < 0) return 1;
        fprintf(stderr, "wrote %dx%d PGM to %s\n", IMG_W, IMG_H, out_path);
    }

    poll_fallback = 1;
    // 0x34: arm finger-up from the down event's readings (vendor formula)
    uint8_t up_thr[6];
    for (int i = 0; i < 6; i++) {
        uint16_t z = (uint16_t)msg[4 + 2 * i] | ((uint16_t)msg[5 + 2 * i] << 8);
        uint16_t t = (uint16_t)((z >> 1) + 27);
        up_thr[i] = t > 255 ? 255 : (uint8_t)t;
        if ((msg[2] & (1 << i)) == 0) up_thr[i] = 0x19;
    }
    now = now_s();
    send_arm(CMD_FDT_UP, up_thr, 0);
    wait_ack(CMD_FDT_UP, now + 3.0);
    return 0;
}

// A bare 0xd4 (or a successful one) leaves the EC believing a TLS session is
// up, which makes the next 0xd0 ignored. On failure, close the stale session
// with a fatal alert and try the handshake once more.
static void send_fatal_alert(void) {
    static const uint8_t alert[7] = {0x15, 0x03, 0x03, 0x00, 0x02, 0x02, 0x28};
    send_pack(FLAG_TLS, alert, sizeof(alert));
    usleep(300000);
}

static int do_handshake(const char *psk_path) {
    if (do_handshake_once(psk_path) == 0) { session_warm_set (1); return 0; }
    if (lib_cancelled) return 1;
    fprintf(stderr, "tls: retrying the handshake after a TLS fatal alert\n");
    send_fatal_alert();
    int rc = do_handshake_once(psk_path);
    if (rc == 0) session_warm_set (1);
    return rc;
}

// mode_recover clears a wedged session the way the reference driver's
// mount_cold does: D5 session-cleanup first, then (cheaply) a TLS fatal alert,
// then report the MCU state. No config or firmware is touched.
static CLI_ONLY int mode_recover(void) {
    poll_fallback = 1;
    fprintf(stderr, "recover: sending D5 session-cleanup\n");
    send_cmd(0xd5, (const uint8_t[]){0x00, 0x00}, 2);
    drain_pending(12, 0.2);
    fprintf(stderr, "recover: sending TLS fatal alert\n");
    send_fatal_alert();
    drain_pending(6, 0.2);

    uint8_t msg[256];
    size_t mlen;
    double now = now_s();
    send_cmd(CMD_FW_VERSION, (const uint8_t[]){0x00, 0x00}, 2);
    if (wait_ack(CMD_FW_VERSION, now + 2.0) > 0) {
        now = now_s();
        mlen = sizeof(msg);
        if (read_message(CMD_FW_VERSION, 5, 64, msg, &mlen, now + 2.0) > 0) {
            fprintf(stderr, "recover: a8 ok (%zu bytes)\n", mlen);
        } else {
            fprintf(stderr, "recover: no a8 version data\n");
        }
    } else {
        fprintf(stderr, "recover: no a8 ack\n");
        return 1;
    }
    if (request_state(msg, &mlen, 3.0) > 0) {
        fprintf(stderr, "recover: state ");
        for (size_t i = 0; i < mlen; i++) fprintf(stderr, "%02x", msg[i]);
        fprintf(stderr, "\n");
        return 0;
    }
    fprintf(stderr, "recover: still no 0xae reply\n");
    return 1;
}

static CLI_ONLY int mode_capture(const char *out_path, int touch_seconds, const char *psk_path,
                        int handshake_only) {
    if (psk_path) {
        if (do_handshake(psk_path) != 0) return 1;
        if (handshake_only) return 0;
    } else if (handshake_only) {
        fprintf(stderr, "--handshake-only needs --psk\n");
        return 2;
    }
    return capture_core(out_path, touch_seconds, 1);
}

// ---------------------------------------------------------------- selftest

static int hexcmp(const char *what, const uint8_t *got, size_t n, const char *want_hex) {
    uint8_t want[128];
    size_t wn = 0;
    for (size_t i = 0; want_hex[i] && want_hex[i + 1] && wn < sizeof(want); i += 2) {
        unsigned v;
        if (sscanf(want_hex + i, "%2x", &v) != 1) break;
        want[wn++] = (uint8_t)v;
    }
    if (n != wn || memcmp(got, want, n) != 0) {
        fprintf(stderr, "SELFTEST FAIL %s: got ", what);
        for (size_t i = 0; i < n; i++) fprintf(stderr, "%02x", got[i]);
        fprintf(stderr, ", want %s\n", want_hex);
        return -1;
    }
    printf("selftest ok: %s\n", what);
    return 0;
}

static int mode_selftest(void) {
    int fails = 0;
    uint8_t msg[64], pack[80];

    size_t mlen = encode_message(msg, CMD_FW_VERSION, (const uint8_t[]){0x00, 0x00}, 2);
    fails += hexcmp("message a8", msg, mlen, "a803000000ff") < 0;
    size_t plen = encode_pack(pack, FLAG_MSG, msg, mlen);
    fails += hexcmp("pack a8", pack, plen, "a00600a6a803000000ff") < 0;

    mlen = encode_message(msg, CMD_MCU_STATE, (const uint8_t[]){0x55, 0xa2, 0x52, 0x00, 0x00}, 5);
    fails += hexcmp("message ae", msg, mlen, "ae060055a2520000ad") < 0;
    plen = encode_pack(pack, FLAG_MSG, msg, mlen);
    fails += hexcmp("pack ae", pack, plen, "a00900a9ae060055a2520000ad") < 0;

    mlen = encode_message(msg, CMD_GET_IMAGE, (const uint8_t[]){0x01, 0x00}, 2);
    fails += hexcmp("message 20", msg, mlen, "200300010086") < 0;

    mlen = encode_message(msg, CMD_TLS_UP, (const uint8_t[]){0x00, 0x00}, 2);
    fails += hexcmp("message d4", msg, mlen, "d403000000d3") < 0;

    // 0x32 arm, vendor thresholds, timestamp 0xe775 (captured 2026-11-28)
    {
        uint8_t payload[16];
        payload[0] = 0x0c;
        payload[1] = 0x01;
        for (int i = 0; i < 6; i++) {
            payload[2 + 2 * i] = 0x80;
            payload[3 + 2 * i] = vendor_down_thr[i];
        }
        payload[14] = 0x75;
        payload[15] = 0xe7;
        mlen = encode_message(msg, CMD_FDT_DOWN, payload, 16);
        fails += hexcmp("message 32", msg, mlen, "3211000c0180b880c580ab80b980aa80b975e7ba") < 0;
    }
    // 0x34 arm, thresholds from a captured up arm (7e 90 7a 8b 71 89)
    {
        const uint8_t thr[6] = {0x7e, 0x90, 0x7a, 0x8b, 0x71, 0x89};
        uint8_t payload[14];
        payload[0] = 0x0e;
        payload[1] = 0x01;
        for (int i = 0; i < 6; i++) {
            payload[2 + 2 * i] = 0x80;
            payload[3 + 2 * i] = thr[i];
        }
        mlen = encode_message(msg, CMD_FDT_UP, payload, 14);
        fails += hexcmp("message 34", msg, mlen, "340f000e01807e8090807a808b807180894b") < 0;
    }

    // stream assembler: windows overlapping by 4 bytes
    stream_reset();
    uint8_t w1[WINDOW], w2[WINDOW];
    for (int i = 0; i < WINDOW; i++) w1[i] = (uint8_t)i;
    for (int i = 0; i < WINDOW; i++) w2[i] = (uint8_t)(i + WINDOW - 4);
    stream_feed(w1, WINDOW);
    stream_feed(w2, WINDOW);
    if (stream_len != (size_t)(WINDOW + WINDOW - 4)) {
        fprintf(stderr, "SELFTEST FAIL overlap assembly: %zu\n", stream_len);
        fails++;
    } else {
        printf("selftest ok: overlap assembly\n");
    }

    // pack scanner: build a c0 frame pack and extract it from noise
    stream_reset();
    uint8_t fake[4 + 32];
    fake[0] = 0x11;
    fake[1] = 0x22;
    size_t flen = encode_pack(fake + 6, FLAG_PLAIN_FRAME,
                              (const uint8_t[]){0x20, 0x0a, 0x1e, 0x00}, 4);
    stream_feed((uint8_t[]){0xde, 0xad, 0xbe, 0xef}, 4);
    stream_feed(fake + 6, flen);
    uint8_t got[64];
    size_t gotlen = 0;
    if (stream_take(got, sizeof(got), &gotlen) != 1 || gotlen != flen ||
        memcmp(got, fake + 6, flen) != 0) {
        fprintf(stderr, "SELFTEST FAIL pack scan\n");
        fails++;
    } else {
        printf("selftest ok: pack scan\n");
    }

    // Real wire bytes: ack for a8 is cmd 0xb0 with payload[0]=0xa8, then the
    // version data is cmd 0xa8 with 16 payload bytes.
    {
        const uint8_t ack[] = {0xa0, 0x06, 0x00, 0xa6, 0xb0, 0x03, 0x00, 0xa8, 0x01, 0x4e};
        uint8_t cmd;
        const uint8_t *pl = NULL;
        size_t n = 0;
        if (!parse_message(ack, sizeof(ack), &cmd, &pl, &n) || cmd != 0xb0 || n != 2 ||
            pl[0] != 0xa8 || pl[1] != 0x01) {
            fprintf(stderr, "SELFTEST FAIL ack parse\n");
            fails++;
        } else {
            printf("selftest ok: ack parse (cmd 0xb0, acked 0xa8, status 01)\n");
        }
    }
    {
        const uint8_t data[] = {0xa0, 0x14, 0x00, 0xb4, 0xa8, 0x11, 0x00, 0x47, 0x46, 0x5f,
                                0x49, 0x54, 0x45, 0x5f, 0x45, 0x43, 0x5f, 0x32, 0x30, 0x30,
                                0x36, 0x36, 0x00, 0xdf};
        uint8_t cmd;
        const uint8_t *pl = NULL;
        size_t n = 0;
        if (!parse_message(data, sizeof(data), &cmd, &pl, &n) || cmd != 0xa8 || n != 16) {
            fprintf(stderr, "SELFTEST FAIL version data parse\n");
            fails++;
        } else {
            printf("selftest ok: version data parse (cmd 0xa8, 16 bytes)\n");
        }
    }

    // Real wire bytes: the 0x20 ACK (cmd 0xb0, payload 20 01) and a finger-down
    // event (cmd 0x32, 16-byte payload, header 02 00 <flags> 00).
    {
        const uint8_t ack20[] = {0xa0, 0x06, 0x00, 0xa6, 0xb0, 0x03, 0x00, 0x20, 0x01, 0xd6};
        uint8_t cmd;
        const uint8_t *pl = NULL;
        size_t n = 0;
        if (!parse_message(ack20, sizeof(ack20), &cmd, &pl, &n) || cmd != 0xb0 || n != 2 ||
            pl[0] != 0x20 || pl[1] != 0x01) {
            fprintf(stderr, "SELFTEST FAIL 0x20 ack parse\n");
            fails++;
        } else {
            printf("selftest ok: 0x20 ack parse\n");
        }
    }
    {
        const uint8_t ev[] = {0xa0, 0x14, 0x00, 0xb4, 0x32, 0x11, 0x00, 0x02, 0x00, 0x3f, 0x00,
                              0x67, 0x00, 0x96, 0x00, 0x4d, 0x00, 0x76, 0x00, 0x76, 0x00, 0x8a,
                              0x00, 0x66};
        uint8_t cmd;
        const uint8_t *pl = NULL;
        size_t n = 0;
        if (!parse_message(ev, sizeof(ev), &cmd, &pl, &n) || cmd != 0x32 || n != 16 ||
            pl[0] != 0x02 || pl[1] != 0x00 || pl[2] != 0x3f) {
            fprintf(stderr, "SELFTEST FAIL fdt down parse\n");
            fails++;
        } else {
            printf("selftest ok: fdt down parse (flags 0x3f, 16-byte payload)\n");
        }
    }
    {
        const uint8_t st[] = {0xa0, 0x18, 0x00, 0xb8, 0xae, 0x15, 0x00, 0x02, 0x02, 0x31, 0x03,
                              0x00, 0x00, 0x01, 0x00, 0x90, 0x43, 0x00, 0x00, 0x00, 0x00, 0x00,
                              0x00, 0x00, 0x00, 0x02, 0x02, 0xd7};
        uint8_t cmd;
        const uint8_t *pl = NULL;
        size_t n = 0;
        if (!parse_message(st, sizeof(st), &cmd, &pl, &n) || cmd != 0xae || n != 20 ||
            pl[0] != 0x02 || pl[1] != 0x02) {
            fprintf(stderr, "SELFTEST FAIL mcu state parse\n");
            fails++;
        } else {
            printf("selftest ok: mcu state parse (20 bytes)\n");
        }
    }

    if (fails) {
        fprintf(stderr, "%d selftest failure(s)\n", fails);
        return 1;
    }
    printf("all selftests passed\n");
    return 0;
}

// -------------------------------------------------------------------- main

static CLI_ONLY void usage(const char *argv0) {
    fprintf(stderr,
            "usage: %s --selftest\n"
            "       %s --spi /dev/spidevX.Y [--irq-chip /dev/gpiochip0] [--irq-line N] --state\n"
            "       %s --spi /dev/spidevX.Y [--irq-chip /dev/gpiochip0] [--irq-line N] "
            "--capture out.pgm [--touch-seconds N]\n"
            "       %s --spi /dev/spidevX.Y ... --probe-arm [--skip-d4]\n"
            "       %s --spi /dev/spidevX.Y ... --recover\n"
            "       %s --spi /dev/spidevX.Y ... [--psk psk.bin] --handshake-only\n"
            "       %s --spi /dev/spidevX.Y ... [--psk psk.bin] --capture out.pgm [--touch-seconds N]\n",
            argv0, argv0, argv0, argv0, argv0, argv0, argv0);
}

#ifndef G5120_LIB
int main(int argc, char **argv) {
    const char *spi = NULL, *chip = "/dev/gpiochip0", *out = NULL;
    int line = 279, selftest = 0, state = 0, capture = 0, touch_seconds = 120;
    int probe_arm = 0, skip_d4 = 0, handshake_only = 0, recover = 0;
    const char *psk = NULL;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--selftest")) selftest = 1;
        else if (!strcmp(argv[i], "--state")) state = 1;
        else if (!strcmp(argv[i], "--capture") && i + 1 < argc) capture = 1, out = argv[++i];
        else if (!strcmp(argv[i], "--spi") && i + 1 < argc) spi = argv[++i];
        else if (!strcmp(argv[i], "--irq-chip") && i + 1 < argc) chip = argv[++i];
        else if (!strcmp(argv[i], "--irq-line") && i + 1 < argc) line = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--touch-seconds") && i + 1 < argc) touch_seconds = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--probe-arm")) probe_arm = 1;
        else if (!strcmp(argv[i], "--psk") && i + 1 < argc) psk = argv[++i];
        else if (!strcmp(argv[i], "--handshake-only")) handshake_only = 1;
        else if (!strcmp(argv[i], "--recover")) recover = 1;
        else if (!strcmp(argv[i], "--skip-d4")) skip_d4 = 1;
        else if (!strcmp(argv[i], "--quiet")) verbose = 0;
        else { usage(argv[0]); return 2; }
    }

    if (selftest) return mode_selftest();
    if (!spi || (!state && !capture && !probe_arm && !recover)) { usage(argv[0]); return 2; }

    if (spi_open(spi) < 0) return 1;
    if (gpio_open_irq(chip, line) < 0)
        fprintf(stderr, "irq unavailable; reads will be unpaced\n");
    if (recover) return mode_recover();
    if (probe_arm) return mode_probe_arm(skip_d4);
    if (state) return mode_state();
    if (!capture) {
        // --handshake-only without --capture
        return mode_capture(NULL, touch_seconds, psk, 1);
    }
    return mode_capture(out, touch_seconds, psk, handshake_only);
}
#endif

#ifdef G5120_LIB
/* ---- library API for the libfprint driver ---- */
int g5120_lib_open(const char *spidev, const char *gpiochip, int line) {
    lib_cancelled = 0;
    if (spi_open(spidev) < 0) return -1;
    if (gpio_open_irq(gpiochip, line) < 0) return -2;
    return 0;
}
void g5120_lib_close(void) {
    if (irq_fd >= 0) { close(irq_fd); irq_fd = -1; }
    if (spi_fd >= 0) { close(spi_fd); spi_fd = -1; }
}
int g5120_lib_selftest(void) { return mode_selftest(); }
void g5120_lib_cancel(void) { lib_cancelled = 1; }
void g5120_lib_set_keepalive(int ms) { __atomic_store_n (&g_keepalive_ms, ms, __ATOMIC_RELAXED); }
void g5120_lib_set_touch_timeout(int seconds) { __atomic_store_n (&g_touch_timeout_s, seconds, __ATOMIC_RELAXED); }
static int touch_timeout_get(void) { int t = __atomic_load_n (&g_touch_timeout_s, __ATOMIC_RELAXED); return t > 0 ? t : 60; }
/* one press: TLS handshake + d4 + arm + finger event + 0x20 + c0 frame */
/* Health check used by the driver on open: a8/ae state query, falling back to
 * the D5 session-cleanup + TLS alert recovery when the EC is replaying its
 * buffer. Returns 0 when the EC answers. */
int g5120_lib_health(void) {
    uint8_t msg[256];
    size_t n;
    poll_fallback = 1;
    if (request_state(msg, &n, 1.5) > 0) return 0;
    fprintf(stderr, "g5120: state query failed; trying D5 + alert recovery\n");
    session_warm_set (0);
    send_cmd(0xd5, (const uint8_t[]){0x00, 0x00}, 2);
    drain_pending(12, 0.2);
    send_fatal_alert();
    drain_pending(6, 0.2);
    if (request_state(msg, &n, 1.5) > 0) return 0;
    return 1;
}

/* The EC keeps the TLS session across host processes (state 02 02). When it
 * already reports TLS-up the handshake and 0xd4 are unnecessary, which is the
 * difference between a Windows-fast press and a multi-second one. */
static int ec_tls_up(void) {
    uint8_t st[256];
    size_t n = sizeof(st);
    poll_fallback = 1;
    if (request_state(st, &n, 0.6) <= 0) return 0;
    return n >= 2 && ((st[1] & 0x02) || (st[0] == 0x02));
}

/* ===========================================================================
 * 快速路径辅助：解除武装 / 排空（fast-v14）
 * 历史 cprobe --fast 原型曾实测 touch->frame 从 ~3020ms 降到 ~758ms。
 * ========================================================================= */
static void fast_disarm(void);

static void wait_for_finger_lift(void) {
    /* 客户端可能在手指未抬起时立即重试；先证实 EC 不再报告手指事件再武装。
     * 总预算 1.5 秒（客户端约 3-6s 后取消，门控必须显著短于此），
     * 最多 4 轮，每轮 arm + 200ms 观察 + disarm。 */
    double deadline = now_s () + 1.5;
    for (int i = 0; i < 4 && !lib_cancelled && now_s () < deadline; i++) {
        uint8_t msg[256];
        size_t n = sizeof(msg);
        send_arm (CMD_FDT_DOWN, vendor_down_thr, (uint16_t)(now_s() * 1000));
        int r = read_message (CMD_FDT_DOWN, 10, 20, msg, &n, now_s () + 0.2);
        fast_disarm ();
        if (r <= 0) {
            vlog ("lift gate: finger absent, proceed\n");
            return;
        }
        usleep (150000);
    }
    vlog ("lift gate: budget exhausted, proceeding anyway\n");
}

static void maybe_lift_gate(void) {
    if (lib_cancelled) return;
    if (g_last_frame_ms > 0 && now_ms () - g_last_frame_ms < 2000) {
        fprintf (stderr, "fast: recent frame; waiting for finger lift before re-arming\n");
        wait_for_finger_lift ();
        /* 门控的 arm/disarm ACK 会留在 EC 重放缓冲里，先排空再发 d4 */
        drain_until_quiet (24, 200);
    }
}

static void fast_disarm(void) {
    if (lib_cancelled) return;
    poll_fallback = 1;
    send_arm(CMD_FDT_UP, vendor_down_thr, 0);
    for (int i = 0; i < 8; i++) {
        uint8_t p[65536];
        size_t n = 0;
        if (read_pack(p, sizeof(p), &n, now_s() + 0.1) <= 0) break;
    }
}

static int capture_fast_impl(uint8_t *pix_a, uint8_t *pix_b) {
    long t_start = now_ms(), t_arm = 0, t_event = 0, t_req = 0, t_frame = 0;
    uint8_t msg[256];
    size_t mlen;
    double now;

    poll_fallback = 1;
    now = now_s();
    send_cmd(CMD_TLS_UP, (const uint8_t[]){0x00, 0x00}, 2);
    if (wait_ack(CMD_TLS_UP, now + 2.0) <= 0) {
        /* v28: d4 ACK 未到——多半是入口 60ms 探测漏掉的暂停积压（实测重放
         * 可在间歇 >60ms 后继续）。深排后重发一次，避免整个动作被重放流
         * 淹没报废（客户端每次 identify 仅约 3 次机会，丢一次很贵）。 */
        drain_until_quiet(64, 200);
        now = now_s();
        send_cmd(CMD_TLS_UP, (const uint8_t[]){0x00, 0x00}, 2);
        if (wait_ack(CMD_TLS_UP, now + 1.5) <= 0) {
            fprintf(stderr, "fast: no ack for 0xd4\n");
            fast_disarm();
            return 0;
        }
    }

    int accepted = 0;
    send_arm(CMD_FDT_DOWN, vendor_down_thr, (uint16_t)(now_s() * 1000));
    usleep(20000);
    send_arm(CMD_FDT_DOWN, vendor_down_thr, (uint16_t)(now_s() * 1000));
    if (wait_ack(CMD_FDT_DOWN, now_s() + 0.8) > 0) {
        accepted = 1;
    } else {
        if (lib_cancelled) return -3;
        fprintf(stderr, "fast: double arm swallowed; one adaptive retry\n");
        adaptive_drain();
        if (lib_cancelled) return -3;
        send_arm(CMD_FDT_DOWN, vendor_down_thr, (uint16_t)(now_s() * 1000));
        if (wait_ack(CMD_FDT_DOWN, now_s() + 0.8) > 0) accepted = 1;
    }
    if (!accepted) {
        if (lib_cancelled) return -3;
        fprintf(stderr, "fast: no ack for 0x32 after retries\n");
        fast_disarm();
        return 0;
    }
    t_arm = now_ms();
    fprintf(stderr, "\n>>> 请把手指轻放在传感器上（最多 60 秒）<<<\n");

    int ka_ms = __atomic_load_n (&g_keepalive_ms, __ATOMIC_RELAXED);
    double touch_deadline = now_s() + (ka_ms > 0 ? ka_ms / 1000.0 : (double)touch_timeout_get());
    for (;;) {
        mlen = sizeof(msg);
        if (read_message(CMD_FDT_DOWN, 10, 20, msg, &mlen, touch_deadline) <= 0) {
            if (lib_cancelled) { return -3; }
            if (ka_ms > 0) {
                fprintf(stderr, "fast: no touch within %dms; returning retry to keep session fresh\n", ka_ms);
                fast_disarm();
                /* v25: 排空重放积压，让 fprintd 重启后的 d4 立即可达
                 *（实测每轮 disarm 的 ACK 会累积，最终淹没下一次 d4）。 */
                drain_until_quiet(32, 200);
                return -5;
            }
            fprintf(stderr, "fast: no finger-down event\n");
            fast_disarm();
            return -2;
        }
        if (msg[0] == 0x80) {
            uint8_t thr[6];
            for (int i = 0; i < 6; i++) {
                uint16_t z = (uint16_t)msg[4 + 2 * i] | ((uint16_t)msg[5 + 2 * i] << 8);
                thr[i] = (uint8_t)(z >> 1);
            }
            send_arm(CMD_FDT_DOWN, thr, (uint16_t)(now_s() * 1000));
            wait_ack(CMD_FDT_DOWN, now_s() + 1.0);
            continue;
        }
        if (msg[0] == 0x02 && msg[1] == 0x00) break;
    }
    {
        int pop = 0;
        for (int i = 0; i < 6; i++) if (msg[2] & (1 << i)) pop++;
        if (pop < 6) {
            uint8_t best[256], cur[256];
            size_t best_len = mlen, cur_len;
            int best_pop = pop;
            memcpy(best, msg, mlen);
            /* 重新武装一次，EC 才会在手指贴得更全时再报一次事件 */
            send_arm(CMD_FDT_DOWN, vendor_down_thr, (uint16_t)(now_s() * 1000));
            double cov_deadline = now_s() + 0.2;
            while (now_s() < cov_deadline) {
                cur_len = sizeof(cur);
                int r = read_message(CMD_FDT_DOWN, 10, 20, cur, &cur_len, cov_deadline);
                if (r <= 0) break;
                if (cur[0] != 0x02 || cur[1] != 0x00) continue;
                int p2 = 0;
                for (int i = 0; i < 6; i++) if (cur[2] & (1 << i)) p2++;
                if (p2 > best_pop) { best_pop = p2; best_len = cur_len; memcpy(best, cur, cur_len); }
                if (p2 == 6) break;
            }
            memcpy(msg, best, best_len);
            mlen = best_len;
            fprintf(stderr, "fast: coverage %d/6 -> %d/6\n", pop, best_pop);
        }
    }
    t_event = now_ms();

    int ok = 0;
    send_cmd(CMD_GET_IMAGE, (const uint8_t[]){0x01, 0x00}, 2);
    usleep(20000);
    send_cmd(CMD_GET_IMAGE, (const uint8_t[]){0x01, 0x00}, 2);
    if (wait_ack(CMD_GET_IMAGE, now_s() + 0.8) > 0) {
        ok = 1;
    } else {
        if (lib_cancelled) return -3;
        fprintf(stderr, "fast: double 0x20 swallowed; one more adaptive retry\n");
        adaptive_drain();
        if (lib_cancelled) return -3;
        send_cmd(CMD_GET_IMAGE, (const uint8_t[]){0x01, 0x00}, 2);
        if (wait_ack(CMD_GET_IMAGE, now_s() + 0.8) > 0) ok = 1;
    }
    if (!ok) {
        if (lib_cancelled) return -3;
        fprintf(stderr, "fast: no ack for 0x20 after retries\n");
        fast_disarm();
        return -4;
    }
    t_req = now_ms();

    poll_fallback = 0;
    uint8_t pack[65536];
    size_t plen = 0;
    int got = 0;
    now = now_s();
    while (now_s() < now + 8.0) {
        int r = read_pack(pack, sizeof(pack), &plen, now + 8.0);
        if (r <= 0) break;
        if (pack[0] == FLAG_PLAIN_FRAME) { got = 1; break; }
    }
    if (!got) {
        if (lib_cancelled) return -3;
        fprintf(stderr, "fast: no plaintext frame\n");
        fast_disarm();
        return -4;
    }
    t_frame = now_ms();
    g_last_frame_ms = t_frame;
    fprintf(stderr, "fast timing: arm=%ldms event=%ldms req=%ldms frame=%ldms "
                    "(touch->frame %ldms, request->frame %ldms)\n",
            t_arm - t_start, t_event - t_start, t_req - t_start, t_frame - t_start,
            t_frame - t_event, t_frame - t_req);
    if (plen - 4 != IMG_WRAPPED_LEN) {
        fprintf(stderr, "fast: unexpected payload %zu (want %d)\n", plen - 4, IMG_WRAPPED_LEN);
        fast_disarm();
        return -4;
    }

    uint8_t pix[IMG_SAMPLES];
    decode12(pack + 4 + IMG_HEADER_LEN, pix);
    {
        const char *dumpdir = getenv("GXFP5120_DUMP_DIR");
        if (dumpdir && *dumpdir) {
            static int dump_seq;
            char path[512];
            snprintf(path, sizeof(path), "%s/fast%03d.pgm", dumpdir, ++dump_seq);
            if (write_pgm(path, pix) == 0) fprintf(stderr, "dump: wrote %s\n", path);
        }
    }
    if (pix_a) memcpy(pix_a, pix, IMG_SAMPLES);
    if (out_pix_ptr) memcpy(out_pix_ptr, pix, IMG_SAMPLES);

    /* 同一次按压再取一帧（best-of-two 用）：重新双发 0x20 后读第二帧 */
    int got_b = 0;
    if (pix_b) {
        send_cmd(CMD_GET_IMAGE, (const uint8_t[]){0x01, 0x00}, 2);
        usleep(20000);
        send_cmd(CMD_GET_IMAGE, (const uint8_t[]){0x01, 0x00}, 2);
        double b_deadline = now_s() + 0.25;
        uint8_t bpack[65536];
        while (now_s() < b_deadline) {
            size_t bn = 0;
            int br = read_pack(bpack, sizeof(bpack), &bn, b_deadline);
            if (br <= 0) break;
            if (bn > 4 && bpack[0] == FLAG_PLAIN_FRAME && bn - 4 == IMG_WRAPPED_LEN) {
                decode12(bpack + 4 + IMG_HEADER_LEN, pix_b);
                got_b = 1;
                fprintf(stderr, "fast: second frame captured (best-of-two enabled)\n");
                break;
            }
        }
        if (lib_cancelled) return -3;
    }

    poll_fallback = 1;
    uint8_t up_thr[6];
    for (int i = 0; i < 6; i++) {
        uint16_t z = (uint16_t)msg[4 + 2 * i] | ((uint16_t)msg[5 + 2 * i] << 8);
        uint16_t t = (uint16_t)((z >> 1) + 27);
        up_thr[i] = t > 255 ? 255 : (uint8_t)t;
        if ((msg[2] & (1 << i)) == 0) up_thr[i] = 0x19;
    }
    send_arm(CMD_FDT_UP, up_thr, 0);
    wait_ack(CMD_FDT_UP, now_s() + 2.0);
    /* v29: 采集结束后的排空改为"探测优先"——干净时省 ~0.34s 结果延迟；
     * 有积压才深排（v25 的 200ms 安静阈值保留，防止提前退出残留）。 */
    {
        uint8_t probe[65536];
        size_t pn = 0;
        if (read_pack (probe, sizeof (probe), &pn, now_s () + 0.06) > 0)
            drain_until_quiet (32, 200);
    }
    return got_b ? 2 : 1;
}

int g5120_lib_warm_light(void) {
    /* 仅做 state 查询/恢复，不做 TLS 握手；握手在首次采集时按需进行。
     * 目的：缩短 dev_open 耗时，减少第二次 VerifyStart 与客户端就绪检查的竞态。 */
    if (session_warm_get ()) return 0;
    if (g5120_lib_health() != 0) return 1;
    return 0;
}
int g5120_lib_warm(const char *psk_path) {
    if (session_warm_get ()) return 0;            /* 本次进程内已热：跳过查询 */
    if (g5120_lib_health() != 0) return 1;   /* 含 state 查询 + D5/alert 恢复 */
    if (ec_tls_up()) { session_warm_set (1); return 0; }
    return do_handshake(psk_path) == 0 ? 0 : 1;
}

int g5120_lib_capture_dual(const char *psk_path, uint8_t *pix_a, uint8_t *pix_b) {
    lib_cancelled = 0;
    long t0 = now_ms();
    const char *mode = getenv("GXFP5120_FAST");
    int fast = !(mode && mode[0] == '0');

    /* 若刚经历系统睡眠：EC/TLS 会话可能已失效，先重建再采集 */
    if (consume_suspend_gap ()) {
        fprintf (stderr, "g5120: system resume detected; invalidating stale session (handshake on next capture)\n");
        session_warm_set (0);
    }

    /* v27: 正式采集前先探测再深排。干净时仅 ~60ms 开销（提示尽早出现，
     * 客户端每次 identify 预算仅约 3-4s）；探测到积压才深排（安静 200ms，
     * EC 重放间隔约 100ms，更短阈值会在间歇处提前退出）。 */
    {
        uint8_t probe[65536];
        size_t pn = 0;
        if (read_pack (probe, sizeof (probe), &pn, now_s () + 0.06) > 0)
            drain_until_quiet (64, 200);
    }

    if (fast) {
        if (!session_warm_get () && do_handshake(psk_path) != 0) return -1;
        maybe_lift_gate ();
        int rc = capture_fast_impl(pix_a, pix_b);
        if (rc > 0) {
            fprintf(stderr, "capture(fast%s): %ld ms\n", rc > 1 ? ", dual" : "", now_ms() - t0);
            return rc;
        }
        if (rc == -2 || rc == -3) {
            /* 用户未触摸 / 已取消：不回退、不重试（避免二次提示或白等 60 秒） */
            fprintf(stderr, "capture(fast): %s; not retrying\n",
                    rc == -3 ? "cancelled" : "no touch");
            if (rc == -3) {
                /* v27: 取消时排空——被取消的尝试会残留 ~16 包积压，把客户端
                 * 立即重启的下一次验证的提示推迟到其 ~3-4s 预算边缘。
                 * 在此清理，让下一次验证 ~1s 内出提示。 */
                drain_until_quiet (32, 200);
            }
            return -1;
        }
        if (rc == -4) {
            /* 已取到手指事件但后续失败：不重试/不回退，交给上层重新发起 */
            fprintf(stderr, "capture(fast): post-event failure; not retrying\n");
            return -1;
        }
        if (rc == -5) {
            /* keepalive：未触摸超时，交给上层发起 retry（fprintd 重启验证） */
            return -5;
        }
        /* rc == 0：事件之前（d4/arm）失败，重试一次快路径 */
        fprintf(stderr, "capture(fast): pre-event failure; retrying once\n");
        if (!session_warm_get () && do_handshake(psk_path) != 0) return -1;
        rc = capture_fast_impl(pix_a, pix_b);
        if (rc > 0) {
            fprintf(stderr, "capture(fast, retry): %ld ms\n", now_ms() - t0);
            return rc;
        }
        if (rc == -5) return -5;
        if (rc != 0) return -1;   /* -2/-3/-4：不再回退 */
        fprintf(stderr, "capture(fast): retry failed; falling back to stable path\n");
        maybe_lift_gate ();
    } else {
        if (do_handshake(psk_path) != 0) return -1;
        maybe_lift_gate ();
    }

    out_pix_ptr = pix_a;
    int rc = capture_core(NULL, touch_timeout_get(), 1);
    out_pix_ptr = NULL;
    fprintf(stderr, "capture(stable): %ld ms (rc=%d)\n", now_ms() - t0, rc);
    return rc == 0 ? 1 : -1;
}

int g5120_lib_capture(const char *psk_path, uint8_t *pix_out) {
    return g5120_lib_capture_dual(psk_path, pix_out, NULL) > 0 ? 0 : 1;
}
#endif

