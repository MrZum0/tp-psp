//! Spec-accurate Nintendo `Yaz0` decompressor and compressor.

use anyhow::{Result, bail};

pub fn is_yaz0(data: &[u8]) -> bool {
    data.len() >= 16 && &data[0..4] == b"Yaz0"
}

pub fn decode(src: &[u8]) -> Result<Vec<u8>> {
    if !is_yaz0(src) {
        bail!("Not a Yaz0 stream");
    }
    let uncomp_len = u32::from_be_bytes([src[4], src[5], src[6], src[7]]) as usize;
    let mut dst = Vec::with_capacity(uncomp_len);

    let mut in_pos = 16usize;
    let mut code = 0u8;
    let mut valid_bits = 0u8;

    while dst.len() < uncomp_len {
        if valid_bits == 0 {
            if in_pos >= src.len() {
                bail!("Truncated Yaz0 code byte at {in_pos}");
            }
            code = src[in_pos];
            in_pos += 1;
            valid_bits = 8;
        }

        if (code & 0x80) != 0 {
            if in_pos >= src.len() {
                bail!("Truncated Yaz0 literal at {in_pos}");
            }
            dst.push(src[in_pos]);
            in_pos += 1;
        } else {
            if in_pos + 1 >= src.len() {
                bail!("Truncated Yaz0 back-reference at {in_pos}");
            }
            let b1 = src[in_pos];
            let b2 = src[in_pos + 1];
            in_pos += 2;

            let dist = (((b1 & 0x0F) as usize) << 8) | (b2 as usize);
            let copy_src = dst
                .len()
                .checked_sub(dist + 1)
                .ok_or_else(|| anyhow::anyhow!("Invalid Yaz0 back-reference dist={dist}"))?;

            let mut run = (b1 >> 4) as usize;
            if run == 0 {
                if in_pos >= src.len() {
                    bail!("Truncated Yaz0 extended run length");
                }
                run = src[in_pos] as usize + 0x12;
                in_pos += 1;
            } else {
                run += 2;
            }

            for i in 0..run {
                let byte = dst[copy_src + i];
                dst.push(byte);
                if dst.len() == uncomp_len {
                    break;
                }
            }
        }

        code <<= 1;
        valid_bits -= 1;
    }

    Ok(dst)
}

/// Fast greedy Yaz0 encoder (used for test ROM synthesis & roundtrip verification).
pub fn encode(src: &[u8]) -> Vec<u8> {
    let mut out = Vec::with_capacity(src.len() + 16);
    out.extend_from_slice(b"Yaz0");
    out.extend_from_slice(&(src.len() as u32).to_be_bytes());
    out.extend_from_slice(&[0u8; 8]);

    let mut pos = 0usize;
    while pos < src.len() {
        let code_pos = out.len();
        out.push(0);
        let mut code = 0u8;

        for bit in 0..8 {
            if pos >= src.len() {
                break;
            }
            let window_start = pos.saturating_sub(0x1000);
            let max_len = (src.len() - pos).min(0x111);
            let mut best_len = 0usize;
            let mut best_dist = 0usize;

            if max_len >= 3 {
                for cand in window_start..pos {
                    let mut len = 0usize;
                    while len < max_len && src[cand + len] == src[pos + len] {
                        len += 1;
                    }
                    if len > best_len {
                        best_len = len;
                        best_dist = pos - cand - 1;
                        if best_len == max_len {
                            break;
                        }
                    }
                }
            }

            if best_len >= 3 {
                if best_len >= 0x12 {
                    out.push(((best_dist >> 8) & 0x0F) as u8);
                    out.push((best_dist & 0xFF) as u8);
                    out.push((best_len - 0x12) as u8);
                } else {
                    out.push((((best_len - 2) as u8) << 4) | (((best_dist >> 8) & 0x0F) as u8));
                    out.push((best_dist & 0xFF) as u8);
                }
                pos += best_len;
            } else {
                code |= 0x80 >> bit;
                out.push(src[pos]);
                pos += 1;
            }
        }

        out[code_pos] = code;
    }

    out
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_yaz0_roundtrip() {
        let mut data = Vec::new();
        for i in 0..4096 {
            data.push(((i / 17) ^ (i % 7)) as u8);
        }
        let comp = encode(&data);
        assert!(comp.len() < data.len());
        let dec = decode(&comp).unwrap();
        assert_eq!(dec, data);
    }
}
