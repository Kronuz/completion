#!/bin/sh
# Copyright © 2026 Germán Méndez Bravo (Kronuz)
# SPDX-License-Identifier: MIT
# The mutant of the device-flush query: PosixIO answers the opposite of syncs_need_device_flush
# (false for macOS plain). It rebuilds sync_primitives_test and runs it; the test must fail.
# usage: test/query_mutant.sh [BUILD_DIR]   (from the checkout root)
# Exits 127 when the mutant does not apply or build, which never counts as a failing test;
# otherwise the test's own status. posix.h is restored on exit.
build=${1:-build-mutant}
trap 'git checkout -- include/completion/posix.h' EXIT
python3 test/replace_once.py include/completion/posix.h \
	'return kronuz::journal::syncs_need_device_flush(sync_calls_.mode); }' \
	'return !kronuz::journal::syncs_need_device_flush(sync_calls_.mode); }' || exit 127
cmake -G Ninja -S . -B "$build" -DCMAKE_BUILD_TYPE=Debug >/dev/null || exit 127
cmake --build "$build" -j4 --target completion_sync_primitives_test || exit 127
echo "mutant built: query"
"$build/completion_sync_primitives_test" "$build/mutant-query-state"
