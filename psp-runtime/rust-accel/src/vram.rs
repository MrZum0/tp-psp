//! Coalescing free-list VRAM block allocator for the PSP's 2 MiB eDRAM.
//!
//! Inspired by `AndrewAltimit/rust-psp`'s `vram_alloc`, extended with explicit
//! free + adjacent block coalescing so Twilight Princess's GX texture cache can
//! dynamically evict and reallocate swizzled textures in eDRAM without fragmentation.

const MAX_BLOCKS: usize = 512;

#[derive(Clone, Copy)]
struct VramBlock {
    offset: u32,
    size: u32,
    used: bool,
    active: bool,
}

impl VramBlock {
    const EMPTY: Self = Self {
        offset: 0,
        size: 0,
        used: false,
        active: false,
    };
}

struct VramState {
    blocks: [VramBlock; MAX_BLOCKS],
    count: usize,
    total_size: u32,
    used_size: u32,
}

impl VramState {
    const fn new() -> Self {
        Self {
            blocks: [VramBlock::EMPTY; MAX_BLOCKS],
            count: 0,
            total_size: 0,
            used_size: 0,
        }
    }

    fn init(&mut self, base: u32, size: u32) {
        self.blocks = [VramBlock::EMPTY; MAX_BLOCKS];
        self.total_size = size;
        self.used_size = 0;
        if size > 0 {
            self.blocks[0] = VramBlock {
                offset: base,
                size,
                used: false,
                active: true,
            };
            self.count = 1;
        } else {
            self.count = 0;
        }
    }

    fn alloc(&mut self, size: u32, align: u32) -> u32 {
        if size == 0 {
            return 0xFFFF_FFFF;
        }
        let align = if align < 16 { 16 } else { align.next_power_of_two() };
        let req_size = (size + 15) & !15;

        for i in 0..self.count {
            let blk = self.blocks[i];
            if !blk.active || blk.used {
                continue;
            }
            let aligned_off = (blk.offset + (align - 1)) & !(align - 1);
            let pad = aligned_off - blk.offset;
            if blk.size < pad + req_size {
                continue;
            }
            let tail = blk.size - pad - req_size;

            // Split leading padding if needed and capacity permits
            let mut target_idx = i;
            if pad > 0 && self.count < MAX_BLOCKS {
                self.insert_at(
                    i + 1,
                    VramBlock {
                        offset: aligned_off,
                        size: blk.size - pad,
                        used: false,
                        active: true,
                    },
                );
                self.blocks[i].size = pad;
                target_idx = i + 1;
            } else if pad > 0 {
                // Absorb leading pad into allocation if block table is full
                self.blocks[i].used = true;
                self.used_size += self.blocks[i].size;
                return aligned_off;
            }

            if tail > 0 && self.count < MAX_BLOCKS {
                self.insert_at(
                    target_idx + 1,
                    VramBlock {
                        offset: aligned_off + req_size,
                        size: tail,
                        used: false,
                        active: true,
                    },
                );
                self.blocks[target_idx].size = req_size;
            }
            self.blocks[target_idx].used = true;
            self.used_size += self.blocks[target_idx].size;
            return self.blocks[target_idx].offset;
        }
        0xFFFF_FFFF
    }

    fn free(&mut self, offset: u32) {
        if offset == 0xFFFF_FFFF {
            return;
        }
        for i in 0..self.count {
            if self.blocks[i].active && self.blocks[i].used && self.blocks[i].offset == offset {
                self.blocks[i].used = false;
                self.used_size = self.used_size.saturating_sub(self.blocks[i].size);
                self.coalesce(i);
                return;
            }
        }
    }

    fn insert_at(&mut self, idx: usize, blk: VramBlock) {
        if self.count >= MAX_BLOCKS {
            return;
        }
        let mut j = self.count;
        while j > idx {
            self.blocks[j] = self.blocks[j - 1];
            j -= 1;
        }
        self.blocks[idx] = blk;
        self.count += 1;
    }

    fn remove_at(&mut self, idx: usize) {
        if idx >= self.count {
            return;
        }
        for j in idx..(self.count - 1) {
            self.blocks[j] = self.blocks[j + 1];
        }
        self.count -= 1;
        self.blocks[self.count] = VramBlock::EMPTY;
    }

    fn coalesce(&mut self, mut idx: usize) {
        // Merge with next free block
        if idx + 1 < self.count
            && !self.blocks[idx + 1].used
            && self.blocks[idx].offset + self.blocks[idx].size == self.blocks[idx + 1].offset
        {
            self.blocks[idx].size += self.blocks[idx + 1].size;
            self.remove_at(idx + 1);
        }
        // Merge with previous free block
        if idx > 0
            && !self.blocks[idx - 1].used
            && self.blocks[idx - 1].offset + self.blocks[idx - 1].size == self.blocks[idx].offset
        {
            self.blocks[idx - 1].size += self.blocks[idx].size;
            self.remove_at(idx);
            idx -= 1;
            let _ = idx;
        }
    }
}

static mut VRAM_STATE: VramState = VramState::new();

#[cfg_attr(target_os = "psp", unsafe(export_name = "tp_rust_vram_init_o32"))]
#[cfg_attr(not(target_os = "psp"), unsafe(export_name = "tp_rust_vram_init"))]
pub unsafe extern "C" fn tp_rust_vram_init(base_offset: u32, total_size: u32) {
    unsafe { (&mut *core::ptr::addr_of_mut!(VRAM_STATE)).init(base_offset, total_size) };
}

#[cfg_attr(target_os = "psp", unsafe(export_name = "tp_rust_vram_alloc_o32"))]
#[cfg_attr(not(target_os = "psp"), unsafe(export_name = "tp_rust_vram_alloc"))]
pub unsafe extern "C" fn tp_rust_vram_alloc(size: u32, align: u32) -> u32 {
    unsafe { (&mut *core::ptr::addr_of_mut!(VRAM_STATE)).alloc(size, align) }
}

#[cfg_attr(target_os = "psp", unsafe(export_name = "tp_rust_vram_free_o32"))]
#[cfg_attr(not(target_os = "psp"), unsafe(export_name = "tp_rust_vram_free"))]
pub unsafe extern "C" fn tp_rust_vram_free(offset: u32) {
    unsafe { (&mut *core::ptr::addr_of_mut!(VRAM_STATE)).free(offset) };
}

#[cfg_attr(target_os = "psp", unsafe(export_name = "tp_rust_vram_stats_o32"))]
#[cfg_attr(not(target_os = "psp"), unsafe(export_name = "tp_rust_vram_stats"))]
pub unsafe extern "C" fn tp_rust_vram_stats(out_used: *mut u32, out_free: *mut u32) {
    let st = unsafe { &*core::ptr::addr_of!(VRAM_STATE) };
    if !out_used.is_null() {
        unsafe { *out_used = st.used_size };
    }
    if !out_free.is_null() {
        unsafe { *out_free = st.total_size.saturating_sub(st.used_size) };
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_vram_alloc_free_coalesce() {
        unsafe {
            tp_rust_vram_init(0x000C_C000, 0x0013_4000);
            let a = tp_rust_vram_alloc(4096, 64);
            let b = tp_rust_vram_alloc(8192, 64);
            assert_eq!(a, 0x000C_C000);
            assert_eq!(b, 0x000C_C000 + 4096);
            tp_rust_vram_free(a);
            tp_rust_vram_free(b);
            let mut used = 1;
            let mut free = 0;
            tp_rust_vram_stats(&mut used, &mut free);
            assert_eq!(used, 0);
            assert_eq!(free, 0x0013_4000);
            // Whole space should be coalesced back into a single allocation
            let c = tp_rust_vram_alloc(0x0013_4000, 64);
            assert_eq!(c, 0x000C_C000);
        }
    }
}
