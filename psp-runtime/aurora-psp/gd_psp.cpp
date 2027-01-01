/*
 * gd_psp.cpp
 * Clean-room Dolphin GD (Graphics Display-List Builder) implementation for Sony PSP.
 * Encodes GameCube GX BP/CP/XF/Aurora commands into memory display lists executed by
 * `GXCallDisplayList` in `gx_psp.cpp` (used heavily by J3DMaterial / J3DShape / J3DGD).
 */

#include <aurora/dl.hpp>
#include <dolphin/gd.h>
#include <dolphin/gx.h>
#include <dolphin/gx/GXAurora.h>
#include <dolphin/os.h>

#include <cstring>
#include <optional>
#include <vector>

GDLObj* __GDCurrentDL = nullptr;
static GDOverflowCb s_overflowCb = nullptr;

namespace {

// Must match GxTexObjInternal layout in gx_psp.cpp
struct PspTexObjView {
    const void* data;
    u16 width;
    u16 height;
    u8 fmt;
    u8 wrapS;
    u8 wrapT;
    u8 minFilt;
    u8 magFilt;
    u32 tlutName;
};

struct PspTlutView {
    const void* data;
    GXTlutFmt fmt;
    u16 entries;
};

inline void write_bp(u8 reg, u32 val24) {
    GDWriteBPCmd((static_cast<u32>(reg) << 24) | (val24 & 0x00FFFFFFu));
}

} // namespace

/* --- Aurora GD Extensions (C++ linkage in vendor/aurora/include/dolphin/gd/GDAurora.h) --- */
void GDPushDebugGroup(const char* /*label*/) {}
void GDPopDebugGroup() {}
void GDInsertDebugMarker(const char* /*label*/) {}

void GDLoadTexObj(const GXTexObj* obj_, GXTexMapID id) {
    if (!obj_) return;
    const auto* obj = reinterpret_cast<const PspTexObjView*>(obj_);
    GDWriteAuroraCmd(GX_AURORA_LOAD_TEXOBJ);
    GDWrite_u8(static_cast<u8>(id));
    GDWrite_u64(static_cast<u64>(reinterpret_cast<uintptr_t>(obj->data)));
    GDWrite_u32(obj->width);
    GDWrite_u32(obj->height);
    GDWrite_u32(obj->fmt);
    GDWrite_u32(obj->tlutName);
    GDWrite_u8(static_cast<u8>((obj->wrapS & 3) | ((obj->wrapT & 3) << 2) |
                               ((obj->minFilt == GX_NEAR ? 1 : 0) << 4) |
                               ((obj->magFilt == GX_NEAR ? 1 : 0) << 5)));
    GDWrite_u32(0);
    GDWrite_u32(0);
}

void GDLoadTlut(const GXTlutObj* obj_, u32 idx) {
    if (!obj_) return;
    const auto* obj = reinterpret_cast<const PspTlutView*>(obj_);
    GDWriteAuroraCmd(GX_AURORA_LOAD_TLUT);
    GDWrite_u8(static_cast<u8>(idx));
    GDWrite_u64(static_cast<u64>(reinterpret_cast<uintptr_t>(obj->data)));
    GDWrite_u32(static_cast<u32>(obj->fmt));
    GDWrite_u16(obj->entries);
    GDWrite_u32(0);
    GDWrite_u32(0);
}

extern "C" {

void GDInitGDLObj(GDLObj* dl, void* start, u32 length) {
    if (!dl) return;
    dl->start = static_cast<u8*>(start);
    dl->ptr = static_cast<u8*>(start);
    dl->top = static_cast<u8*>(start) + length;
    dl->length = length;
}

void GDFlushCurrToMem(void) {
    if (__GDCurrentDL && __GDCurrentDL->start) {
        DCFlushRange(__GDCurrentDL->start, __GDCurrentDL->length);
    }
}

void GDPadCurr32(void) {
    if (!__GDCurrentDL) return;
    while (reinterpret_cast<uintptr_t>(__GDCurrentDL->ptr) & 0x1Fu) {
        __GDWrite(0);
    }
}

void GDOverflowed(void) {
    if (s_overflowCb) {
        s_overflowCb();
    } else {
        OSReport("[GD] Warning: display list overflow!\n");
    }
}

void GDSetOverflowCallback(GDOverflowCb callback) { s_overflowCb = callback; }
GDOverflowCb GDGetOverflowCallback(void) { return s_overflowCb; }

/* --- Geometry / CP / XF / BP Writers (matching Aurora dolphin/gd/*.h exact C prototypes) --- */
void GDSetVtxDescv(const GXVtxDescList* attrPtr) {
    if (!attrPtr) return;
    u32 lo = 0, hi = 0;
    for (int i = 0; attrPtr[i].attr != GX_VA_NULL; ++i) {
        const GXAttr a = attrPtr[i].attr;
        const u32 t = static_cast<u32>(attrPtr[i].type) & 3u;
        if (a == GX_VA_PNMTXIDX) lo |= (t & 1u) << 0;
        else if (a >= GX_VA_TEX0MTXIDX && a <= GX_VA_TEX7MTXIDX) lo |= (t & 1u) << (1 + (a - GX_VA_TEX0MTXIDX));
        else if (a == GX_VA_POS) lo |= t << 9;
        else if (a == GX_VA_NRM || a == GX_VA_NBT) lo |= t << 11;
        else if (a == GX_VA_CLR0) lo |= t << 13;
        else if (a == GX_VA_CLR1) lo |= t << 15;
        else if (a >= GX_VA_TEX0 && a <= GX_VA_TEX7) hi |= t << ((a - GX_VA_TEX0) * 2);
    }
    GDWriteCPCmd(0x50, lo);
    GDWriteCPCmd(0x60, hi);
}

void GDSetVtxAttrFmtv(GXVtxFmt vtxfmt, const GXVtxAttrFmtList* list) {
    if (!list || vtxfmt >= GX_MAX_VTXFMT) return;
    u32 posCnt = GX_POS_XYZ, posType = GX_F32, posFrac = 0;
    u32 nrmCnt = GX_NRM_XYZ, nrmType = GX_F32, nrmIdx3 = 0;
    u32 c0Cnt = GX_CLR_RGBA, c0Type = GX_RGBA8;
    u32 c1Cnt = GX_CLR_RGBA, c1Type = GX_RGBA8;
    u32 txCnt[8]  = {GX_TEX_ST, GX_TEX_ST, GX_TEX_ST, GX_TEX_ST, GX_TEX_ST, GX_TEX_ST, GX_TEX_ST, GX_TEX_ST};
    u32 txType[8] = {GX_F32, GX_F32, GX_F32, GX_F32, GX_F32, GX_F32, GX_F32, GX_F32};
    u32 txFrac[8] = {0, 0, 0, 0, 0, 0, 0, 0};

    for (int i = 0; list[i].attr != GX_VA_NULL; ++i) {
        const GXAttr a = list[i].attr;
        if (a == GX_VA_POS) {
            posCnt = list[i].cnt; posType = list[i].type; posFrac = list[i].frac;
        } else if (a == GX_VA_NRM || a == GX_VA_NBT) {
            nrmType = list[i].type;
            if (list[i].cnt == GX_NRM_NBT3) {
                nrmCnt = GX_NRM_NBT; nrmIdx3 = 1;
            } else {
                nrmCnt = list[i].cnt; nrmIdx3 = 0;
            }
        } else if (a == GX_VA_CLR0) {
            c0Cnt = list[i].cnt; c0Type = list[i].type;
        } else if (a == GX_VA_CLR1) {
            c1Cnt = list[i].cnt; c1Type = list[i].type;
        } else if (a >= GX_VA_TEX0 && a <= GX_VA_TEX7) {
            const int t = a - GX_VA_TEX0;
            txCnt[t] = list[i].cnt; txType[t] = list[i].type; txFrac[t] = list[i].frac;
        }
    }

    const u32 grp0 = (posCnt & 1u) | ((posType & 7u) << 1) | ((posFrac & 31u) << 4) |
                     ((nrmCnt & 1u) << 9) | ((nrmType & 7u) << 10) |
                     ((c0Cnt & 1u) << 13) | ((c0Type & 7u) << 14) |
                     ((c1Cnt & 1u) << 17) | ((c1Type & 7u) << 18) |
                     ((txCnt[0] & 1u) << 21) | ((txType[0] & 7u) << 22) | ((txFrac[0] & 31u) << 25) |
                     (1u << 30) | ((nrmIdx3 & 1u) << 31);
    const u32 grp1 = (txCnt[1] & 1u) | ((txType[1] & 7u) << 1) | ((txFrac[1] & 31u) << 4) |
                     ((txCnt[2] & 1u) << 9) | ((txType[2] & 7u) << 10) | ((txFrac[2] & 31u) << 13) |
                     ((txCnt[3] & 1u) << 18) | ((txType[3] & 7u) << 19) | ((txFrac[3] & 31u) << 22) |
                     ((txCnt[4] & 1u) << 27) | ((txType[4] & 7u) << 28) | (1u << 31);
    const u32 grp2 = (txFrac[4] & 31u) |
                     ((txCnt[5] & 1u) << 5) | ((txType[5] & 7u) << 6) | ((txFrac[5] & 31u) << 9) |
                     ((txCnt[6] & 1u) << 14) | ((txType[6] & 7u) << 15) | ((txFrac[6] & 31u) << 18) |
                     ((txCnt[7] & 1u) << 23) | ((txType[7] & 7u) << 24) | ((txFrac[7] & 31u) << 27);
    GDWriteCPCmd(static_cast<u8>(0x70 + vtxfmt), grp0);
    GDWriteCPCmd(static_cast<u8>(0x80 + vtxfmt), grp1);
    GDWriteCPCmd(static_cast<u8>(0x90 + vtxfmt), grp2);
}

void GDSetArraySized(GXAttr attr, void* base_ptr, u32 size, u8 stride, bool le) {
    const u8 idx = (attr >= GX_VA_POS) ? static_cast<u8>(attr - GX_VA_POS) : 0;
    GDWriteAuroraCmd(static_cast<u16>(GX_AURORA_LOAD_ARRAYBASE + (idx & 0x0F)));
    GDWrite_u64(static_cast<u64>(reinterpret_cast<uintptr_t>(base_ptr)));
    GDWrite_u32(size);
    GDWrite_u8(le ? 1 : 0);
    GDWriteCPCmd(static_cast<u8>(0xB0 + (idx & 0x0F)), stride);
}

void GDSetArray(GXAttr attr, void* base_ptr, u8 stride) {
    GDSetArraySized(attr, base_ptr, 0, stride, false);
}

void GDSetArrayRaw(GXAttr attr, u32 base_ptr_raw, u8 stride) {
    GDSetArraySized(attr, reinterpret_cast<void*>(static_cast<uintptr_t>(base_ptr_raw)), 0, stride, false);
}

void GDPatchArrayPtr(void* /*base_ptr*/) {}

void GDSetCurrentMtx(u32 pn, u32 t0, u32 t1, u32 t2, u32 t3, u32 t4, u32 t5, u32 t6, u32 t7) {
    const u32 regA = (pn & 0x3Fu) | ((t0 & 0x3Fu) << 6) | ((t1 & 0x3Fu) << 12) |
                     ((t2 & 0x3Fu) << 18) | ((t3 & 0x3Fu) << 24);
    const u32 regB = (t4 & 0x3Fu) | ((t5 & 0x3Fu) << 6) | ((t6 & 0x3Fu) << 12) | ((t7 & 0x3Fu) << 18);
    GDWriteCPCmd(0x30, regA);
    GDWriteCPCmd(0x40, regB);
}

void GDSetCullMode(GXCullMode mode) {
    static const u8 cm2hw[4] = {0, 2, 1, 3};
    // Mask bits 14..15 ONLY so nTexGens/nChans/nTevs/nInds in BP 0x00 are never clobbered!
    write_bp(0xFE, 0x00C000u);
    write_bp(0x00, static_cast<u32>(cm2hw[static_cast<u32>(mode) & 3u]) << 14);
}

void GDSetGenMode(u8 nTexGens, u8 nChans, u8 nTevs) {
    const u32 tevsM1 = (nTevs > 0) ? static_cast<u32>(nTevs - 1u) : 0u;
    write_bp(0xFE, 0x003C7Fu);
    write_bp(0x00, (static_cast<u32>(nTexGens) & 0x0Fu) |
                       ((static_cast<u32>(nChans) & 0x07u) << 4) |
                       ((tevsM1 & 0x0Fu) << 10));
}

void GDSetGenMode2(u8 nTexGens, u8 nChans, u8 nTevs, u8 nInds, GXCullMode cm) {
    static const u8 cm2hw[4] = {0, 2, 1, 3};
    const u32 tevsM1 = (nTevs > 0) ? static_cast<u32>(nTevs - 1u) : 0u;
    write_bp(0xFE, 0x07FC7Fu);
    write_bp(0x00, (static_cast<u32>(nTexGens) & 0x0Fu) |
                       ((static_cast<u32>(nChans) & 0x07u) << 4) |
                       ((tevsM1 & 0x0Fu) << 10) |
                       (static_cast<u32>(cm2hw[static_cast<u32>(cm) & 3u]) << 14) |
                       ((static_cast<u32>(nInds) & 0x07u) << 16));
}
void GDSetLPSize(u8, u8, GXTexOffset, GXTexOffset, u8) {}
void GDSetCoPlanar(u8 /*enable*/) {}
void GDSetTexCoordGen(GXTexCoordID dst_coord, GXTexGenType func, GXTexGenSrc src_param,
                      u8 normalize, u32 postmtx) {
    if (dst_coord >= 8) return;
    u32 row = 5, form = 0, proj = (func == GX_TG_MTX3x4) ? 1u : 0u, tgType = 0;
    if (src_param >= GX_TG_TEX0 && src_param <= GX_TG_TEX7) {
        row = 5u + static_cast<u32>(src_param - GX_TG_TEX0);
    } else if (src_param == GX_TG_POS) {
        row = 0; form = 1;
    } else if (src_param == GX_TG_NRM) {
        row = 1; form = 1;
    } else if (src_param == GX_TG_BINRM) {
        row = 3; form = 1;
    } else if (src_param == GX_TG_TANGENT) {
        row = 4; form = 1;
    } else if (src_param == GX_TG_COLOR0 || src_param == GX_TG_COLOR1) {
        row = 2;
    }
    if (func >= GX_TG_BUMP0 && func <= GX_TG_BUMP7) tgType = 1;
    else if (func == GX_TG_SRTG) tgType = (src_param == GX_TG_COLOR0) ? 2u : 3u;
    const u32 texReg = (proj << 1) | (form << 2) | (tgType << 4) | (row << 7);
    GDWriteXFCmd(static_cast<u16>(0x1040u + dst_coord), texReg);
    const u32 pm = (postmtx >= 64u && postmtx < 124u) ? (postmtx - 64u) : 61u;
    GDWriteXFCmd(static_cast<u16>(0x1050u + dst_coord), (pm & 0x3Fu) | ((normalize ? 1u : 0u) << 8));
}

void GDSetBlendMode(GXBlendMode type, GXBlendFactor src_factor, GXBlendFactor dst_factor, GXLogicOp logic_op) {
    u32 val = 0;
    if (type == GX_BM_BLEND || type == GX_BM_SUBTRACT) val |= (1u << 0);
    if (type == GX_BM_LOGIC) val |= (1u << 1);
    if (type == GX_BM_SUBTRACT) val |= (1u << 11);
    val |= (static_cast<u32>(dst_factor) & 7u) << 5;
    val |= (static_cast<u32>(src_factor) & 7u) << 8;
    val |= (static_cast<u32>(logic_op) & 0xFu) << 12;
    // Preserve dither (bit 2), colorUpdate (bit 3), and alphaUpdate (bit 4) just like hardware GD!
    write_bp(0xFE, 0x00FFE3u);
    write_bp(0x41, val);
}

void GDSetBlendModeEtc(GXBlendMode type, GXBlendFactor src_factor, GXBlendFactor dst_factor,
                       GXLogicOp logic_op, u8 color_update, u8 alpha_update, u8 dither) {
    u32 val = 0;
    if (type == GX_BM_BLEND || type == GX_BM_SUBTRACT) val |= (1u << 0);
    if (type == GX_BM_LOGIC) val |= (1u << 1);
    if (dither) val |= (1u << 2);
    if (color_update) val |= (1u << 3);
    if (alpha_update) val |= (1u << 4);
    if (type == GX_BM_SUBTRACT) val |= (1u << 11);
    val |= (static_cast<u32>(dst_factor) & 7u) << 5;
    val |= (static_cast<u32>(src_factor) & 7u) << 8;
    val |= (static_cast<u32>(logic_op) & 0xFu) << 12;
    write_bp(0x41, val);
}

void GDSetZMode(u8 compare_enable, GXCompare func, u8 update_enable) {
    const u32 val = (compare_enable ? 1u : 0u) | ((static_cast<u32>(func) & 7u) << 1) |
                    (update_enable ? (1u << 4) : 0u);
    write_bp(0x40, val);
}

void GDSetDstAlpha(u8 /*enable*/, u8 /*alpha*/) {}
void GDSetDrawSync(u16 /*token*/) {}

void GDSetAlphaCompare(GXCompare comp0, u8 ref0, GXAlphaOp op, GXCompare comp1, u8 ref1) {
    const u32 val = static_cast<u32>(ref0) | (static_cast<u32>(ref1) << 8) |
                    ((static_cast<u32>(comp0) & 7u) << 16) | ((static_cast<u32>(comp1) & 7u) << 19) |
                    ((static_cast<u32>(op) & 3u) << 22);
    write_bp(0xF3, val);
}

void GDSetZTexture(GXZTexOp, GXTexFmt, u32) {}
void GDSetFog(GXFogType, f32, f32, f32, f32, GXColor) {}

void GDSetTevOp(GXTevStageID stage, GXTevMode mode) {
    const GXTevColorArg carg = (stage == GX_TEVSTAGE0) ? GX_CC_RASC : GX_CC_CPREV;
    const GXTevAlphaArg aarg = (stage == GX_TEVSTAGE0) ? GX_CA_RASA : GX_CA_APREV;
    switch (mode) {
    case GX_MODULATE:
        GDSetTevColorCalc(stage, GX_CC_ZERO, GX_CC_TEXC, carg, GX_CC_ZERO, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, 1, GX_TEVPREV);
        GDSetTevAlphaCalcAndSwap(stage, GX_CA_ZERO, GX_CA_TEXA, aarg, GX_CA_ZERO, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, 1, GX_TEVPREV, GX_TEV_SWAP0, GX_TEV_SWAP0);
        break;
    case GX_DECAL:
        GDSetTevColorCalc(stage, carg, GX_CC_TEXC, GX_CC_TEXA, GX_CC_ZERO, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, 1, GX_TEVPREV);
        GDSetTevAlphaCalcAndSwap(stage, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, aarg, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, 1, GX_TEVPREV, GX_TEV_SWAP0, GX_TEV_SWAP0);
        break;
    case GX_BLEND:
        GDSetTevColorCalc(stage, carg, GX_CC_ONE, GX_CC_TEXC, GX_CC_ZERO, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, 1, GX_TEVPREV);
        GDSetTevAlphaCalcAndSwap(stage, GX_CA_ZERO, GX_CA_TEXA, aarg, GX_CA_ZERO, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, 1, GX_TEVPREV, GX_TEV_SWAP0, GX_TEV_SWAP0);
        break;
    case GX_REPLACE:
        GDSetTevColorCalc(stage, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_TEXC, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, 1, GX_TEVPREV);
        GDSetTevAlphaCalcAndSwap(stage, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_TEXA, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, 1, GX_TEVPREV, GX_TEV_SWAP0, GX_TEV_SWAP0);
        break;
    case GX_PASSCLR:
        GDSetTevColorCalc(stage, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, carg, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, 1, GX_TEVPREV);
        GDSetTevAlphaCalcAndSwap(stage, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, aarg, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, 1, GX_TEVPREV, GX_TEV_SWAP0, GX_TEV_SWAP0);
        break;
    default:
        break;
    }
}

void GDSetTevColorCalc(GXTevStageID stage, GXTevColorArg a, GXTevColorArg b, GXTevColorArg c, GXTevColorArg d,
                       GXTevOp op, GXTevBias bias, GXTevScale scale, u8 clamp, GXTevRegID out_reg) {
    if (stage >= 16) return;
    const u32 val = (static_cast<u32>(d) & 0xFu) |
                    ((static_cast<u32>(c) & 0xFu) << 4) |
                    ((static_cast<u32>(b) & 0xFu) << 8) |
                    ((static_cast<u32>(a) & 0xFu) << 12) |
                    ((static_cast<u32>(bias) & 3u) << 16) |
                    ((static_cast<u32>(op) & 1u) << 18) |
                    ((clamp ? 1u : 0u) << 19) |
                    ((static_cast<u32>(scale) & 3u) << 20) |
                    ((static_cast<u32>(out_reg) & 3u) << 22);
    write_bp(static_cast<u8>(0xC0 + stage * 2), val);
}
void GDSetTevAlphaCalcAndSwap(GXTevStageID stage, GXTevAlphaArg a, GXTevAlphaArg b, GXTevAlphaArg c, GXTevAlphaArg d,
                              GXTevOp op, GXTevBias bias, GXTevScale scale, u8 clamp, GXTevRegID out_reg,
                              GXTevSwapSel ras_sel, GXTevSwapSel tex_sel) {
    if (stage >= 16) return;
    const u32 val = (static_cast<u32>(ras_sel) & 3u) |
                    ((static_cast<u32>(tex_sel) & 3u) << 2) |
                    ((static_cast<u32>(d) & 7u) << 4) |
                    ((static_cast<u32>(c) & 7u) << 7) |
                    ((static_cast<u32>(b) & 7u) << 10) |
                    ((static_cast<u32>(a) & 7u) << 13) |
                    ((static_cast<u32>(bias) & 3u) << 16) |
                    ((static_cast<u32>(op) & 1u) << 18) |
                    ((clamp ? 1u : 0u) << 19) |
                    ((static_cast<u32>(scale) & 3u) << 20) |
                    ((static_cast<u32>(out_reg) & 3u) << 22);
    write_bp(static_cast<u8>(0xC1 + stage * 2), val);
}

void GDSetTevColor(GXTevRegID reg, GXColor color) {
    if (reg >= 4) return;
    const u32 ra = (static_cast<u32>(color.r) & 0x7FFu) | ((static_cast<u32>(color.a) & 0x7FFu) << 12);
    const u32 bg = (static_cast<u32>(color.b) & 0x7FFu) | ((static_cast<u32>(color.g) & 0x7FFu) << 12);
    write_bp(static_cast<u8>(0xE0 + reg * 2), ra);
    write_bp(static_cast<u8>(0xE1 + reg * 2), bg);
}

void GDSetTevColorS10(GXTevRegID reg, GXColorS10 color) {
    if (reg >= 4) return;
    const u32 ra = (static_cast<u32>(color.r) & 0x7FFu) | ((static_cast<u32>(color.a) & 0x7FFu) << 12);
    const u32 bg = (static_cast<u32>(color.b) & 0x7FFu) | ((static_cast<u32>(color.g) & 0x7FFu) << 12);
    write_bp(static_cast<u8>(0xE0 + reg * 2), ra);
    write_bp(static_cast<u8>(0xE1 + reg * 2), bg);
}

void GDSetTevKColor(GXTevKColorID reg, GXColor color) {
    if (reg >= 4) return;
    const u32 ra = (static_cast<u32>(color.r) & 0x7FFu) | ((static_cast<u32>(color.a) & 0x7FFu) << 12) | (1u << 23);
    const u32 bg = (static_cast<u32>(color.b) & 0x7FFu) | ((static_cast<u32>(color.g) & 0x7FFu) << 12) | (1u << 23);
    write_bp(static_cast<u8>(0xE0 + reg * 2), ra);
    write_bp(static_cast<u8>(0xE1 + reg * 2), bg);
}

void GDSetTevKonstantSel(GXTevStageID evenStage, GXTevKColorSel kcsel0, GXTevKAlphaSel kasel0,
                         GXTevKColorSel kcsel1, GXTevKAlphaSel kasel1) {
    if (evenStage >= 16) return;
    write_bp(0xFE, 0xFFFFF0u);
    const u32 val = ((static_cast<u32>(kcsel0) & 0x1Fu) << 4) |
                    ((static_cast<u32>(kasel0) & 0x1Fu) << 9) |
                    ((static_cast<u32>(kcsel1) & 0x1Fu) << 14) |
                    ((static_cast<u32>(kasel1) & 0x1Fu) << 19);
    write_bp(static_cast<u8>(0xF6 + (evenStage / 2)), val);
}

void GDSetTevSwapModeTable(GXTevSwapSel table, GXTevColorChan red, GXTevColorChan green,
                           GXTevColorChan blue, GXTevColorChan alpha) {
    if (table >= 4) return;
    write_bp(0xFE, 0x00000Fu);
    write_bp(static_cast<u8>(0xF6 + table * 2), (static_cast<u32>(red) & 3u) | ((static_cast<u32>(green) & 3u) << 2));
    write_bp(0xFE, 0x00000Fu);
    write_bp(static_cast<u8>(0xF7 + table * 2), (static_cast<u32>(blue) & 3u) | ((static_cast<u32>(alpha) & 3u) << 2));
}

void GDSetTevOrder(GXTevStageID evenStage, GXTexCoordID coord0, GXTexMapID map0, GXChannelID color0,
                   GXTexCoordID coord1, GXTexMapID map1, GXChannelID color1) {
    if (evenStage >= 16) return;
    static const u8 c2r[16] = {0, 1, 0, 1, 0, 1, 7, 5, 6, 0, 0, 0, 0, 0, 0, 7};
    const u32 en0 = (map0 != GX_TEXMAP_NULL && !(map0 & GX_TEX_DISABLE)) ? 1u : 0u;
    const u32 en1 = (map1 != GX_TEXMAP_NULL && !(map1 & GX_TEX_DISABLE)) ? 1u : 0u;
    const u32 val = (static_cast<u32>(map0) & 7u) |
                    ((static_cast<u32>(coord0) & 7u) << 3) |
                    (en0 << 6) |
                    (static_cast<u32>(c2r[static_cast<u32>(color0) & 0xFu]) << 7) |
                    ((static_cast<u32>(map1) & 7u) << 12) |
                    ((static_cast<u32>(coord1) & 7u) << 15) |
                    (en1 << 18) |
                    (static_cast<u32>(c2r[static_cast<u32>(color1) & 0xFu]) << 19);
    write_bp(static_cast<u8>(0x28 + (evenStage / 2)), val);
}

void GDSetTexImgPtr(GXTexMapID id, void* image_ptr) {
    GDWriteAuroraCmd(GX_AURORA_SET_TEX_IMG_PTR);
    GDWrite_u8(static_cast<u8>(id));
    GDWrite_u64(static_cast<u64>(reinterpret_cast<uintptr_t>(image_ptr)));
}

void GDSetTexImgPtrRaw(GXTexMapID id, u32 image_ptr_raw) {
    GDSetTexImgPtr(id, reinterpret_cast<void*>(static_cast<uintptr_t>(image_ptr_raw)));
}
void GDPatchTexImgPtr(void*) {}
void GDSetTexLookupMode(GXTexMapID, GXTexWrapMode, GXTexWrapMode, GXTexFilter, GXTexFilter, f32, f32, f32, u8, u8, GXAnisotropy) {}
void GDSetTexImgAttr(GXTexMapID, u16, u16, GXTexFmt) {}
void GDSetTexTlut(GXTexMapID, u32, GXTlutFmt) {}
void GDSetTexCached(GXTexMapID, u32, GXTexCacheSize, u32, GXTexCacheSize) {}
void GDSetTexPreLoaded(GXTexMapID, u32, u32) {}
void GDSetTexCoordScale(GXTexCoordID, u16, u16) {}
void GDSetTexCoordScale2(GXTexCoordID, u16, u8, u8, u16, u8, u8) {}
void GDSetTexCoordScaleAndTOEs(GXTexCoordID, u16, u8, u8, u16, u8, u8, u8, u8) {}
void GDLoadTlut(void*, u32, GXTlutSize) {}
void GDLoadTlutRaw(u32, u32, GXTlutSize) {}
void GDSetTevIndirect(GXTevStageID, GXIndTexStageID, GXIndTexFormat, GXIndTexBiasSel, GXIndTexMtxID,
                      GXIndTexWrap, GXIndTexWrap, u8, u8, GXIndTexAlphaSel) {}
void GDSetIndTexMtx(GXIndTexMtxID, const f32[2][3], s8) {}
void GDSetIndTexCoordScale(GXIndTexStageID, GXIndTexScale, GXIndTexScale, GXIndTexScale, GXIndTexScale) {}
void GDSetIndTexOrder(GXTexCoordID, GXTexMapID, GXTexCoordID, GXTexMapID, GXTexCoordID, GXTexMapID, GXTexCoordID, GXTexMapID) {}
void GDSetTevDirect(GXTevStageID) {}
void GDSetTevIndWarp(GXTevStageID, GXIndTexStageID, u8, u8, GXIndTexMtxID) {}
void GDSetTevIndTile(GXTevStageID, GXIndTexStageID, u16, u16, u16, u16, GXIndTexFormat, GXIndTexMtxID, GXIndTexBiasSel, GXIndTexAlphaSel) {}
void GDSetTevIndBumpST(GXTevStageID, GXIndTexStageID, GXIndTexMtxID) {}
void GDSetTevIndBumpXYZ(GXTevStageID, GXIndTexStageID, GXIndTexMtxID) {}
void GDSetTevIndRepeat(GXTevStageID) {}
void GDSetChanAmbColor(GXChannelID chan, GXColor color) {
    const u32 w = (static_cast<u32>(color.r) << 24) | (static_cast<u32>(color.g) << 16) |
                  (static_cast<u32>(color.b) << 8) | static_cast<u32>(color.a);
    GDWriteXFCmd(static_cast<u16>(0x100Au + (static_cast<u32>(chan) & 1u)), w);
}

void GDSetChanMatColor(GXChannelID chan, GXColor color) {
    const u32 w = (static_cast<u32>(color.r) << 24) | (static_cast<u32>(color.g) << 16) |
                  (static_cast<u32>(color.b) << 8) | static_cast<u32>(color.a);
    GDWriteXFCmd(static_cast<u16>(0x100Cu + (static_cast<u32>(chan) & 1u)), w);
}

void GDSetChanCtrl(GXChannelID chan, u8 enable, GXColorSrc amb_src, GXColorSrc mat_src,
                   u32 light_mask, GXDiffuseFn diff_fn, GXAttnFn attn_fn) {
    const u32 reg = (static_cast<u32>(mat_src) & 1u) |
                    ((enable ? 1u : 0u) << 1) |
                    ((light_mask & 0xFu) << 2) |
                    ((static_cast<u32>(amb_src) & 1u) << 6) |
                    ((static_cast<u32>(attn_fn == GX_AF_SPEC ? GX_DF_NONE : diff_fn) & 3u) << 7) |
                    ((attn_fn != GX_AF_NONE ? 1u : 0u) << 9) |
                    ((attn_fn != GX_AF_SPEC ? 1u : 0u) << 10) |
                    (((light_mask >> 4) & 0xFu) << 11);
    GDWriteXFCmd(static_cast<u16>(0x100Eu + (static_cast<u32>(chan) & 3u)), reg);
    if (chan == GX_COLOR0A0 || chan == GX_COLOR1A1) {
        GDWriteXFCmd(static_cast<u16>(0x1010u + (static_cast<u32>(chan) - static_cast<u32>(GX_COLOR0A0))), reg);
    }
}
void GDSetLightAttn(GXLightID, f32, f32, f32, f32, f32, f32) {}
void GDSetLightSpot(GXLightID, f32, GXSpotFn) {}
void GDSetLightDistAttn(GXLightID, f32, f32, GXDistAttnFn) {}
void GDSetLightColor(GXLightID, GXColor) {}
void GDSetLightPos(GXLightID, f32, f32, f32) {}
void GDSetLightDir(GXLightID, f32, f32, f32) {}
void GDSetSpecularDirHA(GXLightID, f32, f32, f32, f32, f32, f32) {}
void GDSetSpecularDir(GXLightID, f32, f32, f32) {}
void GDLoadLightObjIndx(u32, GXLightID) {}
void GDLoadPosMtxImm(const Mtx, u32) {}
void GDLoadPosMtxIndx(u16, u32) {}
void GDLoadNrmMtxImm(const Mtx, u32) {}
void GDLoadNrmMtxImm3x3(const f32[3][3], u32) {}
void GDLoadNrmMtxIndx3x3(u16, u32) {}
void GDLoadTexMtxImm(const Mtx mtx, u32 id, GXTexMtxType type) {
    if (!mtx) return;
    const u8 len = (type == GX_MTX2x4) ? 8u : 12u;
    const u16 addr = (id >= 64u) ? static_cast<u16>((id - 64u) * 4u + 0x0500u)
                                 : static_cast<u16>(id << 2);
    GDWriteXFCmdHdr(addr, len);
    for (u8 i = 0; i < len; ++i) {
        GDWrite_f32(mtx[i / 4u][i % 4u]);
    }
}
void GDLoadTexMtxIndx(u16, u32, GXTexMtxType) {}
void GDSetProjection(const Mtx44, GXProjectionType) {}

u16 __GDLightID2Index(GXLightID id) {
    u32 v = static_cast<u32>(id);
    u16 idx = 0;
    while (v > 1u && idx < 7u) {
        v >>= 1;
        ++idx;
    }
    return idx;
}

} // extern "C"

/* --- Minimal Aurora GX Display-List Reader & Optimizer (for J3DShapeDraw) --- */
namespace aurora::gx::dl {

static inline u16 dl_be16(const u8* p) {
    return static_cast<u16>((static_cast<u16>(p[0]) << 8) | p[1]);
}
static inline u32 dl_be32(const u8* p) {
    return (static_cast<u32>(p[0]) << 24) | (static_cast<u32>(p[1]) << 16) |
           (static_cast<u32>(p[2]) << 8) | p[3];
}

Reader::Reader(const u8* dl, u32 size, u8 stride)
    : mData(dl), mSize(size), mPos(0), mDesc(nullptr), mFmts(nullptr), mFailed(false) {
    VtxLayout lay{};
    lay.stride = stride;
    for (int i = 0; i < GX_MAX_VTXFMT; ++i) {
        mLayouts[i] = lay;
        mLayoutComputed[i] = true;
    }
}

Reader::Reader(const u8* dl, u32 size, const GXVtxDescList* desc, const VtxFmtLists* fmts)
    : mData(dl), mSize(size), mPos(0), mDesc(desc), mFmts(fmts), mFailed(false) {
    if (desc) {
        VtxLayout lay{};
        u8 off = 0;
        for (int i = 0; desc[i].attr != GX_VA_NULL; ++i) {
            const GXAttr a = desc[i].attr;
            const GXAttrType t = desc[i].type;
            if (a >= GX_VA_MAX_ATTR || t == GX_NONE) continue;
            u8 sz = 0;
            if (t == GX_INDEX8 || (t == GX_DIRECT && a >= GX_VA_PNMTXIDX && a <= GX_VA_TEX7MTXIDX)) sz = 1;
            else if (t == GX_INDEX16) sz = 2;
            else if (t == GX_DIRECT) sz = 4;
            lay.attrs[a] = VtxLayout::Attr{off, sz, t};
            off = static_cast<u8>(off + sz);
        }
        lay.stride = off;
        for (int i = 0; i < GX_MAX_VTXFMT; ++i) {
            mLayouts[i] = lay;
            mLayoutComputed[i] = true;
        }
    }
}

u16 DrawCmd::attr_idx(u32 v, GXAttr attr) const {
    if (!layout || attr >= GX_VA_MAX_ATTR || !vertices) return 0;
    const auto& a = layout->attrs[attr];
    if (a.type == GX_NONE || a.size == 0) return 0;
    const u8* p = vtx(v) + a.offset;
    if (a.size == 1) return *p;
    if (a.size == 2) return dl_be16(p);
    return 0;
}

u16 DrawCmd::index(u32 i) const {
    if (!indices || i >= indexCount) return 0;
    u16 idx = 0;
    std::memcpy(&idx, indices + i * 2, 2);
    return idx;
}

std::optional<Command> Reader::next() {
    while (mData && mPos < mSize) {
        const u32 start = mPos;
        const u8 op = mData[mPos++];
        if (op == 0x00) {
            continue; // GX_NOP
        }
        if (op == GX_LOAD_CP_REG) {
            if (mPos + 5 > mSize) { mFailed = true; return std::nullopt; }
            mPos += 5;
            return Command{Command::Kind::Passthrough, mData + start, mPos - start, {}};
        }
        if (op == GX_LOAD_BP_REG) {
            if (mPos + 4 > mSize) { mFailed = true; return std::nullopt; }
            mPos += 4;
            return Command{Command::Kind::Passthrough, mData + start, mPos - start, {}};
        }
        if (op == GX_LOAD_XF_REG) {
            if (mPos + 4 > mSize) { mFailed = true; return std::nullopt; }
            const u16 cnt = static_cast<u16>(dl_be16(mData + mPos) + 1);
            mPos += 4 + static_cast<u32>(cnt) * 4u;
            if (mPos > mSize) { mFailed = true; return std::nullopt; }
            return Command{Command::Kind::Passthrough, mData + start, mPos - start, {}};
        }
        if (op == GX_LOAD_INDX_A || op == GX_LOAD_INDX_B || op == GX_LOAD_INDX_C || op == GX_LOAD_INDX_D) {
            if (mPos + 4 > mSize) { mFailed = true; return std::nullopt; }
            mPos += 4;
            return Command{Command::Kind::Passthrough, mData + start, mPos - start, {}};
        }
        if (op == GX_CMD_CALL_DL) {
            if (mPos + 8 > mSize) { mFailed = true; return std::nullopt; }
            mPos += 8;
            return Command{Command::Kind::Passthrough, mData + start, mPos - start, {}};
        }
        if ((op & 0x80u) != 0) {
            if (mPos + 2 > mSize) { mFailed = true; return std::nullopt; }
            const GXPrimitive prim = static_cast<GXPrimitive>(op & 0xF8u);
            const GXVtxFmt fmt = static_cast<GXVtxFmt>(op & 0x07u);
            const u16 vcount = dl_be16(mData + mPos);
            mPos += 2;
            const VtxLayout* lay = (mLayoutComputed[fmt] && mLayouts[fmt]) ? &(*mLayouts[fmt]) : nullptr;
            if (!lay || lay->stride == 0) { mFailed = true; return std::nullopt; }
            const u32 vbytes = static_cast<u32>(vcount) * lay->stride;
            if (mPos + vbytes > mSize) { mFailed = true; return std::nullopt; }
            const u8* verts = mData + mPos;
            mPos += vbytes;
            Command cmd{};
            cmd.kind = Command::Kind::Draw;
            cmd.data = mData + start;
            cmd.size = mPos - start;
            cmd.draw = DrawCmd{prim, fmt, vcount, verts, lay, nullptr, 0};
            return cmd;
        }
        // Unknown opcode: stop cleanly
        mFailed = true;
        return std::nullopt;
    }
    return std::nullopt;
}

std::optional<std::vector<u8>> optimize(const u8*, u32, const GXVtxDescList*, const VtxFmtLists*) {
    // Keep original big-endian GX display list verbatim for direct PSP GXCallDisplayList execution
    return std::nullopt;
}

} // namespace aurora::gx::dl
