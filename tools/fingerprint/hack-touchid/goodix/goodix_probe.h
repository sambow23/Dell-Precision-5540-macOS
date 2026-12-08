#ifndef __GOODIX_PROBE_H
#define __GOODIX_PROBE_H

/*
 * goodix_probe.h
 *
 * First base of the Goodix HTK32 backend (27c6:5335 / 5385 / 5395) -- the
 * 108x88 capacitive press-type reader in the Dell Precision 5540, and also
 * seen in the XPS 13 9305 / 7390 / 9370 and XPS 15 9570 / 7590 / 9575.
 *
 * This is NOT the chip Dell's MWN7Y "Goodix Fingerprint Sensor Driver"
 * package covers. That package's INF lists only 27c6:631C, 632C, 634C,
 * 6382, 639C, 63AC, 63BC and 63CC, all of which are 6xxx match-on-chip
 * parts, and its per-PID GoodixMocWbdi.dll firmware blobs are for those
 * chips. A 5395 needs none of it: the HTK32 runs its own firmware and the
 * host only uploads configuration over the session, so there is no
 * host-side firmware image to extract from any Windows driver.
 *
 * The HTK32 is also not match-on-chip. It streams raw 12-bit capacitive
 * images over a TLS-like protocol (GTLS), which is what makes it usable
 * with this project's capture-then-match-on-host shape. The hard part is
 * expected to be the matcher rather than the capture: 108x88 is small
 * enough that NIST NBIS minutiae matching is a poor fit, and the existing
 * community driver for this sensor uses SIFT keypoints (SIGFM) instead.
 *
 * This is a READ-ONLY probe. It dumps descriptors, tests whether libusb can
 * claim the interfaces at all, listens once on the bulk IN endpoint, and
 * lists the /dev/cu.usbmodem* nodes macOS creates. It sends no protocol
 * bytes: the PSK exchange and GTLS handshake are not implemented yet, and
 * an unknown command on an uninitialised sensor is not worth trying blind.
 *
 * Run through the client:  sudo hack-touchid --probe-goodix --debug
 * Or standalone:          see GOODIX_STANDALONE_TEST in goodix_probe.c
 */

#define GOODIX_VID 0x27c6

/* Returns 0 if the sensor was found and at least one interface could be
 * claimed, 1 if it was found but nothing could be claimed (or it could not
 * be opened), 2 if it was not found at all, 3 on a libusb initialisation
 * failure. `debug` follows --debug / --debug-full: 0 = normal, 1 = libusb
 * transfer log on stderr, 2 = never truncate dumps. */
int goodix_probe_run(int debug);

#endif /* __GOODIX_PROBE_H */
