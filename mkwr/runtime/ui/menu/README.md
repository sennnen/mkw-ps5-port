# runtime/ui/menu

The in-game menu (F1) and what it shares with the start screen: look, settings tabs and rows, control remapping.

On the PS5 (ours, D-054) it opens with Options and the touchpad's click together, the touchpad held a second
(`MKW_MENU_HOLD_MS`) or, with the platform's default, a two-finger tap on the touchpad; Cross selects, Circle goes back,
L1 / R1 switch tabs, the D-pad or the left stick moves and changes values. It has the PS5's look (`menu_look.cpp`), leaves
out the rows a console has no use for and adds the DualSense's (`settings_tabs.cpp`).

| File | What it is |
|---|---|
| `menu.cpp`, `menu.h` | Menu core: ImGui state, event queue, controller navigation, Vulkan back end and pages; no window system |
| `menu_notice.cpp`, `menu_notice.h` | `menu_notice`: a timed line at the top of the picture, menu open or not (missing controllers) |
| `menu_sdl.cpp` | Event adapter for the SDL3 window |
| `settings_tabs.cpp`, `settings_tabs.h` | The settings tabs (bar and rows of each tab), shared by the menu and the start screen |
| `menu_look.cpp`, `menu_look.h` | Colours and sizes of the menu, and the fonts it shares with the start screen (embedded Roboto) |
| `option_rows.cpp`, `option_rows.h` | Two-pane settings pages: rows of the `cfg.h` table on the left, description on the right (from SavageWindRecomp, MIT); their colours are the menu's unless a caller passes its own (`opt_look`) |
| `binds_page.cpp`, `binds_page.h` | Remapping rows of the controls tab (`input_map.h`, `MKW_BIND_*` lines) |
