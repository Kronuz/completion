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
// value, within a bound. Each write is held in the file until the driver has polled once for it,
// so only the watchdog's poll can reap it; the bound is the time from the file call's end to the
// reap, which the host's file-call latency does not enter.
#include "completion/asio_completion.h"
#include "completion/native_completion.h"
#include "completion/posix.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <memory>
#include <span>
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
		auto result = queue_.poll();  // counted after it returns: the held write starts after an empty poll
		polls.fetch_add(1, std::memory_order_acq_rel);
		return result;
	}
	std::atomic<unsigned> polls{0};

  private:
	j::NativeCompletionQueue queue_;
	int silent_[2]{-1, -1};
};

using Clock = std::chrono::steady_clock;

// Holds each write_at until the driver has polled past `baseline` (its poll right after submit),
// then stamps the end of the file call.
class HeldFile final : public j::File {
  public:
	HeldFile(std::shared_ptr<j::File> file, const std::atomic<unsigned> &polls) : file_(std::move(file)), polls_(polls) {}
	std::uint64_t size() override { return file_->size(); }
	std::size_t read_at(std::uint64_t offset, std::span<char> bytes) override { return file_->read_at(offset, bytes); }
	std::size_t write_at(std::uint64_t offset, std::string_view bytes) override {
		const auto give_up = Clock::now() + std::chrono::seconds(10);
		while (polls_.load(std::memory_order_acquire) <= baseline.load(std::memory_order_acquire)) {
			if (Clock::now() > give_up) { break; }
			std::this_thread::sleep_for(std::chrono::microseconds(50));
		}
		const auto count = file_->write_at(offset, bytes);
		io_end = Clock::now();
		return count;
	}
	void truncate(std::uint64_t size) override { file_->truncate(size); }
	void sync() override { file_->sync(); }
	void sync_data() override { file_->sync_data(); }
	std::atomic<unsigned> baseline{0};
	Clock::time_point io_end;

  private:
	std::shared_ptr<j::File> file_;
	const std::atomic<unsigned> &polls_;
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
		reaped_at = Clock::now();
		in_flight_ = false;
		done_ = true;
		count = result.error ? 0 : result.count;
		return true;
	}
	bool done() const noexcept override { return done_; }
	bool in_flight() const noexcept override { return in_flight_; }
	j::IO &io() const noexcept override { return io_; }
	std::size_t count = 0;
	Clock::time_point reaped_at;

  private:
	j::IO &io_;
	std::string bytes_;
	j::MutationRequest request_;
	bool in_flight_ = false, done_ = false;
};

constexpr int writes = 20;

struct Slowest {
	double write_ms = 0; // submit to resume, the file call included: reported, not bounded
	double reap_ms = 0;  // the file call's end to the reap: the watchdog's latency
};

// Runs `writes` held writes through a driver over `Queue`.
Slowest run(j::PosixIO &io, std::shared_ptr<HeldFile> file, std::shared_ptr<LostWakeQueue> queue) {
	asio::io_context context;
	task::asio_scheduler scheduler{context.get_executor()};
	auto driver = std::make_shared<j::AsioCompletionDriver<LostWakeQueue>>(scheduler, queue);
	Slowest slowest;
	bool finished = false;
	std::exception_ptr failure;
	auto body = [&]() -> task::task<void> {
		for (int i = 0; i < writes; ++i) {
			const std::string bytes(256, static_cast<char>('a' + i));
			auto op = std::make_shared<Write>(io, file, bytes, static_cast<std::uint64_t>(i) * bytes.size());
			file->baseline.store(queue->polls.load(std::memory_order_acquire), std::memory_order_release);
			const auto start = Clock::now();
			co_await driver->run(op);
			const auto end = Clock::now();
			slowest.write_ms = std::max(slowest.write_ms, std::chrono::duration<double, std::milli>(end - start).count());
			slowest.reap_ms = std::max(slowest.reap_ms,
									   std::chrono::duration<double, std::milli>(op->reaped_at - file->io_end).count());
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
		auto lost = std::make_shared<LostWakeQueue>();
		auto file = std::make_shared<HeldFile>(io.create_exclusive("w"), lost->polls);
		const Slowest slowest = run(io, file, lost);
		const unsigned polls = lost->polls.load();
		std::cout << "driver_watchdog: " << writes << " writes with every wake lost, " << polls << " polls, slowest write "
				  << slowest.write_ms << " ms, slowest file-call-end to reap " << slowest.reap_ms << " ms\n";
		// Each write is held past the driver's poll after submit, so only a deadline poll reaps it.
		check(polls >= 2 * writes, "every write is reaped by a watchdog poll, after the one at submit");
		// The 1 ms deadline reaps 1.8-2.5 ms after the file call on a quiet host (one wheel tick plus the
		// loop's wake; at most 6.4 ms over 300 loaded runs); 100 ms leaves room and fails a 250 ms watchdog.
		check(slowest.reap_ms < 100, "a lost wake costs about the watchdog's period, not a stall");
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
