// Viewport surface producer library, Linux and macOS: a Unix domain socket to the main process and pool slots in CPU
// memory, sent as CPU frames. See protocol.h for the wire format.
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/syscall.h>
#ifndef SYS_pidfd_open
#define SYS_pidfd_open 434  // missing in the headers of older systems; 434 on x86 and Arm
#endif
#elif defined(__APPLE__)
#include <sys/event.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <new>
#include <thread>

#include "pools.h"
#include "producer_common.h"

namespace hvp {

uint64_t WallClockUs()
{
    timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return uint64_t(ts.tv_sec) * 1000000ull + uint64_t(ts.tv_nsec) / 1000ull;
}

namespace {

using namespace proto;
using namespace detail;

uint64_t TickMs()
{
    return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now().time_since_epoch()).count());
}

// A stream socket reads and writes at the same time from two threads, so plain blocking calls do.
class Socket final : public Channel {
public:
    ~Socket() override { if (fd_ >= 0) close(fd_); }
    bool Open(const std::string& path, uint32_t timeoutMs)
    {
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        if (path.empty() || path.size() >= sizeof addr.sun_path) return false;
        std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
        const uint64_t end = TickMs() + timeoutMs;
        for (;;) {
            // Close-on-exec: a child process must not hold the connection open after this one is gone.
#ifdef __APPLE__
            fd_ = socket(AF_UNIX, SOCK_STREAM, 0);
#else
            fd_ = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
#endif
            if (fd_ < 0) return false;
#ifdef __APPLE__
            fcntl(fd_, F_SETFD, FD_CLOEXEC);  // no SOCK_CLOEXEC
            const int one = 1;
            setsockopt(fd_, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
            if (connect(fd_, reinterpret_cast<const sockaddr*>(&addr), sizeof addr) == 0) return true;
            close(fd_);
            fd_ = -1;
            if (TickMs() > end) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }
    // Unblocks a reader in recv: it then sees EOF. The descriptor stays open for as long as the reader may use it.
    void Stop() { if (fd_ >= 0) shutdown(fd_, SHUT_RDWR); }
    bool ReadExact(void* dst, size_t n) override
    {
        auto* p = static_cast<uint8_t*>(dst);
        while (n) {
            const ssize_t got = recv(fd_, p, std::min<size_t>(n, 1u << 20), 0);
            if (got < 0 && errno == EINTR) continue;
            if (got <= 0) return false;
            p += got; n -= size_t(got);
        }
        return true;
    }
    bool WriteAll(const void* src, size_t n) override
    {
#ifdef MSG_NOSIGNAL
        const int flags = MSG_NOSIGNAL;
#else
        const int flags = 0;
#endif
        auto* p = static_cast<const uint8_t*>(src);
        while (n) {
            const ssize_t put = send(fd_, p, std::min<size_t>(n, 1u << 20), flags);
            if (put < 0 && errno == EINTR) continue;
            if (put <= 0) return false;
            p += put; n -= size_t(put);
        }
        return true;
    }
private:
    int fd_ = -1;
};

struct SlotRes {
    std::vector<uint8_t> pixels;
    bool free = true;
};
struct Pool {
    uint32_t gen = 0, w = 0, h = 0;
    PixelFormat fmt = PixelFormat::Bgra8;
    std::vector<SlotRes> slots;
    uint64_t retiredAt = 0;
};

// The stop pipe's write end while a surface watches it.
std::atomic<int> g_termFd{-1};

void OnTerm(int)
{
    const int e = errno;
    const char c = 0;
    if (const int fd = g_termFd; fd >= 0) (void)!write(fd, &c, 1);
    errno = e;
}

class SurfaceImpl final : public SurfaceCommon {
public:
    explicit SurfaceImpl(const Options& o) : SurfaceCommon(o) { ch_ = &socket_; }
    ~SurfaceImpl() override { Shutdown(); }

    bool Init(std::string* err) override
    {
        // Whoever reads this process's output may be gone before its shutdown writes the last lines.
        struct sigaction now{};
        if (sigaction(SIGPIPE, nullptr, &now) == 0 && now.sa_handler == SIG_DFL) signal(SIGPIPE, SIG_IGN);
        if (!socket_.Open(opt_.pipeName, opt_.connectTimeoutMs)) { *err = "cannot connect to socket " + opt_.pipeName; return false; }
        adapterName_ = "CPU";
        char hello[512];
        std::snprintf(hello, sizeof hello,
                      "{\"v\":%u,\"vmax\":%u,\"pid\":%ld,\"adapter\":\"%s\",\"luid\":\"0\",\"vendor\":0,\"device\":0,\"caps\":[\"cpu\"],\"capsMask\":%u,\"format\":\"%s\"}",
                      kMinProtocolVersion, kProtocolVersion, long(getpid()), JsonEscape(adapterName_).c_str(), unsigned(kCapCpu), FormatName(opt_.format, false));
        if (!SendJson(kHello, hello)) { *err = "hello failed"; return false; }
        Header h;
        std::vector<uint8_t> body;
        if (!ReadMessage(&h, &body) || h.type != kWelcome) { *err = "no welcome from main"; return false; }
        Welcome w;
        uint32_t caps = 0;
        if (!ParseWelcome(body, &w, &caps, err)) return false;
        if (!(caps & kCapCpu)) { *err = "main accepts no CPU frames, the only frame path here"; return false; }
        SetWindow(w);
        // No shared textures here: every frame goes as CPU rows, whatever mode main starts in.
        cpuMode_ = true;
        if (!SetSize(std::max(1u, w.width), std::max(1u, w.height))) { *err = "pool creation failed"; return false; }
        if (w.mode != 1) SendMode();
        if (!OpenStopPipe()) { *err = "cannot create the stop pipe"; return false; }
        // SIGTERM is a quit request; a second one ends the process as usual, and so does one after Shutdown.
        g_termFd = stopPipe_[1];
        struct sigaction term{};
        term.sa_handler = OnTerm;
        term.sa_flags = SA_RESETHAND | SA_RESTART;
        sigaction(SIGTERM, &term, nullptr);
        reader_ = std::thread([this] { ReaderLoop(); });
        watcher_ = std::thread([this, pid = w.mainPid] { ParentWatch(pid); });
        return true;
    }

    // ------------------------------------------------------------------ slots
    bool AcquireSlot(Slot* out) override
    {
        std::lock_guard<std::mutex> lk(m_);
        if (!cur_) return false;
        SlotRes* s = FindFreeSlot(*cur_, nextSlot_, out);
        if (!s) { misses_++; return false; }
        out->rowPitch = size_t(out->width) * BytesPerPixel(out->format);
        // At the first use: PresentPixels takes no slot.
        try { s->pixels.resize(out->rowPitch * out->height); } catch (std::bad_alloc const&) { return false; }
        s->free = false;
        out->pixels = s->pixels.data();
        return true;
    }

    bool UploadCpu(const Slot& s, const void* pixels, size_t rowPitch, PixelFormat src) override
    {
        if (!s.pixels) return false;
        if (src == s.format) {
            const size_t tight = size_t(s.width) * BytesPerPixel(src);
            for (uint32_t y = 0; y < s.height; ++y)
                std::memcpy(s.pixels + y * s.rowPitch, static_cast<const uint8_t*>(pixels) + y * rowPitch, tight);
            return true;
        }
        if (src == PixelFormat::Rgba16F || s.format == PixelFormat::Rgba16F) return false;
        SwapRedAndBlue(pixels, rowPitch, s.pixels, s.rowPitch, s.width, s.height);
        return true;
    }

    bool Present(const Slot& s, const PresentInfo& info) override
    {
        const bool ok = SendCpuFrame(info, s.format, s.width, s.height, s.pixels, s.rowPitch);
        SetFree(s.gen, s.index);
        return ok;
    }

    bool PresentPixels(const void* pixels, size_t rowPitch, PixelFormat src, const PresentInfo& info) override
    {
        return SendCpuFrame(info, src, w_, h_, pixels, rowPitch);
    }

    bool WaitGpuIdle() override { return true; }  // no GPU work here

    void ReleaseFrames() override
    {
        std::lock_guard<std::mutex> lk(m_);
        cur_.reset();
        retired_.clear();
    }

private:
    bool BuildPool(uint32_t w, uint32_t h) override
    {
        auto p = std::make_shared<Pool>();
        p->gen = gen_ + 1;
        p->w = w; p->h = h; p->fmt = opt_.format;
        p->slots.resize(opt_.poolSize);
        std::lock_guard<std::mutex> lk(m_);
        if (cur_) { cur_->retiredAt = TickMs(); retired_.push_back(cur_); }
        cur_ = p;
        gen_ = p->gen;
        w_ = w; h_ = h;
        nextSlot_ = 0;
        return true;
    }

    void SweepRetired() override
    {
        std::lock_guard<std::mutex> lk(m_);
        TakeOldPools(retired_, TickMs());
    }

    void SetFree(uint32_t gen, int slot) override
    {
        std::lock_guard<std::mutex> lk(m_);
        FreeSlot(cur_, retired_, gen, slot);
    }

    bool SupportsTextures() const override { return false; }

    bool OpenStopPipe()
    {
#ifdef __APPLE__
        if (pipe(stopPipe_) != 0) return false;  // no pipe2
        for (int fd : stopPipe_) fcntl(fd, F_SETFD, FD_CLOEXEC);
        return true;
#else
        return pipe2(stopPipe_, O_CLOEXEC) == 0;
#endif
    }

    // The socket's EOF still ends the producer.
    static void LogUnwatched(int error) { std::fprintf(stderr, "cannot watch the parent process: %s\n", std::strerror(error)); }

    // The socket's EOF tells first that the main process is gone; this also catches one that dies while another
    // process holds the socket open. A SIGTERM arrives in the stop pipe.
    void ParentWatch(uint32_t pid)
    {
#if defined(__linux__)
        const int pidfd = pid ? int(syscall(SYS_pidfd_open, pid_t(pid), 0)) : -1;
        // ESRCH: the parent was gone before the watch began.
        if (pid && pidfd < 0 && errno == ESRCH) { RequestShutdown("parent process exited"); return; }
        if (pid && pidfd < 0) LogUnwatched(errno);
        // poll ignores the descriptor -1.
        pollfd fds[2] = {{pidfd, POLLIN, 0}, {stopPipe_[0], POLLIN, 0}};
        int r;
        do r = poll(fds, 2, -1); while (r < 0 && errno == EINTR);
        const bool parentExited = r > 0 && (fds[0].revents & POLLIN), stopped = r > 0 && (fds[1].revents & POLLIN);
        if (pidfd >= 0) close(pidfd);
        if (parentExited) RequestShutdown("parent process exited");
        else if (stopped) RequestShutdown("SIGTERM", kExitQuit);
#elif defined(__APPLE__)
        // Without the queue nothing reads the stop pipe either: SIGTERM ends the process as usual.
        const auto unwatched = [](int e) { signal(SIGTERM, SIG_DFL); LogUnwatched(e); };
        const int kq = kqueue();
        if (kq < 0) { unwatched(errno); return; }
        struct kevent ev[2];
        EV_SET(&ev[0], uintptr_t(pid), EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, nullptr);
        EV_SET(&ev[1], uintptr_t(stopPipe_[0]), EVFILT_READ, EV_ADD, 0, 0, nullptr);
        struct kevent got{};
        int r = kevent(kq, pid ? ev : ev + 1, pid ? 2 : 1, nullptr, 0, nullptr);
        if (r == 0) do r = kevent(kq, nullptr, 0, &got, 1, nullptr); while (r < 0 && errno == EINTR);
        const int failed = r < 0 ? errno : (got.flags & EV_ERROR) ? int(got.data) : 0;
        close(kq);
        // ESRCH: the parent was gone before the watch began.
        if (failed == ESRCH || (!failed && got.filter == EVFILT_PROC)) RequestShutdown("parent process exited");
        else if (failed) unwatched(failed);
        else RequestShutdown("SIGTERM", kExitQuit);
#else
        (void)pid;
        signal(SIGTERM, SIG_DFL);
#endif
    }

    void Shutdown()
    {
        stopping_ = true;
        if (stopPipe_[1] >= 0) {
            signal(SIGTERM, SIG_DFL);
            g_termFd = -1;
            const char c = 0;
            (void)!write(stopPipe_[1], &c, 1);
        }
        socket_.Stop();
        if (reader_.joinable()) reader_.join();
        if (watcher_.joinable()) watcher_.join();
        for (int& fd : stopPipe_) if (fd >= 0) { close(fd); fd = -1; }
    }

    Socket socket_;
    std::thread reader_, watcher_;
    int stopPipe_[2] = {-1, -1};
    std::shared_ptr<Pool> cur_;
    std::vector<std::shared_ptr<Pool>> retired_;
};

}  // namespace

void detail::ExitNow(int code) { _exit(code); }

double detail::ProcessCpuMs()
{
    rusage ru{};
    getrusage(RUSAGE_SELF, &ru);
    auto ms = [](const timeval& t) { return double(t.tv_sec) * 1e3 + double(t.tv_usec) / 1e3; };
    return ms(ru.ru_utime) + ms(ru.ru_stime);
}

std::unique_ptr<detail::SurfaceCommon> detail::MakeSurface(const Options& opt) { return std::make_unique<SurfaceImpl>(opt); }

}  // namespace hvp
