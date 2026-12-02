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

// Exactly-once delivery through the Asio driver on real PosixIO files: concurrent operations of
// writes, reads and syncs share the native queue while another thread cancels some at random
// moments. Every primitive submitted is completed exactly once (none lost, none twice), a
// cancelled run stops between primitives, every write and read is checked by value, and the queue
// ends idle. Run under TSan in CI; a stalled round aborts.
#include "completion/asio_completion.h"
#include "completion/native_completion.h"
#include "completion/posix.h"
#include <atomic>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace j = kronuz::journal;

namespace {
void check(bool value, const std::string &what) {
	if (!value) {
		std::cerr << "failed: " << what << '\n';
		std::exit(1);
	}
}

using Kind = j::PrimitiveKind;

// A chain of primitives on one file. Write i puts `bytes(i)` at offset i * size; a Read after
// it reads that range back and must return those bytes.
class Chain final : public j::IOOperation {
  public:
	Chain(j::IO &io, std::shared_ptr<j::File> file, std::vector<Kind> kinds, unsigned id, j::IOLane lane)
		: io_(io), file_(std::move(file)), kinds_(std::move(kinds)), id_(id), lane_(lane) {
		prepare();
	}
	const j::MutationRequest &request() const override { return request_; }
	void submitted() override {
		check(!in_flight_ && !done_, "a primitive is submitted only when idle");
		in_flight_ = true;
		++submitted_count;
	}
	bool complete(j::MutationCompletion result) noexcept override {
		if (!in_flight_ || done_ || result.token != request_.token) {
			++rejected;
			return false;
		}
		in_flight_ = false;
		++completed;
		if (result.error) {
			failed = true;
			done_ = true;
			return true;
		}
		const auto kind = kinds_[step_];
		if (kind == Kind::Write) {
			values_ok = values_ok && result.count == size;
			last_write_ = step_;
		} else if (kind == Kind::Read) {
			values_ok = values_ok && result.count == size && read_ == bytes(last_write_);
		}
		if (++step_ == kinds_.size()) {
			done_ = true;
		} else {
			prepare();
		}
		return true;
	}
	bool done() const noexcept override { return done_; }
	bool in_flight() const noexcept override { return in_flight_; }
	j::IO &io() const noexcept override { return io_; }
	j::IOLane lane() const noexcept override { return lane_; }

	static constexpr std::size_t size = 1024;
	unsigned submitted_count = 0, completed = 0, rejected = 0;
	bool failed = false, values_ok = true;
	std::size_t steps() const noexcept { return step_; }

  private:
	std::string bytes(std::size_t step) const { return std::string(size, static_cast<char>('A' + (id_ * 7 + step) % 26)); }
	void prepare() {
		request_ = {};
		request_.token.operation = id_;
		request_.token.step = step_;
		request_.kind = kinds_[step_];
		request_.file = file_;
		if (request_.kind == Kind::Write) {
			written_ = bytes(step_);
			request_.offset = step_ * size;
			request_.bytes = written_;
		} else if (request_.kind == Kind::Read) {
			read_.assign(size, '\0');
			request_.offset = last_write_ * size;
			request_.destination_bytes = std::span<char>(read_.data(), read_.size());
		}
	}
	j::IO &io_;
	std::shared_ptr<j::File> file_;
	std::vector<Kind> kinds_;
	unsigned id_;
	j::IOLane lane_;
	std::size_t step_ = 0, last_write_ = 0;
	std::string written_, read_;
	j::MutationRequest request_;
	bool in_flight_ = false, done_ = false;
};

struct Result {
	bool finished = false, cancelled = false;
	std::exception_ptr error;
};
} // namespace

int main(int argc, char **argv) {
	const std::filesystem::path state = argc > 1 ? argv[1] : "completion-stress-state";
	const unsigned rounds = argc > 2 ? static_cast<unsigned>(std::atoi(argv[2])) : 200;
	std::filesystem::remove_all(state);
	std::filesystem::create_directories(state);
	std::atomic<unsigned> progress{0};
	std::atomic<bool> over{false};
	// A lost completion leaves its run waiting forever: no round for 60 s aborts the test.
	std::thread watchdog([&] {
		unsigned seen = 0;
		for (int quiet = 0; !over.load(); ++quiet) {
			std::this_thread::sleep_for(std::chrono::milliseconds(100));
			const unsigned now = progress.load();
			if (now != seen) { seen = now, quiet = 0; }
			if (quiet == 600) {
				std::cerr << "failed: round " << now << " stalled 60 s: a completion was lost\n";
				std::_Exit(1);
			}
		}
	});
	try {
		j::PosixIO io(state, j::PosixIOOptions{.flush_mode = j::FlushMode::plain});
		std::mt19937 random(20261202);
		constexpr unsigned count = 6;
		std::vector<std::shared_ptr<j::File>> files;
		for (unsigned i = 0; i < count; ++i) { files.push_back(io.create_exclusive("f" + std::to_string(i))); }
		const Kind kinds[] = {Kind::Write, Kind::Write, Kind::Read, Kind::SyncData, Kind::Write, Kind::Read, Kind::Sync};
		unsigned primitives = 0, cancelled = 0, finished = 0;
		for (unsigned round = 0; round < rounds; ++round) {
			asio::io_context context;
			task::asio_scheduler scheduler{context.get_executor()};
			auto queue = std::make_shared<j::NativeCompletionQueue>();
			auto driver = std::make_shared<j::AsioCompletionDriver<j::NativeCompletionQueue>>(scheduler, queue);
			std::vector<std::shared_ptr<Chain>> ops;
			std::vector<task::cancel_source> sources(count);
			std::vector<Result> results(count);
			for (unsigned i = 0; i < count; ++i) {
				std::vector<Kind> chain{Kind::Write};  // a Read always follows a Write
				for (unsigned n = random() % 6; n > 0; --n) { chain.push_back(kinds[random() % std::size(kinds)]); }
				ops.push_back(std::make_shared<Chain>(io, files[i], chain, round * count + i, i == 0 ? j::IOLane::Turn : j::IOLane::Bulk));
				task::spawn(task::scheduler_ref::of(scheduler), driver->run(ops.back(), sources[i].token()),
							[&result = results[i]](std::exception_ptr error) {
								result.finished = true;
								try {
									if (error) { std::rethrow_exception(error); }
								} catch (const task::cancelled &) {
									result.cancelled = true;
								} catch (...) {
									result.error = std::current_exception();
								}
							});
			}
			std::vector<unsigned> delays(count);
			for (auto &delay : delays) { delay = random() % 800; }
			std::thread requester([&] {
				for (unsigned i = 0; i < count; ++i) {
					std::this_thread::sleep_for(std::chrono::microseconds(delays[i]));
					if (delays[i] % 3 == 0) { sources[i].request(); }
				}
			});
			context.run();
			requester.join();
			context.restart();
			context.run();
			for (unsigned i = 0; i < count; ++i) {
				const auto &op = *ops[i];
				const std::string at = "round " + std::to_string(round) + " op " + std::to_string(i) + ": ";
				check(results[i].finished && !results[i].error, at + "every run ends, done or cancelled");
				check(!op.in_flight(), at + "nothing is left in flight");
				check(op.rejected == 0, at + "no completion is delivered twice or to the wrong primitive");
				check(op.submitted_count == op.completed, at + "every submitted primitive completes once");
				check(!op.failed && op.values_ok, at + "every write and read is right by value");
				check(results[i].cancelled ? !op.done() : op.done(), at + "a cancelled run stops early, others finish");
				primitives += op.completed;
				(results[i].cancelled ? cancelled : finished) += 1;
			}
			check(!queue->busy() && !queue->poll(), "the queue ends idle");
			progress.fetch_add(1);
		}
		std::cout << "completion_stress: " << rounds << " rounds, " << primitives << " primitives each completed once, "
				  << finished << " runs finished, " << cancelled << " cancelled\n";
		check(cancelled > 0 && finished > 0, "the rounds include both outcomes");
	} catch (const std::exception &error) {
		std::cerr << "completion_stress: " << error.what() << '\n';
		over = true;
		watchdog.join();
		return 1;
	}
	over = true;
	watchdog.join();
	std::filesystem::remove_all(state);
	return 0;
}
