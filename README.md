<p align="center">
  <img src="docs/media/banner.svg" alt="Star Fox: Assault, native static recompilation for Windows, Linux and Steam Deck" width="100%">
</p>

<p align="center">
  <a href="https://github.com/Elroy1995/starfox-assault-recomp/releases/latest"><img alt="Latest release" src="https://img.shields.io/github/v/release/Elroy1995/starfox-assault-recomp?style=for-the-badge&color=3b82f6&label=release"></a>
  <a href="https://github.com/Elroy1995/starfox-assault-recomp/releases"><img alt="Downloads" src="https://img.shields.io/github/downloads/Elroy1995/starfox-assault-recomp/total?style=for-the-badge&color=6366f1"></a>
  <img alt="Platforms" src="https://img.shields.io/badge/platforms-Windows%20%7C%20Linux%20%7C%20Steam%20Deck-0ea5e9?style=for-the-badge">
  <a href="https://discord.gg/gUhp9wJ5DJ"><img alt="Discord" src="https://img.shields.io/badge/discord-join%20the%20community-5865F2?style=for-the-badge&logo=discord&logoColor=white"></a>
</p>

<p align="center">
  <b>Star Fox: Assault (GameCube, USA) running natively on PC.</b><br>
  No emulator: the game's own code is translated to C and built into a real Windows or Linux program.<br>
  Higher resolutions, widescreen, 60 fps, split-screen VS with bots, HD textures and mods.
</p>

<p align="center">
  <a href="https://github.com/Elroy1995/starfox-assault-recomp/releases/latest"><b>⬇ Download</b></a> ·
  <a href="https://discord.gg/gUhp9wJ5DJ"><b>💬 Discord</b></a> ·
  <a href="#-getting-started">Getting started</a> ·
  <a href="#-features">Features</a> ·
  <a href="#-controls">Controls</a> ·
  <a href="#-mods-and-texture-packs">Mods</a> ·
  <a href="#-building-from-source">Building</a>
</p>

> [!TIP]
> ## 💬 THE DISCORD IS OPEN: COME PLAY TOGETHER!
>
> VS Online is more fun with a full room. Join the community to find people to play with:
>
> - 🎮 **Find a match:** see who's up for a game and share private room codes in **#find-a-match**
> - 🔊 **Voice chat:** talk while you play in the **VS Match** channel
> - 🛠️ **Get help:** setup questions, bug reports and mods each have their own channel
> - 📢 **Hear it first:** new releases and what's coming next
>
> ### 👉 [Join the Discord](https://discord.gg/gUhp9wJ5DJ)

> [!NOTE]
> ## 🌐 VS ONLINE IS HERE! (BETA)
>
> **Play VS matches over the internet with up to 4 players.** Just pick **Online** in VS Mode.
>
> *Online play is in **beta**: it plays smoothly in testing, but it's new, so please [report anything odd](https://github.com/Elroy1995/starfox-assault-recomp/issues) you run into. Thanks for testing!*
>
> - ⚡ **Quick Match:** jump straight into an open room
> - 🏠 **Public rooms:** browse the list and pick one
> - 🔒 **Private rooms:** share a short code with your friends
> - 🖥️ **Full screen for everyone:** each player sees their own view, not split screen, in 16:9
> - 🎮 **Windows, Linux and Steam Deck:** all play together
> - 🚀 **Seamless start:** when the host starts, everyone goes straight to the stage select together
> - 🚪 **Leave any time:** leaving takes you back to the Online menu while the others keep playing
>
> **[Download the latest release](https://github.com/Elroy1995/starfox-assault-recomp/releases/latest)**, or let the start screen update your game for you.

> [!IMPORTANT]
> This project contains **no game files**. You need your own copy of *Star Fox: Assault* (USA, `GF7E01`) as a disc image.

## 📸 Screenshots

<table>
  <tr>
    <td><img src="docs/media/shot-flight.jpg" alt="Arwing dogfight above Fortuna"></td>
    <td><img src="docs/media/shot-ground.jpg" alt="On foot at the Katina base"></td>
  </tr>
  <tr>
    <td><img src="docs/media/shot-city.jpg" alt="Corneria City under attack"></td>
    <td><img src="docs/media/shot-vs.jpg" alt="Four-player split-screen VS"></td>
  </tr>
</table>

## ✨ Features

| Feature | What you get |
|---|---|
| 🖥️ **Native on PC** | Windows, Linux and the Steam Deck, with an OpenGL renderer built for the GameCube's graphics. |
| 🔍 **Sharper picture** | 1x–4x resolution (or match your screen), anti-aliasing up to 8x, and optional xBR texture upscaling. |
| 📺 **Widescreen** | 16:9 shows more to the sides, including in split screen. |
| ⚡ **60 fps** | Flight missions run at 60 like the original; an option runs on-foot missions and VS at 60 too. |
| 🎮 **Controllers** | Any SDL controller (the Steam Deck's own included) or keyboard, up to four players. |
| 🤖 **VS bots** | Fill empty VS slots with computer players, pick their character and handicap; they pick up items, switch weapons, dodge, fly Arwings and drive the Landmaster. |
| 🤝 **Story co-op** *(beta)* | Play the story with a friend on a split screen: pick **CO-OP MODE** on the title menu, and both players choose their pilot and ready up before each mission. Still in beta; Mission 3 is one player only. |
| 🧑‍🚀 **Story as anyone** | Play the story missions' on-foot parts as Falco, Slippy, Krystal, Peppy or Wolf instead of Fox. |
| 🧩 **Mods** | Drop-in folders replace any of the game's files: models, textures, levels, music, text. |
| 🖼️ **HD texture packs** | Dolphin texture packs work as they are. |
| 🌐 **Online play** *(beta)* | VS matches over the internet for 2-4 players: Quick Match, public rooms and private codes. |
| 🔄 **Updates** | The start screen tells you when a new version is out and installs it for you. Your saves stay. |

## 🚀 Getting started

1. **Download** the [latest release](https://github.com/Elroy1995/starfox-assault-recomp/releases/latest):
   - Windows: `sfa-recomp-windows-x64.zip`
   - Linux / Steam Deck: `sfa-recomp-linux-x86_64.tar.gz`
2. **Unpack it** anywhere.
3. **Add your game:** put your *Star Fox: Assault* (USA) disc image in the same folder as an `.iso` or `.gcm` (any name).
   If Dolphin has it as `.rvz`, right-click it in Dolphin → **Convert File…** → **ISO**.
4. **Run it:** `sfa.exe` on Windows, `sfa.sh` on Linux. Pick your settings on the start screen and press **Play**.

> [!TIP]
> **Steam Deck:** in Desktop Mode, add `sfa.sh` to Steam as a *Non-Steam Game*, then play it from Game Mode.
> The start screen works with the Deck's controls, and the built-in file browser finds your disc.

Full setup notes, options and troubleshooting are in **PLAY.txt** inside each download.

## 🎮 Controls

Any game controller works out of the box. To choose your own buttons or keys, open **Change controls** on the start screen. The keyboard is player 1, and these are its usual keys:

| GameCube | Keyboard |
|---|---|
| Stick | WASD / arrow keys |
| C-stick | Numpad 8 / 4 / 6 / 2 |
| A · B | Space or J · K or Backspace |
| X · Y · Z | L · I · Z |
| L · R | Q · E |
| START | Enter |

F11 or Alt+Enter toggles fullscreen.

**Triggers without an analog press** (such as the Switch Pro Controller's): on the **Change controls** page, give **L (light)** and **R (light)** a button each. A light press banks the Arwing; the full **L** and **R** roll it. On foot, with a control type that shoots with **R**, a button or key works on its own: each press fires a shot.

**Story co-op (beta):** on the title menu, press down past BONUS GAME to **CO-OP MODE** and press **A**. Before each mission both players pick a pilot and get ready; player 1 can press **START** to play alone. Use two controllers, or the keyboard and one controller.

> [!NOTE]
> Story co-op is in **beta**: it's still being tested and may have bugs. Mission 3 is one player only for now, and since split screen draws everything twice, a slower PC may drop from 60 fps to 30 in places. Please report problems in [Issues](https://github.com/Elroy1995/starfox-assault-recomp/issues).

**Bots in VS mode:** on the character screen, press **Z** (RB / R1) to add a bot, choose its character and handicap with left/right and **A**. **L** removes the last bot.

## 🧩 Mods and texture packs

- **Mods:** put each mod in its own folder in `user/mods/`, laid out like the disc's files. A file with the same path as one of the game's replaces it. Turn mods on or off and set their order on the start screen's **Mods** page.
- **Texture packs:** put the PNGs in `user/GF7E01/textures/`. Packs made for Dolphin work as they are.

## 🛠️ Building from source

You need Python 3, ninja, CMake, clang and SDL2, plus your own disc: the build splits the game's code from it on your machine.
See [recomp/README.md](recomp/README.md#build) for the Windows and Linux steps. Game data never goes in the repository or the release packages.

<details>
<summary><b>How it works</b></summary>

<br>

The GameCube's PowerPC machine code in `main.dol` and the game's REL modules is translated instruction by instruction into C, then compiled with a runtime that stands in for the console: graphics (GX → OpenGL), audio (AX → SDL), controllers, the disc drive and the memory card.
Technical notes, debugging aids and known gaps are in [recomp/README.md](recomp/README.md).
The decompilation work that this started from is described in [docs/DECOMP.md](docs/DECOMP.md).

</details>

## 🙏 Credits

- [decomp-toolkit](https://github.com/encounter/decomp-toolkit) and [dtk-template](https://github.com/encounter/dtk-template) by encounter, for splitting the game.
- [bossman-CT](https://github.com/bossman-CT/sfassault-recomp)'s sfassault-recomp (MIT License), for finding the unused story models and motions of the other pilots and how to load them.
- The [Dolphin](https://dolphin-emu.org/) project, for its replacement system fonts (Droid Sans, Apache License 2.0) and years of GameCube documentation.
- [SDL](https://www.libsdl.org/), for windows, input and audio.

## ⚖️ Legal

This is a fan project with no connection to Nintendo or Namco. *Star Fox* is a trademark of Nintendo.
No game code, art, audio or other game data is included; you must own the game to play.
The project's own code is released under [CC0 1.0](LICENSE).
