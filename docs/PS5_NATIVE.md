# Making it a native PS5 game

The goal (user, 2026-11-08): the port should feel like a game made for the PS5, not an emulator.
Every Horizon (Switch 2) platform feature the game uses is answered at the service or SDK boundary
we already replace (D-012, D-023), so the game keeps believing it runs on a Switch 2 while the
player sees PS5 behaviour. This file lists every such feature, what the PS5 equivalent is, and
when it is planned. PS5 API names are from the payload SDK's headers and public homebrew
knowledge: **UNVERIFIED** until called on the console; Switch 2 behaviour is UNVERIFIED unless a
capture says otherwise.

Phases: **now** = small and useful as soon as frames show; **soon** = needed to play;
**later** = polish; **maybe** = only if cheap.

## Accounts and users

| Switch 2 (what the game calls) | PS5 equivalent | Phase |
|---|---|---|
| Preselected user at launch (PopLaunchParameter kind 2, D-028), `acc` profile: nickname, uid | The PS5 user who started the title (`sceUserServiceGetInitialUser`), name from `sceUserServiceGetUserName` | now: **written (D-044)**, nickname from the launching user; not yet run on the console |
| Profile image (`acc` IProfile LoadImage: 256x256 JPEG) | The user's PSN/local avatar (`sceUserServiceGetUserAvatar`-style call or the NP profile picture), re-encoded to JPEG | soon |
| User list (ListAllUsers, ListOpenUsers) | Logged-in PS5 users (`sceUserServiceGetLoginUserIdList`) | soon |
| User select applet (`OpenUserSelect`, used when a player picks an account) | Our own selection: the user holding the DualSense that pressed the button; if ambiguous, the PS5 system user picker if one exists for homebrew, else a small in-game overlay | soon |
| Save data per user (fsp-srv save data, D-028) | One save directory per PS5 user id, later real PS5 save data (`sceSaveData`, which brings cloud saves and the system's save management) | soon / later |

## Controllers and local multiplayer

| Switch 2 | PS5 | Phase |
|---|---|---|
| Npad full key (Pro Controller) for player 1 (runtime/hid.c) | Every DualSense (and DualSense Edge) is a Pro Controller, one npad per pad (`scePadOpen` per user) | **written (D-044)**: every logged-in user's pad, player 1 = launching user; Mac: `MKW_INPUT_SCRIPT`. Not yet run on the console |
| Controller assignment (npad ids 0-7, the Controller Support applet for player count / join) | Pad order follows the PS5 users' pads: pad of user N = player N. The Controller Support applet waits for the missing controllers (a banner and a system notification; the system asks who uses each new pad), player 1's Back cancels | **written (D-076)**, not yet run on the console; `MKW_PAD_FAKE=N` virtual pads for tests (`tools/ps5/race-mp2.txt`) |
| DUALSHOCK 4 | Not served to PS5 titles by scePad; `MKW_PS5_DS4=usb` reads one on a USB cable through libSceUsbd, `=pad` logs what scePad says | **written (D-076), UNVERIFIED**, off by default |
| Each player's account in local multiplayer | The PS5 user that owns the pad: their name and avatar show as that player | names logged and in the join banner (D-076); in the game: later (one account in our account service); avatars: later |
| Button layout | Default: by meaning (Cross = A = confirm, Circle = B = back, Square = Y, Triangle = X), configurable to by position (Nintendo layout: Circle = A). L1/R1 = L/R, L2/R2 = ZL/ZR, Create = Minus, Options = Plus, PS button = Home (to the system), touchpad click = Capture (no-op: the PS5 Create button captures) | **written (D-044)** by meaning (or the system's confirm button, or `MKW_BUTTON_LAYOUT`); touchpad click = Minus too, since titles may not see Create |
| Six-axis (gyro steering, motion controls) | DualSense gyro and accelerometer (`scePadReadState` sensor fields), axes and units converted to nn::hid's | **written (D-044)**, axis frames UNVERIFIED: check the logged raw values on the console |
| Touch screen (handheld mode) | Not exposed by default; optionally the touchpad as a pointer | maybe |
| HD rumble (`VibrationValue`: amplitude/frequency, low and high bands) | DualSense rumble: first `scePadSetVibration` (two motors, from the band amplitudes); later the DualSense's audio-driven haptics (`scePadSetVibrationMode` + haptics audio), synthesising the two bands as waveforms, which is what HD rumble really is | **simple rumble written (D-044)** (left/right actuator to large/small motor); haptics later |
| (none) Adaptive triggers | Game-aware effects: resistance on R2 when accelerating, a click on drift charge levels, item-hit feedback. Needs reading game state (kart speed, drift tier) from known structures, through hooks on lifted functions | later |
| (none) DualSense light bar | Player colour (player 1 blue, 2 red, ...) like PS5 games; optionally item / position effects | later |
| (none) DualSense speaker | Item-box and hit sounds through the pad speaker | maybe |

## Sound

| Switch 2 | PS5 | Phase |
|---|---|---|
| Audio renderer (`nn::audio`: voices, submixes, effects, device sink; the console's audio server and DSP mix it) | Our own mixer on a host thread (D-047, docs/AUDIO.md) into one `sceAudioOut` main port, 48 kHz 16-bit stereo | **written (D-047)**: music and effects reach a WAV on the Mac; the PS5 port is opened with PS4-style calls (UNVERIFIED), not yet run on the console. `game/noaudio.txt` turns it off |
| Output device and channel count (`IAudioDevice`: the game is told "TV, stereo") | The PS5's output configuration: tell the game 5.1 when the console outputs surround, and open an 8-channel port (the game mixes six channels itself) | later |
| Output volume (`SetAudioDeviceOutputVolume`), headphone / TV switching events | Accepted and ignored: the PS5 owns volume and routing | - |
| Effects on the DSP (I3DL2 reverb, reverb, delay, limiter, compressor) | Native versions; the console's own DSP code is in the game's SDK as a reference | soon (reverb), later (rest) |
| Opus streams (`hwopus`, the hardware decoder service) | A software Opus decoder on the host (libopus is BSD-3-Clause; a new dependency to approve) | soon: opening a decoder is fatal today; the title screen does not reach it |
| (none) 3D audio | The PS5's Tempest 3D audio from the game's own surround mix (`sceAudioOut2` ports) | maybe |
| (none) DualSense speaker and haptics from audio | see Controllers | later |

## System user interface

| Switch 2 | PS5 | Phase |
|---|---|---|
| Software keyboard applet (swkbd: player names, search) | The PS5 on-screen keyboard (`sceImeDialog` or `sceIme`), text converted UTF-16 both ways | soon (first time the game asks for text) |
| Error applet, message dialogs | `sceMsgDialog` / `sceErrorDialog` | later |
| Home button, HOME menu, focus / suspend notifications (am: OnFocusStateChanged, Resume) | PS button to the system; PS5 suspend/resume (`sceSystemServiceGetStatus`-style events) mapped to am focus/suspend messages, so the game pauses and saves like on a Switch | soon / later |
| Screenshots / video capture (album, capsrv) | The PS5's own Create button capture works on our output: the game's own capture calls are accepted and dropped | now (already dropped) |
| System language and region (set:sys GetLanguageCode, am GetDesiredLanguage; today `MKW_LANGUAGE`) | PS5 system language (`sceSystemServiceParamGetInt(LANG)`) mapped to the game's languages | now: **written (D-044)**; `MKW_LANGUAGE` still overrides |
| Time, time zone, network clock | PS5 clock and time zone | soon |
| Parental controls (pctl) | PS5 parental settings, or always "no restriction" | later |
| Notifications, news, eShop, online (friends, NEX servers) | Not available: answered "offline" (as today) | - |
| Online / local wireless play (ldn, NEX) | Not possible against Nintendo's servers. PS5-to-PS5 LAN play by replacing the ldn service with our own UDP session: possible but large | maybe |

## Look and feel

| Item | Approach | Phase |
|---|---|---|
| Button glyphs in text (A, B, X, Y, +, -, sticks) | The game draws them from the shared system font's private-use glyphs (the extended font served by `pl:u`). We serve that font, so we can serve a version whose button glyphs are PlayStation symbols, drawn by us (no Sony artwork copied: simple shapes), mapped by the button layout above | soon (cheap once text renders) |
| Button pictures in UI layouts (textures in BFLYT/BFLIM archives) | Replace the textures at load time (RomFS layer: our own images for the few button textures) | later |
| Title icon, name, background (param.json, icon0.png, pic0) | From the user's own dump at build time (outside the repository), as PS5 titles show them | now (packaging) |
| Output | 4K or 1440p output, HDR if the game renders HDR (Switch 2 supports HDR), 60 Hz; performance options | later |
| Trophies | The game has no achievements; custom trophies would need a trophy pack and game-state hooks | maybe |
| Activity cards, Game Help | Need NP registration: not for homebrew | - |

## Order of work (proposal)

1. Pixels on screen (in progress).
2. Input from every DualSense as Pro Controllers with the button layout above, gyro, simple rumble:
   without it nothing is playable. The language from the PS5 system settings and the PS5 user's
   name for player 1 at the same time (both small). **Written 2026-11-09 (D-044); scripted input
   checked on the Mac; the console side waits for its first run.**
3. Local multiplayer: one npad per pad, one PS5 user per player, join screen, user select.
4. Software keyboard via the PS5 keyboard; suspend/resume; avatars; PS5 save data.
5. Button glyphs in the font; DualSense haptics from HD rumble; light bar; adaptive triggers.
