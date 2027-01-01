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


// A reclamation candidate is kept only if the descriptor it opened passes every check the name
// did (detail::reclaimable_file): the opened-file seam changes or swaps the candidate at its
// first open, and each reclaim form refuses by value, closes what it opened, and still reclaims
// a valid candidate with its content; a refused `_into` leaves its destination closed and reusable.
#include "completion/posix.h"
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <iostream>
#include <memory>
#include <source_location>
#include <string>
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

struct Form {
	bool read_only, into;
	const char* label;
};
constexpr Form forms[] = {
	{false, false, "open_reclaim_candidate"},
	{true, false, "open_reclaim_candidate_read_only"},
	{false, true, "open_reclaim_candidate_into"},
	{true, true, "open_reclaim_candidate_read_only_into"},
};

void put(j::IO& io, const std::string& name, const std::string& bytes) {
	auto file = io.create_exclusive(name);
	for (std::size_t at = 0; at < bytes.size();) { at += file->write_at(at, std::string_view(bytes).substr(at)); }
}
std::string contents(j::File& file) {
	std::string out(64, '\0');
	std::size_t at = 0;
	while (at < out.size()) {
		auto n = file.read_at(at, std::span<char>(out.data() + at, out.size() - at));
		if (n == 0) { break; }
		at += n;
	}
	out.resize(at);
	return out;
}
// What a reclaim of `name` in `form` did: "refused", "reclaimed MODE CONTENT" or "threw: WHAT".
std::string reclaim(j::PosixIO& io, const std::string& name, const Form& form) {
	try {
		std::unique_ptr<j::File> file;
		if (form.into) {
			file = io.make_closed_file();
			if (!(form.read_only ? io.open_reclaim_candidate_read_only_into(name, *file) : io.open_reclaim_candidate_into(name, *file))) {
				return "refused";
			}
		} else {
			file = form.read_only ? io.open_reclaim_candidate_read_only(name) : io.open_reclaim_candidate(name);
			if (!file) { return "refused"; }
		}
		char mode[8];
		std::snprintf(mode, sizeof mode, "%04o", file->inspect().permissions);
		auto out = std::string("reclaimed ") + mode + " " + contents(*file);
		file->close();
		return out;
	} catch (const std::exception& error) { return std::string("threw: ") + error.what(); }
}
// The lowest free descriptor: unchanged across a reclaim that closed everything it opened.
int lowest_free_descriptor() {
	const int fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
	check(fd >= 0, "open /dev/null");
	::close(fd);
	return fd;
}

using Act = std::function<void(int directory, const char* name)>;
struct Swap {
	int opens = 0;
	Act act;
};
// The opened-file seam: runs `act` after the first openat, before the descriptor's checks.
void at_first_open(int directory, const char* name, void* context) {
	auto& swap = *static_cast<Swap*>(context);
	if (swap.opens++ == 0 && swap.act) { swap.act(directory, name); }
}

struct Case {
	fs::path dir;
	std::unique_ptr<j::PosixIO> io;
	int serial = 0;
	explicit Case(const fs::path& root, const char* slug) : dir(root / slug) {
		fs::create_directories(dir);
		fs::permissions(dir, fs::perms::owner_all);
		io = std::make_unique<j::PosixIO>(dir, options);
	}
	// Each form on a fresh candidate holding "proof": `prepare` names its swap source, `act` runs at
	// the first open; the result must be `expected`, and `after` checks the name it left.
	void run(const std::string& what, const std::string& expected, const std::function<void(const std::string& source)>& prepare,
		const std::function<void(const std::string& name, const std::string& source, int directory, const char* opened)>& act,
		const std::function<void(const std::string& name)>& after = {}) {
		for (const auto& form : forms) {
			const auto name = "candidate." + std::to_string(++serial), source = "source." + std::to_string(serial);
			put(*io, name, "proof");
			if (prepare) { prepare(source); }
			Swap swap;
			if (act) { swap.act = [&](int directory, const char* opened) { act(name, source, directory, opened); }; }
			io->replace_opened(&at_first_open, &swap);
			const int free_before = lowest_free_descriptor();
			const auto got = reclaim(*io, name, form);
			const int free_after = lowest_free_descriptor();
			io->replace_opened(nullptr);
			const auto label = what + " (" + form.label + ")";
			check(got == expected, label + ": expected \"" + expected + "\", got \"" + got + "\"");
			check(free_after == free_before, label + ": a descriptor stayed open (" + std::to_string(free_before) + " -> " +
				std::to_string(free_after) + ")");
			if (after) { after(name); }
		}
		std::cout << what << ": " << expected << " in every form\n";
	}
	struct stat status(const std::string& name) const {
		struct stat out{};
		check(::lstat((dir / name).c_str(), &out) == 0, "lstat " + name);
		return out;
	}
};

void chmod_opened(int directory, const char* name, mode_t mode) {
	check(::fchmodat(directory, name, mode, 0) == 0, "seam changes the mode");
}
void rename_over(int directory, const std::string& source, const char* name) {
	check(::renameat(directory, source.c_str(), directory, name) == 0, "seam renames " + source + " over the candidate");
}

// A1: a candidate that changes, or is swapped, after the name check fails a check open_file's
// ownership rule lacks; every form refuses it with false or null, never by opening it.
void mode_after_name_check(const fs::path& root) {
	Case c(root, "mode");
	for (mode_t mode : {0400, 0200, 0000, 0444, 0500}) {
		char octal[8];
		std::snprintf(octal, sizeof octal, "%04o", static_cast<unsigned>(mode));
		c.run(std::string("mode ") + octal + " after the open", "refused", {},
			[mode](const std::string&, const std::string&, int directory, const char* opened) { chmod_opened(directory, opened, mode); },
			[&c, mode, octal](const std::string& name) {
				const auto status = c.status(name);
				check((status.st_mode & 07777) == mode && status.st_size == 5, name + " keeps mode " + octal + " and its bytes");
			});
	}
	for (mode_t mode : {0400, 0200, 0444}) {
		char octal[8];
		std::snprintf(octal, sizeof octal, "%04o", static_cast<unsigned>(mode));
		c.run(std::string("renamed over by a mode ") + octal + " file", "refused",
			[&c, mode](const std::string& source) {
				put(*c.io, source, "swapped");
				check(::chmod((c.dir / source).c_str(), mode) == 0, "chmod the swap source");
			},
			[](const std::string&, const std::string& source, int directory, const char* opened) { rename_over(directory, source, opened); },
			[&c, mode, octal](const std::string& name) {
				check((c.status(name).st_mode & 07777) == mode, name + " holds the mode " + octal + " file it was refused as");
			});
	}
	std::cout << "another device: not built here (a rename cannot cross devices); open_file checks st_dev on the descriptor\n";
}

// A1: the other swaps also refuse as the name check would, where open_file used to throw.
void other_swaps(const fs::path& root) {
	Case c(root, "swaps");
	c.run("mode 0622 after the open", "refused", {},
		[](const std::string&, const std::string&, int directory, const char* opened) { chmod_opened(directory, opened, 0622); });
	c.run("hard-linked after the open", "refused", {},
		[](const std::string&, const std::string& source, int directory, const char* opened) {
			check(::linkat(directory, opened, directory, source.c_str(), 0) == 0, "seam links the candidate");
		},
		[&c](const std::string& name) { check(c.status(name).st_nlink == 2, name + " keeps its second link"); });
	c.run("unlinked after the open", "refused", {},
		[](const std::string&, const std::string&, int directory, const char* opened) {
			check(::unlinkat(directory, opened, 0) == 0, "seam unlinks the candidate");
		});
	c.run("renamed over by a symlink", "refused",
		[&c](const std::string& source) {
			put(*c.io, source + ".target", "target");
			check(::symlink((source + ".target").c_str(), (c.dir / source).c_str()) == 0, "symlink made");
		},
		[](const std::string&, const std::string& source, int directory, const char* opened) { rename_over(directory, source, opened); },
		[&c](const std::string& name) { check(S_ISLNK(c.status(name).st_mode), name + " is the symlink it was refused as"); });
	c.run("renamed over by a FIFO", "refused",
		[&c](const std::string& source) { check(::mkfifo((c.dir / source).c_str(), 0600) == 0, "mkfifo"); },
		[](const std::string&, const std::string& source, int directory, const char* opened) { rename_over(directory, source, opened); },
		[&c](const std::string& name) { check(S_ISFIFO(c.status(name).st_mode), name + " is the FIFO it was refused as"); });
}

// A2: a valid candidate still reclaims with its content, the one a rename put there included.
void valid_candidates(const fs::path& root) {
	Case c(root, "valid");
	c.run("a valid candidate", "reclaimed 0600 proof", {}, {});
	c.run("renamed over by a valid candidate", "reclaimed 0600 second",
		[&c](const std::string& source) { put(*c.io, source, "second"); },
		[](const std::string&, const std::string& source, int directory, const char* opened) { rename_over(directory, source, opened); });
	for (const auto& form : forms) {
		const int free_before = lowest_free_descriptor();
		const auto got = reclaim(*c.io, "absent", form);
		check(got == "refused" && lowest_free_descriptor() == free_before,
			std::string("an absent name (") + form.label + ") is refused, got \"" + got + "\"");
	}
	std::cout << "an absent name: refused in every form\n";
}
bool closed(j::File& file) { return dynamic_cast<j::detail::PosixFile&>(file).native_handle() < 0; }

// A2: a refused `_into` reclaim (an absent name, or a candidate that fails on its descriptor)
// leaves its destination closed and reusable: the same destination then opens a valid name,
// reads its content, closes, and is reclaimed into again.
void refused_into_destination(const fs::path& root) {
	Case c(root, "into");
	put(*c.io, "good", "proof");
	put(*c.io, "other", "second");
	for (const auto& form : forms) {
		if (!form.into) { continue; }
		const auto reclaim_into = [&](const std::string& name, j::File& destination) {
			return form.read_only ? c.io->open_reclaim_candidate_read_only_into(name, destination) : c.io->open_reclaim_candidate_into(name, destination);
		};
		const auto reopen = [&](j::File& destination) {
			form.read_only ? c.io->open_existing_read_only_into("good", destination) : c.io->open_existing_into("good", destination);
		};
		for (const char* why : {"absent", "descriptor"}) {
			const std::string label = std::string(form.label) + " refused as " + why;
			auto file = c.io->make_closed_file();
			check(closed(*file), label + ": a fresh destination is closed");
			const int free_before = lowest_free_descriptor();
			Swap swap;
			if (std::string(why) == "descriptor") {
				put(*c.io, "refused", "proof");
				swap.act = [](int directory, const char* opened) { chmod_opened(directory, opened, 0400); };
				c.io->replace_opened(&at_first_open, &swap);
			}
			const bool got = reclaim_into(std::string(why) == "absent" ? "absent" : "refused", *file);
			c.io->replace_opened(nullptr);
			check(!got, label + ": the reclaim returns false");
			check(closed(*file), label + ": the destination stays closed");
			check(lowest_free_descriptor() == free_before, label + ": no descriptor stayed open");
			reopen(*file);
			check(!closed(*file) && contents(*file) == "proof", label + ": the destination opens a valid name and reads it");
			file->close();
			check(closed(*file), label + ": it closes again");
			check(reclaim_into("other", *file) && contents(*file) == "second", label + ": and takes a valid reclaim");
			file->close();
			if (std::string(why) == "descriptor") { c.io->remove("refused"); }
		}
	}
	std::cout << "a refused _into reclaim: its destination stays closed and reusable\n";
}
} // namespace

int main(int argc, char** argv) {
	if (argc != 2) {
		std::cerr << "usage: completion_reclaim_descriptor_test DIRECTORY\n";
		return 2;
	}
	const fs::path root = fs::absolute(argv[1]);
	fs::remove_all(root);
	fs::create_directories(root);
	fs::permissions(root, fs::perms::owner_all);
	mode_after_name_check(root);
	other_swaps(root);
	valid_candidates(root);
	refused_into_destination(root);
	fs::remove_all(root);
	std::cout << "reclaim_descriptor: ok\n";
	return 0;
}
