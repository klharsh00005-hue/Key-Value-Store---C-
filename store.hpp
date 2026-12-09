#pragma once
// KVStore: the public database API.
//   LRUCache (custom hash table + doubly linked list)  -> storage + eviction
//   TTL (lazy expiry on access, sweep on scans)
//   AppendOnlyFile                                     -> durability
// All public methods are thread-safe (one mutex).
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "minikv/aof.hpp"
#include "minikv/common.hpp"
#include "minikv/lru.hpp"

namespace minikv {

using ClockFn = std::function<int64_t()>;   // returns ms since epoch

int64_t system_now_ms();

// Glob matching with '*' (any run) and '?' (any one char).
bool glob_match(std::string_view pattern, std::string_view text);

struct StoreOptions {
    std::string path;               // empty = pure in-memory, no persistence
    size_t capacity = 10'000;       // max keys before LRU eviction
    bool fsync = false;             // fsync after every write (slower, safer)
    ClockFn clock;                  // injectable for tests; default = system clock
    size_t compact_min_ops = 1000;  // don't auto-compact tiny logs
};

struct StoreInfo {
    size_t keys = 0;
    size_t capacity = 0;
    uint64_t hits = 0;
    uint64_t misses = 0;
    double hit_rate = 0.0;
    uint64_t evictions = 0;
    uint64_t expired = 0;
    size_t aof_records = 0;
    size_t corrupt_lines = 0;
    bool persistent = false;
    size_t buckets = 0;
    double load_factor = 0.0;
};

class KVStore {
public:
    explicit KVStore(StoreOptions opts = {});
    ~KVStore();                     // compacts and closes the log

    KVStore(const KVStore&) = delete;
    KVStore& operator=(const KVStore&) = delete;

    // Throws std::invalid_argument on an empty key or non-positive ttl.
    void set(const std::string& key, const std::string& value,
             std::optional<double> ttl_seconds = std::nullopt);
    std::optional<std::string> get(const std::string& key);
    bool del(const std::string& key);
    bool exists(const std::string& key);
    bool expire(const std::string& key, double seconds);
    bool persist(const std::string& key);                 // remove TTL
    long long ttl(const std::string& key);                // -2 missing, -1 no expiry, else seconds
    // Throws std::invalid_argument (not an integer) / std::out_of_range (overflow).
    long long incr(const std::string& key, long long by = 1);
    std::vector<std::string> keys(const std::string& pattern = "*");
    size_t dbsize();
    size_t purge_expired();
    void flush();
    void compact();
    StoreInfo info();
    void close();

private:
    // ---- everything below assumes mu_ is held ----
    int64_t now() const { return opts_.clock(); }
    bool is_expired(const Node& n) const {
        return n.expires_at_ms != kNoExpiry && n.expires_at_ms <= now();
    }
    Node* live_node(std::string_view key, bool promote);
    void set_abs(const std::string& key, const std::string& value, int64_t expires_at_ms);
    bool del_locked(const std::string& key);
    size_t purge_locked();
    void compact_locked();
    void log(AofOp op, std::string_view key, std::string_view value, int64_t exp);
    void load();
    void apply(const AofRecord& rec, int64_t now_ms);

    StoreOptions opts_;
    LRUCache cache_;
    std::unique_ptr<AppendOnlyFile> aof_;
    size_t aof_ops_ = 0;
    bool replaying_ = false;
    uint64_t hits_ = 0, misses_ = 0, evictions_ = 0, expired_ = 0;
    std::mutex mu_;
};

}  // namespace minikv
