#include "minikv/store.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <climits>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace minikv {

int64_t system_now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

bool glob_match(std::string_view p, std::string_view t) {
    constexpr size_t npos = std::string_view::npos;
    size_t pi = 0, ti = 0, star = npos, mark = 0;
    while (ti < t.size()) {
        if (pi < p.size() && p[pi] == '*') {
            star = pi++;
            mark = ti;
        } else if (pi < p.size() && (p[pi] == '?' || p[pi] == t[ti])) {
            ++pi;
            ++ti;
        } else if (star != npos) {      // backtrack: let the last '*' swallow one more char
            pi = star + 1;
            ti = ++mark;
        } else {
            return false;
        }
    }
    while (pi < p.size() && p[pi] == '*') ++pi;
    return pi == p.size();
}

namespace {
void check_key(const std::string& key) {
    if (key.empty()) throw std::invalid_argument("key must be non-empty");
}
int64_t seconds_to_ms(double s) {
    const double ms = std::min(s * 1000.0, 9e15);       // clamp: avoid int64 overflow
    return std::max<int64_t>(1, std::llround(ms));
}
}  // namespace

// ===================== construction / persistence =========================
KVStore::KVStore(StoreOptions opts) : opts_(std::move(opts)), cache_(opts_.capacity) {
    if (!opts_.clock) opts_.clock = system_now_ms;
    if (!opts_.path.empty()) {
        aof_ = std::make_unique<AppendOnlyFile>(opts_.path, opts_.fsync);
        load();
    }
}

KVStore::~KVStore() {
    try {
        close();
    } catch (...) {
    }
}

void KVStore::log(AofOp op, std::string_view key, std::string_view value, int64_t exp) {
    if (!aof_ || replaying_) return;
    aof_->append(op, key, value, exp);
    ++aof_ops_;
    if (aof_ops_ >= opts_.compact_min_ops && aof_ops_ > 4 * std::max<size_t>(cache_.size(), 1))
        compact_locked();
}

// Rebuild state by replaying the log. Capacity is lifted during replay: GETs
// aren't logged, so replay can't know true recency. Evictions were logged as
// DEL records, and those are what reproduce the original key set exactly.
void KVStore::load() {
    replaying_ = true;
    const size_t saved_capacity = cache_.capacity();
    cache_.set_capacity(std::numeric_limits<size_t>::max());
    const int64_t t = now();
    size_t ops = 0;
    aof_->replay([&](const AofRecord& r) {
        ++ops;
        apply(r, t);
    });
    cache_.set_capacity(saved_capacity);
    replaying_ = false;
    aof_ops_ = ops;
    evictions_ += cache_.trim().size();       // capacity may have been lowered since last run
    if (ops > 0) compact_locked();            // drop dead history and expired keys
}

void KVStore::apply(const AofRecord& r, int64_t t) {
    switch (r.op) {
        case AofOp::Set:
            if (r.expires_at_ms != kNoExpiry && r.expires_at_ms <= t)
                cache_.erase(r.key);
            else
                cache_.put(r.key, r.value, r.expires_at_ms);
            break;
        case AofOp::Del:
            cache_.erase(r.key);
            break;
        case AofOp::Expire:
            if (Node* n = cache_.peek(r.key)) {
                if (r.expires_at_ms != kNoExpiry && r.expires_at_ms <= t)
                    cache_.erase(r.key);
                else
                    n->expires_at_ms = r.expires_at_ms;
            }
            break;
        case AofOp::Flush:
            cache_.clear();
            break;
    }
}

// Rewrite the log as one SET per live key in LRU -> MRU order, so recency
// survives a restart.
void KVStore::compact_locked() {
    if (!aof_) return;
    purge_locked();
    aof_->begin_rewrite();
    try {
        cache_.for_each_lru_first([&](const Node& n) {
            aof_->rewrite_add(AofOp::Set, n.key, n.value, n.expires_at_ms);
        });
        aof_->commit_rewrite();
    } catch (...) {
        aof_->abort_rewrite();
        throw;
    }
    aof_ops_ = cache_.size();
}

// ===================== internal helpers ===================================
Node* KVStore::live_node(std::string_view key, bool promote) {
    Node* n = promote ? cache_.get(key) : cache_.peek(key);
    if (n == nullptr) return nullptr;
    if (is_expired(*n)) {                     // lazy expiration
        cache_.erase(key);
        ++expired_;
        return nullptr;
    }
    return n;
}

void KVStore::set_abs(const std::string& key, const std::string& value, int64_t exp) {
    const std::vector<std::string> evicted = cache_.put(key, value, exp);
    log(AofOp::Set, key, value, exp);
    for (const std::string& k : evicted) {
        ++evictions_;
        log(AofOp::Del, k, {}, kNoExpiry);
    }
}

bool KVStore::del_locked(const std::string& key) {
    Node* n = cache_.peek(key);
    if (n == nullptr) return false;
    const bool was_live = !is_expired(*n);
    cache_.erase(key);
    if (!was_live) {
        ++expired_;
        return false;
    }
    log(AofOp::Del, key, {}, kNoExpiry);
    return true;
}

size_t KVStore::purge_locked() {
    std::vector<std::string> dead;
    cache_.for_each_lru_first([&](const Node& n) {
        if (is_expired(n)) dead.push_back(n.key);
    });
    for (const std::string& k : dead) cache_.erase(k);
    expired_ += dead.size();
    return dead.size();
}

// ===================== public API =========================================
void KVStore::set(const std::string& key, const std::string& value, std::optional<double> ttl) {
    check_key(key);
    if (ttl && !(*ttl > 0)) throw std::invalid_argument("ttl must be positive");
    std::lock_guard<std::mutex> lk(mu_);
    const int64_t exp = ttl ? now() + seconds_to_ms(*ttl) : kNoExpiry;
    set_abs(key, value, exp);
}

std::optional<std::string> KVStore::get(const std::string& key) {
    std::lock_guard<std::mutex> lk(mu_);
    Node* n = live_node(key, true);
    if (n == nullptr) {
        ++misses_;
        return std::nullopt;
    }
    ++hits_;
    return n->value;
}

bool KVStore::del(const std::string& key) {
    std::lock_guard<std::mutex> lk(mu_);
    return del_locked(key);
}

bool KVStore::exists(const std::string& key) {
    std::lock_guard<std::mutex> lk(mu_);
    return live_node(key, false) != nullptr;
}

bool KVStore::expire(const std::string& key, double seconds) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!(seconds > 0)) return del_locked(key);
    Node* n = live_node(key, false);
    if (n == nullptr) return false;
    n->expires_at_ms = now() + seconds_to_ms(seconds);
    log(AofOp::Expire, key, {}, n->expires_at_ms);
    return true;
}

bool KVStore::persist(const std::string& key) {
    std::lock_guard<std::mutex> lk(mu_);
    Node* n = live_node(key, false);
    if (n == nullptr || n->expires_at_ms == kNoExpiry) return false;
    n->expires_at_ms = kNoExpiry;
    log(AofOp::Expire, key, {}, kNoExpiry);
    return true;
}

long long KVStore::ttl(const std::string& key) {
    std::lock_guard<std::mutex> lk(mu_);
    Node* n = live_node(key, false);
    if (n == nullptr) return -2;
    if (n->expires_at_ms == kNoExpiry) return -1;
    const int64_t remaining_ms = n->expires_at_ms - now();
    return std::max<int64_t>(0, (remaining_ms + 999) / 1000);   // round up to whole seconds
}

long long KVStore::incr(const std::string& key, long long by) {
    check_key(key);
    std::lock_guard<std::mutex> lk(mu_);
    Node* n = live_node(key, true);
    long long cur = 0;
    int64_t exp = kNoExpiry;
    if (n != nullptr) {
        const char* first = n->value.data();
        const char* last = first + n->value.size();
        const auto [ptr, ec] = std::from_chars(first, last, cur);
        if (ec != std::errc() || ptr != last) throw std::invalid_argument("value is not an integer");
        exp = n->expires_at_ms;                  // INCR keeps the TTL
    }
    if ((by > 0 && cur > LLONG_MAX - by) || (by < 0 && cur < LLONG_MIN - by))
        throw std::out_of_range("increment would overflow");
    const long long next = cur + by;
    set_abs(key, std::to_string(next), exp);     // note: n is invalid after this call
    return next;
}

std::vector<std::string> KVStore::keys(const std::string& pattern) {
    std::lock_guard<std::mutex> lk(mu_);
    purge_locked();
    std::vector<std::string> out;
    cache_.for_each_lru_first([&](const Node& n) {
        if (glob_match(pattern, n.key)) out.push_back(n.key);
    });
    std::sort(out.begin(), out.end());
    return out;
}

size_t KVStore::dbsize() {
    std::lock_guard<std::mutex> lk(mu_);
    purge_locked();
    return cache_.size();
}

size_t KVStore::purge_expired() {
    std::lock_guard<std::mutex> lk(mu_);
    return purge_locked();
}

void KVStore::flush() {
    std::lock_guard<std::mutex> lk(mu_);
    cache_.clear();
    log(AofOp::Flush, {}, {}, kNoExpiry);
}

void KVStore::compact() {
    std::lock_guard<std::mutex> lk(mu_);
    compact_locked();
}

StoreInfo KVStore::info() {
    std::lock_guard<std::mutex> lk(mu_);
    StoreInfo i;
    i.keys = cache_.size();
    i.capacity = cache_.capacity();
    i.hits = hits_;
    i.misses = misses_;
    i.hit_rate = (hits_ + misses_) ? static_cast<double>(hits_) / static_cast<double>(hits_ + misses_) : 0.0;
    i.evictions = evictions_;
    i.expired = expired_;
    i.aof_records = aof_ops_;
    i.corrupt_lines = aof_ ? aof_->corrupt_lines() : 0;
    i.persistent = aof_ != nullptr;
    i.buckets = cache_.bucket_count();
    i.load_factor = cache_.load_factor();
    return i;
}

void KVStore::close() {
    std::lock_guard<std::mutex> lk(mu_);
    if (aof_) {
        compact_locked();
        aof_->close();
    }
}

}  // namespace minikv
