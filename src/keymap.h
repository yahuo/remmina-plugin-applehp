/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef APPLEHP_KEYMAP_H
#define APPLEHP_KEYMAP_H

#include <stdint.h>

/*
 * Map a GTK/XKB hardware_keycode (Linux evdev keycode + 8) to a macOS Carbon
 * virtual keycode (kVK_*). Returns -1 if there is no mapping.
 */
int32_t applehp_gdk_keycode_to_mac(uint16_t hardware_keycode);

#endif /* APPLEHP_KEYMAP_H */
