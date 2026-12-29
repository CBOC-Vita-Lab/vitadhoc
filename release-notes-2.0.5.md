# VitAdhoc 2.0.5

**Pokémon Monomyth's trainer battles work, covers are there before you scroll to them, and a CRT curve and your own bezels arrive.**

### Games
- **Pokémon Monomyth no longer freezes in trainer battles (#27).** Every scripted battle stopped on a black screen, from the first rival fight on. The game runs part of its battle code from an unusual memory address, and our speed-up for GBA games sent it to the wrong place. This was our fault, in every version since 2.0. Any other GBA game or hack that does the same is fixed too.
- **A game that crashes no longer takes VitAdhoc with it.** You can still open the menu and leave. The log now says what the game was doing, so a report on GitHub tells us much more.
- **Smaller fixes from the emulators we build on:** conditional cheat codes in SNES games stay active, noise and sweep sounds in the Accurate Game Boy core are right after a pause or a loaded state, and long wireless transfers between two GBA games no longer lose data.

### Home screen
- **Covers are ready before you reach them (#18).** They are now read ahead in the direction you scroll, and the first screen shows its covers almost at once.
- **Title screen** replaces "Start over": it starts a game from its title and keeps your save. The Up key is drawn on the button, and it asks twice.
- A cover that failed to download is tried again later.

### Picture
- **CRT curve** bends the picture like an old television, from 0 to 10, on every console. It goes well with Scanlines.
- **Your own bezels.** Put a PNG into `overlays` and choose it in Settings > Display > Bezel. **Fit picture to bezel** sizes the game to the window in it. See [Looks](https://github.com/CBOC-Vita-Lab/vitadhoc/blob/v2.0.5/docs/LOOKS.md).

### Saves
- **Import save** brings in a battery save from RetroArch, mGBA or Emu4Vita++, or any file you put into `ux0:data/GBAdhoc/import`. Your own save goes to backups first, and a second press undoes the import.
- **Your saves are safer when the memory card has a bad moment.** A card that does not answer is no longer taken for "there is no save", and replacing a file can no longer lose both the old and the new one.
- The notes about RetroArch saves are now in all nine languages.

### Playing together
- **For GBA link cable rooms on the same Wi-Fi, both Vitas need 2.0.5.** Rooms between 2.0.4 and 2.0.5 are refused with "different version", because the two would drift apart. Online rooms have always needed the same version.

## Tested

**On one PS Vita, with this package:** installed over 2.0.4, clean starts, and Pokémon Monomyth from a save made before the first rival. The battle starts, both sides fight turn by turn at 60 frames a second, it ends, and the game goes on. The CRT curve ran in a GBA and a SNES game, with and without a bezel.

**On a PC, from the same source:** both of Monomyth's first trainer battles play to the end, the GBA speed-up agrees with the plain interpreter in more than 4 million random checks, and 143 groups of app tests ran. Two picture comparisons in them fail there because they need a Game Boy test game that this PC does not have.

**Not tested on a PS Vita:** Import save, scrolling through a large library, and a room between two consoles.

## Install or upgrade

- Close VitAdhoc and install `VitAdhoc.vpk` over the old one with VitaShell or the [CBOC Vita Installer](https://github.com/CBOC-Vita-Lab/vita-installer/releases/latest). Do not uninstall first. Saves, save states, covers and settings stay as they are.
- States made with 2.0.4 load in 2.0.5.

**Files:** `VitAdhoc.vpk` (the app, without any game or BIOS), `VitAdhoc-install.zip` (the app, the guides and the source), `cboc-release.json` (for the CBOC Vita Installer), `SHA256SUMS`.

SHA-256 `VitAdhoc.vpk`:
`8ea8ce99dde71d7c573eb2833ee7cb1de95f6116418aa1659d4223b29a7289f3`
