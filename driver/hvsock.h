/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * hvsock.h - Hyper-V socket (hv_sock) channels, guest side.
 */
#ifndef HVXP_HVSOCK_H
#define HVXP_HVSOCK_H

#include "vmbus.h"

VOID    HvsInit(VOID);

/* Called from the VMBus message handler. */
BOOLEAN HvsOnOffer(const VMBUS_OFFER_CHANNEL *Offer);   /* TRUE = was an hv_sock offer */
VOID    HvsOnRescind(ULONG RelId);
VOID    HvsOnGpadlCreated(const VMBUS_GPADL_CREATED *Msg);
VOID    HvsOnOpenResult(const VMBUS_OPEN_RESULT *Msg);
VOID    HvsOnGpadlTorndown(const VMBUS_GPADL_TORNDOWN *Msg);

/* Called every polling tick: moves data between rings and buffers. */
VOID    HvsPoll(VOID);

/* Called after VMBus UNLOAD. HostDone = TRUE if UNLOAD_RESPONSE arrived. */
VOID    HvsShutdown(BOOLEAN HostDone);

/* User-mode interface (device.c). All run at PASSIVE_LEVEL. */
VOID     HvsListenerAdd(LONG Delta);
LONG     HvsListeners(VOID);     /* > 0 while hvrelay is accepting connections */
NTSTATUS HvsAccept(ULONG TimeoutMs, PULONG Id);
NTSTATUS HvsRead(ULONG Id, PVOID Buf, ULONG Len, ULONG TimeoutMs, PULONG Got);
NTSTATUS HvsWrite(ULONG Id, const VOID *Buf, ULONG Len, ULONG TimeoutMs, PULONG Put);
NTSTATUS HvsShutdownSend(ULONG Id);
NTSTATUS HvsClose(ULONG Id);

#endif /* HVXP_HVSOCK_H */
