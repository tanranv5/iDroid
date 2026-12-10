#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Builds the guest test programs (arm64e, iOS SDK) into build/guest.
set -e
cd "$(dirname "$0")/.."
mkdir -p build/guest
for src in tests/guest/*.c tests/guest/*.m; do
  [ -f "$src" ] || continue
  name=$(basename "${src%.*}")
  extra=
  case "$name" in
    surfaceport) extra="-framework CoreFoundation -framework IOSurface" ;;
    metaldev) extra="-framework Metal" ;;
    tone) extra="-framework AVFAudio" ;;
    surfacetiles) extra="-framework IOSurface" ;;
    atxwrite) extra="-framework CoreGraphics -framework ImageIO -framework IOSurface" ;;
    metaltri|metalsurf|metalblur|metalfetch)
      # Their shaders (metaltri's), compiled here and carried in the binary.
      mkdir -p build/guest-shaders
      xcrun -sdk iphoneos metal -mios-version-min=27.0 -c tests/guest/metaltri.metal -o build/guest-shaders/metaltri.air
      xcrun -sdk iphoneos metallib build/guest-shaders/metaltri.air -o build/guest-shaders/metaltri.metallib
      extra="-framework Metal -framework IOSurface -Wl,-sectcreate,__DATA,__metallib,build/guest-shaders/metaltri.metallib" ;;
  esac
  xcrun -sdk iphoneos clang -arch arm64e -miphoneos-version-min=27.0 -O1 -g \
    -fobjc-arc -framework Foundation -framework IOKit $extra -lsqlite3 "$src" -o "build/guest/$name"
done
ls build/guest
