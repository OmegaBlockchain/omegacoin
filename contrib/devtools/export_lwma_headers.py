#!/usr/bin/env python3
# Copyright (c) 2026 The Omega Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Export mainnet block headers for the LWMA / stall-recovery replay test, and
report block gaps that the stall-recovery rule would have acted on.

Read-only: uses `omega-cli getblockhash` and `getblockheader <hash> false`.

Usage:
  export_lwma_headers.py [--cli omega-cli] [--out headers.json] RANGE [RANGE ...]
  export_lwma_headers.py --gaps START END      # count gaps > 10 / 20 min, no export

RANGE is START-END (inclusive), e.g. 3199900-3200200 3478000-3480000.
Each range should start at least 61 blocks before the first block to be
checked, because LWMA reads the previous 60 headers.
"""

import argparse
import json
import subprocess
import sys


def cli(args, *params):
    out = subprocess.run([args.cli] + args.cli_arg + [str(p) for p in params],
                         check=True, capture_output=True, text=True).stdout.strip()
    return out


def header_hex(args, height):
    return cli(args, "getblockheader", cli(args, "getblockhash", height), "false")


def parse_range(text):
    start, _, end = text.partition("-")
    start, end = int(start), int(end)
    if start < 0 or end < start:
        raise argparse.ArgumentTypeError("bad range %s" % text)
    return start, end


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--cli", default="omega-cli")
    parser.add_argument("--cli-arg", action="append", default=[], help="extra argument for omega-cli (repeatable)")
    parser.add_argument("--out", default="mainnet_headers_lwma.json")
    parser.add_argument("--gaps", nargs=2, type=int, metavar=("START", "END"))
    parser.add_argument("ranges", nargs="*", type=parse_range)
    args = parser.parse_args()

    if args.gaps:
        start, end = args.gaps
        prev = None
        over10 = over20 = 0
        longest = (0, 0)
        for h in range(start, end + 1):
            t = json.loads(cli(args, "getblockheader", cli(args, "getblockhash", h)))["time"]
            if prev is not None:
                gap = t - prev
                over10 += gap > 600
                over20 += gap > 1200
                longest = max(longest, (gap, h))
            prev = t
            if h % 10000 == 0:
                print("... %d" % h, file=sys.stderr)
        print("blocks %d-%d: gaps > 10 min: %d, > 20 min: %d, longest %d s at height %d"
              % (start, end, over10, over20, longest[0], longest[1]))
        return

    if not args.ranges:
        parser.error("give at least one RANGE or --gaps")
    out = []
    for start, end in args.ranges:
        for h in range(start, end + 1):
            out.append({"height": h, "header": header_hex(args, h)})
    with open(args.out, "w", encoding="utf8") as f:
        json.dump(out, f, indent=0)
    print("wrote %d headers to %s" % (len(out), args.out))


if __name__ == "__main__":
    main()
