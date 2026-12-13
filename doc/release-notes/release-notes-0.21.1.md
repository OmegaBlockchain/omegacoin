# Omega Core 0.21.1

Omega Core 0.21.1 is a maintenance release. **It changes no consensus,
network or wallet rules**: `PROTOCOL_VERSION` stays `70236` and
`MIN_PEER_PROTO_VERSION` stays `70232`, and 0.21.0 and 0.21.1 nodes work
together without restriction.

Upgrading is optional. It is recommended for:

- **Windows users of snapshot recovery** (omega-qt): recovery now works
  without installing extra tools, and knows the newest snapshot.
- **Operators of an Omega messaging gateway**: relaying encrypted direct
  messages needs the two new read-only RPCs below.

The block 3,580,000 fork and every other rule from 0.21.0 are unchanged; 0.20.x
nodes still need to upgrade to 0.21.0 or later before block 3,578,500.

## Snapshot recovery (omega-qt)

- **Windows: no unzip needed.** The snapshot is unpacked with the `tar.exe`
  that Windows 10 version 1803 and later include. Only the copy in the Windows
  system folder is used, never one found on `PATH`. Older Windows versions get
  a clear error.
- **New snapshot (2026-12-13).** SHA-256
  `b4c95dfa46f2294aa8dbc3e37ffb8a050bf86bbacaff8b7dd8f00634bac0ad4a`,
  2,183,462,308 bytes.
- **Older genuine snapshots are recognised.** The snapshot pinned by 0.20.9
  (2026-05-11) is still accepted as genuine but outdated:
  - A saved copy can be used straight away (the node then downloads the
    missing blocks) or deleted, and the latest snapshot downloaded instead.
  - If the download server still offers that older snapshot, it is used.
- **Clearer messages.** A file that matches no known snapshot is reported as
  "newer than this wallet, damaged or not genuine", with a pointer to update
  Omega Core.
- **Download progress** is measured against the snapshot's real size.

## New RPCs: reading the stored SMSG buckets

Both are read-only: they change no state and decrypt nothing. They let a relay,
such as a messaging gateway, pass on the encrypted direct messages a node
holds, so phones can find their own messages without running a node.

- `smsgbucketindex`: lists the node's SMSG buckets as
  `[{"bucket", "count", "fingerprint"}]`. A changed fingerprint means the
  bucket's messages changed.
- `smsgbucketmessages bucket ( skip count )`: returns a bucket's stored
  messages, still encrypted, in the bucket's order:
  - up to 100 per call (default 100), and fewer once about 2,000,000 bytes are
    collected;
  - `next` gives the `skip` value for the next page;
  - each message is returned as `smsgimport` takes it.

`omega-cli` passes `bucket`, `skip` and `count` as numbers.

## Operator notes

- No reindex, no wallet upgrade and no configuration change is required.
- Downloads are published under the GitHub tag `v0.21.1` (the in-app update
  check reads the tag as a version number).
