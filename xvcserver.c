/*
 * xvcserver.c - Xilinx Virtual Cable 1.0 server for Rockchip RK3588
 *
 * JTAG signals are driven through the Linux GPIO v2 character device.
 * Tested on: Debian 11, kernel 5.10.160-rt, /dev/gpiochip3 (gpio3)
 *
 * Pin mapping (Rockchip gpio3 bank, 32 pins per bank: A0-A7=0..7, B0-B7=8..15):
 *   TCK = GPIO3_B1 = gpio3-9  -> /dev/gpiochip3 line 9
 *   TMS = GPIO3_A7 = gpio3-7  -> line 7
 *   TDI = GPIO3_B0 = gpio3-8  -> line 8
 *   TDO = GPIO3_A3 = gpio3-3  -> line 3
 *
 * XVC 1.0 protocol (TCP port 2542):
 *   "getinfo:"            -> "xvcServer_v1.0:<maxbits>\n"
 *   "settck:" + u32 LE ns -> u32 LE actual ns
 *   "shift:" + u32 LE nbits + TMS[nbytes] + TDI[nbytes]
 *                         -> TDO[nbytes]
 *   Vectors are LSB-first (bit 0 of byte 0 shifted first).
 *
 * Build: gcc -O2 -Wall -o xvcserver xvcserver.c
 * Author: 王涛 / WorkBuddy
 */

#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/gpio.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define GPIO_CHIP_PATH "/dev/gpiochip3"
#define GPIO3_BASE 0xFEC40000u
#define GPIO_DR_L 0x00u
#define GPIO_EXT_PORT_V2 0x70u
#define GPIO_VERSION_ID 0x78u

#define LINE_TCK 9
#define LINE_TMS 7
#define LINE_TDI 8
#define LINE_TDO 3

#define BIT_LINE_TCK (1u << LINE_TCK)
#define BIT_LINE_TMS (1u << LINE_TMS)
#define BIT_LINE_TDI (1u << LINE_TDI)
#define DRIVE_MASK (BIT_LINE_TCK | BIT_LINE_TMS | BIT_LINE_TDI)

#define BIT_TCK 0
#define BIT_TMS 1
#define BIT_TDI 2
#define BIT_TDO 3

#define XVC_PORT 2542
/* Accept generously sized vectors: Vivado occasionally sends a few bits
 * beyond the advertised maximum (e.g. 65741 when we advertised 65536). */
#define ADVERTISE_MAX_BITS (1u << 20)  /* 1 Mbit advertised to the client */
#define MAX_BITS (1u << 22)            /* 4 Mbit accepted, 4x headroom */

static volatile sig_atomic_t g_running = 1;
static int g_line_fd = -1;
static volatile uint32_t *g_gpio_mmio; /* NULL when the fast path is unavailable */
static uint32_t g_min_period_ns = 1000;
static uint32_t g_period_ns = 1000;
static uint64_t g_extra_half_ns = 0; /* additional half-period requested by settck */

static void on_signal(int sig)
{
    (void)sig;
    g_running = 0;
}

static void die(const char *msg)
{
    fprintf(stderr, "xvcserver: %s: %s\n", msg, strerror(errno));
    exit(EXIT_FAILURE);
}

static void gpio_init(void)
{
    int chip_fd = open(GPIO_CHIP_PATH, O_RDWR | O_CLOEXEC);
    if (chip_fd < 0)
        die("open " GPIO_CHIP_PATH);

    struct gpiochip_info ci;
    memset(&ci, 0, sizeof(ci));
    if (ioctl(chip_fd, GPIO_GET_CHIPINFO_IOCTL, &ci) < 0)
        die("GPIO_GET_CHIPINFO_IOCTL");
    printf("xvcserver: GPIO chip '%s' (%s), %u lines\n", ci.name, ci.label, ci.lines);

    struct gpio_v2_line_request req;
    memset(&req, 0, sizeof(req));
    req.offsets[0] = LINE_TCK;
    req.offsets[1] = LINE_TMS;
    req.offsets[2] = LINE_TDI;
    req.offsets[3] = LINE_TDO;
    req.num_lines = 4;
    strncpy(req.consumer, "xvcserver", sizeof(req.consumer) - 1);

    /* Default: input. Outputs are overridden by per-line attribute masks. */
    req.config.flags = GPIO_V2_LINE_FLAG_INPUT;

    /* TCK, TMS, TDI -> output */
    const unsigned int out_lines[3] = { BIT_TCK, BIT_TMS, BIT_TDI };
    for (unsigned int i = 0; i < 3; i++) {
        struct gpio_v2_line_config_attribute *a =
            &req.config.attrs[req.config.num_attrs++];
        a->attr.id = GPIO_V2_LINE_ATTR_ID_FLAGS;
        a->attr.flags = GPIO_V2_LINE_FLAG_OUTPUT;
        a->mask = 1ULL << out_lines[i];
    }

    /* Initial levels: TCK=0, TMS=1 (idle), TDI=0 */
    {
        struct gpio_v2_line_config_attribute *a =
            &req.config.attrs[req.config.num_attrs++];
        a->attr.id = GPIO_V2_LINE_ATTR_ID_OUTPUT_VALUES;
        a->attr.values = 1ULL << BIT_TMS;
        a->mask = (1ULL << BIT_TCK) | (1ULL << BIT_TMS) | (1ULL << BIT_TDI);
    }

    /* TDO -> input with pull-down so a floating chain reads as 0 */
    {
        struct gpio_v2_line_config_attribute *a =
            &req.config.attrs[req.config.num_attrs++];
        a->attr.id = GPIO_V2_LINE_ATTR_ID_FLAGS;
        a->attr.flags = GPIO_V2_LINE_FLAG_INPUT | GPIO_V2_LINE_FLAG_BIAS_PULL_DOWN;
        a->mask = 1ULL << BIT_TDO;
    }

    if (ioctl(chip_fd, GPIO_V2_GET_LINE_IOCTL, &req) < 0)
        die("GPIO_V2_GET_LINE_IOCTL");
    close(chip_fd);
    g_line_fd = req.fd;
    printf("xvcserver: claimed TCK=%u TMS=%u TDI=%u TDO=%u on %s\n",
           LINE_TCK, LINE_TMS, LINE_TDI, LINE_TDO, GPIO_CHIP_PATH);
}

/* Map the GPIO3 register block and use the Rockchip v2 write-mask scheme:
 * DR_L[31:16] selects which output bits to update, DR_L[15:0] carries levels.
 * This turns one JTAG clock edge into a single memory write instead of ioctl.
 */
static void mmio_init(void)
{
    g_gpio_mmio = NULL;
    int fd = open("/dev/mem", O_RDWR | O_SYNC | O_CLOEXEC);
    if (fd < 0) {
        fprintf(stderr, "xvcserver: /dev/mem unavailable, using ioctl path: %s\n",
                strerror(errno));
        return;
    }
    void *p = mmap(NULL, 0x100, PROT_READ | PROT_WRITE,
                   MAP_SHARED, fd, (off_t)GPIO3_BASE);
    close(fd);
    if (p == MAP_FAILED) {
        fprintf(stderr, "xvcserver: mmap GPIO failed, using ioctl path: %s\n",
                strerror(errno));
        return;
    }

    volatile uint32_t *regs = (volatile uint32_t *)p;
    uint32_t ver = regs[GPIO_VERSION_ID / 4];
    if (ver != 0x01000C2Bu && ver != 0x0101157Cu && ver != 0x010219C8u) {
        fprintf(stderr,
                "xvcserver: unknown GPIO version 0x%08x, using ioctl path\n", ver);
        munmap(p, 0x100);
        return;
    }

    g_gpio_mmio = regs;
    printf("xvcserver: MMIO fast path enabled (GPIO v2, version 0x%08x)\n", ver);
}

static inline void set_lines(uint64_t bits, uint64_t mask);
static inline uint64_t get_tdo(void);

static inline void drive_outputs(int tck, int tms, int tdi)
{
    if (g_gpio_mmio) {
        uint32_t bits = (tck ? BIT_LINE_TCK : 0u) |
                        (tms ? BIT_LINE_TMS : 0u) |
                        (tdi ? BIT_LINE_TDI : 0u);
        g_gpio_mmio[GPIO_DR_L / 4] = (DRIVE_MASK << 16) | bits;
    } else {
        uint64_t bits = (tck ? (1ULL << BIT_TCK) : 0ULL) |
                        (tms ? (1ULL << BIT_TMS) : 0ULL) |
                        (tdi ? (1ULL << BIT_TDI) : 0ULL);
        set_lines(bits, (1ULL << BIT_TCK) | (1ULL << BIT_TMS) | (1ULL << BIT_TDI));
    }
}

static inline int read_tdo_fast(void)
{
    if (g_gpio_mmio)
        return (int)((g_gpio_mmio[GPIO_EXT_PORT_V2 / 4] >> LINE_TDO) & 1u);
    return (int)get_tdo();
}

static inline void set_lines(uint64_t bits, uint64_t mask)
{
    struct gpio_v2_line_values v;
    v.bits = bits;
    v.mask = mask;
    if (ioctl(g_line_fd, GPIO_V2_LINE_SET_VALUES_IOCTL, &v) < 0)
        die("GPIO_V2_LINE_SET_VALUES_IOCTL");
}

static inline uint64_t get_tdo(void)
{
    struct gpio_v2_line_values v;
    memset(&v, 0, sizeof(v));
    v.mask = 1ULL << BIT_TDO;
    if (ioctl(g_line_fd, GPIO_V2_LINE_GET_VALUES_IOCTL, &v) < 0)
        die("GPIO_V2_LINE_GET_VALUES_IOCTL");
    return (v.bits >> BIT_TDO) & 1ULL;
}

static void delay_half_period(void)
{
    uint64_t half = g_extra_half_ns;
    if (half == 0)
        return;
    if (half >= 1000) {
        struct timespec ts = { .tv_sec = 0, .tv_nsec = (long)half };
        nanosleep(&ts, NULL);
    } else {
        struct timespec a, b;
        clock_gettime(CLOCK_MONOTONIC_RAW, &a);
        do {
            clock_gettime(CLOCK_MONOTONIC_RAW, &b);
        } while (((uint64_t)(b.tv_sec - a.tv_sec) * 1000000000ULL +
                  (uint64_t)b.tv_nsec - (uint64_t)a.tv_nsec) < half);
    }
}

/* Measure the fastest achievable TCK period with this GPIO setup. */
static void calibrate_tck(void)
{
    const int n = 2000;
    struct timespec t0, t1;

    /* Same operations as the real bit-banging loop. */
    clock_gettime(CLOCK_MONOTONIC_RAW, &t0);
    for (int i = 0; i < n; i++) {
        drive_outputs(0, 0, 0);
        (void)read_tdo_fast();
        drive_outputs(1, 0, 0);
    }
    clock_gettime(CLOCK_MONOTONIC_RAW, &t1);

    uint64_t ns = (uint64_t)(t1.tv_sec - t0.tv_sec) * 1000000000ULL +
                  (uint64_t)t1.tv_nsec - (uint64_t)t0.tv_nsec;
    uint32_t per = (uint32_t)((ns + n / 2) / (uint64_t)n);
    per = ((per + 49) / 50) * 50; /* round up to 50 ns */
    g_min_period_ns = per < 100 ? 100 : per;
    g_period_ns = g_min_period_ns;

    /* Leave TAP in Test-Logic-Reset-ish idle: TCK=0, TMS=1, TDI=0 */
    drive_outputs(0, 1, 0);
    printf("xvcserver: calibrated minimum TCK period = %u ns (~%.2f MHz)\n",
           g_min_period_ns, 1000.0 / (double)g_min_period_ns);
}

/* TDO output buffer/cursor used by the tight bit loop. */
static uint8_t *g_tdo;
static uint32_t g_tdo_index;

static inline void jtag_bit(unsigned int tms, unsigned int tdi)
{
    /* Falling edge: present TMS/TDI while TCK goes low (one write on MMIO). */
    drive_outputs(0, tms, tdi);
    delay_half_period();
    /* TDO is valid while TCK is low (device launches on falling edge). */
    if (read_tdo_fast())
        g_tdo[g_tdo_index >> 3] |= 1u << (g_tdo_index & 7);
    g_tdo_index++;
    /* Rising edge: device samples TMS/TDI. */
    drive_outputs(1, tms, tdi);
    delay_half_period();
}

static void jtag_shift(uint32_t nbits, const uint8_t *tms,
                       const uint8_t *tdi, uint8_t *tdo)
{
    uint32_t nbytes = (nbits + 7) / 8;
    memset(tdo, 0, nbytes);
    g_tdo = tdo;
    g_tdo_index = 0;

    for (uint32_t i = 0; i < nbits; i++) {
        unsigned int t = (tms[i >> 3] >> (i & 7)) & 1u;
        unsigned int d = (tdi[i >> 3] >> (i & 7)) & 1u;
        jtag_bit(t, d);
    }

    /* Leave TCK low, TMS high, TDI low. */
    drive_outputs(0, 1, 0);
}

static int recv_exact(int fd, void *buf, size_t len)
{
    size_t done = 0;
    while (done < len) {
        ssize_t r = recv(fd, (char *)buf + done, len - done, 0);
        if (r == 0)
            return 0;
        if (r < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        done += (size_t)r;
    }
    return 1;
}

static int send_all(int fd, const void *buf, size_t len)
{
    size_t done = 0;
    while (done < len) {
        ssize_t r = send(fd, (const char *)buf + done, len - done, MSG_NOSIGNAL);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        done += (size_t)r;
    }
    return 0;
}

static void handle_client(int cfd)
{
    char info[64];
    snprintf(info, sizeof(info), "xvcServer_v1.0:%u\n", ADVERTISE_MAX_BITS);

    while (g_running) {
        uint8_t head[2];
        int rc = recv_exact(cfd, head, sizeof(head));
        if (rc <= 0)
            return;

        if (head[0] == 'g' && head[1] == 'e') { /* getinfo: */
            uint8_t rest[6];
            if (recv_exact(cfd, rest, sizeof(rest)) != 1)
                return;
            if (send_all(cfd, info, strlen(info)) < 0)
                return;
        } else if (head[0] == 's' && head[1] == 'e') { /* settck: */
            uint8_t rest[9];
            if (recv_exact(cfd, rest, sizeof(rest)) != 1)
                return;
            uint32_t requested;
            memcpy(&requested, rest + 5, 4); /* little-endian on x86/ARM */
            g_period_ns = requested < g_min_period_ns ? g_min_period_ns : requested;
            g_extra_half_ns = (uint64_t)(g_period_ns - g_min_period_ns) / 2;
            uint32_t actual = g_period_ns;
            if (send_all(cfd, &actual, sizeof(actual)) < 0)
                return;
        } else if (head[0] == 's' && head[1] == 'h') { /* shift: */
            uint8_t rest[4];
            if (recv_exact(cfd, rest, sizeof(rest)) != 1)
                return;
            uint32_t nbits;
            if (recv_exact(cfd, &nbits, sizeof(nbits)) != 1)
                return;
            if (nbits > MAX_BITS) {
                fprintf(stderr, "xvcserver: shift length %u exceeds %u\n",
                        nbits, MAX_BITS);
                return;
            }
            if (nbits == 0)
                continue; /* nothing to shift, no reply payload */
            uint32_t nbytes = (nbits + 7) / 8;
            uint8_t *tms = malloc((size_t)nbytes * 2);
            uint8_t *tdo = malloc(nbytes);
            if (!tms || !tdo) {
                free(tms);
                free(tdo);
                return;
            }
            uint8_t *tdi = tms + nbytes;
            if (recv_exact(cfd, tms, (size_t)nbytes * 2) != 1) {
                free(tms);
                free(tdo);
                return;
            }
            jtag_shift(nbits, tms, tdi, tdo);
            if (send_all(cfd, tdo, nbytes) < 0) {
                free(tms);
                free(tdo);
                return;
            }
            free(tms);
            free(tdo);
        } else {
            fprintf(stderr, "xvcserver: unknown command '%c%c'\n", head[0], head[1]);
            return;
        }
    }
}

int main(void)
{
    /* Keep the server text/data/stack in RAM; never swap it out. */
    if (mlockall(MCL_CURRENT | MCL_FUTURE) < 0)
        fprintf(stderr, "xvcserver: mlockall failed (non-fatal): %s\n",
                strerror(errno));

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);

    gpio_init();
    mmio_init();
    calibrate_tck();

    int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0)
        die("socket");
    int one = 1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(XVC_PORT);
    if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0)
        die("bind");
    if (listen(listen_fd, 4) < 0)
        die("listen");

    printf("xvcserver: listening on 0.0.0.0:%d (max vector %u bits)\n",
           XVC_PORT, ADVERTISE_MAX_BITS);
    fflush(stdout);

    while (g_running) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(listen_fd, &rfds);
        struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
        int rc = select(listen_fd + 1, &rfds, NULL, NULL, &tv);
        if (rc < 0) {
            if (errno == EINTR)
                continue;
            die("select");
        }
        if (rc == 0)
            continue;

        int cfd = accept(listen_fd, NULL, NULL);
        if (cfd < 0) {
            if (errno == EINTR)
                continue;
            perror("xvcserver: accept");
            continue;
        }
        printf("xvcserver: client connected\n");
        fflush(stdout);
        handle_client(cfd);
        close(cfd);
        printf("xvcserver: client disconnected\n");
        fflush(stdout);
    }

    close(listen_fd);
    close(g_line_fd); /* releases the GPIO lines */
    printf("xvcserver: stopped\n");
    return 0;
}
