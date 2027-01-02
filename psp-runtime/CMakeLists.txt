cmake_minimum_required(VERSION 3.25)
project(tp_psp_runtime LANGUAGES C CXX ASM)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(TP_REPO_ROOT "${CMAKE_CURRENT_LIST_DIR}/..")
set(DUSKLIGHT_ROOT "${TP_REPO_ROOT}/vendor/dusklight" CACHE PATH "Path to TwilitRealm/dusklight checkout")
set(AURORA_ROOT "${TP_REPO_ROOT}/vendor/aurora" CACHE PATH "Path to encounter/aurora checkout")
set(RUST_ACCEL_LIB "${CMAKE_CURRENT_LIST_DIR}/rust-accel/build/libtp_psp_accel.a" CACHE FILEPATH "Prebuilt Rust VFPU staticlib")

option(TP_PSP_LINK_FULL_DUSKLIGHT "Compile and link full upstream Dusklight engine (JSYSTEM + SSYSTEM + DOLZEL + Z2AudioLib)" ON)
option(TP_PSP_BUILD_ALL_RELS "Also compile and statically link all 756 Twilight Princess REL actor modules" ON)

# Common PSP Allegrex GCC flags:
# -Os keeps code footprint tight for 64 MiB PSP; -G0 avoids GP-relative overflow;
# -fsigned-char matches PowerPC char signedness; -ffunction-sections/-fdata-sections
# enables --gc-sections dead-code stripping.
set(TP_PSP_COMMON_FLAGS
    -Os
    -G0
    -fsigned-char
    -fsingle-precision-constant
    -fno-math-errno
    -fno-trapping-math
    -ffunction-sections
    -fdata-sections
    -Wno-multichar
    -Wno-trigraphs
    -Wno-deprecated-declarations
    -Wno-unused-parameter
    -Wno-unused-variable
    -Wno-unused-function
    -Wno-sign-compare
    -Wno-write-strings
    -Wno-format
    -Wno-missing-field-initializers
    -Wno-switch
    -Wno-reorder
    -Wno-narrowing
    -Wno-parentheses
    -Wno-overloaded-virtual
    -Wno-delete-non-virtual-dtor
    -Wno-nonnull-compare
    -Wno-type-limits
    -Wno-address
    -Wno-strict-aliasing
    -Wno-class-memaccess
    -Wno-stringop-truncation
    -Wno-stringop-overflow
    -Wno-array-bounds
    -Wno-maybe-uninitialized
    -Wno-attributes
    -Wno-invalid-offsetof
)

set(TP_PSP_COMPILE_DEFS
    DUSK_BUILDING_GAME=1
    TARGET_PC=1
    TARGET_PSP=1
    _PSP_FW_VERSION=600
    WIDESCREEN_SUPPORT=1
    AVOID_UB=1
    VERSION=0
    MTX_USE_PS=1
    PARTIAL_DEBUG=1
    NDEBUG=1
    NDEBUG_DEFINED=1
    DEBUG_DEFINED=0
    DEBUG=0
)

# High-priority PSP override headers MUST appear BEFORE vendor/dusklight and vendor/aurora!
set(TP_PSP_INCLUDE_DIRS
    "${CMAKE_CURRENT_LIST_DIR}/include"
    "${CMAKE_CURRENT_LIST_DIR}/include/dolphin"
    "${CMAKE_CURRENT_LIST_DIR}/rust-accel/include"
    "${DUSKLIGHT_ROOT}/include"
    "${DUSKLIGHT_ROOT}/assets/GZ2E01"
    "${DUSKLIGHT_ROOT}/libs/JSystem/include"
    "${AURORA_ROOT}/include/dolphin"
    "${AURORA_ROOT}/include"
    "${DUSKLIGHT_ROOT}/sdk/include"
    "${DUSKLIGHT_ROOT}/src"
)

# -------------------------------------------------------------------------
# 1. Sony PSP Dolphin / Aurora Hardware Backend
# -------------------------------------------------------------------------
add_library(aurora_psp STATIC
    aurora-psp/mtx_psp.cpp
    aurora-psp/dvd_psp.cpp
    aurora-psp/os_psp.cpp
    aurora-psp/pad_psp.cpp
    aurora-psp/vi_psp.cpp
    aurora-psp/card_psp.cpp
    aurora-psp/audio_psp.cpp
    aurora-psp/gx_psp.cpp
    aurora-psp/gd_psp.cpp
    aurora-psp/me_psp.cpp
    aurora-psp/me_worker_psp.cpp
    aurora-psp/aurora_psp.cpp
    aurora-psp/psp_hud.cpp
)
target_include_directories(aurora_psp PUBLIC ${TP_PSP_INCLUDE_DIRS})
target_compile_definitions(aurora_psp PUBLIC ${TP_PSP_COMPILE_DEFS})
target_compile_options(aurora_psp PRIVATE ${TP_PSP_COMMON_FLAGS} -O3 -fno-math-errno -fno-trapping-math -fomit-frame-pointer -funroll-loops)
# Bare-metal Media Engine worker MUST be strictly free of C++ exceptions/RTTI and VFPU instructions!
set_source_files_properties(
    aurora-psp/me_worker_psp.cpp
    PROPERTIES COMPILE_OPTIONS "-O2;-G0;-mhard-float;-fno-exceptions;-fno-rtti;-fno-math-errno;-fno-trapping-math;-fomit-frame-pointer"
)

# -------------------------------------------------------------------------
# 2. Full Upstream TwilitRealm/dusklight Engine (JSYSTEM + SSYSTEM + DOLZEL + Z2AudioLib)
# -------------------------------------------------------------------------
if (TP_PSP_LINK_FULL_DUSKLIGHT AND EXISTS "${DUSKLIGHT_ROOT}/files.cmake")
    include("${CMAKE_CURRENT_LIST_DIR}/cmake/ImportDusklightFiles.cmake")
    tp_import_dusklight_files("${DUSKLIGHT_ROOT}")

    # Curated core gameplay REL actors required from Title Screen through Ordon/Hyrule gameplay
    set(TP_PSP_ESSENTIAL_RELS
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_title.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_bg.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_bg_obj.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_set_bgobj.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_vrbox.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_vrbox2.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_midna.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_dmidna.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_horse.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_demo00.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_demo_item.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_movie_player.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_grass.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_door_knob00.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_door_shutter.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_door_dbdoor00.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_dshutter.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_tbox.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_tbox2.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_scene_exit.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_scene_exit2.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_suspend.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_disappear.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_ep.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_hitobj.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_path_line.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_arrow.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_boomerang.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_nbomb.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_crod.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_spinner.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_mg_rod.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_obj_life_container.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_obj_yousei.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_obj_carry.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_obj_movebox.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_obj_swpush.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_tag_attention.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_tag_camera.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_tag_chkpoint.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_tag_event.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_tag_evt.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_tag_evtarea.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_tag_evtmsg.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_tag_howl.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_tag_kmsg.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_tag_lantern.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_tag_mist.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_tag_msg.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_tag_push.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_tag_telop.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_tag_gstart.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_tag_setrestart.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_tag_chgrestart.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_kytag00.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_kytag04.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_kytag05.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_kytag10.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_kytag11.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_kytag14.cpp"
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_kytag17.cpp"
    )

    if (TP_PSP_BUILD_ALL_RELS)
        set(TP_PSP_SELECTED_RELS ${DUSKLIGHT_REL_SOURCES})
    else ()
        set(TP_PSP_SELECTED_RELS ${TP_PSP_ESSENTIAL_RELS})
    endif ()

    # JSystem + SSystem + Dolphin GF
    add_library(dusklight_jsystem STATIC
        ${DUSKLIGHT_JSYSTEM_SOURCES}
        ${DUSKLIGHT_SSYSTEM_SOURCES}
        ${DUSKLIGHT_DOLPHIN_SOURCES}
        "${DUSKLIGHT_ROOT}/src/helpers/batch.cpp"
        "${DUSKLIGHT_ROOT}/src/helpers/cast.cpp"
        "${DUSKLIGHT_ROOT}/src/helpers/offset_ptr.cpp"
        "${DUSKLIGHT_ROOT}/src/helpers/string.cpp"
        "${DUSKLIGHT_ROOT}/src/dusk/extras.c"
        "${DUSKLIGHT_ROOT}/src/dusk/audio/Adpcm.cpp"
        "${DUSKLIGHT_ROOT}/src/dusk/audio/DuskDsp.cpp"
    )
    target_include_directories(dusklight_jsystem PUBLIC ${TP_PSP_INCLUDE_DIRS})
    target_compile_definitions(dusklight_jsystem PUBLIC ${TP_PSP_COMPILE_DEFS} TP_PSP_FULL_ENGINE=1)
    target_compile_options(dusklight_jsystem PRIVATE
        ${TP_PSP_COMMON_FLAGS}
        $<$<COMPILE_LANGUAGE:CXX>:SHELL:-include tp_psp_preinclude.h>
    )
    # Hyper-optimize hot rendering, animation, math, heap, and DSP translation units at -O2
    # while keeping cold init/menu/756-REL modules at -Os so the PRX stays compact in 64 MiB RAM!
    # Keep DSP/audio strictly free of -ffinite-math-only/-ffast-math so NaN/Inf guards stay exact.
    set(TP_PSP_HOT_DSP_FILES
        "${DUSKLIGHT_ROOT}/src/dusk/audio/Adpcm.cpp"
        "${DUSKLIGHT_ROOT}/src/dusk/audio/DuskDsp.cpp"
    )
    set_source_files_properties(
        ${TP_PSP_HOT_DSP_FILES}
        PROPERTIES COMPILE_OPTIONS "-O2;-fno-math-errno;-fno-trapping-math;-fomit-frame-pointer"
    )
    set(TP_PSP_HOT_JSYSTEM_FILES "")
    foreach(_f ${DUSKLIGHT_JSYSTEM_SOURCES} ${DUSKLIGHT_SSYSTEM_SOURCES})
        if(_f MATCHES "/J3DGraphBase/|/J3DGraphAnimator/|/J2DGraph/|/JParticle/|/JMath/|/SComponent/c_m3d|/SComponent/c_bg_s|/JAudio2/JAS|/JAudio2/JAI|/JKernel/JKRHeap\\.cpp$|/JKernel/JKRExpHeap\\.cpp$|/JKernel/JKRSolidHeap\\.cpp$|/JKernel/JKRDecomp\\.cpp$|/JKernel/JKRDvdRipper\\.cpp$|/JUtility/JUTResFont\\.cpp$")
            list(APPEND TP_PSP_HOT_JSYSTEM_FILES "${_f}")
        endif()
    endforeach()
    set_source_files_properties(
        ${TP_PSP_HOT_JSYSTEM_FILES}
        PROPERTIES COMPILE_OPTIONS "-O2;-fno-math-errno;-fno-trapping-math;-fomit-frame-pointer"
    )

    # DOLZEL + Z2AudioLib + Dusk settings + Profile Table as OBJECT library so all 24
    # DOLZEL scene/overlap profiles (LOGO_SCENE, NAME_SCENE, ROOM_SCENE, OVERLAP0..11, etc.)
    # bind strongly into g_fpcPfLst_ProfileList[] with zero weak/missing scenes!
    add_library(dusklight_dolzel OBJECT
        ${DUSKLIGHT_DOLZEL_SOURCES}
        ${DUSKLIGHT_Z2AUDIO_SOURCES}
        "${DUSKLIGHT_ROOT}/src/d/actor/d_a_alink_dusk.cpp"
        "${DUSKLIGHT_ROOT}/src/dusk/settings.cpp"
        "${DUSKLIGHT_ROOT}/src/dusk/layout.cpp"
        dusk-psp/psp_profile_lst.cpp
        dusk-psp/dusk_psp_services.cpp
    )
    target_include_directories(dusklight_dolzel PUBLIC ${TP_PSP_INCLUDE_DIRS})
    target_compile_definitions(dusklight_dolzel PUBLIC ${TP_PSP_COMPILE_DEFS} TP_PSP_FULL_ENGINE=1)
    target_compile_options(dusklight_dolzel PRIVATE
        ${TP_PSP_COMMON_FLAGS}
        $<$<COMPILE_LANGUAGE:CXX>:SHELL:-include tp_psp_preinclude.h>
    )
    set(TP_PSP_HOT_DOLZEL_FILES "")
    foreach(_f ${DUSKLIGHT_DOLZEL_SOURCES} ${DUSKLIGHT_Z2AUDIO_SOURCES} "${DUSKLIGHT_ROOT}/src/d/actor/d_a_alink_dusk.cpp")
        if(_f MATCHES "/m_Do_mtx\\.cpp$|/m_Do_graphic\\.cpp$|/m_Do_ext\\.cpp$|/m_Do_lib\\.cpp$|/d_drawlist\\.cpp$|/d_com_inf_game\\.cpp$|/d_kankyo\\.cpp$|/d_kankyo_wether\\.cpp$|/d_kankyo_rain\\.cpp$|/d_bg_s|/d_bg_w|/d_cc_s\\.cpp$|/d_cc_d\\.cpp$|/d_cc_mass_s\\.cpp$|/d_cam_param|/d_camera\\.cpp$|/d_s_play\\.cpp$|/d_stage\\.cpp$|/d_a_alink|/d_a_npc\\.cpp$|/d_meter2_draw\\.cpp$|/d_msg_object\\.cpp$|/d_particle\\.cpp$|/f_pc/|/f_op/|/f_ap/|/Z2AudioLib/")
            list(APPEND TP_PSP_HOT_DOLZEL_FILES "${_f}")
        endif()
    endforeach()
    set_source_files_properties(
        ${TP_PSP_HOT_DOLZEL_FILES}
        PROPERTIES COMPILE_OPTIONS "-O2;-fno-math-errno;-fno-trapping-math;-fomit-frame-pointer"
    )

    # REL Actor Modules as OBJECT library so every compiled actor's strong g_profile_*
    # overrides its weak reference in g_fpcPfLst_ProfileList[] directly at link time!
    add_library(dusklight_rels OBJECT
        ${TP_PSP_SELECTED_RELS}
    )
    target_include_directories(dusklight_rels PUBLIC ${TP_PSP_INCLUDE_DIRS})
    target_compile_definitions(dusklight_rels PUBLIC ${TP_PSP_COMPILE_DEFS} TP_PSP_FULL_ENGINE=1)
    target_compile_options(dusklight_rels PRIVATE
        ${TP_PSP_COMMON_FLAGS}
        $<$<COMPILE_LANGUAGE:CXX>:SHELL:-include tp_psp_preinclude.h>
    )
    set(TP_PSP_HOT_REL_FILES "")
    foreach(_f ${TP_PSP_SELECTED_RELS})
        if(_f MATCHES "/d_a_grass\\.cpp$|/d_a_bg\\.cpp$|/d_a_bg_obj\\.cpp$|/d_a_horse\\.cpp$|/d_a_midna\\.cpp$|/d_a_npc")
            list(APPEND TP_PSP_HOT_REL_FILES "${_f}")
        endif()
    endforeach()
    set_source_files_properties(
        ${TP_PSP_HOT_REL_FILES}
        PROPERTIES COMPILE_OPTIONS "-O2;-fno-math-errno;-fno-trapping-math;-fomit-frame-pointer"
    )
endif ()

# -------------------------------------------------------------------------
# 3. Main PSP Executable (`tp_psp.elf` -> `tp_psp.prx` -> `EBOOT.PBP`)
# -------------------------------------------------------------------------
add_executable(tp_psp
    dusk-psp/dusk_psp.cpp
    dusk-psp/m_Do_main_psp.cpp
    $<$<TARGET_EXISTS:dusklight_dolzel>:$<TARGET_OBJECTS:dusklight_dolzel>>
    $<$<TARGET_EXISTS:dusklight_rels>:$<TARGET_OBJECTS:dusklight_rels>>
)
target_include_directories(tp_psp PRIVATE ${TP_PSP_INCLUDE_DIRS})
target_compile_definitions(tp_psp PRIVATE ${TP_PSP_COMPILE_DEFS})
target_compile_options(tp_psp PRIVATE ${TP_PSP_COMMON_FLAGS})
target_link_options(tp_psp PRIVATE -Wl,--gc-sections)

if (TARGET dusklight_jsystem)
    target_compile_definitions(tp_psp PRIVATE TP_PSP_FULL_ENGINE=1)
    target_link_libraries(tp_psp PRIVATE
        -Wl,--start-group
        dusklight_jsystem
        aurora_psp
        -Wl,--end-group
    )
else ()
    target_link_libraries(tp_psp PRIVATE aurora_psp)
endif ()

target_link_libraries(tp_psp PRIVATE
    "${RUST_ACCEL_LIB}"
    pspgu
    pspgum
    pspge
    pspdisplay
    pspctrl
    pspaudio
    psppower
    psprtc
    psputility
    pspdebug
    m
)

if (COMMAND create_pbp_file)
    create_pbp_file(
        TARGET tp_psp
        TITLE "Twilight Princess PSP"
        VERSION "00.80"
        MEMSIZE 1
        OUTPUT_DIR "${CMAKE_BINARY_DIR}"
        BUILD_PRX
    )
endif ()

# -------------------------------------------------------------------------
# 4. Kernel Hardware Bridge PRX (`tp_hwbridge.prx`: 4 MiB eDRAM + Media Engine)
#    Built alongside EBOOT.PBP for physical PSP-1000/2000/3000/Go CFW hardware.
# -------------------------------------------------------------------------
find_program(PSP_GCC_EXECUTABLE psp-gcc)
find_program(PSP_PRXGEN_EXECUTABLE psp-prxgen)
find_program(PSP_FIXUP_IMPORTS_EXECUTABLE psp-fixup-imports)
if (PSP_GCC_EXECUTABLE AND PSP_PRXGEN_EXECUTABLE AND PSP_FIXUP_IMPORTS_EXECUTABLE)
    get_filename_component(_PSPDEV_BIN_DIR "${PSP_GCC_EXECUTABLE}" DIRECTORY)
    get_filename_component(_PSPDEV_ROOT "${_PSPDEV_BIN_DIR}" DIRECTORY)
    add_custom_command(
        OUTPUT "${CMAKE_BINARY_DIR}/tp_hwbridge.prx"
        COMMAND "${PSP_GCC_EXECUTABLE}"
            -Os -G0 -Wall -D_PSP_FW_VERSION=600
            -I"${_PSPDEV_ROOT}/psp/sdk/include"
            -I"${CMAKE_CURRENT_LIST_DIR}/hwbridge"
            -c "${CMAKE_CURRENT_LIST_DIR}/hwbridge/tp_hwbridge.c"
            -o "${CMAKE_BINARY_DIR}/tp_hwbridge.o"
        COMMAND "${PSP_GCC_EXECUTABLE}"
            -nostartfiles -Wl,-q
            -Wl,-T"${_PSPDEV_ROOT}/psp/sdk/lib/linkfile.prx"
            -Wl,-zmax-page-size=128
            -L"${_PSPDEV_ROOT}/psp/sdk/lib"
            "${CMAKE_BINARY_DIR}/tp_hwbridge.o"
            -lpspge -lpspkernel
            -o "${CMAKE_BINARY_DIR}/tp_hwbridge.elf"
        COMMAND "${PSP_PRXGEN_EXECUTABLE}"
            "${CMAKE_BINARY_DIR}/tp_hwbridge.elf"
            "${CMAKE_BINARY_DIR}/tp_hwbridge.prx"
        COMMAND "${PSP_FIXUP_IMPORTS_EXECUTABLE}"
            "${CMAKE_BINARY_DIR}/tp_hwbridge.prx"
        DEPENDS
            "${CMAKE_CURRENT_LIST_DIR}/hwbridge/tp_hwbridge.c"
            "${CMAKE_CURRENT_LIST_DIR}/hwbridge/tp_hwbridge_abi.h"
        COMMENT "Building Sony PSP kernel bridge PRX (tp_hwbridge.prx: 4 MiB eDRAM + Media Engine)"
    )
    add_custom_target(tp_hwbridge_prx ALL DEPENDS "${CMAKE_BINARY_DIR}/tp_hwbridge.prx")
endif ()
