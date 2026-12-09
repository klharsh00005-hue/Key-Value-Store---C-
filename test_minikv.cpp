// Dependency-free unit tests.  Build & run:  make test
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#include "minikv/commands.hpp"
#include "minikv/hashtable.hpp"
#include "minikv/lru.hpp"
#include "minikv/store.hpp"

using namespace minikv;
namespace fs = std::filesystem;

// ----------------------------- tiny test harness ---------------------------
struct TestFailure { std::string msg; };
struct TestCase { const char* name; std::function<void()> fn; };
static std::vector<TestCase>& registry() { static std::vector<TestCase> r; return r; }
struct Registrar { Registrar(const char* n, std::function<void()> f) { registry().push_back({n, std::move(f)}); } };

#define TEST(name)                                  \
    static void name();                             \
    static Registrar registrar_##name(#name, name); \
    static void name()

#define CHECK(cond)                                                                           \
    do {                                                                                      \
        if (!(cond))                                                                          \
            throw TestFailure{std::string(__FILE__) + ":" + std::to_string(__LINE__) +        \
                              ": CHECK(" #cond ") failed"};                                   \
    } while (0)

// ----------------------------- helpers -------------------------------------
using Opt = std::optional<std::string>;
static Opt some(const char* s) { return Opt(std::string(s)); }

struct FakeClock {
    int64_t t = 1'000'000;
    ClockFn fn() { return [this] { return t; }; }
};

struct TempDir {
    fs::path path;
    TempDir() {
        static int counter = 0;
        std::random_device rd;
        path = fs::temp_directory_path() / ("minikv_test_" + std::to_string(rd()) + "_" + std::to_string(counter++));
        fs::create_directories(path);
    }
    ~TempDir() { std::error_code ec; fs::remove_all(path, ec); }
    std::string file(const std::string& name) const { return (path / name).string(); }
};

static StoreOptions opts(const std::string& path, size_t capacity = 1000) {
    StoreOptions o;
    o.path = path;
    o.capacity = capacity;
    return o;
}

static size_t count_lines(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::string line;
    size_t n = 0;
    while (std::getline(in, line)) ++n;
    return n;
}

static void append_raw(const std::string& path, const std::string& text) {
    std::ofstream out(path, std::ios::binary | std::ios::app);
    out << text;
}

// ----------------------------- hash table ----------------------------------
TEST(hashtable_basic_ops) {
    HashTable<int> h;
    CHECK(h.put("a", 1));
    CHECK(h.put("b", 2));
    CHECK(!h.put("a", 10));                // overwrite, not a new key
    CHECK(h.size() == 2);
    CHECK(h.find("a") != nullptr && *h.find("a") == 10);
    CHECK(h.remove("a"));
    CHECK(!h.remove("a"));
    CHECK(!h.contains("a"));
    CHECK(h.find("missing") == nullptr);
}

TEST(hashtable_matches_unordered_map_under_random_load) {
    HashTable<int> h;
    std::unordered_map<std::string, int> ref;
    std::mt19937 rng(7);
    for (int i = 0; i < 20000; ++i) {
        const std::string k = "key" + std::to_string(rng() % 3000);
        if (rng() % 10 < 3) {
            CHECK(h.remove(k) == (ref.erase(k) > 0));
        } else {
            h.put(k, i);
            ref[k] = i;
        }
    }
    CHECK(h.size() == ref.size());
    size_t seen = 0;
    h.for_each([&](const std::string& k, int v) {
        ++seen;
        CHECK(ref.at(k) == v);
    });
    CHECK(seen == ref.size());
    CHECK(h.load_factor() <= 0.75);
    CHECK(h.bucket_count() > 16);          // it really did resize
}

struct ConstantHash {                       // worst case: everything collides
    uint64_t operator()(std::string_view) const noexcept { return 7; }
};

TEST(hashtable_survives_total_collisions) {
    HashTable<int, ConstantHash> h;
    for (int i = 0; i < 300; ++i) h.put("k" + std::to_string(i), i);
    for (int i = 0; i < 300; ++i) CHECK(*h.find("k" + std::to_string(i)) == i);
    for (int i = 0; i < 300; i += 2) CHECK(h.remove("k" + std::to_string(i)));
    CHECK(h.size() == 150);
    for (int i = 0; i < 300; ++i) CHECK((h.find("k" + std::to_string(i)) != nullptr) == (i % 2 == 1));
}

TEST(hashtable_clear_and_reuse) {
    HashTable<int> h;
    for (int i = 0; i < 1000; ++i) h.put(std::to_string(i), i);
    h.clear();
    CHECK(h.size() == 0 && h.bucket_count() == HashTable<int>::kMinCapacity);
    h.put("x", 1);
    CHECK(*h.find("x") == 1);
}

// ----------------------------- LRU -----------------------------------------
TEST(lru_evicts_least_recently_used) {
    LRUCache c(2);
    c.put("a", "1", kNoExpiry);
    c.put("b", "2", kNoExpiry);
    c.get("a");                             // b is now LRU
    const auto evicted = c.put("c", "3", kNoExpiry);
    CHECK(evicted.size() == 1 && evicted[0] == "b");
    CHECK(c.peek("b") == nullptr);
    CHECK(c.peek("a") != nullptr && c.peek("c") != nullptr);
}

TEST(lru_peek_does_not_promote) {
    LRUCache c(2);
    c.put("a", "1", kNoExpiry);
    c.put("b", "2", kNoExpiry);
    c.peek("a");
    c.put("c", "3", kNoExpiry);
    CHECK(c.peek("a") == nullptr);          // a was still the LRU entry
}

TEST(lru_update_existing_key_does_not_grow) {
    LRUCache c(2);
    c.put("a", "1", kNoExpiry);
    c.put("a", "2", kNoExpiry);
    CHECK(c.size() == 1 && c.peek("a")->value == "2");
}

TEST(lru_order_iteration_and_erase) {
    LRUCache c(5);
    for (const char* k : {"a", "b", "c", "d"}) c.put(k, k, kNoExpiry);
    c.get("a");                             // LRU -> MRU: b c d a
    CHECK(c.erase("c"));
    CHECK(!c.erase("c"));
    std::string order;
    c.for_each_lru_first([&](const Node& n) { order += n.key; });
    CHECK(order == "bda");
}

// ----------------------------- store (in memory) ---------------------------
TEST(store_ttl_expiry_and_incr_keeps_ttl) {
    FakeClock clk;
    StoreOptions o;
    o.clock = clk.fn();
    KVStore s(o);
    s.set("k", "v", 10.0);
    CHECK(s.ttl("k") == 10);
    clk.t += 11'000;
    CHECK(!s.get("k"));
    CHECK(s.ttl("k") == -2);

    CHECK(s.incr("n") == 1);
    CHECK(s.expire("n", 5));
    CHECK(s.incr("n", 4) == 5);
    CHECK(s.ttl("n") == 5);                 // INCR preserved the TTL
    CHECK(s.persist("n"));
    CHECK(s.ttl("n") == -1);

    s.set("bad", "abc");
    bool threw = false;
    try { s.incr("bad"); } catch (const std::invalid_argument&) { threw = true; }
    CHECK(threw);

    s.set("max", "9223372036854775807");
    threw = false;
    try { s.incr("max"); } catch (const std::out_of_range&) { threw = true; }
    CHECK(threw);
}

TEST(store_validates_input) {
    KVStore s;
    bool a = false, b = false;
    try { s.set("", "v"); } catch (const std::invalid_argument&) { a = true; }
    try { s.set("k", "v", 0.0); } catch (const std::invalid_argument&) { b = true; }
    CHECK(a && b);
}

TEST(store_lru_eviction_and_stats) {
    StoreOptions o;
    o.capacity = 2;
    KVStore s(o);
    s.set("a", "1");
    s.set("b", "2");
    s.get("a");
    s.set("c", "3");
    CHECK((s.keys() == std::vector<std::string>{"a", "c"}));
    const StoreInfo i = s.info();
    CHECK(i.evictions == 1 && i.hits == 1 && !i.persistent);
}

TEST(store_keys_glob_and_del) {
    KVStore s;
    s.set("user:1", "a");
    s.set("user:2", "b");
    s.set("order:1", "c");
    CHECK((s.keys("user:*") == std::vector<std::string>{"user:1", "user:2"}));
    CHECK((s.keys("?rder:?") == std::vector<std::string>{"order:1"}));
    CHECK(s.del("user:1") && !s.del("user:1"));
    CHECK(s.dbsize() == 2);
}

TEST(glob_match_cases) {
    CHECK(glob_match("*", ""));
    CHECK(glob_match("a*c", "abbbc"));
    CHECK(!glob_match("a*c", "abbbd"));
    CHECK(glob_match("*a*b*", "xxaxxbxx"));
    CHECK(glob_match("h?llo", "hello") && !glob_match("h?llo", "hllo"));
    CHECK(!glob_match("abc", "abcd"));
    CHECK(glob_match("a**", "a"));
}

// ----------------------------- persistence ---------------------------------
TEST(persist_roundtrip_with_nasty_bytes) {
    TempDir d;
    const std::string p = d.file("db.aof");
    const std::string weird = "quote \" tab\t newline\n cr\r backslash\\ utf8 h\xc3\xa9llo \xe2\x9c\x93";
    {
        KVStore s(opts(p));
        s.set("name", "ada lovelace");
        s.set("k\tey\nwith\\stuff", weird);
        s.set("gone", "x");
        s.del("gone");
    }
    KVStore s(opts(p));
    CHECK(s.get("name") == some("ada lovelace"));
    CHECK(s.get("k\tey\nwith\\stuff") == Opt(weird));
    CHECK(!s.get("gone"));
}

TEST(persist_recovers_after_crash_without_close) {
    TempDir d;
    const std::string p = d.file("db.aof"), crashed = d.file("crashed.aof");
    KVStore s(opts(p));
    s.set("a", "1");
    s.incr("a", 5);
    s.set("b", "2");
    s.del("b");
    fs::copy_file(p, crashed);              // every write is flushed, so this is what a crash leaves
    KVStore s2(opts(crashed));
    CHECK(s2.get("a") == some("6"));
    CHECK(!s2.get("b"));
}

TEST(persist_skips_torn_and_corrupt_lines) {
    TempDir d;
    const std::string p = d.file("db.aof");
    {
        KVStore s(opts(p));
        s.set("a", "1");
    }
    append_raw(p, "deadbeef SET\tx\ty\t-1\n");     // valid shape, wrong CRC
    append_raw(p, "0a1b2c3d SET\tb\t2");            // torn: no newline at all
    KVStore s(opts(p));
    CHECK(s.get("a") == some("1"));
    CHECK(!s.get("x") && !s.get("b"));
    CHECK(s.info().corrupt_lines == 2);
}

TEST(persist_appends_cleanly_after_torn_only_file) {
    TempDir d;
    const std::string p = d.file("db.aof"), crashed = d.file("crashed.aof");
    append_raw(p, "0a1b2c3d SET\tb\t2");            // file is nothing but a torn line
    KVStore s(opts(p));
    s.set("c", "3");                                // must not glue onto the torn line
    fs::copy_file(p, crashed);
    KVStore s2(opts(crashed));
    CHECK((s2.keys() == std::vector<std::string>{"c"}));
}

TEST(persist_evictions_survive_crash) {
    TempDir d;
    const std::string p = d.file("db.aof"), crashed = d.file("crashed.aof");
    KVStore s(opts(p, 2));
    s.set("a", "1");
    s.set("b", "2");
    s.get("a");
    s.set("c", "3");                                // evicts b
    fs::copy_file(p, crashed);
    KVStore s2(opts(crashed, 2));
    CHECK((s2.keys() == std::vector<std::string>{"a", "c"}));
}

TEST(persist_ttl_survives_restart) {
    TempDir d;
    const std::string p = d.file("db.aof");
    FakeClock clk;
    auto make = [&] { StoreOptions o = opts(p); o.clock = clk.fn(); return o; };
    { KVStore s(make()); s.set("session", "tok", 100.0); s.set("forever", "x"); }
    clk.t += 50'000;
    { KVStore s(make()); CHECK(s.ttl("session") == 50); }
    clk.t += 100'000;
    KVStore s(make());
    CHECK(!s.get("session"));
    CHECK(s.get("forever") == some("x"));
}

TEST(persist_compaction_shrinks_log) {
    TempDir d;
    const std::string p = d.file("db.aof");
    StoreOptions o = opts(p);
    o.compact_min_ops = 50;
    {
        KVStore s(o);
        for (int i = 0; i < 500; ++i) s.set("counter", std::to_string(i));
        CHECK(count_lines(p) < 100);                // auto-compaction kicked in
    }
    KVStore s(opts(p));
    CHECK(s.get("counter") == some("499"));
    CHECK(!fs::exists(p + ".tmp"));
}

TEST(persist_recency_preserved_after_clean_shutdown) {
    TempDir d;
    const std::string p = d.file("db.aof");
    {
        KVStore s(opts(p, 3));
        s.set("a", "1"); s.set("b", "2"); s.set("c", "3");
        s.get("a");                                 // LRU -> MRU: b c a
    }
    KVStore s(opts(p, 3));
    s.set("d", "4");                                // must evict b
    CHECK((s.keys() == std::vector<std::string>{"a", "c", "d"}));
}

TEST(persist_lower_capacity_trims_on_load) {
    TempDir d;
    const std::string p = d.file("db.aof");
    { KVStore s(opts(p, 10)); for (int i = 0; i < 6; ++i) s.set("k" + std::to_string(i), "v"); }
    KVStore s(opts(p, 3));
    CHECK(s.dbsize() == 3);
    CHECK((s.keys() == std::vector<std::string>{"k3", "k4", "k5"}));   // newest survive
}

TEST(persist_flush_and_persist_ttl_removal) {
    TempDir d;
    const std::string p = d.file("db.aof"), crashed = d.file("crashed.aof");
    KVStore s(opts(p));
    s.set("a", "1");
    s.flush();
    s.set("b", "2", 100.0);
    s.persist("b");
    fs::copy_file(p, crashed);
    KVStore s2(opts(crashed));
    CHECK((s2.keys() == std::vector<std::string>{"b"}));
    CHECK(s2.ttl("b") == -1);
}

// ----------------------------- command layer -------------------------------
TEST(tokenizer_handles_quotes) {
    std::vector<std::string> t;
    std::string err;
    CHECK(tokenize("SET greeting \"hello world\" EX 30", t, err));
    CHECK((t == std::vector<std::string>{"SET", "greeting", "hello world", "EX", "30"}));
    CHECK(tokenize("SET k 'it''s' \"\"", t, err));
    CHECK((t == std::vector<std::string>{"SET", "k", "its", ""}));
    CHECK(!tokenize("SET k \"oops", t, err));
}

TEST(commands_end_to_end) {
    KVStore s;
    auto run = [&](const std::string& line) {
        std::vector<std::string> t;
        std::string err;
        tokenize(line, t, err);
        return execute(s, t);
    };
    CHECK(run("set a 1") == "OK");
    CHECK(run("GET a") == "\"1\"");
    CHECK(run("GET nope") == "(nil)");
    CHECK(run("INCR a") == "(integer) 2");
    CHECK(run("INCRBY a 10") == "(integer) 12");
    CHECK(run("DECR a") == "(integer) 11");
    CHECK(run("SET t v EX 60") == "OK");
    CHECK(run("TTL t") == "(integer) 60");
    CHECK(run("TTL a") == "(integer) -1");
    CHECK(run("EXISTS a") == "(integer) 1");
    CHECK(run("DEL a t nothing") == "(integer) 2");
    CHECK(run("KEYS") == "(empty list)");
    CHECK(run("SET s abc") == "OK");
    CHECK(run("INCR s").rfind("(error)", 0) == 0);
    CHECK(run("SET onlykey").rfind("(error)", 0) == 0);
    CHECK(run("BOGUS").rfind("(error) unknown command", 0) == 0);
}

// ----------------------------- main ----------------------------------------
int main() {
    int failed = 0;
    for (const auto& t : registry()) {
        try {
            t.fn();
            std::printf("  [ ok ] %s\n", t.name);
        } catch (const TestFailure& f) {
            ++failed;
            std::printf("  [FAIL] %s\n         %s\n", t.name, f.msg.c_str());
        } catch (const std::exception& e) {
            ++failed;
            std::printf("  [FAIL] %s\n         unexpected exception: %s\n", t.name, e.what());
        }
    }
    std::printf("\n%zu tests, %d failed\n", registry().size(), failed);
    return failed == 0 ? 0 : 1;
}
