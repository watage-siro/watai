CXX ?= g++
CXXFLAGS ?= -std=c++17 -O3 -flto -Wall

all: build/test_shanten build/test_score build/test_ev build/test_defense build/test_bot_tracker build/sanma_bot

build/test_shanten: engine/shanten.cpp engine/shanten.h tests/test_shanten.cpp
	mkdir -p build
	$(CXX) $(CXXFLAGS) -Iengine engine/shanten.cpp tests/test_shanten.cpp -o $@

build/test_score: engine/shanten.cpp engine/score.cpp engine/shanten.h engine/score.h tests/test_score.cpp
	mkdir -p build
	$(CXX) $(CXXFLAGS) -Iengine engine/shanten.cpp engine/score.cpp tests/test_score.cpp -o $@

build/test_legal: engine/shanten.cpp engine/score.cpp engine/legal.cpp engine/shanten.h engine/score.h engine/legal.h tests/test_legal.cpp
	mkdir -p build
	$(CXX) $(CXXFLAGS) -Iengine engine/shanten.cpp engine/score.cpp engine/legal.cpp tests/test_legal.cpp -o $@

build/test_ev: engine/shanten.cpp engine/score.cpp engine/ev.cpp engine/shanten.h engine/score.h engine/ev.h tests/test_ev.cpp
	mkdir -p build
	$(CXX) $(CXXFLAGS) -Iengine engine/shanten.cpp engine/score.cpp engine/ev.cpp tests/test_ev.cpp -o $@

build/test_defense: engine/shanten.cpp engine/score.cpp engine/ev.cpp engine/defense.cpp engine/defense_select.cpp engine/shanten.h engine/score.h engine/ev.h engine/defense.h engine/defense_select.h tests/test_defense.cpp
	mkdir -p build
	$(CXX) $(CXXFLAGS) -Iengine engine/shanten.cpp engine/score.cpp engine/ev.cpp engine/defense.cpp engine/defense_select.cpp tests/test_defense.cpp -o $@

build/test_bot_tracker: engine/shanten.cpp engine/score.cpp engine/ev.cpp engine/defense.cpp engine/defense_select.cpp engine/legal.cpp engine/pon_decide.cpp engine/nuki_value.cpp engine/shanten.h engine/score.h engine/ev.h engine/defense.h engine/defense_select.h engine/legal.h engine/pon_decide.h engine/nuki_value.h bot/main.cpp tests/test_bot_tracker.cpp third_party/nlohmann/json.hpp
	mkdir -p build
	$(CXX) $(CXXFLAGS) -Iengine -Ithird_party engine/shanten.cpp engine/score.cpp engine/ev.cpp engine/defense.cpp engine/defense_select.cpp engine/legal.cpp engine/pon_decide.cpp engine/nuki_value.cpp tests/test_bot_tracker.cpp -o $@

build/sanma_bot: engine/shanten.cpp engine/score.cpp engine/ev.cpp engine/defense.cpp engine/defense_select.cpp engine/legal.cpp engine/pon_decide.cpp engine/nuki_value.cpp engine/shanten.h engine/score.h engine/ev.h engine/defense.h engine/defense_select.h engine/legal.h engine/pon_decide.h engine/nuki_value.h bot/main.cpp third_party/nlohmann/json.hpp
	mkdir -p build
	$(CXX) $(CXXFLAGS) -Iengine -Ithird_party engine/shanten.cpp engine/score.cpp engine/ev.cpp engine/defense.cpp engine/defense_select.cpp engine/legal.cpp engine/pon_decide.cpp engine/nuki_value.cpp bot/main.cpp -o $@

build/bench_bestdiscard: engine/shanten.cpp engine/shanten.h bench/bench_bestdiscard.cpp
	mkdir -p build
	$(CXX) $(CXXFLAGS) -Iengine engine/shanten.cpp bench/bench_bestdiscard.cpp -o $@

# Agreement harness vs Gokujan Baseline data; not built by default.
# Run: ./build/agreement ../gokujan tools/agreement-results.md
build/agreement: engine/shanten.cpp engine/score.cpp engine/ev.cpp engine/shanten.h engine/score.h engine/ev.h tools/agreement.cpp third_party/nlohmann/json.hpp
	mkdir -p build
	$(CXX) $(CXXFLAGS) -Iengine -Ithird_party engine/shanten.cpp engine/score.cpp engine/ev.cpp tools/agreement.cpp -o $@

agreement: build/agreement
	./build/agreement ../gokujan tools/agreement-results.md

# Regret of the shipped approximations vs exact EV; not built by default.
# Run: ./build/regret ../gokujan tools/regret-results.md
build/regret: engine/shanten.cpp engine/score.cpp engine/ev.cpp engine/shanten.h engine/score.h engine/ev.h tools/regret.cpp third_party/nlohmann/json.hpp
	mkdir -p build
	$(CXX) $(CXXFLAGS) -Iengine -Ithird_party engine/shanten.cpp engine/score.cpp engine/ev.cpp tools/regret.cpp -o $@

regret: build/regret
	./build/regret ../gokujan tools/regret-results.md

# Calibration of gamma / ron alpha vs real game logs; not built by default.
# Run: ./build/calibrate ../gokujan/logs <report.md>          (v4, default:
#        prospective horizon + per-channel competing risks)
#      ./build/calibrate --legacy ../gokujan/logs <report.md> (v2 methodology)
build/calibrate: engine/shanten.cpp engine/score.cpp engine/ev.cpp engine/shanten.h engine/score.h engine/ev.h tools/calibrate.cpp third_party/nlohmann/json.hpp
	mkdir -p build
	$(CXX) $(CXXFLAGS) -Iengine -Ithird_party engine/shanten.cpp engine/score.cpp engine/ev.cpp tools/calibrate.cpp -o $@

calibrate: build/calibrate
	./build/calibrate ../gokujan/logs tools/calibration-results.md

# Hand-building quantification (batch B; --shadow adds the batch C2
# North shadow-scoring); not built by default.
# Run: ./build/handbuild [--shadow] <sim-log.jsonl> [more logs...]  (report on stdout)
build/handbuild: engine/shanten.cpp engine/score.cpp engine/ev.cpp engine/shanten.h engine/score.h engine/ev.h tools/handbuild.cpp tools/sim_log_ev_seat.h third_party/nlohmann/json.hpp
	mkdir -p build
	$(CXX) $(CXXFLAGS) -Iengine -Ithird_party engine/shanten.cpp engine/score.cpp engine/ev.cpp tools/handbuild.cpp -o $@

# EV evaluator equivalence corpus (batch C3); not built by default.
# Run: ./build/evcorpus capture tools/evcorpus.txt <sim-log.jsonl> [more...]
#      ./build/evcorpus check tools/evcorpus.txt [--pow2 N]
build/evcorpus: engine/shanten.cpp engine/score.cpp engine/ev.cpp engine/shanten.h engine/score.h engine/ev.h tools/evcorpus.cpp tools/sim_log_ev_seat.h third_party/nlohmann/json.hpp
	mkdir -p build
	$(CXX) $(CXXFLAGS) -Iengine -Ithird_party engine/shanten.cpp engine/score.cpp engine/ev.cpp tools/evcorpus.cpp -o $@

# Defense D1 phase 1 oracle: PublicTracker vs an independent
# recomputation over the real mjai logs; not built by default.
# Run: ./build/defense_oracle ../gokujan/logs/*.jsonl
build/defense_oracle: engine/shanten.cpp engine/defense.cpp engine/shanten.h engine/defense.h tools/defense_oracle.cpp third_party/nlohmann/json.hpp
	mkdir -p build
	$(CXX) $(CXXFLAGS) -Iengine -Ithird_party engine/shanten.cpp engine/defense.cpp tools/defense_oracle.cpp -o $@

# Defense D1 phase 2: all-seats replay, teacher-data generation
# and legality audit over the real logs; not built by default.
# Run: ./build/defense_labels ../gokujan/logs \
#        ../gokujan/corpus-index.csv ../defense-labels-out \
#      > tools/defense-labels-audit.md
build/defense_labels: engine/shanten.cpp engine/score.cpp engine/ev.cpp engine/defense.cpp engine/shanten.h engine/score.h engine/ev.h engine/defense.h tools/defense_labels.cpp third_party/nlohmann/json.hpp
	mkdir -p build
	$(CXX) $(CXXFLAGS) -Iengine -Ithird_party engine/shanten.cpp engine/score.cpp engine/ev.cpp engine/defense.cpp tools/defense_labels.cpp -o $@

# Phase 3 simulator; not built by default.
# Run: ./build/sim_fuzz --kyoku 1000 / ./build/sim_run --games 30 ...
SIM_SRCS := engine/pon_decide.cpp engine/nuki_value.cpp engine/shanten.cpp engine/score.cpp engine/legal.cpp engine/ev.cpp engine/defense.cpp engine/defense_select.cpp sim/engine.cpp sim/players.cpp sim/kan_shadow.cpp
build/sim_fuzz: $(SIM_SRCS) sim/kan_shadow.h engine/pon_decide.h engine/nuki_value.h engine/shanten.h engine/score.h engine/legal.h engine/ev.h engine/defense.h sim/sim_types.h sim/engine.h sim/pao.h sim/wall.h sim/players.h third_party/nlohmann/json.hpp sim/fuzz_main.cpp
	mkdir -p build
	$(CXX) $(CXXFLAGS) -Iengine -Isim -Ithird_party $(SIM_SRCS) sim/fuzz_main.cpp -o $@

build/sim_run: $(SIM_SRCS) sim/kan_shadow.h engine/pon_decide.h engine/nuki_value.h engine/shanten.h engine/score.h engine/legal.h engine/ev.h engine/defense.h sim/sim_types.h sim/dan_pt.h sim/engine.h sim/pao.h sim/wall.h sim/players.h third_party/nlohmann/json.hpp sim/run_main.cpp
	mkdir -p build
	$(CXX) $(CXXFLAGS) -Iengine -Isim -Ithird_party $(SIM_SRCS) sim/run_main.cpp -o $@

sim_fuzz: build/sim_fuzz
sim_run: build/sim_run

build/test_kan_shadow: $(SIM_SRCS) $(SIM_SRCS:.cpp=.h) sim/sim_types.h tests/test_kan_shadow.cpp third_party/nlohmann/json.hpp
	mkdir -p build
	$(CXX) $(CXXFLAGS) -Iengine -Isim -Ithird_party $(SIM_SRCS) tests/test_kan_shadow.cpp -o $@

build/test_bot_pon: $(SIM_SRCS) $(SIM_SRCS:.cpp=.h) sim/sim_types.h bot/main.cpp tests/test_bot_pon.cpp third_party/nlohmann/json.hpp
	mkdir -p build
	$(CXX) $(CXXFLAGS) -Iengine -Isim -Ithird_party $(SIM_SRCS) tests/test_bot_pon.cpp -o $@

build/test_sim: $(SIM_SRCS) sim/kan_shadow.h engine/pon_decide.h engine/nuki_value.h engine/shanten.h engine/score.h engine/legal.h engine/ev.h engine/defense.h sim/sim_types.h sim/dan_pt.h sim/engine.h sim/pao.h sim/wall.h sim/players.h third_party/nlohmann/json.hpp tests/test_sim_engine.cpp
	mkdir -p build
	$(CXX) $(CXXFLAGS) -Iengine -Isim -Ithird_party $(SIM_SRCS) tests/test_sim_engine.cpp -o $@

build/test_sim_run_violation: build/sim_run engine/pon_decide.h tests/sim_run_violation_stub.cpp
	mkdir -p build
	$(CXX) $(CXXFLAGS) -Iengine -Isim -Ithird_party $(filter-out sim/engine.cpp,$(SIM_SRCS)) sim/run_main.cpp tests/sim_run_violation_stub.cpp -o $@

NUKI_SRCS := engine/shanten.cpp engine/score.cpp engine/ev.cpp engine/nuki_value.cpp
build/test_nuki_value: $(NUKI_SRCS) $(NUKI_SRCS:.cpp=.h) tests/test_nuki_value.cpp
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -Iengine $(filter %.cpp,$^) -o $@

build/nuki_ref: $(NUKI_SRCS) $(NUKI_SRCS:.cpp=.h) engine/defense.cpp engine/defense_select.cpp engine/defense.h engine/defense_select.h tools/nuki_ref.cpp third_party/nlohmann/json.hpp
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -Iengine -Ithird_party $(filter %.cpp,$^) -o $@

test: build/test_kan_shadow build/test_nuki_value build/test_shanten build/test_score build/test_ev build/test_defense build/test_bot_tracker build/test_bot_pon build/test_sim build/test_legal \
      build/evcorpus build/equiv build/defense_oracle build/legal_oracle build/test_sim_run_violation \
      build/handbuild build/calibrate build/defense_labels
	./build/test_shanten
	./build/test_score
	./build/test_ev
	./build/test_defense
	./build/test_bot_tracker
	./build/test_bot_pon
	./build/test_sim
	./build/test_kan_shadow
	./build/test_legal
	./build/test_nuki_value
	sh tests/test_gate_cli.sh
	python3 tests/test_analysis_tools.py

smoke: build/sanma_bot
	./scripts/smoke_test.sh

bottest: build/sanma_bot
	python3 scripts/bot_test.py

bench: build/bench_bestdiscard
	./build/bench_bestdiscard

benchev: build/bench_ev
	./build/bench_ev

build/bench_ev: bench/bench_ev.cpp engine/shanten.cpp engine/score.cpp engine/ev.cpp engine/ev.h engine/shanten.h engine/score.h
	mkdir -p build
	$(CXX) $(CXXFLAGS) -DSANMA_EV_STATS -Iengine engine/shanten.cpp engine/score.cpp engine/ev.cpp bench/bench_ev.cpp -o $@

clean:
	rm -rf build

.PHONY: all test smoke bottest bench benchev agreement regret calibrate sim_fuzz sim_run clean

# Evaluator equivalence corpus (batch C3); not built by default.
# Run: ./build/equiv build tools/equiv-corpus.txt <sim-log.jsonl> [more...]
#      ./build/equiv check [--cachepow2 N] tools/equiv-corpus.txt
build/equiv: engine/shanten.cpp engine/score.cpp engine/ev.cpp engine/shanten.h engine/score.h engine/ev.h tools/equiv.cpp tools/sim_log_ev_seat.h third_party/nlohmann/json.hpp
	mkdir -p build
	$(CXX) $(CXXFLAGS) -Iengine -Ithird_party engine/shanten.cpp engine/score.cpp engine/ev.cpp tools/equiv.cpp -o $@

# D01-1 legal-action oracle; engine.cpp is included by the tool for predicate access.
# Run: ./build/legal_oracle
build/legal_oracle: $(SIM_SRCS) sim/kan_shadow.h engine/pon_decide.h engine/nuki_value.h engine/shanten.h engine/score.h engine/legal.h engine/ev.h engine/defense.h engine/defense_select.h sim/sim_types.h sim/engine.h sim/pao.h sim/wall.h sim/players.h third_party/nlohmann/json.hpp tools/legal_oracle.cpp
	mkdir -p build
	$(CXX) $(CXXFLAGS) -Iengine -Isim -Ithird_party $(filter-out sim/engine.cpp,$(SIM_SRCS)) tools/legal_oracle.cpp -o $@
