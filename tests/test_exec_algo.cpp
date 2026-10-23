// test_exec_algo.cpp — ExecAlgo (TWAP / VWAP / POV) against a live OrderBook
// fed by MarketSim's synthetic background flow.
//
// The algo keeps its own counters. This test does NOT trust them: the book's
// match callback goes through a Sink that independently attributes every
// fill to "ours" or "theirs" by order-id range and re-checks, per fill:
//   * running own quantity never exceeds the parent (no overfill);
//   * no own fill is worse than the limit price;
//   * no single child order fills more than max_child_qty;
//   * the Sink's own-fill total equals ExecAlgo::filled().
// After each step it also checks filled <= target(t): the algo is never
// ahead of its schedule. At the end it checks that nothing of ours is left
// resting in the book.

#include "exec/exec_algo.hpp"
#include "exec/market_sim.hpp"
#include <cmath>
#include <cstdio>
#include <memory>
#include <unordered_map>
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

static constexpr OrderId  kAlgoIdBase = 1ull << 40;   // MarketSim ids start at 1
static constexpr uint64_t kStepNs     = 1'000'000;    // 1 ms
static constexpr uint64_t kWindowNs   = 60'000'000'000ull;  // 60 s

struct Sink {
    ExecAlgo* algo = nullptr;
    Qty       parent = 0;
    Side      side = Side::Buy;
    Price     limit = PRICE_INVALID;
    bool      window_open = false;   // mirror of algo Running state
    uint64_t  own = 0;
    uint32_t  overfills = 0, limit_viol = 0;
    std::unordered_map<OrderId, uint64_t> per_child;

    void operator()(const ExecutionReport& r) {
        const bool mine = r.order_id >= kAlgoIdBase || r.contra_order_id >= kAlgoIdBase;
        if (mine) {
            own += r.exec_qty;
            if (own > parent) ++overfills;
            if (limit != PRICE_INVALID &&
                (side == Side::Buy ? r.exec_price > limit : r.exec_price < limit)) ++limit_viol;
            per_child[r.order_id >= kAlgoIdBase ? r.order_id : r.contra_order_id] += r.exec_qty;
        }
        if (algo) algo->on_execution(r);
    }
};

struct RunResult {
    ExecReport rep{};
    uint64_t   sink_own = 0;
    uint32_t   sink_overfills = 0, sink_limit_viol = 0;
    uint64_t   max_child_fill = 0;
    uint32_t   ahead_of_schedule = 0;    // steps where filled > target
    uint32_t   behind_at_midpoint = 0;   // bucket midpoints where filled < due
    uint32_t   left_resting = 0;         // our orders still cancellable at the end
    bool       done = false;
};

// Heap-allocated: OrderBook is ~4.4 MB (docs/design.md §9).
struct Harness {
    Sink sink;
    std::unique_ptr<OrderBook> book = std::make_unique<OrderBook>(0, OrderBook::MatchCallback(sink));
};

static RunResult run(const ExecParams& ep, MarketSim::Params mp) {
    auto h = std::make_unique<Harness>();
    MarketSim sim(*h->book, mp);
    sim.seed_book();

    ExecAlgo algo(*h->book, ep);
    h->sink.algo = &algo;
    h->sink.parent = ep.schedule.parent_qty;
    h->sink.side = ep.side;
    h->sink.limit = ep.limit_price;

    RunResult rr{};
    const Schedule& s = algo.schedule();
    const uint64_t start = ep.schedule.start_ns, end = ep.schedule.end_ns;
    const uint32_t nb = s.buckets();
    const uint64_t bucket_ns = (end - start) / nb;

    for (uint64_t t = 0; t <= end + kStepNs && !algo.done(); t += kStepNs) {
        sim.step();
        algo.step(t);
        if (algo.state() == ExecAlgo::State::Running) {
            if (algo.filled() > s.target(t, algo.others_volume())) ++rr.ahead_of_schedule;
            if (ep.schedule.algo != AlgoType::POV && t > start) {
                const uint64_t into = (t - start) % bucket_ns;
                if (into >= bucket_ns / 2 && into < bucket_ns / 2 + kStepNs &&
                    algo.filled() < s.due(t)) ++rr.behind_at_midpoint;
            }
        }
    }

    rr.done = algo.done();
    rr.rep = algo.report();
    rr.sink_own = h->sink.own;
    rr.sink_overfills = h->sink.overfills;
    rr.sink_limit_viol = h->sink.limit_viol;
    for (auto& [id, q] : h->sink.per_child) rr.max_child_fill = std::max(rr.max_child_fill, q);
    for (OrderId id = kAlgoIdBase; id < kAlgoIdBase + rr.rep.children_sent; ++id)
        if (h->book->cancel_order(id)) ++rr.left_resting;
    return rr;
}

static ExecParams base_params(AlgoType a, Side side, Qty qty) {
    ExecParams ep{};
    ep.schedule.algo = a;
    ep.schedule.parent_qty = qty;
    ep.schedule.start_ns = 0;
    ep.schedule.end_ns = kWindowNs;
    ep.schedule.num_buckets = 12;
    ep.schedule.pov_rate = 0.10;
    ep.side = side;
    ep.max_child_qty = 5'000;
    ep.account_id = 99;
    ep.first_child_id = kAlgoIdBase;
    return ep;
}

static void check_invariants(const RunResult& r, const char* what) {
    char buf[160];
    snprintf(buf, sizeof buf, "%s: finished", what);                 CHECK(r.done, buf);
    snprintf(buf, sizeof buf, "%s: no overfill (algo)", what);       CHECK(r.rep.overfill_events == 0, buf);
    snprintf(buf, sizeof buf, "%s: no overfill (independent)", what);CHECK(r.sink_overfills == 0, buf);
    snprintf(buf, sizeof buf, "%s: no limit violation (algo)", what);CHECK(r.rep.limit_violations == 0, buf);
    snprintf(buf, sizeof buf, "%s: no limit violation (indep.)", what); CHECK(r.sink_limit_viol == 0, buf);
    snprintf(buf, sizeof buf, "%s: own fills agree with book", what);CHECK(r.sink_own == r.rep.filled_qty, buf);
    snprintf(buf, sizeof buf, "%s: filled + unfilled == parent", what);
    CHECK(r.rep.filled_qty + r.rep.unfilled_qty == r.rep.parent_qty, buf);
    snprintf(buf, sizeof buf, "%s: passive + aggressive == filled", what);
    CHECK(r.rep.passive_qty + r.rep.aggressive_qty == r.rep.filled_qty, buf);
    snprintf(buf, sizeof buf, "%s: never ahead of schedule", what);  CHECK(r.ahead_of_schedule == 0, buf);
    snprintf(buf, sizeof buf, "%s: nothing left resting", what);     CHECK(r.left_resting == 0, buf);
}

// ── Tests ─────────────────────────────────────────────────────────────────────

static void test_twap_buy_completes_on_schedule() {
    MarketSim::Params mp{}; mp.seed = 11;
    const auto r = run(base_params(AlgoType::TWAP, Side::Buy, 20'000), mp);
    check_invariants(r, "TWAP buy");
    CHECK(r.rep.filled_qty == 20'000, "TWAP buy: fully filled");
    CHECK(r.behind_at_midpoint == 0, "TWAP buy: caught up by every bucket's midpoint");
    CHECK(r.rep.passive_qty > 0, "TWAP buy: some quantity filled passively");
    CHECK(r.rep.arrival_mid != PRICE_INVALID, "TWAP buy: arrival price recorded");
}

static void test_twap_thin_market_needs_catch_up() {
    // Few takers and a still mid (so makers never cross into our bid):
    // resting at the bid cannot keep pace, so the schedule has to be met by
    // crossing. It still must be on schedule at each midpoint.
    MarketSim::Params mp{}; mp.seed = 22; mp.taker_prob = 0.002; mp.move_prob = 0.0;
    const auto r = run(base_params(AlgoType::TWAP, Side::Buy, 20'000), mp);
    check_invariants(r, "TWAP thin");
    CHECK(r.rep.filled_qty == 20'000, "TWAP thin: fully filled");
    CHECK(r.rep.aggressive_qty > 0, "TWAP thin: catch-up IOCs were needed and used");
    CHECK(r.rep.passive_qty > 0, "TWAP thin: still filled some passively");
    CHECK(r.behind_at_midpoint == 0, "TWAP thin: caught up by every bucket's midpoint");
}

static void test_twap_sell_completes() {
    MarketSim::Params mp{}; mp.seed = 12;
    const auto r = run(base_params(AlgoType::TWAP, Side::Sell, 20'000), mp);
    check_invariants(r, "TWAP sell");
    CHECK(r.rep.filled_qty == 20'000, "TWAP sell: fully filled");
    CHECK(r.behind_at_midpoint == 0, "TWAP sell: caught up by every bucket's midpoint");
}

static void test_vwap_follows_profile() {
    // U-shaped intraday profile: heavy open and close.
    static const std::vector<double> u{12, 9, 7, 6, 5, 5, 6, 7, 9, 14};
    auto ep = base_params(AlgoType::VWAP, Side::Buy, 25'000);
    ep.schedule.volume_profile = u;
    MarketSim::Params mp{}; mp.seed = 13;
    const auto r = run(ep, mp);
    check_invariants(r, "VWAP");
    CHECK(r.rep.filled_qty == 25'000, "VWAP: fully filled");
    CHECK(r.behind_at_midpoint == 0, "VWAP: on profile at every bucket midpoint");
}

static void test_pov_participation() {
    MarketSim::Params mp{}; mp.seed = 14;
    auto ep = base_params(AlgoType::POV, Side::Buy, 20'000);
    const auto r = run(ep, mp);
    check_invariants(r, "POV");
    CHECK(r.rep.filled_qty == 20'000, "POV: fully filled");
    CHECK(r.rep.passive_qty == 0, "POV: aggressive-only, never rests");
    char buf[128];
    snprintf(buf, sizeof buf, "POV 10%%: realised participation %.4f within [0.09, 0.11]", r.rep.participation);
    CHECK(r.rep.participation > 0.09 && r.rep.participation < 0.11, buf);
}

static void test_limit_price_holds_in_a_rally() {
    // Price trends up ~6 dollars over the window; limit is 20 cents above
    // arrival. The algo must stop buying, not chase.
    MarketSim::Params mp{}; mp.seed = 15; mp.trend_ticks_per_step = 0.01;
    auto ep = base_params(AlgoType::TWAP, Side::Buy, 50'000);
    ep.limit_price = to_price(100.20);
    const auto r = run(ep, mp);
    check_invariants(r, "limit buy");
    CHECK(r.rep.unfilled_qty > 0, "limit buy: some quantity left unfilled rather than chase");
    CHECK(r.rep.filled_qty > 0, "limit buy: still bought while price was acceptable");
}

static void test_limit_price_holds_in_a_selloff() {
    MarketSim::Params mp{}; mp.seed = 16; mp.trend_ticks_per_step = -0.01;
    auto ep = base_params(AlgoType::TWAP, Side::Sell, 50'000);
    ep.limit_price = to_price(99.80);
    const auto r = run(ep, mp);
    check_invariants(r, "limit sell");
    CHECK(r.rep.unfilled_qty > 0, "limit sell: some quantity left unfilled");
    CHECK(r.rep.filled_qty > 0, "limit sell: still sold while price was acceptable");
}

static void test_slippage_sign_convention() {
    // No limit, strong rally: buying costs (positive bps), selling gains.
    MarketSim::Params mp{}; mp.seed = 17; mp.trend_ticks_per_step = 0.01;
    const auto buy  = run(base_params(AlgoType::TWAP, Side::Buy, 20'000), mp);
    const auto sell = run(base_params(AlgoType::TWAP, Side::Sell, 20'000), mp);
    CHECK(buy.rep.slippage_vs_arrival_bps > 0, "buying into a rally: positive slippage (cost)");
    CHECK(sell.rep.slippage_vs_arrival_bps < 0, "selling into a rally: negative slippage (gain)");
}

static void test_max_child_qty() {
    MarketSim::Params mp{}; mp.seed = 18;
    auto ep = base_params(AlgoType::TWAP, Side::Buy, 20'000);
    ep.max_child_qty = 400;
    const auto r = run(ep, mp);
    check_invariants(r, "max child");
    CHECK(r.max_child_fill <= 400, "no child order filled more than max_child_qty");
}

static void test_tiny_parent() {
    MarketSim::Params mp{}; mp.seed = 19;
    const auto r = run(base_params(AlgoType::TWAP, Side::Buy, 7), mp);
    check_invariants(r, "tiny parent");
    CHECK(r.rep.filled_qty == 7, "7 shares over 12 buckets: exactly 7 filled");
}

static void test_invalid_params_never_trade() {
    MarketSim::Params mp{}; mp.seed = 20;
    auto ep = base_params(AlgoType::POV, Side::Buy, 1'000);
    ep.schedule.pov_rate = 0.7;
    const auto r = run(ep, mp);
    CHECK(r.done, "invalid POV rate: done immediately");
    CHECK(r.rep.children_sent == 0, "invalid params: no orders sent");
    CHECK(r.rep.unfilled_qty == 1'000 && r.rep.filled_qty == 0, "invalid params: all reported unfilled");
}

static void test_deterministic() {
    MarketSim::Params mp{}; mp.seed = 21;
    const auto a = run(base_params(AlgoType::TWAP, Side::Buy, 20'000), mp);
    const auto b = run(base_params(AlgoType::TWAP, Side::Buy, 20'000), mp);
    CHECK(a.rep.children_sent == b.rep.children_sent &&
          a.rep.passive_qty == b.rep.passive_qty &&
          a.rep.cancels == b.rep.cancels &&
          a.rep.avg_fill_price == b.rep.avg_fill_price,
          "same seed, same parameters: identical execution");
}

static void test_invariants_across_seeds() {
    static const std::vector<double> u{12, 9, 7, 6, 5, 5, 6, 7, 9, 14};
    int bad = 0;
    for (uint64_t seed = 100; seed < 110; ++seed)
        for (AlgoType a : {AlgoType::TWAP, AlgoType::VWAP, AlgoType::POV})
            for (Side side : {Side::Buy, Side::Sell}) {
                MarketSim::Params mp{}; mp.seed = seed;
                mp.trend_ticks_per_step = (seed % 3 == 0) ? 0.004 : (seed % 3 == 1 ? -0.004 : 0.0);
                auto ep = base_params(a, side, 15'000 + static_cast<Qty>(seed * 37));
                ep.schedule.volume_profile = u;
                if (seed % 2 == 0)
                    ep.limit_price = side == Side::Buy ? to_price(100.50) : to_price(99.50);
                const auto r = run(ep, mp);
                const bool ok = r.done && r.rep.overfill_events == 0 && r.sink_overfills == 0 &&
                    r.rep.limit_violations == 0 && r.sink_limit_viol == 0 &&
                    r.sink_own == r.rep.filled_qty &&
                    r.rep.filled_qty + r.rep.unfilled_qty == r.rep.parent_qty &&
                    r.ahead_of_schedule == 0 && r.left_resting == 0;
                if (!ok) {
                    ++bad;
                    fprintf(stderr, "  seed %llu algo %d side %d: invariant broken\n",
                            static_cast<unsigned long long>(seed), static_cast<int>(a), static_cast<int>(side));
                }
            }
    CHECK(bad == 0, "60 runs (10 seeds x 3 algos x 2 sides, trends and limits): all invariants hold");
}

int main() {
    test_twap_buy_completes_on_schedule();
    test_twap_thin_market_needs_catch_up();
    test_twap_sell_completes();
    test_vwap_follows_profile();
    test_pov_participation();
    test_limit_price_holds_in_a_rally();
    test_limit_price_holds_in_a_selloff();
    test_slippage_sign_convention();
    test_max_child_qty();
    test_tiny_parent();
    test_invalid_params_never_trade();
    test_deterministic();
    test_invariants_across_seeds();
    printf("test_exec_algo: %d passed, %d failed\n", passed, failed);
    return failed == 0 ? 0 : 1;
}
