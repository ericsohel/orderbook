CXX      ?= c++
CXXFLAGS ?= -std=c++17 -Wall -Wextra -Werror

# SAN=address or SAN=undefined rebuilds everything under a sanitizer, which
# catches what a differential test cannot: reads of freed memory, signed
# overflow, an iterator kept across a reallocation. Run `make clean` when
# switching, since the binary names do not change with the flags.
#
# -fno-sanitize-recover matters more than it looks: UBSan's default is to print
# a diagnostic and carry on with a zero exit status, which in CI is a green tick
# over a real finding.
ifdef SAN
CXXFLAGS += -fsanitize=$(SAN) -fno-sanitize-recover=all -fno-omit-frame-pointer -g
endif

.PHONY: test bench fuzz fuzz-smoke clean

test: tests hist_tests itch_tests
	./tests
	./hist_tests
	./itch_tests

tests: tests.cpp orderbook.hpp matching.hpp
	$(CXX) $(CXXFLAGS) -O2 tests.cpp -o tests

hist_tests: hist_tests.cpp hist.hpp
	$(CXX) $(CXXFLAGS) -O2 hist_tests.cpp -o hist_tests

itch_tests: itch_tests.cpp itch.hpp orderbook.hpp
	$(CXX) $(CXXFLAGS) -O2 itch_tests.cpp -o itch_tests

bench: bench_bin
	./bench_bin

bench_bin: bench.cpp orderbook.hpp matching.hpp hist.hpp
	$(CXX) $(CXXFLAGS) -O3 -DNDEBUG bench.cpp -o bench_bin

fuzz: fuzz_bin
	./fuzz_bin

# Seconds, not minutes: enough to prove a sanitizer build works before the long
# runs, and short enough to sit in front of every commit.
fuzz-smoke: fuzz_bin
	./fuzz_bin --ops 20000

fuzz_bin: fuzz.cpp orderbook.hpp matching.hpp reference.hpp
	$(CXX) $(CXXFLAGS) -O2 fuzz.cpp -o fuzz_bin

clean:
	rm -f tests hist_tests itch_tests bench_bin fuzz_bin replay_bin

replay: replay_bin
replay_bin: replay.cpp itch.hpp orderbook.hpp
	$(CXX) $(CXXFLAGS) -O3 -DNDEBUG replay.cpp -o replay_bin
