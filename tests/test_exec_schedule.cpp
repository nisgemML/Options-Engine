// test_exec_schedule.cpp — exact arithmetic of TWAP / VWAP / POV schedules.
//
// No book, no simulated market: these are the numbers ExecAlgo steers by,
// so they are checked to the share. The properties that matter:
//   * cumulative targets never lose or invent shares to rounding;
//   * due() and target() are monotone in time and reach parent_qty at the end;
//   * bucket boundaries land exactly where they should, including over a
//     full trading day in nanoseconds (where a naive (t * n) overflows).

#include "exec/schedule.hpp"
#include <cstdio>
#include <vector>

using namespace engine;
using namespace engine::exec;

static int passed = 0;
static int failed = 0;

#define CHECK(cond, msg) \
    do { \
        if (!(cond)) { \
            fprintf(stderr, "FAIL [%s:%d] %s\n", __FILE__, __LINE__, msg); \
            ++failed; \
        } else { \
            ++passed; \
        } \
    } while(0)

static ScheduleParams twap(Qty q, uint32_t n, uint64_t start = 1'000, uint64_t end = 1'000 + 3'000'000) {
    ScheduleParams p{};
    p.algo = AlgoType::TWAP; p.parent_qty = q; p.num_buckets = n;
    p.start_ns = start; p.end_ns = end;
    return p;
}

static void test_twap_rounding_is_exact() {
    Schedule s(twap(1000, 3));
    CHECK(s.valid(), "TWAP params valid");
    CHECK(s.cum_at_bucket_end(-1) == 0,    "nothing due before the first bucket");
    CHECK(s.cum_at_bucket_end(0)  == 333,  "bucket 0 ends at floor(1000/3)");
    CHECK(s.cum_at_bucket_end(1)  == 666,  "bucket 1 ends at floor(2000/3)");
    CHECK(s.cum_at_bucket_end(2)  == 1000, "last bucket ends at the full quantity, not 999");
}

static void test_twap_due_and_target_at_boundaries() {
    const auto p = twap(1000, 3);
    Schedule s(p);
    const uint64_t span = p.end_ns - p.start_ns;   // 3,000,000: divisible by 3
    CHECK(s.due(p.start_ns) == 0 && s.target(p.start_ns) == 333, "at start: due 0, working toward 333");
    CHECK(s.bucket_of(p.start_ns + span / 3 - 1) == 0, "one ns before boundary is still bucket 0");
    CHECK(s.bucket_of(p.start_ns + span / 3) == 1,     "boundary itself starts bucket 1");
    CHECK(s.due(p.start_ns + span / 3) == 333,         "bucket 1: bucket 0's quantity is now due");
    CHECK(s.target(p.start_ns + span / 3) == 666,      "bucket 1: working toward 666");
    CHECK(s.due(p.end_ns) == 1000 && s.target(p.end_ns) == 1000, "at end everything is due");
    CHECK(s.due(p.end_ns + 999) == 1000, "after end everything is due");
    CHECK(s.due(0) == 0 && s.bucket_of(0) == 0, "before start clamps to bucket 0");
}

static void test_monotone_and_complete_many_shapes() {
    const Qty qs[] = {1, 7, 10, 999, 1000, 20'000, 4'000'000'000u};
    const uint32_t ns[] = {1, 3, 10, 13, 390};
    bool ok_mono = true, ok_end = true, ok_le = true;
    for (Qty q : qs) for (uint32_t n : ns) {
        const auto p = twap(q, n, 0, 7'777'777);
        Schedule s(p);
        Qty prev_due = 0, prev_tgt = 0;
        for (uint64_t t = 0; t <= p.end_ns; t += 7'919) {
            const Qty d = s.due(t), g = s.target(t);
            if (d < prev_due || g < prev_tgt) ok_mono = false;
            if (d > g || g > q) ok_le = false;
            prev_due = d; prev_tgt = g;
        }
        if (s.due(p.end_ns) != q || s.cum_at_bucket_end(n - 1) != q) ok_end = false;
    }
    CHECK(ok_mono, "due/target never decrease over time (35 shapes)");
    CHECK(ok_le,   "due <= target <= parent everywhere");
    CHECK(ok_end,  "every shape finishes at exactly parent_qty");
}

static void test_vwap_profile() {
    const std::vector<double> prof{1, 2, 3, 4};
    ScheduleParams p{};
    p.algo = AlgoType::VWAP; p.parent_qty = 1000; p.volume_profile = prof;
    p.start_ns = 0; p.end_ns = 4'000;
    Schedule s(p);
    CHECK(s.valid() && s.buckets() == 4, "VWAP: one bucket per profile entry");
    CHECK(s.cum_at_bucket_end(0) == 100, "10% after bucket 0");
    CHECK(s.cum_at_bucket_end(1) == 300, "30% after bucket 1");
    CHECK(s.cum_at_bucket_end(2) == 600, "60% after bucket 2");
    CHECK(s.cum_at_bucket_end(3) == 1000, "100% after bucket 3");
    CHECK(s.due(2'500) == 300 && s.target(2'500) == 600, "mid-bucket-2: due 300, target 600");

    const std::vector<double> frac{0.1, 0.2, 0.3, 0.4};
    ScheduleParams p2 = p; p2.volume_profile = frac;
    Schedule s2(p2);
    bool same = true;
    for (int k = -1; k < 4; ++k) same &= s.cum_at_bucket_end(k) == s2.cum_at_bucket_end(k);
    CHECK(same, "profile is normalised: {1,2,3,4} == {.1,.2,.3,.4}");

    const std::vector<double> holes{0, 1, -5, 1};
    ScheduleParams p3 = p; p3.volume_profile = holes;
    Schedule s3(p3);
    CHECK(s3.cum_at_bucket_end(0) == 0 && s3.cum_at_bucket_end(1) == 500 &&
          s3.cum_at_bucket_end(2) == 500 && s3.cum_at_bucket_end(3) == 1000,
          "zero and negative weights mean no volume expected in that bucket");
}

static void test_pov_target() {
    ScheduleParams p{};
    p.algo = AlgoType::POV; p.parent_qty = 5'000; p.pov_rate = 0.10;
    p.start_ns = 0; p.end_ns = 1'000;
    Schedule s(p);
    CHECK(s.valid(), "POV 10% valid");
    CHECK(s.pov_target(9'000) == 1'000, "10%: 1000 own vs 9000 others = 10% of 10,000");
    CHECK(s.pov_target(0) == 0, "no market volume, nothing due");
    CHECK(s.pov_target(1'000'000) == 5'000, "capped at parent quantity");
    CHECK(s.due(500, 9'000) == s.target(500, 9'000), "POV due == target (no buckets)");
    CHECK(s.due(1'000, 0) == 5'000, "POV: everything due at end regardless of volume");

    ScheduleParams p2 = p; p2.pov_rate = 0.20;
    CHECK(Schedule(p2).pov_target(400) == 100, "20%: 100 own vs 400 others");
}

static void test_invalid_params() {
    CHECK(!Schedule(twap(0, 10)).valid(), "zero quantity invalid");
    CHECK(!Schedule(twap(10, 0)).valid(), "zero buckets invalid");
    CHECK(!Schedule(twap(10, 5, 100, 100)).valid(), "empty window invalid");
    ScheduleParams p{}; p.algo = AlgoType::POV; p.parent_qty = 10; p.end_ns = 10;
    p.pov_rate = 0.0;  CHECK(!Schedule(p).valid(), "POV rate 0 invalid");
    p.pov_rate = 0.6;  CHECK(!Schedule(p).valid(), "POV rate above 50% invalid");
    ScheduleParams v{}; v.algo = AlgoType::VWAP; v.parent_qty = 10; v.end_ns = 10;
    CHECK(!Schedule(v).valid(), "VWAP with no profile invalid");
    const std::vector<double> zeros{0, 0};
    v.volume_profile = zeros;
    CHECK(!Schedule(v).valid(), "VWAP with all-zero profile invalid");
}

static void test_full_day_in_ns() {
    // 6.5h session in ns with 390 one-minute buckets: (t - start) * n is
    // ~9e15, fine in long double; check boundaries land exactly.
    const uint64_t day = 23'400ull * 1'000'000'000ull;
    const auto p = twap(1'000'000, 390, 0, day);
    Schedule s(p);
    const uint64_t minute = day / 390;
    bool ok = true;
    for (uint32_t k = 0; k < 390; ++k) {
        if (s.bucket_of(k * minute) != k) ok = false;
        if (k > 0 && s.bucket_of(k * minute - 1) != k - 1) ok = false;
    }
    CHECK(ok, "390 one-minute buckets over a session in ns: every boundary exact");
}

int main() {
    test_twap_rounding_is_exact();
    test_twap_due_and_target_at_boundaries();
    test_monotone_and_complete_many_shapes();
    test_vwap_profile();
    test_pov_target();
    test_invalid_params();
    test_full_day_in_ns();
    printf("test_exec_schedule: %d passed, %d failed\n", passed, failed);
    return failed == 0 ? 0 : 1;
}
