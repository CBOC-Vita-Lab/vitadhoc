# Source Record

| Item | Value |
| --- | --- |
| Version | 2.0.4 |
| Package | `VitAdhoc.vpk`, SHA-256 `e1c33161aae7ca25ebead1ab3f6c08f1a6e24d390f1eaf2a07b8ceadc10d0806` |
| Runtime (`eboot.bin`) | SHA-256 `d4368ee6af55939927401ae2903d4089b01f453b619fb33a33f5a8813aea705e` |
| SNES player (`snes.bin`) | SHA-256 `233c07ab43f66036ad9d22560e8e09373b8c7ed8941885de3db9bc670d17dee9` |
| Sega player (`md.bin`) | SHA-256 `66307ef22f12d33fe1ffebfdd5df547b6a99a3acf3a6e492d977bcc8522ff217` |
| Title ID | `GBAD00001` (existing data layout: `ux0:data/GBAdhoc/`) |
| Source | The `v2.0.4` tag |
| Build command | `make -C gpsp/vita -j2 vpk BIOS= VITASDK=/opt/vitasdk GIT_VERSION=2.0.4` (also builds `snes/vita` and `md/vita`, single job; it also needs `MBEDTLS=<prefix>`, see Version 2.0 below) |
| Toolchain | VitaSDK `0.20260926.321` ([Building](BUILDING.md) has the pins) |

`GIT_VERSION` supplies the version label written in the app log.

The VPK's 66 entries include the main runtime (`eboot.bin`), the SNES player (`snes.bin`), the Sega player (`md.bin`), original app
artwork, fonts, 8 interface language catalogues, databases and readable license/attribution notices. `snes.bin` is a
separate program built only from `snes/` (Snes9x 1.63 and our MIT frontend), and `md.bin` is a separate program built only from `md/` (Genesis Plus GX and our MIT frontend);
neither contains code from `gpsp/`, and their licences travel as
`licenses/Snes9x-LICENSE.txt` and `licenses/GenesisPlusGX-LICENSE.txt`. Package checks verify all three program hashes,
the title ID (`GBAD00001`), `APP_VER` (`02.04`), safe archive paths and matching notices. No commercial game,
save file or proprietary BIOS is included; the open-source GBA BIOS is built in.
The install ZIP includes the same VPK and the corresponding source.

## Version 2.0

Version 2.0 adds Online play. It is built as above with one more input, an Mbed
TLS 3.6.8 prefix built from the pinned source by `tools/online/build-mbedtls.py`
(commit `82e69999f91126589a28b70dd75b69fbcabe2711`, tag `mbedtls-3.6.8`, unpatched; `gpsp/vita/deps/lock.json`):

`python3 tools/online/build-mbedtls.py --target vita --work <dir>`, then
`make -C gpsp/vita -j2 vpk BIOS= VITASDK=/opt/vitasdk MBEDTLS=<dir>/mbedtls/vita GIT_VERSION=2.0.4`

The VPK gains the Mbed TLS notice (`licenses/MbedTLS-LICENSE.txt`); the hashes in
the table above are filled in at release by `tools/pin-release.py`. The room
service source is in `online/service/` (source package only, not the VPK).

### Taken from GBAdhoc 5.0.0-beta.6

GBAdhoc (public repository ShoshinFauteux/GBAdhoc, GPL-2.0-or-later; the author
gave the permission under which this program is GPL) 5.0.0-beta.6, by commit and
adapted to this tree, not copied: `4d94b62` (Top Gun - Combat Zones has no backup
chip), `8db021f` (direct boot starts on scanline 126), `6eb61d6` (STM with R15,
interpreter hunk only), `abcd4ed` (the open BIOS sound driver,
`gpsp/bios/source/sound_driver.c`, relocated to 0x2880) and `8c7a93c` (a serial
port with no cable reads as unplugged). See [Technical notes](TECHNICAL.md).

## Automated Evidence

The 1.3 candidate passed the full gate on the x86 host build of the app:

| Suite | Result |
| --- | --- |
| Whole-app tests (`app_tests.py`) | 2,053 checks, 0 failed |
| Rewind (`rewind_tests.py`) | 373 checks, 0 failed |
| Two players on one console (`local_tests.py`) | 471 checks, 0 failed |
| Link between consoles (`link_tests.py --hz 20`, lossy network included) | 649 checks, 0 failed |
| Audio regressions | 8 passed, 0 failed |
| SNES self tests (`snes/twin/selftest.sh`) | all passed |
| Release package (`gpsp/vita/tests`) | 5 tests passed |

The SNES threads were checked bit for bit against a single-threaded run
(frame hashes and audio) on 289 test programs and 15 commercial games the
tester owns (`snes/twin/mt_compare.py`); the games are not included.
[Building](BUILDING.md) lists runnable test commands.

## Hardware Evidence

The [performance report](PERFORMANCE.md) records the physical-Vita samples,
exact settings, counter definitions and display captures, alongside the
runtime readback and preservation checks.

[Known Issues](../KNOWN-ISSUES.md) tracks remaining hardware checks.
[Licensing Status](../LICENSING.md) records the maintainer's permission and
component terms and provenance.
