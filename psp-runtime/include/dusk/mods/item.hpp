#pragma once

#include <dolphin/types.h>
#include <cstdint>

namespace dusk::mods {

struct ItemCheckResult {
    int itemNo;
    bool overridden = false;
};

inline ItemCheckResult item_check_commit(const char*, int itemNo, void* = nullptr) {
    return ItemCheckResult{itemNo, false};
}
inline int item_check(const char*, int itemNo, void* = nullptr) { return itemNo; }
inline const char* item_give_tag(const char* name) { return name; }

struct BossItemActorSpeeds {
    f32 f = 0.0f;
    f32 y = 0.0f;
};
inline void set_boss_item_actor_speeds(f32, f32) {}
inline BossItemActorSpeeds get_boss_item_actor_speeds() { return {}; }

} // namespace dusk::mods
