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

// IO::sync_data_files and the seam: the default runs File::sync_data on each file, in order, and
// the executor's Sync and SyncData primitives reach the IO's sync_files and sync_data_files (the
// files themselves are not touched), through drive_synchronously and through the native queue's
// worker. A counting IO records each call with the files it was given, as a test host does.
// The timing_* checks: every sync of a PosixIO and its files tells its timer its start and end,
// bounding the sync, on the calling thread, a queue's worker, the Linux ring and FreeBSD's aio_fsync.
#include "completion/api.h"
#include "completion/native_completion.h"
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

namespace c = kronuz::io::completion;

namespace {
void check(bool value, const char *what) {
	if (!value) {
		std::cerr << "failed: " << what << '\n';
		std::exit(1);
	}
}

using Log = std::vector<std::string>;

// Records which of sync() and sync_data() ran, and fails sync_data on demand.
class NamedFile final : public c::File {
  public:
	NamedFile(std::string name, Log &log) : name_(std::move(name)), log_(&log) {}
	std::uint64_t size() override { return 0; }
	std::size_t read_at(std::uint64_t, std::span<char>) override { return 0; }
	std::size_t write_at(std::uint64_t, std::string_view bytes) override { return bytes.size(); }
	void truncate(std::uint64_t) override {}
	void sync() override { log_->push_back(name_ + ":sync"); }
	void sync_data() override {
		log_->push_back(name_ + ":sync_data");
		if (fail_with) { throw std::system_error(fail_with, std::generic_category(), "data sync"); }
	}
	int fail_with = 0;

  private:
	std::string name_;
	Log *log_;
};

// No directory. `overridden` makes it a host that counts: sync_files and sync_data_files record
// the names they were given and run no File call; otherwise the defaults run.
class SeamIO final : public c::IO {
  public:
	SeamIO(Log &log, bool overridden) : log_(&log), overridden_(overridden) {}
	std::unique_ptr<c::OwnerLock> acquire_owner(bool) override { throw std::logic_error("unused"); }
	void open_existing_read_only_into(std::string_view, c::File &) override { throw std::logic_error("unused"); }
	bool open_reclaim_candidate_read_only_into(std::string_view, c::File &) override { throw std::logic_error("unused"); }
	std::unique_ptr<c::File> open_reclaim_candidate_read_only(std::string_view) override { throw std::logic_error("unused"); }
	std::unique_ptr<c::File> open_existing(std::string_view) override { throw std::logic_error("unused"); }
	std::unique_ptr<c::File> open_existing_read_only(std::string_view) override { throw std::logic_error("unused"); }
	std::unique_ptr<c::File> create_exclusive(std::string_view) override { throw std::logic_error("unused"); }
	void replace(std::string_view, std::string_view) override { throw std::logic_error("unused"); }
	void remove(std::string_view) override { throw std::logic_error("unused"); }
	void sync_directory() override { throw std::logic_error("unused"); }
	void flush_device() override { throw std::logic_error("unused"); }
	void sync_files(std::span<c::File *const> files) override {
		if (!overridden_) { c::IO::sync_files(files); return; }
		log_->push_back("seam:sync_files:" + std::to_string(files.size()) + ":" + names(files));
	}
	void sync_data_files(std::span<c::File *const> files) override {
		if (!overridden_) { c::IO::sync_data_files(files); return; }
		log_->push_back("seam:sync_data_files:" + std::to_string(files.size()) + ":" + names(files));
	}

  private:
	static std::string names(std::span<c::File *const> files) {
		std::string out;
		for (auto *file : files) { out += dynamic_cast<NamedFile *>(file) ? "named," : "foreign,"; }
		return out;
	}
	Log *log_;
	bool overridden_;
};

// The listed primitives on one file, one after another; stops at the first error.
class Script final : public c::Operation {
  public:
	Script(c::IO &io, std::shared_ptr<c::File> file, std::vector<c::Kind> kinds) : io_(io), file_(std::move(file)), kinds_(std::move(kinds)) {
		prepare();
	}
	const c::Request &request() const override { return request_; }
	void submitted() override { submitted_ = true; }
	bool complete(c::Result result) noexcept override {
		if (!submitted_ || done_ || result.token != request_.token) { return false; }
		submitted_ = false;
		if (result.error) { error = result.error; done_ = true; }
		else if (++step_ == kinds_.size()) { done_ = true; }
		else { prepare(); }
		return true;
	}
	bool done() const noexcept override { return done_; }
	bool in_flight() const noexcept override { return submitted_; }
	c::IO &io() const noexcept override { return io_; }
	std::exception_ptr error;

  private:
	void prepare() {
		request_ = {};
		request_.token.operation = 1;
		request_.token.step = step_;
		request_.kind = kinds_[step_];
		request_.file = file_;
	}
	c::IO &io_;
	std::shared_ptr<c::File> file_;
	std::vector<c::Kind> kinds_;
	std::size_t step_ = 0;
	c::Request request_;
	bool submitted_ = false, done_ = false;
};

using Route = void (*)(c::Operation &);
void inline_route(c::Operation &operation) { c::drive_synchronously(operation); }
void queue_route(c::Operation &operation) {
	c::NativeQueue queue;
	auto shared = std::shared_ptr<c::Operation>(std::shared_ptr<c::Operation>{}, &operation);
	while (!operation.done()) {
		check(queue.submit(shared), "the queue admits the primitive");
		for (;;) {
			if (auto completion = queue.poll()) {
				check(completion->operation->complete(std::move(completion->completion)), "the original completes");
				break;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
	}
}

void expect(const Log &got, const Log &want, const std::string &what) {
	if (got == want) { return; }
	std::cerr << "failed: " << what << "\n  got:";
	for (const auto &line : got) { std::cerr << ' ' << line; }
	std::cerr << "\n  want:";
	for (const auto &line : want) { std::cerr << ' ' << line; }
	std::cerr << '\n';
	std::exit(1);
}

// The default: File::sync_data on each file in order, none for an empty batch, the first error
// stops the batch; sync_files stays File::sync.
void defaults() {
	Log log;
	SeamIO io(log, false);
	NamedFile a("a", log), b("b", log), z("z", log);
	std::vector<c::File *> all{&a, &b, &z};
	io.sync_data_files(all);
	expect(log, {"a:sync_data", "b:sync_data", "z:sync_data"}, "sync_data_files runs sync_data on each file, in order");
	log.clear();
	io.sync_data_files({});
	expect(log, {}, "an empty batch syncs nothing");
	io.sync_files(all);
	expect(log, {"a:sync", "b:sync", "z:sync"}, "sync_files still runs sync");
	log.clear();
	b.fail_with = EIO;
	try { io.sync_data_files(all); check(false, "a failed sync_data throws"); } catch (const std::system_error &e) {
		check(e.code() == std::error_code(EIO, std::generic_category()), "the failure is the file's errno");
	}
	expect(log, {"a:sync_data", "b:sync_data"}, "the failing file stops the batch");
}

// PosixIO keeps the default: a real file is data-synced and keeps its bytes, a foreign one runs
// its own sync_data, not sync.
void posix(const std::filesystem::path &base) {
	auto directory = base / "posix";
	std::filesystem::remove_all(directory);
	std::filesystem::create_directories(directory);
	std::filesystem::permissions(directory, std::filesystem::perms::owner_all);
	c::PosixIO io(directory, {.flush_mode = c::FlushMode::full});
	auto file = io.create_exclusive("data");
	check(file->write_at(0, "durable") == 7, "write before sync_data_files");
	Log log;
	NamedFile foreign("f", log);
	std::vector<c::File *> both{file.get(), &foreign};
	io.sync_data_files(both);
	expect(log, {"f:sync_data"}, "a foreign file under PosixIO runs sync_data, not sync");
	char back[8]{};
	check(io.open_existing("data")->read_at(0, back) == 7 && std::string_view(back, 7) == "durable", "sync_data_files keeps the bytes");
}

// The executor goes through the seam: each Sync is one sync_files of that one file, each SyncData
// one sync_data_files, in order, and neither calls the file.
void executor(const char *route_name, Route route) {
	const std::string at = std::string(" through the ") + route_name;
	Log log;
	SeamIO counting(log, true);
	auto file = std::make_shared<NamedFile>("n", log);
	Script script(counting, file, {c::Kind::Sync, c::Kind::SyncData, c::Kind::SyncData, c::Kind::Sync});
	route(script);
	check(script.done() && !script.error, ("the primitives complete" + at).c_str());
	expect(log, {"seam:sync_files:1:named,", "seam:sync_data_files:1:named,", "seam:sync_data_files:1:named,", "seam:sync_files:1:named,"},
		   "each async sync reaches the seam, once, with the file" + at);

	// Without the override, the defaults reach the file: Sync is sync, SyncData is sync_data.
	Log plain;
	SeamIO defaulted(plain, false);
	auto other = std::make_shared<NamedFile>("d", plain);
	Script both(defaulted, other, {c::Kind::Sync, c::Kind::SyncData});
	route(both);
	check(both.done() && !both.error, ("the default seam completes" + at).c_str());
	expect(plain, {"d:sync", "d:sync_data"}, "the default seam syncs the file and data-syncs the file" + at);

	// A fault from the seam settles the operation with that error.
	Log failing;
	SeamIO failer(failing, false);
	auto bad = std::make_shared<NamedFile>("x", failing);
	bad->fail_with = EIO;
	Script fails(failer, bad, {c::Kind::SyncData, c::Kind::Sync});
	route(fails);
	check(fails.done() && fails.error, ("a failed data sync settles the operation" + at).c_str());
	try { std::rethrow_exception(fails.error); } catch (const std::system_error &e) {
		check(e.code() == std::error_code(EIO, std::generic_category()), ("the errno surfaces" + at).c_str());
	}
	expect(failing, {"x:sync_data"}, "the step after the failure does not run" + at);

	// A file-less Sync or SyncData is refused, not dereferenced.
	for (auto kind : {c::Kind::Sync, c::Kind::SyncData}) {
		Log none;
		SeamIO io(none, true);
		Script missing(io, nullptr, {kind});
		route(missing);
		check(missing.done() && missing.error, ("a sync without a file fails" + at).c_str());
		try { std::rethrow_exception(missing.error); } catch (const std::invalid_argument &) {}
		expect(none, {}, "no seam call without a file" + at);
	}
}

// What the timer was told and what the replaced sync calls did, in order, from any thread.
using Clock = std::chrono::steady_clock;
struct Told {
	c::SyncRun run;
	bool started;
	Clock::time_point at;
	std::thread::id thread;
};
struct Called {
	Clock::time_point entered, left;
	std::thread::id thread;
};
std::mutex timing_mutex;
std::vector<Told> told;
std::vector<Called> called;
constexpr auto slow = std::chrono::milliseconds(20);
void timer(c::SyncRun run, bool started) noexcept {
	std::lock_guard lock(timing_mutex);
	told.push_back({run, started, Clock::now(), std::this_thread::get_id()});
}
// The real call, taking at least `slow`, so a reported interval that misses it shows.
template <class Call> int slowly(Call call) {
	const auto entered = Clock::now();
	std::this_thread::sleep_for(slow);
	const int result = call();
	const int error = errno;
	{
		std::lock_guard lock(timing_mutex);
		called.push_back({entered, Clock::now(), std::this_thread::get_id()});
	}
	errno = error;
	return result;
}
template <int (*Call)(int)> int slow_call(int fd) { return slowly([&] { return Call(fd); }); }
#ifdef __APPLE__
int slow_fcntl(int fd, int command) { return slowly([&] { return ::fcntl(fd, command); }); }
#endif
void replace_slow(c::PosixIO &io) {
#ifdef __APPLE__
	io.replace_sync_calls(&slow_call<::fsync>, &slow_fcntl);
#elif defined(__linux__)
	io.replace_sync_calls(&slow_call<::fsync>, &slow_call<::fdatasync>, nullptr, &slow_call<::syncfs>);
#else
	io.replace_sync_calls(&slow_call<::fsync>);
#endif
}
void reset_timing() {
	std::lock_guard lock(timing_mutex);
	told.clear();
	called.clear();
}
std::filesystem::path fresh(const std::filesystem::path &base, const char *name) {
	auto directory = base / name;
	std::filesystem::remove_all(directory);
	std::filesystem::create_directories(directory);
	std::filesystem::permissions(directory, std::filesystem::perms::owner_all);
	return directory;
}

// Each call made is told as a `call` pair around it, on the thread that made it, which is the
// caller's (`worker` false) or another (true): the start before the call is entered, the end after
// it returns, so the interval holds the call's whole duration.
void expect_call_pairs(bool worker, const std::string &at) {
	std::lock_guard lock(timing_mutex);
	check(!called.empty() && told.size() == 2 * called.size(), ("one start and one end per sync call" + at).c_str());
	for (std::size_t i = 0; i < called.size(); ++i) {
		const Told &start = told[2 * i], &end = told[2 * i + 1];
		const Called &call = called[i];
		check(start.run == c::SyncRun::call && start.started && end.run == c::SyncRun::call && !end.started,
			  ("a blocking sync is told (call, start) then (call, end)" + at).c_str());
		check(start.at <= call.entered && end.at >= call.left, ("the told interval bounds the call" + at).c_str());
		check(end.at - start.at >= slow, ("the told interval is at least the call's duration" + at).c_str());
		check(start.thread == call.thread && end.thread == call.thread, ("told on the thread that blocks in the call" + at).c_str());
		check((call.thread != std::this_thread::get_id()) == worker, ("the call runs on the expected thread" + at).c_str());
	}
}

// flush_device is one timed `call` pair on the caller's thread, in either mode: the directory
// syncfs (Linux), the directory fsync (FreeBSD) or the full flush (macOS).
void timing_flush_device(const std::filesystem::path &base) {
	for (auto mode : {c::FlushMode::plain, c::FlushMode::full}) {
		const std::string at = mode == c::FlushMode::plain ? " (plain)" : " (full)";
		c::PosixIO io(fresh(base, "timing-flush-device"), {.flush_mode = mode});
		replace_slow(io);
		io.time_syncs(&timer);
		reset_timing();
		const auto before = Clock::now();
		io.flush_device();
		const auto after = Clock::now();
		std::lock_guard lock(timing_mutex);
		check(told.size() == 2, ("flush_device is told once, start then end" + at).c_str());
		check(told[0].run == c::SyncRun::call && told[0].started && told[1].run == c::SyncRun::call && !told[1].started,
			  ("flush_device is told (call, start) then (call, end)" + at).c_str());
		check(told[0].at >= before && told[1].at <= after && told[0].thread == std::this_thread::get_id() && told[1].thread == told[0].thread,
			  ("flush_device is told on the caller's thread, inside the call" + at).c_str());
		check(called.size() == 1 && told[1].at - told[0].at >= slow,
			  ("flush_device's flush (macOS F_FULLFSYNC, Linux syncfs, FreeBSD directory fsync) is the call told" + at).c_str());
	}
}

// The thread that blocks in each sync: the caller's (drive_synchronously, as InlineCompletion and
// HeldCompletion run it) and a queue's fallback worker (the thread pool). Either order of
// replace_sync_calls and time_syncs keeps both.
void timing_calls(const std::filesystem::path &base) {
	for (bool timer_first : {false, true}) {
		const std::string order = timer_first ? ", timer set first" : ", calls replaced first";
		c::PosixIO io(fresh(base, "timing-calls"), {.flush_mode = c::FlushMode::plain});
		if (timer_first) { io.time_syncs(&timer); replace_slow(io); }
		else { replace_slow(io); io.time_syncs(&timer); }
		check(io.sync_timer() == &timer, ("the IO keeps the timer" + order).c_str());
		std::shared_ptr<c::File> file = io.create_exclusive("log");
		check(dynamic_cast<kronuz::journal::detail::PosixFile &>(*file).sync_timer() == &timer, ("a file keeps its IO's timer" + order).c_str());
		reset_timing();
		Script inline_script(io, file, {c::Kind::Sync, c::Kind::SyncData, c::Kind::DirectorySync});
		c::drive_synchronously(inline_script);
		check(inline_script.done() && !inline_script.error, ("the syncs complete inline" + order).c_str());
		expect_call_pairs(false, " on the calling thread" + order);
	}
	c::PosixIO io(fresh(base, "timing-worker"), {.flush_mode = c::FlushMode::plain});
	replace_slow(io);
	io.time_syncs(&timer);
	std::shared_ptr<c::File> file = io.create_exclusive("log");
	// FreeBSD's queue runs a PosixFile's Sync and SyncData natively (timing_native); its worker
	// runs DirectorySync. Linux's worker runs them all when the policy forbids the ring.
#if defined(__FreeBSD__)
	std::vector<c::Kind> kinds{c::Kind::DirectorySync};
	c::NativeQueue queue;
#elif defined(__linux__)
	std::vector<c::Kind> kinds{c::Kind::Sync, c::Kind::SyncData, c::Kind::DirectorySync};
	c::NativeQueue queue(kronuz::journal::LinuxCompletionPolicy::Fallback);
#else
	std::vector<c::Kind> kinds{c::Kind::Sync, c::Kind::SyncData, c::Kind::DirectorySync};
	c::NativeQueue queue;
#endif
	reset_timing();
	Script script(io, file, kinds);
	auto shared = std::shared_ptr<c::Operation>(std::shared_ptr<c::Operation>{}, &script);
	while (!script.done()) {
		check(queue.submit(shared), "the queue admits the sync");
		for (;;) {
			if (auto completion = queue.poll()) {
				check(completion->operation->complete(std::move(completion->completion)), "the original completes");
				break;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
	}
	check(!script.error, "the worker's syncs complete");
	check(queue.stats().fallback_completed == kinds.size() && queue.stats().native_completed == 0, "every sync ran on the worker");
	expect_call_pairs(true, " on the queue's worker");
}

#if defined(__linux__) || defined(__FreeBSD__)
#ifdef __linux__
bool corrupt = false;
void corrupt_hook(io_uring_cqe &entry) {
	if (corrupt) { entry.res = -EIO; }
}
#endif
// The kernel runs the sync: the queue tells the start inside submit, before the kernel can start it,
// and the end inside the poll that reaps it, never earlier, both on the owner's thread, as `queued`.
// The test waits `slow` before polling, so an end told at submission or a start told at reaping
// shows in the interval. A failed sync (the ring's completion turned into EIO) is told its end too.
void timing_native(const std::filesystem::path &base) {
	c::PosixIO io(fresh(base, "timing-native"), {.flush_mode = c::FlushMode::plain});
	io.time_syncs(&timer);
	std::shared_ptr<c::File> file = io.create_exclusive("log");
#ifdef __linux__
	kronuz::journal::LinuxCompletionHooks hooks;
	hooks.inspect = &corrupt_hook;
	c::NativeQueue queue(kronuz::journal::LinuxCompletionPolicy::Automatic, hooks);
	if (!queue.native_available()) {
		const char *opt_out = std::getenv("COMPLETION_TEST_NO_IO_URING");
		if (opt_out && std::string_view(opt_out) == "1") {
			std::cout << "sync_seam: io_uring unavailable (" << queue.setup_error() << "), ring timing skipped by COMPLETION_TEST_NO_IO_URING=1\n";
			return;
		}
		std::cerr << "sync_seam: io_uring unavailable (" << queue.setup_error() << "); set COMPLETION_TEST_NO_IO_URING=1 on a host without it\n";
		std::exit(1);
	}
	const std::vector<std::pair<c::Kind, bool>> runs{{c::Kind::Sync, false}, {c::Kind::SyncData, false}, {c::Kind::DirectorySync, false}, {c::Kind::SyncData, true}};
#else
	c::NativeQueue queue;
	const std::vector<std::pair<c::Kind, bool>> runs{{c::Kind::Sync, false}, {c::Kind::SyncData, false}};
#endif
	for (const auto &[kind, fails] : runs) {
		const std::string at = " on the native queue, kind " + std::to_string(static_cast<int>(kind)) + (fails ? ", failing" : "");
#ifdef __linux__
		corrupt = fails;
#endif
		reset_timing();
		const auto native_before = queue.stats().native_completed;
		Script script(io, file, {kind});
		auto shared = std::shared_ptr<c::Operation>(std::shared_ptr<c::Operation>{}, &script);
		const auto submitting = Clock::now();
		check(queue.submit(shared), ("the queue admits the sync" + at).c_str());
		const auto submitted = Clock::now();
		std::this_thread::sleep_for(slow);
		{
			std::lock_guard lock(timing_mutex);
			check(told.size() == 1 && told[0].run == c::SyncRun::queued && told[0].started, ("the start alone is told while in flight" + at).c_str());
			check(told[0].at >= submitting && told[0].at <= submitted, ("the start is told inside submit" + at).c_str());
			check(told[0].thread == std::this_thread::get_id(), ("the start is told on the owner's thread" + at).c_str());
		}
		Clock::time_point polling, polled;
		for (;;) {
			polling = Clock::now();
			auto completion = queue.poll();
			polled = Clock::now();
			if (completion) {
				check(completion->operation->complete(std::move(completion->completion)), ("the original completes" + at).c_str());
				break;
			}
			std::lock_guard lock(timing_mutex);
			check(told.size() == 1, ("no end is told before the poll that reaps the sync" + at).c_str());
		}
		check(script.done() && static_cast<bool>(script.error) == fails, ("the sync settles with its result" + at).c_str());
		check(queue.stats().native_completed == native_before + 1, ("the kernel ran the sync" + at).c_str());
		std::lock_guard lock(timing_mutex);
		check(called.empty(), ("no sync call ran on a thread" + at).c_str());
		check(told.size() == 2 && told[1].run == c::SyncRun::queued && !told[1].started, ("the end is told once, as queued" + at).c_str());
		check(told[1].at >= polling && told[1].at <= polled, ("the end is told inside the poll that reaps it" + at).c_str());
		check(told[1].at - told[0].at >= slow, ("the told interval spans the wait before reaping" + at).c_str());
		check(told[1].thread == std::this_thread::get_id(), ("the end is told on the owner's thread" + at).c_str());
	}
#ifdef __linux__
	corrupt = false;
#endif
}
#endif
} // namespace

int main(int argc, char **argv) {
	if (argc != 2) {
		std::cerr << "usage: completion_sync_seam_test DIRECTORY\n";
		return 2;
	}
	defaults();
	posix(argv[1]);
	executor("inline loop", inline_route);
	executor("native queue", queue_route);
	timing_calls(argv[1]);
	timing_flush_device(argv[1]);
#if defined(__linux__) || defined(__FreeBSD__)
	timing_native(argv[1]);
#endif
	std::cout << "sync_seam: ok\n";
	return 0;
}
