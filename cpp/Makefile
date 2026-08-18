CXX      ?= c++
CXXFLAGS ?= -std=c++17 -Wall -Wextra -Werror

.PHONY: test bench clean

test: tests
	./tests

tests: tests.cpp orderbook.hpp
	$(CXX) $(CXXFLAGS) -O2 tests.cpp -o tests

bench: bench_bin
	./bench_bin

bench_bin: bench.cpp orderbook.hpp
	$(CXX) $(CXXFLAGS) -O3 -DNDEBUG bench.cpp -o bench_bin

clean:
	rm -f tests bench_bin
