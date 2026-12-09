#pragma once
// Custom hash table: separate chaining, FNV-1a hashing, power-of-two buckets,
// automatic resizing. No std::unordered_map / std::map is used for storage.
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace minikv {

struct Fnv1aHash {
    uint64_t operator()(std::string_view s) const noexcept {
        uint64_t h = 0xcbf29ce484222325ULL;
        for (unsigned char c : s) {
            h ^= c;
            h *= 0x100000001b3ULL;
        }
        return h;
    }
};

template <typename V, typename Hasher = Fnv1aHash>
class HashTable {
    struct Entry {
        std::string key;
        uint64_t hash;      // cached so resize never re-hashes
        V value;
        Entry* next;
    };

public:
    static constexpr size_t kMinCapacity = 16;

    explicit HashTable(size_t capacity = kMinCapacity, double max_load = 0.75)
        : buckets_(round_up_pow2(capacity), nullptr), max_load_(max_load) {}

    ~HashTable() { free_all(); }

    HashTable(const HashTable&) = delete;
    HashTable& operator=(const HashTable&) = delete;

    // Returns a pointer to the stored value, or nullptr. Average O(1).
    V* find(std::string_view key) noexcept {
        const uint64_t h = hasher_(key);
        for (Entry* e = buckets_[h & mask()]; e != nullptr; e = e->next)
            if (e->hash == h && e->key == key) return &e->value;
        return nullptr;
    }
    const V* find(std::string_view key) const noexcept {
        return const_cast<HashTable*>(this)->find(key);
    }
    bool contains(std::string_view key) const noexcept { return find(key) != nullptr; }

    // Insert or overwrite. Returns true if a new key was inserted.
    bool put(std::string_view key, V value) {
        const uint64_t h = hasher_(key);
        const size_t idx = h & mask();
        for (Entry* e = buckets_[idx]; e != nullptr; e = e->next) {
            if (e->hash == h && e->key == key) {
                e->value = std::move(value);
                return false;
            }
        }
        buckets_[idx] = new Entry{std::string(key), h, std::move(value), buckets_[idx]};
        ++size_;
        if (static_cast<double>(size_) / static_cast<double>(buckets_.size()) > max_load_)
            resize(buckets_.size() * 2);
        return true;
    }

    bool remove(std::string_view key) {
        const uint64_t h = hasher_(key);
        Entry** link = &buckets_[h & mask()];     // pointer-to-pointer: no "prev" special case
        while (*link != nullptr) {
            Entry* e = *link;
            if (e->hash == h && e->key == key) {
                *link = e->next;
                delete e;
                --size_;
                return true;
            }
            link = &e->next;
        }
        return false;
    }

    void clear() {
        free_all();
        buckets_.assign(kMinCapacity, nullptr);
    }

    size_t size() const noexcept { return size_; }
    size_t bucket_count() const noexcept { return buckets_.size(); }
    double load_factor() const noexcept {
        return static_cast<double>(size_) / static_cast<double>(buckets_.size());
    }

    template <typename F>
    void for_each(F&& fn) const {
        for (const Entry* head : buckets_)
            for (const Entry* e = head; e != nullptr; e = e->next) fn(e->key, e->value);
    }

private:
    size_t mask() const noexcept { return buckets_.size() - 1; }

    static size_t round_up_pow2(size_t n) {
        size_t cap = kMinCapacity;
        while (cap < n) cap <<= 1;
        return cap;
    }

    void resize(size_t new_cap) {
        std::vector<Entry*> fresh(new_cap, nullptr);
        for (Entry* head : buckets_) {
            while (head != nullptr) {
                Entry* next = head->next;
                const size_t i = head->hash & (new_cap - 1);
                head->next = fresh[i];
                fresh[i] = head;
                head = next;
            }
        }
        buckets_.swap(fresh);
    }

    void free_all() noexcept {
        for (Entry*& head : buckets_) {
            while (head != nullptr) {
                Entry* next = head->next;
                delete head;
                head = next;
            }
        }
        size_ = 0;
    }

    std::vector<Entry*> buckets_;
    size_t size_ = 0;
    double max_load_;
    [[no_unique_address]] Hasher hasher_{};
};

}  // namespace minikv
