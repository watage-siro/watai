#pragma once

// Phase 3 simulator: kyoku engine + hanchan runner (Majsoul ranked
// sanma, docs/rules-notes.md). Players plug in via sim::Player
// (sim_types.h); the engine is authoritative for legality and
// scoring (engine/score.cpp + situational-yaku adjustments).

#include <array>
#include <cstdint>
#include <functional>
#include <ostream>
#include <string>
#include <vector>

#include "sim_types.h"

namespace sim {

struct KyokuOutcome {
    bool abort = false;      // kyushu kyuhai / suukaikan
    bool ryukyoku = false;   // exhaustive draw WITHOUT nagashi mangan
    // v3.0 §8 supersedes the 2026-12-07 reset ruling: nagashi
    // preserves honba on dealer rotation, adds one on dealer tenpai.
    bool nagashiSettled = false;
    bool dealerRepeat = false;
    std::array<int, 3> delta{}; // score change over the kyoku
    std::array<int, 3> riichiDeclared{};
    std::array<int, 3> wins{};        // ron + tsumo wins this kyoku
    std::array<int, 3> winHandPoints{}; // hand points (excl. honba/sticks)
    std::array<int, 3> dealIn{};      // dealt into a ron (discarder / nuki)
    std::array<bool, 3> tenpai{};     // tenpai at exhaustive draw
    int nagashi = -1; // first winner from dealer, or -1 (compatibility)
    std::array<bool, 3> nagashiWinners{};
    int paoU03Determinations = 0;
    int u07 = 0; // Kan completed with delayed dora pending
    int paoSettlements = 0;
    uint64_t wallHash = 0; // initial wall, never exposed to players or mjai logs
    std::array<int, 3> nagashiDeltas(int dealer) const;
};

struct EngineOptions {
    // Run the invariant checker after every engine event (tile and
    // score conservation, hand-size sanity). Violations are counted
    // and reported through onViolation (first few messages kept).
    bool validate = false;
    std::ostream* log = nullptr; // mjai JSONL, one event per line
    std::function<void(const std::string&)> onViolation;
    int logEvSeat = -1; // start_game metadata only; omit when no EV seat
};

struct HanchanResult {
    std::vector<KyokuOutcome> kyoku;
    std::array<int, 3> finalScores{};
    long paoU03Determinations = 0;
    long u07 = 0; // Kan completed with delayed dora pending
    long paoSettlements = 0;
    long violations = 0;
    long fallbacks = 0; // illegal player actions replaced by the engine
};

// Plays one full hanchan (E1-3, S1-3, West extension per rules) with
// the three players seated at seats 0..2 (seat 0 is the first
// dealer). Per-kyoku wall seeds derive deterministically from
// `seedBase` and the kyoku ordinal, so CRN lineups share walls.
HanchanResult playHanchan(std::array<Player*, 3> players, uint64_t seedBase,
                          const EngineOptions& opt);

} // namespace sim
