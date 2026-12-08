#!/bin/bash
# Build script for pam_goodix.so (macOS OpenPAM module for sudo via goodix_daemon).
# Writes ./pam_goodix.so to the repo root.
set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"   # scripts/
cd "$SCRIPT_DIR/.."                           # repo root

clang -O2 -Wall -Wextra -fPIC -bundle \
    goodix/pam_goodix.c \
    -o pam_goodix.so \
    -lpam

codesign --force --sign - pam_goodix.so >/dev/null 2>&1 || true

echo "Build complete: ./pam_goodix.so"
