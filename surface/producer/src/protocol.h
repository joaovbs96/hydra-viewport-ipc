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
// Version 2 appends a u32 after these 22 bytes: the frame paths that the main process accepts (kCap*). A Welcome without
// it accepts kCapTexture and kCapCpu. With kCapDmabuf follows what the main process can import:
//   u16 and that many bytes (at most kMaxPath): the path of its socket for descriptors, empty when it shares nothing
//   u16 and that many bytes (at most kMaxNode): the render node of its graphics card, empty when it does not know it
//   u16 and that many pairs (at most kMaxFormats) of u32 DRM format and u64 modifier
struct Welcome { uint32_t version, mainPid, width, height; float dpr; uint8_t mode /*0 texture, 1 cpu*/, visible; };
struct Release { uint32_t gen, slot; };
struct ResizeMsg { uint32_t width, height; float dpr; };
struct InputMsg { uint8_t kind, button; uint16_t mods; uint32_t buttons; float x, y, dx, dy; char key[24]; };
#pragma pack(pop)

// Frame paths, in Hello's capsMask and Welcome's caps. Each of the shared ones has its own bit, because a main process
// that knows only kCapTexture takes a pool's handles for those of Windows. A side ignores the bits that it does not know.
// Frames are shared when Welcome has mode 0 and both sides have the bit. Every failure ends in kCapCpu.
enum : uint32_t {
    kCapTexture = 1,    // Direct3D 11 textures, by NT handles
    kCapCpu = 2,        // rows in the connection
    kCapIOSurface = 4,  // macOS: IOSurfaces, by Mach ports
    kCapDmabuf = 8,     // Linux: dma-bufs, by descriptors
};
constexpr uint32_t kMaxPath = 107, kMaxNode = 255, kMaxFormats = 1024;

// The handles of the shared pictures travel beside this connection, because not every main process can take them from it.
// On Linux that is a second Unix domain socket. Each message there is a HandleHeader, whose bytes come with its descriptors
// (SCM_RIGHTS). On macOS it is a Mach port that the producer inherits from the main process.
//
// Who connects when, the checks, the order of the messages and what ends the sharing: surface/README.md, "Take dma-bufs in an
// adapter of your own". For macOS: surface_port.h.
enum : uint32_t { kPoolHandles = 1, kFenceHandle = 2 };
#pragma pack(push, 1)
struct HandleHeader {
    uint32_t kind;
    uint32_t gen;     // of the pool
    uint64_t number;  // kPoolHandles: how many slots, with a descriptor for each. kFenceHandle: the frame's seq
};
#pragma pack(pop)
constexpr uint32_t kMaxSlots = 16;

// The reason in kSetMode, in bytes.
constexpr uint32_t kMaxReason = 200;

enum : uint16_t {
    // From the producer, with the names in its JSON. `format` is bgra, rgba or rgbaf16, but `fmt` is bgra8, rgba8 or rgba16f.
    // Every frame has seq (its number), w, h, bottomUp (the first row is the lowest), cs (srgb, linear or p3),
    // tUs (when it was sent, in microseconds since 1970) and meta (a text of the producer's own).
    // `alpha`, in kPool and kCpuFrame, is premultiplied (the colours are multiplied with their alpha; also when it is missing)
    // or straight. What is multiplied are the values as they are stored, after the curve of the colour space.
    // On Linux also `node`, the render node of its graphics card, if it knows it.
    kHello = 1,     // v, vmax, pid, adapter, luid (hexadecimal), vendor, device, caps, capsMask, format
    // The pictures of the slots, in place of those of the pool before: gen (its number), w, h, format, colorSpace, alpha and
    //   Direct3D 11: handles, NT handles of the main process
    //   IOSurface, dma-buf: fourcc (the pixel format of the IOSurfaces, the DRM format of the dma-bufs), modifier (that of
    //   DRM, as hexadecimal text; 0 is linear) and buffers, the {stride, offset} of each slot in bytes. One plane each.
    // The main process answers a pool that it cannot use with kSetMode.
    kPool = 2,
    // gen, slot and those of every frame: a slot of the pool, in use until its Release. The picture is finished, unless
    // `fence` is true: then a sync_file comes beside it, and the main process waits for that before it reads the picture.
    kFrame = 3,
    kCpuFrame = 4,  // fmt, alpha and those of every frame; the binary tail is the rows without padding
    kApp = 5,
    kStats = 6,     // presented, misses, bytes, gen, cpuMs, gpuWaitMs, cpu
    kLog = 7,       // text
    // mode ("texture" for all shared paths, or "cpu"), gen, and `why` if there is something to say: the answer to
    // kSetMode, or CPU frames in place of shared ones.
    kMode = 8,
    // From the main process. The producer reads no payload of kReady, kQuit and kStatsReq.
    // kRelease: its graphics card reads the slot no more. Also for a frame that it never drew or could not import.
    kWelcome = 101, kRelease = 102, kInput = 103, kResize = 104,  // the structs above
    kVisibility = 105,  // u8, 0 for a hidden window
    kReady = 106,       // a frame was drawn and the next one is wanted
    kAppIn = 107,       // the app's bytes
    // u8, 1 for CPU frames, then a text for the producer's log: why. The producer sends the current picture again.
    kSetMode = 108,
    kQuit = 109,
    kStatsReq = 111,    // answered with kStats
};

}  // namespace hvp::proto
