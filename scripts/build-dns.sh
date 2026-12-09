#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
O=build/guest-dns
mkdir -p "$O"
xcrun -sdk iphoneos clang -arch arm64e -miphoneos-version-min=27.0 -O1 -Wall -fblocks \
  guest/dns/idroid-dns.c -o "$O/idroid-dns"
codesign -f -s - "$O/idroid-dns"
