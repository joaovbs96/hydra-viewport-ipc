#include "surface_port.h"

#include <CoreFoundation/CoreFoundation.h>
#include <bsm/libbsm.h>
#include <servers/bootstrap.h>
#include <unistd.h>

#include <chrono>
#include <mutex>

namespace hvp {

namespace {

struct Received {
    SurfaceMessage m;
    mach_msg_audit_trailer_t trailer;
};

// What mach_ports_lookup gives.
struct Registered {
    mach_port_array_t ports = nullptr;
    mach_msg_type_number_t count = 0;
    Registered() { if (mach_ports_lookup(mach_task_self(), &ports, &count) != KERN_SUCCESS) { ports = nullptr; count = 0; } }
    ~Registered()
    {
        for (mach_msg_type_number_t i = 0; i < count; ++i)
            if (MACH_PORT_VALID(ports[i])) mach_port_deallocate(mach_task_self(), ports[i]);
        if (ports) vm_deallocate(mach_task_self(), vm_address_t(ports), count * sizeof *ports);
    }
    Registered(const Registered&) = delete;
    Registered& operator=(const Registered&) = delete;
};

kern_return_t Receive(mach_port_t port, mach_msg_timeout_t timeoutMs, Received* r)
{
    *r = {};
    return mach_msg(&r->m.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT | MACH_RCV_TRAILER_TYPE(MACH_MSG_TRAILER_FORMAT_0) | MACH_RCV_TRAILER_ELEMENTS(MACH_RCV_TRAILER_AUDIT),
                    0, sizeof *r, port, timeoutMs, MACH_PORT_NULL);
}

mach_port_t TakeInherited()
{
    Registered r;
    // Never empty: without a port of the main process, the first one is that of launchd.
    if (!r.count || !MACH_PORT_VALID(r.ports[0]) || r.ports[0] == bootstrap_port) return MACH_PORT_NULL;
    const mach_port_t port = r.ports[0];
    r.ports[0] = MACH_PORT_NULL;  // kept
    mach_ports_register(mach_task_self(), &bootstrap_port, 1);
    return port;
}

mach_port_t Inherited()
{
    static const mach_port_t port = TakeInherited();
    return port;
}

}  // namespace

SurfacePort::SurfacePort()
{
    if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port_) != KERN_SUCCESS) { port_ = MACH_PORT_NULL; return; }
    mach_port_insert_right(mach_task_self(), port_, port_, MACH_MSG_TYPE_MAKE_SEND);
    // Room for pools that follow each other while this process is busy.
    mach_port_limits_t limits{64};
    mach_port_set_attributes(mach_task_self(), port_, MACH_PORT_LIMITS_INFO, reinterpret_cast<mach_port_info_t>(&limits), MACH_PORT_LIMITS_INFO_COUNT);
}

SurfacePort::~SurfacePort()
{
    if (!port_) return;
    mach_port_deallocate(mach_task_self(), port_);
    mach_port_mod_refs(mach_task_self(), port_, MACH_PORT_RIGHT_RECEIVE, -1);
}

bool SurfacePort::Start(const std::function<bool()>& start)
{
    if (!port_) return start();
    // The registered ports are the whole process's: one start at a time.
    static std::mutex one;
    const std::lock_guard<std::mutex> lock(one);
    const Registered before;
    if (!before.count) return start();  // what cannot be put back stays
    // What an earlier producer left. The next one can have its process id.
    Received r;
    for (kern_return_t kr; (kr = Receive(port_, 0, &r)) == KERN_SUCCESS || kr == MACH_RCV_TOO_LARGE;)
        if (kr == KERN_SUCCESS) mach_msg_destroy(&r.m.header);
    mach_ports_register(mach_task_self(), &port_, 1);
    const bool ok = start();
    mach_ports_register(mach_task_self(), before.ports, before.count);
    return ok;
}

bool SurfacePort::Take(pid_t producer, uint32_t gen, uint32_t count, uint32_t timeoutMs, std::vector<IOSurfaceRef>* out, std::string* error)
{
    using Clock = std::chrono::steady_clock;
    const auto end = Clock::now() + std::chrono::milliseconds(timeoutMs);
    out->clear();
    if (!port_) { *error = "no port for the pictures"; return false; }
    for (;;) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(end - Clock::now()).count();
        Received r;
        const kern_return_t kr = left < 0 ? MACH_RCV_TIMED_OUT : Receive(port_, mach_msg_timeout_t(left), &r);
        if (kr == MACH_RCV_TOO_LARGE) continue;  // the system has destroyed it
        if (kr != KERN_SUCCESS) { *error = std::string("the pictures did not come: ") + mach_error_string(kr); return false; }
        SurfaceMessage& m = r.m;
        bool ok = m.header.msgh_id == kSurfaceMessage && (m.header.msgh_bits & MACH_MSGH_BITS_COMPLEX) && m.header.msgh_size == sizeof m &&
                  m.body.msgh_descriptor_count == kMaxSurfaces && audit_token_to_pid(r.trailer.msgh_audit) == producer &&
                  audit_token_to_euid(r.trailer.msgh_audit) == geteuid();
        for (const auto& p : m.ports) ok = ok && p.type == MACH_MSG_PORT_DESCRIPTOR;
        if (!ok || m.gen < gen) { mach_msg_destroy(&m.header); continue; }
        if (m.gen > gen) *error = "the pictures of a later pool came";
        else if (m.count != count || !count || count > kMaxSurfaces) *error = std::to_string(m.count) + " pictures, not " + std::to_string(count);
        else {
            for (uint32_t i = 0; i < count; ++i)
                if (IOSurfaceRef s = IOSurfaceLookupFromMachPort(m.ports[i].name)) out->push_back(s);
            if (out->size() != count) {
                *error = "a picture is no IOSurface";
                for (IOSurfaceRef s : *out) CFRelease(s);
                out->clear();
            }
        }
        mach_msg_destroy(&m.header);  // the ports: the surfaces need them no more
        return !out->empty();
    }
}

bool HasSurfacePort() { return Inherited() != MACH_PORT_NULL; }

bool SendSurfaces(uint32_t gen, const std::vector<IOSurfaceRef>& surfaces)
{
    if (!HasSurfacePort() || surfaces.empty() || surfaces.size() > kMaxSurfaces) return false;
    SurfaceMessage m{};
    m.header.msgh_bits = MACH_MSGH_BITS_SET(MACH_MSG_TYPE_COPY_SEND, 0, 0, MACH_MSGH_BITS_COMPLEX);
    m.header.msgh_size = sizeof m;
    m.header.msgh_remote_port = Inherited();
    m.header.msgh_id = kSurfaceMessage;
    m.body.msgh_descriptor_count = kMaxSurfaces;
    m.gen = gen;
    m.count = uint32_t(surfaces.size());
    for (uint32_t i = 0; i < kMaxSurfaces; ++i) {
        m.ports[i].name = i < surfaces.size() ? IOSurfaceCreateMachPort(surfaces[i]) : MACH_PORT_NULL;
        m.ports[i].disposition = MACH_MSG_TYPE_MOVE_SEND;
        m.ports[i].type = MACH_MSG_PORT_DESCRIPTOR;
    }
    if (mach_msg(&m.header, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof m, 0, MACH_PORT_NULL, 0, MACH_PORT_NULL) == KERN_SUCCESS) return true;
    mach_msg_destroy(&m.header);
    return false;
}

}  // namespace hvp
