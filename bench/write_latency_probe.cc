/*
 * Copyright (c) 2026 Germán Méndez Bravo (Kronuz)
 * SPDX-License-Identifier: MIT
 */

// Single-write latency through each completion engine (docs/PLATFORM_FINDINGS.md, "Completion wake").
//
// write_latency_probe DIR [TRIALS=6] [WRITES=500] [GAP_US=500] [BYTES=4096] [ARMS=all]
//
// One write is one operation of one Write primitive, awaited by a task, with GAP_US idle between
// writes (the loop sleeps, as a server's does between requests). Arms, interleaved per trial and
// reversed every other trial, each on a fresh scheduler, queue and file, 50 warm-up writes first:
//   inline-blocking  InlineCompletion, the task on a task::blocking_scheduler
//   inline-loop      InlineCompletion, the task on the asio loop
//   driver           AsioCompletionDriver<NativeCompletionQueue> on a PosixIO file
//   worker           the same driver on a wrapped file, which the BSD queue's fallback worker runs
//   handoff          (kqueue hosts) the worker path's floor: a semaphore to a thread, EVFILT_USER back
// Each write is stamped where it passes: start, submitted() (the queue took it), the file call's
// start and end (wrapped files only), complete() (the loop reaped it), and the return to the task.
#include "completion/asio_completion.h"
#include "completion/native_completion.h"
#include "completion/posix.h"
#include "completion/seam.h"
#include "probe.h"
#include <atomic>
#include <cstring>
#include <semaphore>
#include <thread>
#if defined(__APPLE__) || defined(__FreeBSD__)
#include <sys/event.h>
#endif
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace {
namespace j = kronuz::journal;
using probe::Clock;

// A PosixIO file behind a plain File: execute_primitive runs it, and it stamps its write.
class StampedFile final : public j::File {
  public:
	explicit StampedFile(std::shared_ptr<j::File> file) : file_(std::move(file)) {}
	std::uint64_t size() override { return file_->size(); }
	std::size_t read_at(std::uint64_t offset, std::span<char> bytes) override { return file_->read_at(offset, bytes); }
	std::size_t write_at(std::uint64_t offset, std::string_view bytes) override {
		io_start = Clock::now();
		const auto count = file_->write_at(offset, bytes);
		io_end = Clock::now();
		return count;
	}
	void truncate(std::uint64_t size) override { file_->truncate(size); }
	void sync() override { file_->sync(); }
	Clock::time_point io_start, io_end;  // written by the executing thread, read after the reap

  private:
	std::shared_ptr<j::File> file_;
};

class Write final : public j::IOOperation {
  public:
	Write(j::IO &io, std::shared_ptr<j::File> file, std::string_view bytes, std::uint64_t offset) : io_(io) {
		request_.token.operation = 1;
		request_.kind = j::PrimitiveKind::Write;
		request_.file = std::move(file);
		request_.offset = offset;
		request_.bytes = bytes;
	}
	const j::MutationRequest &request() const override { return request_; }
	void submitted() override {
		submitted_at = Clock::now();
		in_flight_ = true;
	}
	bool complete(j::MutationCompletion result) noexcept override {
		if (!in_flight_ || done_ || result.token != request_.token) { return false; }
		completed_at = Clock::now();
		in_flight_ = false;
		done_ = true;
		error = result.error;
		count = result.count;
		return true;
	}
	bool done() const noexcept override { return done_; }
	bool in_flight() const noexcept override { return in_flight_; }
	j::IO &io() const noexcept override { return io_; }
	Clock::time_point submitted_at, completed_at;
	std::exception_ptr error;
	std::size_t count = 0;

  private:
	j::IO &io_;
	j::MutationRequest request_;
	bool in_flight_ = false, done_ = false;
};

// One write's stamps, in microseconds from its start; io_* are -1 for an unwrapped file.
struct Sample {
	double submitted, io_start, io_end, completed, total;
};
double us(Clock::time_point from, Clock::time_point to) {
	return std::chrono::duration<double, std::micro>(to - from).count();
}

struct Config {
	std::filesystem::path dir;
	int writes, warmup = 50;
	std::chrono::microseconds gap;
	std::string bytes;
};

enum class Arm { inline_blocking, inline_loop, driver, worker, handoff };
const char *name(Arm arm) {
	switch (arm) {
	case Arm::inline_blocking: return "inline-blocking";
	case Arm::inline_loop: return "inline-loop";
	case Arm::driver: return "driver";
	case Arm::worker: return "worker";
	case Arm::handoff: return "handoff";
	}
	return "?";
}

// Runs `count` writes through `run(op)` on the current scheduler, recording all after the warm-up.
template <class Run>
task::task<void> writes(const Config &config, j::IO &io, std::shared_ptr<j::File> file, StampedFile *stamped, Run run,
						std::vector<Sample> &samples) {
	for (int i = 0; i < config.warmup + config.writes; ++i) {
		co_await task::sleep_for(config.gap);
		auto op = std::make_shared<Write>(io, file, config.bytes, static_cast<std::uint64_t>(i) * config.bytes.size());
		const auto start = Clock::now();
		co_await run(op);
		const auto end = Clock::now();
		if (op->error) { std::rethrow_exception(op->error); }
		if (!op->done() || op->count != config.bytes.size()) { throw std::runtime_error("short or unfinished write"); }
		if (i < config.warmup) { continue; }
		samples.push_back({us(start, op->submitted_at), stamped ? us(start, stamped->io_start) : -1,
						   stamped ? us(start, stamped->io_end) : -1, us(start, op->completed_at), us(start, end)});
	}
}

struct Trial {
	std::vector<Sample> samples;
	j::CompletionStats stats{};  // the queue's, for the driver arms
};

// The floor under the worker path, with no scheduler and no driver: a thread blocked on a
// semaphore runs the write and triggers EVFILT_USER; the timing thread waits in kevent(), for
// the gap and then for the trigger. Two thread wakes, as the driver's worker path pays.
void handoff([[maybe_unused]] const Config &config, [[maybe_unused]] j::IO &io, [[maybe_unused]] StampedFile &file,
			 [[maybe_unused]] std::vector<Sample> &samples) {
#if defined(__APPLE__) || defined(__FreeBSD__)
	const int queue = ::kqueue();
	struct kevent event{};
	EV_SET(&event, 1, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, nullptr);
	if (queue < 0 || ::kevent(queue, &event, 1, nullptr, 0, nullptr) < 0) { throw std::runtime_error("handoff kqueue"); }
	std::binary_semaphore work{0};
	std::atomic<bool> stop{false};
	std::uint64_t offset = 0;
	std::atomic<std::size_t> count{0};  // published before the trigger
	std::thread worker([&] {
		for (;;) {
			work.acquire();
			if (stop.load()) { return; }
			count.store(file.write_at(offset, config.bytes), std::memory_order_release);
			struct kevent trigger{};
			EV_SET(&trigger, 1, EVFILT_USER, 0, NOTE_TRIGGER, 0, nullptr);
			::kevent(queue, &trigger, 1, nullptr, 0, nullptr);
		}
	});
	const auto gap_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(config.gap).count();
	for (int i = 0; i < config.warmup + config.writes; ++i) {
		struct kevent out{};
		timespec gap{static_cast<time_t>(gap_ns / 1'000'000'000), static_cast<long>(gap_ns % 1'000'000'000)};
		::kevent(queue, nullptr, 0, &out, 1, &gap);  // the loop's idle wait
		offset = static_cast<std::uint64_t>(i) * config.bytes.size();
		const auto start = Clock::now();
		work.release();
		while (::kevent(queue, nullptr, 0, &out, 1, nullptr) != 1) {}
		const auto end = Clock::now();
		if (count.exchange(0, std::memory_order_acquire) != config.bytes.size()) { throw std::runtime_error("handoff: short write"); }
		if (i >= config.warmup) {
			samples.push_back({0, us(start, file.io_start), us(start, file.io_end), us(start, end), us(start, end)});
		}
	}
	stop = true;
	work.release();
	worker.join();
	::close(queue);
#else
	throw std::runtime_error("handoff: kqueue only");
#endif
}

Trial run_arm(const Config &config, Arm arm, int index) {
	probe::ScratchDirectory scratch(config.dir);
	j::PosixIO io(scratch.path(), j::PosixIOOptions{.flush_mode = j::FlushMode::plain});
	std::shared_ptr<j::File> posix = io.create_exclusive("w" + std::to_string(index));
	std::shared_ptr<StampedFile> stamped;
	std::shared_ptr<j::File> file = posix;
	if (arm != Arm::driver) {
		stamped = std::make_shared<StampedFile>(posix);
		file = stamped;
	}
	Trial trial;
	std::exception_ptr failure;
	bool finished = false;
	auto done = [&](std::exception_ptr error) { failure = error; finished = true; };
	if (arm == Arm::handoff) {
		handoff(config, io, *stamped, trial.samples);
		finished = true;
	} else if (arm == Arm::inline_blocking) {
		task::blocking_scheduler scheduler;
		j::InlineCompletion engine;
		task::spawn(task::scheduler_ref::of(scheduler),
					writes(config, io, file, stamped.get(), [&](auto op) { return engine.run(op); }, trial.samples), done);
		scheduler.drive([&] { return finished; });
	} else {
		asio::io_context context;
		task::asio_scheduler scheduler{context.get_executor()};
		if (arm == Arm::inline_loop) {
			j::InlineCompletion engine;
			task::spawn(task::scheduler_ref::of(scheduler),
						writes(config, io, file, stamped.get(), [&](auto op) { return engine.run(op); }, trial.samples), done);
			context.run();
		} else {
			auto queue = std::make_shared<j::NativeCompletionQueue>();
			auto driver = std::make_shared<j::AsioCompletionDriver<j::NativeCompletionQueue>>(scheduler, queue);
			task::spawn(task::scheduler_ref::of(scheduler),
						writes(config, io, file, stamped.get(), [&](auto op) { return driver->run(op); }, trial.samples), done);
			context.run();
			trial.stats = queue->stats();
		}
	}
	if (failure) { std::rethrow_exception(failure); }
	if (!finished || trial.samples.size() != static_cast<std::size_t>(config.writes)) {
		throw std::runtime_error(std::string(name(arm)) + ": run ended early");
	}
	return trial;
}

double median(std::vector<double> values) { return probe::quantile(values, 0.5); }
std::vector<double> column(const std::vector<Sample> &samples, double (*field)(const Sample &)) {
	std::vector<double> values;
	for (const auto &s : samples) { values.push_back(field(s)); }
	return values;
}
} // namespace

int main(int argc, char **argv) {
	try {
		Config config;
		config.dir = probe::directory_argument(argc, argv, 1);
		const int trials = static_cast<int>(probe::integer_argument(argc, argv, 2, 6));
		config.writes = static_cast<int>(probe::integer_argument(argc, argv, 3, 500));
		config.gap = std::chrono::microseconds(probe::integer_argument(argc, argv, 4, 500));
		config.bytes.assign(static_cast<std::size_t>(probe::integer_argument(argc, argv, 5, 4096)), 'w');
		std::vector<Arm> arms;
		const std::string chosen = argc > 6 ? argv[6] : "all";
		for (Arm arm : {Arm::inline_blocking, Arm::inline_loop, Arm::driver, Arm::worker, Arm::handoff}) {
#if !defined(__APPLE__) && !defined(__FreeBSD__)
			if (arm == Arm::handoff) { continue; }
#endif
			if (chosen == "all" || chosen.find(name(arm)) != std::string::npos) { arms.push_back(arm); }
		}
		if (arms.empty()) { throw std::runtime_error("no arm named " + chosen); }
		std::printf("config: trials=%d writes=%d warmup=%d gap_us=%lld bytes=%zu arms=%s\n", trials, config.writes,
					config.warmup, static_cast<long long>(config.gap.count()), config.bytes.size(), chosen.c_str());
		// Per arm: each trial's p50 and p99 of the total, and each trial's median of every stage.
		std::map<Arm, std::vector<double>> p50, p99, admit, to_io, io, wake, resume;
		const auto setup = Clock::now();
		for (int t = 0; t < trials; ++t) {
			std::vector<Arm> order = arms;
			if (t % 2) { std::reverse(order.begin(), order.end()); }
			for (Arm arm : order) {
				const auto began = Clock::now();
				auto trial = run_arm(config, arm, t);
				auto totals = column(trial.samples, [](const Sample &s) { return s.total; });
				p50[arm].push_back(probe::quantile(totals, 0.5));
				p99[arm].push_back(probe::quantile(totals, 0.99));
				admit[arm].push_back(median(column(trial.samples, [](const Sample &s) { return s.submitted; })));
				resume[arm].push_back(median(column(trial.samples, [](const Sample &s) { return s.total - s.completed; })));
				const bool stamped = trial.samples.front().io_start >= 0;
				to_io[arm].push_back(stamped ? median(column(trial.samples, [](const Sample &s) { return s.io_start - s.submitted; })) : -1);
				io[arm].push_back(stamped ? median(column(trial.samples, [](const Sample &s) { return s.io_end - s.io_start; })) : -1);
				wake[arm].push_back(median(column(trial.samples, stamped ? +[](const Sample &s) { return s.completed - s.io_end; }
																		: +[](const Sample &s) { return s.completed - s.submitted; })));
				// The arm ran as named: a driver arm's writes went where the arm says.
				if (arm == Arm::driver || arm == Arm::worker) {
					const auto native = trial.stats.native_submitted, fallback = trial.stats.fallback_submitted;
					std::printf("trial %d %-15s queue: native %llu fallback %llu\n", t, name(arm),
								static_cast<unsigned long long>(native), static_cast<unsigned long long>(fallback));
					if (native + fallback != static_cast<std::uint64_t>(config.warmup + config.writes) ||
						(arm == Arm::worker && native != 0)) {
						throw std::runtime_error(std::string(name(arm)) + ": writes did not take the arm's path");
					}
				}
				std::printf("trial %d %-15s p50 %.1f us p99 %.1f us (%.2f s)\n", t, name(arm), p50[arm].back(), p99[arm].back(),
							probe::since_ms(began) / 1000.0);
			}
		}
		std::printf("\nmedian over %d trials, us (min-max of the trials' values for p50 and p99)\n", trials);
		std::printf("%-16s %22s %22s | %8s %8s %8s %8s %8s\n", "arm", "p50", "p99", "admit", "to-io", "io", "wake", "resume");
		for (Arm arm : arms) {
			auto range = [](std::vector<double> v) {
				char text[64];
				const auto [lo, hi] = std::minmax_element(v.begin(), v.end());
				std::snprintf(text, sizeof text, "%.1f (%.1f-%.1f)", median(v), *lo, *hi);
				return std::string(text);
			};
			std::printf("%-16s %22s %22s | %8.1f %8.1f %8.1f %8.1f %8.1f\n", name(arm), range(p50[arm]).c_str(),
						range(p99[arm]).c_str(), median(admit[arm]), median(to_io[arm]), median(io[arm]), median(wake[arm]),
						median(resume[arm]));
		}
		std::printf("stages: admit = start to submitted(); to-io = submitted() to the file call; io = the file call;\n"
					"wake = the file call's end to complete() on the loop (submitted() to complete() when unstamped, -1);\n"
					"resume = complete() to the task's return. Whole run %.1f s.\n",
					probe::since_ms(setup) / 1000.0);
		return 0;
	} catch (const std::exception &error) {
		std::fprintf(stderr, "write_latency_probe: %s\n", error.what());
		return 1;
	}
}
