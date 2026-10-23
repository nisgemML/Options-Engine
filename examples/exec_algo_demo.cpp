// examples/exec_algo_demo.cpp — run TWAP, VWAP and POV on the same simulated
// market and print a transaction-cost table.
//
// Every algo gets an identical market: same MarketSim seed, same fresh
// book. The numbers come from synthetic flow (exec/market_sim.hpp), so they
// show the algos behaving as designed and the TCA arithmetic working; they
// are not a claim about execution quality on any real venue.
//
//   ./exec_algo_demo [seed] [trend_ticks_per_step]
//
// Exits non-zero if any run breaks an invariant (overfill, limit
// violation), so it doubles as a ctest smoke check.

#include "exec/exec_algo.hpp"
#include "exec/market_sim.hpp"
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <vector>

using namespace engine;
using namespace engine::exec;

namespace {

constexpr OrderId  kAlgoIdBase = 1ull << 40;
constexpr uint64_t kStepNs     = 1'000'000;            // 1 ms
constexpr uint64_t kWindowNs   = 60'000'000'000ull;    // 60 s

struct Sink {
    ExecAlgo* algo = nullptr;
    void operator()(const ExecutionReport& r) { if (algo) algo->on_execution(r); }
};

struct Run {
    const char* name;
    ExecReport  rep;
};

Run run_one(const char* name, ExecParams ep, const MarketSim::Params& mp) {
    Sink sink;
    auto book = std::make_unique<OrderBook>(0, OrderBook::MatchCallback(sink));
    MarketSim sim(*book, mp);
    sim.seed_book();
    ExecAlgo algo(*book, ep);
    sink.algo = &algo;
    for (uint64_t t = 0; !algo.done() && t <= ep.schedule.end_ns + kStepNs; t += kStepNs) {
        sim.step();
        algo.step(t);
    }
    return {name, algo.report()};
}

} // namespace

int main(int argc, char** argv) {
    MarketSim::Params mp{};
    mp.seed = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 42;
    mp.trend_ticks_per_step = argc > 2 ? std::strtod(argv[2], nullptr) : 0.002;

    static const std::vector<double> u_profile{12, 9, 7, 6, 5, 5, 6, 7, 9, 14};

    ExecParams base{};
    base.side = Side::Buy;
    base.schedule.parent_qty = 20'000;
    base.schedule.start_ns = 0;
    base.schedule.end_ns = kWindowNs;
    base.max_child_qty = 2'000;
    base.account_id = 99;
    base.first_child_id = kAlgoIdBase;

    ExecParams twap = base;  twap.schedule.algo = AlgoType::TWAP; twap.schedule.num_buckets = 12;
    ExecParams vwap = base;  vwap.schedule.algo = AlgoType::VWAP; vwap.schedule.volume_profile = u_profile;
    ExecParams pov  = base;  pov.schedule.algo  = AlgoType::POV;  pov.schedule.pov_rate = 0.10;
    ExecParams lim  = twap;  lim.limit_price = to_price(100.15);

    const Run runs[] = {
        run_one("TWAP x12", twap, mp),
        run_one("VWAP U-shape", vwap, mp),
        run_one("POV 10%", pov, mp),
        run_one("TWAP lim 100.15", lim, mp),
    };

    printf("Buy 20,000 over 60 s of synthetic flow (seed %llu, trend %.4f ticks/ms)\n\n",
           static_cast<unsigned long long>(mp.seed), mp.trend_ticks_per_step);
    printf("%-16s %8s %8s %8s %8s %6s %9s %9s %9s %9s %7s\n",
           "algo", "filled", "unfill", "passive", "aggr", "kids",
           "arrival", "avg px", "vs arr", "vs VWAP", "part%");
    int bad = 0;
    for (const Run& r : runs) {
        const ExecReport& e = r.rep;
        printf("%-16s %8u %8u %8u %8u %6u %9.4f %9.4f %7.2fbp %7.2fbp %6.2f%%\n",
               r.name, e.filled_qty, e.unfilled_qty, e.passive_qty, e.aggressive_qty,
               e.children_sent, from_price(e.arrival_mid), e.avg_fill_price / 1e6,
               e.slippage_vs_arrival_bps, e.slippage_vs_vwap_bps, e.participation * 100.0);
        if (e.overfill_events || e.limit_violations ||
            e.filled_qty + e.unfilled_qty != e.parent_qty) ++bad;
    }
    printf("\nvs arr: average fill vs arrival mid, + = cost. vs VWAP: vs all trades in the\n"
           "window. Synthetic market: these show the mechanics, not real-venue quality.\n");
    if (bad) { fprintf(stderr, "%d run(s) broke an invariant\n", bad); return 1; }
    return 0;
}
