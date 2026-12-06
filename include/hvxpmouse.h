/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * hvxpmouse.h - Shared between hvxp.sys (synthetic mouse over VMBus) and
 *               hvxpmou.sys (mouse filter that injects the input into XP).
 *
 * hvxp.sys calls ExNotifyCallback on the named callback object below with
 * Argument1 = HVXP_MOUSE_EVENT*. hvxpmou.sys registers on the same object.
 * Keep this file ASCII only.
 */
#ifndef HVXP_MOUSE_H
#define HVXP_MOUSE_H

#define HVXP_MOUSE_CALLBACK_NAME L"\\Callback\\HvxpMouseInput"

#define HVXP_MOUSE_LEFT     0x01
#define HVXP_MOUSE_RIGHT    0x02
#define HVXP_MOUSE_MIDDLE   0x04
#define HVXP_MOUSE_BUTTON4  0x08
#define HVXP_MOUSE_BUTTON5  0x10

typedef struct _HVXP_MOUSE_EVENT {
    ULONG Buttons;      /* HVXP_MOUSE_* bits, current state */
    ULONG X;            /* absolute, 0 .. 0xFFFF across the screen */
    ULONG Y;
    LONG  Wheel;        /* wheel detents since last event (+ = away from user) */
} HVXP_MOUSE_EVENT;

#endif /* HVXP_MOUSE_H */
