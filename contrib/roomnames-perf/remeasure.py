#!/usr/bin/env python3
"""Re-measure on the datadir that perf_room_names.py left (--nocleanup):
index rebuild with threshold flushes, then lookups served from disk.

Usage: remeasure.py <omegad> <omega-cli> <tmpdir>/node0 <names.csv>
"""
import csv, json, os, re, shutil, statistics, subprocess, sys, time
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "test", "functional"))
from test_framework.authproxy import AuthServiceProxy

omegad, cli, datadir, csvpath = sys.argv[1:5]
log = os.path.join(datadir, "regtest", "debug.log")
idx = os.path.join(datadir, "regtest", "indexes", "smsgnameindex")
names = [r["name"] for r in csv.DictReader(open(csvpath, encoding="utf-8"))][:10000]
conf = open(os.path.join(datadir, "omega.conf")).read()
port = int(re.search(r"rpcport=(\d+)", conf).group(1))


def stats(v):
    v = sorted(v)
    return {"n": len(v), "median": round(statistics.median(v), 3), "p95": round(v[int(len(v) * .95) - 1], 3),
            "max": round(v[-1], 3)}


def start(extra):
    subprocess.check_call([omegad, "-datadir=" + datadir, "-connect=0", "-daemon", "-debug=bench"] + extra,
                          stdout=subprocess.DEVNULL)
    cookie = os.path.join(datadir, "regtest", ".cookie")
    for _ in range(600):
        try:
            user, pw = open(cookie).read().split(":")
            rpc = AuthServiceProxy("http://%s:%s@127.0.0.1:%d" % (user, pw, port), timeout=600)
            rpc.getblockcount()
            return rpc
        except Exception:
            time.sleep(0.1)
    raise RuntimeError("node did not start")


def stop(rpc):
    rpc.stop()
    while os.path.exists(os.path.join(datadir, "regtest", ".lock")) and subprocess.call(
            ["pgrep", "-f", "omegad -datadir=" + datadir], stdout=subprocess.DEVNULL) == 0:
        time.sleep(0.1)


def timed(fn, *a):
    t = time.perf_counter()
    fn(*a)
    return (time.perf_counter() - t) * 1000


out = {}
# 1. Rebuild with the new binary (threshold flush).
shutil.rmtree(idx, ignore_errors=True)
pos = os.path.getsize(log)
t = time.perf_counter()
rpc = start([])
while True:
    try:
        rpc.smsgnameinfo(names[-1])
        break
    except Exception:
        time.sleep(0.02)
out["rebuild_wall_s_including_node_start"] = round(time.perf_counter() - t, 2)
text = open(log, encoding="utf-8").read()[pos:]
flushes = [(int(m.group(1)), float(m.group(2))) for m in
           re.finditer(r"smsgnameindex: flushed (\d+) changes at height \d+ in ([\d.]+)ms", text)]
out["rebuild_threshold_flushes"] = {"count": len(flushes), "changes": [f[0] for f in flushes],
                                    "ms": [f[1] for f in flushes]}
def ts(p):
    m = re.search(r"^(\S+?)Z .*" + p, text, re.M)
    return m.group(1)
out["rebuild_log_start"], out["rebuild_log_end"] = ts("smsgnameindex thread start"), ts("smsgnameindex is enabled at height")
out["height"] = rpc.getblockcount()
stop(rpc)
out["index_bytes_after_rebuild_and_restart"] = int(subprocess.check_output(["du", "-sb", idx]).split()[0])

# 2. Lookups from disk in a fresh process: first pass (cold LevelDB cache), second pass (warm).
rpc = start([])
sample = names[::10]
out["lookup_disk_first_pass_ms"] = stats([timed(rpc.smsgnameinfo, x) for x in sample])
out["lookup_disk_second_pass_ms"] = stats([timed(rpc.smsgnameinfo, x) for x in sample])
out["lookup_miss_ms"] = stats([timed(rpc.smsgnameinfo, "zz miss %04d" % i) for i in range(1000)])
out["rpc_baseline_getblockcount_ms"] = stats([timed(rpc.getblockcount) for _ in range(1000)])
assert rpc.smsglistnames({"count": 1})["total"] == 10000
t = time.perf_counter()
start_i = 0
while start_i < 10000:
    start_i += len(rpc.smsglistnames({"start": start_i, "count": 1000})["names"])
out["smsglistnames_10_pages_from_disk_ms"] = round((time.perf_counter() - t) * 1000, 1)
stop(rpc)
print(json.dumps(out, indent=1))
