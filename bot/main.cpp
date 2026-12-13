// sanma-ai bot: speaks the mjai protocol on stdin/stdout.
//
// Input : one JSON array of mjai events per line.
// Output: one JSON action object per input line. When no real action is
//         required the bot answers {"type":"none"}.
//
// Legality checks use the shared API in engine/legal.h.
//
// v1 strategy (menzen only, Majsoul sanma), default:
//   * tsumo agari when the legal API confirms the win
//   * nukidora (kita) when holding North on our draw (not riichi),
//     unless the North is structural for the hand's live route
//     (nukiGuardOkShared: never strand kokushi's 13th type, never raise
//     the hand's gated shanten by removing it)
//   * discards chosen by the one-player EV evaluator (engine/ev.cpp);
//     falls back to the v0 shanten/ukeire heuristic if EV fails
//   * riichi when the EV of the tenpai hand in riichi mode beats its
//     dama EV (and our score is >= 1000); after riichi, tsumogiri only
//   * kyushu kyuhai on the first draw when the hand fails the root
//     kokushi screen badly, and the root kokushi entry screen on
//     every discard (batch C1; ev.h kokushiRootScreenBlocks /
//     kyushuKyuhaiPolicy, same policies as the sim's EvPlayer)
//   * ron on opponents' discards whenever the hand has a yaku and is
//     not furiten (own-discard / riichi-pass / temporary furiten are
//     all tracked); the same ron test also answers the kan and
//     nukidora windows: chankan on a kakan (situational-only wins
//     included), kokushi-only ron on an ankan, plain ron on a
//     nukied North, and houtei ron on the final discard
//   * optional --ev-pon (default OFF), sharing the simulator policy
//
// With --heuristic the bot runs the exact v0 logic instead (shanten +
// ukeire discards, riichi on tenpai with >= 2 winning copies left,
// ron only while riichi'd, no furiten check), for A/B comparisons.
//
// Wall tracking: the stream has 54 draws including the dealer's first
// tile. A 14-tile dealer deal has already used one. Each tsumo decrements
// the remaining count,
// rinshan draws included: they move the live wall's
// tail into the dead wall (the sim's drawable() shrinks on them too), so the count
// reaches zero exactly at the haitei draw/discard. The rinshan flag
// is consumed by the next tsumo event, whoever it belongs to (the
// draw right after a kan/nukidora event is always that player's
// rinshan draw).

#include "defense.h"
#include "defense_select.h"
#include "ev.h"
#include "legal.h"
#include "pon_decide.h"
#include "nuki_value.h"
#include "shanten.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <iostream>
#include <iterator>
#include <utility>
#include <string>
#include <vector>

using nlohmann::json;
using namespace sanma;

namespace {

struct InputMachine {
    int id = -1;                       // our seat, from start_game
    std::vector<std::string> hand;     // our tiles, mjai strings (red kept)
    std::string drawn;                 // tile from the latest own tsumo
    bool riichi = false;               // riichi accepted
    bool riichiDeclared = false;       // we declared reach, awaiting acceptance
    int pendingPonDiscard = -1;
    bool pendingReach = false;         // must discard as the reach follow-up
    std::string reachDiscard;          // planned discard for the reach
    bool reachDiscardTsumogiri = false;
    int kita = 0;                      // nukidora count

    // Kyoku state (reset on start_kyoku).
    int oya = -1;
    // Honba count, read from every start_kyoku event (phase
    // 4.1a supply, contract section 5.3-2): each kyoku opens
    // with a start_kyoku carrying the current honba, so the
    // per-kyoku reset is automatic. Consulted only by the
    // defense path (expectedRonPayment adds 200 x honba
    // itself; never add it at a call site).
    int honba = 0;
    // Whether the current kyoku's start_kyoku actually carried
    // a valid honba (phase 4 verify, must-fix 1): the baseline
    // bot ignored the field entirely, so a missing / malformed
    // value must never change OFF behavior (and a JSON null
    // must never abort the bot). With defense ON, an invalid
    // honba is a missing supply field: the decision falls back
    // to A0 (addendum 6.4).
    bool honbaValid = false;
    int bakaze = 27, jikaze = 27;      // tile indices of round/seat wind
    std::vector<int> scores;           // scores at kyoku start
    std::vector<int> doraIndicators;   // tile indices, grows on kan dora
    Counts visible{};                  // face-up tiles (ponds, melds, nuki, indicators)
    Counts ownDiscards{};              // our discarded tile types
    int wallLeft = 54;                 // estimated drawable tiles left
    bool pendingRinshan = false;       // next tsumo is a dead-wall draw
    bool lastDrawRinshan = false;      // our latest draw was a rinshan draw
    MissedTiles missed;
    bool riichiFuriten = false;        // passed a winning tile while riichi
    bool oppRiichi[3] = {};            // opponents' riichi (pressure)
    int kansBy[3] = {};
    int oppMelds[3] = {};              // opponents' open meld counts
    int ownDahaiCount = 0;
    int ownDrawCount = 0;
    bool firstTurnClean = true;        // no calls yet this kyoku
    bool daburi = false;               // our riichi was a double riichi

    enum class Phase { NoGame, KyokuIdle, AwaitDraw, AwaitDiscard, ResponseWindow, KyokuOver };
    enum class Window { Discard, Ankan, Kakan, Nuki };

    struct Discard {
        std::string tile;
        bool called = false;
    };
    struct Meld {
        std::string kind;
        int source;
        std::string called;
        std::vector<std::string> tiles;
    };
    struct Seat {
        std::vector<std::string> concealed; // Opponents only; '?' occupies a slot.
        std::vector<Discard> river;
        std::vector<Meld> melds;
        int norths = 0;
        bool declaring = false;
        bool accepted = false;
        bool ippatsu = false;
        bool acceptanceSeen = false;
    };

    Phase phase = Phase::NoGame;
    Window window = Window::Discard;
    int turn = -1; // Current seat, or source of the response window.
    std::array<Seat, 3> seats;
    std::string windowTile;
    std::string latestDraw;
    bool implicitDealerDraw = false; // Opponent's opening draw has no assigned position.
    bool discardFromLiveDraw = false;
    json supplement; // Call under ron review until dora or the replacement draw.
    int replacements = 0;
    int immediateDora = 0;
    int delayedDora = 0;
    int discardDora = 0;
    Counts visibleRed{};
    Counts unspecifiedRedIndicators{};
    std::array<bool, 3> winners{};
    bool ronResult = false;

    static int integer(const json& event, const char* key, int fallback,
                       int lo, int hi) {
        const auto it = event.find(key);
        if (it == event.end() || !it->is_number_integer()) return fallback;
        // Check unsigned values before conversion, including uint64 max.
        if (it->is_number_unsigned() && it->get<unsigned long long>() >
            static_cast<unsigned long long>(hi)) return fallback;
        const auto value = it->get<long long>();
        return value >= lo && value <= hi ? static_cast<int>(value) : fallback;
    }

    static std::string string(const json& event, const char* key) {
        const auto it = event.find(key);
        return it != event.end() && it->is_string() ? it->get<std::string>() : "";
    }

    static bool tile(const std::string& name) {
        const int idx = tileIndex(name);
        return idx >= 0 && (idx == 0 || idx >= 8) &&
               (name == tileName(idx) || name == "5pr" || name == "5sr");
    }

    static bool tiles(const json& list, size_t count, bool hidden,
                      std::vector<std::string>& out) {
        if (!list.is_array() || list.size() != count) return false;
        for (const auto& value : list) {
            if (!value.is_string()) return false;
            auto name = value.get<std::string>();
            if (!tile(name) && !(hidden && name == "?")) return false;
            out.push_back(std::move(name));
        }
        return true;
    }

    bool physical() const {
        Counts total = visible;
        Counts red = visibleRed;
        auto count = [&](const auto& holding) {
            for (const auto& name : holding) {
                if (name == "?") continue;
                const int idx = tileIndex(name);
                ++total[idx];
                if (isRedFive(name)) ++red[idx];
            }
        };
        count(hand);
        for (const auto& seat : seats) count(seat.concealed);
        for (int i = 0; i < kTileTypes; ++i) {
            if (total[i] > 4 || red[i] > 1) return false;
            if ((i == 13 || i == 22) &&
                total[i] - red[i] - unspecifiedRedIndicators[i] > 3) return false;
        }
        return true;
    }

    void expose(const std::string& name) {
        const int idx = tileIndex(name);
        ++visible[idx];
        if (isRedFive(name)) ++visibleRed[idx];
    }

    void exposeIndicator(const std::string& name) {
        const int idx = tileIndex(name);
        doraIndicators.push_back(idx);
        expose(name);
        if (name == "5p" || name == "5s") ++unspecifiedRedIndicators[idx];
    }

    std::vector<std::string>& holding(int actor) {
        return actor == id ? hand : seats[actor].concealed;
    }

    bool take(int actor, const std::string& name, bool drawnOnly = false,
              bool excludeDraw = false) {
        auto& held = holding(actor);
        if (held.empty()) return false;
        if (drawnOnly) {
            if (held.back() != name && held.back() != "?") return false;
            held.pop_back();
        } else {
            const auto end = excludeDraw ? std::prev(held.end()) : held.end();
            auto it = std::find(held.begin(), end, name);
            if (it == end) it = std::find(held.begin(), end, "?");
            if (it == end) return false;
            held.erase(it);
        }
        expose(name);
        return true;
    }

    // Phase 5 shipped default ON (2026-12-12); --no-phase5 rolls back.
    bool phase5 = true;

    void resetInput() {
        const bool enabled = phase5;
        *this = InputMachine{};
        phase5 = enabled;
    }

    int totalKans() const { return kansBy[0] + kansBy[1] + kansBy[2]; }

    bool fourKanAbort() const {
        return totalKans() == 4 && *std::max_element(kansBy, kansBy + 3) < 4;
    }

    bool startKyoku(const json& ev, std::vector<json>& committed) {
        const int dealer = integer(ev, "oya", -1, 0, 2);
        const auto marker = string(ev, "dora_marker");
        const auto wind = string(ev, "bakaze");
        if (dealer < 0 || !tile(marker) || (wind != "E" && wind != "S" && wind != "W") ||
            !ev.contains("tehai") || !ev["tehai"].is_array() || ev["tehai"].size() != 3 ||
            !ev.contains("scores") || !ev["scores"].is_array() || ev["scores"].size() != 3)
            return false;
        std::vector<int> startingScores;
        for (const auto& score : ev["scores"]) {
            if (!score.is_number_integer() ||
                (score.is_number_unsigned() && score.get<unsigned long long>() > 1000000))
                return false;
            const auto value = score.get<long long>();
            if (value < -1000000 || value > 1000000) return false;
            startingScores.push_back(static_cast<int>(value));
        }
        const int mySeat = id;
        resetInput();
        id = mySeat;
        implicitDealerDraw = ev["tehai"][dealer].size() == 14;
        for (int p = 0; p < 3; ++p) {
            const size_t count = p == dealer && implicitDealerDraw ? 14 : 13;
            if (!tiles(ev["tehai"][p], count, p != id, holding(p))) return false;
        }
        scores = std::move(startingScores);
        oya = turn = dealer;
        honba = integer(ev, "honba", -1, 0, 1000000);
        honbaValid = honba >= 0;
        honba = std::max(0, honba);
        bakaze = tileIndex(wind);
        jikaze = 27 + (id - oya + 3) % 3;
        exposeIndicator(marker);
        phase = Phase::AwaitDraw;
        if (implicitDealerDraw && dealer == id) {
            // Our 14th tile represents the dealer's first live draw.
            const auto name = hand.back();
            hand.pop_back();
            return draw(dealer, name, committed);
        }
        if (implicitDealerDraw) {
            --wallLeft;
            latestDraw = "?";
            discardFromLiveDraw = true;
            phase = Phase::AwaitDiscard;
        }
        return true;
    }

    void acceptReach(std::vector<json>& committed) {
        auto& seat = seats[turn];
        if (!seat.declaring || seat.accepted) return;
        seat.accepted = true;
        seat.ippatsu = true;
        if (turn == id) riichi = true;
        committed.push_back({{"type", "reach_accepted"}, {"actor", turn}});
    }

    bool installSupplement(const json& event) {
        auto& seat = seats[turn];
        if (window == Window::Ankan) {
            const auto consumed = event["consumed"].get<std::vector<std::string>>();
            for (const auto& name : consumed)
                if (!take(turn, name)) return false;
            seat.melds.push_back({"ankan", turn, "", consumed});
            ++immediateDora;
        } else {
            if (!take(turn, windowTile, window == Window::Nuki && seat.accepted))
                return false;
            if (window == Window::Nuki) {
                ++seat.norths;
                if (turn == id) ++kita;
            } else {
                auto meld = std::find_if(seat.melds.begin(), seat.melds.end(), [&](const Meld& m) {
                    return m.kind == "pon" && tileIndex(m.called) == tileIndex(windowTile);
                });
                if (meld == seat.melds.end()) return false;
                auto consumed = event["consumed"].get<std::vector<std::string>>();
                std::sort(consumed.begin(), consumed.end());
                auto ponTiles = meld->tiles;
                std::sort(ponTiles.begin(), ponTiles.end());
                if (consumed != ponTiles) return false;
                meld->kind = "kakan";
                meld->tiles.push_back(windowTile);
                ++delayedDora;
            }
        }
        if (window != Window::Nuki) ++kansBy[turn];
        ++replacements;
        pendingRinshan = true;
        firstTurnClean = false;
        for (auto& player : seats) player.ippatsu = false;
        phase = Phase::AwaitDraw;
        return physical();
    }

    bool openSupplement(const json& ev, const std::string& type, int actor,
                        std::string name) {
        if (phase != Phase::AwaitDiscard || actor != turn || latestDraw.empty() ||
            (seats[actor].declaring && !seats[actor].accepted) ||
            wallLeft == 0 || replacements == 8) return false;
        // Suukaikan takes effect after discard. Preserve the old input gate when OFF.
        if (fourKanAbort() && (!phase5 || type != "nukidora")) return false;
        json call = ev;
        if (type == "nukidora") {
            if (name != "N") return false;
            window = Window::Nuki;
        } else {
            if (totalKans() == 4) return false;
            window = type == "ankan" ? Window::Ankan : Window::Kakan;
            if (window == Window::Kakan && seats[actor].accepted) return false;
            std::vector<std::string> consumed;
            if (!ev.contains("consumed")) return false;
            const size_t count = ev["consumed"].size();
            if ((window == Window::Ankan ? count != 4 : count != 3 && count != 4) ||
                !tiles(ev["consumed"], count, false, consumed)) return false;
            if (window == Window::Ankan) name = consumed.front();
            if (!tile(name)) return false;
            for (const auto& part : consumed)
                if (tileIndex(part) != tileIndex(name)) return false;

            // The simulator reports the full four-tile meld. Canonicalize
            // that form against the old pon before validating the addition.
            if (window == Window::Kakan && count == 4) {
                const auto& melds = seats[actor].melds;
                const auto pon = std::find_if(melds.begin(), melds.end(), [&](const Meld& meld) {
                    return meld.kind == "pon" && tileIndex(meld.called) == tileIndex(name);
                });
                if (pon == melds.end()) return false;
                for (const auto& old : pon->tiles) {
                    auto it = std::find(consumed.begin(), consumed.end(), old);
                    if (it == consumed.end()) return false;
                    consumed.erase(it);
                }
                if (isRedFive(name) && consumed.front() != name) return false;
                name = consumed.front();
                call["pai"] = name;
                call["consumed"] = pon->tiles;
            }
        }
        windowTile = std::move(name);
        // Validate the proposed move without revealing a dora, spending a
        // replacement, or changing the closed hand before ron is resolved.
        InputMachine preview = *this;
        if (!preview.installSupplement(call)) return false;
        supplement = std::move(call);
        phase = Phase::ResponseWindow;
        return true;
    }

    bool settleSupplement(std::vector<json>& committed) {
        if (!installSupplement(supplement)) return false;
        committed.push_back(std::move(supplement));
        supplement = nullptr;
        return true;
    }

    bool draw(int actor, const std::string& name, std::vector<json>& committed) {
        if (wallLeft == 0 || (!tile(name) && !(actor != id && name == "?"))) return false;
        if (phase == Phase::ResponseWindow) {
            if (window == Window::Discard) {
                if (actor != (turn + 1) % 3 || fourKanAbort() || discardDora) return false;
                acceptReach(committed);
                turn = actor;
                phase = Phase::AwaitDraw;
            } else if (actor != turn || !settleSupplement(committed)) {
                return false;
            }
        }
        // Keep accepting legacy delayed own-ankan streams. B4 sends
        // dora before rinshan, consuming immediateDora in the dora handler.
        if (phase5 && actor == id && turn == id && immediateDora) {
            delayedDora += immediateDora;
            immediateDora = 0;
        }
        if (phase != Phase::AwaitDraw || actor != turn || immediateDora || discardDora)
            return false;
        --wallLeft;
        implicitDealerDraw = false;
        latestDraw = name;
        discardFromLiveDraw = !pendingRinshan;
        holding(actor).push_back(name);
        if (actor == id) {
            drawn = name;
            ++ownDrawCount;
            lastDrawRinshan = pendingRinshan;
            if (!pendingRinshan) missed.reset();
        }
        pendingRinshan = false;
        phase = Phase::AwaitDiscard;
        return true;
    }

    std::vector<sanma::Meld> ownMelds() const {
        std::vector<sanma::Meld> result;
        for (const auto& m : seats[id].melds) {
            const auto kind = m.kind == "pon" ? MeldKind::Pon :
                              m.kind == "ankan" ? MeldKind::Ankan :
                              m.kind == "kakan" ? MeldKind::Kakan : MeldKind::Daiminkan;
            sanma::Meld meld{kind, {}};
            for (const auto& name : m.tiles) meld.tiles.push_back(tileIndex(name));
            result.push_back(std::move(meld));
        }
        return result;
    }

    // v3 §4 supersedes bug 4: even a yaku-less completion counts.
    void noteMiss(int idx) {
        if (!completesShape(countsFromTiles(hand), seats[id].melds.size(), idx)) return;
        if (riichi || riichiDeclared) riichiFuriten = true;
        else missed.set(idx);
    }

    bool discard(const json& ev, int actor, const std::string& name) {
        if (phase != Phase::AwaitDiscard || turn != actor || !tile(name) ||
            !ev.contains("tsumogiri") || !ev["tsumogiri"].is_boolean()) return false;
        const bool tsumogiri = ev["tsumogiri"].get<bool>();
        if ((tsumogiri && latestDraw.empty()) || (seats[actor].accepted && !tsumogiri) ||
            !take(actor, name, tsumogiri && !implicitDealerDraw,
                  !tsumogiri && !latestDraw.empty() && !implicitDealerDraw))
            return false;
        implicitDealerDraw = false;
        seats[actor].river.push_back({name});
        seats[actor].ippatsu = false;
        if (actor == id) {
            // A pon clears latestDraw. Its compulsory discard fixes the waits.
            if (latestDraw.empty() && missed.any())
                retainPonWaits(missed, waitCopies(countsFromTiles(hand), ownMelds(), kita));
            ++ownDiscards[tileIndex(name)];
            ++ownDahaiCount;
            pendingReach = false;
            // A reach proposal only takes effect on the stream's reach echo.
            riichiDeclared = seats[actor].declaring;
            if (!riichiDeclared) daburi = false;
        }
        window = Window::Discard;
        windowTile = name;
        discardDora += delayedDora;
        delayedDora = 0;
        phase = Phase::ResponseWindow;
        return true;
    }

    bool openCall(const json& ev, const std::string& type, int actor,
                  const std::string& name, std::vector<json>& committed) {
        if (phase != Phase::ResponseWindow || window != Window::Discard ||
            actor == turn || integer(ev, "target", -1, 0, 2) != turn ||
            name != windowTile || wallLeft == 0 || fourKanAbort() ||
            seats[actor].declaring || seats[actor].melds.size() >= 4) return false;
        const bool kan = type == "daiminkan";
        if (kan && (totalKans() == 4 || replacements == 8)) return false;
        std::vector<std::string> consumed;
        if (!ev.contains("consumed") || !tiles(ev["consumed"], kan ? 3 : 2, false, consumed))
            return false;
        for (const auto& part : consumed)
            if (tileIndex(part) != tileIndex(name) || !take(actor, part)) return false;

        acceptReach(committed);
        seats[turn].river.back().called = true;
        const int source = turn;
        consumed.push_back(name); // Already present in the public physical tally.
        seats[actor].melds.push_back({type, source, name, std::move(consumed)});
        turn = actor;
        latestDraw.clear();
        discardFromLiveDraw = false;
        firstTurnClean = false;
        for (auto& player : seats) player.ippatsu = false;
        if (actor != id) ++oppMelds[actor];
        if (kan) {
            ++kansBy[actor];
            ++replacements;
            ++delayedDora;
            pendingRinshan = true;
        }
        phase = kan ? Phase::AwaitDraw : Phase::AwaitDiscard;
        return true;
    }

    bool addDora(const std::string& name, std::vector<json>& committed) {
        if (!tile(name)) return false;
        if (!discardDora && phase == Phase::ResponseWindow && window == Window::Ankan &&
            !settleSupplement(committed)) return false;
        if (immediateDora) --immediateDora;
        else if (discardDora) --discardDora;
        else return false;
        exposeIndicator(name);
        return true;
    }

    bool finishHora(const json& ev, int actor, const std::string& name) {
        const int source = integer(ev, "target", -1, 0, 2);
        if (source != turn || (ev.contains("pai") && !tile(name))) return false;
        if (phase == Phase::KyokuOver) {
            if (!ronResult || actor == source || winners[actor] ||
                (!name.empty() && name != windowTile)) return false;
        } else if (phase == Phase::ResponseWindow) {
            if (actor == source || (!name.empty() && name != windowTile)) return false;
            if (window == Window::Discard && !seats[source].accepted) {
                seats[source].declaring = false;
                if (source == id) riichiDeclared = false;
                else oppRiichi[source] = false;
            }
            ronResult = true;
        } else if (phase != Phase::AwaitDiscard || actor != source || latestDraw.empty() ||
                   (latestDraw != "?" && !name.empty() && name != latestDraw)) {
            return false;
        }
        if (phase == Phase::AwaitDiscard && latestDraw == "?" && !name.empty()) {
            auto& held = holding(actor);
            if (!implicitDealerDraw) {
                held.back() = name;
            } else if (std::find(held.begin(), held.end(), name) == held.end()) {
                const auto unknown = std::find(held.begin(), held.end(), "?");
                if (unknown == held.end()) return false;
                *unknown = name;
            }
        }
        winners[actor] = true;
        supplement = nullptr;
        phase = Phase::KyokuOver;
        return true;
    }

    bool finishDraw(const json& ev, std::vector<json>& committed) {
        const auto reason = string(ev, "reason");
        if (ev.contains("reason") && !ev["reason"].is_string()) return false;
        const bool kyushu = reason == "kyushukyuhai" || reason == "kyushu kyuhai";
        if (phase == Phase::AwaitDiscard) {
            if ((!reason.empty() && !kyushu) || latestDraw.empty() ||
                !firstTurnClean || !seats[turn].river.empty() || seats[turn].declaring ||
                (ev.contains("actor") && integer(ev, "actor", -1, 0, 2) != turn))
                return false;
            if (turn == id) {
                const Counts c = countsFromTiles(hand);
                int kinds = 0;
                for (int idx : {0, 8, 9, 17, 18, 26, 27, 28, 29, 30, 31, 32, 33})
                    kinds += c[idx] > 0;
                if (kinds < 9) return false;
            }
        } else if (phase == Phase::ResponseWindow && window == Window::Discard) {
            if (discardDora || (!fourKanAbort() && wallLeft != 0)) return false;
            if (fourKanAbort() ? (!reason.empty() && reason != "suukaikan")
                               : reason == "suukaikan" || kyushu)
                return false;
            acceptReach(committed);
        } else {
            return false;
        }
        phase = Phase::KyokuOver;
        return true;
    }

    bool transition(const json& ev, std::vector<json>& committed) {
        const auto type = string(ev, "type");
        const int actor = integer(ev, "actor", -1, 0, 2);
        const auto name = string(ev, "pai");
        if (type == "start_game") {
            if (phase != Phase::NoGame) return false;
            id = integer(ev, "id", -1, 0, 2);
            phase = Phase::KyokuIdle;
            return id >= 0;
        }
        if (type == "start_kyoku")
            return (phase == Phase::KyokuIdle || phase == Phase::KyokuOver) &&
                   startKyoku(ev, committed);
        if (type == "end_kyoku") {
            if (phase != Phase::KyokuOver) return false;
            phase = Phase::KyokuIdle;
            return true;
        }
        if (type == "end_game") {
            if (phase != Phase::KyokuIdle) return false;
            resetInput();
            return true;
        }
        if (type == "hora_scores")
            return phase == Phase::KyokuOver && ev.contains("scores") &&
                   ev["scores"].is_array() && ev["scores"].size() == 3 &&
                   std::all_of(ev["scores"].begin(), ev["scores"].end(),
                               [](const json& score) { return score.is_number_integer(); }) &&
                   std::any_of(winners.begin(), winners.end(), [](bool won) { return won; });
        if (type == "ryukyoku") return finishDraw(ev, committed);
        if (type == "dora") return addDora(name, committed);
        if (actor < 0) return false;
        if (type == "tsumo") return draw(actor, name, committed);
        if (type == "dahai") return discard(ev, actor, name);
        if (type == "hora") return finishHora(ev, actor, name);
        if (type == "pon" || type == "daiminkan") return openCall(ev, type, actor, name, committed);
        if (type == "ankan" || type == "kakan" || type == "nukidora")
            return openSupplement(ev, type, actor, name);
        auto& seat = seats[actor];
        if (type == "reach") {
            if (phase != Phase::AwaitDiscard || turn != actor || latestDraw.empty() ||
                seat.declaring || wallLeft < 3 || scores[actor] < 1000 ||
                std::any_of(seat.melds.begin(), seat.melds.end(),
                            [](const Meld& meld) { return meld.kind != "ankan"; }))
                return false;
            seat.declaring = true;
            if (actor == id) {
                riichiDeclared = true;
                daburi = firstTurnClean && ownDahaiCount == 0;
            } else {
                oppRiichi[actor] = true;
            }
            return true;
        }
        if (type == "reach_accepted") {
            const bool declarationWindow = phase == Phase::ResponseWindow &&
                                           window == Window::Discard && turn == actor;
            if (!seat.declaring || seat.acceptanceSeen ||
                (!declarationWindow && !seat.accepted) ||
                phase == Phase::KyokuOver || phase == Phase::KyokuIdle) return false;
            seat.acceptanceSeen = true;
            return true;
        }
        return false;
    }

    bool apply(const json& event, std::vector<json>& committed) {
        if (!event.is_object()) return false;
        const auto type = string(event, "type");
        if (type == "start_kyoku" && !event.contains("tehai") && event.contains("tehais")) {
            auto normalized = event;
            normalized["tehai"] = event["tehais"];
            return apply(normalized, committed);
        }
        if (type == "dora" && !event.contains("pai") && event.contains("dora_marker")) {
            auto normalized = event;
            normalized["pai"] = event["dora_marker"];
            return apply(normalized, committed);
        }
        if (type == "nukidora" && !event.contains("pai")) {
            auto normalized = event;
            normalized["pai"] = "N";
            return apply(normalized, committed);
        }
        if (!transition(event, committed) || !physical()) return false;
        if (type != "reach_accepted" && type != "ankan" &&
            type != "kakan" && type != "nukidora") committed.push_back(event);
        if (type == "start_kyoku" && phase == Phase::AwaitDiscard)
            committed.push_back({{"type", "tsumo"}, {"actor", oya}});
        return true;
    }
};

struct Bot : InputMachine {
    bool useEv = true;
    bool nukiValue = true;
    bool evPon = false;
    bool ponEnabled() const { return useEv && evPon; }
    bool openEv() const { return ponEnabled() && id >= 0 && !seats[id].melds.empty(); }
    // Defense D1 phase 4 (experimental, default OFF; --defense):
    // the EV discard/riichi decisions run through the shared
    // selector / riichi V scan (engine/defense_select.h), the
    // same code as the sim's EvPlayer. --defense-trace writes
    // the JSONL decision traces to stderr (stdout is the mjai
    // channel). Counters accumulate regardless of tracing and
    // are dumped to stderr at EOF.
    long phase5OnlyIndex = -1;
    bool defense = false;
    bool defenseTrace = false;
    EvParams evParams;
    DefenseCounters defCounters;
    long defDecisionIndex = 0;

    PublicTracker pub;

    Counts counts() const { return countsFromTiles(hand); }

    int myScore() const {
        return (id >= 0 && id < (int)scores.size()) ? scores[id] : 0;
    }

    int redFivesInHand() const {
        int n = 0;
        for (const auto& t : hand) if (isRedFive(t)) n++;
        return n;
    }

    // Estimated own draws still ahead after the current one.
    int turnsAhead() const {
        // Same conversion as the sim's evTurnsAhead (players.cpp):
        // wallLeft counts drawable tiles after this draw, and own
        // draws sit at positions 3, 6, 9, ... of the remainder --
        // exactly wallLeft / 3 (floor). The old ceiling form
        // overcounted by one whenever wallLeft % 3 != 0 (bug 7 /
        // GPT P1-7). The [1, 12] clamp mirrors the sim: 1 is the
        // DP minimum horizon, 12 the horizon cap (approximation,
        // see README).
        int t = wallLeft / 3;
        return std::max(1, std::min(12, t));
    }

    EvContext makeEvCtx() const {
        EvContext c;
        c.seatWind = jikaze;
        c.roundWind = bakaze;
        c.doraIndicators = doraIndicators;
        c.nukidora = kita;
        c.redFives = redFivesInHand();
        if (ponEnabled()) {
            c.melds = ownMelds();
            for (const auto& name : hand)
                if (isRedFive(name)) ++c.closedReds[tileIndex(name)];
            for (const auto& m : seats[id].melds)
                for (const auto& name : m.tiles) c.redFives += isRedFive(name);
        }
        // Global part of furiten (temporary / riichi); the
        // river part is carried separately in ownDiscards below
        // and refined per candidate hand in the riichi comparison.
        c.furiten = missed.any() || riichiFuriten;
        // River furiten for the EV ron part is whole-hand since
        // bug 1: if ANY wait is among our own discards, ron is
        // blocked on every wait, so the evaluator suppresses the
        // entire ron part (it tests ownDiscards against the
        // hand's waits). The earlier per-tile reading -- only the
        // discarded wait loses its ron value -- was bug 1 itself.
        c.ownDiscards = ownDiscards;
        c.opponentPressure = false;
        for (int p = 0; p < 3; ++p)
            if (p != id && (oppRiichi[p] || (ponEnabled() ? seats[p].melds.size() >= 2 : oppMelds[p] >= 2)))
                c.opponentPressure = true;
        // Own draws already taken (incl. the tile just drawn):
        // anchors the turn-dependent survival discount.
        c.junme = ownDrawCount;
        return c;
    }

    LegalState legalState(bool hasDrawn) const {
        LegalState state;
        state.hand = counts();
        if (phase5 || ponEnabled()) state.melds = ownMelds();
        state.kansBy = {kansBy[0], kansBy[1], kansBy[2]};
        state.seatWind = jikaze;
        state.roundWind = bakaze;
        state.riichi = riichi || riichiDeclared;
        state.dblRiichi = daburi && state.riichi;
        state.score = myScore();
        state.drawable = wallLeft;
        state.ownDiscardCounts = ownDiscards;
        state.tempFuriten = missed.any();
        state.riichiFuriten = riichiFuriten;
        state.doraIndicators = doraIndicators;
        state.nukidora = kita;
        state.redFives = redFivesInHand();
        if (phase5 || ponEnabled()) for (const auto& m : seats[id].melds)
            for (const auto& name : m.tiles) state.redFives += isRedFive(name);
        state.hasDrawn = hasDrawn;
        state.drawnType = hasDrawn ? tileIndex(drawn) : -1;
        state.drawnRed = hasDrawn && isRedFive(drawn);
        state.drawnFromRinshan = lastDrawRinshan;
        state.liveDraws = ownDrawCount;
        // Kyushu and tenhou/chiihou only test whether callsMade is zero.
        state.callsMade = firstTurnClean ? 0 : 1;
        state.ponCalledType = -1;
        if (openEv() && !hasDrawn && phase == Phase::AwaitDiscard && turn == id &&
            latestDraw.empty() && seats[id].melds.back().kind == "pon")
            state.ponCalledType = tileIndex(seats[id].melds.back().called);
        state.isDealer = (id == oya);
        return state;
    }

    // Pick the concrete tile string to discard for a chosen tile type.
    // Keeps a red five when a normal copy of the same type exists.
    std::string pickTileString(int type) const {
        std::string red;
        for (const auto& t : hand) {
            if (tileIndex(t) != type) continue;
            if (!isRedFive(t)) return t;
            red = t;
        }
        return red;
    }

    // Dora tile for an indicator tile; mirrors sim/sim_types.h
    // doraFromIndicator (incl. the sanma manzu 1m <-> 9m cycle).
    static int doraTypeOf(int ind) {
        if (ind < 27) {
            const int suit = ind / 9, num = ind % 9;
            if (suit == 0 && num == 0) return 8; // 1m -> 9m
            return suit * 9 + (num + 1) % 9;
        }
        if (ind < 31) return 27 + (ind - 27 + 1) % 4; // E->S->W->N->E
        return 31 + (ind - 31 + 1) % 3;              // P->F->C->P
    }

    // Heuristic (v0) discard with the value-aware tie-break and full
    // context: seat / round wind, dora types from the indicators, and
    // protection for a 5-type whose only copy in hand is the red five
    // (pickTileString would have to throw the red one).
    int heuristicDiscardPick(const Counts& c,
                             std::vector<Phase5Candidate>* ranked = nullptr) const {
        std::vector<int> doraTypes;
        for (int ind : doraIndicators) doraTypes.push_back(doraTypeOf(ind));
        std::vector<int> protectedTypes;
        for (int t : {4, 13, 22}) { // 5m / 5p / 5s
            const std::string base = tileName(t);
            bool hasRed = false, hasPlain = false;
            for (const auto& s : hand) {
                if (s == base) hasPlain = true;
                else if (s == base + "r") hasRed = true;
            }
            if (hasRed && !hasPlain) protectedTypes.push_back(t);
        }
        if (openEv()) {
            auto evals = fixedDiscardEvals(c, makeEvCtx());
            const auto state = legalState(!latestDraw.empty());
            evals.erase(std::remove_if(evals.begin(), evals.end(), [&](const auto& e) {
                return !isLegal(state, {DecisionWindow::Draw}, {LegalActionKind::Discard, e.tile});
            }), evals.end());
            if (evals.empty()) return -1;
            if (ranked) *ranked = phase5Rank(evals, jikaze, bakaze, doraTypes, protectedTypes);
            return pickDiscardFromEvals(evals, jikaze, bakaze, doraTypes, protectedTypes);
        }
        if (ranked)
            *ranked = phase5Rank(evaluateDiscards(c), jikaze, bakaze, doraTypes, protectedTypes);
        return bestDiscardRanked(c, jikaze, bakaze, doraTypes, protectedTypes);
    }

    // Both helpers below are for the frozen v0 heuristic only (plan §4-9).
    // Tile types that complete this (3n+1) hand by shape, regardless
    // of yaku. Furiten is defined over these.
    std::vector<int> winningTiles(const Counts& c) const {
        std::vector<int> waits;
        for (int t = 0; t < kTileTypes; t++) {
            if (c[t] >= 4) continue;
            Counts c2 = c;
            c2[t]++;
            if (shanten(c2) == -1) waits.push_back(t);
        }
        return waits;
    }

    bool isFuriten(const std::vector<int>& waits) const {
        if (missed.any() || riichiFuriten) return true;
        for (int t : waits) if (ownDiscards[t] > 0) return true;
        return false;
    }

    // ---- own draw ----

    // Returns true (and fills `out`) when the drawn tile wins by tsumo.
    bool checkTsumoHora(json& out) {
        if ((int)hand.size() % 3 != 2 || tileIndex(drawn) < 0) return false;
        // On this draw, rinshan || drawable == 0 matches the old
        // lastDrawRinshan || lastDrawHaitei (haitei = !rinshan && wallLeft == 0).
        // liveDraws == 1 && callsMade == 0 preserves tenhou/chiihou.
        if (!isLegal(legalState(true), {DecisionWindow::Draw},
                     {LegalActionKind::Tsumo})) return false;
        out = {{"type", "hora"}, {"actor", id}, {"target", id}, {"pai", drawn}};
        return true;
    }

    json dahaiJson(int type) {
        std::string pai = pickTileString(type);
        return {{"type", "dahai"},
                {"actor", id},
                {"pai", pai},
                {"tsumogiri", pai == drawn}};
    }

    // Match sim makeEvCtx for nuki only. Unlike the legacy EV oppMelds
    // counter, melds includes ankan and upgrades pon to kakan in place.
    bool nukiThreatPresent() const {
        for (int p = 0; p < 3; ++p)
            if (p != id && (oppRiichi[p] || seats[p].melds.size() >= 2))
                return true;
        return false;
    }

    bool chooseNukiEv(const Counts& c) const {
        if (openEv()) return fixedNukiGuard(c, makeEvCtx());
        if (nukiGuardOkShared(c)) return true;
        if (!nukiValue || riichiDeclared || riichi || !seats[id].melds.empty()) return false;
        const auto ev = makeEvCtx();
        const NukiContext ctx{visible, doraIndicators, kita, ev.redFives,
                              jikaze, bakaze, ownDrawCount, wallLeft, id == oya};
        return nukiValuePolicyApplies(c, ctx, nukiThreatPresent()) &&
               nukiValueSelects(estimateNukiDelta(computeNukiFeatures(c, ctx)));
    }

    json riichiDraw() {
        if (phase5) {
            const auto state = legalState(true);
            if (state.drawnType == kNorth &&
                isLegal(state, {DecisionWindow::Draw}, {LegalActionKind::Nuki})) {
                ++defCounters.riichiNuki;
                return {{"type", "nukidora"}, {"actor", id}, {"pai", "N"}};
            }
            if (isLegal(state, {DecisionWindow::Draw},
                        {LegalActionKind::Ankan, state.drawnType})) {
                std::vector<std::string> consumed;
                for (const auto& name : hand)
                    if (tileIndex(name) == state.drawnType) consumed.push_back(name);
                ++defCounters.riichiAnkan;
                if (totalKans() == 3 && kansBy[id] < 3) ++defCounters.riichiAnkanSuukaikan;
                return {{"type", "ankan"}, {"actor", id}, {"consumed", consumed}};
            }
        }
        if (useEv && defense) ++defCounters.tsumogiriDecisions;
        return {{"type", "dahai"}, {"actor", id}, {"pai", drawn}, {"tsumogiri", true}};
    }

    LossContext defenseLoss(const Counts& c) const {
        const PublicInfo& info = pub.info();
        int totalNuki = 0;
        for (int p = 0; p < 3; ++p)
            totalNuki += info.seats[p].nukiCount;
        LossContext lctx;
        lctx.info = &info;
        lctx.self = id;
        lctx.dealer = oya;
        lctx.pub = visible;
        lctx.ownHand = c;
        lctx.remainingDraws = wallLeft;
        // Invalid honba supply -> -1 sentinel: the shared
        // validator rejects it and the whole decision falls
        // back to the recorded A0 pick (addendum 6.4).
        lctx.honba = honbaValid ? honba : -1;
        lctx.doraBand =
            publicDoraBand(visible, doraIndicators, totalNuki);
        return lctx;
    }

    Phase5Result phase5Pick(const Counts& c) const {
        std::vector<Phase5Candidate> ranked;
        const int legacy = heuristicDiscardPick(c, &ranked);
        const auto state = legalState(true);
        ranked.erase(std::remove_if(ranked.begin(), ranked.end(), [&](const auto& candidate) {
            return !isLegal(state, {DecisionWindow::Draw},
                            {LegalActionKind::Discard, candidate.tile});
        }), ranked.end());
        return selectPhase5Fallback(defenseLoss(c), ranked, legacy, false);
    }

    void logPhase5(Phase5Path path, const Phase5Result& result, bool paired, int front = -1) {
        defCounters.addPhase5Fallback(path, result);
        const long index = paired ? defDecisionIndex : phase5OnlyIndex--;
        if (defenseTrace)
            std::cerr << phase5TraceJson({"bot", index, id}, path, result, front) << '\n';
    }

    json actOnTsumoEv() {
        json hora;
        if (checkTsumoHora(hora)) return hora;
        Counts c = counts();
        // Kyushu kyuhai (batch C1): on our first draw, with no
        // calls made by anyone yet (firstTurnClean), declare the
        // abort when the hand fails the kokushi root screen badly
        // (ev.h: kyushuKyuhaiPolicy). In mjai the declaration is
        // the ryukyoku action answering our own tsumo. Declared
        // before the nukidora decision below: nukidora is a call
        // and would void the abort. The --heuristic mode is the
        // frozen v0 baseline and does not declare.
        // Policy still requires exactly nine types within the API's >= 9.
        const bool open = openEv();
        if (!open && isLegal(legalState(true), {DecisionWindow::Draw}, {LegalActionKind::Kyushu}) &&
            kyushuKyuhaiPolicy(c)) {
            return {{"type", "ryukyoku"}};
        }
        if (riichiDeclared || riichi) return riichiDraw();
        // Nukidora needs a rinshan tile: with the wall exhausted
        // (wallLeft == 0 after this draw) there is none, and the
        // sim engine rejects the action outright (bug 12 / Codex
        // trial finding: the bot nukied on the haitei draw).
        // Riichi already returned above, so the API uses the same wall and North gates.
        if (isLegal(legalState(true), {DecisionWindow::Draw}, {LegalActionKind::Nuki}) &&
            chooseNukiEv(c)) {
            if (defense) ++defCounters.nukiDecisions; // counted only (phase 5)
            return {{"type", "nukidora"}, {"actor", id}, {"pai", "N"}};
        }
        const int turns = turnsAhead();
        const EvParams& params = evParams;
        EvContext ectx = makeEvCtx();
        std::vector<DiscardEv> evals;
        std::array<int, kTileTypes> effTurns;
        effTurns.fill(-1);
        // Addendum 6.4 failure channel (delta re-verification
        // of must-fix 2): only the defense-ON path opts in, so
        // the OFF path keeps the evaluator's historical
        // behavior unconditionally.
        bool rootInvalid = false;
        try {
            evals = evaluateDiscardsEv(c, visible, ectx, params, turns,
                                       nullptr,
                                       defense ? &effTurns : nullptr,
                                       defense ? &rootInvalid : nullptr);
        } catch (const std::exception&) {
            evals.clear();
        }
        if (evals.empty()) {
            int pick;
            if (defense && phase5) {
                const auto result = phase5Pick(c);
                logPhase5(Phase5Path::BotEvEmpty, result, rootInvalid);
                pick = result.selectedTile;
            } else {
                pick = heuristicDiscardPick(c);
            }
            if (defense && rootInvalid) {
                // Every root candidate was invalid: no usable
                // A0 exists (addendum section 10), so the
                // legacy heuristic exit IS the action --
                // recorded as a whole-decision fallback
                // (counters + FALLBACK trace, addendum 6.4),
                // not as a plain evaluator fallback.
                SelectorInput sin;
                sin.a0Tile = -1;
                const SelectionResult fb = defenseInvalidInputFallback(
                    sin, "root candidate non-finite");
                defCounters.addSelection(fb);
                if (defenseTrace) {
                    SelectionResult tr = fb;
                    tr.selectedTile = pick;
                    DefenseTraceContext tc;
                    tc.source = "bot";
                    tc.decisionIndex = defDecisionIndex;
                    tc.seat = id;
                    tc.dealer = oya;
                    tc.honba = honba;
                    tc.remainingDraws = wallLeft;
                    std::cerr << selectionTraceJson(tc, tr, nullptr,
                                                    "dahai")
                              << "\n";
                }
                ++defDecisionIndex;
                return dahaiJson(pick);
            }
            if (defense) ++defCounters.evFallbacks; // counted only (phase 5)
            return dahaiJson(pick);
        }
        // Root kokushi entry screen (batch C1, ev.h): the dama
        // discard we would actually play is the first unblocked
        // entry; the riichi comparison below must beat THAT
        // discard (the audit 8-2 guard applied to the screened
        // pick), exactly as in EvPlayer. Riichi candidates are
        // tenpai discards and are never blocked.
        const DiscardEv& front = open ? evals.front() : evals[kokushiScreenPick(c, evals)];

        // Defense D1 phase 4 (--defense, default OFF): the shared
        // selector re-ranks the same evals by V = A - L and the
        // riichi decision runs the addendum section-4 scan, the
        // identical code path as the sim's EvPlayer. A whole-
        // decision selector fallback falls through to the OFF
        // selection below on the same evals (the recorded A0
        // decision, 8-2 guard included).
        // Must-fix 2 (Codex phase-4 verification): on a fallback
        // the trace must record the legacy action ACTUALLY taken
        // -- the legacy riichi decision below can declare on a
        // different tile than the recorded A0 pick -- so the
        // fallback trace is owed until that action is known.
        bool defFallbackTraceOwed = false;
        SelectionResult defFallbackSel;
        if (defense) {
            const auto lctx = defenseLoss(c);
            SelectorInput sin;
            sin.loss = lctx;
            if (open) sin.fixedMelds = static_cast<int>(ectx.melds.size());
            sin.a0Tile = front.tile;
            sin.cands.reserve(evals.size());
            for (size_t i = 0; i < evals.size(); ++i) {
                SelectorCandidate sc;
                sc.tile = evals[i].tile;
                sc.A = evals[i].ev;
                sc.winProb = evals[i].winProb;
                sc.actionId = static_cast<int>(i);
                sin.cands.push_back(sc);
            }
            // A non-finite root candidate is a global failure
            // (addendum 6.4): the selector never runs -- the
            // whole decision takes the recorded fallback
            // below, exactly as a selectDiscard fallback does.
            // The fallback action is A0' as defined in
            // addendum section 10: `front` above and the
            // legacy riichi decision below both operate on
            // this same filtered vector, i.e. the legacy
            // pipeline run over the finite survivors only.
            const SelectionResult sel =
                rootInvalid ? defenseInvalidInputFallback(
                                  sin, "root candidate non-finite")
                            : selectDiscard(sin);
            defCounters.addSelection(sel);
            RiichiScanResult scan;
            bool scanRan = false;
            // The wall gate (wallLeft >= 3) applies BEFORE the
            // scan, exactly as in the sim (must-fix 3): with
            // fewer draws left the scan must not run at all --
            // otherwise candidates are evaluated and counted
            // (and a shadow mode change traced) for a declaration
            // the emission-side gate would then refuse.
            if (!open && !sel.fallback && myScore() >= 1000 && wallLeft >= 3) {
                // Chiitoi is always included at tenpai or better, so
                // shantenGated(after) == 0 iff shanten(after) == 0.
                const LegalState state = legalState(true);
                std::vector<RiichiCandidateEval> rc;
                for (size_t i = 0; i < evals.size(); ++i) {
                    if (!isLegal(state, {DecisionWindow::Draw},
                                 {LegalActionKind::Riichi, evals[i].tile})) continue;
                    Counts after = c;
                    after[evals[i].tile]--;
                    RiichiCandidateEval rce;
                    rce.tile = evals[i].tile;
                    rce.actionId = static_cast<int>(i);
                    rce.A_dama = evals[i].ev; // root A(t), addendum 4
                    rce.L = sel.cands[i].risk.L;
                    rce.pAny = sel.cands[i].risk.pAny;
                    rce.safeCount = sel.cands[i].safeCount;
                    // Unavailable until the evaluation succeeds
                    // (must-fix 4): a failed candidate traces
                    // nulls + a reason, never default zeroes.
                    rce.A_reach =
                        std::numeric_limits<double>::quiet_NaN();
                    rce.q = std::numeric_limits<double>::quiet_NaN();
                    Counts visAfter = visible;
                    visAfter[evals[i].tile]++;
                    EvContext rctx = ectx;
                    rctx.ownDiscards[evals[i].tile]++;
                    rctx.riichi = true;
                    try {
                        const EvResult ri =
                            evaluateHand(after, visAfter, rctx, params,
                                         effTurns[evals[i].tile]);
                        if (!std::isfinite(ri.ev)) {
                            rce.evalOk = false;
                            rce.failReason = "riichi ev non-finite";
                        } else if (!std::isfinite(ri.winProb) ||
                                   ri.winProb < 0.0 || ri.winProb > 1.0) {
                            rce.evalOk = false;
                            rce.failReason = "riichi winProb invalid";
                        } else {
                            rce.A_reach = ri.ev;
                            rce.q = ri.winProb;
                        }
                    } catch (const std::exception&) {
                        rce.evalOk = false; // this candidate only (6.4)
                        rce.failReason = "evaluateHand threw";
                    }
                    rc.push_back(rce);
                }
                const SelectorCandidate& selCand =
                    sel.cands[sel.selectedIndex];
                scan = scanRiichi(rc, selCand.V, selCand.V1,
                                  sel.selectedTile, sel.shadowTile);
                defCounters.addRiichiScan(scan);
                scanRan = true;
            }
            if (!sel.fallback) {
                if (defenseTrace) {
                    DefenseTraceContext tc;
                    tc.source = "bot";
                    tc.decisionIndex = defDecisionIndex;
                    tc.seat = id;
                    tc.dealer = oya;
                    tc.honba = honba;
                    tc.remainingDraws = wallLeft;
                    std::cerr << selectionTraceJson(
                                     tc, sel, scanRan ? &scan : nullptr)
                              << "\n";
                }
                ++defDecisionIndex;
                if (scanRan && scan.declare && wallLeft >= 3) {
                    reachDiscard = pickTileString(scan.tile);
                    reachDiscardTsumogiri = (reachDiscard == drawn);
                    pendingReach = true;
                    riichiDeclared = true;
                    daburi = firstTurnClean && ownDahaiCount == 0;
                    return {{"type", "reach"}, {"actor", id}};
                }
                return dahaiJson(sel.selectedTile);
            }
            // Selector fallback: the OFF selection below IS the
            // action; its trace is emitted once it is known.
            defFallbackSel = sel;
            defFallbackTraceOwed = true;
        }

        // Riichi decision: for discards that leave a tenpai hand,
        // compare the hand's EV locked in riichi vs staying dama.
        // The action is composed into legacyAction (rather than
        // returned inline) so a selector-fallback trace owed from
        // the defense block above can record the actual tile and
        // mode before the single return (must-fix 2).
        json legacyAction;
        int legacyTile = front.tile;
        bool legacyReach = false;
        std::optional<Phase5Result> root;
        if (defense && phase5 && rootInvalid) root = phase5Pick(c);
        if (!open && myScore() >= 1000) {
            const int reachTurns = params.commonTurnEnabled
                                       ? commonRootTurns(c, turns, params)
                                       : turns;
            // Same chiitoi exception as in the defense scan: gated tenpai
            // equals API tenpai. The API rejects candidates below the wall
            // threshold, where the emission gate already prevented reach.
            const LegalState state = legalState(true);
            int bestReachTile = -1;
            double bestReachEv = 0.0;
            for (const auto& e : evals) {
                if (!isLegal(state, {DecisionWindow::Draw},
                             {LegalActionKind::Riichi, e.tile})) continue;
                Counts after = c;
                after[e.tile]--;
                Counts visAfter = visible;
                visAfter[e.tile]++;
                // The candidate discard joins our river for this
                // evaluation: the evaluator recomputes river
                // furiten per state from ownDiscards, so a dama
                // line whose waits swap away from the discarded
                // tile regains its ron, while a line landing back
                // on it stays furiten. (The previous encoding
                // stamped the global furiten flag whenever the
                // candidate hand's own waits touched the river,
                // suppressing ron on every later state too --
                // redesign stage 2, 2026-12-08.)
                EvContext hctx = ectx;
                hctx.ownDiscards[e.tile]++;
                try {
                    EvResult dama = evaluateHand(after, visAfter, hctx, params, reachTurns);
                    EvContext rctx = hctx;
                    rctx.riichi = true;
                    EvResult ri = evaluateHand(after, visAfter, rctx, params, reachTurns);
                    if (ri.ev > dama.ev && (bestReachTile < 0 || ri.ev > bestReachEv)) {
                        bestReachTile = e.tile;
                        bestReachEv = ri.ev;
                    }
                } catch (const std::exception&) {
                    continue;
                }
            }
            // Declare only if the riichi candidate also beats the
            // best overall discard outcome: the screened front pick
            // may be a shanten-back whose dama EV exceeds the riichi
            // EV, and the riichi comparison must not silently
            // override the discard evaluation's pick (audit
            // 2026-12-06, finding 8-2). When the front pick IS the
            // riichi candidate, ri.ev > dama.ev above is the whole
            // criterion.
            // The sim engine rejects a reach declaration when
            // fewer than 3 drawable tiles remain after this draw;
            // wallLeft is exactly that count here, so the bot
            // applies the same rule instead of declaring a riichi
            // the engine would refuse (redesign stage 4,
            // 2026-12-08).
            if (bestReachTile >= 0 && wallLeft >= 3 &&
                (front.tile == bestReachTile ||
                 bestReachEv > front.ev)) {
                legacyTile = bestReachTile;
                legacyReach = true;
            }
        }
        if (root) {
            root->compareRootLegacy(legacyTile);
            logPhase5(Phase5Path::RootNonFinite, *root, true, front.tile);
            legacyTile = root->selectedTile;
            if (root->scored()) legacyReach = false;
        }
        // Commit reach state only for the action actually emitted.
        if (legacyReach) {
            reachDiscard = pickTileString(legacyTile);
            reachDiscardTsumogiri = (reachDiscard == drawn);
            pendingReach = true;
            riichiDeclared = true;
            daburi = firstTurnClean && ownDahaiCount == 0;
            legacyAction = {{"type", "reach"}, {"actor", id}};
        } else {
            legacyAction = dahaiJson(legacyTile);
        }
        if (defFallbackTraceOwed) {
            if (defenseTrace) {
                SelectionResult tr = defFallbackSel;
                tr.selectedTile = legacyTile;
                DefenseTraceContext tc;
                tc.source = "bot";
                tc.decisionIndex = defDecisionIndex;
                tc.seat = id;
                tc.dealer = oya;
                tc.honba = honba;
                tc.remainingDraws = wallLeft;
                std::cerr << selectionTraceJson(
                                 tc, tr, nullptr,
                                 legacyReach ? "reach" : "dahai")
                          << "\n";
            }
            ++defDecisionIndex;
        }
        return legacyAction;
    }

    json actOnTsumoHeuristic() {
        Counts c = counts();
        // The bot plays closed hands only, so a complete draw always has
        // menzen tsumo yaku. For consistent inputs, shanten == -1 agrees
        // with the API's tsumo legality check.
        // The frozen heuristic exceptions cover riichi without a score gate
        // and shape-only ron. Tsumo uses the shared check.
        json hora;
        if (checkTsumoHora(hora)) return hora;
        if (riichiDeclared || riichi) return riichiDraw();
        // Riichi already returned above, so the API uses the same wall and North gates.
        if (isLegal(legalState(true), {DecisionWindow::Draw}, {LegalActionKind::Nuki}) &&
            nukiGuardOkShared(c)) {
            return {{"type", "nukidora"}, {"actor", id}, {"pai", "N"}};
        }
        if (!riichi && !riichiDeclared) {
            int bestType = -1, bestUkeire = -1;
            for (const auto& e : evaluateDiscards(c)) {
                if (e.shanten == 0 && e.ukeire > bestUkeire) {
                    bestType = e.tile;
                    bestUkeire = e.ukeire;
                }
            }
            // Same wall guard as the EV path: no reach declaration
            // with fewer than 3 drawable tiles left (stage 4).
            // Frozen v0 riichi policy has no score gate (plan §4-8).
            if (bestType >= 0 && bestUkeire >= 2 && wallLeft >= 3) {
                reachDiscard = pickTileString(bestType);
                reachDiscardTsumogiri = (reachDiscard == drawn);
                pendingReach = true;
                riichiDeclared = true;
                daburi = firstTurnClean && ownDahaiCount == 0;
                return {{"type", "reach"}, {"actor", id}};
            }
        }
        return dahaiJson(heuristicDiscardPick(c));
    }

    json actOnTsumo() { return useEv ? actOnTsumoEv() : actOnTsumoHeuristic(); }

    json actOnReachFollowUp() {
        pendingReach = false;
        return {{"type", "dahai"},
                {"actor", id},
                {"pai", reachDiscard},
                {"tsumogiri", reachDiscardTsumogiri}};
    }

    // ---- responses to others' discards ----

    // wasRonnable ignores furiten for the pass-furiten bookkeeping.
    bool evalRon(int idx, DecisionWindow window, KanKind kan, bool& wasRonnable) {
        wasRonnable = false;
        if ((int)hand.size() % 3 != 1) return false;
        // A fifth copy cannot exist in a consistent stream; the old
        // winningTiles scan excluded types already held four times,
        // and the API/score path does not re-check the copy limit.
        if (idx >= 0 && idx < kTileTypes && counts()[idx] >= 4) return false;
        // Red fives only add dora, so tileRed=false preserves legality
        // with the bot's previous input of red fives in hand only.
        WindowContext w{window, idx, false};
        w.kan = kan;
        w.discardFromLiveDraw = discardFromLiveDraw;
        const LegalState state = legalState(false);
        LegalState withoutFuriten = state;
        withoutFuriten.tempFuriten = withoutFuriten.riichiFuriten = false;
        withoutFuriten.ownDiscardCounts.fill(0);
        wasRonnable = isLegal(withoutFuriten, w, {LegalActionKind::Ron});
        return wasRonnable && isLegal(state, w, {LegalActionKind::Ron});
    }

    json afterPon() {
        const auto state = legalState(false);
        const int called = state.ponCalledType;
        auto legal = [&](int d) {
            return d >= 0 && d < kTileTypes &&
                   isLegal(state, {DecisionWindow::Draw}, {LegalActionKind::Discard, d});
        };
        int d = std::exchange(pendingPonDiscard, -1);
        if (!legal(d)) {
            try {
                auto p = evParams;
                const auto ctx = makeEvCtx();
                const int turns = ponTurns(turnsAhead(), state.hand, ctx, p, called);
                d = bestPonDiscard(defenseLoss(state.hand), ctx, p, turns, called).d;
            } catch (const std::exception&) {
                d = -1;
            }
            if (!legal(d)) d = heuristicDiscardPick(state.hand);
        }
        if (!legal(d)) return {{"type", "none"}};
        return {{"type", "dahai"}, {"actor", id}, {"pai", pickTileString(d)}, {"tsumogiri", false}};
    }

    json actOnOthersDahaiEv(const json& ev) {
        std::string pai = ev.value("pai", "");
        int idx = tileIndex(pai);
        if (idx < 0) return {{"type", "none"}};
        bool wasRonnable = false;
        if (evalRon(idx, DecisionWindow::DiscardResponse, KanKind::Kakan, wasRonnable)) {
            return {{"type", "hora"},
                    {"actor", id},
                    {"target", ev.value("actor", -1)},
                    {"pai", pai}};
        }
        // U02: only ron can interrupt a pending four-kan abort.
        if (ponEnabled() && !fourKanAbort()) {
            const WindowContext window{DecisionWindow::DiscardResponse, idx, isRedFive(pai)};
            const auto state = legalState(false);
            if (isLegal(state, window, {LegalActionKind::Pon})) {
                const auto r = decidePonEv(defenseLoss(state.hand), makeEvCtx(), idx,
                                           window.tileRed, evParams, turnsAhead());
                if (r.wouldPon()) {
                    pendingPonDiscard = r.best.d;
                    std::vector<std::string> consumed(2, tileName(idx));
                    for (int i = 0; i < r.consumeRed; ++i) consumed[1-i] += "r";
                    return {{"type", "pon"}, {"actor", id}, {"target", turn},
                            {"pai", pai}, {"consumed", consumed}};
                }
            }
        }
        noteMiss(idx);
        return {{"type", "none"}};
    }

    // Ron window on an opponent's kan: a kakan may be ronned by
    // any winning hand (chankan; the situational-only case is
    // included via evalRon), an ankan only by kokushi. Passing
    // sets no furiten here: the bot notes pass furiten only on
    // dahai windows, a frozen divergence from the sim (which
    // also notes it on kan windows; plan section 4-10).
    // The v0 heuristic bot never used these windows and stays frozen.
    json actOnKanRon(const json& ev, bool kakan) {
        if (!useEv) return {{"type", "none"}};
        std::string pai;
        if (kakan) {
            pai = ev.value("pai", "");
        } else if (ev.contains("consumed") && ev["consumed"].is_array() &&
                   !ev["consumed"].empty() &&
                   ev["consumed"][0].is_string()) {
            pai = ev["consumed"][0].get<std::string>();
        }
        int idx = tileIndex(pai);
        if (idx < 0) return {{"type", "none"}};
        bool wasRonnable = false;
        if (evalRon(idx, DecisionWindow::KanResponse,
                    kakan ? KanKind::Kakan : KanKind::Ankan, wasRonnable)) {
            return {{"type", "hora"},
                    {"actor", id},
                    {"target", ev.value("actor", -1)},
                    {"pai", pai}};
        }
        return {{"type", "none"}};
    }

    // Ron window on an opponent's nukied North: a plain ron, no
    // chankan yaku (rules-notes 2026-12-06). Ippatsu for a riichi
    // player in whose ippatsu turn the North was nukied is part of
    // the referee's scoring (the sim likewise evaluates the window
    // before clearing ippatsu); the win itself already stands on
    // the hand's own yaku. v3 §3: like the sim, never set pass furiten here.
    json actOnNukiRon(const json& ev) {
        if (!useEv) return {{"type", "none"}};
        bool wasRonnable = false;
        if (evalRon(kNorth, DecisionWindow::NukiResponse, KanKind::Kakan, wasRonnable)) {
            return {{"type", "hora"},
                    {"actor", id},
                    {"target", ev.value("actor", -1)},
                    {"pai", "N"}};
        }
        return {{"type", "none"}};
    }

    json actOnOthersDahaiHeuristic(const json& ev) {
        if (riichi) {
            std::string pai = ev.value("pai", "");
            Counts c = counts();
            int idx = tileIndex(pai);
            if (idx >= 0 && c[idx] < 4) {
                c[idx]++;
                if (shanten(c) == -1) {
                    // Furiten binds the heuristic bot exactly as
                    // it binds the EV bot: a hand that has discarded
                    // any of its waits (or passed a win) may not
                    // ron. v0's shape-only looseness about yaku is
                    // frozen baseline behavior, but legality is not
                    // a heuristic choice (bug 9 / Codex trial
                    // finding 2: this path used to hora on a tile
                    // already in the bot's own river).
                    if (isFuriten(winningTiles(counts()))) {
                        return {{"type", "none"}};
                    }
                    return {{"type", "hora"},
                            {"actor", id},
                            {"target", ev.value("actor", -1)},
                            {"pai", pai}};
                }
            }
        }
        return {{"type", "none"}};
    }

    json actOnOthersDahai(const json& ev) {
        // The v0 shape-only test assumes four concealed sets.
        if (phase5 && riichi && !seats[id].melds.empty()) return actOnOthersDahaiEv(ev);
        return useEv ? actOnOthersDahaiEv(ev) : actOnOthersDahaiHeuristic(ev);
    }

    // Forward one event to the phase-1 public-information tracker.
    // Replay the committed transitions in order. Acceptance and
    // supplement calls enter this stream once their windows resolve.
    void trackEvent(const json& ev) {
        const std::string type = ev.value("type", "");
        const int actor = integer(ev, "actor", -1, 0, 2);
        if (type == "start_kyoku") {
            pub.resetKyoku();
        } else if (type == "tsumo") {
            pub.onTsumo(actor);
        } else if (type == "dahai") {
            pub.onDahai(actor, tileIndex(ev.value("pai", "")));
        } else if (type == "reach") {
            pub.onReach(actor);
        } else if (type == "reach_accepted") {
            pub.onReachAccepted(actor);
        } else if (type == "nukidora") {
            pub.onNukidora(actor);
        } else if (type == "pon" || type == "daiminkan") {
            pub.onCall(actor, CallKind::Open);
        } else if (type == "ankan") {
            pub.onCall(actor, CallKind::Ankan);
        } else if (type == "kakan") {
            pub.onCall(actor, CallKind::Kakan);
        } else if (type == "hora") {
            pub.onHora(actor, ev.value("target", -1));
        } else if (type == "ryukyoku" || type == "end_kyoku") {
            pub.onKyokuEnd();
        }
    }

    json process(const json& events) {
        const json none = {{"type", "none"}};
        if (!events.is_array() || events.empty()) return none;

        InputMachine next = *this;
        std::vector<json> committed;
        const json* response = nullptr;
        for (const auto& event : events) {
            // A batch can advance past a discard without invoking the response
            // policy. Record that pass before a call changes the closed hand.
            if (useEv && next.phase == Phase::ResponseWindow &&
                next.window == Window::Discard && next.turn != next.id) {
                const auto kind = string(event, "type");
                const bool ownPon = ponEnabled() && kind == "pon" &&
                                    integer(event, "actor", -1, 0, 2) == next.id;
                if (!ownPon && (kind == "tsumo" || kind == "pon" || kind == "daiminkan"))
                    next.noteMiss(tileIndex(next.windowTile));
            }
            if (!next.apply(event, committed)) return none;
            const auto& type = event["type"];
            // Keep a proposal only through metadata and the matching echo.
            // InputMachine is staged so a rejected batch cannot consume it.
            if (ponEnabled() && type != "dora" && type != "reach_accepted" &&
                !(type == "pon" && next.turn == next.id))
                next.pendingPonDiscard = -1;
            if (type != "dora" && type != "reach_accepted" && type != "hora_scores")
                response = &event;
        }

        static_cast<InputMachine&>(*this) = std::move(next);
        for (const auto& event : committed) trackEvent(event);
        if (!response || id < 0) return none;
        if (!ponEnabled()) {
            for (const auto& m : seats[id].melds)
                if (!phase5 || m.kind != "ankan") return none;
        }
        const auto& event = *response;
        if (phase == Phase::AwaitDiscard && turn == id) {
            if (ponEnabled() && event["type"] == "pon") return afterPon();
            if (event["type"] == "tsumo" || event["type"] == "start_kyoku")
                return actOnTsumo();
            if (event["type"] == "reach" && pendingReach) return actOnReachFollowUp();
        }
        if (phase != Phase::ResponseWindow || turn == id) return none;
        if (window == Window::Discard) return actOnOthersDahai(event);
        if (window == Window::Nuki) return actOnNukiRon(event);
        return actOnKanRon(supplement, window == Window::Kakan);
    }

};

} // namespace

int main(int argc, char** argv) {
    Bot bot;
    for (int i = 1; i < argc; i++) {
        if (std::string(argv[i]) == "--heuristic")
            bot.useEv = false;
        else if (std::string(argv[i]) == "--ev-pon")
            bot.evPon = true;
        else if (std::string(argv[i]) == "--no-ev-pon")
            bot.evPon = false;
        else if (std::string(argv[i]) == "--nuki-value")
            bot.nukiValue = true;
        else if (std::string(argv[i]) == "--no-nuki-value")
            bot.nukiValue = false;
        else if (std::string(argv[i]) == "--phase5")
            bot.phase5 = true;
        else if (std::string(argv[i]) == "--no-phase5")
            bot.phase5 = false;
        else if (std::string(argv[i]) == "--defense")
            bot.defense = true;
        else if (std::string(argv[i]) == "--defense-trace")
            bot.defenseTrace = true;
        else if (std::string(argv[i]) == "--common-turn-cap")
            bot.evParams.commonTurnCapEnabled = true;
        else if (std::string(argv[i]) == "--no-common-turn-cap")
            bot.evParams.commonTurnCapEnabled = false;
        else if (std::string(argv[i]) == "--common-turn")
            bot.evParams.commonTurnEnabled = true;
        else if (std::string(argv[i]) == "--no-common-turn")
            bot.evParams.commonTurnEnabled = false;
    }
    std::string line;
    while (std::getline(std::cin, line)) {
        json events;
        try {
            events = json::parse(line);
        } catch (const std::exception&) {
            std::cout << "{\"type\":\"none\"}" << std::endl;
            continue;
        }
        std::cout << bot.process(events).dump() << std::endl;
    }
    if (bot.defense || bot.phase5) {
        const DefenseCounters& dc = bot.defCounters;
        std::fprintf(
            stderr,
            "{\"type\":\"defense_counters\",\"decisions\":%ld,"
            "\"fallbacks\":%ld,\"changed_vs_a0\":%ld,"
            "\"changed_vs_raw_attack\":%ld,\"push\":%ld,"
            "\"safe_natural\":%ld,\"mawashi\":%ld,\"fold_like\":%ld,"
            "\"other_change\":%ld,\"shadow_changed\":%ld,"
            "\"top_ties\":%ld,\"invariant_violations\":%ld,"
            "\"riichi_scans\":%ld,\"riichi_declares\":%ld,"
            "\"riichi_candidate_eval_failures\":%ld,"
            "\"riichi_shadow_mode_changes\":%ld,"
            "\"riichi_shadow_tile_changes\":%ld,"
            "\"bypass_high_shanten\":%ld,\"ev_fallbacks\":%ld,"
            "\"nuki_decisions\":%ld,\"tsumogiri_decisions\":%ld,\"phase5\":%s}\n",
            dc.decisions, dc.fallbacks, dc.changedVsA0,
            dc.changedVsRawAttack, dc.labelPushUnchanged,
            dc.labelSafeNatural, dc.labelMawashi, dc.labelFoldLike,
            dc.labelOtherChange, dc.shadowChanged, dc.topTies,
            dc.invariantViolations, dc.riichiScans, dc.riichiDeclares,
            dc.riichiCandidateEvalFailures, dc.riichiShadowModeChanges,
            dc.riichiShadowTileChanges, dc.bypassHighShanten,
            dc.evFallbacks, dc.nukiDecisions, dc.tsumogiriDecisions,
            dc.phase5Json().c_str());
    }
    return 0;
}
