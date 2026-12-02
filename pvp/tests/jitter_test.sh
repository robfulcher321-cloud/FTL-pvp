#!/bin/bash
# Offline test of the guest's jitter buffer: cuts the section out of
# PvpCombat.cpp so the tested code is the shipped code.
set -e
cd "$(dirname "$0")/../.."
OUT=${TMPDIR:-/tmp}/pvp_jitter_test
mkdir -p "$OUT"
awk '/^    struct Arrival \{/{on=1} /^    std::vector<uint8_t> g_guestLastBody;/{on=0} on' src/features/pvp/PvpCombat.cpp > "$OUT/jitter_section.inc"
[ -s "$OUT/jitter_section.inc" ] || { echo "section not found in PvpCombat.cpp"; exit 1; }
g++ -std=c++11 -g -O1 -fsanitize=address,undefined -I"$OUT" pvp/tests/jitter_test.cpp -o "$OUT/jitter_test"
"$OUT/jitter_test"
