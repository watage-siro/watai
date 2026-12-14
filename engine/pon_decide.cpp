#include "pon_decide.h"

#include <algorithm>
#include <chrono>

namespace sanma {

std::vector<DiscardEval> fixedDiscardEvals(const Counts& hand, const EvContext& ctx) {
    std::vector<DiscardEval> out;
    Counts w = hand;
    for (int d = 0; d < kTileTypes; ++d) if (w[d]) {
        --w[d];
        out.push_back({d, evShanten(w, ctx), evUkeireTotal(w, ctx)});
        ++w[d];
    }
    return out;
}

bool fixedNukiGuard(Counts hand, const EvContext& ctx) {
    const int before = evShanten(hand, ctx);
    --hand[kNorth];
    return evShanten(hand, ctx) <= before;
}

double ponLoss(const LossContext& loss, int d) {
    auto r = evaluateDiscardRisk(loss, d);
    if (!r.valid || !std::isfinite(r.L)) throw std::runtime_error("invalid L");
    return r.L;
}

bool tenpaiAfterDiscard(Counts hand, int d, const EvContext& ctx) {
    --hand.at(d);
    return evShanten(hand, ctx) == 0;
}

int ponTurns(int turns, const Counts& after, const EvContext& pon,
             EvParams& p, int called) {
    const int common = commonRootTurns(after, pon, turns, p, called);
    // Apply both caps just once, before evaluating either branch.
    p.tierCapsEnabled = p.commonTurnCapEnabled = false;
    return common >= 0 ? common : turns;
}

PonValue bestPonDiscard(LossContext loss, const EvContext& pon, const EvParams& p,
                        int turns, int called, std::vector<int>* candidates) {
    int nuki = 0;
    for (const auto& seat : loss.info->seats) nuki += seat.nukiCount;
    loss.doraBand = publicDoraBand(loss.pub, pon.doraIndicators, nuki);
    PonValue b;
    bool invalid = false;
    auto ds = evaluateDiscardsEv(loss.ownHand, loss.pub, pon, p, turns, nullptr, nullptr, &invalid);
    if (invalid) throw std::runtime_error("invalid pon root");
    for (const auto& e : ds) {
        if (e.tile == called) continue;
        if (candidates) candidates->push_back(e.tile);
        checkPonEv(e);
        const double l = ponLoss(loss, e.tile);
        if (!std::isfinite(e.ev - l)) throw std::runtime_error("nonfinite pon");
        if (b.d < 0 || e.ev - l > b.call)
            b = {e.tile, e.ev, l, e.ev - l};
    }
    if (b.d < 0) throw std::runtime_error("no discard");
    return b;
}

PonDecision decidePonEv(const LossContext& loss, const EvContext& pass,
                        int t, bool red, EvParams p, int horizon, bool logCandidates, bool evaluateFiltered) {
    using Clock = std::chrono::steady_clock;
    auto ms = [](Clock::time_point t) {
        return std::chrono::duration<double, std::milli>(Clock::now() - t).count();
    };
    PonDecision result;
    const Counts& hand = loss.ownHand;
    auto& pon = result.pon;
    pon = pass;
    pon.melds.push_back({MeldKind::Pon, {t, t, t}});
    pon.redFives += red;
    // Approximate release on changed waits. The engine's retainPonWaits
    // preserves missed tiles still waited on, but View lacks that set.
    pon.furiten = false;
    auto& after = result.after;
    auto& exposed = result.exposed;
    after = hand;
    exposed = loss.pub;
    after[t] -= 2;
    exposed[t] += 2; // called tile already in river
    const int reds = pass.closedReds[t];
    // Kuikae forbids discarding t immediately. Consumption thus changes
    // neither A (same total reds) nor L (type only) for any legal discard.
    // Future red discards are outside the DP approximation.
    auto& choices = result.redChoices;
    for (int r = std::max(0, 2 - hand[t] + reds); r <= std::min(2, reds); ++r)
        choices.push_back(r);
    // doPon takes plain copies first. Action has no consumption field.
    if (choices.empty()) throw std::invalid_argument("no pon consumption");
    result.consumeRed = choices.front();
    pon.closedReds[t] -= result.consumeRed;
    result.before = evShanten(hand, pass);
    int bestSh = 99;
    for (int d = 0; d < kTileTypes; ++d) {
        if (d == t || !after[d]) continue;
        --after[d];
        bestSh = std::min(bestSh, evShanten(after, pon));
        ++after[d];
    }
    const bool yakuhai = t >= 31 || t == pass.seatWind || t == pass.roundWind;
    result.filter = bestSh <= 1 || yakuhai;
    result.minShantenAfter = bestSh;
    result.yakuhai = yakuhai;
    if (!result.filter && !evaluateFiltered) return result; // Shadow may price all legal calls.

    const auto start = Clock::now();
    try {
        result.turns = ponTurns(horizon, after, pon, p, t);
        result.params = p;
        auto branch = loss;
        branch.pub = exposed;
        branch.ownHand = after;
        auto phase = Clock::now();
        result.best = bestPonDiscard(branch, pon, p, result.turns, t,
                                     logCandidates ? &result.candidates : nullptr);
        result.ponMs = ms(phase);
        phase = Clock::now();
        const auto passValue = evaluateHand(hand, loss.pub, pass, p, result.turns);
        result.passMs = ms(phase);
        checkPonEv(passValue);
        result.stay = passValue.ev;
        result.diff = result.best.call - result.stay; // raw points, full L, zero margin
        if (!std::isfinite(result.diff)) throw std::runtime_error("nonfinite diff");
        result.tenpai = tenpaiAfterDiscard(after, result.best.d, pon);
        result.ok = true;
    } catch (const std::exception& e) {
        result.failure = e.what();
    }
    result.evalMs = ms(start);
    return result;
}

} // namespace sanma
