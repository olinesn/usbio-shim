/* usgh-rec: record an Avisoft UltraSoundGate xx16H unit natively on Linux or macOS, with libusb,
 * on any CPU (x86-64, ARM64, ...). No Wine and no RECORDER USGH: it repeats the start sequence
 * RECORDER sends (seen in Windows' USB trace of a 416H) and writes every isochronous packet the
 * unit returns to a file, untouched. Turning those packets into audio is tools/usgr.py's job, once
 * the packet format is known.
 *
 *   usgh-rec -l                         list attached units and their endpoints
 *   usgh-rec [options] -o FILE          record
 *     -d N        the Nth unit (default 0; order: USB bus and port)
 *     -S SERIAL   the unit with this serial number
 *     -m MODEL    416h or 1216h (default: from the product id)
 *     -a ALT      interface 0's alternate setting (default: the model's)
 *     -r HZ       sample rate (default 250000); the first 3 bytes of the SET_CUR request
 *     -n N        the SET_CUR payload's last byte (default: the model's; see below)
 *     -c HEX      the whole SET_CUR payload instead, e.g. 90d0034701
 *     -t SEC      stop after SEC seconds (default: run until Ctrl-C)
 *     -q N        isochronous transfers kept queued (default 8)
 *     -k N        packets per transfer (default 256 = 32 ms, as RECORDER)
 *     -v          log each step
 *
 * Start sequence (RECORDER USGH 4.4.2 on Windows, 416H, 2026-12-04 trace):
 *   SET_CONFIGURATION 1; SET_INTERFACE 0 / alt 1 (and 1 / alt 0); class request to endpoint 0x82:
 *   bmRequestType 0x22, bRequest 1 (SET_CUR), wValue 0x0100 (sampling frequency), 5 bytes;
 *   then isochronous IN reads on 0x82 of 256 packets, several queued at once.
 * The 5 bytes, as RECORDER USGH 4.4.2.36 sends them (logged through usbio-shim): the rate in 3
 * bytes, 0x47, then a byte that follows the channel setup: 01 with a one-channel 416H
 * configuration, 0c (12) for a 1216H. Whether it is a channel count or a mask is not known yet.
 * Stop: SET_INTERFACE 0 / alt 0 (as RECORDER).
 *
 * File: "USGHREC1", uint32 n, n bytes of JSON (unit, settings, start time), then records
 *   [uint32 tag][uint32 length][uint32 status][length bytes]   (little endian)
 * tag = endpoint | unit << 8 for a packet, exactly like usbio-helper's USBIO_HELPER_DUMP files;
 * tag = 0x80000000 marks a completed transfer: its 16 bytes are uint64 CLOCK_MONOTONIC ns of the
 * completion and uint64 the transfer's sequence number; status = the transfer's libusb status.
 */
#include <errno.h>
#include <inttypes.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <libusb.h>

#define VID 0x0547
#define TAG_TRANSFER 0x80000000u
#define VERSION "0.1"

struct model { const char *name; uint16_t pid; int alt; uint8_t last; };
/* last: the SET_CUR payload's 5th byte RECORDER sends (see above) */
static const struct model models[] = {
    {"416h", 0x0712, 1, 0x01},
    {"1216h", 0x1012, 2, 0x0c},
};

static int verbose;
static volatile sig_atomic_t stop_flag;
static void on_signal(int s) { (void)s; stop_flag = 1; }

static void say(const char *fmt, ...)
{
    va_list ap;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    fprintf(stderr, "[%6ld.%03ld] ", (long)ts.tv_sec % 1000000, ts.tv_nsec / 1000000);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

static uint64_t mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

static const struct model *model_by_pid(uint16_t pid)
{
    size_t i;
    for (i = 0; i < sizeof(models) / sizeof(models[0]); i++) if (models[i].pid == pid) return &models[i];
    return NULL;
}
static const struct model *model_by_name(const char *n)
{
    size_t i;
    for (i = 0; i < sizeof(models) / sizeof(models[0]); i++) if (!strcmp(models[i].name, n)) return &models[i];
    return NULL;
}

/* bytes per microframe for an isochronous endpoint descriptor (high-bandwidth bits included) */
static int iso_bytes(uint16_t wmax) { return (wmax & 0x7ff) * (1 + ((wmax >> 11) & 3)); }

/* ---- discovery ------------------------------------------------------------------------------- */
struct unit { libusb_device *dev; uint16_t pid; uint8_t bus, ports[7]; int nports; char serial[64]; };

static int cmp_unit(const void *a, const void *b)
{
    const struct unit *x = a, *y = b;
    int i;
    if (x->bus != y->bus) return x->bus - y->bus;
    for (i = 0; i < 7; i++) if (x->ports[i] != y->ports[i]) return x->ports[i] - y->ports[i];
    return 0;
}

static int find_units(libusb_context *ctx, libusb_device ***list, struct unit *out, int max)
{
    ssize_t n = libusb_get_device_list(ctx, list), i;
    int k = 0;
    for (i = 0; i < n && k < max; i++) {
        struct libusb_device_descriptor dd;
        libusb_device_handle *h;
        if (libusb_get_device_descriptor((*list)[i], &dd) || dd.idVendor != VID) continue;
        memset(&out[k], 0, sizeof(out[k]));
        out[k].dev = (*list)[i];
        out[k].pid = dd.idProduct;
        out[k].bus = libusb_get_bus_number((*list)[i]);
        out[k].nports = libusb_get_port_numbers((*list)[i], out[k].ports, 7);
        if (dd.iSerialNumber && !libusb_open((*list)[i], &h)) {
            if (libusb_get_string_descriptor_ascii(h, dd.iSerialNumber, (unsigned char *)out[k].serial, sizeof(out[k].serial)) < 0)
                out[k].serial[0] = 0;
            libusb_close(h);
        }
        k++;
    }
    qsort(out, (size_t)k, sizeof(*out), cmp_unit);
    return k;
}

static void port_path(const struct unit *u, char *s, size_t n)
{
    int i, k = snprintf(s, n, "%u-", u->bus);
    for (i = 0; i < u->nports && k < (int)n; i++) k += snprintf(s + k, n - (size_t)k, i ? ".%u" : "%u", u->ports[i]);
}

static void list_units(libusb_context *ctx)
{
    libusb_device **list;
    struct unit u[16];
    int n = find_units(ctx, &list, u, 16), i, j, a, e;
    if (!n) printf("no unit with vendor id %04x found (on Linux, a missing udev rule can hide the serial only)\n", VID);
    for (i = 0; i < n; i++) {
        const struct model *m = model_by_pid(u[i].pid);
        struct libusb_config_descriptor *cfg;
        char pp[32];
        port_path(&u[i], pp, sizeof(pp));
        printf("#%d  %04x:%04x  %s  serial '%s'  port %s\n", i, VID, u[i].pid, m ? m->name : "(unknown model)", u[i].serial, pp);
        if (libusb_get_config_descriptor(u[i].dev, 0, &cfg)) { printf("    (no configuration descriptor)\n"); continue; }
        for (j = 0; j < cfg->bNumInterfaces; j++)
            for (a = 0; a < cfg->interface[j].num_altsetting; a++) {
                const struct libusb_interface_descriptor *d = &cfg->interface[j].altsetting[a];
                printf("    interface %d alt %d:", d->bInterfaceNumber, d->bAlternateSetting);
                if (!d->bNumEndpoints) printf(" no endpoints");
                for (e = 0; e < d->bNumEndpoints; e++) {
                    const struct libusb_endpoint_descriptor *ep = &d->endpoint[e];
                    static const char *types[] = {"control", "iso", "bulk", "interrupt"};
                    printf(" %s %s %02x %d B", types[ep->bmAttributes & 3], (ep->bEndpointAddress & 0x80) ? "IN" : "OUT",
                           ep->bEndpointAddress, (ep->bmAttributes & 3) == 1 ? iso_bytes(ep->wMaxPacketSize) : ep->wMaxPacketSize);
                }
                printf("\n");
            }
        libusb_free_config_descriptor(cfg);
    }
    libusb_free_device_list(list, 1);
}

/* ---- recording -------------------------------------------------------------------------------- */
struct rec {
    FILE *f;
    int unit;
    uint8_t ep;
    int npk, pklen;
    int queued;                       /* transfers submitted and not yet back */
    uint64_t seq, transfers, packets, empty, bytes, errors, xfer_errors;
    uint64_t status_count[8];
    uint64_t first_ns, last_ns, max_gap_ns, max_cb_ns;
    int write_failed;
};

static void put_record(struct rec *r, uint32_t tag, uint32_t len, uint32_t status, const void *data)
{
    uint32_t h[3] = {tag, len, status};
    if (fwrite(h, sizeof(h), 1, r->f) != 1 || (len && fwrite(data, 1, len, r->f) != len)) r->write_failed = 1;
}

static void LIBUSB_CALL on_transfer(struct libusb_transfer *t)
{
    struct rec *r = t->user_data;
    uint64_t t0 = mono_ns(), mark[2];
    int i;
    unsigned char *p = t->buffer;
    r->queued--;
    if (t->status == LIBUSB_TRANSFER_CANCELLED) return;
    if (r->last_ns && t0 - r->last_ns > r->max_gap_ns) r->max_gap_ns = t0 - r->last_ns;
    if (!r->first_ns) r->first_ns = t0;
    r->last_ns = t0;
    r->transfers++;
    if (t->status != LIBUSB_TRANSFER_COMPLETED) {
        r->xfer_errors++;
        if (r->xfer_errors <= 5) say("transfer %" PRIu64 " ended with %s", r->seq, libusb_error_name(t->status));
    }
    mark[0] = t0; mark[1] = r->seq++;
    put_record(r, TAG_TRANSFER, sizeof(mark), (uint32_t)t->status, mark);
    for (i = 0; i < t->num_iso_packets; i++) {
        struct libusb_iso_packet_descriptor *d = &t->iso_packet_desc[i];
        r->packets++;
        r->status_count[d->status & 7]++;
        if (d->status != LIBUSB_TRANSFER_COMPLETED) r->errors++;
        else if (!d->actual_length) r->empty++;
        r->bytes += d->actual_length;
        put_record(r, (uint32_t)r->ep | ((uint32_t)r->unit << 8), d->actual_length, (uint32_t)d->status, p);
        p += d->length;
    }
    if (!stop_flag) {
        int e = libusb_submit_transfer(t);
        if (e) { say("resubmit failed: %s; stopping", libusb_error_name(e)); stop_flag = 1; }
        else r->queued++;
    }
    t0 = mono_ns() - t0;
    if (t0 > r->max_cb_ns) r->max_cb_ns = t0;
}

static int parse_hex(const char *s, uint8_t *out, int max)
{
    int n = 0;
    while (*s && n < max) {
        unsigned v;
        if (*s == ' ' || *s == ':') { s++; continue; }
        if (sscanf(s, "%2x", &v) != 1 || !s[1]) return -1;
        out[n++] = (uint8_t)v;
        s += 2;
    }
    return *s ? -1 : n;
}

static void usage(const char *argv0)
{
    fprintf(stderr, "usage: %s -l\n       %s [-d N | -S SERIAL] [-m 416h|1216h] [-a ALT] [-r HZ] [-n N | -c HEX] [-t SEC] [-q N] [-k N] [-v] -o FILE\n", argv0, argv0);
    exit(2);
}

int main(int argc, char **argv)
{
    libusb_context *ctx;
    libusb_device **list;
    libusb_device_handle *h = NULL;
    struct libusb_config_descriptor *cfg = NULL;
    struct libusb_transfer **xf = NULL;
    struct unit units[16];
    struct rec r;
    const struct model *m = NULL;
    const char *out = NULL, *serial = NULL, *mname = NULL, *hex = NULL;
    int opt, do_list = 0, idx = 0, alt = -1, nq = 8, npk = 256, nunits, sel = -1, i, e, rc = 1, cur, nset, last = -1;
    unsigned rate = 250000;
    double seconds = 0;
    uint8_t setcur[16];
    char tail[64], pp[32], json[1024];
    uint32_t jlen;
    time_t started;

    while ((opt = getopt(argc, argv, "ld:S:m:a:r:n:c:t:q:k:o:vh")) != -1) {
        switch (opt) {
        case 'l': do_list = 1; break;
        case 'd': idx = atoi(optarg); break;
        case 'S': serial = optarg; break;
        case 'm': mname = optarg; break;
        case 'a': alt = atoi(optarg); break;
        case 'r': rate = (unsigned)strtoul(optarg, NULL, 0); break;
        case 'n': last = (int)strtol(optarg, NULL, 0); break;
        case 'c': hex = optarg; break;
        case 't': seconds = atof(optarg); break;
        case 'q': nq = atoi(optarg); break;
        case 'k': npk = atoi(optarg); break;
        case 'o': out = optarg; break;
        case 'v': verbose++; break;
        default: usage(argv[0]);
        }
    }
    if ((e = libusb_init(&ctx))) { fprintf(stderr, "libusb_init: %s\n", libusb_error_name(e)); return 1; }
    if (do_list) { list_units(ctx); libusb_exit(ctx); return 0; }
    if (!out || nq < 1 || nq > 64 || npk < 1 || npk > 1024 || rate > 0xffffff) usage(argv[0]);

    nunits = find_units(ctx, &list, units, 16);
    for (i = 0; i < nunits; i++) {
        if (serial ? !strcmp(units[i].serial, serial) : i == idx) { sel = i; break; }
    }
    if (sel < 0) {
        if (serial) say("no unit with serial %s (%d attached; usgh-rec -l lists them)", serial, nunits);
        else say("no unit #%d (%d attached; usgh-rec -l lists them)", idx, nunits);
        goto done_list;
    }
    m = mname ? model_by_name(mname) : model_by_pid(units[sel].pid);
    if (!m) { say("unknown model for product id %04x: give -m 416h or -m 1216h", units[sel].pid); goto done_list; }
    if (alt < 0) alt = m->alt;
    if (hex) {
        if ((nset = parse_hex(hex, setcur, sizeof(setcur))) <= 0) { say("-c: not a hex byte string: %s", hex); goto done_list; }
    } else {
        setcur[0] = (uint8_t)rate; setcur[1] = (uint8_t)(rate >> 8); setcur[2] = (uint8_t)(rate >> 16);
        setcur[3] = 0x47;
        setcur[4] = (uint8_t)(last >= 0 ? last : m->last);
        nset = 5;
    }
    port_path(&units[sel], pp, sizeof(pp));

    if ((e = libusb_open(units[sel].dev, &h))) {
        say("open %04x:%04x at port %s: %s%s", VID, units[sel].pid, pp, libusb_error_name(e),
            e == LIBUSB_ERROR_ACCESS ? " (install 99-avisoft-ultrasoundgate.rules, then replug the unit)" : "");
        goto done_list;
    }
    libusb_set_auto_detach_kernel_driver(h, 1);
    if ((e = libusb_get_config_descriptor(units[sel].dev, 0, &cfg))) { say("configuration descriptor: %s", libusb_error_name(e)); goto done; }

    /* the alternate setting's isochronous IN endpoint and its packet size */
    memset(&r, 0, sizeof(r));
    for (i = 0; i < cfg->bNumInterfaces && !r.ep; i++) {
        int a;
        for (a = 0; a < cfg->interface[i].num_altsetting; a++) {
            const struct libusb_interface_descriptor *d = &cfg->interface[i].altsetting[a];
            if (d->bInterfaceNumber || d->bAlternateSetting != alt) continue;
            for (e = 0; e < d->bNumEndpoints; e++)
                if ((d->endpoint[e].bmAttributes & 3) == 1 && (d->endpoint[e].bEndpointAddress & 0x80)) {
                    r.ep = d->endpoint[e].bEndpointAddress;
                    r.pklen = iso_bytes(d->endpoint[e].wMaxPacketSize);
                }
        }
    }
    if (!r.ep) { say("interface 0 alt %d has no isochronous IN endpoint (usgh-rec -l shows the layout)", alt); goto done; }

    if (libusb_get_configuration(h, &cur) || cur != 1) {
        if ((e = libusb_set_configuration(h, 1))) { say("SET_CONFIGURATION 1: %s", libusb_error_name(e)); goto done; }
        if (verbose) say("SET_CONFIGURATION 1");
    }
    if ((e = libusb_claim_interface(h, 0))) { say("claim interface 0: %s", libusb_error_name(e)); goto done; }
    if ((e = libusb_set_interface_alt_setting(h, 0, alt))) { say("SET_INTERFACE 0 alt %d: %s", alt, libusb_error_name(e)); goto release; }
    if (verbose) say("SET_INTERFACE 0 alt %d: iso IN %02x, %d bytes per microframe", alt, r.ep, r.pklen);
    /* RECORDER also selects interface 1's only setting (the interrupt pipes; it sends nothing on them) */
    if (cfg->bNumInterfaces > 1 && !libusb_claim_interface(h, 1)) {
        if ((e = libusb_set_interface_alt_setting(h, 1, 0)) && verbose) say("SET_INTERFACE 1 alt 0: %s", libusb_error_name(e));
        libusb_release_interface(h, 1);
    }
    e = libusb_control_transfer(h, 0x22, 0x01, 0x0100, r.ep, setcur, (uint16_t)nset, 1000);
    tail[0] = 0;
    for (i = 0; i < nset; i++) snprintf(tail + 2 * i, sizeof(tail) - (size_t)(2 * i), "%02x", setcur[i]);
    if (e != nset) { say("SET_CUR %s to endpoint %02x: %s", tail, r.ep, e < 0 ? libusb_error_name(e) : "short"); goto alt0; }
    if (verbose) say("SET_CUR sampling frequency to %02x: %s", r.ep, tail);

    if (!(r.f = fopen(out, "wb"))) { say("%s: %s", out, strerror(errno)); goto alt0; }
    setvbuf(r.f, NULL, _IOFBF, 4 << 20);
    started = time(NULL);
    jlen = (uint32_t)snprintf(json, sizeof(json),
        "{\"tool\":\"usgh-rec " VERSION "\",\"vid\":%u,\"pid\":%u,\"model\":\"%s\",\"serial\":\"%s\",\"port\":\"%s\","
        "\"unit\":%d,\"alt\":%d,\"endpoint\":%u,\"packet_bytes\":%d,\"packets_per_transfer\":%d,\"queued\":%d,"
        "\"rate\":%u,\"setcur\":\"%s\",\"started_unix\":%lld}",
        VID, units[sel].pid, m->name, units[sel].serial, pp, sel, alt, r.ep, r.pklen, npk, nq,
        hex ? 0 : rate, tail, (long long)started);
    fwrite("USGHREC1", 8, 1, r.f);
    fwrite(&jlen, 4, 1, r.f);
    fwrite(json, 1, jlen, r.f);
    r.unit = sel;
    r.npk = npk;

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    xf = calloc((size_t)nq, sizeof(*xf));
    for (i = 0; i < nq; i++) {
        unsigned char *buf = malloc((size_t)npk * (size_t)r.pklen);
        xf[i] = libusb_alloc_transfer(npk);
        libusb_fill_iso_transfer(xf[i], h, r.ep, buf, npk * r.pklen, npk, on_transfer, &r, 0);
        libusb_set_iso_packet_lengths(xf[i], (unsigned)r.pklen);
        if ((e = libusb_submit_transfer(xf[i]))) { say("submit: %s", libusb_error_name(e)); stop_flag = 1; break; }
        r.queued++;
    }
    say("recording %s unit #%d (serial '%s', port %s) at alt %d, %d transfers x %d packets x %d B queued%s",
        m->name, sel, units[sel].serial, pp, alt, nq, npk, r.pklen, seconds > 0 ? "" : "; Ctrl-C stops");
    {
        uint64_t t_end = seconds > 0 ? mono_ns() + (uint64_t)(seconds * 1e9) : 0, last_report = mono_ns();
        while (!stop_flag && !r.write_failed) {
            struct timeval tv = {0, 200000};
            libusb_handle_events_timeout_completed(ctx, &tv, NULL);
            if (t_end && mono_ns() >= t_end) stop_flag = 1;
            if (verbose && mono_ns() - last_report > 5000000000ull) {
                last_report = mono_ns();
                say("%" PRIu64 " packets, %" PRIu64 " bytes, %" PRIu64 " empty, %" PRIu64 " failed", r.packets, r.bytes, r.empty, r.errors);
            }
        }
        stop_flag = 1;
        for (i = 0; i < nq; i++) if (xf[i]) libusb_cancel_transfer(xf[i]);
        t_end = mono_ns() + 2000000000ull;
        while (r.queued > 0 && mono_ns() < t_end) {
            struct timeval tv = {0, 100000};
            libusb_handle_events_timeout_completed(ctx, &tv, NULL);
        }
    }
    if (fclose(r.f)) r.write_failed = 1;
    {
        double secs = r.last_ns > r.first_ns ? (double)(r.last_ns - r.first_ns) / 1e9 : 0;
        say("done: %" PRIu64 " transfers, %" PRIu64 " packets (%" PRIu64 " with data, %" PRIu64 " empty, %" PRIu64 " failed), %" PRIu64 " bytes, %.2f MB/s over %.1f s",
            r.transfers, r.packets, r.packets - r.empty - r.errors, r.empty, r.errors, r.bytes, secs > 0 ? (double)r.bytes / secs / 1e6 : 0.0, secs);
        say("longest wait between transfers %.1f ms (one transfer = %.1f ms), longest callback %.2f ms%s",
            (double)r.max_gap_ns / 1e6, npk * 0.125, (double)r.max_cb_ns / 1e6,
            r.max_gap_ns > (uint64_t)(nq - 1) * (uint64_t)npk * 125000u ? ": the queue ran dry, microframes were lost" : "");
        if (r.errors) {
            say("failed packets by status: error %" PRIu64 ", timed out %" PRIu64 ", stall %" PRIu64 ", no device %" PRIu64 ", overflow %" PRIu64,
                r.status_count[LIBUSB_TRANSFER_ERROR], r.status_count[LIBUSB_TRANSFER_TIMED_OUT], r.status_count[LIBUSB_TRANSFER_STALL],
                r.status_count[LIBUSB_TRANSFER_NO_DEVICE], r.status_count[LIBUSB_TRANSFER_OVERFLOW]);
            if (r.errors == r.packets) say("every packet failed: the unit is not streaming (on Windows this was cured by re-plugging the unit)");
        }
        if (r.write_failed) say("writing %s failed: the file is incomplete", out);
    }
    rc = (r.write_failed || !r.packets || r.errors == r.packets) ? 1 : 0;
    for (i = 0; i < nq; i++) if (xf[i]) { free(xf[i]->buffer); libusb_free_transfer(xf[i]); }
    free(xf);
alt0:
    libusb_set_interface_alt_setting(h, 0, 0);
release:
    libusb_release_interface(h, 0);
done:
    if (cfg) libusb_free_config_descriptor(cfg);
    libusb_close(h);
done_list:
    libusb_free_device_list(list, 1);
    libusb_exit(ctx);
    return rc;
}
