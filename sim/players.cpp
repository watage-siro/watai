#include "players.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <numeric>
#include <stdexcept>
#include <nlohmann/json.hpp>

#include "legal.h"
#include "nuki_value.h"
#include <iomanip>
#include <sstream>
#include "score.h"
#include "shanten.h"

namespace sim {
namespace {

using namespace sanma;

bool legalRonDiscard(const View& v, PhysTile tile) {
    return isLegal(legalStateFor(v),
                   {DecisionWindow::DiscardResponse, tile.type, tile.red},
                   {LegalActionKind::Ron});
}

// Score context for player-side win *detection* (the engine re-scores
// authoritatively for payments). Ura indicators are not exposed to
// players; they never affect whether a hand has a yaku.
ScoreContext playerScoreCtx(const View& v, bool tsumo, int winReds) {
    ScoreContext c;
    c.seatWind = v.seatWind();
    c.roundWind = v.roundWind;
    c.tsumo = tsumo;
    c.riichi = v.riichi[v.self] ? (v.dblRiichi[v.self] ? 2 : 1) : 0;
    c.doraIndicators = v.doraIndicators;
    c.nukidora = v.nuki[v.self];
    c.redFives = redsOf(v.hand) + redsOfMelds(v.melds[v.self]) + winReds;
    return c;
}

// Tsumo win on the drawn tile, scoreHand-confirmed (mirrors the
// mjai bot's checkTsumoHora, including tenhou/chiihou on a clean
// first draw). This is the declaration policy, not the API legality
// check: it skips open-hand wins with rinshan or haitei as the sole yaku.
bool tsumoWin(const View& v) {
    if (!v.hasDrawn) return false;
    const Counts c = countsOf(v.hand);
    if (static_cast<int>(v.hand.size()) % 3 != 2 || shantenFast(c) != -1)
        return false;
    Counts closed = c;
    closed[v.drawn.type]--;
    ScoreContext ctx = playerScoreCtx(v, true, 0);
    if (v.liveDraws == 1 && v.callsMade == 0) {
        ctx.tenhou = (v.self == v.dealer);
        ctx.chiihou = (v.self != v.dealer);
    }
    ScoreResult r = scoreHand(closed, toScoreMelds(v.melds[v.self]),
                              v.drawn.type, ctx);
    return r.win;
}

Action discardAction(int type, bool red) {
    Action a;
    a.type = ActType::Discard;
    a.tileType = type;
    a.discardRed = red;
    return a;
}

Action tsumogiriAction(const View& v) {
    return discardAction(v.drawn.type, v.drawn.red);
}

// ------------------------------------------------------------------
// HeuristicPlayer (bot v0 rules; riichi rule per the Phase 3 spec)
// ------------------------------------------------------------------

// Fast mirrors of shanten.cpp's evaluateDiscards / bestDiscard /
// bestDiscardRanked on top of shantenFastGated (results verified
// identical on 420k random hands; the public versions run the slow
// DFS shanten and are far too slow for per-draw simulator use). The
// tie-break logic itself is shared: both sides funnel into
// sanma::pickDiscardFromEvals, so only the (shanten, ukeire) numbers
// can differ -- and those are what the equivalence check covers.
// The mirrors use the GATED shanten, exactly like the public
// decision helpers (shantenGated): with the chiitoi gate closed,
// pair completions do not count as improvements here either.
int fastUkeireTotal(const Counts& c, const EvContext* fixed = nullptr) {
    if (fixed) return evUkeireTotal(c, *fixed);
    const int base = shantenFastGated(c);
    int total = 0;
    Counts w = c;
    for (int t = 0; t < kTileTypes; ++t) {
        // Phantom manzu middles are not in the sanma wall: never
        // ukeire (mirrors shanten.cpp's ukeire; audit 2026-12-08,
        // P1-5).
        if (w[t] >= 4 || isSanmaPhantom(t)) continue;
        w[t]++;
        if (shantenFastGated(w) < base) total += 4 - c[t];
        w[t]--;
    }
    return total;
}

std::vector<DiscardEval> fastEvaluateDiscards(const Counts& c, const EvContext* fixed = nullptr) {
    std::vector<DiscardEval> out;
    Counts w = c;
    for (int i = 0; i < kTileTypes; ++i) {
        if (w[i] == 0) continue;
        w[i]--;
        out.push_back({i, fixed ? evShanten(w, *fixed) : shantenFastGated(w),
                       fastUkeireTotal(w, fixed)});
        w[i]++;
    }
    return out;
}

// Context-free mirror of bestDiscard, kept for the engine<->mirror
// equivalence check (the players themselves always have context and
// use the ranked form below).
[[maybe_unused]] int fastBestDiscard(const Counts& c) {
    return pickDiscardFromEvals(fastEvaluateDiscards(c), -1, -1, {}, {});
}

int fastBestDiscardRanked(const Counts& c, int seatWind, int roundWind,
                          const std::vector<int>& doraTypes,
                          const std::vector<int>& protectedTypes) {
    return pickDiscardFromEvals(fastEvaluateDiscards(c), seatWind, roundWind,
                                doraTypes, protectedTypes);
}

Action heuristicDiscard(const View& v) {
    // Value-aware tie-break with full context: dora types from the
    // revealed indicators, plus a 5-type whose only copy in hand is
    // the red five (discarding that type would throw the red one;
    // with a plain copy present the engine throws the plain one).
    std::vector<int> doraTypes;
    for (int ind : v.doraIndicators)
        doraTypes.push_back(doraFromIndicator(ind));
    std::vector<int> protectedTypes;
    for (int t : {4, 13, 22}) { // 5m / 5p / 5s
        int red = 0, plain = 0;
        for (const auto& pt : v.hand)
            if (pt.type == t) (pt.red ? red : plain)++;
        if (red > 0 && plain == 0) protectedTypes.push_back(t);
    }
    return discardAction(fastBestDiscardRanked(countsOf(v.hand), v.seatWind(),
                                               v.roundWind, doraTypes,
                                               protectedTypes),
                         false);
}

// Discard on the post-pon decision: the same ranked choice as
// heuristicDiscard (same dora / red-five context) but with the
// ponned tile type removed from the candidates -- kuikae is illegal
// there and the engine would substitute a fallback discard for it.
Action postPonDiscard(const View& v, const EvContext* fixed = nullptr) {
    if (!fixed && v.ponCalledType < 0) return heuristicDiscard(v);
    std::vector<int> doraTypes;
    for (int ind : v.doraIndicators)
        doraTypes.push_back(doraFromIndicator(ind));
    std::vector<int> protectedTypes;
    for (int t : {4, 13, 22}) { // 5m / 5p / 5s
        int red = 0, plain = 0;
        for (const auto& pt : v.hand)
            if (pt.type == t) (pt.red ? red : plain)++;
        if (red > 0 && plain == 0) protectedTypes.push_back(t);
    }
    const LegalState state = legalStateFor(v);
    std::vector<DiscardEval> evals;
    for (const auto& e : fastEvaluateDiscards(state.hand, fixed))
        if (isLegal(state, {DecisionWindow::Draw},
                    {LegalActionKind::Discard, e.tile}))
            evals.push_back(e);
    if (evals.empty()) return heuristicDiscard(v);
    return discardAction(pickDiscardFromEvals(evals, v.seatWind(),
                                              v.roundWind, doraTypes,
                                              protectedTypes),
                         false);
}

} // namespace

static bool policyTsumo(const View& v, bool phase5) {
    // tsumoWin's closed-hand prefilter expects four sets. After a
    // riichi ankan, use the API's fixed-meld shape and scoring.
    if (phase5 && v.riichi[v.self] && v.hasMelds())
        return isLegal(legalStateFor(v), {DecisionWindow::Draw}, {LegalActionKind::Tsumo});
    return tsumoWin(v);
}

static Action riichiDraw(const View& v, bool phase5, DefenseCounters& dc) {
    if (!phase5) return tsumogiriAction(v);
    const LegalState state = legalStateFor(v); // kansBy counts kan melds only
    if (v.drawn.type == kNorth &&
        isLegal(state, {DecisionWindow::Draw}, {LegalActionKind::Nuki})) {
        ++dc.riichiNuki;
        return {ActType::Nuki};
    }
    if (isLegal(state, {DecisionWindow::Draw}, {LegalActionKind::Ankan, v.drawn.type})) {
        ++dc.riichiAnkan;
        if (std::accumulate(state.kansBy.begin(), state.kansBy.end(), 0) == 3 &&
            state.kansBy[v.self] < 3) ++dc.riichiAnkanSuukaikan;
        return {ActType::Ankan, v.drawn.type};
    }
    return tsumogiriAction(v);
}

Action HeuristicRonWindowPlayer::onKan(const View& v, int, KanWindow kind, int tile) {
    const KanKind kan = kind == KanWindow::Ankan ? KanKind::Ankan : KanKind::Kakan;
    if (isLegal(legalStateFor(v), {DecisionWindow::KanResponse, tile, false, false, kan},
                {LegalActionKind::Ron})) return {ActType::Ron};
    return {};
}

Action HeuristicRonWindowPlayer::onNuki(const View& v, int) {
    if (isLegal(legalStateFor(v), {DecisionWindow::NukiResponse, kNorth},
                {LegalActionKind::Ron})) return {ActType::Ron};
    return {};
}

Action HeuristicPlayer::onDraw(const View& v) {
    if (!v.hasDrawn) return postPonDiscard(v); // after a pon (never: we pass)
    if (policyTsumo(v, phase5_)) {
        Action a;
        a.type = ActType::Tsumo;
        return a;
    }
    if (v.riichi[v.self]) return riichiDraw(v, phase5_, counters_);
    const Counts c = countsOf(v.hand);
    // The postPonDiscard and riichi returns above guarantee a draw
    // and no riichi here.
    // The policy guard (nukiGuardOkShared) additionally refuses to nuki
    // a North the hand's live route needs.
    if (isLegal(legalStateFor(v), {DecisionWindow::Draw},
                {LegalActionKind::Nuki}) && nukiGuardOkShared(c)) {
        Action a;
        a.type = ActType::Nuki;
        return a;
    }
    // Riichi: tenpai discard where the hand has value (yakuhai pair/
    // triplet or a dora) or a good wait (>= 2 wait types or >= 4
    // winning copies left). Deterministic: best ukeire, then type.
    // Nukidora preserves menzen (ankan-equivalent), so it does not
    // bar riichi and needs no gate here.
    if (v.scores[v.self] >= 1000 && v.drawable >= 3 && v.menzen()) {
        const LegalState state = legalStateFor(v);
        const Counts visible = visibleCounts(v);
        int bestType = -1, bestUkeire = -1;
        for (const auto& e : fastEvaluateDiscards(c)) {
            if (!isLegal(state, {DecisionWindow::Draw},
                         {LegalActionKind::Riichi, e.tile})) continue;
            Counts after = c;
            after[e.tile]--;
            const auto waits = shapeWaits(after, 0);
            int copiesLeft = 0;
            for (int t : waits) copiesLeft += 4 - after[t] - visible[t];
            int valueTiles = 0; // dora + reds in the hand after discard
            for (int ind : v.doraIndicators) valueTiles += after[doraFromIndicator(ind)];
            {
                // Reds kept after discarding e.tile (the engine throws
                // a non-red copy when one exists).
                int nonRed = 0, red = 0;
                for (const auto& t : v.hand)
                    if (t.type == e.tile) (t.red ? red : nonRed)++;
                valueTiles += redsOf(v.hand) - ((nonRed == 0 && red > 0) ? 1 : 0);
            }
            valueTiles += v.nuki[v.self];
            bool yakuhai = false;
            for (int t = 31; t <= 33; ++t)
                if (after[t] >= 2) yakuhai = true;
            if (after[v.seatWind()] >= 2 || after[v.roundWind] >= 2)
                yakuhai = true;
            const bool goodWait = waits.size() >= 2 || copiesLeft >= 4;
            if ((yakuhai || valueTiles >= 1 || goodWait) &&
                e.ukeire > bestUkeire) {
                bestUkeire = e.ukeire;
                bestType = e.tile;
            }
        }
        if (bestType >= 0) {
            Action a;
            a.type = ActType::Riichi;
            a.tileType = bestType;
            return a;
        }
    }
    return heuristicDiscard(v);
}

Action HeuristicPlayer::onDiscard(const View& v, int, PhysTile tile, bool) {
    Action a;
    if (legalRonDiscard(v, tile)) a.type = ActType::Ron;
    return a;
}

Action HeuristicPlayer::onKan(const View&, int, KanWindow, int) {
    return Action{};
}

Action HeuristicPlayer::onNuki(const View&, int) { return Action{}; }

// ------------------------------------------------------------------
// EvPlayer (bot v1 rules via engine/ev.h)
// ------------------------------------------------------------------

EvProfile evLiveProfile() {
    EvProfile p;
    p.params = EvParams{};
    p.bypassHighShanten = false;
    return p;
}

EvProfile evSimProfile() {
    EvProfile p;
    p.params = EvParams{};
    p.params.tierCapShanten1 = 8;
    p.params.tierCapShanten2 = 5;
    p.bypassHighShanten = true;
    return p;
}

namespace {

const char* latencyActionName(ActType type) {
    switch (type) {
        case ActType::None: return "none";
        case ActType::Discard: return "dahai";
        case ActType::Riichi: return "reach";
        case ActType::Tsumo: return "tsumo";
        case ActType::Ron: return "ron";
        case ActType::Pon: return "pon";
        case ActType::Daiminkan: return "daiminkan";
        case ActType::Ankan: return "ankan";
        case ActType::Kakan: return "kakan";
        case ActType::Nuki: return "nuki";
        case ActType::Kyushu: return "kyushu";
        case ActType::Pass: return "pass";
    }
    return "unknown";
}

EvContext makeEvCtx(const View& v, bool fixed = false) {
    EvContext c;
    c.seatWind = v.seatWind();
    c.roundWind = v.roundWind;
    c.doraIndicators = v.doraIndicators;
    c.nukidora = v.nuki[v.self];
    c.redFives = redsOf(v.hand) + redsOfMelds(v.melds[v.self]);
    c.furiten = v.selfTempFuriten || v.selfRiichiFuriten;
    c.ownDiscards = v.discardCounts[v.self];
    c.opponentPressure = false;
    for (int p = 0; p < 3; ++p)
        // A declared riichi pressures even inside its ron
        // window, where v.riichi (accepted) is not raised yet
        // (P1-01): the declaration itself is public.
        if (p != v.self && (v.riichi[p] || v.riichiDeclTile[p] >= 0 ||
                            v.melds[p].size() >= 2))
            c.opponentPressure = true;
    c.junme = v.ownDraws;
    if (fixed) {
        c.melds = toScoreMelds(v.melds[v.self]);
        for (auto x : v.hand) if (x.red) ++c.closedReds[x.type];
    }
    return c;
}

void logNuki(std::ostream& out, const View& v, const Counts& hand,
             const NukiContext& ctx, NukiGuardClass cls, bool threat,
             bool target, bool selected, bool computed, double delta, double ms) {
    const auto info = publicInfoOf(v);
    int totalNuki = 0;
    for (const auto& seat : info.seats) totalNuki += seat.nukiCount;
    const LossContext loss{&info, v.self, v.dealer, ctx.visible, hand, v.drawable,
                           v.honba, publicDoraBand(ctx.visible, ctx.doraIndicators, totalNuki)};
    const auto risk = evaluateDiscardRisk(loss, kNorth);
    double nonSafe = 0;
    bool safe = true;
    std::ostringstream line;
    line << std::boolalpha << std::setprecision(17) << "{\"threatSeats\":[";
    bool first = true;
    for (int p = 0; p < 3; ++p) {
        if (p == v.self) continue;
        if (!risk.opp[p].exactlySafe) nonSafe += risk.opp[p].L;
        if (!defenseThreat(info.seats[p])) continue;
        if (!first) line << ',';
        first = false;
        line << p;
        safe &= risk.opp[p].exactlySafe;
    }
    const char* name = cls == NukiGuardClass::Pass ? "pass" :
                       cls == NukiGuardClass::KokushiReject ? "kokushi" : "structural";
    line << "],\"seat\":" << v.self << ",\"dealer\":" << v.dealer
         << ",\"junme\":" << ctx.junme << ",\"drawable\":" << ctx.drawable
         << ",\"northCount\":" << hand[kNorth] << ",\"guardClass\":\"" << name
         << "\",\"target\":" << target << ",\"deltaHat\":";
    if (computed) line << delta;
    else line << "null";
    line << ",\"threshold\":" << kNukiValueModel.threshold
         << ",\"selectedNuki\":" << selected << ",\"threat\":" << threat
         << ",\"g0\":" << selected << ",\"g0Pass\":" << selected
         << ",\"g1Pass\":" << (risk.valid && safe && risk.L <= 50)
         << ",\"g2Pass\":" << (risk.valid && nonSafe <= 50)
         << ",\"declLossTotal\":" << (risk.valid ? risk.L : -1)
         << ",\"declLossNonSafe\":" << (risk.valid ? nonSafe : -1)
         << ",\"exactlySafeThreats\":" << safe << ",\"nukiMs\":" << ms << '}';
    out << line.str() << '\n';
}

bool chooseNukiEv(const View& v, const Counts& hand, const EvProfile& profile) {
    NukiGuardClass cls;
    if (profile.pon && !v.melds[v.self].empty()) {
        // Fixed sets rule out kokushi. The value estimator below is
        // closed-only, so the structural guard alone decides here.
        const auto ctx = makeEvCtx(v, true);
        Counts after = hand;
        --after[kNorth];
        cls = evShanten(after, ctx) <= evShanten(hand, ctx)
                  ? NukiGuardClass::Pass : NukiGuardClass::StructuralReject;
    } else {
        cls = classifyNukiGuard(hand);
    }
    bool selected = cls == NukiGuardClass::Pass;
    if (!profile.nukiLogOut && (!profile.nukiValue || selected)) return selected;

    const auto ev = makeEvCtx(v);
    const NukiContext ctx{visibleCounts(v), ev.doraIndicators, ev.nukidora,
                          ev.redFives, ev.seatWind, ev.roundWind, ev.junme,
                          v.drawable, v.self == v.dealer};
    const bool target = v.melds[v.self].empty() &&
                        nukiValuePolicyApplies(hand, ctx, ev.opponentPressure);
    const bool computed = profile.nukiValue && target;
    double delta = 0, ms = 0;
    if (computed) {
        const auto start = std::chrono::steady_clock::now();
        delta = estimateNukiDelta(computeNukiFeatures(hand, ctx));
        ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - start).count();
        selected = nukiValueSelects(delta);
    }
    if (profile.nukiLogOut)
        logNuki(*profile.nukiLogOut, v, hand, ctx, cls, ev.opponentPressure,
                target, selected, computed, delta, ms);
    return selected;
}

std::vector<int> handTypes(const View& v) {
    const Counts c = countsOf(v.hand);
    std::vector<int> types;
    for (int t = 0; t < kTileTypes; ++t)
        if (c[t] > 0) types.push_back(t);
    return types;
}

// EvPlayer's heuristic fallback (SIM high-shanten bypass and the
// evaluator-failure fallback), with the root kokushi entry screen
// applied (ev.h): when the ranked pick would leave a kokushi-led
// weak hand, re-rank the unblocked discards with the same context
// and tie-breaks. HeuristicPlayer keeps the unscreened
// heuristicDiscard -- it is the fixed L1 environment and must not
// change with the EV seat's policies.
Action evHeuristicDiscard(const View& v, const EvContext* fixed) {
    const Action a = fixed ? Action{} : heuristicDiscard(v);
    const Counts c = countsOf(v.hand);
    if (!fixed) {
        Counts after = c;
        after[a.tileType]--;
        if (!kokushiRootScreenBlocks(after)) return a;
    }
    std::vector<int> doraTypes;
    for (int ind : v.doraIndicators)
        doraTypes.push_back(doraFromIndicator(ind));
    std::vector<int> protectedTypes;
    for (int t : {4, 13, 22}) { // 5m / 5p / 5s
        int red = 0, plain = 0;
        for (const auto& pt : v.hand)
            if (pt.type == t) (pt.red ? red : plain)++;
        if (red > 0 && plain == 0) protectedTypes.push_back(t);
    }
    std::vector<DiscardEval> evals;
    for (const auto& e : fastEvaluateDiscards(c, fixed)) {
        Counts af = c;
        af[e.tile]--;
        if (fixed || !kokushiRootScreenBlocks(af)) evals.push_back(e);
    }
    if (evals.empty()) return a;
    return discardAction(pickDiscardFromEvals(evals, v.seatWind(),
                                              v.roundWind, doraTypes,
                                              protectedTypes),
                         false);
}

} // namespace

int evTurnsAhead(const View& v) {
    // Own draws remaining after this discard: two opponent draws
    // intervene between own draws, so own draws sit at positions
    // 3, 6, 9, ... of the remaining wall -- exactly drawable / 3
    // (floor). The old ceiling form (drawable + 2) / 3 overcounted
    // by one whenever drawable % 3 != 0, worst at the endgame
    // (drawable 4-5 claimed 2 own draws where only 1 exists;
    // bug 7 / GPT P1-7). The [1, 12] clamp is a documented
    // approximation, not part of the conversion: the DP memo key
    // requires turns >= 1 (at drawable <= 2 the true count is 0),
    // and 12 caps the DP horizon.
    const int t = v.drawable / 3;
    return std::max(1, std::min(12, t));
}

namespace {
double ponLoss(const View& v, const PublicInfo& info, const Counts& visible,
               const Counts& closed, int d) {
    const int nuki = std::accumulate(v.nuki.begin(), v.nuki.end(), 0);
    LossContext l{&info, v.self, v.dealer, visible, closed, v.drawable, v.honba,
                  publicDoraBand(visible, v.doraIndicators, nuki)};
    auto r = evaluateDiscardRisk(l, d);
    if (!r.valid || !std::isfinite(r.L)) throw std::runtime_error("invalid L");
    return r.L;
}

template<class Result>
void checkPonEv(const Result& e) {
    if (!std::isfinite(e.ev) || !std::isfinite(e.winProb) ||
        !std::isfinite(e.winProbRon) || !std::isfinite(e.winProbTsumo))
        throw std::runtime_error("nonfinite EV");
}

bool tenpaiAfterDiscard(Counts hand, int d, const EvContext& ctx) {
    --hand.at(d);
    return evShanten(hand, ctx) == 0;
}

struct PonValue {
    int d = -1;
    double a = 0, l = 0, call = 0;
};

int ponTurns(const View& v, const Counts& after, const EvContext& pon,
             EvParams& p, int called) {
    const int turns = evTurnsAhead(v);
    const int common = commonRootTurns(after, pon, turns, p, called);
    // Apply both caps just once, before evaluating either branch.
    p.tierCapsEnabled = p.commonTurnCapEnabled = false;
    return common >= 0 ? common : turns;
}

PonValue bestPonDiscard(const View& v, const PublicInfo& info, const Counts& after,
                        const Counts& exposed, const EvContext& pon,
                        const EvParams& p, int turns, int called,
                        std::vector<int>* candidates = nullptr) {
    PonValue b;
    bool invalid = false;
    auto ds = evaluateDiscardsEv(after, exposed, pon, p, turns, nullptr, nullptr, &invalid);
    if (invalid) throw std::runtime_error("invalid pon root");
    for (const auto& e : ds) {
        if (e.tile == called) continue;
        if (candidates) candidates->push_back(e.tile);
        checkPonEv(e);
        const double l = ponLoss(v, info, exposed, after, e.tile);
        if (!std::isfinite(e.ev - l)) throw std::runtime_error("nonfinite pon");
        if (b.d < 0 || e.ev - l > b.call)
            b = {e.tile, e.ev, l, e.ev - l};
    }
    if (b.d < 0) throw std::runtime_error("no discard");
    return b;
}
} // namespace

Action EvPlayer::onDraw(const View& v) {
    const int pending = pendingDiscard_;
    pendingDiscard_ = -1;
    if (!v.hasDrawn) {
        if (!profile_.pon) return postPonDiscard(v);
        // Only this callback confirms the pon survived ron / abort priority.
        ++census_.executed;
        const auto state = legalStateFor(v);
        if (pending >= 0 && isLegal(state, {DecisionWindow::Draw},
                                    {LegalActionKind::Discard, pending})) {
            census_.executedTenpai += pendingTenpai_;
            return discardAction(pending, false);
        }
        const auto ctx = makeEvCtx(v, true);
        Action discard;
        try {
            auto p = profile_.params;
            const int turns = ponTurns(v, state.hand, ctx, p, v.ponCalledType);
            auto best = bestPonDiscard(v, publicInfoOf(v), state.hand, visibleCounts(v),
                                       ctx, p, turns, v.ponCalledType);
            discard = discardAction(best.d, false);
        } catch (const std::exception&) {
            discard = postPonDiscard(v, &ctx);
        }
        census_.executedTenpai += tenpaiAfterDiscard(state.hand, discard.tileType, ctx);
        return discard;
    }
    const bool open = profile_.pon && !v.melds[v.self].empty();
    if ((profile_.pon || profile_.ponCensus) && !v.melds[v.self].empty()) {
        const auto state = legalStateFor(v);
        for (const auto& m : state.melds)
            if (m.kind == MeldKind::Pon && isLegal(state, {DecisionWindow::Draw},
                    {LegalActionKind::Kakan, m.tiles.front()}))
                ++census_.kakanOpportunities;
    }
    if (open ? isLegal(legalStateFor(v), {DecisionWindow::Draw}, {LegalActionKind::Tsumo})
             : policyTsumo(v, profile_.phase5)) {
        Action a;
        a.type = ActType::Tsumo;
        return a;
    }
    const Counts c0 = countsOf(v.hand);
    // The legal API allows kyushu kyuhai with at least 9 yaochu kinds
    // on the first draw before any calls. The policy requires exactly
    // 9 kinds and no competing route within 5 shanten.
    // Declared before the nuki decision: nukidora is a call and
    // would void the abort.
    if (isLegal(legalStateFor(v), {DecisionWindow::Draw},
                {LegalActionKind::Kyushu}) && kyushuKyuhaiPolicy(c0)) {
        Action a;
        a.type = ActType::Kyushu;
        return a;
    }
    const bool defOn = profile_.defense;
    if (v.riichi[v.self]) {
        const Action a = riichiDraw(v, profile_.phase5, defCounters_);
        if (defOn && a.type == ActType::Discard) ++defCounters_.tsumogiriDecisions;
        return a;
    }
    const Counts c = c0;
    // The postPonDiscard and riichi returns above guarantee a draw
    // and no riichi here.
    if (isLegal(legalStateFor(v), {DecisionWindow::Draw},
                {LegalActionKind::Nuki}) && chooseNukiEv(v, c, profile_)) {
        if (defOn) ++defCounters_.nukiDecisions; // counted only (phase 5)
        Action a;
        a.type = ActType::Nuki;
        return a;
    }
    const EvContext ectx = makeEvCtx(v, profile_.pon);
    const EvContext* fixed = open ? &ectx : nullptr;
    auto lossContext = [&](const PublicInfo& info, const Counts& visible) {
        int totalNuki = 0;
        for (int p = 0; p < 3; ++p) totalNuki += info.seats[p].nukiCount;
        LossContext lctx;
        lctx.info = &info;
        lctx.self = v.self;
        lctx.dealer = v.dealer;
        lctx.pub = visible;
        lctx.ownHand = c;
        lctx.remainingDraws = v.drawable;
        lctx.honba = v.honba;
        lctx.doraBand = publicDoraBand(visible, v.doraIndicators, totalNuki);
        return lctx;
    };
    auto phase5Pick = [&]() {
        const auto info = publicInfoOf(v);
        const auto state = legalStateFor(v);
        std::vector<int> dora, protectedTypes;
        for (int ind : v.doraIndicators) dora.push_back(doraFromIndicator(ind));
        for (const auto& t : v.hand)
            if (t.red && c[t.type] == 1) protectedTypes.push_back(t.type);
        auto ranked = phase5Rank(fastEvaluateDiscards(c, fixed), v.seatWind(), v.roundWind,
                                 dora, protectedTypes);
        std::vector<Phase5Candidate> legal;
        for (auto candidate : ranked) {
            if (!isLegal(state, {DecisionWindow::Draw},
                         {LegalActionKind::Discard, candidate.tile})) continue;
            Counts after = c;
            --after[candidate.tile];
            candidate.kokushiBlocked = !open && kokushiRootScreenBlocks(after);
            legal.push_back(candidate);
        }
        return selectPhase5Fallback(lossContext(info, visibleCounts(v)), legal,
                                    evHeuristicDiscard(v, fixed).tileType, true);
    };
    auto logPhase5 = [&](Phase5Path path, const Phase5Result& result,
                         bool paired, int oldFront = -1) {
        defCounters_.addPhase5Fallback(path, result);
        // Standalone records never consume phase-4 decision numbers.
        const long index = paired ? defDecisionIndex_ : phase5OnlyIndex_--;
        if (profile_.defenseTrace && profile_.defenseTraceOut)
            *profile_.defenseTraceOut << phase5TraceJson({"sim", index, v.self},
                path, result, oldFront) << '\n';
    };
    auto fallback = [&](Phase5Path path, bool paired) {
        if (!defOn || !profile_.phase5) return evHeuristicDiscard(v, fixed);
        const auto result = phase5Pick();
        logPhase5(path, result, paired);
        return discardAction(result.selectedTile, false);
    };
    if (profile_.bypassHighShanten && evShanten(c, ectx) >= 3) {
        if (defOn) ++defCounters_.bypassHighShanten; // counted only
        return fallback(Phase5Path::SimHighShanten, false);
    }
    const int turns = evTurnsAhead(v);
    const EvParams& params = profile_.params;
    const Counts visible = visibleCounts(v);
    using Clock = std::chrono::steady_clock;
    using Milliseconds = std::chrono::duration<double, std::milli>;
    std::ostream* const latencyOut = profile_.evLatencyOut;
    EvStats rootStats;
    EvStats riichiStats;
    Clock::duration riichiTime{};
    int riichiEvals = 0;
    std::vector<DiscardEv> evals;
    std::array<int, kTileTypes> effTurns;
    effTurns.fill(-1);
    // Addendum 6.4 failure channel (delta re-verification of
    // must-fix 2): only the defense-ON path opts in, so the
    // OFF path keeps the evaluator's historical behavior
    // unconditionally.
    bool rootInvalid = false;
    int commonTurns = -1;
    const auto rootStart = latencyOut ? Clock::now() : Clock::time_point{};
    try {
        evals = evaluateDiscardsEv(c, visible, ectx, params, turns,
                                   latencyOut ? &rootStats : nullptr,
                                   (defOn || latencyOut) ? &effTurns : nullptr,
                                   defOn ? &rootInvalid : nullptr,
                                   latencyOut ? &commonTurns : nullptr);
    } catch (const std::exception&) {
        evals.clear();
    }
    const auto rootEnd = latencyOut ? Clock::now() : Clock::time_point{};
    const auto evaluateRiichiHand = [&](const Counts& hand, const Counts& vis,
                                        const EvContext& ctx, int horizon) {
        if (!latencyOut) return evaluateHand(hand, vis, ctx, params, horizon);
        EvStats stats;
        ++riichiEvals;
        const auto start = Clock::now();
        EvResult result;
        try {
            result = evaluateHand(hand, vis, ctx, params, horizon, &stats);
        } catch (...) {
            riichiTime += Clock::now() - start;
            throw;
        }
        riichiTime += Clock::now() - start;
        riichiStats.cacheProbes += stats.cacheProbes;
        riichiStats.cacheInserts += stats.cacheInserts;
        riichiStats.cacheEvictions += stats.cacheEvictions;
        return result;
    };
    const auto recordAction = [&](Action action) {
        if (!latencyOut) return action;
        const auto decisionEnd = Clock::now();

        int candidates = 0;
        int minDiscardShanten = kTileTypes;
        int effTurnsMin = -1;
        int effTurnsMax = -1;
        Counts after = c;
        for (int tile = 0; tile < kTileTypes; ++tile) {
            if (c[tile] == 0) continue;
            ++candidates;
            --after[tile];
            minDiscardShanten = std::min(minDiscardShanten,
                                        evShanten(after, ectx));
            ++after[tile];
            const int effective = effTurns[tile];
            if (effective >= 0) {
                if (effTurnsMin < 0 || effective < effTurnsMin)
                    effTurnsMin = effective;
                effTurnsMax = std::max(effTurnsMax, effective);
            }
        }
        bool oppRiichi = false;
        std::size_t oppMaxMelds = 0;
        for (int p = 0; p < 3; ++p) {
            if (p == v.self) continue;
            oppRiichi = oppRiichi || v.riichi[p] || v.riichiDeclTile[p] >= 0;
            oppMaxMelds = std::max(oppMaxMelds, v.melds[p].size());
        }

        auto& out = *latencyOut;
        out << "{\"idx\":" << evLatencyIndex_++
            << ",\"profile\":\"" << (profile_.bypassHighShanten ? "sim" : "live")
            << "\",\"seat\":" << v.self
            << ",\"dealer\":" << v.dealer
            << ",\"roundWind\":" << v.roundWind
            << ",\"honba\":" << v.honba
            << ",\"junme\":" << v.ownDraws
            << ",\"drawable\":" << v.drawable
            << ",\"rootShanten\":" << evShanten(c, ectx)
            << ",\"minDiscardShanten\":" << minDiscardShanten
            << ",\"candidates\":" << candidates
            << ",\"evals\":" << evals.size()
            << ",\"turns\":" << turns
            << ",\"effTurnsMin\":" << effTurnsMin
            << ",\"effTurnsMax\":" << effTurnsMax
            << ",\"commonTurnCapEnabled\":"
            << (params.commonTurnCapEnabled ? "true" : "false")
            << ",\"commonTurnEnabled\":"
            << (params.commonTurnEnabled ? "true" : "false")
            << ",\"commonTurnCapTriggered\":"
            << (commonRootTurnCapTriggered(minDiscardShanten, turns, params,
                                           commonTurns) ? "true" : "false")
            << ",\"commonTurns\":" << commonTurns
            << ",\"zeroEvCandidates\":"
            << std::count_if(evals.begin(), evals.end(),
                             [](const DiscardEv& e) { return e.ev == 0; })
            << ",\"topEv\":" << (evals.empty() ? 0.0 : evals.front().ev)
            << ",\"rootMs\":" << Milliseconds(rootEnd - rootStart).count()
            << ",\"riichiMs\":" << Milliseconds(riichiTime).count()
            << ",\"decisionMs\":" << Milliseconds(decisionEnd - rootStart).count()
            << ",\"riichiEvals\":" << riichiEvals
            << ",\"dpProbes\":" << rootStats.cacheProbes
            << ",\"dpHits\":" << rootStats.cacheHits
            << ",\"dpInserts\":" << rootStats.cacheInserts
            << ",\"dpEvictions\":" << rootStats.cacheEvictions
            << ",\"dpEntries\":" << rootStats.cacheEntriesUsed
            << ",\"dpCapacity\":" << rootStats.cacheCapacity
            << ",\"riichiDpProbes\":" << riichiStats.cacheProbes
            << ",\"riichiDpInserts\":" << riichiStats.cacheInserts
            << ",\"riichiDpEvictions\":" << riichiStats.cacheEvictions
            << ",\"threat\":" << (ectx.opponentPressure ? "true" : "false")
            << ",\"oppRiichi\":" << (oppRiichi ? "true" : "false")
            << ",\"oppMaxMelds\":" << oppMaxMelds
            << ",\"selfNuki\":" << v.nuki[v.self]
            << ",\"doraIndicators\":" << v.doraIndicators.size()
            << ",\"visibleTotal\":" << std::accumulate(visible.begin(), visible.end(), 0)
            << ",\"ownDiscardsTotal\":"
            << std::accumulate(ectx.ownDiscards.begin(), ectx.ownDiscards.end(), 0)
            << ",\"fallback\":" << (evals.empty() ? "true" : "false")
            << ",\"action\":\"" << latencyActionName(action.type)
            << "\",\"tile\":" << action.tileType
            << ",\"hand\":[" << c[0];
        for (int tile = 1; tile < kTileTypes; ++tile) out << ',' << c[tile];
        out << "]}\n";
        out.flush();
        return action;
    };
    if (evals.empty()) {
        if (defOn && rootInvalid) {
            // Every root candidate was invalid: no usable
            // A0 exists (addendum section 10), so the legacy
            // heuristic exit IS the action -- recorded as a
            // whole-decision fallback (counters + FALLBACK
            // trace, addendum 6.4), not as a plain evaluator
            // fallback.
            const Action a = fallback(Phase5Path::SimEvEmpty, true);
            SelectorInput sin;
            sin.a0Tile = -1;
            const SelectionResult fb = defenseInvalidInputFallback(
                sin, "root candidate non-finite");
            defCounters_.addSelection(fb);
            if (profile_.defenseTrace && profile_.defenseTraceOut) {
                SelectionResult tr = fb;
                tr.selectedTile = a.tileType;
                DefenseTraceContext tc;
                tc.source = "sim";
                tc.decisionIndex = defDecisionIndex_;
                tc.seat = v.self;
                tc.dealer = v.dealer;
                tc.honba = v.honba;
                tc.remainingDraws = v.drawable;
                *profile_.defenseTraceOut
                    << selectionTraceJson(tc, tr, nullptr, "dahai")
                    << "\n";
            }
            ++defDecisionIndex_;
            return recordAction(a);
        }
        if (defOn) ++defCounters_.evFallbacks; // counted only (phase 5)
        return recordAction(fallback(Phase5Path::SimEvEmpty, false));
    }
    // Root kokushi entry screen (batch C1, ev.h): the discard we
    // would actually play dama is the first unblocked entry, not
    // necessarily evals.front(); the riichi comparison below must
    // beat THAT discard (the audit 8-2 guard applied to the
    // screened pick). Riichi candidates are tenpai discards, whose
    // resulting hands are never blocked (tenpai is never masked),
    // so the riichi scan itself is unchanged.
    const DiscardEv& front = open ? evals.front() : evals[kokushiScreenPick(c, evals)];

    // Defense D1 phase 4 (profile_.defense, default OFF): the
    // shared selector re-ranks the same evals by V = A - L, and
    // the riichi decision runs the addendum section-4 scan over
    // every legal riichi candidate at its aligned effective T.
    // A whole-decision selector fallback falls through to the
    // existing OFF selection below on the same evals (that IS
    // the recorded A0 decision, riichi guard included).
    // Must-fix 2 (Codex phase-4 verification): on a fallback the
    // trace must record the legacy action ACTUALLY taken (the
    // legacy riichi decision below can declare on a different
    // tile than the recorded A0 pick), so the fallback trace is
    // owed until that action is known.
    bool defFallbackTraceOwed = false;
    SelectionResult defFallbackSel;
    if (defOn) {
        defenseSetValidationMode(profile_.defenseValidate);
        const PublicInfo info = publicInfoOf(v);
        const auto lctx = lossContext(info, visible);
        SelectorInput sin;
        sin.loss = lctx;
        if (open) sin.fixedMelds = static_cast<int>(ectx.melds.size());
        sin.a0Tile = front.tile;
        sin.cands.reserve(evals.size());
        for (size_t i = 0; i < evals.size(); ++i) {
            SelectorCandidate sc;
            sc.tile = evals[i].tile;
            sc.A = evals[i].ev;
            sc.winProb = evals[i].winProb;
            sc.actionId = static_cast<int>(i);
            sin.cands.push_back(sc);
        }
        // A non-finite root candidate is a global failure
        // (addendum 6.4): the selector never runs -- the
        // whole decision takes the recorded fallback below,
        // exactly as a selectDiscard fallback does. The
        // fallback action is A0' as defined in addendum
        // section 10: `front` above and the legacy riichi
        // decision below both operate on this same filtered
        // vector, i.e. the legacy pipeline run over the
        // finite survivors only.
        const SelectionResult sel =
            rootInvalid ? defenseInvalidInputFallback(
                              sin, "root candidate non-finite")
                        : selectDiscard(sin);
        defCounters_.addSelection(sel);
        RiichiScanResult scan;
        bool scanRan = false;
        if (!open && !sel.fallback && v.scores[v.self] >= 1000 && v.drawable >= 3) {
            const LegalState state = legalStateFor(v);
            std::vector<RiichiCandidateEval> rc;
            for (size_t i = 0; i < evals.size(); ++i) {
                if (!isLegal(state, {DecisionWindow::Draw},
                             {LegalActionKind::Riichi, evals[i].tile})) continue;
                Counts after = c;
                after[evals[i].tile]--;
                RiichiCandidateEval rce;
                rce.tile = evals[i].tile;
                rce.actionId = static_cast<int>(i);
                // Aligned dama value: the root A(t) itself (the
                // per-candidate construction below is identical
                // to the root's, addendum section 4 reuse rule).
                rce.A_dama = evals[i].ev;
                rce.L = sel.cands[i].risk.L;
                rce.pAny = sel.cands[i].risk.pAny;
                rce.safeCount = sel.cands[i].safeCount;
                // Unavailable until the evaluation succeeds
                // (must-fix 4): a failed candidate traces nulls
                // + a reason, never default zeroes.
                rce.A_reach = std::numeric_limits<double>::quiet_NaN();
                rce.q = std::numeric_limits<double>::quiet_NaN();
                Counts visAfter = visible;
                visAfter[evals[i].tile]++;
                EvContext rctx = ectx;
                rctx.ownDiscards[evals[i].tile]++;
                rctx.riichi = true;
                try {
                    const EvResult ri =
                        evaluateRiichiHand(after, visAfter, rctx,
                                           effTurns[evals[i].tile]);
                    if (!std::isfinite(ri.ev)) {
                        rce.evalOk = false;
                        rce.failReason = "riichi ev non-finite";
                    } else if (!std::isfinite(ri.winProb) ||
                               ri.winProb < 0.0 || ri.winProb > 1.0) {
                        rce.evalOk = false;
                        rce.failReason = "riichi winProb invalid";
                    } else {
                        rce.A_reach = ri.ev;
                        rce.q = ri.winProb;
                    }
                } catch (const std::exception&) {
                    rce.evalOk = false; // this candidate only (6.4)
                    rce.failReason = "evaluateHand threw";
                }
                rc.push_back(rce);
            }
            const SelectorCandidate& selCand = sel.cands[sel.selectedIndex];
            scan = scanRiichi(rc, selCand.V, selCand.V1, sel.selectedTile,
                              sel.shadowTile);
            defCounters_.addRiichiScan(scan);
            scanRan = true;
        }
        if (!sel.fallback) {
            if (profile_.defenseTrace && profile_.defenseTraceOut) {
                DefenseTraceContext tc;
                tc.source = "sim";
                tc.decisionIndex = defDecisionIndex_;
                tc.seat = v.self;
                tc.dealer = v.dealer;
                tc.honba = v.honba;
                tc.remainingDraws = v.drawable;
                *profile_.defenseTraceOut
                    << selectionTraceJson(tc, sel,
                                          scanRan ? &scan : nullptr)
                    << "\n";
            }
            ++defDecisionIndex_;
            if (scanRan && scan.declare) {
                Action a;
                a.type = ActType::Riichi;
                a.tileType = scan.tile;
                return recordAction(a);
            }
            return recordAction(discardAction(sel.selectedTile, false));
        }
        // Selector fallback: the OFF selection below IS the
        // action; its trace is emitted once it is known.
        defFallbackSel = sel;
        defFallbackTraceOwed = true;
    }

    // Riichi decision, mirroring the mjai bot (incl. the audit 8-2
    // guard: the riichi candidate must also beat the best overall
    // discard outcome). Nukidora preserves menzen (ankan-
    // equivalent) and this player never opens otherwise, so
    // the API's menzen check is always true and no nuki gate is needed.
    // The action is composed into `legacy` (rather than returned
    // inline) so a selector-fallback trace owed from the defense
    // block above can record the actual tile and mode before the
    // single return (must-fix 2).
    Action legacy = discardAction(front.tile, false);
    int legacyTile = front.tile;
    bool legacyReach = false;
    std::optional<Phase5Result> root;
    if (defOn && profile_.phase5 && rootInvalid) root = phase5Pick();
    if (!open && v.scores[v.self] >= 1000 && v.drawable >= 3) {
        const int reachTurns = params.commonTurnEnabled
                                   ? commonRootTurns(c, turns, params)
                                   : turns;
        const LegalState state = legalStateFor(v);
        int bestReachTile = -1;
        double bestReachEv = 0.0;
        for (const auto& e : evals) {
            if (!isLegal(state, {DecisionWindow::Draw},
                         {LegalActionKind::Riichi, e.tile})) continue;
            Counts after = c;
            after[e.tile]--;
            Counts visAfter = visible;
            visAfter[e.tile]++;
            // The candidate discard joins our river for this
            // evaluation (mirrors the mjai bot): the evaluator
            // recomputes river furiten per state from ownDiscards,
            // so swapped waits are judged on their own waits, not
            // on the candidate hand's (redesign stage 2,
            // 2026-12-08; previously a global furiten flag was
            // stamped from the candidate hand's waits).
            EvContext hctx = ectx;
            hctx.ownDiscards[e.tile]++;
            try {
                EvResult dama = evaluateRiichiHand(after, visAfter, hctx, reachTurns);
                EvContext rctx = hctx;
                rctx.riichi = true;
                EvResult ri = evaluateRiichiHand(after, visAfter, rctx, reachTurns);
                if (ri.ev > dama.ev &&
                    (bestReachTile < 0 || ri.ev > bestReachEv)) {
                    bestReachTile = e.tile;
                    bestReachEv = ri.ev;
                }
            } catch (const std::exception&) {
                continue;
            }
        }
        if (bestReachTile >= 0 &&
            (front.tile == bestReachTile ||
             bestReachEv > front.ev)) {
            legacy.type = ActType::Riichi;
            legacy.tileType = bestReachTile;
            legacyTile = bestReachTile;
            legacyReach = true;
        }
    }
    if (root) {
        root->compareRootLegacy(legacyTile);
        logPhase5(Phase5Path::RootNonFinite, *root, true, front.tile);
        if (root->scored()) {
            legacyTile = root->selectedTile;
            legacy = discardAction(legacyTile, false);
            legacyReach = false;
        }
    }
    if (defFallbackTraceOwed) {
        if (profile_.defenseTrace && profile_.defenseTraceOut) {
            SelectionResult tr = defFallbackSel;
            tr.selectedTile = legacyTile;
            DefenseTraceContext tc;
            tc.source = "sim";
            tc.decisionIndex = defDecisionIndex_;
            tc.seat = v.self;
            tc.dealer = v.dealer;
            tc.honba = v.honba;
            tc.remainingDraws = v.drawable;
            *profile_.defenseTraceOut
                << selectionTraceJson(tc, tr, nullptr,
                                      legacyReach ? "reach" : "dahai")
                << "\n";
        }
        ++defDecisionIndex_;
    }
    return recordAction(legacy);
}

bool EvPlayer::decidePon(const View& v, int discarder, PhysTile tile) {
    using Clock = std::chrono::steady_clock;
    using Json = nlohmann::json;
    const auto start = Clock::now();
    auto ms = [](Clock::time_point t) {
        return std::chrono::duration<double, std::milli>(Clock::now() - t).count();
    };
    ++census_.opportunities;
    const int t = tile.type;
    auto pass = makeEvCtx(v, true);
    auto pon = pass;
    pon.melds.push_back({MeldKind::Pon, {t, t, t}});
    pon.redFives += tile.red;
    // Approximate release on changed waits. The engine's retainPonWaits
    // preserves missed tiles still waited on, but View lacks that set.
    pon.furiten = false;
    const Counts hand = countsOf(v.hand), pub = visibleCounts(v);
    Counts after = hand, exposed = pub;
    after[t] -= 2;
    exposed[t] += 2; // called tile already in river
    const int reds = pass.closedReds[t];
    // Kuikae forbids discarding t immediately. Consumption thus changes
    // neither A (same total reds) nor L (type only) for any legal discard.
    // Future red discards are outside the DP approximation.
    std::vector<int> choices;
    for (int r = std::max(0, 2 - hand[t] + reds); r <= std::min(2, reds); ++r)
        choices.push_back(r);
    // doPon takes plain copies first. Action has no consumption field.
    census_.redCandidates += choices.size();
    pon.closedReds[t] -= choices.front();
    const int before = evShanten(hand, pass);
    int bestSh = 99;
    for (int d = 0; d < kTileTypes; ++d) {
        if (d == t || !after[d]) continue;
        --after[d];
        bestSh = std::min(bestSh, evShanten(after, pon));
        ++after[d];
    }
    const bool yakuhai = t >= 31 || t == pass.seatWind || t == pass.roundWind;
    const bool filter = bestSh <= 1 || yakuhai;
    census_.ponTenpai += bestSh == 0;
    census_.filterPass += filter;
    const auto info = publicInfoOf(v);
    int rank = 1, threats = 0, dora = 0;
    double pi = 0;
    for (int i = 0; i < 3; ++i) if (i != v.self) {
        // Ties go to the lower seat index.
        rank += v.scores[i] > v.scores[v.self] ||
                (v.scores[i] == v.scores[v.self] && i < v.self);
        const auto& opp = info.seats[i];
        threats += defenseThreat(opp);
        pi = std::max(pi, tenpaiProb(opp, v.drawable, opp.draws));
    }
    const Counts full = fullCounts(v.hand, v.melds[v.self]);
    bool doraPon = false;
    for (int ind : v.doraIndicators) {
        int x = scoreDoraTile(ind);
        dora += full[x];
        doraPon |= x == t;
    }
    Json j = {{"junme", pass.junme}, {"drawable", v.drawable}, {"seat", v.self},
        {"discarder", discarder}, {"dealer", v.dealer}, {"ponTile", t}, {"ponRed", tile.red},
        {"shantenBefore", before}, {"minShantenAfter", bestSh}, {"ponTenpai", bestSh == 0},
        {"yakuhaiPon", yakuhai}, {"doraPon", doraPon}, {"ownDora", dora},
        {"redFives", pass.redFives}, {"ponRedFives", pon.redFives}, {"nuki", v.nuki},
        {"threats", threats}, {"opponentPressure", pass.opponentPressure}, {"maxPi", pi},
        {"scores", v.scores}, {"rank", rank}, {"existingMelds", pass.melds.size()},
        {"consumeRedCandidates", choices}, {"chosenConsumeRed", choices.front()},
        {"filterPass", filter}, {"filterReason", bestSh == 0 ? "tenpai" :
            bestSh <= 1 ? "near" : yakuhai ? "yakuhai" : "far"},
        {"tempFuriten", v.selfTempFuriten}, {"margin", 0},
        {"nextLMethod", "minimum over current closed tile types"}};
    for (auto key : {"V_pon", "V_pass", "diff", "wouldPon", "chosenDiscardTenpai", "discard", "A", "L",
                     "nextL", "nextTile", "T", "V_pon_T1", "diff_T1",
                     "riichiA", "riichiWinProb", "riichi1A", "riichi1Prob", "riichi1CondA",
                     "riichi1Method", "ponMs", "passMs", "evalMs", "sensitivityMs",
                     "evalOk", "failure", "sensitivityFailure", "nextLFailure", "riichiFailure"})
        j[key] = nullptr;

    auto p = profile_.params;
    auto evaluatePon = [&](int T, std::vector<int>* candidates = nullptr) {
        return bestPonDiscard(v, info, after, exposed, pon, p, T, t, candidates);
    };
    int turns = 0;
    double stay = 0;
    bool ok = false, ponResponse = false;
    if (filter) {
        const auto mainStart = Clock::now();
        try {
            turns = ponTurns(v, after, pon, p, t);
            j["T"] = turns;
            auto phase = Clock::now();
            std::vector<int> candidates;
            const auto b = evaluatePon(turns, profile_.ponLogOut ? &candidates : nullptr);
            const double ponMs = ms(phase);
            j["ponMs"] = ponMs;
            census_.ponMs += ponMs;
            phase = Clock::now();
            const auto passValue = evaluateHand(hand, pub, pass, p, turns);
            const double passMs = ms(phase);
            if (profile_.ponLogOut) {
                j.update(Json{{"ponMelds", pon.melds.size()}, {"passRiichi", pass.riichi},
                              {"ponRiichi", pon.riichi}, {"discardCandidates", candidates},
                              {"ponClosedCalledReds", pon.closedReds[t]}});
            }
            j["passMs"] = passMs;
            census_.passMs += passMs;
            checkPonEv(passValue);
            stay = passValue.ev;
            const double diff = b.call - stay; // raw points, full L, zero margin
            if (!std::isfinite(diff)) throw std::runtime_error("nonfinite diff");
            j.update(Json{{"V_pon", b.call}, {"V_pass", stay}, {"diff", diff},
                          {"discard", b.d}, {"A", b.a}, {"L", b.l}, {"wouldPon", diff > 0}});
            const bool tenpai = tenpaiAfterDiscard(after, b.d, pon);
            j["chosenDiscardTenpai"] = tenpai;
            ok = true;
            ponResponse = profile_.pon && diff > 0;
            if (ponResponse) {
                pendingDiscard_ = b.d;
                pendingTenpai_ = tenpai;
                ++census_.responses;
            }
            ++census_.evalOk;
            census_.wouldPon += diff > 0;
            census_.wouldPonTenpai += diff > 0 && bestSh == 0;
        } catch (const std::exception& e) {
            j["failure"] = e.what();
            ++census_.evalFail;
        }
        j["evalOk"] = ok;
        const double elapsed = ms(mainStart);
        j["evalMs"] = elapsed;
        census_.evalMs += elapsed;
    }

    j["ponResponse"] = ponResponse;
    if (profile_.ponCensus) {
        const auto auxStart = Clock::now();
        if (ok && turns >= 2) {
            ++census_.sensitivityAttempts;
            try {
                const double call = evaluatePon(turns - 1).call;
                if (!std::isfinite(call - stay)) throw std::runtime_error("nonfinite diff");
                j["V_pon_T1"] = call;
                j["diff_T1"] = call - stay;
            } catch (const std::exception& e) {
                j["sensitivityFailure"] = e.what();
            }
            const double elapsed = ms(auxStart);
            j["sensitivityMs"] = elapsed;
            census_.sensitivityMs += elapsed;
        }
        try {
            double minL = 0;
            int next = -1;
            for (int d = 0; d < kTileTypes; ++d) if (hand[d]) {
                double l = ponLoss(v, info, pub, hand, d);
                if (next < 0 || l < minL) { next = d; minL = l; }
            }
            if (next < 0) throw std::runtime_error("no next discard");
            j["nextTile"] = next;
            j["nextL"] = minL;
        } catch (const std::exception& e) {
            j["nextLFailure"] = e.what();
        }
        if (ok && pass.melds.empty() && (before == 0 || (before == 1 && turns >= 2))) {
            try {
                auto reach = pass;
                reach.riichi = true;
                if (!std::isfinite(p.ippatsuProb + p.uraDoraExpected))
                    throw std::runtime_error("invalid riichi bonus");
                if (before == 0) {
                    auto r = evaluateHand(hand, pub, reach, p, turns);
                    checkPonEv(r);
                    j["riichiA"] = r.ev;
                    j["riichiWinProb"] = r.winProb;
                } else {
                    j["riichi1Method"] = "next draw best tenpai riichi A at T-1 and junme+1, zero on miss, "
                                         "no riichi deposit or declaration discard L deducted";
                    int pool = 0, hits = 0;
                    double weighted = 0;
                    for (int x = 0; x < kTileTypes; ++x) {
                        const int rem = 4 - hand[x] - pub[x];
                        if (isSanmaPhantom(x) || rem <= 0) continue;
                        pool += rem;
                        Counts drawn = hand;
                        ++drawn[x];
                        bool hit = false;
                        double best = 0;
                        for (int d = 0; d < kTileTypes; ++d) {
                            if (!drawn[d]) continue;
                            Counts closed = drawn;
                            --closed[d];
                            if (evShanten(closed, reach) != 0) continue;
                            Counts visible = pub;
                            ++visible[d];
                            auto ctx = reach;
                            ++ctx.junme;
                            ++ctx.ownDiscards[d];
                            auto r = evaluateHand(closed, visible, ctx, p, turns - 1);
                            checkPonEv(r);
                            if (!hit || r.ev > best) best = r.ev;
                            hit = true;
                        }
                        if (hit) hits += rem;
                        weighted += rem * best;
                    }
                    if (!pool) throw std::runtime_error("empty draw pool");
                    if (!std::isfinite(weighted)) throw std::runtime_error("nonfinite riichi A");
                    const double prob = double(hits) / pool;
                    const double a = weighted / pool;
                    j["riichi1Prob"] = prob;
                    j["riichi1A"] = a;
                    if (hits) j["riichi1CondA"] = a / prob;
                }
            } catch (const std::exception& e) {
                j["riichiFailure"] = e.what();
            }
        }
        const double auxMs = ms(auxStart);
        j["auxMs"] = auxMs;
        census_.auxMs += auxMs;
    }
    const double elapsed = ms(start);
    j["totalMs"] = elapsed;
    census_.totalMs += elapsed;
    census_.maxMs = std::max(census_.maxMs, elapsed);
    if (profile_.ponCensus && profile_.ponCensusOut) *profile_.ponCensusOut << j.dump() << '\n';
    if (profile_.pon && profile_.ponLogOut) *profile_.ponLogOut << j.dump() << '\n';
    return ponResponse;
}

Action EvPlayer::onDiscard(const View& v, int discarder, PhysTile tile, bool) {
    Action a;
    if (static_cast<int>(v.hand.size()) % 3 == 1) {
        const Counts closed = countsOf(v.hand);
        const auto waits = shapeWaits(closed, (int)v.melds[v.self].size());
        if (std::find(waits.begin(), waits.end(), tile.type) != waits.end() &&
            legalRonDiscard(v, tile))
            a.type = ActType::Ron;
    }
    if (profile_.pon || profile_.ponCensus) {
        pendingDiscard_ = -1;
        const auto state = legalStateFor(v);
        const WindowContext window{DecisionWindow::DiscardResponse, tile.type, tile.red};
        if (isLegal(state, window, {LegalActionKind::Daiminkan}))
            ++census_.daiminkanOpportunities;
        if (a.type != ActType::Ron && isLegal(state, window, {LegalActionKind::Pon}) &&
            decidePon(v, discarder, tile))
            a.type = ActType::Pon;
    }
    return a;
}

Action EvPlayer::onKan(const View&, int, KanWindow, int) { return Action{}; }

Action EvPlayer::onNuki(const View&, int) { return Action{}; }

// ------------------------------------------------------------------
// RandomPlayer (fuzz driver)
// ------------------------------------------------------------------

bool RandomPlayer::chance(double p) {
    std::uniform_real_distribution<double> d(0.0, 1.0);
    return d(rng_) < p;
}

int RandomPlayer::pick(const std::vector<int>& xs) {
    std::uniform_int_distribution<size_t> d(0, xs.size() - 1);
    return xs[d(rng_)];
}

Action RandomPlayer::onDraw(const View& v) {
    if (!v.hasDrawn) {
        // After a pon: random type, but never the ponned type
        // itself (kuikae would be replaced by an engine fallback).
        std::vector<int> types = handTypes(v);
        if (v.ponCalledType >= 0 && types.size() > 1) {
            const LegalState state = legalStateFor(v);
            std::vector<int> filtered;
            for (int t : types)
                if (isLegal(state, {DecisionWindow::Draw},
                            {LegalActionKind::Discard, t}))
                    filtered.push_back(t);
            if (!filtered.empty()) types = filtered;
        }
        Action a;
        a.type = ActType::Discard;
        a.tileType = pick(types);
        return a;
    }
    if (tsumoWin(v) && chance(0.9)) {
        Action a;
        a.type = ActType::Tsumo;
        return a;
    }
    const Counts c = countsOf(v.hand);
    if (v.liveDraws == 1 && v.callsMade == 0 &&
        isLegal(legalStateFor(v), {DecisionWindow::Draw},
                {LegalActionKind::Kyushu}) && chance(0.1)) {
        Action a;
        a.type = ActType::Kyushu;
        return a;
    }
    if (v.riichi[v.self]) return tsumogiriAction(v);
    if (v.drawable > 0) {
        // Keep four-kan candidates for the engine fallback. Filtering them
        // here would change the candidate set and RNG consumption.
        std::vector<int> ankans, kakans;
        for (int t = 0; t < kTileTypes; ++t)
            if (c[t] == 4) ankans.push_back(t);
        for (const auto& m : v.melds[v.self])
            if (m.kind == MeldKind::Pon && c[m.tiles[0].type] > 0)
                kakans.push_back(m.tiles[0].type);
        if (!ankans.empty() && chance(0.3)) {
            Action a;
            a.type = ActType::Ankan;
            a.tileType = pick(ankans);
            return a;
        }
        if (!kakans.empty() && chance(0.3)) {
            Action a;
            a.type = ActType::Kakan;
            a.tileType = pick(kakans);
            return a;
        }
        // The early returns guarantee a draw and no riichi, and this
        // block requires drawable > 0. Only holding North consumes RNG.
        if (isLegal(legalStateFor(v), {DecisionWindow::Draw},
                    {LegalActionKind::Nuki}) && chance(0.5)) {
            Action a;
            a.type = ActType::Nuki;
            return a;
        }
    }
    if (v.scores[v.self] >= 1000 && v.drawable >= 3 && v.menzen() &&
        chance(0.3)) {
        const LegalState state = legalStateFor(v);
        std::vector<int> tenpaiDiscards;
        // The old scan treated the closed counts as a full hand, so it
        // yielded no tenpai discards after an ankan. Keep that candidate
        // set and consume the riichi chance before scanning as before.
        if (state.melds.empty()) {
            for (const auto& e : fastEvaluateDiscards(c))
                if (isLegal(state, {DecisionWindow::Draw},
                            {LegalActionKind::Riichi, e.tile}))
                    tenpaiDiscards.push_back(e.tile);
        }
        if (!tenpaiDiscards.empty()) {
            Action a;
            a.type = ActType::Riichi;
            a.tileType = pick(tenpaiDiscards);
            return a;
        }
    }
    Action a;
    a.type = ActType::Discard;
    a.tileType = pick(handTypes(v));
    // If both copies of a 5 are held, randomly throw the red one.
    if ((a.tileType == 13 || a.tileType == 22)) {
        int red = 0, plain = 0;
        for (const auto& t : v.hand)
            if (t.type == a.tileType) (t.red ? red : plain)++;
        if (red > 0 && plain > 0) a.discardRed = chance(0.5);
        else a.discardRed = (plain == 0);
    }
    return a;
}

Action RandomPlayer::onDiscard(const View& v, int, PhysTile tile, bool) {
    Action a;
    if (legalRonDiscard(v, tile) && chance(0.6)) {
        a.type = ActType::Ron;
        return a;
    }
    if (!v.riichi[v.self]) {
        const LegalState state = legalStateFor(v);
        // Keep the daiminkan candidate at four kans for the engine
        // fallback and preserve its chance before the pon chance.
        if (state.hand[tile.type] >= 3 && v.drawable > 0 && chance(0.2)) {
            a.type = ActType::Daiminkan;
            return a;
        }
        // No pon on the haitei discard either: responses to the
        // final tile are ron-only, and the engine would replace
        // the call with a fallback.
        if (isLegal(state, {DecisionWindow::DiscardResponse, tile.type, tile.red},
                    {LegalActionKind::Pon}) && chance(0.2)) {
            a.type = ActType::Pon;
            return a;
        }
    }
    return a;
}

Action RandomPlayer::onKan(const View& v, int, KanWindow kind, int tileType) {
    Action a;
    const KanKind kan = kind == KanWindow::Ankan ? KanKind::Ankan : KanKind::Kakan;
    // Keep the old empty-meld guard on the ankan-window kokushi check
    // (declaration policy and RNG consumption unchanged).
    if (kind == KanWindow::Ankan && !v.melds[v.self].empty()) return a;
    // Preserve the synthetic non-red kan tile used by this policy.
    if (isLegal(legalStateFor(v),
                {DecisionWindow::KanResponse, tileType, false, false, kan},
                {LegalActionKind::Ron}) && chance(0.6))
        a.type = ActType::Ron;
    return a;
}

Action RandomPlayer::onNuki(const View& v, int) {
    Action a;
    if (isLegal(legalStateFor(v), {DecisionWindow::NukiResponse, kNorth},
                {LegalActionKind::Ron}) && chance(0.6))
        a.type = ActType::Ron;
    return a;
}

} // namespace sim
