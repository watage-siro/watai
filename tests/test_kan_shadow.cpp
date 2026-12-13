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
    KanShadow shadow{stream};
    EvProfile profile = evSimProfile();

    Fixture() {
        profile.kanShadow = &shadow;
        profile.params.cachePow2 = 10;
    }
    Json run(const View& v) {
        EvPlayer(profile).onDraw(v);
        return Json::parse(stream.str());
    }
};
}

int main() {
    {
        Fixture f;
        auto v = draw({27,27,27,27,31,31,31,31,9,10,11,18,19,30});
        EvPlayer(f.profile).onDraw(v);
        std::istringstream lines(f.stream.str());
        Json a,b;
        lines >> a >> b;
        check(f.shadow.ankanOpp == 2 && f.shadow.shadowOk == 2 &&
              a["tile"] == 27 && b["tile"] == 31, "both ankan candidates");
        check(a["unseenTotal"] == 93 && a["nukiAvail"] && a["rinshanKanAvail"] &&
              a["rinshanNukiAvail"], "unseen and alternatives");
        check(a["diff"] == a["V_ankan"].get<double>() - a["V_discard"].get<double>(),
              "value difference");
    }
    auto tenpai = draw({27,27,27,9,10,11,18,19,20,24,25,26,31,27});
    {
        Fixture f;
        auto v = tenpai;
        v.riichi[0] = true;
        auto j = f.run(v);
        check(f.shadow.riichiAnkanOpp == 1 && !f.shadow.ankanOpp && !f.shadow.shadowOk &&
              !j.contains("V_ankan") && !j.contains("ms"), "locked ankan count only");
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
        auto v = draw({27,27,27,9,10,11,18,19,20,31,27});
        v.melds[0].push_back({MeldKind::Ankan, {{0},{0},{0},{0}}});
        v.doraIndicators = {33,33};
        auto j = f.run(v);
        check(j["riichiAvail"] && j["riichiEvalLimited"] && !j.contains("V_riichi"),
              "prior closed kan preserves riichi legality only");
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
              !j.contains("diff"), "failed observation");
    }
    {
        Fixture f;
        auto v = draw({0,9,10,11,18,19,20,24,25,26,31});
        v.melds[0].push_back({MeldKind::Pon, {{0},{0},{0}}, 1, 0});
        check(f.run(v)["kind"] == "kakan" && f.shadow.kakanOpp == 1, "independent kakan");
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
              j["daiminkanRonAvail"] && j["gapToSecond"] == 15000, "ron priority");
    }
    std::cout << "kan shadow tests passed\n";
}
