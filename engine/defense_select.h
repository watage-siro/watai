#pragma once

// Defense D1, phase 4: the common expected-loss evaluator, the
// V = A - L discard selector, and the riichi V scan -- shared by
// the simulator and the mjai bot so both make the identical
// defense decision from the identical public snapshot
// (docs/defense-phase4-integration-contract.md, as amended by
// docs/defense-phase4-rulings-2026-12-10.md, which governs where
// the two differ).
//
// Layering: this module consumes the frozen phase-3 primitives
// in engine/defense.h (dealInProb / expectedRonPayment /
// paymentStateOf / publicDoraCount) and the attack evaluator's
// root output (engine/ev.h DiscardEv). It holds no state and
// consults no hidden information: every input is public
// information at the pre-discard snapshot.
//
//   p_i(t) = dealInProb(...)          (per opponent)
//   C_i    = expectedRonPayment(...)  (honba added inside it;
//                                      kyotaku never included;
//                                      rho is baked into the
//                                      table -- never re-applied)
//   L(t)   = sum_i p_i(t) * C_i       (double ron is additive;
//                                      no independence assumption)
//   p_any  = 1 - (1 - p_1)(1 - p_2)  (independence APPROXIMATION,
//                                      auxiliary only: tie-breaks,
//                                      the riichi deposit term and
//                                      the shadow formula -- never
//                                      a substitute for L)
//   V(t)   = A(t) - L(t)              (production form)
//   V1(t)  = (1 - p_any) * A(t) - L(t)  (shadow only, addendum
//                                      section 5: computed from
//                                      the same trace data, never
//                                      fed back into selection)

#include <array>
#include <optional>
#include <string>
#include <vector>

#include "defense.h"
#include "ev.h"
#include "shanten.h"

namespace sanma {

// Shared diagnostic threat predicate (rulings addendum section
// 6.1), pinned identically on both sides for LOG CLASSIFICATION
// ONLY: it feeds threat_count, is_safe_vs_threats, the FOLD_LIKE
// condition and 4.5 stratification. It never gates p or L (both
// are computed for every opponent regardless) and it does NOT
// replace either caller's EvContext::opponentPressure
// construction (those disagree with each other and stay
// untouched -- they are inputs to the attack EV's gamma).
// Note the deliberate difference from the pi model's meldCount
// feature (which includes ankan): here ankan and nukidora do
// NOT count -- openMeldCount is the phase-3 open-meld notion.
inline bool defenseThreat(const SeatPublicInfo& opp) {
    return opp.riichi || opp.openMeldCount >= 2;
}

// ----------------------------------------------------------------
// 4.1b: common expected-loss evaluator
// ----------------------------------------------------------------

struct OpponentLoss {
    double p = 0.0;   // dealInProb vs this opponent
    double C = 0.0;   // expectedRonPayment vs this opponent
    double L = 0.0;   // p * C
    int state = 0;    // paymentStateOf: 0 dama / 1 open / 2 riichi
    bool exactlySafe = false; // structural zero vs this opponent
};

struct DiscardRisk {
    std::array<OpponentLoss, 3> opp{}; // by seat; self entry unused
    double L = 0.0;                    // sum over the two opponents
    double pAny = 0.0;                 // independence approximation
    bool valid = false; // every input and output checked (below)
};

// Everything the loss evaluator needs, all of it public
// information at the pre-discard snapshot (contract section 5.2):
//   info           -- per-seat public info (riichi, melds, draws)
//   pub            -- every publicly known tile by type (the
//                     caller's visible-count construction: each
//                     physical tile counted exactly once)
//   ownHand        -- the discarder's closed hand BEFORE the
//                     discard (3n+2, drawn tile included), so
//                     unseen(t) = 4 - pub[t] - ownHand[t] counts
//                     the candidate's own copies
//   remainingDraws -- drawable tiles remaining at the decision,
//                     after our draw (labeler: 54 - tsumo events)
//   honba          -- current honba (expectedRonPayment adds
//                     200 x honba inside C; never add elsewhere)
//   doraBand       -- publicDoraCount banded to 0 / 1 / 2+
struct LossContext {
    const PublicInfo* info = nullptr;
    int self = -1;
    int dealer = -1;
    Counts pub{};
    Counts ownHand{};
    int remainingDraws = 0;
    int honba = 0;
    int doraBand = 0;
};

// publicDoraCount banded to 0 / 1 / 2+ for expectedRonPayment.
int publicDoraBand(const Counts& pub,
                   const std::vector<int>& indicators, int totalNuki);

// Value gate for one opponent's (p, C): p finite and within
// [0, 1], C finite and >= 0. An invalid value is NEVER silently
// replaced by zero anywhere in this module (addendum 6.4).
bool defenseRiskValueOk(double p, double C);

// Expected loss of discarding `tileType` under `ctx`. Exactly-
// safe pairs are structural zeros for THAT opponent only; the
// other opponent's loss stands. The result's `valid` is false
// when any input is missing/out of range or any computed value
// fails defenseRiskValueOk / finiteness -- the caller treats an
// invalid result as a whole-decision fallback trigger (6.4),
// never as zero loss.
DiscardRisk evaluateDiscardRisk(const LossContext& ctx, int tileType);

// ----------------------------------------------------------------
// 4.2: the V = A - L selector (single re-ranking, addendum 2)
// ----------------------------------------------------------------

struct SelectorCandidate {
    int tile = -1;
    double A = 0.0;      // root attack EV (DiscardEv::ev)
    double winProb = 0.0; // root winProb (DiscardEv::winProb)
    int actionId = 0;    // index into the caller's evals vector
    // Filled by selectDiscard():
    bool eligible = false; // kokushi-screen survivor (filter step)
    bool blocked = false;  // kokushiRootScreenBlocks(after-hand)
    DiscardRisk risk;
    double V = 0.0;         // A - L (production)
    double V1 = 0.0;        // (1 - pAny) * A - L (shadow)
    double correction = 0.0; // pAny * A (shadow correction term)
    int safeCount = 0; // remaining common-safe physical count (3.4)
    int shantenAfter = 0;
    std::array<bool, 3> safeVs{}; // exactly-safe per seat (pre-discard)
};

enum class DefenseLabel {
    PushUnchanged, // selected == attack reference, not safe-vs-threats
    SafeNatural,   // selected == attack reference, safe vs threats
    Mawashi,       // loss-driven change (FOLD_LIKE excluded)
    FoldLike,      // loss-driven change to a global min-loss tile
                   // under threat with A sacrificed (addendum 6.3)
    OtherChange,   // change with L(selected) == L(reference)
};

const char* defenseLabelName(DefenseLabel label);

// Which key of the addendum section-3 chain first separated the
// winner from the other top-V candidates (diagnostics only).
enum class TieKey {
    None = 0, // no exact V tie at the top (decided by V itself)
    L = 1,
    PAny = 2,
    SafeCount = 3,
    WinProb = 4,
    Tile = 5,
    ActionId = 6,
};

struct SelectionResult {
    bool fallback = false; // invalid shared input -> A0 pick (6.4)
    std::string fallbackReason; // names the invalid quantity
    std::vector<SelectorCandidate> cands; // input order, filled in
    int selectedIndex = -1;   // into cands (the A0 pick on fallback)
    int selectedTile = -1;
    int rawAttackBestIndex = -1; // A-order argmax over eligible set
    int rawAttackBestTile = -1;
    int a0Tile = -1; // the caller's A0 pick (recorded, not derived)
    bool changedVsA0 = false;
    bool changedVsRawAttack = false;
    double deltaA = 0.0; // A(ref) - A(sel), ref = raw attack best
    double deltaL = 0.0; // L(ref) - L(sel)
    double deltaV = 0.0; // deltaL - deltaA
    double minLossLegal = 0.0;    // min L over ALL candidates (T)
    double minLossEligible = 0.0; // min L over the eligible set
    int minLossLegalTile = -1;    // chain-restricted representative
    int minLossEligibleTile = -1;
    bool selectedIsLossMin = false; // L(sel) == minLossLegal exactly
    bool selectedIsSafeVsThreats = false;
    int threatCount = 0;
    DefenseLabel label = DefenseLabel::PushUnchanged;
    int topTieCount = 1; // eligible candidates at the maximal V
    TieKey decidedBy = TieKey::None;
    int shadowIndex = -1; // V1 argmax under the full chain
    int shadowTile = -1;
    double shadowRegret = 0.0; // V1(shadow pick) - V1(production pick)
    bool shadowChanged = false;
    // L(sel) > L(ref) with sel != ref is impossible on the normal
    // path (addendum 6.3); set when observed (validation signal).
    bool invariantViolated = false;
};

struct SelectorInput {
    LossContext loss;
    std::vector<SelectorCandidate> cands; // one per evals entry
    int a0Tile = -1; // the caller's A0 (screen) pick tile
    int fixedMelds = 0; // positive excludes special hands
};

// The addendum section-3 within-mode chain as a standalone
// comparison (exposed for the tie fixtures, must-fix 6): exact
// comparisons only -- V (V1 when shadow) desc, L asc, pAny asc,
// remaining common-safe physical count desc, winProb desc,
// tile asc, actionId asc.
bool defenseChainBefore(const SelectorCandidate& x,
                        const SelectorCandidate& y, bool shadow);

// The shared normal-discard selection. Pure: same inputs -> same
// result on both callers. Steps (addendum sections 2/3/5/6):
//   1. validate the shared inputs; on any invalid value, return
//      the recorded A0 pick with fallback set (never a silent
//      zero, never a per-candidate patch);
//   2. kokushi screen as ELIGIBILITY (filter-then-rank): blocked
//      candidates are ineligible when a non-blocked candidate
//      exists; when every candidate is blocked, all are eligible
//      (mirrors kokushiScreenPick's return-0 fallback);
//   3. rank eligible candidates by the exact section-3 chain
//      (V desc, L asc, pAny asc, remaining common-safe physical
//      count desc, winProb desc, tile asc, actionId asc -- exact
//      comparisons, no epsilon anywhere);
//   4. compute the trace quantities and the exclusive label
//      (section 6.2/6.3) and the shadow pick (section 5).
SelectionResult selectDiscard(const SelectorInput& in);

// Whole-decision fallback result for an invalid input the
// CALLER detected before selectDiscard could run (addendum
// 6.4; delta re-verification of must-fix 2: a non-finite root
// candidate reported by evaluateDiscardsEv). Same shape as
// selectDiscard's own fallback -- the recorded A0 pick, a
// reason naming the invalid quantity, no classification --
// so both callers record and trace it identically. With an
// empty candidate list and a0Tile == -1 (every root candidate
// invalid), selectedTile stays -1 here; the caller overwrites
// it with the legacy action actually taken before tracing,
// exactly as on the selectDiscard fallback path.
SelectionResult defenseInvalidInputFallback(const SelectorInput& in,
                                            const std::string& why);

// ----------------------------------------------------------------
// 4.3: riichi V scan math (addendum section 4)
// ----------------------------------------------------------------

// One legal riichi candidate tile, evaluated by the caller: the
// aligned (effective-T) riichi evaluation supplies A_reach and
// q; A_dama is the aligned dama value (the root A(t) when the
// callers' per-candidate construction matches, per addendum 4);
// L / pAny / safeCount come from the selector's per-candidate
// risk for the same tile. evalOk == false marks a per-candidate
// evaluation failure (exception / non-finite): the candidate is
// excluded from the scan and counted, nothing else is affected.
struct RiichiCandidateEval {
    int tile = -1;
    int actionId = 0;
    double A_reach = 0.0;
    double q = 0.0; // aligned riichi winProb
    double A_dama = 0.0;
    double L = 0.0;
    double pAny = 0.0;
    int safeCount = 0;
    bool evalOk = true;
    // Why the evaluation failed (must-fix 4): set by the caller
    // when it marks evalOk == false, or by scanRiichi when its
    // own validation rejects the values. Recorded in the trace;
    // an excluded candidate's computed fields are unavailable
    // (null in the trace), never default zeroes.
    std::string failReason;
    // Filled by scanRiichi():
    double D = 0.0;       // (1 - pAny) * 1000 * (1 - q)
    double Vreach = 0.0;  // A_reach - L - D
    double Vdama = 0.0;   // A_dama - L
    double V1reach = 0.0; // (1 - pAny) * A_reach - L - D
    double V1dama = 0.0;  // (1 - pAny) * A_dama - L
    bool qualified = false;       // production same-tile win
    bool qualifiedShadow = false; // shadow same-tile win
};

struct RiichiScanResult {
    bool declare = false;
    int tile = -1; // chosen riichi tile when declare
    double bestVreach = 0.0; // max V_reach over qualified candidates
    bool shadowDeclare = false;
    int shadowTile = -1;
    // Final-action comparison (addendum 5, correction 2): the
    // shadow procedure's final action (its riichi tile, or its
    // dama pick when it does not declare) vs the production one.
    bool shadowModeChanged = false; // declare vs not differs
    bool shadowTileChanged = false; // final discard tile differs
    int evalFailures = 0;
    std::vector<RiichiCandidateEval> cands; // input order, filled in
};

// The riichi scan. Qualification is a STRICT same-tile win
// (V_reach(t) > V_dama(t), both from the aligned comparison),
// then a STRICT global win over the best eligible dama V
// (bestDamaV = the selector pick's V; bestDamaV1 its shadow
// counterpart). A tie at either stage goes to dama. The shadow
// re-runs the whole procedure under V1 scores (same D) before
// final actions are compared. prodDamaTile / shadowDamaTile are
// the two procedures' dama picks, for the final-action compare.
RiichiScanResult scanRiichi(std::vector<RiichiCandidateEval> cands,
                            double bestDamaV, double bestDamaV1,
                            int prodDamaTile, int shadowDamaTile);

// Validation mode (addendum 6.3): the L(selected) >
// L(reference) case is impossible on the normal path and is
// ASSERTED in validation mode -- it aborts the process instead
// of only setting SelectionResult::invariantViolated. The sim
// wires this to --validate; default off everywhere else.
void defenseSetValidationMode(bool on);
bool defenseValidationMode();

// ----------------------------------------------------------------
// Counters and trace (addendum section 6 / contract U6)
// ----------------------------------------------------------------

// Always-on counters, identical meaning on both callers. The
// bypass counters record decisions that never reach the shared
// selector (high-shanten bypass, evaluator fallbacks, nuki,
// post-riichi tsumogiri): phase 4 keeps those paths' behavior
// and only counts them (phase 5 scope).
// Nuki targeting and phase-5 fallback activation only. Ankan counts.
// Never use this predicate to restrict the opponents priced in p or L.
inline bool phase5Threat(const SeatPublicInfo& s) {
    return s.riichi || s.meldCount >= 2;
}

enum class Phase5Path { SimHighShanten, SimEvEmpty, BotEvEmpty, RootNonFinite, Count };

struct Phase5Candidate {
    int tile;
    int heuristicRank;
    bool kokushiBlocked;
};

struct Phase5Result {
    bool valid = false;
    std::string reason;
    int threatCount = 0;
    int legacyTile = -1, selectedTile = -1;
    std::optional<double> minLoss;
    int tieCount = 0;
    bool allEqual = false, allZero = false, screenConflict = false, changed = false;
    std::vector<Phase5Candidate> candidates;
    std::vector<DiscardRisk> risks; // candidate order, empty unless scored
    bool scored() const { return valid && minLoss.has_value(); }

    // The heuristic leader breaks L ties. For mixed roots the comparison
    // instead uses the surviving pipeline's discard, including a reach discard.
    void compareRootLegacy(int tile) {
        legacyTile = tile;
        if (!scored()) selectedTile = tile;
        changed = selectedTile != legacyTile;
    }
};

// Reuse the legacy total order, including dora and red protection.
std::vector<Phase5Candidate> phase5Rank(std::vector<DiscardEval> evals,
    int seatWind, int roundWind, const std::vector<int>& dora,
    const std::vector<int>& protectedTypes);

Phase5Result selectPhase5Fallback(const LossContext& ctx,
    const std::vector<Phase5Candidate>& candidates, int legacyPickTile,
    bool screenApplies);

struct Phase5Counts {
    long enter = 0, threat = 0, scored = 0, degraded = 0, changed = 0;
    long tie = 0, allEqual = 0, screenConflict = 0;
};

struct DefenseCounters {
    std::array<Phase5Counts, static_cast<int>(Phase5Path::Count)> phase5{};
    long riichiAnkan = 0, riichiNuki = 0, riichiAnkanSuukaikan = 0;
    void addPhase5Fallback(Phase5Path path, const Phase5Result& r);
    std::string phase5Json() const;

    long decisions = 0; // shared-selector runs (ON normal path)
    long fallbacks = 0; // whole-decision A0 fallbacks (6.4)
    long changedVsA0 = 0;
    long changedVsRawAttack = 0;
    long labelPushUnchanged = 0;
    long labelSafeNatural = 0;
    long labelMawashi = 0;
    long labelFoldLike = 0;
    long labelOtherChange = 0;
    long shadowChanged = 0; // shadow discard pick != production pick
    long topTies = 0;       // decisions with an exact V tie at the top
    long invariantViolations = 0;
    long riichiScans = 0;
    long riichiDeclares = 0;
    long riichiCandidateEvalFailures = 0;
    long riichiShadowModeChanges = 0;
    long riichiShadowTileChanges = 0;
    long bypassHighShanten = 0;
    long evFallbacks = 0; // evals empty / exception -> heuristic pick
    long nukiDecisions = 0;
    long tsumogiriDecisions = 0; // post-riichi forced discards

    void addSelection(const SelectionResult& r);
    void addRiichiScan(const RiichiScanResult& r);
};

// One JSONL trace line for one ON-path decision (the selection,
// plus the riichi scan when it ran). Same schema on both
// callers; emission is flag-gated by the callers, the counters
// above are not.
struct DefenseTraceContext {
    const char* source = ""; // "sim" / "bot"
    long decisionIndex = -1; // caller-side running index
    int seat = -1;
    int dealer = -1;
    int honba = 0;
    int remainingDraws = 0;
};

std::string phase5TraceJson(const DefenseTraceContext& tc, Phase5Path path,
    const Phase5Result& r, int oldA0PrimeTile = -1);

// fallbackAction (must-fix 2): on a whole-decision fallback
// the callers emit the trace only after the legacy decision is
// known, passing the adjusted SelectionResult (selectedTile =
// the actual legacy discard) plus the legacy action's mode,
// "dahai" or "reach"; nullptr on the normal path.
std::string selectionTraceJson(const DefenseTraceContext& tc,
                               const SelectionResult& sel,
                               const RiichiScanResult* riichi,
                               const char* fallbackAction = nullptr);

} // namespace sanma
