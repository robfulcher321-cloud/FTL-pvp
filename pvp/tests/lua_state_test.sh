#!/bin/bash
# Offline test of the Lua-state sync code in PvpCombat.cpp against a real Lua 5.3
# (needs liblua5.3-dev). Cuts the section out of the source so the tested code is
# the shipped code.
set -e
cd "$(dirname "$0")/../.."
OUT=${TMPDIR:-/tmp}/pvp_lua_test
mkdir -p "$OUT"
awk '/^    \/\/ -+ Lua state$/{on=1} /^    \/\/ -+ (ship state|Lua callbacks \(0\.10\))$/{on=0} on' src/features/pvp/PvpCombat.cpp > "$OUT/lua_state_section.inc"
[ -s "$OUT/lua_state_section.inc" ] || { echo "section not found in PvpCombat.cpp"; exit 1; }
g++ -std=c++11 -g -fsanitize=address,undefined -I/usr/include/lua5.3 -Isrc -I"$OUT" pvp/tests/lua_state_test.cpp src/features/pvp/net/PvpProtocol.cpp -o "$OUT/lua_state_test" -llua5.3-c++
"$OUT/lua_state_test"
