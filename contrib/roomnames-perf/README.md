Room name index performance
===========================

Re-runs the measurements of the room names performance report (step 6 of
`doc/TASK_room_names_daemon.md`) on regtest. Run them again before
activating room names on a network, and after any change to
`src/index/smsgnameindex.*` or `src/smsg/roomnames.*`.

What is measured
----------------

`perf_room_names.py` registers 10 000 names, 100 per block, and reports:

* name lookup cost (`smsgnameinfo`, existing and unknown names, at 1 000
  and 10 000 names), next to a bare `getblockcount` as the RPC baseline;
* per-block indexing cost for a block with 100 registrations (from the
  `-debug=bench` lines the index logs: undo read, rules and records, total);
* `smsgregistername` RPC time (dominated by wallet coin selection);
* `smsglistnames` paging through all names;
* index size on disk, and the room index size for comparison;
* time to rebuild the name index from scratch.

All measurements are taken on node 0. Node 1 is only there as a peer:
`smsgregistername` refuses on a node without peers.

`remeasure.py` reuses the datadir the first script left behind: it rebuilds
the index again (reporting the threshold flushes and their cost) and times
lookups served from disk in a fresh process.

Requirements
------------

* An `omegad` and `omega-cli` built with the wallet.
* The functional test environment (`dash_hash` installed in the Python
  used, as for `test/functional`).
* A CSV with a `name` column holding at least 10 000 eligible names, such
  as `omega_room_names_10000.csv` from the RoomService bundle. The first
  10 000 rows are used.

Running
-------

From the repository root, with `B` the build directory:

    BITCOIND=$B/src/omegad BITCOINCLI=$B/src/omega-cli \
        python3 contrib/roomnames-perf/perf_room_names.py \
        --configfile=$B/test/config.ini --tmpdir=/tmp/roomnames-perf \
        --nocleanup --names=/path/to/omega_room_names_10000.csv

    python3 contrib/roomnames-perf/remeasure.py $B/src/omegad $B/src/omega-cli \
        /tmp/roomnames-perf/node0 /path/to/omega_room_names_10000.csv

The first script prints one line starting with `PERF_RESULT`, followed by
JSON; the second prints JSON. Keep `--tmpdir` outside the source tree.

Run time is about 80 minutes. The time goes into `smsgregistername`: the
wallet holds about 20 000 coins (regtest subsidy decays to dust; the script
fans out 10 000 coins from the premine), and coin selection over them costs
about 0.4 s per call. The index work is under 1 ms per block.

Reading the numbers
-------------------

* Lookups are LevelDB key reads: their cost must not grow with the number
  of names (compare the 1 000 and 10 000 results).
* Rebuild time on mainnet scales with the blocks from the index start
  height to the tip. Mainnet blocks average about 0.6 kB, close to regtest
  blocks, so the regtest cost per block carries over.
* The index flushes after any block that leaves 10 000 changes pending
  (`-smsgnameindexflush`, debug only), so memory stays bounded between
  the node's own flushes.
