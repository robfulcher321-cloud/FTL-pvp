"""Talks to one copy of FTL through the PvP test interface (src/features/pvp/PvpTestApi.cpp).

One JSON object per line over TCP on 127.0.0.1. A copy that has the test
interface on writes pvp_test_api_<port>.json (port, pid, token, log tag) next
to FTLGame.exe; the token in it must be shown in the first request.
Python standard library only.
"""
import glob
import json
import os
import socket
import threading
import time


class GameError(Exception):
    """The game answered a request with ok=false, or could not be reached."""


class GameClient:
    def __init__(self, port, token, pid=None, tag="", host="127.0.0.1"):
        self.port, self.token, self.pid, self.tag, self.host = int(port), token, pid, tag, host
        self.sock = None
        self.buf = b""
        self.next_id = 1
        self.lock = threading.Lock()
        self.hello = None

    # ---- connection
    def connect(self, timeout=3.0):
        self.close()
        s = socket.create_connection((self.host, self.port), timeout=timeout)
        s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.sock, self.buf = s, b""
        self.hello = self._roundtrip({"cmd": "hello", "token": self.token}, timeout)
        if not self.hello.get("ok"):
            self.close()
            raise GameError("port %d refused the token: %s" % (self.port, self.hello.get("error")))
        self.tag = self.hello.get("tag") or self.tag
        return self.hello

    def close(self):
        if self.sock:
            try:
                self.sock.close()
            except OSError:
                pass
        self.sock = None

    def _roundtrip(self, obj, timeout):
        obj = dict(obj)
        obj["id"] = self.next_id
        self.next_id += 1
        self.sock.settimeout(timeout)
        self.sock.sendall((json.dumps(obj, separators=(",", ":")) + "\n").encode("utf-8"))
        deadline = time.time() + timeout
        while True:
            nl = self.buf.find(b"\n")
            if nl >= 0:
                line, self.buf = self.buf[:nl], self.buf[nl + 1:]
                if not line.strip():
                    continue
                ans = json.loads(line.decode("utf-8", "replace"))
                if ans.get("id") in (obj["id"], None):
                    return ans
                continue  # an answer to a request we gave up on
            left = deadline - time.time()
            if left <= 0:
                raise socket.timeout("no answer within %.1f s" % timeout)
            self.sock.settimeout(left)
            chunk = self.sock.recv(1 << 16)
            if not chunk:
                raise ConnectionError("the game closed the connection")
            self.buf += chunk

    def request(self, cmd, timeout=10.0, check=True, **args):
        """Send one request; returns the answer (a dict). Raises GameError when ok is false and check is set."""
        with self.lock:
            last = None
            for attempt in (0, 1):
                try:
                    if self.sock is None:
                        self.connect()
                    msg = {"cmd": cmd}
                    msg.update({k: v for k, v in args.items() if v is not None})
                    ans = self._roundtrip(msg, timeout)
                    break
                except (OSError, ValueError, ConnectionError) as e:
                    self.close()
                    last = e
                    # A request that may have been performed is not sent twice.
                    if attempt == 1 or cmd not in ("hello", "info", "state", "log"):
                        raise GameError("copy on port %d: %s" % (self.port, e))
            else:
                raise GameError("copy on port %d: %s" % (self.port, last))
        if check and not ans.get("ok"):
            raise GameError(ans.get("error") or "request failed")
        return ans

    # ---- shorthands
    def info(self):
        return self.request("info")

    def state(self):
        return self.request("state", timeout=15.0)

    def act(self, action, **args):
        return self.request("act", action=action, **args)

    def console(self, command):
        return self.request("console", command=command)

    def lua(self, code):
        return self.request("lua", code=code)

    def log(self, **args):
        return self.request("log", **args)


def discover(ftl_dir):
    """Copies of FTL in this folder that say their test interface is on: [(file, info dict)], lowest port first."""
    found = []
    for path in glob.glob(os.path.join(ftl_dir, "pvp_test_api_*.json")):
        try:
            with open(path, "r", encoding="utf-8") as f:
                info = json.load(f)
            if int(info.get("port", 0)) > 0 and info.get("token"):
                found.append((path, info))
        except (OSError, ValueError):
            continue
    found.sort(key=lambda x: int(x[1]["port"]))
    return found


def connect_all(ftl_dir, timeout=2.0):
    """Connect to every copy found; files left by a copy that is gone are skipped."""
    clients = []
    for path, info in discover(ftl_dir):
        c = GameClient(info["port"], info["token"], info.get("pid"), info.get("tag", ""))
        try:
            c.connect(timeout)
            clients.append(c)
        except (OSError, GameError, ValueError):
            c.close()
    return clients
