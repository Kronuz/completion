/*
 * Copyright (c) 2026 Germán Méndez Bravo (Kronuz)
 * SPDX-License-Identifier: MIT
 */

// The cost of one plain-mode File::sync_data, the turn barrier, on this host: a timing program,
// not a test (docs/mechanisms/flush-mode.md, "Cost"). test/sync_data_cost.sh builds it against
// two trees and interleaves them.
//
//   sync_data_cost_probe --table > the call the tree's table names for a plain sync_data
//   sync_data_cost_probe ARM DIRECTORY CALLS [BYTES=4096] [WARMUP=50] > per-call nanoseconds
//
// A PosixIO in plain mode creates a file in DIRECTORY, fills (WARMUP + CALLS) * BYTES of it and
// syncs it, so no timed write changes the size (a preallocated turn log). Then each turn writes
// BYTES at the next offset and calls sync_data; only sync_data is timed. The test seam records the
// system call each sync_data issues and passes it on. Prints "arm=ARM table=... issued=..." to
// stderr, then one line per timed call (nanoseconds) to stdout; when a call issues anything but
// the one call the table names, prints "FAIL arm=..." to stderr and exits 1.
//
// PROBE_SYNC_HEADER, when defined, is the tree's posix_sync.h by absolute path, included first:
// the table is that file's, and posix.h resolving another tree's copy fails to compile.
#ifdef PROBE_SYNC_HEADER
#include PROBE_SYNC_HEADER
#endif
#include "completion/posix.h"
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>
#include <fcntl.h>
#include <unistd.h>

namespace j = kronuz::journal;

namespace {

const char *name(j::SyncCall call) {
	const char *names[] = {"fsync", "fdatasync", "full_fsync", "barrier_fsync", "syncfs"};
	return names[static_cast<int>(call)];
}

// The calls the current sync_data issued, written by the seam.
int issued_count = 0;
j::SyncCall issued_last = j::SyncCall::fsync;
void issued(j::SyncCall call) {
	++issued_count;
	issued_last = call;
}
int record_fsync(int fd) {
	issued(j::SyncCall::fsync);
	return ::fsync(fd);
}
#ifdef __APPLE__
int record_fcntl(int fd, int command) {
	issued(command == F_BARRIERFSYNC ? j::SyncCall::barrier_fsync : j::SyncCall::full_fsync);
	return ::fcntl(fd, command);
}
void install(j::PosixIO &io) { io.replace_sync_calls(&record_fsync, &record_fcntl); }
#elif defined(__linux__)
int record_fdatasync(int fd) {
	issued(j::SyncCall::fdatasync);
	return ::fdatasync(fd);
}
int record_syncfs(int fd) {
	issued(j::SyncCall::syncfs);
	return ::syncfs(fd);
}
void install(j::PosixIO &io) { io.replace_sync_calls(&record_fsync, &record_fdatasync, nullptr, &record_syncfs); }
#else
void install(j::PosixIO &io) { io.replace_sync_calls(&record_fsync); }
#endif

}  // namespace

int main(int argc, char **argv) {
	const j::SyncCall table = j::sync_call(j::SyncSite::data, j::FlushMode::plain);
	if (argc == 2 && std::string(argv[1]) == "--table") {
		std::cout << name(table) << '\n';
		return 0;
	}
	if (argc < 4) {
		std::cerr << "usage: sync_data_cost_probe --table | ARM DIRECTORY CALLS [BYTES] [WARMUP]\n";
		return 2;
	}
	const std::string arm(argv[1]);
	const std::filesystem::path directory(argv[2]);
	const std::size_t calls = std::strtoull(argv[3], nullptr, 10);
	const std::size_t bytes = argc > 4 ? std::strtoull(argv[4], nullptr, 10) : 4096;
	const std::size_t warmup = argc > 5 ? std::strtoull(argv[5], nullptr, 10) : 50;
	std::filesystem::remove_all(directory);
	std::filesystem::create_directories(directory);
	std::filesystem::permissions(directory, std::filesystem::perms::owner_all);
	std::vector<long long> timed;
	timed.reserve(calls);
	{
		j::PosixIO io(directory, j::PosixIOOptions{.flush_mode = j::FlushMode::plain});
		install(io);
		auto file = io.create_exclusive("turns");
		const std::string zeros((warmup + calls) * bytes, '\0');
		file->write_at(0, zeros);
		file->sync();
		io.sync_directory();
		const std::string turn(bytes, 't');
		for (std::size_t i = 0; i < warmup + calls; ++i) {
			file->write_at(i * bytes, turn);
			issued_count = 0;
			const auto start = std::chrono::steady_clock::now();
			file->sync_data();
			const auto end = std::chrono::steady_clock::now();
			if (issued_count != 1 || issued_last != table) {
				std::cerr << "FAIL arm=" << arm << " turn " << i << " issued " << issued_count << " calls, the last "
						  << name(issued_last) << "; its tree's table names one " << name(table) << '\n';
				return 1;
			}
			if (i >= warmup) { timed.push_back(std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count()); }
		}
	}
	std::filesystem::remove_all(directory);
	std::cerr << "arm=" << arm << " table=" << name(table) << " issued=" << name(issued_last) << '\n';
	for (long long ns : timed) { std::cout << ns << '\n'; }
	return 0;
}
