#include "antientropy_thread.h"

#include <algorithm>
#include <map>
#include <random>

#include "../metrics.h"
#include "../replica_ops.h"
#include "../router.h"
#include "../vector_clock.h"

AntiEntropyThread::AntiEntropyThread(const NodeInfo &self, Router *router, StorageEngine *storage,
                                     ExchangeTreeFn exchange_fn, PullKeysFn pull_fn,
                                     PushKeyFn push_fn, std::chrono::seconds interval, int replicas,
                                     Metrics *metrics)
    : self_(self),
      router_(router),
      storage_(storage),
      exchange_fn_(std::move(exchange_fn)),
      pull_fn_(std::move(pull_fn)),
      push_fn_(std::move(push_fn)),
      interval_(interval),
      replicas_(replicas),
      metrics_(metrics) {}

AntiEntropyThread::~AntiEntropyThread() { stop(); }

void AntiEntropyThread::start() {
    if (running_.exchange(true)) return;
    thread_ = std::thread(&AntiEntropyThread::run, this);
}

void AntiEntropyThread::stop() {
    running_ = false;
    if (thread_.joinable()) thread_.join();
}

void AntiEntropyThread::run() {
    while (running_) {
        // Sleep first, then tick (gives the cluster time to stabilize on startup).
        for (int i = 0; i < static_cast<int>(interval_.count()) && running_; ++i) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
        }
        if (!running_) break;
        tick();
    }
}

void AntiEntropyThread::tick() {
    std::vector<NodeInfo> peers;
    for (const auto &n : router_->getAllPhysicalNodes()) {
        if (n.node_id != self_.node_id) peers.push_back(n);
    }
    if (peers.empty()) return;

    static thread_local std::mt19937 rng(std::random_device{}());
    std::uniform_int_distribution<size_t> dist(0, peers.size() - 1);
    syncWith(peers[dist(rng)]);
}

void AntiEntropyThread::countRepair() {
    keys_repaired_.fetch_add(1, std::memory_order_relaxed);
    if (metrics_) metrics_->incAntiEntropyKeysRepaired();
}

AntiEntropyThread::SyncResult AntiEntropyThread::syncWith(const NodeInfo &peer) {
    SyncResult result;
    const std::string &self_id = self_.node_id;

    // An empty local tree is NOT a reason to skip: a freshly replaced node has
    // nothing yet, and is exactly the node that most needs to pull.
    MerkleTree ours =
        antientropy::buildSharedTree(*storage_, *router_, self_id, peer.node_id, replicas_);
    std::optional<MerkleTree> theirs = exchange_fn_(peer);
    if (!theirs) return result;  // peer unreachable or bad reply; try another next round
    result.exchanged = true;

    const std::vector<antientropy::KeyRange> ranges =
        antientropy::coalesce(MerkleTree::diff(ours, *theirs), kMaxLeavesPerPull);
    result.differing_ranges = ranges.size();

    size_t next = 0;
    while (next < ranges.size()) {
        // Gather ranges until the batch would cover more than kMaxLeavesPerPull leaves.
        std::vector<antientropy::KeyRange> batch;
        size_t leaves = 0;
        while (
            next < ranges.size() &&
            (batch.empty() || leaves + antientropy::leavesIn(ranges[next]) <= kMaxLeavesPerPull)) {
            leaves += antientropy::leavesIn(ranges[next]);
            batch.push_back(ranges[next++]);
        }

        std::optional<antientropy::KeyValues> remote = pull_fn_(peer, batch);
        if (!remote) return result;  // give up this round; the trees still differ next time

        // Our shared keys in the same ranges, to find what the peer is missing.
        std::map<std::string, VersionedValue> local;
        for (auto &[key, vv] : antientropy::collectKeys(*storage_, *router_, self_id, peer.node_id,
                                                        replicas_, batch)) {
            local.emplace(key, vv);
        }

        for (const auto &[key, remote_vv] : *remote) {
            // Our router decides what we hold; ignore keys we don't share with this
            // peer (their ring view may briefly differ from ours).
            if (!antientropy::sharedKey(*router_, key, self_id, peer.node_id, replicas_)) continue;

            auto mine = local.find(key);
            if (mine == local.end()) {
                replica_ops::applyReplicate(*storage_, key, remote_vv);
                ++result.pulled;
                countRepair();
                continue;
            }
            switch (VectorClock::compare(remote_vv.clock, mine->second.clock)) {
                case VectorClock::Ordering::A_DOMINATES:  // theirs is newer
                    replica_ops::applyReplicate(*storage_, key, remote_vv);
                    ++result.pulled;
                    countRepair();
                    break;
                case VectorClock::Ordering::B_DOMINATES:  // ours is newer
                    if (push_fn_(peer, key, mine->second)) {
                        ++result.pushed;
                        countRepair();
                    }
                    break;
                case VectorClock::Ordering::EQUAL:
                    break;
                case VectorClock::Ordering::CONCURRENT:
                    // Each replica keeps a single value, so there is nowhere to keep
                    // both; leave them for read-time sibling resolution.
                    ++result.concurrent;
                    break;
            }
            local.erase(mine);
        }

        // Whatever is left we have and the peer doesn't.
        for (const auto &[key, vv] : local) {
            if (push_fn_(peer, key, vv)) {
                ++result.pushed;
                countRepair();
            }
        }
    }

    syncs_.fetch_add(1, std::memory_order_relaxed);
    if (metrics_) metrics_->incAntiEntropySync();
    return result;
}
