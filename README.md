# SteamLink PS4

A homebrew **Steam Remote Play** client for **PS4 with GoldHEN**, written in
C++17 using OpenOrbis. It installs as a `.pkg`, pairs with your PC using a PIN,
and streams at **1920x1080 at 60 fps** with **hardware video decoding**,
**48 kHz stereo PCM audio**, and **DualShock 4** support over Remote HID.

[Latest release](https://github.com/kidseib/steam-remote-ps4-jailbreak-english-translation/releases/latest)

## AI assistance and upstream credit

raulllima and contributors created the original PS4 homebrew client. kidseib
maintains the English fork.
OpenAI Codex assisted with translating the Portuguese interface, console
messages, diagnostics, and documentation into English. Codex also helped
implement and test later fork changes, including saved pairings for multiple PCs,
video recovery, desktop startup, and DualShock 4 touchpad and cursor options.
The upstream project and its contributors retain credit for the original client.
[Upstream repository](https://github.com/raulllima/steam-remote-ps4-jailbreak)

The fork maintainer tested v1.0.43 on a physical PS4 and reported that the main
features worked. v1.0.45 passed automated host tests and PS4 package verification.
The current connection and overlay changes still need a live PS4 test.

For bug reports, open **Settings → About** and include the version and source
revision. The same fields appear at the top of `/data/steamlink-ui.log`.

## Requirements

- PS4 (Slim, original, or Pro) with **GoldHEN** enabled.
- A PC running **Steam** on the same local network as the console. Go to
  **Steam > Settings > Remote Play** and turn on **Enable Remote Play**.
- A DualShock 4 connected to the PS4.

## Installation

1. Open a release above and download its `SteamLinkPs4_*.pkg` from **Assets**.
2. Install the package using the GoldHEN PKG installer.
3. Open **Steam Link PS4** from the console menu.

Your PC appears automatically on the home screen. If more than one PC on
the network is running Steam, press **Square** to cycle through the PCs and
**X** to confirm your selection.

## Pairing for the first time

1. On the home screen, select your PC and press **X**.
2. On your PC, open **Steam > Settings > Remote Play** and select **Pair Steam Link**.
3. In Steam, enter the **four-digit PIN** displayed on the PS4.

Pair each PC once. The PS4 saves each pairing separately, and streaming starts
automatically after pairing. Open **Computers** to see saved PCs, including offline ones. Highlight a paired
PC and press **Square** to favorite it or press the **touchpad** to rename it.
Press **X** on an online PC in **Computers** to connect or start its first pairing.
The list refreshes in the background and keeps your place. The app prefers the
last PC you streamed from when it finds that PC on the network.

## Controls

| Action | Button |
| --- | --- |
| Navigate | D-pad or left stick |
| Select | **X** |
| Go back | **Circle** |
| Scan for PCs again | **Triangle** |
| Open Settings | **Options** |
| Switch the selected PC | **Square** |
| Open the console menu | **PS** |

Hold the D-pad or left stick to move through menu items continuously.

In **Settings**, turn **Start in Big Picture** off to request a desktop stream
instead. Startup mode, pointer size, touchpad sensitivity, and streaming quality
are saved for the selected paired PC. Changes to startup and video settings apply
when you reconnect. If Steam still
opens Big Picture, exit Big Picture from its Power menu while staying connected.

**Pointer Size → Small (PS4)** draws a smaller pointer when the host sends
cursor coordinates separately. Changes apply on the next connection. Select
**Host** to use Steam's video-rendered pointer instead.

During streaming, the controller sends input to the game.

- Swipe the touchpad to move the mouse, tap to left-click, swipe with two fingers
  to scroll, or tap with two fingers to right-click. In **Settings → Touchpad Mouse**,
  use left and right to adjust sensitivity and **X** to toggle mouse input.
- Press the touchpad to open the overlay. It shows picture age, video gaps,
  receive queue drops, and recovery attempts. Select **Recover Picture** if the
  video freezes. The app can also recover automatically while the host is still
  sending data. **Menu audio** is muted by default. Select it in the overlay to
  keep game audio on while the menu is open. Gameplay audio resumes when you
  close the overlay. Use **Reconnect to PC** to restart the connection to the same
  host. When a connection times out, **Retry this PC** uses the saved pairing.
- **Hold Options + touchpad for about one second** to end the stream.
- **Close the app from the PS4 menu** to shut down the threads and release audio,
  video, and network resources.

## Features

- Automatic discovery of PCs running Steam on the local network (UDP 27036).
- PIN pairing with RSA-2048 key escrow and X25519 key exchange.
- Hardware-decoded H.264 at up to 1080p60 via `sceVideodec2`. Under **Streaming**
  you can request 1080p at 30 or 15 Mbit/s, or 720p at 8 Mbit/s.
- **48 kHz stereo Raw PCM audio** via `sceAudioOut` with a roughly 21 ms buffer
  to keep sound in sync with video.
- Steam Link-style interface with a home screen, computer list, pairing,
  streaming presets, settings, advanced settings, a connection screen, and an
  in-game overlay.
- Automatic return to the home screen and a fresh scan when the PC ends the stream.
- An audio toggle in **Settings** that is saved between runs.

## Known limits

- Maximum resolution is 1920x1080 at 60 fps.
- Audio uses uncompressed PCM.
- The PC must have Remote Play enabled and be paired with the console.
- The app is for personal and educational use and is independent of Valve and Sony.

## Diagnostics

The client writes logs to `/data` on the PS4. Include these files when
reporting an issue. Review the logs for local hostnames and IP addresses before sharing.

- `/data/steamlink-ui.log` covers startup, the session, audio, and shutdown.
- `/data/steamlink-discovery.log` covers discovery and pairing.

Run the log checker to review audio from a session.

```sh
node tools/audio-log-check.mjs /path/to/steamlink-ui.log
```

The checker reports codec negotiation, `sceAudioOut` initialization,
prebuffering, continuous playback, and shutdown.

## Building

#For bug reports, open **Settings → About** and include the version and source
revision. The same fields appear at the top of `/data/steamlink-ui.log`.

## Requirements

- Node.js 22+
- [OpenOrbis PS4 Toolchain](https://github.com/OpenOrbis/OpenOrbis-PS4-Toolchain)
- LLVM Clang 18 and LLD 18
- Zig (for PC tools only)

### PC tools and tests

```powershell
npm install
npm run build
npm test
```

### PS4 package

```powershell
$env:OO_PS4_TOOLCHAIN = 'C:\path\to\OpenOrbis\PS4Toolchain'
$env:CLANG = 'C:\path\to\LLVM\bin\clang.exe'
$env:LLD = 'C:\path\to\LLVM\bin\ld.lld.exe'
npm run package:ps4
npm run verify:ps4
```

`npm run verify:ps4` validates package signatures and layout, compares the
extracted modules and assets byte for byte, and checks the icon. Output is
written to `ps4/build/v1.0.45/video/`.

On Linux or WSL, use `make -C ps4 pkg` and `make -C ps4 verify`.

### Package filenames

The internal PKG uses the PS4 content ID
`IV0000-STLQ00001_00-STEAMLINKPROBE00`, which allows updates over an existing
installation. The release file `SteamLinkPs4_1.0.45.pkg` is a byte-for-byte copy
of the validated PKG.

## Repository layout

```text
include/steamlink/   Portable protocol, media session, UI, and audio
src/                 Discovery, pairing, cryptography, UI, and PC CLI
ps4/                 PS4 client: VideoOut, audio, decoder, controllers, and discovery
tests/               Host tests for protocol, UI, media, audio, and cryptography
scripts/             Build, packaging, and PKG verification
tools/               Audio log checker and UI preview
```

## License

MIT. See `LICENSE`.
