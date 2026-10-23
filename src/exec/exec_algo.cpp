// exec_algo.cpp — see include/exec/exec_algo.hpp for the design.

#include "exec/exec_algo.hpp"
#include <algorithm>

namespace engine::exec {

ExecAlgo::ExecAlgo(OrderBook& book, const ExecParams& p) noexcept
    : book_(book), params_(p), sched_(p.schedule), next_id_(p.first_child_id)
{
    // An invalid schedule (zero qty, empty window, bad POV rate, empty VWAP
    // profile) never trades: it is Done from the start with everything
    // unfilled, which report() makes visible.
    if (!sched_.valid()) {
        state_ = State::Done;
        unfilled_at_close_ = p.schedule.parent_qty;
    }
}

bool ExecAlgo::price_ok(Price px) const noexcept {
    if (params_.limit_price == PRICE_INVALID) return true;
    return params_.side == Side::Buy ? px <= params_.limit_price
                                     : px >= params_.limit_price;
}

// Near touch, strictly inside the far touch, capped by the limit.
Price ExecAlgo::passive_price(const BestQuote& q) const noexcept {
    const Price tick = params_.tick_size;
    Price px = PRICE_INVALID;
    if (params_.side == Side::Buy) {
        if (q.bid_price != PRICE_INVALID)      px = q.bid_price;
        else if (q.ask_price != PRICE_INVALID) px = q.ask_price - tick;
        if (px == PRICE_INVALID) return px;
        if (q.ask_price != PRICE_INVALID && px >= q.ask_price) px = q.ask_price - tick;
        if (params_.limit_price != PRICE_INVALID) px = std::min(px, params_.limit_price);
    } else {
        if (q.ask_price != PRICE_INVALID)      px = q.ask_price;
        else if (q.bid_price != PRICE_INVALID) px = q.bid_price + tick;
        if (px == PRICE_INVALID) return px;
        if (q.bid_price != PRICE_INVALID && px <= q.bid_price) px = q.bid_price + tick;
        if (params_.limit_price != PRICE_INVALID) px = std::max(px, params_.limit_price);
    }
    return px > 0 ? px : PRICE_INVALID;
}

// Far touch only (one level of impact), or nothing if the limit forbids it.
Price ExecAlgo::aggressive_price(const BestQuote& q) const noexcept {
    const Price far = params_.side == Side::Buy ? q.ask_price : q.bid_price;
    if (far == PRICE_INVALID || !price_ok(far)) return PRICE_INVALID;
    return far;
}

void ExecAlgo::cancel_working() noexcept {
    if (working_id_ == ORDER_ID_INVALID) return;
    if (book_.cancel_order(working_id_)) ++cancels_;
    working_id_ = ORDER_ID_INVALID;
    working_px_ = PRICE_INVALID;
    working_remaining_ = 0;
    working_filled_ = 0;
}

void ExecAlgo::send_ioc(Qty qty, const BestQuote& q) noexcept {
    const Price px = aggressive_price(q);
    if (px == PRICE_INVALID) return;
    qty = std::min({qty, params_.max_child_qty, remaining()});
    if (qty == 0) return;

    Order o{};
    o.id = next_id_++;
    o.price = px;
    o.qty = o.qty_remaining = qty;
    o.symbol = book_.symbol();
    o.side = params_.side;
    o.type = OrderType::IOC;
    o.status = OrderStatus::New;
    o.account_id = params_.account_id;

    ioc_id_ = o.id;          // set before add_order: fills arrive inside it
    book_.add_order(o);
    ioc_id_ = ORDER_ID_INVALID;
    ++children_; ++ioc_children_;
}

void ExecAlgo::finish() noexcept {
    cancel_working();
    // Final sweep: as deep as the limit allows (or a market order if there
    // is no limit). Several passes only because max_child_qty may split it.
    for (int pass = 0; pass < 64 && remaining() > 0; ++pass) {
        const Qty before = filled_;
        Order o{};
        o.id = next_id_++;
        o.qty = o.qty_remaining = std::min(remaining(), params_.max_child_qty);
        o.symbol = book_.symbol();
        o.side = params_.side;
        o.status = OrderStatus::New;
        o.account_id = params_.account_id;
        if (params_.limit_price != PRICE_INVALID) {
            o.type = OrderType::IOC;
            o.price = params_.limit_price;
        } else {
            o.type = OrderType::Market;
            o.price = 0;
        }
        ioc_id_ = o.id;
        book_.add_order(o);
        ioc_id_ = ORDER_ID_INVALID;
        ++children_; ++ioc_children_;
        if (filled_ == before) break;   // nothing left at an acceptable price
    }
    unfilled_at_close_ = remaining();
    state_ = State::Done;
}

void ExecAlgo::step(uint64_t now) noexcept {
    if (state_ == State::Done) return;
    const ScheduleParams& sp = params_.schedule;

    if (state_ == State::Pending) {
        if (now < sp.start_ns) return;
        state_ = State::Running;
        const BestQuote q = book_.best_quote();
        if (q.bid_price != PRICE_INVALID && q.ask_price != PRICE_INVALID)
            arrival_mid_ = q.bid_price + (q.ask_price - q.bid_price) / 2;
        else if (q.bid_price != PRICE_INVALID) arrival_mid_ = q.bid_price;
        else if (q.ask_price != PRICE_INVALID) arrival_mid_ = q.ask_price;
    }

    if (now >= sp.end_ns || remaining() == 0) { finish(); return; }

    BestQuote q = book_.best_quote();
    const Qty due    = sched_.due(now, others_volume_);
    const Qty target = sched_.target(now, others_volume_);

    // 1. Behind an earlier bucket (or behind POV's participation target):
    //    pull the passive child and cross for the shortfall.
    const Qty lag = due > filled_ ? due - filled_ : 0;
    max_lag_ = std::max(max_lag_, lag);
    // Only pull the resting child if crossing is actually allowed. When the
    // far touch is through the limit, cancelling would just repost the same
    // child every step: the first version did exactly that and sent 15,019
    // children for one 20,000-share parent (examples/exec_algo_demo, limit
    // run). Keeping it resting at the limit is the only useful thing left.
    if (lag > 0 && aggressive_price(q) != PRICE_INVALID) {
        cancel_working();
        send_ioc(lag, q);
        if (remaining() == 0) { finish(); return; }
        q = book_.best_quote();
    }
    if (sp.algo == AlgoType::POV) return;   // POV never rests

    // 2. Rest the rest of the current bucket at the near touch.
    Qty want = target > filled_ ? target - filled_ : 0;
    want = std::min({want, remaining(), params_.max_child_qty});
    if (want == 0) { cancel_working(); return; }

    const Price px = passive_price(q);
    if (px == PRICE_INVALID) return;

    if (working_id_ != ORDER_ID_INVALID) {
        const bool stepped_ahead = params_.side == Side::Buy ? px > working_px_
                                                             : px < working_px_;
        if (stepped_ahead) {
            cancel_working();                       // repost at the new touch
        } else if (working_remaining_ < want) {
            // max_child_qty caps what one child id ever fills. Resizing a
            // partly filled child past that would break it, so post a
            // fresh child instead (priority is lost either way).
            if (working_filled_ + want > params_.max_child_qty) {
                cancel_working();
            } else if (book_.modify_order(working_id_, want)) {
                working_remaining_ = want;          // loses priority: correct
                ++resizes_;
                return;
            }
            cancel_working();                       // already gone
        } else {
            return;                                 // child is fine as is
        }
    }

    Order o{};
    o.id = next_id_++;
    o.price = px;
    o.qty = o.qty_remaining = want;
    o.symbol = book_.symbol();
    o.side = params_.side;
    o.type = OrderType::Limit;
    o.status = OrderStatus::New;
    o.account_id = params_.account_id;

    working_id_ = o.id;                 // before add_order, as with IOCs
    working_px_ = px;
    working_remaining_ = want;
    working_filled_ = 0;
    ++children_; ++passive_children_;
    if (!book_.add_order(o) || working_remaining_ == 0) {
        working_id_ = ORDER_ID_INVALID;  // rejected, or filled on arrival
        working_px_ = PRICE_INVALID;
        working_remaining_ = 0;
        working_filled_ = 0;
    }
}

void ExecAlgo::on_execution(const ExecutionReport& r) noexcept {
    if (state_ != State::Running) return;   // window closed: not our business
    const auto q = static_cast<uint64_t>(r.exec_qty);
    const double px = static_cast<double>(r.exec_price);

    market_volume_   += q;
    market_notional_ += px * static_cast<double>(q);

    const bool aggr_ioc = ioc_id_ != ORDER_ID_INVALID && r.order_id == ioc_id_;
    const bool aggr_wk  = working_id_ != ORDER_ID_INVALID && r.order_id == working_id_;
    const bool pass_wk  = working_id_ != ORDER_ID_INVALID && r.contra_order_id == working_id_;

    if (!aggr_ioc && !aggr_wk && !pass_wk) { others_volume_ += q; return; }

    if (filled_ + r.exec_qty > params_.schedule.parent_qty) ++overfill_;
    if (!price_ok(r.exec_price)) ++limit_viol_;
    filled_ += r.exec_qty;
    own_notional_ += px * static_cast<double>(q);

    if (pass_wk) passive_filled_ += r.exec_qty;
    else         aggressive_filled_ += r.exec_qty;

    if (aggr_wk || pass_wk) {
        working_remaining_ -= std::min(working_remaining_, r.exec_qty);
        working_filled_ += r.exec_qty;
        if (working_remaining_ == 0) {
            working_id_ = ORDER_ID_INVALID;   // fully filled: book freed it
            working_px_ = PRICE_INVALID;
            working_filled_ = 0;
        }
    }
}

ExecReport ExecAlgo::report() const noexcept {
    ExecReport r{};
    r.parent_qty       = params_.schedule.parent_qty;
    r.filled_qty       = filled_;
    r.unfilled_qty     = state_ == State::Done ? unfilled_at_close_ : remaining();
    r.passive_qty      = passive_filled_;
    r.aggressive_qty   = aggressive_filled_;
    r.children_sent    = children_;
    r.passive_children = passive_children_;
    r.ioc_children     = ioc_children_;
    r.cancels          = cancels_;
    r.resizes          = resizes_;
    r.arrival_mid      = arrival_mid_;
    r.market_volume    = market_volume_;
    r.max_schedule_lag = max_lag_;
    r.overfill_events  = overfill_;
    r.limit_violations = limit_viol_;

    const double sign = params_.side == Side::Buy ? 1.0 : -1.0;
    if (filled_ > 0) {
        r.avg_fill_price = own_notional_ / static_cast<double>(filled_);
        if (arrival_mid_ != PRICE_INVALID && arrival_mid_ != 0) {
            const double a = static_cast<double>(arrival_mid_);
            r.slippage_vs_arrival_bps = sign * (r.avg_fill_price - a) / a * 1e4;
        }
    }
    if (market_volume_ > 0) {
        r.interval_vwap = market_notional_ / static_cast<double>(market_volume_);
        r.participation = static_cast<double>(filled_) / static_cast<double>(market_volume_);
        if (filled_ > 0)
            r.slippage_vs_vwap_bps = sign * (r.avg_fill_price - r.interval_vwap)
                                     / r.interval_vwap * 1e4;
    }
    return r;
}

} // namespace engine::exec
