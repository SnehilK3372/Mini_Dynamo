// Micro-benchmark of the coordinator's quorum write path, with no network.
//
// A fake ReplicaClient acknowledges every write after a fixed delay (simulating
// a replica round trip), so the numbers isolate what the coordinator itself
// costs per request: building the version, fanning out to N-1 peers, and
// waiting for W acknowledgements.
//
// Usage: coordinator_bench [client_threads=8] [seconds=3] [replica_delay_us=200]
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

#include "coordinator.h"
#include "metrics.h"
#include "router.h"
#include "storage/in_memory_storage.h"

using Clock = std::chrono::steady_clock;

namespace {

class DelayedAckClient : public ReplicaClient {
   public:
    explicit DelayedAckClient(std::chrono::microseconds delay) : delay_(delay) {}

    ReplicaWriteResult writeReplica(const NodeInfo &, const std::string &, const VersionedValue &,
                                    std::chrono::milliseconds) override {
        inflight_.fetch_add(1);
        if (delay_.count() > 0) std::this_thread::sleep_for(delay_);
        inflight_.fetch_sub(1);
        return {true};
    }
    ReplicaReadResult readReplica(const NodeInfo &, const std::string &,
                                  std::chrono::milliseconds) override {
        return {true, false, {}};
    }
    ~DelayedAckClient() override {
        while (inflight_.load() > 0) std::this_thread::yield();
    }

   private:
    std::chrono::microseconds delay_;
    std::atomic<int> inflight_{0};
};

double percentile(std::vector<double> &v, double p) {
    if (v.empty()) return 0.0;
    size_t i = static_cast<size_t>(p * (v.size() - 1));
    std::nth_element(v.begin(), v.begin() + i, v.end());
    return v[i];
}

}  // namespace

int main(int argc, char **argv) {
    const int clients = argc > 1 ? std::atoi(argv[1]) : 8;
    const int seconds = argc > 2 ? std::atoi(argv[2]) : 3;
    const int delay_us = argc > 3 ? std::atoi(argv[3]) : 200;

    Router router;
    for (const char *id : {"node1", "node2", "node3"})
        router.addPhysicalNode(NodeInfo(id, id, 5000));
    InMemoryStorageEngine storage;
    InMemoryMetrics metrics;
    DelayedAckClient replicas{std::chrono::microseconds(delay_us)};
    QuorumConfig cfg;  // N=3, W=2, 500 ms timeout

    std::atomic<long> ok{0}, failed{0};
    std::vector<std::vector<double>> lat(clients);
    {
        Coordinator coord(NodeInfo("node1", "node1", 5000), &router, &storage, &replicas, &metrics,
                          cfg);
        const auto end = Clock::now() + std::chrono::seconds(seconds);
        std::vector<std::thread> ts;
        for (int c = 0; c < clients; ++c) {
            ts.emplace_back([&, c] {
                long i = 0;
                while (Clock::now() < end) {
                    const std::string key =
                        "k" + std::to_string(c) + "-" + std::to_string(i++ % 1000);
                    const auto t0 = Clock::now();
                    PutResult r = coord.coordinatePut(key, "value", {}, 3, 2);
                    lat[c].push_back(
                        std::chrono::duration<double, std::micro>(Clock::now() - t0).count());
                    (r.ok ? ok : failed).fetch_add(1);
                }
            });
        }
        for (auto &t : ts) t.join();
    }  // coordinator drains its background work here

    std::vector<double> all;
    for (auto &v : lat) all.insert(all.end(), v.begin(), v.end());
    std::printf("clients=%d delay=%dus  puts/s=%.0f  p50=%.0fus  p99=%.0fus  failed=%ld\n", clients,
                delay_us, ok.load() / static_cast<double>(seconds), percentile(all, 0.50),
                percentile(all, 0.99), failed.load());
    return failed.load() == 0 ? 0 : 1;
}
