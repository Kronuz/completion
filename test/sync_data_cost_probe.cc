/*
 * Copyright (c) 2026 Germán Méndez Bravo (Kronuz)
 * SPDX-License-Identifier: MIT
 */

// The cost of one plain-mode File::sync_data, the turn barrier, on this host: a timing program,
// not a test (docs/mechanisms/flush-mode.md, "Cost"). test/sync_data_cost.sh builds it against
// two trees and interleaves them.
//
//   sync_data_cost_probe DIRECTORY CALLS [BYTES=4096] [WARMUP=50] > per-call nanoseconds
//
// A PosixIO in plain mode creates a file in DIRECTORY, fills (WARMUP + CALLS) * BYTES of it and
// syncs it, so no timed write changes the size (a preallocated turn log). Then each turn writes
// BYTES at the next offset and calls sync_data; only sync_data is timed. Prints the call the
// tree's sync_call names to stderr, then one line per timed call (nanoseconds) to stdout.
#include "completion/posix.h"
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

namespace j = kronuz::journal;

int main(int argc, char **argv) {
	if (argc < 3) {
		std::cerr << "usage: sync_data_cost_probe DIRECTORY CALLS [BYTES] [WARMUP]\n";
		return 2;
	}
	const std::filesystem::path directory(argv[1]);
	const std::size_t calls = std::strtoull(argv[2], nullptr, 10);
	const std::size_t bytes = argc > 3 ? std::strtoull(argv[3], nullptr, 10) : 4096;
	const std::size_t warmup = argc > 4 ? std::strtoull(argv[4], nullptr, 10) : 50;
	std::filesystem::remove_all(directory);
	std::filesystem::create_directories(directory);
	std::filesystem::permissions(directory, std::filesystem::perms::owner_all);
	const char *names[] = {"fsync", "fdatasync", "full_fsync", "barrier_fsync", "syncfs"};
	std::cerr << "sync_data issues " << names[static_cast<int>(j::sync_call(j::SyncSite::data, j::FlushMode::plain))] << '\n';
	{
		j::PosixIO io(directory, j::PosixIOOptions{.flush_mode = j::FlushMode::plain});
		auto file = io.create_exclusive("turns");
		const std::string zeros((warmup + calls) * bytes, '\0');
		file->write_at(0, zeros);
		file->sync();
		io.sync_directory();
		const std::string turn(bytes, 't');
		std::vector<long long> timed;
		timed.reserve(calls);
		for (std::size_t i = 0; i < warmup + calls; ++i) {
			file->write_at(i * bytes, turn);
			const auto start = std::chrono::steady_clock::now();
			file->sync_data();
			const auto end = std::chrono::steady_clock::now();
			if (i >= warmup) { timed.push_back(std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count()); }
		}
		for (long long ns : timed) { std::cout << ns << '\n'; }
	}
	std::filesystem::remove_all(directory);
	return 0;
}
