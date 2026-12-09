#include "minikv/aof.hpp"

#include <array>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <vector>

#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

namespace minikv {
namespace {

uint32_t crc32(std::string_view data) {
    static const std::array<uint32_t, 256> table = [] {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            t[i] = c;
        }
        return t;
    }();
    uint32_t c = 0xFFFFFFFFu;
    for (unsigned char b : data) c = table[(c ^ b) & 0xFFu] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

void escape_into(std::string& out, std::string_view s) {
    for (char c : s) {
        switch (c) {
            case '\\': out += "\\\\"; break;
            case '\t': out += "\\t"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            default: out += c;
        }
    }
}

bool unescape(std::string_view in, std::string& out) {
    out.clear();
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] != '\\') {
            out += in[i];
            continue;
        }
        if (++i >= in.size()) return false;
        switch (in[i]) {
            case '\\': out += '\\'; break;
            case 't': out += '\t'; break;
            case 'n': out += '\n'; break;
            case 'r': out += '\r'; break;
            default: return false;
        }
    }
    return true;
}

const char* op_name(AofOp op) {
    switch (op) {
        case AofOp::Set: return "SET";
        case AofOp::Del: return "DEL";
        case AofOp::Expire: return "EXPIRE";
        case AofOp::Flush: return "FLUSH";
    }
    return "FLUSH";
}

std::string encode_line(AofOp op, std::string_view key, std::string_view value, int64_t exp) {
    std::string payload = op_name(op);
    if (op != AofOp::Flush) {
        payload += '\t';
        escape_into(payload, key);
    }
    if (op == AofOp::Set) {
        payload += '\t';
        escape_into(payload, value);
    }
    if (op == AofOp::Set || op == AofOp::Expire) {
        payload += '\t';
        payload += std::to_string(exp);
    }
    char crc[16];
    std::snprintf(crc, sizeof crc, "%08x ", crc32(payload));
    std::string line = crc;
    line += payload;
    line += '\n';
    return line;
}

bool parse_i64(std::string_view s, int64_t& out) {
    auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), out);
    return ec == std::errc() && ptr == s.data() + s.size();
}

std::vector<std::string_view> split_tabs(std::string_view s) {
    std::vector<std::string_view> parts;
    size_t start = 0;
    for (;;) {
        const size_t pos = s.find('\t', start);
        if (pos == std::string_view::npos) {
            parts.push_back(s.substr(start));
            return parts;
        }
        parts.push_back(s.substr(start, pos - start));
        start = pos + 1;
    }
}

bool decode_line(std::string_view line, AofRecord& rec) {
    if (line.size() < 10 || line[8] != ' ') return false;
    uint32_t want = 0;
    for (size_t i = 0; i < 8; ++i) {
        const unsigned char c = static_cast<unsigned char>(line[i]);
        if (!std::isxdigit(c)) return false;
        want = (want << 4) | static_cast<uint32_t>(std::isdigit(c) ? c - '0' : std::tolower(c) - 'a' + 10);
    }
    const std::string_view payload = line.substr(9);
    if (crc32(payload) != want) return false;

    const auto f = split_tabs(payload);
    rec = AofRecord{};
    if (f[0] == "SET" && f.size() == 4) {
        rec.op = AofOp::Set;
        return unescape(f[1], rec.key) && unescape(f[2], rec.value) && parse_i64(f[3], rec.expires_at_ms);
    }
    if (f[0] == "DEL" && f.size() == 2) {
        rec.op = AofOp::Del;
        return unescape(f[1], rec.key);
    }
    if (f[0] == "EXPIRE" && f.size() == 3) {
        rec.op = AofOp::Expire;
        return unescape(f[1], rec.key) && parse_i64(f[2], rec.expires_at_ms);
    }
    if (f[0] == "FLUSH" && f.size() == 1) {
        rec.op = AofOp::Flush;
        return true;
    }
    return false;
}

void sync_file(std::FILE* f) {
#ifdef _WIN32
    _commit(_fileno(f));
#else
    ::fsync(fileno(f));
#endif
}

[[noreturn]] void fail(const std::string& what) {
    throw std::runtime_error(what + ": " + std::strerror(errno));
}

}  // namespace

AppendOnlyFile::AppendOnlyFile(std::string path, bool fsync_every_write)
    : path_(std::move(path)), fsync_(fsync_every_write) {
    const auto parent = std::filesystem::absolute(path_).parent_path();
    std::error_code ec;
    std::filesystem::create_directories(parent, ec);
}

AppendOnlyFile::~AppendOnlyFile() {
    abort_rewrite();
    close();
}

void AppendOnlyFile::replay(const std::function<void(const AofRecord&)>& fn) {
    std::ifstream in(path_, std::ios::binary);
    if (!in) return;                       // no log yet: fresh database
    std::string line;
    AofRecord rec;
    while (std::getline(in, line)) {
        if (line.empty()) continue;
        if (!decode_line(line, rec)) {     // torn write or corruption
            ++corrupt_;
            continue;
        }
        fn(rec);
    }
}

void AppendOnlyFile::open_for_append() {
    bool needs_newline = false;
    {
        std::ifstream probe(path_, std::ios::binary | std::ios::ate);
        if (probe && probe.tellg() > 0) {
            probe.seekg(-1, std::ios::end);
            needs_newline = probe.get() != '\n';   // previous run died mid-line
        }
    }
    fp_ = std::fopen(path_.c_str(), "ab");
    if (fp_ == nullptr) fail("cannot open AOF '" + path_ + "'");
    if (needs_newline) std::fputc('\n', fp_);
}

void AppendOnlyFile::append(AofOp op, std::string_view key, std::string_view value, int64_t exp) {
    if (fp_ == nullptr) open_for_append();
    const std::string line = encode_line(op, key, value, exp);
    if (std::fwrite(line.data(), 1, line.size(), fp_) != line.size() || std::fflush(fp_) != 0)
        fail("AOF write failed");
    if (fsync_) sync_file(fp_);
}

void AppendOnlyFile::begin_rewrite() {
    abort_rewrite();
    tmp_path_ = path_ + ".tmp";
    tmp_fp_ = std::fopen(tmp_path_.c_str(), "wb");
    if (tmp_fp_ == nullptr) fail("cannot create '" + tmp_path_ + "'");
}

void AppendOnlyFile::rewrite_add(AofOp op, std::string_view key, std::string_view value, int64_t exp) {
    const std::string line = encode_line(op, key, value, exp);
    if (std::fwrite(line.data(), 1, line.size(), tmp_fp_) != line.size()) fail("AOF rewrite failed");
}

void AppendOnlyFile::commit_rewrite() {
    if (std::fflush(tmp_fp_) != 0) fail("AOF rewrite flush failed");
    sync_file(tmp_fp_);
    std::fclose(tmp_fp_);
    tmp_fp_ = nullptr;
    close();                               // release the old handle before swapping files
    std::error_code ec;
    std::filesystem::rename(tmp_path_, path_, ec);   // atomic replace
    if (ec) throw std::runtime_error("AOF rename failed: " + ec.message());
    open_for_append();
}

void AppendOnlyFile::abort_rewrite() noexcept {
    if (tmp_fp_ != nullptr) {
        std::fclose(tmp_fp_);
        tmp_fp_ = nullptr;
        std::error_code ec;
        std::filesystem::remove(tmp_path_, ec);
    }
}

void AppendOnlyFile::close() noexcept {
    if (fp_ != nullptr) {
        std::fclose(fp_);
        fp_ = nullptr;
    }
}

}  // namespace minikv
