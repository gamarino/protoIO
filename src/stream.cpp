// protoIO - shared input and output for the protoCore runtimes.
// Copyright (c) 2026 Gustavo Marino <gamarino@gmail.com>. MIT licensed.
//
// Buffered streams over descriptors. Moved from protoST's
// src/primitives/io_prims.cpp together with the review hardening of
// 2026-09-29: per-descriptor read/write/TLS locks, a state that owns its
// descriptor, and writes that never raise SIGPIPE.
#include "protoio/stream.h"

#include "internal.h"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <unordered_map>

#include <algorithm>
#include <chrono>
#include <climits>
#include <optional>

#ifdef _WIN32
#include <io.h>
#else
#include <fcntl.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <openssl/err.h>
#include <openssl/ssl.h>

namespace protoio {

// ------------------------------------------------------------------ SIGPIPE
//
// A write to a pipe or socket whose reader is gone raises SIGPIPE, which kills
// the process. The program's own standard output keeps that behaviour (a
// filter piped into `head` should stop, as every Unix filter does); every
// other write -- a child's input, a file that is a FIFO, a TLS socket, which
// OpenSSL writes with write(2) -- blocks the signal on the writing thread
// instead, so the write answers EPIPE and becomes a catchable error.
//
// Windows has no SIGPIPE: such a write fails with an error by itself.

#ifdef _WIN32
SigpipeGuard::SigpipeGuard() = default;
SigpipeGuard::~SigpipeGuard() = default;
#else
SigpipeGuard::SigpipeGuard() {
    sigset_t block, pending;
    sigemptyset(&block);
    sigaddset(&block, SIGPIPE);
    sigpending(&pending);
    wasPending_ = sigismember(&pending, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &block, &old_);
}

SigpipeGuard::~SigpipeGuard() {
    if (!wasPending_) {
        // Consume a SIGPIPE this thread raised while it was blocked.
        sigset_t pending, only;
        sigpending(&pending);
        if (sigismember(&pending, SIGPIPE)) {
            sigemptyset(&only);
            sigaddset(&only, SIGPIPE);
#if defined(__APPLE__)
            // No sigtimedwait on macOS; the signal is pending, so sigwait
            // returns at once.
            int sig = 0;
            sigwait(&only, &sig);
#else
            const timespec zero{0, 0};
            while (sigtimedwait(&only, nullptr, &zero) < 0 && errno == EINTR) {}
#endif
        }
    }
    pthread_sigmask(SIG_SETMASK, &old_, nullptr);
}
#endif

namespace detail {

// --------------------------------------------------------------- registry

namespace {
std::mutex g_fdMutex;
std::unordered_map<int, std::shared_ptr<FdState>> g_fds;
} // namespace

FdState::~FdState() {
    if (SSL* s = ssl.load()) SSL_free(s);
#ifdef _WIN32
    if (closed.load()) win::closeDescriptor(fd);
#else
    if (closed.load()) ::close(fd);
#endif
}

std::shared_ptr<FdState> fdState(int fd) {
    std::lock_guard<std::mutex> lock(g_fdMutex);
    auto& p = g_fds[fd];
    if (!p) {
#ifdef _WIN32
        p = std::make_shared<FdState>(fd, win::socketOf(fd) != INVALID_SOCKET);
#else
        struct stat st{};
        p = std::make_shared<FdState>(fd, ::fstat(fd, &st) == 0 && S_ISSOCK(st.st_mode));
#endif
    }
    return p;
}

// ------------------------------------------------------------------- waits

namespace {

// What is left of a timeout in milliseconds (-1: no limit).
class Remaining {
public:
    explicit Remaining(int timeoutMs)
        : unlimited_(timeoutMs < 0),
          end_(std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs < 0 ? 0 : timeoutMs)) {}
    int ms() const {
        if (unlimited_) return -1;
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(end_ - std::chrono::steady_clock::now());
        return static_cast<int>(std::clamp<long long>(left.count(), 0, INT_MAX));
    }

private:
    bool unlimited_;
    std::chrono::steady_clock::time_point end_;
};

} // namespace

#ifdef PROTOIO_WAKERS
// A thread's wake-up channel (see PROTOIO_WAKERS in internal.h). It lives as
// long as its thread; a thread registers it with a descriptor only for the
// length of one wait, and close signals it under the same lock, so close
// never signals a Waker that is gone.
struct Waker {
#ifdef _WIN32
    SOCKET s = INVALID_SOCKET;
    sockaddr_in addr{};

    Waker() {
        try {
            win::initWinsock();
        } catch (const Error&) {
            return;
        }
        s = ::WSASocketW(AF_INET, SOCK_DGRAM, IPPROTO_UDP, nullptr, 0, WSA_FLAG_NO_HANDLE_INHERIT);
        if (s == INVALID_SOCKET) return;
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        int len = sizeof addr;
        if (::bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0 ||
            ::getsockname(s, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
            ::closesocket(s);
            s = INVALID_SOCKET;
            return;
        }
        win::setNonBlocking(s, true);
    }
    ~Waker() {
        if (s != INVALID_SOCKET) ::closesocket(s);
    }
    bool ok() const { return s != INVALID_SOCKET; }
    void wake() { ::sendto(s, "w", 1, 0, reinterpret_cast<const sockaddr*>(&addr), sizeof addr); }
    void drain() {
        char b[16];
        while (::recv(s, b, sizeof b, 0) > 0) {}
    }
    // Waits for `events` on `fd` or for a wake-up: > 0 when `fd` is ready
    // (or failed), 0 on timeout, -1 when only the Waker was signalled.
    int poll(SOCKET fd, short events, int timeoutMs) {
        WSAPOLLFD p[2] = {{fd, events, 0}, {s, POLLIN, 0}};
        const int r = ::WSAPoll(p, 2, timeoutMs);
        if (r <= 0) return r < 0 ? 1 : 0;  // an error: the call that follows reports it
        return p[0].revents ? 1 : -1;
    }
#else
    int r = -1, w = -1;

    Waker() {
        int fds[2];
        if (newPipe(fds) != 0) return;
        r = fds[0];
        w = fds[1];
        ::fcntl(r, F_SETFL, ::fcntl(r, F_GETFL) | O_NONBLOCK);
        ::fcntl(w, F_SETFL, ::fcntl(w, F_GETFL) | O_NONBLOCK);
    }
    ~Waker() {
        if (r >= 0) ::close(r);
        if (w >= 0) ::close(w);
    }
    bool ok() const { return r >= 0; }
    void wake() { (void)!::write(w, "w", 1); }  // a full pipe already wakes the waiter
    void drain() {
        char b[64];
        while (::read(r, b, sizeof b) > 0) {}
    }
    int poll(int fd, short events, int timeoutMs) {
        pollfd p[2] = {{fd, events, 0}, {r, POLLIN, 0}};
        int n;
        while ((n = ::poll(p, 2, timeoutMs)) < 0 && errno == EINTR) {}
        if (n <= 0) return n < 0 ? 1 : 0;
        return p[0].revents ? 1 : -1;
    }
#endif
    Waker(const Waker&) = delete;
    Waker& operator=(const Waker&) = delete;
};

namespace {

Waker* threadWaker() {
    thread_local Waker waker;
    return waker.ok() ? &waker : nullptr;
}

// Registers the calling thread's Waker with a descriptor for one wait.
class WaitRegistration {
public:
    WaitRegistration(FdState& st, Waker* w) : st_(st), w_(w) {
        std::lock_guard<std::mutex> lock(st_.waitersMutex);
        st_.waiters.push_back(w_);
    }
    ~WaitRegistration() {
        std::lock_guard<std::mutex> lock(st_.waitersMutex);
        auto it = std::find(st_.waiters.begin(), st_.waiters.end(), w_);
        if (it != st_.waiters.end()) st_.waiters.erase(it);
    }
    WaitRegistration(const WaitRegistration&) = delete;
    WaitRegistration& operator=(const WaitRegistration&) = delete;

private:
    FdState& st_;
    Waker* w_;
};

// Waits on `fd` and on the thread's Waker. Without a Waker (its socket or
// pipe could not be created) the wait goes in 50 ms slices and checks
// `closed` between them.
template <typename Native, typename SlicePoll>
bool waitWaking(FdState& st, Native fd, short events, int timeoutMs, SlicePoll slicePoll) {
    const Remaining left(timeoutMs);
    Waker* w = threadWaker();
    if (!w) {
        constexpr int kSliceMs = 50;
        for (;;) {
            if (st.closed.load()) return true;
            const int ms = left.ms();
            if (ms == 0) return false;
            if (slicePoll(fd, events, ms < 0 ? kSliceMs : std::min(ms, kSliceMs))) return true;
        }
    }
    WaitRegistration registration(st, w);
    for (;;) {
        // Checked after registering: a close that came first is seen here, a
        // later one signals the Waker.
        if (st.closed.load()) return true;
        const int r = w->poll(fd, events, left.ms());
        if (r > 0) return true;
        if (r == 0) return false;
        w->drain();
    }
}

} // namespace

void wakeWaiters(FdState& st) {
    std::lock_guard<std::mutex> lock(st.waitersMutex);
    for (Waker* w : st.waiters) w->wake();
}
#else
void wakeWaiters(FdState&) {}  // shutdown wakes every waiter
#endif

#ifdef _WIN32
bool waitReady(FdState& st, short events, int timeoutMs) {
    const SOCKET s = win::socketOf(st.fd);
    if (s == INVALID_SOCKET) return true;  // not a socket: rawRead waits in the read
    return waitWaking(st, s, events, timeoutMs, [](SOCKET fd, short ev, int ms) {
        WSAPOLLFD p{fd, ev, 0};
        return ::WSAPoll(&p, 1, ms) != 0;
    });
}
#else
bool waitReady(FdState& st, short events, int timeoutMs) {
#if defined(__APPLE__)
    // On Linux, close's shutdown wakes a thread polling any socket. On macOS it
    // wakes none on a listening or a UDP socket (shutdown answers ENOTCONN).
    if (st.isSocket) {
        return waitWaking(st, st.fd, events, timeoutMs, [](int fd, short ev, int ms) {
            pollfd p{fd, ev, 0};
            const int r = ::poll(&p, 1, ms);
            return r != 0 && !(r < 0 && errno == EINTR);
        });
    }
#endif
    pollfd p{st.fd, events, 0};
    const Remaining left(timeoutMs);
    for (;;) {
        const int r = ::poll(&p, 1, left.ms());
        if (r < 0 && errno == EINTR) continue;
        return r != 0;
    }
}
#endif

namespace {

// sslCall's loop. Each wait OpenSSL asks for is bounded by what is left of
// `deadline`, or, without one, by the descriptor's timeout.
int sslCallWithin(FdState& st, int (*op)(SSL*, void*), void* arg, const Remaining* deadline) {
    for (;;) {
        SSL* ssl = st.ssl.load();
        if (!ssl || st.closed.load()) { errno = EBADF; return -1; }
        int r, e;
        int savedErrno;
        {
            std::lock_guard<std::mutex> lock(st.sslMutex);
            ERR_clear_error();
            errno = 0;
#ifdef _WIN32
            ::WSASetLastError(0);
#endif
            r = op(ssl, arg);
            savedErrno = errno;
#ifdef _WIN32
            // OpenSSL's socket BIO reports Winsock errors, not errno.
            if (savedErrno == 0) savedErrno = win::errnoOfWsa(::WSAGetLastError());
#endif
            e = r > 0 ? SSL_ERROR_NONE : SSL_get_error(ssl, r);
        }
        if (r > 0) return r;
        if (e == SSL_ERROR_ZERO_RETURN) return 0;
        if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) {
            // Past a deadline no wait is left, not even a zero one; a plain
            // timeout of 0 still polls once, as it always did.
            const int ms = deadline ? deadline->ms() : st.timeoutMs.load();
            if ((deadline && ms == 0) || !waitReady(st, e == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT, ms)) {
                errno = ETIMEDOUT;
                return -1;
            }
            continue;
        }
        if (e == SSL_ERROR_SYSCALL && r == 0) return 0;  // peer closed without close_notify
        errno = (e == SSL_ERROR_SYSCALL && savedErrno != 0) ? savedErrno : EIO;
        return -1;
    }
}

} // namespace

int sslCall(FdState& st, int (*op)(SSL*, void*), void* arg) {
    return sslCallWithin(st, op, arg, nullptr);
}

// ------------------------------------------------------------ read / write

namespace {

// Reads up to `n` bytes into `out`; answers the count, 0 at the end of the
// stream, -1 with errno set. The caller holds readMutex.
ssize_t rawRead(FdState& st, char* out, std::size_t n) {
    if (st.ssl.load()) {
        struct Buf { char* p; int n; } b{out, static_cast<int>(n)};
        return sslCall(st, [](SSL* s, void* a) {
            auto* b = static_cast<Buf*>(a);
            return SSL_read(s, b->p, b->n);
        }, &b);
    }
#ifdef _WIN32
    if (!st.isSocket) return win::readDescriptor(st.fd, out, n, st.timeoutMs.load());
    if (!waitReady(st, POLLIN, st.timeoutMs.load())) { errno = ETIMEDOUT; return -1; }
    if (st.closed.load()) return 0;  // closed meanwhile: the end, as a shut-down socket answers on POSIX
    const int want = static_cast<int>(std::min<std::size_t>(n, INT_MAX));
    const int r = ::recv(win::socketOf(st.fd), out, want, 0);
    if (r == SOCKET_ERROR) {
        const int e = ::WSAGetLastError();
        if (e == WSAESHUTDOWN) return 0;
        errno = win::errnoOfWsa(e);
        return -1;
    }
    return r;
#else
    if (!waitReady(st, POLLIN, st.timeoutMs.load())) { errno = ETIMEDOUT; return -1; }
    for (;;) {
        const ssize_t r = ::read(st.fd, out, n);
        if (r < 0 && errno == EINTR) continue;
        return r;
    }
#endif
}

[[noreturn]] void lineTooLong(std::size_t max) {
    throw Error(Error::Kind::LineTooLong, "a line longer than " + std::to_string(max) + " bytes");
}

} // namespace

namespace {

// What a failed write reports: the operation and how far it got.
std::string writeWhat(const char* what, std::size_t done, std::size_t size) {
    return std::string(what) + " (" + std::to_string(done) + " of " + std::to_string(size) + " bytes written)";
}

#ifdef _WIN32
// While alive, keeps a blocking TCP socket non-blocking, so a send takes only
// what fits and the wait for room is the bounded WSAPoll. Only a stream
// socket without TLS is switched: those are always blocking (tcpConnect,
// tcpAccept), so switching back is exact. A UDP socket is non-blocking for
// good and a TLS socket is handled by OpenSSL; neither is touched.
class NonBlockingSend {
public:
    explicit NonBlockingSend(SOCKET s) {
        int type = 0;
        int len = static_cast<int>(sizeof type);
        if (::getsockopt(s, SOL_SOCKET, SO_TYPE, reinterpret_cast<char*>(&type), &len) == 0 && type == SOCK_STREAM) {
            win::setNonBlocking(s, true);
            s_ = s;
        }
    }
    ~NonBlockingSend() {
        if (s_ != INVALID_SOCKET) win::setNonBlocking(s_, false);
    }
    NonBlockingSend(const NonBlockingSend&) = delete;
    NonBlockingSend& operator=(const NonBlockingSend&) = delete;

private:
    SOCKET s_ = INVALID_SOCKET;
};
#else
// While alive, keeps a socket non-blocking (O_NONBLOCK), where send(2) does
// not honour MSG_DONTWAIT (detail::kSendHonoursDontWait). A socket that was
// non-blocking already is left as it was. A concurrent reader is unaffected:
// it reads only after poll(2) reported input.
class NonBlockingSend {
public:
    explicit NonBlockingSend(int fd) : fd_(fd) {
        const int flags = ::fcntl(fd, F_GETFL);
        if (flags >= 0 && !(flags & O_NONBLOCK) && ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0) restore_ = true;
    }
    ~NonBlockingSend() {
        if (restore_) ::fcntl(fd_, F_SETFL, ::fcntl(fd_, F_GETFL) & ~O_NONBLOCK);
    }
    NonBlockingSend(const NonBlockingSend&) = delete;
    NonBlockingSend& operator=(const NonBlockingSend&) = delete;

private:
    int fd_;
    bool restore_ = false;
};
#endif

} // namespace

// The timeout bounds the whole write, not each wait: a deadline is taken once
// and every wait for room gets what is left of it. A socket never blocks in
// the kernel's send (MSG_DONTWAIT; on macOS and Windows the socket is
// non-blocking for the call), and a pipe or terminal with a timeout is written at most
// PIPE_BUF bytes at a time, each only once poll(2) reports room, so a write
// never blocks for longer than the deadline. When the deadline passes with
// data left, ConnectionTimedOut (FileSystem with ETIMEDOUT on a pipe) is
// thrown with Error::bytesWritten set; every other failure sets it too.
void rawWrite(FdState& st, const char* data, std::size_t size) {
    SigpipeGuard noSigpipe;
    const Remaining left(st.timeoutMs.load());
    std::size_t done = 0;
    try {
        if (st.ssl.load()) {
            if (st.tlsWriteFailed)
                throw Error(Error::Kind::Network,
                            "TLS write: an earlier write on this session failed or timed out part-way, so the "
                            "session cannot be written any more");
            // One record (16 KiB of data) per SSL_write, so the count of bytes
            // written moves record by record.
            constexpr std::size_t kRecord = 16384;
            while (done < size) {
                struct Buf { const char* p; int n; } b{data + done, static_cast<int>(std::min(size - done, kRecord))};
                const int r = sslCallWithin(st, [](SSL* s, void* a) {
                    auto* b = static_cast<Buf*>(a);
                    return SSL_write(s, b->p, b->n);
                }, &b, &left);
                if (r <= 0) {
                    // OpenSSL holds a record it must finish with these same
                    // bytes; the session cannot take other data after it.
                    st.tlsWriteFailed = true;
                    netError(r == 0 ? EPIPE : errno, writeWhat("TLS write", done, size));
                }
                done += static_cast<std::size_t>(r);
            }
            return;
        }
#ifdef _WIN32
        std::optional<NonBlockingSend> nonBlocking;
        if (st.isSocket && left.ms() >= 0) nonBlocking.emplace(win::socketOf(st.fd));
        while (done < size) {
            const int want = static_cast<int>(std::min<std::size_t>(size - done, 1 << 30));
            int w;
            if (st.isSocket) {
                if (st.closed.load()) netError(EPIPE, writeWhat("write", done, size));
                const int r = ::send(win::socketOf(st.fd), data + done, want, 0);
                if (r == SOCKET_ERROR) {
                    const int e = ::WSAGetLastError();
                    if (e != WSAEWOULDBLOCK) netError(win::errnoOfWsa(e), writeWhat("write", done, size));
                    // No room: wait for it, within what is left of the deadline.
                    const int ms = left.ms();
                    if (ms == 0 || !waitReady(st, POLLOUT, ms)) netError(ETIMEDOUT, writeWhat("write", done, size));
                    continue;
                }
                w = r;
            } else {
                int r;
                {
                    win::QuietCrt quiet;
                    r = ::_write(st.fd, data + done, static_cast<unsigned>(want));
                }
                if (r < 0) {
                    // A pipe whose reader is gone: EPIPE, as on POSIX.
                    const unsigned long os = _doserrno;
                    const int e = (os == ERROR_NO_DATA || os == ERROR_BROKEN_PIPE) ? EPIPE : errno;
                    fileError("descriptor " + std::to_string(st.fd) + ", " + std::to_string(done) + " of " +
                                  std::to_string(size) + " bytes written",
                              e, "cannot write to");
                }
                w = r;
            }
            done += static_cast<std::size_t>(w);
        }
#else
        const bool bounded = left.ms() >= 0;
        std::optional<NonBlockingSend> nonBlocking;
        if (st.isSocket && bounded && !kSendHonoursDontWait) nonBlocking.emplace(st.fd);
        while (done < size) {
            ssize_t w;
            if (st.isSocket) {
                w = ::send(st.fd, data + done, size - done, detail::kNoSigpipe | MSG_DONTWAIT);
            } else {
                // A blocking write(2) to a pipe waits until all of it fits;
                // with a timeout only PIPE_BUF bytes go at a time, after poll
                // reported room, which a pipe guarantees for PIPE_BUF bytes.
                // Room now is taken at once; otherwise wait for what is left.
                if (bounded && !waitReady(st, POLLOUT, 0)) {
                    const int ms = left.ms();
                    if (ms == 0 || !waitReady(st, POLLOUT, ms))
                        fileError("descriptor " + std::to_string(st.fd) + ", " + std::to_string(done) + " of " +
                                      std::to_string(size) + " bytes written",
                                  ETIMEDOUT, "cannot write to");
                }
                w = ::write(st.fd, data + done, bounded ? std::min<std::size_t>(size - done, PIPE_BUF) : size - done);
            }
            if (w < 0) {
                if (errno == EINTR) continue;
                if (st.isSocket && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                    // No room: wait for it, within what is left of the deadline.
                    const int ms = left.ms();
                    if (ms == 0 || !waitReady(st, POLLOUT, ms)) netError(ETIMEDOUT, writeWhat("write", done, size));
                    continue;
                }
                if (st.isSocket) netError(errno, writeWhat("write", done, size));
                fileError("descriptor " + std::to_string(st.fd) + ", " + std::to_string(done) + " of " +
                              std::to_string(size) + " bytes written",
                          errno, "cannot write to");
            }
            done += static_cast<std::size_t>(w);
        }
#endif
    } catch (Error& e) {
        e.bytesWritten = done;
        throw;
    }
}

namespace {

// The unread input: buf[head, buf.size()).
std::string_view unread(const FdState& st) {
    return std::string_view(st.buf).substr(st.head);
}

// Marks the next `n` unread bytes as consumed.
void consume(FdState& st, std::size_t n) {
    st.head += n;
    if (st.head == st.buf.size()) {
        st.buf.clear();
        st.head = 0;
    }
}

// Moves the unread input to the front of the buffer. Called only before a
// read appends to it, so each byte moves at most once per read(2) instead of
// once per line taken.
void compact(FdState& st) {
    if (st.head == 0) return;
    st.buf.erase(0, st.head);
    st.head = 0;
}

} // namespace

bool fill(FdState& st) {
    if (st.eof) return false;
    char chunk[65536];
    const ssize_t r = rawRead(st, chunk, sizeof chunk);
    if (r < 0) {
        if (st.isSocket || st.ssl.load()) netError(errno, "read");
        fileError("descriptor " + std::to_string(st.fd), errno, "cannot read from");
    }
    if (r == 0) { st.eof = true; return false; }
    compact(st);
    st.buf.append(chunk, static_cast<std::size_t>(r));
    return true;
}

bool takeLine(FdState& st, std::size_t max, std::string& line) {
    // Offsets are relative to the unread input, which fill() may move.
    std::size_t pos, scanned = 0;
    for (;;) {
        pos = unread(st).find('\n', scanned);
        if (pos != std::string_view::npos) break;
        scanned = unread(st).size();
        // A line of `max` bytes may still be followed by CR LF, so only more
        // than max + 1 bytes without a LF prove the line too long. The stream
        // is left where it was.
        if (max && scanned > max + 1) lineTooLong(max);
        if (!fill(st)) break;
    }
    const std::string_view in = unread(st);
    const bool complete = pos != std::string_view::npos;
    std::size_t len = complete ? pos : in.size();
    if (!complete && len == 0) return false;
    if (len > 0 && in[len - 1] == '\r') --len;
    if (max && len > max) lineTooLong(max);
    line.assign(in.data(), len);
    consume(st, complete ? pos + 1 : in.size());
    return true;
}

bool takeBufferedLine(FdState& st, std::size_t max, std::string& line) {
    // Without a LF in the buffer only a read can complete the line.
    if (unread(st).find('\n') == std::string_view::npos) return false;
    return takeLine(st, max, line);  // finds that LF, so never reads
}

std::string takeBytes(FdState& st, std::size_t n) {
    while (unread(st).size() < n && fill(st)) {}
    const std::string_view in = unread(st);
    const std::size_t take = std::min(in.size(), n);
    std::string got(in.substr(0, take));
    consume(st, take);
    return got;
}

} // namespace detail

using detail::fdState;

// ---------------------------------------------------------------- public API

std::optional<std::string> readLine(int fd, std::size_t max) {
    auto st = fdState(fd);
    std::lock_guard<std::mutex> lock(st->readMutex);
    std::string line;
    if (!detail::takeLine(*st, max, line)) return std::nullopt;
    return line;
}

std::optional<std::string> readBufferedLine(int fd, std::size_t max) {
    auto st = fdState(fd);
    // Never wait: a reader that holds the lock may be blocked in a read.
    std::unique_lock<std::mutex> lock(st->readMutex, std::try_to_lock);
    if (!lock.owns_lock()) return std::nullopt;
    std::string line;
    if (!detail::takeBufferedLine(*st, max, line)) return std::nullopt;
    return line;
}

std::string readAll(int fd) {
    auto st = fdState(fd);
    std::lock_guard<std::mutex> lock(st->readMutex);
    while (detail::fill(*st)) {}
    std::string all(detail::unread(*st));
    detail::consume(*st, all.size());
    return all;
}

std::optional<std::string> readBytes(int fd, std::size_t n) {
    auto st = fdState(fd);
    std::lock_guard<std::mutex> lock(st->readMutex);
    std::string got = detail::takeBytes(*st, n);
    if (got.empty() && n > 0) return std::nullopt;
    return got;
}

std::optional<std::string> readChars(int fd, std::size_t n) {
    auto st = fdState(fd);
    std::lock_guard<std::mutex> lock(st->readMutex);
    // The byte length of the first `n` characters, or npos when the buffer
    // does not hold them all yet (a lead byte is any byte that is not
    // 10xxxxxx; its sequence length comes from its high bits).
    auto prefix = [n](std::string_view b) -> std::size_t {
        std::size_t i = 0;
        for (std::size_t c = 0; c < n; ++c) {
            if (i >= b.size()) return std::string::npos;
            const unsigned char lead = static_cast<unsigned char>(b[i]);
            const std::size_t len = lead < 0x80 ? 1 : (lead >> 5) == 0x6 ? 2 : (lead >> 4) == 0xE ? 3
                                  : (lead >> 3) == 0x1E ? 4 : 1;
            if (i + len > b.size()) return std::string::npos;
            i += len;
        }
        return i;
    };
    std::size_t take;
    while ((take = prefix(detail::unread(*st))) == std::string::npos && detail::fill(*st)) {}
    if (take == std::string::npos) take = detail::unread(*st).size();  // end of stream: what is left
    std::string got(detail::unread(*st).substr(0, take));
    detail::consume(*st, take);
    if (got.empty() && n > 0) return std::nullopt;
    return got;
}

bool atEnd(int fd) {
    auto st = fdState(fd);
    std::lock_guard<std::mutex> lock(st->readMutex);
    return detail::unread(*st).empty() && !detail::fill(*st);
}

void write(int fd, std::string_view data) {
    if (fd == 1 || fd == 2) {
        // Through the C stream, so the order with the runtime's own printing
        // (which goes through stdout) is kept.
        std::FILE* f = fd == 1 ? stdout : stderr;
        std::fwrite(data.data(), 1, data.size(), f);
        if (fd == 2 || (!data.empty() && data.back() == '\n')) std::fflush(f);
        return;
    }
    auto st = fdState(fd);
    std::lock_guard<std::mutex> lock(st->writeMutex);
    detail::rawWrite(*st, data.data(), data.size());
}

void flush(int fd) {
    if (fd == 1) std::fflush(stdout);
    if (fd == 2) std::fflush(stderr);
}

void close(int fd) {
    if (fd <= 2) { std::fflush(nullptr); return; }
    std::shared_ptr<detail::FdState> st;
    {
        std::lock_guard<std::mutex> lock(detail::g_fdMutex);
        auto it = detail::g_fds.find(fd);
        if (it != detail::g_fds.end()) { st = it->second; detail::g_fds.erase(it); }
    }
    if (!st) {
        // Never read from or written to through a state: nobody else holds it.
#ifdef _WIN32
        const SOCKET s = detail::win::socketOf(fd);
        if (s != INVALID_SOCKET) ::shutdown(s, SD_BOTH);
        detail::win::closeDescriptor(fd);
#else
        struct stat sst{};
        if (::fstat(fd, &sst) == 0 && S_ISSOCK(sst.st_mode)) ::shutdown(fd, SHUT_RDWR);
        ::close(fd);
#endif
        return;
    }
    if (st->closed.exchange(true)) return;
    detail::wakeWaiters(*st);
    if (SSL* ssl = st->ssl.load()) {
        // One attempt at close_notify; the socket is non-blocking.
        SigpipeGuard noSigpipe;
        std::lock_guard<std::mutex> lock(st->sslMutex);
        SSL_shutdown(ssl);
    }
    // shutdown wakes a thread blocked in accept, poll or read on this socket,
    // which a bare close does not. The descriptor is closed by the state's
    // destructor, when its last user lets it go.
#ifdef _WIN32
    if (st->isSocket) ::shutdown(detail::win::socketOf(fd), SD_BOTH);
#else
    if (st->isSocket) ::shutdown(fd, SHUT_RDWR);
#endif
}

void setTimeout(int fd, int ms) {
    fdState(fd)->timeoutMs.store(ms < 0 ? -1 : ms);
}

void forget(int fd) {
#ifdef _WIN32
    detail::win::unmarkAppend(fd);
    detail::win::unmarkAccess(fd);
#endif
    std::lock_guard<std::mutex> lock(detail::g_fdMutex);
    detail::g_fds.erase(fd);
}

} // namespace protoio
