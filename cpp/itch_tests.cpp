// Round-trip test for the ITCH parser: a tiny hand-rolled encoder builds a
// synthetic stream covering every handled message type plus the edge cases a
// real feed would punish — duplicate add, unknown ref, over-sized cancel, a
// truncated tail — and the test decodes it and applies it to real books,
// checking both the parsed fields and the resulting book state. CI never sees
// the 8 GB day; this fixture is what keeps the parser honest on every push.
//
// The encoder writes big-endian by hand, independently of the decoder's
// memcpy+bswap path — encoding with the decoder's own helpers would round-trip
// an endianness bug into a green test.

#include <cstdio>
#include <cstdint>
#include <cstring>
#include <vector>

#include "itch.hpp"
#include "orderbook.hpp"

static int failures = 0;
static int checks = 0;

#define CHECK(cond)                                                        \
  do {                                                                     \
    ++checks;                                                              \
    if (!(cond)) {                                                         \
      ++failures;                                                          \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    }                                                                      \
  } while (0)

namespace {

// ── encoder ──────────────────────────────────────────────────────────────────

struct Enc {
  std::vector<uint8_t> buf;

  void u8(uint8_t v) { buf.push_back(v); }
  void u16(uint16_t v) {
    buf.push_back(static_cast<uint8_t>(v >> 8));
    buf.push_back(static_cast<uint8_t>(v));
  }
  void u32(uint32_t v) {
    u16(static_cast<uint16_t>(v >> 16));
    u16(static_cast<uint16_t>(v));
  }
  void u48(uint64_t v) {
    u16(static_cast<uint16_t>(v >> 32));
    u32(static_cast<uint32_t>(v));
  }
  void u64(uint64_t v) {
    u32(static_cast<uint32_t>(v >> 32));
    u32(static_cast<uint32_t>(v));
  }
  void chars(const char* s, size_t n) {
    for (size_t i = 0; i < n; ++i) buf.push_back(static_cast<uint8_t>(s[i]));
  }

  // Frames one message: length prefix, type byte, then the common header.
  void head(uint16_t len, char type, uint16_t locate, uint64_t ts) {
    u16(len);
    u8(static_cast<uint8_t>(type));
    u16(locate);
    u16(0);  // tracking number — carried, never read
    u48(ts);
  }

  void directory(uint16_t locate, const char* stock8, uint64_t ts) {
    head(39, 'R', locate, ts);
    chars(stock8, 8);
    u8(' ');                          // market category
    u8(' ');                          // financial status
    u32(100);                         // round lot size
    u8('N');                          // round lots only
    u8('C');                          // issue classification
    chars("  ", 2);                   // issue sub-type
    u8('P');                          // authenticity
    u8('N');                          // short-sale threshold
    u8('N');                          // IPO flag
    u8(' ');                          // LULD tier
    u8('N');                          // ETP flag
    u32(0);                           // ETP leverage
    u8('N');                          // inverse
  }

  void system_event(char code, uint64_t ts) {
    head(12, 'S', 0, ts);
    u8(static_cast<uint8_t>(code));
  }

  void add(uint16_t locate, uint64_t ref, char side, uint32_t shares, const char* stock8,
           uint32_t price, uint64_t ts, const char* mpid = nullptr) {
    head(mpid ? 40 : 36, mpid ? 'F' : 'A', locate, ts);
    u64(ref);
    u8(static_cast<uint8_t>(side));
    u32(shares);
    chars(stock8, 8);
    u32(price);
    if (mpid) chars(mpid, 4);
  }

  void exec(uint16_t locate, uint64_t ref, uint32_t shares, uint64_t match, uint64_t ts) {
    head(31, 'E', locate, ts);
    u64(ref);
    u32(shares);
    u64(match);
  }

  void exec_price(uint16_t locate, uint64_t ref, uint32_t shares, uint64_t match, char printable,
                  uint32_t price, uint64_t ts) {
    head(36, 'C', locate, ts);
    u64(ref);
    u32(shares);
    u64(match);
    u8(static_cast<uint8_t>(printable));
    u32(price);
  }

  void cancel(uint16_t locate, uint64_t ref, uint32_t shares, uint64_t ts) {
    head(23, 'X', locate, ts);
    u64(ref);
    u32(shares);
  }

  void del(uint16_t locate, uint64_t ref, uint64_t ts) {
    head(19, 'D', locate, ts);
    u64(ref);
  }

  void replace(uint16_t locate, uint64_t ref, uint64_t new_ref, uint32_t shares, uint32_t price,
               uint64_t ts) {
    head(35, 'U', locate, ts);
    u64(ref);
    u64(new_ref);
    u32(shares);
    u32(price);
  }

  // An unhandled type of arbitrary body — the walker must skip it by length.
  void other(char type, uint16_t body_len, uint64_t ts) {
    head(static_cast<uint16_t>(11 + body_len), type, 0, ts);
    for (uint16_t i = 0; i < body_len; ++i) u8(0xAB);
  }
};

// The same application loop replay.cpp uses, in miniature.
struct Counters {
  long long unknown_ref = 0;
  long long over_size = 0;
  long long dup_add = 0;
  long long skipped = 0;
};

void apply(const itch::Message& m, std::vector<ob::OrderBook>& books, Counters* c) {
  const uint16_t loc = itch::locate(m);
  ob::OrderBook& book = books[loc];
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
        book.order_qty(u.new_ref) ? ++c->over_size : ++c->unknown_ref;
      }
      break;
    }
    case 'R':
    case 'S':
      break;
    default:
      ++c->skipped;
  }
}

using Depth = std::vector<std::pair<int64_t, int64_t>>;

void round_trip() {
  Enc e;
  const uint64_t t = 34'200'000'000'000ull;  // 09:30 in ns since midnight
  e.system_event('Q', t);
  e.directory(1, "AAPL    ", t);
  e.directory(2, "MSFT    ", t + 1);

  e.add(1, 101, 'B', 100, "AAPL    ", 2'750'000, t + 10);
  e.add(1, 102, 'S', 50, "AAPL    ", 2'750'500, t + 11, "NSDQ");  // 'F' path
  e.exec(1, 102, 30, 9001, t + 12);                 // 20 left on the ask
  e.exec_price(1, 102, 20, 9002, 'Y', 2'750'300, t + 13);  // ask side empty
  e.cancel(1, 101, 40, t + 14);                     // bid down to 60, priority kept
  e.replace(1, 101, 103, 60, 2'749'900, t + 15);    // re-priced under a new ref
  e.add(2, 201, 'B', 10, "MSFT    ", 1'500'000, t + 16);
  e.other('P', 33, t + 17);                         // trade message: skip by length

  // The punishments.
  e.add(2, 201, 'B', 10, "MSFT    ", 1'500'000, t + 18);  // duplicate ref
  e.exec(2, 999, 5, 9003, t + 19);                        // ref never added
  e.cancel(2, 201, 500, t + 20);                          // more shares than rest

  e.del(1, 103, t + 21);                                  // AAPL empties

  std::vector<ob::OrderBook> books(3);
  Counters c;
  long long seen = 0;

  itch::Reader r(e.buf.data(), e.buf.size());
  itch::Message m;
  bool checked_fields = false;
  while (r.next(&m)) {
    ++seen;
    if (m.type() == 'A' && itch::locate(m) == 1) {
      const auto a = itch::add_order(m);
      CHECK(a.ref == 101 && a.side == 'B' && a.shares == 100 && a.price == 2'750'000);
      CHECK(std::memcmp(a.stock, "AAPL    ", 8) == 0);
      CHECK(itch::timestamp(m) == t + 10);
      checked_fields = true;
    }
    apply(m, books, &c);

    if (m.type() == 'X' && itch::locate(m) == 1) {
      // Partial cancel keeps queue position and leaves 60 on the bid.
      CHECK(books[1].depth(ob::Side::Buy) == (Depth{{2'750'000, 60}}));
      CHECK(!books[1].best_ask().has_value());
    }
  }

  CHECK(checked_fields);
  CHECK(!r.truncated());
  CHECK(r.offset() == e.buf.size());
  CHECK(seen == 15);

  CHECK(!books[1].best_bid().has_value());  // AAPL emptied by the delete
  CHECK(books[2].depth(ob::Side::Buy) == (Depth{{1'500'000, 10}}));
  CHECK(books[2].order_qty(201) == 10);     // over-cancel refused untouched

  CHECK(c.dup_add == 1);
  CHECK(c.unknown_ref == 1);
  CHECK(c.over_size == 1);
  CHECK(c.skipped == 1);
}

void truncated_tail() {
  Enc e;
  e.add(1, 7, 'B', 1, "AAPL    ", 1'000'000, 42);
  e.add(1, 8, 'S', 1, "AAPL    ", 1'000'100, 43);

  // Cut mid-message: the first parses, the walk stops and says so.
  itch::Reader r(e.buf.data(), e.buf.size() - 5);
  itch::Message m;
  int n = 0;
  while (r.next(&m)) ++n;
  CHECK(n == 1);
  CHECK(r.truncated());

  // A length prefix of zero is corruption, not an empty message.
  const uint8_t zeros[2] = {0, 0};
  itch::Reader z(zeros, sizeof zeros);
  CHECK(!z.next(&m));
  CHECK(z.truncated());
}

void decode_primitives() {
  const uint8_t b[8] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08};
  CHECK(itch::be16(b) == 0x0102);
  CHECK(itch::be32(b) == 0x01020304u);
  CHECK(itch::be64(b) == 0x0102030405060708ull);
  CHECK(itch::ts48(b) == 0x010203040506ull);
}

}  // namespace

int main() {
  decode_primitives();
  round_trip();
  truncated_tail();

  if (failures == 0) {
    std::printf("ok — %d itch checks\n", checks);
    return 0;
  }
  std::fprintf(stderr, "%d/%d checks failed\n", failures, checks);
  return 1;
}
