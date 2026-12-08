#!/bin/sh
# The cost of plain File::sync_data before and after a change (docs/mechanisms/flush-mode.md, "Cost").
#
#   sync_data_cost.sh build BEFORE_TREE AFTER_TREE BUILD_DIR
#   sync_data_cost.sh run BUILD_DIR DATA_DIR [TRIALS=8] [CALLS=500]
#
# build: test/sync_data_cost_probe.cc (from AFTER_TREE) against each tree's headers, in Release.
# run: TRIALS trials, each running both builds on a fresh file, the order alternating per trial;
# prints each run's p50 and p99 per call, then each arm's p50, p99 and max over all its calls.
set -e
mode=$1
shift
if [ "$mode" = build ]; then
	before=$(cd "$1" && pwd) after=$(cd "$2" && pwd) out=$3
	mkdir -p "$out"
	out=$(cd "$out" && pwd)
	for arm in before after; do
		eval tree=\$$arm
		mkdir -p "$out/$arm-project"
		cat > "$out/$arm-project/CMakeLists.txt" <<EOF
cmake_minimum_required(VERSION 3.16)
project(sync_data_cost LANGUAGES CXX)
set(COMPLETION_TASK OFF CACHE BOOL "" FORCE)
set(COMPLETION_ASIO OFF CACHE BOOL "" FORCE)
add_subdirectory("$tree" completion)
add_executable(sync_data_cost_probe "$after/test/sync_data_cost_probe.cc")
target_link_libraries(sync_data_cost_probe PRIVATE completion::completion)
EOF
		cmake -S "$out/$arm-project" -B "$out/$arm" -DCMAKE_BUILD_TYPE=Release > "$out/$arm.configure.log" 2>&1
		cmake --build "$out/$arm" --target sync_data_cost_probe -j4 > "$out/$arm.build.log" 2>&1
		file "$out/$arm/sync_data_cost_probe"
	done
	exit 0
fi
[ "$mode" = run ] || { echo "usage: sync_data_cost.sh build|run ..." >&2; exit 2; }
out=$1 data=$2 trials=${3:-8} calls=${4:-500}
mkdir -p "$data"
rm -f "$out"/before.ns "$out"/after.ns
summary() {  # FILE LABEL: p50, p99 and max in microseconds
	sort -n "$1" | awk -v label="$2" '{ v[NR] = $1 } END {
		p50 = v[int(NR * 0.50 + 0.5)]; p99 = v[int(NR * 0.99 + 0.5)];
		printf "%s calls=%d p50_us=%.1f p99_us=%.1f max_us=%.1f\n", label, NR, p50 / 1000, p99 / 1000, v[NR] / 1000 }'
}
t=1
while [ "$t" -le "$trials" ]; do
	if [ $((t % 2)) -eq 1 ]; then order="before after"; else order="after before"; fi
	for arm in $order; do
		"$out/$arm/sync_data_cost_probe" "$data/$arm" "$calls" > "$out/$arm.trial" 2> "$out/$arm.call"
		cat "$out/$arm.trial" >> "$out/$arm.ns"
		summary "$out/$arm.trial" "trial=$t arm=$arm $(cat "$out/$arm.call")"
	done
	t=$((t + 1))
done
for arm in before after; do summary "$out/$arm.ns" "all arm=$arm"; done
