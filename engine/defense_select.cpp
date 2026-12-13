#include "defense_select.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <iomanip>
#include <sstream>

namespace sanma {

namespace {
bool g_defenseValidation = false;
} // namespace

void defenseSetValidationMode(bool on) { g_defenseValidation = on; }
bool defenseValidationMode() { return g_defenseValidation; }

namespace {

bool countsNonNegative(const Counts& c) {
    for (int t = 0; t < kTileTypes; ++t)
        if (c[t] < 0) return false;
    return true;
}

// Shared-input validation for the loss context (addendum 6.4:
// a missing supply field or an out-of-range shared quantity is
// a whole-decision fallback trigger, never a silent zero).
bool lossContextOk(const LossContext& ctx, std::string& why) {
    if (ctx.info == nullptr) {
        why = "missing public info";
        return false;
    }
    if (ctx.self < 0 || ctx.self >= 3) {
        why = "self seat out of range";
        return false;
    }
    if (ctx.dealer < 0 || ctx.dealer >= 3) {
        why = "dealer seat out of range";
        return false;
    }
    if (ctx.remainingDraws < 0) {
        why = "remainingDraws negative";
        return false;
    }
    if (ctx.honba < 0) {
        why = "honba invalid (negative or missing supply)";
        return false;
    }
    if (ctx.doraBand < 0 || ctx.doraBand > 2) {
        why = "dora band out of range";
        return false;
    }
    if (!countsNonNegative(ctx.pub)) {
        why = "negative public count";
        return false;
    }
    if (!countsNonNegative(ctx.ownHand)) {
        why = "negative hand count";
        return false;
    }
    // Per-seat supply the model itself reads: tenpaiProb
    // consumes each opponent's draws (oppDraws / 19) and meld
    // counts, and dangerFeatures reads the discard histories --
    // a negative value in any of them would flow into the model
    // unchecked (Codex phase-4 verification, must-fix 1).
    for (int q = 0; q < 3; ++q) {
        const SeatPublicInfo& s = ctx.info->seats[q];
        if (s.draws < 0 || s.dahaiCount < 0 || s.meldCount < 0 ||
            s.openMeldCount < 0 || s.nukiCount < 0) {
            why = "negative seat counter";
            return false;
        }
        if (!countsNonNegative(s.discardCounts)) {
            why = "negative discard count";
            return false;
        }
    }
    // The four-copy limit must hold for EVERY type, not just
    // the candidate being priced: dangerFeatures reads unseen
    // counts of the candidate's neighbours (the kabe shapes
    // span t-2..t+2), so an over-counted neighbour distorts the
    // model exactly as an over-counted candidate does.
    // Overflow-safe form (Codex delta re-verification): both
    // counts are known non-negative at this point (checked
    // above), so comparing pub[t] against 4 - ownHand[t]
    // decides the same limit without ever adding two untrusted
    // ints -- a malformed INT_MAX-scale count would wrap the
    // sum negative and slip past an additive check.
    for (int t = 0; t < kTileTypes; ++t)
        if (ctx.pub[t] > 4 - ctx.ownHand[t]) {
            why = "public + hand count exceeds four copies";
            return false;
        }
    return true;
}

std::string fmtD(double v) {
    if (!std::isfinite(v)) return "null";
    char buf[40];
    std::snprintf(buf, sizeof buf, "%.17g", v);
    return buf;
}

} // namespace

// ----------------------------------------------------------------
// 4.1b: common expected-loss evaluator
// ----------------------------------------------------------------

int publicDoraBand(const Counts& pub,
                   const std::vector<int>& indicators, int totalNuki) {
    const int n = publicDoraCount(pub, indicators, totalNuki);
    if (n < 0) return 0;
    return n > 2 ? 2 : n;
}

bool defenseRiskValueOk(double p, double C) {
    return std::isfinite(p) && p >= 0.0 && p <= 1.0 &&
           std::isfinite(C) && C >= 0.0;
}

DiscardRisk evaluateDiscardRisk(const LossContext& ctx, int tileType) {
    DiscardRisk out;
    std::string why;
    if (!lossContextOk(ctx, why)) return out;
    if (tileType < 0 || tileType >= kTileTypes) return out;
    // unseen(t) must not go negative: pub + ownHand can never
    // exceed the four physical copies in a real snapshot.
    if (4 - ctx.pub[tileType] - ctx.ownHand[tileType] < 0) return out;

    double prodPass = 1.0; // prod_i (1 - p_i) for p_any
    double totalL = 0.0;
    bool ok = true;
    for (int q = 0; q < 3; ++q) {
        if (q == ctx.self) continue;
        const SeatPublicInfo& opp = ctx.info->seats[q];
        OpponentLoss ol;
        ol.exactlySafe = exactlySafeAgainst(opp, tileType);
        ol.state = paymentStateOf(opp);
        ol.p = dealInProb(opp, ctx.pub, ctx.ownHand,
                          ctx.remainingDraws, opp.draws, tileType);
        ol.C = expectedRonPayment(q == ctx.dealer, ol.state,
                                  ctx.doraBand, ctx.honba);
        ol.L = ol.p * ol.C;
        if (!defenseRiskValueOk(ol.p, ol.C) || !std::isfinite(ol.L))
            ok = false;
        out.opp[q] = ol;
        totalL += ol.L;
        prodPass *= (1.0 - ol.p);
    }
    out.L = totalL;
    out.pAny = 1.0 - prodPass;
    if (!std::isfinite(out.L) || out.pAny < 0.0 || out.pAny > 1.0)
        ok = false;
    out.valid = ok;
    return out;
}

// ----------------------------------------------------------------
// 4.2: the V = A - L selector
// ----------------------------------------------------------------

const char* defenseLabelName(DefenseLabel label) {
    switch (label) {
    case DefenseLabel::PushUnchanged: return "PUSH/UNCHANGED";
    case DefenseLabel::SafeNatural: return "SAFE_NATURAL";
    case DefenseLabel::Mawashi: return "MAWASHI";
    case DefenseLabel::FoldLike: return "FOLD_LIKE";
    case DefenseLabel::OtherChange: return "OTHER_CHANGE";
    }
    return "UNKNOWN";
}

// The addendum section-3 within-mode chain, exact comparisons
// only (no epsilon anywhere): V desc, L asc, pAny asc,
// remaining common-safe physical count desc, winProb desc, tile
// asc, actionId asc. With shadow=true the first key is V1.
bool defenseChainBefore(const SelectorCandidate& x,
                        const SelectorCandidate& y, bool shadow) {
    const double vx = shadow ? x.V1 : x.V;
    const double vy = shadow ? y.V1 : y.V;
    if (vx != vy) return vx > vy;
    if (x.risk.L != y.risk.L) return x.risk.L < y.risk.L;
    if (x.risk.pAny != y.risk.pAny) return x.risk.pAny < y.risk.pAny;
    if (x.safeCount != y.safeCount) return x.safeCount > y.safeCount;
    if (x.winProb != y.winProb) return x.winProb > y.winProb;
    if (x.tile != y.tile) return x.tile < y.tile;
    return x.actionId < y.actionId;
}

namespace {

// The existing attack order (evaluateDiscardsEv's sort): A desc,
// winProb desc, tile asc, actionId asc.
bool attackBefore(const SelectorCandidate& x, const SelectorCandidate& y) {
    if (x.A != y.A) return x.A > y.A;
    if (x.winProb != y.winProb) return x.winProb > y.winProb;
    if (x.tile != y.tile) return x.tile < y.tile;
    return x.actionId < y.actionId;
}

// Representative of a min-loss set: the first member under the
// section-3 chain restricted to the set (pAny asc -> safe count
// desc -> winProb desc -> tile asc -> actionId asc).
bool minLossBefore(const SelectorCandidate& x, const SelectorCandidate& y) {
    if (x.risk.pAny != y.risk.pAny) return x.risk.pAny < y.risk.pAny;
    if (x.safeCount != y.safeCount) return x.safeCount > y.safeCount;
    if (x.winProb != y.winProb) return x.winProb > y.winProb;
    if (x.tile != y.tile) return x.tile < y.tile;
    return x.actionId < y.actionId;
}

int argmaxEligible(const std::vector<SelectorCandidate>& cands, bool shadow,
                   bool attackOrder) {
    int best = -1;
    for (int i = 0; i < static_cast<int>(cands.size()); ++i) {
        if (!cands[i].eligible) continue;
        if (best < 0) {
            best = i;
            continue;
        }
        const bool before = attackOrder
                                ? attackBefore(cands[i], cands[best])
                                : defenseChainBefore(cands[i],
                                                     cands[best], shadow);
        if (before) best = i;
    }
    return best;
}

} // namespace

SelectionResult defenseInvalidInputFallback(const SelectorInput& in,
                                            const std::string& why) {
    SelectionResult res;
    res.a0Tile = in.a0Tile;
    res.cands = in.cands;
    res.fallback = true;
    res.fallbackReason = why;
    res.selectedTile = in.a0Tile;
    for (int i = 0; i < static_cast<int>(res.cands.size()); ++i)
        if (res.cands[i].tile == in.a0Tile) {
            res.selectedIndex = i;
            res.rawAttackBestIndex = i;
            res.rawAttackBestTile = in.a0Tile;
        }
    return res;
}

SelectionResult selectDiscard(const SelectorInput& in) {
    SelectionResult res;
    res.a0Tile = in.a0Tile;
    res.cands = in.cands;

    auto fallback = [&](const std::string& why) {
        res.fallback = true;
        res.fallbackReason = why;
        res.selectedTile = in.a0Tile;
        for (int i = 0; i < static_cast<int>(res.cands.size()); ++i)
            if (res.cands[i].tile == in.a0Tile) {
                res.selectedIndex = i;
                res.rawAttackBestIndex = i;
                res.rawAttackBestTile = in.a0Tile;
            }
        return res;
    };

    std::string why;
    if (!lossContextOk(in.loss, why)) return fallback(why);
    if (in.cands.empty()) return fallback("no candidates");
    const LossContext& ctx = in.loss;
    const PublicInfo& info = *ctx.info;

    // Validate the attack-side shared inputs and price every
    // candidate. Any invalid value is global (addendum 6.4):
    // L rests on shared inputs, so there is no per-candidate
    // patch -- the whole decision falls back to the A0 pick.
    for (auto& c : res.cands) {
        if (c.tile < 0 || c.tile >= kTileTypes)
            return fallback("candidate tile out of range");
        if (ctx.ownHand[c.tile] <= 0)
            return fallback("candidate tile not in hand");
        if (!std::isfinite(c.A) || c.A < 0.0)
            return fallback("candidate A invalid");
        if (!std::isfinite(c.winProb) || c.winProb < 0.0 ||
            c.winProb > 1.0)
            return fallback("candidate winProb invalid");
        c.risk = evaluateDiscardRisk(ctx, c.tile);
        if (!c.risk.valid)
            return fallback("candidate risk invalid (tile " +
                            std::to_string(c.tile) + ")");
        c.V = c.A - c.risk.L;
        c.V1 = (1.0 - c.risk.pAny) * c.A - c.risk.L;
        c.correction = c.risk.pAny * c.A;
    }

    // Pre-discard safety snapshot: per-opponent exactly-safe sets
    // and their intersection, for the section-3 safe count.
    std::array<bool, kTileTypes> bothSafe{};
    for (int t = 0; t < kTileTypes; ++t) {
        bool all = true;
        for (int q = 0; q < 3; ++q) {
            if (q == ctx.self) continue;
            if (!exactlySafeAgainst(info.seats[q], t)) all = false;
        }
        bothSafe[t] = all;
    }
    for (auto& c : res.cands) {
        for (int q = 0; q < 3; ++q)
            c.safeVs[q] =
                q != ctx.self && exactlySafeAgainst(info.seats[q], c.tile);
        int n = 0;
        for (int t = 0; t < kTileTypes; ++t) {
            if (!bothSafe[t]) continue;
            n += ctx.ownHand[t] - (t == c.tile ? 1 : 0);
        }
        c.safeCount = n;
        Counts after = ctx.ownHand;
        after[c.tile]--;
        if (in.fixedMelds > 0) {
            c.shantenAfter = shantenStandardFastFor(after, 4 - in.fixedMelds);
            c.blocked = false;
        } else {
            c.shantenAfter = shantenFastGated(after);
            c.blocked = kokushiRootScreenBlocks(after);
        }
    }

    // Filter-then-rank (addendum 2): the screen defines the
    // eligible set; when every candidate is blocked, eligibility
    // is all candidates (the screen's return-0 fallback).
    bool anyNonBlocked = false;
    for (const auto& c : res.cands)
        if (!c.blocked) anyNonBlocked = true;
    for (auto& c : res.cands) c.eligible = !anyNonBlocked || !c.blocked;

    res.rawAttackBestIndex = argmaxEligible(res.cands, false, true);
    res.selectedIndex = argmaxEligible(res.cands, false, false);
    res.shadowIndex = argmaxEligible(res.cands, true, false);
    if (res.selectedIndex < 0 || res.rawAttackBestIndex < 0 ||
        res.shadowIndex < 0)
        return fallback("no eligible candidate");
    const SelectorCandidate& sel = res.cands[res.selectedIndex];
    const SelectorCandidate& ref = res.cands[res.rawAttackBestIndex];
    const SelectorCandidate& shd = res.cands[res.shadowIndex];
    res.selectedTile = sel.tile;
    res.rawAttackBestTile = ref.tile;
    res.changedVsA0 = res.selectedTile != in.a0Tile;
    res.changedVsRawAttack = res.selectedTile != ref.tile;
    res.deltaA = ref.A - sel.A;
    res.deltaL = ref.risk.L - sel.risk.L;
    res.deltaV = res.deltaL - res.deltaA;
    res.shadowTile = shd.tile;
    res.shadowRegret = shd.V1 - sel.V1;
    res.shadowChanged = res.shadowTile != res.selectedTile;

    // Min-loss references over T (all candidates) and over the
    // eligible set; is_loss_min is a membership test (6.2).
    auto minLoss = [&](bool eligibleOnly, double& minOut, int& tileOut) {
        double m = 0.0;
        bool have = false;
        for (const auto& c : res.cands) {
            if (eligibleOnly && !c.eligible) continue;
            if (!have || c.risk.L < m) {
                m = c.risk.L;
                have = true;
            }
        }
        minOut = m;
        int best = -1;
        for (int i = 0; i < static_cast<int>(res.cands.size()); ++i) {
            const auto& c = res.cands[i];
            if (eligibleOnly && !c.eligible) continue;
            if (c.risk.L != m) continue;
            if (best < 0 || minLossBefore(c, res.cands[best])) best = i;
        }
        tileOut = best >= 0 ? res.cands[best].tile : -1;
    };
    minLoss(false, res.minLossLegal, res.minLossLegalTile);
    minLoss(true, res.minLossEligible, res.minLossEligibleTile);
    res.selectedIsLossMin = sel.risk.L == res.minLossLegal;

    // Threat classification (6.1/6.2): log-only quantities.
    res.threatCount = 0;
    bool safeVsThreats = true;
    for (int q = 0; q < 3; ++q) {
        if (q == ctx.self) continue;
        if (!defenseThreat(info.seats[q])) continue;
        ++res.threatCount;
        if (!sel.safeVs[q]) safeVsThreats = false;
    }
    res.selectedIsSafeVsThreats = res.threatCount >= 1 && safeVsThreats;

    // Exclusive display label (6.3), computed from the flags.
    if (res.selectedTile == ref.tile) {
        res.label = res.selectedIsSafeVsThreats
                        ? DefenseLabel::SafeNatural
                        : DefenseLabel::PushUnchanged;
    } else if (sel.risk.L < ref.risk.L) {
        res.label = (res.threatCount >= 1 && res.selectedIsLossMin &&
                     sel.A < ref.A)
                        ? DefenseLabel::FoldLike
                        : DefenseLabel::Mawashi;
    } else if (sel.risk.L == ref.risk.L) {
        res.label = DefenseLabel::OtherChange;
    } else {
        // Impossible on the normal path (6.3): the V-argmax
        // cannot have both A <= A(ref) and L > L(ref). The
        // addendum requires this to be asserted in validation
        // mode; outside it, the flag + counter carry the signal.
        res.invariantViolated = true;
        res.label = DefenseLabel::OtherChange;
        if (defenseValidationMode()) {
            std::fprintf(stderr,
                         "defense selector invariant violated: "
                         "L(selected) > L(reference) on the normal "
                         "path (addendum 6.3)\n");
            std::abort();
        }
    }

    // Tie diagnostics: how many eligible candidates share the
    // maximal V exactly, and which chain key separated the
    // winner from the rest of that set.
    {
        std::vector<int> tied;
        for (int i = 0; i < static_cast<int>(res.cands.size()); ++i)
            if (res.cands[i].eligible && res.cands[i].V == sel.V)
                tied.push_back(i);
        res.topTieCount = static_cast<int>(tied.size());
        if (tied.size() > 1) {
            res.decidedBy = TieKey::ActionId;
            for (int key = 1; key <= 6; ++key) {
                auto keyVal = [&](const SelectorCandidate& c,
                                  double& dv, long& iv) {
                    dv = 0.0;
                    iv = 0;
                    switch (static_cast<TieKey>(key)) {
                    case TieKey::L: dv = -c.risk.L; break;
                    case TieKey::PAny: dv = -c.risk.pAny; break;
                    case TieKey::SafeCount: iv = c.safeCount; break;
                    case TieKey::WinProb: dv = c.winProb; break;
                    case TieKey::Tile: iv = -c.tile; break;
                    case TieKey::ActionId: iv = -c.actionId; break;
                    default: break;
                    }
                };
                double bd = 0.0;
                long bi = 0;
                bool first = true;
                for (int i : tied) {
                    double dv;
                    long iv;
                    keyVal(res.cands[i], dv, iv);
                    if (first || dv > bd || (dv == bd && iv > bi)) {
                        bd = dv;
                        bi = iv;
                        first = false;
                    }
                }
                std::vector<int> next;
                for (int i : tied) {
                    double dv;
                    long iv;
                    keyVal(res.cands[i], dv, iv);
                    if (dv == bd && iv == bi) next.push_back(i);
                }
                tied.swap(next);
                if (tied.size() == 1) {
                    res.decidedBy = static_cast<TieKey>(key);
                    break;
                }
            }
        }
    }
    return res;
}

// ----------------------------------------------------------------
// 4.3: riichi V scan math
// ----------------------------------------------------------------

namespace {

// Within-mode chain over riichi candidates: V_reach desc, L asc,
// pAny asc, safe count desc, aligned riichi winProb (q) desc,
// tile asc, actionId asc (addendum sections 3/4).
bool riichiChainBefore(const RiichiCandidateEval& x,
                       const RiichiCandidateEval& y, bool shadow) {
    const double vx = shadow ? x.V1reach : x.Vreach;
    const double vy = shadow ? y.V1reach : y.Vreach;
    if (vx != vy) return vx > vy;
    if (x.L != y.L) return x.L < y.L;
    if (x.pAny != y.pAny) return x.pAny < y.pAny;
    if (x.safeCount != y.safeCount) return x.safeCount > y.safeCount;
    if (x.q != y.q) return x.q > y.q;
    if (x.tile != y.tile) return x.tile < y.tile;
    return x.actionId < y.actionId;
}

} // namespace

RiichiScanResult scanRiichi(std::vector<RiichiCandidateEval> cands,
                            double bestDamaV, double bestDamaV1,
                            int prodDamaTile, int shadowDamaTile) {
    RiichiScanResult res;
    res.cands = std::move(cands);
    for (auto& c : res.cands) {
        // Per-candidate failure (addendum 6.4): exclude this
        // candidate only; the decision proceeds. The reason is
        // recorded either way (must-fix 4): the caller's when it
        // marked the failure, otherwise the first invalid value
        // found here.
        std::string badWhy;
        if (!c.evalOk)
            badWhy = c.failReason.empty() ? "evaluation failed (caller)"
                                          : c.failReason;
        else if (!std::isfinite(c.A_reach))
            badWhy = "A_reach non-finite";
        else if (!std::isfinite(c.q) || c.q < 0.0 || c.q > 1.0)
            badWhy = "q out of range";
        else if (!std::isfinite(c.A_dama))
            badWhy = "A_dama non-finite";
        else if (!std::isfinite(c.L) || c.L < 0.0)
            badWhy = "L invalid";
        else if (!std::isfinite(c.pAny) || c.pAny < 0.0 ||
                 c.pAny > 1.0)
            badWhy = "pAny out of range";
        if (!badWhy.empty()) {
            c.evalOk = false;
            c.failReason = badWhy;
            ++res.evalFailures;
            continue;
        }
        c.D = (1.0 - c.pAny) * 1000.0 * (1.0 - c.q);
        c.Vreach = c.A_reach - c.L - c.D;
        c.Vdama = c.A_dama - c.L;
        c.V1reach = (1.0 - c.pAny) * c.A_reach - c.L - c.D;
        c.V1dama = (1.0 - c.pAny) * c.A_dama - c.L;
        c.qualified = c.Vreach > c.Vdama;       // strict same-tile win
        c.qualifiedShadow = c.V1reach > c.V1dama;
    }
    auto pickBest = [&](bool shadow, bool& anyOut, double& bestVOut) {
        int best = -1;
        for (int i = 0; i < static_cast<int>(res.cands.size()); ++i) {
            const auto& c = res.cands[i];
            if (!c.evalOk) continue;
            if (!(shadow ? c.qualifiedShadow : c.qualified)) continue;
            if (best < 0 || riichiChainBefore(c, res.cands[best], shadow))
                best = i;
        }
        anyOut = best >= 0;
        bestVOut = best >= 0
                       ? (shadow ? res.cands[best].V1reach
                                 : res.cands[best].Vreach)
                       : 0.0;
        return best;
    };
    bool anyQ = false, anyQS = false;
    double bestVR = 0.0, bestV1R = 0.0;
    const int bi = pickBest(false, anyQ, bestVR);
    const int bsi = pickBest(true, anyQS, bestV1R);
    res.bestVreach = bestVR;
    // Strict global win over the best eligible dama V; a tie (or
    // no qualified candidate) goes to dama.
    if (anyQ && std::isfinite(bestDamaV) && bestVR > bestDamaV) {
        res.declare = true;
        res.tile = res.cands[bi].tile;
    }
    if (anyQS && std::isfinite(bestDamaV1) && bestV1R > bestDamaV1) {
        res.shadowDeclare = true;
        res.shadowTile = res.cands[bsi].tile;
    }
    const int prodFinal = res.declare ? res.tile : prodDamaTile;
    const int shadowFinal =
        res.shadowDeclare ? res.shadowTile : shadowDamaTile;
    res.shadowModeChanged = res.declare != res.shadowDeclare;
    res.shadowTileChanged = prodFinal != shadowFinal;
    return res;
}

// ----------------------------------------------------------------
// Counters and trace
// ----------------------------------------------------------------

void DefenseCounters::addSelection(const SelectionResult& r) {
    ++decisions;
    if (r.fallback) {
        ++fallbacks;
        return;
    }
    if (r.changedVsA0) ++changedVsA0;
    if (r.changedVsRawAttack) ++changedVsRawAttack;
    switch (r.label) {
    case DefenseLabel::PushUnchanged: ++labelPushUnchanged; break;
    case DefenseLabel::SafeNatural: ++labelSafeNatural; break;
    case DefenseLabel::Mawashi: ++labelMawashi; break;
    case DefenseLabel::FoldLike: ++labelFoldLike; break;
    case DefenseLabel::OtherChange: ++labelOtherChange; break;
    }
    if (r.shadowChanged) ++shadowChanged;
    if (r.topTieCount > 1) ++topTies;
    if (r.invariantViolated) ++invariantViolations;
}

void DefenseCounters::addRiichiScan(const RiichiScanResult& r) {
    ++riichiScans;
    if (r.declare) ++riichiDeclares;
    riichiCandidateEvalFailures += r.evalFailures;
    if (r.shadowModeChanged) ++riichiShadowModeChanges;
    if (r.shadowTileChanged) ++riichiShadowTileChanges;
}

namespace {

const char* tieKeyName(TieKey k) {
    switch (k) {
    case TieKey::None: return "V";
    case TieKey::L: return "L";
    case TieKey::PAny: return "p_any";
    case TieKey::SafeCount: return "safe_count";
    case TieKey::WinProb: return "win_prob";
    case TieKey::Tile: return "tile";
    case TieKey::ActionId: return "action_id";
    }
    return "V";
}

} // namespace

std::string selectionTraceJson(const DefenseTraceContext& tc,
                               const SelectionResult& sel,
                               const RiichiScanResult* riichi,
                               const char* fallbackAction) {
    std::string s;
    s += "{\"type\":\"defense_decision\",\"source\":\"";
    s += tc.source;
    s += "\",\"decision\":" + std::to_string(tc.decisionIndex);
    s += ",\"seat\":" + std::to_string(tc.seat);
    s += ",\"dealer\":" + std::to_string(tc.dealer);
    s += ",\"honba\":" + std::to_string(tc.honba);
    s += ",\"remaining_draws\":" + std::to_string(tc.remainingDraws);
    s += ",\"fallback\":";
    s += sel.fallback ? "true" : "false";
    s += ",\"fallback_reason\":";
    if (sel.fallback) {
        s += "\"";
        for (char ch : sel.fallbackReason)
            if (ch != '"' && ch != '\\') s += ch;
        s += "\"";
    } else {
        s += "null";
    }
    s += ",\"fallback_action\":";
    if (sel.fallback && fallbackAction != nullptr) {
        s += "\"";
        s += fallbackAction;
        s += "\"";
    } else {
        s += "null";
    }
    s += ",\"a0_tile\":" + std::to_string(sel.a0Tile);
    s += ",\"raw_attack_best\":" + std::to_string(sel.rawAttackBestTile);
    s += ",\"selected\":" + std::to_string(sel.selectedTile);
    s += ",\"label\":\"";
    // A whole-decision fallback has no classification (must-fix
    // 4): the default PUSH/UNCHANGED label would claim a normal
    // selection that never ran.
    s += sel.fallback ? "FALLBACK" : defenseLabelName(sel.label);
    s += "\"";
    s += ",\"changed_vs_a0\":";
    s += sel.changedVsA0 ? "true" : "false";
    s += ",\"changed_vs_raw_attack\":";
    s += sel.changedVsRawAttack ? "true" : "false";
    s += ",\"delta_A\":" + fmtD(sel.deltaA);
    s += ",\"delta_L\":" + fmtD(sel.deltaL);
    s += ",\"delta_V\":" + fmtD(sel.deltaV);
    s += ",\"min_loss_legal\":" + fmtD(sel.minLossLegal);
    s += ",\"min_loss_legal_tile\":" + std::to_string(sel.minLossLegalTile);
    s += ",\"min_loss_eligible\":" + fmtD(sel.minLossEligible);
    s += ",\"min_loss_eligible_tile\":" +
         std::to_string(sel.minLossEligibleTile);
    s += ",\"selected_is_loss_min\":";
    s += sel.selectedIsLossMin ? "true" : "false";
    s += ",\"selected_is_safe_vs_threats\":";
    s += sel.selectedIsSafeVsThreats ? "true" : "false";
    s += ",\"threat_count\":" + std::to_string(sel.threatCount);
    s += ",\"top_tie_count\":" + std::to_string(sel.topTieCount);
    s += ",\"decided_by\":\"";
    s += tieKeyName(sel.decidedBy);
    s += "\"";
    s += ",\"shadow\":{\"tile\":" + std::to_string(sel.shadowTile);
    s += ",\"regret\":" + fmtD(sel.shadowRegret);
    s += ",\"changed\":";
    s += sel.shadowChanged ? "true" : "false";
    s += "}";
    s += ",\"invariant_violated\":";
    s += sel.invariantViolated ? "true" : "false";
    s += ",\"candidates\":[";
    bool first = true;
    for (const auto& c : sel.cands) {
        if (!first) s += ",";
        first = false;
        s += "{\"tile\":" + std::to_string(c.tile);
        s += ",\"A\":" + fmtD(c.A);
        s += ",\"win_prob\":" + fmtD(c.winProb);
        s += ",\"eligible\":";
        s += c.eligible ? "true" : "false";
        s += ",\"blocked\":";
        s += c.blocked ? "true" : "false";
        s += ",\"shanten_after\":" + std::to_string(c.shantenAfter);
        s += ",\"safe_count\":" + std::to_string(c.safeCount);
        s += ",\"opp\":[";
        bool firstOpp = true;
        for (int q = 0; q < 3; ++q) {
            if (q == tc.seat) continue;
            if (!firstOpp) s += ",";
            firstOpp = false;
            const auto& ol = c.risk.opp[q];
            s += "{\"seat\":" + std::to_string(q);
            s += ",\"p\":" + fmtD(ol.p);
            s += ",\"C\":" + fmtD(ol.C);
            s += ",\"L\":" + fmtD(ol.L);
            s += ",\"state\":" + std::to_string(ol.state);
            s += ",\"safe\":";
            s += ol.exactlySafe ? "true" : "false";
            s += "}";
        }
        s += "]";
        s += ",\"L\":" + fmtD(c.risk.L);
        s += ",\"p_any\":" + fmtD(c.risk.pAny);
        s += ",\"V\":" + fmtD(c.V);
        s += ",\"V1\":" + fmtD(c.V1);
        s += ",\"correction\":" + fmtD(c.correction);
        s += ",\"selected\":";
        s += c.tile == sel.selectedTile ? "true" : "false";
        s += "}";
    }
    s += "]";
    if (riichi != nullptr) {
        s += ",\"riichi\":{\"declare\":";
        s += riichi->declare ? "true" : "false";
        s += ",\"tile\":" + std::to_string(riichi->tile);
        s += ",\"best_vreach\":" + fmtD(riichi->bestVreach);
        s += ",\"shadow_declare\":";
        s += riichi->shadowDeclare ? "true" : "false";
        s += ",\"shadow_tile\":" + std::to_string(riichi->shadowTile);
        s += ",\"shadow_mode_changed\":";
        s += riichi->shadowModeChanged ? "true" : "false";
        s += ",\"shadow_tile_changed\":";
        s += riichi->shadowTileChanged ? "true" : "false";
        s += ",\"eval_failures\":" + std::to_string(riichi->evalFailures);
        s += ",\"candidates\":[";
        bool firstR = true;
        for (const auto& c : riichi->cands) {
            if (!firstR) s += ",";
            firstR = false;
            // A failed candidate's computed fields are
            // UNAVAILABLE (must-fix 4): null, never the default
            // zeroes the struct was initialized with. A_reach /
            // q print through fmtD -- callers leave them NaN on
            // failure, which fmtD renders as null.
            auto num = [&c](double v) {
                return c.evalOk ? fmtD(v) : std::string("null");
            };
            s += "{\"tile\":" + std::to_string(c.tile);
            s += ",\"A_reach\":" + fmtD(c.A_reach);
            s += ",\"q\":" + fmtD(c.q);
            s += ",\"A_dama\":" + fmtD(c.A_dama);
            s += ",\"L\":" + fmtD(c.L);
            s += ",\"p_any\":" + fmtD(c.pAny);
            s += ",\"D\":" + num(c.D);
            s += ",\"V_reach\":" + num(c.Vreach);
            s += ",\"V_dama\":" + num(c.Vdama);
            s += ",\"V1_reach\":" + num(c.V1reach);
            s += ",\"V1_dama\":" + num(c.V1dama);
            s += ",\"qualified\":";
            s += c.qualified ? "true" : "false";
            s += ",\"qualified_shadow\":";
            s += c.qualifiedShadow ? "true" : "false";
            s += ",\"eval_ok\":";
            s += c.evalOk ? "true" : "false";
            s += ",\"fail_reason\":";
            if (!c.evalOk && !c.failReason.empty()) {
                s += "\"";
                for (char ch : c.failReason)
                    if (ch != '"' && ch != '\\') s += ch;
                s += "\"";
            } else {
                s += "null";
            }
            s += "}";
        }
        s += "]}";
    }
    s += "}";
    return s;
}

std::vector<Phase5Candidate> phase5Rank(std::vector<DiscardEval> evals,
    int seatWind, int roundWind, const std::vector<int>& dora,
    const std::vector<int>& protectedTypes) {
    std::vector<Phase5Candidate> ranked;
    while (!evals.empty()) {
        const int tile = pickDiscardFromEvals(evals, seatWind, roundWind, dora, protectedTypes);
        auto it = std::find_if(evals.begin(), evals.end(),
                               [tile](const DiscardEval& e) { return e.tile == tile; });
        if (it == evals.end()) return {};
        ranked.push_back({tile, static_cast<int>(ranked.size()), false});
        evals.erase(it);
    }
    return ranked;
}

Phase5Result selectPhase5Fallback(const LossContext& ctx,
    const std::vector<Phase5Candidate>& candidates, int legacyPickTile,
    bool screenApplies) {
    Phase5Result r;
    r.candidates = candidates;
    r.legacyTile = r.selectedTile = legacyPickTile;
    if (ctx.info && ctx.self >= 0 && ctx.self < 3)
        for (int q = 0; q < 3; ++q)
            if (q != ctx.self && phase5Threat(ctx.info->seats[q])) ++r.threatCount;
    if (!lossContextOk(ctx, r.reason)) return r;
    auto fail = [&](const char* why) {
        r.reason = why;
        return r;
    };
    if (candidates.empty()) return fail("empty candidates");
    Counts seen{};
    for (const auto& c : candidates) {
        if (c.tile < 0 || c.tile >= kTileTypes || (c.tile > 0 && c.tile < 8))
            return fail("invalid tile");
        if (seen[c.tile]++) return fail("duplicate tile");
        if (!ctx.ownHand[c.tile]) return fail("tile absent from hand");
    }
    if (legacyPickTile < 0 || legacyPickTile >= kTileTypes || !seen[legacyPickTile])
        return fail("legacy pick outside candidates");
    if (!r.threatCount) {
        r.valid = true;
        return r;
    }

    std::vector<DiscardRisk> risks;
    for (const auto& c : candidates) {
        auto risk = evaluateDiscardRisk(ctx, c.tile);
        if (!risk.valid || !std::isfinite(risk.L)) return fail("invalid candidate loss");
        risks.push_back(risk);
    }
    r.valid = true;
    r.risks = std::move(risks);
    r.minLoss = std::min_element(r.risks.begin(), r.risks.end(),
        [](const DiscardRisk& a, const DiscardRisk& b) { return a.L < b.L; })->L;
    const Phase5Candidate *best = nullptr, *open = nullptr;
    bool legacyTied = false, anyOpen = false;
    for (size_t i = 0; i < candidates.size(); ++i) {
        const auto& c = candidates[i];
        anyOpen |= !c.kokushiBlocked;
        if (r.risks[i].L != *r.minLoss) continue;
        ++r.tieCount;
        legacyTied |= c.tile == legacyPickTile;
        if (!best || c.heuristicRank < best->heuristicRank) best = &c;
        if (!c.kokushiBlocked && (!open || c.heuristicRank < open->heuristicRank))
            open = &c;
    }
    r.allEqual = r.tieCount == static_cast<int>(candidates.size());
    r.allZero = r.allEqual && *r.minLoss == 0;
    r.screenConflict = screenApplies && !open && anyOpen;
    if (!legacyTied) r.selectedTile = (screenApplies && open ? open : best)->tile;
    r.changed = r.selectedTile != legacyPickTile;
    return r;
}

static constexpr const char* phase5Names[] = {
    "simHighShanten", "simEvEmpty", "botEvEmpty", "rootNonFinite"
};

void DefenseCounters::addPhase5Fallback(Phase5Path path, const Phase5Result& r) {
    auto& p = phase5.at(static_cast<size_t>(path));
    ++p.enter;
    p.threat += r.threatCount > 0;
    p.scored += r.scored();
    p.degraded += !r.valid;
    p.changed += r.changed;
    p.tie += r.tieCount > 1;
    p.allEqual += r.allEqual;
    p.screenConflict += r.screenConflict;
}

std::string DefenseCounters::phase5Json() const {
    std::ostringstream s;
    s << "{\"riichi_ankan\":" << riichiAnkan << ",\"riichi_nuki\":" << riichiNuki
      << ",\"riichi_ankan_suukaikan\":" << riichiAnkanSuukaikan;
    for (size_t i = 0; i < phase5.size(); ++i) {
        const auto& p = phase5[i];
        s << ",\"" << phase5Names[i] << "\":{\"enter\":" << p.enter
          << ",\"threat\":" << p.threat << ",\"scored\":" << p.scored
          << ",\"degraded\":" << p.degraded << ",\"changed\":" << p.changed
          << ",\"tie\":" << p.tie << ",\"all_equal\":" << p.allEqual
          << ",\"screen_conflict\":" << p.screenConflict << "}";
    }
    return s.str() + "}";
}

std::string phase5TraceJson(const DefenseTraceContext& tc, Phase5Path path,
    const Phase5Result& r, int oldA0PrimeTile) {
    std::ostringstream s;
    s << std::boolalpha << std::setprecision(17)
      << "{\"type\":\"defense_phase5_fallback\",\"source\":" << std::quoted(tc.source)
      << ",\"decision_index\":" << tc.decisionIndex << ",\"seat\":" << tc.seat
      << ",\"path\":" << std::quoted(phase5Names[static_cast<size_t>(path)])
      << ",\"threat_count\":" << r.threatCount << ",\"legacy_tile\":" << r.legacyTile
      << ",\"selected_tile\":" << r.selectedTile << ",\"changed\":" << r.changed
      << ",\"degraded\":" << !r.valid << ",\"reason\":";
    if (r.valid) s << "null"; else s << std::quoted(r.reason);
    s << ",\"min_loss\":";
    if (r.scored()) s << *r.minLoss; else s << "null";
    s << ",\"old_a0prime_tile\":"
      << (oldA0PrimeTile < 0 ? "null" : std::to_string(oldA0PrimeTile))
      << ",\"candidates\":[";
    for (size_t i = 0; i < r.candidates.size(); ++i) {
        const auto& c = r.candidates[i];
        if (i) s << ',';
        s << "{\"tile\":" << c.tile << ",\"loss\":";
        if (r.scored()) s << r.risks[i].L; else s << "null";
        s << ",\"A\":null,\"V\":null,\"blocked\":" << c.kokushiBlocked
          << ",\"rank\":" << c.heuristicRank << "}";
    }
    return s.str() + "]}";
}

} // namespace sanma
