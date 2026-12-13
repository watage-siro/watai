// Unit tests for the defense D1 phase-1 module (engine/defense.h):
// exact-safety determination and the PublicTracker window
// discipline (Codex audit B1/B2/B3/D for phase 1).
//
//   * exact safety = own-river genbutsu, or a tile the opponent
//     passed after their riichi acceptance; a nukied North is not
//     a discard and creates no safety.
//   * passes are recorded per eligible seat at window close: only
//     seats whose riichi was already accepted when the discard
//     opened, never the discarder, including tiles that could
//     never have been ronned.
//   * reach pairs with the seat's next dahai (declaration tile +
//     ordinal, the declaration discard included); acceptance is a
//     separate event; reach_accepted / dora never close a window;
//     a pass is never published between the two hora records of a
//     double ron.
//   * kan windows are deferred in phase 1: a kakan tile an
//     eligible riichi seat lets go by is NOT a recorded pass
//     (the conservative subset must never over-claim safety).

#include <cmath>
#include <cstdio>
#include <initializer_list>
#include <limits>
#include <string>

#include "defense.h"
#include "defense_model_fixtures.h"
#include "defense_payment_fixtures.h"
#include "defense_select.h"

using namespace sanma;

static int g_pass = 0, g_fail = 0;
static void check(const char* name, bool ok) {
    if (ok) {
        ++g_pass;
        std::printf("PASS %s\n", name);
    } else {
        ++g_fail;
        std::printf("FAIL %s\n", name);
    }
}

// Tile indices used below: 0=1m, 9=1p, 13=5p, 18=1s, 27=E, 30=N.
static void testExactSafety() {
    SeatPublicInfo opp;
    check("safety: empty info is unsafe", !exactlySafeAgainst(opp, 9));
    opp.discardCounts[9] = 1;
    check("safety: own-river genbutsu", exactlySafeAgainst(opp, 9));
    check("safety: other tile still unsafe", !exactlySafeAgainst(opp, 18));

    SeatPublicInfo riichiOpp;
    riichiOpp.passedAfterRiichi[18] = true;
    check("safety: passed tile needs riichi",
          !exactlySafeAgainst(riichiOpp, 18));
    riichiOpp.riichi = true;
    check("safety: passed tile under riichi",
          exactlySafeAgainst(riichiOpp, 18));

    // A nukied North is exposed but is NOT a discard (developer
    // ruling 2026-12-08): it must not make North "safe".
    SeatPublicInfo nuker;
    nuker.nukiCount = 2;
    nuker.riichi = true;
    check("safety: nukied North is not genbutsu",
          !exactlySafeAgainst(nuker, kNorth));

    PublicInfo info;
    info.seats[1].discardCounts[13] = 2;
    info.seats[2].riichi = true;
    info.seats[2].passedAfterRiichi[13] = true;
    check("safety: against all opponents",
          exactlySafeAgainstAll(info, 0, 13));
    check("safety: against all fails on unsafe tile",
          !exactlySafeAgainstAll(info, 0, 0));
    check("safety: invalid tile", !exactlySafeAgainst(opp, -1) &&
          !exactlySafeAgainst(opp, kTileTypes));
}

static void testTrackerBasics() {
    PublicTracker tr;
    // Discard history persists when the tile is called away.
    tr.onDahai(0, 9);
    tr.onCall(1, CallKind::Open); // seat 1 pons it: window closes
    check("tracker: called-away tile stays in history",
          tr.info().seats[0].discardCounts[9] == 1 &&
              tr.info().seats[0].dahaiCount == 1);
    check("tracker: meld counted for caller",
          tr.info().seats[1].meldCount == 1 &&
              tr.info().seats[1].openMeldCount == 1);

    // Declaration pairing: two plain discards, then reach + dahai
    // makes the declaration ordinal 3 (declaration discard counts).
    PublicTracker tr2;
    tr2.onDahai(0, 0);
    tr2.onTsumo(1);
    tr2.onDahai(0, 18);
    tr2.onTsumo(1);
    tr2.onReach(0);
    tr2.onDahai(0, 27);
    const SeatPublicInfo& s0 = tr2.info().seats[0];
    check("tracker: declaration tile paired", s0.riichiDeclTile == 27);
    check("tracker: declaration ordinal includes the discard",
          s0.riichiDeclOrdinal == 3);
    check("tracker: declared is not yet accepted",
          s0.riichiDeclared && !s0.riichi);
    tr2.onReachAccepted(0);
    check("tracker: acceptance is separate",
          tr2.info().seats[0].riichi);

    // Nukidora: counted, but creates no discard and no window.
    PublicTracker tr3;
    tr3.onNukidora(1);
    check("tracker: nuki counted, no discard",
          tr3.info().seats[1].nukiCount == 1 &&
              tr3.info().seats[1].dahaiCount == 0 &&
              tr3.info().seats[1].discardCounts[kNorth] == 0 &&
              !tr3.windowOpen());
}

// Phase 4.1a supply: per-seat draw counts with the labeler's
// SeatSt::draws semantics -- one per tsumo event for the seat,
// rinshan draws (after kan / nukidora) included, since they are
// tsumo events in the stream. Draws are NOT discards: a kan or
// nuki adds a draw without a dahai, and a pon turn adds a dahai
// without a draw.
static void testTrackerDraws() {
    PublicTracker tr;
    tr.onTsumo(0);
    tr.onDahai(0, 9);
    tr.onTsumo(1);
    tr.onDahai(1, 18);
    tr.onTsumo(2);
    tr.onDahai(2, 27);
    tr.onTsumo(0);
    tr.onDahai(0, 10);
    check("draws: one per tsumo event",
          tr.info().seats[0].draws == 2 &&
              tr.info().seats[1].draws == 1 &&
              tr.info().seats[2].draws == 1);
    // Rinshan after an ankan: the kan itself is not a draw, the
    // replacement tsumo is.
    tr.onCall(1, CallKind::Ankan);
    check("draws: kan itself is not a draw",
          tr.info().seats[1].draws == 1);
    tr.onTsumo(1);
    check("draws: rinshan after kan counts",
          tr.info().seats[1].draws == 2);
    // Rinshan after nukidora: same.
    tr.onNukidora(2);
    tr.onTsumo(2);
    check("draws: rinshan after nuki counts",
          tr.info().seats[2].draws == 2);
    // Out-of-range seats never count (and never crash).
    tr.onTsumo(-1);
    tr.onTsumo(3);
    check("draws: invalid seat ignored",
          tr.info().seats[0].draws == 2 &&
              tr.info().seats[1].draws == 2 &&
              tr.info().seats[2].draws == 2);
    // Draws and discards are independent counters.
    check("draws: distinct from dahaiCount",
          tr.info().seats[0].dahaiCount == 2 &&
              tr.info().seats[1].dahaiCount == 1);
    tr.resetKyoku();
    check("draws: reset clears counts",
          tr.info().seats[0].draws == 0 &&
              tr.info().seats[1].draws == 0 &&
              tr.info().seats[2].draws == 0);
}

static void testPassRecording() {
    // Seat 0 in accepted riichi; seat 1 discards 1p; the next draw
    // confirms the pass.
    PublicTracker tr;
    tr.onReach(0);
    tr.onDahai(0, 27);
    tr.onReachAccepted(0);
    tr.onDahai(1, 9);
    check("pass: not published while window open",
          !tr.info().seats[0].passedAfterRiichi[9]);
    tr.onTsumo(2);
    check("pass: published at window close",
          tr.info().seats[0].passedAfterRiichi[9]);
    check("pass: non-riichi seat not credited",
          !tr.info().seats[2].passedAfterRiichi[9]);

    // A discard made BEFORE the acceptance is not a pass, even
    // though it resolved while the seat was already heading to
    // riichi (eligibility freezes when the discard opens).
    PublicTracker pre;
    pre.onDahai(1, 9); // seat 1 discards before seat 0's riichi
    pre.onTsumo(0);
    pre.onReach(0);
    pre.onDahai(0, 27);
    pre.onReachAccepted(0);
    pre.onDahai(1, 18);
    pre.onTsumo(2);
    check("pass: pre-riichi discard not credited",
          !pre.info().seats[0].passedAfterRiichi[9]);
    check("pass: post-riichi discard credited",
          pre.info().seats[0].passedAfterRiichi[18]);

    // The declaration discard itself: seat 1 declares with 5p.
    // Seat 0's riichi predates it, so 5p is a pass for seat 0 once
    // the window resolves -- and reach_accepted (seat 1's) arriving
    // before the resolution must not publish it early.
    PublicTracker decl;
    decl.onReach(0);
    decl.onDahai(0, 27);
    decl.onReachAccepted(0);
    decl.onReach(1);
    decl.onDahai(1, 13);
    decl.onReachAccepted(1); // transparent event
    check("pass: reach_accepted does not close the window",
          decl.windowOpen() &&
              !decl.info().seats[0].passedAfterRiichi[13]);
    decl.onTsumo(2);
    check("pass: declaration discard credited after close",
          decl.info().seats[0].passedAfterRiichi[13]);

    // Same stream, but seat 0 rons the declaration discard: the
    // reach_accepted in between must not have published a pass.
    PublicTracker declRon;
    declRon.onReach(0);
    declRon.onDahai(0, 27);
    declRon.onReachAccepted(0);
    declRon.onReach(1);
    declRon.onDahai(1, 13);
    declRon.onReachAccepted(1);
    declRon.onHora(0, 1);
    check("pass: ron after reach_accepted publishes nothing",
          !declRon.info().seats[0].passedAfterRiichi[13] &&
              !declRon.windowOpen());

    // Double ron: the pass must never appear between the two hora
    // records, nor after them.
    PublicTracker dr;
    dr.onReach(0);
    dr.onDahai(0, 27);
    dr.onReachAccepted(0);
    dr.onDahai(1, 9);
    dr.onHora(2, 1);
    check("pass: nothing published at first hora of a double ron",
          !dr.info().seats[0].passedAfterRiichi[9]);
    dr.onHora(0, 1);
    check("pass: double ron publishes nothing",
          !dr.info().seats[0].passedAfterRiichi[9]);

    // The discarder's own post-riichi discard goes to their
    // history (genbutsu), never to their own passed set; another
    // riichi seat does gain it as a pass.
    PublicTracker own;
    own.onReach(0);
    own.onDahai(0, 27);
    own.onReachAccepted(0);
    own.onReach(1);
    own.onDahai(1, 18);
    own.onReachAccepted(1);
    own.onTsumo(2); // closes seat 1's declaration window
    own.onDahai(0, 9); // seat 0 discards after riichi
    own.onTsumo(1);
    check("pass: discarder excluded from own pass set",
          !own.info().seats[0].passedAfterRiichi[9] &&
              own.info().seats[0].discardCounts[9] == 1);
    check("pass: other riichi seat credited",
          own.info().seats[1].passedAfterRiichi[9]);

    // Kan / nuki windows are deferred in phase 1: a nukied North
    // never enters any passed set.
    PublicTracker nuki;
    nuki.onReach(0);
    nuki.onDahai(0, 27);
    nuki.onReachAccepted(0);
    nuki.onTsumo(1);
    nuki.onNukidora(1);
    check("pass: nuki window not recorded (phase 1)",
          !nuki.info().seats[0].passedAfterRiichi[kNorth]);

    // The final discard of a kyoku: the pass lands at kyoku end.
    PublicTracker last;
    last.onReach(0);
    last.onDahai(0, 27);
    last.onReachAccepted(0);
    last.onDahai(1, 9);
    last.onKyokuEnd();
    check("pass: final discard credited at kyoku end",
          last.info().seats[0].passedAfterRiichi[9]);

    // Reset clears everything, including an open window.
    PublicTracker rs;
    rs.onReach(0);
    rs.onDahai(0, 27);
    rs.resetKyoku();
    check("tracker: reset clears state",
          rs.info() == PublicInfo{} && !rs.windowOpen());
}

// Kakan exclusion (Codex verify must-fix 1): with an eligible
// riichi seat present, a kakan window must NOT record a pass for
// the exposed tile. Kan ron windows are deferred in phase 1, so
// the tile a riichi seat lets go by on a kakan never enters its
// passed set -- while ordinary dahai passes keep recording.
static void testKakanExclusion() {
    PublicTracker tr;
    // Seat 1 pons seat 2's 5p, so it holds a pon it can convert.
    tr.onDahai(2, 13);
    tr.onCall(1, CallKind::Open);
    // Seat 0 declares and is accepted.
    tr.onReach(0);
    tr.onDahai(0, 27);
    tr.onReachAccepted(0);
    // Seat 1 draws and declares kakan on 5p (the tracker's kakan
    // path is onCall(actor, CallKind::Kakan), as the bot forwards
    // it). Seat 0, in accepted riichi, does not ron the exposed
    // tile.
    tr.onTsumo(1);
    tr.onCall(1, CallKind::Kakan);
    check("kakan: exposed tile not recorded as a pass",
          !tr.info().seats[0].passedAfterRiichi[13]);
    check("kakan: exposed tile not exactly safe vs riichi seat",
          !exactlySafeAgainst(tr.info().seats[0], 13));
    check("kakan: meld count unchanged (pon converted, none added)",
          tr.info().seats[1].meldCount == 1);
    // Control: an ordinary dahai pass still records afterwards.
    tr.onTsumo(2);
    tr.onDahai(2, 18);
    tr.onTsumo(0);
    check("kakan: later dahai pass still recorded",
          tr.info().seats[0].passedAfterRiichi[18]);
    check("kakan: control tile exactly safe via pass set",
          exactlySafeAgainst(tr.info().seats[0], 18));
}

// ---- phase 3: fitted danger / payment model --------------------

static void testModelStructural() {
    SeatPublicInfo opp;
    Counts pub{}, own{};
    // Riichi accepted -> tenpai probability exactly 1.
    opp.riichi = true;
    check("model: riichi tenpaiProb == 1", tenpaiProb(opp, 30, 9) == 1.0);
    opp.riichi = false;
    // Genbutsu -> deal-in probability exactly 0.
    opp.discardCounts[13] = 2;
    check("model: genbutsu dealInProb == 0",
          dealInProb(opp, pub, own, 30, 9, 13) == 0.0);
    // Passed after riichi -> exactly 0 as well.
    SeatPublicInfo opp2;
    opp2.riichi = true;
    opp2.passedAfterRiichi[18] = true;
    check("model: passed tile dealInProb == 0",
          dealInProb(opp2, pub, own, 30, 9, 18) == 0.0);
    // A non-safe tile has a strictly positive probability.
    check("model: non-safe tile dealInProb > 0",
          dealInProb(opp2, pub, own, 30, 9, 13) > 0.0);
    // More melds / fewer remaining draws raise the tenpai prior.
    SeatPublicInfo a, b;
    b.meldCount = 2;
    check("model: melds raise tenpaiProb",
          tenpaiProb(b, 30, 9) > tenpaiProb(a, 30, 9));
    check("model: fewer draws left raises tenpaiProb",
          tenpaiProb(a, 10, 9) > tenpaiProb(a, 45, 9));
}

static void testModelMonotonicity() {
    // r must be non-decreasing in the unseen copy count when
    // every other feature is held fixed (structure requirement).
    TileDangerFeatures f;
    f.tileClass = 3; // middle
    f.sujiClass = 0;
    f.kabeClass = 0;
    double prev = -1.0;
    bool mono = true;
    for (int u = 0; u <= 4; ++u) {
        f.unseen = u;
        const double r = ronProbGivenTenpai(f);
        if (r < prev - 1e-12) mono = false;
        prev = r;
    }
    check("model: r non-decreasing in unseen (middle/open)", mono);
    // Same through the full feature path: hold pub/own fixed and
    // move copies of the candidate between the wall and public.
    SeatPublicInfo opp;
    Counts pub{}, own{};
    own[13] = 1; // we hold one 5p; unseen = 3 - pub[13]
    prev = -1.0;
    mono = true;
    for (int pubCopies = 3; pubCopies >= 0; --pubCopies) {
        pub[13] = pubCopies; // unseen rises 0 -> 3
        const TileDangerFeatures g = dangerFeatures(pub, own, opp, 13);
        const double r = ronProbGivenTenpai(g);
        if (r < prev - 1e-12) mono = false;
        prev = r;
    }
    check("model: r non-decreasing in unseen (end-to-end)", mono);
    // Suji full is never more dangerous than suji none, and a
    // blocked shape never more dangerous than an open one.
    TileDangerFeatures s0, s2 = s0, k0, k2;
    s0.tileClass = 3; s2 = s0; k0 = s0; k2 = s0;
    s2.sujiClass = 2;
    k2.kabeClass = 2;
    check("model: suji full <= suji none",
          ronProbGivenTenpai(s2) <= ronProbGivenTenpai(s0) + 1e-12);
    check("model: kabe blocked <= kabe open",
          ronProbGivenTenpai(k2) <= ronProbGivenTenpai(k0) + 1e-12);
}

static void testPayment() {
    // Table + honba charge (200 per honba), kyotaku excluded.
    const double base = kDefensePaymentBase[1][2][2];
    check("payment: honba adds 200 each",
          std::fabs(expectedRonPayment(true, 2, 2, 3)
                    - (base + 600.0)) < 1e-9);
    check("payment: band clamps to 2+",
          expectedRonPayment(false, 0, 9, 0)
              == expectedRonPayment(false, 0, 2, 0));
    check("payment: dealer riichi exceeds child dama",
          expectedRonPayment(true, 2, 2, 0)
              > expectedRonPayment(false, 0, 2, 0));
    // Public dora: indicator W (29) makes North (30) dora; two
    // nukied Norths are public AND each is also a flat nukidora:
    // 2 (dora copies) + 2 (flat) = 4.
    Counts pub{};
    pub[30] = 2;
    check("payment: nukied North stacks under W indicator",
          publicDoraCount(pub, {29}, 2) == 4);
    check("payment: no indicator, nukidora flat only",
          publicDoraCount(pub, {}, 2) == 2);
    pub[13] = 3; // 5p is not dora under a W indicator
    check("payment: non-dora public tiles ignored",
          publicDoraCount(pub, {29}, 2) == 4);
}

// Payment-state classification (phase-3 closure, audit fix 6):
// the state comes from riichi first, then TRUE openness -- an
// ankan-only hand is menzen (dama bucket), a pon opens, kakan
// changes nothing, nukidora never opens.
static void testPaymentState() {
    PublicTracker tr;
    // Ankan only: meld for progression, hand still closed.
    tr.onCall(1, CallKind::Ankan);
    check("state: ankan counts as a meld",
          tr.info().seats[1].meldCount == 1);
    check("state: ankan does not open",
          tr.info().seats[1].openMeldCount == 0);
    check("state: ankan-only hand is dama",
          paymentStateOf(tr.info().seats[1]) == 0);
    // A second ankan changes nothing either.
    tr.onCall(1, CallKind::Ankan);
    check("state: two ankans still dama",
          tr.info().seats[1].meldCount == 2 &&
              paymentStateOf(tr.info().seats[1]) == 0);
    // Pon opens.
    tr.onCall(2, CallKind::Open);
    check("state: pon opens the hand",
          tr.info().seats[2].openMeldCount == 1 &&
              paymentStateOf(tr.info().seats[2]) == 1);
    // Kakan converts the pon: counts and openness unchanged.
    tr.onCall(2, CallKind::Kakan);
    check("state: kakan changes no counts",
          tr.info().seats[2].meldCount == 1 &&
              tr.info().seats[2].openMeldCount == 1);
    check("state: kakan keeps the hand open",
          paymentStateOf(tr.info().seats[2]) == 1);
    // Nukidora never opens and is not a meld.
    PublicTracker nk;
    nk.onNukidora(0);
    check("state: nuki is neither meld nor open",
          nk.info().seats[0].meldCount == 0 &&
              nk.info().seats[0].openMeldCount == 0 &&
              paymentStateOf(nk.info().seats[0]) == 0);
    // Riichi dominates: state 2 even for a closed hand, and even
    // for an open one (riichi is checked first).
    SeatPublicInfo closed;
    closed.riichi = true;
    check("state: riichi closed hand is state 2",
          paymentStateOf(closed) == 2);
    SeatPublicInfo openRiichi;
    openRiichi.riichi = true;
    openRiichi.openMeldCount = 1;
    openRiichi.meldCount = 1;
    check("state: riichi beats open", paymentStateOf(openRiichi) == 2);
}

// Nukidora must not leak into the tenpai model (audit fix 6 /
// GPT 2.2): pi reads meldCount, never nukiCount, so two public
// states differing only in nukidora give identical pi and p.
static void testNukiNotInPi() {
    SeatPublicInfo a, b;
    b.nukiCount = 3;
    Counts pub{}, own{};
    check("model: nuki does not change tenpaiProb",
          tenpaiProb(a, 30, 9) == tenpaiProb(b, 30, 9));
    check("model: nuki does not change dealInProb",
          dealInProb(a, pub, own, 30, 9, 13)
              == dealInProb(b, pub, own, 30, 9, 13));
}

static void testModelFixtures() {
    int bad = 0, badFinite = 0;
    for (const auto& fx : kDefenseFixtures) {
        SeatPublicInfo opp;
        opp.discardCounts = fx.oppRiver;
        opp.riichi = fx.oppRiichi;
        opp.meldCount = fx.oppMelds;
        for (int t = 0; t < kTileTypes; ++t)
            if (fx.oppPassed[t]) opp.passedAfterRiichi[t] = true;
        Counts pub = fx.pub, own = fx.own;
        const double pi = tenpaiProb(opp, fx.remainingDraws,
                                     fx.oppDraws);
        const TileDangerFeatures f =
            dangerFeatures(pub, own, opp, fx.tile);
        const double r = ronProbGivenTenpai(f);
        const double p = dealInProb(opp, pub, own, fx.remainingDraws,
                                    fx.oppDraws, fx.tile);
        // Finiteness / range are asserted explicitly: a NaN would
        // silently PASS the tolerance comparison below (every
        // comparison with NaN is false), so it must fail here
        // (audit fix 8).
        for (double v : {pi, r, p})
            if (!std::isfinite(v) || v < 0.0 || v > 1.0) ++badFinite;
        if (std::fabs(pi - fx.pi) > 1e-6
            || std::fabs(r - fx.r) > 1e-6
            || std::fabs(p - fx.p) > 1e-6)
            ++bad;
    }
    check("model: fixture outputs finite and within [0,1]",
          badFinite == 0);
    check("model: C++ matches Python on generated fixtures", bad == 0);
}

// Closure-2 (GPT reaudit 7.3): the C++ inference path over
// the payment table -- state/band indexing plus the honba
// addition -- against Python-predicted values emitted from
// the fit's table object (NOT read back from the generated
// C++ header, so this is not the header checking itself).
static void testPaymentFixtures() {
    int bad = 0;
    for (const auto& fx : kDefensePaymentFixtures) {
        const double got = expectedRonPayment(fx.dealer, fx.state,
                                              fx.band, fx.honba);
        if (!std::isfinite(got)
            || std::fabs(got - fx.expected) > 1e-9)
            ++bad;
    }
    check("payment: C++ matches Python on the fixture grid",
          bad == 0);
}

// ----------------------------------------------------------------
// Phase 4.1b: the common expected-loss evaluator
// (engine/defense_select.h). The evaluator must agree with the
// frozen primitives it aggregates, zero exactly-safe pairs per
// opponent only, add honba inside C exactly once, and flag
// invalid inputs instead of silently zeroing them.
// ----------------------------------------------------------------

static Counts handOf(std::initializer_list<const char*> names) {
    Counts c{};
    c.fill(0);
    for (const char* n : names) c[tileIndex(n)]++;
    return c;
}

static LossContext lossCtx(const PublicInfo& info, const Counts& pub,
                           const Counts& own) {
    LossContext ctx;
    ctx.info = &info;
    ctx.self = 0;
    ctx.dealer = 1;
    ctx.pub = pub;
    ctx.ownHand = own;
    ctx.remainingDraws = 40;
    ctx.honba = 0;
    ctx.doraBand = 0;
    return ctx;
}

static void testLossEvaluator() {
    const Counts own = handOf({"3p", "4p", "5p", "6p", "7p", "8p", "2s",
                               "3s", "4s", "6s", "7s", "8s", "9s", "9s"});
    PublicInfo info;
    info.seats[1].riichi = true; // dealer, riichi accepted
    info.seats[1].draws = 9;
    info.seats[2].draws = 11;
    Counts pub{};
    pub.fill(0);
    LossContext ctx = lossCtx(info, pub, own);
    ctx.honba = 2;
    ctx.doraBand = 1;
    const int t = tileIndex("5p");
    const DiscardRisk r = evaluateDiscardRisk(ctx, t);
    check("loss: valid on a plain snapshot", r.valid);
    const double p1 = dealInProb(info.seats[1], pub, own, 40, 9, t);
    const double p2 = dealInProb(info.seats[2], pub, own, 40, 11, t);
    const double c1 = expectedRonPayment(true, 2, 1, 2);
    const double c2 = expectedRonPayment(false, 0, 1, 2);
    check("loss: per-opponent p matches dealInProb",
          r.opp[1].p == p1 && r.opp[2].p == p2);
    check("loss: per-opponent C matches expectedRonPayment",
          r.opp[1].C == c1 && r.opp[2].C == c2);
    check("loss: L is the double-ron sum",
          std::fabs(r.L - (p1 * c1 + p2 * c2)) < 1e-9);
    check("loss: pAny is the independence approximation",
          std::fabs(r.pAny - (1.0 - (1.0 - p1) * (1.0 - p2))) < 1e-12);
    check("loss: states recorded",
          r.opp[1].state == 2 && r.opp[2].state == 0);
    check("loss: riichi opponent is dangerous", r.L > 0.0);
    LossContext ctx0 = ctx;
    ctx0.honba = 0;
    const DiscardRisk r0 = evaluateDiscardRisk(ctx0, t);
    check("loss: honba adds 200 each inside C",
          std::fabs((r.opp[1].C - r0.opp[1].C) - 400.0) < 1e-9);

    // One-sided genbutsu: seat 1 discarded the tile.
    PublicInfo infoG = info;
    infoG.seats[1].discardCounts[t] = 1;
    Counts pubG = pub;
    pubG[t] = 1;
    LossContext ctxG = lossCtx(infoG, pubG, own);
    ctxG.honba = 2;
    ctxG.doraBand = 1;
    const DiscardRisk rg = evaluateDiscardRisk(ctxG, t);
    check("loss: genbutsu zeroes only that opponent",
          rg.valid && rg.opp[1].p == 0.0 && rg.opp[1].L == 0.0 &&
              rg.opp[1].exactlySafe);
    check("loss: other side stands after genbutsu",
          rg.opp[2].L > 0.0 && std::fabs(rg.L - rg.opp[2].L) < 1e-9);
    check("loss: pAny collapses to the live side",
          std::fabs(rg.pAny - rg.opp[2].p) < 1e-12);
    // Both sides genbutsu.
    infoG.seats[2].discardCounts[t] = 1;
    pubG[t] = 2;
    LossContext ctxG2 = lossCtx(infoG, pubG, own);
    ctxG2.honba = 2;
    ctxG2.doraBand = 1;
    const DiscardRisk rg2 = evaluateDiscardRisk(ctxG2, t);
    check("loss: both-side genbutsu is zero",
          rg2.valid && rg2.L == 0.0 && rg2.pAny == 0.0);

    // Payment states through the evaluator: ankan-only is dama,
    // a pon is open.
    PublicInfo infoS;
    infoS.seats[1].meldCount = 1; // ankan only
    infoS.seats[2].meldCount = 1;
    infoS.seats[2].openMeldCount = 1; // pon
    const LossContext ctxS = lossCtx(infoS, pub, own);
    const DiscardRisk rs = evaluateDiscardRisk(ctxS, t);
    check("loss: ankan-only opponent priced as dama",
          rs.opp[1].state == 0 &&
              rs.opp[1].C == expectedRonPayment(true, 0, 0, 0));
    check("loss: pon opponent priced as open",
          rs.opp[2].state == 1 &&
              rs.opp[2].C == expectedRonPayment(false, 1, 0, 0));

    // Validation: invalid inputs are flagged, never zeroed.
    LossContext bad = ctx;
    bad.info = nullptr;
    check("loss: missing info invalid", !evaluateDiscardRisk(bad, t).valid);
    check("loss: tile out of range invalid",
          !evaluateDiscardRisk(ctx, -1).valid &&
              !evaluateDiscardRisk(ctx, kTileTypes).valid);
    LossContext badRd = ctx;
    badRd.remainingDraws = -1;
    check("loss: negative remainingDraws invalid",
          !evaluateDiscardRisk(badRd, t).valid);
    Counts pubOver = pub;
    pubOver[t] = 4; // unseen would go negative (own hand holds 1)
    const LossContext badU = lossCtx(info, pubOver, own);
    check("loss: negative unseen invalid",
          !evaluateDiscardRisk(badU, t).valid);
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const double inf = std::numeric_limits<double>::infinity();
    check("loss: value gate rejects NaN/inf/range",
          !defenseRiskValueOk(nan, 100.0) &&
              !defenseRiskValueOk(0.5, inf) &&
              !defenseRiskValueOk(1.5, 100.0) &&
              !defenseRiskValueOk(0.5, -1.0) &&
              defenseRiskValueOk(0.0, 0.0) &&
              defenseRiskValueOk(1.0, 8000.0));
    Counts pubD{};
    pubD.fill(0);
    check("loss: dora band clamps to 2+",
          publicDoraBand(pubD, {tileIndex("W")}, 5) == 2 &&
              publicDoraBand(pubD, {}, 0) == 0);
}

// ----------------------------------------------------------------
// Phase 4.2: the V = A - L selector. A is an input, so attack
// values are set relative to the frozen model's actual L for
// the fixture snapshot (premises asserted, not assumed).
// ----------------------------------------------------------------

static SelectorCandidate cand(int tile, double A, double wp, int id) {
    SelectorCandidate c;
    c.tile = tile;
    c.A = A;
    c.winProb = wp;
    c.actionId = id;
    return c;
}

static void testSelector() {
    const Counts own = handOf({"3p", "4p", "5p", "6p", "7p", "8p", "2s",
                               "3s", "4s", "6s", "7s", "8s", "9s", "9s"});
    const int tDanger = tileIndex("5p");
    const int tSafe = tileIndex("9s");
    const int tFill = tileIndex("3p");
    PublicInfo info;
    info.seats[1].riichi = true; // dealer in accepted riichi
    info.seats[1].draws = 10;
    info.seats[2].draws = 10;
    info.seats[1].discardCounts[tSafe] = 1;
    info.seats[2].discardCounts[tSafe] = 1;
    Counts pub{};
    pub.fill(0);
    pub[tSafe] = 2;
    const LossContext ctx = lossCtx(info, pub, own);
    const DiscardRisk rd = evaluateDiscardRisk(ctx, tDanger);
    check("selector fixture: dangerous tile has real loss",
          rd.valid && rd.L > 100.0);

    // FOLD_LIKE classification fixture (addendum section 2 --
    // replaces any fold-activation fixture): the V-argmax
    // differs from the attack reference, has strictly lower L,
    // is a global min-loss tile under threat, and sacrificed A;
    // the selection itself follows V alone.
    {
        SelectorInput in;
        in.loss = ctx;
        in.cands = {cand(tDanger, rd.L - 50.0, 0.30, 0),
                    cand(tSafe, 0.0, 0.10, 1),
                    cand(tFill, 0.0, 0.05, 2)};
        in.a0Tile = tDanger;
        const SelectionResult r = selectDiscard(in);
        check("selector: no fallback on a sane snapshot", !r.fallback);
        check("selector FOLD_LIKE: pick moves to the safe tile",
              r.selectedTile == tSafe);
        check("selector FOLD_LIKE: label",
              r.label == DefenseLabel::FoldLike);
        check("selector FOLD_LIKE: changed flags",
              r.changedVsA0 && r.changedVsRawAttack);
        check("selector FOLD_LIKE: attack reference is the danger tile",
              r.rawAttackBestTile == tDanger);
        check("selector FOLD_LIKE: deltas",
              std::fabs(r.deltaV - 50.0) < 1e-6 && r.deltaA > 0.0 &&
                  r.deltaL > 0.0);
        check("selector FOLD_LIKE: min-loss membership",
              r.selectedIsLossMin && r.minLossLegal == 0.0 &&
                  r.minLossLegalTile == tSafe);
        check("selector FOLD_LIKE: threat counted", r.threatCount == 1);
        check("selector FOLD_LIKE: invariant holds",
              !r.invariantViolated);
        DefenseCounters ctr;
        ctr.addSelection(r);
        check("selector FOLD_LIKE: counters",
              ctr.decisions == 1 && ctr.labelFoldLike == 1 &&
                  ctr.changedVsA0 == 1 && ctr.fallbacks == 0);
        // Trace smoke: same-schema JSONL line with the label.
        DefenseTraceContext tc;
        tc.source = "test";
        tc.seat = 0;
        tc.dealer = 1;
        const std::string line = selectionTraceJson(tc, r, nullptr);
        check("selector: trace line carries the label",
              line.find("\"type\":\"defense_decision\"") !=
                      std::string::npos &&
                  line.find("\"label\":\"FOLD_LIKE\"") !=
                      std::string::npos);
    }

    // Must-fix 4: validation mode is a real switch (the abort
    // itself is unreachable by construction -- that is the point
    // of the invariant); a normal selection under it proceeds
    // untouched.
    {
        SelectorInput in;
        in.loss = ctx;
        in.cands = {cand(tDanger, rd.L + 5000.0, 0.30, 0),
                    cand(tSafe, 0.0, 0.10, 1)};
        in.a0Tile = tDanger;
        defenseSetValidationMode(true);
        check("validation mode: switch on", defenseValidationMode());
        const SelectionResult r = selectDiscard(in);
        check("validation mode: normal selection unaffected",
              !r.fallback && !r.invariantViolated &&
                  r.selectedTile == tDanger);
        defenseSetValidationMode(false);
        check("validation mode: switch off", !defenseValidationMode());
    }

    // PUSH / UNCHANGED: the attack pick's margin dwarfs its loss.
    {
        SelectorInput in;
        in.loss = ctx;
        in.cands = {cand(tDanger, rd.L + 5000.0, 0.30, 0),
                    cand(tSafe, 0.0, 0.10, 1),
                    cand(tFill, 0.0, 0.05, 2)};
        in.a0Tile = tDanger;
        const SelectionResult r = selectDiscard(in);
        check("selector PUSH: attack pick stands",
              r.selectedTile == tDanger && !r.changedVsRawAttack &&
                  !r.changedVsA0);
        check("selector PUSH: label",
              r.label == DefenseLabel::PushUnchanged);
        check("selector PUSH: not safe vs threats",
              !r.selectedIsSafeVsThreats);
    }

    // SAFE_NATURAL: the attack pick is already exactly safe
    // against the threat opponent and stays.
    {
        SelectorInput in;
        in.loss = ctx;
        in.cands = {cand(tSafe, 5000.0, 0.30, 0),
                    cand(tDanger, 100.0, 0.20, 1)};
        in.a0Tile = tSafe;
        const SelectionResult r = selectDiscard(in);
        check("selector SAFE_NATURAL: label",
              r.selectedTile == tSafe &&
                  r.label == DefenseLabel::SafeNatural &&
                  r.selectedIsSafeVsThreats);
    }

    // MAWASHI: a loss-driven change to a tile that is NOT the
    // global min-loss tile. Under the fixture snapshot the
    // model's L orders 5p > 6s > 9s (genbutsu); the premises
    // are asserted from the model's own outputs.
    {
        const int tHi = tileIndex("5p");
        const int tMid = tileIndex("6s");
        const double Lhi = evaluateDiscardRisk(ctx, tHi).L;
        const double Lmid = evaluateDiscardRisk(ctx, tMid).L;
        check("selector MAWASHI fixture: L spread premise",
              Lhi > Lmid + 50.0 && Lmid > 0.0);
        SelectorInput in;
        in.loss = ctx;
        // V: hi = 100 (attack reference), mid = 150 (selected),
        // safe tile = 0 (the min-loss tile is not picked).
        in.cands = {cand(tHi, Lhi + 100.0, 0.30, 0),
                    cand(tMid, Lmid + 150.0, 0.20, 1),
                    cand(tSafe, 0.0, 0.10, 2)};
        in.a0Tile = tHi;
        const SelectionResult r = selectDiscard(in);
        check("selector MAWASHI: pick moves to the mid tile",
              r.selectedTile == tMid && r.rawAttackBestTile == tHi);
        check("selector MAWASHI: label",
              r.label == DefenseLabel::Mawashi &&
                  !r.selectedIsLossMin && r.deltaL > 0.0);
    }

    // Exact tie chain, L key: equal V, the safer tile wins on
    // L before winProb is consulted (the dangerous tile even
    // has the higher winProb and the higher A).
    {
        SelectorInput in;
        in.loss = ctx;
        in.cands = {cand(tSafe, 1000.0, 0.50, 0),
                    cand(tDanger, 1000.0 + rd.L, 0.90, 1)};
        in.a0Tile = tDanger;
        const SelectionResult r = selectDiscard(in);
        check("selector tie: L breaks the V tie",
              r.selectedTile == tSafe && r.decidedBy == TieKey::L &&
                  r.topTieCount == 2);
        check("selector tie: L-key change classifies FOLD_LIKE",
              r.label == DefenseLabel::FoldLike && r.selectedIsLossMin);
    }

    // Exact tie chain, safe-count recording and the winProb
    // key: two tiles exactly safe against both (plain)
    // opponents tie on V, L, pAny and -- both being safe
    // types -- on the remaining common-safe count as well
    // (removing one copy of a safe type always leaves
    // totalSafe - 1), so winProb decides. p == 0 also makes
    // the shadow coincide exactly.
    {
        const Counts own2 = handOf({"3p", "4p", "5p", "6p", "7p", "8p",
                                    "2s", "3s", "4s", "6s", "8s", "8s",
                                    "9s", "9s"});
        const int tA = tileIndex("9s");
        const int tB = tileIndex("8s");
        PublicInfo infoT;
        infoT.seats[1].draws = 8;
        infoT.seats[2].draws = 8;
        for (int q : {1, 2}) {
            infoT.seats[q].discardCounts[tA] = 1;
            infoT.seats[q].discardCounts[tB] = 1;
        }
        Counts pubT{};
        pubT.fill(0);
        pubT[tA] = 2;
        pubT[tB] = 2;
        const LossContext ctxT = lossCtx(infoT, pubT, own2);
        SelectorInput in;
        in.loss = ctxT;
        in.cands = {cand(tA, 1000.0, 0.50, 0), cand(tB, 1000.0, 0.40, 1)};
        in.a0Tile = tA;
        const SelectionResult r = selectDiscard(in);
        check("selector tie: safe counts recorded",
              r.cands[0].safeCount == 3 && r.cands[1].safeCount == 3);
        check("selector tie: winProb breaks the V tie",
              r.selectedTile == tA && r.decidedBy == TieKey::WinProb &&
                  r.topTieCount == 2);
        check("selector tie: zero-risk shadow agrees",
              !r.shadowChanged && r.shadowRegret == 0.0);
    }

    // Shadow: the pass-corrected form moves a pick the
    // production form keeps (addendum section 5 diagnostics).
    {
        SelectorInput in;
        in.loss = ctx;
        in.cands = {cand(tDanger, rd.L + 100.0, 0.30, 0),
                    cand(tSafe, 90.0, 0.10, 1)};
        in.a0Tile = tDanger;
        const SelectionResult r = selectDiscard(in);
        check("selector shadow: production keeps the attack pick",
              r.selectedTile == tDanger);
        check("selector shadow: corrected form moves to the safe tile",
              r.shadowChanged && r.shadowTile == tSafe &&
                  r.shadowRegret > 0.0);
    }

    // Fallbacks (addendum 6.4): invalid shared input -> the
    // recorded A0 pick, with a reason; never a silent zero.
    {
        SelectorInput in;
        in.loss = ctx;
        in.loss.info = nullptr;
        in.cands = {cand(tDanger, 100.0, 0.3, 0)};
        in.a0Tile = tDanger;
        const SelectionResult r = selectDiscard(in);
        check("selector fallback: missing info",
              r.fallback && r.selectedTile == tDanger &&
                  !r.fallbackReason.empty());
    }
    {
        SelectorInput in;
        in.loss = ctx;
        in.cands = {cand(tDanger,
                         std::numeric_limits<double>::quiet_NaN(), 0.3, 0)};
        in.a0Tile = tDanger;
        const SelectionResult r = selectDiscard(in);
        check("selector fallback: NaN attack value", r.fallback);
    }
    {
        SelectorInput in;
        in.loss = ctx;
        in.cands = {cand(tileIndex("1m"), 100.0, 0.3, 0)}; // not in hand
        in.a0Tile = tileIndex("1m");
        const SelectionResult r = selectDiscard(in);
        check("selector fallback: candidate not in hand", r.fallback);
    }
    {
        Counts pubOver{};
        pubOver.fill(0);
        pubOver[tDanger] = 4; // unseen would go negative
        SelectorInput in;
        in.loss = lossCtx(info, pubOver, own);
        in.cands = {cand(tDanger, 100.0, 0.3, 0)};
        in.a0Tile = tDanger;
        const SelectionResult r = selectDiscard(in);
        check("selector fallback: invalid risk is global", r.fallback);
    }
    {
        // Must-fix 1 (Codex phase-4 verification): a negative
        // opponent draw count reaches tenpaiProb unchecked
        // unless the shared validator rejects it.
        PublicInfo infoNeg = info;
        infoNeg.seats[1].draws = -1;
        SelectorInput in;
        in.loss = lossCtx(infoNeg, pub, own);
        in.cands = {cand(tDanger, 100.0, 0.3, 0)};
        in.a0Tile = tDanger;
        const SelectionResult r = selectDiscard(in);
        check("selector fallback: negative opponent draws", r.fallback);
        check("selector fallback: negative draws risk invalid",
              !evaluateDiscardRisk(in.loss, tDanger).valid);
    }
    {
        // Must-fix 1: the four-copy limit is checked for every
        // type, not just the priced candidate -- dangerFeatures
        // reads the neighbours' unseen counts (kabe spans
        // t-2..t+2). Here the candidate 5p is itself consistent
        // but its neighbour 3p is over-counted (4 public + 1 in
        // hand).
        Counts pubNb{};
        pubNb.fill(0);
        pubNb[tileIndex("3p")] = 4;
        SelectorInput in;
        in.loss = lossCtx(info, pubNb, own);
        in.cands = {cand(tDanger, 100.0, 0.3, 0)};
        in.a0Tile = tDanger;
        const SelectionResult r = selectDiscard(in);
        check("selector fallback: neighbour over-count", r.fallback);
    }
    {
        // Delta re-verification (Codex): the four-copy check
        // must be overflow-safe -- an INT_MAX-scale malformed
        // count must be rejected as invalid, not wrapped around
        // into a pass by a signed addition inside the validator.
        const int huge = std::numeric_limits<int>::max();
        Counts pubHuge{};
        pubHuge.fill(0);
        pubHuge[tileIndex("3p")] = huge;
        SelectorInput in;
        in.loss = lossCtx(info, pubHuge, own);
        in.cands = {cand(tDanger, 100.0, 0.3, 0)};
        in.a0Tile = tDanger;
        const SelectionResult r = selectDiscard(in);
        check("selector fallback: huge public count rejected",
              r.fallback &&
                  !evaluateDiscardRisk(in.loss, tDanger).valid);
        Counts ownHuge = own;
        ownHuge[tileIndex("3p")] = huge;
        SelectorInput in2;
        in2.loss = lossCtx(info, pub, ownHuge);
        in2.cands = {cand(tDanger, 100.0, 0.3, 0)};
        in2.a0Tile = tDanger;
        const SelectionResult r2 = selectDiscard(in2);
        check("selector fallback: huge hand count rejected",
              r2.fallback &&
                  !evaluateDiscardRisk(in2.loss, tDanger).valid);
    }

    // Kokushi screen as eligibility (filter-then-rank): fixture
    // A of the C1 screen tests -- discarding 2p leaves a
    // 9-type sole-led kokushi hand (blocked); 1m does not.
    {
        const Counts ownK = handOf({"1m", "9m", "1p", "9p", "1s", "9s",
                                    "E", "S", "W", "2p", "3p", "4p", "5s",
                                    "6s"});
        PublicInfo infoK;
        infoK.seats[1].draws = 5;
        infoK.seats[2].draws = 5;
        Counts pubK{};
        pubK.fill(0);
        LossContext ctxK = lossCtx(infoK, pubK, ownK);
        ctxK.remainingDraws = 55;
        const int tBlocked = tileIndex("2p");
        const int tOpen = tileIndex("1m");
        SelectorInput in;
        in.loss = ctxK;
        in.cands = {cand(tBlocked, 200000.0, 0.30, 0),
                    cand(tOpen, 100000.0, 0.30, 1),
                    cand(tileIndex("E"), 0.0, 0.10, 2)};
        in.a0Tile = tOpen;
        const SelectionResult r = selectDiscard(in);
        check("selector screen: blocked candidate marked",
              r.cands[0].blocked && !r.cands[0].eligible);
        check("selector screen: eligibility trumps raw A",
              r.rawAttackBestTile == tOpen && r.selectedTile == tOpen);
    }

    {
        // White pon. Treating the 11 concealed tiles as closed screens 8p.
        const Counts hand = handOf({"1m","9m","1p","2p","3p","8p","9p","1s","9s","E","S"});
        const int safe = tileIndex("8p"), danger = tileIndex("1p");
        PublicInfo threat;
        threat.seats[1].riichi = true;
        for (int seat : {1, 2}) {
            threat.seats[seat].draws = 10;
            threat.seats[seat].discardCounts[safe] = 1;
        }
        Counts visible{};
        visible[safe] = 2;
        visible[31] = 3;
        SelectorInput in;
        in.loss = lossCtx(threat, visible, hand);
        const auto risk = evaluateDiscardRisk(in.loss, danger);
        in.cands = {cand(safe, 0, 0, 0), cand(danger, risk.L / 2, 0, 1)};
        in.a0Tile = danger;
        const auto closed = selectDiscard(in);
        check("closed screen splits eligibility on open fixture",
              !closed.fallback && !closed.cands[0].eligible && closed.cands[1].eligible);
        in.fixedMelds = 1;
        const auto open = selectDiscard(in);
        check("open defense prefers safe 8p by A-L over higher attack",
              risk.valid && risk.L > 0 && !open.fallback &&
              open.rawAttackBestTile == danger && open.selectedTile == safe);
        for (const auto& candidate : open.cands) {
            Counts after = hand;
            --after[candidate.tile];
            check("open defense uses standard shanten without screen",
                  candidate.eligible && !candidate.blocked &&
                  candidate.shantenAfter == shantenStandardFor(after, 3));
        }
    }

    // All candidates blocked: eligibility falls back to all
    // candidates (the screen's return-0 rule), selection runs.
    // The hand holds 9 yaochu types as singles plus a pair of
    // W and pairs of the isolated middles 5p / 5s: every
    // discard leaves a sole-led kokushi hand at <= 9 yaochu
    // types (chiitoi stays gated off at <= 3 pairs, standard
    // shanten stays high with no sequences or taatsu).
    {
        const Counts ownK2 = handOf({"1m", "9m", "1p", "9p", "1s", "9s",
                                     "E", "S", "W", "W", "5p", "5p",
                                     "5s", "5s"});
        PublicInfo infoK;
        infoK.seats[1].draws = 5;
        infoK.seats[2].draws = 5;
        Counts pubK{};
        pubK.fill(0);
        LossContext ctxK = lossCtx(infoK, pubK, ownK2);
        ctxK.remainingDraws = 55;
        SelectorInput in;
        in.loss = ctxK;
        int id = 0;
        for (int t = 0; t < kTileTypes; ++t) {
            if (ownK2[t] == 0) continue;
            in.cands.push_back(cand(
                t, t == tileIndex("E") ? 100000.0 : 0.0, 0.10, id++));
        }
        in.a0Tile = tileIndex("E");
        const SelectionResult r = selectDiscard(in);
        bool allBlocked = true, allEligible = true;
        for (const auto& c : r.cands) {
            if (!c.blocked) allBlocked = false;
            if (!c.eligible) allEligible = false;
        }
        check("selector screen: all-blocked fixture premise", allBlocked);
        check("selector screen: all-blocked keeps all eligible",
              allEligible && !r.fallback &&
                  r.selectedTile == tileIndex("E"));
    }
}

// ----------------------------------------------------------------
// Must-fix 6 (Codex phase-4 verification): the prescribed
// decisive pAny and safe-count tie cases. Through the fitted
// model these keys cannot be constructed end to end: an exact
// L tie with differing pAny would need an exact algebraic
// coincidence among sigmoid outputs, and the safe-count key
// provably cannot decide after L/pAny (a both-safe candidate
// has L = pAny = 0, so any candidate tying it on both keys is
// both-safe itself and leaves the same remaining safe count).
// The chain is therefore pinned directly on the production
// comparator with synthetic candidates here, and end to end
// through scanRiichi's injected-value fixtures in
// testRiichiScan.
// ----------------------------------------------------------------

static SelectorCandidate chainCand(int tile, double V, double L,
                                   double pAny, int safeCount,
                                   double wp, int id) {
    SelectorCandidate c;
    c.tile = tile;
    c.V = V;
    c.V1 = V;
    c.risk.L = L;
    c.risk.pAny = pAny;
    c.safeCount = safeCount;
    c.winProb = wp;
    c.actionId = id;
    return c;
}

static void testTieChain() {
    const int tA = tileIndex("5p");
    const int tB = tileIndex("9s");
    // Decisive pAny: V and L exactly tied; the lower-pAny
    // candidate wins even though it is worse on BOTH later
    // keys (safe count and winProb) -- pinning pAny's position.
    {
        const SelectorCandidate lo =
            chainCand(tA, 1000.0, 300.0, 0.10, 0, 0.10, 0);
        const SelectorCandidate hi =
            chainCand(tB, 1000.0, 300.0, 0.25, 9, 0.90, 1);
        check("tie chain: pAny decides after an exact V/L tie",
              defenseChainBefore(lo, hi, false) &&
                  !defenseChainBefore(hi, lo, false));
    }
    // Decisive safe count: V, L and pAny exactly tied; the
    // higher remaining safe count wins even with the lower
    // winProb -- pinning the safe-count key before winProb.
    {
        const SelectorCandidate more =
            chainCand(tA, 1000.0, 300.0, 0.10, 4, 0.10, 0);
        const SelectorCandidate fewer =
            chainCand(tB, 1000.0, 300.0, 0.10, 1, 0.90, 1);
        check("tie chain: safe count decides after V/L/pAny tie",
              defenseChainBefore(more, fewer, false) &&
                  !defenseChainBefore(fewer, more, false));
    }
    // Addendum section 3, fixture (i), pinned at L = 0 exactly
    // (delta re-verification of must-fix 6): with no loss on
    // either side, an exact V tie is STILL decided by pAny,
    // then by the safe count -- the chain keys act at L = 0,
    // which is why ON is not required to reproduce A0 there.
    {
        const SelectorCandidate lo =
            chainCand(tA, 1000.0, 0.0, 0.10, 0, 0.10, 0);
        const SelectorCandidate hi =
            chainCand(tB, 1000.0, 0.0, 0.25, 9, 0.90, 1);
        check("tie chain at L=0: pAny decides after an exact V tie",
              defenseChainBefore(lo, hi, false) &&
                  !defenseChainBefore(hi, lo, false));
    }
    {
        const SelectorCandidate more =
            chainCand(tA, 1000.0, 0.0, 0.10, 4, 0.10, 0);
        const SelectorCandidate fewer =
            chainCand(tB, 1000.0, 0.0, 0.10, 1, 0.90, 1);
        check("tie chain at L=0: safe count decides after V/pAny tie",
              defenseChainBefore(more, fewer, false) &&
                  !defenseChainBefore(fewer, more, false));
    }
    // The shadow chain keys on V1, not V.
    {
        SelectorCandidate a = chainCand(tA, 0.0, 0.0, 0.0, 0, 0.0, 0);
        SelectorCandidate b = chainCand(tB, 100.0, 0.0, 0.0, 0, 0.0, 1);
        a.V1 = 500.0;
        b.V1 = 400.0;
        check("tie chain: shadow keys on V1",
              defenseChainBefore(a, b, true) &&
                  defenseChainBefore(b, a, false));
    }
}

// ----------------------------------------------------------------
// Phase 4.3: the riichi V scan math (addendum section 4) -- pure
// injected-value fixtures, independent of the model.
// ----------------------------------------------------------------

static RiichiCandidateEval rc(int tile, double A_reach, double q,
                              double A_dama, double L, double pAny,
                              int id) {
    RiichiCandidateEval c;
    c.tile = tile;
    c.A_reach = A_reach;
    c.q = q;
    c.A_dama = A_dama;
    c.L = L;
    c.pAny = pAny;
    c.actionId = id;
    return c;
}

static void testRiichiScan() {
    const int t = tileIndex("5p");
    // Deposit term: D = (1 - pAny) * 1000 * (1 - q); the GPT
    // plan's T16 numbers (pAny 0.2, q 0.4 -> 480).
    {
        auto r = scanRiichi({rc(t, 5000.0, 0.4, 4000.0, 0.0, 0.2, 0)},
                            0.0, 0.0, tileIndex("9s"), tileIndex("9s"));
        check("riichi: deposit term matches T16 arithmetic",
              std::fabs(r.cands[0].D - 480.0) < 1e-9);
        check("riichi: qualified and declared",
              r.cands[0].qualified && r.declare && r.tile == t);
    }
    // Same-tile loss purely through the deposit: q = 0.5 makes
    // D = 500 exceed the riichi EV gain of 200.
    {
        auto r = scanRiichi({rc(t, 5000.0, 0.5, 4800.0, 0.0, 0.0, 0)},
                            0.0, 0.0, tileIndex("9s"), tileIndex("9s"));
        check("riichi: deposit can veto same-tile",
              !r.cands[0].qualified && !r.declare);
    }
    // Global dama upset: same-tile win, but a different dama
    // discard's V is higher -- no declaration.
    {
        auto r = scanRiichi({rc(t, 5000.0, 0.9, 4800.0, 0.0, 0.0, 0)},
                            4950.0, 4950.0, tileIndex("9s"),
                            tileIndex("9s"));
        check("riichi: global dama upset blocks declaration",
              r.cands[0].qualified && !r.declare);
    }
    // Safer alternative riichi tile wins the scan.
    {
        const int t2 = tileIndex("9s");
        auto r = scanRiichi({rc(t, 6000.0, 0.9, 5000.0, 800.0, 0.0, 0),
                             rc(t2, 5800.0, 0.9, 5000.0, 100.0, 0.0, 1)},
                            5000.0, 5000.0, tileIndex("1m"),
                            tileIndex("1m"));
        check("riichi: safer alternative tile chosen",
              r.declare && r.tile == t2);
    }
    // Must-fix 6: decisive pAny in the scan chain. q = 1 makes
    // D = 0 for both candidates, so V_reach ties exactly and L
    // ties; the lower-pAny candidate is chosen.
    {
        const int t2 = tileIndex("9s");
        auto r = scanRiichi({rc(t, 6000.0, 1.0, 4000.0, 500.0, 0.30, 0),
                             rc(t2, 6000.0, 1.0, 4000.0, 500.0, 0.10, 1)},
                            5000.0, 5000.0, tileIndex("1m"),
                            tileIndex("1m"));
        check("riichi tie: pAny breaks the V/L tie",
              r.declare && r.tile == t2);
    }
    // Must-fix 6: decisive safe count in the scan chain (V, L,
    // pAny and q all tied; only the safe count differs).
    {
        const int t2 = tileIndex("9s");
        RiichiCandidateEval a =
            rc(t, 6000.0, 1.0, 4000.0, 500.0, 0.10, 0);
        RiichiCandidateEval b =
            rc(t2, 6000.0, 1.0, 4000.0, 500.0, 0.10, 1);
        a.safeCount = 1;
        b.safeCount = 5;
        auto r = scanRiichi({a, b}, 5000.0, 5000.0, tileIndex("1m"),
                            tileIndex("1m"));
        check("riichi tie: safe count breaks the tie",
              r.declare && r.tile == t2);
    }
    // Addendum section 3, fixture (i), at L = 0 (delta
    // re-verification of must-fix 6): the same two decisive
    // keys with no loss on either candidate -- q = 1 makes
    // D = 0, so V_reach ties exactly at L = 0 and the chain
    // keys below V decide.
    {
        const int t2 = tileIndex("9s");
        auto r = scanRiichi({rc(t, 6000.0, 1.0, 4000.0, 0.0, 0.30, 0),
                             rc(t2, 6000.0, 1.0, 4000.0, 0.0, 0.10, 1)},
                            5000.0, 5000.0, tileIndex("1m"),
                            tileIndex("1m"));
        check("riichi tie at L=0: pAny breaks the V tie",
              r.declare && r.tile == t2);
    }
    {
        const int t2 = tileIndex("9s");
        RiichiCandidateEval a =
            rc(t, 6000.0, 1.0, 4000.0, 0.0, 0.10, 0);
        RiichiCandidateEval b =
            rc(t2, 6000.0, 1.0, 4000.0, 0.0, 0.10, 1);
        a.safeCount = 1;
        b.safeCount = 5;
        auto r = scanRiichi({a, b}, 5000.0, 5000.0, tileIndex("1m"),
                            tileIndex("1m"));
        check("riichi tie at L=0: safe count breaks the tie",
              r.declare && r.tile == t2);
    }
    // Ties go to dama at both stages (strict wins only).
    {
        auto r = scanRiichi({rc(t, 5000.0, 1.0, 4000.0, 0.0, 0.0, 0)},
                            5000.0, 5000.0, tileIndex("9s"),
                            tileIndex("9s"));
        check("riichi: global tie goes to dama", !r.declare);
        auto r2 = scanRiichi({rc(t, 4800.0, 1.0, 4800.0, 0.0, 0.0, 0)},
                             0.0, 0.0, tileIndex("9s"), tileIndex("9s"));
        check("riichi: same-tile tie is not qualified",
              !r2.cands[0].qualified && !r2.declare);
    }
    // Per-candidate failure excludes only that candidate.
    {
        RiichiCandidateEval bad = rc(t, 5000.0, 0.9, 4000.0, 0.0, 0.0, 0);
        bad.A_reach = std::numeric_limits<double>::quiet_NaN();
        const int t2 = tileIndex("9s");
        auto r = scanRiichi(
            {bad, rc(t2, 5000.0, 0.9, 4000.0, 0.0, 0.0, 1)}, 4500.0,
            4500.0, tileIndex("1m"), tileIndex("1m"));
        check("riichi: failed candidate excluded, scan proceeds",
              r.evalFailures == 1 && r.declare && r.tile == t2);
        DefenseCounters ctr;
        ctr.addRiichiScan(r);
        check("riichi: counters",
              ctr.riichiScans == 1 && ctr.riichiDeclares == 1 &&
                  ctr.riichiCandidateEvalFailures == 1);
        check("riichi: failure reason recorded (scan-side)",
              r.cands[0].failReason == "A_reach non-finite");
    }
    // Must-fix 4: a caller-marked failure keeps its reason, and
    // the trace marks the candidate's computed fields
    // unavailable (null) instead of printing default zeroes.
    {
        RiichiCandidateEval bad =
            rc(t, 5000.0, 0.9, 4000.0, 0.0, 0.0, 0);
        bad.evalOk = false;
        bad.failReason = "evaluateHand threw";
        bad.A_reach = std::numeric_limits<double>::quiet_NaN();
        bad.q = std::numeric_limits<double>::quiet_NaN();
        auto r = scanRiichi({bad}, 0.0, 0.0, tileIndex("9s"),
                            tileIndex("9s"));
        check("riichi: caller failure reason preserved",
              r.evalFailures == 1 &&
                  r.cands[0].failReason == "evaluateHand threw");
        SelectionResult sel;
        DefenseTraceContext tc;
        tc.source = "test";
        tc.seat = 0;
        tc.dealer = 1;
        const std::string line = selectionTraceJson(tc, sel, &r);
        check("riichi trace: failure marked unavailable, not zero",
              line.find("\"eval_ok\":false") != std::string::npos &&
                  line.find("\"fail_reason\":\"evaluateHand threw\"") !=
                      std::string::npos &&
                  line.find("\"A_reach\":null") != std::string::npos &&
                  line.find("\"V_reach\":null") != std::string::npos &&
                  line.find("\"D\":null") != std::string::npos);
    }
    // Must-fix 4: a whole-decision fallback traces the FALLBACK
    // label (not the default PUSH/UNCHANGED) and, when the
    // caller supplies it, the actual legacy action mode.
    {
        SelectionResult fb;
        fb.fallback = true;
        fb.fallbackReason = "test invalid input";
        DefenseTraceContext tc;
        tc.source = "test";
        tc.seat = 0;
        tc.dealer = 1;
        const std::string plain = selectionTraceJson(tc, fb, nullptr);
        check("trace: fallback label, no action yet",
              plain.find("\"label\":\"FALLBACK\"") != std::string::npos &&
                  plain.find("\"fallback_action\":null") !=
                      std::string::npos);
        const std::string withAction =
            selectionTraceJson(tc, fb, nullptr, "reach");
        check("trace: fallback action mode recorded",
              withAction.find("\"fallback_action\":\"reach\"") !=
                  std::string::npos);
    }

    // The shadow re-runs same-tile qualification (addendum
    // section 5, correction 2): production qualifies and
    // declares; under V1 the same tile no longer qualifies.
    {
        const double q = 1.0 - 600.0 / 700.0; // D = 600 at pAny 0.3
        auto r = scanRiichi({rc(t, 4700.0, q, 4000.0, 0.0, 0.3, 0)},
                            4050.0, 2700.0, tileIndex("9s"),
                            tileIndex("9s"));
        check("riichi shadow: production declares",
              r.cands[0].qualified && r.declare);
        check("riichi shadow: qualification re-run flips the mode",
              !r.cands[0].qualifiedShadow && !r.shadowDeclare &&
                  r.shadowModeChanged && r.shadowTileChanged);
    }
    // p == 0 everywhere: the shadow procedure coincides.
    {
        auto r = scanRiichi({rc(t, 5000.0, 0.4, 4000.0, 0.0, 0.0, 0)},
                            4300.0, 4300.0, tileIndex("9s"),
                            tileIndex("9s"));
        check("riichi shadow: zero-risk shadow agrees",
              r.declare && r.shadowDeclare &&
                  !r.shadowModeChanged && !r.shadowTileChanged);
    }
}

static void testPhase5() {
    PublicInfo info;
    auto& opp = info.seats[1];
    const Counts own = handOf({"3p","4p","5p"});
    auto ctx = lossCtx(info, {}, own);
    std::vector<Phase5Candidate> c{{11,1,true},{12,2,false},{13,0,false}};
    auto pick = [&](int legacy = 13, bool screen = true) {
        return selectPhase5Fallback(ctx, c, legacy, screen);
    };
    auto r = pick();
    check("phase5 no threat", r.valid && !r.scored() && r.selectedTile == 13);
    opp.meldCount = 2;
    check("phase5 two ankan", phase5Threat(opp) && !defenseThreat(opp));
    opp.openMeldCount = 1;
    check("phase5 pon + ankan", phase5Threat(opp) && !defenseThreat(opp));
    auto safe = [&](int t) {
        ctx.pub[t] = 2;
        for (int p : {1,2}) info.seats[p].discardCounts[t] = 1;
    };
    safe(11);
    r = pick();
    check("phase5 unique beats screen", r.scored() && r.selectedTile == 11 &&
          r.changed && r.screenConflict && r.tieCount == 1 && *r.minLoss == 0 &&
          r.risks[2].opp[2].L > 0);
    DefenseCounters counters;
    counters.addPhase5Fallback(Phase5Path::SimHighShanten, r);
    check("phase5 counters", counters.phase5[0].changed == 1 &&
          counters.phase5[0].screenConflict == 1 && counters.phase5[1].enter == 0);
    safe(12);
    check("phase5 screen within tie", pick().selectedTile == 12 && !pick().screenConflict);
    check("phase5 bot rank", pick(13, false).selectedTile == 11);
    check("phase5 tied legacy", pick(11).selectedTile == 11 && !pick(11).changed);
    c[1].kokushiBlocked = true;
    check("phase5 all minima blocked", pick().selectedTile == 11 && pick().screenConflict);
    safe(13);
    r = pick(12);
    check("phase5 all equal", r.allEqual && r.allZero && r.tieCount == 3 && !r.changed);
    check("phase5 invalid legacy", !pick(20).valid);
    c.push_back(c.front());
    check("phase5 duplicate", !pick().valid);
    c.back().tile = 34;
    check("phase5 range", !pick().valid);
    c.pop_back();
    check("phase5 empty", !selectPhase5Fallback(ctx, {}, 13, true).valid);
    ctx.honba = -1;
    r = pick();
    const auto line = phase5TraceJson({"bot", 7, 0}, Phase5Path::RootNonFinite, r, 12);
    check("phase5 degraded", !r.valid && !r.reason.empty() && r.selectedTile == 13 &&
          !r.minLoss && r.risks.empty() && line.find("\"min_loss\":null") != std::string::npos &&
          line.find("\"loss\":null,\"A\":null,\"V\":null") != std::string::npos &&
          line.find("\"old_a0prime_tile\":12") != std::string::npos);
}

int main() {
    testPhase5();
    testExactSafety();
    testTrackerBasics();
    testTrackerDraws();
    testPassRecording();
    testKakanExclusion();
    testModelStructural();
    testModelMonotonicity();
    testPayment();
    testPaymentState();
    testNukiNotInPi();
    testModelFixtures();
    testPaymentFixtures();
    testLossEvaluator();
    testSelector();
    testTieChain();
    testRiichiScan();
    std::printf("test_defense: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
