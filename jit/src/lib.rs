//! Clean-room on-device x86-32 -> ARM64/x86-64 Lazy JIT engine (`libacjit.a`).
//! Compiles PE32 functions lazily from the user's legally owned `ACBSP.exe`
//! and `binkw32.dll` directly in guest memory, persisting relocatable ARM64/x86-64 code
//! to an ASLR-safe on-device cache.

pub mod arena;
pub mod cache;
pub mod ce_table;
pub mod cpu;
pub mod decoder;
pub mod helpers;
pub mod lower;
pub mod lower_fp;
pub mod mmx;
pub mod sha256;
pub mod x87;

use crate::arena::{CodeTable, WxArena};
use crate::cache::{DiskCache, FLAG_EH_BODY};
use crate::cpu::{AcJitFn, RecompCpu};
use crate::decoder::MappedPe32;
use core::ffi::{c_char, CStr};
use std::collections::HashSet;
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::{Mutex, OnceLock, RwLock};

extern "C" {
    /// Implemented in `runtime/src/core.c` when built with `-DAC_LAZY_JIT`.
    /// Returns 1 if `va` was handled by host (manual override, import shim, lifted export,
    /// or EH wrapper), writing the next VA into `*next_va`. Returns 0 if normal guest code.
    fn ac_jit_try_host(va: u32, expected_ret: u32, next_va: *mut u32) -> i32;
    fn ac_jit_is_eh_va(va: u32) -> i32;
    fn ac_jit_fatal_unresolved(va: u32, from: u32) -> !;
    /// Stall diagnostics in `runtime/src/core.c`: the `TM_FRAME_LOG` threshold in ms (0 = off),
    /// and adding to a counter (no-op when off).
    fn tm_diag_on() -> i32;
    fn tm_diag_add(kind: i32, ns: u64, bytes: u64);
}

/// `TM_DIAG_JIT` in `runtime/include/tmrt.h`.
const TM_DIAG_JIT: i32 = 4;

struct JitEngine {
    images: RwLock<Vec<MappedPe32>>,
    eh_vas: RwLock<HashSet<u32>>,
    main_table: CodeTable,
    eh_body_table: CodeTable,
    arena: WxArena,
    compile_lock: Mutex<()>,
    cache: RwLock<Option<DiskCache>>,
    compiled_count: AtomicU64,
    cached_count: AtomicU64,
    mod_fp: RwLock<String>,
    ct_button_vas: RwLock<[u32; 16]>,
}

impl JitEngine {
    fn new() -> Self {
        Self {
            images: RwLock::new(Vec::new()),
            eh_vas: RwLock::new(HashSet::new()),
            main_table: CodeTable::new(),
            eh_body_table: CodeTable::new(),
            arena: WxArena::new(),
            compile_lock: Mutex::new(()),
            cache: RwLock::new(None),
            compiled_count: AtomicU64::new(0),
            cached_count: AtomicU64::new(0),
            mod_fp: RwLock::new(String::new()),
            ct_button_vas: RwLock::new([0u32; 16]),
        }
    }

    fn is_eh(&self, va: u32) -> bool {
        if let Ok(set) = self.eh_vas.read() {
            if set.contains(&va) {
                return true;
            }
        }
        unsafe { ac_jit_is_eh_va(va) != 0 }
    }

    fn find_or_compile(&self, target: u32, eh_body: bool) -> Option<AcJitFn> {
        let table = if eh_body {
            &self.eh_body_table
        } else {
            &self.main_table
        };
        if let Some(f) = table.get(target) {
            return Some(f);
        }

        // Timed from here (including the wait for another thread's compile) for the stall
        // diagnostics; reported only when this call compiled the function itself. With the
        // diagnostics off, the clock is not read.
        let t0 = if unsafe { tm_diag_on() } > 0 { Some(std::time::Instant::now()) } else { None };
        let _guard = self.compile_lock.lock().unwrap();
        if let Some(f) = table.get(target) {
            return Some(f);
        }
        let f = self.compile_locked(target, eh_body, table);
        if let (Some(t0), true) = (t0, f.is_some()) {
            let ns = t0.elapsed().as_nanos().min(u64::MAX as u128) as u64;
            unsafe { tm_diag_add(TM_DIAG_JIT, ns, 0) };
        }
        f
    }

    /// Decode, compile and emit `target`; the caller holds `compile_lock`.
    fn compile_locked(&self, target: u32, eh_body: bool, table: &CodeTable) -> Option<AcJitFn> {
        let imgs = self.images.read().unwrap();
        let pe = imgs.iter().find(|p| p.contains_code(target))?;

        let eh_set = self.eh_vas.read().unwrap();
        let decoded = match decoder::decode_function(pe, target, |va| eh_set.contains(&va)) {
            Ok(d) => d,
            Err(e) => {
                eprintln!("ac_jit decode_err target=0x{target:08x} err={e}");
                return None;
            }
        };
        drop(eh_set);

        let compiled = match lower::compile_function(&decoded) {
            Ok(c) => c,
            Err(e) => {
                eprintln!("ac_jit compile_err target=0x{target:08x} err={e}");
                return None;
            }
        };

        if let Ok(cache_guard) = self.cache.read() {
            if let Some(ref dc) = *cache_guard {
                let flags = if eh_body { FLAG_EH_BODY } else { 0 };
                dc.append(target, flags, &compiled);
            }
        }

        let mut patched = compiled.bytes;
        if let Err(e) = lower::patch_relocs(&mut patched, &compiled.relocs) {
            eprintln!("ac_jit reloc_err target=0x{target:08x} err={e}");
            return None;
        }

        let ptr = match self.arena.emit(&patched) {
            Ok(p) => p,
            Err(e) => {
                eprintln!("ac_jit arena_err target=0x{target:08x} err={e}");
                return None;
            }
        };

        let func: AcJitFn = unsafe { core::mem::transmute(ptr) };
        table.insert(target, func);
        let n = self.compiled_count.fetch_add(1, Ordering::Relaxed) + 1;
        if n <= 16 || (n & (n - 1)) == 0 {
            eprintln!(
                "ac_jit compiled count={n} target=0x{target:08x} insns={} bytes={} relocs={}",
                decoded.instructions.len(),
                patched.len(),
                compiled.relocs.len()
            );
        }
        Some(func)
    }

    #[inline(always)]
    unsafe fn run_loop(&self, cpu: *mut RecompCpu, mem_base: usize, target_va: u32, expected_ret: u32, first_unwrapped: bool) {
        let mut va = target_va;
        let mut unwrap_once = first_unwrapped;

        while va != expected_ret {
            if unwrap_once {
                unwrap_once = false;
                if let Some(f) = self.find_or_compile(va, true) {
                    (*cpu).c_cur_func = va;
                    va = f(cpu, mem_base);
                    continue;
                }
                ac_jit_fatal_unresolved(va, (*cpu).c_cur_func);
            }

            // Ultra-fast probe-0 path for normal compiled guest functions (never holds EH/overrides/imports).
            if va < 0xFFE0_0000 {
                if let Some(f) = self.main_table.get(va) {
                    (*cpu).c_cur_func = va;
                    va = f(cpu, mem_base);
                    continue;
                }
            }

            // Check host overrides, imports (TM_SHIM_BASE / IAT), lifted DLL exports, and EH table.
            let mut next_va: u32 = 0;
            if ac_jit_try_host(va, expected_ret, &mut next_va) != 0 {
                va = next_va;
                continue;
            }

            // Normal guest code: compile lazily and insert into `main_table`.
            let is_eh = self.is_eh(va);
            if let Some(f) = self.find_or_compile(va, is_eh) {
                (*cpu).c_cur_func = va;
                va = f(cpu, mem_base);
                continue;
            }

            ac_jit_fatal_unresolved(va, (*cpu).c_cur_func);
        }
    }
}

static ENGINE: OnceLock<JitEngine> = OnceLock::new();

#[inline(always)]
fn engine() -> &'static JitEngine {
    if let Some(e) = ENGINE.get() {
        return e;
    }
    ENGINE.get_or_init(JitEngine::new)
}

pub(crate) fn main_table_slots_addr() -> u64 {
    engine().main_table.slots_ptr() as u64
}

/// Initialize the Lazy JIT engine with the main PE32 image (`ACBSP.exe`)
/// and optional persistent on-device cache directory.
#[no_mangle]
pub unsafe extern "C" fn ac_jit_init(
    cache_dir: *const c_char,
    exe_base: u32,
    exe_ptr: *const u8,
    exe_size: u32,
    eh_vas: *const u32,
    eh_count: u32,
) -> i32 {
    let eng = engine();
    if !eh_vas.is_null() && eh_count > 0 {
        let mut set = eng.eh_vas.write().unwrap();
        let slice = core::slice::from_raw_parts(eh_vas, eh_count as usize);
        for &va in slice {
            set.insert(va);
        }
    }

    if exe_ptr.is_null() || exe_size < 0x1000 {
        return -1;
    }

    let pe = MappedPe32::from_memory(exe_base, exe_ptr, exe_size as usize);
    let code_lo = pe.code_lo;
    let code_hi = pe.code_hi;
    {
        let mut imgs = eng.images.write().unwrap();
        // Keep any pre-registered raw code-cave arenas (e.g. from active `.CT` mods)
        imgs.retain(|m| m.base != exe_base);
        imgs.insert(0, pe);
    }

    // Fingerprint first 4 MiB of the mapped image (plus active `.CT` mod fingerprint if any)
    // so vanilla and modded profiles each keep their own warm JIT cache without colliding.
    let fp_len = (exe_size as usize).min(4 * 1024 * 1024);
    let fp_slice = core::slice::from_raw_parts(exe_ptr, fp_len);
    let base_digest = sha256::sha256(fp_slice);
    let mod_fp = eng.mod_fp.read().unwrap().clone();
    let sha16 = if mod_fp.is_empty() {
        sha256::hex16(&base_digest)
    } else {
        let mut combined = Vec::with_capacity(32 + 4 + mod_fp.len());
        combined.extend_from_slice(&base_digest);
        combined.extend_from_slice(b"|CT:");
        combined.extend_from_slice(mod_fp.as_bytes());
        sha256::hex16(&sha256::sha256(&combined))
    };

    if !cache_dir.is_null() {
        if let Ok(dir) = CStr::from_ptr(cache_dir).to_str() {
            let (dc, loaded) = DiskCache::open_and_load(
                dir,
                &sha16,
                exe_size as u64,
                &eng.arena,
                &eng.main_table,
                &eng.eh_body_table,
            );
            eng.cached_count.store(loaded, Ordering::Relaxed);
            *eng.cache.write().unwrap() = dc;
        }
    }

    eprintln!(
        "ac_jit_init base=0x{exe_base:08x} size=0x{exe_size:x} code=0x{code_lo:08x}..0x{code_hi:08x} sha16={sha16} cached={}",
        eng.cached_count.load(Ordering::Relaxed)
    );
    0
}

/// Register an additional PE32 image mapped into guest memory (e.g. `binkw32.dll` at `0x18000000`).
#[no_mangle]
pub unsafe extern "C" fn ac_jit_add_image(base: u32, ptr: *const u8, size: u32) -> i32 {
    if ptr.is_null() || size < 0x1000 {
        return -1;
    }
    let pe = MappedPe32::from_memory(base, ptr, size as usize);
    eprintln!(
        "ac_jit_add_image base=0x{base:08x} size=0x{size:x} code=0x{:08x}..0x{:08x}",
        pe.code_lo, pe.code_hi
    );
    engine().images.write().unwrap().push(pe);
    0
}

/// Register a raw executable code-cave region (e.g. assembled `.CT` mod scripts).
#[no_mangle]
pub unsafe extern "C" fn ac_jit_add_raw_code(base: u32, ptr: *const u8, size: u32) -> i32 {
    if ptr.is_null() || size == 0 {
        return -1;
    }
    let pe = MappedPe32::from_raw_code(base, ptr, size as usize);
    eprintln!(
        "ac_jit_add_raw_code base=0x{base:08x} size=0x{size:x} code=0x{:08x}..0x{:08x}",
        pe.code_lo, pe.code_hi
    );
    engine().images.write().unwrap().push(pe);
    0
}

/// Apply active Cheat Engine `.CT` tables from `manifest_path` (and/or `AC_CT_FILE` env var)
/// directly into the mapped guest PE image and guest code-cave arena BEFORE `ac_jit_init`.
/// Returns number of applied AutoAssembler scripts (>= 0), or -1 on fatal error.
#[no_mangle]
pub unsafe extern "C" fn ac_ct_apply_mods(
    manifest_path: *const c_char,
    exe_base: u32,
    exe_ptr: *mut u8,
    exe_size: u32,
    cave_base: u32,
    cave_ptr: *mut u8,
    cave_size: u32,
    sync_pad_va: u32,
) -> i32 {
    if exe_ptr.is_null() || cave_ptr.is_null() || cave_size < 0x4000 {
        return -1;
    }
    let mut specs = Vec::new();
    if !manifest_path.is_null() {
        if let Ok(mp) = CStr::from_ptr(manifest_path).to_str() {
            if let Ok(json) = std::fs::read_to_string(mp) {
                specs.extend(ce_table::parse_manifest_json(&json));
            }
        }
    }
    if let Ok(extra) = std::env::var("AC_CT_FILE") {
        let p = extra.trim();
        if !p.is_empty() && !specs.iter().any(|s| s.path == p) {
            specs.push(ce_table::ActiveTableSpec {
                path: p.to_string(),
                disabled: std::collections::HashSet::new(),
                values: std::collections::HashMap::new(),
            });
        }
    }
    if specs.is_empty() {
        return 0;
    }

    let rep = ce_table::apply_tables(
        &specs,
        exe_base,
        exe_ptr,
        exe_size,
        cave_base,
        cave_ptr,
        cave_size,
        sync_pad_va,
    );
    let eng = engine();
    *eng.mod_fp.write().unwrap() = rep.fingerprint_hex.clone();
    *eng.ct_button_vas.write().unwrap() = rep.button_vas;
    if rep.cave_bytes_used > 0 {
        let pe = MappedPe32::from_raw_code(cave_base, cave_ptr, rep.cave_bytes_used as usize);
        eng.images.write().unwrap().push(pe);
    }
    rep.scripts_applied as i32
}

/// Copy the 16 resolved controller button symbol VAs (`buttonA`..`buttonRS`) for live XInput sync.
#[no_mangle]
pub unsafe extern "C" fn ac_ct_get_button_vas(out_16: *mut u32) -> i32 {
    if out_16.is_null() {
        return 0;
    }
    let vas = *engine().ct_button_vas.read().unwrap();
    let mut count = 0;
    for i in 0..16 {
        *out_16.add(i) = vas[i];
        if vas[i] != 0 {
            count += 1;
        }
    }
    count
}

/// Main guest call trampoline invoked by both C runtime (`tm_call_guest_v`) and JIT `CALL` instructions.
#[no_mangle]
pub unsafe extern "C" fn ac_jit_call(
    cpu: *mut RecompCpu,
    mem_base: usize,
    target_va: u32,
    expected_ret: u32,
) {
    engine().run_loop(cpu, mem_base, target_va, expected_ret, false);
}

/// Run an EH-wrapped function body (or catch continuation) without re-triggering `tm_eh_wrap`.
#[no_mangle]
pub unsafe extern "C" fn ac_jit_run_unwrapped(
    cpu: *mut RecompCpu,
    mem_base: usize,
    target_va: u32,
    expected_ret: u32,
) {
    engine().run_loop(cpu, mem_base, target_va, expected_ret, true);
}

/// Query JIT statistics for live UI progress display.
#[no_mangle]
pub unsafe extern "C" fn ac_jit_stats(compiled_out: *mut u64, cached_out: *mut u64) {
    let eng = engine();
    if !compiled_out.is_null() {
        *compiled_out = eng.compiled_count.load(Ordering::Relaxed);
    }
    if !cached_out.is_null() {
        *cached_out = eng.cached_count.load(Ordering::Relaxed);
    }
}

/// Delete all persisted `acjit-v*.bin` cache files in `cache_dir`.
#[no_mangle]
pub unsafe extern "C" fn ac_jit_clear_cache(cache_dir: *const c_char) -> i32 {
    if cache_dir.is_null() {
        return 0;
    }
    let Ok(dir) = CStr::from_ptr(cache_dir).to_str() else {
        return 0;
    };
    DiskCache::clear_dir(dir) as i32
}

#[cfg(test)]
mod host_test_stubs {
    #[no_mangle]
    pub extern "C" fn ac_jit_try_host(_va: u32, _expected_ret: u32, _next_va: *mut u32) -> i32 {
        0
    }
    #[no_mangle]
    pub extern "C" fn ac_jit_is_eh_va(_va: u32) -> i32 {
        0
    }
    #[no_mangle]
    pub extern "C" fn ac_jit_fatal_unresolved(va: u32, from: u32) -> ! {
        panic!("unresolved guest VA 0x{va:08x} from 0x{from:08x}");
    }
    #[no_mangle]
    pub extern "C" fn ac_jit_fatal_unimpl(pc: u32, _msg: *const core::ffi::c_char) -> ! {
        panic!("unimplemented x86 instruction at 0x{pc:08x}");
    }
    #[no_mangle]
    pub extern "C" fn tm_machine_yield() {}
    #[no_mangle]
    pub extern "C" fn tm_diag_on() -> i32 {
        0
    }
    #[no_mangle]
    pub extern "C" fn tm_diag_add(_kind: i32, _ns: u64, _bytes: u64) {}
}
