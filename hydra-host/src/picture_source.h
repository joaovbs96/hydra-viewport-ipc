// Linux: the pictures that the host shares with the main process, for the viewport surface.
#pragma once
#include "dmabuf_pictures.h"
#include "hydra_viewport_producer.h"

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

class PictureSource final : public hvp::BufferSource {
public:
    // `makeCurrent` makes the OpenGL context current, and the context itself at its first call. It gives false when there is
    // none, or when the renderer's pictures are not textures of it.
    explicit PictureSource(std::function<bool()> makeCurrent) : _makeCurrent(std::move(makeCurrent)) {}

    Kind BufferKind() const override { return Kind::Dmabuf; }
    std::string RenderNode() const override { return _makeCurrent() ? DmabufPictures::RenderNode() : std::string(); }
    bool Make(uint32_t gen, uint32_t width, uint32_t height, hvp::PixelFormat format, uint32_t count,
              std::vector<hvp::ImportFormat> const &formats, hvp::SharedPictures *out, std::string *error) override
    {
        if (format != hvp::PixelFormat::Bgra8) { *error = "only pictures of the format bgra8 can be shared"; return false; }
        if (!_makeCurrent()) { *error = "the renderer does not draw with OpenGL"; return false; }
        if (!_pictures) {
            std::vector<DmabufFormat> theirs;
            for (hvp::ImportFormat const &f : formats) theirs.push_back({f.fourcc, f.modifier});
            // The library has compared the graphics cards.
            _pictures = DmabufPictures::Create(DmabufPictures::RenderNode(), theirs, error);
            if (!_pictures) return false;
        }
        std::unique_ptr<DmabufPool> pool = _pictures->MakePool(width, height, count, error);
        if (!pool) return false;
        out->fourcc = pool->Format().fourcc;
        out->modifier = pool->Format().modifier;
        for (DmabufPool::Picture const &p : pool->Pictures()) {
            hvp::SharedBuffer b;
            b.fd = p.fd.Get();
            b.stride = p.stride;
            b.offset = p.offset;
            out->buffers.push_back(b);
        }
        _pools[gen] = std::move(pool);
        return true;
    }
    // Without the context the pools wait for the next call: they hold objects of it.
    void Drop(uint32_t gen) override
    {
        _dropped.push_back(gen);
        if (!_makeCurrent()) return;
        for (uint32_t const g : _dropped) _pools.erase(g);
        _dropped.clear();
    }

    // Copies an OpenGL texture into the slot's picture. `fence` as DmabufPictures::Copy has it.
    bool Copy(unsigned texture, hvp::Slot const &slot, UniqueFd *fence, std::string *why)
    {
        auto const pool = _pools.find(slot.gen);
        if (pool == _pools.end()) { *why = "the pool of the picture is gone"; return false; }
        if (!_makeCurrent()) { *why = "the renderer does not draw with OpenGL"; return false; }
        return _pictures->Copy(texture, *pool->second, uint32_t(slot.index), fence, why);
    }

    // Lets go of everything, before the context goes.
    void Close()
    {
        if (!_pictures || !_makeCurrent()) return;
        _pools.clear();
        _pictures.reset();
    }

private:
    std::function<bool()> _makeCurrent;
    std::unique_ptr<DmabufPictures> _pictures;
    std::map<uint32_t, std::unique_ptr<DmabufPool>> _pools;
    std::vector<uint32_t> _dropped;  // pools that go with the next call that has the context
};
