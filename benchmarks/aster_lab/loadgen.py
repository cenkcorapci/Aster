"""Load generator for HTTP and for Cassandra's CQL protocol. Standard library only: runs in a bare python image.

Usage: python loadgen.py SPEC.json   (writes the summary to SPEC.json.out)

Spec keys:
  host, port     server address
  protocol       http (default) or cql: a request is then one or more frames of
                 the native protocol v4, sent at once and answered in any order
  requests       file of length-prefixed (u32 little-endian) raw requests
  concurrency    worker processes, one connection each
  mode           once   - send every request exactly once
                 closed - cycle through requests for `seconds`, one in flight
                          per worker
                 open   - `rate` arrivals/s on a fixed schedule; latency counts
                          from the scheduled arrival, so queueing is included
  seconds, rate  see above
  capture        keep response bodies, in request order (mode once)
  times          return the start of every good request, in seconds
  ok_body        text that the start of every good answer contains

Connections are reused when the server allows it. A server that answers
"Connection: close" pays for its reconnects inside the measured latency.
"""

import json
import multiprocessing as mp
import socket
import struct
import sys
import time


def read_requests(path):
    with open(path, "rb") as f:
        data = f.read()
    out, pos = [], 0
    while pos < len(data):
        (n,) = struct.unpack_from("<I", data, pos)
        out.append(data[pos + 4 : pos + 4 + n])
        pos += 4 + n
    return out


class Conn:
    def __init__(self, host, port, timeout=1800.0):
        self.addr = (host, port)
        self.timeout = timeout
        self.sock = None
        self.opened = 0

    def close(self):
        if self.sock is not None:
            self.sock.close()
            self.sock = None

    def roundtrip(self, raw):
        """Returns (status, body)."""
        if self.sock is None:
            self.sock = socket.create_connection(self.addr, self.timeout)
            self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            self.opened += 1
        self.sock.sendall(raw)
        buf = b""
        while True:
            end = buf.find(b"\r\n\r\n")
            if end >= 0:
                break
            chunk = self.sock.recv(65536)
            if not chunk:
                raise ConnectionError("closed before response headers")
            buf += chunk
        head = buf[:end].lower()
        status = int(head[9:12])
        mark = head.find(b"content-length:")
        if mark < 0:
            raise ConnectionError("response without content-length")
        length = int(head[mark + 15 :].split(b"\r\n", 1)[0])
        body = buf[end + 4 :]
        while len(body) < length:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise ConnectionError("closed inside response body")
            body += chunk
        if b"connection: close" in head:
            self.close()
        return status, body


class CqlConn(Conn):
    STARTUP = (b"\x04\x00\x00\x00\x01\x00\x00\x00\x16"
               b"\x00\x01\x00\x0bCQL_VERSION\x00\x053.0.0")

    def _read(self, n):
        while len(self.buf) < n:
            chunk = self.sock.recv(1 << 20)
            if not chunk:
                raise ConnectionError("closed inside a frame")
            self.buf += chunk
        out, self.buf = self.buf[:n], self.buf[n:]
        return out

    def _frame(self):
        head = self._read(9)
        return head[4], self._read(int.from_bytes(head[5:9], "big"))

    def roundtrip(self, raw):
        """Returns (status, body of the last answer)."""
        if self.sock is None:
            self.sock = socket.create_connection(self.addr, self.timeout)
            self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            self.opened += 1
            self.buf = b""
            self.sock.sendall(self.STARTUP)
            opcode, body = self._frame()
            if opcode != 2:  # READY
                raise ConnectionError(f"startup refused: {body!r}")
        frames, pos = 0, 0
        while pos < len(raw):
            pos += 9 + int.from_bytes(raw[pos + 5 : pos + 9], "big")
            frames += 1
        self.sock.sendall(raw)
        status, answer = 200, b""
        for _ in range(frames):
            opcode, body = self._frame()
            if opcode == 0:  # ERROR
                status, answer = 500, body
            elif status == 200:
                answer = body
        return status, answer


def worker(idx, spec, requests, barrier, queue):
    n, c = len(requests), spec["concurrency"]
    mode, capture = spec["mode"], spec.get("capture", False)
    ok_body = spec.get("ok_body", "").encode()
    cql = spec.get("protocol") == "cql"
    conn = (CqlConn if cql else Conn)(spec["host"], spec["port"])
    lat, at, errors, bodies = [], [], 0, {}
    clock = time.perf_counter

    def send(i, t0):
        nonlocal errors
        try:
            status, body = conn.roundtrip(requests[i])
        except (OSError, ValueError) as e:
            conn.close()
            errors += 1
            bodies.setdefault("error", repr(e))
            return
        lat.append(clock() - t0)
        if status >= 300 or ok_body not in body[:100]:
            errors += 1
            lat.pop()
            bodies.setdefault("error", body[:200].decode("utf-8", "replace"))
            return
        at.append(t0)
        if capture:
            bodies[i] = body.decode("latin-1" if cql else "utf-8")

    barrier.wait()
    start = clock()
    if mode == "once":
        for i in range(idx, n, c):
            send(i, clock())
    elif mode == "closed":
        stop, i = start + spec["seconds"], idx
        while clock() < stop:
            send(i % n, clock())
            i += c
    else:
        gap = 1.0 / spec["rate"]
        k = idx
        while k * gap < spec["seconds"]:
            due = start + k * gap
            wait = due - clock()
            if wait > 0:
                time.sleep(wait)
            send(k % n, due)
            k += c
    conn.close()
    queue.put((idx, start, clock(), lat, errors, conn.opened, bodies, at))


def run(spec):
    requests = read_requests(spec["requests"])
    ctx = mp.get_context("fork")
    c = spec["concurrency"] = min(spec["concurrency"], max(1, len(requests)))
    barrier, queue = ctx.Barrier(c), ctx.Queue()
    procs = [
        ctx.Process(target=worker, args=(i, spec, requests, barrier, queue))
        for i in range(c)
    ]
    for p in procs:
        p.start()
    parts = [queue.get() for _ in procs]
    for p in procs:
        p.join()
    bodies, first_error = {}, None
    for part in parts:
        first_error = first_error or part[6].pop("error", None)
        bodies.update(part[6])
    # perf_counter is system-wide on Linux and macOS, so it compares across
    # the forked workers.
    out = {
        "seconds": max(p[2] for p in parts) - min(p[1] for p in parts),
        "latencies_ms": [round(x * 1e3, 4) for p in parts for x in p[3]],
        "errors": sum(p[4] for p in parts),
        "first_error": first_error,
        "connections": sum(p[5] for p in parts),
    }
    if spec.get("times"):
        first = min(p[1] for p in parts)
        out["times_s"] = [round(t - first, 3) for p in parts for t in p[7]]
    if spec.get("capture"):
        out["bodies"] = [bodies.get(i) for i in range(len(requests))]
    return out


if __name__ == "__main__":
    with open(sys.argv[1]) as f:
        result = run(json.load(f))
    with open(sys.argv[1] + ".out", "w") as f:
        json.dump(result, f)
