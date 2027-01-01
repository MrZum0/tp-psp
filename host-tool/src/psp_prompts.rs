//! Clean-room procedural Sony PSP button prompt icon generator (Twilight Princess × PS5 style).
//!
//! Blends original *Twilight Princess* obsidian-and-antique-gold medallion craft with modern
//! PlayStation 5 console prompt minimalism, tuned for razor-sharp readability at 480×272:
//! - Smoked matte obsidian-graphite circular discs with delicate champagne-gold outer hairlines
//!   and muted twilight PlayStation inner accents (sapphire `✕`, crimson `○`, lavender-rose `□`,
//!   forest-jade `△`) behind crisp PS5-style alabaster-white geometric symbols
//! - Sleek PS5 curved-top dark-graphite `L` / `R` shoulder triggers & `START` / `SEL` pills
//! - ONE unified sculpted classic-meets-PS5 4-way cross `D-Pad` (paired with `gx_psp.cpp`'s
//!   prompt UV `[0..2] -> [0..1]` normalization so `cross_key_00.bti` renders as ONE clean
//!   D-pad instead of 4 mirrored copies!) and matching `Analog Nub`
//!
//! Every replaced prompt is tagged `is_psp_prompt = true` (`swizzled |= 0x80` in `TPTX`) so
//! `gx_psp.cpp` preserves its exact colors & clamp behavior while respecting J2D fade alpha.

use crate::gx_tex::{
    ConvertedPspTexture, GU_PSM_4444, compute_gx_tex_hash, gx_tex_byte_size, swizzle_psp_16x8,
};

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum PspPromptKind {
    // Sleek PS5-inspired alabaster geometric glyphs (drawn over circular/pill bases by .blo layouts)
    CrossGlyph,    // GC A -> PSP Cross (✕)
    CircleGlyph,   // GC B -> PSP Circle (○)
    SquareGlyph,   // GC X -> PSP Square (□)
    TriangleGlyph, // GC Y -> PSP Triangle (△)
    LTriggerGlyph, // GC L -> PSP L
    RTriggerGlyph, // GC R -> PSP R
    SelectGlyph,   // GC Z -> PSP SEL
    StartGlyph,    // GC S -> PSP START

    // Twilight-meets-PS5 dark smoked-obsidian discs & pills
    CrossBase,
    CircleBase,
    SquareBase,
    TriangleBase,
    RoundFaceBase,
    ShoulderPillBase,
    SelectBase,

    // Complete self-contained icons (inline dialogue COutFont, Name Entry, File Select, Skip, D-Pad)
    CrossBadge,
    CircleBadge,
    SquareBadge,
    TriangleBadge,
    LTriggerBadge,
    RTriggerBadge,
    SelectBadge,
    StartBadge,
    DPadBadge,      // Unified single sculpted 4-way D-Pad
    AnalogNubBadge, // Matching dark matte PSP Analog Nub
}

/// Match a GameCube Twilight Princess `.bti` resource filename (case-insensitive) to its
/// corresponding Twilight-meets-PS5 PSP control prompt replacement.
pub fn match_bti_prompt(file_name: &str) -> Option<PspPromptKind> {
    let base = file_name
        .rsplit(['/', '\\'])
        .next()
        .unwrap_or(file_name)
        .to_ascii_lowercase();
    match base.as_str() {
        // GC A -> PSP Cross (✕)
        "tt_zelda_button_a_text.bti" => Some(PspPromptKind::CrossGlyph),
        "tt_zelda_button_a_base.bti" | "im_zelda_button_a_base.bti" => {
            Some(PspPromptKind::CrossBase)
        }
        "tt_zelda_button_a_8ia.bti"
        | "tt_zelda_button_a.bti"
        | "im_a_button_00.bti"
        | "im_a_button_01.bti"
        | "font_00.bti" => Some(PspPromptKind::CrossBadge),

        // GC B -> PSP Circle (○)
        "tt_zelda_button_b_text.bti" | "tt_ia4_bbtn.bti" => Some(PspPromptKind::CircleGlyph),
        "tt_zelda_button_b_base.bti" | "im_zelda_button_b_base.bti" => {
            Some(PspPromptKind::CircleBase)
        }
        "tt_zelda_button_b.bti"
        | "im_b_button_00.bti"
        | "im_b_button_01.bti"
        | "font_01.bti" => Some(PspPromptKind::CircleBadge),

        // GC X -> PSP Square (□)
        "tt_zelda_button_x_text.bti" => Some(PspPromptKind::SquareGlyph),
        "tt_zelda_button_x.bti" | "font_02.bti" => Some(PspPromptKind::SquareBadge),
        "tt_zelda_button_x_base.bti" => Some(PspPromptKind::SquareBase),

        // GC Y -> PSP Triangle (△)
        "tt_zelda_button_y_text.bti" => Some(PspPromptKind::TriangleGlyph),
        "tt_zelda_button_y.bti" | "font_03.bti" => Some(PspPromptKind::TriangleBadge),
        "tt_zelda_button_y_base.bti" => Some(PspPromptKind::TriangleBase),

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

        // GC Start -> PSP START (fixes cutscene "Skip [S]" -> "Skip [START]")
        "tt_zelda_button_s_text.bti" | "im_zelda_button_s_text.bti" => {
            Some(PspPromptKind::StartGlyph)
        }
        "tt_zelda_button_s_base.bti" | "im_zelda_button_s_base.bti" => {
            Some(PspPromptKind::SelectBase)
        }
        "tt_start_00.bti"
        | "im_start_00.bti"
        | "tt_zelda_button_s.bti"
        | "im_zelda_button_s.bti"
        | "im_s_button_00.bti"
        | "font_08.bti"
        | "font_08_2.bti"
        | "font_08_up.bti" => Some(PspPromptKind::StartBadge),

        // GC C-Stick (Camera) & inline D-Pad prompts -> sculpted D-Pad
        // Note: `cross_key_00.bti` (the permanent HUD D-Pad) is intentionally NOT replaced here
        // so it preserves the exact original GameCube D-Pad artwork (pre-mirrored 2x2 in gx_tex.rs).
        "font_09.bti"
        | "font_09_2.bti"
        | "font_09_02.bti"
        | "tt_zelda_button_c.bti"
        | "im_c_button_00.bti"
        | "tt_c_stick_00.bti"
        | "font_10.bti" => Some(PspPromptKind::DPadBadge),

        // GC 3D Control Stick -> PSP Analog Nub
        "tt_ia4_3d_btn.bti"
        | "tt_title3dstickanim_00.bti"
        | "font_07_01.bti"
        | "font_07_02.bti" => Some(PspPromptKind::AnalogNubBadge),

        _ => None,
    }
}

fn clamp_prompt_pow2(v: u16, max_dim: u16) -> u16 {
    let cap = max_dim.min(64).max(32);
    let target = v.clamp(32, cap);
    let mut p = 32u16;
    while p < target && p < cap {
        p <<= 1;
    }
    p.min(cap)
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
    let ax = 0.0;
    let ay = -r * 1.00;
    let bx = -r * 0.94;
    let by = r * 0.72;
    let cx = r * 0.94;
    let cy = r * 0.72;
    let d1 = dist_segment(x, y, ax, ay, bx, by);
    let d2 = dist_segment(x, y, bx, by, cx, cy);
    let d3 = dist_segment(x, y, cx, cy, ax, ay);
    d1.min(d2).min(d3) - half_thick
}

/// Crisp geometric sans-serif letters inspired by PS5 UI typography (`L`, `R`, `S`, `E`, `T`, `A`).
fn sdf_letter(ch: char, x: f32, y: f32, half_thick: f32) -> f32 {
    match ch {
        'L' => {
            let v = dist_segment(x, y, -0.48, -0.80, -0.48, 0.80);
            let h = dist_segment(x, y, -0.48, 0.80, 0.54, 0.80);
            v.min(h) - half_thick
        }
        'R' => {
            let stem = dist_segment(x, y, -0.52, -0.80, -0.52, 0.80);
            let top = dist_segment(x, y, -0.52, -0.80, 0.16, -0.80);
            let mid = dist_segment(x, y, -0.52, 0.02, 0.16, 0.02);
            let bowl = if x >= 0.14 {
                let dx = x - 0.14;
                let dy = y + 0.39;
                ((dx * dx + dy * dy).sqrt() - 0.41).abs()
            } else {
                10.0
            };
            let leg = dist_segment(x, y, 0.06, 0.02, 0.56, 0.80);
            stem.min(top).min(mid).min(bowl).min(leg) - half_thick
        }
        'S' => {
            let top = dist_segment(x, y, -0.44, -0.78, 0.48, -0.78);
            let ul = dist_segment(x, y, -0.48, -0.78, -0.48, -0.02);
            let mid = dist_segment(x, y, -0.48, -0.02, 0.48, 0.02);
            let lr = dist_segment(x, y, 0.48, 0.02, 0.48, 0.78);
            let bot = dist_segment(x, y, -0.48, 0.78, 0.44, 0.78);
            top.min(ul).min(mid).min(lr).min(bot) - half_thick
        }
        'E' => {
            let v = dist_segment(x, y, -0.48, -0.78, -0.48, 0.78);
            let t = dist_segment(x, y, -0.48, -0.78, 0.48, -0.78);
            let m = dist_segment(x, y, -0.48, 0.0, 0.34, 0.0);
            let b = dist_segment(x, y, -0.48, 0.78, 0.48, 0.78);
            v.min(t).min(m).min(b) - half_thick
        }
        'T' => {
            let t = dist_segment(x, y, -0.56, -0.78, 0.56, -0.78);
            let v = dist_segment(x, y, 0.0, -0.78, 0.0, 0.78);
            t.min(v) - half_thick
        }
        'A' => {
            let l = dist_segment(x, y, 0.0, -0.80, -0.54, 0.80);
            let r = dist_segment(x, y, 0.0, -0.80, 0.54, 0.80);
            let b = dist_segment(x, y, -0.32, 0.24, 0.32, 0.24);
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

/// Unified single sculpted classic-meets-PS5 4-way cross D-Pad SDF.
/// Returns `(cross_body_d, center_dish_d, chevrons_d)` so the D-Pad reads as ONE cohesive
/// sculpted pad with clean PS5 directional chevron engravings and a concave Twilight center dish.
fn sdf_unified_dpad(x: f32, y: f32) -> (f32, f32, f32) {
    // Cohesive classic cross silhouette (vertical + horizontal rounded bars)
    let v_bar = sdf_rounded_box(x, y, 0.285, 0.84, 0.115);
    let h_bar = sdf_rounded_box(x, y, 0.84, 0.285, 0.115);
    let cross_body = v_bar.min(h_bar);

    // Subtle concave circular center pivot dish
    let rad = (x * x + y * y).sqrt();
    let center_dish = rad - 0.175;

    // Minimalist PS5 directional chevron ticks etched into each arm
    let chev_up = dist_segment(x, y, -0.11, -0.52, 0.0, -0.65)
        .min(dist_segment(x, y, 0.0, -0.65, 0.11, -0.52))
        - 0.032;
    let chev_dn = dist_segment(x, y, -0.11, 0.52, 0.0, 0.65)
        .min(dist_segment(x, y, 0.0, 0.65, 0.11, 0.52))
        - 0.032;
    let chev_lt = dist_segment(x, y, -0.52, -0.11, -0.65, 0.0)
        .min(dist_segment(x, y, -0.65, 0.0, -0.52, 0.11))
        - 0.032;
    let chev_rt = dist_segment(x, y, 0.52, -0.11, 0.65, 0.0)
        .min(dist_segment(x, y, 0.65, 0.0, 0.52, 0.11))
        - 0.032;
    let chevrons = chev_up.min(chev_dn).min(chev_lt).min(chev_rt);

    (cross_body, center_dish, chevrons)
}

// Refined Twilight Princess × PS5 palette:
// - Muted twilight-bronze/champagne-gold outer rim (honoring original TP HUD medallions)
// - Smoked obsidian-graphite matte PS5 button face
// - Subtle muted PlayStation accent halos behind crisp PS5 alabaster-white symbols
const TP_GOLD_RIM: [f32; 3] = [0.79, 0.72, 0.54];    // Antique champagne-gold trim
const PS5_ALABASTER: [f32; 3] = [0.95, 0.96, 0.98];  // Crisp PS5 console symbol white
const ACCENT_CROSS: [f32; 3] = [0.43, 0.66, 0.87];   // Muted twilight sapphire (✕)
const ACCENT_CIRCLE: [f32; 3] = [0.82, 0.41, 0.43];  // Muted twilight garnet-crimson (○)
const ACCENT_SQUARE: [f32; 3] = [0.78, 0.52, 0.70];  // Muted dusk rose-quartz (□)
const ACCENT_TRIANGLE: [f32; 3] = [0.41, 0.74, 0.60];// Muted forest-jade (△)
const ACCENT_SILVER: [f32; 3] = [0.78, 0.82, 0.88];  // Brushed DualSense platinum

fn sample_prompt_pixel(kind: PspPromptKind, nx: f32, ny: f32) -> [f32; 4] {
    // nx, ny in [-1, 1]
    let rad = (nx * nx + ny * ny).sqrt();
    let soft = 0.034f32;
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

    // Subtle PS5 matte spherical top-edge sheen (restrained, refined — no plastic bubble)
    let subtle_top_sheen = |gx: f32, gy: f32, rx: f32, ry: f32| -> f32 {
        let ex = gx / rx;
        let ey = (gy + ry * 0.54) / (ry * 0.40);
        let d = (ex * ex + ey * ey).sqrt() - 1.0;
        let mask = cov(d * rx.min(ry) * 0.5);
        let fade = (0.15 - gy).clamp(0.0, 1.0);
        mask * fade * 0.16
    };

    // Twilight-meets-PS5 circular button medallion (optional crisp PS5 glyph inside)
    let draw_hybrid_disc = |accent: [f32; 3], glyph_d: f32| -> [f32; 4] {
        let drop_shadow = cov(((nx * nx + (ny - 0.055) * (ny - 0.055)).sqrt()) - 0.94) * 0.58;
        let outer = cov(rad - 0.90);
        let dark_edge = cov((rad - 0.89).abs() - 0.032);
        let gold_hairline = cov((rad - 0.835).abs() - 0.036);
        let inner_accent = cov((rad - 0.765).abs() - 0.030);
        let sheen = subtle_top_sheen(nx, ny, 0.70, 0.70) * cov(rad - 0.74);

        let top_t = (0.5 - ny * 0.5).clamp(0.0, 1.0);
        let center_glow = (1.0 - (rad / 0.78)).clamp(0.0, 1.0).powi(2) * 0.16;

        let mut c = [0.0, 0.0, 0.0, drop_shadow];
        // Matte smoked obsidian-charcoal DualSense face with whisper of twilight color depth
        let body = [
            0.075 + 0.065 * top_t + accent[0] * center_glow,
            0.085 + 0.068 * top_t + accent[1] * center_glow,
            0.110 + 0.080 * top_t + accent[2] * center_glow,
            outer * 0.97,
        ];
        c = blend_over(c, body);
        c = blend_over(c, [0.02, 0.02, 0.03, dark_edge * 0.92]);
        // Refined antique champagne-gold outer ring (Twilight Princess craft)
        let rim_lit = 0.76 + 0.24 * top_t;
        c = blend_over(
            c,
            [
                (TP_GOLD_RIM[0] * rim_lit).min(1.0),
                (TP_GOLD_RIM[1] * rim_lit).min(1.0),
                (TP_GOLD_RIM[2] * rim_lit).min(1.0),
                gold_hairline * 0.92,
            ],
        );
        // Subtle muted PlayStation accent inner hairline
        c = blend_over(c, [accent[0], accent[1], accent[2], inner_accent * 0.80]);
        c = blend_over(c, [0.95, 0.97, 1.0, sheen]);

        if glyph_d < 5.0 {
            // Subtle dark recess behind glyph + soft colored edge + crisp PS5 alabaster core
            let shadow_g = cov(glyph_d - 0.055) * 0.50;
            let tinted_edge = cov(glyph_d - 0.018) * 0.78;
            let crisp_core = cov(glyph_d + 0.012);
            c = blend_over(c, [0.02, 0.02, 0.04, shadow_g]);
            c = blend_over(c, [accent[0], accent[1], accent[2], tinted_edge]);
            c = blend_over(c, [PS5_ALABASTER[0], PS5_ALABASTER[1], PS5_ALABASTER[2], crisp_core]);
        }
        c
    };

    // Twilight-meets-PS5 shoulder trigger / START / SELECT pill
    let draw_hybrid_pill = |hx: f32, hy: f32, radius: f32, text_d: f32, is_trigger: bool| -> [f32; 4] {
        // Subtle PS5 curved-top shoulder silhouette for L/R
        let arch_y = if is_trigger { ny + 0.06 * (nx * nx) } else { ny };
        let d_pill = sdf_rounded_box(nx, arch_y, hx, hy, radius);
        let d_shadow = sdf_rounded_box(nx, arch_y - 0.05, hx + 0.02, hy + 0.02, radius);
        let outer = cov(d_pill);
        let dark_edge = cov((d_pill + 0.01).abs() - 0.028);
        let bezel = cov((d_pill + 0.055).abs() - 0.036);
        let sheen = subtle_top_sheen(nx, arch_y, hx * 0.85, hy * 0.85) * outer;

        let top_t = (0.5 - ny * 0.5).clamp(0.0, 1.0);
        let mut c = [0.0, 0.0, 0.0, cov(d_shadow) * 0.52];
        let body = if is_trigger {
            [0.10 + 0.10 * top_t, 0.115 + 0.105 * top_t, 0.15 + 0.12 * top_t, outer * 0.96]
        } else {
            [0.075 + 0.07 * top_t, 0.085 + 0.075 * top_t, 0.115 + 0.09 * top_t, outer * 0.97]
        };
        c = blend_over(c, body);
        c = blend_over(c, [0.02, 0.02, 0.03, dark_edge * 0.90]);
        let rim_col = if is_trigger {
            [0.78 + 0.14 * top_t, 0.80 + 0.12 * top_t, 0.85 + 0.10 * top_t]
        } else {
            [
                (TP_GOLD_RIM[0] * (0.80 + 0.20 * top_t)).min(1.0),
                (TP_GOLD_RIM[1] * (0.80 + 0.20 * top_t)).min(1.0),
                (TP_GOLD_RIM[2] * (0.80 + 0.20 * top_t)).min(1.0),
            ]
        };
        c = blend_over(c, [rim_col[0], rim_col[1], rim_col[2], bezel * 0.94]);
        c = blend_over(c, [0.95, 0.97, 1.0, sheen]);

        if text_d < 5.0 {
            c = blend_over(c, [0.02, 0.02, 0.04, cov(text_d - 0.04) * 0.55]);
            c = blend_over(c, [PS5_ALABASTER[0], PS5_ALABASTER[1], PS5_ALABASTER[2], cov(text_d)]);
        }
        c
    };

    // Standalone PS5 alabaster glyph overlay (drawn over HUD medallions by .blo layouts)
    let draw_hybrid_glyph = |d: f32, accent: [f32; 3]| -> [f32; 4] {
        let shadow = cov(d - 0.065) * 0.62;
        let edge = cov(d - 0.016) * 0.82;
        let core = cov(d + 0.014);
        let mut c = [0.02, 0.02, 0.04, shadow];
        c = blend_over(c, [accent[0], accent[1], accent[2], edge]);
        blend_over(c, [PS5_ALABASTER[0], PS5_ALABASTER[1], PS5_ALABASTER[2], core])
    };

    match kind {
        PspPromptKind::CrossGlyph => draw_hybrid_glyph(sdf_cross_glyph(nx, ny, 0.48, 0.105), ACCENT_CROSS),
        PspPromptKind::CircleGlyph => draw_hybrid_glyph(sdf_circle_glyph(nx, ny, 0.47, 0.100), ACCENT_CIRCLE),
        PspPromptKind::SquareGlyph => draw_hybrid_glyph(sdf_square_glyph(nx, ny, 0.43, 0.100), ACCENT_SQUARE),
        PspPromptKind::TriangleGlyph => draw_hybrid_glyph(sdf_triangle_glyph(nx, ny, 0.49, 0.098), ACCENT_TRIANGLE),
        PspPromptKind::LTriggerGlyph => {
            draw_hybrid_glyph(sdf_letter('L', nx / 0.60, ny / 0.60, 0.20) * 0.60, ACCENT_SILVER)
        }
        PspPromptKind::RTriggerGlyph => {
            draw_hybrid_glyph(sdf_letter('R', nx / 0.60, ny / 0.60, 0.20) * 0.60, ACCENT_SILVER)
        }
        PspPromptKind::SelectGlyph => {
            draw_hybrid_glyph(sdf_word("SEL", nx, ny, 0.78, 0.42, 0.23), TP_GOLD_RIM)
        }
        PspPromptKind::StartGlyph => {
            draw_hybrid_glyph(sdf_word("START", nx, ny, 0.82, 0.32, 0.24), TP_GOLD_RIM)
        }
        PspPromptKind::CrossBase => draw_hybrid_disc(ACCENT_CROSS, 10.0),
        PspPromptKind::CircleBase => draw_hybrid_disc(ACCENT_CIRCLE, 10.0),
        PspPromptKind::SquareBase => draw_hybrid_disc(ACCENT_SQUARE, 10.0),
        PspPromptKind::TriangleBase => draw_hybrid_disc(ACCENT_TRIANGLE, 10.0),
        PspPromptKind::RoundFaceBase => draw_hybrid_disc(ACCENT_SILVER, 10.0),
        PspPromptKind::ShoulderPillBase => draw_hybrid_pill(0.88, 0.54, 0.26, 10.0, true),
        PspPromptKind::SelectBase => draw_hybrid_pill(0.90, 0.44, 0.40, 10.0, false),
        PspPromptKind::CrossBadge => {
            draw_hybrid_disc(ACCENT_CROSS, sdf_cross_glyph(nx, ny, 0.39, 0.088))
        }
        PspPromptKind::CircleBadge => {
            draw_hybrid_disc(ACCENT_CIRCLE, sdf_circle_glyph(nx, ny, 0.39, 0.084))
        }
        PspPromptKind::SquareBadge => {
            draw_hybrid_disc(ACCENT_SQUARE, sdf_square_glyph(nx, ny, 0.35, 0.084))
        }
        PspPromptKind::TriangleBadge => {
            draw_hybrid_disc(ACCENT_TRIANGLE, sdf_triangle_glyph(nx, ny, 0.40, 0.082))
        }
        PspPromptKind::LTriggerBadge => {
            let d = sdf_letter('L', nx / 0.32, ny / 0.31, 0.23) * 0.31;
            draw_hybrid_pill(0.88, 0.56, 0.26, d, true)
        }
        PspPromptKind::RTriggerBadge => {
            let d = sdf_letter('R', nx / 0.32, ny / 0.31, 0.23) * 0.31;
            draw_hybrid_pill(0.88, 0.56, 0.26, d, true)
        }
        PspPromptKind::SelectBadge => {
            let d = sdf_word("SEL", nx, ny, 0.64, 0.26, 0.24);
            draw_hybrid_pill(0.90, 0.46, 0.40, d, false)
        }
        PspPromptKind::StartBadge => {
            let d = sdf_word("START", nx, ny, 0.76, 0.24, 0.25);
            draw_hybrid_pill(0.92, 0.46, 0.40, d, false)
        }
        PspPromptKind::DPadBadge => {
            let (cross_d, dish_d, chev_d) = sdf_unified_dpad(nx, ny);
            let (shadow_d, _, _) = sdf_unified_dpad(nx, ny - 0.05);
            let outer = cov(cross_d);
            let dark_edge = cov((cross_d + 0.01).abs() - 0.025);
            let bevel = cov((cross_d + 0.05).abs() - 0.036);
            let dish = cov(dish_d);
            let dish_rim = cov(dish_d.abs() - 0.026);
            let chev = cov(chev_d) * outer;
            let top_t = (0.5 - ny * 0.5).clamp(0.0, 1.0);

            let mut c = [0.0, 0.0, 0.0, cov(shadow_d) * 0.55];
            // Single cohesive dark obsidian-graphite cross body (classic TP form × PS5 finish)
            c = blend_over(
                c,
                [0.09 + 0.11 * top_t, 0.10 + 0.115 * top_t, 0.135 + 0.13 * top_t, outer * 0.98],
            );
            c = blend_over(c, [0.02, 0.02, 0.03, dark_edge * 0.92]);
            // Refined champagne-silver outer bevel rim
            c = blend_over(
                c,
                [0.75 + 0.14 * top_t, 0.74 + 0.12 * top_t, 0.68 + 0.10 * top_t, bevel * 0.92],
            );
            // Concave circular center pivot dish with delicate warm-gold ring
            c = blend_over(c, [0.05, 0.055, 0.075, dish * 0.92]);
            c = blend_over(c, [TP_GOLD_RIM[0], TP_GOLD_RIM[1], TP_GOLD_RIM[2], dish_rim * 0.78]);
            // Crisp PS5-style engraved directional chevrons on all 4 arms
            blend_over(c, [0.88, 0.90, 0.94, chev * 0.88])
        }
        PspPromptKind::AnalogNubBadge => {
            let outer = cov(rad - 0.88);
            let dark_edge = cov((rad - 0.87).abs() - 0.03);
            let rim = cov((rad - 0.81).abs() - 0.042);
            let inner = cov((rad - 0.54).abs() - 0.032);
            let mut dot = 0.0f32;
            for k in 0..8 {
                let ang = (k as f32) * core::f32::consts::TAU / 8.0;
                let dx = nx - 0.30 * ang.cos();
                let dy = ny - 0.30 * ang.sin();
                dot = dot.max(cov((dx * dx + dy * dy).sqrt() - 0.055));
            }
            let dots = dot.max(cov(rad - 0.07));
            let top_t = (0.5 - ny * 0.5).clamp(0.0, 1.0);
            let mut c = [0.0, 0.0, 0.0, cov(rad - 0.93) * 0.52];
            c = blend_over(c, [0.08 + 0.09 * top_t, 0.09 + 0.095 * top_t, 0.12 + 0.11 * top_t, outer * 0.98]);
            c = blend_over(c, [0.02, 0.02, 0.03, dark_edge * 0.90]);
            c = blend_over(c, [TP_GOLD_RIM[0], TP_GOLD_RIM[1], TP_GOLD_RIM[2], rim * 0.92]);
            c = blend_over(c, [0.76, 0.80, 0.86, inner * 0.65]);
            blend_over(c, [PS5_ALABASTER[0], PS5_ALABASTER[1], PS5_ALABASTER[2], dots * 0.85])
        }
    }
}

/// Parse a GameCube `.bti` button prompt and, if recognized, synthesize its replacement
/// Twilight-meets-PS5 PSP prompt texture keyed under the ORIGINAL GameCube `.bti`'s exact `gx_hash`.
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
    let gx_hash = compute_gx_tex_hash(tex_slice, orig_w, orig_h, fmt);

    let pw = clamp_prompt_pow2(orig_w, max_dim);
    let ph = clamp_prompt_pow2(orig_h, max_dim);

    // 4x4 supersampled full-color anti-aliased rasterization into PSP GU_PSM_4444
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
                    let c = sample_prompt_pixel(kind, nx, ny);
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
        is_psp_prompt: true,
        is_premirrored: false,
        bytes,
    })
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::gx_tex::GX_TF_IA8;

    #[test]
    fn test_psp_button_prompt_mapping_and_render() {
        assert_eq!(
            match_bti_prompt("tt_zelda_button_a_text.bti"),
            Some(PspPromptKind::CrossGlyph)
        );
        assert_eq!(
            match_bti_prompt("tt_zelda_button_a_base.bti"),
            Some(PspPromptKind::CrossBase)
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
            match_bti_prompt("tt_start_00.bti"),
            Some(PspPromptKind::StartBadge)
        );
        assert_eq!(
            match_bti_prompt("cross_key_00.bti"),
            None,
            "HUD cross_key_00.bti must keep the original game D-Pad artwork"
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
        assert!(conv.is_psp_prompt);
        assert!(conv.bytes.iter().any(|&b| b != 0));
    }
}
