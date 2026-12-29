//! VFPU-accelerated memory copy and PSP GU 16-byte x 8-row texture swizzle.
//! Clean-room MIT implementation using AndrewAltimit/rust-psp `vfpu_asm!`.

/// Export symbol name helper: `_o32` suffix on PSP (bridged by `abi_bridge.S`),
/// direct C name on host for unit tests.
#[cfg_attr(target_os = "psp", unsafe(export_name = "tp_rust_memcpy_vfpu_o32"))]
#[cfg_attr(not(target_os = "psp"), unsafe(export_name = "tp_rust_memcpy_vfpu"))]
pub unsafe extern "C" fn tp_rust_memcpy_vfpu(dst: *mut u8, src: *const u8, len: u32) {
    if dst.is_null() || src.is_null() || len == 0 {
        return;
    }
    #[allow(unused_mut)]
    let mut d = dst;
    #[allow(unused_mut)]
    let mut s = src;
    #[allow(unused_mut)]
    let mut rem = len as usize;

    #[cfg(target_os = "psp")]
    unsafe {
        // Fast path: 16-byte aligned src & dst -> 64-byte VFPU quadword block copy
        if ((d as usize) & 0xF) == 0 && ((s as usize) & 0xF) == 0 {
            while rem >= 64 {
                crate::vfpu_asm!(
                    "lv.q C000, 0({s})",
                    "lv.q C010, 16({s})",
                    "lv.q C020, 32({s})",
                    "lv.q C030, 48({s})",
                    "sv.q C000, 0({d})",
                    "sv.q C010, 16({d})",
                    "sv.q C020, 32({d})",
                    "sv.q C030, 48({d})",
                    s = in(reg) s,
                    d = in(reg) d,
                    options(nostack),
                );
                s = s.add(64);
                d = d.add(64);
                rem -= 64;
            }
            while rem >= 16 {
                crate::vfpu_asm!(
                    "lv.q C000, 0({s})",
                    "sv.q C000, 0({d})",
                    s = in(reg) s,
                    d = in(reg) d,
                    options(nostack),
                );
                s = s.add(16);
                d = d.add(16);
                rem -= 16;
            }
        } else if ((d as usize) & 0x3) == 0 && ((s as usize) & 0x3) == 0 {
            let mut dw = d as *mut u32;
            let mut sw = s as *const u32;
            while rem >= 16 {
                *dw = *sw;
                *dw.add(1) = *sw.add(1);
                *dw.add(2) = *sw.add(2);
                *dw.add(3) = *sw.add(3);
                dw = dw.add(4);
                sw = sw.add(4);
                rem -= 16;
            }
            d = dw as *mut u8;
            s = sw as *const u8;
        }
        while rem > 0 {
            *d = *s;
            d = d.add(1);
            s = s.add(1);
            rem -= 1;
        }
    }

    #[cfg(not(target_os = "psp"))]
    unsafe {
        core::ptr::copy_nonoverlapping(s, d, rem);
    }
}

/// Swizzle linear texture bytes into Sony PSP GE hardware swizzle layout
/// (16-byte wide x 8-row blocks).
///
/// If `row_bytes < 16` or `height < 8`, copies linearly because PSP GE only
/// swizzles complete 16x8 blocks.
#[cfg_attr(target_os = "psp", unsafe(export_name = "tp_rust_swizzle_tex_o32"))]
#[cfg_attr(not(target_os = "psp"), unsafe(export_name = "tp_rust_swizzle_tex"))]
pub unsafe extern "C" fn tp_rust_swizzle_tex(
    dst: *mut u8,
    src: *const u8,
    row_bytes: u32,
    height: u32,
) {
    if dst.is_null() || src.is_null() || row_bytes == 0 || height == 0 {
        return;
    }
    let rb = row_bytes as usize;
    let h = height as usize;
    if rb < 16 || h < 8 || (rb & 0xF) != 0 || (h & 0x7) != 0 {
        unsafe { core::ptr::copy_nonoverlapping(src, dst, rb * h) };
        return;
    }

    let block_x_count = rb >> 4;
    let block_y_count = h >> 3;
    let row_u32 = rb >> 2;

    let src_u32 = src as *const u32;
    let mut dst_u32 = dst as *mut u32;

    unsafe {
        for by in 0..block_y_count {
            let y_base = by << 3;
            for bx in 0..block_x_count {
                let x_base = bx << 2; // 4 u32s = 16 bytes
                for row in 0..8 {
                    let row_ptr = src_u32.add((y_base + row) * row_u32 + x_base);
                    *dst_u32 = *row_ptr;
                    *dst_u32.add(1) = *row_ptr.add(1);
                    *dst_u32.add(2) = *row_ptr.add(2);
                    *dst_u32.add(3) = *row_ptr.add(3);
                    dst_u32 = dst_u32.add(4);
                }
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_memcpy_vfpu_host() {
        let src: [u8; 131] = core::array::from_fn(|i| (i as u8).wrapping_mul(7));
        let mut dst = [0u8; 131];
        unsafe { tp_rust_memcpy_vfpu(dst.as_mut_ptr(), src.as_ptr(), 131) };
        assert_eq!(dst, src);
    }

    #[test]
    fn test_swizzle_layout_32x16() {
        // 32 bytes wide (2 blocks), 16 rows high (2 block rows)
        let mut src = [0u8; 32 * 16];
        for y in 0..16 {
            for x in 0..32 {
                src[y * 32 + x] = ((y << 4) | (x & 0xF)) as u8;
            }
        }
        let mut dst = [0u8; 32 * 16];
        unsafe { tp_rust_swizzle_tex(dst.as_mut_ptr(), src.as_ptr(), 32, 16) };
        // First 128 bytes = block (0,0): rows 0..8, bytes 0..16
        for row in 0..8 {
            for col in 0..16 {
                assert_eq!(dst[row * 16 + col], src[row * 32 + col]);
            }
        }
        // Second 128 bytes = block (1,0): rows 0..8, bytes 16..32
        for row in 0..8 {
            for col in 0..16 {
                assert_eq!(dst[128 + row * 16 + col], src[row * 32 + 16 + col]);
            }
        }
        // Third 128 bytes = block (0,1): rows 8..16, bytes 0..16
        for row in 0..8 {
            for col in 0..16 {
                assert_eq!(dst[256 + row * 16 + col], src[(8 + row) * 32 + col]);
            }
        }
    }
}
