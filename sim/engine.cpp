#include "engine.h"

#include <algorithm>
#include <random>

#include <nlohmann/json.hpp>

#include "ev.h"
#include "legal.h"
#include "pao.h"
#include "wall.h"
#include "score.h"
#include "shanten.h"

namespace sim {

std::array<int, 3> KyokuOutcome::nagashiDeltas(int dealer) const {
    std::array<int, 3> d{};
    for (int w = 0; w < 3; ++w) {
        if (!nagashiWinners[w]) continue;
        const sanma::Payments pay =
            sanma::paymentsFor(5, 30, w == dealer, /*tsumo=*/true, 0);
        for (int q = 0; q < 3; ++q) {
            if (q == w) continue;
            const int share = (w == dealer || q == dealer)
                                  ? pay.tsumoFromDealer
                                  : pay.tsumoFromNonDealer;
            d[q] -= share;
            d[w] += share;
        }
    }
    return d;
}

namespace {

using nlohmann::json;
using namespace sanma;

uint64_t splitmix64(uint64_t x) {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

bool isTermOrHonor(int t) { return t >= 27 || t % 9 == 0 || t % 9 == 8; }

enum class Sit { None, Rinshan, Haitei, Houtei, Chankan };

struct WinEval {
    bool win = false;
    int han = 0;
    int fu = 0;
    Payments pay{};
    ScoreResult sr{};
    bool situationalOnly = false; // scoreHand found no yaku; situational saved it
};

struct PState {
    Pao pao;
    std::vector<PhysTile> hand;
    std::vector<MeldState> melds;
    std::vector<PhysTile> river; // unclaimed discards
    Counts discardCounts{};
    std::vector<PhysTile> nukiTiles;
    bool riichi = false;
    bool dblRiichi = false;
    bool ippatsuOpen = false;
    // Tile type of the pon this player just made; the immediate
    // post-pon discard must not be this type (kuikae). Cleared by
    // that discard (or by any kan/nuki the engine lets follow).
    int ponCalledType = -1;
    MissedTiles missed;
    bool riichiFuriten = false;
    // Defense D1 phase 1 public information (engine/defense.h):
    // the declaration discard (tile type + own discard ordinal,
    // -1 until riichi) and the tile types this player has passed
    // since their riichi acceptance (recorded at dahai windows
    // only; kan / nuki windows are deferred, plan phase 1).
    int riichiDeclTile = -1;
    int riichiDeclOrdinal = -1;
    std::array<bool, kTileTypes> passedAfterRiichi{};
    int liveDraws = 0;
    int allDraws = 0;
    int dahaiCount = 0;
    int nuki() const { return static_cast<int>(nukiTiles.size()); }
    bool hasMelds() const { return !melds.empty(); }
    bool menzen() const {
        for (const auto& m : melds)
            if (m.kind == MeldKind::Pon || m.kind == MeldKind::Daiminkan ||
                m.kind == MeldKind::Kakan)
                return false;
        return true;
    }
};

struct Game {
    std::array<Player*, 3> players{};
    EngineOptions opt;
    mutable long violations = 0;
    long fallbacks = 0;

    // Hanchan-level state.
    std::array<int, 3> scores{35000, 35000, 35000};
    int honba = 0;
    int pool = 0; // riichi sticks

    // Kyoku-level state.
    int dealer = 0;
    int roundWindIdx = 0; // 0=E, 1=S, 2=W
    WallModel wall;
    std::vector<WallModel::Pair> revealed, pending;
    std::array<PState, 3> st;
    int callsMade = 0;
    int totalKans = 0;
    std::array<int, 3> kansBy{};
    bool suukaikanPending = false;
    // A riichi declaration whose discard is still inside its ron
    // window (GPT audit P1-01, 2026-12-10): in Majsoul the riichi
    // is established only once the declaration discard passes
    // un-ronned, so the deposit, the riichi flag and the
    // reach_accepted event are all deferred to handleResponses.
    // If the discard is ronned the riichi never stands and no
    // deposit is taken. Set at the declaration, always resolved
    // (accepted or dropped) inside the same handleResponses call.
    int pendingRiichiSeat = -1;
    bool pendingDblRiichi = false;
    std::array<int, 3> kyokuStartScores{};
    KyokuOutcome out;

    // ---- wall ----
    int drawable() const { return wall.drawable(); }
    std::vector<int> indicatorTypes() const {
        std::vector<int> v;
        for (auto pair : revealed) v.push_back(pair.omote);
        return v;
    }
    std::vector<int> uraTypes() const {
        std::vector<int> v;
        for (auto pair : revealed) v.push_back(pair.ura);
        return v;
    }

    // ---- logging ----
    void logEvent(const json& e) {
        if (opt.log) *opt.log << e.dump() << "\n";
    }
    static json tileArr(const std::vector<PhysTile>& ts) {
        json a = json::array();
        for (const auto& t : ts) a.push_back(mjaiName(t));
        return a;
    }

    // ---- invariants ----
    void violate(const std::string& msg) const {
        ++violations;
        if (opt.onViolation && violations <= 20) opt.onViolation(msg);
    }
    void checkInvariants(const char* where, bool beforeKanDraw = false,
                         bool beforeNukiDraw = false) {
        if (!opt.validate) return;
        // Per-type tile conservation over every location.
        Counts tot{};
        tot.fill(0);
        int redP = 0, redS = 0;
        auto eat = [&](const PhysTile& t) {
            tot[t.type]++;
            if (t.red && t.type == 13) ++redP;
            if (t.red && t.type == 22) ++redS;
        };
        for (int p = 0; p < 3; ++p) {
            for (const auto& t : st[p].hand) eat(t);
            for (const auto& m : st[p].melds)
                for (const auto& t : m.tiles) eat(t);
            for (const auto& t : st[p].river) eat(t);
            for (const auto& t : st[p].nukiTiles) eat(t);
            // Structural hand size: concealed + 3 per meld (a kan
            // counts 3 structurally). Nukied Norths are NOT added:
            // each nuki is compensated by its replacement draw.
            const int held = static_cast<int>(st[p].hand.size()) +
                             3 * static_cast<int>(st[p].melds.size());
            if (held != 13 && held != 14)
                violate(std::string(where) + ": seat " + std::to_string(p) +
                        " holds " + std::to_string(held) + " tiles");
        }
        const int draws = st[0].allDraws + st[1].allDraws + st[2].allDraws;
        // At declaration the meld/North is installed, but replacement and
        // indicator assignment have not yet consumed a wall slot.
        const int assigned = totalKans - beforeKanDraw;
        const int replacements = assigned + st[0].nuki() + st[1].nuki() +
                                 st[2].nuki() - beforeNukiDraw;
        if (drawable() != 54 - draws || drawable() < 0 ||
            wall.dead + 15 != 108 - replacements ||
            wall.tiles.size() != 108 || wall.leftmost != 4 + replacements - 2 * assigned)
            violate(std::string(where) + ": wall size or indicator position");
        for (int i = wall.front; i < 108 - replacements; ++i) eat(wall.tiles.at(i));
        for (int t = 0; t < kTileTypes; ++t) {
            // Sanma wall: manzu middles (2m-8m) do not exist at all.
            const int expected = (t >= 1 && t <= 7) ? 0 : 4;
            if (tot[t] != expected)
                violate(std::string(where) + ": tile type " +
                        std::to_string(t) + " count " +
                        std::to_string(tot[t]));
        }
        if (redP != 1 || redS != 1)
            violate(std::string(where) + ": red five counts off");
        long sum = pool * 1000L;
        for (int s : scores) {
            sum += s;
            if (s % 100 != 0)
                violate(std::string(where) + ": score not a multiple of 100");
        }
        if (sum != 105000)
            violate(std::string(where) + ": score sum " +
                    std::to_string(sum) + " != 105000");
        if (totalKans > 4 || revealed.empty() || pending.size() + revealed.size() !=
                static_cast<size_t>(1 + assigned))
            violate(std::string(where) + ": kan indicator counts");
        // Riichi state sanity: an open meld (pon / daiminkan /
        // kakan) can never coexist with riichi -- those calls are
        // barred under riichi, and riichi requires menzen.
        // Nukidora is NOT an opening call: for menzen it is
        // exactly an ankan (user-confirmed 2026-12-07), so riichi
        // may be declared after any number of nukis, and a nuki
        // after riichi is constrained by the drawn-North-only
        // legality check (legalDrawAction), not by state sanity.
        // Double riichi implies riichi. (An ankan-only hand is
        // still menzen and may riichi. The naive global form --
        // dblRiichi set while callsMade > 0 -- is NOT an
        // invariant: another player's later call raises callsMade
        // after a legitimate double riichi declaration.)
        for (int p = 0; p < 3; ++p) {
            if (!st[p].menzen() && st[p].riichi)
                violate(std::string(where) + ": seat " +
                        std::to_string(p) + " riichi with an open meld");
            if (st[p].dblRiichi && !st[p].riichi)
                violate(std::string(where) + ": seat " +
                        std::to_string(p) + " dblRiichi without riichi");
        }
    }

    // After a call / nuki resolves, every ippatsu window at the table
    // must be closed (calls and nuki cancel ippatsu for everyone).
    // Checked at the resolution sites, not in checkInvariants: a
    // window legitimately stays open across other players' turns.
    void checkIppatsuCleared(const char* where) {
        if (!opt.validate) return;
        for (int p = 0; p < 3; ++p)
            if (st[p].ippatsuOpen)
                violate(std::string(where) +
                        ": ippatsu window survived a call/nuki (seat " +
                        std::to_string(p) + ")");
    }

    // ---- views ----
    View buildView(int self, bool hasDrawn, PhysTile drawn,
                   bool fromRinshan) const {
        View v;
        v.self = self;
        v.dealer = dealer;
        v.roundWind = 27 + roundWindIdx;
        v.honba = honba;
        v.pool = pool;
        v.scores = scores;
        v.hand = st[self].hand;
        for (int p = 0; p < 3; ++p) {
            v.melds[p] = st[p].melds;
            v.rivers[p] = st[p].river;
            v.discardCounts[p] = st[p].discardCounts;
            v.nuki[p] = st[p].nuki();
            v.riichi[p] = st[p].riichi;
            v.dblRiichi[p] = st[p].dblRiichi;
            v.riichiDeclTile[p] = st[p].riichiDeclTile;
            v.riichiDeclOrdinal[p] = st[p].riichiDeclOrdinal;
            v.passedAfterRiichi[p] = st[p].passedAfterRiichi;
            v.draws[p] = st[p].allDraws;
        }
        v.doraIndicators = indicatorTypes();
        v.drawable = drawable();
        v.hasDrawn = hasDrawn;
        v.drawn = drawn;
        v.drawnFromRinshan = fromRinshan;
        v.ownDraws = st[self].allDraws;
        v.liveDraws = st[self].liveDraws;
        v.callsMade = callsMade;
        v.ponCalledType = st[self].ponCalledType;
        v.selfTempFuriten = st[self].missed.any();
        v.selfRiichiFuriten = st[self].riichiFuriten;
        return v;
    }

    // ---- win evaluation (authoritative) ----
    // `full` already includes the meld tiles (fullCounts), so dora
    // are counted from `full` alone. (Counting the melds again on top
    // double-counted open-hand dora -- audit 2026-12-07, point 7.)
    int countDoraAll(const Counts& full, int p, int redFives) const {
        int n = 0;
        auto countFor = [&](const std::vector<int>& inds) {
            for (int ind : inds) {
                n += full[doraFromIndicator(ind)];
                // Nukied Norths also scan as indicator dora when
                // an indicator points at North (a West indicator),
                // on top of the flat nukidora bonus below -- the
                // same stacking as scoreHand's countDora (audit
                // gap G4). This fallback serves situational-only
                // wins, which scoreHand rejects; without the term
                // a child houtei-only ron at 30 fu with 2 nukied
                // Norths and a West indicator paid 3 han / 3900
                // instead of 5 han / 8000 (Codex verification of
                // cf69e11, must-fix 2).
                if (doraFromIndicator(ind) == kNorth)
                    n += st[p].nuki();
            }
        };
        countFor(indicatorTypes());
        if (st[p].riichi) countFor(uraTypes());
        return n + redFives + st[p].nuki();
    }

    // Evaluate a win for player p on `winTile`. For tsumo the tile is
    // already in p's hand; for ron it is not. `sit` adds the
    // situational yaku (rinshan / haitei / houtei / chankan) that
    // engine/score.cpp cannot express: +1 han on top of scoreHand's
    // best interpretation, or a bare win when it is the only yaku
    // (fu then comes from fuForCompleteHand, the score module's
    // yaku-free decomposition fu).
    WinEval evalWin(int p, PhysTile winTile, bool tsumo, Sit sit,
                    bool ippatsu) const {
        WinEval we;
        const PState& s = st[p];
        Counts closed = countsOf(s.hand);
        if (tsumo) closed[winTile.type]--;
        int redFives = redsOf(s.hand) + redsOfMelds(s.melds);
        if (!tsumo && winTile.red) redFives += 1;
        ScoreContext ctx;
        ctx.seatWind = seatWindOf(p, dealer);
        ctx.roundWind = 27 + roundWindIdx;
        ctx.tsumo = tsumo;
        ctx.riichi = s.riichi ? (s.dblRiichi ? 2 : 1) : 0;
        ctx.ippatsu = ippatsu;
        if (tsumo && s.liveDraws == 1 && callsMade == 0) {
            ctx.tenhou = (p == dealer);
            ctx.chiihou = (p != dealer);
        }
        ctx.doraIndicators = indicatorTypes();
        ctx.uraIndicators = uraTypes();
        ctx.nukidora = s.nuki();
        ctx.redFives = redFives;
        const std::vector<Meld> melds = toScoreMelds(s.melds);
        ScoreResult sr = scoreHand(closed, melds, winTile.type, ctx);
        const bool dealerWin = (p == dealer);
        if (sr.win) {
            we.win = true;
            we.sr = sr;
            we.han = sr.han;
            we.fu = sr.fu;
            we.pay = paymentsFor(sr.han, sr.fu, dealerWin, tsumo, sr.yakuman);
            if (sit != Sit::None && sr.yakuman == 0) {
                we.han = sr.han + 1;
                we.pay = paymentsFor(we.han, sr.fu, dealerWin, tsumo, 0);
            }
            return we;
        }
        if (sit != Sit::None) {
            // Completeness with the melds FIXED: fuForCompleteHand
            // enumerates decompositions against the fixed meld groups
            // and returns 0 for a non-complete hand. A shanten test on
            // meld-merged counts would let a pon/kan meld split on
            // paper (pair + sequence piece) and pay phantom wins.
            const int fu =
                fuForCompleteHand(closed, melds, winTile.type, ctx);
            if (fu > 0) {
                Counts full = fullCounts(s.hand, s.melds);
                if (!tsumo) full[winTile.type]++;
                we.win = true;
                we.situationalOnly = true;
                we.han = 1 + countDoraAll(full, p, redFives);
                we.fu = fu;
                we.pay = paymentsFor(we.han, we.fu, dealerWin, tsumo, 0);
            }
        }
        return we;
    }

    Sit drawSituational(bool fromRinshan) const {
        if (fromRinshan) return Sit::Rinshan;
        if (drawable() == 0) return Sit::Haitei;
        return Sit::None;
    }

    // ---- legality ----
    // Delegate action acceptance to the shared rules API.
    LegalState legalStateFor(int p, bool hasDrawn, PhysTile drawn,
                             bool fromRinshan) const {
        const PState& s = st[p];
        LegalState state;
        state.hand = countsOf(s.hand);
        state.melds = toScoreMelds(s.melds);
        state.kansBy = kansBy;
        state.seatWind = seatWindOf(p, dealer);
        state.roundWind = 27 + roundWindIdx;
        state.riichi = s.riichi;
        state.dblRiichi = s.dblRiichi;
        state.score = scores[p];
        state.drawable = drawable();
        state.ownDiscardCounts = s.discardCounts;
        state.tempFuriten = s.missed.any();
        state.riichiFuriten = s.riichiFuriten;
        state.doraIndicators = indicatorTypes();
        state.nukidora = s.nuki();
        state.redFives = redsOf(s.hand) + redsOfMelds(s.melds);
        state.hasDrawn = hasDrawn;
        state.drawnType = drawn.type;
        state.drawnRed = drawn.red;
        state.drawnFromRinshan = fromRinshan;
        state.liveDraws = s.liveDraws;
        state.callsMade = callsMade;
        state.ponCalledType = s.ponCalledType;
        state.isDealer = (p == dealer);
        return state;
    }

    static LegalAction toLegalAction(const Action& a) {
        switch (a.type) {
            case ActType::Discard:    return {LegalActionKind::Discard, a.tileType, a.discardRed};
            case ActType::Riichi:     return {LegalActionKind::Riichi, a.tileType, a.discardRed};
            case ActType::Ankan:      return {LegalActionKind::Ankan, a.tileType};
            case ActType::Kakan:      return {LegalActionKind::Kakan, a.tileType};
            case ActType::Tsumo:      return {LegalActionKind::Tsumo};
            case ActType::Ron:        return {LegalActionKind::Ron};
            case ActType::Pon:        return {LegalActionKind::Pon};
            case ActType::Daiminkan:  return {LegalActionKind::Daiminkan};
            case ActType::Nuki:       return {LegalActionKind::Nuki};
            case ActType::Kyushu:     return {LegalActionKind::Kyushu};
            case ActType::None:
            case ActType::Pass:       return {LegalActionKind::Pass};
        }
        return {LegalActionKind::Pass};
    }

    void validateWinLegal(int p, LegalState state, const WindowContext& window,
                          PhysTile tile, Sit sit, LegalActionKind kind) const {
        // Compare win eligibility independently of furiten, which evalWin
        // does not check. Ippatsu and ura affect scoring only.
        // Shape pre-check: neither side can win on an incomplete shape,
        // so the expensive double scoring only runs on completions
        // (this is called for every ron window in validate mode).
        {
            Counts full = state.hand;
            if (kind != LegalActionKind::Tsumo) ++full[tile.type];
            const int meldSets = static_cast<int>(state.melds.size());
            const int sh = meldSets == 0
                               ? shanten(full)
                               : shantenStandardFor(full, 4 - meldSets);
            if (sh != -1) return;
        }
        state.ownDiscardCounts.fill(0);
        state.tempFuriten = false;
        state.riichiFuriten = false;
        const bool tsumo = kind == LegalActionKind::Tsumo;
        const bool win = (!tsumo || state.hasDrawn) &&
                         evalWin(p, tile, tsumo, sit, st[p].ippatsuOpen).win;
        if (isLegal(state, window, {kind}) != win) {
            violate("win legality disagrees with evalWin for seat " +
                    std::to_string(p) + ", window " +
                    std::to_string(static_cast<int>(window.window)) +
                    ", tile " + std::to_string(tile.type));
        }
    }

    bool legalDrawAction(int p, const Action& a, bool hasDrawn,
                         PhysTile drawn, bool fromRinshan) const {
        const LegalState state = legalStateFor(p, hasDrawn, drawn, fromRinshan);
        const WindowContext window{DecisionWindow::Draw};
        if (opt.validate && a.type == ActType::Tsumo)
            validateWinLegal(p, state, window, drawn, drawSituational(fromRinshan),
                             LegalActionKind::Tsumo);
        return isLegal(state, window, toLegalAction(a));
    }

    // Use the response window explicitly since nuki ron has no houtei,
    // even when no live tiles remain.
    bool legalRon(int p, PhysTile tile, DecisionWindow window) const {
        const LegalState state = legalStateFor(p, false, {-1, false}, false);
        const WindowContext context{window, tile.type, tile.red};
        if (opt.validate) {
            const Sit sit = (window == DecisionWindow::DiscardResponse && drawable() == 0)
                                ? Sit::Houtei : Sit::None;
            validateWinLegal(p, state, context, tile, sit, LegalActionKind::Ron);
        }
        return isLegal(state, context, {LegalActionKind::Ron});
    }

    bool legalPon(int p, PhysTile tile) const {
        return isLegal(legalStateFor(p, false, {-1, false}, false),
                       {DecisionWindow::DiscardResponse, tile.type, tile.red},
                       {LegalActionKind::Pon});
    }

    bool legalDaiminkan(int p, PhysTile tile) const {
        return isLegal(legalStateFor(p, false, {-1, false}, false),
                       {DecisionWindow::DiscardResponse, tile.type, tile.red},
                       {LegalActionKind::Daiminkan});
    }

    // ---- tile manipulation ----
    // Remove one tile of `type` from p's hand; prefer the copy whose
    // red flag matches `wantRed` (fall back to any copy).
    PhysTile takeFromHand(int p, int type, bool wantRed) {
        auto& h = st[p].hand;
        int fallback = -1;
        for (int i = 0; i < static_cast<int>(h.size()); ++i) {
            if (h[i].type != type) continue;
            if (h[i].red == wantRed) {
                PhysTile t = h[i];
                h.erase(h.begin() + i);
                return t;
            }
            fallback = i;
        }
        PhysTile t = h[fallback];
        h.erase(h.begin() + fallback);
        return t;
    }

    void flipDora(WallModel::Pair pair) {
        revealed.push_back(pair);
        logEvent({{"type", "dora"}, {"pai", tileName(pair.omote)}});
    }

    PhysTile kanDraw(bool ankan) {
        PhysTile tile = wall.replace();
        auto pair = wall.assignKan();
        // U07 暫定: 暗槓だけ即公開。先行する後めくり分は打牌まで保留。
        if (!pending.empty()) ++out.u07;
        if (ankan) flipDora(pair);
        else pending.push_back(pair);
        return tile;
    }

    void clearAllIppatsu() {
        for (int p = 0; p < 3; ++p) st[p].ippatsuOpen = false;
    }

    json scoresJson() const {
        return json::array({scores[0], scores[1], scores[2]});
    }

    // ---- win resolution ----
    void finishKyokuDelta() {
        for (int p = 0; p < 3; ++p)
            out.delta[p] = scores[p] - kyokuStartScores[p];
    }

    std::array<int, 3> settleHora(int winner, int target, const WinEval& we,
                                  int honbaPoints) {
        const Pao& pao = st[winner].pao;
        const int covered = paoMultiplier(pao.kind, we.sr);
        const auto d = horaDeltas(winner, dealer, target, we.pay, we.sr.yakuman,
                                  covered, pao.seat, honbaPoints);
        for (int q = 0; q < 3; ++q) scores[q] += d[q];
        if (covered) ++out.paoSettlements;
        return d;
    }

    bool resolveTsumo(int p, PhysTile drawn, bool fromRinshan) {
        const WinEval we =
            evalWin(p, drawn, true, drawSituational(fromRinshan),
                    st[p].ippatsuOpen);
        if (!we.win) return false;
        settleHora(p, p, we, 200 * honba);
        scores[p] += 1000 * pool;
        pool = 0;
        out.wins[p]++;
        out.winHandPoints[p] += we.pay.total;
        out.dealerRepeat = (p == dealer);
        json d = json::array({0, 0, 0});
        for (int q = 0; q < 3; ++q) d[q] = scores[q] - kyokuStartScores[q];
        logEvent({{"type", "hora"},
                  {"actor", p},
                  {"target", p},
                  {"pai", mjaiName(drawn)},
                  {"deltas", d},
                  {"scores", scoresJson()}});
        checkInvariants("hora tsumo");
        finishKyokuDelta();
        return true;
    }

    // Resolve a ron by one or two winners on `tile` from `discarder`
    // (for nuki ron, the discarder is the player who nukied).
    bool resolveRon(const std::vector<int>& winners, int discarder,
                    PhysTile tile, Sit sit) {
        if (winners.empty()) return false;
        // §7: visit in seat order so only the nearest confirmed ron
        // receives both honba and the pool, even if a candidate fails.
        int nearest = -1;
        bool dealerWon = false;
        for (int k = 1; k <= 2; ++k) {
            const int w = (discarder + k) % 3;
            if (std::find(winners.begin(), winners.end(), w) == winners.end())
                continue;
            const WinEval we = evalWin(w, tile, false, sit, st[w].ippatsuOpen);
            if (!we.win) continue;
            if (nearest < 0) nearest = w;
            const auto d = settleHora(w, discarder, we, w == nearest ? 200 * honba : 0);
            out.wins[w]++;
            out.winHandPoints[w] += we.pay.total;
            if (w == dealer) dealerWon = true;
            logEvent({{"type", "hora"},
                      {"actor", w},
                      {"target", discarder},
                      {"pai", mjaiName(tile)},
                      {"deltas", d}});
        }
        if (nearest < 0) return false;
        scores[nearest] += 1000 * pool;
        pool = 0;
        out.dealIn[discarder] = 1;
        out.dealerRepeat = dealerWon;
        logEvent({{"type", "hora_scores"}, {"scores", scoresJson()}});
        checkInvariants("hora ron");
        finishKyokuDelta();
        return true;
    }

    void resolveExhaustive() {
        for (int p = 0; p < 3; ++p) {
            const Counts closed = countsOf(st[p].hand);
            // §4: accepted riichi counts even if nuki exhausted the wait.
            out.tenpai[p] = st[p].riichi ||
                isTenpaiShape(closed, st[p].melds, st[p].nukiTiles.size());
        }
        // Nagashi mangan: a player whose discards are ALL terminals /
        // honors and NONE of which was called (pon/daiminkan/nuki-ron
        // target) wins a mangan paid like a tsumo, regardless of
        // tenpai (a riichi player's discards are their own choices,
        // so riichi does not disqualify -- composition rule only).
        // `river` holds exactly the unclaimed discards, so
        // river.size() == dahaiCount proves no discard was called.
        // §8: net all tsumo mangan payments, without honba or
        // noten penalties. Riichi sticks remain in the pool.
        std::vector<int> winners;
        for (int k = 0; k < 3; ++k) {
            const int p = (dealer + k) % 3;
            const PState& s = st[p];
            if (s.dahaiCount == 0) continue;
            if (static_cast<int>(s.river.size()) != s.dahaiCount) continue;
            bool allTerm = true;
            for (int t = 0; t < kTileTypes; ++t)
                if (s.discardCounts[t] > 0 && !isTermOrHonor(t)) {
                    allTerm = false;
                    break;
                }
            if (allTerm) {
                winners.push_back(p);
                out.nagashiWinners[p] = true;
            }
        }
        if (!winners.empty()) {
            out.nagashi = winners.front();
            out.nagashiSettled = true;
            const auto d = out.nagashiDeltas(dealer);
            for (int p = 0; p < 3; ++p) scores[p] += d[p];
            // Renchan is decided by the dealer's tenpai only: nagashi
            // is not a dealer win.
            out.dealerRepeat = out.tenpai[dealer];
            logEvent({{"type", "ryukyoku"},
                      {"reason", "nagashi mangan"},
                      {"nagashi", out.nagashi},
                      {"nagashi_winners", winners},
                      {"tenpai", json::array({out.tenpai[0], out.tenpai[1],
                                              out.tenpai[2]})},
                      {"deltas", json::array({d[0], d[1], d[2]})},
                      {"scores", scoresJson()}});
            checkInvariants("ryukyoku nagashi");
            finishKyokuDelta();
            return;
        }
        out.ryukyoku = true; // plain exhaustive draw (no nagashi)
        const int nTenpai = out.tenpai[0] + out.tenpai[1] + out.tenpai[2];
        std::array<int, 3> d{0, 0, 0};
        if (nTenpai == 1 || nTenpai == 2) {
            for (int p = 0; p < 3; ++p) {
                if (out.tenpai[p]) {
                    d[p] = (nTenpai == 1) ? 2000 : 1000;
                } else {
                    d[p] = (nTenpai == 1) ? -1000 : -2000;
                }
            }
        }
        for (int p = 0; p < 3; ++p) scores[p] += d[p];
        out.dealerRepeat = out.tenpai[dealer];
        logEvent({{"type", "ryukyoku"},
                  {"reason", "exhaustive"},
                  {"tenpai", json::array({out.tenpai[0], out.tenpai[1],
                                          out.tenpai[2]})},
                  {"deltas", json::array({d[0], d[1], d[2]})},
                  {"scores", scoresJson()}});
        checkInvariants("ryukyoku");
        finishKyokuDelta();
    }

    void resolveAbort(const char* reason) {
        out.abort = true;
        out.dealerRepeat = true; // dealer stays, honba +1 (game loop)
        logEvent({{"type", "ryukyoku"},
                  {"reason", reason},
                  {"deltas", json::array({0, 0, 0})},
                  {"scores", scoresJson()}});
        finishKyokuDelta();
    }

    // ---- response windows ----
    // Ron window on a nukied North (plain ron, no chankan yaku).
    // Returns the winners (0, 1 or 2 seats), asked in turn order.
    std::vector<int> collectNukiRon(int actor, PhysTile north) {
        std::vector<int> winners;
        for (int k = 1; k <= 2; ++k) {
            const int q = (actor + k) % 3;
            View v = buildView(q, false, PhysTile{-1, false}, false);
            Action a = players[q]->onNuki(v, actor);
            if (a.type == ActType::Ron) {
                if (legalRon(q, north, DecisionWindow::NukiResponse)) {
                    winners.push_back(q);
                } else {
                    ++fallbacks;
                    if (opt.validate)
                        violate("illegal nuki ron declared by seat " +
                                std::to_string(q));
                }
            }
        }
        // v3 §3: declining a nukied North never sets pass furiten.
        return winners;
    }

    // Could seat q legally ron the kan tile of a kan window?
    // Kakan: any winning hand (+chankan han). Ankan: kokushi only.
    bool kanRonLegal(int q, KanWindow kind, PhysTile tile) const {
        const LegalState state = legalStateFor(q, false, {-1, false}, false);
        const WindowContext window{DecisionWindow::KanResponse, tile.type, tile.red,
                                   false, kind == KanWindow::Ankan
                                              ? KanKind::Ankan : KanKind::Kakan};
        if (opt.validate && kind == KanWindow::Kakan)
            validateWinLegal(q, state, window, tile, Sit::Chankan, LegalActionKind::Ron);
        return isLegal(state, window, {LegalActionKind::Ron});
    }

    // Chankan window on actor's kan of tileType. Ankan can only be
    // ronned by kokushi; kakan by any winning hand (+chankan han).
    std::vector<int> collectChankan(int actor, KanWindow kind, int tileType,
                                    PhysTile addedTile) {
        std::vector<int> winners;
        std::array<bool, 3> declared{};
        for (int k = 1; k <= 2; ++k) {
            const int q = (actor + k) % 3;
            View v = buildView(q, false, PhysTile{-1, false}, false);
            Action a = players[q]->onKan(v, actor, kind, tileType);
            if (a.type != ActType::Ron) continue;
            declared[q] = true;
            if (kanRonLegal(q, kind, addedTile)) {
                winners.push_back(q);
            } else {
                ++fallbacks;
                if (opt.validate)
                    violate("illegal chankan ron by seat " +
                            std::to_string(q));
            }
        }
        // Passing a legal ron in this window sets furiten exactly
        // as in the dahai window (bug 10 / Codex trial finding 2).
        if (winners.empty())
            for (int k = 1; k <= 2; ++k) {
                const int q = (actor + k) % 3;
                if (!declared[q] && kanRonLegal(q, kind, addedTile)) {
                    if (st[q].riichi) st[q].riichiFuriten = true;
                    else st[q].missed.set(tileType);
                }
            }
        return winners;
    }

    // v3 §4 supersedes bug 4: every completing discard counts, even
    // without yaku or when an earlier miss already blocks ron.
    void notePassFuriten(int discarder, PhysTile tile) {
        for (int k = 1; k <= 2; ++k) {
            auto& q = st[(discarder + k) % 3];
            if (!completesShape(countsOf(q.hand), q.melds.size(), tile.type)) continue;
            if (q.riichi) q.riichiFuriten = true;
            else q.missed.set(tile.type);
        }
    }

    // ---- kan completion ----
    PhysTile peekTile(int p, int type) const {
        PhysTile best{-1, false};
        for (const auto& t : st[p].hand)
            if (t.type == type && (best.type < 0 || (best.red && !t.red)))
                best = t;
        return best;
    }

    void noteKanCompleted(int p) {
        ++totalKans;
        ++kansBy[p];
        ++callsMade;
        clearAllIppatsu();
        // Suukaikan abort only when the 4 kans are split across 2+
        // players; one player owning all 4 plays on (suukantsu live).
        if (totalKans == 4 && kansBy[0] != 4 && kansBy[1] != 4 &&
            kansBy[2] != 4)
            suukaikanPending = true;
    }

    void completeKan(int p, const Action& a, bool isAnkan) {
        MeldState m;
        m.calledType = a.tileType;
        if (isAnkan) {
            m.kind = MeldKind::Ankan;
            m.from = -1;
            for (int i = 0; i < 4; ++i)
                m.tiles.push_back(takeFromHand(p, a.tileType, false));
            logEvent({{"type", "ankan"},
                      {"actor", p},
                      {"consumed", tileArr(m.tiles)}});
        } else {
            m.kind = MeldKind::Kakan;
            for (auto& meld : st[p].melds) {
                if (meld.kind == MeldKind::Pon &&
                    meld.tiles[0].type == a.tileType) {
                    PhysTile added = takeFromHand(p, a.tileType, false);
                    meld.tiles.push_back(added);
                    meld.kind = MeldKind::Kakan;
                    m = meld;
                    break;
                }
            }
            logEvent({{"type", "kakan"},
                      {"actor", p},
                      {"pai", tileName(a.tileType)},
                      {"consumed", tileArr(m.tiles)}});
        }
        if (isAnkan) st[p].melds.push_back(m);
        st[p].ponCalledType = -1; // a kan supersedes the post-pon state
        noteKanCompleted(p);
        checkInvariants("kan", true);
        checkIppatsuCleared("kan");
    }

    void commitOpenCall(int q, const MeldState& m) {
        const Pao pao = determinePao(st[q].melds, m);
        if (pao.kind != PaoKind::None) {
            st[q].pao = pao;
            if (pao.u03) ++out.paoU03Determinations;
        }
        st[q].melds.push_back(m);
    }

    void doPon(int q, int discarder, PhysTile disc) {
        auto& river = st[discarder].river;
        for (int i = static_cast<int>(river.size()) - 1; i >= 0; --i)
            if (river[i] == disc) {
                river.erase(river.begin() + i);
                break;
            }
        MeldState m;
        m.kind = MeldKind::Pon;
        m.from = discarder;
        m.calledType = disc.type;
        m.tiles.push_back(disc);
        m.tiles.push_back(takeFromHand(q, disc.type, false));
        m.tiles.push_back(takeFromHand(q, disc.type, false));
        commitOpenCall(q, m);
        st[q].ponCalledType = disc.type; // kuikae guard for the
        // discard this player is about to make
        ++callsMade;
        clearAllIppatsu();
        logEvent({{"type", "pon"},
                  {"actor", q},
                  {"target", discarder},
                  {"pai", mjaiName(disc)},
                  {"consumed", tileArr({m.tiles[1], m.tiles[2]})}});
        checkInvariants("pon");
        checkIppatsuCleared("pon");
    }

    void doDaiminkan(int q, int discarder, PhysTile disc) {
        auto& river = st[discarder].river;
        for (int i = static_cast<int>(river.size()) - 1; i >= 0; --i)
            if (river[i] == disc) {
                river.erase(river.begin() + i);
                break;
            }
        MeldState m;
        m.kind = MeldKind::Daiminkan;
        m.from = discarder;
        m.calledType = disc.type;
        m.tiles.push_back(disc);
        for (int i = 0; i < 3; ++i)
            m.tiles.push_back(takeFromHand(q, disc.type, false));
        commitOpenCall(q, m);
        logEvent({{"type", "daiminkan"},
                  {"actor", q},
                  {"target", discarder},
                  {"pai", mjaiName(disc)},
                  {"consumed",
                   tileArr({m.tiles[1], m.tiles[2], m.tiles[3]})}});
        noteKanCompleted(q);
        checkInvariants("daiminkan", true);
        checkIppatsuCleared("daiminkan");
    }

    struct Flow {
        bool over = false;
        int next = -1; // next actor to draw live (when !over)
    };

    Flow runActorTurn(int actor, bool hasDrawn, PhysTile drawn,
                      bool fromRinshan);
    Flow handleResponses(int discarder, PhysTile disc, bool riichiDecl);

    Action fallbackDrawAction(int p, bool hasDrawn, PhysTile drawn) {
        Action a;
        a.type = ActType::Discard;
        if (hasDrawn) {
            a.tileType = drawn.type;
            a.discardRed = drawn.red;
        } else {
            // Post-pon fallback: never throw the ponned type itself
            // (the engine must not commit kuikae on the player's
            // behalf); take the first tile of any other type.
            a.tileType = st[p].hand.front().type;
            a.discardRed = st[p].hand.front().red;
            if (st[p].ponCalledType >= 0)
                for (const auto& t : st[p].hand)
                    if (t.type != st[p].ponCalledType) {
                        a.tileType = t.type;
                        a.discardRed = t.red;
                        break;
                    }
        }
        return a;
    }

    void buildWall(uint64_t seed);
    KyokuOutcome playKyoku(int ordinal, uint64_t wallSeed, int kyokuInWind);
};


// ------------------------------------------------------------------
// Turn machinery
// ------------------------------------------------------------------

Game::Flow Game::handleResponses(int discarder, PhysTile disc,
                                 bool riichiDecl) {
    const Sit sit = (drawable() == 0) ? Sit::Houtei : Sit::None;
    // Ask both opponents once; ron has priority over calls.
    std::array<Action, 3> acts;
    for (int k = 1; k <= 2; ++k) {
        const int q = (discarder + k) % 3;
        View v = buildView(q, false, PhysTile{-1, false}, false);
        acts[q] = players[q]->onDiscard(v, discarder, disc, riichiDecl);
    }
    std::vector<int> winners;
    for (int k = 1; k <= 2; ++k) {
        const int q = (discarder + k) % 3;
        if (acts[q].type != ActType::Ron) continue;
        if (legalRon(q, disc, DecisionWindow::DiscardResponse)) {
            winners.push_back(q);
        } else {
            ++fallbacks;
            if (opt.validate)
                violate("illegal ron declared by seat " + std::to_string(q));
        }
    }
    if (!winners.empty()) {
        // A ron on a riichi declaration discard voids the riichi
        // (Majsoul, GPT audit P1-01): it was never established, so
        // no deposit was taken and no reach_accepted is logged.
        // The pending declaration is simply dropped; resolveRon
        // settles against the pool as it stood before the
        // declaration.
        pendingRiichiSeat = -1;
        resolveRon(winners, discarder, disc, sit);
        return {true, -1};
    }
    // The discard passed its ron window. If it was a riichi
    // declaration, the riichi is accepted NOW: the deposit is
    // taken, the stick joins the pool, and reach_accepted is
    // logged -- before any call resolution below, so its order
    // against pon / daiminkan events is unchanged. (One order
    // change vs the pre-P1-01 stream: owed kan-dora flips, paid
    // in runActorTurn before this call, now precede
    // reach_accepted; both events are transparent to consumers.)
    if (riichiDecl) {
        if (opt.validate && pendingRiichiSeat != discarder)
            violate("riichi declaration without a pending seat");
        scores[discarder] -= 1000;
        ++pool;
        st[discarder].riichi = true;
        st[discarder].dblRiichi = pendingDblRiichi;
        st[discarder].ippatsuOpen = true;
        pendingRiichiSeat = -1;
        logEvent({{"type", "reach_accepted"}, {"actor", discarder}});
        checkInvariants("reach_accepted");
    }
    // Defense D1 phase 1, public pass record (Codex audit B1):
    // this dahai resolved with no ron, so every other seat whose
    // riichi was already accepted when the discard opened has
    // publicly passed this tile type -- it is exactly safe against
    // that seat for the rest of the kyoku. Recorded for ALL such
    // seats (even when the tile could never have been ronned),
    // outside notePassFuriten's shape condition below, which
    // tracks the private furiten consequence instead. Event-order
    // note: for q != discarder, st[q].riichi is set only at that
    // seat's acceptance (above, in an earlier window), so it reads
    // exactly "accepted before this window opened"; the
    // discarder's own just-accepted riichi is irrelevant here
    // because the loop only visits the other seats.
    for (int k = 1; k <= 2; ++k) {
        const int q = (discarder + k) % 3;
        if (st[q].riichi) st[q].passedAfterRiichi[disc.type] = true;
    }
    notePassFuriten(discarder, disc);
    // A pending suukaikan abort fires right after this discard;
    // calls on it are not processed (ron above took precedence).
    if (suukaikanPending) {
        resolveAbort("suukaikan");
        return {true, -1};
    }
    for (int k = 1; k <= 2; ++k) {
        const int q = (discarder + k) % 3;
        if (acts[q].type == ActType::Pon) {
            if (legalPon(q, disc)) {
                doPon(q, discarder, disc);
                return runActorTurn(q, false, PhysTile{-1, false}, false);
            }
            ++fallbacks;
            if (opt.validate) violate("illegal pon by seat " +
                                      std::to_string(q));
        } else if (acts[q].type == ActType::Daiminkan) {
            if (legalDaiminkan(q, disc)) {
                doDaiminkan(q, discarder, disc);
                PhysTile rinshan = kanDraw(false);
                st[q].hand.push_back(rinshan);
                st[q].allDraws++;
                logEvent({{"type", "tsumo"},
                          {"actor", q},
                          {"pai", mjaiName(rinshan)}});
                checkInvariants("rinshan draw");
                return runActorTurn(q, true, rinshan, true);
            }
            ++fallbacks;
            if (opt.validate) violate("illegal daiminkan by seat " +
                                      std::to_string(q));
        }
    }
    return {false, (discarder + 1) % 3};
}

Game::Flow Game::runActorTurn(int actor, bool hasDrawn, PhysTile drawn,
                              bool fromRinshan) {
    while (true) {
        View v = buildView(actor, hasDrawn, drawn, fromRinshan);
        Action a = players[actor]->onDraw(v);
        if (!legalDrawAction(actor, a, hasDrawn, drawn, fromRinshan)) {
            ++fallbacks;
            if (opt.validate)
                violate("illegal draw action by seat " +
                        std::to_string(actor) + " type " +
                        std::to_string(static_cast<int>(a.type)) +
                        " tile " + std::to_string(a.tileType) +
                        " hasDrawn " + (hasDrawn ? "1" : "0") +
                        " rinshan " + (fromRinshan ? "1" : "0"));
            a = fallbackDrawAction(actor, hasDrawn, drawn);
        }
        switch (a.type) {
            case ActType::Tsumo:
                resolveTsumo(actor, drawn, fromRinshan);
                return {true, -1};
            case ActType::Kyushu:
                resolveAbort("kyushu kyuhai");
                return {true, -1};
            case ActType::Ankan:
            case ActType::Kakan: {
                const bool isAnkan = (a.type == ActType::Ankan);
                const PhysTile added = peekTile(actor, a.tileType);
                auto winners = collectChankan(
                    actor, isAnkan ? KanWindow::Ankan : KanWindow::Kakan,
                    a.tileType, added);
                if (!winners.empty()) {
                    resolveRon(winners, actor, added,
                               isAnkan ? Sit::None : Sit::Chankan);
                    return {true, -1};
                }
                completeKan(actor, a, isAnkan);
                drawn = kanDraw(isAnkan);
                st[actor].hand.push_back(drawn);
                st[actor].allDraws++;
                fromRinshan = true;
                hasDrawn = true;
                logEvent({{"type", "tsumo"},
                          {"actor", actor},
                          {"pai", mjaiName(drawn)}});
                checkInvariants("rinshan draw");
                continue;
            }
            case ActType::Nuki: {
                const PhysTile north = peekTile(actor, kNorth);
                auto winners = collectNukiRon(actor, north);
                if (!winners.empty()) {
                    resolveRon(winners, actor, north, Sit::None);
                    return {true, -1};
                }
                // Consume the drawn individual when the draw is
                // the North being nukied: it was appended to the
                // hand at the draw, and under riichi it is the
                // ONLY North that may leave (legality above) --
                // takeFromHand removes the FIRST North in hand
                // order, i.e. a held one when both are present
                // (Codex phase-4 verification, must-fix 5). Off
                // riichi the same drawn-first consumption is the
                // documented preference (rules-notes).
                PhysTile nt;
                if (drawn.type == kNorth) {
                    auto& h = st[actor].hand;
                    int idx = -1;
                    for (int i = static_cast<int>(h.size()) - 1;
                         i >= 0; --i)
                        if (h[i].type == kNorth) {
                            idx = i;
                            break;
                        }
                    if (idx >= 0) {
                        nt = h[idx];
                        h.erase(h.begin() + idx);
                    } else {
                        nt = takeFromHand(actor, kNorth, false);
                    }
                } else {
                    nt = takeFromHand(actor, kNorth, false);
                }
                st[actor].nukiTiles.push_back(nt);
                st[actor].ponCalledType = -1; // nuki supersedes it too
                ++callsMade;
                clearAllIppatsu();
                logEvent({{"type", "nukidora"}, {"actor", actor}});
                checkInvariants("nukidora", false, true);
                checkIppatsuCleared("nukidora");
                drawn = wall.replace();
                st[actor].hand.push_back(drawn);
                st[actor].allDraws++;
                fromRinshan = true;
                hasDrawn = true;
                logEvent({{"type", "tsumo"},
                          {"actor", actor},
                          {"pai", mjaiName(drawn)}});
                checkInvariants("rinshan draw");
                continue;
            }
            default:
                // Unreachable (the legality check replaced any
                // non-draw action with the fallback); discard.
                a = fallbackDrawAction(actor, hasDrawn, drawn);
                [[fallthrough]];
            case ActType::Riichi:
            case ActType::Discard: {
                const bool decl = (a.type == ActType::Riichi);
                if (decl) {
                    // Declaration only: the deposit, the riichi
                    // flag and reach_accepted are deferred until
                    // the discard passes its ron window (see
                    // pendingRiichiSeat). A ronned declaration
                    // never stands in Majsoul, so nothing is
                    // charged or marked yet.
                    pendingRiichiSeat = actor;
                    pendingDblRiichi =
                        (st[actor].dahaiCount == 0 && callsMade == 0);
                    out.riichiDeclared[actor] = 1;
                    logEvent({{"type", "reach"}, {"actor", actor}});
                }
                PhysTile disc = takeFromHand(actor, a.tileType, a.discardRed);
                // Only the compulsory discard fixes the post-pon waits.
                auto& self = st[actor];
                if (self.ponCalledType >= 0 && self.missed.any())
                    retainPonWaits(self.missed, waitCopies(countsOf(self.hand),
                                   toScoreMelds(self.melds), self.nukiTiles.size()));
                st[actor].ponCalledType = -1; // the post-pon discard
                // (the only decision the kuikae guard covers) is done
                st[actor].river.push_back(disc);
                st[actor].discardCounts[disc.type]++;
                st[actor].dahaiCount++;
                if (decl) {
                    // Pair the reach with this dahai (Codex B2):
                    // the declaration discard, with its ordinal
                    // including the discard itself.
                    st[actor].riichiDeclTile = disc.type;
                    st[actor].riichiDeclOrdinal = st[actor].dahaiCount;
                }
                logEvent({{"type", "dahai"},
                          {"actor", actor},
                          {"pai", mjaiName(disc)},
                          {"tsumogiri",
                           hasDrawn && disc == drawn}});
                checkInvariants("dahai");
                if (!pending.empty()) {
                    for (auto pair : pending) flipDora(pair);
                    pending.clear();
                    checkInvariants("post-discard dora");
                }
                return handleResponses(actor, disc, decl);
            }
        }
    }
}

// ------------------------------------------------------------------
// Kyoku / hanchan
// ------------------------------------------------------------------

void Game::buildWall(uint64_t seed) {
    wall = WallModel{};
    auto& tiles = wall.tiles;
    auto add = [&](int type, int n) {
        for (int i = 0; i < n; ++i) tiles.push_back({type, false});
    };
    add(0, 4); // 1m
    add(8, 4); // 9m
    for (int t = 9; t <= 17; ++t) add(t, 4);  // pinzu
    for (int t = 18; t <= 26; ++t) add(t, 4); // souzu
    for (int t = 27; t <= 33; ++t) add(t, 4); // honors
    // Exactly one red 5p and one red 5s:
    bool doneP = false, doneS = false;
    for (auto& t : tiles) {
        if (t.type == 13 && !doneP) { t.red = true; doneP = true; }
        if (t.type == 22 && !doneS) { t.red = true; doneS = true; }
        if (doneP && doneS) break;
    }
    std::mt19937_64 rng(seed);
    std::shuffle(tiles.begin(), tiles.end(), rng);
    // FNV-1a over one byte per tile, independent of PhysTile padding.
    out.wallHash = 14695981039346656037ULL;
    for (const auto& tile : tiles) {
        out.wallHash ^= (tile.type << 1) | int(tile.red);
        out.wallHash *= 1099511628211ULL;
    }
}

KyokuOutcome Game::playKyoku(int ordinal, uint64_t wallSeed,
                             int kyokuInWind) {
    (void)ordinal;
    for (int p = 0; p < 3; ++p) st[p] = PState{};
    callsMade = 0;
    totalKans = 0;
    kansBy = {0, 0, 0};
    suukaikanPending = false;
    pending.clear();
    kyokuStartScores = scores;
    out = KyokuOutcome{};
    buildWall(wallSeed);
    revealed = {wall.currentPair()};
    for (int p = 0; p < 3; ++p)
        for (int i = 0; i < 13; ++i) st[p].hand.push_back(wall.dealt(p, i));
    json tehai = json::array();
    for (int p = 0; p < 3; ++p) tehai.push_back(tileArr(st[p].hand));
    logEvent({{"type", "start_kyoku"},
              {"bakaze", tileName(27 + roundWindIdx)},
              {"kyoku", kyokuInWind},
              {"honba", honba},
              {"kyotaku", pool},
              {"oya", dealer},
              {"scores", scoresJson()},
              {"dora_marker", tileName(revealed.front().omote)},
              {"tehai", tehai}});
    checkInvariants("start_kyoku");
    int actor = dealer;
    while (true) {
        if (drawable() == 0) {
            resolveExhaustive();
            break;
        }
        PhysTile drawn = wall.drawLive();
        st[actor].hand.push_back(drawn);
        st[actor].liveDraws++;
        st[actor].allDraws++;
        st[actor].missed.reset();
        logEvent({{"type", "tsumo"},
                  {"actor", actor},
                  {"pai", mjaiName(drawn)}});
        checkInvariants("tsumo");
        const bool windowWasOpen = st[actor].ippatsuOpen;
        Flow f = runActorTurn(actor, true, drawn, false);
        if (windowWasOpen) st[actor].ippatsuOpen = false;
        if (f.over) break;
        actor = f.next;
    }
    logEvent({{"type", "end_kyoku"}});
    return out;
}

} // namespace

HanchanResult playHanchan(std::array<Player*, 3> players, uint64_t seedBase,
                          const EngineOptions& opt) {
    Game g;
    g.players = players;
    g.opt = opt;
    json startGame = {{"type", "start_game"}, {"seed", seedBase}};
    if (opt.logEvSeat >= 0 && opt.logEvSeat < 3)
        startGame["ev_seat"] = opt.logEvSeat;
    g.logEvent(startGame);
    HanchanResult res;
    int dealer = 0, windIdx = 0, inWind = 1, ordinal = 0;
    while (true) {
        g.dealer = dealer;
        g.roundWindIdx = windIdx;
        const uint64_t ws =
            splitmix64(seedBase + 0x9e3779b97f4a7c15ULL * (ordinal + 1));
        KyokuOutcome o = g.playKyoku(ordinal, ws, inWind);
        res.kyoku.push_back(o);
        res.paoU03Determinations += o.paoU03Determinations;
        res.u07 += o.u07;
        res.paoSettlements += o.paoSettlements;
        ++ordinal;
        bool tobi = false;
        for (int s : g.scores)
            if (s < 0) tobi = true;
        if (tobi) break;
        // West sudden death: in the West extension the hanchan ends
        // after ANY kyoku (renchan included) that leaves the top
        // score at >= 40000, not only after West 3.
        if (windIdx == 2) {
            const int top = std::max({g.scores[0], g.scores[1], g.scores[2]});
            if (top >= 40000) break;
        }
        if (o.abort || o.dealerRepeat) {
            // v3.0 §9 supersedes interpretation B (unconditional W3
            // all-last). Both S3 and W3 require a top dealer at 40000+
            // before leftover sticks. Abortive draws cannot trigger yame.
            // Ties favor the earlier seat from the first dealer.
            const bool southLast = (windIdx == 1 && inWind == 3);
            const bool westLast = (windIdx == 2 && inWind == 3);
            if (!o.abort && (southLast || westLast)) {
                bool dealerTop = true;
                for (int p = 0; p < 3; ++p) {
                    if (p == dealer) continue;
                    if (g.scores[p] > g.scores[dealer] ||
                        (g.scores[p] == g.scores[dealer] && p < dealer))
                        dealerTop = false;
                }
                // Dealer top implies the dealer's score IS the
                // top score, so the 40000 line is checked on it.
                if (dealerTop && g.scores[dealer] >= 40000)
                    break;
            }
            g.honba++;
            continue;
        }
        // §8: on dealer rotation, nagashi preserves the current honba.
        if (o.ryukyoku) ++g.honba;
        else if (!o.nagashiSettled) g.honba = 0;
        dealer = (dealer + 1) % 3;
        if (++inWind > 3) {
            if (windIdx == 0) {
                windIdx = 1;
                inWind = 1;
            } else if (windIdx == 1) {
                int top = std::max({g.scores[0], g.scores[1], g.scores[2]});
                if (top >= 40000) break;
                windIdx = 2;
                inWind = 1;
            } else {
                break;
            }
        }
    }
    // Leftover riichi sticks go to the top player (ties: earliest
    // seat in turn order from the first dealer, seat 0).
    if (g.pool > 0) {
        int top = 0;
        for (int p = 1; p < 3; ++p)
            if (g.scores[p] > g.scores[top]) top = p;
        g.scores[top] += 1000 * g.pool;
        g.pool = 0;
    }
    g.logEvent({{"type", "end_game"}, {"scores", g.scoresJson()}});
    res.finalScores = g.scores;
    res.violations = g.violations;
    res.fallbacks = g.fallbacks;
    return res;
}

} // namespace sim
