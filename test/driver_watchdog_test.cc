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

// The Asio driver's watchdog: with every wake lost (the driver watches a descriptor that never
// becomes readable), each primitive is still reaped by the 1 ms deadline, its result checked by
// value, within a bound.
#include "completion/asio_completion.h"
#include "completion/native_completion.h"
#include "completion/posix.h"
#include <atomic>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <unistd.h>

namespace j = kronuz::journal;

namespace {
void check(bool value, const std::string &what) {
	if (!value) {
		std::cerr << "failed: " << what << '\n';
		std::exit(1);
	}
}

// The native queue behind a descriptor nothing writes: every wake is lost.
class LostWakeQueue {
  public:
	LostWakeQueue() { check(::pipe(silent_) == 0, "pipe"); }
	~LostWakeQueue() {
		::close(silent_[0]);
		::close(silent_[1]);
	}
	int notification_descriptor() const noexcept { return silent_[0]; }
	bool busy() const noexcept { return queue_.busy(); }
	bool submit(const std::shared_ptr<j::IOOperation> &operation) { return queue_.submit(operation); }
	std::optional<j::OwnedCompletion> poll() {
		++polls;
		return queue_.poll();
	}
	unsigned polls = 0;

  private:
	j::NativeCompletionQueue queue_;
	int silent_[2]{-1, -1};
};

class Write final : public j::IOOperation {
  public:
	Write(j::IO &io, std::shared_ptr<j::File> file, std::string bytes, std::uint64_t offset)
		: io_(io), bytes_(std::move(bytes)) {
		request_.token.operation = 1;
		request_.kind = j::PrimitiveKind::Write;
		request_.file = std::move(file);
		request_.offset = offset;
		request_.bytes = bytes_;
	}
	const j::MutationRequest &request() const override { return request_; }
	void submitted() override { in_flight_ = true; }
	bool complete(j::MutationCompletion result) noexcept override {
		if (!in_flight_ || done_ || result.token != request_.token) { return false; }
		in_flight_ = false;
		done_ = true;
		count = result.error ? 0 : result.count;
		return true;
	}
	bool done() const noexcept override { return done_; }
	bool in_flight() const noexcept override { return in_flight_; }
	j::IO &io() const noexcept override { return io_; }
	std::size_t count = 0;

  private:
	j::IO &io_;
	std::string bytes_;
	j::MutationRequest request_;
	bool in_flight_ = false, done_ = false;
};

using Clock = std::chrono::steady_clock;
constexpr int writes = 20;

// Runs `writes` writes through a driver over `Queue`; returns the slowest write's milliseconds.
template <class Queue>
double run(j::PosixIO &io, std::shared_ptr<j::File> file, std::shared_ptr<Queue> queue) {
	asio::io_context context;
	task::asio_scheduler scheduler{context.get_executor()};
	auto driver = std::make_shared<j::AsioCompletionDriver<Queue>>(scheduler, queue);
	double slowest = 0;
	bool finished = false;
	std::exception_ptr failure;
	auto body = [&]() -> task::task<void> {
		for (int i = 0; i < writes; ++i) {
			const std::string bytes(256, static_cast<char>('a' + i));
			auto op = std::make_shared<Write>(io, file, bytes, static_cast<std::uint64_t>(i) * bytes.size());
			const auto start = Clock::now();
			co_await driver->run(op);
			slowest = std::max(slowest, std::chrono::duration<double, std::milli>(Clock::now() - start).count());
			check(op->done() && op->count == bytes.size(), "each write completes with its count");
			std::string back(bytes.size(), '\0');
			check(file->read_at(static_cast<std::uint64_t>(i) * bytes.size(), std::span<char>(back.data(), back.size())) == bytes.size() &&
					  back == bytes,
				  "each write's bytes are in the file");
		}
	};
	task::spawn(task::scheduler_ref::of(scheduler), body(), [&](std::exception_ptr error) {
		failure = error;
		finished = true;
	});
	context.run();
	if (failure) { std::rethrow_exception(failure); }
	check(finished && !queue->busy(), "the run ends with the queue idle");
	return slowest;
}
} // namespace

int main(int argc, char **argv) {
	const std::filesystem::path state = argc > 1 ? argv[1] : "driver-watchdog-state";
	std::filesystem::remove_all(state);
	std::filesystem::create_directories(state);
	std::atomic<bool> over{false};
	std::thread stall([&] {  // a watchdog that never fires leaves the run waiting forever
		for (int i = 0; i < 300 && !over.load(); ++i) { std::this_thread::sleep_for(std::chrono::milliseconds(100)); }
		if (!over.load()) {
			std::cerr << "failed: the driver stalled 30 s: no watchdog reaped a lost wake\n";
			std::_Exit(1);
		}
	});
	try {
		j::PosixIO io(state, j::PosixIOOptions{.flush_mode = j::FlushMode::plain});
		std::shared_ptr<j::File> file = io.create_exclusive("w");
		auto lost = std::make_shared<LostWakeQueue>();
		const double slowest = run(io, file, lost);
		// Each write is reaped by a poll: the one after submit, or one after a deadline.
		check(lost->polls >= writes, "every write is reaped by a poll");
		// The 1 ms deadline reaps at 1.8-2.5 ms (one wheel tick plus the loop's wake); 100 ms
		// leaves room for a loaded or sanitized host and still fails a watchdog slower than that.
		check(slowest < 100, "a lost wake costs about the watchdog's period, not a stall");
		std::cout << "driver_watchdog: " << writes << " writes with every wake lost, " << lost->polls
				  << " polls, slowest " << slowest << " ms\n";
	} catch (const std::exception &error) {
		std::cerr << "driver_watchdog: " << error.what() << '\n';
		over = true;
		stall.join();
		return 1;
	}
	over = true;
	stall.join();
	std::filesystem::remove_all(state);
	return 0;
}
