#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
set -eu
cd "$(dirname "$0")/.."
O=build/guest-dns
mkdir -p "$O"
if xcrun -sdk iphoneos --show-sdk-path >/dev/null 2>&1; then
  xcrun -sdk iphoneos clang -arch arm64e -miphoneos-version-min=27.0 -O1 -Wall -fblocks \
    guest/dns/idroid-dns.c -o "$O/idroid-dns"
else
  # Fallback for macOS CommandLineTools without an iOS SDK: link against a minimal libSystem.B stub.
  SDK="$(xcrun --show-sdk-path)"
  clang -target arm64e-apple-ios27.0 -isysroot "$SDK" -O1 -Wall -fblocks \
    -c guest/dns/idroid-dns.c -o "$O/idroid-dns.o"
  SYMS="$(nm -u "$O/idroid-dns.o" | awk '{print $NF}' | sort -u | paste -sd, -)"
  cat > "$O/libSystem.B.tbd" <<EOF
--- !tapi-tbd
tbd-version:     4
targets:         [ arm64-ios, arm64e-ios ]
install-name:    '/usr/lib/libSystem.B.dylib'
current-version: 1359.40.3
exports:
  - targets:     [ arm64-ios, arm64e-ios ]
    symbols:     [ $SYMS ]
...
EOF
  ld -arch arm64e -platform_version ios 27.0 27.2 -o "$O/idroid-dns" "$O/idroid-dns.o" "$O/libSystem.B.tbd"
fi
codesign -f -s - "$O/idroid-dns"
