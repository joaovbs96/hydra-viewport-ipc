// Linux: dma-bufs and sync_files, by a second socket to the producer. producer/src/protocol.h has the rules. Nothing here needs
// Linux itself: the tests run it on macOS too, with files in place of dma-bufs.
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <tuple>
#include <utility>

#include "../../producer/src/protocol.h"
#include "share.h"

namespace hvp::share {
namespace {

using Clock = std::chrono::steady_clock;
using proto::HandleHeader;

// The producer sends everything before it announces it, so this passes only when something does not come at all.
constexpr auto kTakeLimit = std::chrono::milliseconds(100);

std::string ErrorText(const char* what) { return std::string(what) + ": " + std::strerror(errno); }

// Closes its descriptor exactly once.
class Descriptor {
public:
    explicit Descriptor(int fd = -1) : fd_(fd) {}
    Descriptor(Descriptor&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
    Descriptor& operator=(Descriptor&& other) noexcept { std::swap(fd_, other.fd_); return *this; }
    ~Descriptor() { if (fd_ >= 0) close(fd_); }
    int Get() const { return fd_; }
    explicit operator bool() const { return fd_ >= 0; }

private:
    int fd_;
};

// Whether there is something to read before `end`.
bool WaitFor(int fd, Clock::time_point end)
{
    for (;;) {
        const auto left = std::chrono::ceil<std::chrono::milliseconds>(end - Clock::now()).count();
        pollfd p{fd, POLLIN, 0};
        const int n = poll(&p, 1, int(std::max<long long>(0, left)));
        if (n > 0) return (p.revents & (POLLIN | POLLHUP)) != 0;
        if (n == 0 || errno != EINTR) return false;
    }
}

// Whether the other end belongs to this process, of this process's user.
bool IsOf(int fd, pid_t pid)
{
#ifdef __linux__
    ucred peer{};
    socklen_t size = sizeof peer;
    return getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) == 0 && peer.pid == pid && peer.uid == geteuid();
#else
    pid_t peer = 0;
    uid_t user = 0;
    gid_t group = 0;
    socklen_t size = sizeof peer;
    return getsockopt(fd, SOL_LOCAL, LOCAL_PEERPID, &peer, &size) == 0 && getpeereid(fd, &user, &group) == 0 && peer == pid && user == geteuid();
#endif
}

class DmabufPicture final : public Picture {
public:
    explicit DmabufPicture(Descriptor fd) : fd_(std::move(fd)) {}

    // fd, and the size of the whole buffer, 0 when it is not known.
    bool Describe(napi_env env, napi_value object) const override
    {
        napi_value fd, size;
        return napi_create_int32(env, fd_.Get(), &fd) == napi_ok &&
               napi_create_int64(env, std::max<int64_t>(0, lseek(fd_.Get(), 0, SEEK_END)), &size) == napi_ok &&
               napi_set_named_property(env, object, "fd", fd) == napi_ok && napi_set_named_property(env, object, "size", size) == napi_ok;
    }

private:
    Descriptor fd_;
};

class SyncFile final : public Fence {
public:
    explicit SyncFile(Descriptor fd) : fd_(std::move(fd)) {}
    std::string Wait(uint32_t limitMs) override
    {
        return WaitFor(fd_.Get(), Clock::now() + std::chrono::milliseconds(limitMs)) ? "" : "a picture was not finished in time";
    }

private:
    Descriptor fd_;
};

class SocketChannel final : public Channel {
public:
    bool Open(const std::string& path, std::string* error)
    {
        sockaddr_un address{};
        address.sun_family = AF_UNIX;
        if (path.empty() || path.size() >= sizeof address.sun_path) { *error = "the path of the socket is too long"; return false; }
        std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
        listener_ = Descriptor(socket(AF_UNIX, SOCK_STREAM, 0));
        if (listener_) Prepare(listener_.Get());
        if (!listener_ || bind(listener_.Get(), reinterpret_cast<const sockaddr*>(&address), sizeof address) != 0 ||
            listen(listener_.Get(), 4) != 0) { *error = ErrorText("no socket for the pictures"); return false; }
        return true;
    }

    bool Take(int from, uint32_t gen, uint32_t count, std::vector<std::unique_ptr<Picture>>* pictures, std::string* error) override
    {
        for (Descriptor& fd : Descriptors(from, {gen, proto::kPoolHandles, 0}, count, error))
            pictures->push_back(std::make_unique<DmabufPicture>(std::move(fd)));
        return !pictures->empty();
    }

    std::unique_ptr<Fence> TakeFence(int from, uint32_t gen, uint64_t seq, std::string* error) override
    {
        std::vector<Descriptor> one = Descriptors(from, {gen, proto::kFenceHandle, seq}, 1, error);
        return one.empty() ? nullptr : std::make_unique<SyncFile>(std::move(one[0]));
    }

private:
    // What a message belongs to, in the order of the messages: a pool comes before its frames, and a frame has its seq.
    using Owner = std::tuple<uint32_t, uint32_t, uint64_t>;
    static_assert(proto::kPoolHandles < proto::kFenceHandle);

    static void Prepare(int fd)
    {
        fcntl(fd, F_SETFD, FD_CLOEXEC);
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    }

    // None: `error` is set. The socket is out of step with the connection then, and is closed.
    std::vector<Descriptor> Descriptors(int from, Owner owner, uint32_t count, std::string* error)
    {
        std::vector<Descriptor> taken;
        const auto end = Clock::now() + kTakeLimit;
        if (!count || count > proto::kMaxSlots) *error = "a pool of " + std::to_string(count) + " pictures";
        else if (!listener_ && !connection_) *error = "the socket for the pictures is closed";
        else if (connection_ || Accept(from, end, error)) taken = Next(owner, count, end, error);
        if (taken.empty()) {
            listener_ = Descriptor();
            connection_ = Descriptor();
        }
        return taken;
    }

    // Closes connections of other processes.
    bool Accept(int from, Clock::time_point end, std::string* error)
    {
        while (WaitFor(listener_.Get(), end)) {
            Descriptor fd(accept(listener_.Get(), nullptr, nullptr));
            if (!fd || !IsOf(fd.Get(), from)) continue;
            Prepare(fd.Get());
            connection_ = std::move(fd);
            listener_ = Descriptor();
            return true;
        }
        *error = "the producer did not connect to the socket for the pictures";
        return false;
    }

    // Closes the descriptors of earlier messages.
    std::vector<Descriptor> Next(Owner owner, uint32_t count, Clock::time_point end, std::string* error)
    {
        for (;;) {
            HandleHeader head{};
            std::vector<Descriptor> descriptors;
            if (!Receive(end, &head, &descriptors, error)) return {};
            const bool isPool = head.kind == proto::kPoolHandles;
            if (!isPool && head.kind != proto::kFenceHandle) { *error = "descriptors of an unknown kind"; return {}; }
            const Owner theirs{head.gen, head.kind, isPool ? 0 : head.number};
            if (theirs < owner) continue;
            if (theirs > owner) { *error = "the descriptors of a later message came"; return {}; }
            if (descriptors.size() == count && (!isPool || head.number == count)) return descriptors;
            *error = std::to_string(descriptors.size()) + " descriptors, not " + std::to_string(count);
            return {};
        }
    }

    bool Receive(Clock::time_point end, HandleHeader* head, std::vector<Descriptor>* descriptors, std::string* error)
    {
        if (!WaitFor(connection_.Get(), end)) { *error = "the descriptors did not come"; return false; }
        alignas(cmsghdr) char control[CMSG_SPACE(proto::kMaxSlots * sizeof(int))] = {};
        iovec whole{head, sizeof *head};
        msghdr m{};
        m.msg_iov = &whole;
        m.msg_iovlen = 1;
        m.msg_control = control;
        m.msg_controllen = sizeof control;
#ifdef MSG_CMSG_CLOEXEC
        const int flags = MSG_CMSG_CLOEXEC;
#else
        const int flags = 0;
#endif
        ssize_t n;
        do n = recvmsg(connection_.Get(), &m, flags); while (n < 0 && errno == EINTR);
        if (n < 0) { *error = ErrorText("the descriptors did not come"); return false; }
        for (cmsghdr* c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c)) {
            if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) continue;
            const size_t size = c->cmsg_len - CMSG_LEN(0);
            for (size_t at = 0; at + sizeof(int) <= size; at += sizeof(int)) {
                int fd;
                std::memcpy(&fd, CMSG_DATA(c) + at, sizeof fd);
                fcntl(fd, F_SETFD, FD_CLOEXEC);
                descriptors->emplace_back(fd);
            }
        }
        if (n == ssize_t(sizeof *head) && !(m.msg_flags & MSG_CTRUNC)) return true;
        *error = n ? "a message with descriptors was cut short" : "the producer closed the socket for the pictures";
        return false;
    }

    Descriptor listener_, connection_;
};

}  // namespace

std::unique_ptr<Channel> Channel::Make(const std::string& path, std::string* error)
{
    auto channel = std::make_unique<SocketChannel>();
    if (!channel->Open(path, error)) return nullptr;
    return channel;
}

}  // namespace hvp::share
