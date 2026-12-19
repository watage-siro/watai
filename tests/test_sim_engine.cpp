// Scenario tests for the Phase 3 simulator engine (sim/engine.cpp),
// driven through playHanchan with scripted players and verified
// against the emitted mjai log:
//
//   A. Ankan flips immediately, daiminkan and kakan after discard.
//   B. Nagashi mangan: an exhaustive draw where one player's discards
//      are all terminals/honors and none was called pays exactly a
//      tsumo mangan (paymentsFor), with no noten penalty mixed in.
//   C. West sudden death: no West kyoku ever starts with the top
//      score already >= 40000 (the hanchan must have ended at the
//      previous kyoku's end).
//   D. Situational-only wins (haitei/houtei with no yaku of their
//      own): every such win is re-scored by a log-replay oracle --
//      meld dora counted exactly once, fu from fuForCompleteHand.
//   E. Kuikae: the ponned tile type cannot be thrown on the discard
//      right after a pon (rejected -> engine fallback), while a
//      legal post-pon discard is accepted untouched.
//   F. Chankan: a kakan double ron pays both winners from the
//      discarder with the kyotaku pool going to the nearest winner;
//      an ankan can only be ronned by kokushi (a plain winning hand
//      is rejected).
//   G. Suukaikan: a ron on the discard after the 4th split kan
//      beats the abort; one player making all 4 kans plays on.
//   H. West boundary: top exactly 40000 at the end of South 3 ends
//      the hanchan without entering West.
//   I. Riichi after nukidora is accepted and scored as riichi
//      (nukidora preserves menzen -- it is exactly an ankan for
//      menzen purposes; user correction 2026-12-07).
//   J. Nuki/ippatsu asymmetry: own nuki cancels own ippatsu (the
//      rinshan tsumo pays rinshan only); a ron on another's nukied
//      North keeps the ronner's ippatsu; any player's nuki clears
//      every open ippatsu window at the table.
//   K. Honba contrast: plain exhaustive draw (dealer noten) adds a
//      honba; nagashi mangan follows the renchan judgment instead
//      (dealer tenpai -> renchan + honba, dealer noten -> honba
//      unchanged), pool carried either way (v3.0 §8 supersedes the
//      2026-12-07 reset ruling).
//   L. Haitei responses are ron-only: pon/daiminkan declarations
//      on the final discard are rejected.
//   M. Rinshan vs haitei boundary: a nuki at drawable == 1 makes
//      the replacement draw the last tile; winning on it pays the
//      situational han via the rinshan route, and a ron on the
//      discard after it is houtei.
//   N. Double ron: each winner is paid their own hand; honba and pool
//      go only to the winner nearest counterclockwise from the
//      discarder. Leftover pool at hanchan end (incl. a West
//      finish) goes to the top player.
//   O. Nukidora / menzen equivalence: a menzen tsumo is still
//      awarded after a nuki, and a nuki under riichi is legal
//      only when the wait set is preserved (drawing the North
//      itself always qualifies; nuking one North of a North pair
//      on a non-North draw breaks the pair and is rejected).
//   P. Nukidora policy guard (player level): a North the live
//      route needs is not nukied -- kokushi's 13th type, a North
//      pair serving as the head -- while a floating North still
//      is. (Developer review, close-out pack section 6.)
//   R. Riichi ankan: legal only when the wait set is preserved
//      and the kan uses the tile just drawn (okurikikan is
//      prohibited -- rules-notes); a wait-changing kan is
//      rejected. The indicator flips before the replacement draw.
//   X. Defense D1 phase 1 parity: the engine's per-seat public
//      information (discard history, riichi declaration tile +
//      ordinal, passed-after-riichi sets, as published in View)
//      agrees at every decision point with the shared
//      event-driven PublicTracker (engine/defense.h) fed the
//      game's own mjai log prefix up to that point. The
//      simulator's event order is part of the fixture: a riichi
//      declaration is established only after its discard passes
//      the ron window (Majsoul order; GPT audit P1-01), so at an
//      onDiscard callback for a declaration discard the tracker
//      prefix holds the declaration (reach + dahai) but no
//      acceptance yet, and publicInfoOf mirrors exactly that
//      split: riichiDeclared from the paired declaration,
//      riichi (accepted) still false until reach_accepted.
//   Y. Situational-only payout with nukied Norths: the fallback
//      dora count stacks each nukied North as indicator dora per
//      West indicator, on top of the flat nukidora bonus (two
//      mined hanchan pinned: Codex's worked example -- child
//      houtei-only ron, 30 fu, 2 Norths, one West indicator pays
//      5 han / 8000, not 3 han / 3900 -- and its dealer form,
//      5 han mangan).

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "dan_pt.h"
#include "engine.h"
#include "pao.h"
#include "wall.h"
#include <bitset>
#include "players.h"
#include "score.h"

using namespace sim;
using nlohmann::json;

static int g_pass = 0, g_fail = 0;
static void check(const char* name, bool ok, const std::string& detail = "") {
    if (ok) {
        ++g_pass;
        std::printf("PASS %s\n", name);
    } else {
        ++g_fail;
        std::printf("FAIL %s%s%s\n", name, detail.empty() ? "" : ": ",
                    detail.c_str());
    }
}

static std::vector<json> parseLog(const std::string& text) {
    std::vector<json> out;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line))
        if (!line.empty()) out.push_back(json::parse(line));
    return out;
}

// Cheap raw-line pre-filters: the seed searches below play many
// hanchan, and full JSON parsing + replay is only worth it for the
// few logs that can contain the scenario at all.
static std::vector<std::string> logLines(const std::string& text) {
    std::vector<std::string> out;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line))
        if (!line.empty()) out.push_back(line);
    return out;
}

static bool lineIsEvent(const std::string& line, const char* type) {
    return line.find(std::string("\"type\":\"") + type + "\"") !=
           std::string::npos;
}

static bool lineActorIs(const std::string& line, int seat) {
    return line.find("\"actor\":" + std::to_string(seat)) !=
           std::string::npos;
}

static bool isTermOrHonorT(int t) { return t >= 27 || t % 9 == 0 || t % 9 == 8; }

// Greedy discard shared by the scenario hunters: minimize the
// resulting shanten of the closed part (melds stay fixed via
// shantenStandardFor); tie-break by ukeire near tenpai, by
// connectivity for open hands, and by shedding isolated tiles early.
// A static tsumogiri hand is essentially never tenpai in sanma
// (dealt hands average 3-4 shanten), so scenario players that need
// real waits must improve their hands. The ukeire pass runs only at
// shanten <= 1 to keep the searches fast.
static int greedyDiscardType(const View& v) {
    const Counts closed = countsOf(v.hand);
    const int meldSets = (int)v.melds[v.self].size();
    const bool open = meldSets > 0;
    auto shOf = [&](const Counts& c) {
        return open ? sanma::shantenStandardFor(c, 4 - meldSets)
                    : sanma::shantenFast(c);
    };
    int bestSh = 99;
    int cand[sanma::kTileTypes], nc = 0;
    Counts afterArr[sanma::kTileTypes];
    for (int t = 0; t < sanma::kTileTypes; ++t) {
        if (closed[t] == 0) continue;
        if (!v.hasDrawn && v.ponCalledType == t) continue; // kuikae
        Counts after = closed;
        after[t]--;
        const int sh = shOf(after);
        if (sh < bestSh) {
            bestSh = sh;
            nc = 0;
        }
        if (sh == bestSh) {
            cand[nc] = t;
            afterArr[nc] = after;
            ++nc;
        }
    }
    if (nc == 0) return v.hand.front().type;
    int best = cand[0], bestScore = -1;
    for (int i = 0; i < nc; ++i) {
        int score;
        if (open) {
            const Counts& after = afterArr[i];
            score = 0;
            for (int u = 0; u < sanma::kTileTypes; ++u) {
                if (after[u] == 0) continue;
                score += after[u] * 2;
                if (u >= 10 && u <= 25) {
                    if (after[u - 1]) score += 1;
                    if (after[u + 1]) score += 1;
                }
            }
        } else if (bestSh <= 1) {
            const Counts& after = afterArr[i];
            int uk = 0;
            Counts w = after;
            for (int u = 0; u < sanma::kTileTypes; ++u) {
                if (w[u] >= 4) continue;
                w[u]++;
                if (sanma::shantenFast(w) < bestSh) uk += 4 - after[u];
                w[u]--;
            }
            score = uk;
        } else {
            const int t = cand[i];
            const bool iso =
                closed[t] == 1 &&
                !(t >= 10 && t <= 25 && (closed[t - 1] || closed[t + 1]));
            score = iso ? 1 : 0;
        }
        if (score > bestScore) {
            bestScore = score;
            best = cand[i];
        }
    }
    return best;
}

// Kan-hoarding discard (for the single-player four-kan scenario):
// shed the tile with the least kan potential -- singletons first,
// least connected first; pairs and triplets are kan material and
// are shed only when nothing else exists.
static int hoardDiscardType(const View& v) {
    const Counts closed = countsOf(v.hand);
    int best = -1, bestKeep = 1 << 30;
    for (int t = 0; t < sanma::kTileTypes; ++t) {
        if (closed[t] == 0) continue;
        if (!v.hasDrawn && v.ponCalledType == t) continue; // kuikae
        int keep = closed[t] * 100;
        if (t >= 9 && t <= 26) {
            if (closed[t - 1]) keep += 10;
            if (t + 1 <= 26 && closed[t + 1]) keep += 10;
            if (t - 2 >= 9 && closed[t - 2]) keep += 5;
            if (t + 2 <= 26 && closed[t + 2]) keep += 5;
        }
        if (keep < bestKeep) {
            bestKeep = keep;
            best = t;
        }
    }
    if (best < 0) best = v.hand.front().type;
    return best;
}

// ------------------------------------------------------------------
// A. Kan dora timing
// ------------------------------------------------------------------

// Declares every kan it legally can (ankan/kakan on draw, daiminkan
// on discards, pon to set up kakan), never wins, never riichis.
// Discards greedily (shanten-minimizing) so its hand keeps moving
// toward shapes that can actually be kan-fed; the kan checks run
// before the discard. The 4-kan cap is respected by counting kan
// melds in the view. With tohOnly set, calls are restricted to
// terminals and honors (for scenarios that need a kan of a tile a
// kokushi hand can ron).
class KanSeeker : public Player {
public:
    bool tohOnly = false;
    bool hoard = false; // hoard pairs/triplets instead of greedy play
    bool ankanTerminalsOnly = false; // ankan only on suit terminals
                                      // (an honor ankan tile can
                                      // never complete a plain hand)
    bool ankanLateOnly = false; // declare ankan only late in the
                                // kyoku (drawable <= 30), when the
                                // other scenario players have had
                                // the draws to reach their shapes
    bool simplesOnly = false; // calls/kans only on simple tiles and
                              // terminals/honors shed first: an open
                              // tanyao build, so a completed hand
                              // always has a yaku (an open hand with
                              // no yaku could never ron the
                              // post-kan discard in the suukaikan
                              // scenario)
    int kakanDelay = 0; // own draws to wait before declaring a kakan
                        // (lets opponents' hands catch up in the
                        // chankan scenarios)
    const char* name() const override { return "kan-seeker"; }
    static int kansInView(const View& v) {
        int n = 0;
        for (int p = 0; p < 3; ++p)
            for (const auto& m : v.melds[p])
                if (m.kind != MeldKind::Pon) ++n;
        return n;
    }
    Action onDraw(const View& v) override {
        const Counts c = countsOf(v.hand);
        if (v.hasDrawn && kansInView(v) < 4 && v.drawable > 0) {
            for (const auto& m : v.melds[v.self])
                if (m.kind == MeldKind::Pon && c[m.calledType] >= 1 &&
                    (!tohOnly || isTermOrHonorT(m.calledType)) &&
                    (!simplesOnly || !isTermOrHonorT(m.calledType))) {
                    if (kakanDelay > 0) {
                        if (kakanReadyType_ != m.calledType ||
                            v.ownDraws < kakanReadySince_) {
                            kakanReadyType_ = m.calledType;
                            kakanReadySince_ = v.ownDraws;
                            break; // wait, discard below instead
                        }
                        if (v.ownDraws - kakanReadySince_ < kakanDelay)
                            break; // still waiting
                    }
                    Action a;
                    a.type = ActType::Kakan;
                    a.tileType = m.calledType;
                    return a;
                }
            for (int t = 0; t < sanma::kTileTypes; ++t)
                if (c[t] == 4 && (!tohOnly || isTermOrHonorT(t)) &&
                    (!simplesOnly || !isTermOrHonorT(t)) &&
                    (!ankanTerminalsOnly ||
                     (t >= 9 && t < 27 && (t % 9 == 0 || t % 9 == 8))) &&
                    (!ankanLateOnly || v.drawable <= 30)) {
                    Action a;
                    a.type = ActType::Ankan;
                    a.tileType = t;
                    return a;
                }
        }
        Action a;
        a.type = ActType::Discard;
        if (simplesOnly) {
            // Shed terminals/honors first (least connected first);
            // the hand must end all-simples for tanyao.
            int shed = -1, shedKeep = 1 << 30;
            for (int t = 0; t < sanma::kTileTypes; ++t) {
                if (c[t] == 0 || !isTermOrHonorT(t)) continue;
                if (!v.hasDrawn && v.ponCalledType == t) continue;
                int keep = c[t] * 100;
                if (t >= 9 && t < 27) {
                    if (c[t - 1]) keep += 10;
                    if (c[t + 1]) keep += 10;
                }
                if (keep < shedKeep) {
                    shedKeep = keep;
                    shed = t;
                }
            }
            a.tileType = shed >= 0 ? shed : greedyDiscardType(v);
        } else {
            a.tileType = hoard ? hoardDiscardType(v) : greedyDiscardType(v);
        }
        for (const auto& pt : v.hand)
            if (pt.type == a.tileType && pt.red) {
                a.discardRed = true;
                break;
            }
        return a;
    }
    Action onDiscard(const View& v, int, PhysTile tile, bool) override {
        const Counts c = countsOf(v.hand);
        Action a;
        if (tohOnly && !isTermOrHonorT(tile.type)) {
            a.type = ActType::Pass;
            return a;
        }
        if (simplesOnly && isTermOrHonorT(tile.type)) {
            a.type = ActType::Pass;
            return a;
        }
        if (c[tile.type] >= 3 && kansInView(v) < 4 && v.drawable > 0)
            a.type = ActType::Daiminkan;
        else if (v.drawable > 0 && c[tile.type] >= 2) a.type = ActType::Pon;
        else a.type = ActType::Pass;
        return a;
    }
    Action onKan(const View&, int, KanWindow, int) override { return {}; }
    Action onNuki(const View&, int) override { return {}; }

private:
    int kakanReadyType_ = -1;
    int kakanReadySince_ = -1;
};

static void testWallModel() {
    WallModel initial;
    // Use unique physical IDs instead of tile types to distinguish every slot.
    for (int i = 0; i < 108; ++i) initial.tiles.push_back({i, false});
    bool deal = true;
    for (int p = 0; p < 3; ++p)
        for (int i = 0; i < 13; ++i)
            deal &= initial.dealt(p, i).type == 13 * p + i;
    check("Wall deal and initial pair", deal && initial.drawable() == 54 &&
          initial.dead == 93 && initial.currentPair().omote == 97 &&
          initial.currentPair().ura == 98);
    check("Wall dealer draw", initial.drawLive().type == 39 && initial.drawable() == 53);
    // All interleavings, including four consecutive kans (leftmost reaches zero).
    bool ok = true;
    for (int mask = 0; mask < 256; ++mask) {
        if (std::bitset<8>(mask).count() != 4) continue;
        auto wall = initial;
        int kans = 0;
        for (int i = 0; i < 8; ++i) {
            const int tail = wall.dead - 1;
            ok &= wall.replace().type == 107 - i && wall.drawable() == 52 - i &&
                  wall.tiles.at(wall.dead).type == tail && 107 - i - wall.dead == 15;
            if (mask & (1 << i)) {
                ++kans;
                const auto pair = wall.assignKan();
                ok &= pair.omote == 97 - 2 * kans && pair.ura == 98 - 2 * kans;
            }
            ok &= wall.leftmost == 5 + i - 2 * kans && wall.leftmost >= 0;
        }
        for (int i = 40; i < 85; ++i) ok &= wall.drawLive().type == i;
        ok &= wall.drawable() == 0;
    }
    check("Wall four kans and four Norths, all 70 orders", ok);
}

static void testKanDoraTiming() {
    KanSeeker p0, p1, p2;
    std::array<Player*, 3> lineup{&p0, &p1, &p2};
    bool seenAnkan = false, seenDaiminkan = false, seenKakan = false;
    bool okOrder = true, okDrained = true;
    std::string failDetail;
    for (uint64_t seed = 1; seed <= 300 && !(seenAnkan && seenDaiminkan && seenKakan);
         ++seed) {
        std::ostringstream log;
        EngineOptions opt;
        opt.validate = true;
        opt.log = &log;
        HanchanResult res = playHanchan(lineup, seed * 1000 + 17, opt);
        if (res.violations != 0) {
            okOrder = false;
            failDetail = "engine violations during kan-seeker game";
            break;
        }
        int pending = 0; // kan flips owed, waiting for a discard
        int owed = 0;
        int rinshanActor = -1;
        for (const auto& e : parseLog(log.str())) {
            const std::string t = e.value("type", "");
            if (t == "dora") {
                if (owed <= 0) {
                    okOrder = false;
                    failDetail = "unexpected dora event";
                } else {
                    --owed;
                }
                continue;
            }
            if (owed > 0) {
                okOrder = false;
                failDetail = "event '" + t + "' arrived before pending dora flips";
                owed = 0;
            }
            if (rinshanActor >= 0) {
                if (t != "tsumo" || e.value("actor", -1) != rinshanActor) okOrder = false;
                rinshanActor = -1;
            }
            if (t == "ankan") {
                seenAnkan = true;
                owed = 1;
                rinshanActor = e.at("actor");
            } else if (t == "daiminkan" || t == "kakan") {
                ++pending;
                if (t == "daiminkan") seenDaiminkan = true;
                if (t == "kakan") seenKakan = true;
            } else if (t == "dahai") {
                owed = pending;
                pending = 0;
            } else if (t == "end_kyoku") {
                if (pending != 0) okDrained = false;
                pending = 0;
                owed = 0;
            }
        }
    }
    check("A ankan dora before rinshan, other kan dora after discard",
          okOrder, failDetail);
    check("A no kan flip left pending at kyoku end", okDrained);
    check("A scenario exercised ankan", seenAnkan);
    check("A scenario exercised daiminkan", seenDaiminkan);
    check("A scenario exercised kakan", seenKakan);
}

// ------------------------------------------------------------------
// B. Nagashi mangan
// ------------------------------------------------------------------

// Discards terminals/honors first, never calls, never wins: rivers
// stay all-terminal until the hand runs out of them.
class NagashiSeeker : public Player {
public:
    const char* name() const override { return "nagashi-seeker"; }
    Action onDraw(const View& v) override {
        Action a;
        a.type = ActType::Discard;
        const PhysTile* pick = &v.hand.front();
        for (const auto& t : v.hand)
            if (isTermOrHonorT(t.type)) {
                pick = &t;
                break;
            }
        a.tileType = pick->type;
        a.discardRed = pick->red;
        return a;
    }
    Action onDiscard(const View&, int, PhysTile, bool) override { return {}; }
    Action onKan(const View&, int, KanWindow, int) override { return {}; }
    Action onNuki(const View&, int) override { return {}; }
};

static void testNagashiMangan() {
    NagashiSeeker p0, p1, p2;
    std::array<Player*, 3> lineup{&p0, &p1, &p2};
    bool found = false, amountsOk = false;
    std::string detail;
    for (uint64_t seed = 1; seed <= 400 && !found; ++seed) {
        std::ostringstream log;
        EngineOptions opt;
        opt.validate = true;
        opt.log = &log;
        playHanchan(lineup, seed * 31337 + 5, opt);
        int oya = -1;
        for (const auto& e : parseLog(log.str())) {
            const std::string t = e.value("type", "");
            if (t == "start_kyoku") oya = e.value("oya", -1);
            if (t == "ryukyoku" && e.value("reason", "") == "nagashi mangan") {
                found = true;
                // §8 supersedes the single-winner oracle. Net one
                // tsumo mangan per listed seat, independently of honba.
                const auto winners = e.value("nagashi_winners", std::vector<int>{});
                amountsOk = !winners.empty() && winners.front() == e.value("nagashi", -1);
                std::array<int, 3> want{};
                for (int w : winners) {
                    for (int q = 0; q < 3; ++q)
                        want[q] += q == w ? (w == oya ? 8000 : 6000)
                                         : (w == oya || q == oya ? -4000 : -2000);
                }
                if (e["deltas"] != want) amountsOk = false;
                if (!amountsOk)
                    detail = "deltas do not match a tsumo mangan settlement";
                break;
            }
        }
    }
    check("B nagashi mangan occurs in seeker games", found);
    check("B nagashi pays exactly a tsumo mangan, no noten penalty",
          amountsOk, detail);

    // Seed 1, eighth hand: both children qualify, dealer seat 1.
    std::ostringstream log;
    EngineOptions opt;
    opt.validate = true;
    opt.log = &log;
    const auto res = playHanchan(lineup, 1, opt);
    const std::array<int, 3> net{4000, -8000, 4000};
    check("B both children settle", res.violations == 0 && res.kyoku.size() > 7 &&
          res.kyoku[7].nagashiWinners == std::array<bool, 3>{true, false, true} &&
          res.kyoku[7].nagashi == 2 && res.kyoku[7].delta == net);
    int index = -1;
    bool logged = false;
    for (const auto& e : parseLog(log.str())) {
        if (e.value("type", "") == "start_kyoku") ++index;
        if (index == 7 && e.value("type", "") == "ryukyoku")
            logged = e.value("nagashi", -1) == 2 &&
                     e.value("nagashi_winners", json::array()) == json::array({2, 0}) &&
                     e["deltas"] == net;
    }
    check("B multiple nagashi logged in dealer order", logged);

    KyokuOutcome all;
    all.nagashiWinners.fill(true);
    check("B all three nagashi cancel", all.nagashiDeltas(1) == std::array<int, 3>{});

}

// ------------------------------------------------------------------
// C. West sudden death
// ------------------------------------------------------------------

static void testWestThreeRepeat() {
    NagashiSeeker a, b, c;
    std::ostringstream log;
    EngineOptions opt;
    opt.validate = true;
    opt.log = &log;
    const auto res = playHanchan({&a, &b, &c}, 4698, opt);
    std::vector<json> starts;
    for (const auto& e : parseLog(log.str()))
        if (e.value("type", "") == "start_kyoku") starts.push_back(e);
    // v3.0 §9 supersedes unconditional W3 yame. Dealer alone tenpai.
    const bool found = starts.size() >= 9 && starts[8]["bakaze"] == "W" &&
        starts[8]["kyoku"] == 3 && starts[8]["oya"] == 2 &&
        res.kyoku.size() >= 9 && res.kyoku[8].ryukyoku &&
        res.kyoku[8].tenpai == std::array<bool, 3>{false, false, true} &&
        res.kyoku[8].dealerRepeat;
    check("C West 3 dealer tenpai reached", found);
    check("C West 3 dealer top at 39000 repeats", found && res.violations == 0 &&
          starts.size() >= 10 && starts[9]["bakaze"] == "W" &&
          starts[9]["kyoku"] == 3 && starts[9]["oya"] == 2 &&
          starts[9]["honba"] == starts[8].at("honba").get<int>() + 1 &&
          starts[9]["scores"] == json::array({30000, 36000, 39000}));
}

static void testWestSuddenDeath() {
    HeuristicPlayer h0, h1, h2;
    std::array<Player*, 3> lineup{&h0, &h1, &h2};
    int westStarts = 0, westDeep = 0;
    bool ok = true;
    std::string detail;
    // Scan cap raised 800 -> 2000 on 2026-12-10: with the
    // all-last dealer-top stop in place (interpretation B),
    // fewer hanchans drift into rotated West kyoku -- the
    // first westDeep is now seed 801 and the loop exits at
    // seed 832. The assertions are unchanged; only the search
    // budget grew, and the top<40000 invariant below is
    // checked over more West starts than before.
    for (uint64_t seed = 1;
         seed <= 2000 && (westStarts < 6 || westDeep < 2); ++seed) {
        std::ostringstream log;
        EngineOptions opt;
        opt.log = &log;
        playHanchan(lineup, seed * 7919 + 3, opt);
        for (const auto& e : parseLog(log.str())) {
            if (e.value("type", "") != "start_kyoku") continue;
            if (e.value("bakaze", "") != "W") continue;
            ++westStarts;
            if (e.value("kyoku", 1) >= 2) ++westDeep;
            int top = 0;
            for (const auto& s : e["scores"]) top = std::max(top, s.get<int>());
            if (top >= 40000) {
                ok = false;
                detail = "West kyoku started with top=" + std::to_string(top);
            }
        }
    }
    check("C no West kyoku starts with top >= 40000", ok, detail);
    check("C scenario reached the West extension", westStarts >= 1,
          "westStarts=" + std::to_string(westStarts));
    check("C scenario reached a rotated West kyoku", westDeep >= 1,
          "westDeep=" + std::to_string(westDeep));
}

// ------------------------------------------------------------------
// Log-replay oracle (tests D and F)
// ------------------------------------------------------------------
// Replays a hanchan's mjai log, tracking every player's hand, melds,
// riichi state, furiten flags, indicators, pool and scores, so a
// hora event can be re-scored independently of the engine's own
// bookkeeping (the score module is the shared oracle; the tile
// accounting here is the test's own).

static int typeFromName(const std::string& name, bool& red) {
    red = false;
    std::string s = name;
    if (s.size() > 1 && s.back() == 'r') {
        red = true;
        s.pop_back();
    }
    for (int t = 0; t < sanma::kTileTypes; ++t)
        if (sanma::tileName(t) == s) return t;
    return -1;
}

static bool removeFromHand(std::vector<PhysTile>& h, int type, bool red) {
    for (size_t i = 0; i < h.size(); ++i)
        if (h[i].type == type && h[i].red == red) {
            h.erase(h.begin() + static_cast<long>(i));
            return true;
        }
    for (size_t i = 0; i < h.size(); ++i)
        if (h[i].type == type) {
            h.erase(h.begin() + static_cast<long>(i));
            return true;
        }
    return false;
}

struct ReplayState {
    struct P {
        std::vector<PhysTile> hand;
        std::vector<MeldState> melds;
        Counts discardCounts{};
        int nuki = 0;
        bool riichi = false;
        bool dblRiichi = false;
        sanma::MissedTiles missed;
        bool replacement = false;
        bool postPon = false;
        bool riichiFuriten = false;
        int dahaiCount = 0;
    };
    std::array<P, 3> p;
    int oya = -1;
    int honba = 0;
    // §7: ron events are logged nearest first. Only the first gets honba.
    bool ronSeen = false;
    int ronBonus() const { return ronSeen ? 0 : 200 * honba; }
    int pool = 0;
    int roundWind = 27;
    int callsMade = 0;
    std::vector<int> indicators;
    std::array<int, 3> scores{35000, 35000, 35000};
    ReplayState() {
        for (auto& q : p) q.discardCounts.fill(0);
    }
};

// Pass-furiten tracking in applyEvent costs shape checks per
// dahai; only the ankan test (F) and the pass-furiten tests (Q)
// need it.
static bool g_replayTrackFuriten = false;

// Defined below; applyEvent's pass-furiten mirror needs both.
struct OracleWin {
    bool complete = false;
    bool situationalOnly = false;
    int han = 0;
    int fu = 0;
    int yakuman = 0;
    int indicatorDora = 0;
    int meldDora = 0; // dora tiles sitting in melds (counted once)
    sanma::Payments pay{};
};
static OracleWin oracleEval(const ReplayState& rp, int winner,
                            int winType, bool winRed, bool tsumo,
                            bool situational);
static bool replayFuriten(const ReplayState& rp, int q);

static void applyEvent(ReplayState& rp, const json& e) {
    const std::string t = e.value("type", "");
    auto tileOf = [&](const json& j) {
        bool red = false;
        const int ty = typeFromName(j.get<std::string>(), red);
        return PhysTile{ty, red};
    };
    if (t == "start_kyoku") {
        rp = ReplayState{};
        rp.oya = e.value("oya", -1);
        rp.honba = e.value("honba", 0);
        rp.pool = e.value("kyotaku", 0);
        const std::string bakaze = e.value("bakaze", "E");
        rp.roundWind = bakaze == "S" ? 28 : bakaze == "W" ? 29 : 27;
        bool red = false;
        rp.indicators = {typeFromName(e.value("dora_marker", ""), red)};
        for (int q = 0; q < 3; ++q) {
            rp.scores[q] = e["scores"][q].get<int>();
            for (const auto& tj : e["tehai"][q])
                rp.p[q].hand.push_back(tileOf(tj));
        }
        return;
    }
    if (t == "hora" && e.value("actor", -1) != e.value("target", -1))
        rp.ronSeen = true;
    if (e.contains("scores") && e["scores"].is_array() &&
        (t == "hora" || t == "hora_scores" || t == "ryukyoku"))
        for (int q = 0; q < 3; ++q) rp.scores[q] = e["scores"][q].get<int>();
    const int actor = e.value("actor", -1);
    if (t == "pon") rp.p[actor].postPon = true;
    if (t == "daiminkan" || t == "kakan" || t == "ankan" || t == "nukidora")
        rp.p[actor].replacement = true;
    if (t == "tsumo") {
        rp.p[actor].hand.push_back(tileOf(e["pai"]));
        if (!rp.p[actor].replacement) rp.p[actor].missed.reset();
        rp.p[actor].replacement = false;
    } else if (t == "dahai") {
        const PhysTile pt = tileOf(e["pai"]);
        removeFromHand(rp.p[actor].hand, pt.type, pt.red);
        rp.p[actor].discardCounts[pt.type]++;
        rp.p[actor].dahaiCount++;
        auto& self = rp.p[actor];
        if (self.postPon && self.missed.any()) {
            auto used = fullCounts(self.hand, self.melds);
            used[sanma::kNorth] += self.nuki;
            const auto waits = shapeWaits(countsOf(self.hand), self.melds.size());
            for (int tile = 0; tile < sanma::kTileTypes; ++tile)
                if (used[tile] >= 4 || std::find(waits.begin(), waits.end(), tile) == waits.end())
                    self.missed.reset(tile);
        }
        self.postPon = false;
        // v3 §4: a discard need only complete the shape, even without yaku.
        if (g_replayTrackFuriten)
            for (int k = 1; k <= 2; ++k) {
                const int q = (actor + k) % 3;
                auto c = countsOf(rp.p[q].hand);
                ++c[pt.type];
                const int sets = rp.p[q].melds.size();
                if ((sets ? sanma::shantenStandardFor(c, 4 - sets) : sanma::shantenFast(c)) == -1) {
                    if (rp.p[q].riichi) rp.p[q].riichiFuriten = true;
                    else rp.p[q].missed.set(pt.type);
                }
            }
    } else if (t == "pon" || t == "daiminkan") {
        MeldState m;
        m.kind = t == "pon" ? MeldKind::Pon : MeldKind::Daiminkan;
        m.from = e.value("target", -1);
        const PhysTile pt = tileOf(e["pai"]);
        m.calledType = pt.type;
        m.tiles.push_back(pt);
        for (const auto& cj : e["consumed"]) {
            const PhysTile ct = tileOf(cj);
            removeFromHand(rp.p[actor].hand, ct.type, ct.red);
            m.tiles.push_back(ct);
        }
        rp.p[actor].melds.push_back(m);
        rp.callsMade++;
    } else if (t == "ankan") {
        MeldState m;
        m.kind = MeldKind::Ankan;
        m.from = -1;
        for (const auto& cj : e["consumed"]) {
            const PhysTile ct = tileOf(cj);
            removeFromHand(rp.p[actor].hand, ct.type, ct.red);
            m.tiles.push_back(ct);
        }
        if (!m.tiles.empty()) m.calledType = m.tiles[0].type;
        rp.p[actor].melds.push_back(m);
        rp.callsMade++;
    } else if (t == "kakan") {
        const PhysTile pt = tileOf(e["pai"]);
        removeFromHand(rp.p[actor].hand, pt.type, pt.red);
        for (auto& m : rp.p[actor].melds)
            if (m.kind == MeldKind::Pon && m.calledType == pt.type) {
                m.tiles.push_back(pt);
                m.kind = MeldKind::Kakan;
                break;
            }
        rp.callsMade++;
    } else if (t == "nukidora") {
        removeFromHand(rp.p[actor].hand, sanma::kNorth, false);
        rp.p[actor].nuki++;
        rp.callsMade++;
    } else if (t == "reach") {
        rp.p[actor].riichi = true;
        rp.p[actor].dblRiichi =
            rp.p[actor].dahaiCount == 0 && rp.callsMade == 0;
        rp.pool++;
        rp.scores[actor] -= 1000;
    } else if (t == "dora") {
        bool red = false;
        rp.indicators.push_back(typeFromName(e.value("pai", ""), red));
    }
}

static bool replayFuriten(const ReplayState& rp, int q) {
    const auto& pl = rp.p[q];
    if (pl.missed.any() || pl.riichiFuriten) return true;
    const Counts closed = countsOf(pl.hand);
    for (int t : shapeWaits(closed, (int)pl.melds.size()))
        if (pl.discardCounts[t] > 0) return true;
    return false;
}


// Recompute what the engine should pay for a win by `winner` on a
// tile, from the replayed state just before the hora event.
// `situational` marks wins the engine tops up with a situational
// yaku (chankan; haitei/houtei in the seeker tests, whose players
// only declare wins on the last tile).
static OracleWin oracleEval(const ReplayState& rp, int winner, int winType,
                            bool winRed, bool tsumo, bool situational) {
    OracleWin ow;
    const auto& pl = rp.p[winner];
    Counts closedC = countsOf(pl.hand);
    if (tsumo) closedC[winType]--;
    const std::vector<sanma::Meld> melds = toScoreMelds(pl.melds);
    int redFives = redsOf(pl.hand) + redsOfMelds(pl.melds);
    if (!tsumo && winRed) redFives += 1;
    sanma::ScoreContext ctx;
    ctx.seatWind = seatWindOf(winner, rp.oya);
    ctx.roundWind = rp.roundWind;
    ctx.tsumo = tsumo;
    ctx.riichi = pl.riichi ? (pl.dblRiichi ? 2 : 1) : 0;
    ctx.doraIndicators = rp.indicators;
    ctx.nukidora = pl.nuki;
    ctx.redFives = redFives;
    Counts full = closedC;
    full[winType]++;
    for (const auto& m : pl.melds)
        for (const auto& t : m.tiles) full[t.type]++;
    const sanma::ScoreResult sr =
        sanma::scoreHand(closedC, melds, winType, ctx);
    // Completeness with the melds fixed, mirroring the engine: a
    // yaku win is complete by construction; a situational-only win
    // needs a real decomposition against the fixed meld groups
    // (fuForCompleteHand > 0). A shanten test on meld-merged counts
    // would split a pon/kan and report phantom completions.
    int sitFu = 0;
    if (!sr.win && situational)
        sitFu = sanma::fuForCompleteHand(closedC, melds, winType, ctx);
    ow.complete = sr.win || sitFu > 0;
    if (!ow.complete) return ow;
    int nukiIndDora = 0;
    for (int ind : rp.indicators) {
        const int d = doraFromIndicator(ind);
        ow.indicatorDora += full[d];
        if (d == sanma::kNorth) nukiIndDora += pl.nuki;
        for (const auto& m : pl.melds)
            for (const auto& t : m.tiles)
                if (t.type == d) ow.meldDora++;
    }
    if (sr.win) {
        ow.han = sr.han;
        ow.fu = sr.fu;
        ow.yakuman = sr.yakuman;
        if (situational && sr.yakuman == 0) ow.han += 1;
    } else {
        // Situational-only: the engine's countDoraAll fallback,
        // including the nukied-North indicator stacking (visible
        // indicators; the oracle has no ura source -- a
        // pre-existing limitation, unchanged).
        ow.situationalOnly = true;
        ow.han = 1 + ow.indicatorDora + redFives + pl.nuki +
                 nukiIndDora;
        ow.fu = sitFu;
    }
    ow.pay = sanma::paymentsFor(ow.han, ow.fu, winner == rp.oya, tsumo,
                                ow.yakuman);
    return ow;
}

// ------------------------------------------------------------------
// D. Situational-only wins: dora counted once (fix 1) and proper fu
// (fix 5), verified end-to-end against the replay oracle
// ------------------------------------------------------------------

// Never calls, never wins: just throws the drawn tile.
class TsumogiriPlayer : public Player {
public:
    const char* name() const override { return "tsumogiri"; }
    Action onDraw(const View& v) override {
        Action a;
        a.type = ActType::Discard;
        const PhysTile d = v.hasDrawn ? v.drawn : v.hand.front();
        a.tileType = d.type;
        a.discardRed = d.red;
        return a;
    }
    Action onDiscard(const View&, int, PhysTile, bool) override { return {}; }
    Action onKan(const View&, int, KanWindow, int) override { return {}; }
    Action onNuki(const View&, int) override { return {}; }
};

// Builds an open hand (pons the dora type; pons / daiminkans
// non-yakuhai terminals and honors for fu), never riichis, and only
// ever wins on the very last tile -- where a hand with no yaku of
// its own is saved by haitei / houtei alone.
class SituationalSeeker : public Player {
public:
    const char* name() const override { return "situational-seeker"; }
    Action onDraw(const View& v) override {
        if (v.hasDrawn && v.drawable == 0) {
            Counts c = countsOf(v.hand);
            c[v.drawn.type]--;
            const auto waits =
                shapeWaits(c, (int)v.melds[v.self].size());
            if (std::find(waits.begin(), waits.end(), v.drawn.type) !=
                waits.end()) {
                Action a;
                a.type = ActType::Tsumo;
                return a;
            }
        }
        Action a;
        a.type = ActType::Discard;
        a.tileType = bestDiscardType(v);
        for (const auto& pt : v.hand)
            if (pt.type == a.tileType && pt.red) {
                a.discardRed = true;
                break;
            }
        return a;
    }
    // Greedy discard shared with the other scenario hunters.
    static int bestDiscardType(const View& v) {
        return greedyDiscardType(v);
    }
    Action onDiscard(const View& v, int, PhysTile tile, bool) override {
        if (v.drawable == 0) {
            Action a;
            a.type = ActType::Ron; // houtei window (engine validates)
            return a;
        }
        if (v.riichi[v.self]) return {};
        const Counts c = countsOf(v.hand);
        if (c[tile.type] < 2) return {};
        if (!v.doraIndicators.empty() &&
            tile.type == doraFromIndicator(v.doraIndicators[0])) {
            Action a;
            a.type = ActType::Pon; // meld full of dora tiles
            return a;
        }
        const bool toh =
            tile.type >= 27 || tile.type % 9 == 0 || tile.type % 9 == 8;
        const bool yakuhaiTile = tile.type >= 31 ||
                                 tile.type == v.seatWind() ||
                                 tile.type == v.roundWind;
        if (toh && !yakuhaiTile) {
            if (c[tile.type] >= 3 && v.drawable > 0) {
                Action a;
                a.type = ActType::Daiminkan;
                return a;
            }
            Action a;
            a.type = ActType::Pon;
            return a;
        }
        return {};
    }
    Action onKan(const View&, int, KanWindow, int) override { return {}; }
    Action onNuki(const View&, int) override { return {}; }
};

static void testSituationalWins() {
    SituationalSeeker seeker;
    TsumogiriPlayer t1, t2;
    bool foundDora = false, foundFu40 = false, foundFu30 = false;
    bool mismatch = false;
    std::string detail;
    for (uint64_t seed = 1;
         seed <= 600 && !(foundDora && foundFu40 && foundFu30) && !mismatch;
         ++seed) {
        const int sSeat = static_cast<int>(seed % 3);
        std::array<Player*, 3> lu{};
        int ti = 0;
        for (int s = 0; s < 3; ++s)
            lu[s] = (s == sSeat) ? static_cast<Player*>(&seeker)
                                 : static_cast<Player*>(ti++ == 0 ? &t1 : &t2);
        // Phase 1 (no log): only hanchan where the seeker won a
        // kyoku are worth replaying with the log on (playHanchan is
        // deterministic in the seed, so the replay is identical).
        const HanchanResult probe =
            playHanchan(lu, seed * 104729 + 11, EngineOptions{});
        bool seekerWon = false;
        for (const auto& k : probe.kyoku)
            if (k.wins[sSeat] > 0) seekerWon = true;
        if (!seekerWon) continue;
        std::ostringstream log;
        EngineOptions opt;
        opt.log = &log; // validate off: the seeker's last-tile ron
        // attempts are often not wins (silent engine fallbacks)
        playHanchan(lu, seed * 104729 + 11, opt);
        ReplayState rp;
        for (const auto& e : parseLog(log.str())) {
            if (e.value("type", "") == "hora") {
                const int winner = e.value("actor", -1);
                if (winner == sSeat) {
                    bool wred = false;
                    const int wt = typeFromName(e.value("pai", ""), wred);
                    const int target = e.value("target", -1);
                    const bool tsumo = (target == winner);
                    const OracleWin ow =
                        oracleEval(rp, winner, wt, wred, tsumo, true);
                    const auto& d = e["deltas"];
                    bool ok = ow.complete;
                    if (ok && tsumo) {
                        for (int q = 0; q < 3; ++q) {
                            int want;
                            if (q == winner) {
                                want = ow.pay.total + 200 * rp.honba +
                                       1000 * rp.pool;
                            } else {
                                const int share =
                                    (winner == rp.oya || q == rp.oya)
                                        ? ow.pay.tsumoFromDealer
                                        : ow.pay.tsumoFromNonDealer;
                                want = -(share + 100 * rp.honba);
                            }
                            if (d[q].get<int>() != want) ok = false;
                        }
                    } else if (ok) {
                        const int pay = ow.pay.ron + rp.ronBonus();
                        ok = d[target].get<int>() == -pay &&
                             d[winner].get<int>() == pay;
                    }
                    if (!ok) {
                        mismatch = true;
                        detail = "seed " + std::to_string(seed) +
                                 ": oracle han=" + std::to_string(ow.han) +
                                 " fu=" + std::to_string(ow.fu) +
                                 " disagrees with engine deltas";
                    }
                    if (ow.situationalOnly) {
                        if (ow.meldDora >= 1 && ow.han <= 4) {
                            // Sensitivity: had the meld dora been
                            // counted twice, the payment would differ.
                            const sanma::Payments dp =
                                sanma::paymentsFor(ow.han + ow.meldDora,
                                                   ow.fu, winner == rp.oya,
                                                   tsumo, 0);
                            if (dp.total != ow.pay.total) foundDora = true;
                        }
                        if (ow.fu == 40 && ow.han == 3 &&
                            !rp.p[winner].melds.empty())
                            foundFu40 = true;
                        if (ow.fu == 30) foundFu30 = true;
                    }
                }
                rp.pool = 0; // the win collects the sticks
            }
            applyEvent(rp, e);
        }
    }
    check("D every seeker win matches the replay oracle", !mismatch,
          detail);
    check("D situational-only win with dora in a meld (counted once)",
          foundDora);
    check("D situational-only open win at 3 han 40 fu", foundFu40);
    check("D situational-only win at 30 fu (old flat value)", foundFu30);
}

// ------------------------------------------------------------------
// E. Kuikae: the ponned tile type cannot be thrown right after a pon
// ------------------------------------------------------------------

// Pons only from a triplet in hand (a fourth copy stays), then
// deliberately tries to throw the ponned type.
class KuikaeProber : public Player {
public:
    const char* name() const override { return "kuikae-prober"; }
    Action onDraw(const View& v) override {
        Action a;
        a.type = ActType::Discard;
        if (!v.hasDrawn && v.ponCalledType >= 0 &&
            countsOf(v.hand)[v.ponCalledType] >= 1) {
            a.tileType = v.ponCalledType; // the illegal throw itself
            return a;
        }
        const PhysTile d = v.hasDrawn ? v.drawn : v.hand.front();
        a.tileType = d.type;
        a.discardRed = d.red;
        return a;
    }
    Action onDiscard(const View& v, int, PhysTile tile, bool) override {
        Action a;
        if (countsOf(v.hand)[tile.type] >= 3) a.type = ActType::Pon;
        return a;
    }
    Action onKan(const View&, int, KanWindow, int) override { return {}; }
    Action onNuki(const View&, int) override { return {}; }
};

// Pons from a pair or triplet and politely throws something else.
class PolitePonner : public Player {
public:
    const char* name() const override { return "polite-ponner"; }
    Action onDraw(const View& v) override {
        Action a;
        a.type = ActType::Discard;
        PhysTile d = v.hasDrawn ? v.drawn : v.hand.front();
        if (!v.hasDrawn && v.ponCalledType >= 0)
            for (const auto& t : v.hand)
                if (t.type != v.ponCalledType) {
                    d = t;
                    break;
                }
        a.tileType = d.type;
        a.discardRed = d.red;
        return a;
    }
    Action onDiscard(const View& v, int, PhysTile tile, bool) override {
        Action a;
        if (countsOf(v.hand)[tile.type] >= 2) a.type = ActType::Pon;
        return a;
    }
    Action onKan(const View&, int, KanWindow, int) override { return {}; }
    Action onNuki(const View&, int) override { return {}; }
};

static void testKuikae() {
    {
        KuikaeProber prober;
        TsumogiriPlayer t1, t2;
        std::array<Player*, 3> lu{&prober, &t1, &t2};
        bool ponSeen = false, logClean = true;
        long fallbacks = 0;
        for (uint64_t seed = 1; seed <= 300 && !ponSeen; ++seed) {
            std::ostringstream log;
            EngineOptions opt;
            opt.log = &log;
            const HanchanResult res =
                playHanchan(lu, seed * 31 + 7, opt);
            fallbacks += res.fallbacks;
            int pendingPonType = -1;
            for (const auto& e : parseLog(log.str())) {
                const std::string ty = e.value("type", "");
                if (ty == "start_kyoku") {
                    pendingPonType = -1;
                } else if (ty == "pon" && e.value("actor", -1) == 0) {
                    ponSeen = true;
                    bool red = false;
                    pendingPonType = typeFromName(e.value("pai", ""), red);
                } else if (ty == "dahai" && e.value("actor", -1) == 0 &&
                           pendingPonType >= 0) {
                    bool red = false;
                    if (typeFromName(e.value("pai", ""), red) ==
                        pendingPonType)
                        logClean = false;
                    pendingPonType = -1;
                }
            }
        }
        check("E kuikae: triplet-pon scenario occurred", ponSeen);
        check("E kuikae: the illegal throw is rejected (fallback used)",
              fallbacks > 0, "fallbacks=" + std::to_string(fallbacks));
        check("E kuikae: log never shows the ponned type thrown next",
              logClean);
    }
    {
        PolitePonner polite;
        TsumogiriPlayer t1, t2;
        std::array<Player*, 3> lu{&polite, &t1, &t2};
        bool ponSeen = false, clean = true;
        for (uint64_t seed = 1; seed <= 300 && !ponSeen; ++seed) {
            std::ostringstream log;
            EngineOptions opt;
            opt.log = &log;
            const HanchanResult res =
                playHanchan(lu, seed * 37 + 3, opt);
            if (res.fallbacks != 0) clean = false;
            for (const auto& e : parseLog(log.str()))
                if (e.value("type", "") == "pon" &&
                    e.value("actor", -1) == 0)
                    ponSeen = true;
        }
        check("E kuikae: polite-pon scenario occurred", ponSeen);
        check("E kuikae: a legal post-pon discard is accepted as-is",
              clean);
    }
}

// ------------------------------------------------------------------
// F. Chankan: kakan double ron + kyotaku order; ankan is kokushi-only
// ------------------------------------------------------------------

// Keeps only terminals/honors (kokushi shape), riichis on kokushi
// tenpai (to seed the pool), and attempts ron on every kan window.
class KokushiSeeker : public Player {
public:
    const char* name() const override { return "kokushi-seeker"; }
    Action onDraw(const View& v) override {
        Action a;
        a.type = ActType::Discard;
        if (v.riichi[v.self]) {
            a.tileType = v.drawn.type;
            a.discardRed = v.drawn.red;
            return a;
        }
        const Counts c = countsOf(v.hand);
        int bestType = -1, bestShanten = 99;
        bool bestSimple = false;
        for (int t = 0; t < sanma::kTileTypes; ++t) {
            if (c[t] == 0) continue;
            Counts after = c;
            after[t]--;
            const int s = sanma::shantenKokushi(after);
            const bool simple = t < 27 && t % 9 >= 1 && t % 9 <= 7;
            if (s < bestShanten ||
                (s == bestShanten && simple && !bestSimple)) {
                bestShanten = s;
                bestType = t;
                bestSimple = simple;
            }
        }
        a.tileType = bestType;
        if (bestShanten == 0 && v.menzen() && v.scores[v.self] >= 1000 &&
            v.drawable >= 3)
            a.type = ActType::Riichi;
        return a;
    }
    Action onDiscard(const View&, int, PhysTile, bool) override { return {}; }
    Action onKan(const View&, int, KanWindow, int) override {
        Action a;
        a.type = ActType::Ron;
        return a;
    }
    Action onNuki(const View&, int) override { return {}; }
};

// Greedy improver that attempts ron on every kan window and never
// wins any other way: its hand is an ordinary (non-kokushi) one, so
// on an ankan its ron must be rejected while a kokushi ron stands.
// (It improves its hand -- a tsumogiri player's dealt hand is
// essentially never complete in sanma, which would make the
// "plain hand was actually winning" side of the scenario
// unreachable.) It never sheds a terminal/honor pair or an edge
// taatsu (2-3 / 7-8), so its tenpai often waits on a terminal --
// the only tiles it can possibly complete on here are the p/s
// terminals the actor ankans.
class PlainSeeker : public Player {
public:
    const char* name() const override { return "plain-seeker"; }
    Action onDraw(const View& v) override {
        Action a;
        a.type = ActType::Discard;
        a.tileType = discardType(v);
        for (const auto& pt : v.hand)
            if (pt.type == a.tileType && pt.red) {
                a.discardRed = true;
                break;
            }
        // Riichi at the first tenpai: a yaku-less shape tenpai
        // could not ron anything, so its rejection on an ankan
        // would prove nothing. Riichi makes the hand genuinely
        // live (and its waits include terminals often enough via
        // the protected edge taatsu below).
        if (v.melds[v.self].empty() && v.nuki[v.self] == 0 &&
            v.scores[v.self] >= 1000 && v.drawable >= 3) {
            const Counts c = countsOf(v.hand);
            Counts after = c;
            after[a.tileType]--;
            if (sanma::shantenFast(after) == 0) a.type = ActType::Riichi;
        }
        return a;
    }
    static bool protectedTile(const Counts& c, int t) {
        if (isTermOrHonorT(t) && c[t] >= 2) return true;
        if (t >= 9 && t < 27) {
            const int num = t % 9;
            if (num == 1 && c[t + 1] > 0) return true; // 2 with a 3
            if (num == 2 && c[t - 1] > 0) return true; // 3 with a 2
            if (num == 6 && c[t + 1] > 0) return true; // 7 with an 8
            if (num == 7 && c[t - 1] > 0) return true; // 8 with a 7
        }
        return false;
    }
    static int discardType(const View& v) {
        const Counts c = countsOf(v.hand);
        const int g = greedyDiscardType(v);
        if (!protectedTile(c, g)) return g;
        // Greedy wants to shed a protected tile: take the best
        // shanten discard that is not protected instead.
        const int meldSets = (int)v.melds[v.self].size();
        int best = -1, bestSh = 99;
        for (int t = 0; t < sanma::kTileTypes; ++t) {
            if (c[t] == 0) continue;
            if (!v.hasDrawn && v.ponCalledType == t) continue;
            if (protectedTile(c, t)) continue;
            Counts after = c;
            after[t]--;
            const int sh = meldSets == 0
                               ? sanma::shantenFast(after)
                               : sanma::shantenStandardFor(after,
                                                           4 - meldSets);
            if (sh < bestSh) {
                bestSh = sh;
                best = t;
            }
        }
        return best >= 0 ? best : g;
    }
    Action onDiscard(const View&, int, PhysTile, bool) override { return {}; }
    Action onKan(const View&, int, KanWindow, int) override {
        Action a;
        a.type = ActType::Ron;
        return a;
    }
    Action onNuki(const View&, int) override { return {}; }
};



// Hunter for the kakan chankan scenario. A kakan tile has all
// four copies with the declarer (pon + added tile), so the only
// possible waits on it are SEQUENCE waits. Two more traps shape
// this player:
//  - the player whose discard FED the pon is always furiten on
//    the pon's type (its own discard) -- in a three-player game
//    that makes a kakan DOUBLE ron impossible: the feeder is
//    necessarily one of the two would-be winners. The scenario
//    therefore tests the reachable half of the audit point: the
//    non-feeder's ron stands, the feeder's ron is rejected
//    despite a complete hand.
//  - temporary furiten: with any second wait tile, an intervening
//    discard of it would leave the hunter furiten at the kakan
//    moment. So the targeted wait must be EXACTLY the target tile:
//    the kanchan window (T-1, T+1) is the only single-tile wait.
// The feeder side needs care: a player that shed a tile as its
// worst tile has an anti-correlated hand for ever completing on
// it. So the hunters BAIT: holding a kanchan window (X-1, X+1)
// plus a single X, a hunter deliberately discards X. If the kan
// actor pons it, the feeder is already window-ready on X (and
// furiten by construction); the other hunter reads the pon from
// the public melds and targets X the same way. At a targeted
// tenpai a hunter may riichi, but only to stock an empty pool --
// the stick then survives into a later kyoku, where the kakan
// ron can come from a dama hunter (a riichi winner's amount is
// not oracle-checkable because of ippatsu).
class TargetHunter : public Player {
public:
    const char* name() const override { return "target-hunter"; }
    Action onDraw(const View& v) override {
        if (v.ownDraws <= 1) baited_ = -1; // new kyoku
        const Counts c = countsOf(v.hand);
        // Bait: shed a single X whose kanchan window we hold.
        if (baited_ < 0 && targetType(v) < 0) {
            for (int X = 10; X <= 25; ++X) {
                if (X == 17 || X == 18) continue; // suit edges/boundary
                if (c[X] == 1 && c[X - 1] >= 1 && c[X + 1] >= 1) {
                    baited_ = X;
                    Action a;
                    a.type = ActType::Discard;
                    a.tileType = X;
                    for (const auto& pt : v.hand)
                        if (pt.type == X && pt.red) {
                            a.discardRed = true;
                            break;
                        }
                    return a;
                }
            }
        }
        int T = targetType(v);
        if (T < 0) T = baited_;
        Action a;
        a.type = ActType::Discard;
        a.tileType = (T >= 0) ? targetDiscardType(v, T)
                              : greedyDiscardType(v);
        for (const auto& pt : v.hand)
            if (pt.type == a.tileType && pt.red) {
                a.discardRed = true;
                break;
            }
        if (T >= 0 && v.melds[v.self].empty() &&
            v.nuki[v.self] == 0 && v.scores[v.self] >= 1000 &&
            v.drawable >= 3 && v.pool == 0) {
            // Riichi only to STOCK an empty pool: the stick then
            // survives into a later kyoku, where the kakan ron can
            // come from a dama hunter (a riichi winner's amount is
            // not oracle-checkable because of ippatsu).
            const Counts c = countsOf(v.hand);
            Counts after = c;
            after[a.tileType]--;
            const auto waits = shapeWaits(after, 0);
            if (std::find(waits.begin(), waits.end(), T) != waits.end())
                a.type = ActType::Riichi;
        }
        return a;
    }
    // A suited pon type of any opponent (only the kan actor pons
    // in this scenario), or -1 when no usable target exists. A type
    // is unusable when the hunter itself holds a copy (the
    // declarer can then never draw the fourth copy) or when it
    // cannot be waited on with a single-tile kanchan wait (suit
    // edges, honors, manzu).
    static int targetType(const View& v) {
        const Counts c = countsOf(v.hand);
        for (int p = 0; p < 3; ++p) {
            if (p == v.self) continue;
            for (const auto& m : v.melds[p])
                if (m.kind == MeldKind::Pon) {
                    const int T = m.calledType;
                    if (T < 9 || T > 26 || c[T] > 0) continue;
                    const int lo = (T <= 17) ? 9 : 18;
                    if (T == lo || T == lo + 8) continue;
                    return T;
                }
        }
        return -1;
    }
    static int targetDiscardType(const View& v, int T) {
        const Counts c = countsOf(v.hand);
        // The wait must be EXACTLY T: with any second wait tile, an
        // intervening discard of that tile would leave the hunter in
        // temporary furiten at the kakan moment. The kanchan window
        // (T-1, T+1) is the only single-tile wait on T.
        std::array<bool, sanma::kTileTypes> prot{};
        prot.fill(false);
        prot[T] = true; // discarding T would be furiten (and kills it)
        prot[T - 1] = true;
        prot[T + 1] = true;
        int best = -1, bestSh = 99, bestUk = -1;
        for (int t = 0; t < sanma::kTileTypes; ++t) {
            if (c[t] == 0 || prot[t]) continue;
            if (!v.hasDrawn && v.ponCalledType == t) continue;
            Counts after = c;
            after[t]--;
            const int sh = sanma::shantenFast(after);
            int uk = 0;
            if (sh <= 1) {
                Counts w = after;
                for (int u = 0; u < sanma::kTileTypes; ++u) {
                    if (w[u] >= 4) continue;
                    w[u]++;
                    if (sanma::shantenFast(w) < sh) uk += 4 - after[u];
                    w[u]--;
                }
            }
            if (sh < bestSh || (sh == bestSh && uk > bestUk)) {
                bestSh = sh;
                bestUk = uk;
                best = t;
            }
        }
        if (best < 0) { // everything protected: shed a non-window tile
            for (int t = 0; t < sanma::kTileTypes; ++t)
                if (c[t] > 0 && t != T) return t;
            return v.hand.front().type;
        }
        return best;
    }
    Action onDiscard(const View&, int, PhysTile, bool) override { return {}; }
    Action onKan(const View&, int, KanWindow, int) override {
        Action a;
        a.type = ActType::Ron;
        return a;
    }
    Action onNuki(const View&, int) override { return {}; }

private:
    int baited_ = -1; // tile type this hunter fed into the open
};

static void testKakanChankanFeederFuriten() {
    KanSeeker actor;
    actor.kakanDelay = 2; // give both hunters draws to complete on T
    TargetHunter k1, k2;
    bool found = false, amountsOk = false;
    std::string detail;
    // A kakan double ron is impossible in three-player mahjong:
    // the pon was necessarily fed by one of the two opponents, and
    // the feeder is furiten on that tile type (its own discard).
    // What CAN be scripted is the reachable half: a kakan where
    // BOTH hunters hold a complete hand on the added tile -- the
    // non-feeder's ron stands (paid in full, pool included), the
    // feeder's ron is rejected. Detection: a ronned kan never
    // reaches completeKan, so the log has NO kakan event; the
    // signature is the declarer's tsumo event followed by a hora
    // on the declarer, who still holds the pon plus its 4th copy.
    for (uint64_t seed = 1; seed <= 3000 && !found; ++seed) {
        const int aSeat = static_cast<int>(seed % 3);
        std::array<Player*, 3> lu{};
        int ki = 0;
        for (int s = 0; s < 3; ++s)
            lu[s] = (s == aSeat)
                        ? static_cast<Player*>(&actor)
                        : static_cast<Player*>(ki++ == 0 ? &k1 : &k2);
        // Phase 1 (no log): a hunter win can only be a kakan
        // chankan ron (hunters win only through kan windows, and
        // an ankan ron is kokushi-only).
        const HanchanResult probe =
            playHanchan(lu, seed * 15485863 + 5, EngineOptions{});
        bool hunterWon = false;
        for (const auto& k : probe.kyoku)
            for (int s = 0; s < 3; ++s)
                if (s != aSeat && k.wins[s] > 0) hunterWon = true;
        if (!hunterWon) continue;
        std::ostringstream log;
        EngineOptions opt;
        opt.log = &log;
        playHanchan(lu, seed * 15485863 + 5, opt);
        ReplayState rp;
        const auto events = parseLog(log.str());
        for (size_t i = 0; i < events.size() && !found; ++i) {
            const auto& e = events[i];
            const std::string ty = e.value("type", "");
            if (ty == "hora" && i >= 1 &&
                events[i - 1].value("type", "") == "tsumo" &&
                events[i - 1].value("actor", -1) ==
                    e.value("target", -2)) {
                const int A = e.value("target", -1);
                const int W = e.value("actor", -1);
                bool tred = false;
                const int T = typeFromName(e.value("pai", ""), tred);
                int feeder = -1;
                if (A >= 0 && A < 3)
                    for (const auto& m : rp.p[A].melds)
                        if (m.kind == MeldKind::Pon &&
                            m.calledType == T)
                            feeder = m.from;
                const int other = 3 - A - W; // the remaining seat
                if (A == aSeat && W != A && feeder == other &&
                    T != sanma::kNorth && rp.pool >= 1 &&
                    countsOf(rp.p[A].hand)[T] >= 1) {
                    const OracleWin ow =
                        oracleEval(rp, W, T, false, false, true);
                    const OracleWin of =
                        oracleEval(rp, other, T, false, false, true);
                    // The winner must be oracle-complete and not in
                    // riichi (ippatsu is not oracle-checkable); the
                    // feeder must ALSO be oracle-complete on T --
                    // its rejection then proves the furiten gate.
                    if (ow.complete && !rp.p[W].riichi && of.complete) {
                        found = true;
                        const int honbaNow = rp.honba;
                        const std::array<int, 3> scoresBefore = rp.scores;
                        const int poolBefore = rp.pool;
                        const int pay = ow.pay.ron + 200 * honbaNow;
                        amountsOk = true;
                        const auto& d = e["deltas"];
                        if (d[A].get<int>() != -pay ||
                            d[W].get<int>() != pay ||
                            d[other].get<int>() != 0)
                            amountsOk = false;
                        // The hora_scores event follows the hora.
                        if (i + 1 < events.size() &&
                            events[i + 1].value("type", "") ==
                                "hora_scores") {
                            const auto& sc = events[i + 1]["scores"];
                            if (sc[W].get<int>() - scoresBefore[W] !=
                                pay + 1000 * poolBefore)
                                amountsOk = false;
                            if (sc[A].get<int>() - scoresBefore[A] !=
                                -pay)
                                amountsOk = false;
                        } else {
                            amountsOk = false;
                        }
                        if (!amountsOk)
                            detail = "kakan chankan settlement mismatch";
                    }
                }
            }
            applyEvent(rp, e);
            if (ty == "hora") rp.pool = 0;
        }
    }
    check("F kakan chankan: non-feeder ron stands, feeder rejected",
          found);
    check("F kakan chankan: winner paid in full incl. pool",
          amountsOk, detail);
}

// Plain (non-kokushi) hunter for the ankan rejection half: it
// watches the public tile economy for a p/s terminal whose copies
// are all hidden (none in any river, none in its own hand) --
// such a terminal is likely concentrated in the kan actor's hand
// as a triplet/quad -- and deliberately builds the edge taatsu
// (2-3 or 7-8) for THAT terminal while completing the rest of the
// hand greedily, so that when the ankan comes it is genuinely
// complete on the tile. Furiten discipline: it never discards
// either of the penchan wait tiles (the terminal or the simple on
// the other side), and it does NOT riichi (a riichi hand that
// draws its simple wait must tsumogiri it and turns furiten);
// instead it protects dragon / value-wind pairs so the hand
// carries a yakuhai yaku -- a yaku-less shape tenpai could not
// ron anything, so its rejection would prove nothing. It
// ron-attempts every kan window; on an ankan the engine must
// reject it (kokushi-only).
class AnkanPlainHunter : public Player {
public:
    const char* name() const override { return "ankan-plain-hunter"; }
    Action onDraw(const View& v) override {
        Action a;
        a.type = ActType::Discard;
        a.tileType = chooseDiscard(v);
        for (const auto& pt : v.hand)
            if (pt.type == a.tileType && pt.red) {
                a.discardRed = true;
                break;
            }
        return a;
    }
    // The p/s terminal with the fewest visible copies that this
    // player does not itself hold or has ever discarded (its own
    // discard of X would make it furiten on X for the whole
    // kyoku), or -1.
    static int targetTerminal(const View& v) {
        static const int kTerms[4] = {9, 17, 18, 26}; // 1p 9p 1s 9s
        const Counts own = countsOf(v.hand);
        int best = -1, bestVisible = 99;
        for (int X : kTerms) {
            if (own[X] > 0) continue;
            if (v.discardCounts[v.self][X] > 0) continue;
            int visible = own[X];
            for (int p = 0; p < 3; ++p) {
                visible += v.discardCounts[p][X];
                for (const auto& m : v.melds[p])
                    for (const auto& t : m.tiles)
                        if (t.type == X) ++visible;
            }
            if (visible < bestVisible) {
                bestVisible = visible;
                best = X;
            }
        }
        return best;
    }
    static int chooseDiscard(const View& v) {
        const int X = targetTerminal(v);
        if (X < 0) return greedyDiscardType(v);
        const Counts c = countsOf(v.hand);
        // Penchan window for X: the edge taatsu (X+1, X+2) for a
        // 1-terminal, (X-2, X-1) for a 9-terminal; the OTHER wait
        // is the simple three steps out (X+3 / X-3). All three
        // types are furiten-critical and never discarded.
        const int sgn = (X % 9 == 0) ? 1 : -1;
        const int w1 = X + sgn * 1, w2 = X + sgn * 2, w3 = X + sgn * 3;
        const int suitLo = (X <= 17) ? 9 : 18;
        const int suitHi = suitLo + 8;
        auto prot = [&](int t) {
            if (t == w1 || t == w2 || t == w3) return true;
            if (c[t] >= 2 && t >= 31) return true; // dragon pair+
            if (c[t] >= 2 && (t == v.seatWind() || t == v.roundWind))
                return true; // value-wind pair+
            return false;
        };
        // Keep the wait set narrow: the window must be the ONLY
        // block of its suit in the hand (a second suited block
        // widens the waits and with them the furiten surface), so
        // shed non-window tiles of the target suit first.
        int shed = -1, shedKeep = 1 << 30;
        for (int t = suitLo; t <= suitHi; ++t) {
            if (c[t] == 0 || prot(t)) continue;
            if (!v.hasDrawn && v.ponCalledType == t) continue;
            int keep = c[t] * 100;
            if (c[t - 1]) keep += 10;
            if (t + 1 <= suitHi && c[t + 1]) keep += 10;
            if (keep < shedKeep) {
                shedKeep = keep;
                shed = t;
            }
        }
        if (shed >= 0) return shed;
        const int g = greedyDiscardType(v);
        if (!prot(g)) return g;
        int best = -1, bestSh = 99;
        for (int t = 0; t < sanma::kTileTypes; ++t) {
            if (c[t] == 0 || prot(t)) continue;
            if (!v.hasDrawn && v.ponCalledType == t) continue;
            Counts after = c;
            after[t]--;
            const int sh = sanma::shantenFast(after);
            if (sh < bestSh) {
                bestSh = sh;
                best = t;
            }
        }
        return best >= 0 ? best : g;
    }
    Action onDiscard(const View&, int, PhysTile, bool) override { return {}; }
    Action onKan(const View&, int, KanWindow, int) override {
        Action a;
        a.type = ActType::Ron;
        return a;
    }
    Action onNuki(const View&, int) override { return {}; }
};

static void testAnkanKokushiOnly() {
    g_replayTrackFuriten = true;
    KanSeeker actor;
    actor.tohOnly = true; // ankan must be a T/H tile for kokushi to ron
    actor.hoard = true;   // keep T/H pairs/triplets so 4-copy hands
                          // (ankan material) actually accumulate
    actor.ankanTerminalsOnly = true; // an honor ankan tile could
                                     // never complete the plain hand
    KokushiSeeker kok;
    AnkanPlainHunter plain;
    bool rejectedSeen = false; // ankan completed while the plain
                               // seeker held a complete hand on it
    bool kokushiStood = false; // kokushi ron on an ankan
    // The two halves of the audit scenario are decoupled: requiring
    // them in the SAME kan window (kokushi waiting on the tile at
    // the exact moment the plain hand is also complete on it)
    // stacks three independent low-probability conditions and is
    // not reachable by seed search in reasonable time (measured:
    // zero joint occurrences in ~1200 searched hanchan across
    // several player designs). Each half is asserted on its own
    // occurrence instead:
    //  - rejection: the plain seeker ron-attempts EVERY kan window
    //    by construction, so when an ankan event exists (the kan
    //    completed) while the plain seeker was oracle-complete on
    //    the tile and not furiten, its ron was necessarily refused
    //    by the kokushi-only ankan rule.
    //  - standing: a kokushi ron on an ankan (signature: hora on
    //    the declarer right after the declarer's tsumo, all four
    //    copies still in the declarer's hand).
    // A text pre-filter skips the full replay for hanchan whose
    // log contains neither an actor ankan nor a kokushi-seat hora.
    for (uint64_t seed = 1;
         seed <= 3000 && !(rejectedSeen && kokushiStood); ++seed) {
        const int aSeat = static_cast<int>(seed % 3);
        const int kSeat = (aSeat + 1) % 3;
        const int pSeat = (aSeat + 2) % 3;
        std::array<Player*, 3> lu{};
        lu[aSeat] = &actor;
        lu[kSeat] = &kok;
        lu[pSeat] = &plain;
        std::ostringstream log;
        EngineOptions opt;
        opt.log = &log;
        playHanchan(lu, seed * 32452843 + 9, opt);
        const std::string text = log.str();
        if (text.find("\"ankan\"") == std::string::npos &&
            text.find("\"hora\"") == std::string::npos)
            continue;
        ReplayState rp;
        const auto events = parseLog(text);
        for (size_t i = 0; i < events.size(); ++i) {
            const auto& e = events[i];
            const std::string ty = e.value("type", "");
            if (ty == "ankan" && e.value("actor", -1) == aSeat &&
                !rejectedSeen) {
                // An ankan event carries no "pai" field; its tile
                // is the first entry of "consumed".
                int T = -1;
                if (e.contains("consumed") && e["consumed"].is_array() &&
                    !e["consumed"].empty()) {
                    bool tred = false;
                    T = typeFromName(e["consumed"][0].get<std::string>(),
                                     tred);
                }
                if (T >= 0) {
                    const OracleWin op =
                        oracleEval(rp, pSeat, T, false, false, false);
                    if (op.complete && !op.situationalOnly &&
                        op.yakuman == 0 && !replayFuriten(rp, pSeat))
                        rejectedSeen = true;
                }
            }
            if (ty == "hora" && i >= 1 &&
                events[i - 1].value("type", "") == "tsumo" &&
                events[i - 1].value("actor", -1) == aSeat &&
                !kokushiStood) {
                const int A = e.value("target", -1);
                const int W = e.value("actor", -1);
                bool tred = false;
                const int T = typeFromName(e.value("pai", ""), tred);
                if (A == aSeat && W == kSeat && T != sanma::kNorth &&
                    countsOf(rp.p[A].hand)[T] == 4) {
                    const OracleWin ok_ =
                        oracleEval(rp, kSeat, T, false, false, false);
                    if (ok_.complete && ok_.yakuman >= 1)
                        kokushiStood = true;
                }
            }
            applyEvent(rp, e);
            if (ty == "hora") rp.pool = 0;
        }
    }
    check("F ankan chankan: non-kokushi ron rejected (kan completes)",
          rejectedSeen);
    check("F ankan chankan: kokushi ron stands", kokushiStood);
}

// KanSeeker that additionally ron-attempts every discard once
// four kans exist in the open: on the discard right after the
// fourth (split) kan, a ron must beat the suukaikan abort.
class KanRonSeeker : public KanSeeker {
public:
    const char* name() const override { return "kan-ron-seeker"; }
    Action onDiscard(const View& v, int discarder, PhysTile tile,
                     bool riichiDecl) override {
        if (kansInView(v) >= 4) {
            Action a;
            a.type = ActType::Ron;
            return a;
        }
        return KanSeeker::onDiscard(v, discarder, tile, riichiDecl);
    }
};

static bool isKanEvent(const std::string& ty) {
    return ty == "ankan" || ty == "daiminkan" || ty == "kakan";
}

static void testSuukaikanRonPriority() {
    KanRonSeeker p0, p1, p2;
    std::array<Player*, 3> lu{&p0, &p1, &p2};
    bool found = false;
    int abortSeen = 0;
    for (uint64_t seed = 1; seed <= 1500 && !found; ++seed) {
        std::ostringstream log;
        EngineOptions opt;
        opt.log = &log;
        playHanchan(lu, seed * 49979693 + 13, opt);
        // Pre-filter: the scenario needs at least 4 kan events.
        {
            int kans = 0;
            for (const auto& line : logLines(log.str()))
                if (lineIsEvent(line, "ankan") ||
                    lineIsEvent(line, "daiminkan") ||
                    lineIsEvent(line, "kakan"))
                    ++kans;
            if (kans < 4) continue;
        }
        // Per-kyoku scan.
        int kanCount = 0, actor4 = -1;
        std::array<int, 3> kansBy{0, 0, 0};
        int stage = 0; // 0 collecting kans, 1 awaiting actor4's dahai,
                       // 2 awaiting the ron on it
        for (const auto& e : parseLog(log.str())) {
            const std::string ty = e.value("type", "");
            if (ty == "start_kyoku") {
                kanCount = 0;
                kansBy = {0, 0, 0};
                stage = 0;
                continue;
            }
            if (ty == "ryukyoku" && e.value("reason", "") == "suukaikan")
                ++abortSeen;
            if (stage == 0 && isKanEvent(ty)) {
                const int a = e.value("actor", -1);
                if (a >= 0) {
                    kansBy[a]++;
                    if (++kanCount == 4) {
                        const int mx = std::max(
                            {kansBy[0], kansBy[1], kansBy[2]});
                        if (mx < 4) { // split across players
                            actor4 = a;
                            stage = 1;
                        }
                    }
                }
            } else if (stage == 1 && ty == "dahai" &&
                       e.value("actor", -1) == actor4) {
                stage = 2;
            } else if (stage == 2) {
                // The kan dora flip is logged between the dahai and
                // the responses, so "dora" (and similar bookkeeping
                // events) must not resolve the window; only the
                // kyoku moving on does.
                if (ty == "hora" && e.value("target", -1) == actor4)
                    found = true;
                else if (ty == "dahai" || ty == "tsumo" ||
                         ty == "start_kyoku" || ty == "ryukyoku" ||
                         ty == "end_kyoku" || ty == "hora") {
                    stage = 0;
                    kanCount = 0;
                    kansBy = {0, 0, 0};
                }
            }
        }
    }
    check("G ron on the post-4th-kan discard beats the suukaikan "
          "abort",
          found, "suukaikan aborts seen meanwhile: " +
                     std::to_string(abortSeen));
}

// Retain the ordinary KanSeeker calls and record a legal pon
// offered after the fourth kan in a split-kan kyoku.
class KanPonProbe : public KanSeeker {
public:
    bool offeredPon = false;
    Action onDiscard(const View& v, int discarder, PhysTile tile,
                     bool riichiDecl) override {
        if (v.drawable == 0) return {};
        const Action act = KanSeeker::onDiscard(v, discarder, tile, riichiDecl);
        if (act.type == ActType::Pon && kansInView(v) == 4) {
            const auto state = legalStateFor(v);
            const sanma::WindowContext window{
                sanma::DecisionWindow::DiscardResponse, tile.type, tile.red};
            if (*std::max_element(state.kansBy.begin(), state.kansBy.end()) < 4 &&
                sanma::isLegal(state, window, {sanma::LegalActionKind::Pon}))
                offeredPon = true;
        }
        return act;
    }
};

static void testSuukaikanAbortPriority() {
    // Mined from the same seed series as testSuukaikanRonPriority.
    constexpr uint64_t seed = 91 * 49979693ULL + 13;
    KanPonProbe p0, p1, p2;
    std::array<Player*, 3> lineup{&p0, &p1, &p2};
    std::ostringstream log;
    EngineOptions opt;
    opt.log = &log;
    playHanchan(lineup, seed, opt);

    const auto events = parseLog(log.str());
    std::array<int, 3> kansBy{};
    int kanCount = 0, fourthActor = -1;
    int splitWindows = 0;
    bool aborted = false;
    for (size_t i = 0; i < events.size(); ++i) {
        const auto& e = events[i];
        const auto type = e.value("type", "");
        if (type == "start_kyoku") {
            kansBy = {};
            kanCount = 0;
            fourthActor = -1;
        } else if (isKanEvent(type)) {
            const int actor = e.at("actor").get<int>();
            ++kansBy[actor];
            if (++kanCount == 4 && kansBy[actor] < 4) fourthActor = actor;
        } else if (type == "dahai" && fourthActor >= 0 &&
                   e.value("actor", -1) == fourthActor) {
            ++splitWindows;
            size_t next = i + 1;
            while (next < events.size() && events[next].value("type", "") == "dora")
                ++next;
            aborted = next + 1 < events.size() &&
                events[next].value("type", "") == "ryukyoku" &&
                events[next].value("reason", "") == "suukaikan" &&
                events[next].at("deltas") == json::array({0, 0, 0}) &&
                events[next + 1].value("type", "") == "end_kyoku";
            fourthActor = -1;
        }
    }
    check("G split fourth kan with no ron aborts immediately", splitWindows == 1 && aborted);
    check("G suukaikan abort beats a competing legal pon",
          splitWindows == 1 && (p0.offeredPon || p1.offeredPon || p2.offeredPon));
}

static void testSinglePlayerFourKans() {
    KanSeeker seeker;
    seeker.hoard = true; // kan material first: 4 kans by one player
                         // is a yakuman-class event under greedy play
    TsumogiriPlayer t1, t2;
    std::array<Player*, 3> lu{&seeker, &t1, &t2};
    bool found = false;
    for (uint64_t seed = 1; seed <= 1500 && !found; ++seed) {
        std::ostringstream log;
        EngineOptions opt;
        opt.log = &log;
        playHanchan(lu, seed * 99999989 + 17, opt);
        // Pre-filter: the seeker must have made at least 4 kans.
        {
            int kans = 0;
            for (const auto& line : logLines(log.str()))
                if ((lineIsEvent(line, "ankan") ||
                     lineIsEvent(line, "daiminkan") ||
                     lineIsEvent(line, "kakan")) &&
                    lineActorIs(line, 0))
                    ++kans;
            if (kans < 4) continue;
        }
        int kanCount = 0;
        bool suukaikan = false, continued = false;
        for (const auto& e : parseLog(log.str())) {
            const std::string ty = e.value("type", "");
            if (ty == "start_kyoku") {
                kanCount = 0;
                suukaikan = false;
                continued = false;
                continue;
            }
            if (isKanEvent(ty) && e.value("actor", -1) == 0) {
                ++kanCount;
            } else if (ty == "ryukyoku" &&
                       e.value("reason", "") == "suukaikan") {
                suukaikan = true;
            } else if (kanCount >= 4 && !suukaikan &&
                       (ty == "dahai" || ty == "tsumo" || ty == "hora")) {
                continued = true;
            }
            if (ty == "end_kyoku" && kanCount >= 4 && continued &&
                !suukaikan)
                found = true;
        }
    }
    check("G one player with 4 kans: no abort, the kyoku plays on",
          found);
}

// ------------------------------------------------------------------
// H. West boundary: top exactly 40000 at the end of South 3 ends
// the hanchan (no West entry)
// ------------------------------------------------------------------

static void testWestBoundary40000() {
    HeuristicPlayer h0, h1, h2;
    std::array<Player*, 3> lu{&h0, &h1, &h2};
    bool found = false;
    for (uint64_t seed = 1; seed <= 3000 && !found; ++seed) {
        std::ostringstream log;
        EngineOptions opt;
        opt.log = &log;
        const HanchanResult res = playHanchan(lu, seed * 641 + 19, opt);
        // Pre-filter: the final top score must already be 40000
        // (the replay below then checks the pre-pool top as well).
        if (std::max({res.finalScores[0], res.finalScores[1],
                      res.finalScores[2]}) != 40000)
            continue;
        ReplayState rp;
        bool sawS = false, sawW = false;
        std::string lastBakaze;
        int lastKyoku = 0;
        for (const auto& e : parseLog(log.str())) {
            if (e.value("type", "") == "start_kyoku") {
                lastBakaze = e.value("bakaze", "");
                lastKyoku = e.value("kyoku", 0);
                if (lastBakaze == "S") sawS = true;
                if (lastBakaze == "W") sawW = true;
            }
            applyEvent(rp, e);
        }
        const int topPre = std::max({rp.scores[0], rp.scores[1],
                                     rp.scores[2]});
        const int topFinal = std::max({res.finalScores[0],
                                       res.finalScores[1],
                                       res.finalScores[2]});
        const int minPre = std::min({rp.scores[0], rp.scores[1],
                                     rp.scores[2]});
        if (sawS && !sawW && lastBakaze == "S" && lastKyoku == 3 &&
            topPre == 40000 &&
            topFinal == 40000 && minPre >= 0)
            found = true;
    }
    check("H top exactly 40000 at end of South 3: no West entry",
          found);
}

// Nukis North at the first chance, then builds greedily and declares
// riichi at every tenpai discard (with the score / wall conditions
// met). Since the 2026-12-07 rule correction, nukidora preserves
// menzen (ankan-equivalent), so the engine must ACCEPT a post-nuki
// declaration, and a later win must be scored with the riichi yaku.
// (This test asserted the exact opposite before the correction.)
class NukiRiichiProber : public Player {
public:
    int riichiAttemptsAfterNuki = 0;
    const char* name() const override { return "nuki-riichi-prober"; }
    Action onDraw(const View& v) override {
        const Counts c = countsOf(v.hand);
        if (v.nuki[v.self] == 0 && c[sanma::kNorth] > 0 &&
            v.drawable > 0) {
            Action a;
            a.type = ActType::Nuki;
            return a;
        }
        if (v.riichi[v.self]) {
            // Locked: declare a completion (the engine validates
            // the yaku), otherwise tsumogiri.
            Action a;
            if (v.hasDrawn && sanma::shantenFast(c) == -1) {
                a.type = ActType::Tsumo;
                return a;
            }
            a.type = ActType::Discard;
            const PhysTile d = v.hasDrawn ? v.drawn : v.hand.front();
            a.tileType = d.type;
            a.discardRed = d.red;
            return a;
        }
        if (v.nuki[v.self] > 0) {
            if (v.scores[v.self] >= 1000 && v.drawable >= 3) {
                for (int t = 0; t < sanma::kTileTypes; ++t) {
                    if (c[t] == 0) continue;
                    Counts after = c;
                    after[t]--;
                    if (sanma::shantenFast(after) == 0) {
                        ++riichiAttemptsAfterNuki;
                        Action a;
                        a.type = ActType::Riichi;
                        a.tileType = t;
                        return a;
                    }
                }
            }
            Action a;
            a.type = ActType::Discard;
            a.tileType = SituationalSeeker::bestDiscardType(v);
            for (const auto& pt : v.hand)
                if (pt.type == a.tileType && pt.red) {
                    a.discardRed = true;
                    break;
                }
            return a;
        }
        // Before the nuki: tsumogiri to cycle draws until North shows.
        Action a;
        a.type = ActType::Discard;
        const PhysTile d = v.hasDrawn ? v.drawn : v.hand.front();
        a.tileType = d.type;
        a.discardRed = d.red;
        return a;
    }
    Action onDiscard(const View&, int, PhysTile, bool) override {
        Action a; // ron-attempt everything; the engine validates
        a.type = ActType::Ron;
        return a;
    }
    Action onKan(const View&, int, KanWindow, int) override { return {}; }
    Action onNuki(const View&, int) override { return {}; }
};

static void testNukiRiichiGate() {
    bool foundAccept = false; // nukied, attempted riichi, reach seen
    bool foundScored = false; // ... and a ron that pays the riichi
    for (uint64_t seed = 1; seed <= 6000 && !foundScored; ++seed) {
        NukiRiichiProber prober;
        TsumogiriPlayer t1, t2;
        const int pSeat = static_cast<int>(seed % 3);
        std::array<Player*, 3> lu{};
        int ti = 0;
        for (int s = 0; s < 3; ++s)
            lu[s] = (s == pSeat) ? static_cast<Player*>(&prober)
                                 : static_cast<Player*>(ti++ == 0 ? &t1
                                                                  : &t2);
        std::ostringstream log;
        EngineOptions opt;
        opt.log = &log;
        playHanchan(lu, seed * 104729 + 11, opt);
        // Replay: a reach by the prober with nuki > 0 already on
        // record proves acceptance. A ron win later in that kyoku
        // is decisive for scoring when the engine's payment equals
        // the with-riichi oracle exactly and differs from the
        // no-riichi counterfactual (ron has no ura dora; an
        // ippatsu ron matches neither oracle and is skipped).
        ReplayState rp;
        bool reachedAfterNuki = false;
        for (const auto& e : parseLog(log.str())) {
            const std::string ty = e.value("type", "");
            if (ty == "start_kyoku") reachedAfterNuki = false;
            if (ty == "reach" && e.value("actor", -1) == pSeat &&
                rp.p[pSeat].nuki > 0) {
                reachedAfterNuki = true;
                if (prober.riichiAttemptsAfterNuki > 0) foundAccept = true;
            }
            if (ty == "hora" && e.value("actor", -1) == pSeat &&
                e.value("target", -2) != pSeat && reachedAfterNuki &&
                e.contains("deltas")) {
                bool wred = false;
                const int wt = typeFromName(e.value("pai", ""), wred);
                const int discarder = e.value("target", -2);
                const OracleWin ow =
                    oracleEval(rp, pSeat, wt, wred, false, false);
                ReplayState rpNo = rp;
                rpNo.p[pSeat].riichi = false;
                rpNo.p[pSeat].dblRiichi = false;
                const OracleWin owNo =
                    oracleEval(rpNo, pSeat, wt, wred, false, false);
                // A ron hora's "deltas" are exactly this win's
                // payment (honba included, pool settled separately
                // in hora_scores).
                if (ow.complete &&
                    (!owNo.complete || owNo.pay.ron != ow.pay.ron)) {
                    const int pay = ow.pay.ron + rp.ronBonus();
                    const auto& d = e["deltas"];
                    if (d[pSeat].get<int>() == pay &&
                        d[discarder].get<int>() == -pay)
                        foundScored = true;
                }
            }
            applyEvent(rp, e);
        }
    }
    check("I riichi after nukidora accepted by the engine", foundAccept);
    check("I riichi after nukidora scored as riichi (ron payment)",
          foundScored);
}

// ------------------------------------------------------------------
// J. Nuki / ippatsu asymmetry (Fix batch 2026-12-07, user-confirmed
// rules): a riichi player's OWN nuki cancels their ippatsu (the
// rinshan tsumo that follows pays rinshan only); a ron on another
// player's nukied North is a plain ron for which the RONNER's
// ippatsu DOES count; and ANY player's nuki clears every open
// ippatsu window at the table (GPT review addition).
// ------------------------------------------------------------------

// scoreHand-confirmed tsumo check for the scenario players below
// (mirrors the helper in sim/players.cpp; detection only -- the
// engine re-scores authoritatively).
static bool flexTsumoWin(const View& v) {
    if (!v.hasDrawn) return false;
    const Counts c = countsOf(v.hand);
    if (static_cast<int>(v.hand.size()) % 3 != 2 ||
        sanma::shantenFast(c) != -1)
        return false;
    Counts closed = c;
    closed[v.drawn.type]--;
    sanma::ScoreContext ctx;
    ctx.seatWind = v.seatWind();
    ctx.roundWind = v.roundWind;
    ctx.tsumo = true;
    ctx.riichi = v.riichi[v.self] ? (v.dblRiichi[v.self] ? 2 : 1) : 0;
    ctx.doraIndicators = v.doraIndicators;
    ctx.nukidora = v.nuki[v.self];
    ctx.redFives = redsOf(v.hand) + redsOfMelds(v.melds[v.self]);
    const sanma::ScoreResult r =
        sanma::scoreHand(closed, toScoreMelds(v.melds[v.self]),
                         v.drawn.type, ctx);
    return r.win;
}

// Greedy closed-hand improver with switchable behaviors for the
// nuki/ippatsu scenarios. Never calls (menzen by construction).
class FlexPlayer : public Player {
public:
    bool riichiNorthWaitOnly = false; // riichi only on a North wait
    bool riichiPreferNorthPair = false; // prefer riichi discards
                                        // that leave a North pair+
    bool protectNorth = false;        // never discard North
    bool nukiPostRiichi = false;      // riichi + held North pair ->
                                      // nuki before anything else
    int nukiPostRiichiMinNorth = 2;   // held Norths needed for the
                                      // post-riichi nuki proposal
    bool riichiHoldSingleNorth = false; // riichi only when the
                                      // after hand holds exactly
                                      // one North (2026-12-10
                                      // drawn-only ruling test)
    bool ronOnNuki = false;           // ron-attempt nukied Norths
    int nukiAttemptsDrawnNorth = 0;   // post-riichi nuki proposals
    int nukiAttemptsOtherDraw = 0;    //   by drawn tile (group O)
    bool nukiDrawnProbe = false;      // observe WHICH physical
                                      // North a post-riichi nuki
                                      // consumed (must-fix 5)
    int probeHeldIdx = -1;            // hand index of the held
                                      // North at proposal time
    bool probePending = false;
    bool probeChecked = false;
    bool probeOk = true;
    const char* name() const override { return "flex"; }
    Action onDraw(const View& v) override {
        const Counts c = countsOf(v.hand);
        if (v.riichi[v.self]) {
            if (v.hasDrawn) {
                if (nukiDrawnProbe && probePending) {
                    if (v.drawnFromRinshan) {
                        // Rinshan follow-up of our nuki: the
                        // surviving North must be the held one,
                        // still at its recorded hand index (the
                        // drawn North was appended at the back;
                        // removing the held one instead would
                        // leave the drawn North near the back).
                        int idx = -1;
                        for (int i = 0; i < (int)v.hand.size(); ++i)
                            if (v.hand[i].type == sanma::kNorth) {
                                idx = i;
                                break;
                            }
                        if (idx >= 0) {
                            probeChecked = true;
                            if (idx != probeHeldIdx) probeOk = false;
                        }
                        probePending = false;
                    } else if (v.liveDraws == 1) {
                        probePending = false; // kyoku ended first
                    }
                }
                if (!v.drawnFromRinshan && nukiPostRiichi &&
                    c[sanma::kNorth] >= nukiPostRiichiMinNorth &&
                    v.drawable > 0) {
                    if (v.drawn.type == sanma::kNorth)
                        ++nukiAttemptsDrawnNorth;
                    else
                        ++nukiAttemptsOtherDraw;
                    if (nukiDrawnProbe &&
                        v.drawn.type == sanma::kNorth &&
                        c[sanma::kNorth] >= 2) {
                        // Held North = first North in hand order
                        // (the drawn one is at the back). The
                        // case distinguishes the two removals
                        // only when the held North is not
                        // immediately in front of the drawn one.
                        for (int i = 0; i < (int)v.hand.size(); ++i)
                            if (v.hand[i].type == sanma::kNorth) {
                                if (i < (int)v.hand.size() - 2) {
                                    probeHeldIdx = i;
                                    probePending = true;
                                }
                                break;
                            }
                    }
                    Action a;
                    a.type = ActType::Nuki;
                    return a;
                }
                if (flexTsumoWin(v)) {
                    Action a;
                    a.type = ActType::Tsumo;
                    return a;
                }
                Action a; // tsumogiri (also the rinshan tile)
                a.type = ActType::Discard;
                a.tileType = v.drawn.type;
                a.discardRed = v.drawn.red;
                return a;
            }
            Action a; // unreachable in practice (no pon under riichi)
            a.type = ActType::Discard;
            a.tileType = v.hand.front().type;
            return a;
        }
        if (v.hasDrawn && flexTsumoWin(v)) {
            Action a;
            a.type = ActType::Tsumo;
            return a;
        }
        // Riichi scan: a discard that leaves tenpai (optionally a
        // North wait), under the engine's own conditions.
        if (v.hasDrawn && v.menzen() && v.nuki[v.self] == 0 &&
            v.scores[v.self] >= 1000 && v.drawable >= 3) {
            int chosen = -1;
            for (int pass = 0; pass < 2 && chosen < 0; ++pass) {
                for (int t = 0; t < sanma::kTileTypes; ++t) {
                    if (c[t] == 0) continue;
                    Counts after = c;
                    after[t]--;
                    if (sanma::shantenFast(after) != 0) continue;
                    if (riichiNorthWaitOnly) {
                        const auto waits = shapeWaits(after, 0);
                        if (std::find(waits.begin(), waits.end(),
                                      sanma::kNorth) == waits.end())
                            continue;
                    }
                    if (riichiHoldSingleNorth &&
                        after[sanma::kNorth] != 1)
                        continue;
                    if (riichiPreferNorthPair && pass == 0 &&
                        after[sanma::kNorth] < 2)
                        continue;
                    chosen = t;
                    break;
                }
            }
            if (chosen >= 0) {
                Action a;
                a.type = ActType::Riichi;
                a.tileType = chosen;
                for (const auto& pt : v.hand)
                    if (pt.type == chosen && pt.red) a.discardRed = true;
                return a;
            }
        }
        Action a;
        a.type = ActType::Discard;
        a.tileType = pickDiscard(v);
        for (const auto& pt : v.hand)
            if (pt.type == a.tileType && pt.red) a.discardRed = true;
        return a;
    }
    int pickDiscard(const View& v) const {
        const int g = greedyDiscardType(v);
        if (!protectNorth || g != sanma::kNorth) return g;
        // protectNorth and greedy wants to shed North itself: take
        // the best non-North discard by resulting shanten instead.
        const Counts c = countsOf(v.hand);
        int best = -1, bestSh = 99;
        for (int t = 0; t < sanma::kTileTypes; ++t) {
            if (c[t] == 0 || t == sanma::kNorth) continue;
            Counts after = c;
            after[t]--;
            const int sh = sanma::shantenFast(after);
            if (sh < bestSh) {
                bestSh = sh;
                best = t;
            }
        }
        return best >= 0 ? best : g;
    }
    Action onDiscard(const View&, int, PhysTile, bool) override {
        Action a; // ron-attempt everything; the engine validates
        a.type = ActType::Ron;
        return a;
    }
    Action onKan(const View&, int, KanWindow, int) override { return {}; }
    Action onNuki(const View&, int) override {
        Action a;
        if (ronOnNuki) a.type = ActType::Ron;
        return a;
    }
};

// Nukis North at the first draw that finds one in hand, otherwise
// tsumogiris (so a dealt North stays in hand until its first turn).
// Never wins, never calls.
class NukierPlayer : public Player {
public:
    const char* name() const override { return "nukier"; }
    Action onDraw(const View& v) override {
        const Counts c = countsOf(v.hand);
        if (v.hasDrawn && c[sanma::kNorth] >= 1 && v.drawable > 0) {
            Action a;
            a.type = ActType::Nuki;
            return a;
        }
        Action a;
        a.type = ActType::Discard;
        const PhysTile d = v.hasDrawn ? v.drawn : v.hand.front();
        a.tileType = d.type;
        a.discardRed = d.red;
        return a;
    }
    Action onDiscard(const View&, int, PhysTile, bool) override {
        return {};
    }
    Action onKan(const View&, int, KanWindow, int) override { return {}; }
    Action onNuki(const View&, int) override { return {}; }
};

// Tsumo payment check against the replay oracle (same shape as the
// group D assertions). NOTE: a tsumo hora event's "deltas" are the
// CUMULATIVE kyoku deltas, so they are only comparable when no
// riichi stick was paid earlier in the kyoku (group D / M lineups
// never riichi). The scores-difference form below is the general
// one: the hora event carries the post-win scores, and the replay
// tracks the pre-win scores exactly (sticks already subtracted).
static bool tsumoDeltasMatch(const json& horaEv, const ReplayState& rp,
                             const OracleWin& ow, int winner) {
    const auto& d = horaEv["deltas"];
    for (int q = 0; q < 3; ++q) {
        int want;
        if (q == winner) {
            want = ow.pay.total + 200 * rp.honba + 1000 * rp.pool;
        } else {
            const int share = (winner == rp.oya || q == rp.oya)
                                  ? ow.pay.tsumoFromDealer
                                  : ow.pay.tsumoFromNonDealer;
            want = -(share + 100 * rp.honba);
        }
        if (d[q].get<int>() != want) return false;
    }
    return true;
}

// Fixed B4 seeds, with actual player decisions and settlement.
static void testKanSequences() {
    struct RinshanSeeker : KanSeeker {
        Action onDraw(const View& v) override {
            if (v.drawnFromRinshan &&
                sanma::shantenStandardFor(countsOf(v.hand),
                    4 - static_cast<int>(v.melds[v.self].size())) == -1) {
                Action a;
                a.type = ActType::Tsumo;
                return a;
            }
            return KanSeeker::onDraw(v);
        }
    };
    for (int seed : {7, 11}) {
        RinshanSeeker a, b, c;
        EngineOptions opt;
        std::ostringstream log;
        opt.validate = true;
        opt.log = &log;
        const auto res = playHanchan({&a, &b, &c}, seed, opt);
        const auto events = parseLog(log.str());
        ReplayState rp;
        bool found = false;
        int kyoku = -1;
        for (size_t i = 0; i < events.size(); ++i) {
            const auto& e = events[i];
            if (e["type"] == "start_kyoku") ++kyoku;
            if (seed == 7 && e["type"] == "kakan" && i + 6 < events.size() &&
                events[i+1]["type"] == "tsumo" && events[i+2]["type"] == "ankan" &&
                events[i+3]["type"] == "dora" && events[i+3]["pai"] == "C" &&
                events[i+4]["type"] == "tsumo" && events[i+5]["type"] == "dahai" &&
                events[i+6]["type"] == "dora" && events[i+6]["pai"] == "3p")
                found = res.kyoku.at(kyoku).u07 == 1 && res.u07 == 1;
            if (seed == 11 && e["type"] == "hora" && i >= 3 &&
                events[i-3]["type"] == "ankan" && events[i-2]["type"] == "dora" &&
                events[i-2]["pai"] == "9s" && events[i-1]["type"] == "tsumo" &&
                e["actor"] == 0 && e["target"] == 0 && e["pai"] == "6p") {
                const auto win = oracleEval(rp, 0, 14, false, true, true);
                auto before = rp;
                before.indicators.pop_back();
                const auto old = oracleEval(before, 0, 14, false, true, true);
                found = win.pay.total == 9000 && old.pay.total == 3000 &&
                        tsumoDeltasMatch(e, rp, win, 0);
            }
            applyEvent(rp, e);
        }
        check(seed == 7 ? "A U07 kakan then ankan: C before 3p, one occurrence"
                        : "A ankan rinshan win includes new 1s dora",
              found && !res.violations && !res.fallbacks);
    }
}

static bool tsumoScoresMatch(const json& horaEv, const ReplayState& rp,
                             const OracleWin& ow, int winner) {
    if (!horaEv.contains("scores")) return false;
    const auto& sc = horaEv["scores"];
    for (int q = 0; q < 3; ++q) {
        int want;
        if (q == winner) {
            want = ow.pay.total + 200 * rp.honba + 1000 * rp.pool;
        } else {
            const int share = (winner == rp.oya || q == rp.oya)
                                  ? ow.pay.tsumoFromDealer
                                  : ow.pay.tsumoFromNonDealer;
            want = -(share + 100 * rp.honba);
        }
        if (sc[q].get<int>() - rp.scores[q] != want) return false;
    }
    return true;
}

static void testNukiOwnIppatsuCancel() {
    FlexPlayer flex;
    flex.protectNorth = true;
    flex.nukiPostRiichi = true;
    flex.riichiPreferNorthPair = true;
    TsumogiriPlayer t1, t2;
    bool found = false;
    // A candidate is only decisive when the engine payment equals
    // the no-ippatsu oracle EXACTLY: any ippatsu (the bug) or ura
    // dora (invisible in the log) would add a han and change the
    // payment, so exact equality proves both are absent. Candidates
    // that pay more are ambiguous (ura suspect) and skipped.
    for (uint64_t seed = 1; seed <= 2500 && !found; ++seed) {
        const int rSeat = static_cast<int>(seed % 3);
        std::array<Player*, 3> lu{};
        int ti = 0;
        for (int s = 0; s < 3; ++s)
            lu[s] = (s == rSeat) ? static_cast<Player*>(&flex)
                                 : static_cast<Player*>(ti++ == 0 ? &t1
                                                                  : &t2);
        std::ostringstream log;
        EngineOptions opt;
        opt.log = &log;
        playHanchan(lu, seed * 104729 + 23, opt);
        const std::string text = log.str();
        if (text.find("\"nukidora\"") == std::string::npos ||
            text.find("\"hora\"") == std::string::npos)
            continue;
        ReplayState rp;
        int stage = 0; // 1 reach seen, 2 own nukidora, 3 rinshan draw
        for (const auto& e : parseLog(text)) {
            const std::string ty = e.value("type", "");
            const int actor = e.value("actor", -1);
            if (ty == "start_kyoku") stage = 0;
            if (ty == "reach" && actor == rSeat) stage = 1;
            if (ty == "nukidora" && actor == rSeat && stage == 1)
                stage = 2;
            if (ty == "tsumo" && actor == rSeat && stage == 2)
                stage = 3;
            if (ty == "dahai" && actor == rSeat && stage >= 2)
                stage = 0;
            if (ty == "hora" && actor == rSeat &&
                e.value("target", -2) == rSeat && stage == 3) {
                bool wred = false;
                const int wt = typeFromName(e.value("pai", ""), wred);
                const OracleWin ow =
                    oracleEval(rp, rSeat, wt, wred, true, true);
                // Sensitivity: one more han (ippatsu) must change
                // the payment, or the comparison proves nothing.
                const sanma::Payments plus = sanma::paymentsFor(
                    ow.han + 1, ow.fu, rSeat == rp.oya, true, ow.yakuman);
                // Sensitivity is the payments comparison itself
                // (at 5 han the +1 step to haneman still differs;
                // at 6+ han it can coincide and proves nothing).
                if (ow.complete && rp.p[rSeat].riichi &&
                    plus.total != ow.pay.total &&
                    tsumoScoresMatch(e, rp, ow, rSeat))
                    found = true;
                stage = 0;
            }
            applyEvent(rp, e);
            if (ty == "hora") rp.pool = 0;
        }
    }
    check("J1 own nuki cancels ippatsu: rinshan tsumo pays rinshan "
          "only",
          found);
}

static void testNukiRonIppatsuCounts() {
    FlexPlayer flex;
    flex.riichiNorthWaitOnly = true;
    flex.protectNorth = true;
    flex.ronOnNuki = true;
    NukierPlayer n1, n2;
    bool found = false;
    std::string detail;
    for (uint64_t seed = 1; seed <= 800 && !found; ++seed) {
        const int rSeat = static_cast<int>(seed % 3);
        std::array<Player*, 3> lu{};
        int ni = 0;
        for (int s = 0; s < 3; ++s)
            lu[s] = (s == rSeat) ? static_cast<Player*>(&flex)
                                 : static_cast<Player*>(ni++ == 0 ? &n1
                                                                  : &n2);
        std::ostringstream log;
        EngineOptions opt;
        opt.log = &log;
        playHanchan(lu, seed * 15485863 + 29, opt);
        const std::string text = log.str();
        if (text.find("\"pai\":\"N\"") == std::string::npos) continue;
        ReplayState rp;
        const auto events = parseLog(text);
        int stage = 0; // 1 = riichi window open, nothing cleared it
        for (size_t i = 0; i < events.size(); ++i) {
            const auto& e = events[i];
            const std::string ty = e.value("type", "");
            const int actor = e.value("actor", -1);
            if (ty == "start_kyoku") stage = 0;
            if (ty == "reach" && actor == rSeat) stage = 1;
            if ((ty == "pon" || ty == "daiminkan" || ty == "ankan" ||
                 ty == "kakan" || ty == "nukidora") &&
                stage == 1)
                stage = 0; // a completed call/nuki cleared the window
            if (ty == "tsumo" && actor == rSeat && stage == 1)
                stage = 0; // own next draw closes the window
            if (ty == "hora" && actor == rSeat && stage == 1 &&
                e.value("target", -2) != rSeat &&
                e.value("pai", "") == "N" && i >= 1 &&
                events[i - 1].value("type", "") == "tsumo" &&
                events[i - 1].value("actor", -1) ==
                    e.value("target", -1)) {
                const int xSeat = e.value("target", -1);
                const OracleWin ow = oracleEval(rp, rSeat, sanma::kNorth,
                                                false, false, false);
                const sanma::Payments withIpp = sanma::paymentsFor(
                    ow.han + 1, ow.fu, rSeat == rp.oya, false, ow.yakuman);
                if (ow.complete && rp.p[rSeat].riichi &&
                    countsOf(rp.p[xSeat].hand)[sanma::kNorth] >= 1 &&
                    withIpp.ron != ow.pay.ron) {
                    const int pay = withIpp.ron + rp.ronBonus();
                    const auto& d = e["deltas"];
                    if (d[xSeat].get<int>() == -pay &&
                        d[rSeat].get<int>() == pay)
                        found = true;
                    else
                        detail = "nuki ron does not include ippatsu";
                }
                stage = 0;
            }
            applyEvent(rp, e);
            if (ty == "hora") rp.pool = 0;
        }
    }
    check("J2 ron on a nukied North: the ronner's ippatsu counts",
          found, detail);
}

static void testNukiClearsOthersIppatsu() {
    FlexPlayer flex; // plain riichi player
    NukierPlayer n1, n2;
    bool found = false;
    std::string detail;
    for (uint64_t seed = 1; seed <= 800 && !found; ++seed) {
        const int rSeat = static_cast<int>(seed % 3);
        std::array<Player*, 3> lu{};
        int ni = 0;
        for (int s = 0; s < 3; ++s)
            lu[s] = (s == rSeat) ? static_cast<Player*>(&flex)
                                 : static_cast<Player*>(ni++ == 0 ? &n1
                                                                  : &n2);
        std::ostringstream log;
        EngineOptions opt;
        opt.log = &log;
        playHanchan(lu, seed * 32452843 + 31, opt);
        ReplayState rp;
        int stage = 0; // 1 window open, 2 cleared by another's nuki
        int tsumoCount = 0;
        for (const auto& e : parseLog(log.str())) {
            const std::string ty = e.value("type", "");
            const int actor = e.value("actor", -1);
            if (ty == "start_kyoku") {
                stage = 0;
                tsumoCount = 0;
            }
            if (ty == "tsumo") ++tsumoCount;
            if (ty == "reach" && actor == rSeat) stage = 1;
            if (stage == 1 && (ty == "pon" || ty == "daiminkan" ||
                               ty == "ankan" || ty == "kakan"))
                stage = 0; // cleared by something else: not this test
            if (ty == "nukidora" && actor != rSeat && stage == 1)
                stage = 2;
            if (ty == "tsumo" && actor == rSeat) stage = 0;
            if (ty == "hora" && actor == rSeat &&
                e.value("target", -2) != rSeat && stage == 2) {
                bool wred = false;
                const int wt = typeFromName(e.value("pai", ""), wred);
                const bool houtei = (54 - tsumoCount) == 0;
                const OracleWin ow =
                    oracleEval(rp, rSeat, wt, wred, false, houtei);
                const sanma::Payments withIpp = sanma::paymentsFor(
                    ow.han + 1, ow.fu, rSeat == rp.oya, false, ow.yakuman);
                if (ow.complete && rp.p[rSeat].riichi &&
                    withIpp.ron != ow.pay.ron) {
                    const int pay = ow.pay.ron + rp.ronBonus();
                    const int target = e.value("target", -1);
                    const auto& d = e["deltas"];
                    if (d[target].get<int>() == -pay &&
                        d[rSeat].get<int>() == pay)
                        found = true;
                    else
                        detail = "ron after another's nuki still "
                                 "includes ippatsu";
                }
                stage = 0;
            }
            applyEvent(rp, e);
            if (ty == "hora") rp.pool = 0;
        }
    }
    check("J3 another player's nuki clears the riichi player's "
          "ippatsu window",
          found, detail);
}

// ------------------------------------------------------------------
// ------------------------------------------------------------------
// O. Nukidora / menzen equivalence (rule correction 2026-12-07):
// nuki is exactly an ankan for menzen purposes. (1) A closed hand
// that nukied still earns menzen tsumo. (2) A nuki under riichi is
// legal only when the wait set is preserved: drawing the North
// itself always qualifies (the nukied copy is the drawn one, the
// shape is unchanged), while nuking one North of a North pair on
// a non-North draw breaks the pair and must be rejected.
// ------------------------------------------------------------------

// Nukis at the first chance, then builds a closed hand greedily
// and declares every scoreHand-confirmed tsumo. Never riichis,
// never calls.
class NukiTsumoProber : public Player {
public:
    const char* name() const override { return "nuki-tsumo-prober"; }
    Action onDraw(const View& v) override {
        const Counts c = countsOf(v.hand);
        if (v.hasDrawn && v.nuki[v.self] == 0 &&
            c[sanma::kNorth] > 0 && v.drawable > 0) {
            Action a;
            a.type = ActType::Nuki;
            return a;
        }
        if (v.hasDrawn && flexTsumoWin(v)) {
            Action a;
            a.type = ActType::Tsumo;
            return a;
        }
        Action a;
        a.type = ActType::Discard;
        a.tileType = greedyDiscardType(v);
        for (const auto& pt : v.hand)
            if (pt.type == a.tileType && pt.red) {
                a.discardRed = true;
                break;
            }
        return a;
    }
    Action onDiscard(const View&, int, PhysTile, bool) override {
        return {};
    }
    Action onKan(const View&, int, KanWindow, int) override { return {}; }
    Action onNuki(const View&, int) override { return {}; }
};

static void testNukiMenzenTsumo() {
    bool found = false;
    for (uint64_t seed = 1; seed <= 4000 && !found; ++seed) {
        NukiTsumoProber prober;
        TsumogiriPlayer t1, t2;
        const int pSeat = static_cast<int>(seed % 3);
        std::array<Player*, 3> lu{};
        int ti = 0;
        for (int s = 0; s < 3; ++s)
            lu[s] = (s == pSeat) ? static_cast<Player*>(&prober)
                                 : static_cast<Player*>(ti++ == 0 ? &t1
                                                                  : &t2);
        std::ostringstream log;
        EngineOptions opt;
        opt.log = &log;
        playHanchan(lu, seed * 104729 + 31, opt);
        ReplayState rp;
        for (const auto& e : parseLog(log.str())) {
            const std::string ty = e.value("type", "");
            if (ty == "hora" && e.value("actor", -1) == pSeat &&
                e.value("target", -2) == pSeat &&
                rp.p[pSeat].nuki >= 1 && !rp.p[pSeat].riichi) {
                bool wred = false;
                const int wt = typeFromName(e.value("pai", ""), wred);
                // Direct re-score of the replayed hand: the yaku
                // list itself must contain menzen tsumo even though
                // a North was nukied this kyoku.
                const auto& pl = rp.p[pSeat];
                Counts closedC = countsOf(pl.hand);
                closedC[wt]--;
                sanma::ScoreContext ctx;
                ctx.seatWind = seatWindOf(pSeat, rp.oya);
                ctx.roundWind = rp.roundWind;
                ctx.tsumo = true;
                ctx.doraIndicators = rp.indicators;
                ctx.nukidora = pl.nuki;
                ctx.redFives =
                    redsOf(pl.hand) + redsOfMelds(pl.melds);
                const sanma::ScoreResult sr = sanma::scoreHand(
                    closedC, toScoreMelds(pl.melds), wt, ctx);
                bool hasMenzenTsumo = false;
                for (const auto& y : sr.yaku)
                    if (y.name == "menzen tsumo") hasMenzenTsumo = true;
                const OracleWin ow =
                    oracleEval(rp, pSeat, wt, wred, true, false);
                // Decisive only when dropping the menzen-tsumo han
                // would change the payment (no limit plateau), and
                // the engine payment matches the oracle exactly (a
                // rinshan / haitei bonus han would break the match
                // and the candidate is skipped).
                if (sr.win && sr.yakuman == 0 && hasMenzenTsumo &&
                    ow.complete &&
                    sanma::paymentsFor(sr.han - 1, sr.fu,
                                       pSeat == rp.oya, true, 0)
                            .total != ow.pay.total &&
                    tsumoScoresMatch(e, rp, ow, pSeat))
                    found = true;
            }
            applyEvent(rp, e);
        }
    }
    check("O menzen tsumo still awarded after a nukidora", found);
}

static void testRiichiNukiWaitPreserved() {
    bool foundAccept = false; // post-riichi nuki on a drawn North
    bool foundReject = false; // pair-breaking attempts, none accepted
    for (uint64_t seed = 1; seed <= 4000 &&
         !(foundAccept && foundReject);
         ++seed) {
        FlexPlayer flex;
        flex.protectNorth = true;
        flex.riichiPreferNorthPair = true;
        flex.nukiPostRiichi = true;
        TsumogiriPlayer t1, t2;
        const int rSeat = static_cast<int>(seed % 3);
        std::array<Player*, 3> lu{};
        int ti = 0;
        for (int s = 0; s < 3; ++s)
            lu[s] = (s == rSeat) ? static_cast<Player*>(&flex)
                                 : static_cast<Player*>(ti++ == 0 ? &t1
                                                                  : &t2);
        std::ostringstream log;
        EngineOptions opt;
        opt.log = &log;
        playHanchan(lu, seed * 104729 + 29, opt);
        // Every post-riichi nukidora by the flex seat must be the
        // wait-preserving kind: the draw that triggered the
        // decision (the flex seat's latest own tsumo event) is the
        // North itself. A nukidora after any other draw would be
        // the pair-breaking case leaking through.
        bool riichiSeen = false;
        std::string lastDraw;
        bool invariantOk = true;
        bool acceptedHere = false;
        for (const auto& e : parseLog(log.str())) {
            const std::string ty = e.value("type", "");
            const int actor = e.value("actor", -1);
            if (ty == "start_kyoku") {
                riichiSeen = false;
                lastDraw.clear();
            }
            if (ty == "tsumo" && actor == rSeat)
                lastDraw = e.value("pai", "");
            if (ty == "reach" && actor == rSeat) riichiSeen = true;
            if (ty == "nukidora" && actor == rSeat && riichiSeen) {
                if (lastDraw == "N")
                    acceptedHere = true;
                else
                    invariantOk = false;
            }
        }
        if (acceptedHere) foundAccept = true;
        if (invariantOk && flex.nukiAttemptsOtherDraw > 0)
            foundReject = true;
    }
    check("O riichi-then-nuki on a drawn North accepted", foundAccept);
    check("O riichi-then-nuki breaking a North pair rejected",
          foundReject);
}

// Developer ruling, 2026-12-10: under riichi ONLY the just-drawn
// North may be nukied; a North held at declaration may not be
// nukied on any other draw, regardless of wait preservation
// (the former engine rule). The prober riichis only with a
// single held North in the tenpai shape and proposes nuki on
// every post-riichi draw that finds one; the log scan asserts
// every accepted post-riichi nukidora was triggered by drawing
// the North itself, and that other-draw proposals were made
// (and none leaked through).
static void testRiichiNukiDrawnOnly() {
    bool foundAccept = false; // post-riichi nuki on a drawn North
    bool foundReject = false; // held-single-North attempts, none in
    for (uint64_t seed = 1; seed <= 6000 &&
         !(foundAccept && foundReject);
         ++seed) {
        FlexPlayer flex;
        flex.protectNorth = true;
        flex.riichiHoldSingleNorth = true;
        flex.nukiPostRiichi = true;
        flex.nukiPostRiichiMinNorth = 1;
        TsumogiriPlayer t1, t2;
        const int rSeat = static_cast<int>(seed % 3);
        std::array<Player*, 3> lu{};
        int ti = 0;
        for (int s = 0; s < 3; ++s)
            lu[s] = (s == rSeat) ? static_cast<Player*>(&flex)
                                 : static_cast<Player*>(ti++ == 0 ? &t1
                                                                  : &t2);
        std::ostringstream log;
        EngineOptions opt;
        opt.log = &log;
        playHanchan(lu, seed * 104729 + 37, opt);
        bool riichiSeen = false;
        std::string lastDraw;
        bool invariantOk = true;
        bool acceptedHere = false;
        for (const auto& e : parseLog(log.str())) {
            const std::string ty = e.value("type", "");
            const int actor = e.value("actor", -1);
            if (ty == "start_kyoku") {
                riichiSeen = false;
                lastDraw.clear();
            }
            if (ty == "tsumo" && actor == rSeat)
                lastDraw = e.value("pai", "");
            if (ty == "reach" && actor == rSeat) riichiSeen = true;
            if (ty == "nukidora" && actor == rSeat && riichiSeen) {
                if (lastDraw == "N")
                    acceptedHere = true;
                else
                    invariantOk = false;
            }
        }
        if (acceptedHere) foundAccept = true;
        if (invariantOk && flex.nukiAttemptsOtherDraw > 0)
            foundReject = true;
    }
    check("O riichi nuki of the drawn North accepted (single held)",
          foundAccept);
    check("O riichi nuki of a held North on another draw rejected",
          foundReject);
}

// Must-fix 5 (Codex phase-4 verification): post-riichi nuki
// EXECUTION must consume the drawn North individual. The
// legality gate was already drawn-only, but execution removed
// the first North in hand order -- a held one when the hand
// held one and drew another. Tile counts are identical either
// way (which is why the tests above pass regardless), so the
// prober observes hand ORDER: it riichis holding a single
// North, draws a second North, nukis, and on the rinshan
// follow-up checks that the surviving North still sits at the
// held North's recorded index.
static void testRiichiNukiDrawnConsumed() {
    bool foundChecked = false;
    bool allOk = true;
    for (uint64_t seed = 1; seed <= 6000 && !foundChecked; ++seed) {
        FlexPlayer flex;
        flex.protectNorth = true;
        flex.riichiHoldSingleNorth = true;
        flex.nukiPostRiichi = true;
        flex.nukiPostRiichiMinNorth = 1;
        flex.nukiDrawnProbe = true;
        TsumogiriPlayer t1, t2;
        const int rSeat = static_cast<int>(seed % 3);
        std::array<Player*, 3> lu{};
        int ti = 0;
        for (int s = 0; s < 3; ++s)
            lu[s] = (s == rSeat) ? static_cast<Player*>(&flex)
                                 : static_cast<Player*>(ti++ == 0 ? &t1
                                                                  : &t2);
        std::ostringstream log;
        EngineOptions opt;
        opt.log = &log;
        playHanchan(lu, seed * 104729 + 41, opt);
        if (flex.probeChecked) {
            foundChecked = true;
            if (!flex.probeOk) allOk = false;
        }
    }
    check("O riichi nuki consumes the drawn North individual",
          foundChecked && allOk);
}

// K. Honba transitions (Fix C + GPT contrast pair): a plain
// exhaustive draw always adds a honba; a nagashi mangan settlement
// follows the dealer-tenpai renchan judgment instead -- dealer
// tenpai: renchan and honba +1; dealer noten: dealer rotates and
// honba stays unchanged (v3.0 §8 supersedes the 2026-12-07 reset
// ruling). The kyotaku pool carries over either way.
// ------------------------------------------------------------------

static void testHonbaPlainDrawVsNagashi() {
    // K1: plain exhaustive draw, dealer noten -> honba +1, rotate.
    {
        TsumogiriPlayer t0, t1, t2;
        std::array<Player*, 3> lu{&t0, &t1, &t2};
        bool found = false;
        for (uint64_t seed = 1; seed <= 200 && !found; ++seed) {
            std::ostringstream log;
            EngineOptions opt;
            opt.log = &log;
            playHanchan(lu, seed * 31 + 7, opt);
            int prevHonba = -1, prevOya = -1;
            bool pending = false;
            for (const auto& e : parseLog(log.str())) {
                const std::string ty = e.value("type", "");
                if (ty == "start_kyoku") {
                    if (pending) {
                        if (e.value("honba", -1) == prevHonba + 1 &&
                            e.value("oya", -2) == (prevOya + 1) % 3)
                            found = true;
                        pending = false;
                    }
                    prevHonba = e.value("honba", 0);
                    prevOya = e.value("oya", -1);
                }
                if (ty == "ryukyoku" &&
                    e.value("reason", "") == "exhaustive" &&
                    prevOya >= 0 &&
                    !e["tenpai"][prevOya].get<bool>())
                    pending = true;
            }
        }
        check("K1 plain draw, dealer noten: honba +1 and dealer "
              "rotates",
              found);
    }
    // K2/K3: nagashi mangan with a riichi stick in the pool.
    {
        NagashiSeeker s0, s1;
        KokushiSeeker kok;
        bool foundK2 = false, foundK3 = false;
        std::string detail;
        for (uint64_t seed = 1;
             seed <= 600 && !(foundK2 && foundK3); ++seed) {
            const int kSeat = static_cast<int>(seed % 3);
            std::array<Player*, 3> lu{};
            int si = 0;
            for (int s = 0; s < 3; ++s)
                lu[s] = (s == kSeat)
                            ? static_cast<Player*>(&kok)
                            : static_cast<Player*>(si++ == 0 ? &s0 : &s1);
            // Phase 1 probe: a nagashi kyoku with a riichi in it.
            const HanchanResult probe =
                playHanchan(lu, seed * 49979693 + 37, EngineOptions{});
            bool interesting = false;
            for (const auto& k : probe.kyoku)
                if (k.nagashi >= 0 &&
                    k.riichiDeclared[0] + k.riichiDeclared[1] +
                            k.riichiDeclared[2] >=
                        1)
                    interesting = true;
            if (!interesting) continue;
            std::ostringstream log;
            EngineOptions opt;
            opt.log = &log;
            playHanchan(lu, seed * 49979693 + 37, opt);
            int prevHonba = -1, prevOya = -1, prevKyotaku = 0;
            int reaches = 0;
            int pending = 0; // 2 = K2 (dealer noten), 3 = K3 (tenpai)
            int poolAtEnd = 0;
            for (const auto& e : parseLog(log.str())) {
                const std::string ty = e.value("type", "");
                if (ty == "start_kyoku") {
                    if (pending == 2) {
                        if (e.value("honba", -1) == prevHonba &&
                            e.value("oya", -2) == (prevOya + 1) % 3 &&
                            e.value("kyotaku", -1) == poolAtEnd)
                            foundK2 = foundK2 || prevHonba > 0;
                        else
                            detail = "dealer-noten nagashi transition "
                                     "mismatch";
                    }
                    if (pending == 3) {
                        if (e.value("honba", -1) == prevHonba + 1 &&
                            e.value("oya", -2) == prevOya &&
                            e.value("kyotaku", -1) == poolAtEnd)
                            foundK3 = true;
                        else
                            detail = "dealer-tenpai nagashi transition "
                                     "mismatch";
                    }
                    pending = 0;
                    prevHonba = e.value("honba", 0);
                    prevOya = e.value("oya", -1);
                    prevKyotaku = e.value("kyotaku", 0);
                    reaches = 0;
                }
                if (ty == "reach") ++reaches;
                if (ty == "ryukyoku" &&
                    e.value("reason", "") == "nagashi mangan" &&
                    prevOya >= 0) {
                    poolAtEnd = prevKyotaku + reaches;
                    if (poolAtEnd >= 1)
                        pending =
                            e["tenpai"][prevOya].get<bool>() ? 3 : 2;
                }
            }
        }
        check("K2 nagashi, dealer noten: nonzero honba preserved, dealer "
              "rotates, pool carried",
              foundK2, detail);
        check("K3 nagashi, dealer tenpai: renchan, honba +1, pool "
              "carried",
              foundK3, detail);
    }
}

// ------------------------------------------------------------------
// L. Haitei responses are ron-only (Fix D): pon / daiminkan
// declarations on the final discard (drawable == 0) must be
// rejected by the engine.
// ------------------------------------------------------------------

class HaiteiCallProber : public Player {
public:
    int attempts = 0;
    const char* name() const override { return "haitei-call-prober"; }
    Action onDraw(const View& v) override {
        Action a;
        a.type = ActType::Discard;
        const PhysTile d = v.hasDrawn ? v.drawn : v.hand.front();
        a.tileType = d.type;
        a.discardRed = d.red;
        return a;
    }
    Action onDiscard(const View& v, int, PhysTile tile, bool) override {
        if (v.drawable == 0) {
            const Counts c = countsOf(v.hand);
            if (c[tile.type] >= 3) {
                ++attempts;
                Action a;
                a.type = ActType::Daiminkan;
                return a;
            }
            if (c[tile.type] >= 2) {
                ++attempts;
                Action a;
                a.type = ActType::Pon;
                return a;
            }
        }
        return {};
    }
    Action onKan(const View&, int, KanWindow, int) override { return {}; }
    Action onNuki(const View&, int) override { return {}; }
};

static void testHaiteiRonOnly() {
    long attempts = 0, fallbacks = 0;
    bool callSeen = false;
    for (uint64_t seed = 1; seed <= 200 && attempts == 0; ++seed) {
        HaiteiCallProber prober;
        TsumogiriPlayer t1, t2;
        const int pSeat = static_cast<int>(seed % 3);
        std::array<Player*, 3> lu{};
        int ti = 0;
        for (int s = 0; s < 3; ++s)
            lu[s] = (s == pSeat) ? static_cast<Player*>(&prober)
                                 : static_cast<Player*>(ti++ == 0 ? &t1
                                                                  : &t2);
        std::ostringstream log;
        EngineOptions opt;
        opt.log = &log; // validate off: rejections counted as fallbacks
        const HanchanResult res = playHanchan(lu, seed * 37 + 3, opt);
        attempts += prober.attempts;
        fallbacks += res.fallbacks;
        for (const auto& line : logLines(log.str()))
            if ((lineIsEvent(line, "pon") ||
                 lineIsEvent(line, "daiminkan")) &&
                lineActorIs(line, pSeat))
                callSeen = true;
    }
    check("L haitei call scenario occurred (pair/triplet held at "
          "drawable 0)",
          attempts > 0, "attempts=" + std::to_string(attempts));
    check("L haitei pon/daiminkan declarations are rejected",
          attempts > 0 && fallbacks >= attempts && !callSeen,
          "fallbacks=" + std::to_string(fallbacks));
}

// ------------------------------------------------------------------
// M. Rinshan vs haitei boundary: a nuki at drawable == 1 makes the
// replacement draw the last tile of the kyoku; winning on it pays
// rinshan kaihou (the situational han), NOT haitei -- the two are
// both 1 han, so the payment pins the situational han while the
// event pattern pins the rinshan route. A ron on the discard made
// after that rinshan draw is houtei.
// ------------------------------------------------------------------

// Dama-only greedy ronner: never riichis, never calls, wins by
// tsumo (scoreHand-confirmed) or by ron-attempting every discard.
class DamaRonner : public Player {
public:
    const char* name() const override { return "dama-ronner"; }
    Action onDraw(const View& v) override {
        if (v.hasDrawn && flexTsumoWin(v)) {
            Action a;
            a.type = ActType::Tsumo;
            return a;
        }
        Action a;
        a.type = ActType::Discard;
        a.tileType = greedyDiscardType(v);
        for (const auto& pt : v.hand)
            if (pt.type == a.tileType && pt.red) a.discardRed = true;
        return a;
    }
    Action onDiscard(const View&, int, PhysTile, bool) override {
        Action a;
        a.type = ActType::Ron;
        return a;
    }
    Action onKan(const View&, int, KanWindow, int) override { return {}; }
    Action onNuki(const View&, int) override { return {}; }
};

// Greedy dama player that protects North and nukis it exactly when
// drawable == 1, so its replacement draw is the kyoku's last tile.
class LateNukiPlayer : public Player {
public:
    const char* name() const override { return "late-nuki"; }
    Action onDraw(const View& v) override {
        const Counts c = countsOf(v.hand);
        if (v.hasDrawn && flexTsumoWin(v)) {
            Action a;
            a.type = ActType::Tsumo;
            return a;
        }
        if (v.hasDrawn && !v.drawnFromRinshan &&
            c[sanma::kNorth] >= 1 && v.drawable == 1) {
            Action a;
            a.type = ActType::Nuki;
            return a;
        }
        Action a;
        a.type = ActType::Discard;
        if (v.drawnFromRinshan) {
            a.tileType = v.drawn.type; // tsumogiri the rinshan tile
            a.discardRed = v.drawn.red;
            return a;
        }
        a.tileType = pickDiscard(v);
        for (const auto& pt : v.hand)
            if (pt.type == a.tileType && pt.red) a.discardRed = true;
        return a;
    }
    int pickDiscard(const View& v) const {
        const Counts c = countsOf(v.hand);
        int best = -1, bestSh = 99;
        for (int t = 0; t < sanma::kTileTypes; ++t) {
            if (c[t] == 0 || t == sanma::kNorth) continue;
            if (!v.hasDrawn && v.ponCalledType == t) continue;
            Counts after = c;
            after[t]--;
            const int sh = sanma::shantenFast(after);
            if (sh < bestSh) {
                bestSh = sh;
                best = t;
            }
        }
        return best >= 0 ? best : greedyDiscardType(v);
    }
    Action onDiscard(const View&, int, PhysTile, bool) override {
        Action a;
        a.type = ActType::Ron;
        return a;
    }
    Action onKan(const View&, int, KanWindow, int) override { return {}; }
    Action onNuki(const View&, int) override { return {}; }
};

static void testRinshanAtWallEnd() {
    LateNukiPlayer late;
    TsumogiriPlayer t1, t2;
    bool found = false;
    std::string detail;
    for (uint64_t seed = 1; seed <= 600 && !found; ++seed) {
        const int lSeat = static_cast<int>(seed % 3);
        std::array<Player*, 3> lu{};
        int ti = 0;
        for (int s = 0; s < 3; ++s)
            lu[s] = (s == lSeat) ? static_cast<Player*>(&late)
                                 : static_cast<Player*>(ti++ == 0 ? &t1
                                                                  : &t2);
        std::ostringstream log;
        EngineOptions opt;
        opt.log = &log;
        playHanchan(lu, seed * 99999989 + 41, opt);
        const std::string text = log.str();
        if (text.find("\"nukidora\"") == std::string::npos ||
            text.find("\"hora\"") == std::string::npos)
            continue;
        ReplayState rp;
        const auto events = parseLog(text);
        int tsumoCount = 0;
        for (size_t i = 0; i < events.size(); ++i) {
            const auto& e = events[i];
            const std::string ty = e.value("type", "");
            if (ty == "start_kyoku") tsumoCount = 0;
            if (ty == "tsumo") ++tsumoCount;
            if (ty == "hora" && e.value("actor", -1) == lSeat &&
                e.value("target", -2) == lSeat && tsumoCount == 54 &&
                i >= 2 &&
                events[i - 1].value("type", "") == "tsumo" &&
                events[i - 1].value("actor", -1) == lSeat &&
                events[i - 2].value("type", "") == "nukidora" &&
                events[i - 2].value("actor", -1) == lSeat) {
                bool wred = false;
                const int wt = typeFromName(e.value("pai", ""), wred);
                const OracleWin ow =
                    oracleEval(rp, lSeat, wt, wred, true, true);
                // Sensitivity: without the situational han the
                // payment must differ (rinshan and haitei are both
                // 1 han; what is pinned here is that the situational
                // han is present at all on the rinshan route).
                const sanma::Payments bare = sanma::paymentsFor(
                    ow.han - 1, ow.fu, lSeat == rp.oya, true, ow.yakuman);
                if (ow.complete && ow.han >= 2 &&
                    bare.total != ow.pay.total) {
                    if (tsumoDeltasMatch(e, rp, ow, lSeat))
                        found = true;
                    else
                        detail = "last-tile rinshan tsumo payment "
                                 "mismatch";
                }
            }
            applyEvent(rp, e);
            if (ty == "hora") rp.pool = 0;
        }
    }
    check("M rinshan tsumo on the last tile pays the situational "
          "han (rinshan route)",
          found, detail);
}

static void testHouteiAfterRinshan() {
    LateNukiPlayer late;
    DamaRonner d1, d2;
    bool found = false;
    std::string detail;
    for (uint64_t seed = 1; seed <= 600 && !found; ++seed) {
        const int lSeat = static_cast<int>(seed % 3);
        std::array<Player*, 3> lu{};
        int di = 0;
        for (int s = 0; s < 3; ++s)
            lu[s] = (s == lSeat) ? static_cast<Player*>(&late)
                                 : static_cast<Player*>(di++ == 0 ? &d1
                                                                  : &d2);
        std::ostringstream log;
        EngineOptions opt;
        opt.log = &log;
        playHanchan(lu, seed * 641 + 43, opt);
        const std::string text = log.str();
        if (text.find("\"nukidora\"") == std::string::npos ||
            text.find("\"hora\"") == std::string::npos)
            continue;
        ReplayState rp;
        const auto events = parseLog(text);
        int tsumoCount = 0;
        for (size_t i = 0; i < events.size(); ++i) {
            const auto& e = events[i];
            const std::string ty = e.value("type", "");
            if (ty == "start_kyoku") tsumoCount = 0;
            if (ty == "tsumo") ++tsumoCount;
            if (ty == "hora" && e.value("target", -2) == lSeat &&
                e.value("actor", -1) != lSeat && tsumoCount == 54 &&
                i >= 3 &&
                events[i - 1].value("type", "") == "dahai" &&
                events[i - 1].value("actor", -1) == lSeat &&
                events[i - 2].value("type", "") == "tsumo" &&
                events[i - 2].value("actor", -1) == lSeat &&
                events[i - 3].value("type", "") == "nukidora" &&
                events[i - 3].value("actor", -1) == lSeat) {
                const int w = e.value("actor", -1);
                bool wred = false;
                const int wt = typeFromName(e.value("pai", ""), wred);
                const OracleWin ow =
                    oracleEval(rp, w, wt, wred, false, true);
                const sanma::Payments bare = sanma::paymentsFor(
                    ow.han - 1, ow.fu, w == rp.oya, false, ow.yakuman);
                if (ow.complete && ow.han >= 2 &&
                    bare.ron != ow.pay.ron) {
                    const int pay = ow.pay.ron + rp.ronBonus();
                    const auto& d = e["deltas"];
                    if (d[lSeat].get<int>() == -pay &&
                        d[w].get<int>() == pay)
                        found = true;
                    else
                        detail = "houtei ron payment mismatch";
                }
            }
            applyEvent(rp, e);
            if (ty == "hora") rp.pool = 0;
        }
    }
    check("M ron on the discard after the last rinshan draw is "
          "houtei",
          found, detail);
}

// ------------------------------------------------------------------
// N. Double ron kyotaku + leftover pool at hanchan end (incl. the
// West-extension finish, GPT review addition): on a double ron each
// winner is paid their own hand by the discarder, and honba and pool go
// ONLY to the winner nearest counterclockwise from the discarder;
// sticks still unclaimed when the hanchan ends go to the top
// player (ties: earliest seat from seat 0).
// ------------------------------------------------------------------

static void testDoubleRonKyotaku() {
    FlexPlayer flex; // stocks the pool with its riichis
    DamaRonner d1, d2;
    bool found = false;
    std::string detail;
    for (uint64_t seed = 1; seed <= 800 && !found; ++seed) {
        const int fSeat = static_cast<int>(seed % 3);
        std::array<Player*, 3> lu{};
        int di = 0;
        for (int s = 0; s < 3; ++s)
            lu[s] = (s == fSeat) ? static_cast<Player*>(&flex)
                                 : static_cast<Player*>(di++ == 0 ? &d1
                                                                  : &d2);
        std::ostringstream log;
        EngineOptions opt;
        opt.log = &log;
        playHanchan(lu, seed * 104729 + 47, opt);
        const std::string text = log.str();
        if (text.find("\"hora_scores\"") == std::string::npos) continue;
        ReplayState rp;
        const auto events = parseLog(text);
        std::array<int, 3> reachIdx{-1, -1, -1};
        std::array<bool, 3> drewAfterReach{false, false, false};
        int tsumoCount = 0;
        for (size_t i = 0; i < events.size() && !found; ++i) {
            const auto& e = events[i];
            const std::string ty = e.value("type", "");
            if (ty == "start_kyoku") {
                reachIdx = {-1, -1, -1};
                drewAfterReach = {false, false, false};
                tsumoCount = 0;
            }
            if (ty == "tsumo") {
                ++tsumoCount;
                const int a = e.value("actor", -1);
                if (a >= 0 && reachIdx[a] >= 0) drewAfterReach[a] = true;
            }
            if (ty == "reach") {
                const int a = e.value("actor", -1);
                if (a >= 0) {
                    reachIdx[a] = static_cast<int>(i);
                    drewAfterReach[a] = false;
                }
            }
            if (ty == "hora" && i + 2 < events.size() &&
                events[i + 1].value("type", "") == "hora" &&
                events[i + 2].value("type", "") == "hora_scores" &&
                events[i + 1].value("target", -2) ==
                    e.value("target", -1) &&
                events[i + 1].value("pai", "") == e.value("pai", "")) {
                const int target = e.value("target", -1);
                const int w1 = e.value("actor", -1);
                const int w2 = events[i + 1].value("actor", -1);
                bool wred = false;
                const int wt = typeFromName(e.value("pai", ""), wred);
                const bool houtei = (54 - tsumoCount) == 0;
                auto verifiable = [&](int w) {
                    // A riichi winner whose ippatsu window is still
                    // open is not oracle-checkable; skip those.
                    return !rp.p[w].riichi || drewAfterReach[w];
                };
                if (rp.pool >= 1 && rp.honba >= 1 && w1 != w2 && verifiable(w1) &&
                    verifiable(w2)) {
                    const OracleWin o1 =
                        oracleEval(rp, w1, wt, wred, false, houtei);
                    const OracleWin o2 =
                        oracleEval(rp, w2, wt, wred, false, houtei);
                    if (o1.complete && o2.complete) {
                        // §7 replaces per-winner honba with a single
                        // payment to the nearer seat, just like the pool.
                        const int nearest = (target + 1) % 3;
                        const int pay1 = o1.pay.ron + (nearest == w1 ? 200 * rp.honba : 0);
                        const int pay2 = o2.pay.ron + (nearest == w2 ? 200 * rp.honba : 0);
                        bool ok = true;
                        const auto& dA = e["deltas"];
                        const auto& dB = events[i + 1]["deltas"];
                        if (dA[target].get<int>() != -pay1 ||
                            dA[w1].get<int>() != pay1)
                            ok = false;
                        if (dB[target].get<int>() != -pay2 ||
                            dB[w2].get<int>() != pay2)
                            ok = false;
                        const auto& sc = events[i + 2]["scores"];
                        const int payN = (nearest == w1) ? pay1 : pay2;
                        const int payO = (nearest == w1) ? pay2 : pay1;
                        const int other = (nearest == w1) ? w2 : w1;
                        if (sc[nearest].get<int>() - rp.scores[nearest] !=
                            payN + 1000 * rp.pool)
                            ok = false;
                        if (sc[other].get<int>() - rp.scores[other] !=
                            payO)
                            ok = false;
                        if (sc[target].get<int>() - rp.scores[target] !=
                            -(pay1 + pay2))
                            ok = false;
                        if (ok)
                            found = true;
                        else
                            detail = "double ron settlement mismatch";
                    }
                }
            }
            applyEvent(rp, e);
            if (ty == "hora") rp.pool = 0;
        }
    }
    check("N double ron: each winner paid own hand, honba and pool only to "
          "the nearest winner",
          found && detail.empty(), detail);
}

// Verifies one hanchan's leftover-pool distribution against the
// replay; returns 1 on a verified distribution, 0 when the hanchan
// is not a candidate (pool empty at the end), -1 on mismatch.
static int verifyLeftoverPool(const std::string& text,
                              const HanchanResult& res,
                              std::string& lastBakaze) {
    ReplayState rp;
    lastBakaze.clear();
    for (const auto& e : parseLog(text)) {
        if (e.value("type", "") == "start_kyoku")
            lastBakaze = e.value("bakaze", "");
        applyEvent(rp, e);
        if (e.value("type", "") == "hora") rp.pool = 0;
    }
    if (rp.pool < 1) return 0;
    int top = 0;
    for (int p = 1; p < 3; ++p)
        if (rp.scores[p] > rp.scores[top]) top = p;
    std::array<int, 3> want = rp.scores;
    want[top] += 1000 * rp.pool;
    return want == res.finalScores ? 1 : -1;
}

static void testLeftoverPoolAtEnd() {
    bool foundAny = false, foundWest = false;
    std::string detail;
    {
        HeuristicPlayer h0, h1, h2;
        std::array<Player*, 3> lu{&h0, &h1, &h2};
        for (uint64_t seed = 1; seed <= 1500 && !foundAny; ++seed) {
            std::ostringstream log;
            EngineOptions opt;
            opt.log = &log;
            const HanchanResult res = playHanchan(lu, seed * 641 + 53, opt);
            const std::string text = log.str();
            if (text.find("\"reach\"") == std::string::npos) continue;
            std::string bakaze;
            const int v = verifyLeftoverPool(text, res, bakaze);
            if (v == 1) foundAny = true;
            if (v == -1) {
                detail = "leftover pool distribution mismatch at seed " +
                         std::to_string(seed * 641 + 53);
                break;
            }
        }
    }
    check("N leftover pool at hanchan end goes to the top player",
          foundAny, detail);
    detail.clear();
    // A West finish with an unclaimed pool is rare under heuristic
    // play (West entry ~7%, pool survival ~1%), so the West half
    // hunts with kokushi seekers instead: they riichi (stocking
    // the pool) but essentially never win, so sticks survive
    // through exhaustive draws while the score top drifts slowly
    // enough to reach -- and end in -- the West extension.
    {
        KokushiSeeker k0, k1, k2;
        std::array<Player*, 3> lu{&k0, &k1, &k2};
        for (uint64_t seed = 1; seed <= 600 && !foundWest; ++seed) {
            std::ostringstream log;
            EngineOptions opt;
            opt.log = &log;
            const HanchanResult res =
                playHanchan(lu, seed * 31337 + 59, opt);
            const std::string text = log.str();
            if (text.find("\"reach\"") == std::string::npos) continue;
            std::string bakaze;
            const int v = verifyLeftoverPool(text, res, bakaze);
            if (v == 1 && bakaze == "W") foundWest = true;
            if (v == -1) {
                detail = "leftover pool mismatch at seed " +
                         std::to_string(seed * 31337 + 59) + " (" + bakaze + ")";
                break;
            }
        }
    }
    check("N leftover pool at a West-extension end goes to the top "
          "player",
          foundWest, detail);
}

// ------------------------------------------------------------------
// P. Nukidora policy guard (developer review, close-out pack
// section 6): the players must not nuki a North their live route
// needs. Direct View-level tests (the players are stateless):
//   (a) a kokushi tenpai holding its only North keeps it;
//   (b) a standard hand with a floating North still nukis;
//   (c) a North pair serving as the head is structural: removing
//       one raises the gated shanten, so it is kept.
// ------------------------------------------------------------------

static View drawViewOf(const std::vector<int>& types, int drawnType) {
    View v;
    v.self = 0;
    v.dealer = 0; // self is dealer (seat wind E)
    v.roundWind = 27;
    v.scores = {35000, 35000, 35000};
    for (int t : types) v.hand.push_back({t, false});
    v.hasDrawn = true;
    v.drawn = {drawnType, false};
    v.drawable = 30;
    return v;
}

// Defense phase 4 wiring (group Z): with the profile flag ON,
// EvPlayer's normal path runs the shared selector (counters
// move, a trace line is emitted, the action stays a legal
// discard / riichi of a held tile); with the flag OFF the
// player is the pre-phase-4 one.
static void testDefenseWiring() {
    const std::vector<int> tiles = {10, 11, 12, 12, 13, 14, 20,
                                    21, 22, 23, 24, 26, 25, 19};
    {
        View v = drawViewOf(tiles, 19);
        EvPlayer off(evSimProfile());
        const Action a = off.onDraw(v);
        check("Z OFF profile discards a held tile",
              (a.type == ActType::Discard || a.type == ActType::Riichi) &&
                  a.tileType >= 0 && countsOf(v.hand)[a.tileType] > 0);
        check("Z OFF profile keeps counters at zero",
              off.defenseCounters().decisions == 0);
    }
    {
        View v = drawViewOf(tiles, 19);
        EvProfile prof = evSimProfile();
        prof.phase5 = false;  // baseline is the pre-phase5 pipeline
        prof.defense = true;
        std::ostringstream trace;
        prof.defenseTrace = true;
        prof.defenseTraceOut = &trace;
        EvPlayer on(prof);
        const Action a = on.onDraw(v);
        const Counts c = countsOf(v.hand);
        check("Z ON profile acts on a held tile",
              (a.type == ActType::Discard || a.type == ActType::Riichi) &&
                  a.tileType >= 0 && c[a.tileType] > 0);
        check("Z ON profile ran the selector once, no fallback",
              on.defenseCounters().decisions == 1 &&
                  on.defenseCounters().fallbacks == 0);
        check("Z ON profile emitted a sim trace line",
              trace.str().find("\"type\":\"defense_decision\"") !=
                      std::string::npos &&
                  trace.str().find("\"source\":\"sim\"") !=
                      std::string::npos);
    }
    {
        // Tenpai shape: four sets plus two singles (8s and the
        // drawn Wh); either single's discard leaves a tanki
        // tenpai, so the riichi scan must run under ON.
        const std::vector<int> tp = {9,  10, 11, 12, 13, 14, 18,
                                     19, 20, 21, 22, 23, 25, 33};
        View v = drawViewOf(tp, 33);
        EvProfile prof = evSimProfile();
        prof.defense = true;
        EvPlayer on(prof);
        const Action a = on.onDraw(v);
        const Counts c = countsOf(v.hand);
        check("Z ON tenpai fixture: riichi scan ran",
              on.defenseCounters().riichiScans == 1);
        check("Z ON tenpai fixture: legal action",
              (a.type == ActType::Discard || a.type == ActType::Riichi) &&
                  a.tileType >= 0 && c[a.tileType] > 0);
    }
    {
        // Delta re-verification of must-fix 2 (addendum 6.4):
        // a NaN survival discount makes the root candidates
        // non-finite; the ON path must record a whole-decision
        // fallback (counters + FALLBACK trace naming the
        // reason) and still act with the legacy decision --
        // never run the selector on the survivors, and never
        // take the plain evaluator-fallback exit.
        View v = drawViewOf(tiles, 19);
        EvProfile prof = evSimProfile();
        prof.defense = true;
        prof.params.gamma = prof.params.gammaPressure =
            prof.params.gammaLate = prof.params.gammaPressureLate =
                std::numeric_limits<double>::quiet_NaN();
        std::ostringstream trace;
        prof.defenseTrace = true;
        prof.defenseTraceOut = &trace;
        EvPlayer on(prof);
        const Action a = on.onDraw(v);
        const Counts c = countsOf(v.hand);
        check("Z ON root-invalid: recorded whole-decision fallback",
              on.defenseCounters().decisions == 1 &&
                  on.defenseCounters().fallbacks == 1 &&
                  on.defenseCounters().evFallbacks == 0);
        check("Z ON root-invalid: legacy discard of a held tile",
              a.type == ActType::Discard && a.tileType >= 0 &&
                  c[a.tileType] > 0);
        check("Z ON root-invalid: FALLBACK trace with reason",
              trace.str().find("\"fallback\":true") !=
                      std::string::npos &&
                  trace.str().find("\"fallback_reason\":\"root "
                                   "candidate non-finite\"") !=
                      std::string::npos &&
                  trace.str().find("\"label\":\"FALLBACK\"") !=
                      std::string::npos &&
                  trace.str().find("\"fallback_action\":\"dahai\"") !=
                      std::string::npos);
        // Verify round 3: pin the premise and the exact action.
        // At turns 10 (drawable 30) every candidate of this
        // hand goes through the discounted DP, so this fixture
        // is the ALL-invalid case of addendum section 10: the
        // recorded a0_tile is -1, the candidate list is empty,
        // and the action is the heuristic exit -- whose pick
        // for this view is deterministic, 9s (tile 26), and
        // must match the traced selected tile exactly.
        check("Z ON root-invalid: premise is all-invalid (a0_tile -1)",
              trace.str().find("\"a0_tile\":-1") !=
                      std::string::npos &&
                  trace.str().find("\"candidates\":[]") !=
                      std::string::npos);
        check("Z ON root-invalid: exact fallback action pinned",
              a.tileType == 26 &&
                  trace.str().find("\"selected\":26") !=
                      std::string::npos);
    }
    {
        // Verify round 3 (addendum section 10): the MIXED
        // case -- some root candidates finite, some not. The
        // poisoned-gamma kokushi fixture of test_ev at turns 2
        // (drawable 7 -> 7/3 = 2): the 1-shanten junk discards
        // (3p / 4p) go non-finite, the eleven 2-shanten
        // discards stay exactly zero (the survivor premise
        // itself is asserted at the evaluator level in
        // test_ev). The ON path must NOT run the selector and
        // must NOT take the heuristic exit: it falls back to
        // A0', the legacy pipeline over the finite survivors
        // only. The survivors all tie at ev 0, so the legacy
        // sort puts the smallest tile first, the screen does
        // not block it, and no survivor leaves tenpai -- A0'
        // is exactly the dahai of 1m (tile 0). The profile's
        // high-shanten bypass and the params' tier caps are
        // disabled so the fixture's finite/invalid split is
        // the test_ev one, unchanged.
        const std::vector<int> kokushi = {0, 8, 9, 17, 18, 26, 27,
                                          28, 29, 30, 32, 32, 11, 12};
        View v = drawViewOf(kokushi, 12);
        v.drawable = 7;
        EvProfile prof = evSimProfile();
        prof.defense = true;
        prof.bypassHighShanten = false;
        prof.params.tierCapsEnabled = false;
        prof.params.gamma = prof.params.gammaPressure =
            prof.params.gammaLate = prof.params.gammaPressureLate =
                std::numeric_limits<double>::quiet_NaN();
        std::ostringstream trace;
        prof.defenseTrace = true;
        prof.defenseTraceOut = &trace;
        EvPlayer on(prof);
        const Action a = on.onDraw(v);
        check("Z ON root-invalid mixed: recorded whole-decision fallback",
              on.defenseCounters().decisions == 1 &&
                  on.defenseCounters().fallbacks == 1 &&
                  on.defenseCounters().evFallbacks == 0);
        check("Z ON root-invalid mixed: premise is mixed (a0_tile is A0')",
              trace.str().find("\"a0_tile\":0") !=
                  std::string::npos);
        check("Z ON root-invalid mixed: fallback action is exactly A0'",
              a.type == ActType::Discard && a.tileType == 0 &&
                  trace.str().find("\"selected\":0") !=
                      std::string::npos &&
                  trace.str().find("\"fallback_action\":\"dahai\"") !=
                      std::string::npos &&
                  trace.str().find("\"label\":\"FALLBACK\"") !=
                      std::string::npos);

        v.riichi[1] = true;
        const auto baseline = EvPlayer(prof).onDraw(v);
        prof.phase5 = true;
        trace.str("");
        EvPlayer phase5(prof);
        const auto pick = phase5.onDraw(v);
        const auto row = json::parse(trace.str().substr(0, trace.str().find('\n')));
        const auto& counts = phase5.defenseCounters().phase5[
            static_cast<int>(sanma::Phase5Path::RootNonFinite)];
        check("phase5 mixed root compares against surviving pipeline",
              baseline.type == ActType::Discard && baseline.tileType == 0 &&
              pick.type == ActType::Discard && pick.tileType == 0 &&
              row.at("old_a0prime_tile") == 0 && row.at("legacy_tile") == 0 &&
              row.at("selected_tile") == 0 && row.at("changed") == false &&
              counts.scored == 1 && counts.changed == 0);
    }
}

static void testNukiPolicyGuard() {
    check("P nuki value defaults on in both profiles",
          EvProfile{}.nukiValue && evLiveProfile().nukiValue && evSimProfile().nukiValue);
    auto logged = [](View v, bool enabled) {
        v.ownDraws = 1;
        std::ostringstream log;
        auto profile = evSimProfile();
        profile.nukiLogOut = &log;
        profile.nukiValue = enabled;
        const Action action = EvPlayer(profile).onDraw(v);
        const auto row = json::parse(log.str());
        check("P logged G0 matches action",
              row.at("selectedNuki") == (action.type == ActType::Nuki) &&
              row.at("g0Pass") == row.at("selectedNuki"));
        return row;
    };
    {
        const View v = drawViewOf({10,10,16,19,20,22,25,25,28,30,30,30,31,33}, 33);
        const auto off = logged(v, false);
        const auto on = logged(v, true);
        check("P logging alone identifies target and preserves structural rejection",
              off.at("guardClass") == "structural" && off.at("target") &&
              off.at("deltaHat").is_null() && off.at("nukiMs") == 0 &&
              !off.at("selectedNuki"));
        check("P value model selects nuki above threshold on structural target",
              on.at("guardClass") == "structural" && on.at("target") &&
              on.at("deltaHat").is_number() &&
              std::abs(on.at("deltaHat").get<double>() - 88.76) < 0.01 &&
              on.at("threshold") == 15 && on.at("selectedNuki"));
    }

    {
        auto v = drawViewOf({10,10,16,19,20,22,25,25,28,30,30,30,31,33}, 33);
        auto pressure = [&](const char* label, bool expected) {
            const auto row = logged(v, true);
            check(label, row.at("threat") == expected && row.at("target") == !expected &&
                         row.at("deltaHat").is_null() == expected);
        };
        v.riichiDeclTile[1] = 9;
        pressure("P declaration alone blocks nuki estimate", true);
        v.riichiDeclTile[1] = -1;
        const MeldState ankan{MeldKind::Ankan, {{27}, {27}, {27}, {27}}, -1, 27};
        v.melds[1] = {{MeldKind::Kakan, {{9}, {9}, {9}, {9}}, 2, 9}};
        pressure("P kakan is one meld", false);
        v.melds[1].push_back(ankan);
        pressure("P kakan and ankan", true);
        v.melds[1][0] = {MeldKind::Pon, {{9}, {9}, {9}}, 2, 9};
        pressure("P pon and ankan", true);
        v.melds[1][0] = {MeldKind::Ankan, {{9}, {9}, {9}, {9}}, -1, 9};
        pressure("P two ankan", true);
    }
    // (a) Kokushi tenpai: 12 types + E pair, North held once,
    // drawn tile is a second F (pair). Missing type is C.
    {
        const std::vector<int> tiles = {0, 8, 9, 17, 18, 26, 27, 27,
                                        28, 29, 30, 31, 32, 32};
        View v = drawViewOf(tiles, 32);
        const Counts c = countsOf(v.hand);
        check("P kokushi fixture is kokushi tenpai",
              sanma::shantenKokushi(c) == 0 && c[sanma::kNorth] == 1);
        EvPlayer ev(evSimProfile());
        const Action a = ev.onDraw(v);
        check("P EvPlayer keeps North on the kokushi route",
              a.type != ActType::Nuki && a.type != ActType::Tsumo,
              "action type " + std::to_string((int)a.type));
        HeuristicPlayer h;
        const Action b = h.onDraw(v);
        check("P HeuristicPlayer keeps North on the kokushi route",
              b.type != ActType::Nuki && b.type != ActType::Tsumo,
              "action type " + std::to_string((int)b.type));
    }
    // (b) Standard 1-shanten hand, North a pure floater.
    {
        const std::vector<int> tiles = {10, 11, 12, 12, 13, 14, 20,
                                        21, 22, 23, 24, 26, 30, 19};
        View v = drawViewOf(tiles, 19);
        EvPlayer ev(evSimProfile());
        v.riichi[1] = true;
        v.riichiDeclTile[1] = 30;
        v.discardCounts[1][30] = 1;
        const auto pass = logged(v, true);
        check("P pressure logged on Pass path without changing G0",
              pass.at("guardClass") == "pass" && pass.at("selectedNuki") &&
              pass.at("threat") && pass.at("threatSeats") == json::array({1}) &&
              pass.at("exactlySafeThreats") && pass.at("deltaHat").is_null());
        v = drawViewOf(tiles, 19);
        check("P EvPlayer nukis a floating North",
              ev.onDraw(v).type == ActType::Nuki);
        HeuristicPlayer h;
        check("P HeuristicPlayer nukis a floating North",
              h.onDraw(v).type == ActType::Nuki);
    }
    // (c) North pair is the head of a tenpai-shape hand: removing
    // one North raises the gated shanten 0 -> 1.
    {
        const std::vector<int> tiles = {9,  10, 11, 12, 13, 14, 15,
                                        16, 17, 18, 19, 30, 30, 22};
        View v = drawViewOf(tiles, 22);
        const Counts c = countsOf(v.hand);
        Counts after = c;
        after[sanma::kNorth]--;
        check("P North-pair fixture: removal raises gated shanten",
              sanma::shantenGated(after) > sanma::shantenGated(c));
        EvPlayer ev(evSimProfile());
        check("P EvPlayer keeps a structural North pair",
              ev.onDraw(v).type != ActType::Nuki);
        HeuristicPlayer h;
        check("P HeuristicPlayer keeps a structural North pair",
              h.onDraw(v).type != ActType::Nuki);
    }
}

// ------------------------------------------------------------------
// Q. v3 §4 supersedes bug 4: all completing discards count.
//   (a) yaku-less shanpon pass (9m) blocks the later yakuhai F ron.
//   (b) passing a genuine win (F) -> temporary furiten: a second
//       F in the same cycle is refused;
//   (c) riichi pass of a genuine win -> riichi furiten: a win
//       faced after the player's own draw is still refused.
// ------------------------------------------------------------------

// Builds the shanpon tenpai {9m pair, F pair, three sequences} and
// never sheds a 9m or an F (shedding one would make it discard-
// furiten on that type and void the scenario). In mode (b) it
// scripts a pass on the first F it faces in the target tenpai.
class ShanponProbe : public Player {
public:
    bool passFirstF = false;
    struct Rec {
        bool facedYakuless = false;
        bool passedF = false;
        bool attemptedF = false;
    };
    std::vector<Rec> history;
    Rec cur;
    bool started = false;
    int fThisCycle = 0;
    void reset() {
        history.clear();
        cur = Rec{};
        started = false;
        fThisCycle = 0;
    }
    const char* name() const override { return "shanpon-probe"; }
    static bool inTargetTenpai(const Counts& c) {
        if (c[8] != 2 || c[32] != 2) return false;
        const auto w = shapeWaits(c, 0);
        return w.size() == 2 &&
               std::find(w.begin(), w.end(), 8) != w.end() &&
               std::find(w.begin(), w.end(), 32) != w.end();
    }
    Action onDraw(const View& v) override {
        if (v.ownDraws <= 1) {
            if (started) history.push_back(cur);
            started = true;
            cur = Rec{};
        }
        fThisCycle = 0;
        const Counts c = countsOf(v.hand);
        // Steer to the target shanpon: among shanten-minimal
        // discards, prefer shedding a pair of a non-designated
        // type (a third pair blocks the {8, 32} shanpon shape).
        int pick = -1, bestSh = 99, bestExtra = 99;
        for (int t = 0; t < sanma::kTileTypes; ++t) {
            if (c[t] == 0 || t == 8 || t == 32) continue;
            Counts after = c;
            after[t]--;
            const int sh = sanma::shantenFast(after);
            int extra = 0;
            for (int u = 0; u < sanma::kTileTypes; ++u)
                if (u != 8 && u != 32 && after[u] == 2) ++extra;
            if (sh < bestSh || (sh == bestSh && extra < bestExtra)) {
                bestSh = sh;
                bestExtra = extra;
                pick = t;
            }
        }
        if (pick < 0) pick = v.drawn.type; // only pair tiles left
        Action a;
        a.type = ActType::Discard;
        a.tileType = pick;
        for (const auto& pt : v.hand)
            if (pt.type == pick && pt.red) {
                a.discardRed = true;
                break;
            }
        return a;
    }
    Action onDiscard(const View& v, int, PhysTile tile, bool) override {
        if (!inTargetTenpai(countsOf(v.hand))) return {};
        if (tile.type == 8) cur.facedYakuless = true;
        if (tile.type == 32) {
            if (passFirstF && fThisCycle == 0) {
                cur.passedF = true;
                ++fThisCycle;
                return {};
            }
            cur.attemptedF = true;
            Action a;
            a.type = ActType::Ron;
            return a;
        }
        return {};
    }
    Action onKan(const View&, int, KanWindow, int) override { return {}; }
    Action onNuki(const View&, int) override { return {}; }
};

// Discards its target type the moment it holds it, tsumogiri
// otherwise (target -1 = pure tsumogiri). Never calls, never wins.
class FuritenFeeder : public Player {
public:
    int target = -1;
    const char* name() const override { return "furiten-feeder"; }
    Action onDraw(const View& v) override {
        Action a;
        a.type = ActType::Discard;
        a.tileType = v.hasDrawn ? v.drawn.type : v.hand.front().type;
        a.discardRed = v.hasDrawn ? v.drawn.red : v.hand.front().red;
        for (const auto& pt : v.hand)
            if (pt.type == target) {
                a.tileType = target;
                a.discardRed = pt.red;
                break;
            }
        return a;
    }
    Action onDiscard(const View&, int, PhysTile, bool) override {
        return {};
    }
    Action onKan(const View&, int, KanWindow, int) override { return {}; }
    Action onNuki(const View&, int) override { return {}; }
};

// Riichis at its first menzen tenpai, then scripts: pass the first
// winning discard, attempt every later one. Never declares tsumo
// (tsumogiri after riichi), so a refused ron can only come from
// the pass-furiten flags.
class RiichiPassProbe : public Player {
public:
    struct Rec {
        bool passed = false;
        bool attempted = false;
    };
    std::vector<Rec> history;
    Rec cur;
    bool started = false;
    void reset() {
        history.clear();
        cur = Rec{};
        started = false;
    }
    const char* name() const override { return "riichi-pass-probe"; }
    Action onDraw(const View& v) override {
        if (v.ownDraws <= 1) {
            if (started) history.push_back(cur);
            started = true;
            cur = Rec{};
        }
        Action a;
        a.type = ActType::Discard;
        if (v.riichi[v.self]) {
            a.tileType = v.drawn.type;
            a.discardRed = v.drawn.red;
            return a;
        }
        const Counts c = countsOf(v.hand);
        int pick = -1, bestSh = 99;
        for (int t = 0; t < sanma::kTileTypes; ++t) {
            if (c[t] == 0) continue;
            Counts after = c;
            after[t]--;
            const int sh = sanma::shantenFast(after);
            if (sh < bestSh) {
                bestSh = sh;
                pick = t;
            }
        }
        a.tileType = pick;
        for (const auto& pt : v.hand)
            if (pt.type == pick && pt.red) {
                a.discardRed = true;
                break;
            }
        if (bestSh == 0 && v.menzen() && v.scores[v.self] >= 1000 &&
            v.drawable >= 3)
            a.type = ActType::Riichi;
        return a;
    }
    Action onDiscard(const View& v, int, PhysTile tile, bool) override {
        if (!v.riichi[v.self]) return {};
        const Counts c = countsOf(v.hand);
        const auto w = shapeWaits(c, (int)v.melds[v.self].size());
        if (std::find(w.begin(), w.end(), tile.type) == w.end())
            return {};
        if (!cur.passed) {
            cur.passed = true;
            return {};
        }
        cur.attempted = true;
        Action a;
        a.type = ActType::Ron;
        return a;
    }
    Action onKan(const View&, int, KanWindow, int) override { return {}; }
    Action onNuki(const View&, int) override { return {}; }
};

// True when a hora by `q` on tile type `t` from `discarder` shows
// up within the two events following events[j] (a dahai).
static bool horaFollows(const std::vector<json>& events, size_t j, int q,
                        int discarder, int t) {
    for (size_t k = j + 1; k < events.size() && k <= j + 2; ++k) {
        const auto& e = events[k];
        if (e.value("type", "") != "hora") continue;
        bool red = false;
        if (e.value("actor", -1) == q &&
            e.value("target", -1) == discarder &&
            typeFromName(e.value("pai", ""), red) == t)
            return true;
    }
    return false;
}

// ------------------------------------------------------------------
// W. Root kokushi screen + kyushu policy (post-redesign batch C1):
// View-level tests of EvPlayer's root decisions.
//   (a) fixture A (9 yaochu types + sequence): the evaluator's raw
//       top discards all leave kokushi the sole leader at 9 types;
//       EvPlayer's played discard must NOT be one of them, under
//       both profiles (LIVE takes the EV path, SIM the bypass or
//       the EV path -- both are screened);
//   (b) the same hand with 10 types available (fixture B shape):
//       the screen does not block the evaluator's pick;
//   (c) kyushu: a stranded 9-kind first draw (liveDraws == 1, no
//       calls) declares the abort; 10 kinds and a live chiitoi
//       route do not; a later draw (liveDraws > 1) never does.
// ------------------------------------------------------------------

static void testKokushiScreenAndKyushu() {
    // (a) types: 1m 9m 1p 9p 1s 9s E S W 2p 3p 4p 5s + drawn 6s
    {
        const std::vector<int> tiles = {0, 8, 9, 17, 18, 26, 27, 28,
                                        29, 10, 11, 12, 22, 23};
        for (int prof = 0; prof < 2; ++prof) {
            View v = drawViewOf(tiles, 23);
            EvPlayer ev(prof == 0 ? evLiveProfile() : evSimProfile());
            const Action a = ev.onDraw(v);
            bool ok = a.type == ActType::Discard;
            if (ok) {
                Counts after = countsOf(v.hand);
                after[a.tileType]--;
                ok = !sanma::kokushiRootScreenBlocks(after);
            }
            check(prof == 0 ? "W EvPlayer LIVE pick is not kokushi-led weak"
                            : "W EvPlayer SIM pick is not kokushi-led weak",
                  ok, "action type " + std::to_string((int)a.type) +
                          " tile " + std::to_string(a.tileType));
        }
    }
    // (b) types: 1m 9m 1p 9p 1s 9s E S W N 3p 4p 5p + drawn 6p.
    // The evaluator's front pick (3p, keeping 10 types) stands.
    {
        const std::vector<int> tiles = {0, 8, 9, 17, 18, 26, 27, 28,
                                        29, 30, 11, 12, 13, 14};
        View v = drawViewOf(tiles, 14);
        EvPlayer ev(evLiveProfile());
        const Action a = ev.onDraw(v);
        check("W EvPlayer keeps the 10-type evaluator pick",
              a.type == ActType::Discard && a.tileType == 11,
              "action type " + std::to_string((int)a.type) + " tile " +
                  std::to_string(a.tileType));
    }
    // (c) kyushu fixtures (tile types; drawn tile last).
    {
        // Stranded 9 kinds: 1m 9m 1p 9p 1s 9s E S W 2p 3p 4p 5s 6s.
        const std::vector<int> stranded = {0, 8, 9, 17, 18, 26, 27, 28,
                                           29, 10, 11, 12, 22, 23};
        View v = drawViewOf(stranded, 23);
        v.liveDraws = 1;
        EvPlayer ev(evSimProfile());
        check("W EvPlayer declares kyushu on a stranded 9-kind draw",
              ev.onDraw(v).type == ActType::Kyushu);
        View vLate = drawViewOf(stranded, 23);
        vLate.liveDraws = 2;
        check("W no kyushu after the first draw",
              ev.onDraw(vLate).type != ActType::Kyushu);
        // 10 kinds: pursuit sanctioned, no abort.
        const std::vector<int> ten = {0, 8, 9, 17, 18, 26, 27, 28,
                                      29, 30, 10, 12, 14, 20};
        View v10 = drawViewOf(ten, 20);
        v10.liveDraws = 1;
        check("W no kyushu at 10 kinds",
              ev.onDraw(v10).type != ActType::Kyushu);
        // Chiitoi route alive (5 pairs): no abort.
        const std::vector<int> chii = {0, 0, 17, 17, 18, 18, 27, 27,
                                       28, 28, 8, 9, 26, 29};
        View vc = drawViewOf(chii, 29);
        vc.liveDraws = 1;
        check("W no kyushu with a live chiitoi route",
              ev.onDraw(vc).type != ActType::Kyushu);
        // A call already made voids the policy (engine legality
        // would reject it too).
        View vCalled = drawViewOf(stranded, 23);
        vCalled.liveDraws = 1;
        vCalled.callsMade = 1;
        check("W no kyushu once a call was made",
              ev.onDraw(vCalled).type != ActType::Kyushu);
    }
}

// ------------------------------------------------------------------
// X. Defense D1 phase 1: public-information parity (see header)
// ------------------------------------------------------------------

// Log sink that also counts complete event lines, so a snapshot
// taken inside a player callback knows the exact mjai prefix the
// callback observes.
struct CountingLog : std::ostream, std::streambuf {
    CountingLog() : std::ostream(this) {}
    std::string text;
    long lines = 0;
    int overflow(int c) override {
        if (c != EOF) {
            text.push_back(static_cast<char>(c));
            if (c == '\n') ++lines;
        }
        return c;
    }
};

// Feeds one mjai event to the shared tracker; mirrors the bot's
// trackEvent forwarding exactly.
static void feedTrackerEvent(sanma::PublicTracker& tr, const json& e) {
    const std::string t = e.value("type", "");
    const int actor = e.value("actor", -1);
    if (t == "start_kyoku") tr.resetKyoku();
    else if (t == "tsumo") tr.onTsumo(actor);
    else if (t == "dahai")
        tr.onDahai(actor, sanma::tileIndex(e.value("pai", "")));
    else if (t == "reach") tr.onReach(actor);
    else if (t == "reach_accepted") tr.onReachAccepted(actor);
    else if (t == "nukidora") tr.onNukidora(actor);
    else if (t == "pon" || t == "daiminkan")
        tr.onCall(actor, sanma::CallKind::Open);
    else if (t == "ankan") tr.onCall(actor, sanma::CallKind::Ankan);
    else if (t == "kakan") tr.onCall(actor, sanma::CallKind::Kakan);
    else if (t == "hora") tr.onHora(actor, e.value("target", -1));
    else if (t == "ryukyoku" || t == "end_kyoku") tr.onKyokuEnd();
}

class ParityRecorder : public Player {
public:
    ParityRecorder(Player* inner, const CountingLog* log)
        : inner_(inner), log_(log) {}
    const char* name() const override { return "parity-recorder"; }
    struct Snap {
        long events = 0;
        sanma::PublicInfo info;
    };
    std::vector<Snap> snaps;
    Action onDraw(const View& v) override {
        snap(v);
        return inner_->onDraw(v);
    }
    Action onDiscard(const View& v, int d, PhysTile t, bool r) override {
        snap(v);
        return inner_->onDiscard(v, d, t, r);
    }
    Action onKan(const View& v, int a, KanWindow k, int t) override {
        snap(v);
        return inner_->onKan(v, a, k, t);
    }
    Action onNuki(const View& v, int a) override {
        snap(v);
        return inner_->onNuki(v, a);
    }

private:
    void snap(const View& v) {
        snaps.push_back({log_->lines, publicInfoOf(v)});
    }
    Player* inner_;
    const CountingLog* log_;
};

static std::string parityDiff(const sanma::PublicInfo& a,
                              const sanma::PublicInfo& b) {
    for (int p = 0; p < 3; ++p) {
        const auto& x = a.seats[p];
        const auto& y = b.seats[p];
        std::string who = "seat " + std::to_string(p) + " ";
        if (x.discardCounts != y.discardCounts) return who + "discardCounts";
        if (x.dahaiCount != y.dahaiCount) return who + "dahaiCount";
        if (x.draws != y.draws) return who + "draws";
        if (x.riichi != y.riichi) return who + "riichi";
        if (x.riichiDeclared != y.riichiDeclared)
            return who + "riichiDeclared";
        if (x.riichiDeclTile != y.riichiDeclTile)
            return who + "riichiDeclTile";
        if (x.riichiDeclOrdinal != y.riichiDeclOrdinal)
            return who + "riichiDeclOrdinal";
        if (x.passedAfterRiichi != y.passedAfterRiichi)
            return who + "passedAfterRiichi";
        if (x.nukiCount != y.nukiCount) return who + "nukiCount";
        if (x.meldCount != y.meldCount) return who + "meldCount";
        if (x.openMeldCount != y.openMeldCount)
            return who + "openMeldCount";
    }
    return "unknown field";
}

static void testPublicInfoParity() {
    CountingLog log;
    HeuristicPlayer h0, h1, h2;
    ParityRecorder r0(&h0, &log), r1(&h1, &log), r2(&h2, &log);
    std::array<Player*, 3> lineup{&r0, &r1, &r2};
    EngineOptions opt;
    opt.validate = true;
    opt.log = &log;
    bool ok = true;
    std::string failDetail;
    long snapsChecked = 0;
    bool sawRiichi = false, sawPass = false, sawNuki = false;
    for (uint64_t seed = 1; seed <= 4 && ok; ++seed) {
        log.text.clear();
        log.lines = 0;
        r0.snaps.clear();
        r1.snaps.clear();
        r2.snaps.clear();
        HanchanResult res = playHanchan(lineup, seed * 7919 + 13, opt);
        if (res.violations != 0) {
            ok = false;
            failDetail = "engine violations during parity game";
            break;
        }
        const std::vector<json> events = parseLog(log.text);
        std::vector<ParityRecorder::Snap> all;
        for (const ParityRecorder* r : {&r0, &r1, &r2})
            for (const auto& s : r->snaps) all.push_back(s);
        std::sort(all.begin(), all.end(),
                  [](const ParityRecorder::Snap& a,
                     const ParityRecorder::Snap& b) {
                      return a.events < b.events;
                  });
        sanma::PublicTracker tr;
        size_t fed = 0;
        for (const auto& s : all) {
            while (fed < events.size() &&
                   static_cast<long>(fed) < s.events) {
                feedTrackerEvent(tr, events[fed]);
                ++fed;
            }
            if (static_cast<long>(fed) != s.events) {
                ok = false;
                failDetail = "snapshot past end of log";
                break;
            }
            if (tr.info() != s.info) {
                ok = false;
                failDetail = "mismatch at event " +
                             std::to_string(s.events) + ": " +
                             parityDiff(tr.info(), s.info);
                break;
            }
            ++snapsChecked;
            for (int p = 0; p < 3; ++p) {
                if (s.info.seats[p].riichi) sawRiichi = true;
                if (s.info.seats[p].nukiCount > 0) sawNuki = true;
                for (int t = 0; t < sanma::kTileTypes; ++t)
                    if (s.info.seats[p].passedAfterRiichi[t])
                        sawPass = true;
            }
        }
    }
    check("X sim View public info matches PublicTracker on log prefixes",
          ok, failDetail);
    check("X parity exercised riichi", sawRiichi);
    check("X parity exercised passed tiles", sawPass);
    check("X parity exercised nukidora", sawNuki);
    check("X parity snapshot volume", snapsChecked > 400,
          std::to_string(snapsChecked));
}

// X (cont.): a riichi DECLARATION discard that actually gets
// ronned by a seat already in accepted riichi (Codex verify
// must-fix 1). The parity fixture above never required such a
// window to occur. Here a seed search over heuristic hanchan
// finds one, and the fixture asserts on the produced stream:
//   * event order: NO reach_accepted is logged for the ronned
//     declaration at all -- in Majsoul the riichi is established
//     only once the declaration discard passes its ron window,
//     so a ronned declaration never stands (GPT audit P1-01).
//     SPEC CHANGE 2026-12-10: this fixture originally pinned the
//     reverse order (acceptance logged before the ron
//     resolution, the sim's former internal order); the P1-01
//     fix deferred acceptance to the window resolution, which
//     also removes the phantom deposit from the settlement (see
//     group AA for the score-level fixtures);
//   * pass suppression: the already-riichi ronner is NOT
//     credited a pass for the ronned declaration tile -- not at
//     the hora prefix, not at kyoku end -- while an ordinary
//     passed discard in the same kyoku IS credited (control).
static void testDeclarationDiscardRon() {
    auto transparent = [](const std::string& t) {
        return t == "reach" || t == "reach_accepted" || t == "dora";
    };
    bool found = false;
    std::string detail;
    for (uint64_t seed = 1; seed <= 2000 && !found; ++seed) {
        CountingLog log;
        HeuristicPlayer h0, h1, h2;
        std::array<Player*, 3> lineup{&h0, &h1, &h2};
        EngineOptions opt;
        opt.log = &log;
        playHanchan(lineup, seed * 7919 + 101, opt);
        const std::vector<json> events = parseLog(log.text);
        // Segment into kyokus.
        for (size_t start = 0; start < events.size() && !found;) {
            if (events[start].value("type", "") != "start_kyoku") {
                ++start;
                continue;
            }
            size_t end = start;
            std::vector<json> kev;
            while (end < events.size()) {
                kev.push_back(events[end]);
                ++end;
                if (kev.back().value("type", "") == "end_kyoku")
                    break;
            }
            start = end;
            // Scan the kyoku for the pattern.
            int acceptedIdx[3] = {-1, -1, -1};
            bool reachPending[3] = {};
            int controlTile = -1, controlSeat = -1;
            for (int i = 0; i < static_cast<int>(kev.size()) && !found;
                 ++i) {
                const json& e = kev[i];
                const std::string t = e.value("type", "");
                const int actor = e.value("actor", -1);
                if (actor < 0 || actor >= 3) continue;
                if (t == "reach") {
                    reachPending[actor] = true;
                } else if (t == "reach_accepted") {
                    acceptedIdx[actor] = i;
                } else if (t == "dahai") {
                    const int tile =
                        sanma::tileIndex(e.value("pai", ""));
                    const bool decl = reachPending[actor];
                    reachPending[actor] = false;
                    // First decisive (non-transparent) event after i.
                    int j = i + 1;
                    while (j < static_cast<int>(kev.size()) &&
                           transparent(kev[j].value("type", "")))
                        ++j;
                    const bool ronned =
                        j < static_cast<int>(kev.size()) &&
                        kev[j].value("type", "") == "hora" &&
                        kev[j].value("target", -1) == actor;
                    if (decl && ronned) {
                        // A ronner already in accepted riichi?
                        int ronner = -1;
                        for (int k = j;
                             k < static_cast<int>(kev.size()) &&
                             kev[k].value("type", "") == "hora" &&
                             kev[k].value("target", -1) == actor;
                             ++k) {
                            const int a = kev[k].value("actor", -1);
                            if (a >= 0 && a != actor &&
                                acceptedIdx[a] >= 0 &&
                                acceptedIdx[a] < i)
                                ronner = a;
                        }
                        if (ronner < 0) continue;
                        // The declarer's own acceptance index.
                        int accS = -1;
                        for (int k = i + 1; k < j; ++k)
                            if (kev[k].value("type", "") ==
                                    "reach_accepted" &&
                                kev[k].value("actor", -1) == actor)
                                accS = k;
                        found = true;
                        detail = "seed " + std::to_string(seed);
                        check("X declaration-discard ron: no "
                              "acceptance logged for the ronned "
                              "declaration",
                              accS == -1, detail);
                        sanma::PublicTracker tr;
                        for (int k = 0; k <= j; ++k)
                            feedTrackerEvent(tr, kev[k]);
                        check("X declaration-discard ron: no pass at "
                              "the hora prefix",
                              !tr.info()
                                   .seats[ronner]
                                   .passedAfterRiichi[tile],
                              detail);
                        for (size_t k = static_cast<size_t>(j) + 1;
                             k < kev.size(); ++k)
                            feedTrackerEvent(tr, kev[k]);
                        check("X declaration-discard ron: no pass at "
                              "kyoku end",
                              !tr.info()
                                   .seats[ronner]
                                   .passedAfterRiichi[tile],
                              detail);
                        check("X declaration-discard ron: declarer "
                              "declared but never accepted",
                              !tr.info().seats[actor].riichi &&
                                  tr.info().seats[actor].riichiDeclared &&
                                  tr.info().seats[actor].riichiDeclTile ==
                                      tile,
                              detail);
                        if (controlTile >= 0)
                            check("X declaration-discard ron: control "
                                  "pass credited in same kyoku",
                                  tr.info()
                                      .seats[controlSeat]
                                      .passedAfterRiichi[controlTile],
                                  detail);
                    } else if (!ronned && controlTile < 0) {
                        // An ordinary passed discard observed by an
                        // already-riichi seat: the control case.
                        for (int a = 0; a < 3; ++a)
                            if (a != actor && acceptedIdx[a] >= 0 &&
                                acceptedIdx[a] < i) {
                                controlTile = tile;
                                controlSeat = a;
                            }
                    }
                }
            }
        }
    }
    check("X declaration-discard ron fixture found", found, detail);
}

// AA. Engine rule fixes, 2026-12-10 round (GPT phase-4 audit
// P1-01 + the user-confirmed all-last dealer-top stop):
//   * a riichi declaration discard that is ronned never
//     establishes the riichi: no deposit is taken, and the pool
//     is settled as it stood before the declaration;
//   * a declaration whose discard passes is accepted at the
//     window resolution: deposit taken, stick pooled,
//     reach_accepted logged there;
//   * at the final scheduled kyoku (South 3 / West 3, repeats
//     included), a dealer who meets the renchan condition but
//     is top with >= 40000 ends the hanchan instead of renchaning; ties are
//     ranked by seat order from the first dealer.

static std::vector<json> kyokuSlice(const std::vector<json>& events,
                                    size_t idx) {
    std::vector<json> out;
    size_t cur = 0;
    bool in = false;
    for (const auto& e : events) {
        const std::string t = e.value("type", "");
        if (t == "start_kyoku") {
            in = (cur == idx);
            ++cur;
            if (in) out.push_back(e);
            continue;
        }
        if (!in) continue;
        out.push_back(e);
        if (t == "end_kyoku") break;
    }
    return out;
}

static std::array<int, 3> scoresOf(const json& e) {
    std::array<int, 3> s{};
    const auto& a = e.at("scores");
    for (int i = 0; i < 3; ++i) s[i] = a[i].get<int>();
    return s;
}

static void testRiichiDepositRonVoided() {
    // South 2: seat 0 stays dama so that the only declaration is
    // seat 1's ronned 5p. With zero honba and an empty pool the
    // entire transfer must be exactly the 2600 hand value.
    std::ostringstream log;
    DamaRonner f0;
    FlexPlayer f1, f2;
    std::array<Player*, 3> lu{&f0, &f1, &f2};
    EngineOptions opt;
    opt.log = &log;
    playHanchan(lu, 356ULL * 104729 + 11, opt);
    const std::vector<json> kev = kyokuSlice(parseLog(log.str()), 10);
    check("AA decl-ron: fixture kyoku found", kev.size() > 4);
    if (kev.size() <= 4) return;
    check("AA decl-ron: start scores and empty pool",
          scoresOf(kev[0]) == std::array<int, 3>{6700, 32800, 65500} &&
              kev[0].value("honba", -1) == 0 && kev[0].value("kyotaku", -1) == 0);
    int reachCount = 0, acceptedCount = 0, horaCount = 0;
    std::array<int, 3> horaDeltas{};
    bool horaSeen = false;
    std::array<int, 3> settled{};
    bool settledSeen = false;
    for (const auto& e : kev) {
        const std::string t = e.value("type", "");
        const int actor = e.value("actor", -1);
        if (t == "reach" && actor == 1) ++reachCount;
        if (t == "reach_accepted" && actor == 1) ++acceptedCount;
        if (t == "hora" && e.value("target", -1) == 1) {
            ++horaCount;
            horaSeen = true;
            const auto& d = e.at("deltas");
            for (int i = 0; i < 3; ++i) horaDeltas[i] = d[i].get<int>();
        }
        if (t == "hora_scores") {
            settled = scoresOf(e);
            settledSeen = true;
        }
    }
    check("AA decl-ron: seat 1 declared exactly once", reachCount == 1);
    check("AA decl-ron: no reach_accepted for the ronned "
          "declaration",
          acceptedCount == 0);
    check("AA decl-ron: exactly one ron on the declaration",
          horaCount == 1 && horaSeen);
    check("AA decl-ron: payment is the hand value only",
          horaDeltas == std::array<int, 3>{2600, -2600, 0});
    check("AA decl-ron: settled scores carry no deposit",
          settledSeen &&
              settled == std::array<int, 3>{9300, 30200, 65500});
    sanma::PublicTracker tr;
    for (const auto& e : kev) feedTrackerEvent(tr, e);
    check("AA decl-ron: tracker has declarer declared, never "
          "accepted",
          tr.info().seats[1].riichiDeclared &&
              !tr.info().seats[1].riichi &&
              tr.info().seats[1].riichiDeclTile >= 0);
}

static void testRiichiDepositAcceptedOnPass() {
    // Flex hanchan seed 1, kyoku 0 (East 1): seats 0 and 2 both
    // declare, both declarations pass, and the kyoku ends in an
    // exhaustive draw -- both sticks carry to the next kyoku.
    std::ostringstream log;
    FlexPlayer f0, f1, f2;
    std::array<Player*, 3> lu{&f0, &f1, &f2};
    EngineOptions opt;
    opt.log = &log;
    playHanchan(lu, 1ULL * 104729 + 11, opt);
    const std::vector<json> events = parseLog(log.str());
    const std::vector<json> kev = kyokuSlice(events, 0);
    check("AA decl-pass: fixture kyoku found", kev.size() > 4);
    if (kev.size() <= 4) return;
    int reachIdx = -1, dahaiIdx = -1, accIdx = -1;
    for (int i = 0; i < static_cast<int>(kev.size()); ++i) {
        const std::string t = kev[i].value("type", "");
        const int actor = kev[i].value("actor", -1);
        if (actor != 2) continue;
        if (t == "reach" && reachIdx < 0) reachIdx = i;
        if (t == "dahai" && reachIdx >= 0 && dahaiIdx < 0) dahaiIdx = i;
        if (t == "reach_accepted" && dahaiIdx >= 0 && accIdx < 0)
            accIdx = i;
    }
    check("AA decl-pass: reach, dahai, reach_accepted in order",
          reachIdx >= 0 && dahaiIdx > reachIdx && accIdx > dahaiIdx);
    sanma::PublicTracker tr;
    if (accIdx >= 0) {
        for (int i = 0; i <= accIdx; ++i) feedTrackerEvent(tr, kev[i]);
        check("AA decl-pass: tracker accepted at reach_accepted",
              tr.info().seats[2].riichi);
    }
    const std::vector<json> next = kyokuSlice(events, 1);
    check("AA decl-pass: both sticks carry over",
          !next.empty() && next[0].value("kyotaku", -1) == 2 &&
              scoresOf(next[0]) ==
                  std::array<int, 3>{35000, 33000, 35000});
}

static void testRiichiDepositDoubleRonVoided() {
    // East 3, two honba. Both opponents have accepted riichi when
    // seat 2 declares on 5s. Seat 0 gets 16000 plus both honba and
    // the two existing sticks, seat 1 gets 8000. No third deposit.
    std::ostringstream log;
    HeuristicPlayer h0, h1, h2;
    std::array<Player*, 3> lu{&h0, &h1, &h2};
    EngineOptions opt;
    opt.log = &log;
    opt.validate = true;
    const HanchanResult res = playHanchan(lu, 44ULL * 7919 + 13, opt);
    const std::vector<json> events = parseLog(log.str());
    const std::vector<json> kev = kyokuSlice(events, 5);
    check("AA decl-dblron: fixture kyoku found", kev.size() > 4);
    if (kev.size() <= 4) return;
    check("AA decl-dblron: start scores and empty pool",
          scoresOf(kev[0]) == std::array<int, 3>{16300, 41800, 46900} &&
              kev[0].value("honba", -1) == 2 && kev[0].value("kyotaku", -1) == 0);
    int declReach = 0, declAccepted = 0, oppAccepted = 0, horas = 0;
    std::array<int, 3> horaScores{-1, -1, -1};
    bool deltasOk = true;
    for (const auto& e : kev) {
        const std::string t = e.value("type", "");
        const int actor = e.value("actor", -1);
        if (t == "reach" && actor == 2) ++declReach;
        if (t == "reach_accepted" && actor == 2) ++declAccepted;
        if (t == "reach_accepted" && actor != 2) ++oppAccepted;
        if (t == "hora" && e.value("target", -1) == 2) {
            ++horas;
            const std::array<int, 3> want =
                actor == 0 ? std::array<int, 3>{16400, 0, -16400}
                           : std::array<int, 3>{0, 8000, -8000};
            for (int p = 0; p < 3; ++p)
                if (e["deltas"][p].get<int>() != want[p]) deltasOk = false;
        }
        if (t == "hora_scores") horaScores = scoresOf(e);
    }
    check("AA decl-dblron: declarer declared once, never accepted",
          declReach == 1 && declAccepted == 0);
    check("AA decl-dblron: both opponents were accepted riichi",
          oppAccepted == 2);
    check("AA decl-dblron: exactly two rons on the declaration",
          horas == 2 && deltasOk);
    check("AA decl-dblron: settled scores carry no deposit",
          horaScores == std::array<int, 3>{33700, 48800, 22500});
    const std::vector<json> next = kyokuSlice(events, 6);
    check("AA decl-dblron: pool settled, nothing carries",
          !next.empty() && next[0].value("kyotaku", -1) == 0 &&
              scoresOf(next[0]) ==
                  std::array<int, 3>{33700, 48800, 22500});
    check("AA decl-dblron: violation-free", res.violations == 0);
}

static void testAllLastDealerTopStop() {
    std::vector<json> starts;
    auto run = [&starts](uint64_t seed, HanchanResult& res) {
        HeuristicPlayer h0, h1, h2;
        std::array<Player*, 3> lu{&h0, &h1, &h2};
        std::ostringstream log;
        EngineOptions opt;
        opt.log = &log;
        opt.validate = true;
        res = playHanchan(lu, seed * 7919 + 13, opt);
        starts.clear();
        for (const auto& e : parseLog(log.str()))
            if (e.value("type", "") == "start_kyoku") starts.push_back(e);
    };
    const std::string tag = "AA all-last stop: ";
    auto chk = [&tag](const std::string& name, bool ok) {
        check((tag + name).c_str(), ok);
    };
    // (1) Dealer WIN at South 3 while top (seed 19).
    {
        HanchanResult res;
        run(19, res);
        chk("win fixture meets renchan condition",
              res.kyoku.size() >= 8 && res.kyoku[7].dealerRepeat &&
                  res.kyoku[7].wins[2] > 0 && starts.size() >= 8 &&
                  starts[7].value("bakaze", "") == "S" &&
                  starts[7].value("kyoku", 0) == 3);
        chk("dealer win at top ends the hanchan",
              res.kyoku.size() == 8);
        chk("win-case final scores",
              res.finalScores == std::array<int, 3>{23300, 30100, 51600});
        chk("win case violation-free", res.violations == 0);
    }
    // (2) Dealer TENPAI at an exhaustive draw at South 3 while
    // top (seed 5498): ends at 7 kyoku; the 4 pooled sticks (1
    // carried + 3 declared in the kyoku) go to the top dealer.
    {
        HanchanResult res;
        run(5498, res);
        chk("tenpai fixture is a dealer-tenpai draw",
              res.kyoku.size() >= 7 && res.kyoku[6].ryukyoku &&
                  res.kyoku[6].tenpai[2] && res.kyoku[6].dealerRepeat &&
                  starts.size() >= 7 && starts[6].value("bakaze", "") == "S" &&
                  starts[6].value("kyoku", 0) == 3 &&
                  starts[6].value("kyotaku", -1) == 1 &&
                  scoresOf(starts[6]) == std::array<int, 3>{34500, 5300, 64200} &&
                  res.kyoku[6].riichiDeclared == std::array<int, 3>{1, 1, 1} &&
                  res.kyoku[6].delta == std::array<int, 3>{-1000, -1000, -1000});
        chk("dealer tenpai at top ends the hanchan",
              res.kyoku.size() == 7);
        chk("tenpai-case final scores (leftover pool to "
                  "top)",
              res.finalScores == std::array<int, 3>{33500, 4300, 67200});
        chk("tenpai case violation-free", res.violations == 0);
    }
    // (3) Renchan condition met at South 3 but the dealer is
    // NOT top (seed 63: dealer 44800 < seat 0's 49700): the
    // hanchan continues into the repeat kyoku.
    {
        HanchanResult res;
        run(63, res);
        chk("not-top fixture meets renchan condition",
              res.kyoku.size() >= 10 && res.kyoku[9].dealerRepeat);
        chk("not-top dealer renchans at South 3",
              res.kyoku.size() == 11 && starts.size() == 11 &&
                  starts[10].value("bakaze", "") == "S" &&
                  starts[10].value("kyoku", 0) == 3 &&
                  starts[10].value("oya", -1) == 2 &&
                  starts[10].value("honba", -1) == 2 &&
                  scoresOf(starts[10]) == std::array<int, 3>{49700, 10500, 44800});
        chk("not-top final scores",
              res.finalScores == std::array<int, 3>{55300, 4900, 44800});
        chk("not-top case violation-free", res.violations == 0);
    }
    // (4) Seat 2 wins South 3 and ties seat 1 at 44900. Seat 1
    // ranks first by seat order, so the dealer repeats at one honba.
    {
        HanchanResult res;
        run(768, res);
        chk("tie fixture meets renchan condition",
            res.kyoku.size() >= 8 && res.kyoku[7].dealerRepeat &&
                res.kyoku[7].wins[2] > 0);
        chk("tied seat-order-2nd dealer renchans at South 3",
            res.kyoku.size() == 9);
        chk("tie-case final scores",
            res.finalScores == std::array<int, 3>{10100, 44900, 50000});
        chk("tie case violation-free", res.violations == 0);
        chk("tie repeat kyoku keeps dealer, honba and tied scores",
            starts.size() == 9 && starts[8].value("bakaze", "") == "S" &&
                starts[8].value("kyoku", 0) == 3 && starts[8].value("oya", -1) == 2 &&
                starts[8].value("honba", -1) == 1 &&
                scoresOf(starts[8]) ==
                    std::array<int, 3>{15200, 44900, 44900});
    }
    // (5) Dealer top + renchan condition at a NON-final kyoku
    // (seed 2, East 2): the stop does not apply, the dealer
    // renchans (same oya, honba 1 in the next start_kyoku).
    {
        HanchanResult res;
        run(2, res);
        chk("non-final fixture has the renchan kyoku",
              res.violations == 0 && starts.size() >= 3 &&
                  starts[1].value("oya", -1) == 1 &&
                  starts[2].value("oya", -1) == 1 &&
                  starts[2].value("honba", -1) == 1 &&
                  scoresOf(starts[2]) == std::array<int, 3>{10000, 50000, 45000});
    }
    // (6) South 3, one honba: the dealer wins to 39300 top.
    // Below 40000 the dealer repeats at two honba (v3.0 §9).
    {
        HanchanResult res;
        run(1108, res);
        chk("below-40000 fixture meets renchan condition",
            res.kyoku.size() >= 11 && res.kyoku[10].dealerRepeat &&
                res.kyoku[10].wins[2] > 0);
        chk("dealer top below 40000 renchans at South 3",
            res.kyoku.size() == 12);
        chk("below-40000 final scores",
            res.finalScores == std::array<int, 3>{35100, 44000, 25900});
        chk("below-40000 case violation-free", res.violations == 0);
        chk("below-40000 repeat kyoku keeps dealer and honba",
            starts.size() == 12 && starts[10].value("bakaze", "") == "S" &&
                starts[10].value("kyoku", 0) == 3 &&
                starts[11].value("oya", -1) == 2 &&
                starts[11].value("honba", -1) == 2 &&
                scoresOf(starts[11]) ==
                    std::array<int, 3>{35100, 30600, 39300});
    }
}

static void testPassFuritenYakuless() {
    g_replayTrackFuriten = true;
    ShanponProbe probe;
    FuritenFeeder feedA, feedB;
    feedA.target = 8;  // sheds 9m
    feedB.target = 32; // sheds F
    bool found = false;
    bool refused = false;
    for (uint64_t seed = 1; seed <= 6000 && !found; ++seed) {
        const int qSeat = static_cast<int>(seed % 3);
        std::array<Player*, 3> lu{};
        lu[qSeat] = &probe;
        lu[(qSeat + 1) % 3] = &feedA;
        lu[(qSeat + 2) % 3] = &feedB;
        probe.reset();
        playHanchan(lu, seed * 15485863 + 5, EngineOptions{});
        probe.history.push_back(probe.cur);
        bool candidate = false;
        for (const auto& r : probe.history)
            if (r.facedYakuless && r.attemptedF) candidate = true;
        if (!candidate) continue;
        std::ostringstream log;
        EngineOptions opt;
        opt.log = &log;
        opt.validate = true;
        refused = false;
        opt.onViolation = [&](const std::string& msg) {
            if (msg == "illegal ron declared by seat " + std::to_string(qSeat)) refused = true;
        };
        playHanchan(lu, seed * 15485863 + 5, opt);
        ReplayState rp;
        const auto events = parseLog(log.str());
        for (size_t i = 0; i < events.size() && !found; ++i) {
            const auto& e = events[i];
            if (e.value("type", "") != "dahai") {
                applyEvent(rp, e);
                continue;
            }
            const int actor = e.value("actor", -1);
            bool red = false;
            const int T = typeFromName(e.value("pai", ""), red);
            if (actor != qSeat && T == 8 &&
                ShanponProbe::inTargetTenpai(countsOf(rp.p[qSeat].hand)) &&
                !rp.p[qSeat].riichi && !replayFuriten(rp, qSeat) &&
                !oracleEval(rp, qSeat, 8, false, false, false).complete) {
                // The yaku-less pass. The next dahai must be F,
                // with no probe draw in between, and the probe's
                // deliberately illegal ron must be rejected.
                for (size_t j = i + 1; j < events.size(); ++j) {
                    const auto& e2 = events[j];
                    const std::string t2 = e2.value("type", "");
                    if (t2 == "tsumo" && e2.value("actor", -1) == qSeat)
                        break;
                    if (t2 != "dahai") continue;
                    bool red2 = false;
                    if (typeFromName(e2.value("pai", ""), red2) == 32 &&
                        oracleEval(rp, qSeat, 32, false, false, false).complete &&
                        !horaFollows(events, j, qSeat,
                                    e2.value("actor", -2), 32))
                        found = true;
                    break;
                }
            }
            applyEvent(rp, e);
        }
    }
    check("Q(a) yakuless pass sets furiten: later F ron refused",
          found);
    check("Q(a) engine reports the illegal probe ron", found && refused);
}

static void testPassFuritenGenuineTemp() {
    g_replayTrackFuriten = true;
    ShanponProbe probe;
    probe.passFirstF = true;
    FuritenFeeder feedA, feedB;
    feedA.target = 32;
    feedB.target = 32;
    bool found = false;
    for (uint64_t seed = 1; seed <= 6000 && !found; ++seed) {
        const int qSeat = static_cast<int>(seed % 3);
        std::array<Player*, 3> lu{};
        lu[qSeat] = &probe;
        lu[(qSeat + 1) % 3] = &feedA;
        lu[(qSeat + 2) % 3] = &feedB;
        probe.reset();
        playHanchan(lu, seed * 32452843 + 9, EngineOptions{});
        probe.history.push_back(probe.cur);
        bool candidate = false;
        for (const auto& r : probe.history)
            if (r.passedF && r.attemptedF) candidate = true;
        if (!candidate) continue;
        std::ostringstream log;
        EngineOptions opt;
        opt.log = &log;
        opt.validate = true;
        std::vector<std::string> viols;
        opt.onViolation = [&](const std::string& m) { viols.push_back(m); };
        playHanchan(lu, seed * 32452843 + 9, opt);
        const std::string wantViol =
            "illegal ron declared by seat " + std::to_string(qSeat);
        bool violSeen = false;
        for (const auto& m : viols)
            if (m == wantViol) violSeen = true;
        if (!violSeen) continue;
        ReplayState rp;
        const auto events = parseLog(log.str());
        for (size_t i = 0; i < events.size() && !found; ++i) {
            const auto& e = events[i];
            if (e.value("type", "") != "dahai") {
                applyEvent(rp, e);
                continue;
            }
            const int actor = e.value("actor", -1);
            bool red = false;
            const int T = typeFromName(e.value("pai", ""), red);
            if (actor != qSeat && T == 32 &&
                ShanponProbe::inTargetTenpai(countsOf(rp.p[qSeat].hand)) &&
                !rp.p[qSeat].riichi && !replayFuriten(rp, qSeat) &&
                oracleEval(rp, qSeat, 32, false, false, false).complete &&
                !horaFollows(events, i, qSeat, actor, 32)) {
                // The genuine pass. The next dahai must be the
                // second F, in the same draw cycle, with the
                // replay mirror showing temporary furiten -- and
                // the probe's ron on it must NOT stand.
                for (size_t j = i + 1; j < events.size(); ++j) {
                    const auto& e2 = events[j];
                    const std::string t2 = e2.value("type", "");
                    if (t2 == "tsumo" && e2.value("actor", -1) == qSeat)
                        break;
                    if (t2 != "dahai") continue;
                    bool red2 = false;
                    if (typeFromName(e2.value("pai", ""), red2) == 32) {
                        // Replay state just before the second F:
                        // the mirror must show temporary furiten
                        // from the first pass.
                        ReplayState rpB;
                        for (size_t k = 0; k < j; ++k)
                            applyEvent(rpB, events[k]);
                        if (rpB.p[qSeat].missed.any() &&
                            !horaFollows(events, j, qSeat,
                                         e2.value("actor", -2), 32))
                            found = true;
                    }
                    break;
                }
            }
            applyEvent(rp, e);
        }
    }
    check("Q(b) genuine pass sets temporary furiten: second F refused",
          found);
}

static void testPassFuritenRiichiPermanent() {
    g_replayTrackFuriten = true;
    RiichiPassProbe probe;
    FuritenFeeder feedA, feedB; // target -1: pure tsumogiri
    bool found = false;
    for (uint64_t seed = 1; seed <= 4000 && !found; ++seed) {
        const int qSeat = static_cast<int>(seed % 3);
        std::array<Player*, 3> lu{};
        lu[qSeat] = &probe;
        lu[(qSeat + 1) % 3] = &feedA;
        lu[(qSeat + 2) % 3] = &feedB;
        probe.reset();
        playHanchan(lu, seed * 2654435761ULL + 7, EngineOptions{});
        probe.history.push_back(probe.cur);
        bool candidate = false;
        for (const auto& r : probe.history)
            if (r.passed && r.attempted) candidate = true;
        if (!candidate) continue;
        std::ostringstream log;
        EngineOptions opt;
        opt.log = &log;
        opt.validate = true;
        std::vector<std::string> viols;
        opt.onViolation = [&](const std::string& m) { viols.push_back(m); };
        playHanchan(lu, seed * 2654435761ULL + 7, opt);
        const std::string wantViol =
            "illegal ron declared by seat " + std::to_string(qSeat);
        bool violSeen = false;
        for (const auto& m : viols)
            if (m == wantViol) violSeen = true;
        if (!violSeen) continue;
        ReplayState rp;
        const auto events = parseLog(log.str());
        bool passedSeen = false, drewAfter = false, discardedAfter = false;
        for (size_t i = 0; i < events.size() && !found; ++i) {
            const auto& e = events[i];
            const std::string ty = e.value("type", "");
            if (ty == "start_kyoku") {
                passedSeen = drewAfter = discardedAfter = false;
                applyEvent(rp, e);
                continue;
            }
            if (ty == "dahai") {
                const int actor = e.value("actor", -1);
                bool red = false;
                const int T = typeFromName(e.value("pai", ""), red);
                if (actor == qSeat) {
                    if (passedSeen) discardedAfter = true;
                    applyEvent(rp, e);
                    continue;
                }
                if (rp.p[qSeat].riichi &&
                    oracleEval(rp, qSeat, T, red, false, false)
                        .complete &&
                    !horaFollows(events, i, qSeat, actor, T)) {
                    if (!passedSeen && !replayFuriten(rp, qSeat)) {
                        passedSeen = true;
                    } else if (passedSeen && drewAfter &&
                               discardedAfter) {
                        // A later genuine win, faced after the
                        // probe's own draw (temporary furiten
                        // would have cleared): refusal can only
                        // be riichi furiten. The river must be
                        // clean and the mirror must agree.
                        const Counts c = countsOf(rp.p[qSeat].hand);
                        bool riverClean = true;
                        for (int t : shapeWaits(
                                 c, (int)rp.p[qSeat].melds.size()))
                            if (rp.p[qSeat].discardCounts[t] > 0)
                                riverClean = false;
                        if (riverClean && !rp.p[qSeat].missed.any() &&
                            rp.p[qSeat].riichiFuriten)
                            found = true;
                    }
                }
                applyEvent(rp, e);
                continue;
            }
            if (ty == "tsumo" && e.value("actor", -1) == qSeat &&
                passedSeen)
                drewAfter = true;
            applyEvent(rp, e);
        }
    }
    check("Q(c) riichi pass sets riichi furiten: post-draw win refused",
          found);
}

// ------------------------------------------------------------------
// R. Riichi ankan (P1-3): after riichi, an ankan is legal only when
// the wait set is preserved, and only with the tile just drawn
// (okurikikan is prohibited -- rules-notes, user-confirmed
// 2026-12-07). The prober riichis greedily and, under riichi,
// attempts an ankan whenever it holds four of a kind, classifying
// each attempt by physical waits (§4), so the mjai log can be
// checked class by class: a
// wait-preserving drawn kan must appear as an ankan event followed
// by dora then the rinshan draw; wait-changing drawn kans and
// other-draw (okurikikan) attempts must never appear.
// ------------------------------------------------------------------

class RiichiAnkanProber : public Player {
public:
    int attemptsPreservingDrawn = 0; // drawn == kan type, waits equal
    int attemptsChangingDrawn = 0;   // drawn == kan type, waits differ
    int attemptsOtherDraw = 0;       // drawn != kan type (okurikikan)
    const char* name() const override { return "riichi-ankan-prober"; }
    Action onDraw(const View& v) override {
        const Counts c = countsOf(v.hand);
        if (v.riichi[v.self]) {
            if (v.hasDrawn && v.drawable > 0) {
                for (int t = 0; t < sanma::kTileTypes; ++t) {
                    if (c[t] != 4) continue;
                    Counts before = c;
                    before[v.drawn.type]--;
                    Counts after = c;
                    after[t] -= 4;
                    auto fixed = toScoreMelds(v.melds[v.self]);
                    const auto old = sanma::waitCopies(before, fixed, v.nuki[v.self]);
                    fixed.push_back({MeldKind::Ankan, {t,t,t,t}});
                    const bool preserved = old == sanma::waitCopies(after, fixed, v.nuki[v.self]);
                    if (v.drawn.type == t) {
                        if (preserved)
                            ++attemptsPreservingDrawn;
                        else
                            ++attemptsChangingDrawn;
                    } else {
                        ++attemptsOtherDraw;
                    }
                    Action a;
                    a.type = ActType::Ankan;
                    a.tileType = t;
                    return a;
                }
            }
            if (v.hasDrawn && flexTsumoWin(v)) {
                Action a;
                a.type = ActType::Tsumo;
                return a;
            }
            if (v.hasDrawn) {
                Action a; // tsumogiri (also the rinshan tile)
                a.type = ActType::Discard;
                a.tileType = v.drawn.type;
                a.discardRed = v.drawn.red;
                return a;
            }
            Action a; // unreachable in practice (no pon under riichi)
            a.type = ActType::Discard;
            a.tileType = v.hand.front().type;
            return a;
        }
        if (v.hasDrawn && flexTsumoWin(v)) {
            Action a;
            a.type = ActType::Tsumo;
            return a;
        }
        // Riichi scan (mirrors FlexPlayer): a discard that leaves
        // a menzen tenpai.
        if (v.hasDrawn && v.menzen() && v.nuki[v.self] == 0 &&
            v.scores[v.self] >= 1000 && v.drawable >= 3) {
            for (int t = 0; t < sanma::kTileTypes; ++t) {
                if (c[t] == 0) continue;
                Counts after = c;
                after[t]--;
                if (sanma::shantenFast(after) != 0) continue;
                Action a;
                a.type = ActType::Riichi;
                a.tileType = t;
                for (const auto& pt : v.hand)
                    if (pt.type == t && pt.red) a.discardRed = true;
                return a;
            }
        }
        Action a;
        a.type = ActType::Discard;
        a.tileType = greedyDiscardType(v);
        for (const auto& pt : v.hand)
            if (pt.type == a.tileType && pt.red) {
                a.discardRed = true;
                break;
            }
        return a;
    }
    Action onDiscard(const View&, int, PhysTile, bool) override {
        return {};
    }
    Action onKan(const View&, int, KanWindow, int) override { return {}; }
    Action onNuki(const View&, int) override { return {}; }
};

static void testRiichiAnkanWaitPreserved() {
    bool foundAccept = false;  // wait-preserving drawn kan accepted
    bool acceptFlowOk = false; // dora then rinshan
    bool foundRejectChanging = false;
    bool foundOtherExercised = false; // okurikikan attempts happened
    bool invariantOk = true; // no post-riichi ankan ever used a tile
                             // other than the one just drawn
    for (uint64_t seed = 1; seed <= 6000 &&
         !(foundAccept && acceptFlowOk && foundRejectChanging &&
           foundOtherExercised);
         ++seed) {
        RiichiAnkanProber prober;
        TsumogiriPlayer t1, t2;
        const int pSeat = static_cast<int>(seed % 3);
        std::array<Player*, 3> lu{};
        int ti = 0;
        for (int s = 0; s < 3; ++s)
            lu[s] = (s == pSeat) ? static_cast<Player*>(&prober)
                                 : static_cast<Player*>(ti++ == 0 ? &t1
                                                                  : &t2);
        std::ostringstream log;
        EngineOptions opt;
        opt.log = &log;
        playHanchan(lu, seed * 104729 + 37, opt);
        bool riichiSeen = false;
        int lastDrawType = -1;
        bool ankanHere = false;
        // 1 expects dora, 2 rinshan, 3 discard.
        int kanPhase = 0;
        bool flowOkHere = false;
        for (const auto& e : parseLog(log.str())) {
            const std::string ty = e.value("type", "");
            const int actor = e.value("actor", -1);
            if (ty == "start_kyoku") {
                riichiSeen = false;
                lastDrawType = -1;
                kanPhase = 0;
            }
            if (ty == "reach" && actor == pSeat) riichiSeen = true;
            if (ty == "tsumo" && actor == pSeat) {
                bool red = false;
                lastDrawType = typeFromName(e.value("pai", ""), red);
                if (kanPhase == 2) kanPhase = 3;
            }
            if (ty == "dora" && kanPhase == 1) kanPhase = 2;
            if (ty == "hora" && kanPhase > 0) kanPhase = 0;
            if (ty == "dahai" && actor == pSeat && kanPhase == 3) {
                kanPhase = 0;
                flowOkHere = true;
            }
            if (ty == "ankan" && actor == pSeat && riichiSeen) {
                ankanHere = true;
                int kanType = -1;
                if (e.contains("consumed") && e["consumed"].is_array() &&
                    !e["consumed"].empty()) {
                    bool red = false;
                    kanType = typeFromName(
                        e["consumed"][0].get<std::string>(), red);
                }
                if (kanType != lastDrawType) invariantOk = false;
                kanPhase = 1;
            }
        }
        if (ankanHere && prober.attemptsPreservingDrawn > 0)
            foundAccept = true;
        if (flowOkHere) acceptFlowOk = true;
        if (prober.attemptsChangingDrawn > 0 &&
            prober.attemptsPreservingDrawn == 0 && !ankanHere)
            foundRejectChanging = true;
        if (prober.attemptsOtherDraw > 0) foundOtherExercised = true;
    }
    check("R riichi ankan with preserved waits accepted", foundAccept);
    check("R accepted riichi ankan: dora before rinshan draw",
          acceptFlowOk);
    check("R riichi ankan that changes the waits rejected",
          foundRejectChanging);
    check("R okurikikan under riichi rejected (kan must use the "
          "drawn tile)",
          foundOtherExercised && invariantOk);
}

// S. EV horizon conversion (bug 7 / GPT P1-7): evTurnsAhead maps
// the live-wall remainder (View::drawable, tiles left after this
// draw) to the acting player's own remaining draws. Two opponent
// draws intervene between own draws, so own draws sit at positions
// 3, 6, 9, ... of the remainder: exactly drawable/3 (floor). The
// old ceiling form (drawable + 2) / 3 overcounted by one whenever
// drawable % 3 != 0 -- worst at the endgame (drawable 4-5 gave 2
// own draws where only 1 exists). The [1, 12] clamp is pinned
// too: 1 is the DP's minimum horizon (the ev.cpp memo key requires
// turns >= 1), 12 the horizon cap; both are documented
// approximations, not part of the conversion.
static void testTurnsAheadConversion() {
    auto turns = [](int drawable) {
        View v;
        v.drawable = drawable;
        return evTurnsAhead(v);
    };
    check("S turns: drawable 0 -> 1 (DP minimum)", turns(0) == 1);
    check("S turns: drawable 1 -> 1 (DP minimum)", turns(1) == 1);
    check("S turns: drawable 2 -> 1 (DP minimum)", turns(2) == 1);
    check("S turns: drawable 3 -> 1", turns(3) == 1);
    check("S turns: drawable 4 -> 1 (was 2 under ceiling)",
          turns(4) == 1);
    check("S turns: drawable 5 -> 1 (was 2 under ceiling)",
          turns(5) == 1);
    check("S turns: drawable 6 -> 2", turns(6) == 2);
    check("S turns: drawable 7 -> 2 (was 3 under ceiling)",
          turns(7) == 2);
    check("S turns: drawable 8 -> 2 (was 3 under ceiling)",
          turns(8) == 2);
    check("S turns: drawable 9 -> 3", turns(9) == 3);
    check("S turns: drawable 34 -> 11 (was 12 under ceiling)",
          turns(34) == 11);
    check("S turns: drawable 35 -> 11 (was 12 under ceiling)",
          turns(35) == 11);
    check("S turns: drawable 36 -> 12", turns(36) == 12);
    check("S turns: drawable 55 -> 12 (horizon cap)", turns(55) == 12);
}

// T. Post-pon action window (bug 8 / GPT P2-1): after a pon, the
// ponner must discard -- the engine requests that action with
// hasDrawn == false. legalDrawAction nevertheless accepted ankan,
// kakan and nukidora in that window (the Ankan / Kakan cases had
// no hasDrawn condition at all; the Nuki case used hasDrawn only
// for the riichi wait-preservation check). Live players never
// tried it, so the hole was latent in the legality layer only.
// The prober pons at every opportunity and, in the post-pon
// window, tries to nuki / ankan / kakan whenever it holds the
// material; every such attempt must be rejected (engine fallback
// to a discard), while the same actions on a normal draw turn
// must still be accepted (control).
class PonWindowProber : public Player {
public:
    int postPonAttempts = 0; // kan/nuki attempts with hasDrawn == false
    const char* name() const override { return "pon-window-prober"; }

    Action onDraw(const View& v) override {
        const Counts c = countsOf(v.hand);
        if (!v.hasDrawn) {
            // Post-pon window: only a discard is legal here.
            Action kan;
            if (kanMaterial(v, c, kan)) {
                ++postPonAttempts;
                return kan;
            }
            Action a;
            a.type = ActType::Discard;
            a.tileType = greedyDiscardType(v);
            for (const auto& pt : v.hand)
                if (pt.type == a.tileType && pt.red) a.discardRed = true;
            return a;
        }
        if (flexTsumoWin(v)) {
            Action a;
            a.type = ActType::Tsumo;
            return a;
        }
        // Control: on a real draw turn, kan / nuki stay available.
        if (v.drawable > 0) {
            Action kan;
            if (kanMaterial(v, c, kan)) return kan;
        }
        Action a;
        a.type = ActType::Discard;
        a.tileType = greedyDiscardType(v);
        for (const auto& pt : v.hand)
            if (pt.type == a.tileType && pt.red) a.discardRed = true;
        return a;
    }

    Action onDiscard(const View& v, int, PhysTile tile, bool) override {
        Action a;
        const Counts c = countsOf(v.hand);
        if (!v.riichi[v.self] && v.drawable > 0 && c[tile.type] >= 2)
            a.type = ActType::Pon;
        return a;
    }

    Action onKan(const View&, int, KanWindow, int) override {
        return Action{};
    }
    Action onNuki(const View&, int) override { return Action{}; }

private:
    // Fills `a` with a nuki / ankan / kakan the hand's material
    // allows (nuki first: a held North is the most common case),
    // or returns false when none is possible.
    bool kanMaterial(const View& v, const Counts& c, Action& a) const {
        if (c[sanma::kNorth] > 0) {
            a.type = ActType::Nuki;
            a.tileType = sanma::kNorth;
            return true;
        }
        for (int t = 0; t < sanma::kTileTypes; ++t)
            if (c[t] == 4) {
                a.type = ActType::Ankan;
                a.tileType = t;
                return true;
            }
        for (const auto& m : v.melds[v.self])
            if (m.kind == MeldKind::Pon && c[m.tiles[0].type] > 0) {
                a.type = ActType::Kakan;
                a.tileType = m.tiles[0].type;
                return true;
            }
        return false;
    }
};

static void testPonWindowKanNukiRejected() {
    long attempts = 0;
    long fallbacks = 0;
    int acceptedPostPon = 0; // prober kan/nuki right after its pon
    int ponFlowOk = 0;       // prober pon followed by its own dahai
    int acceptedDrawTurn = 0; // control: kan/nuki on real draw turns
    for (uint64_t seed = 1; seed <= 600 && !(attempts > 0 && ponFlowOk > 0 && acceptedDrawTurn > 0 && acceptedPostPon == 0 && fallbacks >= attempts); ++seed) {
        PonWindowProber prober;
        TsumogiriPlayer t1, t2;
        const int pSeat = static_cast<int>(seed % 3);
        std::array<Player*, 3> lu{};
        int ti = 0;
        for (int s = 0; s < 3; ++s)
            lu[s] = (s == pSeat) ? static_cast<Player*>(&prober)
                                 : static_cast<Player*>(ti++ == 0 ? &t1
                                                                  : &t2);
        std::ostringstream log;
        EngineOptions opt;
        opt.log = &log;
        const HanchanResult res = playHanchan(lu, seed * 7919 + 13, opt);
        attempts += prober.postPonAttempts;
        fallbacks += res.fallbacks;
        // Scan: after the prober's pon, its next action event must
        // be its dahai. A kan / nukidora event in between means
        // the window accepted a non-discard action.
        bool afterPon = false;
        for (const auto& e : parseLog(log.str())) {
            const std::string ty = e.value("type", "");
            const int actor = e.value("actor", -1);
            if (actor != pSeat) continue;
            if (ty == "pon") {
                afterPon = true;
            } else if (ty == "dahai") {
                if (afterPon) ++ponFlowOk;
                afterPon = false;
            } else if (ty == "ankan" || ty == "kakan" ||
                       ty == "nukidora") {
                if (afterPon) ++acceptedPostPon;
                else ++acceptedDrawTurn;
                afterPon = false;
            } else if (ty == "tsumo" || ty == "reach" ||
                       ty == "hora") {
                afterPon = false;
            }
        }
    }
    check("T post-pon kan/nuki attempts were exercised", attempts > 0);
    check("T post-pon kan/nuki attempts all rejected (no kan or "
          "nukidora event between the prober's pon and its dahai)",
          acceptedPostPon == 0);
    check("T every rejected attempt went through the engine "
          "fallback",
          fallbacks >= attempts);
    check("T post-pon discard flow unaffected (pon followed by "
          "the ponner's dahai)",
          ponFlowOk > 0);
    check("T control: kan/nuki on normal draw turns still "
          "accepted",
          acceptedDrawTurn > 0);
}

// ------------------------------------------------------------------
// U. v3 §3 exempts nuki passes from furiten, unlike kan passes.
//   (a) declining a nuki ron after riichi leaves later discard ron legal.
//   (b) kan window: a riichi probe waiting {T, X} (T via a
//       kanchan window on the kan actor's ponned tile, X via a
//       pair) declines the chankan ron when the actor kakans T;
//       its ron attempt on a later X discard of the kyoku must
//       be refused (riichi furiten).
// ------------------------------------------------------------------

// Steers to a menzen riichi tenpai whose waits include North
// (it never sheds a North pair, and riichis only on such a
// tenpai), declines the ron on a nukied North, and attempts ron
// on every later wait discard of the kyoku.
class NukiPassProbe : public Player {
public:
    struct Rec {
        bool declined = false;
        bool attempted = false;
    };
    std::vector<Rec> history;
    Rec cur;
    bool started = false;
    void reset() {
        history.clear();
        cur = Rec{};
        started = false;
    }
    const char* name() const override { return "nuki-pass-probe"; }
    static bool waitsIncludeNorth(const Counts& c, int meldSets) {
        const auto w = shapeWaits(c, meldSets);
        return std::find(w.begin(), w.end(), sanma::kNorth) != w.end();
    }
    Action onDraw(const View& v) override {
        if (v.ownDraws <= 1) {
            if (started) history.push_back(cur);
            started = true;
            cur = Rec{};
        }
        const Counts c = countsOf(v.hand);
        Action a;
        a.type = ActType::Discard;
        if (v.riichi[v.self]) {
            a.tileType = v.drawn.type;
            a.discardRed = v.drawn.red;
            return a;
        }
        // Shanten-minimal discards, but never shed a North from a
        // pair (the pair is the future North wait), and among
        // equals prefer shedding a tile that keeps a North wait
        // reachable.
        int pick = -1, bestSh = 99;
        bool bestKeepsN = false;
        for (int t = 0; t < sanma::kTileTypes; ++t) {
            if (c[t] == 0) continue;
            if (t == sanma::kNorth && c[t] >= 2) continue;
            Counts after = c;
            after[t]--;
            const int sh = sanma::shantenFast(after);
            const bool keepsN = after[sanma::kNorth] >= 2;
            if (sh < bestSh || (sh == bestSh && keepsN && !bestKeepsN)) {
                bestSh = sh;
                bestKeepsN = keepsN;
                pick = t;
            }
        }
        if (pick < 0) pick = v.drawn.type;
        a.tileType = pick;
        for (const auto& pt : v.hand)
            if (pt.type == pick && pt.red) {
                a.discardRed = true;
                break;
            }
        Counts after = c;
        after[pick]--;
        if (bestSh == 0 && v.menzen() && v.scores[v.self] >= 1000 &&
            v.drawable >= 3 &&
            waitsIncludeNorth(after, (int)v.melds[v.self].size()))
            a.type = ActType::Riichi;
        return a;
    }
    Action onDiscard(const View& v, int, PhysTile tile, bool) override {
        if (v.riichi[v.self] && cur.declined) {
            const Counts c = countsOf(v.hand);
            const auto w = shapeWaits(c, (int)v.melds[v.self].size());
            if (std::find(w.begin(), w.end(), tile.type) != w.end()) {
                cur.attempted = true;
                Action a;
                a.type = ActType::Ron;
                return a;
            }
        }
        return {};
    }
    Action onKan(const View&, int, KanWindow, int) override { return {}; }
    Action onNuki(const View& v, int) override {
        if (v.riichi[v.self] &&
            waitsIncludeNorth(countsOf(v.hand),
                              (int)v.melds[v.self].size()))
            cur.declined = true;
        return {};
    }
};

static void testNukiWindowPassFuriten() {
    g_replayTrackFuriten = true;
    NukiPassProbe probe;
    HeuristicPlayer nukier;
    TsumogiriPlayer feeder;
    bool found = false;
    for (uint64_t seed = 1; seed <= 8000 && !found; ++seed) {
        const int qSeat = static_cast<int>(seed % 3);
        std::array<Player*, 3> lu{};
        lu[qSeat] = &probe;
        lu[(qSeat + 1) % 3] = &nukier;
        lu[(qSeat + 2) % 3] = &feeder;
        probe.reset();
        playHanchan(lu, seed * 15485863 + 5, EngineOptions{});
        probe.history.push_back(probe.cur);
        bool candidate = false;
        for (const auto& r : probe.history)
            if (r.declined && r.attempted) candidate = true;
        if (!candidate) continue;
        std::ostringstream log;
        EngineOptions opt;
        opt.log = &log;
        opt.validate = true;
        std::vector<std::string> viols;
        opt.onViolation = [&](const std::string& m) { viols.push_back(m); };
        playHanchan(lu, seed * 15485863 + 5, opt);
        const std::string wantViol =
            "illegal ron declared by seat " + std::to_string(qSeat);
        bool violSeen = false;
        for (const auto& m : viols)
            if (m == wantViol) violSeen = true;
        if (violSeen) continue;
        ReplayState rp;
        const auto events = parseLog(log.str());
        bool nukiSeen = false;
        for (size_t i = 0; i < events.size() && !found; ++i) {
            const auto& e = events[i];
            const std::string ty = e.value("type", "");
            if (ty == "start_kyoku") nukiSeen = false;
            if (ty == "nukidora" && e.value("actor", -1) != qSeat &&
                rp.p[qSeat].riichi &&
                NukiPassProbe::waitsIncludeNorth(
                    countsOf(rp.p[qSeat].hand),
                    (int)rp.p[qSeat].melds.size()) &&
                !replayFuriten(rp, qSeat) &&
                oracleEval(rp, qSeat, sanma::kNorth, false, false, false)
                    .complete)
                nukiSeen = true; // the declined legal nuki ron
            if (nukiSeen && ty == "dahai" &&
                e.value("actor", -1) != qSeat) {
                bool red = false;
                const int T = typeFromName(e.value("pai", ""), red);
                // The later attempt on one of the probe's waits:
                // the probe never shed that tile (else river
                // furiten explains the refusal), the replay oracle
                // -- which does not model window passes -- shows
                // no other furiten source, and the probe's ron
                // must stand.
                const auto w = shapeWaits(countsOf(rp.p[qSeat].hand),
                                          (int)rp.p[qSeat].melds.size());
                if (T >= 0 &&
                    std::find(w.begin(), w.end(), T) != w.end() &&
                    rp.p[qSeat].discardCounts[T] == 0 &&
                    !replayFuriten(rp, qSeat) &&
                    horaFollows(events, i, qSeat,
                                 e.value("actor", -2), T))
                    found = true;
            }
            applyEvent(rp, e);
        }
    }
    check("U(a) declined nuki ron leaves later discard ron legal",
          found);
}

// Bait feeder for the kan-window scenario: sheds a single suit
// tile whose kanchan window it holds (baiting a pon from the kan
// actor, exactly as TargetHunter does), otherwise plays the
// TargetHunter targeting game. Never rons, never calls.
class BaitFeeder : public Player {
public:
    const char* name() const override { return "bait-feeder"; }
    Action onDraw(const View& v) override {
        if (v.ownDraws <= 1) baited_ = -1; // new kyoku
        const Counts c = countsOf(v.hand);
        if (baited_ < 0 && TargetHunter::targetType(v) < 0) {
            for (int X = 10; X <= 25; ++X) {
                if (X == 17 || X == 18) continue; // suit edges/boundary
                if (c[X] == 1 && c[X - 1] >= 1 && c[X + 1] >= 1) {
                    baited_ = X;
                    Action a;
                    a.type = ActType::Discard;
                    a.tileType = X;
                    for (const auto& pt : v.hand)
                        if (pt.type == X && pt.red) {
                            a.discardRed = true;
                            break;
                        }
                    return a;
                }
            }
        }
        Action a;
        a.type = ActType::Discard;
        a.tileType = v.drawn.type;
        a.discardRed = v.drawn.red;
        return a;
    }
    Action onDiscard(const View&, int, PhysTile, bool) override {
        return {};
    }
    Action onKan(const View&, int, KanWindow, int) override { return {}; }
    Action onNuki(const View&, int) override { return {}; }

private:
    int baited_ = -1;
};

// Probe for the kan window: reads the kan actor's pon of a suit
// tile T (TargetHunter::targetType) and builds a menzen tenpai
// with a ryanmen wait on T: holding T+1/T+2 (waits T and T+3),
// or T-2/T-1 (waits T-3 and T) when T's rank is too high for the
// upper side. The probe holds no copy of T, so the actor can
// still draw the fourth copy and kakan it. Riichis at that
// tenpai, declines the chankan ron on the kakan, and attempts
// ron on every later discard of the ryanmen's other wait --
// which stays live after the kan (unlike a pair wait on T
// itself, or a kokushi wait: the kan consumes all four copies
// of its tile, so any hand whose only other wait is T is dead).
class KanDeclineHunter : public Player {
public:
    struct Rec {
        bool declined = false;
        bool attempted = false;
    };
    std::vector<Rec> history;
    Rec cur;
    bool started = false;
    int target_ = -1; // T: the ponned tile the actor may kakan
    int second_ = -1; // the ryanmen's other wait (T+3 or T-3)
    int declinedDraws_ = -1; // ownDraws at the decline (dama window)
    void reset() {
        history.clear();
        cur = Rec{};
        started = false;
        target_ = -1;
        second_ = -1;
        declinedDraws_ = -1;
    }
    const char* name() const override { return "kan-decline-hunter"; }
    // Shanten-minimal discard (no ukeire loop -- the seed search
    // runs thousands of hanchan and greedyDiscardType is costly).
    static int cheapDiscard(const View& v) {
        const Counts c = countsOf(v.hand);
        int pick = -1, bestSh = 99;
        for (int t = 0; t < sanma::kTileTypes; ++t) {
            if (c[t] == 0) continue;
            if (!v.hasDrawn && v.ponCalledType == t) continue;
            Counts after = c;
            after[t]--;
            const int sh = sanma::shantenFast(after);
            if (sh < bestSh) {
                bestSh = sh;
                pick = t;
            }
        }
        return pick >= 0 ? pick : v.drawn.type;
    }
    // The two ryanmen tiles to protect for target t (-1: none).
    void ryanmenTiles(int& keepA, int& keepB) const {
        keepA = keepB = -1;
        if (target_ < 0) return;
        const int rank = (target_ <= 17) ? target_ - 9 : target_ - 18;
        if (rank <= 6) {
            keepA = target_ + 1;
            keepB = target_ + 2;
        } else {
            keepA = target_ - 2;
            keepB = target_ - 1;
        }
    }
    int secondWait() const {
        if (target_ < 0) return -1;
        const int rank = (target_ <= 17) ? target_ - 9 : target_ - 18;
        return (rank <= 6) ? target_ + 3 : target_ - 3;
    }
    bool inTargetTenpai(const Counts& c) const {
        if (target_ < 0 || c[target_] != 0) return false;
        const auto w = shapeWaits(c, 0);
        return w.size() >= 2 &&
               std::find(w.begin(), w.end(), target_) != w.end();
    }
    // Any wait other than T (the post-kan attempt target).
    int otherWait(const Counts& c) const {
        for (int t : shapeWaits(c, 0))
            if (t != target_) return t;
        return -1;
    }
    Action onDraw(const View& v) override {
        if (v.ownDraws <= 1) {
            if (started) history.push_back(cur);
            started = true;
            cur = Rec{};
            target_ = -1;
            second_ = -1;
            declinedDraws_ = -1;
        }
        const Counts c = countsOf(v.hand);
        Action a;
        a.type = ActType::Discard;
        if (v.riichi[v.self]) {
            a.tileType = v.drawn.type;
            a.discardRed = v.drawn.red;
            return a;
        }
        if (target_ < 0) {
            target_ = TargetHunter::targetType(v);
            second_ = secondWait();
        }
        int pick = -1;
        if (target_ >= 0 && c[target_] > 0) {
            // Holding a copy of T kills the kakan (the actor can
            // never draw the fourth copy): shed it and re-target
            // later. (The shed makes us furiten on T, but that
            // window is already dead.)
            pick = target_;
            target_ = -1;
            second_ = -1;
        }
        if (pick < 0) pick = cheapDiscard(v);
        a.tileType = pick;
        for (const auto& pt : v.hand)
            if (pt.type == pick && pt.red) {
                a.discardRed = true;
                break;
            }
        Counts after = c;
        after[pick]--;
        if (inTargetTenpai(after)) second_ = otherWait(after);
        if (inTargetTenpai(after) && v.menzen() &&
            v.scores[v.self] >= 1000 && v.drawable >= 3)
            a.type = ActType::Riichi;
        return a;
    }
    Action onDiscard(const View& v, int, PhysTile tile, bool) override {
        if (cur.declined && second_ >= 0 && tile.type == second_ &&
            (v.riichi[v.self] || v.ownDraws == declinedDraws_)) {
            cur.attempted = true;
            Action a;
            a.type = ActType::Ron;
            return a;
        }
        return {};
    }
    // Furiten as the engine sees it (mirrors sim's furiten()):
    // the non-derivable flags from the View plus river furiten
    // over the shape waits.
    static bool furitenNow(const View& v) {
        if (v.selfTempFuriten || v.selfRiichiFuriten) return true;
        const Counts c = countsOf(v.hand);
        for (int t : shapeWaits(c, (int)v.melds[v.self].size()))
            if (v.discardCounts[v.self][t] > 0) return true;
        return false;
    }
    Action onKan(const View& v, int, KanWindow kind, int tileType) override {
        // Decline only a ron that is legal right now: if an
        // earlier pass in the riichi already set furiten (an
        // intervening discard of another wait), the window ron
        // is not legal and declining it proves nothing -- those
        // cases flooded the phase-1 candidate list and every
        // phase-2 scan then rightly rejected them.
        if (kind == KanWindow::Kakan && !cur.declined &&
            tileType == target_ &&
            inTargetTenpai(countsOf(v.hand)) && !furitenNow(v)) {
            cur.declined = true;
            declinedDraws_ = v.ownDraws;
            second_ = otherWait(countsOf(v.hand));
        }
        return {};
    }
    Action onNuki(const View&, int) override { return {}; }
};

// Cheap kan actor for the U(b) search: pons any pair it holds,
// kakans at the first opportunity after a short delay (so the
// hunter has draws to reach its tenpai), ankans any quad, and
// otherwise tsumogiris -- except that it never sheds a tile of a
// ponned type (a held copy is the kakan material; tsumogiri
// threw it away before the delay ran out). (KanSeeker's greedy
// discards made the thousands-of-hanchan seed search too slow.)
class KakanActor : public Player {
public:
    int delay = 2; // own draws to wait before declaring a kakan
    const char* name() const override { return "kakan-actor"; }
    Action onDraw(const View& v) override {
        const Counts c = countsOf(v.hand);
        if (v.hasDrawn && v.drawable > 0) {
            for (const auto& m : v.melds[v.self])
                if (m.kind == MeldKind::Pon && c[m.calledType] >= 1) {
                    if (readyType_ != m.calledType) {
                        readyType_ = m.calledType;
                        readySince_ = v.ownDraws;
                    }
                    if (v.ownDraws - readySince_ >= delay) {
                        Action a;
                        a.type = ActType::Kakan;
                        a.tileType = m.calledType;
                        return a;
                    }
                }
            for (int t = 0; t < sanma::kTileTypes; ++t)
                if (c[t] == 4) {
                    Action a;
                    a.type = ActType::Ankan;
                    a.tileType = t;
                    return a;
                }
        }
        Action a;
        a.type = ActType::Discard;
        a.tileType = v.drawn.type;
        a.discardRed = v.drawn.red;
        for (const auto& m : v.melds[v.self])
            if (m.kind == MeldKind::Pon && m.calledType == v.drawn.type) {
                for (const auto& pt : v.hand) {
                    if (pt.type == v.drawn.type) continue;
                    bool ponType = false;
                    for (const auto& m2 : v.melds[v.self])
                        if (m2.kind == MeldKind::Pon &&
                            m2.calledType == pt.type)
                            ponType = true;
                    if (!ponType && c[pt.type] == 1) {
                        a.tileType = pt.type;
                        a.discardRed = pt.red;
                        break;
                    }
                }
                break;
            }
        return a;
    }
    Action onDiscard(const View& v, int, PhysTile tile, bool) override {
        const Counts c = countsOf(v.hand);
        Action a;
        if (c[tile.type] >= 3 && v.drawable > 0)
            a.type = ActType::Daiminkan;
        else if (c[tile.type] >= 2)
            a.type = ActType::Pon;
        return a;
    }
    Action onKan(const View&, int, KanWindow, int) override { return {}; }
    Action onNuki(const View&, int) override { return {}; }

private:
    int readyType_ = -1;
    int readySince_ = 0;
};

static void testKanWindowPassFuriten() {
    g_replayTrackFuriten = true;
    KakanActor actor;
    actor.delay = 0; // kakan at the first opportunity: keeps the
                     // riichi -> kakan gap (and with it the chance
                     // of an intervening wait pass) small
    KanDeclineHunter probe;
    BaitFeeder feeder;
    bool found = false;
    for (uint64_t seed = 1; seed <= 8000 && !found; ++seed) {
        const int aSeat = static_cast<int>(seed % 3);
        const int qSeat = (aSeat + 1) % 3;
        std::array<Player*, 3> lu{};
        lu[aSeat] = &actor;
        lu[qSeat] = &probe;
        lu[(aSeat + 2) % 3] = &feeder;
        probe.reset();
        playHanchan(lu, seed * 15485863 + 5, EngineOptions{});
        probe.history.push_back(probe.cur);
        bool candidate = false;
        for (const auto& r : probe.history)
            if (r.declined && r.attempted) candidate = true;
        if (!candidate) continue;
        std::ostringstream log;
        EngineOptions opt;
        opt.log = &log;
        opt.validate = true;
        std::vector<std::string> viols;
        opt.onViolation = [&](const std::string& m) { viols.push_back(m); };
        playHanchan(lu, seed * 15485863 + 5, opt);
        const std::string wantViol =
            "illegal ron declared by seat " + std::to_string(qSeat);
        bool violSeen = false;
        for (const auto& m : viols)
            if (m == wantViol) violSeen = true;
        if (!violSeen) continue;
        ReplayState rp;
        const auto events = parseLog(log.str());
        bool kanSeen = false;
        bool kanRiichi = false;
        int waitX = -1;
        for (size_t i = 0; i < events.size() && !found; ++i) {
            const auto& e = events[i];
            const std::string ty = e.value("type", "");
            if (ty == "start_kyoku") {
                kanSeen = false;
                waitX = -1;
            }
            if (ty == "tsumo" && e.value("actor", -1) == qSeat &&
                !kanRiichi)
                kanSeen = false; // dama temp furiten ends at own draw
            if (ty == "kakan" && e.value("actor", -1) == aSeat) {
                bool tred = false;
                const int T = typeFromName(e.value("pai", ""), tred);
                const Counts pc = countsOf(rp.p[qSeat].hand);
                const auto w = shapeWaits(pc, 0);
                // The declined legal chankan: probe riichi, waits
                // include T (no copy held -- else the kakan was
                // impossible) and the ryanmen's other wait X
                // (T+3 or T-3), and not already furiten by any
                // replay-visible source (an intervening pass of
                // another wait would explain a refusal without
                // the kan window).
                if (T >= 0 && pc[T] == 0 &&
                    std::find(w.begin(), w.end(), T) != w.end() &&
                    !replayFuriten(rp, qSeat)) {
                    for (int X : w)
                        if (X != T) {
                            kanSeen = true;
                            kanRiichi = rp.p[qSeat].riichi;
                            waitX = X;
                            break;
                        }
                }
            }
            if (kanSeen && ty == "dahai" &&
                e.value("actor", -1) != qSeat) {
                bool red = false;
                const int T = typeFromName(e.value("pai", ""), red);
                if (T == waitX && rp.p[qSeat].discardCounts[T] == 0 &&
                    !replayFuriten(rp, qSeat) &&
                    !horaFollows(events, i, qSeat,
                                 e.value("actor", -2), T))
                    found = true;
            }
            applyEvent(rp, e);
        }
    }
    check("U(b) declined kan ron sets furiten: later ron refused",
          found);
}

// ------------------------------------------------------------------
// V. Situational ron for the stock players (bug 11 / Codex trial
// finding 3): the engine accepts a complete hand whose only yaku
// is situational (houtei on the final discard, chankan on a
// kakan), but the players' scoreHand-only ronWin missed those
// wins. Direct View-level tests with a yaku-less complete hand:
// 111p 234p 678p 34s + 99s pair, waiting 2s/5s -- ron on 2s
// completes 234s and has NO ordinary yaku (not tanyao: 1p and 9s;
// not pinfu: the 111p triplet; no iipeikou/honchan either).
// ------------------------------------------------------------------

// First hand only. One script serves all seats and delegates both responses
// to the actual policy. Later hands simply discard each draw.
struct WindowScript : Player {
    Player& policy;
    bool kokushi, furiten;
    bool declared = false, replacement = false;
    int responses = 0, winners = 0;
    WindowScript(Player& p, bool k, bool f) : policy(p), kokushi(k), furiten(f) {}
    const char* name() const override { return "window-script"; }
    Action onNuki(const View&, int) override { return {}; }
    Action onDiscard(const View& v, int from, PhysTile tile, bool) override {
        if (!declared && !kokushi && v.self == 1 && from == 0 && tile.type == 25 &&
            v.melds[1].empty()) return {ActType::Pon};
        return {};
    }
    Action onKan(const View& v, int actor, KanWindow kind, int tile) override {
        ++responses;
        const auto result = policy.onKan(v, actor, kind, tile);
        if (result.type == ActType::Ron) winners |= 1 << v.self;
        if (furiten && v.self == 2) {
            auto clean = v;
            clean.discardCounts[2] = {};
            clean.rivers[2].clear();
            check("V other wait in own river blocks kakan ron",
                  v.discardCounts[2][22] && !v.selfTempFuriten &&
                  policy.onKan(clean, actor, kind, tile).type == ActType::Ron &&
                  result.type == ActType::Pass);
        }
        return result;
    }
    Action onDraw(const View& v) override {
        const Action discard{ActType::Discard, v.drawn.type, v.drawn.red};
        if (declared) {
            replacement |= v.self == 1 && v.drawnFromRinshan;
            return discard;
        }
        if (v.self == 1 && v.drawable == (kokushi ? 1 : 2)) {
            declared = true;
            return kokushi ? Action{ActType::Ankan, 26} : Action{ActType::Kakan, 25};
        }
        Counts keep{};
        if (v.self == 1) {
            keep[kokushi ? 26 : 25] = 4;
        } else if (kokushi) {
            for (int t : {0,8,9,17,18,27,28,29,30,31,32,33}) ++keep[t];
            ++keep[v.self == 0 ? 0 : 31];
        } else if (v.self == 0) {
            if (v.drawable == 53) return {ActType::Discard, 25};
            return discard;
        } else {
            // 456p 123s 234s NN + 79s (or 67s with 5s discarded).
            for (int t : {12,13,14,18,19,20,19,20,21,30,30,24,furiten ? 23 : 26})
                ++keep[t];
        }
        auto counts = countsOf(v.hand);
        for (auto tile : v.hand)
            if (counts[tile.type] > keep[tile.type])
                return {ActType::Discard, tile.type, tile.red};
        return discard;
    }
};

static void testWindowSettlement(Player& policy) {
    for (int mode : {0,1,2}) {
        const bool both = mode == 2, blocked = mode == 1;
        WindowScript s(policy, both, blocked);
        EngineOptions options;
        options.validate = true;
        const auto result = playHanchan({&s,&s,&s}, both ? 3624 : 335, options);
        const auto& hand = result.kyoku.at(0);
        check("V both responses requested, legal script",
              s.responses == 2 && !result.fallbacks && !result.violations);
        if (blocked) {
            check("V furiten permits replacement", !s.winners && s.replacement &&
                  hand.wins == std::array<int,3>{});
            check("V seed 335 furiten exhaustive draw settlement",
                  hand.ryukyoku && hand.delta == std::array<int,3>{-1000,-1000,2000});
            continue;
        }
        // Kakan: chankan alone supplies yaku, plus 4s dora, 40 fu.
        // Three-player kakan cannot pay both (the pon feeder is furiten).
        // Ankan: two single-wait kokushi, dealer and nondealer.
        const int east = both ? 48000 : 0, west = both ? 32000 : 2600;
        check("V chankan winners, no replacement and exact payment",
              s.winners == (both ? 5 : 4) && !s.replacement &&
              hand.wins == std::array<int,3>{int(both),0,1} && hand.dealIn[1] &&
              hand.winHandPoints == std::array<int,3>{east,0,west} &&
              hand.delta == std::array<int,3>{east,-east-west,west});
    }
}

static void testSituationalRon() {
    auto mkView = [](int drawable) {
        View v;
        v.self = 0;
        v.dealer = 0;
        v.roundWind = 27;
        v.scores = {35000, 35000, 35000};
        for (int t : {9, 9, 9, 10, 11, 12, 14, 15, 16, 20, 21, 26, 26})
            v.hand.push_back({t, false});
        v.drawable = drawable;
        return v;
    };
    const PhysTile winTile{19, false}; // 2s completes 234s
    {
        HeuristicPlayer old;
        HeuristicRonWindowPlayer windows;
        auto profile = evSimProfile();
        EvPlayer off(profile);
        profile.ronWindows = true;
        EvPlayer on(profile);
        for (Player* player : std::array<Player*,4>{&old,&off,&windows,&on}) {
            const bool enabled = player == &windows || player == &on;
            const auto expected = enabled ? ActType::Ron : ActType::Pass;
            auto v = mkView(5);
            check("V kan kind and opt-in", player->onKan(v,1,KanWindow::Kakan,19).type == expected &&
                  player->onKan(v,1,KanWindow::Ankan,19).type == ActType::Pass);
            v.rivers[0].push_back({22});
            ++v.discardCounts[0][22];
            check("V other wait furiten", player->onKan(v,1,KanWindow::Kakan,19).type == ActType::Pass);
            v = mkView(5);
            v.hand.clear();
            for (int t : {0,0,8,9,17,18,26,27,28,29,31,32,33}) v.hand.push_back({t});
            check("V kokushi North", player->onKan(v,1,KanWindow::Ankan,30).type == expected &&
                  player->onNuki(v,1).type == expected);
            if (enabled) testWindowSettlement(*player);
        }
    }

    {
        HeuristicPlayer hp;
        View vEnd = mkView(0);
        check("V(a) heuristic takes the houtei ron on a yaku-less "
              "hand (final discard)",
              hp.onDiscard(vEnd, 1, winTile, false).type ==
                  ActType::Ron);
        View vMid = mkView(5);
        check("V(b) heuristic still passes the same ron mid-wall "
              "(no situational yaku)",
              hp.onDiscard(vMid, 1, winTile, false).type !=
                  ActType::Ron);
    }
    {
        EvPlayer ep(evLiveProfile());
        View vEnd = mkView(0);
        check("V(c) EV player takes the houtei ron on a yaku-less "
              "hand (final discard)",
              ep.onDiscard(vEnd, 1, winTile, false).type ==
                  ActType::Ron);
    }
    {
        // RandomPlayer rons with probability 0.6 per opportunity;
        // 100 trials make a false negative negligible, and the
        // pre-fix code could NEVER ron here.
        RandomPlayer rp(12345);
        View vEnd = mkView(0);
        bool anyRon = false;
        for (int i = 0; i < 100 && !anyRon; ++i)
            anyRon = rp.onDiscard(vEnd, 1, winTile, false).type ==
                     ActType::Ron;
        check("V(d) random player can take the houtei ron", anyRon);
        View vk = mkView(30);
        bool anyKanRon = false;
        for (int i = 0; i < 100 && !anyKanRon; ++i)
            anyKanRon =
                rp.onKan(vk, 1, KanWindow::Kakan, winTile.type)
                    .type == ActType::Ron;
        check("V(e) random player can take the chankan-only ron "
              "on a kakan",
              anyKanRon);
    }
}

// ------------------------------------------------------------------
// Y. Situational-only payout stacks nukied Norths as indicator
// dora (scorefix must-fix 2 / Codex verification of cf69e11):
// when scoreHand rejects a hand whose only yaku is situational,
// the engine's fallback dora count (countDoraAll) must add, per
// indicator pointing at North, one dora per nukied North -- on
// top of the flat nukidora bonus -- exactly like scoreHand's
// countDora. Codex's worked example: child houtei-only ron,
// 30 fu, 2 extracted Norths, one West indicator and no other
// dora -> the Norths are worth 2 (flat) + 2 (stacking), so the
// hand is 1 (houtei) + 4 = 5 han and pays 8000, not 3 han /
// 3900. The pins below replay two mined hanchan: the worked
// example itself and its dealer form (5 han mangan).
// ------------------------------------------------------------------

// Nukis every North it can, kans for extra indicators and
// draws, opens with pons of non-yakuhai terminals/honors (an
// open hand cannot hide behind pinfu), and only ever rons the
// kyoku's final discard.
class NukiHouteiSeeker : public Player {
public:
    const char* name() const override { return "nuki-houtei-seeker"; }
    Action onDraw(const View& v) override {
        const Counts c = countsOf(v.hand);
        if (v.hasDrawn && v.drawable > 0 && c[sanma::kNorth] >= 1) {
            Action a;
            a.type = ActType::Nuki;
            return a;
        }
        if (v.hasDrawn && v.drawable > 0)
            for (int t = 0; t < sanma::kTileTypes; ++t) {
                // No yakuhai quads: a dragon / value-wind ankan
                // would hand the hand a yaku and end the
                // situational-only hunt.
                const bool yakuhaiTile = t >= 31 ||
                                         t == v.seatWind() ||
                                         t == v.roundWind;
                if (t != sanma::kNorth && c[t] >= 4 && !yakuhaiTile) {
                    Action a;
                    a.type = ActType::Ankan;
                    a.tileType = t;
                    return a;
                }
            }
        Action a;
        a.type = ActType::Discard;
        a.tileType = SituationalSeeker::bestDiscardType(v);
        for (const auto& pt : v.hand)
            if (pt.type == a.tileType && pt.red) {
                a.discardRed = true;
                break;
            }
        return a;
    }
    Action onDiscard(const View& v, int, PhysTile tile, bool) override {
        if (v.drawable == 0) {
            Action a;
            a.type = ActType::Ron; // houtei window (engine validates)
            return a;
        }
        if (v.riichi[v.self]) return {};
        const Counts c = countsOf(v.hand);
        if (c[tile.type] < 2) return {};
        const bool toh =
            tile.type >= 27 || tile.type % 9 == 0 || tile.type % 9 == 8;
        const bool yakuhaiTile = tile.type >= 31 ||
                                 tile.type == v.seatWind() ||
                                 tile.type == v.roundWind;
        if (toh && !yakuhaiTile) {
            Action a;
            a.type = c[tile.type] >= 3 ? ActType::Daiminkan
                                       : ActType::Pon;
            return a;
        }
        return {};
    }
    Action onKan(const View&, int, KanWindow, int) override { return {}; }
    Action onNuki(const View&, int) override { return {}; }
};

// Tsumogiri, except it actually takes a tsumo win when the drawn
// tile completes a scoring hand -- keeps hanchan moving (dealer
// rotates, renchan chains break) without ever feeding the
// seeker's ron windows on purpose.
class TsumogiriWinner : public Player {
public:
    const char* name() const override { return "tsumogiri-winner"; }
    Action onDraw(const View& v) override {
        if (v.hasDrawn) {
            Counts c = countsOf(v.hand);
            c[v.drawn.type]--;
            const auto waits =
                shapeWaits(c, (int)v.melds[v.self].size());
            if (std::find(waits.begin(), waits.end(), v.drawn.type) !=
                waits.end()) {
                sanma::ScoreContext ctx;
                ctx.seatWind = v.seatWind();
                ctx.roundWind = v.roundWind;
                ctx.tsumo = true;
                ctx.doraIndicators = v.doraIndicators;
                ctx.nukidora = v.nuki[v.self];
                ctx.redFives = redsOf(v.hand) + redsOfMelds(v.melds[v.self]);
                const auto melds = toScoreMelds(v.melds[v.self]);
                if (sanma::scoreHand(c, melds, v.drawn.type, ctx).win) {
                    Action a;
                    a.type = ActType::Tsumo;
                    return a;
                }
            }
            // Ankan a dealt quad: flips another dora indicator
            // into the kyoku (more chances one points at North).
            for (int t = 0; t < sanma::kTileTypes; ++t)
                if (c[t] >= 4 && v.drawable > 0) {
                    Action a;
                    a.type = ActType::Ankan;
                    a.tileType = t;
                    return a;
                }
        }
        Action a;
        a.type = ActType::Discard;
        const PhysTile d = v.hasDrawn ? v.drawn : v.hand.front();
        a.tileType = d.type;
        a.discardRed = d.red;
        return a;
    }
    Action onDiscard(const View& v, int, PhysTile tile, bool) override {
        // Daiminkan a held triplet: another indicator flip.
        const Counts c = countsOf(v.hand);
        if (v.drawable > 0 && c[tile.type] >= 3) {
            Action a;
            a.type = ActType::Daiminkan;
            return a;
        }
        return {};
    }
    Action onKan(const View&, int, KanWindow, int) override { return {}; }
    Action onNuki(const View&, int) override { return {}; }
};

// Replay one mined hanchan (seeker at sSeat) and look for the
// pinned situational-only scenario: the seeker rons the kyoku's
// final discard with a yaku-less hand, 2 nukied Norths, exactly
// one West indicator and no other dora, so the stacking makes
// han = 1 (houtei) + 2 (flat nukidora) + 2 (stacking) = 5 and
// the winner delta must be payBase + 200 * honba. Returns true
// when the scenario is found AND paid correctly; on a payout
// mismatch, detail carries the observed numbers.
static bool scanSituationalFixture(uint64_t hanchanSeed, int sSeat,
                                   bool wantDealer, int wantFu,
                                   int payBase, std::string& detail) {
    NukiHouteiSeeker seeker;
    TsumogiriWinner t1, t2;
    std::array<Player*, 3> lu{};
    int ti = 0;
    for (int s = 0; s < 3; ++s)
        lu[s] = (s == sSeat) ? static_cast<Player*>(&seeker)
                             : static_cast<Player*>(ti++ == 0 ? &t1
                                                              : &t2);
    std::ostringstream log;
    EngineOptions opt;
    opt.log = &log; // validate off: the seeker's last-tile ron
    // attempts are often not wins (silent engine fallbacks)
    playHanchan(lu, hanchanSeed, opt);
    ReplayState rp;
    int tsumoCount = 0;
    for (const auto& e : parseLog(log.str())) {
        const std::string ty = e.value("type", "");
        if (ty == "start_kyoku") tsumoCount = 0;
        if (ty == "tsumo") ++tsumoCount;
        if (ty == "hora") {
            const int winner = e.value("actor", -1);
            const int target = e.value("target", -1);
            // Ron on the kyoku's final discard (houtei): all 54
            // draws (rinshan included) are spent.
            if (winner == sSeat && target != winner &&
                tsumoCount == 54 && rp.pool == 0) {
                bool wred = false;
                const int wt = typeFromName(e.value("pai", ""), wred);
                const OracleWin ow =
                    oracleEval(rp, winner, wt, wred, false, true);
                int per = 0;
                for (int ind : rp.indicators)
                    if (doraFromIndicator(ind) == sanma::kNorth)
                        ++per;
                const int reds = redsOf(rp.p[winner].hand) +
                                 redsOfMelds(rp.p[winner].melds) +
                                 (wred ? 1 : 0);
                if (ow.complete && ow.situationalOnly &&
                    rp.p[winner].nuki == 2 && per == 1 &&
                    ow.indicatorDora == 0 && reds == 0 &&
                    (rp.oya == winner) == wantDealer &&
                    ow.fu == wantFu) {
                    const int pay = payBase + rp.ronBonus();
                    const auto& d = e["deltas"];
                    if (ow.han == 5 &&
                        d[target].get<int>() == -pay &&
                        d[winner].get<int>() == pay)
                        return true;
                    detail =
                        "situational nuki-stacking payout "
                        "mismatch: oracle han " +
                        std::to_string(ow.han) + " fu " +
                        std::to_string(ow.fu) + ", winner delta " +
                        std::to_string(d[winner].get<int>()) +
                        ", want " + std::to_string(pay);
                    return false;
                }
            }
        }
        applyEvent(rp, e);
        if (ty == "hora") rp.pool = 0;
    }
    detail = "mined scenario not found in the replayed hanchan";
    return false;
}

static void testSituationalNukiStacking() {
    // B4 fixtures, raw hanchan seeds. Both have two extracted Norths
    // and a West indicator. Without stacking, the child (30 fu) would
    // receive 3900 and the dealer (40 fu) 7700 instead of mangan.
    std::string dA, dB;
    const bool okA = scanSituationalFixture(79794, 1,
                                            false, 30, 8000, dA);
    check("Y situational-only houtei ron stacks nukied Norths as "
          "indicator dora (worked example: child, 30 fu, 5 han / "
          "8000, not 3 han / 3900)",
          okA, dA);
    const bool okB = scanSituationalFixture(157052, 0,
                                            true, 40, 12000, dB);
    check("Y situational-only nuki stacking, dealer form (5 han "
          "mangan, not 3 han 40 fu)",
          okB, dB);
}

static void testPhase5() {
    auto draw = [](std::initializer_list<int> hand, int tile) {
        View v;
        v.riichi[0] = v.hasDrawn = true;
        v.drawable = 15;
        v.liveDraws = 5;
        for (int t : hand) v.hand.push_back({t, false});
        v.drawn = {tile, false};
        v.hand.push_back(v.drawn);
        return v;
    };
    HeuristicPlayer old, hp;
    hp.setPhase5(true);
    auto profile = evSimProfile();
    profile.phase5 = false;
    EvPlayer off(profile);
    profile.phase5 = true;
    EvPlayer ev(profile);
    auto kan = draw({29,29,29,9,10,11,12,13,14,24,25,30,30}, 29);
    check("phase5 off", old.onDraw(kan).type == ActType::Discard &&
          off.onDraw(kan).type == ActType::Discard);
    for (int t : {31,32,33})
        kan.melds[1].push_back({MeldKind::Ankan, std::vector<PhysTile>(4, {t,false})});
    check("phase5 fourth kan", hp.onDraw(kan).type == ActType::Ankan &&
          ev.onDraw(kan).type == ActType::Ankan &&
          hp.defenseCounters().riichiAnkanSuukaikan == 1 &&
          ev.defenseCounters().riichiAnkanSuukaikan == 1);
    auto rinshan = draw({9,10,11,12,13,14,24,25,30,30}, 26);
    rinshan.melds[0].push_back({MeldKind::Ankan, std::vector<PhysTile>(4, {29,false})});
    rinshan.drawnFromRinshan = true;
    check("phase5 fixed meld tsumo", ev.onDraw(rinshan).type == ActType::Tsumo &&
          hp.onDraw(rinshan).type == ActType::Tsumo);
    const auto changing = draw({9,9,9,10,11,12,13,24,25,26,30,30,30}, 9);
    check("phase5 wait change", ev.onDraw(changing).type == ActType::Discard &&
          hp.onDraw(changing).type == ActType::Discard);
    auto north = draw({30,30,30,9,10,11,12,13,14,24,25,29,29}, 30);
    check("phase5 nuki before kan", hp.onDraw(north).type == ActType::Nuki &&
          ev.onDraw(north).type == ActType::Nuki && ev.defenseCounters().riichiNuki == 1);
    north.drawable = 0;
    check("phase5 empty wall", ev.onDraw(north).type == ActType::Discard);
    const auto held = draw({30,30,30,9,10,11,12,13,14,24,25,29,29}, 27);
    check("phase5 held north", hp.onDraw(held).type == ActType::Discard &&
          ev.onDraw(held).type == ActType::Discard);
    HeuristicRonWindowPlayer control;
    View w;
    w.drawable = 10;
    w.riichi[0] = true;
    for (int t : {9,10,11,12,13,14,18,19,20,24,25,26,30}) w.hand.push_back({t,false});
    check("phase5 nuki ron", control.onNuki(w,1).type == ActType::Ron &&
          old.onNuki(w,1).type == ActType::Pass);
    w.hand.clear();
    for (int t : {9,10,11,12,13,14,18,19,20,24,25,29,29}) w.hand.push_back({t,false});
    check("phase5 kakan ron", control.onKan(w,1,KanWindow::Kakan,26).type == ActType::Ron &&
          old.onKan(w,1,KanWindow::Kakan,26).type == ActType::Pass &&
          control.onKan(w,1,KanWindow::Ankan,26).type == ActType::Pass);
    w.hand.clear();
    for (int t : {0,0,8,9,17,18,26,27,28,29,30,31,32}) w.hand.push_back({t,false});
    check("phase5 kokushi", control.onKan(w,1,KanWindow::Ankan,33).type == ActType::Ron &&
          old.onKan(w,1,KanWindow::Ankan,33).type == ActType::Pass);
}

static void testPao() {
    using K = MeldKind;
    const std::vector<MeldState> dragons = {
        {K::Pon, {}, 0, 31}, {K::Daiminkan, {}, 2, 32}};
    const auto pon = determinePao(dragons, {K::Pon, {}, 2, 33});
    check("B2 third dragon pon", pon.kind == PaoKind::Daisangen &&
          pon.seat == 2 && !pon.u03);
    const auto kan = determinePao(dragons, {K::Daiminkan, {}, 0, 33});
    check("B2 U03 provisional third dragon daiminkan",
          kan.kind == PaoKind::Daisangen && kan.seat == 0 && kan.u03);
    for (auto kind : {K::Ankan, K::Kakan})
        check("B2 own kan creates no liability",
              determinePao(dragons, {kind, {}, 0, 33}).kind == PaoKind::None);
    check("B2 concealed dragons excluded",
          determinePao({{K::Ankan, {}, -1, 31}, {K::Ankan, {}, -1, 32}},
                       {K::Pon, {}, 0, 33}).kind == PaoKind::None);
    check("B2 unrelated honors excluded",
          determinePao({{K::Pon, {}, 0, 27}, {K::Pon, {}, 2, 32}},
                       {K::Daiminkan, {}, 0, 33}).kind == PaoKind::None);

    std::vector<MeldState> winds;
    for (int t = 27; t <= 29; ++t)
        winds.push_back({t == 27 ? K::Kakan : K::Pon,
                         std::vector<PhysTile>(t == 27 ? 4 : 3, {t, false}), 2, t});
    const MeldState north{K::Pon, {{30}, {30}, {30}}, 0, 30};
    const auto wind = determinePao(winds, north);
    check("B2 fourth wind pon after kakan",
          wind.kind == PaoKind::Daisuushi && wind.seat == 0 && !wind.u03);
    winds.push_back(north);
    Counts closed{};
    closed[31] = 1;
    sanma::ScoreContext ctx;
    ctx.seatWind = 28;
    ctx.tsumo = true;
    const auto sr = sanma::scoreHand(closed, toScoreMelds(winds), 31, ctx);
    const int covered = paoMultiplier(wind.kind, sr);
    check("B2 scored daisuushi + tsuuiisou", sr.win && sr.yakuman == 3 &&
          covered == 2 && paoMultiplier(pon.kind, sr) == 0 &&
          paoMultiplier(PaoKind::None, sr) == 0);
    sanma::ScoreResult other;
    other.yaku = {{"suukantsu", 13}};
    const int none = paoMultiplier(pon.kind, other);
    check("B2 suukantsu excluded", none == 0);
    other.yaku.push_back({"daisangen", 13});
    const int dragon = paoMultiplier(pon.kind, other);
    check("B2 daisangen + suukantsu covers only daisangen", dragon == 1);

    // Winner 1, target 1 means tsumo. Amounts in points, excluding sticks.
    auto expect = [](const char* name, int dealer, int target, int m, int p,
                     int liable, int bonus, std::array<int, 3> expected) {
        const auto pay = sanma::paymentsFor(0, 0, dealer == 1, target == 1, m);
        const auto d = horaDeltas(1, dealer, target, pay, m, p, liable, bonus);
        check(name, d == expected && d[0] + d[1] + d[2] == 0);
    };
    expect("B2 child dragon tsumo", 0, 1, 1, dragon, 2, 400, {0,24400,-24400});
    expect("B2 dealer dragon tsumo", 1, 1, 1, dragon, 2, 0, {0,32000,-32000});
    expect("B2 child winds tsumo", 0, 1, 2, covered, 0, 0, {-48000,48000,0});
    expect("B2 dealer winds tsumo", 1, 1, 2, covered, 0, 0, {-64000,64000,0});
    expect("B2 mixed winds tsumo", 0, 1, sr.yakuman, covered, wind.seat, 400,
           {-64400,72400,-8000});
    expect("B2 mixed dragon tsumo", 0, 1, 2, dragon, 2, 200, {-16000,48200,-32200});
    expect("B2 liable deals in", 0, 2, 2, dragon, 2, 400, {0,64400,-64400});
    expect("B2 split ron", 0, 0, 1, dragon, 2, 200, {-16100,32200,-16100});
    expect("B2 mixed dealer ron", 1, 2, 3, covered, 0, 400, {-48200,144400,-96200});
    expect("B2 suukantsu tsumo", 0, 1, 1, none, -1, 400, {-16200,24400,-8200});
    expect("B2 suukantsu ron", 0, 2, 1, none, -1, 200, {0,32200,-32200});
    expect("B2 second ron no honba", 0, 2, 1, dragon, 0, 0, {-16000,32000,-16000});
}

// §4: extracting the last North after riichi exhausts the tanki wait.
// Seed 636, East 1: keep 999m 344445p 123s N and tsumogiri after tenpai.
static void testExhaustiveNorthTanki() {
    struct Dealer : TsumogiriPlayer {
        bool declare = false;
        bool sawLastNorth = false;
        bool checkedShape = false;

        Action onDraw(const View& v) override {
            if (v.roundWind != 27 || v.dealer != 0 || v.honba != 0)
                return TsumogiriPlayer::onDraw(v);
            if (v.ownDraws <= 2) return {ActType::Nuki};
            // Draws 3..15 build four sets. Draw 16 completes the last
            // set, leaving the singleton North after discarding 6p.
            constexpr int discards[] = {27, 20, 28, 32, 26, 23, 33, 21, 15, 27, 0, 28, 25};
            if (v.ownDraws <= 15)
                return {ActType::Discard, discards[v.ownDraws - 3]};
            switch (v.ownDraws) {
                case 16: return {declare ? ActType::Riichi : ActType::Discard, 14};
                case 19:
                    sawLastNorth = v.drawn.type == sanma::kNorth &&
                                   v.nuki[0] == 2 && v.riichi[0] == declare;
                    return {ActType::Nuki};
                case 20: {
                    auto closed = countsOf(v.hand);
                    --closed[v.drawn.type];
                    checkedShape = v.nuki[0] == 3 && closed[sanma::kNorth] == 1 &&
                                   isTenpaiShape(closed, {}, 2) &&
                                   !isTenpaiShape(closed, {}, 3);
                    break;
                }
            }
            return TsumogiriPlayer::onDraw(v);
        }
    };
    for (bool declare : {false, true}) {
        Dealer dealer;
        dealer.declare = declare;
        TsumogiriPlayer p1, p2;
        EngineOptions opt;
        opt.validate = true;
        const auto result = playHanchan({&dealer, &p1, &p2}, 636, opt);
        const auto& first = result.kyoku.front();
        check("Q North tanki: last North extracted, exhaustive draw",
              !result.violations && !result.fallbacks && dealer.sawLastNorth &&
              dealer.checkedShape && first.ryukyoku);
        check(declare ? "Q exhausted North: riichi tenpai"
                      : "Q exhausted North: non-riichi noten",
              first.tenpai[0] == declare && first.dealerRepeat == declare);
    }
}

static void testOpenPon(int m, bool triple) {
    using namespace sanma;
    View v;
    v.scores.fill(35000);
    v.drawable = 6;
    v.ownDraws = 10;
    v.callsMade = m;
    v.doraIndicators = {9};
    for (int t = 31; t < 31 + m; ++t) {
        v.melds[0].push_back({MeldKind::Pon, std::vector<PhysTile>(3, {t,false}), 2, t});
        ++v.discardCounts[2][t];
    }
    constexpr int called = 13;
    v.hand = {{13,true},{13,false},{24,false},{25,false},{27,false},{27,false},{0,false}};
    if (triple) v.hand = {{13,true},{13,false},{13,false},{11,false},{15,false},{27,false},{27,false}};
    if (m == 1) for (int t : {18,19,20}) v.hand.push_back({t,false});
    v.rivers[1] = {{called,false}};
    v.discardCounts[1][called] = 1;
    std::ostringstream log;
    auto p = evSimProfile();
    p.pon = p.defense = true;
    p.ponLogOut = &log;
    EvPlayer player(p);
    const auto response = player.onDiscard(v, 1, {called,false}, false);
    const auto rows = parseLog(log.str());
    check("open pon entered comparison", rows.size() == 1 && rows[0].at("filterPass") == true &&
          rows[0].at("evalOk") == true && rows[0].at("T") == 2);
    if (rows.size() != 1 || rows[0].at("evalOk") != true) return;
    const auto& j = rows[0];
    // Independent fixture context. No threats, nuki, own discards or furiten.
    EvContext pass;
    pass.seatWind = v.seatWind();
    pass.roundWind = v.roundWind;
    pass.junme = v.ownDraws;
    pass.doraIndicators = v.doraIndicators;
    pass.melds = toScoreMelds(v.melds[0]);
    pass.redFives = pass.closedReds[called] = 1;
    const auto hand = countsOf(v.hand);
    auto params = p.params;
    params.tierCapsEnabled = params.commonTurnCapEnabled = false; // T already capped
    const auto stay = evaluateHand(hand, visibleCounts(v), pass, params, j.at("T").get<int>());
    check("existing meld pass matches positive direct EV", int(v.hand.size()) == 13 - 3*m &&
          stay.ev > 0 && j.at("V_pass") == stay.ev);
    check("open branches keep melds and disable riichi", j.at("existingMelds") == m &&
          j.at("ponMelds") == m+1 && j.at("passRiichi") == false && j.at("ponRiichi") == false);
    check("open pass standard only", j.at("shantenBefore") == shantenStandardFor(hand, 4-m) &&
          evShanten(hand, pass) == shantenStandardFor(hand, 4-m));

    // Mirror the engine's plain-first consumption, including a retained red.
    const int used = j.at("chosenConsumeRed");
    const int first = triple ? 1 : 0;
    v.melds[0].push_back({MeldKind::Pon, {{called,false},v.hand[first],v.hand[first+1]}, 1, called});
    v.hand.erase(v.hand.begin()+first, v.hand.begin()+first+2);
    v.rivers[1].clear();
    ++v.callsMade;
    v.ponCalledType = called;
    v.hasDrawn = false;
    check("plain-first red conserved", used == (triple ? 0 : 1) && used <= pass.closedReds[called] &&
          j.at("ponClosedCalledReds") == redsOf(v.hand) && redsOfMelds(v.melds[0]) == used &&
          j.at("ponRedFives") == 1 && redsOf(v.hand) + used == 1);
    auto pon = pass;
    pon.melds = toScoreMelds(v.melds[0]);
    pon.closedReds[called] -= used;
    auto after = countsOf(v.hand);
    const auto state = legalStateFor(v);
    std::vector<int> expected;
    int best = 99;
    for (int d = 0; d < kTileTypes; ++d) {
        if (!isLegal(state, {DecisionWindow::Draw}, {LegalActionKind::Discard, d})) continue;
        expected.push_back(d);
        --after[d];
        const int standard = shantenStandardFor(after, 3-m);
        check("open pon standard only", evShanten(after, pon) == standard);
        best = std::min(best, standard);
        ++after[d];
    }
    auto actual = j.at("discardCandidates").get<std::vector<int>>();
    std::sort(actual.begin(), actual.end());
    check("all and only legal pon discards", !expected.empty() && actual == expected &&
          after[called] == int(triple) && !std::binary_search(actual.begin(), actual.end(), called) &&
          j.at("minShantenAfter") == best);
    check("open pon executed", response.type == ActType::Pon && j.at("ponResponse") == true);
    if (response.type != ActType::Pon) return;
    const auto a = player.onDraw(v);
    check("open pending discard legal and exact", a.type == ActType::Discard &&
          a.tileType == j.at("discard") && a.tileType != called &&
          std::binary_search(expected.begin(), expected.end(), a.tileType) &&
          player.ponCensusCounters().executed == 1);
}

static void testPonWalls() {
    // Short horizons keep the real EV response and engine transitions affordable.
    auto run = [](uint64_t seed, bool on, std::ostringstream& log) {
        auto p = evSimProfile();
        p.pon = on;
        p.params.tierCapShanten1 = p.params.tierCapShanten2 = 1;
        p.params.cachePow2 = 17;
        p.params.tierHighSlack = 0;
        EvPlayer ev(p);
        HeuristicPlayer a, b;
        EngineOptions opt;
        opt.validate = true;
        opt.log = &log;
        return playHanchan({&ev,&a,&b}, seed, opt);
    };
    // Shuffle order depends on the standard library. Require a witnessed
    // divergence, checking every common wall even for pairs without calls.
    for (uint64_t seed = 2; seed <= 6; ++seed) {
        std::ostringstream offLog, onLog;
        const auto off = run(seed, false, offLog), on = run(seed, true, onLog);
        check("paired games legal", !off.violations && !on.violations && !off.fallbacks && !on.fallbacks);
        const size_t common = std::min(off.kyoku.size(), on.kyoku.size());
        for (size_t k = 0; k < common; ++k) {
            const auto h = on.kyoku[k].wallHash;
            check("same initial wall by ordinal", h && h == off.kyoku[k].wallHash &&
                  (!k || h != on.kyoku[k-1].wallHash));
        }
        const auto a = parseLog(offLog.str()), b = parseLog(onLog.str());
        size_t i = 0, reached = 0;
        while (i < a.size() && i < b.size() && a[i] == b[i]) {
            reached += b[i].at("type") == "start_kyoku";
            ++i;
        }
        if (i == a.size() && i == b.size()) continue;
        const bool called = i < b.size() && b[i].at("type") == "pon" && b[i].at("actor") == 0;
        check("first divergence is executed EV pon", called);
        if (called && reached > 0 && reached < common) {
            std::printf("pon wall seed=%llu first pon ordinal=%zu common=%zu\n",
                        static_cast<unsigned long long>(seed), reached-1, common);
            return;
        }
    }
    check("need common wall after executed pon", false);
}

static void testPonPolicy() {
    View v;
    v.drawable = 6;
    v.scores.fill(35000);
    auto setup = [&](int t, std::initializer_list<int> tiles) {
        v.hand.clear();
        for (int x : tiles) v.hand.push_back({x, false});
        v.rivers[1] = {{t, false}};
        v.discardCounts[1] = {};
        v.discardCounts[1][t] = 1;
    };
    std::ostringstream log;
    auto p = evSimProfile();
    p.pon = p.defense = true;
    p.ponLogOut = &log;
    EvPlayer player(p);
    const auto& c = player.ponCensusCounters();
    auto respond = [&](int t) {
        return player.onDiscard(v, 1, {t,false}, false).type;
    };
    setup(13, {13,13,13,9,10,11,18,19,20,0,8,28,29});
    v.hand[0].red = true;
    check("pon two shanten screened", respond(13) == ActType::Pass &&
          c.filterPass == 0 && c.evalOk == 0 && c.daiminkanOpportunities == 1);
    auto row = parseLog(log.str()).back();
    check("pon filter boundary and plain first", row["minShantenAfter"] == 2 &&
          row["filterReason"] == "far" && row["chosenConsumeRed"] == 0 &&
          row["consumeRedCandidates"] == json::array({0,1}) && row["V_pon"].is_null() &&
          row.at("chosenDiscardTenpai").is_null() && row.at("ponResponse") == false);
    setup(31, {31,31,9,10,11,12,13,14,18,19,20,29,29});
    check("production ron priority", respond(31) == ActType::Ron && c.opportunities == 1);
    setup(31, {31,31,9,10,11,12,13,14,18,19,20,29,0});
    v.honba = -1;
    check("production invalid L passes", respond(31) == ActType::Pass && c.evalFail == 1);
    v.honba = 0;
    check("pon response without confirmation (ron cancellation)",
          respond(31) == ActType::Pon && c.responses == 1 &&
          c.executed == 0 && c.executedTenpai == 0);
    check("new white pon response", respond(31) == ActType::Pon && c.responses == 2);
    row = parseLog(log.str()).back();
    check("production strict gain without aux", row.at("ponResponse") == true &&
          !row.contains("executed") && row.at("chosenDiscardTenpai") == true &&
          row["diff"].get<double>() > 0 && row["nextL"].is_null() &&
          row["V_pon_T1"].is_null() && !row.contains("auxMs") && c.sensitivityAttempts == 0);
    {
        auto both = p;
        std::ostringstream production, shadow;
        both.ponLogOut = &production;
        both.ponCensus = true;
        both.ponCensusOut = &shadow;
        EvPlayer combined(both);
        const auto action = combined.onDiscard(v, 1, {31,false}, false);
        const auto& counters = combined.ponCensusCounters();
        check("combined census shares the production evaluation",
              action.type == ActType::Pon && counters.evalOk == 1 && counters.responses == 1 &&
              counters.executed == 0 &&
              counters.sensitivityAttempts == 1 && production.str() == shadow.str() &&
              parseLog(shadow.str()).at(0).at("diff") == row.at("diff"));
    }
    {
        // W and 1m are dangerous. Either could be cut for tenpai, but
        // the only discard safe against both riichi hands breaks 123s.
        View threatened = v;
        // Keep six tiles drawable so pon strictly beats passing.
        for (int s : {1, 2}) {
            threatened.riichi[s] = true;
            threatened.rivers[s].insert(threatened.rivers[s].begin(), {18, false});
            threatened.discardCounts[s][18] = 1;
        }
        EvPlayer cautious(p);
        const auto response = cautious.onDiscard(threatened, 1, {31,false}, false);
        const auto decision = parseLog(log.str()).back();
        check("possible tenpai differs from chosen discard",
              response.type == ActType::Pon && decision.at("ponTenpai") == true &&
              decision.at("discard") == 18 &&
              decision.at("chosenDiscardTenpai") == false);
        threatened.hand.erase(threatened.hand.begin(), threatened.hand.begin()+2);
        threatened.rivers[1].pop_back();
        threatened.melds[0].push_back({MeldKind::Pon, std::vector<PhysTile>(3, {31,false}), 1, 31});
        threatened.callsMade = 1;
        threatened.ponCalledType = 31;
        const auto action = cautious.onDraw(threatened);
        const auto& stats = cautious.ponCensusCounters();
        check("possible tenpai but executed discard breaks it", action.type == ActType::Discard &&
              action.tileType == 18 && stats.executed == 1 && stats.executedTenpai == 0);
    }
    v.hand.erase(v.hand.begin(), v.hand.begin()+2);
    v.rivers[1].clear();
    v.melds[0].push_back({MeldKind::Pon, std::vector<PhysTile>(3, {31,false}), 1, 31});
    v.callsMade = 1;
    v.ponCalledType = 31;
    auto discard = player.onDraw(v);
    check("confirmed pon uses stashed discard", discard.type == ActType::Discard &&
          discard.tileType == row["discard"] && c.executed == 1 && c.executedTenpai == 1);
    EvPlayer recompute(p);
    check("confirmed pon without stash recomputes tenpai",
          recompute.onDraw(v).tileType == discard.tileType &&
          recompute.ponCensusCounters().executed == 1 &&
          recompute.ponCensusCounters().executedTenpai == 1);
    v.honba = -1; // force invalid loss after the call
    // 11335p 112233s. Closed ranking cuts 1p. With White fixed,
    // cutting 3p instead leaves a 4p wait.
    setup(32, {9,9,11,11,13,18,18,19,19,20,20});
    EvPlayer fallback(p);
    const auto fallbackDiscard = fallback.onDraw(v);
    check("post pon EV failure still leaves open tenpai",
          fallbackDiscard.type == ActType::Discard && fallbackDiscard.tileType == 11 &&
          fallback.ponCensusCounters().executedTenpai == 1);
    v.honba = 0;
    setup(32, {32,32,32,9,10,11,18,19,20,29});
    v.ponCalledType = -1;
    v.riichi[1] = true;
    const auto second = respond(32);
    row = parseLog(log.str()).back();
    check("second pon under threat excludes kuikae", second != ActType::Daiminkan &&
          row["existingMelds"] == 1 && row["evalOk"] == true && row["discard"] != 32 &&
          row["threats"] == 1 && c.daiminkanOpportunities == 2);
    v.riichi[1] = false;
    v.hasDrawn = true;
    auto draw = [&](int t) {
        v.drawn = {t,false};
        v.hand.back() = v.drawn;
        return player.onDraw(v).type;
    };
    setup(32, {9,10,11,12,13,14,18,19,20,29,29});
    check("open tsumo", draw(29) == ActType::Tsumo);
    check("kakan counted only and open defense", draw(31) == ActType::Discard &&
          c.kakanOpportunities == 1 && player.defenseCounters().decisions == 1 &&
          player.defenseCounters().riichiScans == 0);
    check("open floating north", draw(30) == ActType::Nuki);
    setup(32, {9,10,11,12,13,14,18,19,30,30,0});
    check("open north head", draw(0) == ActType::Discard);
    setup(32, {0,8,9,12,15,18,21,24,27,28,29});
    check("open phase5 bypass", draw(29) == ActType::Discard &&
          player.defenseCounters().bypassHighShanten == 1);
    v.hasDrawn = false;
    v.drawable = 1;
    setup(32, {32,32,0,8,9,12,15,18,21,24});
    // Both opponents have discarded 1m. The safe discard costs zero
    // and neither branch can win at T=1.
    for (int s : {1, 2}) {
        v.rivers[s].insert(v.rivers[s].begin(), {0, false});
        v.discardCounts[s][0] = 1;
    }
    const auto far = respond(32);
    row = parseLog(log.str()).back();
    check("far yakuhai compared, no gain passes", far == ActType::Pass &&
          row["filterReason"] == "yakuhai" && row["evalOk"] == true && row["diff"] == 0 &&
          row.at("wouldPon") == false && row.at("ponResponse") == false);
    v.melds[0].push_back({MeldKind::Pon, std::vector<PhysTile>(3, {32,false}), 1, 32});
    setup(33, {33,33,9,10,11,0,8});
    respond(33);
    row = parseLog(log.str()).back();
    check("third pon evaluated", row["existingMelds"] == 2 && row["evalOk"] == true);

}

static void testPonCensus() {
    View v;
    v.drawable = 6;
    v.scores.fill(35000);
    auto setup = [&](int t, std::initializer_list<int> tiles) {
        v.hand.clear();
        for (int x : tiles) v.hand.push_back({x, false});
        v.rivers[1] = {{t, false}};
        v.discardCounts[1] = {};
        v.discardCounts[1][t] = 1;
    };
    setup(31, {31,31,9,10,11,12,13,14,18,19,20,29,0});
    std::ostringstream out;
    auto p = evSimProfile();
    p.ponCensusOut = &out;
    EvPlayer off(p);
    check("pon census off", off.onDiscard(v, 1, {31,false}, false).type == ActType::Pass &&
          off.ponCensusCounters().opportunities == 0 && out.str().empty());
    p.ponCensus = true;
    EvPlayer on(p);
    auto act = on.onDiscard(v, 1, {31,false}, false);
    auto rows = parseLog(out.str());
    const auto& c = on.ponCensusCounters();
    check("pon census pass", act.type == ActType::Pass && rows.size() == 1 &&
          c.opportunities == 1 && c.filterPass == 1 && c.evalOk == 1 &&
          c.responses == 0 && c.executed == 0 && rows[0].at("ponResponse") == false &&
          rows[0]["ponTenpai"] == true && rows[0]["T"] == 2 && rows[0]["diff_T1"].is_number());
    const auto& row = rows.at(0);
    auto value = [&](const char* key) { return row.at(key).get<double>(); };
    check("pon census values", value("V_pon") == value("A") - value("L") &&
          value("diff") == value("V_pon") - value("V_pass") &&
          value("diff_T1") == value("V_pon_T1") - value("V_pass") &&
          !row.contains("V_pass_T1") && c.sensitivityAttempts == 1);
    // Only the last white and three each of W and 1m reach tenpai.
    check("pon census one-shanten reach", row.at("shantenBefore") == 1 &&
          value("riichi1A") > 0 && value("riichi1Prob") == 7.0 / 94 &&
          value("riichi1CondA") == value("riichi1A") / value("riichi1Prob"));
    {
        View boundary = v;
        boundary.ownDraws = 6;
        boundary.drawable = 9; // T=3 leaves two rounds, so the first discount matters.
        std::ostringstream log;
        auto profile = p;
        profile.ponCensusOut = &log;
        profile.params.gammaLateFromTurn = 7;
        EvPlayer probe(profile);
        probe.onDiscard(boundary, 1, {31,false}, false);
        const auto sample = parseLog(log.str()).at(0);
        const double actual = sample.at("riichi1A").get<double>();
        auto expected = [&](int junme) {
            auto reachA = [&](int draw, int discard) {
                Counts closed = countsOf(boundary.hand), visible{};
                ++closed[draw];
                --closed[discard];
                ++visible[31]; // Opponent's white.
                ++visible[discard];
                sanma::EvContext ctx;
                ctx.seatWind = boundary.seatWind();
                ctx.roundWind = boundary.roundWind;
                ctx.riichi = true;
                ctx.junme = junme;
                ++ctx.ownDiscards[discard];
                return sanma::evaluateHand(closed, visible, ctx, profile.params, 2).ev;
            };
            // Pair either singleton, or complete white and choose the better tanki.
            return (3 * reachA(0, 29) + 3 * reachA(29, 0) +
                    std::max(reachA(31, 0), reachA(31, 29))) / 94.0;
        };
        check("pon census riichi discount after draw 6->7", sample.at("T") == 3 &&
              std::abs(actual - expected(7)) < 1e-9 && std::abs(actual - expected(6)) > 1e-9);
    }
    auto broken = p;
    std::ostringstream aux;
    broken.ponCensusOut = &aux;
    broken.params.ippatsuProb = std::numeric_limits<double>::quiet_NaN();
    EvPlayer shadow(broken);
    shadow.onDiscard(v, 1, {31,false}, false);
    const auto failed = parseLog(aux.str()).at(0);
    const auto& counters = shadow.ponCensusCounters();
    check("pon census isolated riichi failure", failed.at("riichiFailure").is_string() &&
          failed.at("evalOk") == true && failed.at("wouldPon") == row.at("wouldPon") &&
          failed.at("diff") == row.at("diff") && failed.at("nextL").is_number() &&
          failed.at("diff_T1") == row.at("diff_T1") && counters.evalOk == 1 &&
          counters.evalFail == 0 && counters.wouldPon == c.wouldPon);
    setup(13, {13,13,13,0,8,9,17,18,26,27,28,29,31});
    v.hand[0].red = true;
    act = on.onDiscard(v, 1, {13,false}, false);
    rows = parseLog(out.str());
    check("pon census far", act.type == ActType::Pass && rows.size() == 2 &&
          c.opportunities == 2 && c.filterPass == 1 && rows[1]["filterPass"] == false &&
          rows[1]["V_pon"].is_null() && rows[1]["V_pass"].is_null() &&
          rows[1]["nextL"].is_number() && rows[1]["nextLFailure"].is_null() &&
          rows[1]["consumeRedCandidates"] == json::array({0,1}));
    setup(31, {31,31,9,10,11,12,13,14,18,19,20,29,29});
    check("pon census ron priority", on.onDiscard(v, 1, {31,false}, false).type == ActType::Ron &&
          c.opportunities == 2 && parseLog(out.str()).size() == 2);
    setup(31, {31,31,9,10,11,12,13,14,18,19,20,29,0});
    v.honba = -1;
    act = on.onDiscard(v, 1, {31,false}, false);
    rows = parseLog(out.str());
    check("pon census invalid loss", act.type == ActType::Pass && c.evalFail == 1 &&
          c.filterPass == c.evalOk + c.evalFail && rows.size() == 3 &&
          rows[2].at("wouldPon").is_null() && rows[2]["failure"].is_string() &&
          rows[2]["V_pon"].is_null());
}

int main() {
    // SIM_TEST_ONLY=D (etc.) runs a single scenario group; a
    // diagnostic aid, unset in normal `make test` runs.
    const char* only = std::getenv("SIM_TEST_ONLY");
    auto want = [&](const char* tag) {
        return !only || std::string(only) == tag;
    };
    if (want("B2")) testPao();
    if (want("P5")) testPhase5();
    if (want("D17")) {
        check("positive dan pt ceiling", danPtCorrection(64600) == 30 &&
              danPtCorrection(36000) == 1 && danPtCorrection(35100) == 1);
        check("nonpositive dan pt ceiling", danPtCorrection(35000) == 0 &&
              danPtCorrection(34900) == 0 && danPtCorrection(34100) == 0 &&
              danPtCorrection(34000) == -1 && danPtCorrection(22400) == -12);
        check("dan pt includes place once", danPtForPlace(1, 64600) == 205 &&
              danPtForPlace(2, 34900) == 0 && danPtForPlace(3, 22400) == -217);
    }
    if (want("WallModel")) testWallModel();
    if (want("A")) {
        testKanDoraTiming();
        testKanSequences();
    }
    if (want("B")) testNagashiMangan();
    if (want("C")) {
        testWestSuddenDeath();
        testWestThreeRepeat();
    }
    if (want("D")) testSituationalWins();
    if (want("E")) testKuikae();
    if (want("F")) {
        testKakanChankanFeederFuriten();
        testAnkanKokushiOnly();
    }
    if (want("G")) {
        testSuukaikanRonPriority();
        testSuukaikanAbortPriority();
        testSinglePlayerFourKans();
    }
    if (want("H")) testWestBoundary40000();
    if (want("I")) testNukiRiichiGate();
    if (want("J")) {
        testNukiOwnIppatsuCancel();
        testNukiRonIppatsuCounts();
        testNukiClearsOthersIppatsu();
    }
    if (want("K")) testHonbaPlainDrawVsNagashi();
    if (want("L")) testHaiteiRonOnly();
    if (want("M")) {
        testRinshanAtWallEnd();
        testHouteiAfterRinshan();
    }
    if (want("N")) {
        testDoubleRonKyotaku();
        testLeftoverPoolAtEnd();
    }
    if (want("O")) {
        testNukiMenzenTsumo();
        testRiichiNukiWaitPreserved();
        testRiichiNukiDrawnOnly();
        testRiichiNukiDrawnConsumed();
    }
    if (want("P")) testNukiPolicyGuard();
    if (want("Q")) {
        testExhaustiveNorthTanki();
        {
            MeldState pon;
            pon.kind = MeldKind::Pon;
            pon.tiles.assign(3, {9, false});
            const auto dead = sanma::countsFromTiles({"1p","4p","5p","6p","7p","8p","9p","1s","2s","3s"});
            const auto live = sanma::countsFromTiles({"1p","2p","3p","4p","7p","8p","9p","1s","2s","3s"});
            check("exhaustive: no fifth 1p after pon", !isTenpaiShape(dead, {pon}, 0));
            check("exhaustive: 4p remains after pon", isTenpaiShape(live, {pon}, 0));
        }
        testPassFuritenYakuless();
        testPassFuritenGenuineTemp();
        testPassFuritenRiichiPermanent();
    }
    if (want("R")) testRiichiAnkanWaitPreserved();
    if (want("S")) testTurnsAheadConversion();
    if (want("T")) testPonWindowKanNukiRejected();
    if (want("U")) {
        testNukiWindowPassFuriten();
        testKanWindowPassFuriten();
    }
    if (want("V")) testSituationalRon();
    if (want("W")) testKokushiScreenAndKyushu();
    if (want("X")) {
        testPublicInfoParity();
        testDeclarationDiscardRon();
    }
    if (want("Y")) testSituationalNukiStacking();
    if (want("Z")) testDefenseWiring();
    if (want("AB")) testPonCensus();
    if (want("AC")) testPonPolicy();
    if (want("AD")) {
        testOpenPon(1, false);
        testOpenPon(2, false);
        testOpenPon(2, true);
    }
    if (want("AE")) testPonWalls();
    if (want("AA")) {
        testRiichiDepositRonVoided();
        testRiichiDepositAcceptedOnPass();
        testRiichiDepositDoubleRonVoided();
        testAllLastDealerTopStop();
    }
    std::printf("test_sim_engine: %d passed, %d failed\n", g_pass, g_fail);
    if (g_pass == 0 && g_fail == 0)
        std::fprintf(stderr, "test_sim_engine: no tests selected (SIM_TEST_ONLY=%s)\n",
                     only ? only : "(unset)");
    return g_fail || g_pass == 0 ? 1 : 0;
}
