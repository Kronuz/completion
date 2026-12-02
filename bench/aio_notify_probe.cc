/*
 * Copyright (c) 2026 Germán Méndez Bravo (Kronuz)
 * SPDX-License-Identifier: MIT
 */

// Which notifications a POSIX AIO write can deliver here (docs/PLATFORM_FINDINGS.md, "Completion
// wake"): SIGEV_KEVENT and SIGEV_THREAD at submission, EVFILT_AIO registration on a kqueue, and
// SIGEV_SIGNAL observed through EVFILT_SIGNAL. Prints one line per mechanism; times nothing.
//
// aio_notify_probe FILE
#include <aio.h>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/event.h>
#include <unistd.h>

namespace {
char buffer[4096];
const char *outcome(int result) { return result == 0 ? "accepted" : std::strerror(errno); }

aiocb control(int fd) {
	aiocb cb{};
	cb.aio_fildes = fd;
	cb.aio_buf = buffer;
	cb.aio_nbytes = sizeof buffer;
	return cb;
}
// Submits a write notified by `notify` and reports whether the kqueue saw its completion.
void submit(int fd, int kq, int notify, const char *name) {
	aiocb cb = control(fd);
	cb.aio_sigevent.sigev_notify = notify;
#ifdef __FreeBSD__
	cb.aio_sigevent.sigev_notify_kqueue = kq;
#else
	cb.aio_sigevent.sigev_signo = kq;  // where FreeBSD's sigev_notify_kqueue sits
#endif
	cb.aio_sigevent.sigev_value.sival_ptr = &cb;
	const int result = ::aio_write(&cb);
	std::printf("%-13s aio_write: %s", name, outcome(result));
	if (result == 0) {
		const aiocb *list[1] = {&cb};
		::aio_suspend(list, 1, nullptr);
		const auto count = ::aio_return(&cb);
		struct kevent event{};
		timespec wait{0, 50'000'000};
		const int seen = ::kevent(kq, nullptr, 0, &event, 1, &wait);
		std::printf(", wrote %zd, kqueue %s", count, seen > 0 ? "notified" : "silent");
	}
	std::printf("\n");
}
} // namespace

int main(int argc, char **argv) {
	if (argc < 2) {
		std::fprintf(stderr, "usage: aio_notify_probe FILE\n");
		return 2;
	}
	const int fd = ::open(argv[1], O_RDWR | O_CREAT | O_TRUNC, 0600);
	const int kq = ::kqueue();
	if (fd < 0 || kq < 0) {
		std::perror("open");
		return 1;
	}
#ifdef SIGEV_KEVENT
	submit(fd, kq, SIGEV_KEVENT, "SIGEV_KEVENT");
#else
	std::printf("%-13s aio_write: not declared by this SDK\n", "SIGEV_KEVENT");
#endif
	submit(fd, kq, SIGEV_THREAD, "SIGEV_THREAD");
	submit(fd, kq, SIGEV_NONE, "SIGEV_NONE");
	aiocb cb = control(fd);
	struct kevent change{}, out{};
	EV_SET(&change, reinterpret_cast<uintptr_t>(&cb), EVFILT_AIO, EV_ADD | EV_RECEIPT, 0, 0, nullptr);
	timespec now{};
	const int n = ::kevent(kq, &change, 1, &out, 1, &now);
	std::printf("%-13s EV_ADD: %s\n", "EVFILT_AIO",
				n > 0 && (out.flags & EV_ERROR) && out.data ? std::strerror(static_cast<int>(out.data)) : "accepted");
	// SIGEV_SIGNAL reaches a kqueue only through a process-wide signal disposition (here SIG_IGN).
	std::signal(SIGUSR1, SIG_IGN);
	EV_SET(&change, SIGUSR1, EVFILT_SIGNAL, EV_ADD, 0, 0, nullptr);
	::kevent(kq, &change, 1, nullptr, 0, nullptr);
	cb = control(fd);
	cb.aio_sigevent.sigev_notify = SIGEV_SIGNAL;
	cb.aio_sigevent.sigev_signo = SIGUSR1;
	const int result = ::aio_write(&cb);
	timespec second{1, 0};
	const int seen = result == 0 ? ::kevent(kq, nullptr, 0, &out, 1, &second) : 0;
	std::printf("%-13s aio_write: %s, kqueue %s (EVFILT_SIGNAL, the signal ignored process-wide)\n", "SIGEV_SIGNAL",
				outcome(result), seen > 0 && out.filter == EVFILT_SIGNAL ? "notified" : "silent");
	if (result == 0) {
		const aiocb *list[1] = {&cb};
		::aio_suspend(list, 1, nullptr);
		::aio_return(&cb);
	}
	::close(kq);
	::close(fd);
	::unlink(argv[1]);
	return 0;
}
