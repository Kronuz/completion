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

// The native queue's CompletionPolicy, by value on every platform. Fallback runs every primitive on
// the worker: no kernel submission, accepted or refused (each aio_* or ring submission counts in
// native_submitted or native_rejected). Automatic, the control, submits natively where the
// platform has a backend. RequireNative runs natively there and throws std::system_error where
// it has none (macOS; Linux without io_uring).
#include "completion/native_completion.h"
#include "completion/posix.h"
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>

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

struct Reaped {
	std::size_t count;
	std::exception_ptr error;
};

Reaped round_trip(j::NativeCompletionQueue &queue, j::IO &io, j::MutationRequest request) {
	auto op = std::make_shared<One>(io, std::move(request));
	check(queue.submit(op), "the idle queue takes the primitive");
	for (;;) {
		if (auto completion = queue.poll()) {
			Reaped result{completion->completion.count, completion->completion.error};
			check(completion->operation == op && op->complete(std::move(completion->completion)), "the completion is the primitive's");
			return result;
		}
		std::this_thread::sleep_for(std::chrono::microseconds(100));
	}
}

constexpr std::uint64_t primitives = 4;

// Write, read back, Sync and SyncData on a fresh file: the four kinds a native backend runs.
void run_four(j::NativeCompletionQueue &queue, const std::filesystem::path &state, const std::string &name) {
	j::PosixIO io(state, j::PosixIOOptions{.flush_mode = j::FlushMode::plain});
	std::shared_ptr<j::File> file = io.create_exclusive(name);
	const std::string bytes(4096, 'p');
	j::MutationRequest write;
	write.token.operation = 1;
	write.kind = j::PrimitiveKind::Write;
	write.file = file;
	write.bytes = bytes;
	auto written = round_trip(queue, io, write);
	check(!written.error && written.count == bytes.size(), name + ": the write's count");
	std::string back(bytes.size(), '\0');
	j::MutationRequest read = write;
	read.token.step = 1;
	read.kind = j::PrimitiveKind::Read;
	read.bytes = {};
	read.destination_bytes = std::span<char>(back.data(), back.size());
	auto red = round_trip(queue, io, read);
	check(!red.error && red.count == bytes.size() && back == bytes, name + ": the read returns the write's bytes");
	for (auto kind : {j::PrimitiveKind::Sync, j::PrimitiveKind::SyncData}) {
		j::MutationRequest sync = write;
		sync.token.step = static_cast<std::uint64_t>(kind) + 2;
		sync.kind = kind;
		sync.bytes = {};
		check(!round_trip(queue, io, sync).error, name + ": the sync succeeds");
	}
}

bool ring_opted_out() {
	const char *opt_out = std::getenv("COMPLETION_TEST_NO_IO_URING");
	return opt_out && std::string_view(opt_out) == "1";
}

#if defined(__linux__) || defined(__FreeBSD__)
constexpr bool native_platform = true;
#else
constexpr bool native_platform = false;
#endif
} // namespace

int main(int argc, char **argv) {
	const std::filesystem::path state = argc > 1 ? argv[1] : "policy-state";
	std::filesystem::remove_all(state);
	std::filesystem::create_directories(state);
	try {
		{
			j::NativeCompletionQueue queue(j::CompletionPolicy::Fallback);
			check(!queue.native_available() && queue.setup_error() == 0, "Fallback has no native backend and tried none");
			run_four(queue, state, "fallback");
			const auto stats = queue.stats();
			check(stats.native_submitted == 0 && stats.native_rejected == 0 && stats.native_completed == 0,
				  "Fallback submits nothing to the kernel (native " + std::to_string(stats.native_submitted) + ", rejected " +
					  std::to_string(stats.native_rejected) + ")");
			check(stats.fallback_submitted == primitives && stats.fallback_completed == primitives,
				  "Fallback runs every primitive on the worker (" + std::to_string(stats.fallback_submitted) + ")");
		}
		bool native = false;
		{
			j::NativeCompletionQueue queue(j::CompletionPolicy::Automatic);
			native = queue.native_available();
			check(native || !native_platform || ring_opted_out(),
				  "Automatic finds the native backend (error " + std::to_string(queue.setup_error()) +
					  "); set COMPLETION_TEST_NO_IO_URING=1 on a Linux host without io_uring");
			check(native || queue.setup_error() != 0, "an unavailable backend states its error");
			run_four(queue, state, "automatic");
			const auto stats = queue.stats();
			check(stats.native_submitted == (native ? primitives : 0),
				  "Automatic submits natively exactly where a backend exists (" + std::to_string(stats.native_submitted) + ")");
		}
		std::optional<std::system_error> refused;
		try {
			j::NativeCompletionQueue queue(j::CompletionPolicy::RequireNative);
			check(native && queue.native_available(), "RequireNative constructs only with a native backend");
			run_four(queue, state, "require-native");
			const auto stats = queue.stats();
			check(stats.native_submitted == primitives && stats.fallback_submitted == 0,
				  "RequireNative runs every native kind natively (" + std::to_string(stats.native_submitted) + ")");
		} catch (const std::system_error &error) {
			refused = error;
		}
		check(refused.has_value() == !native, "RequireNative throws exactly where Automatic found no backend");
		if (refused) {
			check(refused->code().category() == std::generic_category() && refused->code().value() != 0,
				  "the refusal is a generic system_error");
#ifdef __APPLE__
			check(refused->code().value() == ENOTSUP, "macOS refuses with ENOTSUP");
#endif
		}
		std::cout << "completion_policy: Fallback ran " << primitives << " primitives on the worker; native backend "
				  << (native ? "present" : "absent") << (refused ? ", RequireNative refused: " + std::string(refused->what()) : std::string()) << '\n';
	} catch (const std::exception &error) {
		std::cerr << "completion_policy: " << error.what() << '\n';
		return 1;
	}
	std::filesystem::remove_all(state);
	return 0;
}
