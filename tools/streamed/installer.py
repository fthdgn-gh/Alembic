#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Plays the console's installer against a streamed install on a PC engine.

Start the engine with ALEMBIC_FAKE_INSTALLER=external, queue an install of an
image or game folder, and run this once the job says "Installing": it reads
the package the way the console's installer did in job 284 (NOTES
2026-12-03): header probes, then 18 MiB ranges with up to 13 in flight, and
one response near the end broken off after 4 MiB and its rest asked for
again a second later (--skip-every N also leaves ranges out).

It reports the longest wait for a response's first and last byte: the
console's installer gives up on a range after about 30 s.

    tools/streamed/installer.py [--engine http://127.0.0.1:5940] [--inflight 13]
"""
import argparse
import http.client
import json
import sys
import threading
import time
import urllib.request

RANGE = 18 << 20


def latest_source(engine):
    with urllib.request.urlopen(engine + "/api/pkg-sources", timeout=30) as r:
        d = json.load(r)
    sources = d if isinstance(d, list) else d.get("sources", d)
    if not sources:
        sys.exit("no package is being served")
    s = sources[-1]
    return s["token"], s["size"]


class Reader:
    def __init__(self, host, port, path):
        self.host, self.port, self.path = host, port, path
        self.lock = threading.Lock()
        self.first_waits, self.total_waits, self.errors = [], [], []

    def get(self, start, end, cut_after=None):
        """Reads [start, end]; with cut_after, closes the connection after that many bytes."""
        t0 = time.monotonic()
        conn = http.client.HTTPConnection(self.host, self.port, timeout=120)
        try:
            conn.request("GET", self.path, headers={"Range": f"bytes={start}-{end}"})
            resp = conn.getresponse()
            first = None
            got = 0
            while True:
                want = 1 << 20
                if cut_after is not None:
                    want = min(want, cut_after - got)
                    if want <= 0:  # breaks off: what the server sent past this is lost
                        resp.close()
                        conn.close()
                        break
                chunk = resp.read(want)
                if first is None:
                    first = time.monotonic() - t0
                if not chunk:
                    break
                got += len(chunk)
            ok = resp.status == 206 and (cut_after is not None or got == end - start + 1)
            with self.lock:
                self.first_waits.append(first or 0.0)
                self.total_waits.append(time.monotonic() - t0)
                if not ok:
                    self.errors.append(f"{start}-{end}: status {resp.status}, {got} bytes")
            return got
        except Exception as e:  # noqa: BLE001 - reported, not raised
            with self.lock:
                self.errors.append(f"{start}-{end}: {e}")
            return 0
        finally:
            conn.close()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--engine", default="http://127.0.0.1:5940")
    ap.add_argument("--inflight", type=int, default=13)
    ap.add_argument("--skip-every", type=int, default=0,
                    help="leave out every Nth range (0: none; with any, the job waits for them and ends after 10 min)")
    args = ap.parse_args()

    token, size = latest_source(args.engine)
    host, port = args.engine.split("//")[1].split(":")
    reader = Reader(host, int(port), f"/pkg-source/{token}.pkg")
    print(f"reading {size} bytes as the installer does, {args.inflight} ranges in flight", flush=True)

    for _ in range(6):  # header probes taking turns with one near the end
        reader.get(0, 65535)
        reader.get(size - (2 << 20), size - (2 << 20) + 65535)

    ranges = [(a, min(size, a + RANGE) - 1) for a in range(0, size, RANGE)]
    if args.skip_every:
        ranges = [r for i, r in enumerate(ranges) if i % args.skip_every != args.skip_every - 1]
    cut_index = int(len(ranges) * 0.993)  # near the end, where the console's broke off

    sem = threading.Semaphore(args.inflight)
    threads = []
    t_start = time.monotonic()
    last_report = t_start

    def one(i, a, b):
        try:
            if i == cut_index:
                got = reader.get(a, b, cut_after=4 << 20)
                time.sleep(1.0)  # the console came back within a second
                reader.get(a + got, b)
            else:
                reader.get(a, b)
        finally:
            sem.release()

    for i, (a, b) in enumerate(ranges):
        sem.acquire()
        t = threading.Thread(target=one, args=(i, a, b), daemon=True)
        t.start()
        threads.append(t)
        now = time.monotonic()
        if now - last_report > 30:
            last_report = now
            print(f"{now - t_start:6.0f} s: {a / 1e9:7.2f} GB, longest first-byte wait so far "
                  f"{max(reader.first_waits, default=0):.1f} s", flush=True)
    for t in threads:
        t.join()

    took = time.monotonic() - t_start
    print(f"done in {took:.0f} s ({size / 1e6 / took:.0f} MB/s), {len(ranges)} ranges")
    print(f"longest wait for a first byte {max(reader.first_waits):.1f} s, "
          f"for a whole response {max(reader.total_waits):.1f} s")
    for e in reader.errors[:10]:
        print("error:", e)
    sys.exit(1 if reader.errors or max(reader.first_waits) > 20 else 0)


if __name__ == "__main__":
    main()
