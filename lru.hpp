#pragma once
// LRU cache = custom hash table (key -> Node*) + intrusive doubly linked list.
// The most recently used node sits right after head_, the least recently used
// right before tail_. Sentinels live inside the object, so there are no
// null-pointer edge cases. get / put / erase / evict are all O(1).
#include <cstddef>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "minikv/common.hpp"
#include "minikv/hashtable.hpp"

namespace minikv {

struct Node {
    std::string key;
    std::string value;
    int64_t expires_at_ms = kNoExpiry;
    Node* prev = nullptr;
    Node* next = nullptr;
};

class LRUCache {
public:
    explicit LRUCache(size_t capacity) : capacity_(capacity) {
        if (capacity < 1) throw std::invalid_argument("capacity must be >= 1");
        reset_links();
    }
    ~LRUCache() { clear(); }

    LRUCache(const LRUCache&) = delete;
    LRUCache& operator=(const LRUCache&) = delete;

    // Lookup and mark as most recently used.
    Node* get(std::string_view key) {
        Node* n = peek(key);
        if (n == nullptr) return nullptr;
        unlink(n);
        push_front(n);
        return n;
    }

    // Lookup WITHOUT touching recency.
    Node* peek(std::string_view key) {
        Node** slot = map_.find(key);
        return slot != nullptr ? *slot : nullptr;
    }

    // Insert or update (becomes MRU). Returns the keys evicted to make room.
    std::vector<std::string> put(const std::string& key, const std::string& value,
                                 int64_t expires_at_ms) {
        if (Node* n = peek(key)) {
            n->value = value;
            n->expires_at_ms = expires_at_ms;
            unlink(n);
            push_front(n);
            return {};
        }
        auto n = std::make_unique<Node>();
        n->key = key;
        n->value = value;
        n->expires_at_ms = expires_at_ms;
        map_.put(key, n.get());        // if this throws, unique_ptr frees the node
        push_front(n.release());
        return trim();
    }

    // Evict least-recently-used entries until size() <= capacity().
    std::vector<std::string> trim() {
        std::vector<std::string> evicted;
        while (map_.size() > capacity_) {
            Node* lru = tail_.prev;
            unlink(lru);
            map_.remove(lru->key);
            evicted.push_back(std::move(lru->key));
            delete lru;
        }
        return evicted;
    }

    bool erase(std::string_view key) {
        Node* n = peek(key);
        if (n == nullptr) return false;
        unlink(n);
        map_.remove(key);
        delete n;
        return true;
    }

    void clear() noexcept {
        for (Node* n = head_.next; n != &tail_;) {
            Node* next = n->next;
            delete n;
            n = next;
        }
        map_.clear();
        reset_links();
    }

    // Visit nodes from least to most recently used.
    template <typename F>
    void for_each_lru_first(F&& fn) const {
        for (const Node* n = tail_.prev; n != &head_; n = n->prev) fn(*n);
    }

    size_t size() const noexcept { return map_.size(); }
    size_t capacity() const noexcept { return capacity_; }
    void set_capacity(size_t c) {
        if (c < 1) throw std::invalid_argument("capacity must be >= 1");
        capacity_ = c;
    }
    size_t bucket_count() const noexcept { return map_.bucket_count(); }
    double load_factor() const noexcept { return map_.load_factor(); }

private:
    void reset_links() noexcept {
        head_.prev = nullptr;
        head_.next = &tail_;
        tail_.prev = &head_;
        tail_.next = nullptr;
    }
    static void unlink(Node* n) noexcept {
        n->prev->next = n->next;
        n->next->prev = n->prev;
    }
    void push_front(Node* n) noexcept {
        n->prev = &head_;
        n->next = head_.next;
        head_.next->prev = n;
        head_.next = n;
    }

    size_t capacity_;
    HashTable<Node*> map_;
    Node head_;
    Node tail_;
};

}  // namespace minikv
