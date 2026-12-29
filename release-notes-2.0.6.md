# VitAdhoc 2.0.6

**Settings open at once, and games start faster from the list.**

### Home screen
- **Settings no longer make you wait.** Opening Settings from the game list could freeze the screen for 2 to 4 seconds, and for up to 36 seconds while covers were being checked. VitAdhoc was searching the memory card for a picture to blur behind the menu. It now uses the cover that is already on the screen.
- **Starting a game from the list skips the same search,** which took about 2 seconds.

### Playing together
- **2.0.6 and 2.0.5 play together,** on the same Wi-Fi and online. You do not have to update at the same time.
- **Long online sessions over the relay last up to four hours** instead of one. The relay is used when two networks cannot reach each other directly. This changed on our server, so it works in every 2.0 version.

## Tested

**On one PS Vita, with this package and a library of more than 900 games:** Settings was opened six times in three starts of the app, while covers were being checked. It was there within 0.03 seconds each time; 2.0.5 needed 2 to 36 seconds on the same console. The list and the menus stayed at 60 frames a second. A game started from the list without the pause.

**On a PC, from the same source:** a 2.0.5 and a 2.0.6 app found each other online and played over a GBA link cable session, with either one as the host, directly and over a relay. 144 groups of app tests ran. Two picture comparisons in them fail there, as in 2.0.5, because they need a Game Boy test game that this PC does not have.

**On the server:** a test session on the live service got its relay pass. **Not tested:** a relayed session of more than an hour, and a room between two consoles.

## Install or upgrade

- Close VitAdhoc and install `VitAdhoc.vpk` over the old one with VitaShell or the [CBOC Vita Installer](https://github.com/CBOC-Vita-Lab/vita-installer/releases/latest). Do not uninstall first. Saves, save states, covers and settings stay as they are.
- States made with 2.0.5 load in 2.0.6.

**Files:** `VitAdhoc.vpk` (the app, without any game or BIOS), `VitAdhoc-install.zip` (the app, the guides and the source), `cboc-release.json` (for the CBOC Vita Installer), `SHA256SUMS`.

SHA-256 `VitAdhoc.vpk`:
`64110419e471c12bc0a561212bd2236738794aefdc002de0ff57924f038fd9c1`
