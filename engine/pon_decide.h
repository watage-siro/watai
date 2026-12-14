#pragma once

#include "defense_select.h"
#include "ev.h"

#include <cmath>
#include <stdexcept>
#include <string>

namespace sanma {

struct PonValue {
    int d = -1;
    double a = 0, l = 0, call = 0;
};

struct PonDecision {
    EvContext pon;
    EvParams params; // common caps already applied for the sensitivity scan
    Counts after{}, exposed{};
    std::vector<int> redChoices, candidates;
    int consumeRed = 0, before = 0, minShantenAfter = 99, turns = 0;
    bool yakuhai = false, filter = false, ok = false, tenpai = false;
    PonValue best;
    double stay = 0, diff = 0;
    double ponMs = -1, passMs = -1, evalMs = 0;
    std::string failure;
    bool wouldPon() const { return ok && diff > 0; }
};

// Precondition: legal pon on a discard already counted in loss.pub.
// loss.ownHand is the closed hand, pass includes all existing melds.
PonDecision decidePonEv(const LossContext& loss, const EvContext& pass,
                        int called, bool red, EvParams params, int turns,
                        bool logCandidates = false, bool evaluateFiltered = false);

int ponTurns(int turns, const Counts& after, const EvContext& pon,
             EvParams& params, int called);
PonValue bestPonDiscard(LossContext loss, const EvContext& pon, const EvParams& params,
                        int turns, int called, std::vector<int>* candidates = nullptr);
double ponLoss(const LossContext& loss, int d);
bool tenpaiAfterDiscard(Counts hand, int d, const EvContext& ctx);
std::vector<DiscardEval> fixedDiscardEvals(const Counts& hand, const EvContext& ctx);
bool fixedNukiGuard(Counts hand, const EvContext& ctx);

template<class Result>
void checkPonEv(const Result& e) {
    if (!std::isfinite(e.ev) || !std::isfinite(e.winProb) ||
        !std::isfinite(e.winProbRon) || !std::isfinite(e.winProbTsumo))
        throw std::runtime_error("nonfinite EV");
}

} // namespace sanma
