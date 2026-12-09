/* SPDX-License-Identifier: MIT */
/* Optional platform-independent bridge: caller owns the wheel, EQS owns assignments.
   Game thread only. Discover through OpenRAC's service API. */
#ifndef OPENRAC_EQS_WHEEL_BRIDGE_H
#define OPENRAC_EQS_WHEEL_BRIDGE_H
#include <stdint.h>
enum { EQS_WHEEL_BEGIN = 1, EQS_WHEEL_UPDATE = 2, EQS_WHEEL_DRAW = 3, EQS_WHEEL_END = 4 };
typedef struct eqs_wheel_page_v2 {
    uint32_t size;
    uint32_t page_index;
    uint32_t page_count;
    int32_t native_ids[8];
} eqs_wheel_page_v2;
typedef int (*eqs_wheel_page_fn)(uint32_t event, uint32_t held_unmasked, eqs_wheel_page_v2* out);
// PS2 report byte 1 holds Triangle (0x10), L1 (0x04) and R1 (0x08), active low.
// RAC1's in-game button word uses those same bits in its low byte.
static inline uint32_t eqs_report_buttons(uint32_t native_held, uint8_t report_high) {
    const uint32_t mask = 0x1cu;
    return (native_held & ~mask) | ((~(uint32_t)report_high) & mask);
}
// Restore only the gameplay bindings required by Quick Select during our freeze.
static inline uint8_t eqs_restore_keyboard_report(uint8_t high, int quick_select, int previous, int next) {
    if (!quick_select) return high;
    const uint8_t buttons = (uint8_t)(0x10u | (previous ? 0x04u : 0u) | (next ? 0x08u : 0u));
    return (uint8_t)(high & ~buttons);
}
/* OpenRAC SDK 1.42 service ABI. Both tables live for the program lifetime.
   The provider owns assignments; the owner owns wheel input and rendering. */
#define EQS_WHEEL_SERVICE "expanded-quick-select/wheel-page"
#define WWP_WHEEL_SERVICE "weapon-wheel-pause/eqs-wheel-owner"
#define EQS_WHEEL_SERVICE_VERSION 1u
typedef struct eqs_wheel_service_v1 {
    uint32_t size;
    eqs_wheel_page_fn page;
} eqs_wheel_service_v1;
/* Optional, provided by EQS 2.0.2+: how the owner should draw the page label.
   native_font() returns 1 while the player has chosen the game's own font
   (EQS setting "native_font"), else 0. It can change while the game runs, so
   ask each time a label is drawn. Absent service: keep the Oxanium label. */
#define EQS_LABEL_SERVICE "expanded-quick-select/label-style"
#define EQS_LABEL_SERVICE_VERSION 1u
typedef struct eqs_label_style_v1 {
    uint32_t size;
    int (*native_font)(void);
} eqs_label_style_v1;
typedef struct eqs_wheel_owner_v1 {
    uint32_t size;
    int (*ready)(void);
} eqs_wheel_owner_v1;
#endif
