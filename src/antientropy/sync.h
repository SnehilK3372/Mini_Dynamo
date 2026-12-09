#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "../storage/storage_engine.h"
#include "../versioned_value.h"
#include "merkle_tree.h"

class Router;

// The pieces of a Merkle anti-entropy exchange that both sides share, kept free
// of sockets so the same code runs in the node (src/node.cpp, src/main.cpp) and
// in the in-process tests.
//
// An exchange between this node and a peer covers only the keys BOTH should
// hold: keys whose first `n` owners on the ring include both nodes. With more
// nodes than replicas, two nodes share only part of their data; comparing whole
// stores would flag every key one of them doesn't own as a difference.
namespace antientropy {

using KeyRange = std::pair<uint64_t, uint64_t>;  // inclusive [first, last] of hash64(key)
using KeyValues = std::vector<std::pair<std::string, VersionedValue>>;

// True if `a` and `b` are both among the first `n` owners of `key`.
bool sharedKey(Router &router, const std::string &key, const std::string &a, const std::string &b,
               int n);

// Merkle tree over the keys this node shares with `peer`. A key lands in the
// leaf picked by hash64(key); its contribution hashes the key together with the
// stored bytes, so two keys that swap values still change the tree.
MerkleTree buildSharedTree(StorageEngine &storage, Router &router, const std::string &self_id,
                           const std::string &peer_id, int n);

// Shared keys whose hash64(key) falls in any of `ranges`.
KeyValues collectKeys(StorageEngine &storage, Router &router, const std::string &self_id,
                      const std::string &peer_id, int n, const std::vector<KeyRange> &ranges);

// Merges adjacent differing leaves into contiguous ranges, so a peer is asked
// for "leaves 10-40" once rather than 31 times. No range spans more than
// `max_leaves` leaves, which bounds how many keys one reply can carry.
std::vector<KeyRange> coalesce(const std::vector<MerkleTree::DiffRange> &diffs,
                               size_t max_leaves = static_cast<size_t>(-1));

// Leaves of a depth-15 tree covered by a range made from whole leaves.
size_t leavesIn(const KeyRange &range);

// Wire encodings. All are '|'-free so they fit in one protocol field.
//   tree:   non-zero leaves only, "leaf:hexhash,leaf:hexhash"; "" for an empty tree
//   ranges: "hexfirst-hexlast,..."
//   keys:   "b64key:b64(serialized VersionedValue),..."
std::string encodeTree(const MerkleTree &tree);
std::optional<MerkleTree> decodeTree(const std::string &s);
std::string encodeRanges(const std::vector<KeyRange> &ranges);
std::optional<std::vector<KeyRange>> decodeRanges(const std::string &s);
std::string encodeKeys(const KeyValues &kvs);
std::optional<KeyValues> decodeKeys(const std::string &s);

}  // namespace antientropy
