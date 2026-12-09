#pragma once
// Append-only file (AOF) persistence.
//
// One record per line:   <crc32 hex, 8 chars> <payload>\n
// payload = OP \t field \t field ...   (fields escape \\ \t \n \r)
//     SET    key value expires_ms(-1 = none)
//     DEL    key
//     EXPIRE key expires_ms(-1 = none)
//     FLUSH
// The CRC lets replay detect torn writes and bit rot; bad lines are skipped.
// Compaction streams live state to "<path>.tmp", fsyncs it and atomically
// renames it over the log.
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <string>
#include <string_view>

#include "minikv/common.hpp"

namespace minikv {

enum class AofOp { Set, Del, Expire, Flush };

struct AofRecord {
    AofOp op = AofOp::Flush;
    std::string key;
    std::string value;
    int64_t expires_at_ms = kNoExpiry;
};

class AppendOnlyFile {
public:
    AppendOnlyFile(std::string path, bool fsync_every_write);
    ~AppendOnlyFile();

    AppendOnlyFile(const AppendOnlyFile&) = delete;
    AppendOnlyFile& operator=(const AppendOnlyFile&) = delete;

    // Call fn for every valid record, in order. Corrupt lines are counted and skipped.
    void replay(const std::function<void(const AofRecord&)>& fn);

    void append(AofOp op, std::string_view key, std::string_view value, int64_t expires_at_ms);

    // Streaming rewrite: begin -> add* -> commit (or abort on error).
    void begin_rewrite();
    void rewrite_add(AofOp op, std::string_view key, std::string_view value, int64_t expires_at_ms);
    void commit_rewrite();
    void abort_rewrite() noexcept;

    void close() noexcept;
    size_t corrupt_lines() const noexcept { return corrupt_; }
    const std::string& path() const noexcept { return path_; }

private:
    void open_for_append();

    std::string path_;
    std::string tmp_path_;
    bool fsync_;
    std::FILE* fp_ = nullptr;
    std::FILE* tmp_fp_ = nullptr;
    size_t corrupt_ = 0;
};

}  // namespace minikv
