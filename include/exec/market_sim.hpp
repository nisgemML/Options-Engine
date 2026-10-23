#pragma once
// exec/market_sim.hpp — synthetic background order flow for exercising
// ExecAlgo against a live OrderBook. Used by tests/test_exec_algo.cpp and
// examples/exec_algo_demo.cpp.
//
// This is NOT a market model. It is a deterministic stream that gives the
// algo something realistic-shaped to work against: makers quoting a few
// ticks either side of a random-walk "fair" mid, takers sending market
// IOCs (collared a few ticks past the fair mid) that trade through the book
// and through our resting child, and
// an optional trend so tests can push price through a limit. Nothing here
// claims the TCA numbers it produces say anything about a real venue.
//
// Deterministic by construction: a hand-rolled splitmix64 instead of
// <random> distributions, whose outputs are implementation-defined and
// differ between libstdc++ and libc++.

#include "core/order_book.hpp"
#include "core/types.hpp"
#include <cstdint>
#include <vector>

namespace engine::exec {

class MarketSim {
public:
    struct Params {
        Price    start_mid   = to_price(100.0);
        Price    tick        = 10'000;      // 0.01
        uint32_t quote_levels = 5;          // makers quote 1..N ticks away
        double   maker_prob  = 0.60;        // per step
        double   taker_prob  = 0.08;        // per step
        double   cancel_prob = 0.30;        // per step: cancel oldest quote
        Qty      maker_min = 100, maker_max = 500;
        Qty      taker_min = 50,  taker_max = 400;
        double   move_prob   = 0.02;        // per step: mid moves ±1 tick
        double   trend_ticks_per_step = 0.0;// deterministic drift (+ = up)
        uint32_t max_live    = 600;         // live maker quotes kept
        uint64_t seed        = 1;
    };

    MarketSim(OrderBook& book, const Params& p) : book_(book), p_(p), rng_(p.seed) {
        live_.reserve(p_.max_live + 1);
        mid_ = static_cast<double>(p_.start_mid);
    }

    // Lay down initial depth so the algo's first step sees a two-sided book.
    void seed_book(uint32_t per_level = 3) {
        for (uint32_t k = 1; k <= p_.quote_levels; ++k)
            for (uint32_t i = 0; i < per_level; ++i) {
                quote(Side::Buy, k);
                quote(Side::Sell, k);
            }
    }

    void step() {
        if (uniform() < p_.move_prob) mid_ += (uniform() < 0.5 ? -1.0 : 1.0) * static_cast<double>(p_.tick);
        mid_ += p_.trend_ticks_per_step * static_cast<double>(p_.tick);

        if (uniform() < p_.maker_prob)
            quote(uniform() < 0.5 ? Side::Buy : Side::Sell,
                  1 + static_cast<uint32_t>(next() % p_.quote_levels));

        if (uniform() < p_.taker_prob) {
            Order o{};
            o.id = next_id_++;
            o.qty = o.qty_remaining = rand_qty(p_.taker_min, p_.taker_max);
            o.symbol = book_.symbol();
            o.side = uniform() < 0.5 ? Side::Buy : Side::Sell;
            // Collared IOC, not a bare market order. The first version used
            // OrderType::Market; once old quotes were cancelled during a
            // trend, a 400-lot could sweep dollars deep through the thin
            // book and fill a resting limit far from the market — which let
            // a limit-priced TWAP "complete" in a rally it should have sat
            // out. Real venues collar market orders; so does this.
            const Price collar = static_cast<Price>(p_.quote_levels + 2) * p_.tick;
            const Price m = round_to_tick(mid_);
            o.price = o.side == Side::Buy ? m + collar : m - collar;
            o.type = OrderType::IOC;
            o.status = OrderStatus::New;
            book_.add_order(o);
        }

        if ((uniform() < p_.cancel_prob || live_.size() > p_.max_live) && !live_.empty()) {
            book_.cancel_order(live_.front());     // false if already filled
            live_.erase(live_.begin());
        }
    }

    [[nodiscard]] Price fair_mid() const noexcept { return round_to_tick(mid_); }

private:
    void quote(Side s, uint32_t ticks_away) {
        const Price m = round_to_tick(mid_);
        const Price off = static_cast<Price>(ticks_away) * p_.tick;
        Order o{};
        o.id = next_id_++;
        o.price = s == Side::Buy ? m - off : m + off;
        if (o.price <= 0) return;
        o.qty = o.qty_remaining = rand_qty(p_.maker_min, p_.maker_max);
        o.symbol = book_.symbol();
        o.side = s;
        o.type = OrderType::Limit;
        o.status = OrderStatus::New;
        if (book_.add_order(o)) live_.push_back(o.id);
    }

    [[nodiscard]] Price round_to_tick(double px) const noexcept {
        const double t = static_cast<double>(p_.tick);
        return static_cast<Price>(static_cast<int64_t>(px / t + 0.5)) * p_.tick;
    }

    uint64_t next() noexcept {                     // splitmix64
        uint64_t z = (rng_ += 0x9E3779B97F4A7C15ull);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    }
    double uniform() noexcept { return static_cast<double>(next() >> 11) * 0x1.0p-53; }
    Qty rand_qty(Qty lo, Qty hi) noexcept { return lo + static_cast<Qty>(next() % (hi - lo + 1)); }

    OrderBook& book_;
    Params     p_;
    uint64_t   rng_;
    double     mid_;
    OrderId    next_id_ = 1;                       // algo ids live far above
    std::vector<OrderId> live_;
};

} // namespace engine::exec
