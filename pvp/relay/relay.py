#!/usr/bin/env python3
"""FTL PvP relay: lets two players reach each other without port forwarding.

Both copies of FTL connect OUT to this program (pvp_config.txt: mode=relay,
relay=<this server>[:port], room=<any name both players use>). The relay pairs
the two connections that name the same room and from then on copies bytes
between them. It never looks inside: the game's own handshake (versions, data
checksum) runs through it unchanged.

Protocol (text until paired):
    client -> relay   "FTLPVP1 <room>\n"
    relay  -> client  "WAIT\n"        you are first in the room
    relay  -> client  "PEER H\n"      paired; you were first: you host
                      "PEER G\n"      paired; you were second: you are the guest
                      "ERR <why>\n"   and the connection is closed
After PEER, raw bytes both ways.

Run it anywhere with a public address and Python 3.8+ (no packages needed):
    python3 relay.py                 # port 27016
    python3 relay.py --port 443
A fight needs about 6 kB/s; any free-tier or home server will do.
"""
import argparse
import asyncio
import time

HELLO_TIMEOUT = 10      # seconds to send the hello line
WAIT_TIMEOUT = 3600     # a lone player is dropped after an hour
MAX_ROOMS = 500

waiting = {}            # room -> (reader, writer)
ARGS_DELAY = False


def log(*a):
    print(time.strftime("%Y-%m-%d %H:%M:%S"), *a, flush=True)


# Testing only: hold every chunk back for DELAY_MS plus up to JITTER_MS (a
# different amount for every chunk, order kept, as a slow uneven line does).
# Set with --delay-ms / --jitter-ms, or - for the test harness, which starts
# the relay with fixed arguments - by a file relay_test_delay.txt next to this
# program holding "<delay ms> <jitter ms>" (read when two players are paired).
DELAY_MS = 0
JITTER_MS = 0


def read_delay_file():
    global DELAY_MS, JITTER_MS
    import os
    try:
        with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "relay_test_delay.txt")) as f:
            parts = f.read().split()
        DELAY_MS, JITTER_MS = max(0, int(parts[0])), max(0, int(parts[1])) if len(parts) > 1 else 0
        log("test delay from relay_test_delay.txt:", DELAY_MS, "ms +", JITTER_MS, "ms jitter, each way")
    except (OSError, ValueError, IndexError):
        pass


async def pump(reader, writer):
    import random
    queue = asyncio.Queue()

    async def sender():
        while True:
            due, data = await queue.get()
            if data is None:
                break
            wait = due - time.monotonic()
            if wait > 0:
                await asyncio.sleep(wait)
            writer.write(data)
            await writer.drain()

    send_task = asyncio.ensure_future(sender()) if (DELAY_MS or JITTER_MS) else None
    try:
        while True:
            data = await reader.read(65536)
            if not data:
                break
            if send_task is None:
                writer.write(data)
                await writer.drain()
            else:
                queue.put_nowait((time.monotonic() + (DELAY_MS + random.uniform(0, JITTER_MS)) / 1000.0, data))
    except (ConnectionError, asyncio.CancelledError, OSError):
        pass
    finally:
        if send_task is not None:
            send_task.cancel()
        try:
            writer.close()
        except Exception:
            pass


def nodelay(writer):
    import socket
    sock = writer.get_extra_info("socket")
    if sock is not None:
        try:
            sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        except OSError:
            pass


async def handle(reader, writer):
    peer = writer.get_extra_info("peername")
    nodelay(writer)
    try:
        line = await asyncio.wait_for(reader.readline(), HELLO_TIMEOUT)
    except (asyncio.TimeoutError, ConnectionError, OSError, ValueError):
        writer.close()
        return
    parts = line.decode("ascii", "replace").split()
    if len(parts) != 2 or parts[0] != "FTLPVP1" or not (1 <= len(parts[1]) <= 64):
        try:
            writer.write(b"ERR this is an FTL PvP relay; send 'FTLPVP1 <room>'\n")
            await writer.drain()
        except (ConnectionError, OSError):
            pass
        writer.close()
        return
    room = parts[1]

    other = waiting.pop(room, None)
    if other is not None and other[1].is_closing():
        other = None
    if other is None:
        if len(waiting) >= MAX_ROOMS:
            writer.write(b"ERR the relay is full\n")
            await writer.drain()
            writer.close()
            return
        waiting[room] = (reader, writer)
        log("room", repr(room), "opened by", peer)
        try:
            writer.write(b"WAIT\n")
            await writer.drain()
        except (ConnectionError, OSError):
            waiting.pop(room, None)
            return
        # Stay until paired (the pairing task then owns this connection) or gone.
        start = time.time()
        while waiting.get(room, (None, None))[1] is writer:
            if writer.is_closing() or time.time() - start > WAIT_TIMEOUT or reader.at_eof():
                waiting.pop(room, None)
                writer.close()
                log("room", repr(room), "closed (nobody joined)")
                return
            await asyncio.sleep(0.5)
        return

    r1, w1 = other
    if not ARGS_DELAY:
        read_delay_file()
    log("room", repr(room), "paired:", w1.get_extra_info("peername"), "<->", peer)
    try:
        w1.write(b"PEER H\n")
        writer.write(b"PEER G\n")
        await w1.drain()
        await writer.drain()
    except (ConnectionError, OSError):
        w1.close()
        writer.close()
        return
    a = asyncio.ensure_future(pump(r1, writer))
    b = asyncio.ensure_future(pump(reader, w1))
    await asyncio.wait([a, b], return_when=asyncio.FIRST_COMPLETED)
    for t in (a, b):
        t.cancel()
    for w in (w1, writer):
        try:
            w.close()
        except Exception:
            pass
    log("room", repr(room), "finished")


async def main():
    ap = argparse.ArgumentParser(description="FTL PvP relay")
    ap.add_argument("--port", type=int, default=27016)
    ap.add_argument("--bind", default="0.0.0.0")
    ap.add_argument("--delay-ms", type=int, default=0, help="testing: hold every chunk back this long, each way")
    ap.add_argument("--jitter-ms", type=int, default=0, help="testing: plus up to this much, different for every chunk")
    args = ap.parse_args()
    global DELAY_MS, JITTER_MS, ARGS_DELAY
    DELAY_MS, JITTER_MS = max(0, args.delay_ms), max(0, args.jitter_ms)
    ARGS_DELAY = bool(DELAY_MS or JITTER_MS)
    server = await asyncio.start_server(handle, args.bind, args.port)
    log("FTL PvP relay listening on", args.bind, "port", args.port)
    async with server:
        await server.serve_forever()


if __name__ == "__main__":
    try:
        asyncio.run(main())
    except KeyboardInterrupt:
        pass
