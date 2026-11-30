#!/bin/bash
# Builds and runs the PvP networking tests without the game.
# Linux/WSL: ./pvp/tests/run.sh
set -e
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
g++ -std=c++17 -Wall -Wextra -O1 -pthread -I "$ROOT/src" \
    "$ROOT/pvp/tests/session_test.cpp" \
    "$ROOT/src/features/pvp/PvpSession.cpp" \
    "$ROOT/src/features/pvp/net/PvpProtocol.cpp" \
    "$ROOT/src/features/pvp/net/PvpTransport.cpp" \
    -o /tmp/pvp_session_test
# Tests write scratch files to the current folder.
cd "$(mktemp -d)"
/tmp/pvp_session_test
