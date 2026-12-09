#include "minikv/commands.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <sstream>
#include <stdexcept>

namespace minikv {

const char* const kHelpText =
    "Commands:\n"
    "  SET key value [EX seconds]    GET key              DEL key [key ...]\n"
    "  EXISTS key                    EXPIRE key seconds   TTL key\n"
    "  PERSIST key                   INCR key             DECR key\n"
    "  INCRBY key n                  KEYS [pattern]       DBSIZE\n"
    "  FLUSHALL                      COMPACT              INFO\n"
    "  HELP                          EXIT / QUIT\n"
    "Quote values containing spaces:  SET greeting \"hello world\"\n"
    "KEYS patterns support * and ?";

bool tokenize(const std::string& line, std::vector<std::string>& out, std::string& err) {
    out.clear();
    std::string cur;
    bool in_token = false;
    char quote = 0;
    for (size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if (quote != 0) {
            if (c == '\\' && quote == '"' && i + 1 < line.size()) {
                const char n = line[++i];
                switch (n) {
                    case 'n': cur += '\n'; break;
                    case 't': cur += '\t'; break;
                    case 'r': cur += '\r'; break;
                    default: cur += n;
                }
            } else if (c == quote) {
                quote = 0;
            } else {
                cur += c;
            }
        } else if (c == '"' || c == '\'') {
            quote = c;
            in_token = true;
        } else if (std::isspace(static_cast<unsigned char>(c))) {
            if (in_token) {
                out.push_back(cur);
                cur.clear();
                in_token = false;
            }
        } else {
            cur += c;
            in_token = true;
        }
    }
    if (quote != 0) {
        err = "unbalanced quotes";
        return false;
    }
    if (in_token) out.push_back(cur);
    return true;
}

namespace {

double parse_double(const std::string& s) {
    char* end = nullptr;
    const double v = std::strtod(s.c_str(), &end);
    if (s.empty() || end != s.c_str() + s.size()) throw std::invalid_argument("value is not a valid number");
    return v;
}

long long parse_int(const std::string& s) {
    char* end = nullptr;
    const long long v = std::strtoll(s.c_str(), &end, 10);
    if (s.empty() || end != s.c_str() + s.size()) throw std::invalid_argument("value is not an integer");
    return v;
}

std::string quote(const std::string& s) {
    std::string o = "\"";
    for (unsigned char c : s) {
        switch (c) {
            case '"': o += "\\\""; break;
            case '\\': o += "\\\\"; break;
            case '\n': o += "\\n"; break;
            case '\t': o += "\\t"; break;
            case '\r': o += "\\r"; break;
            default:
                if (c < 0x20 || c == 0x7f) {
                    char buf[8];
                    std::snprintf(buf, sizeof buf, "\\x%02x", c);
                    o += buf;
                } else {
                    o += static_cast<char>(c);
                }
        }
    }
    return o + "\"";
}

std::string integer(long long v) { return "(integer) " + std::to_string(v); }

}  // namespace

std::string execute(KVStore& store, const std::vector<std::string>& argv) {
    if (argv.empty()) return "";
    std::string cmd = argv[0];
    std::transform(cmd.begin(), cmd.end(), cmd.begin(),
                   [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    const std::vector<std::string> a(argv.begin() + 1, argv.end());
    const size_t n = a.size();

    try {
        if (cmd == "SET") {
            if (n == 2) {
                store.set(a[0], a[1]);
                return "OK";
            }
            if (n == 4) {
                std::string opt = a[2];
                std::transform(opt.begin(), opt.end(), opt.begin(),
                               [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
                if (opt == "EX") {
                    store.set(a[0], a[1], parse_double(a[3]));
                    return "OK";
                }
            }
            return "(error) usage: SET key value [EX seconds]";
        }
        if (cmd == "GET" && n == 1) {
            const auto v = store.get(a[0]);
            return v ? quote(*v) : "(nil)";
        }
        if (cmd == "DEL" && n >= 1) {
            long long removed = 0;
            for (const auto& k : a) removed += store.del(k) ? 1 : 0;
            return integer(removed);
        }
        if (cmd == "EXISTS" && n == 1) return integer(store.exists(a[0]));
        if (cmd == "EXPIRE" && n == 2) return integer(store.expire(a[0], parse_double(a[1])));
        if (cmd == "TTL" && n == 1) return integer(store.ttl(a[0]));
        if (cmd == "PERSIST" && n == 1) return integer(store.persist(a[0]));
        if (cmd == "INCR" && n == 1) return integer(store.incr(a[0], 1));
        if (cmd == "DECR" && n == 1) return integer(store.incr(a[0], -1));
        if (cmd == "INCRBY" && n == 2) return integer(store.incr(a[0], parse_int(a[1])));
        if (cmd == "KEYS" && n <= 1) {
            const auto ks = store.keys(n ? a[0] : "*");
            if (ks.empty()) return "(empty list)";
            std::ostringstream os;
            for (size_t i = 0; i < ks.size(); ++i) os << (i ? "\n" : "") << (i + 1) << ") " << quote(ks[i]);
            return os.str();
        }
        if (cmd == "DBSIZE" && n == 0) return integer(static_cast<long long>(store.dbsize()));
        if (cmd == "FLUSHALL" && n == 0) {
            store.flush();
            return "OK";
        }
        if (cmd == "COMPACT" && n == 0) {
            store.compact();
            return "OK";
        }
        if (cmd == "INFO" && n == 0) {
            const StoreInfo i = store.info();
            char rate[32], load[32];
            std::snprintf(rate, sizeof rate, "%.3f", i.hit_rate);
            std::snprintf(load, sizeof load, "%.3f", i.load_factor);
            std::ostringstream os;
            os << "keys: " << i.keys << "\ncapacity: " << i.capacity << "\nhits: " << i.hits
               << "\nmisses: " << i.misses << "\nhit_rate: " << rate << "\nevictions: " << i.evictions
               << "\nexpired: " << i.expired << "\naof_records: " << i.aof_records
               << "\ncorrupt_lines_skipped: " << i.corrupt_lines
               << "\npersistent: " << (i.persistent ? "yes" : "no") << "\nhash_buckets: " << i.buckets
               << "\nload_factor: " << load;
            return os.str();
        }
        if (cmd == "HELP") return kHelpText;
    } catch (const std::exception& e) {
        return std::string("(error) ") + e.what();
    }
    return "(error) unknown command or wrong number of arguments for '" + cmd + "'. Try HELP";
}

}  // namespace minikv
