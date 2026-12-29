"""Make a release folder (and archive) of the recompiled game, without any game data.

The folder holds the executable, sfa (USA disc), and sfa-eu for the European disc when it's built
(SFA_GAME=GF7P01; --eu-build-dir) (plus SDL2.dll on Windows; the replacement system fonts are compiled
in), a launcher on Linux, PLAY.txt with the setup steps and font-licenses.txt. Players add their own
disc image (.iso/.gcm) next to the executable; saves go to user/ there.

usage: python recomp/tools/package.py [--build-dir DIR] [--eu-build-dir DIR] [--out dist] [--no-archive]
"""
import argparse
import os
import platform
import shutil
import stat
import subprocess
import sys
import tarfile
import zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

ONLINE_TXT = """Online (beta)
-------------
VS Mode > Number of Players > Online (the row under 4 Players): Quick Match, the list of open rooms,
making a room (public, or private with a code to give friends) and joining with a code. When the
room's host starts, everyone goes straight to the stage select together. Only the host can start
and pause the match; anyone can leave at any time (Back/Select or Esc, or hold Start; other players
can also press Start), and leaving takes you back to the Online menu. There's nothing to set up:
the game connects to the project's room server by itself. The name you show to others is kept in
user/online.cfg. Online play is in beta: if something goes wrong, please report it on GitHub.

LAN play
--------
On the same local network you can play without the internet: LAN on the start screen. One player
presses Host and tells the others the address shown there; they type it in and press Join. Everyone
needs the same version of the game, and Windows may ask the host to allow it through the firewall.

"""

PLAY_TXT = """Star Fox: Assault - static recompilation ({platform})
=====================================================

This folder holds only the recompiled program. You need your own copy of the game.

Setup
-----
1. Put a disc image of your Star Fox: Assault in this folder, as an .iso or .gcm file (any file
   name): the USA disc (GF7E01) or the European one (GF7P01; sfa-eu runs it, and the start screen
   hands it over by itself). If Dolphin has it as .rvz or another compressed format, right-click the game in
   Dolphin, choose Convert File..., and pick ISO. (An extracted disc also works: Dolphin's
   Properties > Filesystem > Extract Entire Disc, placed here as orig/GF7E01/sys and orig/GF7E01/files.)
2. Run {run}. A start screen comes up (mouse, keyboard or controller):
     Game disc    finds an .iso next to the program by itself; Browse... opens your system's
                  file dialog (with a controller, or in the Deck's Game Mode, a built-in browser)
     Language     (European disc) English, Deutsch, Francais, Espanol or Italiano
     Display      window or fullscreen
     Frame rate   Original (on-foot missions and cutscenes run at 30 fps, as on the GameCube) or
                  60 fps everywhere (experimental; where your PC can't hold 60, the
                  game goes back to its own rate for a while, so it never runs in slow motion)
     Aspect ratio 4:3, or 16:9 to see more to the sides (the HUD and menus are stretched)
     Resolution   how many times the GameCube's resolution the game is drawn at (1x-4x), or
                  Auto to match your screen
     Anti-aliasing  smooths jagged edges (Off, 2x, 4x, 8x; higher costs more GPU time)
     Textures     Off, or 2x / 4x: every texture is upscaled with xBR as it loads, for smoother
                  edges in the artwork (no new detail; a texture pack's files are used as they are)
     Play        start the game (START on a controller)
   Your choices are remembered in user/launcher.cfg. To skip the start screen, run with --play
   or name the disc image on the command line.

Updates: when the start screen opens, it asks GitHub whether there's a newer release. If there
is, it shows "Update available": press Y on a controller, U on the keyboard, or click it, and the
program downloads the new version, replaces its own files and restarts. Your saves and settings
in user/ are kept. To turn the check off, set check_updates=0 in user/launcher.cfg.

The GameCube's system font (dialog text, comm subtitles) is built in: replacement fonts made from
Droid Sans by the Dolphin project, under the Apache License 2.0 (see font-licenses.txt). A dump of
your own console's boot ROM at user/GF7E01/ipl.bin, or font files in user/fonts/, are used instead
when present.

HD texture packs
----------------
Put a texture pack's PNG files in user/GF7E01/textures/ (any subfolders). Packs made for Dolphin
(its Load/Textures/GF7E01 folder) work as they are: files are matched by their tex1_... names.
To make your own, start the game with SFA_DUMP_TEXTURES=1 set (on the Deck in Steam's launch
options: SFA_DUMP_TEXTURES=1 %command%), or add the line dump_textures=1 to user/launcher.cfg.
Every texture the game shows is then saved to user/GF7E01/dump/textures/. Edit or upscale a file,
keep its name, and put it in user/GF7E01/textures/. Save PNGs without interlacing. Replacements
can be any size; the same shape as the original (2x, 4x...) looks right.

Mods
----
A mod changes the game's files (models, textures, levels, music, sounds, text, menus) without
rebuilding a disc image. Put each mod in its own folder in user/mods/, laid out like the disc's
files: a file in it with the same name and path as one of the disc's replaces it, at any size.
For example user/mods/My Mod/bgm/A00001.dsp replaces the disc's bgm/A00001.dsp. (To see the disc's
files: Dolphin's game Properties > Filesystem > right-click the disc > Extract Entire Disc; a mod's
files may also sit in a files/ folder of its own, as Dolphin writes them.)
The start screen's Mods page lists the mods: A turns one on or off, LB/RB (or left/right) moves it.
When two mods change the same file, the one lower in the list wins. The game's code can't be
changed this way: .dol and .rel files in a mod are left out. What each mod replaced is written to
user/sfa.log. HD texture packs (below) are separate and work alongside mods.

Controls
--------
Any SDL game controller (the Steam Deck's own controls included), or the keyboard. Up to four
controllers for VS mode's split screen: each one is a player in the order you connect them (the
start screen lists them; a controller's player light shows its number). Computer players: on VS
mode's character screen, press Z (R1 / RB on most pads) to put a bot in the next empty slot, then
choose its character with left/right and press A, then its handicap with left/right and A (or press
Z again for a random character, which keeps the handicap as it is); the bot then gets ready by itself.
L (left trigger) takes the last bot out again (it steps out of its slot over a few seconds). Bots stay for rematches; backing out of the character screen removes them all.
A pad SDL doesn't recognise gets the usual generic layout; if its buttons come out wrong, put a
gamecontrollerdb.txt (the community list of controller layouts) in the user folder.
To use other buttons or keys, choose "Change controls" on the start screen: pick a control, then press
the button, trigger, stick direction or key you want for it (a control that already had it swaps with
it). The same choice counts for every controller, on this computer only; "Reset to defaults" brings
back the usual ones. It's kept in user/controls.cfg. If you give Back / View to a control, it no
longer leaves an online match: hold START instead.
The keyboard is player 1 (these are the usual keys):
    stick: WASD or arrow keys     C-stick: numpad 8/4/6/2
    A: Space or J    B: K or Backspace    X: L    Y: I    Z: Z
    L: Q             R: E                 START: Enter
F11 or Alt+Enter toggles fullscreen.
If your controller's triggers are plain buttons (such as the Switch Pro Controller's), give L (light)
and R (light) a button each: a light press banks the Arwing, the full L and R roll it.

{online}Options
-------
{help}
Saves (memory card files) are kept in user/GF7E01/card_a/.
user/shaders.bin remembers the game's graphics effects, so they're prepared at start instead of
causing a short hitch the first time each one appears. It fills in as you play; deleting it is safe.

If the game stops with an error or crashes, a report is added to user/crash.log. When it isn't
started from a terminal (from Steam, a file manager, or the Deck's game mode), everything it prints
also goes to user/sfa.log for the last run. Send both files with a bug report.
"""

LAUNCHER = """#!/bin/sh
# Starts the game fullscreen from this folder; extra options are passed on.
cd "$(dirname "$0")" && exec ./sfa --fullscreen "$@"
"""


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    is_win = os.name == "nt"
    default_build = os.path.join(ROOT, "build", "GF7E01", "cmake" if is_win else "../linux")
    ap.add_argument("--build-dir", default=os.path.normpath(default_build))
    ap.add_argument("--eu-build-dir", default=os.path.normpath(os.path.join(ROOT, "build", "GF7P01/cmake" if is_win else "linux-GF7P01")),
                    help="the European version's build (sfa-eu), packaged too when it's there")
    ap.add_argument("--out", default=os.path.join(ROOT, "dist"))
    ap.add_argument("--no-archive", action="store_true")
    args = ap.parse_args()

    exe_name = "sfa.exe" if is_win else "sfa"
    exe = os.path.join(args.build_dir, exe_name)
    if not os.path.exists(exe):
        sys.exit(f"no {exe}: build first (see recomp/README.md)")
    plat = "windows-x64" if is_win else f"linux-{platform.machine() or 'x86_64'}"
    name = f"sfa-recomp-{plat}"
    dest = os.path.join(args.out, name)
    if os.path.exists(dest):
        shutil.rmtree(dest)
    os.makedirs(dest)
    shutil.copy2(os.path.join(ROOT, "recomp", "fonts", "font-licenses.txt"), dest)  # the built-in fonts' license

    shutil.copy2(exe, dest)
    eu_exe = os.path.join(args.eu_build_dir, "sfa-eu.exe" if is_win else "sfa-eu")
    if os.path.exists(eu_exe):
        shutil.copy2(eu_exe, dest)
        if not is_win and shutil.which("strip"):
            subprocess.run(["strip", os.path.join(dest, os.path.basename(eu_exe))], check=True)
        print(f"European version: {eu_exe}")
    else:
        print(f"note: no {eu_exe}: the package runs only the USA disc")
    if is_win:
        dll = os.path.join(args.build_dir, "SDL2.dll")
        if not os.path.exists(dll):
            sys.exit(f"no {dll} next to the executable")
        shutil.copy2(dll, dest)
    else:
        out_exe = os.path.join(dest, exe_name)
        if shutil.which("strip"):  # drop debug info: ~300 MB -> a few tens of MB
            subprocess.run(["strip", out_exe], check=True)
        launcher = os.path.join(dest, "sfa.sh")
        with open(launcher, "w", newline="\n") as f:
            f.write(LAUNCHER)
        os.chmod(launcher, os.stat(launcher).st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)

    online = os.environ.get("SFA_PACKAGE_ONLINE") != "0"  # online play and its notes (SFA_PACKAGE_ONLINE=0 leaves them out)
    if online:
        srv = os.path.join(dest, "server")  # the online room server (Python)
        os.makedirs(srv)
        shutil.copy2(os.path.join(ROOT, "recomp", "server", "room_server.py"), srv)
        if is_win:
            shutil.copy2(os.path.join(ROOT, "recomp", "server", "start-room-server.bat"), srv)

    help_text = subprocess.run([os.path.join(dest, exe_name), "--help"], capture_output=True, text=True,
                               cwd=dest).stdout.strip()
    run = "sfa.exe" if is_win else "./sfa.sh (fullscreen; add it to Steam as a non-Steam game) or ./sfa"
    with open(os.path.join(dest, "PLAY.txt"), "w", newline="\n" if not is_win else "\r\n") as f:
        f.write(PLAY_TXT.format(platform=plat, run=run, help=help_text, online=ONLINE_TXT if online else ""))

    print(f"folder: {dest}")
    if args.no_archive:
        return
    if is_win:
        archive = dest + ".zip"
        with zipfile.ZipFile(archive, "w", zipfile.ZIP_DEFLATED) as z:
            for base, _, files in os.walk(dest):
                for f in files:
                    full = os.path.join(base, f)
                    z.write(full, os.path.relpath(full, args.out))
    else:
        archive = dest + ".tar.gz"
        with tarfile.open(archive, "w:gz") as t:
            t.add(dest, arcname=name)
    print(f"archive: {archive} ({os.path.getsize(archive) // (1 << 20)} MB)")


if __name__ == "__main__":
    main()
