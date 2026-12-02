#!/bin/bash
# The test interface (src/features/pvp/PvpTestApi.cpp, pvp/mcp), without the game:
#   1. its JSON parser / writer and its socket code (the shipped files), over real TCP;
#   2. the config switch: off unless test_api=1 AND test_api_port= are both there;
#   3. nothing that ships to players turns it on;
#   4. the MCP server, its compare logic and its scenarios against a fake pair of games.
# Linux / WSL: ./pvp/tests/testapi_test.sh
set -e
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
OUT="$(mktemp -d)"
g++ -std=c++11 -Wall -Wextra -g -fsanitize=address,undefined -I "$ROOT/src" \
    "$ROOT/pvp/tests/testapi_test.cpp" \
    "$ROOT/src/features/pvp/net/PvpTestServer.cpp" \
    "$ROOT/src/features/pvp/PvpSession.cpp" \
    "$ROOT/src/features/pvp/net/PvpProtocol.cpp" \
    "$ROOT/src/features/pvp/net/PvpTransport.cpp" \
    "$ROOT/src/features/pvp/net/PvpDataHash.cpp" \
    -o "$OUT/testapi_test" -lz -pthread
echo "== 1. JSON and sockets"
"$OUT/testapi_test" --json
python3 "$ROOT/pvp/tests/testapi_test.py" "$OUT/testapi_test" 27480

echo "== 2. the config switch"
cfg() { printf "$1" > "$OUT/c.txt"; "$OUT/testapi_test" --config "$OUT/c.txt"; }
expect() { if [ "$1" = "$2" ]; then echo "ok   $3"; else echo "FAIL $3: got '$1', wanted '$2'"; exit 1; fi; }
on() { case "$1" in "test_api=1 port=$2 "*) echo 1;; *) echo 0;; esac; }
expect "$(cfg 'mode=auto\n')" "test_api=0 port=0 mode=1 problem=" "no lines: off"
expect "$(cfg 'mode=auto\ntest_api=1\n')" "test_api=1 port=0 mode=1 problem=" "test_api=1 without a port: no port (PvpTestApiStart needs both)"
expect "$(cfg 'mode=auto\ntest_api_port=27100\n')" "test_api=0 port=27100 mode=1 problem=" "a port without test_api=1: stays off"
expect "$(cfg 'mode=auto\ntest_api=1\ntest_api_port=27100\n')" "test_api=1 port=27100 mode=1 problem=" "both lines: on"
expect "$(cfg 'mode=auto\ntest_api=0\ntest_api_port=27100\n')" "test_api=0 port=27100 mode=1 problem=" "test_api=0: off"
expect "$(cfg 'test_api=1\ntest_api_port=80\n' | cut -d' ' -f1-2)" "test_api=1 port=0" "a low port is refused"
grep -q 'if (!cfg.testApi || cfg.testApiPort == 0) return;' "$ROOT/src/features/pvp/PvpTestApi.cpp" && echo "ok   PvpTestApiStart returns unless both are set"
grep -q 'htonl(INADDR_LOOPBACK)' "$ROOT/src/features/pvp/net/PvpTestServer.cpp" && ! grep -q 'INADDR_ANY' "$ROOT/src/features/pvp/net/PvpTestServer.cpp" && echo "ok   the server binds 127.0.0.1 and nothing else"

echo "== 3. nothing that ships to players turns it on"
# The example config becomes a player's pvp_config.txt (installer, stable release zip).
for f in "$ROOT/pvp/pvp_config.example.txt" "$ROOT/pvp/installer/pvp_install.ps1" "$ROOT/pvp/installer/Install FTL PvP.bat" \
         "$ROOT/pvp/release/pvp_publish_stable.ps1" "$ROOT/pvp/release/pvp_common.ps1" "$ROOT/pvp/launcher/FTL PvP.bat"; do
    if grep -qi 'test_api' "$f" && ! grep -qi 'test_api' "$f.allow" 2>/dev/null; then
        # The publish script and the installer may only name it to REFUSE / REMOVE it.
        if grep -i 'test_api' "$f" | grep -vqi 'refus\|remov\|strip\|never\|must not\|-notmatch\|Where-Object'; then echo "FAIL $f mentions test_api"; exit 1; fi
    fi
    echo "ok   $(basename "$f") does not turn the test interface on"
done

# The launcher: only the two-copies test launch may add the lines; every other launch removes them.
L="$ROOT/pvp/launcher/pvp_launcher.ps1"
grep -q "if (\$TwoCopies -and \$TestApi) { \$kept += 'test_api=1'" "$L" && [ "$(grep -c "+= 'test_api" "$L")" = 1 ] && echo "ok   the launcher adds the lines only with -TwoCopies -TestApi" || { echo "FAIL launcher adds test_api somewhere else"; exit 1; }
grep -q "notmatch '^\\\\s\*test_api" "$L" && echo "ok   ... and takes them out on every other launch" || { echo "FAIL launcher does not strip test_api"; exit 1; }
! grep -qi 'TestApi' "$ROOT/pvp/launcher/FTL PvP.bat" && grep -q -- '-TestApi' "$ROOT/pvp/launcher/FTL PvP - test 2 copies.bat" && echo "ok   only the two-copies test batch file asks for it" || { echo "FAIL batch files"; exit 1; }
! grep -q 'test 2 copies' "$ROOT/pvp/installer/pvp_install.ps1" "$ROOT/pvp/release/pvp_publish_stable.ps1" && echo "ok   the two-copies batch file is not part of the installer" || { echo "FAIL the installer ships the test batch file"; exit 1; }

echo "== 4. MCP server, compare, scenarios (fake games)"
python3 "$ROOT/pvp/mcp/tests/run_tests.py"
echo "ALL TEST INTERFACE TESTS PASSED"
