#pragma once

// Phase 3 simulator players: heuristic (bot v0 rules), EV (bot v1
// rules via engine/ev.h), and a randomized player for fuzzing.

#include <cstdint>
#include <ostream>
#include <random>

#include "defense_select.h"
#include "ev.h"
#include "sim_types.h"

namespace sim {

// Frozen L0 always passes kan and nuki response windows.
class HeuristicPlayer : public Player {
    bool phase5_ = false;
    sanma::DefenseCounters counters_;
public:
    void setPhase5(bool enabled) { phase5_ = enabled; }
    const sanma::DefenseCounters& defenseCounters() const { return counters_; }
    const char* name() const override { return "heuristic"; }
    Action onDraw(const View& v) override;
    Action onDiscard(const View& v, int discarder, PhysTile tile,
                     bool riichiDeclaration) override;
    Action onKan(const View& v, int actor, KanWindow kind,
                 int tileType) override;
    Action onNuki(const View& v, int actor) override;
};

class HeuristicRonWindowPlayer : public HeuristicPlayer {
public:
    const char* name() const override { return "heuristic-ron-window"; }
    Action onKan(const View&, int, KanWindow, int) override;
    Action onNuki(const View&, int) override;
};

struct KanShadow;

struct EvProfile {
    sanma::EvParams params;
    // SIM preset: root shanten >= 3 discards fall back to the
    // heuristic choice instead of running the DP.
    bool bypassHighShanten = false;
    // Defense D1 phase 4 (experimental, default OFF): when on,
    // the normal-discard decision and the riichi decision run
    // through the shared selector / riichi V scan
    // (engine/defense_select.h). When off, onDraw passes
    // through the existing selection unchanged -- no candidate
    // order, RNG, or cache behavior differs.
    bool defense = false;
    // Phase 5 shipped default ON (2026-12-12); --ev-no-phase5 rolls back.
    bool phase5 = true;
    // JSONL defense traces (same schema as the bot) go to this
    // stream when set; counters accumulate regardless.
    bool defenseTrace = false;
    std::ostream* defenseTraceOut = nullptr;
    // Validation mode for the shared selector (addendum 6.3):
    // the impossible loss-increase case aborts instead of only
    // setting a flag. Wired from sim_run --validate.
    bool defenseValidate = false;
    // Optional JSONL timing and workload observations for root EV decisions.
    std::ostream* evLatencyOut = nullptr;
    bool nukiValue = true;
    std::ostream* nukiLogOut = nullptr;
    bool pon = false;
    std::ostream* ponLogOut = nullptr;
    bool ponCensus = false;
    std::ostream* ponCensusOut = nullptr;
    KanShadow* kanShadow = nullptr;
    bool ronWindows = false;
};

struct PonCensusCounters {
    long opportunities = 0, filterPass = 0, evalOk = 0, evalFail = 0;
    long ponTenpai = 0, wouldPon = 0, wouldPonTenpai = 0;
    long responses = 0, executed = 0, executedTenpai = 0, redCandidates = 0;
    long kakanOpportunities = 0, daiminkanOpportunities = 0;
    long sensitivityAttempts = 0;
    double totalMs = 0, evalMs = 0, ponMs = 0, passMs = 0, maxMs = 0;
    double sensitivityMs = 0, auxMs = 0;
};

EvProfile evLiveProfile(); // shipped bot v1 defaults
EvProfile evSimProfile();  // tier caps 8/5 + high-shanten bypass

// EV horizon for a draw decision: how many of the acting player's
// own draws remain, derived from View::drawable (live-wall tiles
// left after this draw). Exposed for the regression test in
// tests/test_sim_engine.cpp (group S).
int evTurnsAhead(const View& v);

class EvPlayer : public Player {
public:
    explicit EvPlayer(EvProfile profile) : profile_(std::move(profile)) {}
    const char* name() const override {
        return profile_.bypassHighShanten ? "ev-sim" : "ev-live";
    }
    Action onDraw(const View& v) override;
    Action onDiscard(const View& v, int discarder, PhysTile tile,
                     bool riichiDeclaration) override;
    Action onKan(const View& v, int actor, KanWindow kind,
                 int tileType) override;
    Action onNuki(const View& v, int actor) override;

    // Defense counters accumulated over this player's decisions
    // (meaningful only when the profile has defense on).
    const sanma::DefenseCounters& defenseCounters() const {
        return defCounters_;
    }

    const PonCensusCounters& ponCensusCounters() const { return census_; }

private:
    Action onDrawInner(const View&);
    Action onDiscardInner(const View&, int, PhysTile);
    PonCensusCounters census_;
    int pendingDiscard_ = -1;
    bool pendingTenpai_ = false; // valid only with pendingDiscard_
    bool decidePon(const View&, int discarder, PhysTile);
    EvProfile profile_;
    sanma::DefenseCounters defCounters_;
    long phase5OnlyIndex_ = -1;
    long defDecisionIndex_ = 0;
    uint64_t evLatencyIndex_ = 0;
};

class RandomPlayer : public Player {
public:
    explicit RandomPlayer(uint64_t seed) : rng_(seed) {}
    const char* name() const override { return "random"; }
    Action onDraw(const View& v) override;
    Action onDiscard(const View& v, int discarder, PhysTile tile,
                     bool riichiDeclaration) override;
    Action onKan(const View& v, int actor, KanWindow kind,
                 int tileType) override;
    Action onNuki(const View& v, int actor) override;

private:
    std::mt19937_64 rng_;
    bool chance(double p);
    int pick(const std::vector<int>& xs);
};

} // namespace sim
