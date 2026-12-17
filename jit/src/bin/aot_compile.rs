//! Clean-room parallel ARM64 AOT cross-compiler for Assassin's Creed: Revelations (`ACRSP.exe` + `binkw32.dll`).
//!
//! Maps the user's legally owned PE32 modules at their exact runtime virtual addresses
//! (`ACRSP.exe` at `0x00400000`, `binkw32.dll` at `0x18000000`), discovers functions directly
//! from PE headers, exports, TLS callbacks, `.reloc` pointers, and direct `CALL rel32` targets
//! (zero hardcoded game data in source), compiles them in parallel into ASLR-safe relocatable
//! `aarch64-linux-android` machine code (`acjit-v5-aarch64-aot-<sha16>.bin`), and pairs
//! seamlessly with the embedded Cranelift Lazy-JIT fallback for any unharvested code or `.CT` mods.

use acjit::cache::{write_aot_bundle, CACHE_VERSION, FLAG_EH_BODY};
use acjit::decoder::{decode_function, MappedPe32};
use acjit::lower::{aarch64_android_isa, compile_function_for_isa, CompiledCode};
use acjit::sha256::{hex16, sha256};
use iced_x86::{FlowControl, OpKind};
use std::collections::{BTreeSet, HashSet, VecDeque};
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::Mutex;
use std::time::Instant;

// Offline host cross-compiler stubs for C runtime callbacks referenced by `acjit`'s runtime glue
// (never executed during offline AOT compilation).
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
    panic!("offline aot_compile called runtime unresolved(0x{va:08x}, 0x{from:08x})");
}
#[no_mangle]
pub extern "C" fn ac_jit_fatal_unimpl(pc: u32, _msg: *const core::ffi::c_char) -> ! {
    panic!("offline aot_compile called runtime unimpl(0x{pc:08x})");
}
#[no_mangle]
pub extern "C" fn tm_machine_yield() {}
#[no_mangle]
pub extern "C" fn tm_diag_on() -> i32 {
    0
}
#[no_mangle]
pub extern "C" fn tm_diag_add(_kind: i32, _ns: u64, _bytes: u64) {}

fn rd16(b: &[u8], off: usize) -> u16 {
    u16::from_le_bytes(b[off..off + 2].try_into().unwrap())
}
fn rd32(b: &[u8], off: usize) -> u32 {
    u32::from_le_bytes(b[off..off + 4].try_into().unwrap())
}
fn wr32(b: &mut [u8], off: usize, v: u32) {
    b[off..off + 4].copy_from_slice(&v.to_le_bytes());
}

struct MappedModule {
    name: &'static str,
    base: u32,
    img: Vec<u8>,
    code_lo: u32,
    code_hi: u32,
    seeds: Vec<u32>,
}

fn looks_like_x86_start(img: &[u8], base: u32, va: u32, code_lo: u32, code_hi: u32) -> bool {
    if va < code_lo || va + 2 > code_hi {
        return false;
    }
    let rva = (va - base) as usize;
    if rva + 3 > img.len() {
        return false;
    }
    let b0 = img[rva];
    // Never start on int3/nop padding or single-byte junk
    if b0 == 0xCC || b0 == 0x90 || b0 == 0x00 || b0 == 0xFF {
        return false;
    }
    true
}

fn load_pe32_and_discover(path: &Path, name: &'static str, target_base: u32) -> Result<MappedModule, String> {
    let raw = std::fs::read(path)
        .map_err(|e| format!("failed to read {}: {e}", path.display()))?;
    if raw.len() < 0x100 || &raw[0..2] != b"MZ" {
        return Err(format!("{} is not a PE32 executable", path.display()));
    }
    let pe_off = rd32(&raw, 0x3C) as usize;
    if pe_off + 24 > raw.len() || &raw[pe_off..pe_off + 4] != b"PE\0\0" {
        return Err(format!("{} has invalid PE header", path.display()));
    }
    let nsec = rd16(&raw, pe_off + 6) as usize;
    let opt_sz = rd16(&raw, pe_off + 20) as usize;
    let opt = pe_off + 24;
    if opt + opt_sz > raw.len() || rd16(&raw, opt) != 0x010B {
        return Err(format!("{} is not a PE32 (x86) image", path.display()));
    }
    let entry_rva = rd32(&raw, opt + 16);
    let linked_base = rd32(&raw, opt + 28);
    let img_sz = rd32(&raw, opt + 56) as usize;
    let hdr_sz = rd32(&raw, opt + 60) as usize;
    let n_rvas = rd32(&raw, opt + 92) as usize;
    let dd = |idx: usize| -> (u32, u32) {
        if idx < n_rvas && opt + 96 + idx * 8 + 8 <= opt + opt_sz {
            (rd32(&raw, opt + 96 + idx * 8), rd32(&raw, opt + 96 + idx * 8 + 4))
        } else {
            (0, 0)
        }
    };
    let (exp_rva, exp_sz) = dd(0);
    let (rel_rva, rel_sz) = dd(5);
    let (tls_rva, _) = dd(9);

    let mut img = vec![0u8; img_sz];
    let hc = hdr_sz.min(raw.len()).min(img_sz);
    img[..hc].copy_from_slice(&raw[..hc]);

    let mut code_lo = u32::MAX;
    let mut code_hi = 0u32;
    let mut non_exec_ranges: Vec<(usize, usize)> = Vec::new();
    let sec_off = opt + opt_sz;
    for i in 0..nsec {
        let s = sec_off + i * 40;
        if s + 40 > raw.len() {
            break;
        }
        let vsz = rd32(&raw, s + 8) as usize;
        let rva = rd32(&raw, s + 12) as usize;
        let rsz = rd32(&raw, s + 16) as usize;
        let roff = rd32(&raw, s + 20) as usize;
        let ch = rd32(&raw, s + 36);
        let n = rsz
            .min(if vsz == 0 { rsz } else { vsz })
            .min(raw.len().saturating_sub(roff))
            .min(img_sz.saturating_sub(rva));
        if n > 0 {
            img[rva..rva + n].copy_from_slice(&raw[roff..roff + n]);
        }
        let span = vsz.max(rsz).min(img_sz.saturating_sub(rva));
        if (ch & 0x2000_0000) != 0 && span > 0 {
            let lo = target_base.wrapping_add(rva as u32);
            let hi = lo.wrapping_add(span as u32);
            code_lo = code_lo.min(lo);
            code_hi = code_hi.max(hi);
        } else if span > 0 && rva != rel_rva as usize {
            non_exec_ranges.push((rva, rva + span));
        }
    }
    if code_lo >= code_hi {
        return Err(format!("no executable section found in {name}"));
    }

    // Apply type-3 (IMAGE_REL_BASED_HIGHLOW) base relocations when rebasing (e.g. DLLs).
    let delta = target_base.wrapping_sub(linked_base);
    let mut reloc_code_targets: BTreeSet<u32> = BTreeSet::new();
    if rel_rva != 0 && rel_sz >= 8 {
        let mut p = rel_rva as usize;
        let end = (p + rel_sz as usize).min(img.len());
        while p + 8 <= end {
            let page = rd32(&img, p) as usize;
            let bsz = rd32(&img, p + 4) as usize;
            if bsz < 8 || p + bsz > end {
                break;
            }
            let mut k = 8;
            while k + 2 <= bsz {
                let w = rd16(&img, p + k);
                if (w >> 12) == 3 {
                    let rva = page + (w & 0xFFF) as usize;
                    if rva + 4 <= img.len() {
                        let mut val = rd32(&img, rva);
                        if delta != 0 {
                            val = val.wrapping_add(delta);
                            wr32(&mut img, rva, val);
                        }
                        // Pointers inside .rdata/.data relocated to .text are vtable slots / callbacks.
                        if val >= code_lo
                            && val < code_hi
                            && non_exec_ranges.iter().any(|&(lo, hi)| rva >= lo && rva < hi)
                            && looks_like_x86_start(&img, target_base, val, code_lo, code_hi)
                        {
                            reloc_code_targets.insert(val);
                        }
                    }
                }
                k += 2;
            }
            p += bsz;
        }
    }

    let mut seeds: BTreeSet<u32> = BTreeSet::new();
    if entry_rva != 0 {
        let ep = target_base.wrapping_add(entry_rva);
        if ep >= code_lo && ep < code_hi {
            seeds.insert(ep);
        }
    }

    // PE Exports
    if exp_rva != 0 && (exp_rva as usize) + 40 <= img.len() {
        let ed = exp_rva as usize;
        let nfuncs = rd32(&img, ed + 20) as usize;
        let funcs_rva = rd32(&img, ed + 28) as usize;
        for i in 0..nfuncs {
            let off = funcs_rva + i * 4;
            if off + 4 > img.len() {
                break;
            }
            let frva = rd32(&img, off);
            if frva != 0 && !(frva >= exp_rva && frva < exp_rva + exp_sz) {
                let va = target_base.wrapping_add(frva);
                if va >= code_lo && va < code_hi {
                    seeds.insert(va);
                }
            }
        }
    }

    // PE TLS callbacks
    if tls_rva != 0 && (tls_rva as usize) + 16 <= img.len() {
        let cb_va = rd32(&img, tls_rva as usize + 12);
        if cb_va >= target_base {
            let mut off = (cb_va - target_base) as usize;
            while off + 4 <= img.len() {
                let fn_va = rd32(&img, off);
                if fn_va == 0 {
                    break;
                }
                if fn_va >= code_lo && fn_va < code_hi {
                    seeds.insert(fn_va);
                }
                off += 4;
            }
        }
    }

    // Relocated function pointers (vtables, RTTI virtuals, callbacks)
    seeds.extend(reloc_code_targets);

    Ok(MappedModule {
        name,
        base: target_base,
        img,
        code_lo,
        code_hi,
        seeds: seeds.into_iter().collect(),
    })
}

/// Exact `iced-x86` call-graph closure from verified PE seeds (entry, exports, TLS, EH, `.reloc`
/// vtables/callbacks) — discovers only real reachable functions (zero raw-byte `0xE8` false positives).
fn expand_call_graph(pe: &MappedPe32, initial_seeds: &[u32], eh_set: &HashSet<u32>) -> Vec<u32> {
    let mut seen: HashSet<u32> = HashSet::with_capacity(initial_seeds.len() * 2);
    let mut queue: VecDeque<u32> = VecDeque::with_capacity(initial_seeds.len());
    for &va in initial_seeds {
        if pe.contains_code(va) && seen.insert(va) {
            queue.push_back(va);
        }
    }
    let mut result: Vec<u32> = Vec::with_capacity(initial_seeds.len() * 2);
    while let Some(va) = queue.pop_front() {
        let Ok(decoded) = decode_function(pe, va, |v| eh_set.contains(&v)) else {
            continue;
        };
        result.push(va);
        for ins in decoded.instructions.values() {
            match ins.flow_control() {
                FlowControl::Call
                    if matches!(ins.op0_kind(), OpKind::NearBranch32 | OpKind::NearBranch16) =>
                {
                    let dst = ins.near_branch32();
                    if pe.contains_code(dst) && seen.insert(dst) {
                        queue.push_back(dst);
                    }
                }
                FlowControl::UnconditionalBranch
                    if matches!(ins.op0_kind(), OpKind::NearBranch32 | OpKind::NearBranch16) =>
                {
                    let dst = ins.near_branch32();
                    if !decoded.instructions.contains_key(&dst)
                        && pe.contains_code(dst)
                        && seen.insert(dst)
                    {
                        queue.push_back(dst);
                    }
                }
                _ => {}
            }
        }
    }
    result.sort_unstable();
    result
}

fn load_eh_file(path: &Path) -> HashSet<u32> {
    let mut set = HashSet::new();
    if let Ok(text) = std::fs::read_to_string(path) {
        for line in text.lines() {
            let s = line.split('#').next().unwrap_or("").trim();
            if let Some(tok) = s.split_whitespace().next() {
                if let Ok(va) = u32::from_str_radix(tok.trim_start_matches("0x").trim_start_matches("0X"), 16) {
                    set.insert(va);
                }
            }
        }
    }
    set
}

fn find_file_case_insensitive(dir: &Path, name: &str) -> Option<PathBuf> {
    let exact = dir.join(name);
    if exact.is_file() {
        return Some(exact);
    }
    let want = name.to_ascii_lowercase();
    if let Ok(rd) = std::fs::read_dir(dir) {
        for ent in rd.flatten() {
            if let Some(s) = ent.file_name().to_str() {
                if s.to_ascii_lowercase() == want && ent.path().is_file() {
                    return Some(ent.path());
                }
            }
        }
    }
    None
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    if args.len() < 3 {
        eprintln!(
            "Usage: {} <ACR_game_dir_or_ACRSP.exe> <out_dir> [--eh-file <path>] [--jobs N] [--limit N]",
            args[0]
        );
        std::process::exit(2);
    }
    let input = PathBuf::from(&args[1]);
    let out_dir = PathBuf::from(&args[2]);

    let mut eh_file: Option<PathBuf> = None;
    let mut jobs = std::thread::available_parallelism()
        .map(|n| n.get())
        .unwrap_or(4);
    let mut limit: Option<usize> = None;
    let mut i = 3;
    while i < args.len() {
        match args[i].as_str() {
            "--eh-file" if i + 1 < args.len() => {
                eh_file = Some(PathBuf::from(&args[i + 1]));
                i += 2;
            }
            "--jobs" if i + 1 < args.len() => {
                jobs = args[i + 1].parse().unwrap_or(jobs).max(1);
                i += 2;
            }
            "--limit" if i + 1 < args.len() => {
                limit = args[i + 1].parse().ok();
                i += 2;
            }
            other => {
                eprintln!("Unknown argument: {other}");
                std::process::exit(2);
            }
        }
    }

    let (exe_path, bink_path) = if input.is_dir() {
        let exe = find_file_case_insensitive(&input, "ACRSP.exe").unwrap_or_else(|| {
            eprintln!("[acr-aot] ERROR: ACRSP.exe not found in {}", input.display());
            std::process::exit(1);
        });
        let bink = find_file_case_insensitive(&input, "binkw32.dll");
        (exe, bink)
    } else if input.is_file() {
        let bink = input.parent().and_then(|d| find_file_case_insensitive(d, "binkw32.dll"));
        (input, bink)
    } else {
        eprintln!("[acr-aot] ERROR: path does not exist: {}", input.display());
        std::process::exit(1);
    };

    let t0 = Instant::now();
    let eh_set: HashSet<u32> = eh_file.as_deref().map(load_eh_file).unwrap_or_default();

    let mut mods = Vec::new();
    let mut exe_mod = load_pe32_and_discover(&exe_path, "ACRSP.exe", 0x0040_0000).unwrap_or_else(|e| {
        eprintln!("[acr-aot] ERROR: {e}");
        std::process::exit(1);
    });
    // Ensure every EH-wrapped function is included in the seed list.
    {
        let mut s: BTreeSet<u32> = exe_mod.seeds.iter().copied().collect();
        for &va in &eh_set {
            if va >= exe_mod.code_lo && va < exe_mod.code_hi {
                s.insert(va);
            }
        }
        exe_mod.seeds = s.into_iter().collect();
    }
    eprintln!(
        "[acr-aot] mapped {:<12} base=0x{:08x} size=0x{:x} code=0x{:08x}..0x{:08x} seeds={} eh={}",
        exe_mod.name,
        exe_mod.base,
        exe_mod.img.len(),
        exe_mod.code_lo,
        exe_mod.code_hi,
        exe_mod.seeds.len(),
        eh_set.len()
    );
    // Match runtime ac_jit_init(): hash first 4 MiB of the mapped ACRSP.exe image.
    let fp_len = exe_mod.img.len().min(4 * 1024 * 1024);
    let pe_sha16 = hex16(&sha256(&exe_mod.img[..fp_len]));
    let pe_size = exe_mod.img.len() as u64;
    mods.push(exe_mod);

    if let Some(bp) = bink_path {
        match load_pe32_and_discover(&bp, "binkw32.dll", 0x1800_0000) {
            Ok(bm) => {
                eprintln!(
                    "[acr-aot] mapped {:<12} base=0x{:08x} size=0x{:x} code=0x{:08x}..0x{:08x} seeds={}",
                    bm.name, bm.base, bm.img.len(), bm.code_lo, bm.code_hi, bm.seeds.len()
                );
                mods.push(bm);
            }
            Err(e) => eprintln!("[acr-aot] WARN: skipping binkw32.dll ({e})"),
        }
    }

    let mapped_pes: Vec<MappedPe32> = mods
        .iter()
        .map(|m| unsafe { MappedPe32::from_memory(m.base, m.img.as_ptr(), m.img.len()) })
        .collect();

    let mut targets: Vec<(usize, u32)> = Vec::new();
    for (mi, (m, pe)) in mods.iter().zip(mapped_pes.iter()).enumerate() {
        let closed = expand_call_graph(pe, &m.seeds, &eh_set);
        eprintln!(
            "[acr-aot] call-graph closure {:<12}: {} initial seeds -> {} reachable functions",
            m.name,
            m.seeds.len(),
            closed.len()
        );
        for va in closed {
            targets.push((mi, va));
        }
    }
    if let Some(lim) = limit {
        targets.truncate(lim);
    }

    let total = targets.len();
    eprintln!(
        "[acr-aot] ACRSP sha16={pe_sha16} pe_size=0x{pe_size:x} total_targets={total} jobs={jobs}"
    );

    let isa = aarch64_android_isa();
    let next_idx = AtomicUsize::new(0);
    let ok_count = AtomicUsize::new(0);
    let skip_count = AtomicUsize::new(0);
    let results: Mutex<Vec<(u32, u32, CompiledCode)>> = Mutex::new(Vec::with_capacity(total));

    std::thread::scope(|s| {
        for _ in 0..jobs {
            s.spawn(|| {
                let mut local: Vec<(u32, u32, CompiledCode)> = Vec::with_capacity(1024);
                loop {
                    let start = next_idx.fetch_add(128, Ordering::Relaxed);
                    if start >= total {
                        break;
                    }
                    let end = (start + 128).min(total);
                    for &(mi, va) in &targets[start..end] {
                        let pe = &mapped_pes[mi];
                        let Ok(decoded) = decode_function(pe, va, |v| eh_set.contains(&v)) else {
                            skip_count.fetch_add(1, Ordering::Relaxed);
                            continue;
                        };
                        match compile_function_for_isa(&decoded, isa) {
                            Ok(code) => {
                                let flags = if eh_set.contains(&va) { FLAG_EH_BODY } else { 0 };
                                local.push((va, flags, code));
                                let done = ok_count.fetch_add(1, Ordering::Relaxed) + 1;
                                if done % 25_000 == 0 {
                                    eprintln!(
                                        "[acr-aot] progress: {done}/{total} ({:.1}%) in {:.1}s",
                                        (done as f64) * 100.0 / (total as f64),
                                        t0.elapsed().as_secs_f64()
                                    );
                                }
                            }
                            Err(_) => {
                                skip_count.fetch_add(1, Ordering::Relaxed);
                            }
                        }
                    }
                    if local.len() >= 2048 {
                        results.lock().unwrap().append(&mut local);
                    }
                }
                if !local.is_empty() {
                    results.lock().unwrap().append(&mut local);
                }
            });
        }
    });

    let mut compiled = results.into_inner().unwrap();
    compiled.sort_unstable_by_key(|r| (r.0, r.1));
    compiled.dedup_by_key(|r| (r.0, r.1));

    let out_file = out_dir.join(format!("acjit-v{CACHE_VERSION}-aarch64-aot-{pe_sha16}.bin"));
    let bytes = write_aot_bundle(&out_file, pe_size, &compiled).unwrap_or_else(|e| {
        eprintln!("[acr-aot] ERROR writing {}: {e}", out_file.display());
        std::process::exit(1);
    });

    eprintln!(
        "[acr-aot] DONE: compiled={} skipped={} (Lazy-JIT fallback) size={:.2} MiB time={:.1}s -> {}",
        compiled.len(),
        skip_count.load(Ordering::Relaxed),
        (bytes as f64) / (1024.0 * 1024.0),
        t0.elapsed().as_secs_f64(),
        out_file.display()
    );
}
