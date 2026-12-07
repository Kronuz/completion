/*
 * Copyright (c) 2026 Germán Méndez Bravo (Kronuz)
 * SPDX-License-Identifier: MIT
 */

// Single-write latency through each completion engine (docs/PLATFORM_FINDINGS.md, "Completion wake").
//
// write_latency_probe DIR [TRIALS=6] [WRITES=500] [GAP_US=500] [BYTES=4096] [ARMS=all] [SPIN_US=] [IDLE_MS=0]
//
// One write is one operation of one Write primitive, awaited by a task, with GAP_US idle between
// writes (the loop sleeps, as a server's does between requests). Arms, interleaved per trial and
// reversed every other trial, each on a fresh scheduler, queue and file, 50 warm-up writes first:
//   inline-blocking  InlineCompletion, the task on a task::blocking_scheduler
//   inline-loop      InlineCompletion, the task on the asio loop
//   driver           AsioCompletionDriver<NativeCompletionQueue> on a PosixIO file
//   worker           the same driver on a wrapped file, which the BSD queue's fallback worker runs
//   handoff          (kqueue hosts) the worker path's floor: a semaphore to a thread, EVFILT_USER back
// SPIN_US (kqueue hosts), a comma list of budgets B, adds the worker arm's A/A twin worker-aa and, per
// B, loop-B, worker-B and both-B: the worker arm with CompletionSpin's loop, worker or both at B us.
// ARMS is "all" or a comma list of arm names. Each run's CPU time (getrusage, every thread) is read
// over the timed writes and, after IDLE_MS of the loop asleep (5 ms after the last write), per second.
// Each write is stamped where it passes: start, submitted() (the queue took it), the file call's
// start and end (wrapped files only), complete() (the loop reaped it), and the return to the task.
#include "completion/asio_completion.h"
#include "completion/native_completion.h"
#include "completion/posix.h"
#include "completion/seam.h"
#include "probe.h"
#include <atomic>
#include <cstring>
#include <sstream>
#include <sys/resource.h>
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
	std::chrono::milliseconds idle{0};
	std::string bytes;
};

enum class Kind { inline_blocking, inline_loop, driver, worker, handoff };
struct Spin {
	std::chrono::nanoseconds loop{0}, worker{0};
};
struct Arm {
	Kind kind;
	std::string name;
	Spin spin{};
};

// The process's CPU time (every thread) and voluntary context switches.
struct Usage {
	double cpu_us = 0, switches = 0;
	static Usage now() {
		rusage r{};
		::getrusage(RUSAGE_SELF, &r);
		auto time = [](const timeval &t) { return static_cast<double>(t.tv_sec) * 1e6 + static_cast<double>(t.tv_usec); };
		return {time(r.ru_utime) + time(r.ru_stime), static_cast<double>(r.ru_nvcsw)};
	}
};
// One run's CPU: per timed write, and per second of the loop idle (-1 when not measured).
struct Cost {
	double cpu_per_write = -1, switches_per_write = -1, idle_cpu_per_s = -1;
};

// Runs `count` writes through `run(op)` on the current scheduler, recording all after the warm-up.
template <class Run>
task::task<void> writes(const Config &config, j::IO &io, std::shared_ptr<j::File> file, StampedFile *stamped, Run run,
						std::vector<Sample> &samples, Cost &cost) {
	Usage timed{};
	for (int i = 0; i < config.warmup + config.writes; ++i) {
		if (i == config.warmup) { timed = Usage::now(); }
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
	const auto after = Usage::now();
	cost.cpu_per_write = (after.cpu_us - timed.cpu_us) / config.writes;
	cost.switches_per_write = (after.switches - timed.switches) / config.writes;
	if (config.idle.count() > 0) {
		co_await task::sleep_for(std::chrono::milliseconds(5));  // past any spin the last write left
		const auto idle = Usage::now();
		const auto began = Clock::now();
		co_await task::sleep_for(config.idle);
		const auto seconds = probe::since_ms(began) / 1000.0;
		cost.idle_cpu_per_s = (Usage::now().cpu_us - idle.cpu_us) / seconds;
	}
}

struct Trial {
	std::vector<Sample> samples;
	j::CompletionStats stats{};  // the queue's, for the driver arms
	std::uint64_t loop_hits = 0, worker_hits = 0;  // writes each spin caught (warm-up included)
	Cost cost;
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

Trial run_arm(const Config &config, const Arm &arm, int index) {
	probe::ScratchDirectory scratch(config.dir);
	j::PosixIO io(scratch.path(), j::PosixIOOptions{.flush_mode = j::FlushMode::plain});
	std::shared_ptr<j::File> posix = io.create_exclusive("w" + std::to_string(index));
	std::shared_ptr<StampedFile> stamped;
	std::shared_ptr<j::File> file = posix;
	if (arm.kind != Kind::driver) {
		stamped = std::make_shared<StampedFile>(posix);
		file = stamped;
	}
	Trial trial;
	std::exception_ptr failure;
	bool finished = false;
	auto done = [&](std::exception_ptr error) { failure = error; finished = true; };
	if (arm.kind == Kind::handoff) {
		handoff(config, io, *stamped, trial.samples);
		finished = true;
	} else if (arm.kind == Kind::inline_blocking) {
		task::blocking_scheduler scheduler;
		j::InlineCompletion engine;
		task::spawn(task::scheduler_ref::of(scheduler),
					writes(config, io, file, stamped.get(), [&](auto op) { return engine.run(op); }, trial.samples, trial.cost),
					done);
		scheduler.drive([&] { return finished; });
	} else {
		asio::io_context context;
		task::asio_scheduler scheduler{context.get_executor()};
		if (arm.kind == Kind::inline_loop) {
			j::InlineCompletion engine;
			task::spawn(task::scheduler_ref::of(scheduler),
						writes(config, io, file, stamped.get(), [&](auto op) { return engine.run(op); }, trial.samples, trial.cost),
						done);
			context.run();
		} else {
#if defined(__APPLE__) || defined(__FreeBSD__)
			auto queue = std::make_shared<j::NativeCompletionQueue>(j::CompletionSpin{arm.spin.loop, arm.spin.worker});
#else
			auto queue = std::make_shared<j::NativeCompletionQueue>();
#endif
			auto driver = std::make_shared<j::AsioCompletionDriver<j::NativeCompletionQueue>>(scheduler, queue);
			task::spawn(task::scheduler_ref::of(scheduler),
						writes(config, io, file, stamped.get(), [&](auto op) { return driver->run(op); }, trial.samples, trial.cost),
						done);
			context.run();
			trial.stats = queue->stats();
#if defined(__APPLE__) || defined(__FreeBSD__)
			trial.loop_hits = queue->loop_spin_hits();
			trial.worker_hits = queue->worker_spin_hits();
#endif
		}
	}
	if (failure) { std::rethrow_exception(failure); }
	if (!finished || trial.samples.size() != static_cast<std::size_t>(config.writes)) {
		throw std::runtime_error(arm.name + ": run ended early");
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
		const std::string chosen = argc > 6 ? argv[6] : "all";
		const std::string spins = argc > 7 ? argv[7] : "";
		config.idle = std::chrono::milliseconds(probe::integer_argument(argc, argv, 8, 0));
		std::vector<Arm> all{{Kind::inline_blocking, "inline-blocking"}, {Kind::inline_loop, "inline-loop"},
							 {Kind::driver, "driver"}, {Kind::worker, "worker"}};
#if defined(__APPLE__) || defined(__FreeBSD__)
		all.push_back({Kind::handoff, "handoff"});
		if (!spins.empty()) {
			all.push_back({Kind::worker, "worker-aa"});
			std::stringstream list(spins);
			for (std::string item; std::getline(list, item, ',');) {
				const std::chrono::nanoseconds budget = std::chrono::microseconds(std::stoll(item));
				if (budget.count() <= 0) { throw std::runtime_error("spin budget " + item); }
				all.push_back({Kind::worker, "loop-" + item, {budget, {}}});
				all.push_back({Kind::worker, "worker-" + item, {{}, budget}});
				all.push_back({Kind::worker, "both-" + item, {budget, budget}});
			}
		}
#else
		if (!spins.empty()) { throw std::runtime_error("spin arms need a kqueue host"); }
#endif
		std::vector<Arm> arms;
		if (chosen == "all") {
			arms = all;
		} else {
			std::stringstream list(chosen);
			for (std::string item; std::getline(list, item, ',');) {
				const auto found = std::find_if(all.begin(), all.end(), [&](const Arm &arm) { return arm.name == item; });
				if (found == all.end()) { throw std::runtime_error("no arm named " + item); }
				arms.push_back(*found);
			}
		}
		if (arms.empty()) { throw std::runtime_error("no arms"); }
		std::printf("config: trials=%d writes=%d warmup=%d gap_us=%lld bytes=%zu idle_ms=%lld arms=%s spin_us=%s\n", trials,
					config.writes, config.warmup, static_cast<long long>(config.gap.count()), config.bytes.size(),
					static_cast<long long>(config.idle.count()), chosen.c_str(), spins.c_str());
		for (const auto &arm : arms) {
			std::printf("arm %-15s spin loop %lld ns worker %lld ns\n", arm.name.c_str(),
						static_cast<long long>(arm.spin.loop.count()), static_cast<long long>(arm.spin.worker.count()));
		}
		// Per arm: each trial's p50 and p99 of the total, each stage's median, and its CPU.
		const auto n = arms.size();
		std::vector<std::vector<double>> p50(n), p99(n), admit(n), to_io(n), io(n), wake(n), resume(n), cpu(n), idle(n);
		const auto setup = Clock::now();
		for (int t = 0; t < trials; ++t) {
			std::vector<std::size_t> order(n);
			for (std::size_t a = 0; a < n; ++a) { order[a] = t % 2 ? n - 1 - a : a; }
			for (std::size_t a : order) {
				const auto &arm = arms[a];
				const auto began = Clock::now();
				auto trial = run_arm(config, arm, t);
				auto totals = column(trial.samples, [](const Sample &s) { return s.total; });
				p50[a].push_back(probe::quantile(totals, 0.5));
				p99[a].push_back(probe::quantile(totals, 0.99));
				admit[a].push_back(median(column(trial.samples, [](const Sample &s) { return s.submitted; })));
				resume[a].push_back(median(column(trial.samples, [](const Sample &s) { return s.total - s.completed; })));
				const bool stamped = trial.samples.front().io_start >= 0;
				to_io[a].push_back(stamped ? median(column(trial.samples, [](const Sample &s) { return s.io_start - s.submitted; })) : -1);
				io[a].push_back(stamped ? median(column(trial.samples, [](const Sample &s) { return s.io_end - s.io_start; })) : -1);
				wake[a].push_back(median(column(trial.samples, stamped ? +[](const Sample &s) { return s.completed - s.io_end; }
																		: +[](const Sample &s) { return s.completed - s.submitted; })));
				cpu[a].push_back(trial.cost.cpu_per_write);
				idle[a].push_back(trial.cost.idle_cpu_per_s);
				// The arm ran as named: a driver arm's writes went where the arm says.
				if (arm.kind == Kind::driver || arm.kind == Kind::worker) {
					const auto native = trial.stats.native_submitted, fallback = trial.stats.fallback_submitted;
					std::printf("trial %d %-15s queue: native %llu fallback %llu spin hits loop %llu worker %llu\n", t,
								arm.name.c_str(), static_cast<unsigned long long>(native), static_cast<unsigned long long>(fallback),
								static_cast<unsigned long long>(trial.loop_hits), static_cast<unsigned long long>(trial.worker_hits));
					if ((arm.spin.loop.count() == 0 && trial.loop_hits) || (arm.spin.worker.count() == 0 && trial.worker_hits)) {
						throw std::runtime_error(arm.name + ": a spin ran that the arm turned off");
					}
					if (native + fallback != static_cast<std::uint64_t>(config.warmup + config.writes) ||
						(arm.kind == Kind::worker && native != 0)) {
						throw std::runtime_error(arm.name + ": writes did not take the arm's path");
					}
				}
				std::printf("trial %d %-15s p50 %.1f us p99 %.1f us (%.2f s)\n", t, arm.name.c_str(), p50[a].back(), p99[a].back(),
							probe::since_ms(began) / 1000.0);
				// One machine-readable row per run, for pooling and paired deltas.
				std::printf("row %d %s %.2f %.2f %.2f %.2f %.2f %.2f %.2f %.2f %.2f %.1f\n", t, arm.name.c_str(), p50[a].back(),
							p99[a].back(), admit[a].back(), to_io[a].back(), io[a].back(), wake[a].back(), resume[a].back(),
							trial.cost.cpu_per_write, trial.cost.switches_per_write, trial.cost.idle_cpu_per_s);
			}
		}
		std::printf("\nmedian over %d trials, us (min-max of the trials' values for p50 and p99)\n", trials);
		std::printf("%-16s %22s %22s | %7s %7s %7s %7s %7s | %8s %9s\n", "arm", "p50", "p99", "admit", "to-io", "io", "wake", "resume",
					"cpu/wr", "idle us/s");
		for (std::size_t a = 0; a < n; ++a) {
			auto range = [](std::vector<double> v) {
				char text[64];
				const auto [lo, hi] = std::minmax_element(v.begin(), v.end());
				std::snprintf(text, sizeof text, "%.1f (%.1f-%.1f)", median(v), *lo, *hi);
				return std::string(text);
			};
			std::printf("%-16s %22s %22s | %7.1f %7.1f %7.1f %7.1f %7.1f | %8.1f %9.1f\n", arms[a].name.c_str(), range(p50[a]).c_str(),
						range(p99[a]).c_str(), median(admit[a]), median(to_io[a]), median(io[a]), median(wake[a]), median(resume[a]),
						median(cpu[a]), median(idle[a]));
		}
		std::printf("stages: admit = start to submitted(); to-io = submitted() to the file call; io = the file call;\n"
					"wake = the file call's end to complete() on the loop (submitted() to complete() when unstamped, -1);\n"
					"resume = complete() to the task's return. cpu/wr = CPU us per timed write, every thread;\n"
					"idle us/s = CPU us per second of the loop asleep (-1: not measured). Whole run %.1f s.\n",
					probe::since_ms(setup) / 1000.0);
		return 0;
	} catch (const std::exception &error) {
		std::fprintf(stderr, "write_latency_probe: %s\n", error.what());
		return 1;
	}
}
