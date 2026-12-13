# DOOM for JetScheme

After building JetScheme, run `./demo/doom/run` in a window or `./demo/doom/run --fullscreen` for fullscreen. The title sequence plays the three shareware demos. Press Escape to open the menu. Choose New Game, Knee-Deep in the Dead and a skill to start E1M1.

Widescreen is automatic in both modes. At 1280×800 on Steam Deck, the game renders 384×200 instead of 320×200. The view and automap show more on either side without stretching the world or changing the weapon size. Menus, the status bar and original artwork stay centered. Press `=` to expand the view to the full width, then again to hide the status bar.

## Controls

| Key | Action |
| --- | --- |
| Up / Down | Move forward / backward |
| Left / Right | Turn, or strafe while holding Alt |
| Comma / Period | Strafe left / right |
| Shift | Run, or walk if Always Run is enabled |
| Mouse | Turn, or strafe with Alt. Mouse Move enables forward/backward motion. |
| Ctrl / Left mouse | Attack |
| Right / middle mouse | Hold to strafe / move forward. Double-click either to use. |
| Pause | Pause or resume play and the music clock |
| 1 | Fist or chainsaw |
| 2 / 3 / 4 / 5 | Pistol / shotgun / chaingun / rocket launcher |
| Space | Use a door or switch, or restart after death |
| Tab | Toggle the automap. The computer map reveals undiscovered lines in gray. |
| F / arrows | Toggle follow mode / pan while follow is off |
| = / - / 0 | Zoom in / out / toggle overview |
| G / M / C | Toggle the grid / mark the center / clear marks |
| IDDT | With the automap open, cycle through all lines, all lines and things, and normal visibility |
| IDDQD / IDCLIP or IDSPISPOPD | Toggle god mode / toggle clipping |
| IDFA / IDKFA | Grant armor, weapons and ammo without / with keys |
| IDBEHOLD | Show power choices. Append V, S, I, R, A or L for invulnerability, strength, invisibility, radiation suit, computer map or light amplification. |
| IDCHOPPERS / IDMYPOS | Grant the chainsaw / show position and angle |
| IDCLEV11–19 / IDMUS11–19 | Start a map at the current skill / change the music |
| Page Down / Page Up | During play, jump to the next / previous map with fresh inventory, or to the title at either end |
| Escape | Open or close the menu |
| Up / Down, letter, Enter, Backspace | Move, jump by initial, select, or go back in a menu |
| = / - | Enlarge / shrink the 3D view when the automap is closed |
| F1 / F4 / F5 | Help / volume controls / toggle crosshair |
| F2 / F3 | Save / load. Select a slot, type a name when saving, then press Enter. |
| F6 / F9 | Quicksave / quickload. Choose a slot on the first quicksave. |
| F7 / F8 / F10 | End game / toggle messages / quit. Confirm end game or quit with Y. |
| F11 | Cycle the gamma setting. PureDOOM resets PLAYPAL but does not transform its colors. |

## Gameplay and settings

This partial PureDOOM port runs the single-player shareware episode with five selectable skills. The game handles switches, walk-over and shot triggers, moving sectors, teleporters, monster infighting, level transitions, inventory carryover, the secret route and the episode finale.

Options include messages, crosshair, Always Run, nine view sizes, mouse movement and sensitivity, and separate effects and music volumes. The interactive game starts at screen size 9 and saves these options and gamma to `saves/.doomrc` on change. It does not read or replace a system-wide configuration. Headless checks ignore this file.

Keyboard events are processed in arrival order. The menu sees key presses before gameplay, and releases clear held keys even while the menu is open. Focus loss clears held mouse buttons and pending motion. Menus process queued mouse presses, including clicks completed between game tics. Within a display frame, keyboard events are processed before mouse buttons. Gameplay samples the final held state once per game tic, so a completed tap between tics does not produce a gameplay command, as in PureDOOM. The HUD shows level titles on the automap and four-second messages for map commands, pickups, secrets and locked doors.

## Implementation

The renderer keeps 200 rows and accounts for the VGA pixel aspect ratio by rounding `240 × output width / output height` to the nearest even width, limited to 320–854 columns. Each screen size retains its original focal length. Resizing during a screen melt takes effect on the next ordinary game tic.

Scheme selects sounds through three logical channels and mixes up to eight sound effects into 512-frame blocks of signed 16-bit stereo PCM at 11,025 Hz. Positional sounds use distance and direction at sound start. The display loop feeds the stream. The `dos` module requests callbacks of 512 **device** frames, about 11.6 ms at 44.1 kHz. If audio setup fails, it retries once with Sokol’s default buffer size. One 512-frame **source** block lasts about 46.4 ms.

JetScheme reads `data_shareware/doom1.wad` directly. The 35 Hz simulation runs thinkers in insertion order. The renderer walks the BSP, clips walls, draws visplane spans, and interleaves sprites with masked walls. The port uses PureDOOM’s `finesine`, `finetangent` and `tantoangle` tables. The `dos` module provides input, palette, framebuffer display, PCM, MIDI and AdLib output. No native DOOM engine is linked or invoked.

Scheme decodes the WAD’s MUS scores, advances the 140 Hz clock, handles song changes and sends MIDI channel messages immediately in display-frame batches. `dos` uses TinySoundFont to render `TimGM6mb/TimGM6mb.sf2` in stereo alongside PCM effects. If the bank is missing or the MIDI device cannot open, Scheme drives nine AdLib voices using `GENMIDI`. Use only trusted SoundFonts. The bank and synthesizer have separate licenses; see `../../THIRD_PARTY_NOTICES.md`. Neither backend reproduces the SDL example’s system synthesizer exactly.

## Saved games

Six slots use `demo/doom/saves/doomsav0.dsg` through `doomsav5.dsg`. The format targets the supplied little-endian 64-bit PureDOOM build, version 110, with 320-byte `player_t` and 224-byte `mobj_t` records. It is not the original DOS format. Exchange only trusted saves for the supplied shareware WAD. Use a writable directory and back up important saves: the output port replaces a file in place, not atomically.

The native format stores level time but not the RNG cursors or monster targets. Loading initializes the map RNG again and monsters reacquire targets. A loaded game is not expected to continue identically to uninterrupted play. `src/mobjinfo.bin` contains 137 rows of 12 little-endian 32-bit fields from PureDOOM `mobjinfo`: editor number, spawn, see, pain, melee, missile, death and extreme death states, flags, radius, height and spawn health. `src/stateframes.bin` contains 967 pairs of 32-bit sprite and frame values from `states`.

## Verification

Run `./demo/doom/run --check` from the repository root for the headless shareware checks. See [Tests and reference fixtures](tests/README.md) for the other checks, known rendering differences and instructions for reproducing the native results.

## Source and licensing

Source: PureDOOM, including the DOOM sources copyright 1993–1996 id Software, Inc. See `COPYING` and `DOOMLIC.TXT` from the supplied archive. The game data is separate from the source code.
