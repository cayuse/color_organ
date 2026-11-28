#!/bin/sh
# Test + build the color organ firmware (Linux/macOS twin of build.ps1). Run from anywhere:
#     sh tools/build.sh              # host tests, then compile
#     sh tools/build.sh --skip-tests # compile only
#
# Needs: g++ (host tests, ASan+UBSan), arduino-cli with esp32:esp32@4.0.0,
#        "Adafruit NeoPixel" 1.15.6 and "arduinoFFT" 2.0.4 installed.
#
# Output: build/v2/color_organ.ino.bin  (upload this one at http://<device>/update)
# Logs:   build/host_tests.log, build/compile.log  (not inside build/v2: arduino-cli may recreate it)
# The script fails on warnings in our own files and if the image would not fit
# the OTA partition already on the device (the partition table cannot be
# changed over the air).
set -u
root="$(cd "$(dirname "$0")/.." && pwd)"
fqbn='esp32:esp32:esp32c3'             # ESP32C3 Dev Module, default 4MB partition scheme
ota_partition_bytes=1310720            # app0/app1 size in the "default" scheme
min_headroom_bytes=32768
out="$root/build/v2"
logs="$root/build"
skip_tests=0
[ "${1:-}" = "--skip-tests" ] || [ "${1:-}" = "-SkipTests" ] && skip_tests=1

die() { printf '%s\n' "$*" >&2; exit 1; }

command -v arduino-cli >/dev/null 2>&1 || die 'arduino-cli not found (install it into ~/.local/bin).'
mkdir -p "$out" "$logs"

if [ "$skip_tests" -eq 0 ]; then
    echo '== host tests (g++, ASan/UBSan) =='
    # Library location: arduino-cli's user dir, unless the caller already set it.
    if [ -z "${ARDUINOFFT_DIR:-}" ]; then
        user_dir="$(arduino-cli config get directories.user 2>/dev/null)"
        [ -n "$user_dir" ] && ARDUINOFFT_DIR="$user_dir/libraries/arduinoFFT/src" && export ARDUINOFFT_DIR
    fi
    # Always a hard time limit and a file, never an unbounded stream to the terminal.
    timeout 300 sh "$root/tests/run_host_tests.sh" > "$logs/host_tests.log" 2>&1
    rc=$?
    tail -n 25 "$logs/host_tests.log"
    [ "$rc" -eq 0 ] || die "Host tests failed (exit $rc, log: $logs/host_tests.log) - not building."
fi

echo '== firmware build =='
arduino-cli compile --fqbn "$fqbn" --warnings all --build-path "$out" "$root" > "$logs/compile.log" 2>&1
rc=$?
if [ "$rc" -ne 0 ]; then tail -n 40 "$logs/compile.log"; die 'Compile failed.'; fi

# Warnings in our own files are treated as errors; library/core noise is ignored.
ours="$(grep -F 'warning:' "$logs/compile.log" | grep -F "$root/" || true)"
if [ -n "$ours" ]; then printf '%s\n' "$ours"; die 'Compiler warnings in sketch files - fix them.'; fi

bin="$out/color_organ.ino.bin"
[ -f "$bin" ] || die "No image produced at $bin"
size=$(wc -c < "$bin")
free=$((ota_partition_bytes - size))
pct=$((size * 100 / ota_partition_bytes))
echo "$bin  $size bytes  ($pct% of OTA partition, $free bytes free)"
[ "$free" -ge "$min_headroom_bytes" ] || die "Only $free bytes of OTA headroom left - trim the firmware before shipping."
grep -E 'Sketch uses|Global variables' "$logs/compile.log" || true
echo OK
