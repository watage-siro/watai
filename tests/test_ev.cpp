// EV evaluator tests: analytic values, ordering, value sensitivity,
// sanity, determinism. Timings for T=10 evaluations are printed.

#include "ev.h"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cmath>
#include <iostream>
#include <limits>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

int g_pass = 0, g_fail = 0;

void check(const std::string& name, bool ok, const std::string& detail = "") {
    if (ok) {
        g_pass++;
        std::cout << "PASS " << name << "\n";
    } else {
        g_fail++;
        std::cout << "FAIL " << name << (detail.empty() ? "" : " : " + detail)
                  << "\n";
    }
}

bool near(double a, double b, double tol) { return std::fabs(a - b) <= tol; }

sanma::Counts hand(std::vector<std::string> tiles) {
    return sanma::countsFromTiles(tiles);
}

const sanma::DiscardEv* findEv(const std::vector<sanma::DiscardEv>& v,
                               int tile) {
    for (const auto& e : v)
        if (e.tile == tile) return &e;
    return nullptr;
}

sanma::EvContext ctx(bool dealer) {
    sanma::EvContext c;
    c.seatWind = dealer ? 27 : 28; // E (dealer) or S
    c.roundWind = 27;
    return c;
}

double elapsedMs(std::chrono::steady_clock::time_point a,
                 std::chrono::steady_clock::time_point b) {
    return std::chrono::duration<double, std::milli>(b - a).count();
}

// Pre-batch-B behavior: survival discount off, ron model off. The
// analytic / ordering tests below were derived against this model,
// so they run with it explicitly; batch B features have their own
// tests further down.
sanma::EvParams neutralParams() {
    sanma::EvParams p;
    p.gamma = 1.0;
    p.gammaPressure = 1.0;
    p.gammaLate = 1.0;
    p.gammaPressureLate = 1.0;
    p.ronModel = false;
    return p;
}

} // namespace

int main() {
    using namespace sanma;
    {
        EvContext ctx;
        ctx.melds.push_back({MeldKind::Pon, {13,13,13}});
        Counts h{};
        // 46p 123789s EE waits only on 5p.
        for (int t : {12,14,18,19,20,24,25,26,27,27}) ++h[t];
        check("pon leaves one 5p for kanchan", evUkeireTotal(h, ctx) == 1);
        h = {}; // 1235p 123789s, dead tanki
        for (int t : {9,10,11,13,18,19,20,24,25,26}) ++h[t];
        check("pon plus fourth 5p leaves no wait", evUkeireTotal(h, ctx) == 0);
        check("out-of-range targets use DFS",
              shantenStandardFastFor(h, -1) == shantenStandardFor(h, -1) &&
              shantenStandardFastFor(h, 5) == shantenStandardFor(h, 5));
    }
    {
        std::mt19937 rng(20261213);
        bool same = true;
        for (int n = 0; n <= 14; ++n) {
            for (int sample = 0; sample < 1000; ++sample) {
                Counts h{};
                for (int k = 0; k < n; ) {
                    const int t = sample % 5 ? rng() % 34 : 9 + rng() % 9;
                    if (h[t] < 4) { ++h[t]; ++k; }
                }
                // Include off-size counts, in particular groups > target.
                for (int target = 0; target <= 4; ++target)
                    same &= shantenStandardFastFor(h, target) == shantenStandardFor(h, target);
            }
        }
        check("fixed standard vs DFS (75000 cases)", same);
    }
    {
        // Captured from 4e93fe1 with the DFS oracle, default params, T=4.
        const double expected[][2] = {
            {0x1.9f04144af4f3ep+9, 0x1.29c449efc736p-1},
            {0x1.4a1207679b91p+8, 0x1.c8f61c756bea4p-3},
            {0x1.ebeebe241862p+7, 0x1.4ea416ecf2ac8p-3},
            {0x1.17466de36c5cap+11, 0x1.a510ab02cea98p-1},
            {0x1.bf4aedc60c554p+10, 0x1.31797797fce5dp-2},
            {0x1.1d9375ecb57ffp+10, 0x1.fc60edfef8aeep-3},
            {0x1.1f8242c4bd0eep+15, 0x1.a5556562b3042p-1},
            {0x1.a1c4a28c3afa4p+13, 0x1.2e71cf9eb372ep-2},
            {0x1.a10a9926d36d6p+13, 0x1.fa618ac40dbbcp-3},
        };
        int index = 0;
        const int tiles[] = {29,29,12,13,14,21,22,23,9,10};
        for (int m = 1; m <= 3; ++m) {
            EvContext ctx;
            Counts visible{};
            for (int t = 31; t < 31 + m; ++t) {
                ctx.melds.push_back({MeldKind::Pon, {t,t,t}});
                visible[t] = 3;
            }
            Counts h{};
            for (int k = 0; k < 12 - 3*m; ++k) ++h[tiles[k]];
            for (int last : {tiles[12 - 3*m], 17, 28}) {
                ++h[last];
                const auto r = evaluateHand(h, visible, ctx, EvParams{}, 4);
                check("open EV bits " + std::to_string(index),
                      r.ev == expected[index][0] && r.winProb == expected[index][1]);
                ++index;
                --h[last];
            }
        }
    }

    const Counts zero{}; // no visible tiles
    const EvParams params = neutralParams();

    // ---- Analytic tenpai (tanki) case ---------------------------------
    // Hand: 111p 222p 333s 444s + 5p (tanki). Tsumo on 5p completes
    // suuankou tanki = double yakuman; non-dealer tsumo total is
    // 16000 (from non-dealer) + 32000 (from dealer) = 48000.
    // Visible is set so the only drawable tiles are 5p (3 copies) and
    // North (1 copy, always tsumogiri'd): p(win per draw) = 3/4.
    // Since the redesign (stage 1, 2026-12-08) the closed form draws
    // WITHOUT replacement: the pool has N=4 tiles, U=3 winning, so
    // P(win within T) = 1 - C(1,T)/C(4,T) -- 3/4 at T=1 and exactly
    // 1 at T=4 (the whole pool is drawn). EV(T) = 48000 * P(win).
    {
        Counts h = hand({"1p", "1p", "1p", "2p", "2p", "2p", "3s", "3s",
                         "3s", "4s", "4s", "4s", "5p"});
        Counts vis{};
        for (int t = 0; t < kTileTypes; ++t) vis[t] = 4 - h[t];
        vis[tileIndex("5p")] = 0;  // 3 copies remain (1 in hand)
        vis[kNorth] = 3;           // 1 copy remains
        EvResult r1 = evaluateHand(h, vis, ctx(false), params, 1);
        check("analytic tanki T=1 ev", near(r1.ev, 36000.0, 0.01),
              "got " + std::to_string(r1.ev));
        check("analytic tanki T=1 wp", near(r1.winProb, 0.75, 1e-9),
              "got " + std::to_string(r1.winProb));
        EvResult r4 = evaluateHand(h, vis, ctx(false), params, 4);
        check("analytic tanki T=4 ev", near(r4.ev, 48000.0, 0.01),
              "got " + std::to_string(r4.ev));
        check("analytic tanki T=4 wp", near(r4.winProb, 1.0, 1e-9),
              "got " + std::to_string(r4.winProb));
    }

    // ---- Riichi mode beats dama on a pinfu ryanmen tenpai -------------
    // Hand A: 234p 567p 345s 67s 99s, waits 2s/5s/8s (11 copies).
    {
        Counts hA = hand({"2p", "3p", "4p", "5p", "6p", "7p", "3s", "4s",
                          "5s", "6s", "7s", "9s", "9s"});
        EvResult dama = evaluateHand(hA, zero, ctx(false), params, 8);
        EvContext rc = ctx(false);
        rc.riichi = true;
        EvResult ri = evaluateHand(hA, zero, rc, params, 8);
        check("riichi ev > dama ev", ri.ev > dama.ev,
              "riichi " + std::to_string(ri.ev) + " vs dama " +
                  std::to_string(dama.ev));
        // Range widened 2026-12-07 (Fix A): under the old phantom
        // pool (123 tiles) this was ~0.46; with the true sanma pool
        // (95) the same hand reaches ~0.63 in 8 turns.
        check("riichi wp in range", ri.winProb > 0.2 && ri.winProb < 0.7,
              "got " + std::to_string(ri.winProb));
    }

    // ---- Ordering: better discard wins --------------------------------
    // 14 tiles: 345p 678p 234s 67s 9s E + 1m. Discarding 1m leaves a
    // 1-shanten hand (ukeire 5s/8s/9s/E, 14 copies); discarding 6s
    // breaks the only taatsu and leaves 2-shanten.
    {
        Counts h14 = hand({"3p", "4p", "5p", "6p", "7p", "8p", "2s", "3s",
                           "4s", "6s", "7s", "9s", "E", "1m"});
        auto evs = evaluateDiscardsEv(h14, zero, ctx(false), params, 8);
        const DiscardEv* e1m = findEv(evs, tileIndex("1m"));
        const DiscardEv* e6s = findEv(evs, tileIndex("6s"));
        check("ordering entries exist", e1m != nullptr && e6s != nullptr);
        if (e1m && e6s) {
            check("ordering ev(1m) > ev(6s)", e1m->ev > e6s->ev,
                  std::to_string(e1m->ev) + " vs " + std::to_string(e6s->ev));
            check("ordering wp(1m) > wp(6s)",
                  e1m->winProb > e6s->winProb,
                  std::to_string(e1m->winProb) + " vs " +
                      std::to_string(e6s->winProb));
        }
        // Wide vs narrow 1-shanten (13 tiles): same skeleton, but in
        // the narrow hand the pair-floats E/S have only 0 copies left
        // in the wall (visible), halving the effective ukeire.
        Counts wide = hand({"3p", "4p", "5p", "6p", "7p", "8p", "2s",
                            "3s", "4s", "6s", "7s", "9s", "E"});
        Counts narrow = hand({"3p", "4p", "5p", "6p", "7p", "8p", "2s",
                              "3s", "4s", "6s", "7s", "9s", "S"});
        Counts visN = zero;
        visN[tileIndex("S")] = 3; // only the in-hand copy is "left"
        EvResult vw = evaluateHand(wide, zero, ctx(false), params, 8);
        EvResult vn = evaluateHand(narrow, visN, ctx(false), params, 8);
        check("ordering wide ukeire > narrow ukeire", vw.ev > vn.ev,
              std::to_string(vw.ev) + " vs " + std::to_string(vn.ev));
    }

    // ---- Keeping tenpai beats breaking it -----------------------------
    // 14 tiles: tenpai (345p 678p 456s 78s 99s, waits 6s/9s) + 1m.
    {
        Counts h14 = hand({"3p", "4p", "5p", "6p", "7p", "8p", "4s", "5s",
                           "6s", "7s", "8s", "9s", "9s", "1m"});
        auto evs = evaluateDiscardsEv(h14, zero, ctx(false), params, 6);
        const DiscardEv* e1m = findEv(evs, tileIndex("1m"));
        const DiscardEv* e9s = findEv(evs, tileIndex("9s"));
        check("tenpai entries exist", e1m != nullptr && e9s != nullptr);
        if (e1m && e9s) {
            check("tenpai keep ev > break ev", e1m->ev > e9s->ev,
                  std::to_string(e1m->ev) + " vs " + std::to_string(e9s->ev));
            check("tenpai keep wp > break wp",
                  e1m->winProb > e9s->winProb,
                  std::to_string(e1m->winProb) + " vs " +
                      std::to_string(e9s->winProb));
        }
    }

    // ---- Value sensitivity at equal waits ----------------------------
    // Hand B replaces a sequence of hand A with a closed chun
    // triplet: same 5s/8s waits (7 copies), but a tsumo win is
    // yakuhai+tsumo 2han30fu (1500) instead of pinfu+tsumo (1100).
    {
        Counts hA = hand({"2p", "3p", "4p", "5p", "6p", "7p", "3s", "4s",
                          "5s", "6s", "7s", "9s", "9s"});
        Counts hB = hand({"C", "C", "C", "5p", "6p", "7p", "3s", "4s",
                          "5s", "6s", "7s", "9s", "9s"});
        EvResult va = evaluateHand(hA, zero, ctx(false), params, 8);
        EvResult vb = evaluateHand(hB, zero, ctx(false), params, 8);
        check("value sensitivity ev(B) > ev(A)", vb.ev > va.ev,
              std::to_string(vb.ev) + " vs " + std::to_string(va.ev));
        check("value sensitivity both can win",
              va.winProb > 0.2 && vb.winProb > 0.2,
              std::to_string(va.winProb) + " / " + std::to_string(vb.winProb));
    }

    // ---- Sanity + determinism -----------------------------------------
    {
        Counts h14 = hand({"3p", "4p", "5p", "6p", "7p", "8p", "2s", "3s",
                           "4s", "6s", "7s", "9s", "E", "1m"});
        auto a = evaluateDiscardsEv(h14, zero, ctx(false), params, 8);
        auto b = evaluateDiscardsEv(h14, zero, ctx(false), params, 8);
        bool sane = !a.empty();
        for (const auto& e : a) {
            if (e.winProb < 0.0 || e.winProb > 1.0) sane = false;
            if (e.ev < 0.0) sane = false;
            if (e.ev > e.winProb * 144000.0 + 1e-9) sane = false;
        }
        check("sanity ranges", sane);
        bool same = a.size() == b.size();
        if (same)
            for (size_t i = 0; i < a.size(); ++i)
                if (a[i].tile != b[i].tile || a[i].ev != b[i].ev ||
                    a[i].winProb != b[i].winProb)
                    same = false;
        check("determinism", same);
    }

    // ---- shantenFast cross-validation vs shanten() --------------------
    // Seeded random 13/14-tile hands from the full wall and the
    // sanma wall (manzu only 1m/9m). Must match shanten() exactly.
    {
        unsigned rng = 12345;
        auto nextRand = [&]() {
            rng = rng * 1664525u + 1013904223u;
            return (rng >> 16) & 0x7fff;
        };
        int mismatches = 0;
        for (int wallKind = 0; wallKind < 2; ++wallKind) {
            std::vector<int> wall;
            for (int t = 0; t < kTileTypes; ++t) {
                if (wallKind == 1 && t >= 1 && t <= 7) continue; // sanma
                for (int k = 0; k < 4; ++k) wall.push_back(t);
            }
            for (int iter = 0; iter < 20000; ++iter) {
                // partial Fisher-Yates for the first 14 tiles
                for (int i = 0; i < 14; ++i) {
                    int j = i + nextRand() % (static_cast<int>(wall.size()) - i);
                    std::swap(wall[i], wall[j]);
                }
                Counts c{};
                c.fill(0);
                const int n = (iter % 2 == 0) ? 13 : 14;
                for (int i = 0; i < n; ++i) c[wall[i]]++;
                if (shantenFast(c) != shanten(c)) mismatches++;
            }
        }
        check("shantenFast == shanten on 40000 random hands",
              mismatches == 0, std::to_string(mismatches) + " mismatches");
    }

    // ---- shantenFastGated cross-validation vs shantenGated() --------
    // Same seeded walls as above; the gated fast path (table-driven
    // standard form + gate) must match the reference gated shanten
    // on every hand, pair-heavy ones included.
    {
        unsigned rng = 67890;
        auto nextRand = [&]() {
            rng = rng * 1664525u + 1013904223u;
            return (rng >> 16) & 0x7fff;
        };
        int mismatches = 0;
        for (int wallKind = 0; wallKind < 2; ++wallKind) {
            std::vector<int> wall;
            for (int t = 0; t < kTileTypes; ++t) {
                if (wallKind == 1 && t >= 1 && t <= 7) continue; // sanma
                for (int k = 0; k < 4; ++k) wall.push_back(t);
            }
            for (int iter = 0; iter < 20000; ++iter) {
                for (int i = 0; i < 14; ++i) {
                    int j = i + nextRand() % (static_cast<int>(wall.size()) - i);
                    std::swap(wall[i], wall[j]);
                }
                Counts c{};
                c.fill(0);
                const int n = (iter % 2 == 0) ? 13 : 14;
                for (int i = 0; i < n; ++i) c[wall[i]]++;
                if (shantenFastGated(c) != shantenGated(c)) mismatches++;
            }
        }
        check("shantenFastGated == shantenGated on 40000 random hands",
              mismatches == 0, std::to_string(mismatches) + " mismatches");
    }

    // ---- Chiitoi gate at the EV level --------------------------------
    {
        // Gate CLOSED hand (test_shanten case (c)): 3 pairs,
        // standard 4, chiitoi 3. The DP must price it as a
        // 4-shanten hand: with T = 4 draws a win is impossible
        // (the exact cutoff turns <= shanten), while the ungated
        // value (3) would leave room for one. Over a long horizon
        // the standard route still wins sometimes.
        Counts closed = hand({"2m", "2m", "8p", "8p", "4s", "4s", "1m",
                              "9m", "1p", "E", "S", "2s", "3s"});
        check("gate EV: fixture gated 4 / ungated 3",
              shantenGated(closed) == 4 && shanten(closed) == 3);
        EvResult v4 = evaluateHand(closed, zero, ctx(false), params, 4);
        check("gate EV: closed hand cannot win in 4 draws",
              v4.winProb == 0.0 && v4.ev == 0.0,
              "winProb=" + std::to_string(v4.winProb));
        EvResult v12 = evaluateHand(closed, zero, ctx(false), params, 12);
        check("gate EV: closed hand still wins over 12 draws",
              v12.winProb > 0.0 && v12.ev > 0.0,
              "winProb=" + std::to_string(v12.winProb));

        // Gate OPEN chiitoi tenpai (6 pairs + single; standard 3):
        // the DP still plays the chiitoi line and wins with it.
        // (All-terminal/honor pairs + 2s/5s pairs: no standard
        // decomposition exists, so the completion is chiitoi only.)
        Counts chiiTen = hand({"1m", "1m", "9m", "9m", "1p", "1p", "9p",
                               "9p", "5s", "5s", "2s", "2s", "E"});
        check("gate EV: chiitoi tenpai gated 0 (gate open)",
              shantenFastGated(chiiTen) == 0 && shantenGated(chiiTen) == 0);
        EvResult vc = evaluateHand(chiiTen, zero, ctx(false), params, 8);
        check("gate EV: chiitoi tenpai wins via the DP",
              vc.winProb > 0.0 && vc.ev > 0.0,
              "winProb=" + std::to_string(vc.winProb));
        // ... and the completed chiitoi still scores as chiitoi
        // (scoreHand is never gated).
        ScoreContext sc;
        sc.seatWind = 28;
        sc.roundWind = 27;
        sc.tsumo = true;
        ScoreResult sr = scoreHand(chiiTen, {}, tileIndex("E"), sc);
        bool hasChiitoi = false;
        for (const auto& y : sr.yaku)
            if (y.name == "chiitoi") hasChiitoi = true;
        check("gate EV: completed chiitoi scores as chiitoi",
              sr.win && hasChiitoi);

        // Exception (audit follow-up 2026-12-07): a chiitoi tenpai
        // whose pairs also form sequences -- 11p 22p 55p 66p 77p
        // 99s + E has standard shanten 1, so the bare gate read it
        // as 1-shanten and the DP could not see the E draw complete
        // it (the completed hand also read gated 1, not -1). With
        // the chiitoi <= 0 exception the DP prices it as tenpai.
        Counts seqTen = hand({"1p", "1p", "2p", "2p", "5p", "5p", "6p",
                              "6p", "7p", "7p", "9s", "9s", "E"});
        check("gate EV: sequence-pair chiitoi tenpai gated 0",
              shantenGated(seqTen) == 0 && shantenFastGated(seqTen) == 0 &&
                  shanten(seqTen) == 0);
        EvResult vs = evaluateHand(seqTen, zero, ctx(false), params, 2);
        check("gate EV: sequence-pair chiitoi tenpai wins via the DP",
              vs.winProb > 0.0 && vs.ev > 0.0,
              "winProb=" + std::to_string(vs.winProb));
    }

    // ---- Tenpai sideways: shanpon -> ryanmen swap ----------------------
    // Hand: 222p 345p 678p 5s5s 6s6s -- shanpon tenpai (tanyao),
    // winning copies 5s x2 + 6s x2 out of a 95-tile pool (the true
    // sanma unseen count; the phantom 2m..8m exclusion moved this
    // from 123 to 95). The pure closed form (every non-winning draw
    // tsumogiri'd) is computed here from scoreHand; the evaluator
    // must beat it, because drawing 4s (discard a 5s) or 7s
    // (discard a 6s) swaps into a 6-copy wait (3s/6s resp. 5s/8s)
    // for the remaining turns.
    {
        Counts h = hand({"2p", "2p", "2p", "3p", "4p", "5p", "6p",
                         "7p", "8p", "5s", "5s", "6s", "6s"});
        check("sideways fixture is tenpai", shanten(h) == 0);
        ScoreContext sc;
        sc.seatWind = 28;
        sc.roundWind = 27;
        sc.tsumo = true;
        ScoreResult w5 = scoreHand(h, {}, tileIndex("5s"), sc);
        ScoreResult w6 = scoreHand(h, {}, tileIndex("6s"), sc);
        check("sideways fixture wins have yaku", w5.win && w6.win);
        if (w5.win && w6.win) {
            const double q0 = 4.0 / 95.0;
            const double a0 = (2.0 * w5.totalPoints +
                               2.0 * w6.totalPoints) / 95.0;
            const int T = 6;
            // Without-replacement closed form (redesign stage 1):
            // P(win) = 1 - C(95-4, T)/C(95, T); the expected score
            // is the per-win mean a0/q0 times that probability.
            double miss = 1.0;
            for (int i = 0; i < T; ++i)
                miss *= static_cast<double>(91 - i) / (95 - i);
            const double closedWp = 1.0 - miss;
            const double closedEv = (a0 / q0) * closedWp;
            EvResult r = evaluateHand(h, zero, ctx(false), params, T);
            check("tenpai sideways ev beats closed form",
                  r.ev > closedEv * 1.02,
                  "ev " + std::to_string(r.ev) + " vs closed " +
                      std::to_string(closedEv));
            check("tenpai sideways wp beats closed form",
                  r.winProb > closedWp + 0.004,
                  "wp " + std::to_string(r.winProb) + " vs closed " +
                      std::to_string(closedWp));
        }
    }

    // ---- Path non-replacement inside the DP (redesign stage 1) -----
    // 1-shanten hand H = 567p 234s + 34p + 56s + 99s + E, with the
    // pool cut down to {2p x1, 4s x1, N x2} by `visible`. Drawing
    // 2p (resp. 4s) forces the discard E and leaves a tenpai whose
    // only live wait is 4s (resp. 2p), one copy in a 3-tile pool
    // (the drawn tile is consumed). Drawing N is tsumogiri and the
    // hand cannot win with the one turn that then remains. So with
    // T=2, gamma=1, ron off:
    //   P(win) = 2 * (1/4)(1/3) = 1/6,
    //   EV     = (scoreA + scoreB) / 12,
    // where scoreA/scoreB are the two (equal-shaped) tsumo wins.
    // Under the pre-redesign model the discarded E returned to the
    // tenpai pool (4 tiles), giving P(win) = 1/8 instead.
    {
        Counts h = hand({"5p", "6p", "7p", "2s", "3s", "4s", "3p", "4p",
                         "5s", "6s", "9s", "9s", "E"});
        check("path fixture is 1-shanten", shanten(h) == 1);
        Counts vis{};
        for (int t = 0; t < kTileTypes; ++t) vis[t] = 4 - h[t];
        vis[tileIndex("2p")] = 3; // 1 copy drawable
        vis[tileIndex("4s")] = 2; // 1 copy drawable
        vis[kNorth] = 2;          // 2 copies drawable (junk)
        Counts t1 = hand({"2p", "3p", "4p", "5p", "6p", "7p", "2s", "3s",
                          "4s", "5s", "6s", "9s", "9s"});
        ScoreContext sc;
        sc.seatWind = 28;
        sc.roundWind = 27;
        sc.tsumo = true;
        ScoreResult w = scoreHand(t1, {}, tileIndex("4s"), sc);
        check("path fixture win has yaku", w.win);
        if (w.win) {
            EvResult r = evaluateHand(h, vis, ctx(false), params, 2);
            check("path non-replacement wp = 1/6",
                  near(r.winProb, 1.0 / 6.0, 1e-9),
                  "got " + std::to_string(r.winProb));
            check("path non-replacement ev",
                  near(r.ev, 2.0 * w.totalPoints / 12.0, 0.01),
                  "got " + std::to_string(r.ev) + " want " +
                      std::to_string(2.0 * w.totalPoints / 12.0));
        }
    }

    // ---- Gamma: closed form on the analytic tanki hand -------------
    // Same fixture as the analytic test (N=4, U=3; a = 36000 at the
    // first draw). Without replacement the second draw wins for
    // sure if the first missed (the only non-winner is gone), so
    // with gamma = 0.92: EV = 36000 + 0.92 * 0.25 * 48000 and
    // P(win) = 0.75 + 0.92 * 0.25 * 1.
    {
        Counts h = hand({"1p", "1p", "1p", "2p", "2p", "2p", "3s", "3s",
                         "3s", "4s", "4s", "4s", "5p"});
        Counts vis{};
        for (int t = 0; t < kTileTypes; ++t) vis[t] = 4 - h[t];
        vis[tileIndex("5p")] = 0;
        vis[kNorth] = 3;
        EvParams gp = neutralParams();
        gp.gamma = 0.92;
        const double wantEv = 36000.0 + 0.92 * 0.25 * 48000.0;
        const double wantWp = 0.75 + 0.92 * 0.25;
        EvResult g4 = evaluateHand(h, vis, ctx(false), gp, 4);
        check("gamma tanki T=4 ev", near(g4.ev, wantEv, 0.01),
              "got " + std::to_string(g4.ev) + " want " +
                  std::to_string(wantEv));
        check("gamma tanki T=4 wp", near(g4.winProb, wantWp, 1e-9),
              "got " + std::to_string(g4.winProb));
        // gamma = 1 reproduces the undiscounted hypergeometric
        // value (the neutral analytic test above checks the same
        // constant).
        EvResult g1 = evaluateHand(h, vis, ctx(false), params, 4);
        check("gamma=1 tanki ev is hypergeometric value",
              near(g1.ev, 48000.0, 0.01), "got " + std::to_string(g1.ev));
    }

    // ---- Gamma strictly lowers a recursive (1-shanten) value -------
    {
        Counts wide = hand({"3p", "4p", "5p", "6p", "7p", "8p", "2s",
                            "3s", "4s", "6s", "7s", "9s", "E"});
        EvParams gp = neutralParams();
        gp.gamma = 0.92;
        EvResult v1 = evaluateHand(wide, zero, ctx(false), params, 8);
        EvResult vg = evaluateHand(wide, zero, ctx(false), gp, 8);
        check("gamma<1 lowers 1-shanten ev", vg.ev < v1.ev,
              std::to_string(vg.ev) + " vs " + std::to_string(v1.ev));
        check("gamma<1 lowers 1-shanten wp", vg.winProb < v1.winProb,
              std::to_string(vg.winProb) + " vs " +
                  std::to_string(v1.winProb));
        // Opponent pressure selects gammaPressure (here set lower).
        EvParams pp = neutralParams();
        pp.gamma = 0.92;
        pp.gammaPressure = 0.80;
        EvContext pc = ctx(false);
        pc.opponentPressure = true;
        EvResult vp = evaluateHand(wide, zero, pc, pp, 8);
        check("gammaPressure < gamma lowers ev further", vp.ev < vg.ev,
              std::to_string(vp.ev) + " vs " + std::to_string(vg.ev));
    }

    // ---- Turn-dependent gamma on the analytic tanki hand ----------
    // Same fixture (q = 3/4, a = 36000). gammaLateFromTurn = 7.
    {
        Counts h = hand({"1p", "1p", "1p", "2p", "2p", "2p", "3s", "3s",
                         "3s", "4s", "4s", "4s", "5p"});
        Counts vis{};
        for (int t = 0; t < kTileTypes; ++t) vis[t] = 4 - h[t];
        vis[tileIndex("5p")] = 0;
        vis[kNorth] = 3;
        // (a) All-late: junme = 7, gamma = 1, gammaLate = 0.5. Every
        // transition is late. Without replacement the second draw
        // wins for sure after a miss, so EV = 36000 + 0.5 * 0.25 *
        // 48000 and P(win) = 0.75 + 0.5 * 0.25.
        {
            EvParams tp = neutralParams();
            tp.gammaLate = 0.5; // gamma / pressure lates stay 1 / 0.5
            tp.gammaPressureLate = 0.5;
            EvContext jc = ctx(false);
            jc.junme = 7;
            const double wantEv = 36000.0 + 0.5 * 0.25 * 48000.0;
            const double wantWp = 0.75 + 0.5 * 0.25;
            EvResult v = evaluateHand(h, vis, jc, tp, 4);
            check("gammaLate all-late tanki ev",
                  near(v.ev, wantEv, 0.01),
                  "got " + std::to_string(v.ev) + " want " +
                      std::to_string(wantEv));
            check("gammaLate all-late tanki wp",
                  near(v.winProb, wantWp, 1e-9),
                  "got " + std::to_string(v.winProb));
        }
        // (b) Boundary crossing: junme = 6, gamma = 1, gammaLate =
        // 0.5, T = 4. The first transition sits at absolute turn 6
        // (early, gamma = 1); after a miss the pool is all winners,
        // so the second draw wins for sure: EV = 36000 + 0.25 *
        // 48000, P(win) = 1.
        {
            EvParams tp = neutralParams();
            tp.gammaLate = 0.5;
            tp.gammaPressureLate = 0.5;
            EvContext jc = ctx(false);
            jc.junme = 6;
            EvResult v = evaluateHand(h, vis, jc, tp, 4);
            check("gammaLate boundary tanki ev",
                  near(v.ev, 48000.0, 0.01),
                  "got " + std::to_string(v.ev) + " want 48000");
            check("gammaLate boundary tanki wp",
                  near(v.winProb, 1.0, 1e-9),
                  "got " + std::to_string(v.winProb));
        }
        // (c) Never late within the horizon == constant gamma:
        // gammaLateFromTurn pushed past every transition must
        // reproduce the constant-gamma value to 1e-12.
        {
            EvParams a = neutralParams();
            a.gamma = 0.92;
            a.gammaLate = 0.92;
            a.gammaPressureLate = 0.85;
            EvParams b = neutralParams();
            b.gamma = 0.92;
            b.gammaLate = 0.80; // different, but never reached
            b.gammaPressureLate = 0.70;
            b.gammaLateFromTurn = 100;
            EvContext jc = ctx(false);
            jc.junme = 3;
            EvResult va = evaluateHand(h, vis, jc, a, 6);
            EvResult vb = evaluateHand(h, vis, jc, b, 6);
            check("gammaLate unreached == constant (ev)",
                  near(vb.ev, va.ev, 1e-12 * std::max(1.0, va.ev)),
                  std::to_string(vb.ev) + " vs " + std::to_string(va.ev));
            check("gammaLate unreached == constant (wp)",
                  near(vb.winProb, va.winProb, 1e-12),
                  std::to_string(vb.winProb) + " vs " +
                      std::to_string(va.winProb));
        }
        // (d) Late gamma lowers a recursive value once the horizon
        // crosses the boundary, and junme shifts the boundary.
        {
            Counts wide = hand({"3p", "4p", "5p", "6p", "7p", "8p",
                                "2s", "3s", "4s", "6s", "7s", "9s", "E"});
            EvParams base = neutralParams(); // all gammas 1
            EvParams late = neutralParams();
            late.gammaLate = 0.80;
            late.gammaPressureLate = 0.80;
            EvResult vBase = evaluateHand(wide, zero, ctx(false), base, 10);
            EvResult vLate0 = evaluateHand(wide, zero, ctx(false), late, 10);
            EvContext j5 = ctx(false);
            j5.junme = 5;
            EvResult vLate5 = evaluateHand(wide, zero, j5, late, 10);
            check("gammaLate lowers recursive ev (junme 0)",
                  vLate0.ev < vBase.ev && vLate0.winProb < vBase.winProb,
                  std::to_string(vLate0.ev) + " vs " +
                      std::to_string(vBase.ev));
            check("gammaLate lowers more at junme 5",
                  vLate5.ev < vLate0.ev,
                  std::to_string(vLate5.ev) + " vs " +
                      std::to_string(vLate0.ev));
        }
    }

    // ---- Ron model on a dama pinfu ryanmen tenpai ------------------
    // Hand A again (waits 5s/8s). gamma = 1 throughout so only the
    // ron model moves the numbers.
    {
        Counts hA = hand({"2p", "3p", "4p", "5p", "6p", "7p", "3s", "4s",
                          "5s", "6s", "7s", "9s", "9s"});
        EvParams off = neutralParams(); // gamma=1, ron off
        EvParams on = neutralParams();
        on.ronModel = true;
        EvResult vOff = evaluateHand(hA, zero, ctx(false), off, 8);
        EvResult vOn = evaluateHand(hA, zero, ctx(false), on, 8);
        check("ron model raises dama tenpai ev", vOn.ev > vOff.ev,
              std::to_string(vOn.ev) + " vs " + std::to_string(vOff.ev));
        check("ron model raises dama tenpai wp", vOn.winProb > vOff.winProb,
              std::to_string(vOn.winProb) + " vs " +
                  std::to_string(vOff.winProb));
        // Furiten: the ron part must vanish, leaving the ron-off
        // values untouched.
        EvContext fc = ctx(false);
        fc.furiten = true;
        EvResult vFur = evaluateHand(hA, zero, fc, on, 8);
        check("furiten cancels the ron part (ev)",
              near(vFur.ev, vOff.ev, 1e-9),
              std::to_string(vFur.ev) + " vs " + std::to_string(vOff.ev));
        check("furiten cancels the ron part (wp)",
              near(vFur.winProb, vOff.winProb, 1e-9),
              std::to_string(vFur.winProb) + " vs " +
                  std::to_string(vOff.winProb));
        // Riichi: opponents discard into us less (alphaRiichi <
        // alpha), so the ron *probability* delta is smaller than
        // dama's for the same wait. (The ron EV delta is NOT
        // smaller: riichi ron scores carry the riichi han and the
        // ippatsu/ura shift, which outweighs the halved alpha.)
        EvContext rc = ctx(false);
        rc.riichi = true;
        EvResult rOff = evaluateHand(hA, zero, rc, off, 8);
        EvResult rOn = evaluateHand(hA, zero, rc, on, 8);
        const double dDama = vOn.winProb - vOff.winProb;
        const double dRiichi = rOn.winProb - rOff.winProb;
        check("ron wp delta positive in riichi mode", dRiichi > 0.0,
              "delta " + std::to_string(dRiichi));
        check("ron wp delta smaller in riichi mode", dRiichi < dDama,
              std::to_string(dRiichi) + " vs " + std::to_string(dDama));
        check("ron ev delta positive in riichi mode",
              rOn.ev - rOff.ev > 0.0,
              "delta " + std::to_string(rOn.ev - rOff.ev));
    }

    // ---- Sideways tenpai WITH the ron model (audit regression) ----
    // Same shanpon -> ryanmen fixture as the sideways test above,
    // but with ronModel on. The closed form here includes the ron
    // part (computed from scoreHand ron scores and the model's
    // per-tile ron chances); the evaluator must stay >= it, because
    // swaps only add options. Before the fix, tenpaiExpand dropped
    // the ron part on every expanded turn and this hand evaluated
    // BELOW the closed form (ev 924 < 949, wp 0.487 < 0.711).
    {
        Counts h = hand({"2p", "2p", "2p", "3p", "4p", "5p", "6p",
                         "7p", "8p", "5s", "5s", "6s", "6s"});
        EvParams rp = neutralParams(); // gamma = 1
        rp.ronModel = true;
        ScoreContext scT;
        scT.seatWind = 28;
        scT.roundWind = 27;
        scT.tsumo = true;
        ScoreContext scR = scT;
        scR.tsumo = false;
        ScoreResult t5 = scoreHand(h, {}, tileIndex("5s"), scT);
        ScoreResult t6 = scoreHand(h, {}, tileIndex("6s"), scT);
        ScoreResult r5 = scoreHand(h, {}, tileIndex("5s"), scR);
        ScoreResult r6 = scoreHand(h, {}, tileIndex("6s"), scR);
        check("sideways+ron fixture scores exist",
              t5.win && t6.win && r5.win && r6.win);
        if (t5.win && t6.win && r5.win && r6.win) {
            const double qT = 4.0 / 95.0;
            const double aT = (2.0 * t5.totalPoints +
                               2.0 * t6.totalPoints) / 95.0;
            // 5s type carries a red five (factor 0.60), 6s is a
            // middle tile (0.85); rawQRon = 0.1595 < 0.45 cap.
            const double pr5 = std::min(0.18, 2 * 0.055 * 0.60);
            const double pr6 = std::min(0.18, 2 * 0.055 * 0.85);
            const double qR = pr5 + pr6;
            const double aR = pr5 * r5.totalPoints + pr6 * r6.totalPoints;
            const double q = qT + (1.0 - qT) * qR;
            const double a = aT + (1.0 - qT) * aR;
            const int T = 6;
            const double wpCF = 1.0 - std::pow(1.0 - q, T);
            const double evCF = a * (wpCF / q);
            EvResult vOn = evaluateHand(h, zero, ctx(false), rp, T);
            EvResult vOff = evaluateHand(h, zero, ctx(false), params, T);
            check("sideways+ron ev >= closed form with ron",
                  vOn.ev >= evCF - 1e-6,
                  "ev " + std::to_string(vOn.ev) + " vs closed " +
                      std::to_string(evCF));
            check("sideways+ron wp >= closed form with ron",
                  vOn.winProb >= wpCF - 1e-9,
                  "wp " + std::to_string(vOn.winProb) + " vs closed " +
                      std::to_string(wpCF));
            check("sideways+ron ev beats ron-off value",
                  vOn.ev > vOff.ev,
                  std::to_string(vOn.ev) + " vs " +
                      std::to_string(vOff.ev));
        }
    }

    // ---- Riichi-comparison furiten encoding (redesign stage 2) --
    // The bot / sim riichi comparison evaluates the candidate hand
    // (here the shanpon tenpai 222p 345p 678p 55s 66s, waits 5s/6s)
    // as if the candidate discard (5s) had just been made. Old
    // encoding: stamp the global EvContext::furiten flag because
    // the candidate hand's waits touch the river -- this suppresses
    // ron on EVERY state of the lookahead, including the sideways
    // swap target reached by drawing 4s and discarding a 5s, whose
    // waits (3s/6s) no longer touch the river. New encoding: add
    // the candidate to EvContext::ownDiscards and let the evaluator
    // recompute river furiten per state. The swap target's ron must
    // revive (new > old), while the candidate tile must still
    // suppress ron where it remains a wait: the root hand and the
    // 7s-swap target (waits 5s/8s) stay furiten, so a clean context
    // (no river at all) must still beat the new encoding.
    {
        Counts h = hand({"2p", "2p", "2p", "3p", "4p", "5p", "6p",
                         "7p", "8p", "5s", "5s", "6s", "6s"});
        EvParams rp; // shipped ron model; gammas neutralized
        rp.gamma = rp.gammaPressure = 1.0;
        rp.gammaLate = rp.gammaPressureLate = 1.0;
        EvContext oldCtx = ctx(false);
        oldCtx.furiten = true; // candidate 5s is a wait of this hand
        EvContext newCtx = ctx(false);
        newCtx.ownDiscards[tileIndex("5s")] = 1;
        EvContext cleanCtx = ctx(false);
        EvResult vOld = evaluateHand(h, zero, oldCtx, rp, 6);
        EvResult vNew = evaluateHand(h, zero, newCtx, rp, 6);
        EvResult vClean = evaluateHand(h, zero, cleanCtx, rp, 6);
        check("stage2: swapped-away waits regain ron (new > old)",
              vNew.ev > vOld.ev + 1.0,
              "new " + std::to_string(vNew.ev) + " vs old " +
                  std::to_string(vOld.ev));
        check("stage2: candidate tile still furiten where it waits",
              vClean.ev > vNew.ev + 1.0,
              "clean " + std::to_string(vClean.ev) + " vs new " +
                  std::to_string(vNew.ev));
    }

    // ---- Route-option preservation (redesign stage 3) ----------
    // 789s + 22p 99p PP FF + 1m 9m: 4 pairs, chiitoi 2-shanten,
    // standard 2-shanten (one group; the extra pairs saturate the
    // taatsu cap). The gate is closed (standard < 3), so the gated
    // value is the standard shanten and pair draws do not reduce
    // it. Visible exhausts every one-draw standard improvement
    // (triplet completions of 7s/8s/9s and of the pair tiles), so
    // the standard route is dead: under the pre-stage-3 filter
    // every draw folded into the self loop and the value was
    // exactly 0 (verified against the pre-stage-3 engine), even
    // though the chiitoi route (pair the 1m/9m, then tenpai) is
    // fully live. The route-option branch must value it positively.
    {
        Counts h = hand({"7s", "8s", "9s", "2p", "2p", "9p", "9p",
                         "P", "P", "F", "F", "1m", "9m"});
        Counts vis{};
        vis[tileIndex("7s")] = 3;
        vis[tileIndex("8s")] = 3;
        vis[tileIndex("9s")] = 3;
        vis[tileIndex("2p")] = 2;
        vis[tileIndex("9p")] = 2;
        vis[tileIndex("P")] = 2;
        vis[tileIndex("F")] = 2;
        EvResult r = evaluateHand(h, vis, ctx(false), params, 8);
        check("stage3: re-pairing route valued with standard dead",
              r.winProb > 0.0005 && r.ev > 0.0,
              "wp=" + std::to_string(r.winProb) +
                  " ev=" + std::to_string(r.ev));
    }

    // ---- River furiten via EvContext::ownDiscards (P1-1) -------
    // Real rule: if ANY wait tile is among our own discards, ron
    // is blocked on EVERY wait (river furiten). So a single
    // furiten wait makes the whole ron part vanish and the value
    // equals the ron-off value exactly, while the tsumo part is
    // unaffected. (This block previously encoded the wrong
    // per-tile rule -- only the discarded wait's ron part was
    // skipped; audit 2026-12-08, finding P1-1.) Hand A again
    // (waits 2s/5s/8s). T=1 keeps the hand on the closed form (no
    // sideways swaps), so the equalities are exact.
    {
        Counts hA = hand({"2p", "3p", "4p", "5p", "6p", "7p", "3s", "4s",
                          "5s", "6s", "7s", "9s", "9s"});
        EvParams rp = neutralParams(); // gamma = 1
        rp.ronModel = true;
        EvResult vNone = evaluateHand(hA, zero, ctx(false), rp, 1);
        EvContext c1 = ctx(false);
        c1.ownDiscards[tileIndex("5s")] = 1;
        EvResult vOne = evaluateHand(hA, zero, c1, rp, 1);
        EvContext c2 = ctx(false);
        c2.ownDiscards[tileIndex("2s")] = 1;
        c2.ownDiscards[tileIndex("5s")] = 1;
        c2.ownDiscards[tileIndex("8s")] = 1;
        EvResult vBoth = evaluateHand(hA, zero, c2, rp, 1);
        EvParams off = neutralParams(); // ron off
        EvResult vOff = evaluateHand(hA, zero, ctx(false), off, 1);
        check("ownDiscards regression P1-1: ron part positive with no "
              "furiten wait (control)",
              vNone.ev > vOff.ev && vNone.winProb > vOff.winProb,
              std::to_string(vNone.ev) + " / " +
                  std::to_string(vNone.winProb) + " vs off " +
                  std::to_string(vOff.ev) + " / " +
                  std::to_string(vOff.winProb));
        check("ownDiscards regression P1-1: one furiten wait zeroes the "
              "whole ron part (ev)",
              near(vOne.ev, vOff.ev, 1e-9),
              std::to_string(vOne.ev) + " vs " + std::to_string(vOff.ev));
        check("ownDiscards regression P1-1: one furiten wait zeroes the "
              "whole ron part (wp)",
              near(vOne.winProb, vOff.winProb, 1e-9),
              std::to_string(vOne.winProb) + " vs " +
                  std::to_string(vOff.winProb));
        check("ownDiscards: all waits furiten == ron off (ev)",
              near(vBoth.ev, vOff.ev, 1e-9),
              std::to_string(vBoth.ev) + " vs " + std::to_string(vOff.ev));
        check("ownDiscards: all waits furiten == ron off (wp)",
              near(vBoth.winProb, vOff.winProb, 1e-9),
              std::to_string(vBoth.winProb) + " vs " +
                  std::to_string(vOff.winProb));
    }

    // ---- Shanten-back fair horizon follows the tier params --------
    // 14 tiles: hand A + 3p. Discarding 3p keeps tenpai (minSh 0);
    // discarding 9s lands at 1-shanten with ukeire 12 > 7, so the
    // back candidate qualifies and both groups share one horizon:
    // tierCapShanten1 (=9) with tiers on, the full 12 with tiers
    // off (no hidden 9/6 clamp; audit 2026-12-06, finding 3 note).
    // The evaluateHand references use the reflected inputs
    // (discarded 9s counted as visible and as an own discard), as
    // evaluateDiscardsEv does since the P1-2 fix.
    {
        Counts h14 = hand({"2p", "3p", "3p", "4p", "5p", "6p", "7p",
                           "3s", "4s", "5s", "6s", "7s", "9s", "9s"});
        Counts h13 = hand({"2p", "3p", "3p", "4p", "5p", "6p", "7p",
                           "3s", "4s", "5s", "6s", "7s", "9s"});
        EvParams pOff = neutralParams();
        pOff.tierCapsEnabled = false;
        auto eOff = evaluateDiscardsEv(h14, zero, ctx(false), pOff, 12);
        Counts visAfter9 = zero;
        visAfter9[tileIndex("9s")] = 1;
        EvContext ctxAfter9 = ctx(false);
        ctxAfter9.ownDiscards[tileIndex("9s")] = 1;
        EvResult v12 = evaluateHand(h13, visAfter9, ctxAfter9, pOff, 12);
        const DiscardEv* dOff = findEv(eOff, tileIndex("9s"));
        check("cmpTurns tiers-off entry exists", dOff != nullptr);
        if (dOff) {
            check("cmpTurns tiers-off uses full horizon (ev)",
                  near(dOff->ev, v12.ev, 0.001),
                  std::to_string(dOff->ev) + " vs " +
                      std::to_string(v12.ev));
            check("cmpTurns tiers-off uses full horizon (wp)",
                  near(dOff->winProb, v12.winProb, 1e-6),
                  std::to_string(dOff->winProb) + " vs " +
                      std::to_string(v12.winProb));
        }
        EvParams pOn = neutralParams(); // tiers on, caps 9 / 6
        auto eOn = evaluateDiscardsEv(h14, zero, ctx(false), pOn, 12);
        EvResult v9 = evaluateHand(h13, visAfter9, ctxAfter9, pOn, 9);
        const DiscardEv* dOn = findEv(eOn, tileIndex("9s"));
        check("cmpTurns tiers-on entry exists", dOn != nullptr);
        if (dOn) {
            check("cmpTurns tiers-on uses tierCapShanten1 (ev)",
                  near(dOn->ev, v9.ev, 0.001),
                  std::to_string(dOn->ev) + " vs " +
                      std::to_string(v9.ev));
            check("cmpTurns tiers-on uses tierCapShanten1 (wp)",
                  near(dOn->winProb, v9.winProb, 1e-6),
                  std::to_string(dOn->winProb) + " vs " +
                      std::to_string(v9.winProb));
        }
        check("cmpTurns fixture: horizon 12 beats 9", v12.ev > v9.ev,
              std::to_string(v12.ev) + " vs " + std::to_string(v9.ev));
    }

    // ---- Effective-T metadata (defense phase 4, addendum 4) --------
    // evaluateDiscardsEv's optional effTurns output must report,
    // per tile type, the tierTurns horizon the root candidate
    // was actually evaluated at (-1 for types not in hand), and
    // must not change the returned values. On the shanten-back
    // fixture above (tiers on, turns 12), the back candidate
    // aligns baseTurns to cmpTurns = 9 for EVERY root candidate
    // -- the tenpai discard (3p) included (the Codex-corrected
    // horizon rule). Feeding effT back into evaluateHand under
    // the reflected inputs reproduces each entry.
    {
        Counts h14 = hand({"2p", "3p", "3p", "4p", "5p", "6p", "7p",
                           "3s", "4s", "5s", "6s", "7s", "9s", "9s"});
        EvParams pOn = neutralParams(); // tiers on, caps 9 / 6
        std::array<int, kTileTypes> eff{};
        eff.fill(777);
        auto evs = evaluateDiscardsEv(h14, zero, ctx(false), pOn, 12,
                                      nullptr, &eff);
        check("effTurns: back-aligned tenpai discard reports cmpTurns",
              eff[tileIndex("3p")] == 9,
              std::to_string(eff[tileIndex("3p")]));
        check("effTurns: back candidate reports cmpTurns",
              eff[tileIndex("9s")] == 9,
              std::to_string(eff[tileIndex("9s")]));
        check("effTurns: type not in hand reports -1",
              eff[tileIndex("1m")] == -1,
              std::to_string(eff[tileIndex("1m")]));
        bool repro = true;
        std::string mismatch;
        for (int d = 0; d < kTileTypes; ++d) {
            if (h14[d] == 0) continue;
            const DiscardEv* e = findEv(evs, d);
            if (!e || eff[d] < 0) {
                repro = false;
                mismatch = "missing entry/metadata";
                break;
            }
            Counts h13 = h14;
            h13[d]--;
            Counts visAfter = zero;
            visAfter[d]++;
            EvContext ctxAfter = ctx(false);
            ctxAfter.ownDiscards[d]++;
            EvResult ref =
                evaluateHand(h13, visAfter, ctxAfter, pOn, eff[d]);
            if (!near(e->ev, ref.ev, 1e-9) ||
                !near(e->winProb, ref.winProb, 1e-9)) {
                repro = false;
                mismatch = "tile " + std::to_string(d) + " effT " +
                           std::to_string(eff[d]) + ": got " +
                           std::to_string(e->ev) + " want " +
                           std::to_string(ref.ev);
                break;
            }
        }
        check("effTurns: evaluateHand at effT reproduces every entry",
              repro, mismatch);
        // Without the metadata request the values are unchanged
        // (same call as the cmpTurns fixture above).
        auto evsPlain = evaluateDiscardsEv(h14, zero, ctx(false), pOn, 12);
        bool same = evsPlain.size() == evs.size();
        for (size_t i = 0; same && i < evs.size(); ++i)
            same = evsPlain[i].tile == evs[i].tile &&
                   evsPlain[i].ev == evs[i].ev &&
                   evsPlain[i].winProb == evs[i].winProb;
        check("effTurns: returned values unchanged when requested", same);
        // Tiers off + back off: every candidate at the full horizon.
        EvParams pOff = neutralParams();
        pOff.tierCapsEnabled = false;
        pOff.enableShantenBack = false;
        std::array<int, kTileTypes> effOff{};
        evaluateDiscardsEv(h14, zero, ctx(false), pOff, 7, nullptr,
                           &effOff);
        bool allFull = true;
        for (int d = 0; d < kTileTypes; ++d)
            if (h14[d] > 0 && effOff[d] != 7) allFull = false;
        check("effTurns: caps/back off reports the full horizon",
              allFull);
    }

    // ---- Common root horizon ---------------------------------------
    {
        const Counts root2 = hand({"1p", "4p", "7p", "3s", "3s", "5s", "8s",
                                   "8s", "9s", "9s", "E", "W", "W", "P"});
        struct Fixture {
            Counts tiles;
            int minSh;
            int maxSh;
            bool triggers;
            int turns = 12;
        };
        const Fixture fixtures[] = {
            // Breaking one of four pairs can disable the chiitoi gate.
            {root2, 2, 5, true}, // legacy max T = 5 + 2 = 7
            {hand({"9m", "3p", "4p", "8p", "1s", "2s", "2s", "3s", "4s",
                   "4s", "E", "S", "P", "C"}), 4, 5, true},
            {hand({"1m", "4p", "4p", "4p", "6p", "9p", "1s", "2s", "5s",
                   "E", "S", "W", "N", "C"}), 5, 6, true},
            {hand({"1m", "9m", "2p", "5p", "3s", "3s", "5s", "6s", "8s",
                   "E", "W", "N", "P", "C"}), 6, 6, true},
            {hand({"2p", "3p", "3p", "4p", "5p", "6p", "7p", "3s", "4s",
                   "5s", "6s", "7s", "9s", "9s"}), 0, 1, false},
            {hand({"1p", "2p", "3p", "5p", "5p", "5p", "6p", "9p", "9p",
                   "3s", "4s", "5s", "7s", "C"}), 1, 2, false},
            {hand({"9m", "5p", "7p", "9p", "1s", "3s", "3s", "5s", "7s",
                   "E", "E", "E", "N", "P"}), 3, 4, false},
            {root2, 2, 5, false, 6}, // legacy max T exactly 6
        };
        check("common turn cap: default on", EvParams{}.commonTurnCapEnabled);
        EvParams off; // cap fixtures isolate the cap: common T off
        off.commonTurnCapEnabled = false;
        off.commonTurnEnabled = false;
        EvParams on = off;
        on.commonTurnCapEnabled = true;
        // SIM's smaller 2-shanten tier also verifies that a triggered
        // comparison raises shorter candidate horizons to the common T.
        on.tierCapShanten2 = 5;
        EvParams sameTiersOff = on;
        sameTiersOff.commonTurnCapEnabled = false;
        for (const auto& f : fixtures) {
            const std::string name = "common turn cap: root" + std::to_string(f.minSh)
                                     + " T=" + std::to_string(f.turns);
            int minSh = kTileTypes;
            int maxSh = -1;
            std::size_t candidateCount = 0;
            for (int d = 0; d < kTileTypes; ++d) {
                if (f.tiles[d] == 0) continue;
                Counts after = f.tiles;
                --after[d];
                const int sh = shantenFastGated(after);
                minSh = std::min(minSh, sh);
                maxSh = std::max(maxSh, sh);
                ++candidateCount;
            }
            check(name + " fixture shanten", minSh == f.minSh && maxSh == f.maxSh);
            Counts visible = zero;
            if (f.minSh >= 2) {
                // Bound DP branching in the horizon-only fixtures.
                for (int d = 0; d < kTileTypes; ++d)
                    if (f.tiles[d] == 0 && !isSanmaPhantom(d)) visible[d] = 4;
            }
            std::array<int, kTileTypes> eff{};
            int common = 99;
            const auto evals = evaluateDiscardsEv(f.tiles, visible, ctx(false), on,
                                                  f.turns, nullptr, &eff, nullptr,
                                                  &common);
            check(name + " reports cap and all candidates",
                  common == (f.triggers ? 6 : -1) && evals.size() == candidateCount);
            if (f.triggers) {
                bool sharedHorizon = true;
                for (int d = 0; d < kTileTypes; ++d)
                    sharedHorizon &= eff[d] == (f.tiles[d] > 0 ? 6 : -1);
                check(name + " uses T=6 for all discards", sharedHorizon);
                if (f.minSh == 6)
                    check(name + " all EVs zero",
                          std::all_of(evals.begin(), evals.end(),
                                      [](const DiscardEv& e) { return e.ev == 0; }));
                continue;
            }
            std::array<int, kTileTypes> legacyEff{};
            const auto legacy = evaluateDiscardsEv(f.tiles, visible, ctx(false),
                                                   sameTiersOff, f.turns,
                                                   nullptr, &legacyEff);
            const bool same = evals.size() == legacy.size() &&
                std::equal(evals.begin(), evals.end(), legacy.begin(),
                           [](const DiscardEv& a, const DiscardEv& b) {
                               return a.tile == b.tile && a.ev == b.ev &&
                                      a.winProb == b.winProb &&
                                      a.winProbTsumo == b.winProbTsumo &&
                                      a.winProbRon == b.winProbRon;
                           });
            check(name + " matches OFF values and horizons", same && eff == legacyEff);
            if (f.minSh == 0)
                check(name + " tenpai shanten-back keeps aligned T=9",
                      eff[tileIndex("3p")] == 9 && eff[tileIndex("9s")] == 9);
        }
    }

    // ---- Opt-in shared horizon across all shanten bands -----------
    {
        const Counts roots[] = {
            hand({"2s", "3s", "3s", "4s", "5s", "6s", "7s", "3p", "4p",
                  "5p", "6p", "7p", "9p", "9p"}),
            hand({"1s", "2s", "3s", "5s", "5s", "5s", "6s", "9s", "9s",
                  "3p", "4p", "5p", "7p", "F"}),
            hand({"1s", "4s", "7s", "3p", "3p", "5p", "8p", "8p", "9p",
                  "9p", "S", "N", "N", "F"}),
            hand({"9m", "5s", "7s", "9s", "1p", "3p", "3p", "5p", "7p",
                  "S", "S", "S", "W", "C"}),
            hand({"9m", "3s", "4s", "8s", "1p", "2p", "2p", "3p", "4p",
                  "4p", "W", "N", "F", "C"}),
            hand({"1m", "4s", "4s", "4s", "6s", "9s", "1p", "2p", "5p",
                  "E", "S", "W", "N", "F"}),
            hand({"1m", "9m", "2s", "5s", "3p", "3p", "5p", "6p", "8p",
                  "S", "W", "N", "F", "C"}),
        };
        constexpr int turns = 12;
        const int expected[] = {9, 6, 6, 5, 6, 7, 8};
        // Shipped defaults: cap ON, common turn ON (2026-12-11 user
        // decision). The fixtures below name the 2x2 cells explicitly.
        check("common turn: default on", EvParams{}.commonTurnEnabled);
        EvParams off; // A: both off
        off.commonTurnCapEnabled = false;
        off.commonTurnEnabled = false;
        EvParams on = off; // B: common turn only
        on.commonTurnEnabled = true;
        EvParams combined = on;
        combined.commonTurnCapEnabled = true;
        EvParams capOnly = off;
        capOnly.commonTurnCapEnabled = true;
        const EvParams modes[] = {off, on, capOnly, combined};
        const char modeNames[] = "ABCD";
        for (int band = 0; band <= 6; ++band) {
            const Counts& root = roots[band];
            int minSh = kTileTypes;
            for (int d = 0; d < kTileTypes; ++d) {
                if (root[d] == 0) continue;
                Counts after = root;
                --after[d];
                minSh = std::min(minSh, shantenFastGated(after));
            }
            const std::string name = "common turn: minSh=" + std::to_string(band);
            assert(minSh == band);
            check(name + " fixture shanten", minSh == band);
            check(name + " shared horizon",
                  commonRootTurns(root, turns, on) == expected[band]);
            check(name + " both off", commonRootTurns(root, turns, off) == -1);
        }
        check("common turn: cap composition at minSh 3, 5 and 1",
              commonRootTurns(roots[3], turns, combined) == 5 &&
              commonRootTurns(roots[5], turns, combined) == 6 &&
              commonRootTurns(roots[1], turns, combined) == 6);
        check("common turn: cap only respects the legacy trigger",
              commonRootTurns(roots[2], turns, capOnly) == 6 &&
              commonRootTurns(roots[3], turns, capOnly) == -1 &&
              commonRootTurns(roots[1], turns, capOnly) == -1);

        const struct {
            int minSh;
            int requested;
            bool triggered[4];
        } capCases[] = {
            {0, turns, {false, false, false, false}},
            {1, turns, {false, false, false, false}},
            {2, turns, {false, false, true,  false}},
            {3, turns, {false, false, false, false}},
            {5, turns, {false, false, true,  true}},
            {5, 6,     {false, false, false, false}},
        };
        for (const auto& row : capCases) {
            for (int mode = 0; mode < 4; ++mode) {
                const auto& params = modes[mode];
                const int shared = commonRootTurns(roots[row.minSh],
                                                   row.requested, params);
                check("common turn cap trigger: mode " +
                      std::string(1, modeNames[mode]) + " minSh=" +
                      std::to_string(row.minSh) + " turns=" +
                      std::to_string(row.requested),
                      commonRootTurnCapTriggered(row.minSh, row.requested,
                                                 params, shared)
                          == row.triggered[mode]);
            }
        }

        // Six is the highest reachable minimum discard shanten in sanma.
        for (int mode : {1, 3}) {
            const auto& params = modes[mode];
            for (int requested : {1, 3}) {
                std::array<int, kTileTypes> eff{};
                const int shared = commonRootTurns(roots[6], requested, params);
                const auto evals = evaluateDiscardsEv(
                    roots[6], zero, ctx(false), params, requested, nullptr, &eff);
                bool bounded = shared == requested;
                for (int d = 0; d < kTileTypes; ++d)
                    bounded &= eff[d] == (roots[6][d] > 0 ? requested : -1);
                check("common turn: minSh=6 short horizon, mode " +
                      std::string(1, modeNames[mode]) + " turns=" +
                      std::to_string(requested), bounded && !evals.empty());
            }
        }

        // The legacy riichi scan uses commonRootTurns (sim and bot).
        // The defense scan takes the horizon from effTurns[tile].
        const Counts& tenpaiRoot = roots[0];
        Counts tenpaiVisible = zero;
        for (int d = 0; d < kTileTypes; ++d)
            if (tenpaiRoot[d] == 0 && !isSanmaPhantom(d)) tenpaiVisible[d] = 4;
        for (int mode : {1, 3}) {
            const auto& params = modes[mode];
            const int reachTurns = commonRootTurns(tenpaiRoot, turns, params);
            std::array<int, kTileTypes> eff{};
            int common = -1;
            bool rootInvalid = false;
            const auto dama = evaluateDiscardsEv(
                tenpaiRoot, tenpaiVisible, ctx(false), params, turns,
                nullptr, &eff, &rootInvalid, &common);
            bool aligned = !rootInvalid && common == reachTurns && reachTurns == 9;
            int riichiCandidates = 0;
            for (int d = 0; d < kTileTypes; ++d) {
                aligned &= eff[d] == (tenpaiRoot[d] > 0 ? reachTurns : -1);
                if (tenpaiRoot[d] == 0) continue;
                aligned &= findEv(dama, d) != nullptr;
                Counts after = tenpaiRoot;
                --after[d];
                if (shantenFastGated(after) != 0) continue;
                ++riichiCandidates;
                Counts visAfter = tenpaiVisible;
                ++visAfter[d];
                EvContext rctx = ctx(false);
                rctx.riichi = true;
                ++rctx.ownDiscards[d];
                const auto legacyReach = evaluateHand(after, visAfter, rctx,
                                                      params, reachTurns);
                const auto defenseReach = evaluateHand(after, visAfter, rctx,
                                                       params, eff[d]);
                aligned &= legacyReach.ev == defenseReach.ev &&
                           legacyReach.winProb == defenseReach.winProb;
            }
            check("common turn: dama and both riichi paths share T, mode " +
                  std::string(1, modeNames[mode]), aligned && riichiCandidates > 0);
        }

        EvParams noTiers = combined;
        noTiers.tierCapsEnabled = false;
        check("common turn: tiers off, clamp and cap",
              commonRootTurns(roots[1], 100, noTiers) == 31 &&
              commonRootTurns(roots[5], turns, noTiers) == 6);
        check("common turn: zero turns and empty hand",
              commonRootTurns(roots[1], 0, on) == 0 &&
              commonRootTurns(zero, turns, on) == -1);

        for (int band : {1, 4}) {
            const Counts& root = roots[band];
            Counts visible = zero;
            // Bound DP branching for the metadata-only check.
            for (int d = 0; d < kTileTypes; ++d)
                if (root[d] == 0 && !isSanmaPhantom(d)) visible[d] = 4;
            std::array<int, kTileTypes> eff{};
            int common = -1;
            evaluateDiscardsEv(root, visible, ctx(false), on, turns, nullptr,
                               &eff, nullptr, &common);
            bool allShared = common == expected[band];
            for (int d = 0; d < kTileTypes; ++d)
                allShared &= eff[d] == (root[d] > 0 ? expected[band] : -1);
            check("common turn: all candidates share T at minSh=" +
                  std::to_string(band), allShared);

            if (band == 4) {
                evaluateDiscardsEv(root, visible, ctx(false), off, turns,
                                   nullptr, &eff, nullptr, &common);
                check("common turn: both off preserves different horizons",
                      common == -1 &&
                      std::find(eff.begin(), eff.end(), 6) != eff.end() &&
                      std::find(eff.begin(), eff.end(), 7) != eff.end());
            }
        }
    }

    // ---- Root non-finite propagation (defense phase 4, addendum
    // 6.4; delta re-verification rounds of must-fix 2) -----------
    // evaluateDiscardsEv's rootInvalid channel is opt-in: with
    // the flag, non-finite root candidates are dropped before
    // the sort and reported (a single invalid candidate is a
    // global failure for the ON callers); without it, the
    // historical behavior is preserved exactly -- nothing is
    // erased. A NaN survival discount poisons every
    // gamma-discounted value, which manufactures the invalid
    // candidates: on the kokushi fixture below at T=2 the
    // 1-shanten discards (the suited junk 3p / 4p, which leave
    // 11 yaochu types + the F pair on the kokushi route) go
    // through the discounted DP and come back non-finite,
    // while the 2-shanten discards (the pair tile, any yaochu
    // single) hit the evaluator's exact cutoff (turns <=
    // shanten -> exactly zero) and stay finite.
    //
    // Scope note (verify round 3): the poisoned fixture is
    // observed ONLY through the flagged channel. An unflagged
    // call on the same input would feed the non-finite values
    // to the legacy comparator, violating std::sort's strict
    // weak ordering requirement -- undefined behavior, so no
    // unflagged poisoned call can serve as a regression
    // fixture, and the legacy path's behavior on non-finite
    // input is outside the contract (addendum section 10
    // defines the A0 reference for this failure class over
    // the finite survivors only). The earlier version of this
    // block made exactly that unflagged call to establish its
    // premises; those premises are now established through
    // the flagged channel itself, below.
    {
        Counts hK = hand({"1m", "9m", "1p", "9p", "1s", "9s", "E",
                          "S", "W", "N", "F", "F", "3p", "4p"});
        EvParams bad = EvParams{};
        bad.gamma = bad.gammaPressure = bad.gammaLate =
            bad.gammaPressureLate =
                std::numeric_limits<double>::quiet_NaN();
        bad.tierCapsEnabled = false;
        int nTypes = 0;
        for (int t = 0; t < kTileTypes; ++t)
            if (hK[t] > 0) ++nTypes;
        const int tJunk3 = tileIndex("3p");
        const int tJunk4 = tileIndex("4p");
        // Flag (ON), mixed case at T=2: the invalid candidates
        // are dropped and reported; the survivors are exactly
        // the finite subset -- every hand type except the two
        // 1-shanten junk discards -- with their exact-cutoff
        // values (ev 0, winProb 0) untouched, in legacy sort
        // order (all values tied, so tile ascending). This
        // survivor vector is the set the callers' A0'
        // (addendum section 10) is defined over.
        bool flag = false;
        auto surv = evaluateDiscardsEv(hK, zero, ctx(false), bad, 2,
                                       nullptr, nullptr, &flag);
        bool survOk = flag &&
                      static_cast<int>(surv.size()) == nTypes - 2;
        for (int t = 0; survOk && t < kTileTypes; ++t) {
            if (hK[t] == 0 || t == tJunk3 || t == tJunk4) continue;
            survOk = findEv(surv, t) != nullptr;
        }
        for (size_t i = 0; survOk && i < surv.size(); ++i) {
            survOk = std::isfinite(surv[i].ev) &&
                     std::isfinite(surv[i].winProb) &&
                     surv[i].ev == 0.0 && surv[i].winProb == 0.0 &&
                     (i == 0 || surv[i - 1].tile < surv[i].tile);
        }
        check("rootInvalid: mixed case drops and reports", survOk);
        check("rootInvalid: the 1-shanten discards are the invalid ones",
              findEv(surv, tJunk3) == nullptr &&
                  findEv(surv, tJunk4) == nullptr);
        // All-invalid at T=10: even the 2-shanten discards go
        // through the discounted DP, so the flagged call
        // returns nothing and reports. The premise is the T=2
        // result above -- same hand, same params, only T
        // changed -- so the empty survivor set means every
        // candidate was dropped, not that there were none to
        // drop (nTypes > 0).
        bool flagAll = false;
        auto none = evaluateDiscardsEv(hK, zero, ctx(false), bad, 10,
                                       nullptr, nullptr, &flagAll);
        check("rootInvalid: all-invalid returns empty + flag",
              flagAll && none.empty() && nTypes > 0);
        // Finite control: the flag stays down and the flagged
        // call is identical to the plain one.
        EvParams sane = EvParams{};
        sane.tierCapsEnabled = false;
        bool flagOk = true;
        auto withFlag = evaluateDiscardsEv(hK, zero, ctx(false), sane,
                                           2, nullptr, nullptr,
                                           &flagOk);
        auto plain = evaluateDiscardsEv(hK, zero, ctx(false), sane, 2);
        bool identical = !flagOk && withFlag.size() == plain.size();
        for (size_t i = 0; identical && i < plain.size(); ++i)
            identical = withFlag[i].tile == plain[i].tile &&
                        withFlag[i].ev == plain[i].ev &&
                        withFlag[i].winProb == plain[i].winProb;
        check("rootInvalid: finite input leaves the flag down",
              identical);
    }

    // ---- turns clamp at the entry points ---------------------------
    // The flat-cache key packs turns in 5 bits; evaluateHand /
    // evaluateDiscardsEv clamp turns to 31 (audit 2026-12-06,
    // finding 6 note), so T=100 must behave exactly as T=31.
    {
        Counts hA = hand({"2p", "3p", "4p", "5p", "6p", "7p", "3s", "4s",
                          "5s", "6s", "7s", "9s", "9s"});
        EvResult w31 = evaluateHand(hA, zero, ctx(false), params, 31);
        EvResult w100 = evaluateHand(hA, zero, ctx(false), params, 100);
        check("turns clamp: T=100 == T=31 (ev)",
              near(w100.ev, w31.ev, 1e-9),
              std::to_string(w100.ev) + " vs " + std::to_string(w31.ev));
        check("turns clamp: T=100 == T=31 (wp)",
              near(w100.winProb, w31.winProb, 1e-9),
              std::to_string(w100.winProb) + " vs " +
                  std::to_string(w31.winProb));
        check("turns clamp: value is the T=31 one", w31.winProb < 0.99,
              "wp " + std::to_string(w31.winProb));
    }

    // ---- Phantom manzu middles excluded from the draw pool --------
    // Sanma has no 2m..8m tiles. The DP pool must be the true sanma
    // unseen count: with nothing visible, a 13-tile hand faces
    // 27 real types x 4 - 13 = 95 tiles, not 34 x 4 - 13 = 123
    // (the phantom pool also let multi-draw lookahead build 123m /
    // 789m sequences out of tiles that do not exist).
    {
        // Pool total via a tenpai closed form: hand A waits 2s/5s/8s
        // (345s splits as 234s+567s too): 4 + 3 + 4 = 11 winning
        // copies. T=1, ron off, gamma 1: winProb == 11 / pool,
        // EV == (4*w2 + 3*w5 + 4*w8) / pool.
        Counts hA = hand({"2p", "3p", "4p", "5p", "6p", "7p", "3s", "4s",
                          "5s", "6s", "7s", "9s", "9s"});
        ScoreContext sc;
        sc.seatWind = 28;
        sc.roundWind = 27;
        sc.tsumo = true;
        ScoreResult w2 = scoreHand(hA, {}, tileIndex("2s"), sc);
        ScoreResult w5 = scoreHand(hA, {}, tileIndex("5s"), sc);
        ScoreResult w8 = scoreHand(hA, {}, tileIndex("8s"), sc);
        check("pool fixture wins score", w2.win && w5.win && w8.win);
        EvResult r = evaluateHand(hA, zero, ctx(false), params, 1);
        check("pool total is the sanma 95 (wp)",
              near(r.winProb, 11.0 / 95.0, 1e-9),
              "got " + std::to_string(r.winProb));
        if (w2.win && w5.win && w8.win) {
            const double wantEv = (4.0 * w2.totalPoints +
                                   3.0 * w5.totalPoints +
                                   4.0 * w8.totalPoints) / 95.0;
            check("pool total is the sanma 95 (ev)",
                  near(r.ev, wantEv, 0.01),
                  "got " + std::to_string(r.ev) + " want " +
                      std::to_string(wantEv));
        }

        // Fake-sequence route: 111p 222p 333s 44s + 1m + 9p is
        // 1-shanten. Make every real tile except 9m visible, so the
        // only drawable tiles are two 9m (dead floaters: a pair at
        // most -- no triplet, and the shanpon tenpai they enable
        // waits only on exhausted tiles). The old pool also held
        // 2m..8m x4: drawing 2m formed a fake 12m taatsu (tenpai)
        // and a later 3m completed the fake 123m -- a positive win
        // chance out of tiles that do not exist. With the phantom
        // types exhausted the value is exactly 0.
        Counts h = hand({"1p", "1p", "1p", "2p", "2p", "2p", "3s", "3s",
                         "3s", "4s", "4s", "1m", "9p"});
        check("phantom fixture is 1-shanten", shanten(h) == 1);
        Counts vis{};
        for (int t = 0; t < kTileTypes; ++t) vis[t] = 4 - h[t];
        vis[tileIndex("9m")] = 2; // 2 copies of 9m remain, nothing else
        EvResult rp = evaluateHand(h, vis, ctx(false), params, 6);
        check("phantom route: no win from nonexistent tiles",
              rp.winProb == 0.0 && rp.ev == 0.0,
              "wp=" + std::to_string(rp.winProb));
    }

    // ---- Candidate discard reflected in visible / own river (P1-2)
    // evaluateDiscardsEv must evaluate each candidate with the
    // discarded tile itself reflected: it leaves the drawable pool
    // (counts as visible) and joins our own river (so a resulting
    // hand that waits on the discarded tile is river-furiten).
    // Before the fix a single Evaluator built from the ORIGINAL
    // visible/ctx was shared by all candidates, overstating the
    // discarded tile's remaining copies and missing the furiten
    // the discard itself creates (audit 2026-12-08, finding P1-2;
    // the riichi path in sim/players.cpp already applied the
    // per-candidate visAfter correction). With tier caps and
    // shanten-back off, every candidate is evaluated at exactly T,
    // so each entry must equal evaluateHand of the resulting hand
    // under the reflected visible/ctx -- for EVERY candidate.
    {
        Counts h14 = hand({"2p", "3p", "4p", "5p", "6p", "7p", "3s",
                           "4s", "5s", "5s", "6s", "7s", "9s", "9s"});
        Counts vis{};
        vis[tileIndex("E")] = 2;
        vis[tileIndex("1m")] = 1;
        EvContext base = ctx(false);
        base.ownDiscards[tileIndex("9p")] = 1;
        EvParams pp = neutralParams(); // gamma = 1
        pp.ronModel = true;
        pp.tierCapsEnabled = false;
        pp.enableShantenBack = false;
        const int T = 4;
        auto evs = evaluateDiscardsEv(h14, vis, base, pp, T);
        bool allMatch = true;
        std::string mismatch;
        for (int d = 0; d < kTileTypes; ++d) {
            if (h14[d] == 0) continue;
            const DiscardEv* e = findEv(evs, d);
            if (!e) { allMatch = false; mismatch = "missing entry"; break; }
            Counts h13 = h14;
            h13[d]--;
            Counts visAfter = vis;
            visAfter[d]++;
            EvContext ctxAfter = base;
            ctxAfter.ownDiscards[d]++;
            EvResult ref = evaluateHand(h13, visAfter, ctxAfter, pp, T);
            if (!near(e->ev, ref.ev, 1e-9) ||
                !near(e->winProb, ref.winProb, 1e-9)) {
                allMatch = false;
                mismatch = "tile " + std::to_string(d) + ": got " +
                           std::to_string(e->ev) + "/" +
                           std::to_string(e->winProb) + " want " +
                           std::to_string(ref.ev) + "/" +
                           std::to_string(ref.winProb);
                break;
            }
        }
        check("P1-2: every candidate evaluated with its discard "
              "reflected (visible + ownDiscards)",
              allMatch, mismatch);
    }

    // Targeted pin: discarding 5s from hand A + 5s leaves hand A
    // (tenpai, waits 2s/5s/8s) -- and 5s is itself a wait, so the
    // discard creates river furiten: the ron part must vanish and
    // the tsumo part must use the reflected pool (94 tiles, 5s down
    // to 2 copies: wp == 10/94 at T=1). The un-reflected reference
    // (the pre-fix value) keeps a positive ron part and the 11/95
    // pool, so it is strictly higher.
    {
        Counts hA = hand({"2p", "3p", "4p", "5p", "6p", "7p", "3s",
                          "4s", "5s", "6s", "7s", "9s", "9s"});
        Counts h14 = hand({"2p", "3p", "4p", "5p", "6p", "7p", "3s",
                           "4s", "5s", "5s", "6s", "7s", "9s", "9s"});
        EvParams rp = neutralParams(); // gamma = 1
        rp.ronModel = true;
        rp.tierCapsEnabled = false;
        rp.enableShantenBack = false;
        auto evs = evaluateDiscardsEv(h14, zero, ctx(false), rp, 1);
        const DiscardEv* e5 = findEv(evs, tileIndex("5s"));
        check("P1-2 fixture: 5s entry exists", e5 != nullptr);
        Counts visAfter{};
        visAfter[tileIndex("5s")] = 1;
        EvContext ctxAfter = ctx(false);
        ctxAfter.ownDiscards[tileIndex("5s")] = 1;
        EvResult refFur = evaluateHand(hA, visAfter, ctxAfter, rp, 1);
        EvParams off = neutralParams(); // ron off
        EvResult refOff = evaluateHand(hA, visAfter, ctxAfter, off, 1);
        EvResult unref = evaluateHand(hA, zero, ctx(false), rp, 1);
        if (e5) {
            check("P1-2: discard-5s entry == reflected evaluateHand",
                  near(e5->ev, refFur.ev, 1e-9) &&
                      near(e5->winProb, refFur.winProb, 1e-9),
                  std::to_string(e5->ev) + "/" +
                      std::to_string(e5->winProb) + " vs " +
                      std::to_string(refFur.ev) + "/" +
                      std::to_string(refFur.winProb));
            check("P1-2: own discard furiten zeroes the ron part (ev)",
                  near(e5->ev, refOff.ev, 1e-9),
                  std::to_string(e5->ev) + " vs " +
                      std::to_string(refOff.ev));
            check("P1-2: reflected pool wp == 10/94",
                  near(e5->winProb, 10.0 / 94.0, 1e-9),
                  "got " + std::to_string(e5->winProb));
            check("P1-2: reflected value below the un-reflected one",
                  e5->ev < unref.ev && e5->winProb < unref.winProb,
                  std::to_string(e5->ev) + "/" +
                      std::to_string(e5->winProb) + " vs unref " +
                      std::to_string(unref.ev) + "/" +
                      std::to_string(unref.winProb));
        }
    }

    // ---- Tsumo/ron channel split (post-redesign batch A) ---------------
    // EvResult / DiscardEv carry winProbTsumo + winProbRon == winProb.
    // With the ron model off the ron channel is identically zero and
    // every win is a tsumo; with it on, a dama tenpai hand with live
    // waits has both channels positive; river furiten zeroes the ron
    // channel only.
    {
        const EvParams defParams; // shipped defaults (ron model on)
        Counts hA = hand({"2p", "3p", "4p", "5p", "6p", "7p", "3s", "4s",
                          "5s", "6s", "7s", "9s", "9s"}); // pinfu ryanmen
        EvResult r = evaluateHand(hA, zero, ctx(false), defParams, 8);
        check("split sums to winProb (tenpai)",
              near(r.winProbTsumo + r.winProbRon, r.winProb, 1e-9),
              "tsumo " + std::to_string(r.winProbTsumo) + " + ron " +
                  std::to_string(r.winProbRon) + " vs " +
                  std::to_string(r.winProb));
        check("split channels positive (dama tenpai)",
              r.winProbTsumo > 0.0 && r.winProbRon > 0.0,
              "tsumo " + std::to_string(r.winProbTsumo) + " ron " +
                  std::to_string(r.winProbRon));
        EvResult rn = evaluateHand(hA, zero, ctx(false), params, 8);
        check("split ron off => all tsumo",
              rn.winProbRon == 0.0 &&
                  near(rn.winProbTsumo, rn.winProb, 1e-9),
              "ron " + std::to_string(rn.winProbRon));
        // River furiten: our river holds a wait tile (5s), so ron is
        // blocked on every wait; the ron channel must vanish while
        // the tsumo channel is untouched in kind.
        EvContext fc = ctx(false);
        fc.ownDiscards[tileIndex("5s")] = 1;
        EvResult rf = evaluateHand(hA, zero, fc, defParams, 8);
        check("split furiten => ron channel zero",
              rf.winProbRon == 0.0 && rf.winProbTsumo > 0.0 &&
                  near(rf.winProbTsumo, rf.winProb, 1e-9),
              "ron " + std::to_string(rf.winProbRon) + " tsumo " +
                  std::to_string(rf.winProbTsumo));
        // Non-tenpai root: the split must still sum (DP-internal
        // tenpai states pick ron up through value()).
        Counts h14 = hand({"3p", "4p", "5p", "6p", "7p", "8p", "2s", "3s",
                           "4s", "6s", "7s", "9s", "E", "1m"});
        auto evs = evaluateDiscardsEv(h14, zero, ctx(false), defParams, 8);
        bool sums = true, bounds = true;
        for (const auto& e : evs) {
            if (!near(e.winProbTsumo + e.winProbRon, e.winProb, 1e-9))
                sums = false;
            if (e.winProbTsumo < 0.0 || e.winProbRon < 0.0 ||
                e.winProbTsumo > e.winProb + 1e-9 ||
                e.winProbRon > e.winProb + 1e-9)
                bounds = false;
        }
        check("split sums on every discard", sums);
        check("split channels within [0, winProb]", bounds);
    }

    // ---- Root kokushi screen + kyushu policy (batch C1) ----------------
    // Fixture A: 9 yaochu types + a pinzu sequence + souzu floaters.
    // Every suit discard leaves kokushi the sole leader at 9 types
    // (K=4 < std 5-6) and tops the evaluator's list (all ev 59.28);
    // the screen must move the pick to a yaochu discard (1m, the
    // first unblocked entry). Fixture B keeps 10 types after the
    // front discard, so the screen must not interfere.
    {
        const EvParams simParams = [] {
            EvParams p;
            p.tierCapShanten1 = 8;
            p.tierCapShanten2 = 5;
            return p;
        }();
        Counts hA = hand({"1m", "9m", "1p", "9p", "1s", "9s", "E", "S",
                          "W", "2p", "3p", "4p", "5s", "6s"});
        Counts after2p = hA;
        after2p[tileIndex("2p")]--;
        check("screen blocks 9-type sole-led hand",
              kokushiRootScreenBlocks(after2p));
        Counts after1m = hA;
        after1m[tileIndex("1m")]--;
        check("screen passes non-led hand (K == std)",
              !kokushiRootScreenBlocks(after1m));
        auto evalsA = evaluateDiscardsEv(hA, zero, ctx(false), simParams, 10);
        check("screen fixture A front is the kokushi discard",
              evalsA.front().tile == tileIndex("2p"),
              "front " + tileName(evalsA.front().tile));
        int pickA = kokushiScreenPick(hA, evalsA);
        check("screen pick moves to first unblocked (1m)",
              pickA > 0 && evalsA[pickA].tile == tileIndex("1m"),
              "pick " + tileName(evalsA[pickA].tile));
        Counts hB = hand({"1m", "9m", "1p", "9p", "1s", "9s", "E", "S",
                          "W", "N", "3p", "4p", "5p", "6p"});
        auto evalsB = evaluateDiscardsEv(hB, zero, ctx(false), simParams, 10);
        int pickB = kokushiScreenPick(hB, evalsB);
        check("screen leaves 10-type front pick alone",
              pickB == 0 && evalsB.front().tile == tileIndex("3p"),
              "front " + tileName(evalsB.front().tile));
        // Kokushi tenpai is never masked (the <= 0 exception).
        Counts ten = hand({"1m", "9m", "1p", "9p", "1s", "9s", "E", "S",
                           "W", "N", "P", "F", "F"});
        check("screen never blocks kokushi tenpai",
              shantenKokushi(ten) == 0 && !kokushiRootScreenBlocks(ten));
        check("screen pick of empty evals is -1",
              kokushiScreenPick(hA, {}) == -1);
        // Kyushu policy: exactly 9 kinds and no competing route
        // within 5 shanten (14-tile fixtures, drawn tile included).
        check("kyushu fires on stranded 9-kind hand",
              kyushuKyuhaiPolicy(hand({"1m", "9m", "1p", "9p", "1s", "9s",
                                       "E", "S", "W", "2p", "3p", "4p",
                                       "5s", "6s"})));
        check("kyushu spares flexible junk (routes at 4)",
              !kyushuKyuhaiPolicy(hand({"1m", "9m", "1p", "9p", "1s", "9s",
                                        "E", "S", "W", "2p", "4p", "6p",
                                        "3s", "7s"})));
        check("kyushu spares a live chiitoi route",
              !kyushuKyuhaiPolicy(hand({"1m", "1m", "9p", "9p", "1s", "1s",
                                        "E", "E", "S", "S", "9m", "1p",
                                        "9s", "W"})));
        check("kyushu spares 10 kinds (pursuit sanctioned)",
              !kyushuKyuhaiPolicy(hand({"1m", "9m", "1p", "9p", "1s", "9s",
                                        "E", "S", "W", "N", "2p", "4p",
                                        "6p", "3s"})));
        check("kyushu requires 9 kinds (8 is not eligible)",
              !kyushuKyuhaiPolicy(hand({"1m", "9m", "1p", "9p", "1s", "9s",
                                        "E", "S", "2p", "4p", "6p", "3s",
                                        "7s", "8s"})));
    }

    {
        auto pon = [](int t) { return Meld{MeldKind::Pon, {t, t, t}}; };
        auto vis = [](int t) { Counts v{}; v[t] = 3; return v; };
        EvContext c = ctx(false);
        c.melds = {pon(31)};
        Counts h = hand({"1p","2p","3p","4p","5p","6p","7s","8s","9s","W"});
        ScoreContext sc;
        sc.seatWind = c.seatWind;
        sc.tsumo = true;
        auto score = [&] { return scoreHand(h, c.melds, 29, sc); };
        auto run = [&](const EvParams& p) {
            return evaluateHand(h, vis(c.melds.front().tiles.front()), c, p, 1);
        };
        const auto a = run(params);
        const auto ron = run(EvParams{});
        check("pon: yakuhai tanki", a.ev > 0 && ron.winProbRon > 0 &&
              near(a.ev / a.winProb, score().totalPoints, 1e-8));
        check("pon: visible exactly once", near(a.winProb, 3.0 / 95, 1e-12));
        c.ownDiscards[29] = 1;
        auto f = run(EvParams{});
        check("pon: furiten", f.winProbRon == 0 && f.winProbTsumo > 0);
        c.ownDiscards = {};
        c.melds = {pon(13)};
        c.riichi = true;
        auto b = run(EvParams{});
        check("pon: no yaku even with riichi flag", !score().win && !b.ev &&
              !b.winProb && !b.winProbRon);
        c.riichi = false;
        auto b2 = run(EvParams{});
        c.melds = {pon(31)};
        check("pon: isolated score caches", b.ev == b2.ev && ron.ev == run(EvParams{}).ev);
        auto two = c;
        two.melds.push_back(pon(32));
        check("two pons: 123p 123s W is tanki tenpai",
              evShanten(hand({"1p","2p","3p","1s","2s","3s","W"}), two) == 0);
        const Counts root = hand({"1p","2p","3p","7p","8p","9p","1s","2s","3s","W","5s"});
        auto redCtx = c;
        redCtx.redFives = redCtx.closedReds[22] = 1;
        auto normal = evaluateDiscardsEv(root, vis(31), c, params, 1);
        auto aka = evaluateDiscardsEv(root, vis(31), redCtx, params, 1);
        auto five = findEv(aka, 22), west = findEv(aka, 29);
        check("pon: forced red discard removes bonus", five && findEv(normal, 22) &&
              five->ev > 0 && five->ev == findEv(normal, 22)->ev);
        check("pon: ordinary discard retains bonus", west && findEv(normal, 29) &&
              west->ev > findEv(normal, 29)->ev);
        auto horizon = params;
        horizon.commonTurnEnabled = true;
        check("pon: forbidden discard cannot set horizon",
              commonRootTurns(hand({"W","W"}), c, 10, horizon, 29) == -1);
        Counts d = h;
        d[0]++;
        std::array<int, kTileTypes> eff;
        auto start = std::chrono::steady_clock::now();
        auto ds = evaluateDiscardsEv(d, vis(31), c, EvParams{}, 4, nullptr, &eff);
        std::cout << "TIME pon 11 tiles, T=4: "
                  << elapsedMs(start, std::chrono::steady_clock::now()) << " ms\n";
        check("pon: candidates and horizon", ds.size() == 11 &&
              std::all_of(ds.begin(), ds.end(), [&](auto x) { return eff[x.tile] > 0; }) &&
              (ds.front().tile == 0 || ds.front().tile == 29));
        c.melds = {pon(13)};
        Counts split = hand({"3p","4p","1s","2s","3s","4s","5s","6s","7s","8s","9s"});
        Counts merged = split;
        merged[13] += 3;
        check("pon: fixed set cannot supply 345p and 55p",
              shantenStandard(merged) == -1 && evShanten(split, c) >= 0);
        for (Counts x : {split, h, hand({"E","E","S","S","W","W","N","N","1m","1m"}),
                         hand({"1m","9m","1p","9p","1s","9s","E","S","W","N"})})
            check("pon: standard only", evShanten(x, c) == shantenStandardFor(x, 3));
        h = hand({"1p","2p","3p","6p","7p","8p","7p","8p","9p","W"});
        auto plain = run(params);
        auto openScore = score();
        c.redFives = sc.redFives = 1;
        auto red = run(params);
        auto redScore = score();
        check("pon: red score", red.ev > plain.ev && near(red.ev - plain.ev,
              (redScore.totalPoints - openScore.totalPoints) * 3.0 / 95, 1e-9));
        auto again = run(params);
        c.redFives = sc.redFives = 0;
        check("pon: red isolation", again.ev == red.ev && run(params).ev == plain.ev);
        h[13] += 3;
        c.melds.clear();
        auto closed = evaluateHand(h, zero, c, params, 1);
        auto closedScore = score();
        auto honitsu = [](const ScoreResult& r) {
            for (auto& y : r.yaku) if (y.name == "honitsu") return y.han;
            return 0;
        };
        check("pon: honitsu reduction", honitsu(openScore) == 2 && honitsu(closedScore) == 3 &&
              near(plain.ev / plain.winProb, openScore.totalPoints, 1e-8) &&
              near(closed.ev / closed.winProb, closedScore.totalPoints, 1e-8));
        c.melds.assign(5, pon(31));
        bool threw = false;
        try { evaluateHand(h, zero, c, params, 1); }
        catch (const std::invalid_argument&) { threw = true; }
        check("pon: reject five melds", threw);
    }

    // ---- Timing (printed, not asserted) -------------------------------
    {
        const EvParams defParams; // shipped defaults (gamma, ron on)
        Counts shanten1 = hand({"3p", "4p", "5p", "6p", "7p", "8p", "2s",
                                "3s", "4s", "6s", "7s", "9s", "E", "1m"});
        auto t0 = std::chrono::steady_clock::now();
        auto r = evaluateDiscardsEv(shanten1, zero, ctx(false), defParams, 10);
        auto t1 = std::chrono::steady_clock::now();
        std::cout << "TIME 1-shanten 14 tiles, T=10, all discards: "
                  << elapsedMs(t0, t1) << " ms (top ev " << r.front().ev
                  << ")\n";
        Counts tenpai = hand({"2p", "3p", "4p", "5p", "6p", "7p", "3s",
                              "4s", "5s", "6s", "7s", "9s", "9s", "1m"});
        t0 = std::chrono::steady_clock::now();
        auto r2 = evaluateDiscardsEv(tenpai, zero, ctx(false), defParams, 10);
        t1 = std::chrono::steady_clock::now();
        std::cout << "TIME tenpai 14 tiles, T=10, all discards: "
                  << elapsedMs(t0, t1) << " ms (top ev " << r2.front().ev
                  << ")\n";
    }

    std::cout << "test_ev: " << g_pass << " passed, " << g_fail
              << " failed\n";
    return g_fail == 0 ? 0 : 1;
}
