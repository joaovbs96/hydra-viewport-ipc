// IOSurfaces from a child process: every pool arrives whole, older ones and those of other processes are skipped, a later one
// or a wrong number ends the taking, a new start forgets what waits, and a producer that was forked knows that it has no port.
#include <CoreFoundation/CoreFoundation.h>
#include <servers/bootstrap.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "hydra_viewport_iosurface.h"
#include "surface_port.h"

extern char** environ;

namespace {
constexpr uint32_t kPools = 200, kCount = 3;

int failed = 0;
void Check(bool ok, const std::string& what)
{
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) ++failed;
}

uint8_t Mark(uint32_t gen, uint32_t slot) { return uint8_t(gen * kCount + slot); }

int Child(uint32_t pools)
{
    if (!hvp::HasSurfacePort()) return 3;
    for (uint32_t gen = 1; gen <= pools; ++gen) {
        hvp::IOSurfaceSource source;
        hvp::SharedPictures made;
        std::string error;
        if (!source.Make(gen, 64 + gen, 16, hvp::PixelFormat::Bgra8, kCount, {}, &made, &error)) return 4;
        std::vector<IOSurfaceRef> surfaces;
        for (uint32_t i = 0; i < kCount; ++i) {
            auto* s = static_cast<IOSurfaceRef>(made.buffers[i].surface);
            IOSurfaceLock(s, 0, nullptr);
            std::memset(IOSurfaceGetBaseAddress(s), Mark(gen, i), IOSurfaceGetAllocSize(s));
            IOSurfaceUnlock(s, 0, nullptr);
            surfaces.push_back(s);
        }
        // Never waits: the parent may be behind.
        for (int i = 0; !hvp::SendSurfaces(gen, surfaces); ++i) {
            if (i > 5000) return 5;
            usleep(1000);
        }
    }
    return 0;  // the pools that the parent still has to take outlive this process
}

// A producer that sends CPU frames. Its own children must not inherit the port either.
int CpuChild()
{
    const auto offered = [] {
        mach_port_array_t ports = nullptr;
        mach_msg_type_number_t n = 0;
        return mach_ports_lookup(mach_task_self(), &ports, &n) == KERN_SUCCESS && n && ports[0] != bootstrap_port;
    };
    const bool before = offered();
    hvp::Options o;
    o.pipeName = "/nowhere/s";
    o.connectTimeoutMs = 1;
    std::string error;
    const bool made = hvp::Surface::Create(o, &error) != nullptr;
    return before && !made && !offered() ? 0 : 6;
}

size_t CountPorts()
{
    mach_port_name_array_t names = nullptr;
    mach_port_type_array_t types = nullptr;
    mach_msg_type_number_t n = 0, nt = 0;
    if (mach_port_names(mach_task_self(), &names, &n, &types, &nt) != KERN_SUCCESS) return 0;
    vm_deallocate(mach_task_self(), vm_address_t(names), n * sizeof *names);
    vm_deallocate(mach_task_self(), vm_address_t(types), nt * sizeof *types);
    return n;
}

pid_t Start(const char* self, uint32_t pools, const char* child = "--child")
{
    pid_t pid = 0;
    const std::string number = std::to_string(pools);
    const char* args[] = {self, child, number.c_str(), nullptr};
    return posix_spawn(&pid, self, nullptr, nullptr, const_cast<char**>(args), environ) == 0 ? pid : 0;
}

int End(pid_t pid)
{
    int status = 0;
    if (pid <= 0 || waitpid(pid, &status, 0) != pid) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

void ReleaseAll(std::vector<IOSurfaceRef>* all)
{
    for (IOSurfaceRef s : *all) CFRelease(s);
    all->clear();
}
}  // namespace

int main(int argc, char** argv)
{
    alarm(50);
    if (argc > 2 && !std::strcmp(argv[1], "--child")) return Child(uint32_t(std::atoi(argv[2])));
    if (argc > 1 && !std::strcmp(argv[1], "--cpu-child")) return CpuChild();

    std::vector<IOSurfaceRef> s;
    std::string why;
    pid_t pid = 0;
    {
        hvp::SurfacePort port;
        port.Start([&] { pid = Start(argv[0], kPools); return pid != 0; });
        bool right = true;
        size_t before = 0;
        for (uint32_t gen = 1; right && gen <= kPools; ++gen) {
            right = port.Take(pid, gen, kCount, 5000, &s, &why);
            for (uint32_t i = 0; right && i < kCount; ++i) {
                IOSurfaceLock(s[i], kIOSurfaceLockReadOnly, nullptr);
                const auto* p = static_cast<const uint8_t*>(IOSurfaceGetBaseAddress(s[i]));
                right = IOSurfaceGetWidth(s[i]) == 64 + gen && p[0] == Mark(gen, i) && p[IOSurfaceGetAllocSize(s[i]) - 1] == Mark(gen, i);
                IOSurfaceUnlock(s[i], kIOSurfaceLockReadOnly, nullptr);
            }
            ReleaseAll(&s);
            if (gen == 10) before = CountPorts();
        }
        Check(right, "every pool arrives with its pixels" + (why.empty() ? "" : ": " + why));
        Check(End(pid) == 0, "the child sent them all");
        Check(CountPorts() <= before + 2, "no port is left over");
    }
    {
        hvp::SurfacePort port;
        const auto next = [&](uint32_t pools) { return port.Start([&] { pid = Start(argv[0], pools); return pid != 0; }) && End(pid) == 0; };
        Check(next(4), "four pools wait");
        Check(port.Take(pid, 3, kCount, 1000, &s, &why) && IOSurfaceGetWidth(s[0]) == 67, "older pools are skipped");
        ReleaseAll(&s);
        Check(!port.Take(pid, 2, kCount, 1000, &s, &why) && s.empty() && why == "the pictures of a later pool came", why);
        Check(!port.Take(pid, 5, kCount, 50, &s, &why) && why.rfind("the pictures did not come", 0) == 0, why);
        Check(next(1) && !port.Take(pid, 1, kCount + 1, 1000, &s, &why) && why == "3 pictures, not 4", why);
        Check(next(1) && !port.Take(pid + 1, 1, kCount, 50, &s, &why) && s.empty(), "another process's surfaces are not taken");
        Check(next(1), "a pool waits");
        const pid_t earlier = pid;
        Check(next(0) && !port.Take(earlier, 1, kCount, 50, &s, &why) && s.empty(), "a new start forgets it");
        Check(port.Start([&] { pid = Start(argv[0], 0, "--cpu-child"); return pid != 0; }) && End(pid) == 0, "a producer of CPU frames keeps no port for its children");
    }
    Check(End(Start(argv[0], 1)) == 3, "a child without a port knows that");
    {
        hvp::SurfacePort port;
        port.Start([&] {
            pid = fork();
            if (pid == 0) { execl(argv[0], argv[0], "--child", "1", nullptr); _exit(127); }
            return pid > 0;
        });
        Check(End(pid) == 3, "a forked child knows that it has no port");
    }
    return failed ? 1 : 0;
}
