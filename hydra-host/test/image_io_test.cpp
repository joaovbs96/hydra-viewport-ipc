// Pictures written as the save command writes them, read back with OpenImageIO.
#include "image_io.h"
#include "temp_folder.h"

#include <OpenImageIO/imageio.h>

#include <cmath>
#include <cstdio>
#include <limits>
#include <stdexcept>

static int failed = 0;
static void Check(bool ok, char const *what)
{
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++failed;
}

static std::vector<float> Read(std::string const &file, int *channels, std::string *format = nullptr)
{
    auto in = OIIO::ImageInput::open(file);
    if (!in) return {};
    if (format) *format = in->format_name();
    *channels = in->spec().nchannels;
    std::vector<float> px((size_t)in->spec().image_pixels() * *channels);
    if (!in->read_image(0, 0, 0, *channels, OIIO::TypeDesc::FLOAT, px.data())) return {};
    return px;
}

static void Run(std::filesystem::path const &folder)
{
    auto file = [&](char const *name) { return (folder / name).string(); };
    const float nan = std::numeric_limits<float>::quiet_NaN(), inf = std::numeric_limits<float>::infinity();
    int n = 0;

    // Two pixels, premultiplied: half covered, and values that no 8 bit picture has.
    std::vector<float> px = {0.25f, 0.125f, 0.0f, 0.5f, nan, inf, -1.0f, 1.0f};
    WriteFloatImage(file("a.exr"), "exr", px, 2, 1, 4);
    std::vector<float> got = Read(file("a.exr"), &n);
    Check(n == 4 && got.size() == 8 && got[0] == 0.25f && got[3] == 0.5f && std::isnan(got[4]) && got[5] == inf, "an EXR keeps the values");

    Unpremultiply(px);
    Check(px[0] == 0.5f && px[1] == 0.25f && px[3] == 0.5f, "straight colour");
    WriteUnorm8Image(file("a.png"), "png", px, 2, 1, 4);
    got = Read(file("a.png"), &n);
    // OpenImageIO hands out premultiplied colour.
    Check(n == 4 && got.size() == 8 && std::fabs(got[0] - 0.25f) < 0.005f && std::fabs(got[3] - 0.5f) < 0.005f, "a PNG keeps its alpha");
    Check(got.size() == 8 && got[4] == 0 && got[5] == 1 && got[6] == 0, "a PNG clamps, and shows 0 for what is no number");

    MakeOpaque(px);
    WriteUnorm8Image(file("a.jpg"), "jpg", px, 2, 1, 4);
    got = Read(file("a.jpg"), &n);
    Check(n == 3 && got.size() == 6, "a JPEG has no alpha");

    std::string format;
    WriteFloatImage(file("b.png"), "exr", px, 2, 1, 4);
    Check(Read(file("b.png"), &n, &format).size() == 8 && format == "openexr", "the format decides, not another ending");
    WriteUnorm8Image(file("b"), "png", px, 2, 1, 4);
    Check(Read(file("b"), &n, &format).size() == 8 && format == "png", "a name without an ending will do");

    bool refused = false;
    try { WriteFloatImage(file("missing/a.exr"), "exr", px, 2, 1, 4); } catch (std::runtime_error const &e) { refused = *e.what() != 0; }
    Check(refused, "a file that cannot be written gives the reason");
}

int main()
{
    TempFolder const folder("hydra_viewport_host_image_io_test");
    try {
        Run(folder.path);
    } catch (std::exception const &e) {
        Check(false, e.what());
    }
    return failed ? 1 : 0;
}
