// Replay a full TotalView-ITCH day through the book.
//
// Usage:
//   replay_bin FILE [--csv PATH] [--bbo SYMBOL PATH]
//
// The file is mmap'd read-only and walked twice with the same Reader:
//
//   parse-only  — decode every handled message, apply nothing. What the
//                 parser costs by itself, and the pass that warms the page
//                 cache so the second number measures work, not disk.
//   parse+apply — the same walk, feeding every order-lifecycle event into a
//                 per-symbol book. Stats, integrity counters and outputs all
//                 come from this pass.
//
// Integrity counters (unknown ref, over-sized execute or cancel, duplicate
// add) must all be zero on a real day: the exchange already matched this
// stream, so every event refers to an order it knows is resting. A non-zero
// count means the parser or the book is wrong — it is treated as a failed
// run, not a statistic.
//
// Stock locates are the day's own dense 1-based index (assigned in the 'R'
// directory), so "which book" is an array subscript, never a hash.

#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "itch.hpp"
#include "orderbook.hpp"

namespace {

using Clock = std::chrono::steady_clock;

double secs_between(Clock::time_point a, Clock::time_point b) {
  return std::chrono::duration_cast<std::chrono::duration<double>>(b - a).count();
}

struct Mapped {
  const uint8_t* data = nullptr;
  size_t size = 0;
};

Mapped map_file(const char* path) {
  const int fd = ::open(path, O_RDONLY);
  if (fd < 0) {
    std::perror(path);
    std::exit(1);
  }
  struct stat st{};
  if (::fstat(fd, &st) != 0 || st.st_size <= 0) {
    std::fprintf(stderr, "%s: cannot stat or empty\n", path);
    std::exit(1);
  }
  void* p = ::mmap(nullptr, static_cast<size_t>(st.st_size), PROT_READ, MAP_PRIVATE, fd, 0);
  ::close(fd);
  if (p == MAP_FAILED) {
    std::perror("mmap");
    std::exit(1);
  }
  ::posix_madvise(p, static_cast<size_t>(st.st_size), POSIX_MADV_SEQUENTIAL);
  return {static_cast<const uint8_t*>(p), static_cast<size_t>(st.st_size)};
}

// ── per-symbol accounting ────────────────────────────────────────────────────

struct SymStat {
  char name[9] = {0};
  long long msgs = 0;
  // Time-weighted average spread over the regular session, counting only the
  // stretches when both sides are quoted: spread * ns held, and the ns held.
  double spread_ns = 0;
  double both_ns = 0;
  int64_t last_spread = 0;
  uint64_t last_ts = 0;
  bool last_valid = false;
  int64_t close_bid = 0;  // snapshot at the market-close system event
  int64_t close_ask = 0;
};

struct Counters {
  long long by_type[256] = {0};
  long long unknown_ref = 0;
  long long over_size = 0;
  long long dup_add = 0;
  long long truncated = 0;
};

struct BboTap {
  uint16_t locate = 0;         // 0 = off
  std::FILE* out = nullptr;
  int64_t last_bid = -1;
  int64_t last_ask = -1;
  uint64_t last_emit_ns = 0;
};

constexpr uint64_t kBboMinInterval = 100'000'000ull;  // 100 ms between rows

void tap_bbo(BboTap& tap, const ob::OrderBook& book, uint64_t ts) {
  const auto b = book.best_bid(), a = book.best_ask();
  const int64_t bid = b ? *b : 0, ask = a ? *a : 0;
  if (bid == tap.last_bid && ask == tap.last_ask) return;
  if (ts - tap.last_emit_ns < kBboMinInterval) return;
  std::fprintf(tap.out, "%llu,%lld,%lld\n", static_cast<unsigned long long>(ts),
               static_cast<long long>(bid), static_cast<long long>(ask));
  tap.last_bid = bid;
  tap.last_ask = ask;
  tap.last_emit_ns = ts;
}

// One message into one book. Returns false only on an integrity violation so
// the caller can count it against the right bucket without re-deriving why.
void apply(const itch::Message& m, ob::OrderBook& book, Counters* c) {
  switch (m.type()) {
    case 'A':
    case 'F': {
      const auto a = itch::add_order(m);
      const ob::Side side = a.side == 'B' ? ob::Side::Buy : ob::Side::Sell;
      if (!book.add_resting(a.ref, side, a.price, a.shares)) ++c->dup_add;
      break;
    }
    case 'E': {
      const auto e = itch::executed(m);
      if (!book.execute(e.ref, e.shares)) {
        book.order_qty(e.ref) ? ++c->over_size : ++c->unknown_ref;
      }
      break;
    }
    case 'C': {
      const auto e = itch::executed_price(m);
      if (!book.execute(e.ref, e.shares)) {
        book.order_qty(e.ref) ? ++c->over_size : ++c->unknown_ref;
      }
      break;
    }
    case 'X': {
      const auto x = itch::cancel_shares(m);
      if (!book.reduce(x.ref, x.shares)) {
        book.order_qty(x.ref) ? ++c->over_size : ++c->unknown_ref;
      }
      break;
    }
    case 'D':
      if (!book.remove(itch::delete_ref(m))) ++c->unknown_ref;
      break;
    case 'U': {
      const auto u = itch::replace(m);
      if (!book.replace(u.ref, u.new_ref, u.price, u.shares)) {
        book.order_qty(u.ref) ? ++c->dup_add : ++c->unknown_ref;
      }
      break;
    }
    default:
      break;
  }
}

bool order_event(char t) {
  return t == 'A' || t == 'F' || t == 'E' || t == 'C' || t == 'X' || t == 'D' || t == 'U';
}

// Pass 1: decode-only. The decoded fields feed a checksum the compiler cannot
// see through, so "parse-only" cannot quietly become "skip-only".
uint64_t parse_only(const Mapped& f, long long* msgs) {
  itch::Reader r(f.data, f.size);
  itch::Message m;
  uint64_t sink = 0;
  long long n = 0;
  while (r.next(&m)) {
    ++n;
    switch (m.type()) {
      case 'A':
      case 'F': {
        const auto a = itch::add_order(m);
        sink += a.ref + static_cast<uint64_t>(a.price) + a.shares;
        break;
      }
      case 'E': {
        const auto e = itch::executed(m);
        sink += e.ref + e.shares;
        break;
      }
      case 'C': {
        const auto e = itch::executed_price(m);
        sink += e.ref + static_cast<uint64_t>(e.price);
        break;
      }
      case 'X': {
        const auto x = itch::cancel_shares(m);
        sink += x.ref + x.shares;
        break;
      }
      case 'D':
        sink += itch::delete_ref(m);
        break;
      case 'U': {
        const auto u = itch::replace(m);
        sink += u.ref + u.new_ref;
        break;
      }
      default:
        sink += static_cast<uint8_t>(m.type());
    }
  }
  *msgs = n;
  return sink;
}

void usage(const char* argv0) {
  std::fprintf(stderr, "usage: %s FILE [--csv PATH] [--bbo SYMBOL PATH]\n", argv0);
  std::exit(1);
}

}  // namespace

int main(int argc, char** argv) {
  const char* file = nullptr;
  const char* csv_path = nullptr;
  const char* bbo_symbol = nullptr;
  const char* bbo_path = nullptr;

  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--csv") == 0 && i + 1 < argc) {
      csv_path = argv[++i];
    } else if (std::strcmp(argv[i], "--bbo") == 0 && i + 2 < argc) {
      bbo_symbol = argv[++i];
      bbo_path = argv[++i];
    } else if (file == nullptr) {
      file = argv[i];
    } else {
      usage(argv[0]);
    }
  }
  if (file == nullptr) usage(argv[0]);

  const Mapped f = map_file(file);
  std::printf("replay      %s · %.2f GB\n", file, static_cast<double>(f.size) / 1e9);

  // ── pass 1: parse only ─────────────────────────────────────────────────────
  long long msgs = 0;
  const auto p0 = Clock::now();
  const uint64_t sink = parse_only(f, &msgs);
  const auto p1 = Clock::now();
  const double parse_secs = secs_between(p0, p1);
  std::printf("parse-only  %lld msgs · %.1fs · %.1f M msgs/s · %.2f GB/s · checksum %016llx\n",
              msgs, parse_secs, static_cast<double>(msgs) / parse_secs / 1e6,
              static_cast<double>(f.size) / parse_secs / 1e9,
              static_cast<unsigned long long>(sink));

  // ── pass 2: parse + apply ──────────────────────────────────────────────────
  std::vector<ob::OrderBook> books;
  std::vector<SymStat> syms;
  Counters c;
  BboTap tap;
  if (bbo_path != nullptr) {
    tap.out = std::fopen(bbo_path, "w");
    if (tap.out == nullptr) {
      std::perror(bbo_path);
      return 1;
    }
    std::fprintf(tap.out, "ts_ns,bid,ask\n");
  }

  size_t live = 0, peak_live = 0;
  uint64_t first_ts = 0, last_ts = 0;
  // The tape runs 04:00 to 20:05; spreads only mean something while the
  // market is open, so the accumulator is gated on the 'Q' (open) and 'M'
  // (close) system events, and closing BBO is the snapshot at 'M' — by the
  // end of the tape the exchange has deleted every order and each book is
  // honestly, uselessly empty.
  bool in_session = false;

  itch::Reader r(f.data, f.size);
  itch::Message m;
  const auto a0 = Clock::now();
  while (r.next(&m)) {
    ++c.by_type[static_cast<uint8_t>(m.type())];
    const char t = m.type();
    const uint16_t loc = itch::locate(m);
    const uint64_t ts = itch::timestamp(m);
    if (first_ts == 0) first_ts = ts;
    last_ts = ts;

    if (t == 'S') {
      const char code = itch::system_event(m);
      if (code == 'Q') in_session = true;
      if (code == 'M') {
        in_session = false;
        for (size_t i = 1; i < syms.size() && i < books.size(); ++i) {
          const auto b = books[i].best_bid(), a = books[i].best_ask();
          syms[i].close_bid = b ? *b : 0;
          syms[i].close_ask = a ? *a : 0;
        }
      }
      continue;
    }
    if (t == 'R') {
      if (syms.size() <= loc) syms.resize(loc + 1);
      if (books.size() <= loc) books.resize(loc + 1);
      std::memcpy(syms[loc].name, itch::directory_stock(m), 8);
      for (int i = 7; i >= 0 && syms[loc].name[i] == ' '; --i) syms[loc].name[i] = 0;
      if (bbo_symbol != nullptr && std::strcmp(syms[loc].name, bbo_symbol) == 0) {
        tap.locate = loc;
      }
      continue;
    }
    if (!order_event(t)) continue;
    if (loc >= books.size()) {  // order event for a locate the directory never announced
      ++c.unknown_ref;
      continue;
    }

    ob::OrderBook& book = books[loc];
    SymStat& s = syms[loc];
    ++s.msgs;

    // Close out the spread that was standing since the last event, then apply.
    if (in_session && s.last_valid) {
      s.spread_ns += static_cast<double>(s.last_spread) * static_cast<double>(ts - s.last_ts);
      s.both_ns += static_cast<double>(ts - s.last_ts);
    }

    const size_t before = book.order_count();
    apply(m, book, &c);
    live += book.order_count() - before;  // size_t wraps negative deltas correctly
    if (live > peak_live) peak_live = live;

    const auto spr = book.spread();
    s.last_valid = spr.has_value();
    if (spr) s.last_spread = *spr;
    s.last_ts = ts;

    if (tap.locate != 0 && loc == tap.locate) tap_bbo(tap, book, ts);
  }
  const auto a1 = Clock::now();
  const double apply_secs = secs_between(a0, a1);
  if (tap.out != nullptr) std::fclose(tap.out);

  if (r.truncated()) ++c.truncated;

  std::printf("parse+apply %.1fs · %.1f M msgs/s · %.2f GB/s\n", apply_secs,
              static_cast<double>(msgs) / apply_secs / 1e6,
              static_cast<double>(f.size) / apply_secs / 1e9);
  std::printf("session     %.1f h of tape · peak %zu live orders · %zu symbols\n",
              static_cast<double>(last_ts - first_ts) / 3.6e12, peak_live,
              syms.empty() ? 0 : syms.size() - 1);

  std::printf("\nmessages\n");
  const char* handled = "SRAFECXDU";
  for (const char* t = handled; *t != 0; ++t) {
    if (c.by_type[static_cast<uint8_t>(*t)] != 0) {
      std::printf("  %c %12lld\n", *t, c.by_type[static_cast<uint8_t>(*t)]);
    }
  }
  long long skipped = 0;
  for (int i = 0; i < 256; ++i) {
    if (std::strchr(handled, i) == nullptr) skipped += c.by_type[i];
  }
  std::printf("  other %8lld (counted, skipped)\n", skipped);

  std::printf("\nintegrity   unknown ref %lld · over-sized %lld · duplicate add %lld · truncated %lld\n",
              c.unknown_ref, c.over_size, c.dup_add, c.truncated);
  const bool clean = c.unknown_ref == 0 && c.over_size == 0 && c.dup_add == 0 && c.truncated == 0;
  std::printf("            %s\n", clean ? "all zero — the day replays exactly"
                                        : "VIOLATIONS — this run is a bug report, not a result");

  if (csv_path != nullptr) {
    std::FILE* out = std::fopen(csv_path, "w");
    if (out == nullptr) {
      std::perror(csv_path);
      return 1;
    }
    std::fprintf(out, "locate,symbol,messages,twa_spread_dollars,close_bid,close_ask\n");
    for (size_t i = 1; i < syms.size(); ++i) {
      const SymStat& s = syms[i];
      if (s.msgs == 0) continue;
      const double twa = s.both_ns > 0 ? s.spread_ns / s.both_ns / 1e4 : 0;
      std::fprintf(out, "%zu,%s,%lld,%.4f,%.4f,%.4f\n", i, s.name, s.msgs, twa,
                   static_cast<double>(s.close_bid) / 1e4,
                   static_cast<double>(s.close_ask) / 1e4);
    }
    std::fclose(out);
    std::printf("csv         %s\n", csv_path);
  }

  return clean ? 0 : 1;
}
