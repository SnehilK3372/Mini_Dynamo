# Scalability constraints (current, as of Tier 4.7)

What actually limits this system today, from a code-level audit — not from the design docs. This
supersedes the Tier-2 analysis (`docs/decisions/tier-2.md`), which described the pre-gossip world and
is kept only as the record of *why* Tier 4 happened.

**Honest summary:** Tier 4 removed the *architectural* ceilings (membership, transport, gateway
coordination funnel, unbounded clocks). What remains are (a) a few real bottlenecks that would bite
somewhere between 100 and 1000 nodes, (b) some single points of failure that are fine for a demo and
not for production, and (c) **an unproven scaling claim** — the 5→100 benchmark exists but has never
been run, so `bench/scale/RESULTS.md` is empty.

---

## 1. Ceilings that Tier 4 removed (for context)

| Was | Fixed by |
|---|---|
| Membership learned only at JOIN; ring views diverged; no dead-node removal | 4.1 SWIM gossip |
| Writes lost when an owner was down; rarely-read keys never converged | 4.2 hinted handoff; 5.2 Merkle anti-entropy across nodes (§2.1) |
| One socket + one thread per replica call; dead replicas stalled reads 500 ms each | 4.3 connection pool and liveness-aware reads (sockets); coordinator fan-out pool (threads, see `decisions/fanout-pool.md`) |
| Every request coordinated on the first seed node (node1) | 4.4 ring-aware routing |
| Vector clocks grew one entry per coordinator, forever | 4.5 pruning |

---

## 2. Real constraints today

### 2.0 Permanent removal recovers ownership, but not data placement
Gossip-detected death does not evict a node from the ring — correct, because a *temporary* failure must
not reshuffle key ownership, and evicting made hinted handoff unreachable (`docs/decisions/tier-testing.md`).
Tier 4.6 adds the other half of Dynamo's distinction: an **administrative removal** (`LEAVE|<node_id>`,
`docs/decisions/tier-4.6.md`) that deliberately surrenders a departed node's ring slots via the terminal
`MemberState::Left` tombstone. So a permanently-dead node no longer holds its vnodes forever.

What remains, and must be accepted:
- **Ownership moves; data does not follow.** Removal hands the departed node's key ranges to the right
  new owners, but they hold nothing for those keys until something populates them. Read repair heals
  only keys that are *read*; hinted handoff heals only the outage the coordinator noticed. The general
  mechanism that streams the ranges is anti-entropy (§2.1), wired since 5.2: each round a node
  reconciles with one random peer, so a new owner fills its ranges over the next few rounds
  (default every 5 min). Until then, unread keys are under-replicated.
- **Tombstones are in-memory.** A decommission is forgotten only if *every* node restarts at once —
  narrow, since a permanently-dead node never returns and a fresh node learns membership from peers that
  exclude `Left`. Tier 4.7's membership sync narrows it further: any single surviving node re-seeds the
  tombstone to the whole cluster. The residual exposure is a truly *simultaneous* full restart while the
  retired node still runs. Persisting tombstones needs a metadata column family + a GC story; deferred.
- **Do not decommission the live seed.** If the target is still running *and* is the seed, new joiners
  learn a ring containing it (it answers their JOIN) while existing nodes hold the tombstone — a split
  view. Retire the seed only when it is down, or after repointing `SEED_NODES`.
- **Blast radius.** `LEAVE` lives on the node's internal port, which already accepts arbitrary
  `REPLICATE` writes — no new trust boundary, but a more destructive verb on an unauthenticated surface.

### 2.1 Anti-entropy: wired since 5.2, with known limits
Nodes now compare Merkle trees of the keys they share (`MERKLE_TREE`) and fetch differing ranges
(`MERKLE_KEYS`); one exchange repairs both sides. See `decisions/merkle-antientropy.md`. What remains:

- **Concurrent versions are not reconciled.** A replica stores one value per key, so when two replicas
  hold concurrent versions there is nowhere to keep both; anti-entropy leaves them, and the pair is
  re-detected every round until a read resolves it. *Fix:* per-replica sibling storage.
- **Every pull scans the peer's whole store.** `MERKLE_KEYS` is answered with a `forEach`, and a node that
  differs everywhere needs up to 64 pulls (512 leaves each). Fine at this project's scale; at millions
  of keys per node the peer should keep a key index by hash range.
- **Convergence is probabilistic in time.** One random peer per round; with N=3 a given replica pair
  meets about every (nodes − 1) rounds. `ANTIENTROPY_INTERVAL_SECONDS` trades bandwidth for speed.
- **Trees are rebuilt from scratch each round** (a full scan), rather than maintained incrementally.

*Bounds:* how fast silent divergence heals, and the cost on large stores.

### 2.2 The `seed` service is a join-time single point of failure
In the Swarm stack, all `kvstore` replicas seed off one `seed` replica. If it's down, **new nodes
cannot join** (existing membership is unaffected — SWIM is peer-to-peer after join). This is a
deliberate trade: seeding off `tasks.kvstore` lets a replica resolve to *itself* and stay invisible
forever (~1/N odds each, near-certain at 100). *Fix:* run 2–3 seed replicas and list them all.

### 2.3 Single-instance components (ingress + state)
- **nginx**: `replicas: 1` — the whole public entry point. Loses ingress if it dies.
- **Postgres**: `replicas: 1`, pinned to the manager by a volume constraint. Gateway metadata
  (audit log, node registry, config versions) is unavailable if it dies. **The KV data path does not
  depend on it** — only gateway metadata does.
- **Prometheus/Grafana**: single, manager-pinned. Observability only.

*Bounds:* availability, not data-path scale.

### 2.4 The load generator and gateway tier saturate before the cluster
k6 and 2 gateway replicas will very likely plateau before 100 nodes do. If the scaling curve flattens,
**check gateway/nginx/k6 CPU before concluding the cluster stopped scaling** — this is the single
easiest way to misread the benchmark.

### 2.5 Server is connection-bound, not event-driven
`ThreadPool` (4.3) dedicates a worker to a connection for its lifetime; default `WORKER_THREADS=64`.
Fine while client-side pooling caps inbound connections (~`max_per_peer` × peers + gateways ≈ a
dozen). A flood of *unpooled* clients could exhaust workers and queue new connections. True C10K needs
epoll — explicitly out of scope (`docs/decisions/tier-4.3.md`). *Lever:* raise `WORKER_THREADS`.

### 2.6 Not everything is pooled
Only the coordinator's **replica fan-out** uses the connection pool. The **forward-to-primary** path
(`Node::handlePut`/`handleDelete`) and the **gossip send path** still open a one-shot socket per call.
Gossip is one probe/second/node, so it's minor — but it's per-node socket churn that grows with N.

### 2.7 Gossip's per-node cost is O(1), but total traffic is O(N)
Each node probes one random peer per second plus K=3 indirect probes on failure — constant per node.
Cluster-wide that's O(N) messages/second. At 1000 nodes ≈ 1000 probes/sec cluster-wide, which is fine;
the property to *verify in the benchmark* is that convergence time grows ~O(log N), not O(N). **If
convergence grows linearly, the extrapolation past 100 does not hold.**

### 2.8 Vector-clock pruning is lossy in principle
Bounded to `MAX_CLOCK_ENTRIES=20`. The realistic degradation is a false CONCURRENT (siblings —
conservative). A false *dominance* (silent overwrite) is possible only if a clock sheds **every** entry
carrying its dominance, which 20 retained entries puts out of practical reach. Dynamo makes the same
trade. **Lowering `MAX_CLOCK_ENTRIES` aggressively moves this from theoretical toward real.**
Full reasoning: `docs/decisions/tier-4.5.md`.

### 2.9 Gateway ring staleness (5 s)
`RingPoller` refreshes every `cluster.ring-poll-interval-ms` (5000). For up to 5 s after a membership
change the gateway may route to a departed node. **This costs a retry/hop, never correctness** — the
receiving node always coordinates against its *own* ring, and `ClusterClient` fails over. Routing is a
pure optimization over a correct base.

### 2.10 vnode count must match — and mismatches are silent
The gateway's `cluster.virtual-nodes` (128) must equal the nodes' `VNODES` (128). If they diverge, the
client ring won't line up and **every** request silently degrades to the forward-hop fallback: slower,
still correct, and easy to miss. Both default to 128 and neither asserts. *Fix:* expose vnode count on
`RING` and assert at startup.

### 2.11 `forEach` blocks the in-memory engine (not RocksDB)
Anti-entropy scans storage every 5 min. On **RocksDB (production default) there is no stall** — it
iterates via a RocksDB iterator with no engine-wide lock. On `InMemoryStorageEngine`
(`STORAGE_ENGINE=memory`) the scan holds the mutex and blocks reads/writes. Only affects memory-engine
runs. (Predicted in `docs/decisions/tier-0.md`.)

### 2.12 Node storage is ephemeral in the container
Compose declares no volume for node data; RocksDB lives in the container's writable layer. `docker
compose down` (or any `rm`) **wipes node data**. That's *convenient* right now (the 4.4/4.5 breaking
changes require a fresh ring anyway) but means the cluster is not durable across a recreate.

### 2.13 Reads have no sloppy quorum (writes do) — an availability asymmetry
Writes route around dead owners with stand-ins + hints; reads just *skip* dead owners
(`coordinator.cpp`). With N=3, R=W=2 and **two** owners dead, the write succeeds and the read fails
`quorum_not_met` — data durably written during a multi-failure is unreadable until hint delivery.
Dynamo reads off the extended preference list for exactly this reason. Found by the post-4.6 audit;
accepted for now as a deliberate simplification. *Fix:* consult stand-ins on reads too.

### 2.14 `Swim::members_` never garbage-collects Dead/Left entries
Every node id ever seen stays in the map (and, since 4.7, in every sync payload — ~40 B each). Stable
ids keep this bounded; cloud-style churn with fresh ids per replacement grows it without limit over
cluster lifetime. *Fix needs care:* GC'ing a Left tombstone reopens the revival hole it exists to
close; Dead entries are the safe bulk. Audit finding, deferred.

### 2.15 The gateway's socket pool never evicts departed endpoints
`ClusterClient.pools` entries are created on demand and removed never; after a node leaves the ring
its pooled sockets are never polled again — leaked FDs and map growth proportional to lifetime churn.
Audit finding, deferred (small magnitude until churn is sustained).

### 2.16 Gateway discovery is pinned to the static seed list, forever
The RING poll (`exchangeAny`) tries only `cluster.nodes` from config. If every listed seed is
eventually replaced or decommissioned — routine over a long-lived cluster — ring polling fails
*while the cluster is healthy*, the gateway's cached ring rots, and keyed ops eventually route into
the void. *Fix:* fall back to polling current ring members. Audit finding, deferred. (Related: e2e
still has no LEAVE scenario; decommission is covered by the in-process harness only.)

---

## 3. Fixed during the audit and the testing tier

### 3.-2 Fixed by Tier 4.7 (`docs/decisions/tier-4.7.md`)
- **Missed gossip events were missed forever** — the structural finding of the post-4.6 audit.
  Piggybacked events have a finite dissemination budget and the only full membership exchange was the
  one-shot join ack; a node partitioned through a `Leave` (or any event) stayed divergent
  permanently. Now: a membership digest on every ack + push-pull `SWIM_SYNC` on persistent mismatch.
- **A healed partition stranded a node Dead forever** (worse than the audit stated): peers never
  probe Dead nodes, `joinViaSeeds` runs only at boot, refutation events were budget-spent — a
  healthy node stayed invisible until process restart. Fixed by the same sync plus a **resurrection
  probe** (one ping at a rotating Dead member every 5 ticks) — without which the sync itself
  deadlocked on *mutual* death, a gap the new partition tests caught in the first design.
- **The legacy `JOIN` verb** — added any caller straight to the router (no Swim, no incarnation, no
  `Left` tombstone), sender-less since gossip landed: a one-frame ring-poisoning hole. Deleted.
- **Node-id charset was documented but unenforced** — an id carrying `|`/`;`/`:` corrupted event
  parsing cluster-wide. Now validated at startup (fatal), the join handshake (refused), and event
  application (dropped).
- **Ring divergence was invisible** — no membership metrics existed. Now `ring_physical_nodes`
  (fleet-wide `max-min == 0` is the health check) and `membership_syncs_total`.

### 3.-1 Three more bugs, found by the in-process cluster harness on its first run
All were live in `main` and all had shipped through a green suite
(`docs/decisions/tier-testing.md`):

- **Hinted handoff was unreachable — Tier 4.2 had never stored a single hint.** A node is `isAlive`
  while `Alive` *or* `Suspect`, and the moment it turned `Dead` gossip removed it from the ring, so it
  was never a "dead owner" the coordinator could hint for. The live `hints_stored_total` of 0 was not
  "no outage yet" — it was impossible. Fixed by keeping dead nodes in the ring (§2.0).
- **A same-incarnation relay cleared suspicion, forever.** Combined with gossip re-enqueueing anything
  that changed state, a stale event flipped Suspect→Alive, got re-disseminated, and came back — so a
  dead node could never be declared dead. Cluster tests took 30s before the fix, 0.15s after.
- **A fabricated ack** let one physical replica satisfy two acks when no stand-in existed, so `W=3`
  could "succeed" against two replicas.

### 3.0 A restarted node could never rejoin — **the most serious bug found**
A node that restarts begins again at **incarnation 0**, while the cluster still holds it `Dead` at
incarnation ≥ 0. SWIM's revive rule demanded a *strictly higher* incarnation, so `0 <= 0` → the join
was rejected and the node stayed `Dead` **forever**: alive, healthy, and receiving zero traffic.

Observed live — after a kill/restart the ring reported only `node1` + `node3`, and node2's own log
showed the tell-tale asymmetry: it had happily added node1 and node3 to *its* ring, while they had
permanently written it off.

**Why it mattered more than lost capacity:** hinted handoff fires on the `Dead → Alive` transition. A
node that can never transition back means **hints are stored and never delivered** — they just expire
after the 3 h TTL. Tier 4.2's headline recovery feature was silently inert in exactly the scenario it
exists for.

**Fix:** a `Join` is the node speaking for *itself* through the join handshake — authoritative proof of
liveness, accepted regardless of incarnation. The incarnation guard still applies to relayed `Alive`
gossip, which is where stale-resurrection actually matters (`StaleAliveGossipStillCannotReviveDead`
covers that). Verified end-to-end: kill → evict → restart → **rejoin**.

**Why no test caught it:** `FreshJoinRevivesDead` used an artificially higher incarnation (5) — it
encoded the bug's assumption instead of a real restart. `RestartedNodeRejoinsAtSameIncarnation` now
pins the real scenario. A reminder that a passing suite only proves what it actually models.

### Hot paths that grew with cluster size
Both would have suppressed the very linear-scaling curve the 4.5 benchmark is meant to demonstrate:

1. **`RingRouter.ownersFor` recomputed the distinct-physical count on every request**, iterating all
   `vnodes × N` ring entries — 12,800 at 100 nodes, 128,000 at 1000, **per gateway request**. Now
   precomputed once per ring rebuild and published with the snapshot.
2. **`Coordinator::writeQuorum` copied the entire membership on every write** (`getAllPhysicalNodes()`
   under a lock) to serve a dead-owner branch that almost never runs. Now fetched lazily, at most once,
   and only when an owner is actually dead.

---

## 4. What would break first, in order

Best engineering guess for where this system fails as it grows — to be replaced by measurements once
the benchmark runs:

1. **The gateway/k6 tier** saturates (§2.4) — probably well before the cluster does.
2. **Convergence time** if gossip doesn't hold O(log N) (§2.7) — the property that decides whether
   "scales to thousands" is credible at all.
3. **Anti-entropy cost on large stores** (§2.1): every pull scans the peer's whole store.
4. **Worker exhaustion** (§2.5) only under many unpooled clients.

## 5. The claim this project has *not* yet earned

The Tier 4 thesis is "scales to thousands of nodes." That is **currently unproven**:
`bench/scale/RESULTS.md` is empty because the multi-host run hasn't happened. The harness argues by
*shape* (throughput rises, p99 bounded, convergence ~O(log N) from 5→100) rather than by reaching the
target. Until those numbers exist, the honest statement is: *"the known architectural blockers to
scaling have been removed and the design extrapolates — unmeasured."*
