#!/bin/sh
# Build and run the host tests with AddressSanitizer + UndefinedBehaviorSanitizer.
# From Windows:  wsl sh tests/run_host_tests.sh      (run inside the color_organ folder)
# Needs g++ only. The arduinoFFT library is taken from the Arduino libraries folder.
set -e
cd "$(dirname "$0")/.."
# arduinoFFT source: $ARDUINOFFT_DIR, else the old side-by-side checkout, else arduino-cli's library folder.
FFT_DIR="${ARDUINOFFT_DIR:-../libraries/arduinoFFT/src}"
[ -f "$FFT_DIR/arduinoFFT.cpp" ] || FFT_DIR="$HOME/Arduino/libraries/arduinoFFT/src"
[ -f "$FFT_DIR/arduinoFFT.cpp" ] || { echo "arduinoFFT not found; set ARDUINOFFT_DIR" >&2; exit 1; }
OUT="${TMPDIR:-/tmp}/color_organ_host_tests"
SAN="-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer"
# Third-party library. gcc 12 (WSL) crashes compiling it with sanitizers on, so it is
# built plain there; gcc >= 13 (verified with 14.2 on Debian 13) handles it, and
# sanitizing the FFT too means an out-of-bounds read inside it fails the run as well.
GXX_MAJOR="$(g++ -dumpversion | cut -d. -f1)"
FFT_SAN=""
[ "${GXX_MAJOR:-0}" -ge 13 ] 2>/dev/null && FFT_SAN="$SAN"
g++ -std=c++17 -O2 -w $FFT_SAN -I "$FFT_DIR" -c "$FFT_DIR/arduinoFFT.cpp" -o "$OUT.fft.o"
# Our code: strict warnings.
g++ -std=c++17 -O1 -g -Wall -Wextra -Wshadow -Wconversion -Wno-sign-conversion $SAN \
    -isystem "$FFT_DIR" tests/host/test_main.cpp "$OUT.fft.o" -o "$OUT.bin"
# gcc 12's ASan intermittently dies at start-up (printing "DEADLYSIGNAL" forever)
# under high-entropy address randomisation, so run the binary with ASLR off, a
# hard time limit, and a cap on how much it can print. gcc 14 does not need the
# ASLR workaround (verified, 5 runs with ASLR on) but it is free, so it stays.
# The exit status must be the test binary's, not head's (a pipe would hide failures).
rc=0
timeout 120 setarch "$(uname -m)" -R "$OUT.bin" > "$OUT.log" 2>&1 || rc=$?   # under set -e a bare failure would exit before the log is printed
head -c 100000 "$OUT.log"
exit $rc
