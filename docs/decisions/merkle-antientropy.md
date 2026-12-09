# Merkle anti-entropy across nodes

## What was built

Tier 4.2 built the Merkle tree and an anti-entropy loop, but the two functions that talk to a peer
(`exchange_fn`, `pull_fn`) were stubs that returned nothing, so nodes never compared data. Read repair
(only keys someone reads) and hinted handoff (only outages a coordinator noticed, within the hint TTL)
were the only convergence paths. This wires the exchange end to end:

1. **`MERKLE_TREE|<requester>`**: the peer replies with its tree over the keys it shares with the
   requester, as the non-zero leaves (`leaf:hash,...`).
2. The requester diffs the two trees top-down and merges adjacent differing leaves into ranges.
3. **`MERKLE_KEYS|<requester>|<ranges>`**: the peer replies with its shared keys in those ranges, with
   full versions.
4. The requester repairs **both sides** in the same round: it stores versions newer than its own,
   pushes (via `REPLICATE`) versions newer than the peer's, and pushes keys the peer is missing.

The logic lives in `src/antientropy/sync.{h,cpp}` with no sockets, so the node's handlers, `main.cpp`
and the tests all run the same code. The `antientropy_*` Prometheus counters existed but nothing
incremented them; they now count rounds and repaired keys.

## Key design choices

### Compare only the keys both nodes should hold
**Chose:** each exchange covers keys whose first N owners include both nodes.
**Rejected:** whole-store trees. With more nodes than replicas, two nodes share only part of their data,
so whole-store trees differ on every key one of them doesn't own: endless false repairs, and pushes of
keys to nodes that shouldn't hold them. The requester also re-checks ownership on its own ring view
before taking a key, in case the peer's view is briefly different.

### One round repairs both directions
**Chose:** after pulling, push what the peer is missing or holds an older version of.
**Rejected:** pull-only, relying on the peer to run its own round against us. With a random peer per
round, that can take many intervals.

### Leaf contribution hashes key and value together
The old loop hashed only the value into a leaf with XOR, so two keys in the same leaf swapping values
produced the same leaf hash. The contribution is now `hash64(key + '\0' + stored_bytes)`.

### Bounded pulls
A node that differs everywhere (a fresh replacement) would otherwise ask for every key in one reply,
which could exceed the 16 MB frame limit. One pull covers at most 512 of the 32,768 leaves, so a full
resync arrives in up to 64 bounded replies. Anti-entropy also has its own request timeout
(`ANTIENTROPY_TIMEOUT_MS`, 5 s): the shared gossip sender's 500 ms is too short for a tree reply.

### Concurrent versions are left alone
A replica keeps one value per key. When the two sides hold concurrent versions there is nowhere to
keep both, and overwriting either would lose a write, so the round leaves them and counts them.
A read still surfaces both as siblings. Fixing this properly needs per-replica sibling storage.

### Bug fixed on the way
The old loop returned early when the local tree was empty, so a freshly replaced node, the one that
most needs anti-entropy, could never pull anything. A regression test covers it (and fails if the
early return comes back).

## Evidence

- 14 unit tests (`tests/antientropy_test.cpp`): wire formats round-trip, including keys containing `|`,
  `,` and `:`; malformed input is rejected; trees cover only shared keys; a full `syncWith` repairs
  both sides; an empty node pulls everything; keys the node doesn't own are ignored; a 5,000-key
  repair arrives in pulls of at most 512 leaves.
- Live, three real `kvstore` processes over TCP: 50 keys written to one node only, with no reads,
  reached both other nodes within 3 s at a 2 s interval. A newer version written to one node replaced
  the older copies on the others within 2 s.

## Where it could break

- **Large stores:** every `MERKLE_KEYS` request scans the peer's whole store, and the tree is rebuilt
  from scratch each round. An index by hash range and an incrementally maintained tree are the fixes.
- **In-memory engine:** that scan holds the engine's mutex (`scalability-constraints.md` §2.11);
  RocksDB is unaffected.
- **Unauthenticated internal port:** `MERKLE_KEYS` returns data, like `READ` already does. No new
  trust boundary, but the internal port must stay private.
