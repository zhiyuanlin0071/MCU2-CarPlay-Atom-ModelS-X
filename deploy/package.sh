#!/usr/bin/env bash
# Packs build/ into dist/MCU2-CarPlay-<version>.tar.gz for a release. Contains no MFi credentials.
set -euo pipefail
cd "$(dirname "$0")/.."

VERSION="$(sed -nE 's/^project\(.* VERSION ([0-9.]+).*/\1/p' CMakeLists.txt)"
[ -n "$VERSION" ]
VERSION="$VERSION$(sed -nE 's/^set\(CARPLAY_VERSION_SUFFIX "([^"]*)"\).*/\1/p' CMakeLists.txt)"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
P="$WORK/MCU2-CarPlay"
mkdir -p "$P/bin" "$P/scripts" "$P/webapp" "$P/licenses"
strip -o "$P/bin/carplayd" build/carplayd
strip -o "$P/bin/carplay-shell" build/carplay-shell

# The car's own libraries are used, so a build made against others would not start there.
readelf -d "$P/bin/carplayd" | grep -q 'libavcodec\.so\.60\]' || { echo "ERROR: not built against FFmpeg 6" >&2; exit 1; }
readelf -d "$P/bin/carplayd" | grep -q 'libssl\.so\.3\]' || { echo "ERROR: not built against OpenSSL 3" >&2; exit 1; }
for limit in GLIBC_2.41 GLIBCXX_3.4.33; do
    newest="$(readelf -V "$P"/bin/* | grep -oE "${limit%%_*}_[0-9.]+" | sort -uV | tail -1)"
    [ "$(printf '%s\n' "$newest" "$limit" | sort -V | tail -1)" = "$limit" ] || {
        echo "ERROR: needs $newest, the car has $limit" >&2; exit 1; }
done

cp deploy/{start-carplay,stop-carplay,mount-webapp,collect-logs,send-feedback,carplay-watchdog}.sh deploy/bsa-kafel-overlay/bsa-dg-overlay.sh "$P/scripts/"
cp -r webapp/tesla.carplay* "$P/webapp/"
cp deploy/install.sh "$P/"
cp LICENSE NOTICE.md "$P/licenses/"
cp third_party/lwip/COPYING "$P/licenses/lwip-COPYING"
cp build-deps/webrtc-apm/licenses/* "$P/licenses/"
(cd "$P" && find bin scripts webapp -type f | LC_ALL=C sort | xargs sha256sum > SHA256SUMS)

mkdir -p dist
OUT="dist/MCU2-CarPlay-$VERSION.tar.gz"
tar -C "$WORK" --owner=0 --group=0 --numeric-owner -czf "$OUT" MCU2-CarPlay
echo "$OUT"
