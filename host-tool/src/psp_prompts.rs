//! Clean-room procedural Sony PSP button prompt icon generator.
//!
//! Replaces GameCube controller prompt `.bti` textures (`A`, `B`, `X`, `Y`, `Z`, `L`, `R`,
//! `Start`, `C-Stick`, `Control Stick`, `D-Pad`) with crisp 4x4 supersampled anti-aliased
//! Sony PSP control scheme prompts (`Cross`, `Circle`, `Square`, `Triangle`, `SELECT`, `L`,
//! `R`, `START`, `D-Pad`, `Analog Nub`) inside `tex_cache.ptx` keyed under each original
//! GameCube `.bti`'s exact `gx_hash`.

use crate::gx_tex::{
    ConvertedPspTexture, GU_PSM_4444, GX_TF_I4, GX_TF_I8, GX_TF_IA4, GX_TF_IA8,
    compute_gx_tex_hash, gx_tex_byte_size, swizzle_psp_16x8,
};

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum PspPromptKind {
    // Glyph-only overlays (drawn over metallic circular/pill bases by .blo layouts)
    CrossGlyph,    // GC A -> PSP Cross (×)
    CircleGlyph,   // GC B -> PSP Circle (○)
    SquareGlyph,   // GC X -> PSP Square (□)
    TriangleGlyph, // GC Y -> PSP Triangle (△)
    LTriggerGlyph, // GC L -> PSP L
    RTriggerGlyph, // GC R -> PSP R
    SelectGlyph,   // GC Z -> PSP SEL

    // Base-only button silhouettes (replacing GC kidney-bean X/Y and shoulder Z/L/R bases)
    RoundFaceBase,
    ShoulderPillBase,
    SelectBase,

    // Complete self-contained icons (inline dialogue COutFont & standalone menu icons)
    CrossBadge,
    CircleBadge,
    SquareBadge,
    TriangleBadge,
    LTriggerBadge,
    RTriggerBadge,
    SelectBadge,
    StartBadge,
    DPadBadge,      // GC C-Stick (Camera) & GC D-Pad -> PSP D-Pad
    AnalogNubBadge, // GC 3D Control Stick -> PSP Analog Nub
}

/// Match a GameCube Twilight Princess `.bti` resource filename (case-insensitive) to its
/// corresponding Sony PSP control prompt replacement.
pub fn match_bti_prompt(file_name: &str) -> Option<PspPromptKind> {
    let base = file_name
        .rsplit(['/', '\\'])
        .next()
        .unwrap_or(file_name)
        .to_ascii_lowercase();
    match base.as_str() {
        // GC A -> PSP Cross (×)
        "tt_zelda_button_a_text.bti" => Some(PspPromptKind::CrossGlyph),
        "tt_zelda_button_a_8ia.bti" | "font_00.bti" => Some(PspPromptKind::CrossBadge),

        // GC B -> PSP Circle (○)
        "tt_zelda_button_b_text.bti" | "tt_ia4_bbtn.bti" => Some(PspPromptKind::CircleGlyph),
        "im_b_button_00.bti" | "im_b_button_01.bti" | "font_01.bti" => {
            Some(PspPromptKind::CircleBadge)
        }

        // GC X -> PSP Square (□)
        "tt_zelda_button_x_text.bti" => Some(PspPromptKind::SquareGlyph),
        "tt_zelda_button_x.bti" | "font_02.bti" => Some(PspPromptKind::SquareBadge),
        "tt_zelda_button_x_base.bti" => Some(PspPromptKind::RoundFaceBase),

        // GC Y -> PSP Triangle (△)
        "tt_zelda_button_y_text.bti" => Some(PspPromptKind::TriangleGlyph),
        "tt_zelda_button_y.bti" | "font_03.bti" => Some(PspPromptKind::TriangleBadge),
        "tt_zelda_button_y_base.bti" => Some(PspPromptKind::RoundFaceBase),

        // GC L -> PSP L Trigger
        "tt_zelda_button_l_text.bti" => Some(PspPromptKind::LTriggerGlyph),
        "tt_zelda_button_l_base.bti" => Some(PspPromptKind::ShoulderPillBase),
        "font_04.bti" => Some(PspPromptKind::LTriggerBadge),

        // GC R -> PSP R Trigger
        "tt_zelda_button_r_text.bti" | "im__zelda_button_r_text.bti" => {
            Some(PspPromptKind::RTriggerGlyph)
        }
        "tt_zelda_button_r_base.bti" => Some(PspPromptKind::ShoulderPillBase),
        "font_05.bti" => Some(PspPromptKind::RTriggerBadge),

        // GC Z -> PSP SELECT
        "im_zelda_button_z_text.bti" | "im_zelda__button_text_00.bti" => {
            Some(PspPromptKind::SelectGlyph)
        }
        "im_zelda_button_z_base.bti" => Some(PspPromptKind::SelectBase),
        "im_z_button_02.bti" | "font_06.bti" => Some(PspPromptKind::SelectBadge),

        // GC Start -> PSP START
        "tt_start_00.bti" | "font_08.bti" | "font_08_2.bti" | "font_08_up.bti" => {
            Some(PspPromptKind::StartBadge)
        }

        // GC C-Stick (Camera) & GC D-Pad -> PSP D-Pad
        "font_09.bti" | "font_09_2.bti" | "font_09_02.bti" | "cross_key_00.bti"
        | "font_10.bti" => Some(PspPromptKind::DPadBadge),

        // GC 3D Control Stick -> PSP Analog Nub
        "tt_ia4_3d_btn.bti"
        | "tt_title3dstickanim_00.bti"
        | "font_07_01.bti"
        | "font_07_02.bti" => Some(PspPromptKind::AnalogNubBadge),

        _ => None,
    }
}

fn is_monochrome_gx_fmt(fmt: u8) -> bool {
    matches!(fmt, GX_TF_I4 | GX_TF_I8 | GX_TF_IA4 | GX_TF_IA8)
}

fn clamp_prompt_pow2(v: u16, max_dim: u16) -> u16 {
    let target = v.clamp(32, max_dim.min(128));
    let mut p = 32u16;
    while p < target && p < 128 {
        p <<= 1;
    }
    p.min(max_dim.max(32))
}

#[inline]
fn dist_segment(px: f32, py: f32, ax: f32, ay: f32, bx: f32, by: f32) -> f32 {
    let vx = bx - ax;
    let vy = by - ay;
    let wx = px - ax;
    let wy = py - ay;
    let c1 = wx * vx + wy * vy;
    if c1 <= 0.0 {
        return (wx * wx + wy * wy).sqrt();
    }
    let c2 = vx * vx + vy * vy;
    if c2 <= c1 {
        let dx = px - bx;
        let dy = py - by;
        return (dx * dx + dy * dy).sqrt();
    }
    let t = c1 / c2;
    let dx = px - (ax + t * vx);
    let dy = py - (ay + t * vy);
    (dx * dx + dy * dy).sqrt()
}

#[inline]
fn sdf_rounded_box(px: f32, py: f32, hx: f32, hy: f32, r: f32) -> f32 {
    let qx = px.abs() - (hx - r);
    let qy = py.abs() - (hy - r);
    let ox = qx.max(0.0);
    let oy = qy.max(0.0);
    (ox * ox + oy * oy).sqrt() + qx.max(qy).min(0.0) - r
}

#[inline]
fn sdf_cross_glyph(x: f32, y: f32, r: f32, half_thick: f32) -> f32 {
    let d1 = dist_segment(x, y, -r, -r, r, r);
    let d2 = dist_segment(x, y, -r, r, r, -r);
    d1.min(d2) - half_thick
}

#[inline]
fn sdf_circle_glyph(x: f32, y: f32, r: f32, half_thick: f32) -> f32 {
    ((x * x + y * y).sqrt() - r).abs() - half_thick
}

#[inline]
fn sdf_square_glyph(x: f32, y: f32, r: f32, half_thick: f32) -> f32 {
    let d_box = (x.abs() - r).max(y.abs() - r);
    d_box.abs() - half_thick
}

#[inline]
fn sdf_triangle_glyph(x: f32, y: f32, r: f32, half_thick: f32) -> f32 {
    // Equilateral upward triangle centered visually at (0, 0)
    let ax = 0.0;
    let ay = -r * 1.05;
    let bx = -r * 0.96;
    let by = r * 0.72;
    let cx = r * 0.96;
    let cy = r * 0.72;
    let d1 = dist_segment(x, y, ax, ay, bx, by);
    let d2 = dist_segment(x, y, bx, by, cx, cy);
    let d3 = dist_segment(x, y, cx, cy, ax, ay);
    d1.min(d2).min(d3) - half_thick
}

/// Crisp geometric stroke letters (`L`, `R`, `S`, `E`, `T`, `A`) in local coords [-1, 1] x [-1, 1].
fn sdf_letter(ch: char, x: f32, y: f32, half_thick: f32) -> f32 {
    match ch {
        'L' => {
            let v = dist_segment(x, y, -0.52, -0.82, -0.52, 0.82);
            let h = dist_segment(x, y, -0.52, 0.82, 0.58, 0.82);
            v.min(h) - half_thick
        }
        'R' => {
            let stem = dist_segment(x, y, -0.55, -0.82, -0.55, 0.82);
            let top = dist_segment(x, y, -0.55, -0.82, 0.18, -0.82);
            let mid = dist_segment(x, y, -0.55, 0.02, 0.18, 0.02);
            let bowl = if x >= 0.15 {
                let dx = x - 0.15;
                let dy = y + 0.40;
                ((dx * dx + dy * dy).sqrt() - 0.42).abs()
            } else {
                10.0
            };
            let leg = dist_segment(x, y, 0.05, 0.02, 0.58, 0.82);
            stem.min(top).min(mid).min(bowl).min(leg) - half_thick
        }
        'S' => {
            let top = dist_segment(x, y, -0.45, -0.80, 0.52, -0.80);
            let ul = dist_segment(x, y, -0.52, -0.80, -0.52, -0.02);
            let mid = dist_segment(x, y, -0.52, -0.02, 0.52, 0.02);
            let lr = dist_segment(x, y, 0.52, 0.02, 0.52, 0.80);
            let bot = dist_segment(x, y, -0.52, 0.80, 0.45, 0.80);
            top.min(ul).min(mid).min(lr).min(bot) - half_thick
        }
        'E' => {
            let v = dist_segment(x, y, -0.52, -0.80, -0.52, 0.80);
            let t = dist_segment(x, y, -0.52, -0.80, 0.52, -0.80);
            let m = dist_segment(x, y, -0.52, 0.0, 0.36, 0.0);
            let b = dist_segment(x, y, -0.52, 0.80, 0.52, 0.80);
            v.min(t).min(m).min(b) - half_thick
        }
        'T' => {
            let t = dist_segment(x, y, -0.60, -0.80, 0.60, -0.80);
            let v = dist_segment(x, y, 0.0, -0.80, 0.0, 0.80);
            t.min(v) - half_thick
        }
        'A' => {
            let l = dist_segment(x, y, 0.0, -0.82, -0.58, 0.82);
            let r = dist_segment(x, y, 0.0, -0.82, 0.58, 0.82);
            let b = dist_segment(x, y, -0.34, 0.22, 0.34, 0.22);
            l.min(r).min(b) - half_thick
        }
        _ => 10.0,
    }
}

fn sdf_word(word: &str, x: f32, y: f32, scale_x: f32, scale_y: f32, half_thick: f32) -> f32 {
    let n = word.chars().count();
    if n == 0 {
        return 10.0;
    }
    let step = (2.0 * scale_x) / (n as f32);
    let mut best = 10.0f32;
    for (i, ch) in word.chars().enumerate() {
        let cx = -scale_x + step * (i as f32 + 0.5);
        let lx = (x - cx) / (step * 0.44);
        let ly = y / scale_y;
        let d = sdf_letter(ch, lx, ly, half_thick) * (step * 0.44).min(scale_y);
        if d < best {
            best = d;
        }
    }
    best
}

fn sdf_dpad(x: f32, y: f32) -> (f32, f32) {
    // Classic 4-way Sony PSP D-Pad cross + subtle center dimple
    let horiz = sdf_rounded_box(x, y, 0.78, 0.28, 0.08);
    let vert = sdf_rounded_box(x, y, 0.28, 0.78, 0.08);
    let body = horiz.min(vert);
    let center_ring = ((x * x + y * y).sqrt() - 0.14).abs() - 0.04;
    (body, center_ring)
}

fn sample_prompt_pixel(kind: PspPromptKind, nx: f32, ny: f32, mask_mode: bool) -> [f32; 4] {
    // nx, ny in [-1, 1]
    let rad = (nx * nx + ny * ny).sqrt();
    let soft = 0.035f32;
    let cov = |d: f32| -> f32 { ((soft - d) / (2.0 * soft)).clamp(0.0, 1.0) };

    let blend_over = |bg: [f32; 4], fg: [f32; 4]| -> [f32; 4] {
        let fa = fg[3];
        let out_a = fa + bg[3] * (1.0 - fa);
        if out_a <= 1e-5 {
            return [0.0; 4];
        }
        [
            (fg[0] * fa + bg[0] * bg[3] * (1.0 - fa)) / out_a,
            (fg[1] * fa + bg[1] * bg[3] * (1.0 - fa)) / out_a,
            (fg[2] * fa + bg[2] * bg[3] * (1.0 - fa)) / out_a,
            out_a,
        ]
    };

    // Mask mode returns pure white RGB with clean alpha so Twilight Princess TEV colorization works seamlessly
    let make_mask = |a: f32| -> [f32; 4] { [1.0, 1.0, 1.0, a.clamp(0.0, 1.0)] };

    // Sleek dark PSP glossy circular face-button body for full-color mode
    let draw_circle_body = |accent: [f32; 3], glyph_d: f32| -> [f32; 4] {
        let outer = cov(rad - 0.88);
        let rim = cov((rad - 0.81).abs() - 0.065);
        let glyph = cov(glyph_d);
        if mask_mode {
            // Subtle translucent fill + crisp ring + 100% solid glyph
            let a = (outer * 0.24).max(rim * 0.88).max(glyph);
            return make_mask(a);
        }
        let shade = (0.14 + 0.09 * (0.5 - ny * 0.5)).clamp(0.08, 0.28);
        let bg = [shade, shade + 0.01, shade + 0.04, outer * 0.96];
        let rim_c = [
            0.35 + accent[0] * 0.45,
            0.35 + accent[1] * 0.45,
            0.38 + accent[2] * 0.45,
            rim * 0.92,
        ];
        let fg_c = [accent[0], accent[1], accent[2], glyph];
        blend_over(blend_over(bg, rim_c), fg_c)
    };

    // Sleek PSP pill body (L / R / SELECT / START)
    let draw_pill_body = |hx: f32, hy: f32, radius: f32, text_d: f32, accent: [f32; 3]| -> [f32; 4] {
        let d_pill = sdf_rounded_box(nx, ny, hx, hy, radius);
        let outer = cov(d_pill);
        let rim = cov(d_pill.abs() - 0.055);
        let glyph = cov(text_d);
        if mask_mode {
            let a = (outer * 0.26).max(rim * 0.90).max(glyph);
            return make_mask(a);
        }
        let shade = (0.16 + 0.10 * (0.5 - ny * 0.5)).clamp(0.10, 0.30);
        let bg = [shade, shade + 0.02, shade + 0.05, outer * 0.96];
        let rim_c = [0.76, 0.82, 0.90, rim * 0.92];
        let fg_c = [accent[0], accent[1], accent[2], glyph];
        blend_over(blend_over(bg, rim_c), fg_c)
    };

    match kind {
        PspPromptKind::CrossGlyph => {
            let a = cov(sdf_cross_glyph(nx, ny, 0.56, 0.13));
            if mask_mode { make_mask(a) } else { [0.43, 0.69, 1.0, a] }
        }
        PspPromptKind::CircleGlyph => {
            let a = cov(sdf_circle_glyph(nx, ny, 0.54, 0.125));
            if mask_mode { make_mask(a) } else { [0.98, 0.39, 0.39, a] }
        }
        PspPromptKind::SquareGlyph => {
            let a = cov(sdf_square_glyph(nx, ny, 0.50, 0.125));
            if mask_mode { make_mask(a) } else { [0.94, 0.49, 0.78, a] }
        }
        PspPromptKind::TriangleGlyph => {
            let a = cov(sdf_triangle_glyph(nx, ny, 0.56, 0.12));
            if mask_mode { make_mask(a) } else { [0.31, 0.86, 0.62, a] }
        }
        PspPromptKind::LTriggerGlyph => {
            let a = cov(sdf_letter('L', nx / 0.68, ny / 0.68, 0.22) * 0.68);
            if mask_mode { make_mask(a) } else { [0.95, 0.97, 1.0, a] }
        }
        PspPromptKind::RTriggerGlyph => {
            let a = cov(sdf_letter('R', nx / 0.68, ny / 0.68, 0.22) * 0.68);
            if mask_mode { make_mask(a) } else { [0.95, 0.97, 1.0, a] }
        }
        PspPromptKind::SelectGlyph => {
            let a = cov(sdf_word("SEL", nx, ny, 0.82, 0.46, 0.24));
            if mask_mode { make_mask(a) } else { [0.92, 0.96, 1.0, a] }
        }
        PspPromptKind::RoundFaceBase => {
            let outer = cov(rad - 0.88);
            let rim = cov((rad - 0.80).abs() - 0.06);
            if mask_mode {
                let v = (0.55 + 0.35 * (0.5 - ny * 0.5)).max(rim);
                [v, v, v, outer]
            } else {
                let v = (0.17 + 0.14 * (0.5 - ny * 0.5)).clamp(0.10, 0.35);
                blend_over([v, v, v + 0.04, outer * 0.96], [0.75, 0.78, 0.84, rim * 0.85])
            }
        }
        PspPromptKind::ShoulderPillBase => draw_pill_body(0.88, 0.54, 0.26, 10.0, [1.0, 1.0, 1.0]),
        PspPromptKind::SelectBase => draw_pill_body(0.90, 0.46, 0.42, 10.0, [1.0, 1.0, 1.0]),
        PspPromptKind::CrossBadge => {
            draw_circle_body([0.45, 0.71, 1.0], sdf_cross_glyph(nx, ny, 0.44, 0.105))
        }
        PspPromptKind::CircleBadge => {
            draw_circle_body([0.98, 0.40, 0.40], sdf_circle_glyph(nx, ny, 0.44, 0.105))
        }
        PspPromptKind::SquareBadge => {
            draw_circle_body([0.94, 0.50, 0.78], sdf_square_glyph(nx, ny, 0.40, 0.10))
        }
        PspPromptKind::TriangleBadge => {
            draw_circle_body([0.32, 0.86, 0.62], sdf_triangle_glyph(nx, ny, 0.44, 0.095))
        }
        PspPromptKind::LTriggerBadge => {
            let d = sdf_letter('L', nx / 0.36, ny / 0.34, 0.26) * 0.34;
            draw_pill_body(0.88, 0.58, 0.28, d, [0.96, 0.98, 1.0])
        }
        PspPromptKind::RTriggerBadge => {
            let d = sdf_letter('R', nx / 0.36, ny / 0.34, 0.26) * 0.34;
            draw_pill_body(0.88, 0.58, 0.28, d, [0.96, 0.98, 1.0])
        }
        PspPromptKind::SelectBadge => {
            let d = sdf_word("SEL", nx, ny, 0.68, 0.28, 0.26);
            draw_pill_body(0.90, 0.48, 0.42, d, [0.92, 0.97, 1.0])
        }
        PspPromptKind::StartBadge => {
            let d = sdf_word("START", nx, ny, 0.76, 0.24, 0.27);
            draw_pill_body(0.92, 0.46, 0.42, d, [0.95, 0.97, 1.0])
        }
        PspPromptKind::DPadBadge => {
            let (body_d, center_d) = sdf_dpad(nx, ny);
            let outer = cov(body_d);
            let rim = cov(body_d.abs() - 0.055);
            let center = cov(center_d);
            if mask_mode {
                let a = (outer * 0.85).max(rim).min(1.0 - center * 0.45);
                make_mask(a)
            } else {
                let shade = (0.20 + 0.12 * (0.5 - ny * 0.5)).clamp(0.12, 0.36);
                let bg = [shade, shade + 0.02, shade + 0.05, outer * 0.96];
                let r1 = blend_over(bg, [0.85, 0.88, 0.94, rim * 0.92]);
                blend_over(r1, [0.95, 0.86, 0.48, center * 0.85])
            }
        }
        PspPromptKind::AnalogNubBadge => {
            // Flat PSP Analog Nub: outer bevel ring + inner circle + 8 textured grip micro-dots
            let outer = cov(rad - 0.86);
            let ring1 = cov((rad - 0.80).abs() - 0.06);
            let ring2 = cov((rad - 0.54).abs() - 0.045);
            let mut dot = 0.0f32;
            for k in 0..8 {
                let ang = (k as f32) * core::f32::consts::TAU / 8.0;
                let dx = nx - 0.32 * ang.cos();
                let dy = ny - 0.32 * ang.sin();
                dot = dot.max(cov((dx * dx + dy * dy).sqrt() - 0.075));
            }
            let center_dot = cov(rad - 0.085);
            let dots = dot.max(center_dot);
            if mask_mode {
                let a = (outer * 0.28).max(ring1 * 0.92).max(ring2 * 0.80).max(dots);
                make_mask(a)
            } else {
                let shade = (0.20 + 0.12 * (0.5 - ny * 0.5)).clamp(0.12, 0.36);
                let bg = [shade, shade + 0.02, shade + 0.05, outer * 0.96];
                let r1 = blend_over(bg, [0.82, 0.86, 0.92, ring1.max(ring2 * 0.7)]);
                blend_over(r1, [0.95, 0.97, 1.0, dots * 0.95])
            }
        }
    }
}

/// Parse a GameCube `.bti` button prompt and, if recognized, synthesize its replacement Sony PSP
/// prompt texture keyed under the ORIGINAL GameCube `.bti`'s exact `gx_hash`.
pub fn maybe_replace_button_bti(
    file_name: &str,
    bti: &[u8],
    max_dim: u16,
) -> Option<ConvertedPspTexture> {
    let kind = match_bti_prompt(file_name)?;
    if bti.len() < 32 {
        return None;
    }
    let fmt = bti[0];
    let orig_w = u16::from_be_bytes([bti[2], bti[3]]);
    let orig_h = u16::from_be_bytes([bti[4], bti[5]]);
    let img_off = u32::from_be_bytes([bti[28], bti[29], bti[30], bti[31]]) as usize;
    if orig_w == 0 || orig_h == 0 || img_off >= bti.len() {
        return None;
    }
    let tex_sz = gx_tex_byte_size(fmt, orig_w, orig_h);
    let avail = bti.len().saturating_sub(img_off);
    if tex_sz == 0 || avail < tex_sz.min(32) {
        return None;
    }
    let tex_slice = &bti[img_off..bti.len().min(img_off + tex_sz)];
    // Crucial: keep the EXACT original GameCube texture hash so runtime TPTX lookup matches 100%!
    let gx_hash = compute_gx_tex_hash(tex_slice, orig_w, orig_h, fmt);

    let pw = clamp_prompt_pow2(orig_w, max_dim);
    let ph = clamp_prompt_pow2(orig_h, max_dim);
    let mask_mode = is_monochrome_gx_fmt(fmt);

    // 4x4 supersampled anti-aliased rasterization into PSP GU_PSM_4444
    let mut linear = Vec::with_capacity(pw as usize * ph as usize * 2);
    let inv_w = 2.0 / (pw as f32);
    let inv_h = 2.0 / (ph as f32);
    for y in 0..ph as usize {
        for x in 0..pw as usize {
            let mut acc = [0.0f32; 4];
            for sy in 0..4 {
                let ny = (y as f32 + (sy as f32 + 0.5) * 0.25) * inv_h - 1.0;
                for sx in 0..4 {
                    let nx = (x as f32 + (sx as f32 + 0.5) * 0.25) * inv_w - 1.0;
                    let c = sample_prompt_pixel(kind, nx, ny, mask_mode);
                    acc[0] += c[0] * c[3];
                    acc[1] += c[1] * c[3];
                    acc[2] += c[2] * c[3];
                    acc[3] += c[3];
                }
            }
            let a = (acc[3] / 16.0).clamp(0.0, 1.0);
            let (r, g, b) = if acc[3] > 1e-5 {
                (
                    (acc[0] / acc[3]).clamp(0.0, 1.0),
                    (acc[1] / acc[3]).clamp(0.0, 1.0),
                    (acc[2] / acc[3]).clamp(0.0, 1.0),
                )
            } else {
                (0.0, 0.0, 0.0)
            };
            let r4 = (r * 15.0).round() as u16;
            let g4 = (g * 15.0).round() as u16;
            let b4 = (b * 15.0).round() as u16;
            let a4 = (a * 15.0).round() as u16;
            let val = r4 | (g4 << 4) | (b4 << 8) | (a4 << 12);
            linear.extend_from_slice(&val.to_le_bytes());
        }
    }

    let row_bytes = pw as usize * 2;
    let can_swizzle = row_bytes >= 16 && ph >= 8 && (row_bytes & 15) == 0 && (ph & 7) == 0;
    let bytes = if can_swizzle {
        swizzle_psp_16x8(&linear, row_bytes, ph as usize)
    } else {
        linear
    };

    Some(ConvertedPspTexture {
        gx_hash,
        orig_width: orig_w,
        orig_height: orig_h,
        width: pw,
        height: ph,
        orig_gx_fmt: fmt,
        psp_psm: GU_PSM_4444,
        swizzled: can_swizzle,
        bytes,
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_psp_button_prompt_mapping_and_render() {
        assert_eq!(
            match_bti_prompt("tt_zelda_button_a_text.bti"),
            Some(PspPromptKind::CrossGlyph)
        );
        assert_eq!(
            match_bti_prompt("TT_ZELDA_BUTTON_B_TEXT.BTI"),
            Some(PspPromptKind::CircleGlyph)
        );
        assert_eq!(
            match_bti_prompt("timg/font_00.bti"),
            Some(PspPromptKind::CrossBadge)
        );
        assert_eq!(
            match_bti_prompt("font_09.bti"),
            Some(PspPromptKind::DPadBadge)
        );
        assert_eq!(
            match_bti_prompt("im_zelda_button_z_text.bti"),
            Some(PspPromptKind::SelectGlyph)
        );
        assert_eq!(match_bti_prompt("tt_heart_00.bti"), None);

        // Synthetic 32x32 IA8 BTI for tt_zelda_button_a_text.bti
        let mut bti = vec![0u8; 32 + 32 * 32 * 2];
        bti[0] = GX_TF_IA8;
        bti[2..4].copy_from_slice(&32u16.to_be_bytes());
        bti[4..6].copy_from_slice(&32u16.to_be_bytes());
        bti[28..32].copy_from_slice(&32u32.to_be_bytes());
        bti[32..].fill(0xAA);

        let expected_hash = compute_gx_tex_hash(&bti[32..], 32, 32, GX_TF_IA8);
        let conv = maybe_replace_button_bti("tt_zelda_button_a_text.bti", &bti, 256).unwrap();
        assert_eq!(conv.gx_hash, expected_hash);
        assert_eq!(conv.width, 32);
        assert_eq!(conv.height, 32);
        assert_eq!(conv.psp_psm, GU_PSM_4444);
        assert!(conv.swizzled);
        // Must contain non-zero rendered cross pixels
        assert!(conv.bytes.iter().any(|&b| b != 0));
    }
}
