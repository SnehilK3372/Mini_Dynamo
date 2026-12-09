// Merkle anti-entropy: the shared helpers (src/antientropy/sync.*) and a full
// AntiEntropyThread::syncWith between two in-memory replicas. Every exchange is
// passed through the wire encoders, so these tests also cover the formats that
// MERKLE_TREE / MERKLE_KEYS put on the network.
#include <gtest/gtest.h>

#include <map>
#include <string>
#include <vector>

#include "antientropy/antientropy_thread.h"
#include "antientropy/sync.h"
#include "replica_ops.h"
#include "router.h"
#include "storage/in_memory_storage.h"
#include "util.h"
#include "vector_clock.h"

using namespace antientropy;

namespace {

NodeInfo nodeInfo(const std::string &id) { return NodeInfo(id, id, 5000); }

VersionedValue version(const std::string &data, std::map<std::string, uint64_t> counters) {
    VersionedValue v;
    v.data = data;
    for (const auto &[node, c] : counters) v.clock.set(node, c, 1000);  // fixed stamp: stable bytes
    return v;
}

void put(InMemoryStorageEngine &s, const std::string &key, const VersionedValue &v) {
    s.put(key, v.serialize());
}

std::optional<VersionedValue> get(InMemoryStorageEngine &s, const std::string &key) {
    return replica_ops::readLocal(s, key);
}

// Two replicas, one shared ring view, wired so that `a` syncs against `b` the way
// main.cpp wires the real thing, but in-process.
struct Pair {
    Router router{128};
    NodeInfo a = nodeInfo("node1"), b = nodeInfo("node2");
    InMemoryStorageEngine sa, sb;
    int n = 3;
    int pulls = 0;
    std::vector<size_t> pull_leaves;  // leaves covered by each pull request
    bool b_reachable = true;
    bool filter_on_b = true;  // false: b returns keys it doesn't share (stale ring view)

    explicit Pair(int nodes = 3) {
        for (int i = 1; i <= nodes; ++i)
            router.addPhysicalNode(nodeInfo("node" + std::to_string(i)));
    }

    AntiEntropyThread thread() {
        auto exchange = [this](const NodeInfo &) -> std::optional<MerkleTree> {
            if (!b_reachable) return std::nullopt;
            return decodeTree(encodeTree(buildSharedTree(sb, router, b.node_id, a.node_id, n)));
        };
        auto pull = [this](const NodeInfo &,
                           const std::vector<KeyRange> &ranges) -> std::optional<KeyValues> {
            ++pulls;
            size_t leaves = 0;
            for (const auto &r : ranges) leaves += leavesIn(r);
            pull_leaves.push_back(leaves);
            auto wire = decodeRanges(encodeRanges(ranges));
            KeyValues kvs;
            if (filter_on_b) {
                kvs = collectKeys(sb, router, b.node_id, a.node_id, n, *wire);
            } else {
                sb.forEach([&](const std::string &k, const std::string &v) {
                    kvs.emplace_back(k, VersionedValue::deserialize(v));
                });
            }
            return decodeKeys(encodeKeys(kvs));
        };
        auto push = [this](const NodeInfo &, const std::string &key, const VersionedValue &v) {
            replica_ops::applyReplicate(sb, key, v);
            return true;
        };
        return AntiEntropyThread(a, &router, &sa, exchange, pull, push, std::chrono::seconds(300),
                                 n);
    }

    bool converged() {
        return MerkleTree::diff(buildSharedTree(sa, router, a.node_id, b.node_id, n),
                                buildSharedTree(sb, router, b.node_id, a.node_id, n))
            .empty();
    }
};

}  // namespace

// ---- Wire formats --------------------------------------------------------

TEST(AntiEntropyWire, TreeRoundTrips) {
    MerkleTree t;
    for (int i = 0; i < 500; ++i) t.insert(hash64("k" + std::to_string(i)), hash64("v"));
    t.build();
    auto back = decodeTree(encodeTree(t));
    ASSERT_TRUE(back.has_value());
    EXPECT_EQ(back->rootHash(), t.rootHash());
    EXPECT_TRUE(MerkleTree::diff(*back, t).empty());
}

TEST(AntiEntropyWire, EmptyTreeEncodesToEmptyString) {
    MerkleTree t;
    EXPECT_EQ(encodeTree(t), "");
    auto back = decodeTree("");
    ASSERT_TRUE(back.has_value());
    EXPECT_EQ(back->rootHash(), 0u);
}

TEST(AntiEntropyWire, KeysRoundTripEvenWithSeparatorsInThem) {
    KeyValues kvs = {{"a|b,c:d", version("x|y,z:", {{"node1", 2}})},
                     {"plain", version("", {{"node2", 1}})}};
    auto back = decodeKeys(encodeKeys(kvs));
    ASSERT_TRUE(back.has_value());
    ASSERT_EQ(back->size(), 2u);
    EXPECT_EQ((*back)[0].first, "a|b,c:d");
    EXPECT_EQ((*back)[0].second.serialize(), kvs[0].second.serialize());
    EXPECT_EQ(encodeKeys(kvs).find('|'), std::string::npos);  // fits in one protocol field
}

TEST(AntiEntropyWire, RangesRoundTrip) {
    std::vector<KeyRange> r = {{0, 41}, {1ull << 49, (2ull << 49) - 1}, {~0ull - 5, ~0ull}};
    auto back = decodeRanges(encodeRanges(r));
    ASSERT_TRUE(back.has_value());
    EXPECT_EQ(*back, r);
}

TEST(AntiEntropyWire, MalformedInputIsRejected) {
    EXPECT_FALSE(decodeTree("12").has_value());          // no colon
    EXPECT_FALSE(decodeTree("x:00ff").has_value());      // bad leaf index
    EXPECT_FALSE(decodeTree("40000:00ff").has_value());  // leaf past 32767
    EXPECT_FALSE(decodeTree("3:zz").has_value());        // bad hash
    EXPECT_FALSE(decodeRanges("5-1").has_value());       // first > last
    EXPECT_FALSE(decodeRanges("5").has_value());         // no dash
    EXPECT_FALSE(decodeKeys("nocolon").has_value());
}

// ---- Trees and ranges ------------------------------------------------------

TEST(AntiEntropyTree, CoversOnlyKeysBothNodesOwn) {
    Router router(128);
    for (int i = 1; i <= 5; ++i) router.addPhysicalNode(nodeInfo("node" + std::to_string(i)));
    InMemoryStorageEngine s;
    MerkleTree manual, everything;
    int shared = 0;
    for (int i = 0; i < 400; ++i) {
        const std::string key = "key" + std::to_string(i);
        const VersionedValue v = version("v", {{"node1", 1}});
        put(s, key, v);
        everything.insert(hash64(key), hash64(key + '\0' + v.serialize()));
        if (sharedKey(router, key, "node1", "node2", 3)) {
            manual.insert(hash64(key), hash64(key + '\0' + v.serialize()));
            ++shared;
        }
    }
    manual.build();
    everything.build();
    ASSERT_GT(shared, 0);
    ASSERT_LT(shared, 400);  // with 5 nodes and N=3, two nodes share only part of the keys
    EXPECT_EQ(buildSharedTree(s, router, "node1", "node2", 3).rootHash(), manual.rootHash());
    EXPECT_NE(manual.rootHash(), everything.rootHash());
}

TEST(AntiEntropyTree, SwappingValuesBetweenKeysChangesTheTree) {
    Router router(128);
    for (int i = 1; i <= 3; ++i) router.addPhysicalNode(nodeInfo("node" + std::to_string(i)));
    InMemoryStorageEngine s1, s2;
    put(s1, "k1", version("one", {{"node1", 1}}));
    put(s1, "k2", version("two", {{"node1", 1}}));
    put(s2, "k1", version("two", {{"node1", 1}}));
    put(s2, "k2", version("one", {{"node1", 1}}));
    EXPECT_NE(buildSharedTree(s1, router, "node1", "node2", 3).rootHash(),
              buildSharedTree(s2, router, "node1", "node2", 3).rootHash());
}

TEST(AntiEntropyTree, CoalesceMergesAdjacentLeavesUpToTheCap) {
    auto leaf = [](size_t i) {
        constexpr uint64_t size = 1ull << (64 - MerkleTree::kDefaultDepth);
        return MerkleTree::DiffRange{i, i * size, i * size + size - 1};
    };
    std::vector<MerkleTree::DiffRange> d = {leaf(5), leaf(3), leaf(4), leaf(9)};
    auto merged = coalesce(d);
    ASSERT_EQ(merged.size(), 2u);
    EXPECT_EQ(leavesIn(merged[0]), 3u);    // 3..5
    EXPECT_EQ(leavesIn(merged[1]), 1u);    // 9
    EXPECT_EQ(coalesce(d, 2).size(), 3u);  // 3..4, 5, 9
}

// ---- Full exchanges ------------------------------------------------------------

TEST(AntiEntropySync, OneExchangeRepairsBothSides) {
    Pair p;
    const auto v1 = version("v1", {{"node1", 1}});
    for (int i = 0; i < 100; ++i) put(p.sa, "k" + std::to_string(i), v1);   // a: k0..k99
    for (int i = 10; i < 110; ++i) put(p.sb, "k" + std::to_string(i), v1);  // b: k10..k109
    put(p.sa, "k20", version("a-newer", {{"node1", 2}}));                   // a ahead
    put(p.sb, "k30", version("b-newer", {{"node1", 1}, {"node2", 1}}));     // b ahead
    put(p.sa, "k40", version("a-side", {{"node1", 1}, {"node3", 1}}));      // concurrent
    put(p.sb, "k40", version("b-side", {{"node1", 1}, {"node2", 1}}));

    auto ae = p.thread();
    auto r = ae.syncWith(p.b);

    EXPECT_TRUE(r.exchanged);
    EXPECT_EQ(r.pulled, 11u);  // k100..k109 + newer k30
    EXPECT_EQ(r.pushed, 11u);  // k0..k9 + newer k20
    EXPECT_EQ(r.concurrent, 1u);
    for (int i = 0; i < 110; ++i) {
        EXPECT_TRUE(get(p.sa, "k" + std::to_string(i)).has_value()) << i;
        EXPECT_TRUE(get(p.sb, "k" + std::to_string(i)).has_value()) << i;
    }
    EXPECT_EQ(get(p.sb, "k20")->data, "a-newer");
    EXPECT_EQ(get(p.sa, "k30")->data, "b-newer");
    EXPECT_EQ(get(p.sa, "k40")->data, "a-side");  // concurrent versions are left alone
    EXPECT_EQ(get(p.sb, "k40")->data, "b-side");
    EXPECT_EQ(ae.keysRepaired(), 22u);
    EXPECT_EQ(ae.syncsCompleted(), 1u);
}

TEST(AntiEntropySync, EmptyReplacementNodePullsEverything) {
    // Regression: the old loop returned early when the local tree was empty, so
    // a freshly replaced node, the one that most needs repair, never pulled.
    Pair p;
    for (int i = 0; i < 300; ++i)
        put(p.sb, "key" + std::to_string(i), version("v", {{"node2", 1}}));
    auto r = p.thread().syncWith(p.b);
    EXPECT_EQ(r.pulled, 300u);
    EXPECT_EQ(r.pushed, 0u);
    EXPECT_TRUE(p.converged());
}

TEST(AntiEntropySync, IdenticalReplicasExchangeTreesOnly) {
    Pair p;
    for (int i = 0; i < 50; ++i) {
        const auto v = version("same", {{"node1", 1}});
        put(p.sa, "k" + std::to_string(i), v);
        put(p.sb, "k" + std::to_string(i), v);
    }
    auto r = p.thread().syncWith(p.b);
    EXPECT_TRUE(r.exchanged);
    EXPECT_EQ(r.differing_ranges, 0u);
    EXPECT_EQ(p.pulls, 0);
}

TEST(AntiEntropySync, UnreachablePeerChangesNothing) {
    Pair p;
    put(p.sb, "k", version("v", {{"node2", 1}}));
    p.b_reachable = false;
    auto ae = p.thread();
    auto r = ae.syncWith(p.b);
    EXPECT_FALSE(r.exchanged);
    EXPECT_FALSE(get(p.sa, "k").has_value());
    EXPECT_EQ(ae.syncsCompleted(), 0u);
}

TEST(AntiEntropySync, KeysWeDoNotOwnAreIgnored) {
    // 5 nodes, N=3: b also holds keys whose owners don't include a (say, left
    // over from an old ring). Even if b sends them, a must not take them.
    Pair p(5);
    p.filter_on_b = false;
    int shared = 0;
    for (int i = 0; i < 300; ++i) {
        const std::string key = "key" + std::to_string(i);
        put(p.sb, key, version("v", {{"node2", 1}}));
        if (sharedKey(p.router, key, "node1", "node2", 3)) ++shared;
    }
    auto r = p.thread().syncWith(p.b);
    EXPECT_EQ(r.pulled, static_cast<size_t>(shared));
    size_t stored = 0;
    p.sa.forEach([&](const std::string &key, const std::string &) {
        EXPECT_TRUE(sharedKey(p.router, key, "node1", "node2", 3)) << key;
        ++stored;
    });
    EXPECT_EQ(stored, static_cast<size_t>(shared));
}

TEST(AntiEntropySync, LargeRepairsArriveInBoundedPulls) {
    Pair p;
    for (int i = 0; i < 5000; ++i)
        put(p.sb, "key" + std::to_string(i), version("v", {{"node2", 1}}));
    auto r = p.thread().syncWith(p.b);
    EXPECT_EQ(r.pulled, 5000u);
    EXPECT_GT(p.pulls, 1);
    for (size_t leaves : p.pull_leaves) EXPECT_LE(leaves, AntiEntropyThread::kMaxLeavesPerPull);
    EXPECT_TRUE(p.converged());
}
