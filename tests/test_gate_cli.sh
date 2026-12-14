#!/bin/sh
set -eu

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
: > "$tmp/empty"
printf '{"type":"start_game","ev_seat":2}\n{"type":"end_game"}\n' > "$tmp/no-decisions"

expect_error() {
    expected=$1
    shift
    status=0
    "$@" > "$tmp/output" 2>&1 || status=$?
    if [ "$status" -eq 0 ] || [ "$status" -ge 126 ] ||
        ! grep -Fq -- "$expected" "$tmp/output" ||
        grep -Fq 'RESULT: PASS' "$tmp/output"; then
        printf 'Expected error (%s), got exit %s from %s\n' "$expected" "$status" "$*" >&2
        cat "$tmp/output" >&2
        exit 1
    fi
}

for flag in --pon-log --pon-census; do
    expect_error "$flag requires a path" ./build/sim_run "$flag" --validate
    [ "$status" -eq 2 ]
done
expect_error 'requires an EV seat profile' ./build/sim_run --ev-seat-profile none --ev-pon
[ "$status" -eq 2 ]
expect_error 'requires an EV seat profile' ./build/sim_run --pon-log "$tmp/pon" --ev-seat-profile none
[ "$status" -eq 2 ] && [ ! -e "$tmp/pon" ]

# One real position keeps the successful check and shard tests small.
awk '{print} /^END$/{exit}' tools/evcorpus.txt > "$tmp/one"
for repeat in 0 -1 1junk; do
    expect_error '--repeat must be a positive integer' \
        ./build/evcorpus check "$tmp/one" --repeat "$repeat"
done
for mode in check dump; do
    expect_error 'no positions selected' ./build/evcorpus "$mode" "$tmp/empty"
    expect_error 'no positions selected' ./build/evcorpus "$mode" "$tmp/one" --shard 1/2
    for bad_line in 'CTX' 'CTX 28 27 0 0 0 0 0 0 1' 'CTX 99 27 0 0 0 0 0 0 0' 'CHOOSE' 'DISC 0' 'CMP 0'; do
        awk -v bad="$bad_line" 'BEGIN {split(bad, words)} $1 == words[1] {$0 = bad} {print}' \
            "$tmp/one" > "$tmp/bad"
        expect_error 'invalid corpus line' ./build/evcorpus "$mode" "$tmp/bad"
    done
done
./build/evcorpus check "$tmp/one" --shard 0/2 > "$tmp/output"
grep -Fq 'RESULT: PASS' "$tmp/output"
./build/evcorpus dump "$tmp/one" > "$tmp/dump"
sed '/^#/d' "$tmp/one" > "$tmp/expected"
cmp "$tmp/expected" "$tmp/dump"

expect_error 'no logs given' ./build/evcorpus capture "$tmp/out"
expect_error 'no positions captured' ./build/evcorpus capture "$tmp/out" "$tmp/empty"
expect_error 'no positions captured' ./build/evcorpus capture "$tmp/out" "$tmp/no-decisions"
expect_error 'no discards compared' ./build/equiv check "$tmp/empty"
printf 'POS turns=1\n' > "$tmp/no-discards"
expect_error 'no discards compared' ./build/equiv check "$tmp/no-discards"
{
    printf 'POS hand=1'
    i=1
    while [ "$i" -lt 34 ]; do
        printf ',0'
        i=$((i + 1))
    done
    printf ' turns=0\nSIM 0:0:0:0:0\nLIVE 0:0:0:0:0\n'
} > "$tmp/equiv-one"
./build/equiv check --cachepow2 4 "$tmp/equiv-one" > "$tmp/output"
# Check a stored SIM/LIVE reference with the historical explicit OFF settings.
awk '/^POS .* turns=[12]$/{take=1} take{print} take && /^LIVE /{exit}' tools/equiv-corpus.txt > "$tmp/equiv-saved"
./build/equiv check "$tmp/equiv-saved" > "$tmp/output"
grep -Fq '0 mismatches' "$tmp/output"
expect_error 'no positions captured' ./build/equiv build "$tmp/out" "$tmp/empty"
expect_error 'no positions captured' ./build/equiv build "$tmp/out" "$tmp/no-decisions"
test ! -e "$tmp/out"

expect_error 'no input logs' ./build/defense_oracle
expect_error 'no prefixes compared' ./build/defense_oracle "$tmp/empty"
expect_error '--games must be positive' ./build/legal_oracle --games 0
./build/legal_oracle --games 1 --probe-per-category 0 > "$tmp/output"
grep -Fq 'A-enumeration-unexplained=0' "$tmp/output"

expect_error 'no tests selected' env SIM_TEST_ONLY=nonexistent ./build/test_sim
SIM_TEST_ONLY=S ./build/test_sim > "$tmp/output"
for seat in -1 3 0junk; do
    expect_error '--ev-seat requires an integer' ./build/sim_run --ev-seat "$seat"
done
expect_error '--ev-seat requires an integer' ./build/sim_run --ev-seat
for games in 0 -1 1junk 18446744073709551616; do
    expect_error '--games requires an integer' ./build/sim_run --games "$games"
done
expect_error '--games requires an integer' ./build/sim_run --games
for k in 0 -1 2x 2147483648; do
    expect_error '--kan-shadow-indicator-sample requires an integer' ./build/sim_run --kan-shadow-indicator-sample "$k"
done
expect_error '--kan-shadow-indicator-sample requires --kan-shadow-log' ./build/sim_run --kan-shadow-indicator-sample 1
case $(getconf LONG_BIT) in
    32) long_max=2147483647 ;;
    64) long_max=9223372036854775807 ;;
esac
expect_error '--games is too large for --crn' ./build/sim_run --games "$long_max" --crn
for seed in -1 1junk 18446744073709551616; do
    expect_error '--seed requires an integer' ./build/sim_run --seed "$seed"
done
expect_error '--seed requires an integer' ./build/sim_run --seed

./build/sim_run --games 1 --seed 18446744073709551615 --ev-seat 2 \
    --ev-seat-profile none --validate --log "$tmp/sim.jsonl" > "$tmp/output"
grep -Fq 'violations=0' "$tmp/output"
./build/defense_oracle "$tmp/sim.jsonl" > "$tmp/output"
expect_error 'no prefixes compared' ./build/defense_oracle "$tmp/sim.jsonl" "$tmp/empty"

expect_error 'violations=1' ./build/test_sim_run_violation --games 1 --ev-seat-profile none --validate
grep -Fq 'seat 2' "$tmp/output"
printf 'test_gate_cli: passed\n'
