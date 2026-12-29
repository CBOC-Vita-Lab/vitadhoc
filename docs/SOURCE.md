# Source Record

| Item | Value |
| --- | --- |
| Version | 2.0.5 |
| Package | `VitAdhoc.vpk`, SHA-256 `8ea8ce99dde71d7c573eb2833ee7cb1de95f6116418aa1659d4223b29a7289f3` |
| Runtime (`eboot.bin`) | SHA-256 `25fe7c15898d273eca80e53634123990401eb33544e2a4ca738089427f133f94` |
| SNES player (`snes.bin`) | SHA-256 `fec50a18ebcdcaeb27f2829e10aa5bbe2a854d1854f91d851895a7b2930481c1` |
| Sega player (`md.bin`) | SHA-256 `16e4a52ce53221f0ee9781f609f44857fd3bf5a170687f6a560a3e90b24e1065` |
| Title ID | `GBAD00001` (existing data layout: `ux0:data/GBAdhoc/`) |
| Source | The `v2.0.5` tag |
| Build command | `make -C gpsp/vita -j2 vpk BIOS= VITASDK=/opt/vitasdk GIT_VERSION=2.0.5` (also builds `snes/vita` and `md/vita`, single job; it also needs `MBEDTLS=<prefix>`, see Version 2.0 below) |
| Toolchain | VitaSDK `0.20260926.321` ([Building](BUILDING.md) has the pins) |

`GIT_VERSION` supplies the version label written in the app log.

The VPK's 66 entries include the main runtime (`eboot.bin`), the SNES player (`snes.bin`), the Sega player (`md.bin`), original app
artwork, fonts, 8 interface language catalogues, databases and readable license/attribution notices. `snes.bin` is a
separate program built only from `snes/` (Snes9x 1.63 and our MIT frontend), and `md.bin` is a separate program built only from `md/` (Genesis Plus GX and our MIT frontend);
`snes.bin` and `md.bin` contain no code from `gpsp/`, and their licences travel as
`licenses/Snes9x-LICENSE.txt` and `licenses/GenesisPlusGX-LICENSE.txt`. Package checks verify every program's hash,
the title ID (`GBAD00001`), `APP_VER` (`02.05`), safe archive paths and matching notices. No commercial game,
save file or proprietary BIOS is included; the open-source GBA BIOS is built in.
The install ZIP includes the same VPK and the corresponding source.

## Version 2.0

Version 2.0 adds Online play. It is built as above with one more input, an Mbed
TLS 3.6.8 prefix built from the pinned source by `tools/online/build-mbedtls.py`
(commit `82e69999f91126589a28b70dd75b69fbcabe2711`, tag `mbedtls-3.6.8`, unpatched; `gpsp/vita/deps/lock.json`):

`python3 tools/online/build-mbedtls.py --target vita --work <dir>`, then
`make -C gpsp/vita -j2 vpk BIOS= VITASDK=/opt/vitasdk MBEDTLS=<dir>/mbedtls/vita GIT_VERSION=2.0.5`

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
