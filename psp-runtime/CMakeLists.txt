cmake_minimum_required(VERSION 3.25)
project(tp_psp_runtime LANGUAGES C CXX ASM)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(TP_REPO_ROOT "${CMAKE_CURRENT_LIST_DIR}/..")
set(DUSKLIGHT_ROOT "${TP_REPO_ROOT}/vendor/dusklight" CACHE PATH "Path to TwilitRealm/dusklight checkout")
set(AURORA_ROOT "${TP_REPO_ROOT}/vendor/aurora" CACHE PATH "Path to encounter/aurora checkout")
set(RUST_ACCEL_LIB "${CMAKE_CURRENT_LIST_DIR}/rust-accel/build/libtp_psp_accel.a" CACHE FILEPATH "Prebuilt Rust VFPU staticlib")

option(TP_PSP_LINK_DUSKLIGHT_CORE "Compile and link upstream Dusklight core engine modules (JKernel, JMath, JSupport, SSystem, m_Do_mtx, f_pc)" ON)

# Common PSP Allegrex GCC flags (matching dusklight-psp & oot-PSP lessons:
# -fsigned-char matches PowerPC char signedness; -G0 prevents GP-relative overflow;
# -ffunction-sections/-fdata-sections enables --gc-sections dead-code stripping)
set(TP_PSP_COMMON_FLAGS
    -Os
    -G0
    -fsigned-char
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
)

set(TP_PSP_COMPILE_DEFS
    DUSK_BUILDING_GAME=1
    TARGET_PC=1
    TARGET_PSP=1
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
    aurora-psp/aurora_psp.cpp
    aurora-psp/psp_hud.cpp
)
target_include_directories(aurora_psp PUBLIC ${TP_PSP_INCLUDE_DIRS})
target_compile_definitions(aurora_psp PUBLIC ${TP_PSP_COMPILE_DEFS})
target_compile_options(aurora_psp PRIVATE ${TP_PSP_COMMON_FLAGS})

# -------------------------------------------------------------------------
# 2. Upstream TwilitRealm/dusklight Core Engine Modules (compiled for PSP!)
# -------------------------------------------------------------------------
if (TP_PSP_LINK_DUSKLIGHT_CORE AND EXISTS "${DUSKLIGHT_ROOT}/src/m_Do/m_Do_mtx.cpp")
    set(DUSKLIGHT_CORE_SOURCES
        # Dusklight portable helpers
        "${DUSKLIGHT_ROOT}/src/helpers/cast.cpp"
        "${DUSKLIGHT_ROOT}/src/helpers/offset_ptr.cpp"
        # JSystem JMath & JSupport
        "${DUSKLIGHT_ROOT}/libs/JSystem/src/JMath/JMATrigonometric.cpp"
        "${DUSKLIGHT_ROOT}/libs/JSystem/src/JMath/JMath.cpp"
        "${DUSKLIGHT_ROOT}/libs/JSystem/src/JMath/random.cpp"
        "${DUSKLIGHT_ROOT}/libs/JSystem/src/JSupport/JSUInputStream.cpp"
        "${DUSKLIGHT_ROOT}/libs/JSystem/src/JSupport/JSUList.cpp"
        "${DUSKLIGHT_ROOT}/libs/JSystem/src/JSupport/JSUMemoryStream.cpp"
        "${DUSKLIGHT_ROOT}/libs/JSystem/src/JSupport/JSUOutputStream.cpp"
        # JSystem JKernel (heaps, disposer, Yaz0/SZP decompressor, RARC memory archives)
        "${DUSKLIGHT_ROOT}/libs/JSystem/src/JKernel/JKRDisposer.cpp"
        "${DUSKLIGHT_ROOT}/libs/JSystem/src/JKernel/JKRHeap.cpp"
        "${DUSKLIGHT_ROOT}/libs/JSystem/src/JKernel/JKRExpHeap.cpp"
        "${DUSKLIGHT_ROOT}/libs/JSystem/src/JKernel/JKRSolidHeap.cpp"
        "${DUSKLIGHT_ROOT}/libs/JSystem/src/JKernel/JKRAssertHeap.cpp"
        "${DUSKLIGHT_ROOT}/libs/JSystem/src/JKernel/JKRDecomp.cpp"
        "${DUSKLIGHT_ROOT}/libs/JSystem/src/JKernel/JKRFile.cpp"
        "${DUSKLIGHT_ROOT}/libs/JSystem/src/JKernel/JKRFileFinder.cpp"
        "${DUSKLIGHT_ROOT}/libs/JSystem/src/JKernel/JKRFileLoader.cpp"
        "${DUSKLIGHT_ROOT}/libs/JSystem/src/JKernel/JKRArchivePri.cpp"
        "${DUSKLIGHT_ROOT}/libs/JSystem/src/JKernel/JKRArchivePub.cpp"
        "${DUSKLIGHT_ROOT}/libs/JSystem/src/JKernel/JKRMemArchive.cpp"
        "${DUSKLIGHT_ROOT}/libs/JSystem/src/JKernel/JKRDvdFile.cpp"
        "${DUSKLIGHT_ROOT}/libs/JSystem/src/JKernel/JKRDvdRipper.cpp"
        # SSystem SComponent math, geometry, lists, collision primitives
        "${DUSKLIGHT_ROOT}/src/SSystem/SComponent/c_angle.cpp"
        "${DUSKLIGHT_ROOT}/src/SSystem/SComponent/c_counter.cpp"
        "${DUSKLIGHT_ROOT}/src/SSystem/SComponent/c_lib.cpp"
        "${DUSKLIGHT_ROOT}/src/SSystem/SComponent/c_list.cpp"
        "${DUSKLIGHT_ROOT}/src/SSystem/SComponent/c_list_iter.cpp"
        "${DUSKLIGHT_ROOT}/src/SSystem/SComponent/c_m2d.cpp"
        "${DUSKLIGHT_ROOT}/src/SSystem/SComponent/c_m3d.cpp"
        "${DUSKLIGHT_ROOT}/src/SSystem/SComponent/c_m3d_g_aab.cpp"
        "${DUSKLIGHT_ROOT}/src/SSystem/SComponent/c_m3d_g_cir.cpp"
        "${DUSKLIGHT_ROOT}/src/SSystem/SComponent/c_m3d_g_cps.cpp"
        "${DUSKLIGHT_ROOT}/src/SSystem/SComponent/c_m3d_g_cyl.cpp"
        "${DUSKLIGHT_ROOT}/src/SSystem/SComponent/c_m3d_g_lin.cpp"
        "${DUSKLIGHT_ROOT}/src/SSystem/SComponent/c_m3d_g_pla.cpp"
        "${DUSKLIGHT_ROOT}/src/SSystem/SComponent/c_m3d_g_sph.cpp"
        "${DUSKLIGHT_ROOT}/src/SSystem/SComponent/c_m3d_g_tri.cpp"
        "${DUSKLIGHT_ROOT}/src/SSystem/SComponent/c_malloc.cpp"
        "${DUSKLIGHT_ROOT}/src/SSystem/SComponent/c_math.cpp"
        "${DUSKLIGHT_ROOT}/src/SSystem/SComponent/c_node.cpp"
        "${DUSKLIGHT_ROOT}/src/SSystem/SComponent/c_node_iter.cpp"
        "${DUSKLIGHT_ROOT}/src/SSystem/SComponent/c_phase.cpp"
        "${DUSKLIGHT_ROOT}/src/SSystem/SComponent/c_sxyz.cpp"
        "${DUSKLIGHT_ROOT}/src/SSystem/SComponent/c_tag.cpp"
        "${DUSKLIGHT_ROOT}/src/SSystem/SComponent/c_tag_iter.cpp"
        "${DUSKLIGHT_ROOT}/src/SSystem/SComponent/c_tree.cpp"
        "${DUSKLIGHT_ROOT}/src/SSystem/SComponent/c_tree_iter.cpp"
        "${DUSKLIGHT_ROOT}/src/SSystem/SComponent/c_xyz.cpp"
        # Twilight Princess matrix stack & process manager (f_pc)
        "${DUSKLIGHT_ROOT}/src/m_Do/m_Do_mtx.cpp"
        "${DUSKLIGHT_ROOT}/src/f_pc/f_pc_base.cpp"
        "${DUSKLIGHT_ROOT}/src/f_pc/f_pc_create_iter.cpp"
        "${DUSKLIGHT_ROOT}/src/f_pc/f_pc_create_req.cpp"
        "${DUSKLIGHT_ROOT}/src/f_pc/f_pc_create_tag.cpp"
        "${DUSKLIGHT_ROOT}/src/f_pc/f_pc_creator.cpp"
        "${DUSKLIGHT_ROOT}/src/f_pc/f_pc_delete_tag.cpp"
        "${DUSKLIGHT_ROOT}/src/f_pc/f_pc_deletor.cpp"
        "${DUSKLIGHT_ROOT}/src/f_pc/f_pc_draw.cpp"
        "${DUSKLIGHT_ROOT}/src/f_pc/f_pc_draw_priority.cpp"
        "${DUSKLIGHT_ROOT}/src/f_pc/f_pc_executor.cpp"
        "${DUSKLIGHT_ROOT}/src/f_pc/f_pc_layer.cpp"
        "${DUSKLIGHT_ROOT}/src/f_pc/f_pc_layer_iter.cpp"
        "${DUSKLIGHT_ROOT}/src/f_pc/f_pc_layer_tag.cpp"
        "${DUSKLIGHT_ROOT}/src/f_pc/f_pc_leaf.cpp"
        "${DUSKLIGHT_ROOT}/src/f_pc/f_pc_line.cpp"
        "${DUSKLIGHT_ROOT}/src/f_pc/f_pc_line_iter.cpp"
        "${DUSKLIGHT_ROOT}/src/f_pc/f_pc_line_tag.cpp"
        "${DUSKLIGHT_ROOT}/src/f_pc/f_pc_load.cpp"
        "${DUSKLIGHT_ROOT}/src/f_pc/f_pc_manager.cpp"
        "${DUSKLIGHT_ROOT}/src/f_pc/f_pc_method.cpp"
        "${DUSKLIGHT_ROOT}/src/f_pc/f_pc_method_iter.cpp"
        "${DUSKLIGHT_ROOT}/src/f_pc/f_pc_method_tag.cpp"
        "${DUSKLIGHT_ROOT}/src/f_pc/f_pc_node.cpp"
        "${DUSKLIGHT_ROOT}/src/f_pc/f_pc_node_req.cpp"
        "${DUSKLIGHT_ROOT}/src/f_pc/f_pc_pause.cpp"
        "${DUSKLIGHT_ROOT}/src/f_pc/f_pc_priority.cpp"
        "${DUSKLIGHT_ROOT}/src/f_pc/f_pc_profile.cpp"
        "${DUSKLIGHT_ROOT}/src/f_pc/f_pc_searcher.cpp"
        "${DUSKLIGHT_ROOT}/src/f_pc/f_pc_stdcreate_req.cpp"
        # Bridge
        dusk-psp/dusklight_bridge.cpp
    )

    add_library(dusklight_core STATIC ${DUSKLIGHT_CORE_SOURCES})
    target_include_directories(dusklight_core PUBLIC ${TP_PSP_INCLUDE_DIRS})
    target_compile_definitions(dusklight_core PUBLIC ${TP_PSP_COMPILE_DEFS} TP_PSP_LINK_DUSKLIGHT_CORE=1)
    target_compile_options(dusklight_core PRIVATE ${TP_PSP_COMMON_FLAGS} "SHELL:-include tp_psp_preinclude.h")
endif ()

# -------------------------------------------------------------------------
# 3. Main PSP Executable (`tp_psp.elf` -> `tp_psp.prx` -> `EBOOT.PBP`)
# -------------------------------------------------------------------------
add_executable(tp_psp
    dusk-psp/dusk_psp.cpp
    dusk-psp/m_Do_main_psp.cpp
)
target_include_directories(tp_psp PRIVATE ${TP_PSP_INCLUDE_DIRS})
target_compile_definitions(tp_psp PRIVATE ${TP_PSP_COMPILE_DEFS})
target_compile_options(tp_psp PRIVATE ${TP_PSP_COMMON_FLAGS})
target_link_options(tp_psp PRIVATE -Wl,--gc-sections)

if (TARGET dusklight_core)
    target_compile_definitions(tp_psp PRIVATE TP_PSP_LINK_DUSKLIGHT_CORE=1)
    target_link_libraries(tp_psp PRIVATE dusklight_core)
endif ()

target_link_libraries(tp_psp PRIVATE
    aurora_psp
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
        OUTPUT_DIR "${CMAKE_BINARY_DIR}"
        BUILD_PRX
    )
endif ()
