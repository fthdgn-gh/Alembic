#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Reads the engine's GET /api/process (what a process's threads are doing)
# and prints it as tables; with two saved reports, what differs.
#   tools/probe/threads.py CONSOLE_IP [--title ID | --pid N | --list] [--sample MS] [--save FILE]
#   tools/probe/threads.py CONSOLE_IP --title ID --stacks [BYTES] [--save FILE]
#       a ptrace snapshot: every thread's system call and return addresses
#       (the process stops for a few ms)
#   tools/probe/threads.py REPORT.json                 the tables of a saved report
#   tools/probe/threads.py STUCK.json GOOD.json        thread names, files and objects
#                                                      only in one of them
# Reports carry the game's paths and title ID: keep them out of the repo.
import json, os, sys, urllib.parse, urllib.request
from collections import Counter


def fetch(ip, query, timeout):
    url = f"http://{ip}:5940/api/process?" + urllib.parse.urlencode(query)
    with urllib.request.urlopen(url, timeout=timeout) as r:
        return json.load(r)


def load(path):
    with open(path) as f:
        return json.load(f)


# System call names for the numbers seen: FreeBSD 11's below 532, Sony's
# from there (the PS4/PS5 table on psdevwiki). Hints, not checked one by one.
SYSCALLS = {3: "read", 4: "write", 5: "open", 6: "close", 29: "recvfrom", 30: "accept", 93: "select",
            98: "connect", 116: "gettimeofday", 133: "sendto", 209: "poll", 232: "clock_gettime",
            240: "nanosleep", 363: "kevent", 454: "_umtx_op", 532: "regmgr_call", 538: "evf_create",
            542: "evf_wait", 543: "evf_trywait", 544: "evf_set", 553: "osem_wait", 555: "osem_post",
            601: "mdbg_service", 622: "ipmimgr_call"}


def print_stacks(r):
    if "error" in r:
        print("error:", r["error"])
    print(f"stopped {r.get('stopped_ms')} ms, detached {r.get('detached')}")
    print(f"\nmodules ({len(r.get('modules', []))})")
    for m in r.get("modules", []):
        print(f"  {m['base']:>14}-{m['text_end']:<14} {m['name']}")
    threads = r.get("threads", [])
    print(f"\nthreads ({len(threads)})")
    for t in threads:
        sc = t.get("syscall")
        if sc:
            n = sc.get("number")
            what = f"syscall {n} {SYSCALLS.get(n, '?')}" + (" (restarting)" if sc.get("rewound") else
                                                             f" -> {'error' if sc.get('carry') else 'ok'} {sc.get('rax')}")
            what += "  args " + " ".join(sc.get("args", [])[:4])
        else:
            what = "running (not in a system call)"
        print(f"\n{t['tid']:>7} {t.get('name','')}\n        at {t.get('rip')}  {what}")
        for f in t.get("frames", []):
            print(f"          {f}")
        if t.get("error"):
            print("        error:", t["error"])


def print_list(report):
    for p in report.get("processes", []):
        print(f"{p['pid']:>6}  {p.get('title_id',''):<10} {p['state']:<6} {p.get('wmesg',''):<9} "
              f"{p.get('threads',0):>4}  {p['name']}")
    if "error" in report:
        print("error:", report["error"])


def print_report(r):
    p = r.get("process", {})
    print(f"pid {r.get('pid')}  {p.get('name','?')}  title {p.get('title_id','')}  state {p.get('state','?')}  "
          f"threads {p.get('threads','?')}  vsize {p.get('vsize_mb','?')} MB")
    print(f"kinfo_proc: {r.get('kinfo_proc_size')} bytes (SDK {r.get('sdk_kinfo_proc_size')})")
    for k in ("process_error", "threads_error"):
        if k in r:
            print(f"{k}: {r[k]}")
    threads = r.get("threads", [])
    print(f"\nthreads ({len(threads)}, sample {r.get('sample_ms')} ms): busiest first")
    print(f"{'tid':>7} {'state':<6} {'wmesg':<9} {'ran_us':>8} {'vcsw':>5} {'ivcsw':>5} {'cpu':>3} {'pri':>4}  name / lock")
    def ran(t):
        return t.get("during_sample", {}).get("runtime_us", 0)
    for t in sorted(threads, key=lambda t: (-ran(t), t.get("name", ""))):
        d = t.get("during_sample", {})
        extra = f"  [lock {t['lock']}]" if t.get("lock") else ""
        extra += "  [new]" if t.get("new") else ""
        print(f"{t['tid']:>7} {t['state']:<6} {t.get('wmesg',''):<9} {d.get('runtime_us',0):>8} "
              f"{d.get('nvcsw',0):>5} {d.get('nivcsw',0):>5} {t.get('lastcpu',-1):>3} {t.get('pri',0):>4}  "
              f"{t.get('name','')}{extra}")
    if r.get("threads_gone"):
        print("gone during the sample:", r["threads_gone"])
    waits = Counter((t["state"], t.get("wmesg", "")) for t in threads)
    print("\nwaits:", ", ".join(f"{s}/{w or '-'} x{n}" for (s, w), n in waits.most_common()))

    files = r.get("files", {})
    print(f"\nopen files ({len(files.get('files', []))})" + (f"  error: {files['error']}" if "error" in files else ""))
    for f in files.get("files", []):
        what = f.get("path") or " -> ".join(x for x in (f.get("local"), f.get("peer")) if x)
        print(f"  {f['fd']:>4} {f['type']:<8} {what}")

    vm = r.get("vmmap", {})
    print(f"\nmapped objects ({len(vm.get('objects', []))} named, {vm.get('anonymous','?')} anonymous of "
          f"{vm.get('entries','?')})" + (f"  error: {vm['error']}" if "error" in vm else ""))
    for o in vm.get("objects", []):
        print(f"  {o['start']:>14}-{o['end']:<14} {o['prot']:<8} {o['path']}")

    ks = r.get("kstack", {})
    if "error" in ks:
        print(f"\nkernel stacks: {ks['error']}")
    else:
        print(f"\nkernel stacks ({len(ks.get('stacks', []))})")
        for s in ks.get("stacks", []):
            print(f"  {s['tid']}: {s['trace'].strip()}")


def diff(a, b, na, nb):
    def names(r):
        return Counter(t.get("name", "") for t in r.get("threads", []))
    def waits(r):
        return Counter((t.get("name", ""), t["state"], t.get("wmesg", "")) for t in r.get("threads", []))
    def files(r):
        return Counter(f.get("path") or f["type"] for f in r.get("files", {}).get("files", []))
    def objects(r):
        return Counter(os.path.basename(o["path"]) for o in r.get("vmmap", {}).get("objects", []))
    for title, fn in (("thread names", names), ("thread waits (name, state, wmesg)", waits),
                      ("open files", files), ("mapped objects", objects)):
        ca, cb = fn(a), fn(b)
        only_a, only_b = ca - cb, cb - ca
        print(f"\n{title}: {sum(ca.values())} vs {sum(cb.values())}")
        for k, n in sorted(only_a.items(), key=str):
            print(f"  only {na}: {k}" + (f" x{n}" if n > 1 else ""))
        for k, n in sorted(only_b.items(), key=str):
            print(f"  only {nb}: {k}" + (f" x{n}" if n > 1 else ""))


def main(argv):
    args = argv[1:]
    if not args:
        print(__doc__ or open(__file__).read().split("\nimport")[0])
        return 2
    if args[0].endswith(".json"):
        if len(args) >= 2 and args[1].endswith(".json"):
            diff(load(args[0]), load(args[1]), os.path.basename(args[0]), os.path.basename(args[1]))
        else:
            r = load(args[0])
            show(r)
        return 0
    ip, query, save = args[0], {}, None
    i = 1
    while i < len(args):
        a = args[i]
        if a == "--list":
            query["list"] = "1"
        elif a in ("--title", "--pid", "--sample", "--save") and i + 1 < len(args):
            i += 1
            if a == "--save":
                save = args[i]
            else:
                query[a[2:]] = args[i]
        elif a == "--stacks":
            query["stacks"] = "32768"
            if i + 1 < len(args) and args[i + 1].isdigit():
                i += 1
                query["stacks"] = args[i]
        elif a == "--raw":
            query["raw"] = "1"
        else:
            print("unknown argument:", a)
            return 2
        i += 1
    sample = int(query.get("sample", 1000))
    r = fetch(ip, query, timeout=30 + sample / 1000)
    if save:
        with open(save, "w") as f:
            json.dump(r, f, indent=1)
    show(r)
    return 0


def show(r):
    if "processes" in r:
        print_list(r)
    elif "modules" in r or ("threads" in r and r["threads"] and "rip" in r["threads"][0]):
        print_stacks(r)
    else:
        print_report(r)


if __name__ == "__main__":
    sys.exit(main(sys.argv))
