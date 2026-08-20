// Tests for the latency histogram. Kept out of tests.cpp on purpose: that file
// mirrors test/engine.test.js case for case, and this is measurement code, not
// matching semantics. It still needs tests — a histogram that quietly
// misreports would make every published number wrong.

#include <cstdio>

#include "hist.hpp"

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

using bench::Histogram;

static void empty_histogram_reports_zero() {
  Histogram h;
  CHECK(h.count() == 0);
  CHECK(h.max() == 0);
  CHECK(h.mean() == 0.0);
  CHECK(h.percentile(50) == 0);
}

static void small_values_are_exact() {
  // Below kSubCount every value gets its own bucket, so there is no estimation
  // error at all down here — where a fast cancel lands.
  for (uint64_t v = 0; v < Histogram::kSubCount; ++v) {
    Histogram h;
    h.record(v);
    CHECK(h.percentile(50) == v);
    CHECK(h.max() == v);
  }
}

static void large_values_stay_within_relative_error() {
  // A bucket is at most 1/64 of the values it holds, so a midpoint estimate is
  // within 1/128 (0.78%) of the truth — at any magnitude.
  for (uint64_t v = 64; v < (uint64_t{1} << 40); v = v * 3 / 2 + 1) {
    Histogram h;
    h.record(v);
    const uint64_t est = h.percentile(50);
    const double err = (est > v ? double(est - v) : double(v - est)) / double(v);
    CHECK(err <= 1.0 / 128.0);
    CHECK(h.max() == v);  // max is tracked exactly, never bucketed
  }
}

static void percentiles_track_a_known_distribution() {
  Histogram h;
  for (uint64_t v = 1; v <= 1000; ++v) h.record(v);
  CHECK(h.count() == 1000);
  CHECK(h.max() == 1000);
  CHECK(h.mean() > 500.0 && h.mean() < 501.0);

  // Uniform 1..1000: the p-th percentile sits at ~p*10, within bucket error.
  const uint64_t p50 = h.percentile(50);
  const uint64_t p90 = h.percentile(90);
  const uint64_t p99 = h.percentile(99);
  CHECK(p50 >= 496 && p50 <= 504);
  CHECK(p90 >= 892 && p90 <= 908);
  CHECK(p99 >= 982 && p99 <= 998);
}

static void percentiles_are_monotonic() {
  Histogram h;
  for (uint64_t v = 1; v <= 100000; v += 7) h.record(v);
  CHECK(h.percentile(50) <= h.percentile(90));
  CHECK(h.percentile(90) <= h.percentile(99));
  CHECK(h.percentile(99) <= h.percentile(99.9));
  CHECK(h.percentile(99.9) <= h.max());
}

static void one_slow_sample_shows_up_in_the_tail() {
  // The case the whole histogram exists for: a single outlier among many fast
  // samples must not be averaged away.
  Histogram h;
  for (int i = 0; i < 999; ++i) h.record(100);
  h.record(50000);
  CHECK(h.percentile(50) == 100);
  CHECK(h.max() == 50000);
  CHECK(h.mean() < 200.0);  // the mean barely moves — which is the point
}

int main() {
  empty_histogram_reports_zero();
  small_values_are_exact();
  large_values_stay_within_relative_error();
  percentiles_track_a_known_distribution();
  percentiles_are_monotonic();
  one_slow_sample_shows_up_in_the_tail();

  if (failures == 0) {
    std::printf("ok — %d histogram checks\n", checks);
    return 0;
  }
  std::fprintf(stderr, "%d/%d checks failed\n", failures, checks);
  return 1;
}
