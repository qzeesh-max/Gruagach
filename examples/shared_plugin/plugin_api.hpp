#pragma once

#include "gruagach/gruagach.hpp"

#include <cstdint>

namespace sample_plugin {

struct PluginPacket {
    int id = 0;
    GC_PTR(PluginPacket) next = nullptr;
};

using RegisterFn = void (*)() noexcept;
using UnregisterFn = void (*)() noexcept;
using MakeGraphFn = PluginPacket* (*)(int base_id) noexcept;
using MakeGarbageFn = void (*)(int base_id) noexcept;
using GetCachedIdFn = int (*)() noexcept;

}  // namespace sample_plugin
