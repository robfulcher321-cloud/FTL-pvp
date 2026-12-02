#!/usr/bin/env python3
"""Drives testapi_test (the shipped socket + JSON code) over a real TCP connection."""
import json, socket, subprocess, sys, time

exe, port, token = sys.argv[1], int(sys.argv[2]), "s3cret-token"
fails = 0
def check(cond, what):
    global fails
    print(("ok   " if cond else "FAIL ") + what)
    if not cond: fails += 1

import atexit
proc = subprocess.Popen([exe, str(port), token, "30"], stdout=subprocess.PIPE, text=True)
atexit.register(lambda: [p.kill() for p in (proc, proc2) if p.poll() is None])
first = proc.stdout.readline().strip()
check(first == "listening %d" % port, "server listens on the first port (%s)" % first)
# A second copy with the same config takes the next port.
proc2 = None
proc2 = subprocess.Popen([exe, str(port), token, "30"], stdout=subprocess.PIPE, text=True)
second = proc2.stdout.readline().strip()
check(second == "listening %d" % (port + 1), "second copy takes the next port (%s)" % second)

def conn(p=port):
    s = socket.create_connection(("127.0.0.1", p), timeout=3)
    return s, s.makefile("rwb")
def ask(f, obj):
    f.write((json.dumps(obj) + "\n").encode()); f.flush()
    line = f.readline()
    return json.loads(line) if line else None

# not reachable from another address: bound to loopback only
s = socket.socket(); s.settimeout(1)
other = None
try:
    probe = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); probe.connect(("10.255.255.255", 1)); other = probe.getsockname()[0]; probe.close()
except OSError:
    pass
if other and not other.startswith("127."):
    try:
        s.connect((other, port)); reachable = True
    except OSError:
        reachable = False
    check(not reachable, "not reachable on this machine's network address %s" % other)
else:
    print("skip  no second network address to try")
s.close()

s, f = conn()
check(ask(f, {"id": 1, "cmd": "echo", "text": "x"}) == {"id": 1, "ok": False, "error": "say hello first"}, "a request before hello is refused")
check(f.readline() == b"", "... and the connection is closed")
s, f = conn()
check(ask(f, {"id": 1, "cmd": "hello", "token": "wrong"})["ok"] is False and f.readline() == b"", "a wrong token is refused and the connection closed")
s, f = conn()
f.write(b"POST / HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: text/plain\r\n\r\n{\"cmd\":\"hello\",\"token\":\"" + token.encode() + b"\"}\n"); f.flush()
a = json.loads(f.readline())
check(a["ok"] is False and f.readline() == b"", "an HTTP request (a web page's fetch) is dropped at its first line, the JSON in its body is never read")
s, f = conn()
a = ask(f, {"id": 5, "cmd": "hello", "token": token})
check(a["ok"] is True and a["id"] == 5, "hello with the token is accepted")
check(ask(f, {"id": 6, "cmd": "echo", "text": "héllo \"q\" \\ \n end"})["text"] == "héllo \"q\" \\ \n end", "text survives the round trip")
f.write(b'{"id":7,"cmd":"echo","text":"a"}\r\n{"id":8,"cmd":"echo","text":"b"}\n\n'); f.flush()
check(json.loads(f.readline())["id"] == 7 and json.loads(f.readline())["id"] == 8, "two requests in one packet (and a CRLF, and an empty line) give two answers in order")
big = ask(f, {"id": 9, "cmd": "big", "n": 3000000})
check(len(big["text"]) == 3000000, "a 3 MB answer arrives whole")
# a request split over several packets
part = json.dumps({"id": 10, "cmd": "echo", "text": "split"}).encode()
f.write(part[:9]); f.flush(); time.sleep(0.05); f.write(part[9:] + b"\n"); f.flush()
check(json.loads(f.readline())["text"] == "split", "a request split over two packets is put together")
s2, f2 = conn()
check(ask(f2, {"id": 1, "cmd": "hello", "token": token})["clients"] == 2, "a second client at the same time")
try:
    f.write(b"x" * (1 << 20) + b"y" * 70000); f.flush()
except OSError:
    pass
try:
    a = f.readline()
    closed = b"line too long" in a and f.readline() == b""
except OSError:
    closed = True  # (closed while we were still sending: the reason doesn't always get through)
check(closed, "a line over 1 MB is refused and the connection closed")
check(ask(f2, {"id": 2, "cmd": "echo", "text": "still"})["text"] == "still", "... the other client is not affected")
s3, f3 = conn(port + 1)
check(ask(f3, {"id": 1, "cmd": "hello", "token": token})["ok"], "the second copy answers on its own port")
ask(f3, {"id": 2, "cmd": "stop"}); ask(f2, {"id": 3, "cmd": "stop"})
for p in (proc, proc2):
    try:
        p.wait(5)
    except subprocess.TimeoutExpired:
        p.kill()
print("%d failed" % fails)
sys.exit(1 if fails else 0)
