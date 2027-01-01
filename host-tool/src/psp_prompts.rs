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

fn sdf_dpad(x: f32, y: f32) -> (f32, f32, f32) {
    // Sleek Sony PSP segmented 4-direction tapered crystal wedges pointing toward a golden center pivot
    let wedge_up = |px: f32, py: f32| -> f32 {
        // Tapered directional cap centered at (0, -0.52)
        let cy = py + 0.52;
        let width = (0.24 - (cy + 0.30).max(0.0) * 0.28).clamp(0.08, 0.26);
        sdf_rounded_box(px, cy, width, 0.26, 0.08)
    };
    let d_up = wedge_up(x, y);
    let d_dn = wedge_up(x, -y);
    let d_lt = wedge_up(y, x);
    let d_rt = wedge_up(y, -x);
    let wedges = d_up.min(d_dn).min(d_lt).min(d_rt);
    let rad = (x * x + y * y).sqrt();
    let pivot_disc = rad - 0.16;
    let pivot_ring = (rad - 0.18).abs() - 0.032;
    (wedges, pivot_disc, pivot_ring)
}

fn sample_prompt_pixel(kind: PspPromptKind, nx: f32, ny: f32, mask_mode: bool) -> [f32; 4] {
    // nx, ny in [-1, 1]
    // Signature PSP x Twilight Princess hybrid design:
    // - Brushed antique Twilight Gold metallic outer bezels
    // - Sleek Sony PSP glossy piano-black translucent crystal button domes with top glass sheen
    // - Luminous PlayStation geometric symbols & crisp tracked shoulder/pill typography
    let rad = (nx * nx + ny * ny).sqrt();
    let soft = 0.030f32;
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

    let make_mask = |a: f32| -> [f32; 4] { [1.0, 1.0, 1.0, a.clamp(0.0, 1.0)] };

    // Brushed Twilight Gold metallic gradient (warm sunlit top -> deep antique bronze bottom)
    let gold_grad = |y: f32| -> [f32; 3] {
        let t = (0.5 - y * 0.5).clamp(0.0, 1.0);
        [
            0.54 + 0.39 * t,
            0.42 + 0.36 * t,
            0.18 + 0.28 * t,
        ]
    };

    // Curved Sony PSP crystal acrylic top-crescent glass reflection
    let glass_crescent = |gx: f32, gy: f32, rx: f32, ry: f32| -> f32 {
        let ex = gx / rx;
        let ey = (gy + ry * 0.42) / (ry * 0.52);
        let d = (ex * ex + ey * ey).sqrt() - 1.0;
        let mask = cov(d * rx.min(ry) * 0.5);
        let fade = (0.45 - gy).clamp(0.0, 1.0);
        mask * fade * 0.52
    };

    // Sleek PSP Piano-Black Crystal Face Button framed in a brushed Twilight Gold bezel
    let draw_circle_body = |accent: [f32; 3], glyph_d: f32| -> [f32; 4] {
        let drop_shadow = cov(((nx * nx + (ny - 0.05) * (ny - 0.05)).sqrt()) - 0.91) * 0.45;
        let outer = cov(rad - 0.89);
        let gold_bezel = cov((rad - 0.835).abs() - 0.052);
        let inner_accent_ring = cov((rad - 0.745).abs() - 0.026);
        let sheen = glass_crescent(nx, ny, 0.66, 0.66) * cov(rad - 0.75);
        let glyph_glow = ((0.14 - glyph_d) / 0.16).clamp(0.0, 1.0) * 0.42 * cov(rad - 0.74);
        let glyph_core = cov(glyph_d);
        let glyph_hot = cov(glyph_d + 0.042) * 0.38;

        if mask_mode {
            // Sculpted PSP crystal button in monochrome mask mode so TP's TEV tinting keeps 3D glass depth
            let a = (outer * 0.28)
                .max(gold_bezel * 0.92)
                .max(sheen * 0.55)
                .max(glyph_glow * 0.45)
                .max(glyph_core);
            return make_mask(a);
        }

        // Deep PSP piano-black obsidian interior with subtle radial color underglow
        let radial_glow = (1.0 - (rad / 0.82)).clamp(0.0, 1.0).powf(1.6) * 0.16;
        let base_v = (0.07 + 0.08 * (0.5 - ny * 0.5)).clamp(0.05, 0.18);
        let mut c = [0.02, 0.02, 0.04, drop_shadow];
        let body = [
            base_v + accent[0] * radial_glow,
            base_v + 0.01 + accent[1] * radial_glow,
            base_v + 0.03 + accent[2] * radial_glow,
            outer * 0.96,
        ];
        c = blend_over(c, body);

        // Brushed Twilight Gold outer bezel + subtle PlayStation inner hairline ring
        let g = gold_grad(ny);
        c = blend_over(c, [g[0], g[1], g[2], gold_bezel * 0.96]);
        c = blend_over(c, [accent[0], accent[1], accent[2], inner_accent_ring * 0.65]);

        // PSP translucent acrylic glass crescent sheen on upper cap
        c = blend_over(c, [0.92, 0.96, 1.0, sheen]);

        // Subtle luminous glyph bloom + crisp PlayStation symbol + inner specular white core
        c = blend_over(c, [accent[0], accent[1], accent[2], glyph_glow]);
        c = blend_over(c, [accent[0], accent[1], accent[2], glyph_core]);
        c = blend_over(c, [1.0, 1.0, 1.0, glyph_hot]);
        c
    };

    // Sleek PSP Translucent Crystal Bumper / Home-Bar Pill framed in Twilight Gold-Silver
    let draw_pill_body = |hx: f32, hy: f32, radius: f32, text_d: f32, accent: [f32; 3], is_trigger: bool| -> [f32; 4] {
        let d_pill = sdf_rounded_box(nx, ny, hx, hy, radius);
        let d_shadow = sdf_rounded_box(nx, ny - 0.045, hx + 0.02, hy + 0.02, radius);
        let outer = cov(d_pill);
        let bezel = cov(d_pill.abs() - 0.048);
        let inner_line = cov((d_pill + 0.068).abs() - 0.018);
        let sheen = glass_crescent(nx, ny, hx * 0.84, hy * 0.88) * outer;
        let glyph_glow = ((0.11 - text_d) / 0.13).clamp(0.0, 1.0) * 0.32 * outer;
        let glyph = cov(text_d);

        if mask_mode {
            let a = (outer * 0.30).max(bezel * 0.92).max(sheen * 0.50).max(glyph);
            return make_mask(a);
        }

        let mut c = [0.02, 0.02, 0.04, cov(d_shadow) * 0.42];
        // Smoked translucent PSP crystal glass (cool silver-glass for L/R triggers, piano obsidian for START/SEL)
        let top_t = (0.5 - ny * 0.5).clamp(0.0, 1.0);
        let body = if is_trigger {
            [
                0.14 + 0.16 * top_t,
                0.16 + 0.17 * top_t,
                0.22 + 0.20 * top_t,
                outer * 0.92,
            ]
        } else {
            [
                0.08 + 0.09 * top_t,
                0.09 + 0.09 * top_t,
                0.13 + 0.11 * top_t,
                outer * 0.96,
            ]
        };
        c = blend_over(c, body);

        // Brushed Twilight Gold + Satin Silver hybrid rim
        let g = gold_grad(ny);
        let rim_rgb = if is_trigger {
            [g[0] * 0.55 + 0.42, g[1] * 0.55 + 0.43, g[2] * 0.55 + 0.45]
        } else {
            g
        };
        c = blend_over(c, [rim_rgb[0], rim_rgb[1], rim_rgb[2], bezel * 0.95]);
        c = blend_over(c, [0.90, 0.94, 1.0, inner_line * 0.35]);
        c = blend_over(c, [0.94, 0.97, 1.0, sheen]);
        c = blend_over(c, [accent[0], accent[1], accent[2], glyph_glow]);
        c = blend_over(c, [accent[0], accent[1], accent[2], glyph]);
        c
    };

    match kind {
        PspPromptKind::CrossGlyph => {
            let d = sdf_cross_glyph(nx, ny, 0.55, 0.125);
            let a = cov(d).max(((0.10 - d) / 0.14).clamp(0.0, 1.0) * 0.35);
            if mask_mode { make_mask(a) } else { [0.46, 0.74, 1.0, a] }
        }
        PspPromptKind::CircleGlyph => {
            let d = sdf_circle_glyph(nx, ny, 0.53, 0.12);
            let a = cov(d).max(((0.10 - d) / 0.14).clamp(0.0, 1.0) * 0.35);
            if mask_mode { make_mask(a) } else { [1.0, 0.42, 0.45, a] }
        }
        PspPromptKind::SquareGlyph => {
            let d = sdf_square_glyph(nx, ny, 0.49, 0.12);
            let a = cov(d).max(((0.10 - d) / 0.14).clamp(0.0, 1.0) * 0.35);
            if mask_mode { make_mask(a) } else { [0.96, 0.50, 0.80, a] }
        }
        PspPromptKind::TriangleGlyph => {
            let d = sdf_triangle_glyph(nx, ny, 0.55, 0.115);
            let a = cov(d).max(((0.10 - d) / 0.14).clamp(0.0, 1.0) * 0.35);
            if mask_mode { make_mask(a) } else { [0.31, 0.90, 0.65, a] }
        }
        PspPromptKind::LTriggerGlyph => {
            let a = cov(sdf_letter('L', nx / 0.66, ny / 0.66, 0.21) * 0.66);
            if mask_mode { make_mask(a) } else { [0.96, 0.98, 1.0, a] }
        }
        PspPromptKind::RTriggerGlyph => {
            let a = cov(sdf_letter('R', nx / 0.66, ny / 0.66, 0.21) * 0.66);
            if mask_mode { make_mask(a) } else { [0.96, 0.98, 1.0, a] }
        }
        PspPromptKind::SelectGlyph => {
            let a = cov(sdf_word("SEL", nx, ny, 0.80, 0.44, 0.23));
            if mask_mode { make_mask(a) } else { [0.95, 0.92, 0.82, a] }
        }
        PspPromptKind::RoundFaceBase => {
            // Sculpted PSP glossy crystal jewel dome with Twilight Gold metallic bevel!
            let outer = cov(rad - 0.89);
            let bezel = cov((rad - 0.83).abs() - 0.055);
            let inner_groove = cov((rad - 0.74).abs() - 0.025);
            let sheen = glass_crescent(nx, ny, 0.66, 0.66) * cov(rad - 0.76);
            if mask_mode {
                let luma = (0.34 + 0.24 * (0.5 - ny * 0.5) + sheen * 0.75)
                    .max(bezel * 0.96)
                    .min(1.0);
                [luma, luma, luma, outer]
            } else {
                let top_t = (0.5 - ny * 0.5).clamp(0.0, 1.0);
                let g = gold_grad(ny);
                let mut c = [0.09 + 0.09 * top_t, 0.10 + 0.10 * top_t, 0.14 + 0.12 * top_t, outer * 0.96];
                c = blend_over(c, [g[0], g[1], g[2], bezel * 0.96]);
                c = blend_over(c, [0.92, 0.96, 1.0, inner_groove * 0.30]);
                blend_over(c, [0.95, 0.98, 1.0, sheen])
            }
        }
        PspPromptKind::ShoulderPillBase => draw_pill_body(0.89, 0.56, 0.28, 10.0, [1.0, 1.0, 1.0], true),
        PspPromptKind::SelectBase => draw_pill_body(0.91, 0.44, 0.41, 10.0, [1.0, 1.0, 1.0], false),
        PspPromptKind::CrossBadge => {
            draw_circle_body([0.44, 0.74, 1.0], sdf_cross_glyph(nx, ny, 0.42, 0.10))
        }
        PspPromptKind::CircleBadge => {
            draw_circle_body([1.0, 0.42, 0.45], sdf_circle_glyph(nx, ny, 0.42, 0.10))
        }
        PspPromptKind::SquareBadge => {
            draw_circle_body([0.96, 0.50, 0.80], sdf_square_glyph(nx, ny, 0.38, 0.095))
        }
        PspPromptKind::TriangleBadge => {
            draw_circle_body([0.31, 0.90, 0.65], sdf_triangle_glyph(nx, ny, 0.42, 0.092))
        }
        PspPromptKind::LTriggerBadge => {
            let d = sdf_letter('L', nx / 0.34, ny / 0.33, 0.25) * 0.33;
            draw_pill_body(0.89, 0.58, 0.28, d, [0.96, 0.98, 1.0], true)
        }
        PspPromptKind::RTriggerBadge => {
            let d = sdf_letter('R', nx / 0.34, ny / 0.33, 0.25) * 0.33;
            draw_pill_body(0.89, 0.58, 0.28, d, [0.96, 0.98, 1.0], true)
        }
        PspPromptKind::SelectBadge => {
            let d = sdf_word("SEL", nx, ny, 0.64, 0.26, 0.25);
            draw_pill_body(0.91, 0.45, 0.41, d, [0.95, 0.93, 0.84], false)
        }
        PspPromptKind::StartBadge => {
            let d = sdf_word("START", nx, ny, 0.74, 0.23, 0.26);
            draw_pill_body(0.92, 0.44, 0.41, d, [0.96, 0.95, 0.88], false)
        }
        PspPromptKind::DPadBadge => {
            // Iconic PSP 4-wedge translucent crystal D-Pad with Twilight Gold center pivot
            let (wedges_d, pivot_d, pivot_ring_d) = sdf_dpad(nx, ny);
            let outer = cov(wedges_d);
            let rim = cov(wedges_d.abs() - 0.045);
            let pivot = cov(pivot_d);
            let pivot_rim = cov(pivot_ring_d);
            let sheen = glass_crescent(nx, ny, 0.74, 0.74) * outer;
            if mask_mode {
                let a = (outer * 0.65).max(rim * 0.95).max(pivot_rim * 0.90).max(sheen * 0.45);
                make_mask(a)
            } else {
                let top_t = (0.5 - ny * 0.5).clamp(0.0, 1.0);
                let g = gold_grad(ny);
                let mut c = [0.11 + 0.11 * top_t, 0.12 + 0.12 * top_t, 0.17 + 0.14 * top_t, outer * 0.96];
                c = blend_over(c, [0.78, 0.84, 0.92, rim * 0.90]);
                c = blend_over(c, [0.94, 0.98, 1.0, sheen]);
                c = blend_over(c, [0.16, 0.14, 0.10, pivot * 0.95]);
                blend_over(c, [g[0], g[1], g[2], pivot_rim * 0.98])
            }
        }
        PspPromptKind::AnalogNubBadge => {
            // Sleek Sony PSP knurled micro-nub thumbstick framed in brushed Twilight Gold
            let outer = cov(rad - 0.88);
            let gold_ring = cov((rad - 0.83).abs() - 0.048);
            let inner_step = cov((rad - 0.60).abs() - 0.036);
            let sheen = glass_crescent(nx, ny, 0.68, 0.68) * cov(rad - 0.76);
            let mut dot = 0.0f32;
            for k in 0..8 {
                let ang = (k as f32) * core::f32::consts::TAU / 8.0;
                let dx = nx - 0.34 * ang.cos();
                let dy = ny - 0.34 * ang.sin();
                dot = dot.max(cov((dx * dx + dy * dy).sqrt() - 0.068));
            }
            let center_dot = cov(rad - 0.082);
            let dots = dot.max(center_dot);
            if mask_mode {
                let a = (outer * 0.30).max(gold_ring * 0.95).max(inner_step * 0.75).max(dots);
                make_mask(a)
            } else {
                let top_t = (0.5 - ny * 0.5).clamp(0.0, 1.0);
                let g = gold_grad(ny);
                let mut c = [0.09 + 0.09 * top_t, 0.10 + 0.10 * top_t, 0.14 + 0.11 * top_t, outer * 0.97];
                c = blend_over(c, [g[0], g[1], g[2], gold_ring * 0.96]);
                c = blend_over(c, [0.76, 0.82, 0.90, inner_step * 0.68]);
                c = blend_over(c, [0.92, 0.96, 1.0, sheen * 0.75]);
                blend_over(c, [0.95, 0.92, 0.82, dots * 0.95])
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
