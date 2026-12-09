#include "sync.h"

#include <algorithm>
#include <cstdlib>

#include "../base64.h"
#include "../router.h"
#include "../util.h"

namespace antientropy {

namespace {

std::vector<std::string> split(const std::string &s, char sep) {
    std::vector<std::string> out;
    if (s.empty()) return out;
    size_t start = 0;
    while (true) {
        size_t pos = s.find(sep, start);
        out.push_back(s.substr(start, pos - start));
        if (pos == std::string::npos) break;
        start = pos + 1;
    }
    return out;
}

std::string hex(uint64_t v) {
    static const char *digits = "0123456789abcdef";
    std::string out(16, '0');
    for (int i = 15; i >= 0; --i, v >>= 4) out[static_cast<size_t>(i)] = digits[v & 0xf];
    return out;
}

std::optional<uint64_t> parseHex(const std::string &s) {
    if (s.empty() || s.size() > 16) return std::nullopt;
    uint64_t v = 0;
    for (char c : s) {
        v <<= 4;
        if (c >= '0' && c <= '9') {
            v |= static_cast<uint64_t>(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            v |= static_cast<uint64_t>(c - 'a' + 10);
        } else {
            return std::nullopt;
        }
    }
    return v;
}

std::optional<size_t> parseIndex(const std::string &s) {
    if (s.empty() || s.size() > 9) return std::nullopt;
    size_t v = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return std::nullopt;
        v = v * 10 + static_cast<size_t>(c - '0');
    }
    return v;
}

uint64_t contribution(const std::string &key, const std::string &stored) {
    return hash64(key + '\0' + stored);
}

}  // namespace

bool sharedKey(Router &router, const std::string &key, const std::string &a, const std::string &b,
               int n) {
    bool has_a = false, has_b = false;
    for (const auto &owner : router.findOwners(key, n)) {
        has_a = has_a || owner.node_id == a;
        has_b = has_b || owner.node_id == b;
    }
    return has_a && has_b;
}

MerkleTree buildSharedTree(StorageEngine &storage, Router &router, const std::string &self_id,
                           const std::string &peer_id, int n) {
    MerkleTree tree;
    storage.forEach([&](const std::string &key, const std::string &stored) {
        if (sharedKey(router, key, self_id, peer_id, n)) {
            tree.insert(hash64(key), contribution(key, stored));
        }
    });
    tree.build();
    return tree;
}

KeyValues collectKeys(StorageEngine &storage, Router &router, const std::string &self_id,
                      const std::string &peer_id, int n, const std::vector<KeyRange> &ranges) {
    KeyValues out;
    if (ranges.empty()) return out;
    storage.forEach([&](const std::string &key, const std::string &stored) {
        const uint64_t h = hash64(key);
        const bool in_range = std::any_of(ranges.begin(), ranges.end(), [h](const KeyRange &r) {
            return h >= r.first && h <= r.second;
        });
        if (in_range && sharedKey(router, key, self_id, peer_id, n)) {
            out.emplace_back(key, VersionedValue::deserialize(stored));
        }
    });
    return out;
}

std::vector<KeyRange> coalesce(const std::vector<MerkleTree::DiffRange> &diffs, size_t max_leaves) {
    std::vector<MerkleTree::DiffRange> sorted = diffs;
    std::sort(sorted.begin(), sorted.end(),
              [](const auto &x, const auto &y) { return x.leaf_index < y.leaf_index; });
    std::vector<KeyRange> out;
    size_t prev_leaf = 0;
    size_t run = 0;  // leaves in out.back()
    for (const auto &d : sorted) {
        if (!out.empty() && d.leaf_index == prev_leaf + 1 && run < max_leaves) {
            out.back().second = d.range_end;
            ++run;
        } else {
            out.emplace_back(d.range_start, d.range_end);
            run = 1;
        }
        prev_leaf = d.leaf_index;
    }
    return out;
}

size_t leavesIn(const KeyRange &range) {
    constexpr int kShift = 64 - MerkleTree::kDefaultDepth;
    return static_cast<size_t>((range.second >> kShift) - (range.first >> kShift)) + 1;
}

std::string encodeTree(const MerkleTree &tree) {
    std::string out;
    for (size_t i = 0; i < tree.leafCount(); ++i) {
        const uint64_t h = tree.leafHash(i);
        if (h == 0) continue;
        if (!out.empty()) out += ',';
        out += std::to_string(i) + ':' + hex(h);
    }
    return out;
}

std::optional<MerkleTree> decodeTree(const std::string &s) {
    MerkleTree tree;
    for (const auto &item : split(s, ',')) {
        const size_t colon = item.find(':');
        if (colon == std::string::npos) return std::nullopt;
        auto leaf = parseIndex(item.substr(0, colon));
        auto h = parseHex(item.substr(colon + 1));
        if (!leaf || !h || *leaf >= tree.leafCount()) return std::nullopt;
        tree.setLeafHash(*leaf, *h);
    }
    tree.build();
    return tree;
}

std::string encodeRanges(const std::vector<KeyRange> &ranges) {
    std::string out;
    for (const auto &r : ranges) {
        if (!out.empty()) out += ',';
        out += hex(r.first) + '-' + hex(r.second);
    }
    return out;
}

std::optional<std::vector<KeyRange>> decodeRanges(const std::string &s) {
    std::vector<KeyRange> out;
    for (const auto &item : split(s, ',')) {
        const size_t dash = item.find('-');
        if (dash == std::string::npos) return std::nullopt;
        auto first = parseHex(item.substr(0, dash));
        auto last = parseHex(item.substr(dash + 1));
        if (!first || !last || *first > *last) return std::nullopt;
        out.emplace_back(*first, *last);
    }
    return out;
}

std::string encodeKeys(const KeyValues &kvs) {
    std::string out;
    for (const auto &[key, vv] : kvs) {
        if (!out.empty()) out += ',';
        out += base64::encode(key) + ':' + base64::encode(vv.serialize());
    }
    return out;
}

std::optional<KeyValues> decodeKeys(const std::string &s) {
    KeyValues out;
    for (const auto &item : split(s, ',')) {
        const size_t colon = item.find(':');
        if (colon == std::string::npos) return std::nullopt;
        out.emplace_back(base64::decode(item.substr(0, colon)),
                         VersionedValue::deserialize(base64::decode(item.substr(colon + 1))));
    }
    return out;
}

}  // namespace antientropy
