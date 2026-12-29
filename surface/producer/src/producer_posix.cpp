// Viewport surface producer library, Linux and macOS: a Unix domain socket to the main process, and pool slots that are
// pictures of a BufferSource or lie in CPU memory and go as CPU frames. See protocol.h for the wire format.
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
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <thread>

#include "pools.h"
#include "producer_common.h"
#ifdef __APPLE__
#include "surface_port.h"
#endif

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
    // Without `wait` the call fails when the server is not there or cannot take it at once, and later no send waits.
    bool Open(const std::string& path, uint32_t timeoutMs, bool wait = true)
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
            if (!wait) fcntl(fd_, F_SETFL, O_NONBLOCK);
            if (connect(fd_, reinterpret_cast<const sockaddr*>(&addr), sizeof addr) == 0) return true;
            close(fd_);
            fd_ = -1;
            if (!wait || TickMs() > end) return false;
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
    // Whether the other end belongs to this process, of this process's user.
    bool IsOf(pid_t pid) const
    {
#if defined(__linux__)
        ucred peer{};
        socklen_t size = sizeof peer;
        return getsockopt(fd_, SOL_SOCKET, SO_PEERCRED, &peer, &size) == 0 && peer.pid == pid && peer.uid == geteuid();
#elif defined(__APPLE__)
        pid_t peer = 0;
        uid_t user = 0;
        gid_t group = 0;
        socklen_t size = sizeof peer;
        return getsockopt(fd_, SOL_LOCAL, LOCAL_PEERPID, &peer, &size) == 0 && getpeereid(fd_, &user, &group) == 0 && peer == pid && user == geteuid();
#else
        (void)pid;
        return false;
#endif
    }
    bool SendHandles(HandleHeader head, const std::vector<int>& descriptors)
    {
        if (descriptors.empty() || descriptors.size() > kMaxSlots) return false;
        const size_t size = descriptors.size() * sizeof(int);
        alignas(cmsghdr) char control[CMSG_SPACE(kMaxSlots * sizeof(int))] = {};
        iovec whole{&head, sizeof head};
        msghdr m{};
        m.msg_iov = &whole;
        m.msg_iovlen = 1;
        m.msg_control = control;
        m.msg_controllen = CMSG_SPACE(size);
        cmsghdr* c = CMSG_FIRSTHDR(&m);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(size);
        std::memcpy(CMSG_DATA(c), descriptors.data(), size);
        ssize_t put;
        do put = sendmsg(fd_, &m, kSendFlags); while (put < 0 && errno == EINTR);
        return put == ssize_t(sizeof head);
    }
    bool WriteAll(const void* src, size_t n) override
    {
        auto* p = static_cast<const uint8_t*>(src);
        while (n) {
            const ssize_t put = send(fd_, p, std::min<size_t>(n, 1u << 20), kSendFlags);
            if (put < 0 && errno == EINTR) continue;
            if (put <= 0) return false;
            p += put; n -= size_t(put);
        }
        return true;
    }
private:
#ifdef MSG_NOSIGNAL
    static constexpr int kSendFlags = MSG_NOSIGNAL;
#else
    static constexpr int kSendFlags = 0;
#endif
    int fd_ = -1;
};

// Closes its descriptor, if it has one, at the end.
struct Descriptor {
    explicit Descriptor(int f) : fd(f) {}
    ~Descriptor() { if (fd >= 0) close(fd); }
    Descriptor(const Descriptor&) = delete;
    Descriptor& operator=(const Descriptor&) = delete;
    const int fd;
};

struct SlotRes {
    std::vector<uint8_t> pixels;
    bool free = true;
};
struct Pool {
    uint32_t gen = 0, w = 0, h = 0;
    bool shared = false;  // its slots are pictures of the BufferSource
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
#ifdef __APPLE__
        HasSurfacePort();  // takes the port, also when no picture will go there: this process's children must not have it
#endif
        if (!socket_.Open(opt_.pipeName, opt_.connectTimeoutMs)) { *err = "cannot connect to socket " + opt_.pipeName; return false; }
        if (opt_.buffers) adapterName_ = opt_.buffers->AdapterName();
        if (adapterName_.empty()) adapterName_ = "CPU";
        const uint32_t shared = SharedCap(), offered = kCapCpu | shared;
        const std::string node = shared ? opt_.buffers->RenderNode() : "";
        // The names can have any length.
        const std::string hello = "{\"v\":" + std::to_string(kMinProtocolVersion) + ",\"vmax\":" + std::to_string(kProtocolVersion) +
            ",\"pid\":" + std::to_string(getpid()) + ",\"adapter\":\"" + JsonEscape(adapterName_) + "\",\"luid\":\"0\",\"vendor\":0,\"device\":0,\"node\":\"" +
            JsonEscape(node.substr(0, kMaxNode)) + "\",\"caps\":[" + (shared == kCapDmabuf ? "\"dmabuf\"," : shared == kCapIOSurface ? "\"iosurface\"," : "") +
            "\"cpu\"],\"capsMask\":" + std::to_string(offered) + ",\"format\":\"" + FormatName(opt_.format, false) + "\"}";
        if (!SendJson(kHello, hello)) { *err = "hello failed"; return false; }
        Header h;
        std::vector<uint8_t> body;
        if (!ReadMessage(&h, &body) || h.type != kWelcome) { *err = "no welcome from main"; return false; }
        Welcome w;
        uint32_t caps = 0;
        if (!ParseWelcome(body, &w, &caps, err)) return false;
        // Also beside a shared path, which can fail at any time.
        if (!(caps & kCapCpu)) { *err = "main accepts no CPU frames, which it has to here"; return false; }
        SetWindow(w);
        shares_ = (caps & shared) != 0 && (shared == kCapIOSurface || (TakesOurs(body, node) && OpenHandles(w.mainPid)));
        cpuMode_ = w.mode == 1 || !shares_;
        if (!SetSize(std::max(1u, w.width), std::max(1u, w.height))) { *err = "pool creation failed"; return false; }
        if (cpuMode_ && w.mode != 1) SendMode();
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
        if (cur_->shared) { s->free = false; return true; }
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
        const Descriptor fence(info.fence);
        if (s.pixels) {
            const bool ok = SendCpuFrame(info, s.format, s.width, s.height, s.pixels, s.rowPitch);
            SetFree(s.gen, s.index);
            return ok;
        }
        std::string slot = "\"gen\":" + std::to_string(s.gen) + ",\"slot\":" + std::to_string(s.index) + ",";
        if (fence.fd >= 0) {
            slot += "\"fence\":true,";
            if (!handles_.SendHandles({kFenceHandle, s.gen, info.frame}, {fence.fd})) {
                SetFree(s.gen, s.index);
                StopSharing("a fence could not be sent");
                return false;
            }
        }
        if (!SendJson(kFrame, FrameJson(info, slot, s.width, s.height))) { SetFree(s.gen, s.index); return false; }
        presented_++;
        return true;
    }

    bool PresentPixels(const void* pixels, size_t rowPitch, PixelFormat src, const PresentInfo& info) override
    {
        const Descriptor fence(info.fence);
        return SendCpuFrame(info, src, w_, h_, pixels, rowPitch);
    }

    bool WaitGpuIdle() override { return true; }  // no GPU work here

    // CPU frames from the next event on; the app then draws the picture again.
    void StopSharing(const std::string& why) override
    {
        cpuWhy_ = why;
        Event e;
        e.type = EventType::ModeChanged;
        e.cpuMode = true;
        e.reason = why;
        Push(std::move(e));
    }

    void ReleaseFrames() override
    {
        std::vector<std::shared_ptr<Pool>> pools;
        {
            std::lock_guard<std::mutex> lk(m_);
            pools.swap(retired_);
            if (cur_) pools.push_back(std::move(cur_));
            cur_.reset();
        }
        Drop(pools);
    }

private:
    // The shared path that this process offers, or 0.
    uint32_t SharedCap()
    {
        const char* frames = std::getenv("HVP_FRAMES");
        if (!opt_.buffers || opt_.cpuOnly || (frames && !std::strcmp(frames, "cpu"))) return 0;
        if (opt_.buffers->BufferKind() == BufferSource::Kind::Dmabuf) return kCapDmabuf;
#ifdef __APPLE__
        if (HasSurfacePort()) return kCapIOSurface;
        cpuWhy_ = "the app gave no port for the pictures";
#endif
        return 0;
    }

    // Whether the main process can import from this graphics card. Notes its formats.
    bool TakesOurs(const std::vector<uint8_t>& welcome, const std::string& node)
    {
        ImportTarget target;
        if (!ParseImportTarget(welcome, &target)) cpuWhy_ = "the welcome's import formats are malformed";
        else if (!node.empty() && !target.node.empty() && node != target.node)
            cpuWhy_ = "the app draws on another graphics card, " + target.node + " and not " + node;
        else if (target.formats.empty()) cpuWhy_ = "the app imports no format";
        else if (target.path.empty()) cpuWhy_ = "the app has no socket for the pictures";
        for (const auto& [fourcc, modifier] : target.formats) formats_.push_back({fourcc, modifier});
        handlesPath_ = target.path;
        return cpuWhy_.empty();
    }

    // Connects to the main process's socket for descriptors.
    bool OpenHandles(uint32_t mainPid)
    {
        if (handlesPath_.size() >= sizeof sockaddr_un{}.sun_path) cpuWhy_ = "the path of the app's socket for the pictures is too long";
        else if (!handles_.Open(handlesPath_, 0, false)) cpuWhy_ = "cannot connect to the app's socket for the pictures";
        else if (!handles_.IsOf(pid_t(mainPid))) cpuWhy_ = "the socket for the pictures is another process's";
        return cpuWhy_.empty();
    }

    void Drop(const std::vector<std::shared_ptr<Pool>>& pools)
    {
        for (const auto& p : pools) if (p->shared) opt_.buffers->Drop(p->gen);
    }

    // Has the pictures of the pool made and sends them. False: `why` is set, and nothing is left of them.
    bool Share(const Pool& p, std::string* why)
    {
        SharedPictures made;
        if (!opt_.buffers->Make(p.gen, p.w, p.h, p.fmt, uint32_t(p.slots.size()), formats_, &made, why)) {
            if (why->empty()) *why = "no picture can be shared";
            return false;
        }
        const bool dmabuf = opt_.buffers->BufferKind() == BufferSource::Kind::Dmabuf;
        const bool known = !dmabuf || std::any_of(formats_.begin(), formats_.end(), [&](const ImportFormat& f) { return f.fourcc == made.fourcc && f.modifier == made.modifier; });
        std::string list;
        std::vector<int> descriptors;
        for (const SharedBuffer& b : made.buffers) {
            list += std::string(list.empty() ? "" : ",") + "{\"stride\":" + std::to_string(b.stride) + ",\"offset\":" + std::to_string(b.offset) + "}";
            if (b.fd >= 0) descriptors.push_back(b.fd);
        }
        char head[256];
        std::snprintf(head, sizeof head, "{\"gen\":%u,\"w\":%u,\"h\":%u,\"format\":\"%s\",\"colorSpace\":\"%s\",\"alpha\":\"%s\",\"fourcc\":%u,\"modifier\":\"%llx\",\"buffers\":[",
                      p.gen, p.w, p.h, FormatName(p.fmt, false), ColorSpaceName(opt_.colorSpace), AlphaName(opt_.alpha), made.fourcc, static_cast<unsigned long long>(made.modifier));
        if (!known) *why = "the app does not import the format of the pictures";
        else if (made.buffers.size() != p.slots.size() || (dmabuf && descriptors.size() != p.slots.size())) *why = "the renderer made too few pictures";
        else if (!(dmabuf ? handles_.SendHandles({kPoolHandles, p.gen, descriptors.size()}, descriptors) : SendIOSurfaces(p.gen, made)) ||
                 !SendJson(kPool, head + list + "]}"))
            *why = "the pictures could not be sent";
        else return true;
        opt_.buffers->Drop(p.gen);
        return false;
    }

    static bool SendIOSurfaces([[maybe_unused]] uint32_t gen, [[maybe_unused]] const SharedPictures& made)
    {
#ifdef __APPLE__
        std::vector<IOSurfaceRef> surfaces;
        for (const SharedBuffer& b : made.buffers) {
            if (!b.surface) return false;
            surfaces.push_back(static_cast<IOSurfaceRef>(b.surface));
        }
        return SendSurfaces(gen, surfaces);
#else
        return false;
#endif
    }

    bool BuildPool(uint32_t w, uint32_t h) override
    {
        auto p = std::make_shared<Pool>();
        p->gen = gen_ + 1;
        p->w = w; p->h = h; p->fmt = opt_.format;
        if (!cpuMode_) {
            // The main process shows one and has the next, while the third is drawn.
            p->slots.resize(std::min(opt_.poolSize, 3u));
            std::string why;
            p->shared = Share(*p, &why);
            cpuMode_ = !p->shared;
            cpuWhy_ = why;
        }
        if (!p->shared) p->slots.resize(opt_.poolSize);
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
        std::vector<std::shared_ptr<Pool>> old;
        {
            std::lock_guard<std::mutex> lk(m_);
            old = TakeOldPools(retired_, TickMs());
        }
        Drop(old);
    }

    void SetFree(uint32_t gen, int slot) override
    {
        std::lock_guard<std::mutex> lk(m_);
        FreeSlot(cur_, retired_, gen, slot);
    }

    bool SupportsTextures() const override { return shares_; }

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
        ReleaseFrames();
    }

    Socket socket_;
    Socket handles_;            // the second one, for descriptors: nothing waits on it
    std::string handlesPath_;
    std::thread reader_, watcher_;
    int stopPipe_[2] = {-1, -1};
    bool shares_ = false;                // both sides have the same shared path
    std::vector<ImportFormat> formats_;  // that the main process can import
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
