/*
 * goodix_probe.c
 *
 * See goodix_probe.h. Read-only probe for the Goodix HTK32 family
 * (27c6:5335 / 5385 / 5395). Only needs libusb.
 *
 * What it checks, in order:
 *   1. the reader enumerates, and what its device descriptor says;
 *   2. its manufacturer / product / serial strings;
 *   3. every interface, alternate setting and endpoint, so we know which
 *      endpoints carry the protocol;
 *   4. whether libusb can claim the interfaces at all. This is the open
 *      question on macOS: the HTK32 is a CDC ACM composite (bDeviceClass
 *      0xEF / 0x02 / 0x01), so macOS binds AppleUSBCDCCompositeDevice and
 *      then AppleUSBACMControl on interface 0 (CDC Comm, one interrupt
 *      endpoint) and AppleUSBACMData on interface 1 (CDC Data, the bulk
 *      pair), and exposes /dev/cu.usbmodem<serial>. libusb cannot detach
 *      kernel drivers on macOS, so if Apple's CDC stack holds an exclusive
 *      claim both of our claims will fail and we need a different access
 *      path -- either the serial node or a codeless kext that stops the
 *      CDC drivers from matching in the first place.
 *   5. if an interface did get claimed, one passive bulk IN read to see
 *      whether the sensor sends anything unprompted. Nothing is written.
 *   6. which /dev/cu.usbmodem* and /dev/tty.usbmodem* nodes exist, since
 *      that is the fallback access path if libusb cannot claim.
 *
 * It deliberately sends NO protocol bytes. The HTK32 wire protocol is a PSK
 * exchange followed by a GTLS (TLS-like) handshake, neither of which this
 * backend implements yet, and an unknown command on an uninitialised sensor
 * is not something to try blind.
 */

#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdlib.h>
#include <unistd.h>
#include <dirent.h>
#include <errno.h>

#include <libusb.h>

#include "goodix_probe.h"

#define PROBE_IN_BUF_SIZE  (64 * 1024)
#define PROBE_TIMEOUT_MS   1500
#define LISTEN_TIMEOUT_MS  500

/* The three PIDs the HTK32 driver family covers. The Precision 5540 this
 * was written for reports 5395; 5335 and 5385 are the same sensor behind
 * other OEM-branded IDs, so the probe accepts all three. */
static const uint16_t k_goodix_pids[] = { 0x5335, 0x5385, 0x5395 };
#define N_GOODIX_PIDS ((int)(sizeof(k_goodix_pids) / sizeof(k_goodix_pids[0])))

static int g_dbg = 0;

static void dump_hex(const char *label, const unsigned char *buf, int len) {
    int limit = len;
    if (g_dbg < 2 && limit > 64) limit = 64;
    printf("%s (%d bytes):", label, len);
    for (int i = 0; i < limit; i++) {
        if (i % 16 == 0) printf("\n    ");
        printf("%02x ", buf[i]);
    }
    if (limit < len)
        printf("\n    ... (%d more bytes, use --debug-full to see all)", len - limit);
    printf("\n");
}

static const char *xfer_name(uint8_t attr) {
    switch (attr & LIBUSB_TRANSFER_TYPE_MASK) {
        case LIBUSB_TRANSFER_TYPE_CONTROL:     return "control";
        case LIBUSB_TRANSFER_TYPE_ISOCHRONOUS: return "isochronous";
        case LIBUSB_TRANSFER_TYPE_BULK:        return "bulk";
        case LIBUSB_TRANSFER_TYPE_INTERRUPT:   return "interrupt";
        default:                               return "?";
    }
}

static const char *class_name(uint8_t cls) {
    switch (cls) {
        case 0x02: return "CDC Communications";
        case 0x0a: return "CDC Data";
        case 0xff: return "vendor-specific";
        default:   return "";
    }
}

/* What print_config() learned about the endpoints. */
struct ep_layout {
    uint8_t bulk_out;      /* bulk OUT on the CDC Data interface */
    uint8_t bulk_in;       /* bulk IN on the CDC Data interface */
    uint8_t intr_in;       /* interrupt IN on the CDC Comm interface */
    int     iface_data;    /* interface number holding the bulk pair, -1 if none */
    int     iface_ctrl;    /* interface number holding the interrupt EP, -1 if none */
};

/* Prints every interface / alternate setting / endpoint, and records where
 * the bulk pair and the interrupt endpoint live. The HTK32 keeps the bulk
 * pair on the CDC Data interface, not on interface 0, so this matters. */
static void print_config(libusb_device *dev, struct ep_layout *out) {
    out->bulk_out = out->bulk_in = out->intr_in = 0;
    out->iface_data = out->iface_ctrl = -1;

    struct libusb_config_descriptor *cfg = NULL;
    int r = libusb_get_active_config_descriptor(dev, &cfg);
    if (r != 0) r = libusb_get_config_descriptor(dev, 0, &cfg);
    if (r != 0 || !cfg) {
        printf("config descriptor: unavailable (%s)\n", libusb_error_name(r));
        return;
    }

    printf("config: value=%d interfaces=%d maxPower=%d mA\n",
           cfg->bConfigurationValue, cfg->bNumInterfaces, cfg->MaxPower * 2);

    for (int i = 0; i < cfg->bNumInterfaces; i++) {
        const struct libusb_interface *ifc = &cfg->interface[i];
        for (int a = 0; a < ifc->num_altsetting; a++) {
            const struct libusb_interface_descriptor *alt = &ifc->altsetting[a];
            printf("  interface %d alt %d: class=0x%02x subclass=0x%02x protocol=0x%02x "
                   "endpoints=%d%s%s\n",
                   alt->bInterfaceNumber, alt->bAlternateSetting,
                   alt->bInterfaceClass, alt->bInterfaceSubClass,
                   alt->bInterfaceProtocol, alt->bNumEndpoints,
                   class_name(alt->bInterfaceClass)[0] ? "  " : "",
                   class_name(alt->bInterfaceClass));

            if (alt->bInterfaceClass == 0x0a && out->iface_data < 0)
                out->iface_data = alt->bInterfaceNumber;
            if (alt->bInterfaceClass == 0x02 && out->iface_ctrl < 0)
                out->iface_ctrl = alt->bInterfaceNumber;

            for (int e = 0; e < alt->bNumEndpoints; e++) {
                const struct libusb_endpoint_descriptor *ep = &alt->endpoint[e];
                int is_in = (ep->bEndpointAddress & 0x80) != 0;
                uint8_t type = ep->bmAttributes & LIBUSB_TRANSFER_TYPE_MASK;
                printf("    endpoint 0x%02x %s %s maxPacket=%d interval=%d\n",
                       ep->bEndpointAddress, is_in ? "IN " : "OUT",
                       xfer_name(ep->bmAttributes), ep->wMaxPacketSize, ep->bInterval);

                if (a != 0) continue; /* only the default alt setting matters */
                if (type == LIBUSB_TRANSFER_TYPE_BULK) {
                    if (!is_in && !out->bulk_out) out->bulk_out = ep->bEndpointAddress;
                    if (is_in && !out->bulk_in) out->bulk_in = ep->bEndpointAddress;
                } else if (type == LIBUSB_TRANSFER_TYPE_INTERRUPT) {
                    if (is_in && !out->intr_in) out->intr_in = ep->bEndpointAddress;
                }
            }
        }
    }
    libusb_free_config_descriptor(cfg);

    printf("endpoint summary: bulk OUT=0x%02x bulk IN=0x%02x interrupt IN=0x%02x "
           "(data interface=%d, control interface=%d)\n",
           out->bulk_out, out->bulk_in, out->intr_in,
           out->iface_data, out->iface_ctrl);
}

/* Reads a string descriptor, printing "<unavailable>" rather than failing the
 * probe when the device does not answer. Read-only. */
static void print_string(libusb_device_handle *h, uint8_t index, const char *what) {
    if (index == 0) {
        printf("  %s: (none)\n", what);
        return;
    }
    unsigned char buf[256];
    int r = libusb_get_string_descriptor_ascii(h, index, buf, (int)sizeof(buf));
    if (r < 0) {
        printf("  %s: unavailable (%s)\n", what, libusb_error_name(r));
        return;
    }
    printf("  %s: \"%.*s\"\n", what, r, (const char *)buf);
}

/* Lists the serial nodes macOS created for the reader. Purely passive: we
 * only read the directory, we never open one of these. */
static void list_serial_nodes(void) {
    DIR *d = opendir("/dev");
    if (!d) {
        printf("  /dev: cannot list (%s)\n", strerror(errno));
        return;
    }
    int found = 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strncmp(ent->d_name, "cu.usbmodem", 11) == 0 ||
            strncmp(ent->d_name, "tty.usbmodem", 12) == 0) {
            printf("  /dev/%s\n", ent->d_name);
            found++;
        }
    }
    closedir(d);
    if (!found)
        printf("  (no /dev/*usbmodem* nodes -- macOS did not bind a CDC ACM driver)\n");
}

int goodix_probe_run(int debug) {
    g_dbg = debug;
    printf("Goodix HTK32 probe (27c6:5335 / 5385 / 5395), read-only, "
           "no protocol bytes are sent\n");

    libusb_context *ctx = NULL;
    if (libusb_init(&ctx) < 0) {
        printf("libusb_init failed\n");
        return 3;
    }
    libusb_set_option(ctx, LIBUSB_OPTION_LOG_LEVEL,
                      debug ? LIBUSB_LOG_LEVEL_DEBUG : LIBUSB_LOG_LEVEL_NONE);

    libusb_device **list = NULL;
    ssize_t n = libusb_get_device_list(ctx, &list);
    libusb_device *found = NULL;
    uint16_t found_pid = 0;
    for (ssize_t i = 0; i < n; i++) {
        struct libusb_device_descriptor d;
        if (libusb_get_device_descriptor(list[i], &d) != 0) continue;
        if (d.idVendor != GOODIX_VID) continue;
        for (int p = 0; p < N_GOODIX_PIDS; p++) {
            if (d.idProduct == k_goodix_pids[p]) {
                found = list[i];
                found_pid = d.idProduct;
                break;
            }
        }
        if (found) break;
    }

    if (!found) {
        printf("no Goodix HTK32 (27c6:5335/5385/5395) found on the USB bus.\n"
               "Check that it shows up in System Information > USB. On a Dell\n"
               "Precision 5540 it sits on an internal USB 2.0 port that USBMap\n"
               "has to have enabled (this machine needed HS07 un-commented).\n");
        libusb_free_device_list(list, 1);
        libusb_exit(ctx);
        return 2;
    }

    struct libusb_device_descriptor d;
    libusb_get_device_descriptor(found, &d);
    printf("\ndevice: %04x:%04x bcdUSB=%x.%02x bcdDevice=0x%04x "
           "class=0x%02x subclass=0x%02x protocol=0x%02x maxPacket0=%d configs=%d\n",
           d.idVendor, found_pid, d.bcdUSB >> 8, d.bcdUSB & 0xff, d.bcdDevice,
           d.bDeviceClass, d.bDeviceSubClass, d.bDeviceProtocol,
           d.bMaxPacketSize0, d.bNumConfigurations);

    struct ep_layout eps;
    print_config(found, &eps);

    libusb_device_handle *h = NULL;
    int r = libusb_open(found, &h);
    libusb_free_device_list(list, 1);
    if (r != 0 || !h) {
        printf("\nopen failed: %s (run with sudo, and close anything else using the sensor)\n",
               libusb_error_name(r));
        libusb_exit(ctx);
        return 1;
    }

    printf("\nstring descriptors:\n");
    print_string(h, d.iManufacturer, "manufacturer");
    print_string(h, d.iProduct, "product");
    print_string(h, d.iSerialNumber, "serial");

    /* On macOS this is expected to be unsupported: libusb's Darwin backend
     * has no way to detach a kernel driver, so an exclusive claim by Apple's
     * CDC stack cannot be taken away from userspace. */
    r = libusb_set_auto_detach_kernel_driver(h, 1);
    printf("\nauto-detach kernel driver: %s%s\n", libusb_error_name(r),
           r == LIBUSB_ERROR_NOT_SUPPORTED
               ? " (expected on macOS -- libusb cannot detach kernel drivers there)"
               : "");

    int claimed_ctrl = 0, claimed_data = 0;

    if (eps.iface_ctrl >= 0) {
        r = libusb_claim_interface(h, eps.iface_ctrl);
        for (int i = 0; r != 0 && i < 3; i++) {
            usleep(150000);
            r = libusb_claim_interface(h, eps.iface_ctrl);
        }
        printf("claim interface %d (CDC Comm): %s\n", eps.iface_ctrl, libusb_error_name(r));
        if (r == 0) claimed_ctrl = 1;
    }

    if (eps.iface_data >= 0) {
        r = libusb_claim_interface(h, eps.iface_data);
        for (int i = 0; r != 0 && i < 3; i++) {
            usleep(150000);
            r = libusb_claim_interface(h, eps.iface_data);
        }
        printf("claim interface %d (CDC Data): %s\n", eps.iface_data, libusb_error_name(r));
        if (r == 0) claimed_data = 1;
    }

    if (claimed_data && eps.bulk_in) {
        unsigned char *rsp = (unsigned char *)malloc(PROBE_IN_BUF_SIZE);
        if (rsp) {
            int got = 0;
            printf("\npassive listen on bulk IN 0x%02x for %d ms (nothing is written):\n",
                   eps.bulk_in, LISTEN_TIMEOUT_MS);
            r = libusb_bulk_transfer(h, eps.bulk_in, rsp, PROBE_IN_BUF_SIZE,
                                     &got, LISTEN_TIMEOUT_MS);
            if (r == 0 && got > 0) {
                printf("  the sensor sent %d bytes unprompted:\n", got);
                dump_hex("  received", rsp, got);
            } else if (r == LIBUSB_ERROR_TIMEOUT) {
                printf("  nothing arrived (timeout) -- expected, the sensor only talks\n"
                       "  after the PSK exchange and GTLS handshake.\n");
            } else {
                printf("  read returned %s\n", libusb_error_name(r));
            }
            free(rsp);
        }
    } else if (eps.bulk_in) {
        printf("\nskipping the passive listen: the CDC Data interface could not be claimed.\n");
    }

    printf("\nserial nodes macOS created (fallback access path):\n");
    list_serial_nodes();

    if (!claimed_ctrl && !claimed_data) {
        printf("\nnote: macOS has bound its CDC ACM stack to this reader. libusb cannot\n"
               "      detach that on macOS, so the next things to try are reading and\n"
               "      writing through the /dev/cu.usbmodem* node above (CDC ACM data is\n"
               "      transparent bulk, so raw bytes should reach the sensor), or a\n"
               "      codeless kext that stops AppleUSBCDCCompositeDevice from matching.\n");
    }

    int rc = (claimed_ctrl || claimed_data) ? 0 : 1;

    printf("\nprobe finished, result: %s\n",
           rc == 0 ? "sensor found and at least one interface claimed"
                   : "sensor found but no interface could be claimed");

    if (claimed_ctrl) libusb_release_interface(h, eps.iface_ctrl);
    if (claimed_data) libusb_release_interface(h, eps.iface_data);
    libusb_close(h);
    libusb_exit(ctx);
    return rc;
}

#ifdef GOODIX_STANDALONE_TEST
/* Standalone build, for iterating on the probe without the client:
 *   clang -DGOODIX_STANDALONE_TEST -I. -Igoodix -I/usr/local/include/libusb-1.0 \
 *         goodix/goodix_probe.c -o goodix_probe -L/usr/local/lib -lusb-1.0
 */
int main(int argc, char **argv) {
    int debug = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--debug-full") == 0) debug = 2;
        else if (strcmp(argv[i], "--debug") == 0) debug = 1;
    }
    return goodix_probe_run(debug);
}
#endif
