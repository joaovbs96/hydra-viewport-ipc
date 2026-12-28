// What every platform does with its pools. A Pool has gen, w, h, fmt, retiredAt (in milliseconds) and slots, each with
// `free`: neither the app nor the main process uses it. The caller holds the surface's lock.
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "hydra_viewport_producer.h"

namespace hvp::detail {

// The next free slot, described in *out except for its memory, or null. The search starts at `next`, behind the last
// slot taken, so a slot just returned is not reused first.
template <class Pool>
auto FindFreeSlot(Pool& pool, uint32_t& next, Slot* out) -> decltype(pool.slots.data())
{
    for (size_t i = 0; i < pool.slots.size(); ++i) {
        const size_t k = (i + next) % pool.slots.size();
        if (!pool.slots[k].free) continue;
        next = uint32_t(k + 1);
        out->index = int(k);
        out->gen = pool.gen;
        out->width = pool.w;
        out->height = pool.h;
        out->format = pool.fmt;
        return &pool.slots[k];
    }
    return nullptr;
}

template <class Pool>
void FreeSlot(const std::shared_ptr<Pool>& current, const std::vector<std::shared_ptr<Pool>>& retired, uint32_t gen, int slot)
{
    std::shared_ptr<Pool> p = (current && current->gen == gen) ? current : nullptr;
    if (!p) for (auto& r : retired) if (r->gen == gen) p = r;
    if (p && slot >= 0 && size_t(slot) < p->slots.size()) p->slots[slot].free = true;
}

// Milliseconds that a replaced pool stays. The main process may not have opened its textures yet, also when no slot is
// in use; after the second time the pool goes even if a slot never came back.
constexpr uint64_t kRetiredMs = 300, kRetiredLimitMs = 2000;

// Takes the replaced pools out whose time is over.
template <class Pool>
std::vector<std::shared_ptr<Pool>> TakeOldPools(std::vector<std::shared_ptr<Pool>>& retired, uint64_t now)
{
    std::vector<std::shared_ptr<Pool>> old;
    for (auto it = retired.begin(); it != retired.end();) {
        const bool allFree = std::all_of((*it)->slots.begin(), (*it)->slots.end(), [](const auto& s) { return s.free; });
        const uint64_t age = now - (*it)->retiredAt;
        if ((allFree && age > kRetiredMs) || age > kRetiredLimitMs) { old.push_back(*it); it = retired.erase(it); }
        else ++it;
    }
    return old;
}

}  // namespace hvp::detail
