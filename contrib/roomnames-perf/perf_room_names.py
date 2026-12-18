#!/usr/bin/env python3
"""Step 6 performance measurements for the room name index (regtest).

Registers the 10 000 names of omega_room_names_10000.csv, 100 per block, then
measures name lookup cost, per-block indexing cost (from -debug=bench lines),
index size, and index rebuild time. Prints a JSON summary at the end.
See README.md in this directory.
"""

import csv
import json
import os
import re
import shutil
import statistics
import subprocess
import sys
import time
from decimal import Decimal

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "test", "functional"))
from test_framework.test_framework import BitcoinTestFramework  # noqa: E402

OWNER = "02a2bd23ef013576589e1f64c1541aeeabf7407e5783f2b26c50a3ad3bde83de3a"  # any valid key
PER_BLOCK = 100
BENCH = re.compile(r"smsgnameindex: block (\d+): (\d+) room transactions, (\d+) names: "
                   r"undo read ([\d.]+)ms, rules and records ([\d.]+)ms, total ([\d.]+)ms")


def stats(values):
    v = sorted(values)
    return {"n": len(v), "min": round(v[0], 3), "median": round(statistics.median(v), 3),
            "p95": round(v[int(len(v) * 0.95) - 1], 3), "max": round(v[-1], 3), "mean": round(statistics.mean(v), 3)}


def du(path):
    return int(subprocess.check_output(["du", "-sb", path]).split()[0])


class PerfRoomNames(BitcoinTestFramework):
    def add_options(self, parser):
        parser.add_argument("--names", dest="names_csv", required=True,
                            help="CSV with a 'name' column and at least 10 000 rows (omega_room_names_10000.csv)")

    def set_test_params(self):
        # Node 1 is only a peer: name RPCs refuse on a node without peers.
        self.num_nodes = 2
        self.setup_clean_chain = True
        self.extra_args = [["-debug=bench", "-maxmempool=1000"], ["-maxmempool=1000"]]
        self.rpc_timeout = 600

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()

    def timed(self, fn, *args):
        t = time.perf_counter()
        fn(*args)
        return (time.perf_counter() - t) * 1000

    def lookup_cost(self, names):
        n = self.nodes[0]
        base = [self.timed(n.getblockcount) for _ in range(len(names))]
        look = [self.timed(n.smsgnameinfo, x) for x in names]
        miss = [self.timed(n.smsgnameinfo, "zz unregistered %05d" % i) for i in range(len(names))]
        return {"rpc_baseline_getblockcount_ms": stats(base), "smsgnameinfo_hit_ms": stats(look),
                "smsgnameinfo_miss_ms": stats(miss)}

    def bench_lines(self, since=0):
        with open(os.path.join(self.nodes[0].datadir, "regtest", "debug.log"), encoding="utf-8") as f:
            f.seek(since)
            return [m.groups() for m in BENCH.finditer(f.read())]

    def run_test(self):
        n = self.nodes[0]
        names = [row["name"] for row in csv.DictReader(open(self.options.names_csv, encoding="utf-8"))][:10000]
        assert len(names) == 10000
        result = {"names": len(names), "avg_name_bytes": round(sum(map(len, names)) / len(names), 2)}

        self.log.info("Mine 10 450 blocks")
        addr = n.getnewaddress()
        t = time.perf_counter()
        for _ in range(11):
            n.generatetoaddress(950, addr)
        result["mine_10450_blocks_s"] = round(time.perf_counter() - t, 1)
        self.log.info("Balance %s", n.getbalance())

        self.log.info("Fan out 10 000 coins from the premine coin (regtest subsidy decays to dust)")
        big = max(n.listunspent(), key=lambda u: u["amount"])
        prev, value = (big["txid"], big["vout"]), big["amount"]
        for i in range(25):
            outs = {n.getnewaddress(): Decimal("10.01") for _ in range(400)}
            value -= Decimal("10.01") * 400 + Decimal("0.01")
            change = n.getnewaddress()
            outs[change] = value
            raw = n.createrawtransaction([{"txid": prev[0], "vout": prev[1]}], outs)
            txid = n.sendrawtransaction(n.signrawtransactionwithwallet(raw)["hex"])
            prev = (txid, [o["n"] for o in n.decoderawtransaction(raw)["vout"] if o["value"] == value][0])
            n.generate(1)  # descendant size limit 101 kB; each fan-out is ~14 kB
        n.generate(1)
        assert n.getmempoolinfo()["size"] == 0
        log_path = os.path.join(n.datadir, "regtest", "debug.log")
        live_start = os.path.getsize(log_path)
        rpc_ms = []
        for b in range(len(names) // PER_BLOCK):
            for x in names[b * PER_BLOCK:(b + 1) * PER_BLOCK]:
                rpc_ms.append(self.timed(n.smsgregistername, x, 1, 31, OWNER))
            n.generate(1)
            if b == 9:
                assert n.smsgnameinfo(names[999])["state"] == "owned"
                self.log.info("Lookups at 1 000 names")
                result["lookup_at_1000_names"] = self.lookup_cost(names[:1000])
            if b % 10 == 9:
                self.log.info("%d names registered", (b + 1) * PER_BLOCK)
        n.syncwithvalidationinterfacequeue()
        assert n.smsglistnames({"state": "owned", "count": 1})["total"] == len(names)
        result["smsgregistername_rpc_ms"] = stats(rpc_ms)

        live = [x for x in self.bench_lines(live_start) if int(x[1]) == PER_BLOCK]
        assert len(live) == len(names) // PER_BLOCK, len(live)
        result["live_block_100_registrations_ms"] = {
            "undo_read": stats([float(x[3]) for x in live]),
            "rules_and_records": stats([float(x[4]) for x in live]),
            "total": stats([float(x[5]) for x in live]),
        }

        self.log.info("Lookups at 10 000 names")
        result["lookup_at_10000_names"] = self.lookup_cost(names[:1000])
        t = time.perf_counter()
        start, pages = 0, 0
        while True:
            page = n.smsglistnames({"start": start, "count": 1000})
            pages += 1
            start += len(page["names"])
            if start >= page["total"]:
                break
        result["smsglistnames_all_10_pages_ms"] = round((time.perf_counter() - t) * 1000, 1)

        idx = os.path.join(n.datadir, "regtest", "indexes", "smsgnameindex")
        room_idx = os.path.join(n.datadir, "regtest", "indexes", "smsgroomindex")
        result["index_bytes_live"] = du(idx)
        height = n.getblockcount()
        self.restart_node(0)
        result["index_bytes_after_restart"] = du(idx)
        result["room_index_bytes_after_restart"] = du(room_idx) if os.path.isdir(room_idx) else None

        self.log.info("Rebuild the name index")
        self.stop_node(0)
        shutil.rmtree(idx)
        rebuild_start = os.path.getsize(log_path)
        t = time.perf_counter()
        self.start_node(0)
        while True:
            try:
                n.smsgnameinfo(names[-1])
                break
            except Exception:
                time.sleep(0.05)
        result["rebuild_wall_s_including_node_start"] = round(time.perf_counter() - t, 2)
        with open(log_path, encoding="utf-8") as f:
            f.seek(rebuild_start)
            text = f.read()
        def ts(pattern):
            m = re.search(r"^(\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d)(\.\d+)?Z .*" + pattern, text, re.M)
            return time.mktime(time.strptime(m.group(1), "%Y-%m-%dT%H:%M:%S")) + float(m.group(2) or 0)
        result["rebuild_sync_s_from_log"] = round(ts("smsgnameindex is enabled at height") - ts("smsgnameindex thread start"), 2)
        rebuild = [x for x in self.bench_lines(rebuild_start) if int(x[1]) == PER_BLOCK]
        result["rebuild_block_100_registrations_ms"] = {"total": stats([float(x[5]) for x in rebuild])}
        result["chain_height"] = height
        assert n.smsgnameinfo(names[0])["state"] == "owned"
        assert n.smsglistnames({"count": 1})["total"] == len(names)
        print("PERF_RESULT " + json.dumps(result))


if __name__ == "__main__":
    PerfRoomNames().main()
