# VitAdhoc 2.0.4: Locked 60 FPS GBA Battles, Faster Parallel xBRZ, and App-Wide ARMv7 NEON Memops

**VitAdhoc 2.0.4** is a targeted performance update verified on a physical PS Vita in both 4-core and stock 3-core modes. It eliminates busy-battle frame drops in heavy GBA Pokémon ROM hacks (cutting Core 0 CPU time by 45–55%), accelerates parallel xBRZ upscaling across GBA/GB/GBC/NES/WonderSwan while saving 2.2 MiB of RAM, and rolls out shared ARMv7 NEON `memcpy`/`memmove`/`memset` plus dead-code/unwind-table stripping across all three Vita binaries (`eboot.bin`, `snes.bin`, and `md.bin`).

All changes were verified on a physical PS Vita (494–498 MHz, fresh default settings, 4-core Auto and stock 3-core `core4=0`), plus x86, ARMv7 (`armhf` + `GPSP_SMC_VERIFY=1`), `qemu-arm` NEON memops, PlayerKit, SNES/MD checks, and release package test suites.

## What's Improved

### Locked 60 FPS GBA Battles & Dynarec Speedup (`eboot.bin`, `gpsp/`)

- **16×–18.8× fewer audio-driver SMC traps (`scan_block`):** RAM block compilation now stops at conditional backward branches, preventing Nintendo's `m4a`/`mp2k` `SoundMainRAM` self-patching loop from scanning past its branch into the mixing loop and re-tagging it on every store (`~58,500 -> 3,105` SMC traps per 600 frames) with **100% bit-identical audio**.
- **RAM-only indirect dispatch invalidation (`adc_clear_ram()`):** RAM/SMC flushes now clear only RAM dispatch cache slots instead of wiping cached ROM `bx lr`/`pop {pc}` targets.
- **ARMv7 hot-path & audio ring polish:** Scheduled Cortex-A9 RAM store stubs (`arm_stub.S`) to hide load-use stalls, deferred I/O `REG_PC` lookup onto the I/O write epilogue, narrowed the `Rn == 15` IWRAM load cycle-sync skip strictly to immediate literal loads, and replaced audio ring modulo divisions with power-of-2 bitmasks (`gpsp/sound.c`).
- **Real PS Vita impact:** Heavy *Pokémon Unbound* battles drop from `8.65 ms` avg / `13.99 ms` peak CPU (`pace=half` at 30 fps) to **`4.70 ms` avg / `6.24 ms` peak (-45.7% avg / -55.4% peak)**, holding **locked 59.94 fps (`skipped=0`)** at **`L0/5` max quality (`3x xBRZ`)** in both 4-core and stock 3-core modes (`down=0`, `0` audio underruns).

### Faster Parallel xBRZ & GPU Texture Uploads (`eboot.bin`)

- **Zero uncached GPU CDRAM read-modify-write (`xbrz.cpp`):** Parallel xBRZ now blends each output tile in an `alignas(16)` L1-cached stack buffer and flushes write-only via NEON `CopyBlockN<N>` (verified 100% bit-exact vs baseline on x86 and ARMv7 NEON).
- **4-wide NEON 0-LUT YCbCr distance (`xbrz_dist = 2`, new Vita default):** Replaces the 2.2 MiB color-distance lookup table with 4-wide NEON integer YCbCr math — saving **2.2 MiB RAM**, cutting cold xBRZ `blt` spikes by **45%** (`193.1 -> 106.7 ms`), cutting `prep_us` by **20%** (`759 -> 606 µs`), and eliminating initial audio underruns across GBA, GB/GBC, NES, and WonderSwan (still overrideable via `vita.ini xbrz_dist = 0|1|2`).
- **Smoother bursts & clock preservation:** Extended the `fade_drop` burst safeguard to `3x xBRZ` on sustained hot frames, added a single-`memcpy` contiguous texture upload fast path (`vb_tex_update()`), and guarded `scePowerSetArmClockFrequency(444)` so PSVshellPlus 500 MHz profiles are never downgraded on boot.

### App-Wide ARMv7 NEON Memops & Binary Polish (`eboot.bin`, `snes.bin`, `md.bin`)

- **Shared MIT NEON `memcpy`/`memmove`/`memset` (`playerkit/vita/pk_neon_memops.c`):** Linked into `eboot.bin`, `snes.bin`, and `md.bin` via `--wrap`, replacing newlib's scalar word loops globally across libvita2d, playerkit, widekit, and all emulator cores while preserving ARM RTABI §5.3.4 integer-only `__aeabi_mem*` semantics.
- **Leaner codegen across all three programs:** Enabled `-fno-unwind-tables`, `-fno-asynchronous-unwind-tables`, `-fno-threadsafe-statics`, `-ffunction-sections`, `-fdata-sections`, and `-Wl,--gc-sections` (with explicit `-Wl,-u` guards for `sceUserMainThreadStackSize`, `_newlib_heap_size_user`, `gpsp_pixfmt_agreed`, and `elfpad` padding).

## Real PS Vita Hardware Verification

Measured on a physical PS Vita (494–498 MHz, fresh default settings, `L0/5` `3x xBRZ` + Wide View + Rewind):

| Area | Before (2.0.3) | After (2.0.4) |
| --- | --- | --- |
| GBA *Pokémon Unbound* Battle (4-core steady) | `pace=half` (30 fps 18 s), `cpu 8.65 / 13.99 ms`, `~58,500` SMC traps/600f | **Locked 59.94 fps (`skipped=0`)**, **`cpu 4.70 / 6.24 ms` (-45.7% / -55.4%)**, **`3,105` SMC traps (18.8× fewer)** |
| GBA *Pokémon Unbound* Live Attacks (4-core `L0/5`) | Battle frame dips / step-downs | **Locked 59.94 fps**, `L0/5` held **20/20 s (`down=0`)**, `xBRZ 0.52 ms` avg, `late=0/0/0`, **0 underruns** |
| GBA *Pokémon Unbound* Live Attacks (stock 3-core `core4=0`) | Stepped **`L0 -> L5` (`down=4`)** | **Locked 59.94 fps**, `L0/5` held **20/20 s (`down=0`)**, `xBRZ 0.62 ms` avg, `late=0/0/0`, **0 underruns** |
| GBA *Pokémon Monomyth v1.2* (4-core & stock 3-core) | `59.94 fps`, `filt` peak `0.97` | **Locked 59.93 fps**, `L0/5` held **20/20 s (`down=0`)**, **`filt` peak `0.69` (-28.9%)**, **0 underruns** |
| Parallel xBRZ (`xbrz_dist=2` NEON vs `0` LUT) | Cold `blt` `193.1 ms`, `prep_us 759 µs`, `under=1`, 2.2 MiB RAM | **Cold `blt` `106.7 ms` (-45%)**, **`prep_us 606 µs` (-20%)**, **`under=0`**, **-2.2 MiB RAM** |

## Install or Upgrade

- **Upgrading from 2.0.3, 2.0.2, 2.0.1, 2.0, or 1.x:** Close VitAdhoc and install `VitAdhoc.vpk` directly over your existing bubble (`GBAD00001`) using VitaShell or the [CBOC Vita Installer](https://github.com/CBOC-Vita-Lab/vita-installer/releases/latest). Do not uninstall first. Saves, save states, covers, and settings remain intact.
- **Online compatibility:** Online Play room codes are compatible with 2.0, 2.0.1, 2.0.2, 2.0.3, and 2.0.4.

### Release Assets

- **`VitAdhoc.vpk`** - Ready-to-install PS Vita package (`TITLE_ID: GBAD00001`, `APP_VER: 02.04`, BIOS-free and ROM-free).
- **`VitAdhoc-install.zip`** - Full bundle containing `VitAdhoc.vpk`, source code, documentation, and checksum verification scripts.
- **`cboc-release.json`** - Manifest for the CBOC Vita Installer (supports in-place upgrade from 1.0, 1.1, 1.2, 1.3, 1.3.1, 2.0, 2.0.1, 2.0.2, and 2.0.3).
- **`SHA256SUMS`** - Complete SHA-256 manifest for every tracked file in the release bundle.

SHA-256 `VitAdhoc.vpk`:
`e1c33161aae7ca25ebead1ab3f6c08f1a6e24d390f1eaf2a07b8ceadc10d0806`
