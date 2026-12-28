// Wire format between the producer and the main process (protocol versions 1 and 2, little endian).
// Every message is a Header and its payload. The producer's payloads are [u32 jsonLen][json][binary tail], except
// kApp (the app's bytes). The first message is the producer's kHello, the second the main process's kWelcome.
#pragma once
#include <cstdint>

namespace hvp::proto {

#pragma pack(push, 1)
struct Header {
    uint32_t length;  // payload bytes after this header
    uint16_t type;
    uint16_t flags;   // reserved, 0
};
// `visible` is 0 for a hidden window: the producer then sends no frame until a kVisibility message says otherwise.
// Version 2 appends a u32 after these 22 bytes: the frame paths that the main process accepts (kCap*).
struct Welcome { uint32_t version, mainPid, width, height; float dpr; uint8_t mode /*0 texture, 1 cpu*/, visible; };
struct Release { uint32_t gen, slot; };
struct ResizeMsg { uint32_t width, height; float dpr; };
struct InputMsg { uint8_t kind, button; uint16_t mods; uint32_t buttons; float x, y, dx, dy; char key[24]; };
#pragma pack(pop)

// Frame paths, in Hello's capsMask and Welcome's caps.
enum : uint32_t { kCapTexture = 1, kCapCpu = 2 };

enum : uint16_t {
    // From the producer, with the names in its JSON. `format` is bgra, rgba or rgbaf16, but `fmt` is bgra8, rgba8 or rgba16f.
    // Every frame has seq (its number), w, h, bottomUp (the first row is the lowest), cs (srgb, linear or p3),
    // tUs (when it was sent, in microseconds since 1970) and meta (a text of the producer's own).
    kHello = 1,     // v, vmax, pid, adapter, luid (hexadecimal), vendor, device, caps, capsMask, format
    kPool = 2,      // gen, w, h, format, colorSpace, handles: the slots' textures, NT handles of the main process
    kFrame = 3,     // gen, slot and those of every frame: a slot of the pool, in use until its Release
    kCpuFrame = 4,  // fmt and those of every frame; the binary tail is the rows without padding
    kApp = 5,
    kStats = 6,     // presented, misses, bytes, gen, cpuMs, gpuWaitMs, cpu
    kLog = 7,       // text
    kMode = 8,      // mode ("texture" or "cpu"), gen: the answer to kSetMode, or CPU frames in place of textures
    // From the main process. The producer reads no payload of kReady, kQuit and kStatsReq.
    kWelcome = 101, kRelease = 102, kInput = 103, kResize = 104,  // the structs above
    kVisibility = 105,  // u8, 0 for a hidden window
    kReady = 106,       // a frame was drawn and the next one is wanted
    kAppIn = 107,       // the app's bytes
    kSetMode = 108,     // u8, 1 for CPU frames
    kQuit = 109,
    kStatsReq = 111,    // answered with kStats
};

}  // namespace hvp::proto
