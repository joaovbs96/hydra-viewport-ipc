// How pictures that stay on the graphics card reach this process: the part of the add-on that is different for each system.
// addon.cpp makes it available to share.js. share_mac.cpp is the one for macOS. For Linux it is share_dmabuf.cpp, which also
// compiles on macOS for the tests, and formats_linux.cpp.
#pragma once
#include <node_api.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace hvp::share {

// A picture of the producer. This process holds it until the object is deleted.
class Picture {
public:
    virtual ~Picture() = default;
    // Writes what share.js needs of it into `object`. False: an exception is pending, or Node-API has failed.
    virtual bool Describe(napi_env env, napi_value object) const = 0;
};

// Says when the picture of a frame is finished.
class Fence {
public:
    virtual ~Fence() = default;
    // Waits, so not on the main thread. Gives why it failed, or nothing.
    virtual std::string Wait(uint32_t limitMs) = 0;
};

// A private way for the pictures of one producer.
class Channel {
public:
    // path: of the socket to make, where the system needs one. Null: `error` says why.
    static std::unique_ptr<Channel> Make(const std::string& path, std::string* error);
    virtual ~Channel() = default;
    // Runs `spawn`. The process that it starts gets the other end, unless it finds that by the path.
    virtual void WithChild(const std::function<void()>& spawn) { spawn(); }
    // The `count` pictures of the pool `gen` of process `from`, which has announced them. Leaves out what belongs to earlier
    // pools and frames. False: `error` says why there are none.
    virtual bool Take(int from, uint32_t gen, uint32_t count, std::vector<std::unique_ptr<Picture>>* pictures, std::string* error) = 0;
    // The fence of the frame `seq` of that pool, in the same way.
    virtual std::unique_ptr<Fence> TakeFence(int from, uint32_t gen, uint64_t seq, std::string* error) = 0;
};

// A DRM format, and one of its modifiers.
struct ImportFormat { uint32_t fourcc; uint64_t modifier; };
// What the graphics card with this render node can read. It loads the driver, so not on the main thread. None: `error` says why.
std::vector<ImportFormat> ImportFormats(const std::string& node, std::string* error);

}  // namespace hvp::share
