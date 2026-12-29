// Linux: pictures that stay on the graphics card on their way to another process. Vulkan allocates them in a layout that
// the other process has named, OpenGL draws into them, and their descriptors (dma-bufs) go to that process.
// Every function needs the OpenGL context, an EGL one, to be current. Vulkan is loaded when it is first needed.
#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

class UniqueFd {
public:
    UniqueFd() = default;
    explicit UniqueFd(int fd) : _fd(fd) {}
    UniqueFd(UniqueFd &&other) noexcept : _fd(std::exchange(other._fd, -1)) {}
    UniqueFd &operator=(UniqueFd &&other) noexcept { std::swap(_fd, other._fd); return *this; }
    ~UniqueFd();
    int Get() const { return _fd; }
    int Release() { return std::exchange(_fd, -1); }
    explicit operator bool() const { return _fd >= 0; }

private:
    int _fd = -1;
};

// A pixel format and a layout, as in drm_fourcc.h.
struct DmabufFormat {
    uint32_t fourcc = 0;
    uint64_t modifier = 0;
};

// The pictures of one size. Goes with the context current; what the other process has imported stays valid there.
class DmabufPool {
public:
    struct Picture {
        UniqueFd fd;
        uint32_t offset = 0, stride = 0;
    };
    ~DmabufPool();
    uint32_t Width() const;
    uint32_t Height() const;
    DmabufFormat Format() const;
    std::vector<Picture> const &Pictures() const;

private:
    friend class DmabufPictures;
    DmabufPool();
    struct Impl;
    std::unique_ptr<Impl> _i;
};

class DmabufPictures {
public:
    // `renderNode` is the device file of the card that the other process draws on, and `formats` is what it can import.
    // Null when the pictures cannot be shared, with the reason in `why`: another card, or something that a driver lacks.
    static std::unique_ptr<DmabufPictures> Create(std::string const &renderNode, std::vector<DmabufFormat> const &formats,
                                                  std::string *why);
    ~DmabufPictures();
    // The device file of the card that the current context draws on; empty when the driver does not tell.
    static std::string RenderNode();

    std::unique_ptr<DmabufPool> MakePool(uint32_t width, uint32_t height, uint32_t count, std::string *why);
    // Copies an OpenGL texture of the pool's size, in 8 bits, half or float: its texels as EightBits has them, those of 8
    // bits unchanged. `fence` is a sync_file that signals when the copy is done; none when it is done already.
    // The OpenGL state stays as it was.
    bool Copy(unsigned texture, DmabufPool &pool, uint32_t picture, UniqueFd *fence, std::string *why);

private:
    DmabufPictures();
    struct Impl;
    std::shared_ptr<Impl> _i;
    friend class DmabufPool;
};
