// sim_run: hanchan runner + stats.
//   --games N              hanchan count (with --crn: wall-seed sets)
//   --ev-seat-profile P    live | sim | none (default sim)
//   --environment l0|l1    heuristic (default) or fixed EV opponents (CRN only)
//   --ev-seat K            EV seat when not using --crn (default 0)
//   --seed S               base seed (default 1)
//   --crn                  common random numbers: per seed, 3 hanchan
//                          rotating the EV seat through all seats on
//                          identical per-kyoku wall seeds
//   --log PATH             write mjai JSONL for every hanchan
//   --validate             run the invariant checker after every event
//   --ev-defense           defense D1 phase 4 ON for the EV seat
//                          (default OFF; OFF reproduces the
//                          pre-phase-4 selection exactly)
//   --defense-trace PATH   write JSONL defense decision traces
//                          (implies --ev-defense)
//   --ev-[no-]nuki-value   early structural nuki estimator (default ON)
//   --ev-ron-windows / --no-ev-ron-windows  target and L1 kan/nuki ron (default off)
//   --l0-ron-windows / --no-l0-ron-windows  L0 kan/nuki ron (default off)
//   --ev-pon               enable EV seat pon decisions (default OFF)
//   --pon-log PATH         log decisions as JSONL (implies --ev-pon)
//   --kan-shadow-indicator-sample K sample K delayed indicator types (default exact)
//   --kan-shadow-log PATH log EV kan opportunities without changing policy
//   --pon-census PATH      shadow legal pon opportunities on the EV seat
//   --nuki-log PATH        log EV nuki decisions without changing policy
//   --ev-latency-log PATH  write JSONL latency for root EV decisions
//   --ev-common-turn-cap                  enable root cap (default ON)
//   --ev-no-common-turn-cap               opt out of the root cap
//   --ev-common-turn / --ev-no-common-turn  toggle shared root horizon (default on)

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unistd.h>
#include <fstream>
#include <sstream>
#include <limits>
#include <string_view>
#include <string>

#include "dan_pt.h"
#include "engine.h"
#include "players.h"
#include "kan_shadow.h"
#include <optional>
#include <iostream>

using namespace sim;

namespace {

template<class Integer>
bool readInteger(int argc, char** argv, int& i, Integer& value,
                 Integer min, Integer max) {
    const char* option = argv[i];
    if (i + 1 < argc) {
        std::string_view arg = argv[++i];
        if (!arg.empty() && arg.front() == '+') arg.remove_prefix(1);
        const auto end = arg.data() + arg.size();
        const auto parsed = std::from_chars(arg.data(), end, value);
        if (parsed.ec == std::errc{} && parsed.ptr == end && value >= min && value <= max)
            return true;
    }
    std::fprintf(stderr, "%s requires an integer in [%llu, %llu]\n", option,
                 static_cast<unsigned long long>(min),
                 static_cast<unsigned long long>(max));
    return false;
}

struct RoleStats {
    long hanchan = 0;
    long placeCount[4] = {0, 0, 0, 0};
    double placeSum = 0.0;
    double danPtSum = 0.0;
    long kyoku = 0;
    long wins = 0;
    long winPoints = 0;
    long dealIns = 0;
    long riichi = 0;

    void addHanchan(int place, int finalScore) {
        ++hanchan;
        placeCount[place]++;
        placeSum += place;
        danPtSum += danPtForPlace(place, finalScore);
    }
    void addKyoku(const KyokuOutcome& o, int seat) {
        ++kyoku;
        wins += o.wins[seat];
        winPoints += o.winHandPoints[seat];
        dealIns += o.dealIn[seat];
        riichi += o.riichiDeclared[seat];
    }
    void print(const char* label) const {
        std::printf(
            "%-12s hanchan=%-5ld avgPlace=%.3f  E[danPt]=%+.2f  "
            "winRate=%.3f dealIn=%.3f riichi=%.3f avgWin=%ld\n",
            label, hanchan, hanchan ? placeSum / hanchan : 0.0,
            hanchan ? danPtSum / hanchan : 0.0,
            kyoku ? double(wins) / kyoku : 0.0,
            kyoku ? double(dealIns) / kyoku : 0.0,
            kyoku ? double(riichi) / kyoku : 0.0,
            wins ? winPoints / wins : 0L);
    }
};

std::array<int, 3> placementsOf(const std::array<int, 3>& scores) {
    std::array<int, 3> idx{0, 1, 2};
    std::sort(idx.begin(), idx.end(), [&](int a, int b) {
        if (scores[a] != scores[b]) return scores[a] > scores[b];
        return a < b; // ties: earlier seat from the first dealer wins
    });
    std::array<int, 3> pl{};
    for (int r = 0; r < 3; ++r) pl[idx[r]] = r + 1;
    return pl;
}

} // namespace

int main(int argc, char** argv) {
    long games = 30;
    uint64_t seed = 1;
    std::string profile = "sim";
    std::string environment = "l0";
    int evSeat = 0;
    bool crn = false;
    bool validate = false;
    bool evPhase5 = EvProfile{}.phase5, l0Phase5 = false;
    bool evRon = false, l0Ron = false;
    bool evDefense = false;
    bool commonTurnCapEnabled = sanma::EvParams{}.commonTurnCapEnabled;
    bool commonTurnEnabled = sanma::EvParams{}.commonTurnEnabled;
    std::string logPath;
    std::string tracePath;
    bool nukiValue = EvProfile{}.nukiValue;
    bool evPon = false;
    int indicatorSampleK = 0;
    std::string ponPath, ponLogPath, kanPath;
    std::string nukiPath;
    std::string evLatencyPath;
    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--games")) {
            if (!readInteger(argc, argv, i, games, 1L, std::numeric_limits<long>::max()))
                return 2;
        } else if (!std::strcmp(argv[i], "--seed")) {
            if (!readInteger(argc, argv, i, seed, uint64_t{0}, std::numeric_limits<uint64_t>::max()))
                return 2;
        } else if (!std::strcmp(argv[i], "--ev-seat-profile") && i + 1 < argc)
            profile = argv[++i];
        else if (!std::strcmp(argv[i], "--environment"))
            environment = ++i < argc ? argv[i] : "";
        else if (!std::strcmp(argv[i], "--ev-seat")) {
            if (!readInteger(argc, argv, i, evSeat, 0, 2)) return 2;
        } else if (!std::strcmp(argv[i], "--crn"))
            crn = true;
        else if (!std::strcmp(argv[i], "--validate"))
            validate = true;
        else if (!std::strcmp(argv[i], "--log") && i + 1 < argc)
            logPath = argv[++i];
        else if (!std::strcmp(argv[i], "--ev-ron-windows")) evRon = true;
        else if (!std::strcmp(argv[i], "--no-ev-ron-windows")) evRon = false;
        else if (!std::strcmp(argv[i], "--l0-ron-windows")) l0Ron = true;
        else if (!std::strcmp(argv[i], "--no-l0-ron-windows")) l0Ron = false;
        else if (!std::strcmp(argv[i], "--ev-phase5")) evPhase5 = true;
        else if (!std::strcmp(argv[i], "--ev-no-phase5")) evPhase5 = false;
        else if (!std::strcmp(argv[i], "--l0-phase5")) l0Phase5 = true;
        else if (!std::strcmp(argv[i], "--l0-no-phase5")) l0Phase5 = false;
        else if (!std::strcmp(argv[i], "--ev-defense"))
            evDefense = true;
        else if (!std::strcmp(argv[i], "--ev-common-turn-cap"))
            commonTurnCapEnabled = true;
        else if (!std::strcmp(argv[i], "--ev-no-common-turn-cap"))
            commonTurnCapEnabled = false;
        else if (!std::strcmp(argv[i], "--ev-common-turn"))
            commonTurnEnabled = true;
        else if (!std::strcmp(argv[i], "--ev-no-common-turn"))
            commonTurnEnabled = false;
        else if (!std::strcmp(argv[i], "--defense-trace") && i + 1 < argc)
            tracePath = argv[++i];
        else if (!std::strcmp(argv[i], "--ev-nuki-value"))
            nukiValue = true;
        else if (!std::strcmp(argv[i], "--ev-no-nuki-value"))
            nukiValue = false;
        else if (!std::strcmp(argv[i], "--ev-pon")) evPon = true;
        else if (!std::strcmp(argv[i], "--pon-log") || !std::strcmp(argv[i], "--pon-census")) {
            const bool production = !std::strcmp(argv[i], "--pon-log");
            if (i + 1 == argc || argv[i + 1][0] == '\0' ||
                !std::strncmp(argv[i + 1], "--", 2)) {
                std::fprintf(stderr, "%s requires a path\n", argv[i]);
                return 2;
            }
            (production ? ponLogPath : ponPath) = argv[++i];
        }
        else if (!std::strcmp(argv[i], "--kan-shadow-indicator-sample")) {
            if (!readInteger(argc, argv, i, indicatorSampleK, 1, std::numeric_limits<int>::max()))
                return 2;
        }
        else if (!std::strcmp(argv[i], "--kan-shadow-log")) {
            if (i + 1 == argc || !argv[i + 1][0] || !std::strncmp(argv[i + 1], "--", 2)) {
                std::fprintf(stderr, "--kan-shadow-log requires a path\n");
                return 2;
            }
            kanPath = argv[++i];
        }
        else if (!std::strcmp(argv[i], "--nuki-log")) {
            if (i + 1 == argc || argv[i + 1][0] == '\0') {
                std::fprintf(stderr, "--nuki-log requires a path\n");
                return 2;
            }
            nukiPath = argv[++i];
        }
        else if (!std::strcmp(argv[i], "--ev-latency-log")) {
            if (i + 1 == argc || argv[i + 1][0] == '\0') {
                std::fprintf(stderr, "--ev-latency-log requires a path\n");
                return 2;
            }
            evLatencyPath = argv[++i];
        }
    }
    if (profile == "none" && (evPon || !ponLogPath.empty())) {
        std::fprintf(stderr, "--ev-pon/--pon-log requires an EV seat profile (sim or live)\n");
        return 2;
    }
    const bool l1 = environment == "l1";
    if ((!l1 && environment != "l0") || (l1 && (!crn || profile == "none"))) {
        std::fprintf(stderr, "--environment must be l0 or l1 (l1 requires --crn and an EV profile)\n");
        return 2;
    }
    if (!tracePath.empty()) evDefense = true; // trace implies ON
    if (profile != "live" && profile != "sim" && profile != "none") {
        std::fprintf(stderr, "unknown --ev-seat-profile: %s\n",
                     profile.c_str());
        return 2;
    }
    if (crn && profile != "none" && games > std::numeric_limits<long>::max() / 3) {
        std::fprintf(stderr, "--games is too large for --crn\n");
        return 2;
    }
    if (indicatorSampleK && kanPath.empty()) {
        std::fprintf(stderr, "--kan-shadow-indicator-sample requires --kan-shadow-log\n");
        return 2;
    }
    if (!kanPath.empty() && (profile == "none" || kanPath == logPath || kanPath == tracePath ||
            kanPath == ponPath || kanPath == ponLogPath || kanPath == nukiPath || kanPath == evLatencyPath)) {
        std::fprintf(stderr, "--kan-shadow-log requires an EV seat and a separate log path\n");
        return 2;
    }
    std::ofstream logFile;
    EngineOptions opt;
    opt.validate = validate;
    if (!logPath.empty()) {
        logFile.open(logPath);
        opt.log = &logFile;
    }
    std::ofstream traceFile;
    std::ofstream evLatencyFile;
    EvProfile liveProfile = evLiveProfile();
    EvProfile simProfile = evSimProfile();
    liveProfile.params.commonTurnCapEnabled = commonTurnCapEnabled;
    simProfile.params.commonTurnCapEnabled = commonTurnCapEnabled;
    liveProfile.params.commonTurnEnabled = commonTurnEnabled;
    simProfile.params.commonTurnEnabled = commonTurnEnabled;
    liveProfile.nukiValue = simProfile.nukiValue = nukiValue;
    std::optional<std::ofstream> kanFile;
    std::optional<KanShadow> kan;
    if (!kanPath.empty()) {
        if (!kanFile.emplace(kanPath)) {
            std::fprintf(stderr, "cannot open kan shadow log: %s\n", kanPath.c_str());
            return 2;
        }
        std::ostringstream key;
        key << seed << "/" << profile << "/" << environment << "/seat=" << evSeat
            << "/crn=" << crn << "/pon=" << (evPon || !ponLogPath.empty())
            << "/K=" << indicatorSampleK << "/evRon=" << evRon << "/l0Ron=" << l0Ron
            << "/phase5=" << evPhase5 << "/l0Phase5=" << l0Phase5 << "/def=" << evDefense
            << "/nuki=" << nukiValue << "/common=" << commonTurnEnabled
            << "/cap=" << commonTurnCapEnabled << "/schema=2/run=";
        if (const char* id = std::getenv("SANMA_RUN_ID"); id && *id)
            key << id;
        else
            key << getpid() << '-' << std::chrono::system_clock::now().time_since_epoch().count();
        liveProfile.kanShadow = simProfile.kanShadow =
            &kan.emplace(*kanFile, seed, indicatorSampleK, key.str());
    }
    std::ofstream ponFile, ponLogFile;
    if (!ponLogPath.empty()) {
        evPon = true;
        if (ponLogPath != ponPath) {
            ponLogFile.open(ponLogPath);
            if (!ponLogFile) {
                std::fprintf(stderr, "cannot open pon log: %s\n", ponLogPath.c_str());
                return 2;
            }
            liveProfile.ponLogOut = simProfile.ponLogOut = &ponLogFile;
        }
    }
    liveProfile.pon = simProfile.pon = evPon;
    if (!ponPath.empty()) {
        ponFile.open(ponPath);
        if (!ponFile) {
            std::fprintf(stderr, "cannot open pon census: %s\n", ponPath.c_str());
            return 2;
        }
        liveProfile.ponCensus = simProfile.ponCensus = true;
        liveProfile.ponCensusOut = simProfile.ponCensusOut = &ponFile;
    }
    std::ofstream nukiFile;
    if (!nukiPath.empty()) {
        nukiFile.open(nukiPath);
        if (!nukiFile) {
            std::fprintf(stderr, "cannot open nuki log: %s\n", nukiPath.c_str());
            return 2;
        }
        liveProfile.nukiLogOut = simProfile.nukiLogOut = &nukiFile;
    }
    if (!evLatencyPath.empty()) {
        evLatencyFile.open(evLatencyPath);
        if (!evLatencyFile) {
            std::fprintf(stderr, "cannot open EV latency log: %s\n",
                         evLatencyPath.c_str());
            return 2;
        }
        liveProfile.evLatencyOut = &evLatencyFile;
        simProfile.evLatencyOut = &evLatencyFile;
    }
    liveProfile.phase5 = simProfile.phase5 = evPhase5;
    liveProfile.defenseValidate = validate;
    simProfile.defenseValidate = validate;
    if (evDefense) {
        liveProfile.defense = true;
        simProfile.defense = true;
        if (!tracePath.empty()) {
            traceFile.open(tracePath);
            liveProfile.defenseTrace = true;
            liveProfile.defenseTraceOut = &traceFile;
            simProfile.defenseTrace = true;
            simProfile.defenseTraceOut = &traceFile;
        }
    }
    liveProfile.ronWindows = simProfile.ronWindows = evRon;
    HeuristicPlayer frozen;
    HeuristicRonWindowPlayer windows;
    HeuristicPlayer& heur = l0Ron ? static_cast<HeuristicPlayer&>(windows) : frozen;
    heur.setPhase5(l0Phase5);
    EvPlayer evLive(liveProfile);
    EvPlayer evSim(simProfile);
    // Keep controls independent of target overrides, trace streams and counters.
    EvProfile control = evSimProfile();
    control.defense = control.phase5 = control.nukiValue = true;
    control.params.commonTurnCapEnabled = control.params.commonTurnEnabled = true;
    control.ronWindows = evRon;
    control.defenseValidate = validate;
    EvPlayer controls[] = {EvPlayer(control), EvPlayer(control)};
    RoleStats evStats, opponentStats;
    RoleStats seatStats[3];
    long u07 = 0, paoU03 = 0, paoSettlements = 0;
    long totalHanchan = 0, totalViolations = 0, totalFallbacks = 0;
    const auto t0 = std::chrono::steady_clock::now();

    auto runOne = [&](std::array<Player*, 3> lineup, int evSeatIdx,
                      uint64_t seedBase) {
        opt.logEvSeat = evSeatIdx;
        HanchanResult res = playHanchan(lineup, seedBase, opt);
        totalViolations += res.violations;
        totalFallbacks += res.fallbacks;
        paoU03 += res.paoU03Determinations;
        u07 += res.u07;
        paoSettlements += res.paoSettlements;
        ++totalHanchan;
        const auto pl = placementsOf(res.finalScores);
        for (int s = 0; s < 3; ++s) {
            seatStats[s].addHanchan(pl[s], res.finalScores[s]);
            RoleStats& rs = (s == evSeatIdx) ? evStats : opponentStats;
            rs.addHanchan(pl[s], res.finalScores[s]);
            for (const auto& o : res.kyoku) {
                rs.addKyoku(o, s);
                seatStats[s].addKyoku(o, s);
            }
        }
    };

    if (profile == "none") {
        for (long i = 0; i < games; ++i)
            runOne({&heur, &heur, &heur}, -1, seed + i * 7919ULL);
    } else if (crn) {
        Player* ev = (profile == "live") ? static_cast<Player*>(&evLive)
                                         : static_cast<Player*>(&evSim);
        for (long i = 0; i < games; ++i) {
            const uint64_t base = seed + i * 7919ULL;
            for (int rot = 0; rot < 3; ++rot) {
                std::array<Player*, 3> lineup{&heur, &heur, &heur};
                lineup[rot] = ev;
                if (l1) {
                    lineup[(rot + 1) % 3] = &controls[0];
                    lineup[(rot + 2) % 3] = &controls[1];
                }
                runOne(lineup, rot, base);
            }
        }
    } else {
        Player* ev = (profile == "live") ? static_cast<Player*>(&evLive)
                                         : static_cast<Player*>(&evSim);
        for (long i = 0; i < games; ++i) {
            std::array<Player*, 3> lineup{&heur, &heur, &heur};
            lineup[evSeat] = ev;
            runOne(lineup, evSeat, seed + i * 7919ULL);
        }
    }

    const auto t1 = std::chrono::steady_clock::now();
    const double secs = std::chrono::duration<double>(t1 - t0).count();
    std::printf("games=%ld profile=%s crn=%d seed=%llu  %.2fs  %.2f hanchan/s"
                "  violations=%ld fallbacks=%ld\n",
                totalHanchan, profile.c_str(), crn ? 1 : 0,
                (unsigned long long)seed, secs,
                secs > 0 ? totalHanchan / secs : 0.0, totalViolations,
                totalFallbacks);
    std::printf("environment=%s\n", environment.c_str());
    std::printf("pao_u03=%ld pao_settlements=%ld u07=%ld\n", paoU03, paoSettlements, u07);
    if (profile != "none") {
        evStats.print(profile == "live" ? "ev-live" : "ev-sim");
        opponentStats.print(l1 ? "control-sim" : "heuristic");
    }
    if (kan) {
        kan->summary(std::cerr);
        kanFile->close();
        if (!*kanFile) {
            std::fprintf(stderr, "cannot write kan shadow log: %s\n", kanPath.c_str());
            return 2;
        }
    }
    if (evPon || !ponPath.empty()) {
        const auto& c = (profile == "live" ? evLive : evSim).ponCensusCounters();
        std::printf("pon opportunities=%ld filterPass=%ld evalOk=%ld evalFail=%ld "
                    "wouldPon=%ld wouldPonRate=%.6f perKyoku=%.6f meanMs=%.3f maxMs=%.3f "
                    "meanEvalMs=%.3f meanSensitivityMs=%.3f "
                    "responses=%ld executed=%ld executedTenpai=%ld ponTenpai=%ld wouldPonTenpai=%ld "
                    "kakanOpportunities=%ld daiminkanOpportunities=%ld redCandidates=%ld "
                    "totalMs=%.3f ponMs=%.3f passMs=%.3f\n",
                    c.opportunities, c.filterPass, c.evalOk, c.evalFail, c.wouldPon,
                    c.evalOk ? double(c.wouldPon) / c.evalOk : 0.,
                    evStats.kyoku ? double(c.opportunities) / evStats.kyoku : 0.,
                    c.opportunities ? c.totalMs / c.opportunities : 0., c.maxMs,
                    c.filterPass ? c.evalMs / c.filterPass : 0.,
                    c.sensitivityAttempts ? c.sensitivityMs / c.sensitivityAttempts : 0.,
                    c.responses, c.executed, c.executedTenpai, c.ponTenpai, c.wouldPonTenpai,
                    c.kakanOpportunities, c.daiminkanOpportunities, c.redCandidates,
                    c.totalMs, c.ponMs, c.passMs);
    }
    if (evDefense && profile != "none") {
        const sanma::DefenseCounters& dc =
            (profile == "live" ? evLive : evSim).defenseCounters();
        std::printf(
            "defense: decisions=%ld fallbacks=%ld changedA0=%ld "
            "changedRaw=%ld push=%ld safeNatural=%ld mawashi=%ld "
            "foldLike=%ld other=%ld shadowChanged=%ld topTies=%ld "
            "invViol=%ld riichiScans=%ld riichiDeclares=%ld "
            "riichiEvalFail=%ld riichiShadowMode=%ld "
            "riichiShadowTile=%ld bypass=%ld evFallbacks=%ld "
            "nuki=%ld tsumogiri=%ld\n",
            dc.decisions, dc.fallbacks, dc.changedVsA0,
            dc.changedVsRawAttack, dc.labelPushUnchanged,
            dc.labelSafeNatural, dc.labelMawashi, dc.labelFoldLike,
            dc.labelOtherChange, dc.shadowChanged, dc.topTies,
            dc.invariantViolations, dc.riichiScans, dc.riichiDeclares,
            dc.riichiCandidateEvalFailures, dc.riichiShadowModeChanges,
            dc.riichiShadowTileChanges, dc.bypassHighShanten,
            dc.evFallbacks, dc.nukiDecisions, dc.tsumogiriDecisions);
    }
    if ((evDefense || evPhase5) && profile != "none") {
        const auto& dc = (profile == "live" ? evLive : evSim).defenseCounters();
        std::printf("defense_phase5: %s\n", dc.phase5Json().c_str());
    }
    if (l1) {
        for (int i = 0; i < 2; ++i)
            std::printf("control_phase5: offset=%d %s\n", i + 1,
                        controls[i].defenseCounters().phase5Json().c_str());
    } else if (l0Phase5)
        std::printf("l0_phase5: %s\n", heur.defenseCounters().phase5Json().c_str());
    for (int s = 0; s < 3; ++s) {
        char label[32];
        std::snprintf(label, sizeof label, "seat %d", s);
        seatStats[s].print(label);
    }
    return totalViolations > 0 ? 1 : 0;
}
