#pragma once
// NASDAQ TotalView-ITCH 5.0: framing and message decode.
//
// C++17, header-only, zero dependencies. The file format is a stream of
// messages, each prefixed by a 2-byte big-endian length; the first payload
// byte is the message type. Every multi-byte field is big-endian. This header
// walks the framing and decodes the order-lifecycle messages the book can
// apply — A/F add, E/C execute, X reduce, D delete, U replace — plus the
// directory ('R') and system events ('S'). Everything else is counted and
// skipped by its length prefix, which is the whole point of length framing.
//
// Decoding is memcpy into a stack integer plus a byte swap — never a
// reinterpret_cast of the buffer. A cast through an unaligned, differently-
// typed pointer is undefined behavior under strict aliasing, and the compiler
// turns the memcpy into the same single load anyway. See DESIGN.md.
//
// Prices are uint32 with 4 implied decimals and convert losslessly into the
// book's int64 ticks. Timestamps are 48-bit nanoseconds since midnight.

#include <cstdint>
#include <cstring>

namespace itch {

inline uint16_t be16(const uint8_t* p) {
  uint16_t v;
  std::memcpy(&v, p, sizeof v);
  return __builtin_bswap16(v);
}

inline uint32_t be32(const uint8_t* p) {
  uint32_t v;
  std::memcpy(&v, p, sizeof v);
  return __builtin_bswap32(v);
}

inline uint64_t be64(const uint8_t* p) {
  uint64_t v;
  std::memcpy(&v, p, sizeof v);
  return __builtin_bswap64(v);
}

/** 48-bit big-endian nanoseconds since midnight. */
inline uint64_t ts48(const uint8_t* p) {
  return (static_cast<uint64_t>(be16(p)) << 32) | be32(p + 2);
}

/** One framed message: `type` is data[0], fields follow. */
struct Message {
  const uint8_t* data;
  uint16_t len;
  char type() const { return static_cast<char>(data[0]); }
};

// Walks the length-prefixed framing over an mmap'd (or otherwise contiguous)
// buffer. A truncated final message stops the walk and is reported, not
// silently dropped — a feed handler that rounds a corrupt tail down to "done"
// has no business counting integrity violations.
class Reader {
 public:
  Reader(const uint8_t* data, size_t size) : data_(data), size_(size) {}

  bool next(Message* out) {
    if (off_ + 2 > size_) {
      truncated_ = off_ != size_;
      return false;
    }
    const uint16_t len = be16(data_ + off_);
    if (len == 0 || off_ + 2 + len > size_) {
      truncated_ = true;
      return false;
    }
    out->data = data_ + off_ + 2;
    out->len = len;
    off_ += 2 + static_cast<size_t>(len);
    return true;
  }

  bool truncated() const { return truncated_; }
  size_t offset() const { return off_; }

 private:
  const uint8_t* data_;
  size_t size_;
  size_t off_ = 0;
  bool truncated_ = false;
};

// Every message starts locate(2) tracking(2) timestamp(6) after the type
// byte; the order-lifecycle bodies follow at offset 11.

inline uint16_t locate(const Message& m) { return be16(m.data + 1); }
inline uint64_t timestamp(const Message& m) { return ts48(m.data + 5); }

struct AddOrder {  // 'A' (36 bytes) and 'F' (40, adds an attribution)
  uint64_t ref;
  char side;  // 'B' or 'S'
  uint32_t shares;
  const uint8_t* stock;  // 8 chars, space-padded
  int64_t price;
};
inline AddOrder add_order(const Message& m) {
  return {be64(m.data + 11), static_cast<char>(m.data[19]), be32(m.data + 20), m.data + 24,
          static_cast<int64_t>(be32(m.data + 32))};
}

struct Executed {  // 'E' (31 bytes)
  uint64_t ref;
  uint32_t shares;
  uint64_t match;
};
inline Executed executed(const Message& m) {
  return {be64(m.data + 11), be32(m.data + 19), be64(m.data + 23)};
}

struct ExecutedPrice {  // 'C' (36 bytes): 'E' plus printable flag and price
  uint64_t ref;
  uint32_t shares;
  char printable;
  int64_t price;
};
inline ExecutedPrice executed_price(const Message& m) {
  return {be64(m.data + 11), be32(m.data + 19), static_cast<char>(m.data[31]),
          static_cast<int64_t>(be32(m.data + 32))};
}

struct CancelShares {  // 'X' (23 bytes): shed shares, keep priority
  uint64_t ref;
  uint32_t shares;
};
inline CancelShares cancel_shares(const Message& m) {
  return {be64(m.data + 11), be32(m.data + 19)};
}

inline uint64_t delete_ref(const Message& m) { return be64(m.data + 11); }  // 'D' (19)

struct Replace {  // 'U' (35 bytes): new id, new price, queue position lost
  uint64_t ref;
  uint64_t new_ref;
  uint32_t shares;
  int64_t price;
};
inline Replace replace(const Message& m) {
  return {be64(m.data + 11), be64(m.data + 19), be32(m.data + 27),
          static_cast<int64_t>(be32(m.data + 31))};
}

/** 'R' (39 bytes): the day's directory. Locates are a dense 1-based index,
    which is why the replay's books live in a plain array. */
inline const uint8_t* directory_stock(const Message& m) { return m.data + 11; }

inline char system_event(const Message& m) { return static_cast<char>(m.data[11]); }  // 'S' (12)

}  // namespace itch
