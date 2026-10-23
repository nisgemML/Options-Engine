#pragma once
// exec/exec_algo.hpp — parent-order execution (TWAP / VWAP / POV) on top of
// OrderBook, with transaction-cost analysis against the arrival price.
//
// What it does
//   A parent order ("buy 20,000 by 10:01, no higher than 100.10") is cut
//   into child orders over time. Schedule (exec/schedule.hpp) says how much
//   should be done by now; ExecAlgo decides how to get there:
//
//     * Passive: the part of the current bucket not yet filled rests as ONE
//       limit child at the near touch (best bid for a buy), capped at the
//       limit price. If someone steps ahead of it, it is cancelled and
//       reposted at the new touch. If the bucket's target grows, the child
//       is resized with modify_order, which loses time priority on an
//       increase, as on a real venue.
//     * Aggressive catch-up: anything below due() — quantity an earlier
//       bucket should already have finished — is sent as an IOC at the far
//       touch, again capped at the limit price. POV is aggressive-only: it
//       crosses for whatever its participation target says it is behind.
//     * End of window: the remainder is swept with one IOC (subject to the
//       limit), the working child is cancelled, and the algo stops. Any
//       quantity the limit price prevented is reported, not hidden.
//
// Invariants (checked by tests/test_exec_algo.cpp on every fill)
//   * never fills more than the parent quantity;
//   * never fills at a price worse than the limit;
//   * at most one resting child at a time, so it never trades with itself;
//   * own fills reported by the book sum to filled().
//
// Threading: single-threaded by design, like OrderBook. step() calls into
// the book and the book calls back into on_execution() synchronously from
// inside add_order(). on_execution() only updates counters, so that
// re-entry is safe; it never sends or cancels orders.
//
// Fills: OrderBook reports each fill once, from the aggressor's side
// (order_id = aggressor, contra_order_id = resting order). A fill counts as
// ours if either id is one of our live child ids. Everything else is other
// participants' volume, which POV and the interval VWAP benchmark use.

#include "core/order_book.hpp"
#include "core/types.hpp"
#include "exec/schedule.hpp"
#include <cstdint>

namespace engine::exec {

struct ExecParams {
    ScheduleParams schedule{};
    Side     side         = Side::Buy;
    Price    limit_price  = PRICE_INVALID;   // PRICE_INVALID = no limit
    Price    tick_size    = 10'000;          // 0.01 in fixed-point
    Qty      max_child_qty = 1'000'000;      // cap on any single child
    uint32_t account_id   = 0;               // STP key for every child
    OrderId  first_child_id = 0;             // ids first_child_id, +1, ...
};

// Transaction-cost analysis. Prices are fixed-point (see core/types.hpp).
struct ExecReport {
    Qty      parent_qty        = 0;
    Qty      filled_qty        = 0;
    Qty      unfilled_qty      = 0;   // left when the window closed
    Qty      passive_qty       = 0;   // filled while resting
    Qty      aggressive_qty    = 0;   // filled by our IOCs
    uint32_t children_sent     = 0;
    uint32_t passive_children  = 0;
    uint32_t ioc_children      = 0;
    uint32_t cancels           = 0;
    uint32_t resizes           = 0;
    Price    arrival_mid       = PRICE_INVALID;
    double   avg_fill_price    = 0.0;  // fixed-point units, as double
    double   interval_vwap     = 0.0;  // all trades during the window
    double   slippage_vs_arrival_bps = 0.0;  // + = cost to us
    double   slippage_vs_vwap_bps    = 0.0;  // + = worse than market VWAP
    double   participation     = 0.0;  // own / total traded volume
    uint64_t market_volume     = 0;    // total traded, own included
    Qty      max_schedule_lag  = 0;    // max (due − filled) seen at a step
    // Invariant counters — must stay 0.
    uint32_t overfill_events   = 0;
    uint32_t limit_violations  = 0;
};

class ExecAlgo {
public:
    enum class State : uint8_t { Pending, Running, Done };

    ExecAlgo(OrderBook& book, const ExecParams& p) noexcept;

    // Drive the algo. Call with non-decreasing timestamps; the first call at
    // or after start_ns records the arrival price.
    void step(uint64_t now_ns) noexcept;

    // Feed EVERY execution report the book emits, ours or not.
    void on_execution(const ExecutionReport& rpt) noexcept;

    [[nodiscard]] State state() const noexcept { return state_; }
    [[nodiscard]] bool  done()  const noexcept { return state_ == State::Done; }
    [[nodiscard]] Qty   filled() const noexcept { return filled_; }
    [[nodiscard]] Qty   working_qty() const noexcept { return working_remaining_; }
    [[nodiscard]] const Schedule& schedule() const noexcept { return sched_; }
    [[nodiscard]] uint64_t others_volume() const noexcept { return others_volume_; }

    // Complete once done(); a snapshot of progress before that.
    [[nodiscard]] ExecReport report() const noexcept;

private:
    [[nodiscard]] Qty   remaining() const noexcept { return params_.schedule.parent_qty - filled_; }
    [[nodiscard]] bool  price_ok(Price px) const noexcept;
    [[nodiscard]] Price passive_price(const BestQuote& q) const noexcept;
    [[nodiscard]] Price aggressive_price(const BestQuote& q) const noexcept;
    void send_ioc(Qty qty, const BestQuote& q) noexcept;
    void cancel_working() noexcept;
    void finish() noexcept;

    OrderBook& book_;
    ExecParams params_;
    Schedule   sched_;
    State      state_ = State::Pending;

    OrderId next_id_;
    OrderId working_id_ = ORDER_ID_INVALID;   // resting passive child
    Price   working_px_ = PRICE_INVALID;
    Qty     working_remaining_ = 0;
    Qty     working_filled_ = 0;              // fills on the current child id
    OrderId ioc_id_ = ORDER_ID_INVALID;       // IOC in flight (inside add_order)

    Qty      filled_ = 0;
    Qty      passive_filled_ = 0;
    Qty      aggressive_filled_ = 0;
    double   own_notional_ = 0.0;
    uint64_t others_volume_ = 0;
    double   market_notional_ = 0.0;
    uint64_t market_volume_ = 0;

    uint32_t children_ = 0, passive_children_ = 0, ioc_children_ = 0;
    uint32_t cancels_ = 0, resizes_ = 0;
    Qty      max_lag_ = 0;
    Qty      unfilled_at_close_ = 0;
    Price    arrival_mid_ = PRICE_INVALID;
    uint32_t overfill_ = 0, limit_viol_ = 0;
};

} // namespace engine::exec
