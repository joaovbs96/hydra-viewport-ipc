#pragma once
#include <string>
#include <vector>

// Float image of 1 to 4 channels (top-down). `format`: a name or an ending that OpenImageIO knows (exr for linear data).
void WriteFloatImage(std::string const &file, std::string const &format, std::vector<float> const &px, int w, int h, int channels);
// RGBA with premultiplied colour to straight alpha; a = 0 carries no colour.
void Unpremultiply(std::vector<float> &rgba);
// Alpha 1: premultiplied colour then reads as over black.
void MakeOpaque(std::vector<float> &rgba);
// 8 bit image of 1 to 4 channels (top-down), values clamped to 0-1 and not encoded (PNG of display pixels).
// Alpha is straight.
void WriteUnorm8Image(std::string const &file, std::string const &format, std::vector<float> const &px, int w, int h, int channels);
