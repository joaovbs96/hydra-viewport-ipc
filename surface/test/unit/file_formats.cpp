// What a main process can import when files stand in for dma-bufs, in place of formats_linux.cpp.
#include "../../electron/native/share.h"

std::vector<hvp::share::ImportFormat> hvp::share::ImportFormats(const std::string& node, std::string* error)
{
    if (node == "/dev/dri/test") return {{0x34325241, 0}, {0x34325241, 0x0100000000000001}, {0x34324241, 0}};  // ARGB8888, ABGR8888
    *error = "no card " + node;
    return {};
}
