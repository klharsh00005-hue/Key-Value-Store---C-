CXX      ?= g++
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra -Wpedantic -Iinclude
LIB_SRC  := src/aof.cpp src/store.cpp src/commands.cpp
LDFLAGS  ?= -pthread

all: minikv

minikv: $(LIB_SRC) src/main.cpp include/minikv/*.hpp
	$(CXX) $(CXXFLAGS) $(LIB_SRC) src/main.cpp -o $@ $(LDFLAGS)

minikv_tests: $(LIB_SRC) tests/test_minikv.cpp include/minikv/*.hpp
	$(CXX) $(CXXFLAGS) $(LIB_SRC) tests/test_minikv.cpp -o $@ $(LDFLAGS)

test: minikv_tests
	./minikv_tests

# Build + run the tests under AddressSanitizer and UndefinedBehaviorSanitizer.
sanitize:
	$(CXX) -std=c++17 -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer -Wall -Wextra \
	    -Iinclude $(LIB_SRC) tests/test_minikv.cpp -o minikv_tests_asan $(LDFLAGS)
	./minikv_tests_asan

clean:
	rm -f minikv minikv_tests minikv_tests_asan

.PHONY: all test sanitize clean
