CXX      ?= c++
CXXFLAGS ?= -std=c++17 -Wall -Wextra -Werror

.PHONY: test bench clean

test: tests hist_tests
	./tests
	./hist_tests

tests: tests.cpp orderbook.hpp
	$(CXX) $(CXXFLAGS) -O2 tests.cpp -o tests

hist_tests: hist_tests.cpp hist.hpp
	$(CXX) $(CXXFLAGS) -O2 hist_tests.cpp -o hist_tests

bench: bench_bin
	./bench_bin

bench_bin: bench.cpp orderbook.hpp hist.hpp
	$(CXX) $(CXXFLAGS) -O3 -DNDEBUG bench.cpp -o bench_bin

clean:
	rm -f tests hist_tests bench_bin
