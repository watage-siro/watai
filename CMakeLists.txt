cmake_minimum_required(VERSION 3.16)
project(sanma-ai CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
add_compile_options(-O3 -Wall)

include(CheckIPOSupported)
check_ipo_supported(RESULT ipo_supported LANGUAGES CXX)
if(ipo_supported)
    set(CMAKE_INTERPROCEDURAL_OPTIMIZATION ON)
endif()

add_library(engine engine/pon_decide.cpp engine/nuki_value.cpp engine/shanten.cpp engine/score.cpp engine/legal.cpp
    engine/ev.cpp engine/defense.cpp engine/defense_select.cpp)
target_include_directories(engine PUBLIC engine)

add_executable(test_shanten tests/test_shanten.cpp)
target_link_libraries(test_shanten PRIVATE engine)

add_executable(test_score tests/test_score.cpp)
target_link_libraries(test_score PRIVATE engine)

add_executable(test_ev tests/test_ev.cpp)
target_link_libraries(test_ev PRIVATE engine)

add_executable(test_kan_shadow tests/test_kan_shadow.cpp sim/players.cpp sim/kan_shadow.cpp)
target_include_directories(test_kan_shadow PRIVATE sim third_party)
target_link_libraries(test_kan_shadow PRIVATE engine)

add_executable(test_bot_pon tests/test_bot_pon.cpp sim/engine.cpp sim/players.cpp sim/kan_shadow.cpp)
target_include_directories(test_bot_pon PRIVATE sim third_party)
target_link_libraries(test_bot_pon PRIVATE engine)

add_executable(sanma_bot bot/main.cpp)
target_link_libraries(sanma_bot PRIVATE engine)

# Phase 3 simulator (not part of the default build).
add_executable(sim_fuzz EXCLUDE_FROM_ALL
    sim/fuzz_main.cpp sim/engine.cpp sim/players.cpp sim/kan_shadow.cpp)
target_include_directories(sim_fuzz PRIVATE sim third_party)
target_link_libraries(sim_fuzz PRIVATE engine)

add_executable(sim_run EXCLUDE_FROM_ALL
    sim/run_main.cpp sim/engine.cpp sim/players.cpp sim/kan_shadow.cpp)
target_include_directories(sim_run PRIVATE sim third_party)
target_link_libraries(sim_run PRIVATE engine)
target_include_directories(sanma_bot PRIVATE third_party)

# Benchmark / correctness gate for bestDiscard(); not built by default.
add_executable(bench_bestdiscard EXCLUDE_FROM_ALL bench/bench_bestdiscard.cpp)
target_link_libraries(bench_bestdiscard PRIVATE engine)

# EV evaluator benchmark (timings + cache stats).
add_executable(bench_ev EXCLUDE_FROM_ALL bench/bench_ev.cpp)
target_link_libraries(bench_ev PRIVATE engine)
target_compile_definitions(bench_ev PRIVATE SANMA_EV_STATS)

# Agreement harness vs Gokujan Baseline data; not built by default.
add_executable(agreement EXCLUDE_FROM_ALL tools/agreement.cpp)
target_link_libraries(agreement PRIVATE engine)
target_include_directories(agreement PRIVATE third_party)

# Regret of the shipped approximations vs exact EV; not built by default.
add_executable(regret EXCLUDE_FROM_ALL tools/regret.cpp)
target_link_libraries(regret PRIVATE engine)
target_include_directories(regret PRIVATE third_party)

# Calibration of gamma / ron alpha vs real game logs; not built by default.
add_executable(calibrate EXCLUDE_FROM_ALL tools/calibrate.cpp)
target_link_libraries(calibrate PRIVATE engine)
target_include_directories(calibrate PRIVATE third_party)

enable_testing()
add_test(NAME shanten COMMAND test_shanten)
add_test(NAME score COMMAND test_score)
add_test(NAME ev COMMAND test_ev)
add_test(NAME bot_pon COMMAND test_bot_pon)
add_test(NAME kan_shadow COMMAND test_kan_shadow)
