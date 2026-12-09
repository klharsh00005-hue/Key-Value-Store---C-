// Interactive MiniKV shell.   ./minikv --db data.aof --capacity 1000
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#include "minikv/commands.hpp"
#include "minikv/store.hpp"

namespace {

void usage() {
    std::cout << "MiniKV - a tiny Redis-like store\n"
                 "  --db PATH        persistence file (default: minikv.aof)\n"
                 "  --memory-only    disable persistence\n"
                 "  --capacity N     max keys before LRU eviction (default: 1000)\n"
                 "  --fsync          fsync after every write (slower, safer)\n"
                 "  --help           show this text\n";
}

}  // namespace

int main(int argc, char** argv) {
    minikv::StoreOptions opts;
    opts.path = "minikv.aof";
    opts.capacity = 1000;
    bool memory_only = false;

    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--help" || a == "-h") {
            usage();
            return 0;
        } else if (a == "--memory-only") {
            memory_only = true;
        } else if (a == "--fsync") {
            opts.fsync = true;
        } else if (a == "--db" && i + 1 < argc) {
            opts.path = argv[++i];
        } else if (a == "--capacity" && i + 1 < argc) {
            const long long c = std::atoll(argv[++i]);
            if (c < 1) {
                std::cerr << "error: --capacity must be >= 1\n";
                return 2;
            }
            opts.capacity = static_cast<size_t>(c);
        } else {
            std::cerr << "unknown or incomplete option: " << a << "\n";
            usage();
            return 2;
        }
    }
    if (memory_only) opts.path.clear();

    try {
        minikv::KVStore store(opts);
        std::cout << "MiniKV ready (" << store.dbsize() << " keys loaded, capacity " << opts.capacity
                  << "). Type HELP.\n";

        std::string line;
        while (std::cout << "minikv> " << std::flush, std::getline(std::cin, line)) {
            std::vector<std::string> tokens;
            std::string err;
            if (!minikv::tokenize(line, tokens, err)) {
                std::cout << "(error) " << err << "\n";
                continue;
            }
            if (tokens.empty()) continue;
            std::string cmd = tokens[0];
            for (char& c : cmd) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            if (cmd == "EXIT" || cmd == "QUIT") break;
            std::cout << minikv::execute(store, tokens) << "\n";
        }
        std::cout << "\n" << (memory_only ? "bye." : "bye - data saved.") << "\n";
    } catch (const std::exception& e) {
        std::cerr << "fatal: " << e.what() << "\n";
        return 1;
    }
    return 0;
}
