#pragma once

#include <cstdint>
#include <string_view>

namespace dusk::mods {

class ModLoader {
public:
    static ModLoader& instance() {
        static ModLoader s_instance;
        return s_instance;
    }

    void init() {}
    void tick() {}
    void shutdown() {}
    [[nodiscard]] bool initialized() const noexcept { return true; }
    [[nodiscard]] uint64_t generation() const noexcept { return 0; }
};

} // namespace dusk::mods
