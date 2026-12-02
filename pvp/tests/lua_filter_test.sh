#!/bin/bash
# Offline test of the "Lua callbacks" part of PvpCombat.cpp (which script
# callbacks run on the host / the guest in a PvP fight, and the guest rolling
# what the host rolled) against a real Lua 5.3 and, if they are there, the
# real Multiverse scripts' names. Cuts the section out of the source so the
# tested code is the shipped code. Needs liblua5.3-dev.
set -e
cd "$(dirname "$0")/../.."
OUT=${TMPDIR:-/tmp}/pvp_lua_filter_test
mkdir -p "$OUT"
awk '/^    \/\/ -+ Lua callbacks \(0\.10\)$/{on=1} /^    \/\/ -+ ship state$/{on=0} on' src/features/pvp/PvpCombat.cpp > "$OUT/lua_filter_section.inc"
[ -s "$OUT/lua_filter_section.inc" ] || { echo "section not found in PvpCombat.cpp"; exit 1; }
g++ -std=c++11 -g -fsanitize=address,undefined -I/usr/include/lua5.3 -Isrc -Ilua -I"$OUT" pvp/tests/lua_filter_test.cpp -o "$OUT/lua_filter_test" -llua5.3-c++
"$OUT/lua_filter_test" "$@"
