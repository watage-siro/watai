#pragma once

#include <ostream>
#include <nlohmann/json.hpp>
#include "ev.h"
#include "sim_types.h"

namespace sim {

namespace detail {
struct Choice {
    int tile = -1;
    double attack = 0, loss = 0;
    double value() const { return attack - loss; }
};
Choice bestAverage(const std::vector<int>& tiles, const std::vector<std::vector<double>>& attacks,
                   const std::vector<double>& weights, const std::vector<double>& losses);
// Pre-win hand, type-only winning tile. One extra han for a situational yaku.
int winPoints(const sanma::LegalState&, int tile, bool tsumo, bool situational);
}

// Owned by sim_run only while logging. No policy action is returned.
struct KanShadow {
    std::ostream& out;
    long ankanOpp = 0, riichiAnkanOpp = 0, kakanOpp = 0;
    long daiminkanOpp = 0, daiminkanRonAvail = 0;
    long shadowOk = 0, shadowFail = 0, wouldAnkan = 0, shapeKept = 0, disagreeSimple = 0;
    double diffSum = 0, diffSqSum = 0, totalMs = 0, maxMs = 0;

    // Turns count once per draw, including unsuccessful evaluations.
    long drawTurnsWithCandidate = 0, ankanTurns = 0, kakanTurns = 0;
    long comparableTurns = 0, priorityTurns = 0;
    // Successful candidates on comparable turns, then the positive subset.
    long comparableAnkanCandidates = 0, comparableKakanCandidates = 0;
    long wouldAnkanComparable = 0, wouldKakanComparable = 0;
    long kakanShadowOk = 0, kakanShadowFail = 0, wouldKakan = 0;
    double kakanDiffSum = 0, kakanDiffSqSum = 0;

    explicit KanShadow(std::ostream& stream) : out(stream) {}
    void draw(const View&, const sanma::EvContext&, const sanma::EvParams&);
    void discard(const View&, int discarder, PhysTile, bool declaration);
    void clearPending() noexcept { pending.clear(); }
    void commit(const Action&);
    void summary(std::ostream&) const;

private:
    long drawId = 0;
    std::vector<nlohmann::json> pending;
};

} // namespace sim
