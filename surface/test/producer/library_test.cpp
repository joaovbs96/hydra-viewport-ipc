// The library without a main process: the messages in bytes, and what it takes from a welcome and from a command line.
// It uses the library's own headers, not only the public one.
#include "producer_common.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

// The adapters check the same bytes on their side.
static bool CheckStructs()
{
    using namespace hvp::proto;
    bool ok = true;
    auto check = [&](const char* name, const void* obj, size_t size, std::vector<uint8_t> const& want) {
        const bool same = size == want.size() && std::memcmp(obj, want.data(), size) == 0;
        std::fprintf(stderr, "wire %s: %zu bytes %s\n", name, size, same ? "ok" : "MISMATCH");
        ok = ok && same;
    };
    Welcome w{1, 4242, 1280, 720, 1.25f, 1, 1};
    check("Welcome", &w, sizeof w, {0x01, 0x00, 0x00, 0x00, 0x92, 0x10, 0x00, 0x00, 0x00, 0x05, 0x00, 0x00, 0xd0, 0x02,
                                    0x00, 0x00, 0x00, 0x00, 0xa0, 0x3f, 0x01, 0x01});
    InputMsg in{1, 2, 5, 4, 10.5f, 20.25f, -1.0f, 0.5f, {}};
    std::memcpy(in.key, "Shift", 5);
    std::vector<uint8_t> inputBytes = {0x01, 0x02, 0x05, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x28, 0x41,
                                       0x00, 0x00, 0xa2, 0x41, 0x00, 0x00, 0x80, 0xbf, 0x00, 0x00, 0x00, 0x3f,
                                       'S', 'h', 'i', 'f', 't'};
    inputBytes.resize(48, 0);
    check("InputMsg", &in, sizeof in, inputBytes);
    Release r{7, 3};
    check("Release", &r, sizeof r, {0x07, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00});
    const uint32_t caps = kCapTexture | kCapCpu;  // version 2 tail after the 22 Welcome bytes
    check("Welcome caps", &caps, sizeof caps, {0x03, 0x00, 0x00, 0x00});
    HandleHeader hh{kFenceHandle, 7, 0x0102030405060708};
    check("HandleHeader", &hh, sizeof hh, {0x02, 0x00, 0x00, 0x00, 0x07, 0x00, 0x00, 0x00, 0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01});
    Header h{22, kWelcome, 0};
    check("Header", &h, sizeof h, {0x16, 0x00, 0x00, 0x00, 0x65, 0x00, 0x00, 0x00});
    return ok;
}

// The versions and caps the producer takes from a welcome, and the error for the ones it refuses.
static bool CheckWelcome()
{
    using namespace hvp::proto;
    bool ok = true;
    auto check = [&](const char* name, uint32_t version, size_t size, uint32_t capsIn, bool want, uint32_t wantCaps) {
        Welcome in{version, 4242, 64, 48, 1.0f, 0, 1}, out{};
        std::vector<uint8_t> body(sizeof in + 4);
        std::memcpy(body.data(), &in, sizeof in);
        std::memcpy(body.data() + sizeof in, &capsIn, 4);
        body.resize(size);
        uint32_t caps = 0;
        std::string err;
        const bool got = hvp::detail::ParseWelcome(body, &out, &caps, &err);
        const bool same = got == want && (want ? caps == wantCaps && out.width == 64 : !err.empty());
        std::fprintf(stderr, "welcome %s: %s %s\n", name, same ? "ok" : "MISMATCH", err.c_str());
        ok = ok && same;
    };
    check("version 1", 1, 22, 0, true, kCapTexture | kCapCpu);
    check("version 2, CPU frames", 2, 26, kCapCpu, true, kCapCpu);
    check("version 2 without caps", 2, 22, 0, true, kCapTexture | kCapCpu);
    check("version 0", 0, 22, 0, false, 0);
    check("version 3", 3, 26, kCapCpu, false, 0);
    check("too short", 1, 10, 0, false, 0);
    // A pixel ratio that no screen has becomes 1.
    for (const float dpr : {1.25f, 0.0f, -2.0f, NAN, INFINITY}) {
        Welcome in{1, 4242, 64, 48, dpr, 0, 1}, out{};
        std::vector<uint8_t> body(sizeof in);
        std::memcpy(body.data(), &in, sizeof in);
        uint32_t caps = 0;
        std::string err;
        const bool same = hvp::detail::ParseWelcome(body, &out, &caps, &err) && out.dpr == (dpr == 1.25f ? dpr : 1.0f);
        std::fprintf(stderr, "welcome pixel ratio %g: %s\n", dpr, same ? "ok" : "MISMATCH");
        ok = ok && same;
    }
    return ok;
}

// The end of a welcome with kCapDmabuf: what it says, and that nothing cut short, or too long, is taken.
static bool CheckImportTarget()
{
    using namespace hvp::proto;
    const std::vector<uint8_t> tail = {0x02, 0x00, '/', 's', 0x04, 0x00, 'c', 'a', 'r', 'd', 0x02, 0x00,
                                       0x41, 0x52, 0x32, 0x34, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                       0x41, 0x52, 0x32, 0x34, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01};
    std::vector<uint8_t> body(sizeof(Welcome) + 4);
    body.insert(body.end(), tail.begin(), tail.end());
    hvp::detail::ImportTarget t;
    bool ok = hvp::detail::ParseImportTarget(body, &t) && t.path == "/s" && t.node == "card" && t.formats.size() == 2 &&
              t.formats[0] == std::pair<uint32_t, uint64_t>(0x34325241, 0) && t.formats[1].second == 0x0100000000000001;
    for (size_t n = 0; n < body.size(); ++n) {
        hvp::detail::ImportTarget cut;
        ok = ok && !hvp::detail::ParseImportTarget({body.begin(), body.begin() + long(n)}, &cut);
    }
    // More formats, or a longer name, than there may be, with enough bytes for them.
    std::vector<uint8_t> many(sizeof(Welcome) + 4 + 6 + 12 * 1025), node(sizeof(Welcome) + 4 + 6 + 256), path(node);
    many[30] = 0x01; many[31] = 0x04;
    node[29] = 0x01;
    path[26] = 108;
    for (const auto& tooLong : {many, node, path}) ok = ok && !hvp::detail::ParseImportTarget(tooLong, &t);
    std::fprintf(stderr, "import target: %s\n", ok ? "ok" : "MISMATCH");
    return ok;
}

// The values that the options take, and those that they refuse, also when nobody asks why.
static bool CheckCommandLine()
{
    bool ok = true;
    hvp::Options options;
    auto check = [&](std::vector<std::string> args, bool want) {
        args.insert(args.begin(), "producer");
        std::vector<char*> argv;
        for (std::string& a : args) argv.push_back(a.data());
        options = {};
        std::string err;
        const bool got = hvp::ParseCommandLine(int(argv.size()), argv.data(), &options, &err);
        const bool same = got == want && err.empty() == want && hvp::ParseCommandLine(int(argv.size()), argv.data(), &options, nullptr) == want;
        std::fprintf(stderr, "command line %s: %s %s\n", args.back().c_str(), same ? "ok" : "MISMATCH", err.c_str());
        ok = ok && same;
    };
    check({"--hvp-pipe", "a", "--hvp-luid", "1a2b3c4d5e", "--hvp-vendor", "4318", "--hvp-step-limit", "0", "--hvp-pool", "3"}, true);
    ok = ok && options.adapterLuid == 0x1a2b3c4d5e && options.vendorId == 4318 && options.shutdownLimits.stepMs == 0 && options.poolSize == 3;
    check({"--hvp-pipe", "a", "--hvp-pool", "100"}, true);
    ok = ok && options.poolSize == 16;
    ok = ok && options.alphaAsked == hvp::Alpha::Premultiplied;
    check({"--hvp-pipe", "a", "--hvp-alpha", "straight"}, true);
    // The producer has to say itself that its pictures are so.
    ok = ok && options.alphaAsked == hvp::Alpha::Straight && options.alpha == hvp::Alpha::Premultiplied;
    check({"--not-ours"}, false);
    check({"--hvp-pipe"}, false);
    for (const char* number : {"", "abc", "-1", "5s", " 5", "5000000000"}) check({"--hvp-pipe", "a", "--hvp-answer-limit", number}, false);
    check({"--hvp-pipe", "a", "--hvp-answer-limit"}, false);
    return ok;
}

int main()
{
    const bool structs = CheckStructs(), welcome = CheckWelcome(), target = CheckImportTarget(), commandLine = CheckCommandLine();
    return structs && welcome && target && commandLine ? 0 : 1;
}
