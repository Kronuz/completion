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

// Every finished primitive of a PosixIO file wakes the queue's notification descriptor, with no
// timer: a loop that waits only on the descriptor reaps each one. Writes and reads (each platform's
// native kinds), then syncs; each wait is bounded, each result checked by value, and the first
// poll() after the wake returns it.
#include "completion/native_completion.h"
#include "completion/posix.h"
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <memory>
#include <poll.h>
#include <string>
#include <vector>

namespace j = kronuz::journal;

namespace {
void check(bool value, const std::string &what) {
	if (!value) {
		std::cerr << "failed: " << what << '\n';
		std::exit(1);
	}
}

class One final : public j::IOOperation {
  public:
	One(j::IO &io, j::MutationRequest request) : io_(io), request_(std::move(request)) {}
	const j::MutationRequest &request() const override { return request_; }
	void submitted() override { in_flight_ = true; }
	bool complete(j::MutationCompletion result) noexcept override {
		if (!in_flight_ || done_ || result.token != request_.token) { return false; }
		in_flight_ = false;
		done_ = true;
		return true;
	}
	bool done() const noexcept override { return done_; }
	bool in_flight() const noexcept override { return in_flight_; }
	j::IO &io() const noexcept override { return io_; }

  private:
	j::IO &io_;
	j::MutationRequest request_;
	bool in_flight_ = false, done_ = false;
};

using Clock = std::chrono::steady_clock;
struct Reaped {
	std::size_t count;
	std::exception_ptr error;
};
constexpr int bound_ms = 2000; // far above any write here; a missing wake waits for it

// Submits `request`, waits on the descriptor alone, and returns the completion the first poll() gives.
Reaped round_trip(j::NativeCompletionQueue &queue, j::IO &io, j::MutationRequest request, double &waited_ms) {
	auto op = std::make_shared<One>(io, std::move(request));
	check(queue.submit(op), "the idle queue takes the primitive");
	pollfd descriptor{queue.notification_descriptor(), POLLIN, 0};
	const auto start = Clock::now();
	const int ready = ::poll(&descriptor, 1, bound_ms);
	waited_ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
	check(ready == 1 && (descriptor.revents & POLLIN), "the finished primitive wakes the descriptor within " +
															std::to_string(bound_ms) + " ms (waited " +
															std::to_string(waited_ms) + " ms)");
	auto completion = queue.poll();
	check(completion.has_value(), "the first poll() after the wake reaps it");
	Reaped result{completion->completion.count, completion->completion.error};
	check(completion->operation == op && op->complete(std::move(completion->completion)) && op->done(),
		  "the completion belongs to the primitive and is delivered once");
	check(!queue.busy() && !queue.poll(), "nothing else is pending");
	return result;
}
} // namespace

int main(int argc, char **argv) {
	const std::filesystem::path state = argc > 1 ? argv[1] : "queue-wake-state";
	std::filesystem::remove_all(state);
	std::filesystem::create_directories(state);
	try {
		j::PosixIO io(state, j::PosixIOOptions{.flush_mode = j::FlushMode::plain});
		std::shared_ptr<j::File> file = io.create_exclusive("wake");
		j::NativeCompletionQueue queue;
		constexpr int rounds = 100;
		std::vector<double> waits;
		for (int i = 0; i < rounds; ++i) {
			const std::string bytes(512, static_cast<char>('a' + i % 26));
			double waited = 0;
			j::MutationRequest write;
			write.token.operation = 1;
			write.token.step = static_cast<std::uint64_t>(2 * i);
			write.kind = j::PrimitiveKind::Write;
			write.file = file;
			write.offset = static_cast<std::uint64_t>(i) * bytes.size();
			write.bytes = bytes;
			auto written = round_trip(queue, io, write, waited);
			check(!written.error && written.count == bytes.size(), "the write's count");
			waits.push_back(waited);

			std::string back(bytes.size(), '\0');
			j::MutationRequest read = write;
			read.token.step += 1;
			read.kind = j::PrimitiveKind::Read;
			read.bytes = {};
			read.destination_bytes = std::span<char>(back.data(), back.size());
			auto red = round_trip(queue, io, read, waited);
			check(!red.error && red.count == bytes.size() && back == bytes, "the read returns the write's bytes");
			waits.push_back(waited);

			if (i % 10 == 0) {
				j::MutationRequest sync = write;
				sync.token.step = static_cast<std::uint64_t>(10000 + i);
				sync.kind = i % 20 ? j::PrimitiveKind::SyncData : j::PrimitiveKind::Sync;
				sync.bytes = {};
				auto synced = round_trip(queue, io, sync, waited);
				check(!synced.error, "the sync succeeds");
			}
		}
		std::sort(waits.begin(), waits.end());
		const auto stats = queue.stats();
		std::cout << "queue_wake: " << waits.size() << " writes and reads woke the descriptor, wait p50 "
				  << waits[waits.size() / 2] << " ms max " << waits.back() << " ms; native " << stats.native_submitted
				  << " fallback " << stats.fallback_submitted << '\n';
	} catch (const std::exception &error) {
		std::cerr << "queue_wake: " << error.what() << '\n';
		return 1;
	}
	std::filesystem::remove_all(state);
	return 0;
}
