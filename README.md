# FF7VR v1.6 – Unofficial Improvements

This is an unofficial fork of [FF7VR v1.6 by Gilleece (SmallBaguette)](https://github.com/Gilleece/ff7-remake-vr).

## Improvements

- **HMD-based interaction targeting**  
  Interaction detection follows the direction you look, independently of the fixed HUD.

- **Head-locked interaction prompts**  
  Interaction prompts appear near the center of your headset view while keeping the rest of the HUD in its original position.

- **Improved first-person interaction**  
  Retains third-person interaction detection in first-person mode, making it easier to interact with nearby objects without looking down excessively.

- **GPU-based movie detection**  
  Distinguishes full-screen pre-rendered movies from videos displayed on in-game monitors, preserving stereoscopic VR where appropriate.

- **Epic Games compatibility**  
  Improves game detection and automatic launching for the Epic Games Store version.

- **Decoupled Pitch improvements**  
  Fixes camera issues during Yuffie DLC events and adds an optional automatic adjustment during combat.

- **Third-person camera adjustments**  
  Adds controls for adjusting the third-person camera position.

## Test Environment

- Epic Games Store version
- Meta Quest 3
- Gamepad
- First-person and third-person gameplay

**Status:** Currently undergoing gameplay testing.

Special thanks to SmallBaguette for creating this amazing VR mod.

---

## Original README

# ff7vr: VR for FINAL FANTASY VII REMAKE INTERGRADE (PC)

VR mod for FF7 Remake that adds first person, DLSS and DFR. The main goal here was performance as I found other mods, amazing as they are, to be much more demanding than I would have expected. This is still early days, I made this for myself and am just sharing. This was primarily vibe coded, just for transparency. 

To install take a look at the "Installing and playing" section of this readme. 

First person mode can be toggled with home on keyboard or L3 and R3 together on controller. The mod automatically switches to 3rd person for combat. There's a bunch of options to tweak in the ff7vr.ini file with descriptions in that file. For me personally I get massively better performance out of this mod than others. I have only played through a few sections so almost certainly some areas will have issues etc, as I play through the game I will try to fix them.

The details (what the launcher does, a first-session checklist, the full lists of
known problems and untested areas, troubleshooting, performance) are in
`docs/guide.md`, which is `GUIDE.md` in the package folder.

## State

Tested on Quest 3 and Pico 4 ultra so far, any openXR headset should work but if there's specific headsets not working let me know and I will try to address that. 

New in v1.6: scripted camera shots (conversations, scripted moves) keep the game camera's
tilt, so you look where the shot points instead of searching for it; the horizon is level
again afterwards, and never tilts in a battle (`[stereo] scripted_pitch`, Comfort tab).
Thanks to nana on the Flat2VR Discord for suggesting it.

Known problems right now (details in `GUIDE.md`):

- Screen-space reflections (puddles, wet floors, metal) are now drawn in both eyes, each eye its own (`[stereo] ssr_fix = 3`, new); checked without a headset only. `ssr_fix = 2` switches them off in both eyes if they look wrong.
- Pre-rendered movies can drop to a slideshow. It looks like a GPU upload slowdown rather than the movie itself and is still being looked at; waiting a minute and a half between restarts of the game helps.
- Heat haze over fire broke the right eye; fixed, not yet confirmed in a headset.
- PlayStation pads (DualShock 4, DualSense): the combinations now also work when the game reads the pad itself, with the touch pad click in place of View/Back, not yet tried with a real pad. The recommended setup is Steam Input on for the game (Steam then hands the game an Xbox pad and the combinations work as for one). Other DirectInput pads are still read by the game alone (use the keys).
- Wait a minute and a half between quitting the game and starting it again, or it can run at 10 fps for minutes (the launcher waits by itself; a start from your store does not).

## Requirements

- FINAL FANTASY VII REMAKE INTERGRADE on Steam, the Epic Games Store or the Microsoft
  Store / Xbox app. File version 1.0.0.7 is the build the mod knows (the current Steam
  build); another build runs without VR. The mod has only been tested with the Steam
  copy: whether the Epic and Microsoft Store copies are the same build has not been
  checked, and the launcher warns before the start when the exe is another one.
- Steam running, for the Steam copy (the launcher starts it if needed).
- A PC VR headset with an OpenXR runtime (Virtual Desktop, SteamVR, Meta Quest Link,
  ...). The mod picks the runtime that has a headset connected by itself; to pin one,
  set `[xr] runtime` in `ff7vr.ini`. The PC's default OpenXR runtime is not changed.
- An NVIDIA graphics card for foveated rendering; on other cards the mod works
  without it.
- Windows 10 or 11.

## Verifying the download

The release notes list the SHA-256 of each zip; check yours with
`certutil -hashfile <zip> SHA256` in a command prompt. The mod is an unsigned DLL that
hooks the game, so antivirus heuristics can flag it, as they do other mods of this kind;
a matching hash shows you have the published file. More in `docs/releasing.md`.

## Installing and playing

1. Download `ff7vr-<version>.zip` (or the `-dlss` zip, see below) from the latest
   release and unzip it anywhere outside the game folder.
2. Start your headset's PC app (Virtual Desktop Streamer, SteamVR, Meta Quest Link, ...)
   and connect the headset. This can also be done later.
3. Double-click `start-vr.cmd` in the unzipped folder. The launcher finds the game on
   Steam, the Epic Games Store or the Microsoft Store / Xbox app, sets ReShade/Luma aside
   if you use them, copies the mod into the game folder, starts the game and waits. When
   the game exits it puts everything back (so your 2D setup stays intact) and keeps the
   session's log in `logs\`. Leave its window open while you play.

Per store:

- **Steam**: nothing extra. Steam must be running; the launcher starts it if needed.
- **Epic Games Store**: nothing extra. The game is started directly; if it closes again
  at once, the launcher starts it through the Epic Games Launcher instead.
- **Microsoft Store / Xbox app**: unlock the game folder once. In the Xbox app open the
  game's page, then Manage, Files, "Enable advanced management features". The launcher
  checks this before changing anything and tells you if it is still locked.
- Installed from more than one store: the Steam copy is used. Set the environment
  variable `FF7VR_STORE` to `epic`, `xbox` or `steam` to choose. If the launcher cannot
  find the game at all, set `FF7VR_GAME_DIR` to the game folder (the one that contains
  `End`).

The mod has only been tested with the Steam copy here. If the Epic or Microsoft Store
exe is another build than the one the mod knows, the launcher says so before the start
and the game runs without VR; please send the diagnostics (see below) so it can be added.
One player reports the Epic Games Store copy working fine after setting
`allow_unknown_build = 1` under `[stereo]` in `ff7vr.ini`, which lets the mod run on a
build it does not know.

If a session was interrupted or anything looks wrong in the game folder, double-click
`restore.cmd` (harmless when nothing needs doing). Save games are not touched.

**Without the launcher** (or to start the game from your store yourself): unzip the
`-dropin.zip` into the game's `End\Binaries\Win64` folder (beside `ff7remake_.exe`) and
start the game from your store, or with `ff7vr-start.cmd` there. The log is `ff7vr.log`
in that folder; to remove the mod, delete the files the zip added. Details (ReShade/Luma,
DLSS): `GUIDE.md`, "Installing without the launcher".

## DLSS package

The `-dlss` zip is the same mod built with NVIDIA DLSS (RTX cards only, experimental). It
needs one file I can't ship: NVIDIA's `nvngx_dlss.dll`. Get it from NVIDIA's DLSS SDK on
GitHub (https://github.com/NVIDIA/DLSS, folder `lib/Windows_x86_64/rel`: open the file and
click "Download raw file"; NVIDIA's licence applies to it) and put it beside
`ff7remake_.exe` in `End\Binaries\Win64`. If there is one there already (from Luma or
another DLSS mod) you're done. Without it the mod simply runs without DLSS (the log says
`NGX is not available`). DLSS is on in that package (`[dlss] enabled = 1` in `ff7vr.ini`,
`input_scale = 0.60`: each eye is rendered at 60 % of its width and height and scaled up);
`enabled = 0` turns it off. `-dlss-dropin.zip` is the same without the launcher.

## Controls

The game's own controls are unchanged. The mod adds these; the keys work while the
game window has the focus, and on the gamepad you **hold View/Back and press** the
second button, or click both sticks together (the game does not see these
combinations):

| Keyboard | Gamepad | Effect |
|---|---|---|
| **Home** | **both stick clicks together (L3+R3)**, or hold View/Back + right stick click | switch between first and third person |
| **End** | hold View/Back + left stick click | **recenter**: the direction you face now becomes forward, and the HUD panel and the virtual screen move in front of you |
| **Insert** | hold View/Back + Menu/Start | 3D off (the game on the virtual screen) and on again. If the headset has lost the game (for example after Virtual Desktop or SteamVR was closed and opened again), the same key reconnects it |
| **Page Down** / **Page Up** | hold View/Back + D-pad down / up | HUD/menu panel 0.25 m nearer / farther |
| **Delete** | hold View/Back + Y | **settings panel** in the headset: every `ff7vr.ini` setting in tabs, changed live (or at the next start where marked); closing it after a change asks whether to save the changes to `ff7vr.ini` (D-pad: choose and change, LB/RB: tab, A: select, Y: default, X: save now, B: close) |

On a DualShock 4 or DualSense the touch pad click takes the place of View/Back. To walk where your head points instead of where the game camera faces, set `[first_person] move = head` (and `[camera] move = head` for third person); this turns the left stick only, not WASD.

## If something is wrong

After quitting the game, double-click `collect-diagnostics.cmd`: it zips the last
session's log, your settings and basic system facts into the package folder and
changes nothing. Your Windows user name and profile path are replaced in every file,
and crash dumps are left out unless you add `-IncludeDumps` (only when asked for one);
the window lists what the zip holds. Send that with a sentence on what you saw and
when. To narrow it down, change one setting at a time:

- anything in 3D: `[stereo] enabled = 0` (if the virtual screen works, 3D is at fault)
- HUD or menus missing or cut off: `[ui] layer = 0`
- blocky edges or odd shading: `[foveation] enabled = 0`
- stutter: `[xr] resolution_scale = 0.8`

The full table is in the guide.

## Building from source

Visual Studio 2022 or later with the C++ workload; everything else is fetched on the
first build. One command builds a release and assembles the package in `dist\`:

```
powershell -NoProfile -ExecutionPolicy Bypass -File tools\package\package.ps1
```

Keep the checkout at a short path (for example `C:\src\ff7-remake-vr`): the
dependency build can exceed Windows' path length limit otherwise. Developer
documentation: `docs/dev-harness.md` (build, run, test without a headset),
`docs/engine-module.md`, `docs/render.md`, `docs/benchmarking.md`. Releases: `docs/releasing.md`.

## Licence

MIT, see `LICENSE`. The third-party components the mod is built with, and their
licences, are listed in `THIRD-PARTY-NOTICES.md`. The `-dlss` build also contains
NVIDIA's NGX library and header code, which are not under MIT: NVIDIA's RTX SDKs licence
applies to them (see `THIRD-PARTY-NOTICES.md`, "NVIDIA DLSS SDK").

ff7vr is an unofficial fan project. It is not affiliated with, sponsored, endorsed or
reviewed by Square Enix or NVIDIA.
