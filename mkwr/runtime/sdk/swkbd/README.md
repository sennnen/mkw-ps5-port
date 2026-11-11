# runtime/sdk/swkbd

Software keyboard.

| File | What it is |
|---|---|
| `swkbd.c`, `swkbd.h`, `swkbd_sdl.c` | Software keyboard: the SDK's logic and a text window with SDL3 |
| `swkbd_ps5.c` | The PS5's front end: the system on-screen keyboard (libSceImeDialog) with `MKW_PS5_IME=1` (ours) |
