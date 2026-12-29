//! Fast bounds-safe Nintendo Yaz0 (`Yaz0`) decompressor for Twilight Princess
//! `.arc` (RARC) archives on Sony PSP.

/// Decompresses a Nintendo `Yaz0` stream from `src` into `dst`.
///
/// Returns the decompressed byte count on success (>= 0), or a negative error code:
/// - `-1`: null pointer or input shorter than 16-byte Yaz0 header
/// - `-2`: invalid magic (not `"Yaz0"`)
/// - `-3`: `dst_cap` smaller than declared uncompressed size
/// - `-4`: truncated input stream or invalid back-reference
#[cfg_attr(target_os = "psp", unsafe(export_name = "tp_rust_yaz0_decode_o32"))]
#[cfg_attr(not(target_os = "psp"), unsafe(export_name = "tp_rust_yaz0_decode"))]
pub unsafe extern "C" fn tp_rust_yaz0_decode(
    src: *const u8,
    src_len: u32,
    dst: *mut u8,
    dst_cap: u32,
) -> i32 {
    if src.is_null() || dst.is_null() || src_len < 16 {
        return -1;
    }

    let input = unsafe { core::slice::from_raw_parts(src, src_len as usize) };
    if &input[0..4] != b"Yaz0" {
        return -2;
    }

    let uncompressed_size = u32::from_be_bytes([input[4], input[5], input[6], input[7]]) as usize;
    if uncompressed_size > dst_cap as usize {
        return -3;
    }
    if uncompressed_size == 0 {
        return 0;
    }

    let output = unsafe { core::slice::from_raw_parts_mut(dst, uncompressed_size) };
    let mut in_pos = 16usize;
    let mut out_pos = 0usize;
    let mut code_byte = 0u8;
    let mut valid_bits = 0u8;

    while out_pos < uncompressed_size {
        if valid_bits == 0 {
            if in_pos >= input.len() {
                return -4;
            }
            code_byte = input[in_pos];
            in_pos += 1;
            valid_bits = 8;
        }

        if (code_byte & 0x80) != 0 {
            // Direct literal byte
            if in_pos >= input.len() {
                return -4;
            }
            output[out_pos] = input[in_pos];
            in_pos += 1;
            out_pos += 1;
        } else {
            // LZ77 back-reference (2 or 3 bytes)
            if in_pos + 1 >= input.len() {
                return -4;
            }
            let b1 = input[in_pos];
            let b2 = input[in_pos + 1];
            in_pos += 2;

            let dist = (((b1 & 0x0F) as usize) << 8) | (b2 as usize);
            let copy_src = match out_pos.checked_sub(dist + 1) {
                Some(p) => p,
                None => return -4,
            };

            let mut run_len = (b1 >> 4) as usize;
            if run_len == 0 {
                if in_pos >= input.len() {
                    return -4;
                }
                run_len = input[in_pos] as usize + 0x12;
                in_pos += 1;
            } else {
                run_len += 2;
            }

            let copy_end = out_pos + run_len;
            if copy_end > uncompressed_size {
                return -4;
            }

            // Fast non-overlapping vs overlapping copy
            if dist + 1 >= run_len {
                unsafe {
                    core::ptr::copy_nonoverlapping(
                        output.as_ptr().add(copy_src),
                        output.as_mut_ptr().add(out_pos),
                        run_len,
                    );
                }
                out_pos = copy_end;
            } else {
                for i in 0..run_len {
                    output[out_pos + i] = output[copy_src + i];
                }
                out_pos = copy_end;
            }
        }

        code_byte <<= 1;
        valid_bits -= 1;
    }

    uncompressed_size as i32
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_yaz0_decode_literals_and_rle() {
        // Encode "AAAAABBBBBAAAAABBBBB" (20 bytes):
        // 1 literal 'A', back-ref dist=0 len=4 ('AAAA'),
        // 1 literal 'B', back-ref dist=0 len=4 ('BBBB'),
        // back-ref dist=9 len=10 ('AAAAABBBBB')
        let mut encoded = Vec::new();
        encoded.extend_from_slice(b"Yaz0");
        encoded.extend_from_slice(&20u32.to_be_bytes());
        encoded.extend_from_slice(&[0u8; 8]);
        // Group byte: bit7=1(lit A), bit6=0(ref 4), bit5=1(lit B), bit4=0(ref 4), bit3=0(ref 10) -> 0b10100000 = 0xA0
        encoded.push(0xA0);
        encoded.push(b'A');
        // len=4 -> nib=2, dist=0 -> 0x20, 0x00
        encoded.extend_from_slice(&[0x20, 0x00]);
        encoded.push(b'B');
        // len=4 -> nib=2, dist=0 -> 0x20, 0x00
        encoded.extend_from_slice(&[0x20, 0x00]);
        // len=10 -> nib=8, dist=9 -> 0x80, 0x09
        encoded.extend_from_slice(&[0x80, 0x09]);

        let mut out = [0u8; 32];
        let rc = unsafe {
            tp_rust_yaz0_decode(
                encoded.as_ptr(),
                encoded.len() as u32,
                out.as_mut_ptr(),
                out.len() as u32,
            )
        };
        assert_eq!(rc, 20);
        assert_eq!(&out[..20], b"AAAAABBBBBAAAAABBBBB");
    }
}
