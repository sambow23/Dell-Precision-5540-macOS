#!/bin/bash
# Build script for goodix_daemon (the lock screen / padlock unlock agent
# for the Goodix HTK32 sensor: 27c6:5395, 27c6:5385, 27c6:5335).
#
# Lives in scripts/, writes ./goodix_daemon to the repo root, works from
# any directory. Needs libusb and openssl@3.
# -O2 is enabled so pure-C CLAHE+SIFT extraction runs in ~25 ms/frame.
set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"   # scripts/
cd "$SCRIPT_DIR/.."                           # repo root: binaries land here
. "$SCRIPT_DIR/ht_env.sh"

OPENSSL_PREFIX="$HT_OPENSSL_PREFIX"

if [ ! -d "$OPENSSL_PREFIX" ]; then
    echo "error: $OPENSSL_PREFIX not found -- install with: $(ht_install_hint openssl@3)" >&2
    exit 1
fi
if [ ! -f "$HT_LIBUSB_INC/libusb.h" ]; then
    echo "error: libusb not found under $HT_PREFIX -- install with: $(ht_install_hint libusb)" >&2
    exit 1
fi

AGENT_VERSION="$(sed -n 's/^VERSION=//p' VERSION.txt | head -n 1 | tr -d '\r')"
[ -n "$AGENT_VERSION" ] || AGENT_VERSION="unknown"

clang -O2 goodix/goodix_daemon.c \
    goodix/goodix_proto.c goodix/goodix_crypto.c goodix/goodix_calib.c \
    goodix/goodix_image.c goodix/goodix_match.c goodix/goodix_session.c \
    vfs5011/hack-touchid-menubar-ipc.c \
    -o goodix_daemon \
    -DHT_AGENT_VERSION="\"$AGENT_VERSION\"" \
    $HT_INC \
    -I"$HT_LIBUSB_INC" -L"$HT_LIBUSB_LIB" -lusb-1.0 \
    -I"$OPENSSL_PREFIX/include" -L"$OPENSSL_PREFIX/lib" -lssl -lcrypto \
    -framework CoreFoundation -framework ApplicationServices -framework IOKit \
    -lpthread -lm \
    -Wno-deprecated-declarations

echo "Build complete: ./goodix_daemon"
