/* ftdi-bridge: native macOS end of the PCLink ftd2xx.dll bridge.
 * Serves FT_* requests from the Wine-side ftd2xx.dll on 127.0.0.1 and
 * performs them on the real device with libftdi/libusb.
 *
 *   FTDI_BRIDGE_PORT  TCP port (default 7069)
 *   FTDI_BRIDGE_PIDS  comma-separated USB PIDs to expose (hex, VID 0403);
 *                     default: every FTDI device
 *   FTDI_BRIDGE_LOG   set to log every request to stderr (timestamped, ms);
 *                     2 also dumps the first bytes of each read/write
 *   FTDI_BRIDGE_LATENCY  latency timer in ms set at open (default 2, as
 *                     Link's Windows driver INF sets; 0 leaves the chip's)
 */
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <libusb.h>
#include <ftdi.h>
#include "protocol.h"

#define FTDI_VID     0x0403
#define MAX_DEVS     16
#define HANDLE_BASE  0x100
#define RING_SIZE    (4 << 20)
#define NUM_XFERS    8
#define XFER_SIZE    4096

struct dev_entry {
    uint8_t bus, addr;
    uint16_t pid, bcd;
    struct bridge_info info;
};

struct open_dev {
    int in_use;
    int busy;   /* reads/writes in flight; teardown waits for them */
    uint8_t bus, addr;
    struct ftdi_context *ftdi;
    uint32_t read_ms, write_ms;
    pthread_mutex_t read_lock, write_lock;
    struct bridge_info info;
    /* The chip is polled continuously into this ring by NUM_XFERS bulk-IN
     * transfers that stay queued in the kernel. The FT-X receive buffer is
     * 512 bytes (about 4 ms at the ECU's 1.17 Mbaud): polling only while
     * PCLink sits in FT_Read lost bytes between calls, and even a dedicated
     * thread doing one synchronous read after another dropped part of about
     * one frame in 5000 when it was descheduled between reads. */
    pthread_t reader;
    int reader_run, reader_err;
    struct libusb_transfer *xfer[NUM_XFERS];
    int xfers_active;
    pthread_mutex_t ring_lock;
    pthread_cond_t ring_cond;
    unsigned char *ring;
    size_t ring_head, ring_count;
    uint64_t rx_total, rx_dropped;
};

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static libusb_context *usb;
static struct dev_entry devs[MAX_DEVS];
static int ndevs;
static struct open_dev opens[MAX_DEVS];
static int verbose;
static int latency_ms = 2;
static uint64_t now_ms(void);
static uint16_t pid_filter[MAX_DEVS];
static int npid_filter;

static void dbg(const char *fmt, ...)
{
    va_list ap;
    if (!verbose) return;
    fprintf(stderr, "%8llu ", (unsigned long long)now_ms());
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
}

static uint32_t chip_type(uint16_t bcd)
{
    switch (bcd)
    {
    case 0x400: return 0;  /* BM */
    case 0x200: return 1;  /* AM */
    case 0x500: return 4;  /* 2232C */
    case 0x600: return 5;  /* 232R */
    case 0x700: return 6;  /* 2232H */
    case 0x800: return 7;  /* 4232H */
    case 0x900: return 8;  /* 232H */
    case 0x1000: return 9; /* X series */
    default: return 3;     /* unknown */
    }
}

static int pid_wanted(uint16_t pid)
{
    if (!npid_filter) return 1;
    for (int i = 0; i < npid_filter; i++) if (pid_filter[i] == pid) return 1;
    return 0;
}

static struct open_dev *find_open(uint8_t bus, uint8_t addr)
{
    for (int i = 0; i < MAX_DEVS; i++)
        if (opens[i].in_use && opens[i].bus == bus && opens[i].addr == addr) return &opens[i];
    return NULL;
}

/* Rebuild the device table. Caller holds lock. */
static void enumerate(void)
{
    libusb_device **list;
    ssize_t n = libusb_get_device_list(usb, &list);

    ndevs = 0;
    for (ssize_t i = 0; i < n && ndevs < MAX_DEVS; i++)
    {
        struct libusb_device_descriptor desc;
        struct dev_entry *e = &devs[ndevs];
        struct open_dev *o;
        libusb_device_handle *h;

        if (libusb_get_device_descriptor(list[i], &desc) || desc.idVendor != FTDI_VID ||
            !pid_wanted(desc.idProduct))
            continue;
        memset(e, 0, sizeof(*e));
        e->bus = libusb_get_bus_number(list[i]);
        e->addr = libusb_get_device_address(list[i]);
        e->pid = desc.idProduct;
        e->bcd = desc.bcdDevice;
        e->info.loc_id = (e->bus << 4) | libusb_get_port_number(list[i]);
        if ((o = find_open(e->bus, e->addr)))
            e->info = o->info;
        else if (!libusb_open(list[i], &h))
        {
            if (desc.iSerialNumber)
                libusb_get_string_descriptor_ascii(h, desc.iSerialNumber, (unsigned char *)e->info.serial,
                                                   sizeof(e->info.serial) - 1);
            if (desc.iProduct)
                libusb_get_string_descriptor_ascii(h, desc.iProduct, (unsigned char *)e->info.description,
                                                   sizeof(e->info.description) - 1);
            libusb_close(h);
        }
        dbg("  dev %d: %03u/%03u 0403:%04x bcd %04x serial '%s' desc '%s'\n", ndevs, e->bus, e->addr,
             e->pid, e->bcd, e->info.serial, e->info.description);
        ndevs++;
    }
    libusb_free_device_list(list, 1);
}

/* Bulk-IN completion: strip the two modem-status bytes that lead every
 * USB packet, append the payload to the ring, and queue the transfer again. */
static void LIBUSB_CALL xfer_done(struct libusb_transfer *t)
{
    struct open_dev *o = t->user_data;
    int packet = o->ftdi->max_packet_size ? (int)o->ftdi->max_packet_size : 64;

    if (t->actual_length > 2 &&
        (t->status == LIBUSB_TRANSFER_COMPLETED || t->status == LIBUSB_TRANSFER_TIMED_OUT))
    {
        pthread_mutex_lock(&o->ring_lock);
        for (int off = 0; off < t->actual_length; off += packet)
        {
            int len = t->actual_length - off < packet ? t->actual_length - off : packet;
            for (int i = 2; i < len; i++)
            {
                if (o->ring_count == RING_SIZE) { o->rx_dropped++; continue; }
                o->ring[(o->ring_head + o->ring_count++) % RING_SIZE] = t->buffer[off + i];
                o->rx_total++;
            }
        }
        pthread_cond_broadcast(&o->ring_cond);
        pthread_mutex_unlock(&o->ring_lock);
    }
    if (o->reader_run &&
        (t->status == LIBUSB_TRANSFER_COMPLETED || t->status == LIBUSB_TRANSFER_TIMED_OUT) &&
        !libusb_submit_transfer(t))
        return;
    if (o->reader_run)
    {
        dbg("  reader: transfer ended, status %d\n", (int)t->status);
        pthread_mutex_lock(&o->ring_lock);
        o->reader_err = 1;
        pthread_cond_broadcast(&o->ring_cond);
        pthread_mutex_unlock(&o->ring_lock);
    }
    o->xfers_active--;
}

static void *reader_main(void *arg)
{
    struct open_dev *o = arg;
    struct timeval tv = { 0, 100000 };

    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    for (int i = 0; i < NUM_XFERS; i++)
    {
        libusb_fill_bulk_transfer(o->xfer[i], o->ftdi->usb_dev, (unsigned char)o->ftdi->out_ep,
                                  malloc(XFER_SIZE), XFER_SIZE, xfer_done, o, 0);
        o->xfer[i]->flags = LIBUSB_TRANSFER_FREE_BUFFER;
        if (!libusb_submit_transfer(o->xfer[i])) o->xfers_active++;
    }
    if (!o->xfers_active)
    {
        pthread_mutex_lock(&o->ring_lock);
        o->reader_err = 1;
        pthread_cond_broadcast(&o->ring_cond);
        pthread_mutex_unlock(&o->ring_lock);
    }
    while (o->reader_run && o->xfers_active) libusb_handle_events_timeout(o->ftdi->usb_ctx, &tv);
    for (int i = 0; i < NUM_XFERS; i++) libusb_cancel_transfer(o->xfer[i]);
    for (int tries = 0; o->xfers_active && tries < 20; tries++)
        libusb_handle_events_timeout(o->ftdi->usb_ctx, &tv);
    return NULL;
}

/* Caller holds lock. */
static void free_dev(struct open_dev *o)
{
    o->reader_run = 0;
    pthread_join(o->reader, NULL);
    dbg("  closed: %llu bytes received, %llu dropped (ring full)\n",
        (unsigned long long)o->rx_total, (unsigned long long)o->rx_dropped);
    free(o->ring);
    for (int i = 0; i < NUM_XFERS; i++) libusb_free_transfer(o->xfer[i]);
    pthread_mutex_destroy(&o->ring_lock);
    pthread_cond_destroy(&o->ring_cond);
    ftdi_usb_close(o->ftdi);
    ftdi_free(o->ftdi);
    pthread_mutex_destroy(&o->read_lock);
    pthread_mutex_destroy(&o->write_lock);
    memset(o, 0, sizeof(*o));
}

/* Invalidate the handle now; free the device once in-flight I/O drains.
 * Caller holds lock. */
static void close_dev(struct open_dev *o)
{
    o->in_use = 0;
    pthread_mutex_lock(&o->ring_lock);
    pthread_cond_broadcast(&o->ring_cond);
    pthread_mutex_unlock(&o->ring_lock);
    if (!o->busy) free_dev(o);
}

/* Caller holds lock. */
static void release_dev(struct open_dev *o)
{
    if (!--o->busy && !o->in_use) free_dev(o);
}

static struct open_dev *handle_dev(uint32_t handle)
{
    uint32_t i = handle - HANDLE_BASE;
    return i < MAX_DEVS && opens[i].in_use ? &opens[i] : NULL;
}

static uint32_t op_open(uint32_t index, uint32_t *handle)
{
    struct dev_entry *e;
    struct open_dev *o = NULL;

    if (!ndevs) enumerate();
    if (index >= (uint32_t)ndevs) return FT_DEVICE_NOT_FOUND;
    e = &devs[index];
    /* a stale handle from a crashed PCLink would otherwise lock us out */
    if ((o = find_open(e->bus, e->addr))) close_dev(o);
    o = NULL;
    for (int i = 0; i < MAX_DEVS && !o; i++) if (!opens[i].in_use && !opens[i].busy) o = &opens[i];
    if (!o) return FT_INSUFFICIENT_RESOURCES;

    if (!(o->ftdi = ftdi_new())) return FT_INSUFFICIENT_RESOURCES;
    ftdi_set_interface(o->ftdi, INTERFACE_A);
    if (ftdi_usb_open_bus_addr(o->ftdi, e->bus, e->addr) < 0)
    {
        dbg("  open failed: %s\n", ftdi_get_error_string(o->ftdi));
        ftdi_free(o->ftdi);
        o->ftdi = NULL;
        return FT_DEVICE_NOT_OPENED;
    }
    o->ftdi->usb_read_timeout = 100;
    if (latency_ms > 0 && ftdi_set_latency_timer(o->ftdi, (unsigned char)latency_ms) < 0)
        dbg("  set latency %d failed: %s\n", latency_ms, ftdi_get_error_string(o->ftdi));
    {
        unsigned char lat = 0;
        ftdi_get_latency_timer(o->ftdi, &lat);
        dbg("  opened %03u/%03u libftdi type %d latency %u ms max packet %u\n", e->bus, e->addr,
            (int)o->ftdi->type, lat, o->ftdi->max_packet_size);
    }
    o->in_use = 1;
    o->bus = e->bus;
    o->addr = e->addr;
    o->info = e->info;
    pthread_mutex_init(&o->read_lock, NULL);
    pthread_mutex_init(&o->write_lock, NULL);
    pthread_mutex_init(&o->ring_lock, NULL);
    pthread_cond_init(&o->ring_cond, NULL);
    for (int i = 0; i < NUM_XFERS; i++) o->xfer[i] = libusb_alloc_transfer(0);
    o->xfers_active = 0;
    o->ring = malloc(RING_SIZE);
    o->ring_head = o->ring_count = 0;
    o->rx_total = o->rx_dropped = 0;
    o->reader_err = 0;
    o->reader_run = 1;
    if (!o->ring || pthread_create(&o->reader, NULL, reader_main, o))
    {
        free(o->ring);
        for (int i = 0; i < NUM_XFERS; i++) libusb_free_transfer(o->xfer[i]);
        ftdi_usb_close(o->ftdi);
        ftdi_free(o->ftdi);
        memset(o, 0, sizeof(*o));
        return FT_INSUFFICIENT_RESOURCES;
    }
    *handle = HANDLE_BASE + (uint32_t)(o - opens);
    return FT_OK;
}

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* FT_Read semantics: wait until all bytes arrive or the read timeout
 * expires (0 = wait forever), then return what we have. */
static uint32_t op_read(struct open_dev *o, unsigned char *buf, uint32_t want, uint32_t *got)
{
    struct timespec until;
    uint32_t n, st = FT_OK;

    *got = 0;
    if (o->read_ms)
    {
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_sec += o->read_ms / 1000;
        until.tv_nsec += (long)(o->read_ms % 1000) * 1000000;
        if (until.tv_nsec >= 1000000000) { until.tv_sec++; until.tv_nsec -= 1000000000; }
    }
    pthread_mutex_lock(&o->read_lock);
    pthread_mutex_lock(&o->ring_lock);
    while (o->ring_count < want && !o->reader_err && o->in_use)
    {
        if (!o->read_ms) pthread_cond_wait(&o->ring_cond, &o->ring_lock);
        else if (pthread_cond_timedwait(&o->ring_cond, &o->ring_lock, &until)) break;
    }
    n = o->ring_count < want ? (uint32_t)o->ring_count : want;
    for (uint32_t i = 0; i < n; i++) buf[i] = o->ring[(o->ring_head + i) % RING_SIZE];
    o->ring_head = (o->ring_head + n) % RING_SIZE;
    o->ring_count -= n;
    if (o->reader_err && n < want) st = FT_IO_ERROR;
    pthread_mutex_unlock(&o->ring_lock);
    pthread_mutex_unlock(&o->read_lock);
    *got = n;
    return st;
}

static uint32_t op_write(struct open_dev *o, const unsigned char *buf, uint32_t len, uint32_t *written)
{
    int n;

    pthread_mutex_lock(&o->write_lock);
    o->ftdi->usb_write_timeout = o->write_ms ? (int)o->write_ms : 5000;
    n = ftdi_write_data(o->ftdi, buf, (int)len);
    pthread_mutex_unlock(&o->write_lock);
    *written = n > 0 ? (uint32_t)n : 0;
    return n < 0 ? FT_IO_ERROR : FT_OK;
}

static int recv_all(int fd, void *buf, size_t len)
{
    char *p = buf;
    while (len)
    {
        ssize_t n = recv(fd, p, len, 0);
        if (n <= 0) return -1;
        p += n;
        len -= n;
    }
    return 0;
}

static int send_all(int fd, const void *buf, size_t len)
{
    const char *p = buf;
    while (len)
    {
        ssize_t n = send(fd, p, len, 0);
        if (n <= 0) return -1;
        p += n;
        len -= n;
    }
    return 0;
}

static void dump(const char *tag, const unsigned char *buf, uint32_t n)
{
    char line[3 * 32 + 1];
    uint32_t i, m = n > 32 ? 32 : n;

    if (verbose < 2 || !n) return;
    for (i = 0; i < m; i++) sprintf(line + 3 * i, "%02x ", buf[i]);
    dbg("  %s %s%s\n", tag, line, n > m ? "..." : "");
}

static void *serve(void *arg)
{
    int fd = (int)(intptr_t)arg;
    unsigned char *buf = malloc(BRIDGE_MAX_IO);
    struct bridge_req req;

    while (buf && !recv_all(fd, &req, sizeof(req)))
    {
        struct bridge_resp resp = { FT_OK };
        const void *out = NULL;
        struct open_dev *o;

        if (req.len > BRIDGE_MAX_IO || (req.len && recv_all(fd, buf, req.len))) break;

        if (req.op == OP_READ || req.op == OP_WRITE)
        {
            /* don't hold the global lock across blocking I/O; the busy
             * count keeps a concurrent FT_Close from freeing the device */
            pthread_mutex_lock(&lock);
            if ((o = handle_dev(req.handle))) o->busy++;
            pthread_mutex_unlock(&lock);
            if (!o)
                resp.status = FT_INVALID_HANDLE;
            else if (req.op == OP_READ)
            {
                resp.status = op_read(o, buf, req.arg0 > BRIDGE_MAX_IO ? BRIDGE_MAX_IO : req.arg0, &resp.len);
                out = buf;
            }
            else
                resp.status = op_write(o, buf, req.len, &resp.val0);
            if (o)
            {
                pthread_mutex_lock(&lock);
                release_dev(o);
                pthread_mutex_unlock(&lock);
            }
            dbg("%s h=%x n=%u -> st=%u n=%u\n", req.op == OP_READ ? "READ" : "WRITE", req.handle,
                 req.op == OP_READ ? req.arg0 : req.len, resp.status, req.op == OP_READ ? resp.len : resp.val0);
            if (req.op == OP_READ) dump("<", buf, resp.len); else dump(">", buf, req.len);
        }
        else
        {
            pthread_mutex_lock(&lock);
            o = handle_dev(req.handle);
            switch (req.op)
            {
            case OP_LIST:
                enumerate();
                resp.val0 = (uint32_t)ndevs;
                break;
            case OP_INFO:
                if (req.arg0 >= (uint32_t)ndevs) { resp.status = FT_DEVICE_NOT_FOUND; break; }
                resp.val0 = (find_open(devs[req.arg0].bus, devs[req.arg0].addr) ? FT_FLAGS_OPENED : 0) |
                            (devs[req.arg0].bcd >= 0x700 && devs[req.arg0].bcd <= 0x900 ? FT_FLAGS_HISPEED : 0);
                resp.val1 = chip_type(devs[req.arg0].bcd);
                resp.val2 = (FTDI_VID << 16) | devs[req.arg0].pid;
                resp.len = sizeof(struct bridge_info);
                out = &devs[req.arg0].info;
                break;
            case OP_OPEN:
                resp.status = op_open(req.arg0, &resp.val0);
                break;
            case OP_CLOSE:
                if (o) close_dev(o); else resp.status = FT_INVALID_HANDLE;
                break;
            case OP_BAUD:
                if (!o) { resp.status = FT_INVALID_HANDLE; break; }
                if (ftdi_set_baudrate(o->ftdi, (int)req.arg0) < 0) resp.status = FT_INVALID_BAUD_RATE;
                dbg("  baud %u requested, %d set\n", req.arg0, o->ftdi->baudrate);
                break;
            case OP_DATACHAR:
                if (!o) { resp.status = FT_INVALID_HANDLE; break; }
                if (ftdi_set_line_property(o->ftdi, (enum ftdi_bits_type)req.arg0,
                                           (enum ftdi_stopbits_type)req.arg1,
                                           (enum ftdi_parity_type)req.arg2) < 0)
                    resp.status = FT_INVALID_PARAMETER;
                break;
            case OP_PURGE:
                if (!o) { resp.status = FT_INVALID_HANDLE; break; }
                /* Raw SIO_RESET requests (same values as libftdi 1.5's
                 * ftdi_tciflush/ftdi_tcoflush) so the reader thread's
                 * libftdi read state isn't touched from this thread. */
                if ((req.arg0 & FT_PURGE_RX) &&
                    libusb_control_transfer(o->ftdi->usb_dev, 0x40, 0, 2, o->ftdi->index, NULL, 0, 1000) < 0)
                    resp.status = FT_IO_ERROR;
                if ((req.arg0 & FT_PURGE_TX) &&
                    libusb_control_transfer(o->ftdi->usb_dev, 0x40, 0, 1, o->ftdi->index, NULL, 0, 1000) < 0)
                    resp.status = FT_IO_ERROR;
                if (req.arg0 & FT_PURGE_RX)
                {
                    pthread_mutex_lock(&o->ring_lock);
                    o->ring_head = o->ring_count = 0;
                    pthread_mutex_unlock(&o->ring_lock);
                }
                break;
            case OP_TIMEOUTS:
                if (!o) { resp.status = FT_INVALID_HANDLE; break; }
                o->read_ms = req.arg0;
                o->write_ms = req.arg1;
                break;
            default:
                resp.status = FT_INVALID_PARAMETER;
            }
            pthread_mutex_unlock(&lock);
            dbg("op %u h=%x args %u %u %u -> st=%u val0=%u\n", req.op, req.handle, req.arg0, req.arg1,
                 req.arg2, resp.status, resp.val0);
        }
        if (send_all(fd, &resp, sizeof(resp)) || (resp.len && send_all(fd, out, resp.len))) break;
    }
    free(buf);
    close(fd);
    return NULL;
}

int main(void)
{
    struct sockaddr_in addr = { .sin_family = AF_INET };
    const char *env;
    int srv, one = 1;
    int port = BRIDGE_DEFAULT_PORT;

    if ((env = getenv("FTDI_BRIDGE_LOG"))) verbose = atoi(env) > 1 ? 2 : 1;
    if ((env = getenv("FTDI_BRIDGE_LATENCY"))) latency_ms = atoi(env);
    if ((env = getenv("FTDI_BRIDGE_PORT")) && atoi(env) > 0) port = atoi(env);
    if ((env = getenv("FTDI_BRIDGE_PIDS")))
    {
        char *copy = strdup(env), *tok, *save;
        for (tok = strtok_r(copy, ",", &save); tok && npid_filter < MAX_DEVS; tok = strtok_r(NULL, ",", &save))
            pid_filter[npid_filter++] = (uint16_t)strtoul(tok, NULL, 16);
        free(copy);
    }
    if (libusb_init(&usb))
    {
        fprintf(stderr, "ftdi-bridge: libusb_init failed\n");
        return 1;
    }

    srv = socket(AF_INET, SOCK_STREAM, 0);
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    addr.sin_port = htons((uint16_t)port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) || listen(srv, 8))
    {
        fprintf(stderr, "ftdi-bridge: can't listen on 127.0.0.1:%d: %s\n", port, strerror(errno));
        return 1;
    }
    fprintf(stderr, "ftdi-bridge: listening on 127.0.0.1:%d\n", port);
    pthread_mutex_lock(&lock);
    enumerate();
    fprintf(stderr, "ftdi-bridge: %d FTDI device(s) present\n", ndevs);
    pthread_mutex_unlock(&lock);

    for (;;)
    {
        pthread_t t;
        int fd = accept(srv, NULL, NULL);
        if (fd < 0) continue;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        if (pthread_create(&t, NULL, serve, (void *)(intptr_t)fd)) close(fd);
        else pthread_detach(t);
    }
}
