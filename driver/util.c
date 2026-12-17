/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * util.c - Hyper-V integration services ("IC") over VMBus (milestone 6).
 *
 * Currently implemented:
 *   Heartbeat  57164F39-9115-4E78-AB55-382F3BD5422D
 *     The host sends a sequence number; the guest answers with seq + 1.
 *     Hyper-V Manager then shows the guest's heartbeat as "OK".
 *   Shutdown   0E0B6031-5213-4934-818B-38D90CED39DB
 *     "Shut down" / "Restart" from Hyper-V Manager. Accepted only while the
 *     hvrelay service polls IOCTL_HVXP_GET_EVENT; it performs the shutdown.
 *   Time Sync  9527E630-D0AE-497B-ADCE-E80AB0175CAF
 *     The host sends its UTC time. The latest sample is handed to the
 *     hvrelay service, corrected with the Hyper-V reference counter for the
 *     time it waited, and the service sets XP's clock.
 *
 *   Guest services (file copy)  34D14BE3-DEE4-41C8-9AE7-6B174977C192
 *     Copy-VMFile from the host; fcopy.c writes the files.
 *   Synthetic mouse  CFA8B69E-5B4A-4CC0-B98B-8BA1A1F3F95A  (see mouse.c)
 *     Not an IC: it speaks the "synthhid" protocol. util.c only opens the
 *     channel and hands packets to mouse.c.
 *
 * The heartbeat channel is opened only once hvrelay is accepting
 * connections (i.e. XP's RDP server is up). So on the host, heartbeat "OK"
 * means "the enhanced session is ready" - host\auto-enhanced.ps1 uses this
 * to reopen VMConnect after XP reboots.
 *
 * The table below is written so that more services (shutdown, time sync,
 * KVP, ...) can be added later.
 *
 * Every IC packet looks like:
 *   [vmbuspipe_hdr 8][icmsg_hdr 20][message data]
 * The first message on every channel is a version NEGOTIATE.
 *
 * All functions run in the polling thread (or during connect / unload),
 * so no locking is needed.
 *
 * Reference: Linux drivers/hv/hv_util.c, channel_mgmt.c
 *            (vmbus_prep_negotiate_resp), include/linux/hyperv.h
 */
#include "util.h"
#include "hvsock.h"
#include "hvxpioctl.h"
#include "mouse.h"
#include "fcopy.h"

#define UTIL_SEND_PAGES     4           /* 1 header page + 3 data pages (Linux) */
#define UTIL_RECV_PAGES     4
#define UTIL_RING_PAGES     (UTIL_SEND_PAGES + UTIL_RECV_PAGES)
#define UTIL_DATA_SIZE      ((UTIL_SEND_PAGES - 1) * PAGE_SIZE)
#define UTIL_MAX_PKT        (2 * PAGE_SIZE)     /* file copy sends 6 KB fragments */

#define VM_PKT_DATA_INBAND  6
#define VM_PKT_COMP         11

#define ICMSGTYPE_NEGOTIATE 0
#define ICMSGTYPE_HEARTBEAT 1
#define ICMSGTYPE_SHUTDOWN  3
#define ICMSGTYPE_TIMESYNC  4
#define ICMSGTYPE_FCOPY     7
#define HV_S_OK             0x00000000UL
#define TIMESYNC_FLAG_SYNC   1
#define TIMESYNC_FLAG_SAMPLE 2
#define CONSUMER_ALIVE_MS    10000      /* hvrelay polled GET_EVENT recently */
#define ICMSGHDRFLAG_TRANSACTION 1
#define ICMSGHDRFLAG_RESPONSE    4
#define HV_E_FAIL           0x80004005UL

#define VER(maj, min)       (((ULONG)(maj) << 16) | (min))

#include <pshpack1.h>
typedef struct _UTIL_RING {
    volatile ULONG WriteIndex;
    volatile ULONG ReadIndex;
    volatile ULONG InterruptMask;
    volatile ULONG PendingSendSize;
    ULONG          Reserved1[12];
    volatile ULONG FeatureBits;
} UTIL_RING;

typedef struct _PKT_DESC {
    USHORT  Type;
    USHORT  Offset8;
    USHORT  Len8;
    USHORT  Flags;
    ULONG64 TransactionId;
} PKT_DESC;

typedef struct _IC_VERSION {
    USHORT Major;
    USHORT Minor;
} IC_VERSION;

typedef struct _ICMSG_HDR {         /* follows the 8-byte vmbuspipe_hdr */
    IC_VERSION IcVerFrame;
    USHORT     IcMsgType;
    IC_VERSION IcVerMsg;
    USHORT     IcMsgSize;
    ULONG      Status;
    UCHAR      IcTransactionId;
    UCHAR      IcFlags;
    UCHAR      Reserved[2];
} ICMSG_HDR;                        /* 20 bytes */

typedef struct _ICMSG_NEGOTIATE {
    USHORT     IcFrameVerCnt;
    USHORT     IcMsgVerCnt;
    ULONG      Reserved;
    IC_VERSION IcVersionData[1];    /* frame versions, then message versions */
} ICMSG_NEGOTIATE;
#include <poppack.h>

#define ICMSG_HDR_SIZE      (8 + sizeof(ICMSG_HDR))     /* 28 */

typedef enum _UTIL_STATE {
    U_FREE = 0,
    U_PENDING,          /* offered; waiting for hvrelay before opening */
    U_WAIT_GPADL,
    U_WAIT_OPEN,
    U_OPEN
} UTIL_STATE;

#define KIND_IC     0       /* integration service (icmsg protocol) */
#define KIND_MOUSE  1       /* synthetic mouse (mouse.c) */

typedef struct _UTIL_SVC {
    const char  *Name;
    ULONG        Kind;
    GUID         Type;
    USHORT       MsgType;
    ULONG        SrvVersions[4];
    ULONG        SrvVerCount;
    BOOLEAN      NeedRelay;         /* open only while hvrelay is listening */
    /* runtime */
    UTIL_STATE   State;
    ULONG        RelId, ConnId, Gpadl;
    PUCHAR       Ring;
    ULONG        Version;           /* negotiated service version */
    ULONG        Count;             /* messages handled */
} UTIL_SVC;

static UTIL_SVC g_Svc[] = {
    { "heartbeat", KIND_IC,
      {0x57164f39, 0x9115, 0x4e78, {0xab, 0x55, 0x38, 0x2f, 0x3b, 0xd5, 0x42, 0x2d}},
      ICMSGTYPE_HEARTBEAT, { VER(3, 0), VER(1, 0) }, 2, TRUE },
    { "shutdown", KIND_IC,
      {0x0e0b6031, 0x5213, 0x4934, {0x81, 0x8b, 0x38, 0xd9, 0x0c, 0xed, 0x39, 0xdb}},
      ICMSGTYPE_SHUTDOWN, { VER(3, 2), VER(3, 1), VER(3, 0), VER(1, 0) }, 4, FALSE },
    { "timesync", KIND_IC,
      {0x9527e630, 0xd0ae, 0x497b, {0xad, 0xce, 0xe8, 0x0a, 0xb0, 0x17, 0x5c, 0xaf}},
      ICMSGTYPE_TIMESYNC, { VER(4, 0), VER(3, 0), VER(1, 0) }, 3, FALSE },
    { "fcopy", KIND_IC,
      {0x34d14be3, 0xdee4, 0x41c8, {0x9a, 0xe7, 0x6b, 0x17, 0x49, 0x77, 0xc1, 0x92}},
      ICMSGTYPE_FCOPY, { VER(1, 1) }, 1, FALSE },
    { "mouse", KIND_MOUSE,
      {0xcfa8b69e, 0x5b4a, 0x4cc0, {0xb9, 0x8b, 0x8b, 0xa1, 0xa1, 0xf3, 0xf9, 0x5a}},
      0, { 0 }, 0, FALSE },
};
#define SVC_COUNT (sizeof(g_Svc) / sizeof(g_Svc[0]))

static const ULONG g_FwVersions[] = { VER(3, 0), VER(1, 0) };   /* IC framework */

static ULONG g_NextGpadl = 0xC0DE0;    /* separate range from hvsock.c */
static UCHAR g_Pkt[UTIL_MAX_PKT];      /* one packet at a time (polling thread) */

/* Requests for user mode (hvrelay service), protected by g_EvLock */
static FAST_MUTEX g_EvLock;
static KEVENT     g_EvSignal;
static ULONG      g_PendingType  = HVXP_EVENT_NONE;     /* shutdown / restart */
static ULONG      g_PendingFlags = 0;
static BOOLEAN    g_TimeNew      = FALSE;
static ULONG      g_TimeFlags    = 0;
static ULONG64    g_TimeHost     = 0;    /* host UTC (FILETIME units) ...       */
static ULONG64    g_TimeRef      = 0;    /* ... at this reference-counter value */
static LONGLONG   g_LastConsumer = 0;    /* interrupt time of the last GET_EVENT */

#include <pshpack1.h>
typedef struct _SHUTDOWN_MSG {
    ULONG  ReasonCode;
    ULONG  TimeoutSeconds;
    ULONG  Flags;               /* 0 shutdown, 2 restart, 4 hibernate; |1 = force */
    UCHAR  DisplayMessage[2048];
} SHUTDOWN_MSG;

typedef struct _TIMESYNC_DATA {         /* service version < 4 */
    ULONG64 ParentTime;
    ULONG64 ChildTime;
    ULONG64 RoundTripTime;
    UCHAR   Flags;
} TIMESYNC_DATA;

typedef struct _TIMESYNC_REF_DATA {     /* service version >= 4 */
    ULONG64 ParentTime;
    ULONG64 VmReferenceTime;
    UCHAR   Flags;
    UCHAR   LeapFlags;
    UCHAR   Stratum;
    UCHAR   Reserved[3];
} TIMESYNC_REF_DATA;
#include <poppack.h>

VOID UtilInit(VOID)
{
    ExInitializeFastMutex(&g_EvLock);
    KeInitializeEvent(&g_EvSignal, NotificationEvent, FALSE);
}

static BOOLEAN ConsumerAlive(VOID)
{
    LONGLONG last;
    ExAcquireFastMutex(&g_EvLock);
    last = g_LastConsumer;
    ExReleaseFastMutex(&g_EvLock);
    return last != 0 && (KeQueryInterruptTime() - last) / 10000 < CONSUMER_ALIVE_MS;
}

static ULONG ShutdownRequest(const SHUTDOWN_MSG *m)
{
    ULONG type;

    switch (m->Flags) {
    case 0: case 1: type = HVXP_EVENT_SHUTDOWN; break;
    case 2: case 3: type = HVXP_EVENT_RESTART;  break;
    default:
        HVLOG(0, ("hvxp: shutdown: request flags 0x%lX not supported\n", m->Flags));
        return HV_E_FAIL;
    }
    if (!ConsumerAlive()) {
        HVLOG(0, ("hvxp: shutdown: refused, the hvrelay service is not running\n"));
        return HV_E_FAIL;
    }
    ExAcquireFastMutex(&g_EvLock);
    g_PendingType  = type;
    g_PendingFlags = m->Flags & 1;
    KeSetEvent(&g_EvSignal, IO_NO_INCREMENT, FALSE);
    ExReleaseFastMutex(&g_EvLock);
    HVLOG(1, ("hvxp: shutdown: %s requested by the host\n",
              type == HVXP_EVENT_RESTART ? "restart" : "shutdown"));
    return HV_S_OK;
}

static VOID TimeSample(ULONG64 HostTime, ULONG64 Ref, UCHAR Flags)
{
    if (Flags != TIMESYNC_FLAG_SYNC && Flags != TIMESYNC_FLAG_SAMPLE) {
        return;             /* probe */
    }
    ExAcquireFastMutex(&g_EvLock);
    /* never let a SAMPLE overwrite a SYNC that user mode has not seen yet */
    if (!(g_TimeNew && g_TimeFlags == TIMESYNC_FLAG_SYNC && Flags != TIMESYNC_FLAG_SYNC)) {
        g_TimeHost  = HostTime;
        g_TimeRef   = Ref;
        g_TimeFlags = Flags;
    }
    g_TimeNew = TRUE;
    KeSetEvent(&g_EvSignal, IO_NO_INCREMENT, FALSE);
    ExReleaseFastMutex(&g_EvLock);
}

NTSTATUS UtilGetEvent(ULONG TimeoutMs, PVOID Out)
{
    HVXP_EVENT *ev = (HVXP_EVENT *)Out;
    LARGE_INTEGER t;
    ULONG pass;

    RtlZeroMemory(ev, sizeof(*ev));
    for (pass = 0; pass < 2; pass++) {
        ExAcquireFastMutex(&g_EvLock);
        g_LastConsumer = KeQueryInterruptTime();
        if (g_PendingType != HVXP_EVENT_NONE) {
            ev->Type  = g_PendingType;
            ev->Flags = g_PendingFlags;
            g_PendingType = HVXP_EVENT_NONE;
            ExReleaseFastMutex(&g_EvLock);
            return STATUS_SUCCESS;
        }
        if (g_TimeNew) {
            /* host time now = sample + time elapsed since the sample */
            ev->Type     = HVXP_EVENT_TIME;
            ev->Flags    = g_TimeFlags;
            ev->HostTime = g_TimeHost + (HvReadMsr(HV_X64_MSR_TIME_REF_COUNT) - g_TimeRef);
            g_TimeNew = FALSE;
            ExReleaseFastMutex(&g_EvLock);
            return STATUS_SUCCESS;
        }
        KeClearEvent(&g_EvSignal);
        ExReleaseFastMutex(&g_EvLock);
        if (pass == 0) {
            t.QuadPart = -10000 * (LONGLONG)TimeoutMs;
            KeWaitForSingleObject(&g_EvSignal, Executive, KernelMode, FALSE, &t);
        }
    }
    return STATUS_SUCCESS;      /* timeout: Type = NONE */
}

/* ---- helpers ------------------------------------------------------------ */

#define OUT_RING(s) ((UTIL_RING *)(s)->Ring)
#define OUT_DATA(s) ((s)->Ring + PAGE_SIZE)
#define IN_RING(s)  ((UTIL_RING *)((s)->Ring + UTIL_SEND_PAGES * PAGE_SIZE))
#define IN_DATA(s)  ((s)->Ring + (UTIL_SEND_PAGES + 1) * PAGE_SIZE)

static VOID RingRead(const UCHAR *Data, ULONG Off, PVOID Dst, ULONG Len)
{
    ULONG first;
    Off %= UTIL_DATA_SIZE;
    first = UTIL_DATA_SIZE - Off;
    if (first >= Len) {
        RtlCopyMemory(Dst, Data + Off, Len);
    } else {
        RtlCopyMemory(Dst, Data + Off, first);
        RtlCopyMemory((PUCHAR)Dst + first, Data, Len - first);
    }
}

static ULONG RingWrite(PUCHAR Data, ULONG Off, const VOID *Src, ULONG Len)
{
    ULONG first = UTIL_DATA_SIZE - Off;
    if (first >= Len) {
        RtlCopyMemory(Data + Off, Src, Len);
    } else {
        RtlCopyMemory(Data + Off, Src, first);
        RtlCopyMemory(Data, (const UCHAR *)Src + first, Len - first);
    }
    return (Off + Len) % UTIL_DATA_SIZE;
}

static VOID FreeSvc(UTIL_SVC *s, BOOLEAN FreeRing)
{
    if (s->Ring != NULL && FreeRing) {
        MmFreeContiguousMemory(s->Ring);
    }
    s->Ring  = NULL;
    s->State = U_FREE;
    s->RelId = s->ConnId = s->Gpadl = 0;
}

static VOID Signal(UTIL_SVC *s)
{
    HvDoFastHypercall(HVCALL_SIGNAL_EVENT, s->ConnId, 0);
}

/* Send Len bytes as one in-band packet. Flags 1 = completion requested. */
static BOOLEAN SendPacketEx(UTIL_SVC *s, const VOID *Buf, ULONG Len, ULONG64 TransId,
                            USHORT Flags)
{
    UTIL_RING *out = OUT_RING(s);
    PUCHAR data = OUT_DATA(s);
    PKT_DESC d;
    ULONG64 zero = 0, trailer;
    ULONG aligned = (Len + 7) & ~7UL;
    ULONG total = sizeof(d) + aligned + 8;
    ULONG r = out->ReadIndex, w = out->WriteIndex, freeBytes, oldW;

    freeBytes = (w >= r) ? (UTIL_DATA_SIZE - (w - r)) : (r - w);
    if (freeBytes <= total) {
        HVLOG(0, ("hvxp: %s: send ring full, reply dropped\n", s->Name));
        return FALSE;
    }

    d.Type          = VM_PKT_DATA_INBAND;
    d.Offset8       = sizeof(d) / 8;
    d.Len8          = (USHORT)((sizeof(d) + aligned) / 8);
    d.Flags         = Flags;
    d.TransactionId = TransId;

    oldW = w;
    w = RingWrite(data, w, &d, sizeof(d));
    w = RingWrite(data, w, Buf, Len);
    if (aligned > Len) {
        w = RingWrite(data, w, &zero, aligned - Len);
    }
    trailer = (ULONG64)oldW << 32;
    w = RingWrite(data, w, &trailer, sizeof(trailer));
    KeMemoryBarrier();
    out->WriteIndex = w;

    if (out->InterruptMask == 0) {
        Signal(s);
    }
    return TRUE;
}

static BOOLEAN SendPacket(UTIL_SVC *s, const VOID *Buf, ULONG Len, ULONG64 TransId)
{
    return SendPacketEx(s, Buf, Len, TransId, 0);
}

BOOLEAN UtilSend(PVOID Svc, const VOID *Buf, ULONG Len, ULONG64 TransId, USHORT Flags)
{
    UTIL_SVC *s = (UTIL_SVC *)Svc;
    if (s->State != U_OPEN) {
        return FALSE;
    }
    return SendPacketEx(s, Buf, Len, TransId, Flags);
}

/* Linux vmbus_prep_negotiate_resp(): pick the first framework and service
 * versions we support that the host also offers, and answer with them. */
static VOID Negotiate(UTIL_SVC *s, ICMSG_HDR *h, PUCHAR Buf, ULONG Len)
{
    ICMSG_NEGOTIATE *n = (ICMSG_NEGOTIATE *)(Buf + ICMSG_HDR_SIZE);
    ULONG fwCnt, msgCnt, i, j;
    USHORT fwMaj = 0, fwMin = 0, msgMaj = 0, msgMin = 0;
    BOOLEAN found = FALSE;

    if (Len < ICMSG_HDR_SIZE + FIELD_OFFSET(ICMSG_NEGOTIATE, IcVersionData)) {
        return;
    }
    h->IcMsgSize = 0x10;
    fwCnt  = n->IcFrameVerCnt;
    msgCnt = n->IcMsgVerCnt;
    if (fwCnt > 100 || msgCnt > 100 ||
        ICMSG_HDR_SIZE + FIELD_OFFSET(ICMSG_NEGOTIATE, IcVersionData) +
        (fwCnt + msgCnt) * sizeof(IC_VERSION) > Len) {
        goto reply;
    }

    for (i = 0; i < sizeof(g_FwVersions) / sizeof(g_FwVersions[0]) && !found; i++) {
        for (j = 0; j < fwCnt; j++) {
            if (n->IcVersionData[j].Major == (g_FwVersions[i] >> 16) &&
                n->IcVersionData[j].Minor == (g_FwVersions[i] & 0xFFFF)) {
                fwMaj = n->IcVersionData[j].Major;
                fwMin = n->IcVersionData[j].Minor;
                found = TRUE;
                break;
            }
        }
    }
    if (!found) {
        goto reply;
    }
    found = FALSE;
    for (i = 0; i < s->SrvVerCount && !found; i++) {
        for (j = fwCnt; j < fwCnt + msgCnt; j++) {
            if (n->IcVersionData[j].Major == (s->SrvVersions[i] >> 16) &&
                n->IcVersionData[j].Minor == (s->SrvVersions[i] & 0xFFFF)) {
                msgMaj = n->IcVersionData[j].Major;
                msgMin = n->IcVersionData[j].Minor;
                found = TRUE;
                break;
            }
        }
    }

reply:
    n->IcFrameVerCnt = (USHORT)(found ? 1 : 0);
    n->IcMsgVerCnt   = (USHORT)(found ? 1 : 0);
    n->IcVersionData[0].Major = fwMaj;
    n->IcVersionData[0].Minor = fwMin;
    n->IcVersionData[1].Major = msgMaj;
    n->IcVersionData[1].Minor = msgMin;
    if (found) {
        s->Version = VER(msgMaj, msgMin);
        HVLOG(1, ("hvxp: %s: negotiated framework %u.%u, service %u.%u\n",
                  s->Name, fwMaj, fwMin, msgMaj, msgMin));
    } else {
        HVLOG(0, ("hvxp: %s: no common version with the host\n", s->Name));
    }
}

static VOID HandleMessage(UTIL_SVC *s, PUCHAR Buf, ULONG Len)
{
    ICMSG_HDR *h = (ICMSG_HDR *)(Buf + 8);

    if (h->IcMsgType == ICMSGTYPE_NEGOTIATE) {
        Negotiate(s, h, Buf, Len);
    } else if (h->IcMsgType == ICMSGTYPE_HEARTBEAT && s->MsgType == ICMSGTYPE_HEARTBEAT &&
               Len >= ICMSG_HDR_SIZE + sizeof(ULONG64)) {
        ULONG64 *seq = (ULONG64 *)(Buf + ICMSG_HDR_SIZE);
        *seq += 1;
        if (s->Count <= 1) {
            HVLOG(1, ("hvxp: heartbeat: beat answered (seq %I64u)\n", *seq));
        }
    } else if (h->IcMsgType == ICMSGTYPE_SHUTDOWN && s->MsgType == ICMSGTYPE_SHUTDOWN &&
               Len >= ICMSG_HDR_SIZE + sizeof(SHUTDOWN_MSG)) {
        h->Status = ShutdownRequest((const SHUTDOWN_MSG *)(Buf + ICMSG_HDR_SIZE));
    } else if (h->IcMsgType == ICMSGTYPE_FCOPY && s->MsgType == ICMSGTYPE_FCOPY) {
        h->Status = FcopyMessage(Buf + ICMSG_HDR_SIZE, Len - ICMSG_HDR_SIZE);
    } else if (h->IcMsgType == ICMSGTYPE_TIMESYNC && s->MsgType == ICMSGTYPE_TIMESYNC) {
        if (s->Version >= VER(4, 0) &&
            Len >= ICMSG_HDR_SIZE + sizeof(TIMESYNC_REF_DATA)) {
            const TIMESYNC_REF_DATA *d = (const TIMESYNC_REF_DATA *)(Buf + ICMSG_HDR_SIZE);
            TimeSample(d->ParentTime, d->VmReferenceTime, d->Flags);
        } else if (s->Version < VER(4, 0) &&
                   Len >= ICMSG_HDR_SIZE + sizeof(TIMESYNC_DATA)) {
            const TIMESYNC_DATA *d = (const TIMESYNC_DATA *)(Buf + ICMSG_HDR_SIZE);
            TimeSample(d->ParentTime, HvReadMsr(HV_X64_MSR_TIME_REF_COUNT), d->Flags);
        }
    } else {
        h->Status = HV_E_FAIL;
        HVLOG(1, ("hvxp: %s: unexpected message type %u\n", s->Name, h->IcMsgType));
    }
    h->IcFlags = ICMSGHDRFLAG_TRANSACTION | ICMSGHDRFLAG_RESPONSE;
    s->Count++;
}

static BOOLEAN ReadChannel(UTIL_SVC *s)
{
    UTIL_RING *in = IN_RING(s);
    PUCHAR data = IN_DATA(s);
    PKT_DESC d;
    ULONG r, w, avail, pktLen, off, len;
    BOOLEAN consumed = FALSE;

    for (;;) {
        r = in->ReadIndex;
        w = in->WriteIndex;
        KeMemoryBarrier();
        if (r == w || r >= UTIL_DATA_SIZE || w >= UTIL_DATA_SIZE) {
            break;
        }
        avail = (w > r) ? (w - r) : (UTIL_DATA_SIZE - r + w);
        if (avail < sizeof(d) + 8) {
            break;
        }
        RingRead(data, r, &d, sizeof(d));
        pktLen = (ULONG)d.Len8 * 8;
        off    = (ULONG)d.Offset8 * 8;
        if (pktLen < sizeof(d) || pktLen + 8 > avail || off > pktLen) {
            HVLOG(0, ("hvxp: %s: bad packet\n", s->Name));
            break;
        }
        len = pktLen - off;
        if (s->Kind == KIND_MOUSE) {
            if (d.Type == VM_PKT_DATA_INBAND && len <= UTIL_MAX_PKT) {
                RingRead(data, r + off, g_Pkt, len);
                MouOnPacket(s, g_Pkt, len);
            }
            /* VM_PKT_COMP: completion of our requests, nothing to do */
        } else if (len >= ICMSG_HDR_SIZE && len <= UTIL_MAX_PKT) {
            RingRead(data, r + off, g_Pkt, len);
            HandleMessage(s, g_Pkt, len);
            SendPacket(s, g_Pkt, len, d.TransactionId);
        }
        KeMemoryBarrier();
        in->ReadIndex = (r + pktLen + 8) % UTIL_DATA_SIZE;
        consumed = TRUE;
    }
    if (consumed && (in->FeatureBits & 1) && in->PendingSendSize != 0) {
        Signal(s);
    }
    return consumed;
}

static UTIL_SVC *ByRelId(ULONG RelId)
{
    ULONG i;
    for (i = 0; i < SVC_COUNT; i++) {
        if (g_Svc[i].State != U_FREE && g_Svc[i].RelId == RelId) {
            return &g_Svc[i];
        }
    }
    return NULL;
}

/* ---- VMBus message handlers --------------------------------------------- */

static VOID OpenSvc(UTIL_SVC *s)
{
    VMBUS_GPADL_HEADER gh;
    PHYSICAL_ADDRESS highest;
    ULONG i;

    highest.QuadPart = 0xFFFFFFFF;
    s->Ring = (PUCHAR)MmAllocateContiguousMemory(UTIL_RING_PAGES * PAGE_SIZE, highest);
    if (s->Ring == NULL) {
        HVLOG(0, ("hvxp: %s: out of memory\n", s->Name));
        return;                     /* stays PENDING, retried next tick */
    }
    RtlZeroMemory(s->Ring, UTIL_RING_PAGES * PAGE_SIZE);
    s->Gpadl  = g_NextGpadl++;
    s->Count  = 0;

    RtlZeroMemory(&gh, sizeof(gh));
    gh.Header.MessageType = CHANNELMSG_GPADL_HEADER;
    gh.ChildRelId  = s->RelId;
    gh.Gpadl       = s->Gpadl;
    gh.RangeCount  = 1;
    gh.RangeBufLen = (USHORT)(8 + 8 * UTIL_RING_PAGES);
    gh.ByteCount   = UTIL_RING_PAGES * PAGE_SIZE;
    for (i = 0; i < UTIL_RING_PAGES; i++) {
        gh.PfnArray[i] =
            (ULONG64)MmGetPhysicalAddress(s->Ring + i * PAGE_SIZE).QuadPart >> PAGE_SHIFT;
    }
    if (VmbusPost(&gh, FIELD_OFFSET(VMBUS_GPADL_HEADER, PfnArray) + 8 * UTIL_RING_PAGES)) {
        s->State = U_WAIT_GPADL;
        HVLOG(1, ("hvxp: %s: opening channel (relid %lu)\n", s->Name, s->RelId));
    } else {
        MmFreeContiguousMemory(s->Ring);
        s->Ring = NULL;
    }
}

BOOLEAN UtilOnOffer(const VMBUS_OFFER_CHANNEL *o)
{
    UTIL_SVC *s = NULL;
    ULONG i;

    for (i = 0; i < SVC_COUNT; i++) {
        if (RtlCompareMemory(&o->Offer.InterfaceType, &g_Svc[i].Type, sizeof(GUID))
                == sizeof(GUID)) {
            s = &g_Svc[i];
            break;
        }
    }
    if (s == NULL) {
        return FALSE;
    }
    if (s->State != U_FREE) {
        HVLOG(0, ("hvxp: %s: second offer (relid %lu) ignored\n", s->Name, o->ChildRelId));
        return TRUE;
    }
    s->RelId  = o->ChildRelId;
    s->ConnId = o->ConnectionId;
    s->State  = U_PENDING;
    if (s->NeedRelay && HvsListeners() <= 0) {
        HVLOG(1, ("hvxp: %s: offered, will open when hvrelay is ready\n", s->Name));
    } else {
        OpenSvc(s);
    }
    return TRUE;
}

BOOLEAN UtilOnGpadlCreated(const VMBUS_GPADL_CREATED *m)
{
    VMBUS_OPEN_CHANNEL oc;
    ULONG i;

    for (i = 0; i < SVC_COUNT; i++) {
        UTIL_SVC *s = &g_Svc[i];
        if (s->State == U_WAIT_GPADL && s->Gpadl == m->Gpadl) {
            if (m->CreationStatus != 0) {
                HVLOG(0, ("hvxp: %s: GPADL failed (0x%lX)\n", s->Name, m->CreationStatus));
                FreeSvc(s, TRUE);
                return TRUE;
            }
            RtlZeroMemory(&oc, sizeof(oc));
            oc.Header.MessageType   = CHANNELMSG_OPENCHANNEL;
            oc.ChildRelId           = s->RelId;
            oc.OpenId               = s->RelId;
            oc.RingBufferGpadl      = s->Gpadl;
            oc.TargetVp             = VmbusVpIndex();
            oc.DownstreamPageOffset = UTIL_SEND_PAGES;
            if (VmbusPost(&oc, sizeof(oc))) {
                s->State = U_WAIT_OPEN;
            }
            return TRUE;
        }
    }
    return FALSE;
}

BOOLEAN UtilOnOpenResult(const VMBUS_OPEN_RESULT *m)
{
    UTIL_SVC *s = ByRelId(m->ChildRelId);
    if (s == NULL || s->State != U_WAIT_OPEN) {
        return FALSE;
    }
    if (m->Status != 0) {
        HVLOG(0, ("hvxp: %s: open failed (0x%lX)\n", s->Name, m->Status));
        /* leave the GPADL to the host; it is released with the channel */
        s->State = U_WAIT_GPADL;    /* parked until rescind / unload */
        return TRUE;
    }
    s->State = U_OPEN;
    HVLOG(1, ("hvxp: %s: channel open\n", s->Name));
    if (s->Kind == KIND_MOUSE) {
        MouOnOpen(s);
    }
    return TRUE;
}

BOOLEAN UtilOnRescind(ULONG RelId)
{
    UTIL_SVC *s = ByRelId(RelId);
    VMBUS_RELID_MSG m;

    if (s == NULL) {
        return FALSE;
    }
    HVLOG(1, ("hvxp: %s: channel rescinded by host\n", s->Name));
    FreeSvc(s, TRUE);
    RtlZeroMemory(&m, sizeof(m));
    m.Header.MessageType = CHANNELMSG_RELID_RELEASED;
    m.ChildRelId = RelId;
    VmbusPost(&m, sizeof(m));
    return TRUE;
}

/* Returns TRUE if any packet was handled. */
BOOLEAN UtilPoll(VOID)
{
    ULONG i;
    BOOLEAN busy = FALSE;
    for (i = 0; i < SVC_COUNT; i++) {
        if (g_Svc[i].State == U_PENDING &&
            (!g_Svc[i].NeedRelay || HvsListeners() > 0)) {
            OpenSvc(&g_Svc[i]);
        }
        /* mouse input does not make the polling thread spin */
        if (g_Svc[i].State == U_OPEN && ReadChannel(&g_Svc[i]) &&
            g_Svc[i].Kind != KIND_MOUSE) {
            busy = TRUE;
        }
    }
    return busy;
}

VOID UtilShutdown(BOOLEAN HostDone)
{
    ULONG i;
    FcopyCleanup();
    for (i = 0; i < SVC_COUNT; i++) {
        if (g_Svc[i].State != U_FREE) {
            HVLOG(2, ("hvxp: %s: %lu messages handled\n", g_Svc[i].Name, g_Svc[i].Count));
            FreeSvc(&g_Svc[i], HostDone);
        }
    }
}
