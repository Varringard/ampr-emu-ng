# ampr-emu-ng (PS5 14.10 Fork)

> **Русская инструкция:** [README.ru.md](README.ru.md)
>
> **Fork notice:** This is a fork of [quer3q/ampr-emu-ng](https://github.com/quer3q/ampr-emu-ng) adapted for **PS5 firmware 14.10** where `sceKernelMprotect` denies inline patching of `libkernel` text and `.bss` RX (`0x8002000d EACCES`) with current `AniketosHEN` + `kstuff-ng-14.10`.

Software emulator of the PS5 AMPR file APIs: a fakelib `libSceAmpr.sprx`
for games run from dumps, whether a .pkg mounted by
[kraken-mount](https://github.com/quer3q/kraken-mount), zstd or LZ4 packs,
or plain files.

It is a Rust rewrite of [drakmor/ampr_emu](https://github.com/drakmor/ampr_emu).

## What changed for PS5 14.10

1. **Non-fatal hook fallback (`crates/ampr-sys/src/rt/hook.rs`)** — when `sceKernelMprotect` returns `0x8002000d (EACCES)`, `libSceAmpr.sprx` populates the original `libkernel` function slots and returns `0` instead of aborting `module_start` with `0xa0020104 (PRX_PROCESS_STARTUP_FAILURE)`.
2. **All 17 APR exports (`exports.rs`, `tools/generate_payload_exports.py`)** — `libSceAmpr.sprx` directly exports all 16 `sceKernelApr*` functions plus `sceKernelWaitCommandBufferCompletion` (`exports=154`).
3. **Import redirect script (`tools/patch_eboot_apr.py`)** — redirects a game's `sceKernelApr*` imports in `eboot.bin` from `libkernel` to `libSceAmpr`, bypassing `mprotect` and inline `libkernel` hooks completely (6 bytes for Castlevania `PPSA35399`).
4. **Automatic background daemon (`autopatch/ampr-autopatch.elf`)** — optional PS5 payload for autostart that periodically scans game folders **and `.exfat` images** and prepares unpacked `AMPRIDX3` dumps automatically (temporarily mounts `.exfat` RW via LVD + `exfatfs`, updates `fakelib/libSceAmpr.sprx`, patches `sceKernelApr*` imports in `eboot.bin`, fixes `Il2cppUserAssemblies.prx` case mismatch, keeps backups, unmounts cleanly, and shows PS5 notifications).

## Automatic installation (`ampr-autopatch.elf`, recommended)

Download `ampr-autopatch.elf` and `libSceAmpr.sprx` from [Releases](https://github.com/Varringard/ampr-emu-ng/releases).

1. Copy `libSceAmpr.sprx` to `/data/ampr-autopatch/libSceAmpr.sprx` on the PS5.
2. Copy `ampr-autopatch.elf` to `/data/AniketosHEN/payloads/ampr-autopatch.elf`.
3. Create `/data/AniketosHEN/payloads/ampr-autopatch.elf.auto_start` containing `1` (so AniketosHEN starts it automatically on boot).
4. Launch `ampr-autopatch.elf` once (or reboot the PS5).

The daemon scans `/data/homebrew`, `/data/etaHEN/games`, `/mnt/usb0/homebrew`, `/mnt/usb1/homebrew`, `/mnt/ext0/homebrew`, and `/mnt/ext1/homebrew` every 15 seconds (skipping packed `.pak`/zstd/lz4 dumps, files with `.part`/`.resume` markers, files modified recently, and `.exfat` images currently mounted by ShadowMount+ or `ps5upload`). Processed `.exfat` images are cached in `/data/ampr-autopatch/seen_exfat.txt` so they are never remounted unnecessarily. Backups are saved as `eboot.bin.orig` and `libSceAmpr.sprx.orig` (outside `fakelib/`), and logs are written to `/data/ampr-autopatch/autopatch.log`.

## Manual installation (per game)

Download `libSceAmpr.sprx` and `patch_eboot_apr.py` from [Releases](https://github.com/Varringard/ampr-emu-ng/releases).

1. **Replace `fakelib/libSceAmpr.sprx` in the game folder on PS5:**
   - Back up the existing `<game>/fakelib/libSceAmpr.sprx` (outside `fakelib/`, e.g. as `<game>/libSceAmpr.sprx.orig`).
   - Copy the downloaded `libSceAmpr.sprx` to `<game>/fakelib/libSceAmpr.sprx`.
2. **Patch `<game>/eboot.bin` on your PC:**
   ```sh
   python3 patch_eboot_apr.py /path/to/eboot.bin
   ```
   - The script automatically detects the game's `libSceAmpr` import suffix, saves `eboot.bin.orig`, and redirects all `sceKernelApr*` imports.
   - Upload the patched `eboot.bin` back to `<game>/eboot.bin` on the PS5.
   - (Use `--dry-run` to preview changes first.)
3. **Launch the game normally** through ShadowMount+ / home screen.

### Tested game notes

- **Castlevania: Belmont's Curse (`PPSA35399`, DUPLEX dump):**
  - Verified running on PS5 14.10 (`AniketosHEN` + `kstuff-ng-14.10` + `ShadowMount+`) with zero `mprotect` / kernel patches.
  - Also requires copying `<game>/Media/Modules/Il2cppUserAssemblies.prx` to `<game>/Media/Modules/Il2CppUserAssemblies.prx` (uppercase `C`), because `eboot.bin` loads `Il2CppUserAssemblies.prx` by exact case on case-sensitive PS5 `nullfs`.

### Current limitations

- Works out of the box with this method for **unpacked (`AMPRIDX3`) dumps** that only need `sceKernelApr*` redirected.
- **Packed dumps** (`.pak` / zstd / lz4) also rely on `open`/`stat`/`fstat`/`lseek`/`close` hooks in `libkernel`; those still require either redirecting those imports too or an `AniketosHEN`/`kstuff` update allowing userland `sceKernelMprotect` on `libkernel` and `.bss` RX.
- On firmware where inline `libkernel` hooking works normally, use upstream [quer3q/ampr-emu-ng](https://github.com/quer3q/ampr-emu-ng).

## Build

Requires Rust (`rust-src`) and `ps5-payload-sdk` v0.50 (for 14.10) or Docker (`./ps5/build-docker.sh`):

```sh
PS5_PAYLOAD_SDK=/path/to/ps5-payload-sdk AMPR_MEM_REPORT=0 make -j$(nproc)
```

Output: `out/release/libSceAmpr.sprx`.

To build the autostart daemon:

```sh
make -C autopatch PS5_PAYLOAD_SDK=/path/to/ps5-payload-sdk
```

Output: `autopatch/ampr-autopatch.elf`.

## Thanks

- [quer3q/ampr-emu-ng](https://github.com/quer3q/ampr-emu-ng) — upstream Rust AMPR emulator.
- [drakmor/ampr_emu](https://github.com/drakmor/ampr_emu) — original C++ AMPR emulator.
- [ps5-payload-sdk](https://github.com/ps5-payload-dev/sdk) — PS5 toolchain and libraries.
- [AnyPS5](https://github.com/boykopovar/AnyPS5) — libSceAmpr implementation and libc export notes.

## License

GPL-3.0-or-later, the same as upstream (`LICENSE`).
