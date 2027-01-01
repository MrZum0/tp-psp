/*
 * mtx_psp.cpp
 * GameCube Dolphin MTX / VEC / QUAT implementation for Sony PSP.
 * Hot matrix & vector operations execute on the PSP's Allegrex VFPU via
 * the Rust `tp-psp-accel` crate (built on AndrewAltimit/rust-psp `vfpu_asm!`).
 */

#include <dolphin/mtx.h>
#include <dolphin/mtx/mtx44ext.h>
#include <tp_psp_accel.h>

#include <cmath>
#include <cstring>

static inline float f32_from_bits(uint32_t bits) {
    float f;
    std::memcpy(&f, &bits, sizeof(f));
    return f;
}

static inline uint32_t f32_to_bits(float f) {
    uint32_t bits;
    std::memcpy(&bits, &f, sizeof(bits));
    return bits;
}

extern "C" {

void C_MTXIdentity(Mtx m) {
    m[0][0] = 1.0f; m[0][1] = 0.0f; m[0][2] = 0.0f; m[0][3] = 0.0f;
    m[1][0] = 0.0f; m[1][1] = 1.0f; m[1][2] = 0.0f; m[1][3] = 0.0f;
    m[2][0] = 0.0f; m[2][1] = 0.0f; m[2][2] = 1.0f; m[2][3] = 0.0f;
}

void C_MTXCopy(const Mtx src, Mtx dst) {
    if (src == dst) return;
    const u32* s = reinterpret_cast<const u32*>(&src[0][0]);
    u32* d = reinterpret_cast<u32*>(&dst[0][0]);
    d[0] = s[0];  d[1] = s[1];  d[2] = s[2];  d[3] = s[3];
    d[4] = s[4];  d[5] = s[5];  d[6] = s[6];  d[7] = s[7];
    d[8] = s[8];  d[9] = s[9];  d[10] = s[10]; d[11] = s[11];
}

void C_MTXConcat(const Mtx a, const Mtx b, Mtx ab) {
    // Inline Allegrex VFPU 3x4 affine matrix multiply (zero trampoline, zero stack copy,
    // 4-byte-alignment safe via lv.s/sv.s, naturally aliasing-safe when ab == a or ab == b!).
    // Loading rows of row-major A into C000..C020 stores A^T in M000; B into M100 -> B^T.
    // Single hardware `vmmul.q M200, M100, M000` computes B^T * A^T = (A * B)^T!
    __asm__ volatile(
        "lv.s S000,  0(%[a])\n"  "lv.s S001,  4(%[a])\n"  "lv.s S002,  8(%[a])\n"  "lv.s S003, 12(%[a])\n"
        "lv.s S010, 16(%[a])\n"  "lv.s S011, 20(%[a])\n"  "lv.s S012, 24(%[a])\n"  "lv.s S013, 28(%[a])\n"
        "lv.s S020, 32(%[a])\n"  "lv.s S021, 36(%[a])\n"  "lv.s S022, 40(%[a])\n"  "lv.s S023, 44(%[a])\n"
        "vzero.q C030\n"         "vone.s S033\n"
        "lv.s S100,  0(%[b])\n"  "lv.s S101,  4(%[b])\n"  "lv.s S102,  8(%[b])\n"  "lv.s S103, 12(%[b])\n"
        "lv.s S110, 16(%[b])\n"  "lv.s S111, 20(%[b])\n"  "lv.s S112, 24(%[b])\n"  "lv.s S113, 28(%[b])\n"
        "lv.s S120, 32(%[b])\n"  "lv.s S121, 36(%[b])\n"  "lv.s S122, 40(%[b])\n"  "lv.s S123, 44(%[b])\n"
        "vzero.q C130\n"         "vone.s S133\n"
        "vmmul.q M200, M100, M000\n"
        "sv.s S200,  0(%[d])\n"  "sv.s S201,  4(%[d])\n"  "sv.s S202,  8(%[d])\n"  "sv.s S203, 12(%[d])\n"
        "sv.s S210, 16(%[d])\n"  "sv.s S211, 20(%[d])\n"  "sv.s S212, 24(%[d])\n"  "sv.s S213, 28(%[d])\n"
        "sv.s S220, 32(%[d])\n"  "sv.s S221, 36(%[d])\n"  "sv.s S222, 40(%[d])\n"  "sv.s S223, 44(%[d])\n"
        :
        : [a] "r"(a), [b] "r"(b), [d] "r"(ab)
        : "memory");
}

void C_MTXConcatArray(const Mtx a, const Mtx* srcBase, Mtx* dstBase, u32 count) {
    if (count == 0) return;
    // Load matrix A into VFPU M000 ONCE for the entire bone/instance array!
    __asm__ volatile(
        "lv.s S000,  0(%[a])\n"  "lv.s S001,  4(%[a])\n"  "lv.s S002,  8(%[a])\n"  "lv.s S003, 12(%[a])\n"
        "lv.s S010, 16(%[a])\n"  "lv.s S011, 20(%[a])\n"  "lv.s S012, 24(%[a])\n"  "lv.s S013, 28(%[a])\n"
        "lv.s S020, 32(%[a])\n"  "lv.s S021, 36(%[a])\n"  "lv.s S022, 40(%[a])\n"  "lv.s S023, 44(%[a])\n"
        "vzero.q C030\n"         "vone.s S033\n"
        "vzero.q C130\n"         "vone.s S133\n"
        :
        : [a] "r"(a)
        : "memory");
    for (u32 i = 0; i < count; ++i) {
        const Mtx* bp = &srcBase[i];
        Mtx* dp = &dstBase[i];
        __asm__ volatile(
            "lv.s S100,  0(%[b])\n"  "lv.s S101,  4(%[b])\n"  "lv.s S102,  8(%[b])\n"  "lv.s S103, 12(%[b])\n"
            "lv.s S110, 16(%[b])\n"  "lv.s S111, 20(%[b])\n"  "lv.s S112, 24(%[b])\n"  "lv.s S113, 28(%[b])\n"
            "lv.s S120, 32(%[b])\n"  "lv.s S121, 36(%[b])\n"  "lv.s S122, 40(%[b])\n"  "lv.s S123, 44(%[b])\n"
            "vmmul.q M200, M100, M000\n"
            "sv.s S200,  0(%[d])\n"  "sv.s S201,  4(%[d])\n"  "sv.s S202,  8(%[d])\n"  "sv.s S203, 12(%[d])\n"
            "sv.s S210, 16(%[d])\n"  "sv.s S211, 20(%[d])\n"  "sv.s S212, 24(%[d])\n"  "sv.s S213, 28(%[d])\n"
            "sv.s S220, 32(%[d])\n"  "sv.s S221, 36(%[d])\n"  "sv.s S222, 40(%[d])\n"  "sv.s S223, 44(%[d])\n"
            :
            : [b] "r"(bp), [d] "r"(dp)
            : "memory");
    }
}

void C_MTXTranspose(const Mtx src, Mtx xPose) {
    Mtx tmp;
    MtxPtr dst = (src == xPose) ? tmp : xPose;
    dst[0][0] = src[0][0]; dst[0][1] = src[1][0]; dst[0][2] = src[2][0]; dst[0][3] = 0.0f;
    dst[1][0] = src[0][1]; dst[1][1] = src[1][1]; dst[1][2] = src[2][1]; dst[1][3] = 0.0f;
    dst[2][0] = src[0][2]; dst[2][1] = src[1][2]; dst[2][2] = src[2][2]; dst[2][3] = 0.0f;
    if (dst == tmp) std::memcpy(xPose, tmp, sizeof(Mtx));
}

u32 C_MTXInverse(const Mtx src, Mtx inv) {
    return tp_rust_mtx_inverse(&src[0][0], &inv[0][0]);
}

u32 C_MTXInvXpose(const Mtx src, Mtx invX) {
    Mtx tmp;
    if (!tp_rust_mtx_inverse(&src[0][0], &tmp[0][0])) {
        return 0;
    }
    C_MTXTranspose(tmp, invX);
    return 1;
}

void C_MTXMultVec(const Mtx m, const Vec* src, Vec* dst) {
    __asm__ volatile(
        "lv.s S000,  0(%[m])\n" "lv.s S001,  4(%[m])\n" "lv.s S002,  8(%[m])\n" "lv.s S003, 12(%[m])\n"
        "lv.s S010, 16(%[m])\n" "lv.s S011, 20(%[m])\n" "lv.s S012, 24(%[m])\n" "lv.s S013, 28(%[m])\n"
        "lv.s S020, 32(%[m])\n" "lv.s S021, 36(%[m])\n" "lv.s S022, 40(%[m])\n" "lv.s S023, 44(%[m])\n"
        "lv.s S100,  0(%[s])\n" "lv.s S101,  4(%[s])\n" "lv.s S102,  8(%[s])\n" "vone.s S103\n"
        "vdot.q S200, C000, C100\n"
        "vdot.q S201, C010, C100\n"
        "vdot.q S202, C020, C100\n"
        "sv.s S200,  0(%[d])\n" "sv.s S201,  4(%[d])\n" "sv.s S202,  8(%[d])\n"
        :
        : [m] "r"(m), [s] "r"(src), [d] "r"(dst)
        : "memory");
}

void C_MTXMultVecArray(const Mtx m, const Vec* srcBase, Vec* dstBase, u32 count) {
    if (count == 0) return;
    __asm__ volatile(
        "lv.s S000,  0(%[m])\n" "lv.s S001,  4(%[m])\n" "lv.s S002,  8(%[m])\n" "lv.s S003, 12(%[m])\n"
        "lv.s S010, 16(%[m])\n" "lv.s S011, 20(%[m])\n" "lv.s S012, 24(%[m])\n" "lv.s S013, 28(%[m])\n"
        "lv.s S020, 32(%[m])\n" "lv.s S021, 36(%[m])\n" "lv.s S022, 40(%[m])\n" "lv.s S023, 44(%[m])\n"
        "vone.s S103\n"
        :
        : [m] "r"(m)
        : "memory");
    for (u32 i = 0; i < count; ++i) {
        const Vec* sp = &srcBase[i];
        Vec* dp = &dstBase[i];
        __asm__ volatile(
            "lv.s S100, 0(%[s])\n" "lv.s S101, 4(%[s])\n" "lv.s S102, 8(%[s])\n"
            "vdot.q S200, C000, C100\n"
            "vdot.q S201, C010, C100\n"
            "vdot.q S202, C020, C100\n"
            "sv.s S200, 0(%[d])\n" "sv.s S201, 4(%[d])\n" "sv.s S202, 8(%[d])\n"
            :
            : [s] "r"(sp), [d] "r"(dp)
            : "memory");
    }
}

void C_MTXMultVecSR(const Mtx m, const Vec* src, Vec* dst) {
    __asm__ volatile(
        "lv.s S000,  0(%[m])\n" "lv.s S001,  4(%[m])\n" "lv.s S002,  8(%[m])\n"
        "lv.s S010, 16(%[m])\n" "lv.s S011, 20(%[m])\n" "lv.s S012, 24(%[m])\n"
        "lv.s S020, 32(%[m])\n" "lv.s S021, 36(%[m])\n" "lv.s S022, 40(%[m])\n"
        "lv.s S100,  0(%[s])\n" "lv.s S101,  4(%[s])\n" "lv.s S102,  8(%[s])\n"
        "vdot.t S200, C000, C100\n"
        "vdot.t S201, C010, C100\n"
        "vdot.t S202, C020, C100\n"
        "sv.s S200,  0(%[d])\n" "sv.s S201,  4(%[d])\n" "sv.s S202,  8(%[d])\n"
        :
        : [m] "r"(m), [s] "r"(src), [d] "r"(dst)
        : "memory");
}

void C_MTXMultVecArraySR(const Mtx m, const Vec* srcBase, Vec* dstBase, u32 count) {
    if (count == 0) return;
    __asm__ volatile(
        "lv.s S000,  0(%[m])\n" "lv.s S001,  4(%[m])\n" "lv.s S002,  8(%[m])\n"
        "lv.s S010, 16(%[m])\n" "lv.s S011, 20(%[m])\n" "lv.s S012, 24(%[m])\n"
        "lv.s S020, 32(%[m])\n" "lv.s S021, 36(%[m])\n" "lv.s S022, 40(%[m])\n"
        :
        : [m] "r"(m)
        : "memory");
    for (u32 i = 0; i < count; ++i) {
        const Vec* sp = &srcBase[i];
        Vec* dp = &dstBase[i];
        __asm__ volatile(
            "lv.s S100, 0(%[s])\n" "lv.s S101, 4(%[s])\n" "lv.s S102, 8(%[s])\n"
            "vdot.t S200, C000, C100\n"
            "vdot.t S201, C010, C100\n"
            "vdot.t S202, C020, C100\n"
            "sv.s S200, 0(%[d])\n" "sv.s S201, 4(%[d])\n" "sv.s S202, 8(%[d])\n"
            :
            : [s] "r"(sp), [d] "r"(dp)
            : "memory");
    }
}

void C_MTXROMultVecArray(const ROMtx m, const Vec* srcBase, Vec* dstBase, u32 count) {
    for (u32 i = 0; i < count; ++i) {
        const float x = srcBase[i].x;
        const float y = srcBase[i].y;
        const float z = srcBase[i].z;
        dstBase[i].x = m[0][0] * x + m[1][0] * y + m[2][0] * z + m[3][0];
        dstBase[i].y = m[0][1] * x + m[1][1] * y + m[2][1] * z + m[3][1];
        dstBase[i].z = m[0][2] * x + m[1][2] * y + m[2][2] * z + m[3][2];
    }
}

void C_MTXQuat(Mtx m, const Quaternion* q) {
    const f32 s = 2.0f / (q->x * q->x + q->y * q->y + q->z * q->z + q->w * q->w);
    const f32 xs = q->x * s, ys = q->y * s, zs = q->z * s;
    const f32 wx = q->w * xs, wy = q->w * ys, wz = q->w * zs;
    const f32 xx = q->x * xs, xy = q->x * ys, xz = q->x * zs;
    const f32 yy = q->y * ys, yz = q->y * zs, zz = q->z * zs;

    m[0][0] = 1.0f - (yy + zz); m[0][1] = xy - wz;          m[0][2] = xz + wy;          m[0][3] = 0.0f;
    m[1][0] = xy + wz;          m[1][1] = 1.0f - (xx + zz); m[1][2] = yz - wx;          m[1][3] = 0.0f;
    m[2][0] = xz - wy;          m[2][1] = yz + wx;          m[2][2] = 1.0f - (xx + yy); m[2][3] = 0.0f;
}

void C_MTXReflect(Mtx m, const Vec* p, const Vec* n) {
    const f32 vxy = -2.0f * n->x * n->y;
    const f32 vxz = -2.0f * n->x * n->z;
    const f32 vyz = -2.0f * n->y * n->z;
    const f32 pdotn = 2.0f * (p->x * n->x + p->y * n->y + p->z * n->z);

    m[0][0] = 1.0f - 2.0f * n->x * n->x; m[0][1] = vxy; m[0][2] = vxz; m[0][3] = pdotn * n->x;
    m[1][0] = vxy; m[1][1] = 1.0f - 2.0f * n->y * n->y; m[1][2] = vyz; m[1][3] = pdotn * n->y;
    m[2][0] = vxz; m[2][1] = vyz; m[2][2] = 1.0f - 2.0f * n->z * n->z; m[2][3] = pdotn * n->z;
}

void C_MTXTrans(Mtx m, f32 xT, f32 yT, f32 zT) {
    C_MTXIdentity(m);
    m[0][3] = xT;
    m[1][3] = yT;
    m[2][3] = zT;
}

void C_MTXTransApply(const Mtx src, Mtx dst, f32 xT, f32 yT, f32 zT) {
    if (src != dst) {
        std::memcpy(dst, src, sizeof(Mtx));
    }
    dst[0][3] = src[0][3] + xT;
    dst[1][3] = src[1][3] + yT;
    dst[2][3] = src[2][3] + zT;
}

void C_MTXScale(Mtx m, f32 xS, f32 yS, f32 zS) {
    C_MTXIdentity(m);
    m[0][0] = xS;
    m[1][1] = yS;
    m[2][2] = zS;
}

void C_MTXScaleApply(const Mtx src, Mtx dst, f32 xS, f32 yS, f32 zS) {
    for (int c = 0; c < 4; ++c) {
        dst[0][c] = src[0][c] * xS;
        dst[1][c] = src[1][c] * yS;
        dst[2][c] = src[2][c] * zS;
    }
}

static inline void vfpu_sincos(f32 rad, f32* sinOut, f32* cosOut) {
    const uint32_t bits = f32_to_bits(rad);
    __asm__ volatile(
        "mtv %[rad], S002\n"
        "vcst.s S003, VFPU_2_PI\n"
        "vmul.s S002, S002, S003\n"
        "vrot.p C000, S002, [s, c]\n"
        "sv.s S000, 0(%[s])\n"
        "sv.s S001, 0(%[c])\n"
        :
        : [rad] "r"(bits), [s] "r"(sinOut), [c] "r"(cosOut)
        : "memory");
}

void C_MTXRotRad(Mtx m, char axis, f32 rad) {
    f32 s, c;
    vfpu_sincos(rad, &s, &c);
    C_MTXRotTrig(m, axis, s, c);
}

void C_MTXRotTrig(Mtx m, char axis, f32 sinA, f32 cosA) {
    std::memset(m, 0, sizeof(Mtx));
    switch (axis) {
    case 'x': case 'X':
        m[0][0] = 1.0f;
        m[1][1] = cosA; m[1][2] = -sinA;
        m[2][1] = sinA; m[2][2] = cosA;
        break;
    case 'y': case 'Y':
        m[0][0] = cosA;  m[0][2] = sinA;
        m[1][1] = 1.0f;
        m[2][0] = -sinA; m[2][2] = cosA;
        break;
    default:
        m[0][0] = cosA; m[0][1] = -sinA;
        m[1][0] = sinA; m[1][1] = cosA;
        m[2][2] = 1.0f;
        break;
    }
}

void C_MTXRotAxisRad(Mtx m, const Vec* axis, f32 rad) {
    Vec v;
    C_VECNormalize(axis, &v);
    f32 s, c;
    vfpu_sincos(rad, &s, &c);
    const f32 t = 1.0f - c;
    const f32 x = v.x, y = v.y, z = v.z;

    m[0][0] = t * x * x + c;     m[0][1] = t * x * y - s * z; m[0][2] = t * x * z + s * y; m[0][3] = 0.0f;
    m[1][0] = t * x * y + s * z; m[1][1] = t * y * y + c;     m[1][2] = t * y * z - s * x; m[1][3] = 0.0f;
    m[2][0] = t * x * z - s * y; m[2][1] = t * y * z + s * x; m[2][2] = t * z * z + c;     m[2][3] = 0.0f;
}

void C_MTXLookAt(Mtx m, const Point3d* camPos, const Vec* camUp, const Point3d* target) {
    Vec vLook{camPos->x - target->x, camPos->y - target->y, camPos->z - target->z};
    C_VECNormalize(&vLook, &vLook);
    Vec vRight;
    C_VECCrossProduct(camUp, &vLook, &vRight);
    C_VECNormalize(&vRight, &vRight);
    Vec vUp;
    C_VECCrossProduct(&vLook, &vRight, &vUp);

    m[0][0] = vRight.x; m[0][1] = vRight.y; m[0][2] = vRight.z; m[0][3] = -C_VECDotProduct(camPos, &vRight);
    m[1][0] = vUp.x;    m[1][1] = vUp.y;    m[1][2] = vUp.z;    m[1][3] = -C_VECDotProduct(camPos, &vUp);
    m[2][0] = vLook.x;  m[2][1] = vLook.y;  m[2][2] = vLook.z;  m[2][3] = -C_VECDotProduct(camPos, &vLook);
}

void C_MTXLightFrustum(Mtx m, f32 t, f32 b, f32 l, f32 r, f32 n, f32 scaleS, f32 scaleT, f32 transS, f32 transT) {
    const f32 tmp = 1.0f / (r - l);
    m[0][0] = (2.0f * n * tmp) * scaleS; m[0][1] = 0.0f;
    m[0][2] = ((r + l) * tmp) * scaleS - transS; m[0][3] = 0.0f;
    const f32 tmp2 = 1.0f / (t - b);
    m[1][0] = 0.0f; m[1][1] = (2.0f * n * tmp2) * scaleT;
    m[1][2] = ((t + b) * tmp2) * scaleT - transT; m[1][3] = 0.0f;
    m[2][0] = 0.0f; m[2][1] = 0.0f; m[2][2] = -1.0f; m[2][3] = 0.0f;
}

void C_MTXLightPerspective(Mtx m, f32 fovY, f32 aspect, f32 scaleS, f32 scaleT, f32 transS, f32 transT) {
    const f32 angle = fovY * 0.5f * 0.01745329252f;
    const f32 cot = 1.0f / tanf(angle);
    m[0][0] = (cot / aspect) * scaleS; m[0][1] = 0.0f; m[0][2] = -transS; m[0][3] = 0.0f;
    m[1][0] = 0.0f; m[1][1] = cot * scaleT; m[1][2] = -transT; m[1][3] = 0.0f;
    m[2][0] = 0.0f; m[2][1] = 0.0f; m[2][2] = -1.0f; m[2][3] = 0.0f;
}

void C_MTXLightOrtho(Mtx m, f32 t, f32 b, f32 l, f32 r, f32 scaleS, f32 scaleT, f32 transS, f32 transT) {
    const f32 tmp = 1.0f / (r - l);
    m[0][0] = (2.0f * tmp) * scaleS; m[0][1] = 0.0f; m[0][2] = 0.0f;
    m[0][3] = (-(r + l) * tmp) * scaleS + transS;
    const f32 tmp2 = 1.0f / (t - b);
    m[1][0] = 0.0f; m[1][1] = (2.0f * tmp2) * scaleT; m[1][2] = 0.0f;
    m[1][3] = (-(t + b) * tmp2) * scaleT + transT;
    m[2][0] = 0.0f; m[2][1] = 0.0f; m[2][2] = 0.0f; m[2][3] = 1.0f;
}

/* --- 4x4 Projection Matrices --- */
void C_MTX44Identity(Mtx44 m) {
    std::memset(m, 0, sizeof(Mtx44));
    m[0][0] = m[1][1] = m[2][2] = m[3][3] = 1.0f;
}

void C_MTX44Copy(const Mtx44 src, Mtx44 dst) {
    if (src != dst) std::memcpy(dst, src, sizeof(Mtx44));
}

void C_MTX44Concat(const Mtx44 a, const Mtx44 b, Mtx44 ab) {
    tp_rust_mtx44_concat(&a[0][0], &b[0][0], &ab[0][0]);
}

void C_MTXFrustum(Mtx44 m, f32 t, f32 b, f32 l, f32 r, f32 n, f32 f) {
    std::memset(m, 0, sizeof(Mtx44));
    m[0][0] = (2.0f * n) / (r - l);
    m[0][2] = (r + l) / (r - l);
    m[1][1] = (2.0f * n) / (t - b);
    m[1][2] = (t + b) / (t - b);
    m[2][2] = -n / (f - n);
    m[2][3] = -(f * n) / (f - n);
    m[3][2] = -1.0f;
}

void C_MTXPerspective(Mtx44 m, f32 fovY, f32 aspect, f32 n, f32 f) {
    std::memset(m, 0, sizeof(Mtx44));
    const f32 angle = fovY * 0.5f * 0.01745329252f;
    const f32 cot = 1.0f / tanf(angle);
    m[0][0] = cot / aspect;
    m[1][1] = cot;
    m[2][2] = -n / (f - n);
    m[2][3] = -(f * n) / (f - n);
    m[3][2] = -1.0f;
}

void C_MTXOrtho(Mtx44 m, f32 t, f32 b, f32 l, f32 r, f32 n, f32 f) {
    std::memset(m, 0, sizeof(Mtx44));
    m[0][0] = 2.0f / (r - l);
    m[0][3] = -(r + l) / (r - l);
    m[1][1] = 2.0f / (t - b);
    m[1][3] = -(t + b) / (t - b);
    m[2][2] = -1.0f / (f - n);
    m[2][3] = -f / (f - n);
    m[3][3] = 1.0f;
}

/* --- Vector Operations (Rust VFPU) --- */
void C_VECAdd(const Vec* a, const Vec* b, Vec* ab) {
    ab->x = a->x + b->x;
    ab->y = a->y + b->y;
    ab->z = a->z + b->z;
}

void C_VECSubtract(const Vec* a, const Vec* b, Vec* a_b) {
    a_b->x = a->x - b->x;
    a_b->y = a->y - b->y;
    a_b->z = a->z - b->z;
}

void C_VECScale(const Vec* src, Vec* dst, f32 scale) {
    dst->x = src->x * scale;
    dst->y = src->y * scale;
    dst->z = src->z * scale;
}

void C_VECNormalize(const Vec* src, Vec* unit) {
    const f32 m2 = src->x * src->x + src->y * src->y + src->z * src->z;
    if (m2 > 1e-12f) {
        const uint32_t m2Bits = f32_to_bits(m2);
        __asm__ volatile(
            "lv.s S000, 0(%[s])\n"
            "lv.s S001, 4(%[s])\n"
            "lv.s S002, 8(%[s])\n"
            "mtv %[m2], S010\n"
            "vrsq.s S010, S010\n"
            "vscl.t C000, C000, S010\n"
            "sv.s S000, 0(%[d])\n"
            "sv.s S001, 4(%[d])\n"
            "sv.s S002, 8(%[d])\n"
            :
            : [s] "r"(src), [d] "r"(unit), [m2] "r"(m2Bits)
            : "memory");
    } else {
        unit->x = 0.0f;
        unit->y = 0.0f;
        unit->z = 0.0f;
    }
}

f32 C_VECSquareMag(const Vec* v) {
    return v->x * v->x + v->y * v->y + v->z * v->z;
}

f32 C_VECMag(const Vec* v) {
    f32 out = 0.0f;
    __asm__ volatile(
        "lv.s S000, 0(%[v])\n"
        "lv.s S001, 4(%[v])\n"
        "lv.s S002, 8(%[v])\n"
        "vdot.t S010, C000, C000\n"
        "vsqrt.s S010, S010\n"
        "sv.s S010, 0(%[o])\n"
        :
        : [v] "r"(v), [o] "r"(&out)
        : "memory");
    return out;
}

f32 C_VECDotProduct(const Vec* a, const Vec* b) {
    return a->x * b->x + a->y * b->y + a->z * b->z;
}

void C_VECCrossProduct(const Vec* a, const Vec* b, Vec* axb) {
    const f32 ax = a->x, ay = a->y, az = a->z;
    const f32 bx = b->x, by = b->y, bz = b->z;
    axb->x = ay * bz - az * by;
    axb->y = az * bx - ax * bz;
    axb->z = ax * by - ay * bx;
}

f32 C_VECSquareDistance(const Vec* a, const Vec* b) {
    const f32 dx = a->x - b->x;
    const f32 dy = a->y - b->y;
    const f32 dz = a->z - b->z;
    return dx * dx + dy * dy + dz * dz;
}

f32 C_VECDistance(const Vec* a, const Vec* b) {
    const Vec d{a->x - b->x, a->y - b->y, a->z - b->z};
    return C_VECMag(&d);
}

void C_VECHalfAngle(const Vec* a, const Vec* b, Vec* half) {
    Vec a1{-a->x, -a->y, -a->z};
    Vec b1{-b->x, -b->y, -b->z};
    C_VECNormalize(&a1, &a1);
    C_VECNormalize(&b1, &b1);
    C_VECAdd(&a1, &b1, half);
    if (C_VECDotProduct(half, half) > 0.0f) {
        C_VECNormalize(half, half);
    }
}

void C_VECReflect(const Vec* src, const Vec* normal, Vec* dst) {
    Vec a{-src->x, -src->y, -src->z};
    Vec b = *normal;
    C_VECNormalize(&a, &a);
    C_VECNormalize(&b, &b);
    const f32 dot = C_VECDotProduct(&a, &b);
    dst->x = 2.0f * b.x * dot - a.x;
    dst->y = 2.0f * b.y * dot - a.y;
    dst->z = 2.0f * b.z * dot - a.z;
    C_VECNormalize(dst, dst);
}

/* --- Quaternion Operations --- */
void C_QUATAdd(const Quaternion* p, const Quaternion* q, Quaternion* r) {
    r->x = p->x + q->x; r->y = p->y + q->y; r->z = p->z + q->z; r->w = p->w + q->w;
}

void C_QUATSubtract(const Quaternion* p, const Quaternion* q, Quaternion* r) {
    r->x = p->x - q->x; r->y = p->y - q->y; r->z = p->z - q->z; r->w = p->w - q->w;
}

void C_QUATMultiply(const Quaternion* p, const Quaternion* q, Quaternion* pq) {
    Quaternion r;
    r.w = p->w * q->w - p->x * q->x - p->y * q->y - p->z * q->z;
    r.x = p->w * q->x + p->x * q->w + p->y * q->z - p->z * q->y;
    r.y = p->w * q->y + p->y * q->w + p->z * q->x - p->x * q->z;
    r.z = p->w * q->z + p->z * q->w + p->x * q->y - p->y * q->x;
    *pq = r;
}

void C_QUATScale(const Quaternion* q, Quaternion* r, f32 scale) {
    r->x = q->x * scale; r->y = q->y * scale; r->z = q->z * scale; r->w = q->w * scale;
}

f32 C_QUATDotProduct(const Quaternion* p, const Quaternion* q) {
    return p->x * q->x + p->y * q->y + p->z * q->z + p->w * q->w;
}

void C_QUATNormalize(const Quaternion* src, Quaternion* unit) {
    const f32 m2 = src->x * src->x + src->y * src->y + src->z * src->z + src->w * src->w;
    if (m2 > 1e-10f) {
        const uint32_t m2Bits = f32_to_bits(m2);
        __asm__ volatile(
            "lv.s S000,  0(%[s])\n"
            "lv.s S001,  4(%[s])\n"
            "lv.s S002,  8(%[s])\n"
            "lv.s S003, 12(%[s])\n"
            "mtv %[m2], S010\n"
            "vrsq.s S010, S010\n"
            "vscl.q C000, C000, S010\n"
            "sv.s S000,  0(%[d])\n"
            "sv.s S001,  4(%[d])\n"
            "sv.s S002,  8(%[d])\n"
            "sv.s S003, 12(%[d])\n"
            :
            : [s] "r"(src), [d] "r"(unit), [m2] "r"(m2Bits)
            : "memory");
    } else {
        unit->x = unit->y = unit->z = unit->w = 0.0f;
    }
}

void C_QUATInverse(const Quaternion* src, Quaternion* inv) {
    const f32 norm = C_QUATDotProduct(src, src);
    const f32 invNorm = (norm > 0.0f) ? (1.0f / norm) : 1.0f;
    inv->x = -src->x * invNorm;
    inv->y = -src->y * invNorm;
    inv->z = -src->z * invNorm;
    inv->w =  src->w * invNorm;
}

void C_QUATMtx(Quaternion* r, const Mtx m) {
    const f32 tr = m[0][0] + m[1][1] + m[2][2];
    if (tr > 0.0f) {
        const f32 s = sqrtf(tr + 1.0f);
        r->w = s * 0.5f;
        const f32 inv = 0.5f / s;
        r->x = (m[2][1] - m[1][2]) * inv;
        r->y = (m[0][2] - m[2][0]) * inv;
        r->z = (m[1][0] - m[0][1]) * inv;
    } else {
        int i = 0;
        if (m[1][1] > m[0][0]) i = 1;
        if (m[2][2] > m[i][i]) i = 2;
        static const int nxt[3] = {1, 2, 0};
        const int j = nxt[i], k = nxt[j];
        const f32 s = sqrtf((m[i][i] - (m[j][j] + m[k][k])) + 1.0f);
        f32 q[4];
        q[i] = s * 0.5f;
        const f32 inv = (s != 0.0f) ? (0.5f / s) : 0.0f;
        q[3] = (m[k][j] - m[j][k]) * inv;
        q[j] = (m[j][i] + m[i][j]) * inv;
        q[k] = (m[k][i] + m[i][k]) * inv;
        r->x = q[0]; r->y = q[1]; r->z = q[2]; r->w = q[3];
    }
}

void C_QUATSlerp(const Quaternion* p, const Quaternion* q, Quaternion* r, f32 t) {
    f32 cosTheta = C_QUATDotProduct(p, q);
    f32 scaleQ = 1.0f;
    if (cosTheta < 0.0f) {
        cosTheta = -cosTheta;
        scaleQ = -1.0f;
    }
    f32 s0, s1;
    if (1.0f - cosTheta > 0.00001f) {
        const f32 theta = acosf(cosTheta);
        const f32 invSin = 1.0f / sinf(theta);
        s0 = sinf((1.0f - t) * theta) * invSin;
        s1 = sinf(t * theta) * invSin * scaleQ;
    } else {
        s0 = 1.0f - t;
        s1 = t * scaleQ;
    }
    r->x = s0 * p->x + s1 * q->x;
    r->y = s0 * p->y + s1 * q->y;
    r->z = s0 * p->z + s1 * q->z;
    r->w = s0 * p->w + s1 * q->w;
}

void C_QUATLerp(const Quaternion* p, const Quaternion* q, Quaternion* r, f32 t) {
    r->x = p->x + t * (q->x - p->x);
    r->y = p->y + t * (q->y - p->y);
    r->z = p->z + t * (q->z - p->z);
    r->w = p->w + t * (q->w - p->w);
}

void C_QUATRotAxisRad(Quaternion* r, const Vec* axis, f32 rad) {
    Vec v;
    C_VECNormalize(axis, &v);
    const f32 half = rad * 0.5f;
    const f32 s = sinf(half);
    r->x = v.x * s;
    r->y = v.y * s;
    r->z = v.z * s;
    r->w = cosf(half);
}

/* --- Matrix Stack --- */
void MTXInitStack(MtxStack* sPtr, u32 numMtx) {
    if (sPtr) {
        sPtr->numMtx = numMtx;
        sPtr->stackPtr = sPtr->stackBase;
    }
}

MtxPtr MTXPush(MtxStack* sPtr, const Mtx m) {
    if (!sPtr) return nullptr;
    if (static_cast<u32>(sPtr->stackPtr - sPtr->stackBase) + 1 >= sPtr->numMtx) return nullptr;
    std::memcpy(sPtr->stackPtr, m, sizeof(Mtx));
    return sPtr->stackPtr++;
}

MtxPtr MTXPop(MtxStack* sPtr) {
    if (!sPtr || sPtr->stackPtr <= sPtr->stackBase) return nullptr;
    return --sPtr->stackPtr;
}

MtxPtr MTXGetStackPtr(const MtxStack* sPtr) {
    return sPtr ? sPtr->stackPtr : nullptr;
}

/* --- Paired-Single Vector Aliases (backed by our Rust Allegrex VFPU implementations) --- */
void PSVECNormalize(const Vec* src, Vec* unit) { C_VECNormalize(src, unit); }
f32 PSVECMag(const Vec* v) { return C_VECMag(v); }
f32 PSVECSquareMag(const Vec* v) { return C_VECSquareMag(v); }
f32 PSVECDistance(const Vec* a, const Vec* b) { return C_VECDistance(a, b); }
f32 PSVECSquareDistance(const Vec* a, const Vec* b) { return C_VECSquareDistance(a, b); }

} // extern "C"
