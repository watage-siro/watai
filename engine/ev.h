#pragma once

#include <array>
#include <cstddef>
#include <vector>

#include "score.h"
#include "shanten.h"

namespace sanma {

// One-player expected-value (EV) discard evaluation (Phase 2 core).
//
// Model (v1): the player is alone. Each turn they draw from the wall
// (probability proportional to remaining copies: 4 - hand - visible
// - path river), win by tsumo if the draw completes the hand
// (scored menzen via scoreHand), otherwise discard so the resulting
// hand's shanten does not exceed the pre-draw hand's shanten,
// choosing the discard with the highest recursive EV. Memoized DP
// over (hand counts, path river, turns). Draws are without
// replacement (redesign stage 1, 2026-12-08): the tenpai closed
// form depletes the pool by one non-winning tile per elapsed draw
// (hypergeometric baseline), and discards chosen inside the
// lookahead leave the pool and join the path river, so a simulated
// discard can neither be redrawn nor be ronned later on that path.
// See README for the full list of simplifications and the scaling
// approximations (Top-K discard pruning, root tier caps on T).

struct EvParams {
    double ippatsuProb = 0.20;     // P(ippatsu | win) in riichi mode
    double uraDoraExpected = 0.9;  // expected ura-dora han in riichi mode

    // Discard-side Top-K pruning (approximation): inside the DP, at
    // states whose shanten is >= topKFromShanten, only the topK
    // discards -- ranked by a keep-score (ukeire x100 plus dora /
    // yakuhai holding bonuses), ties by ukeire then lower tile
    // index -- among those achieving the minimum shanten are
    // expanded. topK <= 0 disables pruning.
    int topK = 3;
    int topKFromShanten = 2;

    // Root tier caps on the lookahead T (approximation), applied by
    // evaluateHand / evaluateDiscardsEv from the root hand's shanten:
    //   shanten 0 or less: T unchanged (closed form)
    //   shanten 1:         T <= tierCapShanten1
    //   shanten 2:         T <= tierCapShanten2
    //   shanten >= 3:      T <= shanten + tierHighSlack (shallow DP)
    // The 1-/2-shanten caps double as the fair comparison horizons
    // for root shanten-back candidates (see evaluateDiscardsEv):
    // 0-vs-1 compares at T <= 9, 1-vs-2 at T <= 6.
    int tierCapShanten1 = 9;
    int tierCapShanten2 = 6;
    int tierHighSlack = 2;

    // Root discard comparison only: use a common T=6 when minSh >= 2
    // and at least one candidate would otherwise use a longer horizon.
    // Default ON since 2026-12-11 after the speed and strength gates passed.
    // Opt out with sim_run --ev-no-common-turn-cap or bot --no-common-turn-cap.
    bool commonTurnCapEnabled = true;

    // Use one root horizon for all discards, based on the best
    // post-discard shanten. The cap above can further limit it.
    // Default ON since 2026-12-11 by user decision: the 2x2
    // measurement (seed 20261214) did not confirm non-inferiority
    // (D-C -3.22pt, one-sided 95% lower bound -10.13pt vs -5pt
    // criterion), but the speed gate passed (p99 10.45s) and the
    // user adopted it for horizon fairness. Opt out with sim_run
    // --ev-no-common-turn or bot --no-common-turn.
    bool commonTurnEnabled = true;

    // Bounded flat DP memo: 2^cachePow2 entries, ~64 B each
    // (two 128-bit keys + four doubles: ev, win prob and its
    // tsumo/ron split). Evictions only cost recomputation;
    // results stay exact for a fixed (visible, ctx, params).
    int cachePow2 = 21;

    // Survival discount gamma (Phase 2 batch B; consult Q4): the
    // probability that one of our turns passes without an opponent
    // ending the kyoku (their tsumo / ron on each other / etc.).
    // Applied to every transition that moves to turns-1 (recursive
    // branches, the self loop, and the tenpai closed form via
    // r = gamma * (1 - q)); wins scored on the current draw are NOT
    // discounted. gamma = 1 disables it and reproduces the previous
    // values bit-for-bit. EvContext::opponentPressure selects
    // gammaPressure instead of gamma.
    double gamma = 0.92;
    double gammaPressure = 0.85;

    // Turn-dependent survival (structural follow-up to the
    // calibration in tools/calibration-results.md): the per-turn
    // hazard is not constant over a kyoku -- late in the kyoku the
    // opponents are likelier to have a hand ready, so a transition
    // whose absolute turn (EvContext::junme plus the depth within
    // the evaluation) reaches gammaLateFromTurn uses the Late
    // survival values instead. When gammaLate == gamma and
    // gammaPressureLate == gammaPressure the model reduces to the
    // constant-gamma one.
    double gammaLate = 0.86;
    double gammaPressureLate = 0.78;
    int gammaLateFromTurn = 7;

    // Ron-win model (Phase 2 batch B; consult Q5): inside the
    // tenpai closed form only (DP states stay tsumo-only; tenpai
    // values reached inside the DP pick ron up through value()),
    // each winning tile also carries a per-round ron chance: the
    // two opponents together discard a specific remaining copy with
    // probability ~ ronAlpha * tileOutFactor(tile) per copy, capped
    // per tile (ronTileCap) and in total (ronTotalCap). Ron chances
    // are conditioned on not winning by tsumo on our own draw first
    // (q = qT + (1 - qT) * qR), so tsumo and ron never double-count.
    // ronModel = false (or ronAlpha = ronAlphaRiichi = 0)
    // reproduces the previous values exactly. Ron scores are
    // computed WITHOUT honba: ScoreContext has no honba field.
    bool ronModel = true;
    double ronAlpha = 0.055;       // per copy per round, dama/open
    double ronAlphaRiichi = 0.028; // per copy per round, we riichi
    double ronFactorTerminalHonor = 1.30; // 1/9 and honors
    double ronFactorEdge = 1.10;          // 2 / 8
    double ronFactorMiddle = 0.85;        // 3..7
    double ronFactorDora = 0.60; // dora tiles and the 5p/5s types
    double ronTileCap = 0.18;    // per winning tile per round
    double ronTotalCap = 0.45;   // summed ron probability cap

    // Root shanten-back in evaluateDiscardsEv (batch A); disable to
    // evaluate only the plain per-discard values.
    bool enableShantenBack = true;
    // Root tier caps on T (above); disable to always use the full
    // requested horizon.
    bool tierCapsEnabled = true;
};

// Shared by the DP and the shadow's last opponent discards.
double ronTileOutFactor(int tile, const std::vector<int>& indicators, const EvParams& params);

struct EvContext {
    int seatWind = 27;  // tile index: 27=E (dealer), 28=S, 29=W
    int roundWind = 27; // tile index
    std::vector<int> doraIndicators; // tile indices
    int nukidora = 0; // nukied Norths (each is 1 dora)
    int redFives = 0; // total reds in closed tiles and melds
    // Riichi mode: the hand is (or becomes, after the evaluated
    // discard) riichi-locked: tsumogiri only, wins scored with
    // riichi + ippatsu/ura expectation (EvParams).
    bool riichi = false;
    // We are furiten for the evaluated hand's waits: the ron part
    // of the tenpai closed form is skipped (tsumo is unaffected).
    // This flag covers temporary / riichi furiten, which block ron
    // on every wait.
    bool furiten = false;
    // Our own discards so far, by tile type. If a tile that
    // completes the evaluated hand is among them, we are in river
    // furiten: ron is blocked on every wait, so the win aggregate
    // suppresses the whole ron part (the tsumo part is unaffected
    // everywhere). Corrected from a per-tile skip in audit
    // 2026-12-08, P1-1.
    Counts ownDiscards{};
    // An opponent has declared riichi or has >= 2 open melds:
    // selects EvParams::gammaPressure over EvParams::gamma.
    bool opponentPressure = false;
    // Own draws already taken this kyoku at the evaluated state
    // (the state's own turn counter; the next draw is number
    // junme + 1). Anchors the turn-dependent survival discount:
    // a transition out of a state reached at depth d of an
    // evaluation sits at absolute turn junme + d.
    int junme = 0;
    // hand is closed only: 3n+1 or 3n+2, n = 4 - melds.size().
    // redFives counts closed + melds (including called reds). visible
    // already includes every meld tile once. Never add them again.
    // Any fixed set forces standard shanten. Only open sets disable
    // riichi. More than four throws std::invalid_argument.
    std::vector<Meld> melds;
    // Red copies by type in the closed tiles only. Supply for melded
    // discard roots so a forced red discard reduces redFives.
    Counts closedReds{};
};

int evShanten(const Counts& hand, const EvContext& ctx);

struct EvResult {
    double ev = 0.0;      // expected points won within T draws
    double winProb = 0.0; // probability of winning within T draws
    // Channel decomposition of winProb (post-redesign batch A,
    // 2026-12-08): winProbTsumo is the probability mass credited to
    // wins on our own draws, winProbRon the mass credited to ron
    // wins on opponents' discards (the tenpai ron model). Their sum
    // equals winProb up to floating-point association. The split
    // exists so calibration can compare predicted vs realized per
    // channel (competing risks) instead of only in total.
    double winProbTsumo = 0.0;
    double winProbRon = 0.0;
};

struct DiscardEv {
    int tile = -1;
    double ev = 0.0;
    double winProb = 0.0;
    double winProbTsumo = 0.0; // see EvResult
    double winProbRon = 0.0;
};

// Optional diagnostics from one evaluate* call (filled only when a
// non-null EvStats* is passed). Counters are maintained inline by
// the cache, so requesting stats costs nothing measurable.
struct EvStats {
    std::size_t cacheCapacity = 0;    // flat memo entries allocated
    std::size_t cacheEntriesUsed = 0; // entries occupied at the end
    std::size_t cacheInserts = 0;     // insert calls (incl. overwrites)
    std::size_t cacheEvictions = 0;   // inserts that displaced an entry
    std::size_t cacheProbes = 0;      // flat memo lookups (batch C3)
    std::size_t cacheHits = 0;        // lookups that found an entry
};

// Fast shanten for 13/14-tile hands (table-driven standard form +
// the engine's chiitoi/kokushi closed forms). Equivalent to
// shanten() there (validated in tests); other sizes fall back to
// shanten(). Used by the evaluator, whose inner loop is
// shanten-bound.
int shantenFast(const Counts& c);

// Gated counterpart of shantenFast: identical to shantenGated()
// (validated in tests), with the same 13/14-tile fast path and a
// fallback to shantenGated() for other sizes. This is the shanten
// oracle for DECISIONS inside the evaluator: with the chiitoi gate
// closed, pair completions do not lower the DP's shanten, so the
// search never steers toward a chiitoi line the gate forbids. The
// gate is a pure function of the counts (pair count and standard
// shanten both are), so the DP memo keys -- hand counts plus turns
// -- stay sound: two states with equal counts have equal gates.
// Note gated == ungated on every complete (14-tile, shanten -1)
// hand, so win detection through the gated oracle is exact:
// standard and kokushi completions are never gated, and a chiitoi
// completion always counts via the gate's exception (chiitoi <= 0
// is never gated out -- a completed chiitoi whose pairs also form
// sequences can have standard shanten as low as 1, so the bare
// pairs/standard condition alone would NOT open the gate for it).
int shantenFastGated(const Counts& c);

// Improving copies excluding the hand and its fixed melds (no other visibility).
int evUkeireTotal(const Counts& c, const EvContext& ctx);

// Standard only, including off-size hands (0..14 tiles, 0..4 copies
// per type, target 0..4). Counts are unchecked on the fast path.
int shantenStandardFastFor(const Counts& c, int target);

// Value of a 3n+1 (waiting) hand over the next `turns` own draws
// (subject to the EvParams tier cap for the hand's shanten, unless
// tierCapsEnabled is false). Tenpai values include ron wins when
// EvParams::ronModel is on, and all values are discounted by the
// survival factor EvParams::gamma per turn passed.
// `visible` counts tiles known to be unavailable (pond, indicators).
EvResult evaluateHand(const Counts& hand, const Counts& visible,
                      const EvContext& ctx, const EvParams& params,
                      int turns, EvStats* stats = nullptr);

// Shared horizon for the discards of a 3n+2 root hand. Turns are clamped
// to 31. With commonTurnEnabled, use the requested (clamped) horizon
// if tiers are off. With tiers on, cap it by tierCapShanten1 for
// minSh <= 0, tierCapShanten2 for minSh == 1, or the normal tier for
// minSh >= 2. If commonTurnCapEnabled is also on, cap it at 6 for
// minSh >= 2. With only commonTurnCapEnabled, return 6 when minSh >= 2
// and any candidate's tier horizon exceeds 6. Return -1 when no shared
// horizon applies or there are no discards.
// For minSh >= 7, with tiers on the common horizon is
// tierTurns(minSh) = min(turns, minSh + tierHighSlack) (default slack 2),
// using the clamped turns. With both flags on it is further capped at 6.
// Any effective horizon is at most the requested turns.
//
// A legal 14-tile sanma root cannot have minSh >= 7. Since
// shantenFastGated takes the minimum of standard and kokushi (and
// sometimes chiitoi), such a root could contain neither a meld nor two
// disjoint pairs/incomplete sequences: a discard can preserve either
// pattern and give standard shanten <= 6. It could contain at most six
// distinct terminals/honors, or five with a pair, since kokushi shanten
// is 13 minus distinct terminals/honors minus the pair bonus. These
// counts can be preserved by discarding a simple tile (an all-terminal/
// honor root of 14 tiles already has two pairs or a triplet in sanma).
// At most one pair is possible, so at least eight tiles must be simples.
// Each suit can have at most three mutually disconnected simples in
// ranks 2 through 8 (ranks must differ by at least three). Four simples
// in each suit therefore give two disjoint pairs/incomplete sequences.
// Five simples in one suit also suffice: if all connections intersect,
// they form a star (four disconnected leaves/other tiles) or a triangle
// with two isolated tiles. A triangle of equal ranks is a triplet.
// Otherwise its span is at least one, and the two isolated tiles add
// gaps of at least three each, exceeding the total available span of six.
int commonRootTurns(const Counts& hand, int turns, const EvParams& params);
// excludeTile omits a forbidden discard (kuikae) from horizon selection.
int commonRootTurns(const Counts& hand, const EvContext& ctx, int turns,
                    const EvParams& params, int excludeTile = -1);

// Latency metadata. minSh and commonTurns are the minimum discard
// shanten and the shared horizon reported by evaluateDiscardsEv.
bool commonRootTurnCapTriggered(int minSh, int turns, const EvParams& params,
                                int commonTurns);

// Value of every legal discard of a 3n+2 hand (the `turns` draws are
// still ahead after the discard; each resulting hand is subject to
// the EvParams tier cap for its own shanten). Root-only shanten-back:
// when a discard landing one shanten above the minimum plausibly
// buys wait width or hand value (see the implementation), the
// minimum-shanten group and the back group are compared at one fair
// horizon (the tier cap of the deeper group: tierCapShanten1 for a
// 0-vs-1 comparison, tierCapShanten2 for 1-vs-2) instead of their
// unequal tier caps; with tierCapsEnabled = false the full requested
// horizon is used for both groups. A shared horizon from
// commonRootTurns takes precedence over the candidate-specific horizons.
// Each candidate is evaluated
// with its own discard reflected in the inputs: the discarded
// tile counts as visible (one fewer copy drawable) and as an own
// discard (a resulting hand waiting on it is river-furiten),
// matching the per-candidate correction the riichi decision
// applies to evaluateHand. Sorted by ev desc, then
// winProb desc, then tile index asc (deterministic).
//
// Optional metadata (defense phase 4, rulings addendum section
// 4 -- a narrow, explicit exception to the repo plan's "ev.cpp
// unchanged" rule for phase 4): when `effTurns` is non-null it
// is filled, per tile type, with the horizon actually used for
// that candidate, or -1 for types not in hand. Optional
// `commonTurns` reports the shared horizon from commonRootTurns,
// or -1 when it does not apply. Requesting either
// output has no effect on evaluation.
//
// `rootInvalid` (delta re-verification of must-fix 2) is the
// opt-in failure channel for the addendum 6.4 boundary: when
// non-null, entries with a non-finite ev / winProb are dropped
// BEFORE the sort (a NaN would violate the comparator's strict
// weak ordering) and *rootInvalid reports whether any were
// dropped, so the caller can route the whole decision to the
// recorded A0 fallback -- a single invalid candidate is a
// global failure, never a silent per-candidate erase. The
// fallback's A0 reference is A0' (addendum section 10): the
// legacy pipeline over the returned finite survivors. When
// null (every OFF / legacy caller), the historical behavior is
// preserved exactly: entries flow into the sort untouched.
std::vector<DiscardEv> evaluateDiscardsEv(const Counts& hand,
                                          const Counts& visible,
                                          const EvContext& ctx,
                                          const EvParams& params,
                                          int turns,
                                          EvStats* stats = nullptr,
                                          std::array<int, kTileTypes>*
                                              effTurns = nullptr,
                                          bool* rootInvalid = nullptr,
                                          int* commonTurns = nullptr);

// ---- Root-level hand-building policies (post-redesign batch C1) ----
//
// Kokushi entry screen (developer ruling, 2026-12-08): kokushi is
// pursued from >= 10 distinct yaochu types; at <= 9 types it must
// not LEAD root discard decisions. The screen lives at the root
// only -- the DP still values kokushi lines inside the lookahead,
// and kokushi tenpai / completion is never masked (the predicate
// below is false whenever kokushi shanten <= 0, mirroring the
// chiitoi gate's <= 0 exception). Batch B measured why: 88% of
// kokushi first-commitments in the screening logs landed at <= 9
// types, where the evaluator's implied kokushi win probability is
// 0.0-0.1% (SIM frame) against the developer's 4.9-9.4% full-kyoku
// benchmarks -- inside its truncated frame the evaluator was
// pursuing the yakuman payoff size, not the probability.

// True when a 3n+1 hand is "kokushi-led and weak": kokushi is the
// sole decision-shanten leader (strictly below standard and below
// gate-effective chiitoi) with at most 9 distinct yaochu types,
// and kokushi is not already tenpai or complete (shanten >= 1).
bool kokushiRootScreenBlocks(const Counts& hand13);

// Index into `evals` (evaluateDiscardsEv output for the 3n+2
// `hand`) of the discard to play under the root screen: the first
// entry whose resulting hand is not blocked; index 0 when every
// entry is blocked (a hand with no non-kokushi route keeps its
// evaluator pick); -1 when `evals` is empty.
int kokushiScreenPick(const Counts& hand,
                      const std::vector<DiscardEv>& evals);

// Kyushu kyuhai policy (batch C1, kept simple per the developer's
// "start simple" note): at the first draw the abort is declared
// when the hand fails the kokushi root screen badly -- exactly 9
// distinct yaochu types (the eligibility floor: >= 9 kinds is the
// engine's legality condition, and > 9 kinds is outside the
// screen because pursuing kokushi from 10 types is sanctioned)
// AND no competing route is close: the best non-kokushi decision
// shanten (standard form, with chiitoi counted only when its gate
// is open) is >= 5. Engine legality (first draw, no calls made,
// >= 9 kinds) is the caller's check; this predicate is the policy
// part only, over the 3n+2 hand including the drawn tile.
bool kyushuKyuhaiPolicy(const Counts& hand);

} // namespace sanma
