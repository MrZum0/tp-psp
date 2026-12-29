/*
 * psp_profile_lst.cpp
 * Weak-symbol wrapper around Twilight Princess's `f_pc_profile_lst.cpp` plus a safe
 * no-op fallback actor (`g_profile_PSP_STUB_ACTOR`) for any REL actor not statically linked.
 *
 * Every DOLZEL scene/process AND every compiled REL actor automatically overrides its
 * weak reference in `g_fpcPfLst_ProfileList[]` at link time, while unlinked REL actors
 * resolve to `nullptr` and safely route to `tp_psp_get_stub_actor_profile()` instead of
 * dereferencing a null pointer.
 */

#include <dolphin/os.h>
#include "SSystem/SComponent/c_phase.h"
#include "f_op/f_op_actor.h"
#include "f_op/f_op_camera.h"
#include "f_op/f_op_kankyo.h"
#include "f_op/f_op_msg_mng.h"
#include "f_op/f_op_overlap.h"
#include "f_op/f_op_scene.h"
#include "f_pc/f_pc_name.h"
#include "f_pc/f_pc_profile.h"

namespace {

static int psp_stub_actor_create(void*) { return cPhs_COMPLEATE_e; }
static int psp_stub_actor_delete(void*) { return 1; }
static int psp_stub_actor_execute(void*) { return 1; }
static int psp_stub_actor_draw(void*) { return 1; }
static int psp_stub_actor_is_delete(void*) { return 0; }

static actor_method_class l_pspStubActorMethods = {
    {
        (process_method_func)psp_stub_actor_create,
        (process_method_func)psp_stub_actor_delete,
        (process_method_func)psp_stub_actor_execute,
        (process_method_func)psp_stub_actor_is_delete,
        (process_method_func)psp_stub_actor_draw,
    },
};

static actor_process_profile_definition g_profile_PSP_STUB_ACTOR = {
    fpcLy_CURRENT_e,
    7,
    fpcPi_CURRENT_e,
    0,
    &g_fpcLf_Method.base,
    sizeof(fopAc_ac_c),
    0,
    0,
    &g_fopAc_Method.base,
    0,
    &l_pspStubActorMethods,
    0,
    fopAc_ACTOR_e,
    fopAc_CULLBOX_0_e,
};

static bool g_loggedMissingProf[fpcNm_MAX_NUM]{};
static u32 g_missingProfCount = 0;

} // namespace

process_profile_definition DUSK_CONST* tp_psp_get_stub_actor_profile(s16 i_profname) {
    if (i_profname >= 0 && i_profname < fpcNm_MAX_NUM && !g_loggedMissingProf[i_profname]) {
        g_loggedMissingProf[i_profname] = true;
        ++g_missingProfCount;
        OSReport("[REL] Unlinked actor profile #%d -> safe PSP stub (%u unique missing)\n",
                 static_cast<int>(i_profname), static_cast<unsigned>(g_missingProfCount));
    }
    return &g_profile_PSP_STUB_ACTOR.base.base;
}

extern "C" u32 tp_psp_get_missing_actor_count(void) {
    return g_missingProfCount;
}

/* Declare all upstream profile entries as weak externs so any linked DOLZEL/REL object
 * automatically binds into g_fpcPfLst_ProfileList[] and unlinked RELs become nullptr. */
#undef DUSK_GAME_EXTERN
#define DUSK_GAME_EXTERN extern __attribute__((weak))
#include "f_pc/f_pc_profile_lst.cpp"
