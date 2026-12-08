#!/bin/bash
# run_tests.sh
#
# Builds and runs the standalone unit tests in test_matcher.c against
# shared/sen/hack-touchid-matcher.c + NBIS. No USB, no CoreFoundation, no sensor --
# safe to run in CI (or locally) with no hardware attached.
#
# Run from anywhere; paths are resolved relative to this script.

set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"

echo "==> Building test_matcher..."
clang "$SCRIPT_DIR/test_matcher.c" "$ROOT_DIR/shared/sen/hack-touchid-matcher.c" \
    "$ROOT_DIR"/NBIS/mindtct/*.c "$ROOT_DIR"/NBIS/bozorth3/*.c \
    -o "$SCRIPT_DIR/test_matcher" \
    -I"$ROOT_DIR/shared/sen" -I"$ROOT_DIR/NBIS/include" \
    -lm \
    -Wno-implicit-function-declaration

echo "==> Running test_matcher..."
"$SCRIPT_DIR/test_matcher"

echo "==> Building test_led..."
clang "$SCRIPT_DIR/test_led.c" -o "$SCRIPT_DIR/test_led" \
    -I"$ROOT_DIR/vfs5011" -Wall

echo "==> Running test_led..."
"$SCRIPT_DIR/test_led"

echo "==> Building goodix test_match..."
clang -O2 -Wall -Wextra "$ROOT_DIR/goodix/tests/test_match.c" "$ROOT_DIR/goodix/goodix_match.c" \
    -o "$SCRIPT_DIR/test_goodix_match" \
    -I"$ROOT_DIR/goodix" -lm

echo "==> Running goodix test_match..."
"$SCRIPT_DIR/test_goodix_match"

# GEA test links OpenSSL (keg-only on Homebrew); run when available.
. "$ROOT_DIR/scripts/ht_env.sh"
if [ -d "$HT_OPENSSL_PREFIX/include" ]; then
    echo "==> Building goodix test_gea..."
    clang -O2 -Wall -Wextra "$ROOT_DIR/goodix/tests/test_gea.c" "$ROOT_DIR/goodix/goodix_crypto.c" \
        -o "$SCRIPT_DIR/test_goodix_gea" \
        -I"$ROOT_DIR/goodix" -I"$HT_OPENSSL_PREFIX/include" \
        -L"$HT_OPENSSL_PREFIX/lib" -lcrypto

    echo "==> Running goodix test_gea..."
    "$SCRIPT_DIR/test_goodix_gea"
else
    echo "==> Skipping goodix test_gea (openssl@3 not found)"
fi
