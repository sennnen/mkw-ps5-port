// DUALSHOCK 4 on the PS5 (ps5_ds4.c), for ps5_sdl.c. Ours (D-076). Everything here is UNVERIFIED on the console.
#pragma once
#include <stdint.h>

enum { DS4_MAX = 4 };
// MKW_PS5_DS4: 0 off (default), "usb" (a DUALSHOCK 4 on a USB cable read as a raw HID device through libSceUsbd),
// "pad" (only the scePad diagnostics: what the pad library says about a user's controller that never reads connected),
// "1" both. Read once.
int ps5_ds4_mode(void);   // bit 0 usb, bit 1 pad diagnostics
// usb: starts the reader thread once (no-op when off). Returns how many DS4 the reader has found so far (indices
// 0..n-1 stay the same while the program runs; a pulled cable keeps its index, reading not connected).
int ps5_ds4_usb_count(void);
// The DS4 at index i as a ScePadData (the 120-byte layout ps5_sdl.c reads: buttons, sticks, triggers, motion,
// connected at +76). Returns 1 while it is connected.
int ps5_ds4_usb_read(int i, uint8_t d[120]);
// Rumble (0..255 large and small motor) and light bar (0xRRGGBB, -1 unchanged) for the DS4 at index i: sent by the
// reader thread (USB output report 5).
void ps5_ds4_usb_output(int i, int large, int small, int rgb);
// pad: logs what scePad says about the handle of user (controller information, an scePadOpenExt try). Once per user.
// Returns a handle from scePadOpenExt that reads connected (the caller takes it instead), else -1.
int32_t ps5_ds4_pad_diagnose(int32_t user, int32_t handle);
