// macOS: hands the IOSurfaces of a pool from the producer to the main process. Both ends are here, and need nothing else of
// the library, so that a main process in C++ can compile surface_port.cpp into its own adapter (with the frameworks
// IOSurface and CoreFoundation, and libbsm).
//
// The main process registers a send right of a private receive port in its own task while it starts the producer, which
// inherits it (mach_ports_register). There is no name that others could look up. The start has to be a posix_spawn: a
// process that was forked has no such port, also after it runs another program. Another process that starts at the same moment can inherit the port too,
// so the main process takes only messages whose audit token names the producer (`pid` of its kHello) and its own user.
//
// All surfaces of a pool come in one SurfaceMessage, which the producer sends before the kPool with the same `gen`. The main
// process takes one message for every kPool, also for one that it drops. It skips those of an older `gen`. A newer one, none
// within a short time, or another `count` than the kPool has `buffers` ends the sharing, and not the connection: it asks for
// CPU frames with kSetMode. A frame has no message of its own: its picture is finished when kFrame is sent.
#pragma once
#include <IOSurface/IOSurfaceRef.h>
#include <mach/mach.h>
#include <sys/types.h>

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace hvp {

constexpr uint32_t kMaxSurfaces = 16;                  // kMaxSlots of protocol.h
constexpr mach_msg_id_t kSurfaceMessage = 0x68767031;  // "hvp1"

struct SurfaceMessage {
    mach_msg_header_t header;                        // msgh_id is kSurfaceMessage
    mach_msg_body_t body;                            // always kMaxSurfaces descriptors
    mach_msg_port_descriptor_t ports[kMaxSurfaces];  // from IOSurfaceCreateMachPort, by slot; those past `count` are null
    uint32_t gen;                                    // the pool's number
    uint32_t count;                                  // how many slots it has
};
static_assert(sizeof(SurfaceMessage) == 24 + 4 + 12 * kMaxSurfaces + 8);

// The main process's end.
class SurfacePort {
public:
    SurfacePort();
    ~SurfacePort();
    SurfacePort(const SurfacePort&) = delete;
    SurfacePort& operator=(const SurfacePort&) = delete;
    // Runs `start`, which has to start the producer with posix_spawn before it returns, so that the producer inherits the
    // port. Without a port `start` runs all the same, and the producer sends CPU frames. Gives what `start` gives.
    bool Start(const std::function<bool()>& start);
    // The surfaces of the pool, one for each slot; CFRelease each. Closes and skips those of older pools and of other
    // processes. False: `error` says why, and the sharing with this producer is over.
    bool Take(pid_t producer, uint32_t gen, uint32_t count, uint32_t timeoutMs, std::vector<IOSurfaceRef>* out, std::string* error);

private:
    mach_port_t port_ = MACH_PORT_NULL;
};

// The producer's end. Whether this process inherited a port. The first call takes it from the task's registered ports, so
// that this process's own children do not inherit it.
bool HasSurfacePort();
// Does not wait: false when too many messages wait for the main process.
bool SendSurfaces(uint32_t gen, const std::vector<IOSurfaceRef>& surfaces);

}  // namespace hvp
