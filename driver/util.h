/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * util.h - Hyper-V integration services (heartbeat, ...).
 */
#ifndef HVXP_UTIL_H
#define HVXP_UTIL_H

#include "vmbus.h"

VOID    UtilInit(VOID);

/* Each returns TRUE if the message belonged to an integration service. */
BOOLEAN UtilOnOffer(const VMBUS_OFFER_CHANNEL *Offer);
BOOLEAN UtilOnGpadlCreated(const VMBUS_GPADL_CREATED *Msg);
BOOLEAN UtilOnOpenResult(const VMBUS_OPEN_RESULT *Msg);
BOOLEAN UtilOnRescind(ULONG RelId);

VOID    UtilPoll(VOID);
VOID    UtilShutdown(BOOLEAN HostDone);

/* Send a packet on an open integration channel (used by mouse.c). */
BOOLEAN UtilSend(PVOID Svc, const VOID *Buf, ULONG Len, ULONG64 TransId, USHORT Flags);

/* For IOCTL_HVXP_GET_EVENT (PASSIVE_LEVEL). Ev is a HVXP_EVENT. */
NTSTATUS UtilGetEvent(ULONG TimeoutMs, PVOID Ev);

#endif /* HVXP_UTIL_H */
