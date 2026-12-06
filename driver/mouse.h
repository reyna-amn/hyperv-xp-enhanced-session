/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * mouse.h - Hyper-V synthetic mouse (synthhid over VMBus).
 */
#ifndef HVXP_MOUSEDRV_H
#define HVXP_MOUSEDRV_H

#include "hv.h"

VOID MouInit(VOID);         /* DriverEntry (PASSIVE) */
VOID MouCleanup(VOID);      /* unload */

/* Called by util.c for the synthetic mouse channel (polling thread). */
VOID MouOnOpen(PVOID Svc);
VOID MouOnPacket(PVOID Svc, const UCHAR *Buf, ULONG Len);

#endif /* HVXP_MOUSEDRV_H */
