//! VFPU-accelerated GameCube Dolphin `MTX` (3x4 / 4x4 row-major) & `VEC` math
//! using `AndrewAltimit/rust-psp`'s `vfpu_asm!` macro.
//!
//! All pointer inputs are safely handled even when only 4-byte aligned
//! (GameCube `Mtx` structs are 4-byte aligned, whereas PSP VFPU `lv.q`/`sv.q`
//! require 16-byte alignment).

#[repr(C, align(16))]
#[derive(Clone, Copy)]
struct AlignedMat4([f32; 16]);

#[repr(C, align(16))]
#[derive(Clone, Copy)]
struct AlignedVec4([f32; 4]);

#[repr(C)]
pub struct TpSkinBatchParams {
    pub matrices_3x4: *const f32,
    pub src_pos: *const f32,
    pub mtx_indices: *const u8,
    pub weights: *const f32,
    pub dst_pos: *mut f32,
    pub count: u32,
}

#[inline(always)]
unsafe fn load_mtx34_aligned(src: *const f32) -> AlignedMat4 {
    let s = unsafe { core::slice::from_raw_parts(src, 12) };
    AlignedMat4([
        s[0], s[1], s[2], s[3],
        s[4], s[5], s[6], s[7],
        s[8], s[9], s[10], s[11],
        0.0, 0.0, 0.0, 1.0,
    ])
}

#[inline(always)]
unsafe fn store_mtx34(dst: *mut f32, m: &AlignedMat4) {
    let d = unsafe { core::slice::from_raw_parts_mut(dst, 12) };
    d.copy_from_slice(&m.0[..12]);
}

/// Row-major 3x4 affine matrix multiplication: `out = a * b`.
/// Safe when `out` aliases `a` or `b`.
#[cfg_attr(target_os = "psp", unsafe(export_name = "tp_rust_mtx_concat_o32"))]
#[cfg_attr(not(target_os = "psp"), unsafe(export_name = "tp_rust_mtx_concat"))]
pub unsafe extern "C" fn tp_rust_mtx_concat(a: *const f32, b: *const f32, out: *mut f32) {
    if a.is_null() || b.is_null() || out.is_null() {
        return;
    }
    let ma = unsafe { load_mtx34_aligned(a) };
    let mb = unsafe { load_mtx34_aligned(b) };
    let mut mc = AlignedMat4([0.0; 16]);

    #[cfg(target_os = "psp")]
    unsafe {
        // Loading rows of row-major A into C000..C030 stores A^T in M000.
        // Loading rows of row-major B into C100..C130 stores B^T in M100.
        // vmmul.q M200, M100, M000 computes B^T * A^T = (A * B)^T, so C200..C230
        // hold the exact rows of A * B in row-major order.
        let ap = ma.0.as_ptr();
        let bp = mb.0.as_ptr();
        let cp = mc.0.as_mut_ptr();
        crate::vfpu_asm!(
            "lv.q C000, 0({ap})",
            "lv.q C010, 16({ap})",
            "lv.q C020, 32({ap})",
            "lv.q C030, 48({ap})",
            "lv.q C100, 0({bp})",
            "lv.q C110, 16({bp})",
            "lv.q C120, 32({bp})",
            "lv.q C130, 48({bp})",
            "vmmul.q M200, M100, M000",
            "sv.q C200, 0({cp})",
            "sv.q C210, 16({cp})",
            "sv.q C220, 32({cp})",
            ap = in(reg) ap,
            bp = in(reg) bp,
            cp = in(reg) cp,
            options(nostack),
        );
    }

    #[cfg(not(target_os = "psp"))]
    {
        for r in 0..3 {
            for c in 0..4 {
                let mut sum = 0.0f32;
                for k in 0..4 {
                    sum += ma.0[r * 4 + k] * mb.0[k * 4 + c];
                }
                mc.0[r * 4 + c] = sum;
            }
        }
    }

    unsafe { store_mtx34(out, &mc) };
}

/// Row-major 4x4 matrix multiplication: `out = a * b`.
#[cfg_attr(target_os = "psp", unsafe(export_name = "tp_rust_mtx44_concat_o32"))]
#[cfg_attr(not(target_os = "psp"), unsafe(export_name = "tp_rust_mtx44_concat"))]
pub unsafe extern "C" fn tp_rust_mtx44_concat(a: *const f32, b: *const f32, out: *mut f32) {
    if a.is_null() || b.is_null() || out.is_null() {
        return;
    }
    let mut ma = AlignedMat4([0.0; 16]);
    let mut mb = AlignedMat4([0.0; 16]);
    let mut mc = AlignedMat4([0.0; 16]);
    unsafe {
        ma.0.copy_from_slice(core::slice::from_raw_parts(a, 16));
        mb.0.copy_from_slice(core::slice::from_raw_parts(b, 16));
    }

    #[cfg(target_os = "psp")]
    unsafe {
        let ap = ma.0.as_ptr();
        let bp = mb.0.as_ptr();
        let cp = mc.0.as_mut_ptr();
        crate::vfpu_asm!(
            "lv.q C000, 0({ap})",
            "lv.q C010, 16({ap})",
            "lv.q C020, 32({ap})",
            "lv.q C030, 48({ap})",
            "lv.q C100, 0({bp})",
            "lv.q C110, 16({bp})",
            "lv.q C120, 32({bp})",
            "lv.q C130, 48({bp})",
            "vmmul.q M200, M100, M000",
            "sv.q C200, 0({cp})",
            "sv.q C210, 16({cp})",
            "sv.q C220, 32({cp})",
            "sv.q C230, 48({cp})",
            ap = in(reg) ap,
            bp = in(reg) bp,
            cp = in(reg) cp,
            options(nostack),
        );
    }

    #[cfg(not(target_os = "psp"))]
    {
        for r in 0..4 {
            for c in 0..4 {
                let mut sum = 0.0f32;
                for k in 0..4 {
                    sum += ma.0[r * 4 + k] * mb.0[k * 4 + c];
                }
                mc.0[r * 4 + c] = sum;
            }
        }
    }

    unsafe {
        core::slice::from_raw_parts_mut(out, 16).copy_from_slice(&mc.0);
    }
}

/// Transform 3D point `src` by 3x4 row-major affine matrix `m` (`dst = m * [x, y, z, 1]`).
#[cfg_attr(target_os = "psp", unsafe(export_name = "tp_rust_mtx_mult_vec_o32"))]
#[cfg_attr(not(target_os = "psp"), unsafe(export_name = "tp_rust_mtx_mult_vec"))]
pub unsafe extern "C" fn tp_rust_mtx_mult_vec(m: *const f32, src: *const f32, dst: *mut f32) {
    if m.is_null() || src.is_null() || dst.is_null() {
        return;
    }
    let mm = unsafe { load_mtx34_aligned(m) };
    let sv = unsafe { core::slice::from_raw_parts(src, 3) };
    let vin = AlignedVec4([sv[0], sv[1], sv[2], 1.0]);
    let mut vout = AlignedVec4([0.0; 4]);

    #[cfg(target_os = "psp")]
    unsafe {
        let mp = mm.0.as_ptr();
        let vp = vin.0.as_ptr();
        let op = vout.0.as_mut_ptr();
        crate::vfpu_asm!(
            "lv.q C000, 0({mp})",
            "lv.q C010, 16({mp})",
            "lv.q C020, 32({mp})",
            "lv.q C100, 0({vp})",
            "vdot.q S200, C000, C100",
            "vdot.q S201, C010, C100",
            "vdot.q S202, C020, C100",
            "sv.q C200, 0({op})",
            mp = in(reg) mp,
            vp = in(reg) vp,
            op = in(reg) op,
            options(nostack),
        );
    }

    #[cfg(not(target_os = "psp"))]
    {
        for r in 0..3 {
            vout.0[r] = mm.0[r * 4] * vin.0[0]
                + mm.0[r * 4 + 1] * vin.0[1]
                + mm.0[r * 4 + 2] * vin.0[2]
                + mm.0[r * 4 + 3];
        }
    }

    let d = unsafe { core::slice::from_raw_parts_mut(dst, 3) };
    d[0] = vout.0[0];
    d[1] = vout.0[1];
    d[2] = vout.0[2];
}

/// Transform 3D vector (scale + rotate only, ignoring translation) for normals.
#[cfg_attr(target_os = "psp", unsafe(export_name = "tp_rust_mtx_mult_vec_sr_o32"))]
#[cfg_attr(not(target_os = "psp"), unsafe(export_name = "tp_rust_mtx_mult_vec_sr"))]
pub unsafe extern "C" fn tp_rust_mtx_mult_vec_sr(m: *const f32, src: *const f32, dst: *mut f32) {
    if m.is_null() || src.is_null() || dst.is_null() {
        return;
    }
    let mm = unsafe { load_mtx34_aligned(m) };
    let sv = unsafe { core::slice::from_raw_parts(src, 3) };
    let vin = AlignedVec4([sv[0], sv[1], sv[2], 0.0]);
    let mut vout = AlignedVec4([0.0; 4]);

    #[cfg(target_os = "psp")]
    unsafe {
        let mp = mm.0.as_ptr();
        let vp = vin.0.as_ptr();
        let op = vout.0.as_mut_ptr();
        crate::vfpu_asm!(
            "lv.q C000, 0({mp})",
            "lv.q C010, 16({mp})",
            "lv.q C020, 32({mp})",
            "lv.q C100, 0({vp})",
            "vdot.t S200, C000, C100",
            "vdot.t S201, C010, C100",
            "vdot.t S202, C020, C100",
            "sv.q C200, 0({op})",
            mp = in(reg) mp,
            vp = in(reg) vp,
            op = in(reg) op,
            options(nostack),
        );
    }

    #[cfg(not(target_os = "psp"))]
    {
        for r in 0..3 {
            vout.0[r] = mm.0[r * 4] * vin.0[0]
                + mm.0[r * 4 + 1] * vin.0[1]
                + mm.0[r * 4 + 2] * vin.0[2];
        }
    }

    let d = unsafe { core::slice::from_raw_parts_mut(dst, 3) };
    d[0] = vout.0[0];
    d[1] = vout.0[1];
    d[2] = vout.0[2];
}

/// Batch transform an array of `count` 3D vertices by a single 3x4 matrix.
/// Loads the matrix into VFPU registers once for the entire vertex stream.
#[cfg_attr(target_os = "psp", unsafe(export_name = "tp_rust_mtx_mult_vec_array_o32"))]
#[cfg_attr(not(target_os = "psp"), unsafe(export_name = "tp_rust_mtx_mult_vec_array"))]
pub unsafe extern "C" fn tp_rust_mtx_mult_vec_array(
    m: *const f32,
    src: *const f32,
    dst: *mut f32,
    count: u32,
) {
    if m.is_null() || src.is_null() || dst.is_null() || count == 0 {
        return;
    }
    let mm = unsafe { load_mtx34_aligned(m) };

    #[cfg(target_os = "psp")]
    unsafe {
        let mp = mm.0.as_ptr();
        crate::vfpu_asm!(
            "lv.q C000, 0({mp})",
            "lv.q C010, 16({mp})",
            "lv.q C020, 32({mp})",
            "vone.s S103",
            mp = in(reg) mp,
            options(nostack),
        );
        for i in 0..(count as usize) {
            let s = src.add(i * 3);
            let d = dst.add(i * 3);
            let vx = AlignedVec4([*s, *s.add(1), *s.add(2), 1.0]);
            let mut vo = AlignedVec4([0.0; 4]);
            let vp = vx.0.as_ptr();
            let op = vo.0.as_mut_ptr();
            crate::vfpu_asm!(
                "lv.q C100, 0({vp})",
                "vdot.q S200, C000, C100",
                "vdot.q S201, C010, C100",
                "vdot.q S202, C020, C100",
                "sv.q C200, 0({op})",
                vp = in(reg) vp,
                op = in(reg) op,
                options(nostack),
            );
            *d = vo.0[0];
            *d.add(1) = vo.0[1];
            *d.add(2) = vo.0[2];
        }
    }

    #[cfg(not(target_os = "psp"))]
    unsafe {
        for i in 0..(count as usize) {
            let s = core::slice::from_raw_parts(src.add(i * 3), 3);
            let x = s[0];
            let y = s[1];
            let z = s[2];
            let d = core::slice::from_raw_parts_mut(dst.add(i * 3), 3);
            d[0] = mm.0[0] * x + mm.0[1] * y + mm.0[2] * z + mm.0[3];
            d[1] = mm.0[4] * x + mm.0[5] * y + mm.0[6] * z + mm.0[7];
            d[2] = mm.0[8] * x + mm.0[9] * y + mm.0[10] * z + mm.0[11];
        }
    }
}

/// Invert a 3x4 affine matrix (`src -> dst`). Returns 1 on success, 0 if singular.
#[cfg_attr(target_os = "psp", unsafe(export_name = "tp_rust_mtx_inverse_o32"))]
#[cfg_attr(not(target_os = "psp"), unsafe(export_name = "tp_rust_mtx_inverse"))]
pub unsafe extern "C" fn tp_rust_mtx_inverse(src: *const f32, dst: *mut f32) -> u32 {
    if src.is_null() || dst.is_null() {
        return 0;
    }
    let s = unsafe { core::slice::from_raw_parts(src, 12) };
    let m00 = s[0]; let m01 = s[1]; let m02 = s[2]; let m03 = s[3];
    let m10 = s[4]; let m11 = s[5]; let m12 = s[6]; let m13 = s[7];
    let m20 = s[8]; let m21 = s[9]; let m22 = s[10]; let m23 = s[11];

    let det = m00 * (m11 * m22 - m21 * m12)
        - m01 * (m10 * m22 - m20 * m12)
        + m02 * (m10 * m21 - m20 * m11);

    if det == 0.0 {
        return 0;
    }
    let inv_det = 1.0 / det;

    let r00 = (m11 * m22 - m21 * m12) * inv_det;
    let r01 = -(m01 * m22 - m21 * m02) * inv_det;
    let r02 = (m01 * m12 - m11 * m02) * inv_det;
    let r10 = -(m10 * m22 - m20 * m12) * inv_det;
    let r11 = (m00 * m22 - m20 * m02) * inv_det;
    let r12 = -(m00 * m12 - m10 * m02) * inv_det;
    let r20 = (m10 * m21 - m20 * m11) * inv_det;
    let r21 = -(m00 * m21 - m20 * m01) * inv_det;
    let r22 = (m00 * m11 - m10 * m01) * inv_det;

    let r03 = -(r00 * m03 + r01 * m13 + r02 * m23);
    let r13 = -(r10 * m03 + r11 * m13 + r12 * m23);
    let r23 = -(r20 * m03 + r21 * m13 + r22 * m23);

    let d = unsafe { core::slice::from_raw_parts_mut(dst, 12) };
    d[0] = r00; d[1] = r01; d[2] = r02; d[3] = r03;
    d[4] = r10; d[5] = r11; d[6] = r12; d[7] = r13;
    d[8] = r20; d[9] = r21; d[10] = r22; d[11] = r23;
    1
}

/// Transpose the upper-left 3x3 of a 3x4 matrix and zero translation (matches Dolphin `MTXTranspose`).
#[cfg_attr(target_os = "psp", unsafe(export_name = "tp_rust_mtx_transpose_o32"))]
#[cfg_attr(not(target_os = "psp"), unsafe(export_name = "tp_rust_mtx_transpose"))]
pub unsafe extern "C" fn tp_rust_mtx_transpose(src: *const f32, dst: *mut f32) {
    if src.is_null() || dst.is_null() {
        return;
    }
    let s = unsafe { core::slice::from_raw_parts(src, 12) };
    let tmp = [
        s[0], s[4], s[8], 0.0,
        s[1], s[5], s[9], 0.0,
        s[2], s[6], s[10], 0.0,
    ];
    unsafe { core::slice::from_raw_parts_mut(dst, 12).copy_from_slice(&tmp) };
}

/// Build a 3x4 axis rotation matrix (`axis: 0='x', 1='y', 2='z'`).
/// Uses single-instruction VFPU `vrot.p` hardware sin/cos on PSP!
#[cfg_attr(target_os = "psp", unsafe(export_name = "tp_rust_mtx_rot_rad_o32"))]
#[cfg_attr(not(target_os = "psp"), unsafe(export_name = "tp_rust_mtx_rot_rad"))]
pub unsafe extern "C" fn tp_rust_mtx_rot_rad(dst: *mut f32, axis: u32, rad_bits: u32) {
    if dst.is_null() {
        return;
    }
    let rad = f32::from_bits(rad_bits);
    let (s, c): (f32, f32);

    #[cfg(target_os = "psp")]
    unsafe {
        let mut sc = AlignedVec4([0.0; 4]);
        let scp = sc.0.as_mut_ptr();
        // VFPU vrot expects angle in units of pi/2 -> multiply radians by 2/pi
        let two_over_pi_bits = (rad * core::f32::consts::FRAC_2_PI).to_bits();
        crate::vfpu_asm!(
            "mtv {ang}, S002",
            "vrot.p C000, S002, [S, C]",
            "sv.q C000, 0({scp})",
            ang = in(reg) two_over_pi_bits,
            scp = in(reg) scp,
            options(nostack),
        );
        s = sc.0[0];
        c = sc.0[1];
    }

    #[cfg(not(target_os = "psp"))]
    {
        s = rad.sin();
        c = rad.cos();
    }

    let d = unsafe { core::slice::from_raw_parts_mut(dst, 12) };
    d.fill(0.0);
    match axis {
        0 | 88 | 120 => {
            // 'X' / 'x'
            d[0] = 1.0;
            d[5] = c;  d[6] = -s;
            d[9] = s;  d[10] = c;
        }
        1 | 89 | 121 => {
            // 'Y' / 'y'
            d[0] = c;  d[2] = s;
            d[5] = 1.0;
            d[8] = -s; d[10] = c;
        }
        _ => {
            // 'Z' / 'z'
            d[0] = c;  d[1] = -s;
            d[4] = s;  d[5] = c;
            d[10] = 1.0;
        }
    }
}

/// Normalize a 3D vector using VFPU `vdot.t` + `vrsq.s` + `vscl.t`.
#[cfg_attr(target_os = "psp", unsafe(export_name = "tp_rust_vec_normalize_o32"))]
#[cfg_attr(not(target_os = "psp"), unsafe(export_name = "tp_rust_vec_normalize"))]
pub unsafe extern "C" fn tp_rust_vec_normalize(src: *const f32, dst: *mut f32) {
    if src.is_null() || dst.is_null() {
        return;
    }
    let s = unsafe { core::slice::from_raw_parts(src, 3) };
    let sq = s[0] * s[0] + s[1] * s[1] + s[2] * s[2];
    if sq <= 1e-30 {
        let d = unsafe { core::slice::from_raw_parts_mut(dst, 3) };
        d[0] = 0.0;
        d[1] = 0.0;
        d[2] = 0.0;
        return;
    }

    let vin = AlignedVec4([s[0], s[1], s[2], 0.0]);
    let mut vout = AlignedVec4([0.0; 4]);

    #[cfg(target_os = "psp")]
    unsafe {
        let vp = vin.0.as_ptr();
        let op = vout.0.as_mut_ptr();
        crate::vfpu_asm!(
            "lv.q C000, 0({vp})",
            "vdot.t S010, C000, C000",
            "vrsq.s S010, S010",
            "vscl.t C000, C000, S010",
            "sv.q C000, 0({op})",
            vp = in(reg) vp,
            op = in(reg) op,
            options(nostack),
        );
    }

    #[cfg(not(target_os = "psp"))]
    {
        let inv = 1.0 / sq.sqrt();
        vout.0[0] = vin.0[0] * inv;
        vout.0[1] = vin.0[1] * inv;
        vout.0[2] = vin.0[2] * inv;
    }

    let d = unsafe { core::slice::from_raw_parts_mut(dst, 3) };
    d[0] = vout.0[0];
    d[1] = vout.0[1];
    d[2] = vout.0[2];
}

/// 3D cross product `out = a x b` using VFPU `vcrsp.t`.
#[cfg_attr(target_os = "psp", unsafe(export_name = "tp_rust_vec_cross_o32"))]
#[cfg_attr(not(target_os = "psp"), unsafe(export_name = "tp_rust_vec_cross"))]
pub unsafe extern "C" fn tp_rust_vec_cross(a: *const f32, b: *const f32, out: *mut f32) {
    if a.is_null() || b.is_null() || out.is_null() {
        return;
    }
    let sa = unsafe { core::slice::from_raw_parts(a, 3) };
    let sb = unsafe { core::slice::from_raw_parts(b, 3) };
    let va = AlignedVec4([sa[0], sa[1], sa[2], 0.0]);
    let vb = AlignedVec4([sb[0], sb[1], sb[2], 0.0]);
    let mut vo = AlignedVec4([0.0; 4]);

    #[cfg(target_os = "psp")]
    unsafe {
        let ap = va.0.as_ptr();
        let bp = vb.0.as_ptr();
        let op = vo.0.as_mut_ptr();
        crate::vfpu_asm!(
            "lv.q C000, 0({ap})",
            "lv.q C010, 0({bp})",
            "vcrsp.t C020, C000, C010",
            "sv.q C020, 0({op})",
            ap = in(reg) ap,
            bp = in(reg) bp,
            op = in(reg) op,
            options(nostack),
        );
    }

    #[cfg(not(target_os = "psp"))]
    {
        vo.0[0] = va.0[1] * vb.0[2] - va.0[2] * vb.0[1];
        vo.0[1] = va.0[2] * vb.0[0] - va.0[0] * vb.0[2];
        vo.0[2] = va.0[0] * vb.0[1] - va.0[1] * vb.0[0];
    }

    let d = unsafe { core::slice::from_raw_parts_mut(out, 3) };
    d[0] = vo.0[0];
    d[1] = vo.0[1];
    d[2] = vo.0[2];
}

/// 3D dot product returning IEEE-754 f32 bits in `$v0`.
#[cfg_attr(target_os = "psp", unsafe(export_name = "tp_rust_vec_dot_bits_o32"))]
#[cfg_attr(not(target_os = "psp"), unsafe(export_name = "tp_rust_vec_dot_bits"))]
pub unsafe extern "C" fn tp_rust_vec_dot_bits(a: *const f32, b: *const f32) -> u32 {
    if a.is_null() || b.is_null() {
        return 0;
    }
    let sa = unsafe { core::slice::from_raw_parts(a, 3) };
    let sb = unsafe { core::slice::from_raw_parts(b, 3) };
    let va = AlignedVec4([sa[0], sa[1], sa[2], 0.0]);
    let vb = AlignedVec4([sb[0], sb[1], sb[2], 0.0]);

    #[cfg(target_os = "psp")]
    unsafe {
        let mut res_bits: u32;
        let ap = va.0.as_ptr();
        let bp = vb.0.as_ptr();
        crate::vfpu_asm!(
            "lv.q C000, 0({ap})",
            "lv.q C010, 0({bp})",
            "vdot.t S020, C000, C010",
            "mfv {out}, S020",
            ap = in(reg) ap,
            bp = in(reg) bp,
            out = out(reg) res_bits,
            options(nostack),
        );
        res_bits
    }

    #[cfg(not(target_os = "psp"))]
    {
        (va.0[0] * vb.0[0] + va.0[1] * vb.0[1] + va.0[2] * vb.0[2]).to_bits()
    }
}

/// 3D vector magnitude returning IEEE-754 f32 bits in `$v0`.
#[cfg_attr(target_os = "psp", unsafe(export_name = "tp_rust_vec_mag_bits_o32"))]
#[cfg_attr(not(target_os = "psp"), unsafe(export_name = "tp_rust_vec_mag_bits"))]
pub unsafe extern "C" fn tp_rust_vec_mag_bits(a: *const f32) -> u32 {
    if a.is_null() {
        return 0;
    }
    let sa = unsafe { core::slice::from_raw_parts(a, 3) };
    let va = AlignedVec4([sa[0], sa[1], sa[2], 0.0]);

    #[cfg(target_os = "psp")]
    unsafe {
        let mut res_bits: u32;
        let ap = va.0.as_ptr();
        crate::vfpu_asm!(
            "lv.q C000, 0({ap})",
            "vdot.t S010, C000, C000",
            "vsqrt.s S010, S010",
            "mfv {out}, S010",
            ap = in(reg) ap,
            out = out(reg) res_bits,
            options(nostack),
        );
        res_bits
    }

    #[cfg(not(target_os = "psp"))]
    {
        (va.0[0] * va.0[0] + va.0[1] * va.0[1] + va.0[2] * va.0[2])
            .sqrt()
            .to_bits()
    }
}

/// Dual-bone skeletal skinning batch for J3D envelopes.
#[cfg_attr(target_os = "psp", unsafe(export_name = "tp_rust_skin_vertices_o32"))]
#[cfg_attr(not(target_os = "psp"), unsafe(export_name = "tp_rust_skin_vertices"))]
pub unsafe extern "C" fn tp_rust_skin_vertices(params: *const TpSkinBatchParams) {
    if params.is_null() {
        return;
    }
    let p = unsafe { &*params };
    if p.matrices_3x4.is_null()
        || p.src_pos.is_null()
        || p.mtx_indices.is_null()
        || p.weights.is_null()
        || p.dst_pos.is_null()
    {
        return;
    }

    for i in 0..(p.count as usize) {
        unsafe {
            let s = core::slice::from_raw_parts(p.src_pos.add(i * 3), 3);
            let idx0 = *p.mtx_indices.add(i * 2) as usize;
            let idx1 = *p.mtx_indices.add(i * 2 + 1) as usize;
            let w0 = *p.weights.add(i * 2);
            let w1 = *p.weights.add(i * 2 + 1);

            let mut p0 = [0.0f32; 3];
            tp_rust_mtx_mult_vec(p.matrices_3x4.add(idx0 * 12), s.as_ptr(), p0.as_mut_ptr());

            let d = core::slice::from_raw_parts_mut(p.dst_pos.add(i * 3), 3);
            if w1 == 0.0 {
                d[0] = p0[0];
                d[1] = p0[1];
                d[2] = p0[2];
            } else {
                let mut p1 = [0.0f32; 3];
                tp_rust_mtx_mult_vec(p.matrices_3x4.add(idx1 * 12), s.as_ptr(), p1.as_mut_ptr());
                d[0] = p0[0] * w0 + p1[0] * w1;
                d[1] = p0[1] * w0 + p1[1] * w1;
                d[2] = p0[2] * w0 + p1[2] * w1;
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_mtx_concat_and_inverse() {
        let a: [f32; 12] = [
            2.0, 0.0, 0.0, 10.0,
            0.0, 3.0, 0.0, 20.0,
            0.0, 0.0, 4.0, 30.0,
        ];
        let mut inv = [0.0f32; 12];
        let mut prod = [0.0f32; 12];
        unsafe {
            assert_eq!(tp_rust_mtx_inverse(a.as_ptr(), inv.as_mut_ptr()), 1);
            tp_rust_mtx_concat(a.as_ptr(), inv.as_ptr(), prod.as_mut_ptr());
        }
        let id: [f32; 12] = [
            1.0, 0.0, 0.0, 0.0,
            0.0, 1.0, 0.0, 0.0,
            0.0, 0.0, 1.0, 0.0,
        ];
        for i in 0..12 {
            assert!((prod[i] - id[i]).abs() < 1e-5, "idx {i}: {}", prod[i]);
        }
    }

    #[test]
    fn test_vec_math_and_rot() {
        let mut rot = [0.0f32; 12];
        let v = [1.0f32, 0.0, 0.0];
        let mut out = [0.0f32; 3];
        unsafe {
            tp_rust_mtx_rot_rad(rot.as_mut_ptr(), 2, core::f32::consts::FRAC_PI_2.to_bits());
            tp_rust_mtx_mult_vec(rot.as_ptr(), v.as_ptr(), out.as_mut_ptr());
        }
        assert!(out[0].abs() < 1e-5);
        assert!((out[1] - 1.0).abs() < 1e-5);
        assert!(out[2].abs() < 1e-5);

        let a = [3.0f32, 4.0, 0.0];
        let mut n = [0.0f32; 3];
        unsafe {
            let mag = f32::from_bits(tp_rust_vec_mag_bits(a.as_ptr()));
            assert!((mag - 5.0).abs() < 1e-5);
            tp_rust_vec_normalize(a.as_ptr(), n.as_mut_ptr());
            assert!((n[0] - 0.6).abs() < 1e-5);
            assert!((n[1] - 0.8).abs() < 1e-5);
        }
    }
}
