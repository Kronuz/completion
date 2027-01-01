/*
 * Copyright (c) 2026 Germán Méndez Bravo (Kronuz)
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

// An open of an existing name that races a rename over it opens the name's current inode
// (docs/mechanisms/open-existing.md): a reader beside a replacing writer, the reopen bound by a
// seam that moves the name at every open (ESTALE), an absent name (ENOENT), and each refusal that
// stays a breach.
#include "completion/posix.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <source_location>
#include <string>
#include <system_error>
#include <thread>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace j = kronuz::journal;
namespace fs = std::filesystem;

namespace {
void check(bool value, const std::string& what, std::source_location where = std::source_location::current()) {
	if (!value) {
		std::cerr << "FAIL at line " << where.line() << ": " << what << '\n';
		std::exit(1);
	}
}
const j::PosixIOOptions options{.flush_mode = j::FlushMode::plain};
constexpr std::size_t record_size = 256;

// Version `v`'s bytes: the version in the first eight bytes, then a fill derived from it.
std::string version_bytes(std::uint64_t v) {
	std::string out(record_size, '\0');
	std::memcpy(out.data(), &v, sizeof v);
	for (std::size_t i = sizeof v; i < out.size(); ++i) { out[i] = static_cast<char>((v * 131 + i * 7) & 0xff); }
	return out;
}
void put(j::IO& io, const std::string& name, const std::string& bytes) {
	auto file = io.create_exclusive(name);
	for (std::size_t at = 0; at < bytes.size();) { at += file->write_at(at, std::string_view(bytes).substr(at)); }
}
std::string contents(j::File& file) {
	std::string out(record_size + 1, '\0');
	std::size_t at = 0;
	while (at < out.size()) {
		auto n = file.read_at(at, std::span<char>(out.data() + at, out.size() - at));
		if (n == 0) { break; }
		at += n;
	}
	out.resize(at);
	return out;
}
std::unique_ptr<j::File> open(j::IO& io, const std::string& name, bool read_only) {
	return read_only ? io.open_existing_read_only(name) : io.open_existing(name);
}
// The name's version, written with plain POSIX calls so a seam can call it.
void write_at_name(int directory, const char* name, std::uint64_t v) {
	const std::string staged = std::string(name) + ".moving";
	int fd = ::openat(directory, staged.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	check(fd >= 0, "seam creates the moving copy");
	const auto bytes = version_bytes(v);
	check(::write(fd, bytes.data(), bytes.size()) == static_cast<ssize_t>(bytes.size()), "seam writes the moving copy");
	::close(fd);
	check(::renameat(directory, staged.c_str(), directory, name) == 0, "seam renames over the name");
}

thread_local std::uint64_t opened_here = 0;
void count_open(int, const char*, void*) { ++opened_here; }

// A writer that renames each new version over `live` until stopped.
class Replacer {
public:
	Replacer(j::IO& io, const std::string& live) : thread_([&io, live, this] {
		const auto staged = live + ".staged";
		for (std::uint64_t v = 1; !stop_.load(std::memory_order_relaxed); ++v) {
			put(io, staged, version_bytes(v));
			io.replace(staged, live);
			published_.store(v, std::memory_order_release);
		}
	}) {}
	~Replacer() { stop(); }
	std::uint64_t published() const { return published_.load(std::memory_order_acquire); }
	void stop() { if (thread_.joinable()) { stop_.store(true); thread_.join(); } }
private:
	std::atomic<bool> stop_{false};
	std::atomic<std::uint64_t> published_{0};
	std::thread thread_;
};
bool enough(std::uint64_t opens, const Replacer& writer, std::chrono::steady_clock::time_point until) {
	return (opens >= 20000 && writer.published() >= 5000) || std::chrono::steady_clock::now() >= until;
}

// A measurement, checked by nothing: openat and fstat the name back to back, as a reopen without
// a pause would, beside the writer. A run is the consecutive opens that met st_nlink == 0; each
// reports its distinct inodes and how many of its opens the name still resolved to (fstatat).
void unpaused_window(const fs::path& root) {
	fs::create_directories(root / "window");
	j::PosixIO io(root / "window", options);
	put(io, "w", version_bytes(0));
	const int directory = ::open((root / "window").c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	check(directory >= 0, "open the window directory");
	Replacer writer(io, "w");
	std::uint64_t opens = 0, moved = 0, stale = 0, runs = 0, longest = 0, longest_inodes = 0, longest_stale = 0, longest_us = 0;
	std::uint64_t run = 0, run_stale = 0, last_inode = 0, run_inodes = 0;
	auto run_start = std::chrono::steady_clock::now();
	const auto until = run_start + std::chrono::seconds(60);
	while (!enough(opens, writer, until)) {
		++opens;
		int fd = ::openat(directory, "w", O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
		if (fd < 0) { continue; }
		struct stat status{}, named{};
		const bool got = ::fstat(fd, &status) == 0;
		::close(fd);
		if (!got) { continue; }
		if (status.st_nlink != 0) {
			if (run) {
				const auto us = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
					std::chrono::steady_clock::now() - run_start).count());
				if (run > longest) { longest = run; longest_inodes = run_inodes; longest_stale = run_stale; longest_us = us; }
				run = 0;
			}
			continue;
		}
		++moved;
		if (!run++) { ++runs; run_inodes = 0; run_stale = 0; last_inode = 0; run_start = std::chrono::steady_clock::now(); }
		if (static_cast<std::uint64_t>(status.st_ino) != last_inode) { ++run_inodes; last_inode = static_cast<std::uint64_t>(status.st_ino); }
		if (!::fstatat(directory, "w", &named, AT_SYMLINK_NOFOLLOW) && named.st_ino == status.st_ino) { ++run_stale; ++stale; }
	}
	writer.stop();
	::close(directory);
	std::printf("unpaused: %llu opens beside %llu renames: %llu met st_nlink == 0 (%llu with the name still on that inode) in %llu runs; longest run %llu opens "
		"over %llu us, %llu distinct inodes, %llu with the name still on that inode\n",
		static_cast<unsigned long long>(opens), static_cast<unsigned long long>(writer.published()),
		static_cast<unsigned long long>(moved), static_cast<unsigned long long>(stale), static_cast<unsigned long long>(runs),
		static_cast<unsigned long long>(longest), static_cast<unsigned long long>(longest_us),
		static_cast<unsigned long long>(longest_inodes), static_cast<unsigned long long>(longest_stale));
}

// A1: reads by name beside a writer that renames each new version over it.
void open_beside_replace(const fs::path& root) {
	fs::create_directories(root / "race");
	j::PosixIO io(root / "race", options);
	io.replace_opened(&count_open);
	const std::string live = "v";
	put(io, live, version_bytes(0));
	opened_here = 0;
	Replacer writer(io, live);
	std::uint64_t opens = 0, refused = 0, wrong = 0, first_refusal = 0, longest = 0;
	std::string refusal;
	const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(60);
	while (!enough(opens, writer, until)) {
		const bool read_only = opens % 2;
		++opens;
		const auto before = opened_here;
		try {
			auto file = open(io, live, read_only);
			const auto seen = contents(*file);
			std::uint64_t v = 0;
			if (seen.size() == record_size) { std::memcpy(&v, seen.data(), sizeof v); }
			if (seen.size() != record_size || v > writer.published() + 1 || seen != version_bytes(v)) { ++wrong; }
		} catch (const std::exception& error) {
			if (!refused++) { refusal = error.what(); first_refusal = opens; }
		}
		longest = std::max(longest, opened_here - before - 1);
	}
	writer.stop();
	std::printf("race: %llu opens (%llu reopens, at most %llu in one open) beside %llu renames: %llu refused, %llu wrong\n",
		static_cast<unsigned long long>(opens), static_cast<unsigned long long>(opened_here - opens),
		static_cast<unsigned long long>(longest), static_cast<unsigned long long>(writer.published()),
		static_cast<unsigned long long>(refused), static_cast<unsigned long long>(wrong));
	check(opens >= 20000 && writer.published() >= 5000, "at least 20000 opens beside 5000 renames within 60 s");
	check(refused == 0, "every open succeeds; open " + std::to_string(first_refusal) + " was refused: " + refusal);
	check(wrong == 0, "every open reads a version the writer wrote, whole");
}

// The seam moves the name after the first `moves` opens, each to the next version.
struct Mover {
	int moves;
	int opens = 0;
	std::uint64_t version = 0;
	static void call(int directory, const char* name, void* context) {
		auto& self = *static_cast<Mover*>(context);
		// Past 1000 opens the name stays, so an unbounded reopen ends in a success the check refuses.
		if (++self.opens <= self.moves && self.opens <= 1000) { write_at_name(directory, name, ++self.version); }
	}
};

// A2: every reopen sees st_nlink == 0; after the bound the open throws system_error(ESTALE).
void bound(const fs::path& root) {
	fs::create_directories(root / "bound");
	j::PosixIO io(root / "bound", options);
	put(io, "n", version_bytes(0));
	for (bool read_only : {false, true}) {
		const std::string how = read_only ? "read-only" : "read-write";
		Mover always{1 << 30};
		io.replace_opened(&Mover::call, &always);
		bool estale = false, other = false, opened = false;
		try { open(io, "n", read_only); opened = true; }
		catch (const std::system_error& error) { estale = error.code() == std::error_code(ESTALE, std::generic_category()); other = !estale; }
		catch (const std::exception&) { other = true; }
		check(!opened, how + ": a name that moves at every open is not opened (opens: " + std::to_string(always.opens) + ")");
		check(estale && !other, how + ": it throws std::system_error(ESTALE), not ENOENT or the ownership refusal");
		check(always.opens == j::detail::moved_name_reopens + 1, how + ": after 1 + moved_name_reopens opens, got " + std::to_string(always.opens));

		// A name moved at every open up to the bound opens its last version.
		Mover up_to{j::detail::moved_name_reopens, 0, always.version};
		io.replace_opened(&Mover::call, &up_to);
		auto file = open(io, "n", read_only);
		check(up_to.opens == j::detail::moved_name_reopens + 1, how + ": one open per move and one more");
		check(contents(*file) == version_bytes(up_to.version), how + ": the open answers the name's current inode");
	}
	io.replace_opened(nullptr);
}

template <class F> std::string refusal_of(F&& action) {
	try { action(); } catch (const std::system_error& error) { return std::string("system_error: ") + error.what(); }
	catch (const std::runtime_error& error) { return error.what(); }
	return "opened";
}
const std::string breach = "journal file requires exclusive ownership and a singly linked regular inode";
void refuses_both(j::IO& io, const std::string& name, const std::string& what) {
	for (bool read_only : {false, true}) {
		const auto got = refusal_of([&] { open(io, name, read_only); });
		check(got == breach, what + (read_only ? " (read-only)" : " (read-write)") + " is refused as a breach, got: " + got);
	}
}
void unlink_name(int directory, const char* name, void* context) {
	++*static_cast<int*>(context);
	check(::unlinkat(directory, name, 0) == 0, "seam unlinks the created name");
}

// The errno of the system_error `action` throws, or 0 if it throws none (or throws another kind).
template <class F> int errno_of(F&& action) {
	try { action(); } catch (const std::system_error& error) {
		return error.code().category() == std::generic_category() ? error.code().value() : -1;
	} catch (...) { return -2; }
	return 0;
}
// An existing-name open of an absent name is ENOENT, in both modes; so is a name that moved once
// and was then removed (the reopen's openat finds nothing). Neither is the give-up's ESTALE.
void absent(const fs::path& root) {
	fs::create_directories(root / "absent");
	j::PosixIO io(root / "absent", options);
	for (bool read_only : {false, true}) {
		const std::string how = read_only ? "read-only" : "read-write";
		check(errno_of([&] { open(io, "missing", read_only); }) == ENOENT, how + ": an absent name throws ENOENT");
		put(io, "vanishing", version_bytes(1));
		int unlinks = 0;
		io.replace_opened(&unlink_name, &unlinks);
		const int got = errno_of([&] { open(io, "vanishing", read_only); });
		io.replace_opened(nullptr);
		check(unlinks == 1, how + ": the seam removed the name at the first open only, got " + std::to_string(unlinks));
		check(got == ENOENT, how + ": a name removed under the open throws ENOENT, got errno " + std::to_string(got));
	}
}

// A3: every refusal other than a moved name stays.
void refusals(const fs::path& root) {
	const auto dir = root / "refusals";
	fs::create_directories(dir);
	j::PosixIO io(dir, options);

	put(io, "linked", version_bytes(1));
	check(::link((dir / "linked").c_str(), (dir / "linked.2").c_str()) == 0, "hard link made");
	refuses_both(io, "linked", "st_nlink == 2");
	refuses_both(io, "linked.2", "st_nlink == 2, its other name");

	put(io, "shared", version_bytes(2));
	check(::chmod((dir / "shared").c_str(), 0622) == 0, "chmod 0622");
	refuses_both(io, "shared", "mode 0622");

	check(::mkfifo((dir / "fifo").c_str(), 0600) == 0, "mkfifo");
	refuses_both(io, "fifo", "a FIFO");

	int unlinks = 0;
	io.replace_opened(&unlink_name, &unlinks);
	const auto created = refusal_of([&] { io.create_exclusive("created"); });
	io.replace_opened(nullptr);
	check(created == breach, "st_nlink == 0 on a create is refused as a breach, got: " + created);
	check(unlinks == 1, "a create is never reopened");

	if (::geteuid() == 0) {
		put(io, "foreign", version_bytes(3));
		check(::chown((dir / "foreign").c_str(), 12345, static_cast<gid_t>(-1)) == 0, "chown to another uid");
		refuses_both(io, "foreign", "another uid's file");
	} else {
		// A system directory holds a file of another uid: root's passwd.
		fs::path etc = fs::canonical("/etc");
		struct stat status{};
		if (::stat((etc / "passwd").c_str(), &status) || !S_ISREG(status.st_mode) || status.st_uid == ::geteuid() ||
			status.st_nlink != 1 || (status.st_mode & 0022)) {
			std::cout << "another uid: skipped (no singly linked foreign passwd)\n";
		} else {
			j::PosixIO system(etc, j::PosixIOOptions{.flush_mode = j::FlushMode::plain, .allow_shared_directory = true});
			const auto got = refusal_of([&] { system.open_existing_read_only("passwd"); });
			check(got == breach, "another uid's file is refused as a breach, got: " + got);
		}
	}
	// A refusal leaves the name as it was.
	check(fs::exists(dir / "linked") && fs::hard_link_count(dir / "linked") == 2, "the hard link is untouched");
}
} // namespace

int main(int argc, char** argv) {
	if (argc != 2) {
		std::cerr << "usage: completion_open_replaced_test DIRECTORY\n";
		return 2;
	}
	const fs::path root = fs::absolute(argv[1]);
	fs::remove_all(root);
	fs::create_directories(root);
	fs::permissions(root, fs::perms::owner_all);
	const std::string only = std::getenv("OPEN_REPLACED_ONLY") ? std::getenv("OPEN_REPLACED_ONLY") : "";
	if (only.empty() || only == "window") { unpaused_window(root); }
	if (only.empty() || only == "race") { open_beside_replace(root); }
	if (only.empty() || only == "bound") { bound(root); }
	if (only.empty() || only == "absent") { absent(root); }
	if (only.empty() || only == "refusals") { refusals(root); }
	fs::remove_all(root);
	std::cout << "open_replaced: ok\n";
	return 0;
}
