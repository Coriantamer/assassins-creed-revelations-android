# Project: assassins-creed-revelations-android

Static recompilation & clean-room Lazy JIT port of **Assassin's Creed: Revelations** (PC Steam,
AppID 201870) for Android arm64.
x86 `ACRSP.exe` (unencrypted PE32 with `.reloc`, no SteamStub `.bind`) + `binkw32.dll` → Rust
`iced-x86` + Cranelift ARM64 Lazy JIT (`acjit-v5`, clean-room APK with zero game code/assets) or
AOT C (`pcrecomp lift32`), with an own Win32 runtime, offline Ubisoft Uplay (`upc_r1_loader.dll`)
and Orbit (`ubiorbitapi_r2_loader.dll`) clients, Direct3D 9 → DXVK-Native 1.9.2b → Vulkan (with
`SCALED` vertex-format emulation for Adreno 7xx+ stock drivers), and DirectSound 8 → AAudio.
No Wine, no Box64, no emulator.

## Source and legal boundary
- Supported build: PC Steam (`port/ref-hashes.sha256`). Keep your own game copy outside git
  (`ref/` is gitignored).
- Never commit or publish game files, unpacked EXEs, generated C (`gen/`), `work/`, `out/`, `.so`
  or APKs. The repo holds only own code, tools, patches, and address-only metadata.
- Run `python3 tools/audit_clean_tree.py` before committing, and `sh tools/run_runtime_tests.sh`
  (Linux host tests for `runtime/`) after changing `runtime/`.

## Layout
- `jit/` clean-room Rust `iced-x86` + Cranelift ARM64/x86-64 Lazy JIT (`acjit-v5`, persistent
  ASLR-safe cache, Cheat Engine `.CT` table loader).
- `runtime/` portable Win32 runtime:
  - `runtime/src/acr_orbit.c`: offline `ubiorbitapi_r2_loader.dll` C++ `__thiscall` implementation
    (`OrbitClient`, `SavegameInfo`, `SavegameReader`, `SavegameWriter`, local saves in
    `<user_dir>/Saves/<prod>/`).
  - `runtime/src/acb_uplay.c`: offline `upc_r1_loader.dll` client (`UPLAY_Start/Update/Quit`,
    `UPLAY_PRODUCT_GetProductList`, `UPLAY_GetOverlappedOperationResult`, `UPLAY_GetLastError`,
    `UPLAY_ACH_Write`).
  - `runtime/src/acb_win32.c`: extra kernel32/advapi32 virtual registry (`HKLM/HKCU\SOFTWARE\Ubisoft\Assassin's Creed Revelations`),
    shell32/version/dbghelp/oleaut32 shims, IOCP, Toolhelp32.
  - `runtime/src/ac_*.c`: D3DX9 (`d3dx9_43.dll` incl. `D3DXCheckTextureRequirements`), DirectSound 8,
    Bink glue (`binkw32.dll` at `0x18000000`).
  - `runtime/src/eh.c` + `runtime/src/eh_table.inc`: Revelations C++ EH table (`47/48` try-block
    functions, `.text`/`.rdata` bounds `0x00401000..0x0275F000`).
- `gfx/d3d9/` guest COM bridge + `d3d9_glue.cpp` (vtable thunks).
- `gfx/dxvk9/` DXVK 1.9.2b D3D9-only build + Android WSI + `SCALED` vertex-format emulation.
- `host/` Linux x86-64 debug host (Xvfb + lavapipe), `android/` app (package `ch.plum.acrrecomp`,
  localized EN/DE/FR/IT/ES, `ACRevelations.ini` sync, resolution/graphics/driver/FPS controls).

## Build
- Clean-room Lazy JIT APK (zero game files needed): `./build.sh --lazy` (runs `tools/build_lazy_all.sh`)
  → `out/AssassinsCreedRevelations-Android-<ver>-lazy.apk` + `out/SHA256SUMS.txt`.
- Host Lazy JIT debug build:
  `cmake -S host -B work/build-host-lazy -G Ninja -DAC_LAZY_JIT=ON -DAC_JIT_LIB=/w/work/jit-target/release/libacjit.a && ninja -C work/build-host-lazy achost`
- Full AArch64 cross-codegen sweep:
  `AC_SWEEP_EXE=/game/ACRSP.exe AC_SWEEP_BINK=/game/binkw32.dll AC_SWEEP_VAS=/w/work/lazy_sweep_vas.txt cargo test --release --lib sweep_aarch64_from_env -- --ignored --nocapture`

## Vulkan Driver Policy & Hardware Verification
- Bundled Mesa Turnip is auto-selected **only on Adreno 6xx**; Adreno 7xx/8xx and Mali use the
  system Vulkan driver (`AC_VK_DRIVER=system|turnip|auto`).
- **Device-verified baselines (`v0.1.2-lazy`, 100% artifact-free on both devices)**:
  - **Samsung Galaxy Tab S8 Ultra (`SM-X900`, Snapdragon 8 Gen 1, Adreno 730, Android 16, system Qualcomm Vulkan driver)**: 100% artifact-free UI & 3D; `59.3–61.7 fps` Title/Menus, `46.2–49.1 fps` White Room, `40.8–43.5 fps` steady-state 3D Animus Island at `720p High` (`TM_MAX_FPS=60`), locked `30.0–30.1 fps` at default 30-fps cap, cold-restart Orbit savegame reload verified.
  - **Alldocube iPlay 60 mini Turbo (Snapdragon 6 Gen 1, Adreno 710, Android 14, system Qualcomm Vulkan driver)**: 100% artifact-free UI & 3D (fixed Adreno 710 `512.615.84` GMEM `LOAD_OP_LOAD` 256-px tile corruption via `D3D9DeviceEx::SetDepthStencilSurface` backbuffer no-op keep-DS in `gfx/dxvk9/prepare.py`); playable 3D Animus Island (`19.0–27.6 fps` at `720p High`, `25.7–30.9 fps` steady-state at `720p Low`), Bink intros (`41.5–43.5 fps` + AAudio), offline Orbit save/reload across cold restarts, touch controls & Pause menu verified. Forcing Turnip on Adreno 710 runs at half speed and hangs during intro playback.
