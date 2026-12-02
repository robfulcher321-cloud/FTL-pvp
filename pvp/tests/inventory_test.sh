#!/bin/bash
# Checks that every mechanic in the game data and in Hyperspace's source has a
# row in the inventory (pvp/tools/inventory.py): nothing unclassified, the
# script list in PvpCombat.cpp complete, every "skipped" / "host's roll"
# script backed by a LUA_RULES entry, no tag in use whose script only works
# for one ship number. Needs the unpacked Multiverse data:
#   pvp/tests/inventory_test.sh <.../data> [FTLGame.exe]
set -e
cd "$(dirname "$0")/../.."
[ -n "$1" ] || { echo "usage: $0 <unpacked Multiverse data folder> [FTLGame.exe]"; exit 2; }
python3 pvp/tools/inventory.py --mv "$1" ${2:+--exe "$2"} --check
