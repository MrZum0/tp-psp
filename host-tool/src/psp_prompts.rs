//! Clean-room procedural Sony PSP button prompt icon generator (tuned for 480×272).
//!
//! Replaces GameCube controller prompt `.bti` textures (`A`, `B`, `X`, `Y`, `Z`, `L`, `R`,
//! `Start`, `C-Stick`, `Control Stick`, `D-Pad`) with high-contrast, bold, 4×4 supersampled
//! authentic Sony PSP control scheme prompts designed specifically for readability on a 4.3"
//! 480×272 PSP screen:
//! - PlayStation **Sky-Blue Cross (`✕`)** for GC `A`
//! - PlayStation **Coral-Red Circle (`○`)** for GC `B`
//! - PlayStation **Rose-Pink Square (`□`)** for GC `X`
//! - PlayStation **Emerald-Mint Triangle (`△`)** for GC `Y`
//! - Frosted Silver-Glass **`L` / `R`** shoulder pills
//! - Piano-Black & Gold-Trimmed **`START` / `SEL`** pills
//! - High-Contrast PSP Segmented **`D-Pad`** & **`Analog Nub`**
//!
//! Every replaced prompt is tagged `is_psp_prompt = true` (`swizzled |= 0x80` in `TPTX`) so
//! `gx_psp.cpp` preserves its authentic Sony PSP colors instead of letting GameCube `.blo`
//! `mWhite` TEV registers tint `✕` green, while still preserving smooth fade/dim alpha!

use crate::gx_tex::{
    ConvertedPspTexture, GU_PSM_4444, compute_gx_tex_hash, gx_tex_byte_size, swizzle_psp_16x8,
};

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum PspPromptKind {
    // Bold high-contrast glyph overlays (drawn over circular/pill bases by .blo layouts)
    CrossGlyph,    // GC A -> PSP Cross (✕)
    CircleGlyph,   // GC B -> PSP Circle (○)
    SquareGlyph,   // GC X -> PSP Square (□)
    TriangleGlyph, // GC Y -> PSP Triangle (△)
    LTriggerGlyph, // GC L -> PSP L
    RTriggerGlyph, // GC R -> PSP R
    SelectGlyph,   // GC Z -> PSP SEL
    StartGlyph,    // GC S -> PSP START

    // Authentic PSP full-color button bases (replacing GC green/red/kidney-bean bases)
    CrossBase,        // Sapphire-rimmed obsidian disc
    CircleBase,       // Coral-rimmed obsidian disc
    SquareBase,       // Rose-rimmed obsidian disc
    TriangleBase,     // Emerald-rimmed obsidian disc
    RoundFaceBase,    // Neutral silver-rimmed obsidian disc
    ShoulderPillBase, // Frosted silver PSP shoulder pill
    SelectBase,       // Piano-black gold-rimmed pill

    // Complete self-contained icons (inline dialogue COutFont, Name Entry, File Select, Skip)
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

        // GC Start -> PSP START (also fixes cutscene "Skip [S]" -> "Skip [START]")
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

        // GC C-Stick (Camera) & GC D-Pad -> PSP D-Pad
        "font_09.bti"
        | "font_09_2.bti"
        | "font_09_02.bti"
        | "cross_key_00.bti"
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
    // At PSP 480x272, 64x64 GU_PSM_4444 (8 KiB) gives razor-sharp downsampled AA
    // without wasting VRAM on invisible 128/256px detail.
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
    let ay = -r * 1.02;
    let bx = -r * 0.96;
    let by = r * 0.74;
    let cx = r * 0.96;
    let cy = r * 0.74;
    let d1 = dist_segment(x, y, ax, ay, bx, by);
    let d2 = dist_segment(x, y, bx, by, cx, cy);
    let d3 = dist_segment(x, y, cx, cy, ax, ay);
    d1.min(d2).min(d3) - half_thick
}

/// Crisp bold geometric stroke letters (`L`, `R`, `S`, `E`, `T`, `A`) tuned for 480×272 readability.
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
    // High-contrast PSP 4-wedge crystal D-Pad with crisp separation for 480x272
    let wedge_up = |px: f32, py: f32| -> f32 {
        let cy = py + 0.54;
        let width = (0.27 - (cy + 0.28).max(0.0) * 0.30).clamp(0.10, 0.28);
        sdf_rounded_box(px, cy, width, 0.28, 0.07)
    };
    let d_up = wedge_up(x, y);
    let d_dn = wedge_up(x, -y);
    let d_lt = wedge_up(y, x);
    let d_rt = wedge_up(y, -x);
    let wedges = d_up.min(d_dn).min(d_lt).min(d_rt);
    let rad = (x * x + y * y).sqrt();
    let pivot_disc = rad - 0.17;
    let pivot_ring = (rad - 0.19).abs() - 0.04;
    (wedges, pivot_disc, pivot_ring)
}

// Authentic PlayStation / Sony PSP face-button accent palette (vivid, high-contrast at 480x272)
const PSP_BLUE: [f32; 3] = [0.36, 0.69, 1.00];  // Cross (✕)
const PSP_RED: [f32; 3] = [1.00, 0.38, 0.42];   // Circle (○)
const PSP_PINK: [f32; 3] = [0.97, 0.48, 0.79];  // Square (□)
const PSP_GREEN: [f32; 3] = [0.24, 0.89, 0.64]; // Triangle (△)
const PSP_SILVER: [f32; 3] = [0.88, 0.92, 0.98];

fn sample_prompt_pixel(kind: PspPromptKind, nx: f32, ny: f32) -> [f32; 4] {
    // nx, ny in [-1, 1]
    // Clean, bold Sony PSP 480x272 design:
    // - Crisp dark piano-black circular button dome with high-contrast PlayStation colored ring
    // - Subtle top acrylic specular sheen (kept restrained so glyphs pop cleanly at small sizes!)
    // - Thick, unmistakable PlayStation symbols with dark backing halo for instant glance readability
    let rad = (nx * nx + ny * ny).sqrt();
    let soft = 0.036f32;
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

    let glass_crescent = |gx: f32, gy: f32, rx: f32, ry: f32| -> f32 {
        let ex = gx / rx;
        let ey = (gy + ry * 0.45) / (ry * 0.48);
        let d = (ex * ex + ey * ey).sqrt() - 1.0;
        let mask = cov(d * rx.min(ry) * 0.5);
        let fade = (0.35 - gy).clamp(0.0, 1.0);
        mask * fade * 0.34
    };

    // High-contrast PSP Face Button disc (optional glyph_d < 1.0 draws the symbol inside)
    let draw_circle_body = |accent: [f32; 3], glyph_d: f32| -> [f32; 4] {
        let drop_shadow = cov(((nx * nx + (ny - 0.05) * (ny - 0.05)).sqrt()) - 0.94) * 0.55;
        let outer = cov(rad - 0.90);
        let dark_border = cov((rad - 0.87).abs() - 0.04);
        let accent_rim = cov((rad - 0.79).abs() - 0.068);
        let sheen = glass_crescent(nx, ny, 0.66, 0.66) * cov(rad - 0.72);
        let glyph_halo = cov(glyph_d - 0.08) * 0.55;
        let glyph_core = cov(glyph_d);
        let glyph_hot = cov(glyph_d + 0.052) * 0.45;

        let top_t = (0.5 - ny * 0.5).clamp(0.0, 1.0);
        let radial = (1.0 - (rad / 0.82)).clamp(0.0, 1.0) * 0.14;
        let mut c = [0.0, 0.0, 0.0, drop_shadow];
        // Deep glossy PSP piano-black disc
        let body = [
            0.05 + 0.07 * top_t + accent[0] * radial,
            0.06 + 0.07 * top_t + accent[1] * radial,
            0.09 + 0.09 * top_t + accent[2] * radial,
            outer * 0.98,
        ];
        c = blend_over(c, body);
        c = blend_over(c, [0.02, 0.02, 0.04, dark_border * 0.92]);
        // Bright PlayStation accent rim (instant color recognition at 480x272!)
        c = blend_over(
            c,
            [
                (accent[0] * 0.82 + 0.18 * top_t).min(1.0),
                (accent[1] * 0.82 + 0.18 * top_t).min(1.0),
                (accent[2] * 0.82 + 0.18 * top_t).min(1.0),
                accent_rim * 0.98,
            ],
        );
        c = blend_over(c, [0.95, 0.98, 1.0, sheen]);
        if glyph_d < 5.0 {
            c = blend_over(c, [0.0, 0.0, 0.0, glyph_halo]);
            c = blend_over(c, [accent[0], accent[1], accent[2], glyph_core]);
            c = blend_over(c, [1.0, 1.0, 1.0, glyph_hot]);
        }
        c
    };

    // High-contrast PSP Shoulder Trigger / START / SELECT Pill
    let draw_pill_body = |hx: f32, hy: f32, radius: f32, text_d: f32, accent: [f32; 3], is_trigger: bool| -> [f32; 4] {
        let d_pill = sdf_rounded_box(nx, ny, hx, hy, radius);
        let d_shadow = sdf_rounded_box(nx, ny - 0.05, hx + 0.02, hy + 0.02, radius);
        let outer = cov(d_pill);
        let bezel = cov(d_pill.abs() - 0.062);
        let sheen = glass_crescent(nx, ny, hx * 0.84, hy * 0.88) * outer;
        let glyph_halo = cov(text_d - 0.05) * 0.55;
        let glyph = cov(text_d);

        let mut c = [0.0, 0.0, 0.0, cov(d_shadow) * 0.52];
        let top_t = (0.5 - ny * 0.5).clamp(0.0, 1.0);
        let body = if is_trigger {
            [0.14 + 0.18 * top_t, 0.16 + 0.19 * top_t, 0.22 + 0.22 * top_t, outer * 0.97]
        } else {
            [0.06 + 0.09 * top_t, 0.07 + 0.09 * top_t, 0.11 + 0.12 * top_t, outer * 0.98]
        };
        c = blend_over(c, body);
        let rim = if is_trigger {
            [0.84, 0.89, 0.96, bezel * 0.98]
        } else {
            [0.84, 0.74, 0.44, bezel * 0.98] // Subtle Twilight Gold trim on START/SEL
        };
        c = blend_over(c, rim);
        c = blend_over(c, [0.95, 0.98, 1.0, sheen]);
        if text_d < 5.0 {
            c = blend_over(c, [0.0, 0.0, 0.0, glyph_halo]);
            c = blend_over(c, [accent[0], accent[1], accent[2], glyph]);
        }
        c
    };

    // Crisp bold glyph overlay with subtle dark outline so it stays razor-sharp at 480x272
    let draw_glyph_overlay = |d: f32, rgb: [f32; 3]| -> [f32; 4] {
        let halo = cov(d - 0.07) * 0.72;
        let core = cov(d);
        let hot = cov(d + 0.045) * 0.55;
        let mut c = [0.02, 0.03, 0.06, halo];
        c = blend_over(c, [rgb[0], rgb[1], rgb[2], core]);
        blend_over(c, [1.0, 1.0, 1.0, hot])
    };

    match kind {
        PspPromptKind::CrossGlyph => draw_glyph_overlay(sdf_cross_glyph(nx, ny, 0.54, 0.145), PSP_BLUE),
        PspPromptKind::CircleGlyph => draw_glyph_overlay(sdf_circle_glyph(nx, ny, 0.52, 0.14), PSP_RED),
        PspPromptKind::SquareGlyph => draw_glyph_overlay(sdf_square_glyph(nx, ny, 0.48, 0.14), PSP_PINK),
        PspPromptKind::TriangleGlyph => draw_glyph_overlay(sdf_triangle_glyph(nx, ny, 0.54, 0.135), PSP_GREEN),
        PspPromptKind::LTriggerGlyph => {
            draw_glyph_overlay(sdf_letter('L', nx / 0.64, ny / 0.64, 0.24) * 0.64, [1.0, 1.0, 1.0])
        }
        PspPromptKind::RTriggerGlyph => {
            draw_glyph_overlay(sdf_letter('R', nx / 0.64, ny / 0.64, 0.24) * 0.64, [1.0, 1.0, 1.0])
        }
        PspPromptKind::SelectGlyph => {
            draw_glyph_overlay(sdf_word("SEL", nx, ny, 0.80, 0.46, 0.26), [1.0, 0.96, 0.84])
        }
        PspPromptKind::StartGlyph => {
            draw_glyph_overlay(sdf_word("START", nx, ny, 0.84, 0.34, 0.28), [1.0, 0.97, 0.88])
        }
        PspPromptKind::CrossBase => draw_circle_body(PSP_BLUE, 10.0),
        PspPromptKind::CircleBase => draw_circle_body(PSP_RED, 10.0),
        PspPromptKind::SquareBase => draw_circle_body(PSP_PINK, 10.0),
        PspPromptKind::TriangleBase => draw_circle_body(PSP_GREEN, 10.0),
        PspPromptKind::RoundFaceBase => draw_circle_body(PSP_SILVER, 10.0),
        PspPromptKind::ShoulderPillBase => draw_pill_body(0.90, 0.58, 0.28, 10.0, [1.0, 1.0, 1.0], true),
        PspPromptKind::SelectBase => draw_pill_body(0.92, 0.46, 0.42, 10.0, [1.0, 1.0, 1.0], false),
        PspPromptKind::CrossBadge => {
            draw_circle_body(PSP_BLUE, sdf_cross_glyph(nx, ny, 0.43, 0.12))
        }
        PspPromptKind::CircleBadge => {
            draw_circle_body(PSP_RED, sdf_circle_glyph(nx, ny, 0.43, 0.115))
        }
        PspPromptKind::SquareBadge => {
            draw_circle_body(PSP_PINK, sdf_square_glyph(nx, ny, 0.39, 0.115))
        }
        PspPromptKind::TriangleBadge => {
            draw_circle_body(PSP_GREEN, sdf_triangle_glyph(nx, ny, 0.43, 0.11))
        }
        PspPromptKind::LTriggerBadge => {
            let d = sdf_letter('L', nx / 0.35, ny / 0.34, 0.28) * 0.34;
            draw_pill_body(0.90, 0.60, 0.28, d, [1.0, 1.0, 1.0], true)
        }
        PspPromptKind::RTriggerBadge => {
            let d = sdf_letter('R', nx / 0.35, ny / 0.34, 0.28) * 0.34;
            draw_pill_body(0.90, 0.60, 0.28, d, [1.0, 1.0, 1.0], true)
        }
        PspPromptKind::SelectBadge => {
            let d = sdf_word("SEL", nx, ny, 0.66, 0.28, 0.28);
            draw_pill_body(0.92, 0.48, 0.42, d, [1.0, 0.96, 0.85], false)
        }
        PspPromptKind::StartBadge => {
            let d = sdf_word("START", nx, ny, 0.78, 0.26, 0.29);
            draw_pill_body(0.93, 0.48, 0.42, d, [1.0, 0.97, 0.88], false)
        }
        PspPromptKind::DPadBadge => {
            let (wedges_d, pivot_d, pivot_ring_d) = sdf_dpad(nx, ny);
            let outer = cov(wedges_d);
            let rim = cov(wedges_d.abs() - 0.06);
            let pivot = cov(pivot_d);
            let pivot_rim = cov(pivot_ring_d);
            let top_t = (0.5 - ny * 0.5).clamp(0.0, 1.0);
            let mut c = [0.0, 0.0, 0.0, cov(wedges_d - 0.05) * 0.48];
            c = blend_over(c, [0.10 + 0.14 * top_t, 0.12 + 0.15 * top_t, 0.17 + 0.18 * top_t, outer * 0.98]);
            c = blend_over(c, [0.86, 0.91, 0.98, rim * 0.96]);
            c = blend_over(c, [0.14, 0.12, 0.09, pivot * 0.96]);
            blend_over(c, [0.92, 0.80, 0.44, pivot_rim * 0.98])
        }
        PspPromptKind::AnalogNubBadge => {
            let outer = cov(rad - 0.88);
            let rim = cov((rad - 0.82).abs() - 0.06);
            let inner = cov((rad - 0.58).abs() - 0.04);
            let mut dot = 0.0f32;
            for k in 0..8 {
                let ang = (k as f32) * core::f32::consts::TAU / 8.0;
                let dx = nx - 0.34 * ang.cos();
                let dy = ny - 0.34 * ang.sin();
                dot = dot.max(cov((dx * dx + dy * dy).sqrt() - 0.08));
            }
            let dots = dot.max(cov(rad - 0.095));
            let top_t = (0.5 - ny * 0.5).clamp(0.0, 1.0);
            let mut c = [0.0, 0.0, 0.0, cov(rad - 0.93) * 0.48];
            c = blend_over(c, [0.08 + 0.10 * top_t, 0.09 + 0.11 * top_t, 0.13 + 0.13 * top_t, outer * 0.98]);
            c = blend_over(c, [0.88, 0.78, 0.46, rim * 0.98]);
            c = blend_over(c, [0.82, 0.88, 0.96, inner * 0.75]);
            blend_over(c, [0.96, 0.94, 0.86, dots * 0.98])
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
        assert!(conv.is_psp_prompt);
        assert!(conv.bytes.iter().any(|&b| b != 0));
    }
}
