#pragma once
// A latency histogram: fixed-size, allocation-free, constant relative error.
//
// A mean hides the tail, and the tail is the interesting part of a matching
// engine's latency — the level erase that walks a vector, the rehash, the
// cache miss. So every sample is recorded and the report is percentiles.
//
// Keeping every sample would cost 8 bytes per op (16 MB at 2M ops) plus a sort
// to report; bucketing costs one increment per op and one pass over the
// buckets at the end. The cost is precision: a percentile is reported as the
// midpoint of the bucket it lands in.
//
// Layout (HdrHistogram's): values below kSubCount are exact, one bucket each.
// Above that, every power of two is split into kSubCount linear sub-buckets,
// so bucket width grows with magnitude and *relative* error stays flat — 1 ns
// resolution near 40 ns, 512 ns resolution near 40 us, ~1.6% either way.

#include <cstdint>

namespace bench {

class Histogram {
 public:
  // 64 sub-buckets per power of two: a bucket is never wider than 1/64 (1.6%)
  // of the values it holds, so a midpoint estimate is within 0.8%.
  static constexpr int kSubBits = 6;
  static constexpr uint32_t kSubCount = uint32_t{1} << kSubBits;
  // Enough sub-bucket rows to cover every uint64_t: the top row is the one
  // holding values with bit 63 set.
  static constexpr int kBucketCount = 64 * static_cast<int>(kSubCount);

  void record(uint64_t value) {
    ++count_;
    sum_ += value;
    if (value > max_) max_ = value;
    ++slots_[index_of(value)];
  }

  uint64_t count() const { return count_; }
  uint64_t max() const { return max_; }
  double mean() const {
    return count_ == 0 ? 0.0 : static_cast<double>(sum_) / static_cast<double>(count_);
  }

  /** Value at percentile p (0–100), estimated at the midpoint of its bucket. */
  uint64_t percentile(double p) const {
    if (count_ == 0) return 0;
    uint64_t want = static_cast<uint64_t>(p / 100.0 * static_cast<double>(count_) + 0.5);
    if (want == 0) want = 1;
    if (want > count_) want = count_;

    uint64_t seen = 0;
    for (int i = 0; i < kBucketCount; ++i) {
      seen += slots_[i];
      if (seen >= want) return midpoint_of(i);
    }
    return max_;
  }

 private:
  static int index_of(uint64_t value) {
    if (value < kSubCount) return static_cast<int>(value);
    // Drop the leading 1 bit and keep the kSubBits below it: that pair
    // (magnitude, sub-bucket) is the address.
    const int msb = 63 - __builtin_clzll(value);
    const int shift = msb - kSubBits;
    const uint32_t sub = static_cast<uint32_t>(value >> shift) & (kSubCount - 1);
    return (shift + 1) * static_cast<int>(kSubCount) + static_cast<int>(sub);
  }

  static uint64_t midpoint_of(int index) {
    if (index < static_cast<int>(kSubCount)) return static_cast<uint64_t>(index);
    const int shift = index / static_cast<int>(kSubCount) - 1;
    const uint64_t sub = static_cast<uint64_t>(index % static_cast<int>(kSubCount));
    const uint64_t low = (kSubCount + sub) << shift;      // bucket's lower bound
    return low + ((uint64_t{1} << shift) >> 1);           // + half its width
  }

  uint64_t slots_[kBucketCount] = {};
  uint64_t count_ = 0;
  uint64_t sum_ = 0;
  uint64_t max_ = 0;
};

}  // namespace bench
