# MiniKV (C++17) — a mini Redis

An in-memory key-value database built from scratch, no `std::unordered_map` / `std::map` in the storage path:

| Layer | File | What it is |
|---|---|---|
| Hash table | `include/minikv/hashtable.hpp` | Template. Separate chaining, FNV-1a, power-of-two buckets, auto-resize at load 0.75 |
| LRU cache | `include/minikv/lru.hpp` | Intrusive doubly linked list (in-object sentinels) + the custom hash table → O(1) get/put/evict |
| Persistence | `include/minikv/aof.hpp`, `src/aof.cpp` | Append-only log with per-line CRC32, torn-write recovery, atomic compaction |
| Database | `include/minikv/store.hpp`, `src/store.cpp` | `KVStore`: SET/GET/DEL/EXPIRE/TTL/INCR/KEYS…, thread-safe |
| Shell | `src/commands.cpp`, `src/main.cpp` | Redis-style REPL |
| Tests | `tests/test_minikv.cpp` | 25 dependency-free tests |

## Build & run

```bash
make                 # builds ./minikv
make test            # builds and runs the tests
make sanitize        # tests under AddressSanitizer + UBSan
./minikv --db data.aof --capacity 1000
```
CMake also works: `cmake -B build && cmake --build build && ctest --test-dir build`
(add `-DMINIKV_SANITIZE=ON` for sanitizers). Needs a C++17 compiler (GCC 9+, Clang 9+, MSVC 2019+).

```
minikv> SET user:1 "Ada Lovelace" EX 60
OK
minikv> GET user:1
"Ada Lovelace"
minikv> INCR visits
(integer) 1
minikv> KEYS user:*
1) "user:1"
```
Quit (or Ctrl-C, or kill the process) and start again with the same `--db`: the data is still there.

## Use as a library

```cpp
#include "minikv/store.hpp"

minikv::StoreOptions o;
o.path = "data.aof";      // leave empty for pure in-memory
o.capacity = 500;
minikv::KVStore db(o);

db.set("token", "abc", 30.0);          // 30 s TTL
auto v = db.get("token");              // std::optional<std::string>
long long n = db.incr("visits");
```
Link against `src/aof.cpp src/store.cpp src/commands.cpp` (commands only if you want the interpreter).

## How it works

**Hash table.** `index = fnv1a(key) & (buckets-1)`. Collisions chain in singly linked lists; removal uses the pointer-to-pointer idiom. Each entry caches its hash, so doubling the bucket array just relinks entries.

**LRU.** The map gives `key → Node*`; nodes live in a doubly linked list between two sentinel nodes. Access moves a node to the front; when `size > capacity` the node before the tail is unlinked, removed from the map and freed.

**TTL.** Expiry is an absolute epoch-millisecond timestamp. Expired keys are dropped lazily on access and swept during `KEYS`, `DBSIZE` and compaction. `INCR` keeps the key's TTL.

**Persistence (AOF).** Every write appends one line, `<crc32> SET\tkey\tvalue\texpiry`, and flushes (`--fsync` adds an fsync per write). Keys and values are escaped, so any bytes round-trip. On start the log is replayed:
- A line with a bad CRC (a torn write after a crash, or bit rot) is skipped and counted (`INFO` → `corrupt_lines_skipped`).
- If the last run died mid-line, the next append starts on a fresh line so no record is lost.
- LRU evictions are logged as `DEL`, so a crash recovers the exact key set. Replay lifts the capacity limit while it runs, and the logged evictions restore the original state.
- Reads aren't logged, so recency after a crash is approximate. After a clean shutdown or compaction the file is rewritten in LRU→MRU order, so recency is exact.
- Compaction (on close, on load, and automatically when the log exceeds 4× the live key count) streams live state to `<path>.tmp`, fsyncs, then `rename`s over the log — the data file is never half-written.

**Concurrency.** One mutex guards every public method (verified with ThreadSanitizer: 8 threads mixing set/get/incr/del/keys with auto-compaction, then reload).

## Complexity
get / set / del / evict: O(1) average · KEYS / DBSIZE / compaction: O(n)

## Limits & ideas
Values are strings. `KEYS` globs support `*` and `?` only. Ideas to extend: TCP server speaking RESP so `redis-cli` can connect, background expiry thread, lists/hashes, snapshot+AOF hybrid, skip-list sorted sets.
