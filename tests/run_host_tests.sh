#!/bin/sh
# Build and run the host tests with AddressSanitizer + UndefinedBehaviorSanitizer.
# From Windows:  wsl sh tests/run_host_tests.sh      (run inside the color_organ folder)
# Needs g++ only. The arduinoFFT library is taken from the Arduino libraries folder.
set -e
cd "$(dirname "$0")/.."
FFT_DIR="${ARDUINOFFT_DIR:-../libraries/arduinoFFT/src}"
OUT="${TMPDIR:-/tmp}/color_organ_host_tests"
SAN="-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer"
# Third-party library: built plain (gcc 12 crashes compiling it with sanitizers on).
g++ -std=c++17 -O2 -w -I "$FFT_DIR" -c "$FFT_DIR/arduinoFFT.cpp" -o "$OUT.fft.o"
# Our code: strict warnings.
g++ -std=c++17 -O1 -g -Wall -Wextra -Wshadow -Wconversion -Wno-sign-conversion $SAN \
    -isystem "$FFT_DIR" tests/host/test_main.cpp "$OUT.fft.o" -o "$OUT"
"$OUT"
