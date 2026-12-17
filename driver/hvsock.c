/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * hvsock.c - Hyper-V socket connections from the host (milestones 3-4).
 *
 * With "EnhancedSessionTransportType HvSocket", VMConnect connects to the
 * guest's RDP service: the host offers a VMBus channel whose interface type
 * is the vsock port-3389 service GUID 00000D3D-FACB-11E6-BD58-64006A7986D3,
 * with the TLNPI (hv_sock) flag and conn_from_host = 1.
 *
 * Design (all VMBus work happens in the polling thread, under g_Lock):
 *   - offer      -> GPADL_HEADER -> GPADL_CREATED -> OPENCHANNEL -> OPEN
 *   - inbound ring  -> RxBuf (64 KB)   -> user mode READ
 *   - user WRITE    -> TxBuf (64 KB)   -> outbound ring
 *   - user SHUTDOWN -> FIN packet (data_size 0) after TxBuf drains
 *   - user CLOSE    -> FIN (if not sent), then CLOSECHANNEL + GPADL_TEARDOWN
 *   - host FIN      -> READ returns end-of-file once RxBuf is empty
 *   - rescind       -> RELID_RELEASED (always, like Linux)
 * Offers are only accepted while user mode has \\.\HvSock open (relay running).
 *
 * Reference: Linux net/vmw_vsock/hyperv_transport.c, drivers/hv/channel.c,
 *            drivers/hv/ring_buffer.c
 */
#include "hvsock.h"

#define HVS_SEND_PAGES      6           /* incl. 1 header page (Linux default) */
#define HVS_RECV_PAGES      6
#define HVS_RING_PAGES      (HVS_SEND_PAGES + HVS_RECV_PAGES)
#define RING_DATA_SIZE      ((HVS_SEND_PAGES - 1) * PAGE_SIZE)   /* same both ways */
#define HVS_MAX_CHANNELS    8
#define HVS_BUF_SIZE        (64 * 1024)
#define HVS_SEND_CHUNK      (PAGE_SIZE - 8)     /* Linux HVS_SEND_BUF_SIZE */
#define HVS_FIN_WAIT_MS     2000

#define VM_PKT_DATA_INBAND  6
#define VMPIPE_PKT_DATA     1
#define PKT_OVERHEAD        (16 + 8 + 8)        /* desc + pipe hdr + trailer */

#include <pshpack1.h>
typedef struct _HV_RING_HEADER {
    volatile ULONG WriteIndex;      /* byte offset into the data area */
    volatile ULONG ReadIndex;
    volatile ULONG InterruptMask;
    volatile ULONG PendingSendSize;
    ULONG          Reserved1[12];
    volatile ULONG FeatureBits;     /* bit0: pending_send_sz supported */
} HV_RING_HEADER;                   /* data starts at +PAGE_SIZE */

typedef struct _VMPACKET_DESCRIPTOR {
    USHORT  Type;
    USHORT  Offset8;
    USHORT  Len8;
    USHORT  Flags;
    ULONG64 TransactionId;
} VMPACKET_DESCRIPTOR;              /* 16 bytes */

typedef struct _VMPIPE_HEADER {
    ULONG   PacketType;             /* 1 = data */
    ULONG   DataSize;               /* 0 = FIN */
} VMPIPE_HEADER;
#include <poppack.h>

typedef enum _HVS_STATE {
    HVS_FREE = 0,
    HVS_WAIT_GPADL,
    HVS_WAIT_OPEN,
    HVS_OPEN,
    HVS_WAIT_TEARDOWN,
    HVS_DEAD                        /* channel gone, user still holds the Id */
} HVS_STATE;

typedef struct _HVS_CHAN {
    HVS_STATE State;
    ULONG     RelId;
    ULONG     ConnId;               /* for HvSignalEvent */
    ULONG     Gpadl;
    PUCHAR    Ring;                 /* HVS_RING_PAGES contiguous pages */
    BOOLEAN   Accepted;             /* handed to user mode */
    BOOLEAN   UserShutdown;         /* user wants FIN sent */
    BOOLEAN   UserClosed;           /* user released the Id */
    BOOLEAN   PeerFin;              /* host sent FIN / channel gone */
    BOOLEAN   FinSent;
    LONGLONG  FinTime;              /* interrupt time when FIN was sent */
    PUCHAR    RxBuf;
    ULONG     RxHead, RxCount;
    PUCHAR    TxBuf;
    ULONG     TxHead, TxCount;
    ULONG     RxTotal, TxTotal;
} HVS_CHAN;

static FAST_MUTEX g_Lock;
static HVS_CHAN   g_Chan[HVS_MAX_CHANNELS];
static USHORT     g_Gen[HVS_MAX_CHANNELS];      /* survives slot reuse */
static KEVENT     g_RxEvent[HVS_MAX_CHANNELS];  /* data / EOF available */
static KEVENT     g_TxEvent[HVS_MAX_CHANNELS];  /* TxBuf space available */
static KEVENT     g_AcceptEvent;
static volatile LONG g_Listeners = 0;
static ULONG      g_NextGpadl = 0xE1E10;        /* same start value as Linux */
static BOOLEAN    g_WarnedNoListener = FALSE;

/* vsock port 3389 (0x0D3D) in the Linux/Hyper-V vsock template GUID */
static const GUID g_RdpService =
    {0x00000D3D, 0xFACB, 0x11E6, {0xBD, 0x58, 0x64, 0x00, 0x6A, 0x79, 0x86, 0xD3}};

/* ---- helpers ---------------------------------------------------------- */

#define SLOT(c)        ((ULONG)((c) - g_Chan))
#define OUT_RING(c)    ((HV_RING_HEADER *)(c)->Ring)
#define OUT_DATA(c)    ((c)->Ring + PAGE_SIZE)
#define IN_RING(c)     ((HV_RING_HEADER *)((c)->Ring + HVS_SEND_PAGES * PAGE_SIZE))
#define IN_DATA(c)     ((c)->Ring + (HVS_SEND_PAGES + 1) * PAGE_SIZE)

static ULONG MakeId(HVS_CHAN *c) { return (SLOT(c) + 1) | ((ULONG)g_Gen[SLOT(c)] << 16); }

static HVS_CHAN *Lookup(ULONG Id)   /* g_Lock held */
{
    ULONG slot = (Id & 0xFFFF) - 1;
    if (slot >= HVS_MAX_CHANNELS || (Id >> 16) != g_Gen[slot] ||
        g_Chan[slot].State == HVS_FREE || !g_Chan[slot].Accepted ||
        g_Chan[slot].UserClosed) {
        return NULL;
    }
    return &g_Chan[slot];
}

static HVS_CHAN *FindByRelId(ULONG RelId)
{
    ULONG i;
    for (i = 0; i < HVS_MAX_CHANNELS; i++) {
        if (g_Chan[i].State != HVS_FREE && g_Chan[i].State != HVS_DEAD &&
            g_Chan[i].RelId == RelId) {
            return &g_Chan[i];
        }
    }
    return NULL;
}

static HVS_CHAN *FindByGpadl(ULONG Gpadl)
{
    ULONG i;
    for (i = 0; i < HVS_MAX_CHANNELS; i++) {
        if (g_Chan[i].State != HVS_FREE && g_Chan[i].State != HVS_DEAD &&
            g_Chan[i].Gpadl == Gpadl) {
            return &g_Chan[i];
        }
    }
    return NULL;
}

static VOID FreeRing(HVS_CHAN *c)
{
    if (c->Ring != NULL) {
        MmFreeContiguousMemory(c->Ring);
        c->Ring = NULL;
    }
}

static VOID FreeSlot(HVS_CHAN *c)
{
    ULONG s = SLOT(c);
    FreeRing(c);
    if (c->RxBuf) { ExFreePool(c->RxBuf); }
    if (c->TxBuf) { ExFreePool(c->TxBuf); }
    RtlZeroMemory(c, sizeof(*c));
    KeSetEvent(&g_RxEvent[s], IO_NO_INCREMENT, FALSE);   /* wake stale waiters */
    KeSetEvent(&g_TxEvent[s], IO_NO_INCREMENT, FALSE);
}

/* Channel is gone from the host side: keep the slot if user mode holds it. */
static VOID ChannelGone(HVS_CHAN *c)
{
    ULONG s = SLOT(c);
    FreeRing(c);
    c->PeerFin = TRUE;
    if (c->Accepted && !c->UserClosed) {
        c->State = HVS_DEAD;
        KeSetEvent(&g_RxEvent[s], IO_NO_INCREMENT, FALSE);
        KeSetEvent(&g_TxEvent[s], IO_NO_INCREMENT, FALSE);
    } else {
        FreeSlot(c);
    }
}

static VOID SendRelIdMsg(ULONG Type, ULONG RelId)
{
    VMBUS_RELID_MSG m;
    RtlZeroMemory(&m, sizeof(m));
    m.Header.MessageType = Type;
    m.ChildRelId = RelId;
    VmbusPost(&m, sizeof(m));
}

static VOID SignalHost(HVS_CHAN *c)
{
    /* Dedicated-interrupt channel: HvSignalEvent(connection id, flag 0) */
    HvDoFastHypercall(HVCALL_SIGNAL_EVENT, c->ConnId, 0);
}

static VOID RingRead(const UCHAR *Data, ULONG Off, PVOID Dst, ULONG Len)
{
    ULONG first;
    Off %= RING_DATA_SIZE;
    first = RING_DATA_SIZE - Off;
    if (first >= Len) {
        RtlCopyMemory(Dst, Data + Off, Len);
    } else {
        RtlCopyMemory(Dst, Data + Off, first);
        RtlCopyMemory((PUCHAR)Dst + first, Data, Len - first);
    }
}

static ULONG RingWrite(PUCHAR Data, ULONG Off, const VOID *Src, ULONG Len)
{
    ULONG first = RING_DATA_SIZE - Off;
    if (first >= Len) {
        RtlCopyMemory(Data + Off, Src, Len);
    } else {
        RtlCopyMemory(Data + Off, Src, first);
        RtlCopyMemory(Data, (const UCHAR *)Src + first, Len - first);
    }
    return (Off + Len) % RING_DATA_SIZE;
}

static VOID HexDump(const UCHAR *p, ULONG n)
{
    ULONG i, j, k;
    char line[16 * 3 + 1];
    static const char hx[] = "0123456789ABCDEF";

    for (i = 0; i < n; i += 16) {
        k = 0;
        for (j = i; j < n && j < i + 16; j++) {
            line[k++] = hx[p[j] >> 4];
            line[k++] = hx[p[j] & 15];
            line[k++] = ' ';
        }
        line[k] = '\0';
        HVLOG(2, ("hvxp:     %04lX: %s\n", i, line));
    }
}

/* Start closing an open channel from our side: CLOSECHANNEL + GPADL_TEARDOWN */
static VOID CloseChan(HVS_CHAN *c, const char *Why)
{
    VMBUS_GPADL_TEARDOWN td;

    HVLOG(1, ("hvxp: hvsock relid=%lu closing (%s), rx %lu / tx %lu bytes\n",
             c->RelId, Why, c->RxTotal, c->TxTotal));
    SendRelIdMsg(CHANNELMSG_CLOSECHANNEL, c->RelId);

    RtlZeroMemory(&td, sizeof(td));
    td.Header.MessageType = CHANNELMSG_GPADL_TEARDOWN;
    td.ChildRelId = c->RelId;
    td.Gpadl = c->Gpadl;
    VmbusPost(&td, sizeof(td));
    c->State = HVS_WAIT_TEARDOWN;
}

/* ---- init / listener --------------------------------------------------- */

VOID HvsInit(VOID)
{
    ULONG i;
    ExInitializeFastMutex(&g_Lock);
    RtlZeroMemory(g_Chan, sizeof(g_Chan));
    for (i = 0; i < HVS_MAX_CHANNELS; i++) {
        KeInitializeEvent(&g_RxEvent[i], NotificationEvent, FALSE);
        KeInitializeEvent(&g_TxEvent[i], NotificationEvent, FALSE);
    }
    KeInitializeEvent(&g_AcceptEvent, NotificationEvent, FALSE);
}

LONG HvsListeners(VOID)
{
    return g_Listeners;
}

VOID HvsListenerAdd(LONG Delta)
{
    LONG n = InterlockedExchangeAdd((LONG *)&g_Listeners, Delta) + Delta;
    if (n > 0) {
        g_WarnedNoListener = FALSE;
    }
}

/* ---- message handlers -------------------------------------------------- */

BOOLEAN HvsOnOffer(const VMBUS_OFFER_CHANNEL *o)
{
    const VMBUS_CHANNEL_OFFER *f = &o->Offer;
    HVS_CHAN *c = NULL;
    VMBUS_GPADL_HEADER gh;
    PHYSICAL_ADDRESS highest;
    ULONG i, size;

    if ((f->ChannelFlags & VMBUS_CHANNEL_TLNPI_PROVIDER_OFFER) == 0) {
        return FALSE;
    }
    if (RtlCompareMemory(&f->InterfaceType, &g_RdpService, sizeof(GUID)) != sizeof(GUID) ||
        !f->UserDefined[4] /* conn_from_host */) {
        HVLOG(2, ("hvxp: hvsock offer relid=%lu for another service (%08lX), ignored\n",
                 o->ChildRelId, f->InterfaceType.Data1));
        return TRUE;
    }
    if (g_Listeners <= 0) {
        if (!g_WarnedNoListener) {
            HVLOG(1, ("hvxp: hvsock RDP offers ignored: hvrelay.exe is not running\n"));
            g_WarnedNoListener = TRUE;
        }
        return TRUE;   /* host rescinds and retries; we release the relid then */
    }

    ExAcquireFastMutex(&g_Lock);
    for (i = 0; i < HVS_MAX_CHANNELS; i++) {
        if (g_Chan[i].State == HVS_FREE) {
            c = &g_Chan[i];
            break;
        }
    }
    if (c == NULL) {
        ExReleaseFastMutex(&g_Lock);
        HVLOG(0, ("hvxp: hvsock offer relid=%lu: no free slot, ignored\n", o->ChildRelId));
        return TRUE;
    }

    highest.QuadPart = 0xFFFFFFFF;
    c->Ring  = (PUCHAR)MmAllocateContiguousMemory(HVS_RING_PAGES * PAGE_SIZE, highest);
    c->RxBuf = (PUCHAR)ExAllocatePoolWithTag(NonPagedPool, HVS_BUF_SIZE, 'xRvH');
    c->TxBuf = (PUCHAR)ExAllocatePoolWithTag(NonPagedPool, HVS_BUF_SIZE, 'xTvH');
    if (c->Ring == NULL || c->RxBuf == NULL || c->TxBuf == NULL) {
        HVLOG(0, ("hvxp: hvsock offer relid=%lu: out of memory\n", o->ChildRelId));
        FreeSlot(c);
        ExReleaseFastMutex(&g_Lock);
        return TRUE;
    }
    RtlZeroMemory(c->Ring, HVS_RING_PAGES * PAGE_SIZE);
    g_Gen[SLOT(c)]++;
    c->RelId  = o->ChildRelId;
    c->ConnId = o->ConnectionId;
    c->Gpadl  = g_NextGpadl++;
    KeClearEvent(&g_RxEvent[SLOT(c)]);
    KeClearEvent(&g_TxEvent[SLOT(c)]);

    /* One GPADL covering both rings (send first, then receive). */
    RtlZeroMemory(&gh, sizeof(gh));
    gh.Header.MessageType = CHANNELMSG_GPADL_HEADER;
    gh.ChildRelId  = c->RelId;
    gh.Gpadl       = c->Gpadl;
    gh.RangeCount  = 1;
    gh.RangeBufLen = (USHORT)(8 + 8 * HVS_RING_PAGES);
    gh.ByteCount   = HVS_RING_PAGES * PAGE_SIZE;
    gh.ByteOffset  = 0;
    for (i = 0; i < HVS_RING_PAGES; i++) {
        gh.PfnArray[i] =
            (ULONG64)MmGetPhysicalAddress(c->Ring + i * PAGE_SIZE).QuadPart >> PAGE_SHIFT;
    }
    size = FIELD_OFFSET(VMBUS_GPADL_HEADER, PfnArray) + 8 * HVS_RING_PAGES;

    HVLOG(2, ("hvxp: hvsock RDP connection offered: relid=%lu conn=%lu\n",
             c->RelId, c->ConnId));
    if (!VmbusPost(&gh, size)) {
        FreeSlot(c);
    } else {
        c->State = HVS_WAIT_GPADL;
    }
    ExReleaseFastMutex(&g_Lock);
    return TRUE;
}

VOID HvsOnGpadlCreated(const VMBUS_GPADL_CREATED *m)
{
    HVS_CHAN *c;
    VMBUS_OPEN_CHANNEL oc;

    ExAcquireFastMutex(&g_Lock);
    c = FindByGpadl(m->Gpadl);
    if (c == NULL || c->State != HVS_WAIT_GPADL) {
        HVLOG(1, ("hvxp: GPADL_CREATED for unknown gpadl 0x%lX\n", m->Gpadl));
    } else if (m->CreationStatus != 0) {
        HVLOG(0, ("hvxp: hvsock relid=%lu GPADL failed, status 0x%lX\n",
                 c->RelId, m->CreationStatus));
        FreeSlot(c);
    } else {
        RtlZeroMemory(&oc, sizeof(oc));
        oc.Header.MessageType   = CHANNELMSG_OPENCHANNEL;
        oc.ChildRelId           = c->RelId;
        oc.OpenId               = c->RelId;
        oc.RingBufferGpadl      = c->Gpadl;
        oc.TargetVp             = VmbusVpIndex();
        oc.DownstreamPageOffset = HVS_SEND_PAGES;
        if (VmbusPost(&oc, sizeof(oc))) {
            c->State = HVS_WAIT_OPEN;
        } else {
            CloseChan(c, "OPENCHANNEL post failed");
        }
    }
    ExReleaseFastMutex(&g_Lock);
}

VOID HvsOnOpenResult(const VMBUS_OPEN_RESULT *m)
{
    HVS_CHAN *c;

    ExAcquireFastMutex(&g_Lock);
    c = FindByRelId(m->ChildRelId);
    if (c == NULL || c->State != HVS_WAIT_OPEN) {
        HVLOG(1, ("hvxp: OPENCHANNEL_RESULT for unknown relid %lu\n", m->ChildRelId));
    } else if (m->Status != 0) {
        HVLOG(0, ("hvxp: hvsock relid=%lu open FAILED, status 0x%lX\n", c->RelId, m->Status));
        CloseChan(c, "open failed");
    } else {
        c->State = HVS_OPEN;
        KeSetEvent(&g_AcceptEvent, IO_NO_INCREMENT, FALSE);
        HVLOG(2, ("hvxp: hvsock relid=%lu OPEN\n", c->RelId));
    }
    ExReleaseFastMutex(&g_Lock);
}

VOID HvsOnGpadlTorndown(const VMBUS_GPADL_TORNDOWN *m)
{
    HVS_CHAN *c;

    ExAcquireFastMutex(&g_Lock);
    c = FindByGpadl(m->Gpadl);
    if (c != NULL && c->State == HVS_WAIT_TEARDOWN) {
        HVLOG(2, ("hvxp: hvsock relid=%lu closed\n", c->RelId));
        ChannelGone(c);      /* RELID_RELEASED follows when the host rescinds */
    }
    ExReleaseFastMutex(&g_Lock);
}

VOID HvsOnRescind(ULONG RelId)
{
    HVS_CHAN *c;

    ExAcquireFastMutex(&g_Lock);
    c = FindByRelId(RelId);
    if (c != NULL) {
        if (c->State == HVS_OPEN) {
            HVLOG(1, ("hvxp: hvsock relid=%lu rescinded by host, rx %lu / tx %lu bytes\n",
                     RelId, c->RxTotal, c->TxTotal));
            SendRelIdMsg(CHANNELMSG_CLOSECHANNEL, RelId);
        }
        /* After a rescind the host no longer uses the ring (Linux frees it too). */
        ChannelGone(c);
    }
    SendRelIdMsg(CHANNELMSG_RELID_RELEASED, RelId);
    ExReleaseFastMutex(&g_Lock);
}

/* ---- data path (polling thread, g_Lock held) -------------------------- */

static BOOLEAN ReadRing(HVS_CHAN *c)
{
    HV_RING_HEADER *in = IN_RING(c);
    PUCHAR data = IN_DATA(c);
    VMPACKET_DESCRIPTOR d;
    VMPIPE_HEADER ph;
    ULONG r, w, avail, pktLen, off, n, pos, first;
    BOOLEAN consumed = FALSE, wake = FALSE;

    for (;;) {
        r = in->ReadIndex;
        w = in->WriteIndex;
        KeMemoryBarrier();
        if (r == w || r >= RING_DATA_SIZE || w >= RING_DATA_SIZE) {
            break;
        }
        avail = (w > r) ? (w - r) : (RING_DATA_SIZE - r + w);
        if (avail < sizeof(d) + 8) {
            break;
        }
        RingRead(data, r, &d, sizeof(d));
        pktLen = (ULONG)d.Len8 * 8;
        off    = (ULONG)d.Offset8 * 8;
        if (pktLen < sizeof(d) || pktLen + 8 > avail || off > pktLen) {
            HVLOG(0, ("hvxp: hvsock relid=%lu bad packet (len %lu off %lu avail %lu)\n",
                     c->RelId, pktLen, off, avail));
            break;
        }

        if (d.Type == VM_PKT_DATA_INBAND && pktLen >= off + sizeof(ph)) {
            RingRead(data, r + off, &ph, sizeof(ph));
            n = ph.DataSize;
            if (n == 0) {
                if (!c->PeerFin) {
                    HVLOG(2, ("hvxp: hvsock relid=%lu host sent FIN\n", c->RelId));
                }
                c->PeerFin = TRUE;
                wake = TRUE;
            } else if (n <= pktLen - off - sizeof(ph)) {
                if (n > HVS_BUF_SIZE - c->RxCount) {
                    break;          /* no room: leave the packet in the ring */
                }
                /* copy into the circular RxBuf (may wrap) */
                pos = (c->RxHead + c->RxCount) % HVS_BUF_SIZE;
                first = HVS_BUF_SIZE - pos;
                if (first >= n) {
                    RingRead(data, r + off + sizeof(ph), c->RxBuf + pos, n);
                } else {
                    RingRead(data, r + off + sizeof(ph), c->RxBuf + pos, first);
                    RingRead(data, r + off + sizeof(ph) + first, c->RxBuf, n - first);
                }
                if (c->RxTotal == 0) {
                    HVLOG(2, ("hvxp: hvsock relid=%lu first data from host (%lu bytes):\n",
                             c->RelId, n));
                    if (g_LogLevel >= 2) {
                        HexDump(c->RxBuf + pos, first < n ? first : n);
                    }
                }
                c->RxCount += n;
                c->RxTotal += n;
                wake = TRUE;
            }
        }

        /* Consume packet + 8-byte trailer. */
        KeMemoryBarrier();
        in->ReadIndex = (r + pktLen + 8) % RING_DATA_SIZE;
        consumed = TRUE;
    }

    /* Flow control: the host may be waiting for free space. */
    if (consumed && (in->FeatureBits & 1) && in->PendingSendSize != 0) {
        SignalHost(c);
    }
    if (wake) {
        KeSetEvent(&g_RxEvent[SLOT(c)], IO_NO_INCREMENT, FALSE);
    }
    return consumed;
}

static ULONG OutFree(HV_RING_HEADER *out)
{
    ULONG r = out->ReadIndex, w = out->WriteIndex;
    return (w >= r) ? (RING_DATA_SIZE - (w - r)) : (r - w);
}

/* Write one hv_sock packet (Len may be 0 = FIN). Caller checked the space. */
static VOID WritePacket(HVS_CHAN *c, ULONG Len)
{
    HV_RING_HEADER *out = OUT_RING(c);
    PUCHAR data = OUT_DATA(c);
    VMPACKET_DESCRIPTOR d;
    VMPIPE_HEADER ph;
    ULONG64 zero = 0, trailer;
    ULONG aligned = (Len + 7) & ~7UL;
    ULONG w, oldW, first;

    d.Type          = VM_PKT_DATA_INBAND;
    d.Offset8       = sizeof(d) / 8;
    d.Len8          = (USHORT)((sizeof(d) + sizeof(ph) + aligned) / 8);
    d.Flags         = 0;
    d.TransactionId = 0;
    ph.PacketType   = VMPIPE_PKT_DATA;
    ph.DataSize     = Len;

    oldW = w = out->WriteIndex;
    w = RingWrite(data, w, &d, sizeof(d));
    w = RingWrite(data, w, &ph, sizeof(ph));
    if (Len > 0) {
        first = HVS_BUF_SIZE - c->TxHead;
        if (first >= Len) {
            w = RingWrite(data, w, c->TxBuf + c->TxHead, Len);
        } else {
            w = RingWrite(data, w, c->TxBuf + c->TxHead, first);
            w = RingWrite(data, w, c->TxBuf, Len - first);
        }
    }
    if (aligned > Len) {
        w = RingWrite(data, w, &zero, aligned - Len);
    }
    trailer = (ULONG64)oldW << 32;
    w = RingWrite(data, w, &trailer, sizeof(trailer));

    KeMemoryBarrier();
    out->WriteIndex = w;
}

static BOOLEAN WriteRing(HVS_CHAN *c)
{
    HV_RING_HEADER *out = OUT_RING(c);
    ULONG free, chunk;
    BOOLEAN wrote = FALSE;

    while (c->TxCount > 0) {
        free = OutFree(out);
        if (free <= PKT_OVERHEAD + 8) {
            break;
        }
        chunk = c->TxCount;
        if (chunk > HVS_SEND_CHUNK) {
            chunk = HVS_SEND_CHUNK;
        }
        if (PKT_OVERHEAD + ((chunk + 7) & ~7UL) >= free) {
            chunk = (free - PKT_OVERHEAD - 8) & ~7UL;   /* fit what we can */
            if (chunk == 0) {
                break;
            }
        }
        if (c->TxTotal == 0) {
            HVLOG(2, ("hvxp: hvsock relid=%lu first data to host (%lu bytes)\n",
                     c->RelId, chunk));
        }
        WritePacket(c, chunk);
        c->TxHead   = (c->TxHead + chunk) % HVS_BUF_SIZE;
        c->TxCount -= chunk;
        c->TxTotal += chunk;
        wrote = TRUE;
    }

    if (c->TxCount == 0 && (c->UserShutdown || c->UserClosed) && !c->FinSent &&
        OutFree(out) > PKT_OVERHEAD) {
        WritePacket(c, 0);
        c->FinSent = TRUE;
        c->FinTime = KeQueryInterruptTime();
        wrote = TRUE;
        HVLOG(2, ("hvxp: hvsock relid=%lu FIN sent to host\n", c->RelId));
    }

    if (wrote) {
        KeSetEvent(&g_TxEvent[SLOT(c)], IO_NO_INCREMENT, FALSE);
        if (out->InterruptMask == 0) {
            SignalHost(c);
        }
    }
    return wrote;
}

/* Returns TRUE if any data moved (the polling thread then stays "hot"). */
BOOLEAN HvsPoll(VOID)
{
    ULONG i;
    HVS_CHAN *c;
    LONGLONG waited;
    BOOLEAN busy = FALSE;

    ExAcquireFastMutex(&g_Lock);
    for (i = 0; i < HVS_MAX_CHANNELS; i++) {
        c = &g_Chan[i];
        if (g_Listeners <= 0 && c->State != HVS_FREE && !c->UserClosed) {
            /* relay not running (or exited): close what nobody will use */
            c->UserClosed = TRUE;
        }
        if (c->State == HVS_OPEN) {
            if (ReadRing(c)) {
                busy = TRUE;
            }
            if (WriteRing(c)) {
                busy = TRUE;
            }
            if (c->UserClosed && c->FinSent) {
                waited = (KeQueryInterruptTime() - c->FinTime) / 10000;
                if (c->PeerFin || waited >= HVS_FIN_WAIT_MS) {
                    CloseChan(c, c->PeerFin ? "both sides closed" : "FIN timeout");
                }
            }
        } else if (c->State == HVS_DEAD && c->UserClosed) {
            FreeSlot(c);
        }
    }
    ExReleaseFastMutex(&g_Lock);
    return busy;
}

VOID HvsShutdown(BOOLEAN HostDone)
{
    ULONG i;
    ExAcquireFastMutex(&g_Lock);
    for (i = 0; i < HVS_MAX_CHANNELS; i++) {
        if (g_Chan[i].State != HVS_FREE) {
            if (!HostDone) {
                g_Chan[i].Ring = NULL;  /* host may still touch it: leak */
            }
            FreeSlot(&g_Chan[i]);
        }
    }
    KeSetEvent(&g_AcceptEvent, IO_NO_INCREMENT, FALSE);
    ExReleaseFastMutex(&g_Lock);
}

/* ---- user-mode interface ---------------------------------------------- */

static VOID WaitMs(PKEVENT Ev, ULONG Ms)
{
    LARGE_INTEGER t;
    t.QuadPart = -10000 * (LONGLONG)Ms;
    KeWaitForSingleObject(Ev, Executive, KernelMode, FALSE, &t);
}

NTSTATUS HvsAccept(ULONG TimeoutMs, PULONG Id)
{
    ULONG i, pass;

    *Id = 0;
    for (pass = 0; pass < 2; pass++) {
        ExAcquireFastMutex(&g_Lock);
        for (i = 0; i < HVS_MAX_CHANNELS; i++) {
            if (g_Chan[i].State == HVS_OPEN && !g_Chan[i].Accepted) {
                g_Chan[i].Accepted = TRUE;
                *Id = MakeId(&g_Chan[i]);
                HVLOG(1, ("hvxp: hvsock relid=%lu accepted by relay (id 0x%lX)\n",
                         g_Chan[i].RelId, *Id));
                ExReleaseFastMutex(&g_Lock);
                return STATUS_SUCCESS;
            }
        }
        KeClearEvent(&g_AcceptEvent);
        ExReleaseFastMutex(&g_Lock);
        if (pass == 0) {
            WaitMs(&g_AcceptEvent, TimeoutMs);
        }
    }
    return STATUS_SUCCESS;      /* timeout: Id = 0 */
}

NTSTATUS HvsRead(ULONG Id, PVOID Buf, ULONG Len, ULONG TimeoutMs, PULONG Got)
{
    HVS_CHAN *c;
    ULONG n, first, pass, slot = (Id & 0xFFFF) - 1;

    *Got = 0;
    for (pass = 0; pass < 2; pass++) {
        ExAcquireFastMutex(&g_Lock);
        c = Lookup(Id);
        if (c == NULL) {
            ExReleaseFastMutex(&g_Lock);
            return STATUS_INVALID_HANDLE;
        }
        if (c->RxCount > 0) {
            n = c->RxCount < Len ? c->RxCount : Len;
            first = HVS_BUF_SIZE - c->RxHead;
            if (first >= n) {
                RtlCopyMemory(Buf, c->RxBuf + c->RxHead, n);
            } else {
                RtlCopyMemory(Buf, c->RxBuf + c->RxHead, first);
                RtlCopyMemory((PUCHAR)Buf + first, c->RxBuf, n - first);
            }
            c->RxHead = (c->RxHead + n) % HVS_BUF_SIZE;
            c->RxCount -= n;
            ExReleaseFastMutex(&g_Lock);
            VmbusKick();            /* resume draining the ring if it was full */
            *Got = n;
            return STATUS_SUCCESS;
        }
        if (c->PeerFin || c->State != HVS_OPEN) {
            ExReleaseFastMutex(&g_Lock);
            return STATUS_END_OF_FILE;
        }
        KeClearEvent(&g_RxEvent[slot]);
        ExReleaseFastMutex(&g_Lock);
        if (pass == 0) {
            WaitMs(&g_RxEvent[slot], TimeoutMs);
        }
    }
    return STATUS_SUCCESS;      /* timeout: 0 bytes */
}

NTSTATUS HvsWrite(ULONG Id, const VOID *Buf, ULONG Len, ULONG TimeoutMs, PULONG Put)
{
    HVS_CHAN *c;
    ULONG n, pos, first, pass, slot = (Id & 0xFFFF) - 1;

    *Put = 0;
    for (pass = 0; pass < 2; pass++) {
        ExAcquireFastMutex(&g_Lock);
        c = Lookup(Id);
        if (c == NULL) {
            ExReleaseFastMutex(&g_Lock);
            return STATUS_INVALID_HANDLE;
        }
        if (c->State != HVS_OPEN || c->UserShutdown) {
            ExReleaseFastMutex(&g_Lock);
            return STATUS_END_OF_FILE;
        }
        if (c->TxCount < HVS_BUF_SIZE) {
            n = HVS_BUF_SIZE - c->TxCount;
            if (n > Len) {
                n = Len;
            }
            pos = (c->TxHead + c->TxCount) % HVS_BUF_SIZE;
            first = HVS_BUF_SIZE - pos;
            if (first >= n) {
                RtlCopyMemory(c->TxBuf + pos, Buf, n);
            } else {
                RtlCopyMemory(c->TxBuf + pos, Buf, first);
                RtlCopyMemory(c->TxBuf, (const UCHAR *)Buf + first, n - first);
            }
            c->TxCount += n;
            ExReleaseFastMutex(&g_Lock);
            VmbusKick();
            *Put = n;
            return STATUS_SUCCESS;
        }
        KeClearEvent(&g_TxEvent[slot]);
        ExReleaseFastMutex(&g_Lock);
        if (pass == 0) {
            WaitMs(&g_TxEvent[slot], TimeoutMs);
        }
    }
    return STATUS_SUCCESS;      /* timeout: 0 bytes */
}

NTSTATUS HvsShutdownSend(ULONG Id)
{
    HVS_CHAN *c;
    ExAcquireFastMutex(&g_Lock);
    c = Lookup(Id);
    if (c != NULL) {
        c->UserShutdown = TRUE;
    }
    ExReleaseFastMutex(&g_Lock);
    VmbusKick();
    return c != NULL ? STATUS_SUCCESS : STATUS_INVALID_HANDLE;
}

NTSTATUS HvsClose(ULONG Id)
{
    HVS_CHAN *c;
    ExAcquireFastMutex(&g_Lock);
    c = Lookup(Id);
    if (c != NULL) {
        c->UserClosed = TRUE;
        HVLOG(2, ("hvxp: hvsock relid=%lu released by relay\n", c->RelId));
        if (c->State == HVS_DEAD) {
            FreeSlot(c);
        }
    }
    ExReleaseFastMutex(&g_Lock);
    VmbusKick();
    return c != NULL ? STATUS_SUCCESS : STATUS_INVALID_HANDLE;
}
