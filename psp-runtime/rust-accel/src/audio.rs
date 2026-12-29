//! GameCube DSP-ADPCM 4-bit frame decoder and saturating stereo PCM mixer.
//!
//! Nintendo's GameCube DSP ADPCM encodes 14 signed 16-bit PCM samples per 8-byte
//! frame: 1 header byte (`(predictor << 4) | scale`) + 7 packed nibble bytes
//! (high nibble first, signed 4-bit).

#[repr(C)]
pub struct TpAdpcmDecodeParams {
    pub src_adpcm: *const u8,
    pub src_bytes: u32,
    pub dst_pcm: *mut i16,
    pub max_samples: u32,
    pub coefs_16: *const i16,
    pub yn1: *mut i16,
    pub yn2: *mut i16,
}

#[inline(always)]
fn clamp_i16(v: i32) -> i16 {
    if v > 32767 {
        32767
    } else if v < -32768 {
        -32768
    } else {
        v as i16
    }
}

/// Decodes GameCube DSP-ADPCM frames into signed 16-bit PCM samples.
/// Returns the number of decoded samples written to `dst_pcm`.
#[cfg_attr(target_os = "psp", unsafe(export_name = "tp_rust_dsp_adpcm_decode_o32"))]
#[cfg_attr(not(target_os = "psp"), unsafe(export_name = "tp_rust_dsp_adpcm_decode"))]
pub unsafe extern "C" fn tp_rust_dsp_adpcm_decode(params: *const TpAdpcmDecodeParams) -> u32 {
    if params.is_null() {
        return 0;
    }
    let p = unsafe { &*params };
    if p.src_adpcm.is_null()
        || p.dst_pcm.is_null()
        || p.coefs_16.is_null()
        || p.yn1.is_null()
        || p.yn2.is_null()
        || p.src_bytes < 2
        || p.max_samples == 0
    {
        return 0;
    }

    let src = unsafe { core::slice::from_raw_parts(p.src_adpcm, p.src_bytes as usize) };
    let dst = unsafe { core::slice::from_raw_parts_mut(p.dst_pcm, p.max_samples as usize) };
    let coefs = unsafe { core::slice::from_raw_parts(p.coefs_16, 16) };

    let mut yn1 = unsafe { *p.yn1 } as i32;
    let mut yn2 = unsafe { *p.yn2 } as i32;

    let mut in_pos = 0usize;
    let mut out_pos = 0usize;

    while in_pos < src.len() && out_pos < dst.len() {
        let header = src[in_pos];
        in_pos += 1;

        let scale = 1i32 << (header & 0x0F);
        let pred_idx = ((header >> 4) & 0x07) as usize;
        let c1 = coefs[pred_idx * 2] as i32;
        let c2 = coefs[pred_idx * 2 + 1] as i32;

        // Up to 7 data bytes = 14 nibbles per frame
        for _ in 0..7 {
            if in_pos >= src.len() || out_pos >= dst.len() {
                break;
            }
            let byte = src[in_pos];
            in_pos += 1;

            // High nibble (signed 4-bit)
            let mut n0 = ((byte >> 4) & 0x0F) as i32;
            if n0 >= 8 {
                n0 -= 16;
            }
            let s0 = clamp_i16(((n0 * scale) << 11) + 1024 + c1 * yn1 + c2 * yn2 >> 11);
            yn2 = yn1;
            yn1 = s0 as i32;
            dst[out_pos] = s0;
            out_pos += 1;

            if out_pos >= dst.len() {
                break;
            }

            // Low nibble (signed 4-bit)
            let mut n1 = (byte & 0x0F) as i32;
            if n1 >= 8 {
                n1 -= 16;
            }
            let s1 = clamp_i16(((n1 * scale) << 11) + 1024 + c1 * yn1 + c2 * yn2 >> 11);
            yn2 = yn1;
            yn1 = s1 as i32;
            dst[out_pos] = s1;
            out_pos += 1;
        }
    }

    unsafe {
        *p.yn1 = yn1 as i16;
        *p.yn2 = yn2 as i16;
    }

    out_pos as u32
}

/// Mixes a mono `i16` voice into an interleaved stereo `i16` L/R buffer with
/// Q15 gains packed as `(gain_r << 16) | gain_l` (0..=32768).
#[cfg_attr(target_os = "psp", unsafe(export_name = "tp_rust_audio_mix_s16_o32"))]
#[cfg_attr(not(target_os = "psp"), unsafe(export_name = "tp_rust_audio_mix_s16"))]
pub unsafe extern "C" fn tp_rust_audio_mix_s16(
    dst_interleaved_lr: *mut i16,
    src_mono: *const i16,
    frames: u32,
    gains_q15_packed: u32,
) {
    if dst_interleaved_lr.is_null() || src_mono.is_null() || frames == 0 {
        return;
    }
    let gain_l = (gains_q15_packed & 0xFFFF) as i32;
    let gain_r = ((gains_q15_packed >> 16) & 0xFFFF) as i32;

    let n = frames as usize;
    let dst = unsafe { core::slice::from_raw_parts_mut(dst_interleaved_lr, n * 2) };
    let src = unsafe { core::slice::from_raw_parts(src_mono, n) };

    for i in 0..n {
        let s = src[i] as i32;
        let l = (dst[i * 2] as i32) + ((s * gain_l) >> 15);
        let r = (dst[i * 2 + 1] as i32) + ((s * gain_r) >> 15);
        dst[i * 2] = clamp_i16(l);
        dst[i * 2 + 1] = clamp_i16(r);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_dsp_adpcm_zero_coefs() {
        let coefs = [0i16; 16];
        // scale = 2^2 = 4, predictor 0 -> nibble +3 gives 3*4 = 12, nibble -2 (0xE) gives -8
        let frame: [u8; 8] = [0x02, 0x3E, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00];
        let mut out = [0i16; 14];
        let mut yn1 = 0i16;
        let mut yn2 = 0i16;
        let params = TpAdpcmDecodeParams {
            src_adpcm: frame.as_ptr(),
            src_bytes: 8,
            dst_pcm: out.as_mut_ptr(),
            max_samples: 14,
            coefs_16: coefs.as_ptr(),
            yn1: &mut yn1,
            yn2: &mut yn2,
        };
        let n = unsafe { tp_rust_dsp_adpcm_decode(&params) };
        assert_eq!(n, 14);
        assert_eq!(out[0], 12);
        assert_eq!(out[1], -8);
        assert_eq!(out[2], 4);
    }

    #[test]
    fn test_audio_mix_saturating() {
        let mut dst = [20000i16, -20000i16, 0, 0];
        let src = [20000i16, 10000i16];
        // gain_l = 32768 (1.0), gain_r = 16384 (0.5)
        let gains = (16384u32 << 16) | 32767u32;
        unsafe { tp_rust_audio_mix_s16(dst.as_mut_ptr(), src.as_ptr(), 2, gains) };
        assert_eq!(dst[0], 32767);
        assert_eq!(dst[1], -10000);
        assert_eq!(dst[3], 5000);
    }
}
