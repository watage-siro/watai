#include "kan_shadow.h"
#include "players.h"

#include <cmath>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <nlohmann/json.hpp>

using namespace sim;
using Json = nlohmann::json;

namespace {
void check(bool ok, const char* msg) {
    if (!ok) throw std::runtime_error(msg);
}

View draw(std::initializer_list<int> types) {
    View v;
    v.scores = {35000,35000,35000};
    v.drawable = 3;
    v.ownDraws = v.liveDraws = v.draws[0] = 15;
    v.hasDrawn = true;
    v.doraIndicators = {33};
    for (int t : types) v.hand.push_back({t});
    v.drawn = v.hand.back();
    return v;
}

struct Fixture {
    std::ostringstream stream;
    KanShadow shadow;
    EvProfile profile = evSimProfile();

    explicit Fixture(int k = 0) : shadow(stream, 0, k) {
        profile.kanShadow = &shadow;
        profile.params.cachePow2 = 10;
    }
    Json run(const View& v) {
        EvPlayer(profile).onDraw(v);
        auto j = Json::parse(stream.str());
        if (j.contains("diff")) {
            const double v = j["A_kan"].get<double>() - j["L_kan"].get<double>();
            const double d = j["A_discard"].get<double>() - j["L_discard"].get<double>();
            const double best = std::max(d, j.value("V_riichi", d));
            check(j["diff"] == v - d && j["diffVsBest"] == v - best &&
                  j[j["kind"] == "ankan" ? "wouldAnkan" : "wouldKakan"] == (v > best),
                  "attack, loss and best alternative");
            check(j["rinshanWinProb"] == j["rinshanWinCopies"].get<double>() /
                  j["unseenTotal"].get<int>(), "rinshan probability");
        }
        return j;
    }
};
}

int main() {
    {
        sanma::Counts pool{};
        pool[9] = 2;
        pool[10] = pool[11] = 3;
        pool[12] = 4;
        pool[13] = 1;
        // Eligible mass 12 in order 12,10,11,9. Midpoints 3,9.
        auto a = detail::sampleIndicators(pool, 2);
        check(a == detail::sampleIndicators(pool, 2) && a.size() == 2 &&
              a[0].first == 12 && a[1].first == 11, "deterministic weighted selection");
        check(std::abs(a[0].second - 4.0*13/7) < 1e-12 &&
              std::abs(a[0].second + a[1].second - 13) < 1e-12, "indicator weight conservation");
        check(detail::sampleIndicators(pool, 0).empty() &&
              detail::sampleIndicators(pool, 5).empty() &&
              detail::sampleIndicators(pool, 6).empty(), "exact indicator mode");
        pool[10] = pool[11] = 2;
        auto all = detail::sampleIndicators(pool, 4);
        check(all.size() == 4 && all[0].first == 12 && all[1].first == 9 &&
              all[2].first == 10 && all[3].first == 11, "distinct common columns");
        pool[9] = 1;
        check(detail::sampleIndicators(pool, 4).empty(), "too few common columns");
    }
    {
        Fixture f;
        auto v = draw({27,27,27,27,31,31,31,31,9,10,11,18,19,30});
        EvPlayer(f.profile).onDraw(v);
        std::istringstream lines(f.stream.str());
        Json a,b;
        lines >> a >> b;
        check(f.shadow.ankanOpp == 2 && f.shadow.shadowOk == 2 &&
              a["tile"] == 27 && b["tile"] == 31, "both ankan candidates");
        check(a["decisionId"] == b["decisionId"] && a["candidateCount"] == 2 &&
              b["candidateCount"] == 2 && f.shadow.drawTurnsWithCandidate == 1 &&
              f.shadow.ankanTurns == 1, "one decision per draw");
        check(a["unseenTotal"] == 93 && a["nukiAvail"] && a["rinshanKanAvail"] &&
              a["rinshanNukiAvail"], "unseen and alternatives");
        check(a["diff"] == a["V_ankan"].get<double>() - a["V_discard"].get<double>(),
              "value difference");
        check(!a["scanReused"] && b["scanReused"] && b["scanMs"] == 0 &&
              a["V_discard"] == b["V_discard"] && b["evaluateDiscardsEvDiscard"] == 0 &&
              b["evaluateHandRedFixed"] == 0,
              "exact scan reuse");
        Fixture comparable;
        v.drawable = 4;
        v.drawn = v.hand.back() = {29}; // no priority nuki
        EvPlayer(comparable.profile).onDraw(v);
        std::istringstream rows(comparable.stream.str());
        rows >> a >> b;
        check(comparable.shadow.comparableAnkanDiffSum ==
              a["diff"].get<double>() + b["diff"].get<double>(), "ankan comparable sum");
        check(comparable.shadow.comparableTurns == 1 &&
              comparable.shadow.comparableAnkanCandidates == 2 &&
              !comparable.shadow.comparableKakanCandidates, "two evaluated candidates on one turn");
    }
    auto tenpai = draw({27,27,27,9,10,11,18,19,20,24,25,26,31,27});
    {
        Fixture f;
        auto v = tenpai;
        v.riichi[0] = true;
        auto j = f.run(v);
        check(f.shadow.riichiAnkanOpp == 1 && !f.shadow.ankanOpp && !f.shadow.shadowOk &&
              !j["comparable"] && !j.contains("V_ankan") && !j.contains("ms"), "locked ankan count only");
    }
    {
        Fixture f;
        auto j = f.run(tenpai);
        check(j["rinshanWinCopies"] == 3 && j["waitAfter"]["types"] == 1 &&
              j["waitAfter"]["copies"] == 3 && j["riichiAvail"] &&
              j.contains("V_riichi"), "single wait and riichi alternative");
    }
    {
        Fixture f;
        auto v = draw({0,0,0,0,9,10,11,19,20,21,29});
        v.melds[0].push_back({MeldKind::Pon, {{17},{17},{17}}, 1, 17});
        auto j = f.run(v);
        check(j["waitAfter"]["copies"] == 3 && j["rinshanWinCopies"] == 3 &&
              j["unseenTotal"] == 93, "rinshan-only win and meld visibility");
        check(!j["riichiAvail"] && !j.contains("V_riichi"), "open hand cannot riichi");

        // Split fourth kan: discard 1p is safe against both opponents,
        // so only the three winning draws contribute to V_ankan.
        for (int t : {8,27,32})
            v.melds[1].push_back({MeldKind::Ankan, {{t},{t},{t},{t}}});
        for (int p : {1,2}) {
            v.rivers[p].push_back({9});
            ++v.discardCounts[p][9];
        }
        v.doraIndicators = {33,33,33,33};
        Fixture fourth;
        auto a = fourth.run(v);
        // Dealer, 1 han 60 fu, 1000 from each opponent.
        check(a["suukaikanPending"] && a["rinshanWinCopies"] == 3 &&
              std::abs(a["V_ankan"].get<double>() * a["unseenTotal"].get<int>() - 3 * 2000) < 1e-8,
              "rinshan-only tsumo receipts");

        // 6 han: rinshan, two Wests including the draw, nukied North
        // counted twice (West indicator), and a red five.
        v.hand[7] = {22, true}; // 234s -> 345s
        v.nuki[0] = 1;
        v.doraIndicators = {28,29,33,33};
        Fixture bonus;
        auto b = bonus.run(v);
        check(b["rinshanWinCopies"] == 2 &&
              std::abs(b["V_ankan"].get<double>() * b["unseenTotal"].get<int>() - 2 * 12000) < 1e-8,
              "rinshan-only dora stacking");
    }
    {
        auto v = tenpai;
        v.nuki[0] = 2;
        Fixture own, other;
        auto a = own.run(v);
        v.nuki = {0,2,0};
        auto b = other.run(v);
        // Four unseen West indicators, two extra North dora each.
        check(a["unseenTotal"] == 91 && b["unseenTotal"] == 91 &&
              std::abs(a["expDoraGain"].get<double>() - b["expDoraGain"].get<double>() - 8.0/91) < 1e-12,
              "only own nukied Norths gain indicator dora");
    }
    {
        Fixture f;
        auto v = draw({28,28,28,9,10,11,19,20,21,31,28});
        v.melds[0].push_back({MeldKind::Ankan, {{0},{0},{0},{0}}});
        v.doraIndicators = {33,33};
        v.drawable = 4;
        // Ankan now retains menzen for scoring as well as legality.
        for (bool pon : {false, true}) {
            Fixture closed;
            closed.profile.pon = pon;
            auto j = closed.run(v);
            check(j["riichiAvail"] && !j.contains("riichiEvalLimited") && j.contains("V_riichi") &&
                  j["currentAction"] == "riichi" && j["comparable"], "closed kan riichi");
            check(j.contains("V_currentTile") && j["V_currentTileBasis"] == "ordinaryDiscard",
                  "riichi action retains ordinary discard value");
            auto off = closed.profile;
            off.kanShadow = nullptr;
            check(EvPlayer(off).onDraw(v).type == ActType::Riichi, "closed kan policy OFF");
        }
        auto won = v;
        won.drawn = won.hand.back() = {31};
        won.riichi[0] = true;
        for (bool pon : {false, true}) for (bool phase5 : {false, true}) {
            auto profile = evSimProfile();
            profile.pon = pon;
            profile.phase5 = phase5;
            const auto expected = pon || phase5 ? ActType::Tsumo : ActType::Discard;
            check(EvPlayer(profile).onDraw(won).type == expected, "legacy locked tsumo gate");
            Fixture logged;
            profile.kanShadow = &logged.shadow;
            check(EvPlayer(profile).onDraw(won).type == expected, "logged locked tsumo gate");
        }
        // Keep the original yakuhai fixture as a separate scoring check.
        auto original = draw({27,27,27,9,10,11,18,19,20,31,27});
        original.melds = v.melds;
        original.doraIndicators = v.doraIndicators;
        Fixture prior;
        auto logged = prior.run(original);
        check(logged["riichiAvail"] && !logged.contains("riichiEvalLimited") &&
              logged.contains("V_riichi"), "prior closed kan permits riichi evaluation");
        // Force high reach ron mass to exercise the post-rinshan branch.
        Fixture rinshan;
        rinshan.profile.params.ronAlphaRiichi = 1;
        rinshan.profile.params.ronTotalCap = rinshan.profile.params.ronTileCap = 1;
        auto later = v;
        later.drawable = 4;
        auto r = rinshan.run(later);
        check(r["riichiAnkanMass"].get<double>() > 0 && r.contains("V_riichiAnkan"),
              "post-rinshan riichi selected");
        // Three White draws win dealer haneman (menzen tsumo, rinshan,
        // four dora, 6000 from each). All other draws reach.
        const double mass = r["riichiAnkanMass"].get<double>();
        check(mass == 88.0 / 91 && r["rinshanWinCopies"] == 3 &&
              std::abs(r["V_ankan"].get<double>() - mass * r["V_riichiAnkan"].get<double>()
                       - 3.0 / 91 * 12000) < 1e-8, "conditional riichi mean and mass");
        sanma::EvContext ctx;
        ctx.melds = toScoreMelds(v.melds[0]);
        Counts h{};
        for (int t : {8,9,17,18,26,27,28,29,31,32}) ++h[t];
        check(sanma::evShanten(h, ctx) == 6 && sanma::shantenStandardFor(h, 3) == 6,
              "fixed shape ignores kokushi");
        h = {};
        for (int t : {8,9,17,18,26}) h[t] = 2;
        check(sanma::evShanten(h, ctx) == 2 && sanma::shantenStandardFor(h, 3) == 2,
              "fixed shape ignores chiitoitsu");
        v.hand.erase(v.hand.begin()+3, v.hand.begin()+6);
        v.melds[0].push_back({MeldKind::Pon, {{17},{17},{17}}, 1, 17});
        f.profile.pon = true;
        auto j = f.run(v);
        check(!j["riichiAvail"] && !j.contains("V_riichi") && j["currentAction"] == "discard" &&
              j["comparable"], "pon and ankan disable riichi");
    }
    {
        Fixture f;
        auto v = tenpai;
        for (int t : {0,8,32})
            v.melds[1].push_back({MeldKind::Ankan, {{t},{t},{t},{t}}});
        v.doraIndicators = {33,33,33,33};
        auto j = f.run(v);
        check(j["fourthKan"] && j["suukaikanPending"] && j["abortValue"] == 0 &&
              j["rinshanWinCopies"] == 3, "split fourth kan");
    }
    {
        Fixture f;
        auto v = tenpai;
        v.doraIndicators = {27}; // inconsistent public pool, fifth East
        auto j = f.run(v);
        check(f.shadow.shadowFail == 1 && !f.shadow.shadowOk && j.contains("failure") &&
              !j.contains("diff") && !f.shadow.comparableAnkanCandidates, "failed observation");
    }
    {
        Fixture f;
        auto v = draw({0,9,10,11,18,19,20,24,25,26,31});
        v.melds[0].push_back({MeldKind::Pon, {{0},{0},{0}}, 1, 0});
        v.drawable = 4;
        auto row = f.run(v);
        check(f.shadow.comparableKakanDiffSum == row["diff"], "kakan comparable sum");
        check(row["kind"] == "kakan" && f.shadow.kakanOpp == 1 &&
              f.shadow.comparableKakanCandidates == 1, "independent kakan");
    }
    {
        Fixture f;
        auto v = draw({9,9,9,10,11,18,19,20,31,31,31,29,29});
        v.hasDrawn = false;
        v.drawn = {};
        v.scores = {20000,35000,50000};
        v.rivers[1].push_back({9});
        v.discardCounts[1][9]++;
        EvPlayer(f.profile).onDiscard(v, 1, {9}, false);
        auto j = Json::parse(f.stream.str());
        check(f.shadow.daiminkanOpp == 1 && f.shadow.daiminkanRonAvail == 1 &&
              j["ronPriority"] && !j.contains("V_pass") && f.shadow.daiminkanRonPriority == 1 &&
              j["currentAction"] == "ron" && j["daiminkanRonAvail"] && j["gapToSecond"] == 15000, "ron priority");
        check(!j["daiminkanComparable"] && !f.shadow.daiminkanComparable, "ron excluded");
    }
    {
        Fixture f;
        f.profile.params.ronModel = false;
        auto j = f.run(tenpai);
        check(j["realTurnsDiscard"] == 1 && j["realTurnsKan"] == 0 &&
              j["dpTurnsDiscard"] == 1 && j["dpTurnsKan"] == -1 && j["terminalKan"],
              "D=3 replacement exhausts own draws");
        auto s = legalStateFor(tenpai);
        s.hand[27] -= 4;
        s.melds.push_back({MeldKind::Ankan, {27,27,27,27}});
        const double p = 3.0 / 93;
        const double bound = p * detail::winPoints(s, 31, true, true) + (1-p)*1500;
        check(j["A_kan"].get<double>() <= bound + 1e-8 && j["A_kan"].get<double>() > 1000,
              "only replacement wins and survival-weighted exhaustive receipts");
    }
    {
        auto v = draw({27,27,27,27,31});
        for (int t : {0,8,32})
            v.melds[0].push_back({MeldKind::Ankan, {{t},{t},{t},{t}}});
        v.doraIndicators = {33,33,33,33};
        for (int d : {1,2,4,5,7,8,37,38,40}) {
            Fixture f;
            v.drawable = d;
            auto j = f.run(v);
            const int normal = d/3, kan = (d-1)/3;
            check(j["realTurnsDiscard"] == normal && j["realTurnsKan"] == kan &&
                  j["budgetTurnsDiscard"] == std::min(12, normal) &&
                  j["budgetTurnsKan"] == std::min(12, kan) &&
                  j["terminalDiscard"] == (normal == 0) && j["terminalKan"] == (kan == 0) &&
                  j["dpTurnsDiscard"] == (normal ? std::min(12, normal) : -1) &&
                  j["dpTurnsKan"] == (kan ? std::min(12, kan) : -1), "wall boundaries");
            check(j["fourthKan"] && !j["suukaikanPending"] && j["continuationEvaluated"],
                  "own fourth kan continues");
        }
    }
    {
        Fixture f;
        auto v = draw({9,9,9,9,10,11,18,19,20,24,25,26,31,31});
        auto first = v;
        first.hand[0] = {12};
        EvPlayer(f.profile).onDraw(first);
        auto j = f.run(v);
        check(j["decisionId"] == 2 && j["currentAction"] == "tsumo" && j["priorityAction"] &&
              !j["comparable"] && f.shadow.priorityTurns == 1, "tsumo priority and draw ID");
    }
    {
        auto v = draw({27,27,27,27,9,11,13,15,17,18,20,22,24,26});
        for (int t : {0,8,32})
            v.melds[1].push_back({MeldKind::Ankan, {{t},{t},{t},{t}}});
        v.doraIndicators = {33,33,33,33};
        v.riichi[2] = true;
        Fixture f;
        auto j = f.run(v);
        check(j["terminalKan"] && j["suukaikanPending"] && !j["continuationEvaluated"] &&
              j["rinshanWinCopies"] == 0 && j["A_kan"] == 0 && j["L_kan"].get<double>() > 0 &&
              j["V_ankan"] == -j["L_kan"].get<double>(), "abort precedes terminal, retains L");
    }
    {
        auto v = draw({9,10,11,18,19,20,22,23,24,27,27,27,29});
        auto s = legalStateFor(v);
        sanma::ScoreContext sc;
        sc.tsumo = true;
        sc.doraIndicators = s.doraIndicators;
        auto w = sanma::scoreHand(s.hand, {}, 29, sc);
        check(w.win && !w.yakuman && detail::winPoints(s, 29, true, true) ==
              sanma::paymentsFor(w.han+1, w.fu, true, true, 0).total, "rinshan extra han");
        check(detail::winPoints(s, 28, true, true) == 0, "incomplete shape");
        s = legalStateFor(draw({31,31,31,32,32,32,33,33,33,9,10,11,29}));
        w = sanma::scoreHand(s.hand, {}, 29, sc);
        check(w.yakuman && detail::winPoints(s, 29, true, true) == w.totalPoints,
              "yakuman unchanged");
    }
    {
        using namespace sanma;
        const WindowContext window{DecisionWindow::KanResponse, 11, false, false, KanKind::Kakan};
        for (int p : {1,2}) {
            auto v = draw({9,10,19,20,21,23,24,25,29,29});
            v.self = p;
            v.hasDrawn = false;
            v.drawn = {};
            int t = p == 1 ? 17 : 0;
            v.melds[p].push_back({MeldKind::Pon, {{t},{t},{t}}, 0, t});
            auto s = legalStateFor(v);
            check(!isLegal(s, {DecisionWindow::DiscardResponse, 11}, {LegalActionKind::Ron}),
                  "ordinary discard lacks chankan yaku");
            check(!detail::winPoints(s, 11, false, false) &&
                  isLegal(s, window, {LegalActionKind::Ron}) &&
                  detail::winPoints(s, 11, false, true) == paymentsFor(1, 30, false, false, 0).total,
                  "both opponents can ron with chankan alone");
            ++s.ownDiscardCounts[11];
            check(!isLegal(s, window, {LegalActionKind::Ron}), "furiten blocks chankan");
        }
    }
    {
        auto best = detail::bestAverage({9,10}, {{100,0},{60,60}}, {0.5,0.5}, {0,0});
        check(best.tile == 10 && best.value() == 60, "maximize after averaging");
    }
    for (bool red : {false, true}) {
        auto v = draw({13,9,10,11,19,20,21,23,24,25,29});
        v.hand[0].red = red;
        v.melds[0].push_back({MeldKind::Pon, {{13,!red},{13},{13}}, 1, 13});
        v.drawable = red ? 4 : 3;
        // River histories include called tiles. Use synthetic genbutsu
        // histories only, without counting a fifth physical copy.
        if (red) for (int p : {1,2}) ++v.discardCounts[p][13];
        Fixture f;
        auto j = f.run(v);
        check(f.shadow.kakanShadowOk == 1 && j["meldCountAfter"] == 1 &&
              j["redFivesAfter"] == 1 && j["redFives"] == 1 && j["closedRedsAfter"] == 0 &&
              j["unseenTileAfter"] == 0 && j["rinshanWinCopies"] == 3, "red pon replacement");
        const double p = j["chankanP"], c = j["chankanC"], after = j["V_kakanAfter"];
        check(std::abs(j["V_kakan"].get<double>() + c - (1-p)*after) < 1e-8, "robbery first");
        check(j.contains("V_currentTile") && j.contains("runId") && j["indicatorColumns"] > 0 &&
              j["scanMs"] >= 0 && j["rinshanMs"] >= 0 && j["evaluateDiscardsEvDiscard"] == 1 &&
              j["evaluateDiscardsEvKan"] == (red ? j["indicatorColumns"] : Json(0)),
              "kakan accounting");
        if (red) {
            Fixture exact(34), sampled(3);
            auto full = exact.run(v), small = sampled.run(v);
            check(j["indicatorSampleK"] == 0 && full["indicatorSampleK"] == 34 &&
                  !full["indicatorSampled"] && full["indicatorColumns"] == j["indicatorColumns"] &&
                  full["A_kan"] == j["A_kan"] && full["L_kan"] == j["L_kan"] &&
                  full["diff"] == j["diff"], "large K exact kakan");
            check(small["indicatorSampleK"] == 3 && small["indicatorSampled"] &&
                  small["indicatorSampleColumns"] == 3 && small["indicatorColumns"] == 3*25 &&
                  small["evaluateDiscardsEvKan"] == small["indicatorColumns"] &&
                  small["V_discard"] == j["V_discard"], "sampled kakan columns");
        }
        for (double factor : {1.5,2.0}) {
            auto x = j[factor == 1.5 ? "chankan1_5x" : "chankan2x"];
            const double value = (1-factor*p)*after-factor*c;
            check(std::abs(x["V_kakan"].get<double>() - value) < 1e-8 &&
                  x["flip"] == ((value > j["V_discard"].get<double>()) != j["wouldKakan"].get<bool>()) &&
                  std::abs(x["margin"].get<double>() - (value-j["V_discard"].get<double>())) < 1e-8,
                  "joint chankan sensitivity");
        }
        if (!red) {
            auto info = publicInfoOf(v);
            const auto pub = visibleCounts(v);
            sanma::LossContext loss{&info, 0, 0, pub, countsOf(v.hand), v.drawable, 0,
                                    sanma::publicDoraBand(pub, v.doraIndicators, 0)};
            auto risk = sanma::evaluateDiscardRisk(loss, 13);
            auto a = risk.opp[1], b = risk.opp[2];
            const double both = a.p*b.p;
            check(both > 0 && std::abs(p - (a.p+b.p-both)) < 1e-12 &&
                  std::abs(c - ((a.p-both)*a.C + (b.p-both)*b.C + both*(a.C+b.C))) < 1e-8,
                  "double ron union and both payments");
        }
        const auto stress = j.at("chankanStress");
        check(stress["p"] == 0.01 && stress["conditionalPayment"] == 8000 &&
              stress["V_kakan"] == 0.99 * after - 80, "absolute chankan stress even from zero");
        if (p > 0) {
            const auto& grid = j.at("chankanGrid");
            check(grid.size() == 16 && grid[5]["p"] == p &&
                  grid[6]["conditionalPayment"] == 1.5 * (c / p) &&
                  grid[1]["p"] == p / 2 && grid[1]["conditionalPayment"] == c / p &&
                  std::abs(grid[5]["V_kakan"].get<double>() - j["V_kakan"].get<double>()) < 1e-8,
                  "independent chankan axes");
        }
        if (red) check(p == 0 && c == 0 && j["V_kakan"] == after, "safe declaration");
        else check(p > 0 && c > 0, "nonzero declaration risk");
    }
    {
        // A split fourth kan with a safe discard isolates the three
        // rinshan-only wins. No delayed indicator can score here.
        auto v = draw({17,9,10,11,19,20,21,23,24,25,29});
        v.melds[0].push_back({MeldKind::Pon, {{17},{17},{17}}, 1, 17});
        for (int t : {0,8,32})
            v.melds[1].push_back({MeldKind::Ankan, {{t},{t},{t},{t}}});
        v.doraIndicators = {33,33,33,33};
        for (int p : {1,2}) {
            v.rivers[p].push_back({9});
            ++v.discardCounts[p][9];
        }
        Fixture f;
        auto j = f.run(v);
        check(j["rinshanWinCopies"] == 3 && std::abs(j["V_kakanAfter"].get<double>() *
              j["unseenTotal"].get<int>() - 3 * sanma::paymentsFor(1,40,true,true,0).total) < 1e-8,
              "kakan rinshan-only receipts");
        v.rivers[1].push_back({17});
        Fixture bad;
        check(bad.run(v).contains("failure") && bad.shadow.kakanShadowFail == 1,
              "fifth kakan copy rejected");
    }
    {
        auto v = draw({17,9,10,11,19,20,21,23,24,25,29});
        v.melds[0].push_back({MeldKind::Pon, {{17},{17},{17}}, 1, 17});
        v.drawable = 2;
        for (int p : {1,2}) {
            v.riichi[p] = true;
            v.passedAfterRiichi[p][17] = true;
        }
        // Only the final discard scores. Two equal hazards give
        // (1-p)^2 = 1-0.18, with zero settlement against two riichis.
        const double p = 1 - std::sqrt(1 - 0.18);
        Fixture f;
        auto j = f.run(v);
        check(j["bestDiscard"] == 17 && std::abs(j["V_discard"].get<double>() -
              p * sanma::paymentsFor(1,30,true,false,0).total) < 1e-8, "houtei only");
        ++v.discardCounts[0][29];
        Fixture blocked;
        check(blocked.run(v)["V_discard"] == 0, "terminal river furiten");
    }
    {
        // Green dragon pon, West tanki with three copies. Discarding
        // the fourth dragon is safe and both opponents are tenpai.
        auto v = draw({32,9,10,11,19,20,21,23,24,25,29});
        v.melds[0].push_back({MeldKind::Pon, {{32},{32},{32}}, 1, 32});
        for (int i : {1,2}) {
            v.riichi[i] = true;
            v.passedAfterRiichi[i][32] = true;
        }
        for (int remaining : {1,2}) {
            v.drawable = remaining;
            Fixture f;
            auto j = f.run(v);
            const double p = 1 - std::sqrt(1 - 0.18);
            // The final discard adds one han. Subtract the first
            // discard's receipts to recover the final winning mass.
            const double first = remaining == 2 ? p : 0;
            const double last = (j.at("A_discard").get<double>() -
                first * sanma::paymentsFor(1,30,true,false,0).total) /
                sanma::paymentsFor(2,30,true,false,0).total;
            check(j["bestDiscard"] == 32 && j["L_discard"] == 0 &&
                  std::abs(first + last - (remaining == 2 ? 0.18 : p)) < 1e-10,
                  "capped ron mass per round");
        }
        // All three remaining West tiles are in opponents' rivers.
        auto dry = v;
        for (int i : {1,2,1}) {
            dry.rivers[i].push_back({29});
            ++dry.discardCounts[i][29];
        }
        Fixture formal;
        auto settled = formal.run(dry);
        check(settled["bestDiscard"] == 32 && settled["L_discard"] == 0 &&
              settled["A_discard"] == 0, "river-exhausted wait settles as ready without ron");

        // A 6p pon plus the last 6p leaves a self-exhausted tanki
        // after discarding West. Keep West optimal despite the noten
        // payment by making the alternative 6p expensive to discard.
        auto exhausted = draw({14,9,10,11,19,20,21,23,24,25,29});
        exhausted.melds[0].push_back({MeldKind::Pon, {{14},{14},{14}}, 1, 14});
        exhausted.drawable = 2;
        exhausted.honba = 15;
        for (int i : {1,2}) {
            exhausted.riichi[i] = true;
            exhausted.passedAfterRiichi[i][29] = true;
        }
        ++exhausted.discardCounts[0][29]; // block ron after discarding 6p
        Fixture empty;
        auto j = empty.run(exhausted);
        check(j["bestDiscard"] == 29 && j["L_discard"] == 0 && j["A_discard"] == -2000,
              "self-exhausted wait settles as noten against two riichis");
    }
    {
        // No completion within one draw. The safe 9 remains available
        // after every replacement. Both branches end noten vs two 25% priors.
        auto v = draw({27,27,27,27,9,11,13,15,17,18,20,22,24,26});
        for (int p : {1,2}) ++v.discardCounts[p][9];
        Fixture f;
        f.profile.params.ronModel = false;
        auto j = f.run(v);
        check(j["rinshanWinCopies"] == 0 && j["L_discard"] == 0 && j["L_kan"] == 0 &&
              j["A_discard"] == 0 && j["A_kan"] == -500 && j["diff"] == -500,
              "D=3 DP omits exhaustive settlement");
        check(j["terminalMismatch"] && !j["comparable"] && !f.shadow.comparableTurns &&
              !f.shadow.comparableAnkanCandidates && !f.shadow.wouldAnkan, "D=3 excluded");
    }
    {
        Fixture f;
        auto j = f.run(tenpai);
        check(j["terminalMismatch"] && !j["comparable"] && !f.shadow.wouldAnkan &&
              !f.shadow.wouldAnkanComparable && !f.shadow.comparableTurns, "D=3 would excluded");
    }
    for (int d : {1,2}) {
        for (double q : {0.18,0.36,0.54}) {
            const auto m = detail::terminalMass(q, 0.36, 0.45, d);
            const double ron = m.first + (1-m.first)*(m.last + m.only);
            check(ron <= 0.45 + 1e-12 && m.survive >= 0 && std::abs(ron + m.survive - 1) < 1e-12 &&
                  (q >= 0.45 ? m.only == 0 : m.only > 0), "mixed houtei cap");
        }
    }
    {
        // Force the unrelated red 5s out against two riichis. Exhaust
        // the other 5s so no replacement can supply a plain copy.
        auto v = draw({9,9,9,9,10,11,18,19,20,24,25,26,31,22});
        v.drawable = 4;
        v.honba = 10000;
        for (int p : {1,2}) {
            v.riichi[p] = true;
            v.passedAfterRiichi[p][22] = true;
        }
        for (int p : {1,2,1}) v.rivers[p].push_back({22});
        Fixture plain, red;
        auto a = plain.run(v);
        v.drawn.red = v.hand.back().red = true;
        auto b = red.run(v);
        check(a["bestDiscard"] == 22 && b["bestDiscard"] == 22 && b["L_kan"] == 0 &&
              b["closedReds"][22] == 1 && b["closedRedsKan"][22] == 1 &&
              b["redFivesAfter"] == 1 && b["redFivesBefore"] == 1 &&
              a["V_ankan"] == b["V_ankan"] && b["diffRedFixed"] == a["diff"] &&
              b["V_discard"] > a["V_discard"], "forced unrelated red discard sensitivity");
        check(a["evaluateHandRedFixed"] == 0 && b["evaluateHandRedFixed"] == 1 &&
              a["evaluateHandDiscard"] == b["evaluateHandDiscard"],
              "count extra red riichi evaluation separately");
        check(b["riichiAvail"] && b["V_riichiRedFixed"] == a["V_riichi"] &&
              b["diffRedFixedVsBest"] == a["diffVsBest"], "red correction includes riichi");
        check((b["diffRedFixed"] > 0) == (a["diff"] > 0) &&
              (b["diff"] > 0) == (a["diff"] > 0), "red bonus alone preserves sign in this fixture");
    }
    for (bool calledRed : {false,true}) {
        auto v = draw({13,13,13,0,8,9,11,15,17,18,20,24,26});
        v.hasDrawn = false;
        v.drawn = {};
        v.hand[0].red = !calledRed;
        v.rivers[1].push_back({13,calledRed});
        ++v.discardCounts[1][13];
        v.drawable = 2;
        auto run = [&](Fixture& f) {
            EvPlayer(f.profile).onDiscard(v, 1, {13,calledRed}, false);
            return Json::parse(f.stream.str());
        };
        Fixture skipped;
        check(!run(skipped).contains("V_pass") && skipped.shadow.daiminkanOpp == 1 &&
              !skipped.shadow.daiminkanEligible, "ineligible denominator");
        v.scores = {20000,35000,50000};
        Fixture f;
        f.profile.pon = true;
        auto j = run(f);
        check(f.shadow.daiminkanShadowOk == 1 && !j["filter"] && j["eligibleLast"] &&
              !j["eligibleSuukaikan"] && !j["ronPriority"] && j["V_current"] == j["V_pass"] &&
              j["redFivesAfter"] == 1 && j["closedRedsAfter"] == 0 &&
              j["indicatorColumns"] > 0 && j["chankanProb"] == 0 &&
              j["diff"] == j["V_daiminkan"].get<double>() - std::max(j["V_pass"].get<double>(),j["V_pon"].get<double>()),
              "legal filtered pon and delayed red daiminkan");
        check(!j["daiminkanComparable"] && !f.shadow.daiminkanComparable &&
              !f.shadow.daiminkanComparableDiffSum && !f.shadow.daiminkanComparableCurrentDiffSum,
              "mismatch excluded from both sums");
        check(j["terminalMismatch"] && !f.shadow.wouldDaiminkan &&
              !f.shadow.wouldDaiminkanVsCurrent, "daiminkan D<=3 excluded from would");
        for (int t : {27,28,29}) v.melds[2].push_back({MeldKind::Ankan, {{t},{t},{t},{t}}});
        v.doraIndicators = {33,33,33,33};
        Fixture both;
        auto b = run(both);
        check(b["overlap"] && both.shadow.daiminkanOverlap == 1 && b["suukaikanPending"] &&
              b["A_kan"] == 0 && b["indicatorColumns"] == 0 && b["V_current"] == b["V_pass"] &&
              b["diffVsCurrent"] == b["V_daiminkan"].get<double>() - b["V_pass"].get<double>(),
              "overlap and split abort");
        v.scores = {35000,35000,35000};
        Fixture split;
        check(run(split)["eligibleSuukaikan"] && split.shadow.daiminkanShadowOk == 1, "split alone");
        v.melds[0].swap(v.melds[2]);
        v.hand.resize(4);
        Fixture own;
        check(!run(own)["eligible"], "own fourth excluded");
    }
    {
        auto v = draw({31,31,31,9,10,11,18,19,20,24,25,26,29});
        v.scores = {20000,35000,50000};
        v.hasDrawn = false;
        v.drawn = {};
        v.rivers[1].push_back({31});
        ++v.discardCounts[1][31];
        for (bool enabled : {false,true}) {
            Fixture f;
            f.profile.pon = enabled;
            auto off = f.profile;
            off.kanShadow = nullptr;
            auto action = EvPlayer(f.profile).onDiscard(v, 1, {31}, false);
            auto j = Json::parse(f.stream.str());
            check(action.type == EvPlayer(off).onDiscard(v, 1, {31}, false).type &&
                  j["ponEnabled"] == enabled && j["filter"] && j["terminalMismatch"] &&
                  j["rinshanWinCopies"] == 3 && !j["comparable"] &&
                  j["V_current"] == (enabled && j["wouldPon"] ? j["V_pon"] : j["V_pass"]) &&
                  j["wouldDaiminkan"] == (j["diff"] > 0) &&
                  j["wouldDaiminkanVsCurrent"] == (j["diffVsCurrent"] > 0) &&
                  !f.shadow.wouldDaiminkan && !f.shadow.wouldDaiminkanVsCurrent,
                  "D=3 daiminkan raw comparison and policy parity");
        }
    }
    // Calling 1p leaves 123p 456p 78p 99p after dropping safe 1m.
    // Pass cannot win within one draw. This exercises a strict current-value gap.
    for (bool enabled : {false,true}) {
        auto v = draw({9,9,9,10,11,12,13,14,15,16,17,17,0});
        v.drawable = 4;
        v.hasDrawn = false;
        v.drawn = {};
        v.scores = {20000,35000,50000};
        for (int seat : {1,2}) {
            ++v.discardCounts[seat][0];
            v.rivers[seat].push_back({0});
        }
        ++v.discardCounts[1][9];
        v.rivers[1].push_back({9});
        Fixture f;
        f.profile.pon = enabled;
        const auto action = EvPlayer(f.profile).onDiscard(v, 1, {9}, true);
        const auto row = Json::parse(f.stream.str());
        check(row.at("daiminkanComparable") && row.at("wouldPon") &&
              action.type == (enabled ? ActType::Pon : ActType::Pass) &&
              row.at("currentAction") == (enabled ? "pon" : "pass") &&
              row.at("V_current") == row.at(enabled ? "V_pon" : "V_pass") &&
              (enabled ? row.at("diffVsCurrent") == row.at("diff")
                       : row.at("diffVsCurrent") > row.at("diff")), "strict pon preference");
    }
    // D=4. White triplet with three live West wins vs a distant, filtered hand.
    for (bool near : {false,true}) {
        auto v = near ? draw({31,31,31,9,10,11,18,19,20,24,25,26,29})
                      : draw({13,13,13,0,8,9,11,15,17,18,20,24,26});
        v.drawable = 4;
        v.hasDrawn = false;
        v.drawn = {};
        const int from = near ? 2 : 1;
        const int tile = v.hand.front().type;
        if (!near) v.hand.front().red = true;
        v.rivers[from].push_back({tile});
        ++v.discardCounts[from][tile];
        v.scores = {20000,34900,50100};
        Fixture skipped;
        EvPlayer(skipped.profile).onDiscard(v, from, {tile}, false);
        auto below = Json::parse(skipped.stream.str());
        check(below["gapToSecond"] == 14900 && !below["eligible"] &&
              !below["daiminkanComparable"] && !skipped.shadow.daiminkanComparable,
              "14900 below boundary");
        v.scores = {20000,35000,50000};
        // A fifth copy invalidates the visible pool before any valuation.
        auto bad = v;
        bad.doraIndicators = {tile};
        Fixture failed;
        EvPlayer(failed.profile).onDiscard(bad, from, {tile}, false);
        const auto failure = Json::parse(failed.stream.str());
        check(failure.contains("failure") && !failure.at("daiminkanComparable") &&
              failed.shadow.daiminkanShadowFail == 1 && !failed.shadow.daiminkanComparable &&
              !failed.shadow.daiminkanComparableDiffSum && !failed.shadow.daiminkanComparableCurrentDiffSum,
              "failed daiminkan excluded from comparisons");
        for (bool enabled : {false,true}) for (bool declaration : {false,true}) {
            Fixture f;
            f.profile.pon = enabled;
            f.profile.params.ronModel = false;
            auto off = f.profile;
            off.kanShadow = nullptr;
            auto actual = EvPlayer(f.profile).onDiscard(v, from, {tile}, declaration);
            auto j = Json::parse(f.stream.str());
            check(j["eligibleLast"] && j["gapToSecond"] == 15000 && !j["ronPriority"] &&
                  j["filter"] == near && j["daiminkanComparable"] && !j["terminalMismatch"] &&
                  f.shadow.daiminkanShadowOk == 1 && f.shadow.daiminkanComparable == 1,
                  "15000 comparable and filter");
            const bool pon = enabled && near && j["wouldPon"].get<bool>();
            check(actual.type == (pon ? ActType::Pon : ActType::Pass) &&
                  actual.type == EvPlayer(off).onDiscard(v, from, {tile}, false).type &&
                  j["currentAction"] == (pon ? "pon" : "pass") &&
                  j["V_current"] == (pon ? j["V_pon"] : j["V_pass"]),
                  "declaration and actual policy agree with shadow");
            const double diff = j["diff"], current = j["diffVsCurrent"];
            check(current >= diff && (diff <= 0 || current > 0) &&
                  (j["V_current"] != std::max(j["V_pass"], j["V_pon"]) || current == diff) &&
                  current == j["V_daiminkan"].get<double>() - j["V_current"].get<double>() &&
                  (diff > 0) == near && f.shadow.wouldDaiminkan == int(near) &&
                  f.shadow.wouldDaiminkanVsCurrent == int(current > 0) &&
                  f.shadow.daiminkanComparableDiffSum == diff &&
                  f.shadow.daiminkanComparableCurrentDiffSum == current, "comparable outcomes");
            check(j["seatDistance"] == 3-from && j["realTurnsPass"] == (near ? 2 : 1) &&
                  j["realTurnsPon"] == 1 && j["realTurnsDaiminkan"] == 1 &&
                  j["realMinusPonTurns"]["pass"] == (near ? 2 : 1) - j["ponTurns"].get<int>() &&
                  (j.at("runKey").get<std::string>() + "/").find("0/K=0/") == 0, "seat sensitivity and key");
        }
    }
    std::cout << "kan shadow tests passed\n";
}
