#include "kan_shadow.h"
#include "players.h"
#include "pon_decide.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <numeric>
#include <map>
#include <optional>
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

} // namespace

detail::IndicatorSample detail::sampleIndicators(const Counts& unseen, int k) {
    if (k <= 0) return {};
    // Singletons could be exhausted by a replacement draw. Use only
    // columns valid for every draw, or fall back to exact enumeration.
    std::vector<int> types;
    int total = 0, mass = 0, columns = 0;
    for (int i = 0; i < kTileTypes; ++i) {
        total += unseen[i];
        columns += unseen[i] > 0;
        if (unseen[i] >= 2) {
            types.push_back(i);
            mass += unseen[i];
        }
    }
    if (k >= columns || k > int(types.size())) return {};
    std::stable_sort(types.begin(), types.end(), [&](int a, int b) {
        return unseen[a] > unseen[b]; // ties in tile order
    });

    IndicatorSample sample;
    int selected = 0;
    auto take = [&](int t) {
        sample.emplace_back(t, unseen[t]);
        selected += unseen[t];
    };
    // Include certainty units first so no column spans two midpoints.
    int slots = k, first = 0;
    while (slots && unseen[types[first]] * slots >= mass) {
        const int t = types[first++];
        take(t);
        mass -= unseen[t];
        --slots;
    }
    // Midpoints (2j+1)/(2*slots), using half-open cumulative intervals.
    int cumulative = 0, j = 0;
    for (int i = first; j < slots; ++i) {
        cumulative += unseen[types[i]];
        if (2 * slots * cumulative > (2 * j + 1) * mass) {
            take(types[i]);
            ++j;
        }
    }
    for (auto& col : sample) col.second = col.second * total / selected;
    return sample;
}

detail::Choice detail::bestAverage(const std::vector<int>& tiles,
                                    const std::vector<std::vector<double>>& attacks,
                                    const std::vector<double>& weights,
                                    const std::vector<double>& losses) {
    const double total = std::accumulate(weights.begin(), weights.end(), 0.0);
    if (!(total > 0) || tiles.empty() || attacks.size() != tiles.size() || losses.size() != tiles.size())
        throw std::runtime_error("invalid discard matrix");
    Choice best;
    for (size_t i = 0; i < tiles.size(); ++i) {
        if (attacks[i].size() != weights.size()) throw std::runtime_error("missing discard EV");
        const double a = std::inner_product(weights.begin(), weights.end(), attacks[i].begin(), 0.0) / total;
        Choice c{tiles[i], a, losses[i]};
        if (!std::isfinite(c.value())) throw std::runtime_error("nonfinite value");
        if (best.tile < 0 || c.value() > best.value()) best = c;
    }
    return best;
}

// Attack receipts exclude honba and sticks, as in the EV model.
int detail::winPoints(const LegalState& s, int t, bool tsumo, bool situational) {
    ScoreContext sc;
    sc.seatWind = s.seatWind;
    sc.roundWind = s.roundWind;
    sc.tsumo = tsumo;
    sc.riichi = s.dblRiichi ? 2 : (s.riichi ? 1 : 0);
    sc.redFives = s.redFives;
    sc.nukidora = s.nukidora;
    sc.doraIndicators = s.doraIndicators;
    const auto w = scoreHand(s.hand, s.melds, t, sc);
    if (w.win) {
        if (w.yakuman || !situational) return w.totalPoints;
        return paymentsFor(w.han + 1, w.fu, s.isDealer, tsumo, 0).total;
    }
    if (!situational) return 0;
    const int fu = fuForCompleteHand(s.hand, s.melds, t, sc);
    if (fu <= 0) return 0;
    Counts full = s.hand;
    ++full[t];
    full[kNorth] += s.nukidora;
    for (const auto& m : s.melds) for (int x : m.tiles) ++full[x];
    int han = 1 + sc.nukidora + sc.redFives;
    for (int ind : sc.doraIndicators) han += full[scoreDoraTile(ind)];
    return paymentsFor(han, fu, s.isDealer, tsumo, 0).total;
}

detail::TerminalMass detail::terminalMass(double ordinary, double houteiOnly, double cap, int remaining) {
    // Reserve ordinary round mass first. Houtei-only waits share the remainder.
    const double qRound = std::min(ordinary, cap);
    auto half = [](double p) { return 1 - std::sqrt(1 - p); };
    const double p = half(qRound), extra = half(std::min(houteiOnly, cap - qRound));
    const double first = remaining == 2 ? p : 0;
    // Last-discard probabilities are conditional on surviving the first.
    return {first, p, extra, (1 - first) * (1 - p - extra)};
}

namespace {
using detail::Choice;
using Clock = std::chrono::steady_clock;
double elapsed(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

// Keep columns serial: engine/ev.cpp mutates shared SegTable instances
// and static memo arrays. Independent Evaluators do not isolate those writes.
struct ScanStats {
    int columns = 0, discards = 0, hands = 0, redFixedHands = 0;
    std::map<int, int> horizons;
    Json values = Json::object();
    Choice redFixed, reachRedFixed;
    void write(Json& j, const std::string& branch) const {
        auto& hist = j["effectiveTurns" + branch] = Json::object();
        for (auto [t, count] : horizons) hist[std::to_string(t)] = count;
        j["evaluateDiscardsEv" + branch] = discards;
        j["evaluateHand" + branch] = hands;
    }
};

LossContext lossFor(const View& v, const LegalState& s, const Counts& visible, PublicInfo& info) {
    info.seats[v.self].meldCount = int(s.melds.size());
    LossContext loss{&info, v.self, v.dealer, visible, s.hand, s.drawable, v.honba};
    loss.doraBand = publicDoraBand(visible, s.doraIndicators,
                                  std::accumulate(v.nuki.begin(), v.nuki.end(), 0));
    return loss;
}

DiscardRisk riskFor(const LossContext& loss, int d) {
    const auto risk = evaluateDiscardRisk(loss, d);
    if (!risk.valid || !std::isfinite(risk.L)) throw std::runtime_error("invalid L");
    return risk;
}

// No own draw remains. Ignore nagashi, opponent tsumo and ron between opponents.
// The exhaustive table is linear: +1000 per noten opponent when ready,
// -1000 per ready opponent otherwise. Use fixed public tenpai priors.
double terminalAttack(LegalState s, int d, const Counts& visible, const EvContext& ctx,
                      const EvParams& params, const LossContext& loss, double pAny) {
    --s.hand[d];
    ++s.ownDiscardCounts[d];
    if (ctx.closedReds[d] > s.hand[d]) --s.redFives;
    s.doraIndicators = ctx.doraIndicators;
    const auto waits = waitCopies(s.hand, s.melds, s.nukidora);
    // docs/sanma-ranked-rules-v3.0.md §4, as in isTenpaiShape:
    // self-exhausted waits are noten, but opponents and rivers do not count.
    const bool ready = waits != Counts{};
    double draw = 0;
    for (int p = 0; p < 3; ++p) if (p != loss.self) {
        const auto& opp = loss.info->seats[p];
        const double prob = opp.riichiDeclared ? 1.0 : opp.openMeldCount >= 2 ? 0.5 : 0.25;
        draw += 1000 * (double(ready) - prob);
    }
    const int remaining = s.drawable; // 0, 1 or 2 opponent discards
    if (!ready || !params.ronModel || !remaining) return (1 - pAny) * draw;

    // Aggregate ordinary waits per round as in winAggregateParts. Keep
    // final-discard scores separate to include the extra houtei han.
    double q = 0, a = 0, last = 0, qOnly = 0, aOnly = 0;
    for (int t = 0; t < kTileTypes; ++t) if (waits[t] && !isSanmaPhantom(t)) {
        const int copies = 4 - visible[t] - s.hand[t] - (t == d);
        if (copies <= 0) continue;
        const WindowContext window{DecisionWindow::DiscardResponse, t};
        s.drawable = 0;
        if (!isLegal(s, window, {Kind::Ron})) continue;
        const double pr = std::min(params.ronTileCap, copies * params.ronAlpha *
                                   ronTileOutFactor(t, ctx.doraIndicators, params));
        const double finalPoints = detail::winPoints(s, t, false, true);
        s.drawable = 1;
        if (isLegal(s, window, {Kind::Ron})) {
            q += pr;
            a += pr * detail::winPoints(s, t, false, false);
            last += pr * finalPoints;
        } else {
            qOnly += pr;
            aOnly += pr * finalPoints;
        }
    }
    const auto mass = detail::terminalMass(q, qOnly, params.ronTotalCap, remaining);
    const double scale = q > 0 ? mass.last / q : 0;
    const double ron = mass.first * (q > 0 ? a / q : 0) +
        (1 - mass.first) * (scale * last + (qOnly > 0 ? mass.only * aOnly / qOnly : 0));
    const double survive = mass.survive;
    return (1 - pAny) * (ron + survive * draw);
}

Choice scan(const View& v, const LegalState& s, const Counts& visible,
            const EvContext& ctx, const EvParams& params, int turns,
            Choice* reach, bool abort, ScanStats& stats,
            const Counts* indicators = nullptr, bool normal = false,
            const detail::IndicatorSample& sample = {}) {
    if (reach && indicators) throw std::logic_error("riichi scan with delayed indicators");
    auto info = publicInfoOf(v);
    const auto loss = lossFor(v, s, visible, info);
    std::vector<int> tiles;
    std::vector<double> losses, probabilities, weights;
    for (int d = 0; d < kTileTypes; ++d) if (isLegal(s, drawWindow, {Kind::Discard, d})) {
        const auto risk = riskFor(loss, d);
        tiles.push_back(d);
        losses.push_back(risk.L);
        probabilities.push_back(risk.pAny);
    }
    std::vector<std::vector<double>> attacks(tiles.size());
    // Split fourth kan takes precedence over terminal settlement. Only
    // discard ron can still cost points. All indicator columns are zero.
    if (abort) {
        for (auto& row : attacks) row.push_back(0);
        return detail::bestAverage(tiles, attacks, {1}, losses);
    }
    auto column = [&](int ind, double weight) {
        weights.push_back(weight);
        auto c = ctx;
        auto pub = visible;
        if (ind >= 0) {
            ++stats.columns;
            c.doraIndicators.push_back(ind);
            ++pub[ind]; // Remove this physical copy from the future pool.
        }
        std::array<int, kTileTypes> horizons{};
        std::vector<DiscardEv> evals;
        if (turns > 0) {
            bool invalid = false;
            ++stats.discards;
            evals = evaluateDiscardsEv(s.hand, pub, c, params, turns, nullptr, &horizons, &invalid);
            if (invalid) throw std::runtime_error("invalid discard root");
        }
        // Empty-meld DP freezes red count. Reprice only forced red drops
        // with the same root horizons, leaving the reference scan intact.
        std::vector<DiscardEv> adjusted;
        for (size_t i = 0; i < tiles.size(); ++i) {
            const int d = tiles[i];
            if (turns < 0) {
                attacks[i].push_back(terminalAttack(s, d, pub, c, params, loss, probabilities[i]));
                if (normal) stats.values[std::to_string(d)] = attacks[i].back() - losses[i];
                continue;
            }
            const auto e = std::find_if(evals.begin(), evals.end(), [d](auto& x) { return x.tile == d; });
            if (e == evals.end()) throw std::runtime_error("missing legal discard");
            checkPonEv(*e);
            ++stats.horizons[horizons[d]];
            attacks[i].push_back(e->ev);
            if (normal) {
                stats.values[std::to_string(d)] = e->ev - losses[i];
                Choice corrected{d, e->ev, losses[i]};
                if (c.melds.empty() && c.closedReds[d] == s.hand[d]) {
                    if (adjusted.empty()) {
                        auto fixed = c;
                        --fixed.redFives;
                        ++stats.discards;
                        bool invalid = false;
                        adjusted = evaluateDiscardsEv(s.hand, pub, fixed, params, turns, nullptr, nullptr, &invalid);
                        if (invalid) throw std::runtime_error("invalid red sensitivity");
                    }
                    const auto it = std::find_if(adjusted.begin(), adjusted.end(), [d](auto& x) { return x.tile == d; });
                    if (it == adjusted.end()) throw std::runtime_error("missing red discard");
                    checkPonEv(*it);
                    corrected.attack = it->ev;
                }
                if (stats.redFixed.tile < 0 || corrected.value() > stats.redFixed.value())
                    stats.redFixed = corrected;
            }
            // Only single-column menzen branches can declare riichi.
            if (!reach || !isLegal(s, drawWindow, {Kind::Riichi, d})) continue;
            auto hand = s.hand, after = pub;
            --hand[d];
            ++after[d];
            auto r = c;
            ++r.ownDiscards[d];
            if (!r.melds.empty() && r.closedReds[d] > hand[d]) {
                --r.closedReds[d];
                --r.redFives;
            }
            r.riichi = true;
            ++stats.hands;
            const auto a = evaluateHand(hand, after, r, params, horizons[d]);
            checkPonEv(a);
            // Net the deposit against attack, keeping L strictly discard risk.
            Choice candidate{d, a.ev - 1000, losses[i]};
            if (reach->tile < 0 || candidate.value() > reach->value()) *reach = candidate;
            if (normal) {
                if (r.closedReds[d] > hand[d]) {
                    --r.closedReds[d];
                    --r.redFives;
                    ++stats.redFixedHands;
                    const auto corrected = evaluateHand(hand, after, r, params, horizons[d]);
                    checkPonEv(corrected);
                    candidate.attack = corrected.ev - 1000;
                }
                auto& fixed = stats.reachRedFixed;
                if (fixed.tile < 0 || candidate.value() > fixed.value()) fixed = candidate;
            }
        }
    };
    if (!sample.empty()) {
        for (auto [tile, weight] : sample) column(tile, weight);
    } else if (indicators) {
        // Sanma indicator -> dora is bijective on live types. Group copies
        // by indicator type, preserving pool depletion. L and its dora band
        // were frozen above, before the flip. Maximize only after averaging.
        for (int i = 0; i < kTileTypes; ++i)
            if ((*indicators)[i] > 0) column(i, (*indicators)[i]);
    } else column(-1, 1);
    return detail::bestAverage(tiles, attacks, weights, losses);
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

Shape shapeBefore(Json& j, const LegalState& s, const EvContext& ctx, const Counts& unseen) {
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
    waits(j, "waitBefore", before, ctx, unseen);
    return before;
}

bool compareShape(Json& j, const Shape& before, const LegalState& kan,
                  const EvContext& post, const Counts& unseen) {
    const auto after = shape(kan.hand, post);
    waits(j, "waitAfter", after, post, unseen);
    j["shantenBefore"] = before.shanten;
    j["shantenAfter"] = after.shanten;
    j["shantenDelta"] = after.shanten - before.shanten;
    j["ukeireBefore"] = before.ukeire;
    j["ukeireAfter"] = after.ukeire;
    j["ukeireDelta"] = after.ukeire - before.ukeire;
    return after.shanten == before.shanten && after.ukeire >= before.ukeire - 2;
}

struct Baseline {
    Json fields;
    Counts visible{}, unseen{};
    int n = 0, kanTurns = 0;
    Shape before{};
    Choice discard, reach;
    ScanStats stats;
};

Baseline prepare(const View& v, const LegalState& s, const EvContext& ctx,
                 const EvParams& params, bool response) {
    Baseline b;
    auto& j = b.fields;
    b.visible = visibleCounts(v);
    const auto& visible = b.visible;
    j["closedReds"] = ctx.closedReds;
    j["redFivesBefore"] = ctx.redFives;
    // Pre-discard sensitivity only, also for the delayed kakan flip.
    auto doraCounts = fullCounts(v.hand, v.melds[v.self]);
    doraCounts[kNorth] += s.nukidora;
    auto& unseen = b.unseen;
    int& n = b.n;
    int gain = 0;
    for (int r = 0; r < kTileTypes; ++r) if (!isSanmaPhantom(r)) {
        unseen[r] = 4 - visible[r] - s.hand[r];
        if (unseen[r] < 0) throw std::runtime_error("negative unseen count");
        n += unseen[r];
        gain += unseen[r] * doraCounts[scoreDoraTile(r)];
    }
    if (!n) throw std::runtime_error("empty unseen pool");
    auto horizon = [&](std::string branch, int drawable) {
        const int real = drawable / 3, budget = std::min(real, 12);
        const int dp = real ? budget : -1;
        j["realTurns" + branch] = real;
        j["budgetTurns" + branch] = budget;
        j["dpTurns" + branch] = dp;
        j["terminal" + branch] = !real;
        return dp;
    };
    b.kanTurns = horizon("Kan", s.drawable - 1);
    j["unseenTotal"] = n;
    if (response) return b;
    const int turns = horizon("Discard", s.drawable);
    j["turns"] = turns;
    j["nukiAvail"] = isLegal(s, drawWindow, {Kind::Nuki});
    j["expDoraGain"] = double(gain) / n;
    b.before = shapeBefore(j, s, ctx, unseen);
    auto& reach = b.reach;
    const auto start = Clock::now();
    b.discard = scan(v, s, visible, ctx, params, turns,
        v.menzen() ? &reach : nullptr, false, b.stats, nullptr, true);
    j["scanMs"] = elapsed(start);
    b.stats.write(j, "Discard");
    j["evaluateHandRedFixed"] = b.stats.redFixedHands;
    j["_values"] = b.stats.values;
    const auto& discard = b.discard;
    j["V_discard"] = discard.value();
    j["A_discard"] = discard.attack;
    j["L_discard"] = discard.loss;
    j["bestDiscard"] = discard.tile;
    j["riichiAvail"] = reach.tile >= 0;
    if (reach.tile >= 0) j["V_riichi"] = reach.value();

    return b;
}

void evaluate(Json& j, const View& v, const LegalState& s, int t, Kind kind,
              const EvContext& ctx, const EvParams& params, const Baseline& b,
              int sampleK, bool red = false) {
    const bool added = kind == Kind::Kakan, open = kind == Kind::Daiminkan;
    auto visible = b.visible;
    const auto& unseen = b.unseen;
    const int n = b.n;
    auto kan = s;
    auto post = ctx;
    DiscardRisk robbery;
    if (added) {
        // Ordinary discard risk misses chankan-only wins and the extra
        // han (downward bias). L sums both payments even on double ron.
        auto info = publicInfoOf(v);
        robbery = riskFor(lossFor(v, s, visible, info), t);
        j["chankanP"] = robbery.pAny;
        j["chankanC"] = robbery.L;
        j["modelNote"] = "Discard risk omits chankan-only wins and +1 han; may underestimate loss";
        auto m = std::find_if(kan.melds.begin(), kan.melds.end(), [t](const Meld& x) {
            return x.kind == MeldKind::Pon && x.tiles.front() == t;
        });
        if (m == kan.melds.end()) throw std::runtime_error("missing pon");
        m->kind = MeldKind::Kakan;
        m->tiles.push_back(t);
        --kan.hand[t];
        ++visible[t];
        if (post.closedReds[t] > kan.hand[t]) --post.closedReds[t];
    } else if (open) {
        kan.hand[t] -= 3;
        visible[t] += 3; // The called tile is already in the river.
        kan.melds.push_back({MeldKind::Daiminkan, {t,t,t,t}});
        post.closedReds[t] = 0;
        post.redFives += red;
        kan.redFives = post.redFives;
        kan.hasDrawn = true;
    } else {
        kan.hand[t] -= 4;
        visible[t] += 4;
        kan.melds.push_back({MeldKind::Ankan, {t,t,t,t}});
        post.closedReds[t] = 0;
    }
    j["chankanProb"] = added ? robbery.pAny : 0.0;
    const int remaining = 4 - visible[t] - kan.hand[t];
    if (remaining != 0 || kan.hand[t] < 0) throw std::runtime_error("invalid kan pool");
    j["unseenTileAfter"] = remaining;
    j["meldCountAfter"] = kan.melds.size();
    j["redFivesAfter"] = post.redFives;
    j["closedRedsKan"] = post.closedReds;
    j["closedRedsAfter"] = post.closedReds[t];
    ++kan.kansBy[v.self];
    ++kan.callsMade;
    --kan.drawable;
    kan.drawnFromRinshan = true;
    kan.drawnRed = false;
    kan.tempFuriten = false;
    const bool abort = j.at("fourthKan").get<bool>() && kan.kansBy[v.self] < 4;
    j["suukaikanPending"] = abort;
    j["continuationEvaluated"] = !abort;
    if (abort) j["abortValue"] = 0;
    // Keep current indicators for ankan and all rinshan wins. As in
    // the EV draw pool, future fives are type-only.
    post.melds = kan.melds;
    post.furiten = kan.riichiFuriten;
    if (!open) j["shapeKept"] = compareShape(j, b.before, kan, post, unseen);
    ScanStats stats;
    const auto start = Clock::now();
    double attack = 0, loss = 0, reachValue = 0;
    const auto sample = detail::sampleIndicators(unseen, (added || open) && !abort ? sampleK : 0);
    j["indicatorSampled"] = !sample.empty();
    j["indicatorSampleColumns"] = sample.size();
    int wins = 0, reachCopies = 0;
    bool nuki = false, another = false;
    for (int r = 0; r < kTileTypes; ++r) if (unseen[r]) {
        auto next = kan;
        next.drawnType = r;
        ++next.hand[r];
        if (isLegal(next, drawWindow, {Kind::Tsumo})) {
            const int points = detail::winPoints(kan, r, true, true);
            if (!points) throw std::runtime_error("unscored rinshan");
            wins += unseen[r];
            attack += unseen[r] * points;
            continue;
        }
        nuki |= isLegal(next, drawWindow, {Kind::Nuki});
        if (!another) for (const auto& a : legalActions(next, drawWindow))
            another |= a.kind == Kind::Ankan || a.kind == Kind::Kakan;
        auto indicators = unseen;
        --indicators[r];
        Choice riichi;
        auto best = scan(v, next, visible, post, params, b.kanTurns,
                         v.menzen() && !added && !open ? &riichi : nullptr, abort, stats,
                         added || open ? &indicators : nullptr, false, sample);
        if (riichi.tile >= 0 && riichi.value() > best.value()) {
            best = riichi;
            reachCopies += unseen[r];
            reachValue += unseen[r] * best.value();
        }
        attack += unseen[r] * best.attack;
        loss += unseen[r] * best.loss;
    }
    j["rinshanMs"] = elapsed(start);
    j["indicatorColumns"] = stats.columns;
    stats.write(j, "Kan");
    j["rinshanNukiAvail"] = nuki;
    j["rinshanKanAvail"] = another;
    j["rinshanWinCopies"] = wins;
    j["rinshanWinProb"] = double(wins) / n;
    attack /= n;
    loss /= n;
    if (added) {
        j["V_kakanAfter"] = attack - loss;
        // Declaration risk enters exactly once, before the replacement draw.
        attack *= 1 - robbery.pAny;
        loss = robbery.L + (1 - robbery.pAny) * loss;
    } else if (!open) {
        j["riichiAnkanMass"] = double(reachCopies) / n;
        // Conditional mean in points. Multiply by riichiAnkanMass for
        // the contribution across all replacement draws.
        if (reachCopies) j["V_riichiAnkan"] = reachValue / reachCopies;
    }
    const double value = attack - loss;
    j["A_kan"] = attack;
    j["L_kan"] = loss;
    if (open) {
        j["V_daiminkan"] = value;
        return;
    }
    const auto discard = b.discard, reach = b.reach;
    const double best = reach.tile < 0 ? discard.value() : std::max(discard.value(), reach.value());
    const double diff = value - discard.value(), vsBest = value - best;
    if (!std::isfinite(diff * diff)) throw std::runtime_error("nonfinite diff");
    j[added ? "V_kakan" : "V_ankan"] = value;
    const double fixed = (b.stats.redFixed.tile < 0 ? discard : b.stats.redFixed).value();
    j["diffRedFixed"] = value - fixed;
    if (!added) {
        const auto& r = b.stats.reachRedFixed;
        if (r.tile >= 0) j["V_riichiRedFixed"] = r.value();
        j["diffRedFixedVsBest"] = value - (r.tile < 0 ? fixed : std::max(fixed, r.value()));
    }
    if (added) {
        const double after = j.at("V_kakanAfter");
        // L is unconditional. Vary the conditional total payment independently.
        // The absolute 1% / 8000 pt stress is illustrative, including at p=0.
        auto scenario = [&](double p, double payment) {
            const double v = (1 - p) * after - p * payment;
            return Json{{"p", p}, {"conditionalPayment", payment}, {"V_kakan", v},
                        {"diffVsBest", v - best}};
        };
        j["chankanStress"] = scenario(0.01, 8000);
        auto& grid = j["chankanGrid"] = Json::array();
        if (robbery.pAny > 0) {
            const double payment = robbery.L / robbery.pAny;
            for (double pf : {0.5, 1., 1.5, 2.})
                for (double cf : {0.5, 1., 1.5, 2.})
                    grid.push_back(scenario(std::min(1., pf * robbery.pAny), cf * payment));
        }
        j["flipMargin"] = vsBest; // extra C + extra p * V_after in points to reach equality
        for (double factor : {1.5, 2.0}) {
            const double p = std::min(1.0, factor * robbery.pAny);
            const double c = robbery.L * (robbery.pAny > 0 ? p / robbery.pAny : factor);
            const double scaled = (1 - p) * after - c;
            j[factor == 1.5 ? "chankan1_5x" : "chankan2x"] = {
                {"p", p}, {"C", c}, {"V_kakan", scaled}, {"flip", (scaled > best) != (vsBest > 0)},
                {"margin", vsBest - ((c - robbery.L) + (p - robbery.pAny) * after)}};
        }
    }
    j["diff"] = diff;
    j["diffVsBest"] = vsBest;
    j[added ? "wouldKakan" : "wouldAnkan"] = vsBest > 0;
    j["disagreeSimple"] = (vsBest > 0) != j.at("shapeKept").get<bool>();
}

const char* actionName(ActType a) {
    switch (a) {
        case ActType::Discard: return "discard";
        case ActType::Riichi: return "riichi";
        case ActType::Tsumo: return "tsumo";
        case ActType::Ron: return "ron";
        case ActType::Pon: return "pon";
        case ActType::Daiminkan: return "daiminkan";
        case ActType::Ankan: return "ankan";
        case ActType::Kakan: return "kakan";
        case ActType::Nuki: return "nuki";
        case ActType::Kyushu: return "kyushu";
        case ActType::Pass: return "pass";
        case ActType::None: return "none";
    }
    throw std::runtime_error("unknown action");
}
} // namespace

void KanShadow::draw(const View& v, const EvContext& ctx, const EvParams& params) {
    ++drawId;
    const auto s = legalStateFor(v);
    std::optional<Baseline> baseline;
    bool ankan = false, kakan = false;
    for (auto a : legalActions(s, drawWindow)) {
        const bool added = a.kind == Kind::Kakan;
        if (!added && a.kind != Kind::Ankan) continue;
        ankan |= !added;
        kakan |= added;
        auto j = opportunity(v, s, added ? "kakan" : "ankan", a.tileType);
        j["indicatorSampleK"] = indicatorSampleK;
        // At D=3 only the replacement branch has exhaustive settlement.
        // Preserve raw signs for audit, but never count them as recommendations.
        const bool mismatch = s.drawable == 3;
        j["terminalMismatch"] = mismatch;
        if (s.riichi) {
            ++riichiAnkanOpp;
        } else {
            ++(added ? kakanOpp : ankanOpp);
            const auto start = Clock::now();
            try {
                const bool reused = baseline.has_value();
                if (!reused) baseline = prepare(v, s, ctx, params, false);
                j.update(baseline->fields);
                j["scanReused"] = reused;
                if (reused) {
                    j["scanMs"] = 0;
                    j["evaluateDiscardsEvDiscard"] = j["evaluateHandDiscard"] = 0;
                    j["evaluateHandRedFixed"] = 0;
                }
                evaluate(j, v, s, a.tileType, a.kind, ctx, params, *baseline, indicatorSampleK);
                const double diff = j.at("diff").get<double>();
                (added ? kakanDiffSum : diffSum) += diff;
                (added ? kakanDiffSqSum : diffSqSum) += diff * diff;
                if (added) {
                    wouldKakan += !mismatch && j.at("wouldKakan").get<bool>();
                    ++kakanShadowOk;
                } else {
                    wouldAnkan += !mismatch && j.at("wouldAnkan").get<bool>();
                    shapeKept += j.at("shapeKept").get<bool>();
                    disagreeSimple += j.at("disagreeSimple").get<bool>();
                    ++shadowOk;
                }
            } catch (const std::exception& e) {
                j["failure"] = e.what();
                ++(added ? kakanShadowFail : shadowFail);
            }
            const double ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
            totalMs += ms;
            maxMs = std::max(maxMs, ms);
            j["ms"] = ms;
        }
        pending.push_back(std::move(j));
    }
    drawTurnsWithCandidate += ankan || kakan;
    ankanTurns += ankan;
    kakanTurns += kakan;
}

void KanShadow::commit(const Action& action) {
    if (pending.empty()) return;
    const bool response = pending.front().at("kind") == "daiminkan";
    const bool priority = action.type == ActType::Tsumo || action.type == ActType::Kyushu ||
                          action.type == ActType::Nuki || action.type == ActType::Ron;
    const bool comparable = !response && !pending.front().value("terminalMismatch", false) &&
                            !pending.front().at("riichi").get<bool>() &&
                            (action.type == ActType::Discard || action.type == ActType::Riichi);
    comparableTurns += comparable;
    priorityTurns += !response && priority;
    for (auto& j : pending) {
        // Negative response IDs keep the draw sequence gap-free.
        j["decisionId"] = response ? -daiminkanOpp : drawId;
        j["runId"] = runId;
        j["runKey"] = runKey;
        if (action.type == ActType::Riichi && j.contains("_values"))
            j["V_currentTileBasis"] = "ordinaryDiscard";
        if (j.contains("_values")) {
            const auto key = std::to_string(action.tileType);
            if ((action.type == ActType::Discard || action.type == ActType::Riichi) &&
                j["_values"].contains(key)) j["V_currentTile"] = j["_values"][key];
            j.erase("_values");
        }
        j["candidateCount"] = pending.size();
        j["currentAction"] = actionName(action.type);
        j["currentTile"] = action.tileType;
        j["priorityAction"] = priority;
        j["comparable"] = comparable;
        if (comparable && !j.contains("failure")) {
            const bool added = j.at("kind") == "kakan";
            ++(added ? comparableKakanCandidates : comparableAnkanCandidates);
            (added ? comparableKakanDiffSum : comparableAnkanDiffSum) += j.at("diff").get<double>();
        }
        wouldAnkanComparable += comparable && j.value("wouldAnkan", false);
        wouldKakanComparable += comparable && j.value("wouldKakan", false);
        out << j.dump() << '\n';
    }
    pending.clear();
}

void KanShadow::discard(const View& v, int discarder, PhysTile tile, bool declaration,
                        const EvContext& ctx, const EvParams& params, bool ponEnabled) {
    const auto s = legalStateFor(v);
    const WindowContext w{DecisionWindow::DiscardResponse, tile.type, tile.red, declaration};
    if (!isLegal(s, w, {Kind::Daiminkan})) return;
    ++daiminkanOpp;
    auto j = opportunity(v, s, "daiminkan", tile.type);
    j["indicatorSampleK"] = indicatorSampleK;
    const bool ron = isLegal(s, w, {Kind::Ron});
    daiminkanRonAvail += ron;
    j["daiminkanRonAvail"] = ron;
    j["discarder"] = discarder;
    j["daiminkanComparable"] = false;
    // Seat distance in draw order. No intervening calls or replacements.
    const int distance = (v.self - discarder + 3) % 3;
    const int passTurns = (s.drawable + 3 - distance) / 3;
    const int ponTurns = s.drawable / 3;
    const int kanTurns = (s.drawable - 1) / 3;
    j["seatDistance"] = distance;
    j["realTurnsPass"] = passTurns;
    j["realTurnsPon"] = ponTurns;
    j["realTurnsDaiminkan"] = kanTurns;
    auto scores = v.scores;
    std::sort(scores.begin(), scores.end());
    const int gap = scores[1] - s.score;
    const bool last = j.at("rank") == 3 && gap >= 15000;
    const bool split = j.at("totalKans") == 3 && s.kansBy[v.self] < 3;
    const bool eligible = last || split;
    // Pon/pass keep a DP horizon of at least 1, while daiminkan enters
    // terminal settlement at drawable <= 3. Exclude those comparisons.
    const bool mismatch = s.drawable <= 3;
    j["terminalMismatch"] = mismatch;
    daiminkanEligible += eligible;
    daiminkanEligibleLast += last;
    daiminkanEligibleSuukaikan += split;
    daiminkanOverlap += last && split;
    daiminkanRonPriority += ron;
    j.update({{"gapToSecond", gap}, {"eligible", eligible}, {"eligibleLast", last},
              {"eligibleSuukaikan", split}, {"overlap", last && split}, {"ronPriority", ron},
              {"ponEnabled", ponEnabled}, {"calledRed", tile.red}});
    if (split) j["requiresHanchanComparison"] = true;
    // Zero continuation for a split fourth kan is a hand-level convention.
    // Adoption needs a separate hanchan comparison including the next deal.
    if (eligible && !ron) {
        const auto start = Clock::now();
        try {
            if (!isLegal(s, w, {Kind::Pon}) || !isLegal(s, w, {Kind::Pass}))
                throw std::runtime_error("missing legal alternative");
            const auto b = prepare(v, s, ctx, params, true);
            j.update(b.fields);
            auto info = publicInfoOf(v);
            const auto loss = lossFor(v, s, b.visible, info);
            const auto pon = decidePonEv(loss, ctx, tile.type, tile.red, params,
                                         evTurnsAhead(v), false, true);
            j["filter"] = pon.filter;
            if (!pon.ok) throw std::runtime_error(pon.failure);
            const double current = ponEnabled && pon.filter && pon.wouldPon() ? pon.best.call : pon.stay;
            j["V_pass"] = pon.stay;
            j["V_pon"] = pon.best.call;
            j["ponTurns"] = pon.turns;
            j["realMinusPonTurns"] = {{"pass", passTurns - pon.turns},
                                      {"pon", ponTurns - pon.turns},
                                      {"daiminkan", kanTurns - pon.turns}};
            j["wouldPon"] = pon.wouldPon();
            j["V_current"] = current;
            evaluate(j, v, s, tile.type, Kind::Daiminkan, ctx, params, b, indicatorSampleK, tile.red);
            const double value = j.at("V_daiminkan");
            const double diff = value - std::max(pon.stay, pon.best.call);
            const double vsCurrent = value - current;
            if (!std::isfinite(diff * diff + vsCurrent * vsCurrent))
                throw std::runtime_error("nonfinite daiminkan comparison");
            j["diff"] = diff;
            j["diffVsCurrent"] = vsCurrent;
            j["wouldDaiminkan"] = diff > 0;
            j["wouldDaiminkanVsCurrent"] = vsCurrent > 0;
            if (!mismatch) {
                j["daiminkanComparable"] = true;
                ++daiminkanComparable;
                daiminkanComparableDiffSum += diff;
                daiminkanComparableCurrentDiffSum += vsCurrent;
                wouldDaiminkan += diff > 0;
                wouldDaiminkanVsCurrent += vsCurrent > 0;
            }
            daiminkanDiffSum += diff;
            daiminkanDiffSqSum += diff * diff;
            daiminkanCurrentDiffSum += vsCurrent;
            daiminkanCurrentDiffSqSum += vsCurrent * vsCurrent;
            ++daiminkanShadowOk;
        } catch (const std::exception& e) {
            j["failure"] = e.what();
            ++daiminkanShadowFail;
        }
        j["ms"] = elapsed(start);
    }
    pending.push_back(std::move(j));
}

void KanShadow::summary(std::ostream& os) const {
    os << "kanShadow ankanOpp=" << ankanOpp << " riichiAnkanOpp=" << riichiAnkanOpp
       << " kakanOpp=" << kakanOpp << " daiminkanOpp=" << daiminkanOpp
       << " daiminkanEligible=" << daiminkanEligible
       << " daiminkanEligibleLast=" << daiminkanEligibleLast
       << " daiminkanEligibleSuukaikan=" << daiminkanEligibleSuukaikan
       << " daiminkanOverlap=" << daiminkanOverlap
       << " daiminkanRonPriority=" << daiminkanRonPriority
       << " daiminkanShadowOk=" << daiminkanShadowOk
       << " daiminkanShadowFail=" << daiminkanShadowFail
       << " wouldDaiminkan=" << wouldDaiminkan
       << " wouldDaiminkanVsCurrent=" << wouldDaiminkanVsCurrent
       << " daiminkanDiffSum=" << daiminkanDiffSum
       << " daiminkanDiffSqSum=" << daiminkanDiffSqSum
       << " daiminkanCurrentDiffSum=" << daiminkanCurrentDiffSum
       << " daiminkanCurrentDiffSqSum=" << daiminkanCurrentDiffSqSum
       << " daiminkanRonAvail=" << daiminkanRonAvail << " shadowOk=" << shadowOk
       << " shadowFail=" << shadowFail << " wouldAnkan=" << wouldAnkan
       << " shapeKept=" << shapeKept << " disagreeSimple=" << disagreeSimple
       << " diffSum=" << diffSum << " diffSqSum=" << diffSqSum
       << " totalMs=" << totalMs << " maxMs=" << maxMs
       << " drawTurnsWithCandidate=" << drawTurnsWithCandidate
       << " ankanTurns=" << ankanTurns
       << " kakanTurns=" << kakanTurns
       << " comparableTurns=" << comparableTurns
       << " comparableAnkanCandidates=" << comparableAnkanCandidates
       << " comparableKakanCandidates=" << comparableKakanCandidates
       << " priorityTurns=" << priorityTurns
       << " wouldAnkanComparable=" << wouldAnkanComparable
       << " wouldKakanComparable=" << wouldKakanComparable
       << " kakanShadowOk=" << kakanShadowOk
       << " kakanShadowFail=" << kakanShadowFail
       << " wouldKakan=" << wouldKakan
       << " kakanDiffSum=" << kakanDiffSum
       << " kakanDiffSqSum=" << kakanDiffSqSum
       << " comparableAnkanDiffSum=" << comparableAnkanDiffSum
       << " comparableKakanDiffSum=" << comparableKakanDiffSum
       << " daiminkanComparable=" << daiminkanComparable
       << " daiminkanComparableDiffSum=" << daiminkanComparableDiffSum
       << " daiminkanComparableCurrentDiffSum=" << daiminkanComparableCurrentDiffSum << '\n';
}
} // namespace sim
