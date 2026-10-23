#pragma once
// exec/schedule.hpp — how much of a parent order should be done by time t.
//
// A schedule is a pure function of (time, market volume). It knows nothing
// about the book or about how child orders are placed; ExecAlgo
// (exec/exec_algo.hpp) owns that. Keeping the two apart is what lets
// tests/test_exec_schedule.cpp check the arithmetic exactly, with no
// simulated market involved.
//
// Every schedule answers two questions at time t:
//
//   due(t)    — quantity that should already be filled: everything up to
//               the START of the current bucket. Being below this means
//               the algo is late and should cross the spread.
//   target(t) — quantity the algo is working toward by the END of the
//               current bucket. The gap target − filled is what it rests
//               passively.
//
// Both are integers, monotonically non-decreasing in t, and equal to the
// parent quantity at or after end_ns. Rounding never loses or invents
// shares: cumulative targets are computed from the cumulative fraction,
// not by adding rounded slices (adding rounded slices of 1000 / 3 gives
// 333 + 333 + 333 = 999).

#include "core/types.hpp"
#include <cstdint>
#include <span>

namespace engine::exec {

enum class AlgoType : uint8_t { TWAP, VWAP, POV };

struct ScheduleParams {
    AlgoType algo        = AlgoType::TWAP;
    Qty      parent_qty  = 0;
    uint64_t start_ns    = 0;
    uint64_t end_ns      = 0;
    // TWAP: number of equal buckets. VWAP: ignored (profile size decides).
    uint32_t num_buckets = 10;
    // VWAP: expected fraction of the window's volume in each bucket.
    // Need not sum to exactly 1; it is normalised. Non-owning: must
    // outlive the schedule.
    std::span<const double> volume_profile{};
    // POV: target share of total traded volume, own fills included.
    // Valid range (0, 0.5].
    double   pov_rate    = 0.10;
};

class Schedule {
public:
    explicit Schedule(const ScheduleParams& p) noexcept : p_(p) {
        if (p_.algo == AlgoType::VWAP) {
            double s = 0.0;
            for (double w : p_.volume_profile) s += (w > 0.0 ? w : 0.0);
            profile_sum_ = s;
        }
    }

    [[nodiscard]] bool valid() const noexcept {
        if (p_.parent_qty == 0 || p_.end_ns <= p_.start_ns) return false;
        switch (p_.algo) {
            case AlgoType::TWAP: return p_.num_buckets > 0;
            case AlgoType::VWAP: return !p_.volume_profile.empty() && profile_sum_ > 0.0;
            case AlgoType::POV:  return p_.pov_rate > 0.0 && p_.pov_rate <= 0.5;
        }
        return false;
    }

    [[nodiscard]] uint32_t buckets() const noexcept {
        switch (p_.algo) {
            case AlgoType::TWAP: return p_.num_buckets;
            case AlgoType::VWAP: return static_cast<uint32_t>(p_.volume_profile.size());
            case AlgoType::POV:  return 1;
        }
        return 1;
    }

    // Index of the bucket containing t, clamped to [0, buckets()).
    [[nodiscard]] uint32_t bucket_of(uint64_t t) const noexcept {
        if (t <= p_.start_ns) return 0;
        const uint32_t n = buckets();
        if (t >= p_.end_ns) return n - 1;
        const uint64_t span = p_.end_ns - p_.start_ns;
        // (t - start) * n can overflow for long windows in ns; do it in
        // long double, then clamp. Exactness at boundaries is checked by
        // tests (bucket k starts at start + k*span/n).
        const auto b = static_cast<uint64_t>(
            static_cast<long double>(t - p_.start_ns) * n / static_cast<long double>(span));
        return static_cast<uint32_t>(b < n ? b : n - 1);
    }

    // Cumulative quantity at the END of bucket k (k = -1 → 0).
    [[nodiscard]] Qty cum_at_bucket_end(int64_t k) const noexcept {
        if (k < 0) return 0;
        const uint32_t n = buckets();
        if (k >= static_cast<int64_t>(n) - 1) return p_.parent_qty;
        const uint64_t Q = p_.parent_qty;
        if (p_.algo == AlgoType::TWAP) {
            return static_cast<Qty>(Q * static_cast<uint64_t>(k + 1) / n);
        }
        // VWAP: round(Q × cumulative normalised weight). Round to nearest,
        // not floor: 1000 × (3/10) is 299.99999999999994 in binary floating
        // point, and floor turned it into 299 (caught by
        // test_exec_schedule). Rounding a monotone cumulative fraction is
        // still monotone, so due/target cannot go backwards.
        double c = 0.0;
        for (int64_t i = 0; i <= k; ++i) {
            const double w = p_.volume_profile[static_cast<std::size_t>(i)];
            c += (w > 0.0 ? w : 0.0);
        }
        const long double frac = static_cast<long double>(c) / profile_sum_;
        const auto q = static_cast<uint64_t>(static_cast<long double>(Q) * frac + 0.5L);
        return static_cast<Qty>(q < Q ? q : Q);
    }

    // POV: own_target = rate/(1-rate) × other participants' volume, so
    // that own / (own + others) = rate. Capped at parent_qty.
    [[nodiscard]] Qty pov_target(uint64_t others_volume) const noexcept {
        const long double r = p_.pov_rate;
        const auto q = static_cast<uint64_t>(r / (1.0L - r) * static_cast<long double>(others_volume));
        return static_cast<Qty>(q < p_.parent_qty ? q : p_.parent_qty);
    }

    // others_volume is only read by POV.
    [[nodiscard]] Qty due(uint64_t t, uint64_t others_volume = 0) const noexcept {
        if (t >= p_.end_ns) return p_.parent_qty;
        if (p_.algo == AlgoType::POV) return pov_target(others_volume);
        return cum_at_bucket_end(static_cast<int64_t>(bucket_of(t)) - 1);
    }

    [[nodiscard]] Qty target(uint64_t t, uint64_t others_volume = 0) const noexcept {
        if (t >= p_.end_ns) return p_.parent_qty;
        if (p_.algo == AlgoType::POV) return pov_target(others_volume);
        return cum_at_bucket_end(bucket_of(t));
    }

    [[nodiscard]] const ScheduleParams& params() const noexcept { return p_; }

private:
    ScheduleParams p_;
    double profile_sum_ = 0.0;
};

} // namespace engine::exec
