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
    "$ROOT/src/features/pvp/net/PvpDataHash.cpp" \
    -o /tmp/pvp_session_test -lz
g++ -std=c++17 -Wall -Wextra -O1 -pthread -I "$ROOT/src" \
    "$ROOT/pvp/tests/organiser_test.cpp" \
    "$ROOT/src/features/pvp/PvpOrganiser.cpp" \
    "$ROOT/src/features/pvp/PvpSession.cpp" \
    "$ROOT/src/features/pvp/net/PvpProtocol.cpp" \
    "$ROOT/src/features/pvp/net/PvpTransport.cpp" \
    "$ROOT/src/features/pvp/net/PvpDataHash.cpp" \
    -o /tmp/pvp_organiser_test -lz
# Tests write scratch files to the current folder.
cd "$(mktemp -d)"
# The relay (pvp/relay/relay.py) for the relay tests, if Python is there.
if command -v python3 >/dev/null; then
    python3 "$ROOT/pvp/relay/relay.py" --port 27190 --bind 127.0.0.1 > relay.log 2>&1 &
    RELAY_PID=$!
    trap 'kill $RELAY_PID 2>/dev/null' EXIT
    sleep 0.5
    export PVP_TEST_RELAY=1
fi
/tmp/pvp_session_test
/tmp/pvp_organiser_test
