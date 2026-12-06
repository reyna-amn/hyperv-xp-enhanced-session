/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * fcopy.h - Guest Service Interface (file copy from the host).
 */
#ifndef HVXP_FCOPY_H
#define HVXP_FCOPY_H

#include "hv.h"

/* Msg points after the IC header (vmbuspipe + icmsg). Returns an HRESULT. */
ULONG FcopyMessage(PUCHAR Msg, ULONG Len);
VOID  FcopyCleanup(VOID);

#endif /* HVXP_FCOPY_H */
