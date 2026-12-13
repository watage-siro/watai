#include "kan_shadow.h"
#include "players.h"
#include "pon_decide.h"

#include <algorithm>
#include <chrono>
#include <numeric>
#include <nlohmann/json.hpp>

namespace sim {
namespace {
using namespace sanma;
using Json = nlohmann::json;
using Kind = LegalActionKind;
constexpr WindowContext drawWindow{DecisionWindow::Draw};

Json opportunity(const View& v, const LegalState& s, const char* kind, int tile) {
    const auto info = publicInfoOf(v);
    int rank = 1, threats = 0;
    for (int p = 0; p < 3; ++p) if (p != v.self) {
        rank += v.scores[p] > s.score || (v.scores[p] == s.score && p < v.self);
        threats += info.seats[p].riichiDeclared || info.seats[p].openMeldCount >= 2;
    }
    const int kans = std::accumulate(s.kansBy.begin(), s.kansBy.end(), 0);
    Json j = {{"kind", kind}, {"tile", tile}, {"seat", v.self}, {"dealer", v.dealer},
              {"roundWind", v.roundWind}, {"honba", v.honba}, {"pool", v.pool},
              {"junme", v.ownDraws}, {"drawable", v.drawable}, {"scores", v.scores},
              {"rank", rank}, {"existingMelds", s.melds.size()}, {"ownKans", s.kansBy[v.self]},
              {"totalKans", kans}, {"fourthKan", kans == 3}, {"menzen", v.menzen()},
              {"riichi", s.riichi}, {"threat", threats > 0}, {"threats", threats},
              {"hand", s.hand}, {"drawn", s.drawnType}, {"redFives", s.redFives},
              {"doraIndicators", s.doraIndicators}, {"nuki", v.nuki}, {"visible", visibleCounts(v)},
              {"discardCounts", v.discardCounts}, {"riichiDeclTile", v.riichiDeclTile}};
    for (int p = 0; p < 3; ++p) {
        for (auto t : v.rivers[p]) j["rivers"][std::to_string(p)].push_back(mjaiName(t));
        for (const auto& m : v.melds[p])
            j["melds"][std::to_string(p)].push_back({{"kind", int(m.kind)}, {"tile", m.tiles.front().type}});
    }
    return j;
}

struct Best {
    int tile = -1;
    double value = 0;
    void consider(int d, double x) {
        if (!std::isfinite(x)) throw std::runtime_error("nonfinite value");
        if (tile < 0 || x > value) { tile = d; value = x; }
    }
};

// On a split fourth kan the discard can still deal in. No continuation
// value survives a safe discard, so only -L remains in that case.
Best scan(const View& v, const LegalState& s, const Counts& visible,
          const EvContext& ctx, const EvParams& params, int turns,
          Best* reach, bool abort) {
    auto info = publicInfoOf(v);
    info.seats[v.self].meldCount = int(s.melds.size());
    LossContext loss{&info, v.self, v.dealer, visible, s.hand, s.drawable, v.honba};
    loss.doraBand = publicDoraBand(visible, ctx.doraIndicators,
                                  std::accumulate(v.nuki.begin(), v.nuki.end(), 0));
    Best best;
    std::array<int, kTileTypes> horizons;
    bool invalid = false;
    std::vector<DiscardEv> evals;
    if (!abort) {
        evals = evaluateDiscardsEv(s.hand, visible, ctx, params, turns, nullptr, &horizons, &invalid);
        if (invalid) throw std::runtime_error("invalid discard root");
    }
    for (int d = 0; d < kTileTypes; ++d) {
        if (!isLegal(s, drawWindow, {Kind::Discard, d})) continue;
        const double l = ponLoss(loss, d);
        if (abort) { best.consider(d, -l); continue; }
        const auto e = std::find_if(evals.begin(), evals.end(), [d](auto& x) { return x.tile == d; });
        if (e == evals.end()) throw std::runtime_error("missing legal discard");
        checkPonEv(*e);
        best.consider(d, e->ev - l);
        if (reach && ctx.melds.empty() && isLegal(s, drawWindow, {Kind::Riichi, d})) {
            auto hand = s.hand, pub = visible;
            --hand[d];
            ++pub[d];
            auto r = ctx;
            ++r.ownDiscards[d];
            r.riichi = true;
            const auto a = evaluateHand(hand, pub, r, params, horizons[d]);
            checkPonEv(a);
            // Approximate deposit recovery only through the existing attack model.
            reach->consider(d, a.ev - l - 1000);
        }
    }
    if (best.tile < 0) throw std::runtime_error("no legal discard");
    return best;
}

struct Shape {
    int shanten, ukeire;
    Counts hand;
};

Shape shape(Counts h, const EvContext& ctx) {
    return {evShanten(h, ctx), evUkeireTotal(h, ctx), h};
}

void waits(Json& j, const char* key, const Shape& x, const EvContext& ctx, const Counts& unseen) {
    if (x.shanten != 0) return;
    const auto w = waitCopies(x.hand, ctx.melds, ctx.nukidora);
    int types = 0, copies = 0;
    for (int t = 0; t < kTileTypes; ++t) if (w[t]) {
        ++types;
        copies += std::min(w[t], unseen[t]);
    }
    j[key] = {{"types", types}, {"copies", copies}};
}

bool compareShape(Json& j, const LegalState& s, const EvContext& ctx,
                  const LegalState& kan, const EvContext& post, const Counts& unseen) {
    // Compare two 3n+1 hands. Before kan, maximize ukeire among minimum
    // shanten legal discards, independently of the value-maximizing choice.
    Shape before{99, -1, {}};
    for (int d = 0; d < kTileTypes; ++d) if (isLegal(s, drawWindow, {Kind::Discard, d})) {
        Counts h = s.hand;
        --h[d];
        auto x = shape(h, ctx);
        if (x.shanten < before.shanten || (x.shanten == before.shanten && x.ukeire > before.ukeire)) {
            before = x;
            j["shapeDiscard"] = d;
        }
    }
    const auto after = shape(kan.hand, post);
    waits(j, "waitBefore", before, ctx, unseen);
    waits(j, "waitAfter", after, post, unseen);
    j["shantenBefore"] = before.shanten;
    j["shantenAfter"] = after.shanten;
    j["shantenDelta"] = after.shanten - before.shanten;
    j["ukeireBefore"] = before.ukeire;
    j["ukeireAfter"] = after.ukeire;
    j["ukeireDelta"] = after.ukeire - before.ukeire;
    return after.shanten == before.shanten && after.ukeire >= before.ukeire - 2;
}

int winPoints(const LegalState& kan, int r, const Counts& doraCounts) {
    ScoreContext sc;
    sc.seatWind = kan.seatWind;
    sc.roundWind = kan.roundWind;
    sc.tsumo = true;
    sc.redFives = kan.redFives;
    sc.nukidora = kan.nukidora;
    sc.doraIndicators = kan.doraIndicators;
    const auto w = scoreHand(kan.hand, kan.melds, r, sc);
    if (!w.win) {
        // Rinshan alone supplies the yaku. The draw is type-only.
        const int fu = fuForCompleteHand(kan.hand, kan.melds, r, sc);
        if (fu <= 0) return 0;
        int han = 1 + sc.nukidora + sc.redFives;
        for (int ind : sc.doraIndicators) {
            const int dora = scoreDoraTile(ind);
            han += doraCounts[dora] + (dora == r);
        }
        return paymentsFor(han, fu, kan.isDealer, true, 0).total;
    }
    if (w.yakuman) return w.totalPoints;
    return paymentsFor(w.han + 1, w.fu, kan.isDealer, true, 0).total;
}

void evaluate(Json& j, const View& v, const LegalState& s, int t,
              const EvContext& ctx, const EvParams& params) {
    auto visible = visibleCounts(v);
    // Moving four tiles into an ankan preserves indicator dora counts.
    auto doraCounts = fullCounts(v.hand, v.melds[v.self]);
    doraCounts[kNorth] += s.nukidora;
    Counts unseen{};
    int n = 0, gain = 0;
    for (int r = 0; r < kTileTypes; ++r) if (!isSanmaPhantom(r)) {
        unseen[r] = 4 - visible[r] - s.hand[r];
        if (unseen[r] < 0) throw std::runtime_error("negative unseen count");
        n += unseen[r];
        gain += unseen[r] * doraCounts[scoreDoraTile(r)];
    }
    if (!n) throw std::runtime_error("empty unseen pool");
    const int turns = evTurnsAhead(v);
    j["turns"] = turns;
    j["nukiAvail"] = isLegal(s, drawWindow, {Kind::Nuki});
    j["chankanProb"] = 0;
    j["expDoraGain"] = double(gain) / n;
    j["unseenTotal"] = n;
    Best reach;
    const auto discard = scan(v, s, visible, ctx, params, turns, &reach, false);
    j["V_discard"] = discard.value;
    j["bestDiscard"] = discard.tile;
    // Fixed melds disable riichi in evaluateHand, even for closed kans.
    bool limited = false;
    if (!ctx.melds.empty()) {
        for (int d = 0; d < kTileTypes; ++d)
            if (isLegal(s, drawWindow, {Kind::Riichi, d})) { limited = true; break; }
    }
    j["riichiAvail"] = limited || reach.tile >= 0;
    if (limited) j["riichiEvalLimited"] = true;
    if (reach.tile >= 0) j["V_riichi"] = reach.value;

    auto kan = s;
    kan.hand[t] -= 4;
    visible[t] += 4;
    kan.melds.push_back({MeldKind::Ankan, {t,t,t,t}});
    ++kan.kansBy[v.self];
    ++kan.callsMade;
    --kan.drawable;
    kan.drawnFromRinshan = true;
    kan.drawnRed = false;
    kan.tempFuriten = false;
    const bool abort = j.at("fourthKan").get<bool>() && kan.kansBy[v.self] < 4;
    j["suukaikanPending"] = abort;
    if (abort) j["abortValue"] = 0;
    // C1 treats any fixed meld as disabling riichi and special hands.
    // Keep junme and current indicators. No extra opponent tsumo cost or
    // dora penalty. As in the EV draw pool, future fives are type-only.
    auto post = ctx;
    post.melds = kan.melds;
    post.closedReds[t] = 0;
    post.furiten = kan.riichiFuriten;
    j["shapeKept"] = compareShape(j, s, ctx, kan, post, unseen);
    double sum = 0;
    int wins = 0;
    bool nuki = false, another = false;
    for (int r = 0; r < kTileTypes; ++r) if (unseen[r]) {
        auto next = kan;
        next.drawnType = r;
        ++next.hand[r];
        const int points = winPoints(kan, r, doraCounts);
        if (points && isLegal(next, drawWindow, {Kind::Tsumo})) {
            wins += unseen[r];
            sum += unseen[r] * points;
            continue;
        }
        nuki |= isLegal(next, drawWindow, {Kind::Nuki});
        if (!another) for (const auto& a : legalActions(next, drawWindow))
            another |= a.kind == Kind::Ankan || a.kind == Kind::Kakan;
        sum += unseen[r] * scan(v, next, visible, post, params, std::max(1, turns - 1),
                                nullptr, abort).value;
    }
    j["rinshanNukiAvail"] = nuki;
    j["rinshanKanAvail"] = another;
    j["rinshanWinCopies"] = wins;
    const double diff = sum / n - discard.value;
    if (!std::isfinite(diff * diff)) throw std::runtime_error("nonfinite diff");
    j["V_ankan"] = sum / n;
    j["diff"] = diff;
    j["wouldAnkan"] = diff > 0;
    j["disagreeSimple"] = (diff > 0) != j.at("shapeKept").get<bool>();
}
} // namespace

void KanShadow::draw(const View& v, const EvContext& ctx, const EvParams& params) {
    const auto s = legalStateFor(v);
    for (auto a : legalActions(s, drawWindow)) {
        if (a.kind == Kind::Kakan) {
            ++kakanOpp;
            out << opportunity(v, s, "kakan", a.tileType).dump() << '\n';
            continue;
        }
        if (a.kind != Kind::Ankan) continue;
        auto j = opportunity(v, s, "ankan", a.tileType);
        if (s.riichi) {
            ++riichiAnkanOpp;
        } else {
            ++ankanOpp;
            using Clock = std::chrono::steady_clock;
            const auto start = Clock::now();
            try {
                evaluate(j, v, s, a.tileType, ctx, params);
                const double diff = j.at("diff").get<double>();
                diffSum += diff;
                diffSqSum += diff * diff;
                wouldAnkan += diff > 0;
                shapeKept += j.at("shapeKept").get<bool>();
                disagreeSimple += j.at("disagreeSimple").get<bool>();
                ++shadowOk;
            } catch (const std::exception& e) {
                j["failure"] = e.what();
                ++shadowFail;
            }
            const double ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
            totalMs += ms;
            maxMs = std::max(maxMs, ms);
            j["ms"] = ms;
        }
        out << j.dump() << '\n';
    }
}

void KanShadow::discard(const View& v, int discarder, PhysTile tile, bool declaration) {
    const auto s = legalStateFor(v);
    const WindowContext w{DecisionWindow::DiscardResponse, tile.type, tile.red, declaration};
    if (!isLegal(s, w, {Kind::Daiminkan})) return;
    ++daiminkanOpp;
    auto j = opportunity(v, s, "daiminkan", tile.type);
    const bool ron = isLegal(s, w, {Kind::Ron});
    daiminkanRonAvail += ron;
    j["daiminkanRonAvail"] = ron;
    j["discarder"] = discarder;
    auto scores = v.scores;
    std::sort(scores.begin(), scores.end());
    j["gapToSecond"] = scores[1] - s.score;
    out << j.dump() << '\n';
}

void KanShadow::summary(std::ostream& os) const {
    os << "kanShadow ankanOpp=" << ankanOpp << " riichiAnkanOpp=" << riichiAnkanOpp
       << " kakanOpp=" << kakanOpp << " daiminkanOpp=" << daiminkanOpp
       << " daiminkanRonAvail=" << daiminkanRonAvail << " shadowOk=" << shadowOk
       << " shadowFail=" << shadowFail << " wouldAnkan=" << wouldAnkan
       << " shapeKept=" << shapeKept << " disagreeSimple=" << disagreeSimple
       << " diffSum=" << diffSum << " diffSqSum=" << diffSqSum
       << " totalMs=" << totalMs << " maxMs=" << maxMs << '\n';
}
} // namespace sim
