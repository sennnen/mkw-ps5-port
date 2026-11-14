// The look the in-game menu and the start screen share (ui/menu/menu_look.cpp): colours, sizes and fonts. ImGui's thread only.
#pragma once
#include <stdint.h>

#include "imgui.h"

float menu_look_scale(uint32_t height);    // sizes are tuned for 1080 lines; under 720 lines they stay at the 720 size
void menu_look_style(ImGuiStyle &s);       // at scale 1: callers ScaleAllSizes
void menu_look_fonts(float scale);         // the atlas's fonts at that scale; the caller builds the texture
int menu_look_fonts_stale(void);           // the menu language changed since: menu_look_fonts again
ImFont *menu_look_font_at(float px);       // after menu_look_fonts: Roboto at that size, in the same atlas
                                           // (titles), with the system font of a CJK or Thai menu language

// The colours the pages draw with (r, g, b for IM_COL32 / ImVec4): SavageWindRecomp's gold on warm white on PCs; on the
// PS5 (ours, D-054) the system's look, a white focus frame and PlayStation blue on dark blue-grey.
#ifdef __PROSPERO__
#define MENU_FOCUS_RGB 255, 255, 255    // the selected row's frame, the steppers' arrows
#define MENU_ACCENT_RGB 83, 166, 255    // the title, group headings, the panes' divider
#define MENU_TEXT_RGB 244, 246, 250     // labels
#define MENU_VALUE_RGB 214, 220, 232    // a value at its default
#define MENU_DIM_RGB 150, 158, 176      // notes, column titles
#define MENU_GREY_RGB 104, 110, 126     // greyed-out rows
#define MENU_NOTE_RGB 255, 196, 112     // a note in place of the default mark
#else
#define MENU_FOCUS_RGB 236, 194, 84
#define MENU_ACCENT_RGB 236, 194, 84
#define MENU_TEXT_RGB 240, 236, 224
#define MENU_VALUE_RGB 205, 205, 195
#define MENU_DIM_RGB 150, 150, 140
#define MENU_GREY_RGB 110, 110, 102
#define MENU_NOTE_RGB 220, 170, 100
#endif
#define MENU_RGBA(rgb, a) IM_COL32(rgb, a)
#define MENU_VEC4(rgb) menu_look_vec4(IM_COL32(rgb, 255))
inline ImVec4 menu_look_vec4(ImU32 c) { return ImGui::ColorConvertU32ToFloat4(c); }
