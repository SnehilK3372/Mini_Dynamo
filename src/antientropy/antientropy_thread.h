#pragma once

#include <atomic>
#include <chrono>
#include <functional>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "../node_info.h"
#include "../storage/storage_engine.h"
#include "../versioned_value.h"
#include "merkle_tree.h"
#include "sync.h"

class Router;
class Metrics;

// Periodic anti-entropy. Each round picks a random peer and compares Merkle trees
// of the keys the two nodes share (see sync.h). Where leaves differ, it fetches
// the peer's keys in those ranges and repairs both sides: takes versions that are
// newer than ours, pushes versions that are newer than theirs, and pushes keys
// the peer is missing. This catches divergence that read repair never sees,
// because read repair only fixes keys that somebody reads.
class AntiEntropyThread {
   public:
    // Fetches the peer's tree of keys it shares with us. nullopt on failure.
    using ExchangeTreeFn = std::function<std::optional<MerkleTree>(const NodeInfo &peer)>;

    // Fetches the peer's shared keys whose hash falls in `ranges`. nullopt on failure.
    using PullKeysFn = std::function<std::optional<antientropy::KeyValues>(
        const NodeInfo &peer, const std::vector<antientropy::KeyRange> &ranges)>;

    // Writes one key to the peer (a normal replica write). True on success.
    using PushKeyFn = std::function<bool(const NodeInfo &peer, const std::string &key,
                                         const VersionedValue &value)>;

    // One pull request covers at most this many leaves (1/64 of the key space at
    // depth 15), so even a node that differs everywhere fetches its peer's data
    // in bounded pieces instead of one reply that could exceed the frame limit.
    static constexpr size_t kMaxLeavesPerPull = 512;

    AntiEntropyThread(const NodeInfo &self, Router *router, StorageEngine *storage,
                      ExchangeTreeFn exchange_fn, PullKeysFn pull_fn, PushKeyFn push_fn,
                      std::chrono::seconds interval = std::chrono::seconds(300), int replicas = 3,
                      Metrics *metrics = nullptr);
    ~AntiEntropyThread();

    void start();
    void stop();

    // What one exchange with one peer did.
    struct SyncResult {
        bool exchanged = false;       // got the peer's tree
        size_t differing_ranges = 0;  // contiguous key ranges whose leaves differed
        size_t pulled = 0;            // keys we stored from the peer
        size_t pushed = 0;            // keys we wrote to the peer
        size_t concurrent = 0;        // concurrent versions left alone
    };

    // One exchange with `peer`. tick() calls this with a random peer; tests call
    // it directly.
    SyncResult syncWith(const NodeInfo &peer);

    uint64_t syncsCompleted() const { return syncs_.load(std::memory_order_relaxed); }
    uint64_t keysRepaired() const { return keys_repaired_.load(std::memory_order_relaxed); }

   private:
    void run();
    void tick();
    void countRepair();

    NodeInfo self_;
    Router *router_;
    StorageEngine *storage_;
    ExchangeTreeFn exchange_fn_;
    PullKeysFn pull_fn_;
    PushKeyFn push_fn_;
    std::chrono::seconds interval_;
    int replicas_;
    Metrics *metrics_;

    std::atomic<bool> running_{false};
    std::thread thread_;
    std::atomic<uint64_t> syncs_{0};
    std::atomic<uint64_t> keys_repaired_{0};
};
