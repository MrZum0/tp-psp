#pragma once
#include <dolphin/types.h>
#include <string>

struct process_profile_definition;
struct dStage_objectNameInf;

namespace dusk::mods::svc::actor_impl {
inline process_profile_definition* get_profile_from_proc_name(s16) { return nullptr; }
inline dStage_objectNameInf* get_stageinfo_from_full_name(const std::string&) { return nullptr; }
inline const char* get_full_name_from_proc_name(s16) { return ""; }
} // namespace dusk::mods::svc::actor_impl
