// PictureSource without a graphics card: stand-ins for the pictures, and an OpenGL context that comes and goes.
#include "picture_source.h"

#include <unistd.h>

#include <cstdio>

namespace {
int pools = 0;  // that exist
bool ok = true;

void Check(bool is, char const *what)
{
    std::fprintf(stderr, "%s: %s\n", is ? "ok" : "FAILED", what);
    ok = ok && is;
}
}  // namespace

UniqueFd::~UniqueFd() { if (_fd >= 0) close(_fd); }

struct DmabufPool::Impl { std::vector<Picture> pictures; };
DmabufPool::DmabufPool() : _i(std::make_unique<Impl>()) { ++pools; }
DmabufPool::~DmabufPool() { --pools; }
DmabufFormat DmabufPool::Format() const { return {}; }
std::vector<DmabufPool::Picture> const &DmabufPool::Pictures() const { return _i->pictures; }

struct DmabufPictures::Impl {};
DmabufPictures::DmabufPictures() = default;
DmabufPictures::~DmabufPictures() = default;
std::string DmabufPictures::RenderNode() { return {}; }
std::unique_ptr<DmabufPictures> DmabufPictures::Create(std::string const &, std::vector<DmabufFormat> const &, std::string *)
{
    return std::unique_ptr<DmabufPictures>(new DmabufPictures);
}
std::unique_ptr<DmabufPool> DmabufPictures::MakePool(uint32_t, uint32_t, uint32_t, std::string *)
{
    return std::unique_ptr<DmabufPool>(new DmabufPool);
}
bool DmabufPictures::Copy(unsigned, DmabufPool &, uint32_t, UniqueFd *, std::string *) { return true; }

int main()
{
    bool context = true;
    PictureSource source([&] { return context; });
    std::string error;
    auto const make = [&](uint32_t gen) {
        hvp::SharedPictures made;
        return source.Make(gen, 64, 48, hvp::PixelFormat::Bgra8, 3, {}, &made, &error);
    };
    hvp::Slot slot;
    slot.index = 0;
    slot.gen = 1;
    UniqueFd fence;
    Check(make(1) && make(2) && make(3) && source.Copy(1, slot, &fence, &error) && error.empty(), "pictures are made and filled");
    context = false;
    Check(!source.Copy(1, slot, &fence, &error) && !error.empty(), "a copy without the context says why");
    source.Drop(1);
    Check(pools == 3, "no pool goes without the context");
    context = true;
    source.Drop(2);
    Check(pools == 1, "it goes with the next one");
    source.Close();
    Check(pools == 0, "nothing stays after the end");
    return ok ? 0 : 1;
}
