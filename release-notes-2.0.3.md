# VitAdhoc 2.0.3: Pokémon Monomyth & GBA Hardware Accuracy, SNES/Sega Audio & PAL 50 Hz, WonderSwan Speedup, Fast `uma0:` Cache, and Cover Fixes

**VitAdhoc 2.0.3** is a major accuracy, performance, and reliability update addressing community reports on *Pokémon Monomyth* and other `agb-emu-test`-gated GBA ROM hacks, SNES / Mega Drive / Sega CD audio glitches and PAL 50 Hz stalls, WonderSwan rewind/CPU overhead, slow repeat startups on `uma0:`, and cover art downloads.

All changes were verified on a physical PS Vita (496–498 MHz, fresh default settings), plus full ASan/UBSan, x86, ARMv7 (`armhf`), PlayerKit, SNES/MD twin, WonderSwan, cover fetcher, and release package test suites.

## What's Fixed

### GBA Hardware Accuracy & *Pokémon Monomyth* 60 FPS (`eboot.bin`, `gpsp/`)

- **ARM7TDMI 3-stage pipeline prefetch (`smc_write_flush`):** Self-modifying ARM RAM stores now check SMC tags before overwriting RAM and execute already-prefetched pure-ALU pipeline instructions (`next_pc` / `next_pc + 4` followed by an unconditional `BX`) before re-translating, passing `agb-emu-test` `#38: Inst Prefetch` with zero game-specific hacks.
- **Exact sub-slice live timer prescaler readback (`REG_IO_CYC`):** Added live cycle snapshots for `TM0D..TM3D` reads/writes with +1 cycle startup timing, `active_period` upper-bound clamping (preserving mid-run reload writes), counter latching on timer stop, ceiling-division prescaler readback, exact ARM7TDMI IWRAM branch (`+2`) and load/store cycle sync, and full multi-overflow catch-up across prescale and cascaded timers (`TM0..TM3`), passing `agb-emu-test` `#16: Timer Prescaler`.
- **Additional GBA hardware accuracy:** Added 8-bit OAM and OBJ VRAM write ignore, `IMC` (`0x04000800`) register persistence, `SOUNDCNT_X` master-disable channel clearing, and multi-block save signature scanning for 32 MiB ROM hacks.
- **Unmodified *Pokémon Monomyth v1.2*:** Boots past the emulator compatibility check straight into gameplay on a real PS Vita at **locked 59.94 fps** (`4.42 ms` avg frame time, `L0/5` max quality with xBRZ + wide view + rewind, `0` audio underruns/trims, `flash128` save working).

### SNES, Mega Drive & Sega CD Audio and Frame Pacing (`snes.bin`, `md.bin`, `playerkit`)

- **Audio pacer stability (`audio_pace.cpp`):** Added `slow_` fill hysteresis (`1.10x` / `1.35x`), `SpeedMeter` settling, and raised initial priming (`prime_ms`), eliminating the 18.6% pitch collapse and audio trims on heavy SNES SA-1 titles (*Kirby's Dream Land 3* holds steady `base=1.0000`, `trim=0`).
- **Mega Drive PAL 50 Hz & heavy NTSC (`md.bin`):** Synchronized `PalSmooth` against `hd_quiesce()` and separated PAL `LookSecond` emu vs. draw budgets so PAL 50 Hz titles (*Addams Family Values*) run at **locked 59.5–60.0 fps** (`0`s `pace=half`, `max 6.86 ms/pic`, `0` underruns) instead of dropping to 40 fps, and cut heavy NTSC scaling latency 3.6× (*Adventures of Batman & Robin*: `26.94 -> 7.50 ms/pic`).
- **Sega CD & platform reliability:** Fixed Sega CD disc/sub-channel read handling (`cdio.c`), restored Core 3 draw watchdog monitoring in `snes.bin` and `md.bin`, and 8-byte aligned the Cortex-A9 clock probe (`.balign 8`) across all three binaries so every player reports true ~496 MHz consistently.

### WonderSwan Rewind & CPU Overhead (`eboot.bin`, `wswan/`)

- Cut WonderSwan rewind capture time by **3.75×** (`6.42 -> 1.71 ms` avg, `7.47 -> 2.17 ms` peak) and reduced main CPU load by **28%** (`emu=0.61 -> 0.44`) on heavy mono scenes, holding locked **60 fps** with `late=0`, `repeated=0`, `dropped=0`, and `0` audio underruns.
- Fixed Settings to display WonderSwan's actual `Quick response: Off` default (`app_quick_default()`).

### Fast Repeat Startup on `uma0:` & Scan Cancellation (`eboot.bin`)

- Added an atomic persistent ROM metadata cache (`ux0:data/GBAdhoc/cache/rommeta_v1.bin`) with real Vita `sce_st_mtime` raw UTC invalidation (`pc_io_dread_raw()`) and stale-entry pruning (`ROMMETA_FLAG_SEEN`), achieving 100% cache hit rates on warm boots and avoiding redundant header/archive reads on slow `uma0:` storage (GitHub `#17`).
- Masked both `CIRCLE` and `CROSS` on scan cancellation for face-swapped / Japanese Vitas and prevented clearing the ROM list when cancelling early.

### Box Art Cover Downloads (`eboot.bin`, `artfetch.c`, `np_https.cpp`)

- Improved `raw.githubusercontent.com` cover fetch reliability and TLS/HTTP error handling, capped consecutive failed responses before poisoning the miss cache, and skipped redundant CRC/alt lookups when a fetch has already failed cleanly (GitHub `#18`).

### Upstream Core & Library Backports

- Backported `GBAdhoc` `78feb7b38b` (SHA-1 `pad[128]` stack overflow fix).
- Backported `rcheevos` fixes: `d3c55b974a` (ARM float-to-uint32 conversion), `094616b0eb` (`rc_api_destroy_request` leak), and `runtime_progress.c` bounds checks.

## Real PS Vita Hardware Verification

Measured on a physical PS Vita (496–498 MHz, 4-core Auto, fresh default settings):

| Area | Before (2.0.2) | After (2.0.3) |
| --- | --- | --- |
| GBA *Pokémon Monomyth v1.2* (unmodified 32 MiB) | Blocked on boot (`YOUR EMULATOR IS INCOMPATIBLE!`) | **Locked 59.94 fps** (`4.42 ms` avg frame, `L0/5` max quality, **0 underruns**, `flash128` save) |
| Mega Drive PAL 50 Hz (*Addams Family Values*) | `40.3 fps` drop, `pace=half`, `13.95 ms/pic` | **Locked 59.5–60.0 fps** (`avg 59.9`, `0`s `pace=half`, `6.86 ms/pic`, **0 underruns**) |
| Mega Drive Heavy NTSC (*Adventures of Batman & Robin*) | `26.94 ms/pic`, `waits=35`, `avg 50.0 fps` | **`7.50 ms/pic` (3.6× faster)**, `waits=18`, locked `59.9–60.0 fps`, **0 underruns** |
| SNES SA-1 (*Kirby's Dream Land 3*) | `-18.6%` pitch drop (`base=0.8094`), `trim=1` | **`trim=0`**, steady `base=1.0000`, `496 MHz` aligned clock probe |
| WonderSwan heavy mono stress | `capture_us` `6.42 ms` avg / `7.47 ms` peak, `emu=0.61`, `late=5` | **`1.71 ms` avg / `2.17 ms` peak (3.75× faster)**, **`emu=0.44` (-28%)**, **`late=0`**, locked **60 fps** |
| Library scan (`rommeta_v1.bin` warm boot) | Re-reads archive/ROM headers every cold boot | **100% warm cache hits** (`hits=5 misses=0`, `4169 -> 2844 ms` on `ux0:`) |

## Install or Upgrade

- **Upgrading from 2.0.2, 2.0.1, 2.0, or 1.x:** Close VitAdhoc and install `VitAdhoc.vpk` directly over your existing bubble (`GBAD00001`) using VitaShell or the [CBOC Vita Installer](https://github.com/CBOC-Vita-Lab/vita-installer/releases/latest). Do not uninstall first. Saves, save states, covers, and settings remain intact.
- **Online compatibility:** Online Play room codes are compatible with 2.0, 2.0.1, 2.0.2, and 2.0.3.

### Release Assets

- **`VitAdhoc.vpk`** - Ready-to-install PS Vita package (`TITLE_ID: GBAD00001`, `APP_VER: 02.03`, BIOS-free and ROM-free).
- **`VitAdhoc-install.zip`** - Full bundle containing `VitAdhoc.vpk`, source code, documentation, and checksum verification scripts.
- **`cboc-release.json`** - Manifest for the CBOC Vita Installer (supports in-place upgrade from 1.0, 1.1, 1.2, 1.3, 1.3.1, 2.0, 2.0.1, and 2.0.2).
- **`SHA256SUMS`** - Complete SHA-256 manifest for every tracked file in the release bundle.

SHA-256 `VitAdhoc.vpk`:
`d2ae5269d4ac5d606906e7e6c4a31242ac07a5402798926f596397d8d2b28074`
