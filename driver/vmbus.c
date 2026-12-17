/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * vmbus.c - Connect to the VMBus, request channel offers and log them.
 *
 * Milestone 2 flow:
 *   INITIATE_CONTACT (try versions 4.1, 4.0, 3.0) -> VERSION_RESPONSE
 *   REQUESTOFFERS -> OFFERCHANNEL x N -> ALLOFFERS_DELIVERED
 *   background thread keeps polling and logs anything that arrives later
 *   (e.g. Hyper-V socket offers when VMConnect tries an enhanced session)
 *   on unload: UNLOAD -> UNLOAD_RESPONSE
 *
 * Reference: Linux drivers/hv/connection.c (vmbus_connect, vmbus_negotiate_version)
 *            Linux drivers/hv/channel_mgmt.c (vmbus_onoffer, vmbus_initiate_unload)
 */
#include "hvsock.h"
#include "util.h"

#define POLL_INTERVAL_MS    2       /* timer resolution is raised to 1 ms */
#define HOT_WINDOW_MS       30      /* keep spinning this long after the last activity */

static PVOID   g_IntPage      = NULL;   /* interrupt page (recv/send halves) */
static PVOID   g_MonitorPage1 = NULL;
static PVOID   g_MonitorPage2 = NULL;
static BOOLEAN g_Connected    = FALSE;
static ULONG   g_Version      = 0;
static ULONG   g_OfferCount   = 0;
static ULONG   g_VpIndex      = 0;

static KEVENT  g_StopEvent;
static KEVENT  g_KickEvent;
static PVOID   g_PollThread   = NULL;   /* PETHREAD */
static BOOLEAN g_Polling      = FALSE;

/* ---- Known device GUIDs (names are for logging only) ----------------- */

typedef struct _KNOWN_GUID {
    GUID        Guid;
    const char *Name;
} KNOWN_GUID;

static const KNOWN_GUID g_Known[] = {
    { {0x57164f39,0x9115,0x4e78,{0xab,0x55,0x38,0x2f,0x3b,0xd5,0x42,0x2d}}, "Heartbeat" },
    { {0x0e0b6031,0x5213,0x4934,{0x81,0x8b,0x38,0xd9,0x0c,0xed,0x39,0xdb}}, "Shutdown" },
    { {0x9527e630,0xd0ae,0x497b,{0xad,0xce,0xe8,0x0a,0xb0,0x17,0x5c,0xaf}}, "Time Sync" },
    { {0xa9a0f4e7,0x5a45,0x4d96,{0xb8,0x27,0x8a,0x84,0x1e,0x8c,0x03,0xe6}}, "KVP (Data Exchange)" },
    { {0x35fa2e29,0xea23,0x4236,{0x96,0xae,0x3a,0x6e,0xba,0xcb,0xa4,0x40}}, "VSS (Backup)" },
    { {0x34d14be3,0xdee4,0x41c8,{0x9a,0xe7,0x6b,0x17,0x49,0x77,0xc1,0x92}}, "Guest Services (file copy)" },
    { {0xda0a7802,0xe377,0x4aac,{0x8e,0x77,0x05,0x58,0xeb,0x10,0x73,0xf8}}, "Synthetic Video" },
    { {0xcfa8b69e,0x5b4a,0x4cc0,{0xb9,0x8b,0x8b,0xa1,0xa1,0xf3,0xf9,0x5a}}, "Synthetic Mouse" },
    { {0xf912ad6d,0x2b17,0x48ea,{0xbd,0x65,0xf9,0x27,0xa6,0x1c,0x76,0x84}}, "Synthetic Keyboard" },
    { {0xf8615163,0xdf3e,0x46c5,{0x91,0x3f,0xf2,0xd2,0xf9,0x65,0xed,0x0e}}, "Network Adapter" },
    { {0xba6163d9,0x04a1,0x4d29,{0xb6,0x05,0x72,0xe2,0xff,0xb1,0xdc,0x7f}}, "SCSI Controller" },
    { {0x32412632,0x86cb,0x44a2,{0x9b,0x5c,0x50,0xd1,0x41,0x73,0x54,0xf5}}, "IDE Accelerator" },
    { {0x525074dc,0x8985,0x46e2,{0x80,0x57,0xa3,0x07,0xdc,0x18,0xa5,0x02}}, "Dynamic Memory" },
    { {0x276aacf4,0xac15,0x426c,{0x98,0xdd,0x75,0x21,0xad,0x3f,0x01,0xfe}}, "Remote Desktop Virtualization" },
    { {0x44c4f61d,0x4444,0x4400,{0x9d,0x52,0x80,0x2e,0x27,0xed,0xe1,0x9f}}, "PCI Pass-through" },
};

static const char *GuidName(const GUID *g)
{
    ULONG i;
    for (i = 0; i < sizeof(g_Known) / sizeof(g_Known[0]); i++) {
        if (RtlCompareMemory(g, &g_Known[i].Guid, sizeof(GUID)) == sizeof(GUID)) {
            return g_Known[i].Name;
        }
    }
    return "?";
}

#define GUID_FMT "%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X"
#define GUID_ARG(g) (g)->Data1, (g)->Data2, (g)->Data3, \
    (g)->Data4[0], (g)->Data4[1], (g)->Data4[2], (g)->Data4[3], \
    (g)->Data4[4], (g)->Data4[5], (g)->Data4[6], (g)->Data4[7]

/* ---- Helpers ----------------------------------------------------------- */

static VOID SleepMs(ULONG Ms)
{
    LARGE_INTEGER t;
    t.QuadPart = -10000 * (LONGLONG)Ms;
    KeDelayExecutionThread(KernelMode, FALSE, &t);
}

static PVOID AllocZeroPage(VOID)
{
    PHYSICAL_ADDRESS highest;
    PVOID va;
    highest.QuadPart = 0xFFFFFFFF;
    va = MmAllocateContiguousMemory(PAGE_SIZE, highest);
    if (va != NULL) {
        RtlZeroMemory(va, PAGE_SIZE);
    }
    return va;
}

static ULONG64 Pa(PVOID Va)
{
    return (ULONG64)MmGetPhysicalAddress(Va).QuadPart;
}

static VOID FreeVmbusPages(VOID)
{
    if (g_IntPage)      { MmFreeContiguousMemory(g_IntPage);      g_IntPage = NULL; }
    if (g_MonitorPage1) { MmFreeContiguousMemory(g_MonitorPage1); g_MonitorPage1 = NULL; }
    if (g_MonitorPage2) { MmFreeContiguousMemory(g_MonitorPage2); g_MonitorPage2 = NULL; }
}

ULONG VmbusVpIndex(VOID)
{
    return g_VpIndex;
}

BOOLEAN VmbusPost(PVOID Msg, ULONG Size)
{
    USHORT st = HvPostMessage(VMBUS_MESSAGE_CONNECTION_ID, VMBUS_MESSAGE_TYPE, Msg, Size);
    if (st != HV_STATUS_SUCCESS) {
        HVLOG(0, ("hvxp: PostMessage(type %lu) failed, status 0x%04X\n",
                 ((VMBUS_MSG_HEADER *)Msg)->MessageType, st));
        return FALSE;
    }
    return TRUE;
}

/* ---- Message handling ------------------------------------------------- */

static VOID LogOffer(const VMBUS_OFFER_CHANNEL *o)
{
    const VMBUS_CHANNEL_OFFER *f = &o->Offer;
    BOOLEAN hvsock = (f->ChannelFlags & VMBUS_CHANNEL_TLNPI_PROVIDER_OFFER) != 0;

    g_OfferCount++;
    HVLOG(2, ("hvxp: OFFER relid=%lu conn=%lu %s\n",
             o->ChildRelId, o->ConnectionId,
             hvsock ? "[HV SOCKET]" : GuidName(&f->InterfaceType)));
    HVLOG(2, ("hvxp:   type     " GUID_FMT "\n", GUID_ARG(&f->InterfaceType)));
    HVLOG(2, ("hvxp:   instance " GUID_FMT "\n", GUID_ARG(&f->InterfaceInstance)));
    HVLOG(2, ("hvxp:   flags=0x%04X sub=%u monitor=%u(%s) dedicated_int=%u\n",
             f->ChannelFlags, f->SubChannelIndex, o->MonitorId,
             (o->MonitorFlags & 1) ? "on" : "off", o->InterruptFlags & 1));
    if (hvsock) {
        HVLOG(2, ("hvxp:   hvsock: pipe_mode=%lu conn_from_host=%u\n",
                 *(const ULONG *)&f->UserDefined[0], f->UserDefined[4]));
    }
}

static VOID VmbusHandleMessage(const VOID *Buf, ULONG Size)
{
    const VMBUS_MSG_HEADER *h = (const VMBUS_MSG_HEADER *)Buf;

    if (Size < sizeof(VMBUS_MSG_HEADER)) {
        HVLOG(0, ("hvxp: short message (%lu bytes)\n", Size));
        return;
    }

    switch (h->MessageType) {
    case CHANNELMSG_OFFERCHANNEL:
        if (Size >= sizeof(VMBUS_OFFER_CHANNEL)) {
            if (!HvsOnOffer((const VMBUS_OFFER_CHANNEL *)Buf)) {
                LogOffer((const VMBUS_OFFER_CHANNEL *)Buf);
                UtilOnOffer((const VMBUS_OFFER_CHANNEL *)Buf);
            }
        } else {
            HVLOG(0, ("hvxp: OFFER too short (%lu bytes)\n", Size));
        }
        break;
    case CHANNELMSG_RESCIND_CHANNELOFFER:
        /* hvsock.c answers every rescind with RELID_RELEASED */
        if (!UtilOnRescind(((const VMBUS_RESCIND_OFFER *)Buf)->ChildRelId)) {
            HvsOnRescind(((const VMBUS_RESCIND_OFFER *)Buf)->ChildRelId);
        }
        break;
    case CHANNELMSG_GPADL_CREATED:
        if (Size >= sizeof(VMBUS_GPADL_CREATED)) {
            if (!UtilOnGpadlCreated((const VMBUS_GPADL_CREATED *)Buf)) {
                HvsOnGpadlCreated((const VMBUS_GPADL_CREATED *)Buf);
            }
        }
        break;
    case CHANNELMSG_OPENCHANNEL_RESULT:
        if (Size >= sizeof(VMBUS_OPEN_RESULT)) {
            if (!UtilOnOpenResult((const VMBUS_OPEN_RESULT *)Buf)) {
                HvsOnOpenResult((const VMBUS_OPEN_RESULT *)Buf);
            }
        }
        break;
    case CHANNELMSG_GPADL_TORNDOWN:
        if (Size >= sizeof(VMBUS_GPADL_TORNDOWN)) {
            HvsOnGpadlTorndown((const VMBUS_GPADL_TORNDOWN *)Buf);
        }
        break;
    case CHANNELMSG_ALLOFFERS_DELIVERED:
        HVLOG(2, ("hvxp: ALLOFFERS_DELIVERED (%lu offers)\n", g_OfferCount));
        break;
    case CHANNELMSG_VERSION_RESPONSE:
    case CHANNELMSG_UNLOAD_RESPONSE:
        /* handled by the waiter */
        break;
    default:
        HVLOG(2, ("hvxp: channel message type %lu (%lu bytes)\n", h->MessageType, Size));
        break;
    }
}

/* Poll until a message of WantType arrives (others are logged). */
static BOOLEAN VmbusWaitFor(ULONG WantType, ULONG TimeoutMs, PVOID Out, ULONG OutSize)
{
    ULONG64 buf[HV_MESSAGE_PAYLOAD_QWORDS];
    ULONG size, type, waited = 0;

    if (Out) {
        RtlZeroMemory(Out, OutSize);
    }
    for (;;) {
        while (HvSynicPollMessage(buf, &size, &type)) {
            VmbusHandleMessage(buf, size);
            if (size >= sizeof(VMBUS_MSG_HEADER) &&
                ((VMBUS_MSG_HEADER *)buf)->MessageType == WantType) {
                if (Out) {
                    RtlCopyMemory(Out, buf, size < OutSize ? size : OutSize);
                }
                return TRUE;
            }
        }
        if (waited >= TimeoutMs) {
            return FALSE;
        }
        SleepMs(POLL_INTERVAL_MS);
        waited += POLL_INTERVAL_MS;
    }
}

/* ---- Connect / disconnect --------------------------------------------- */

NTSTATUS VmbusConnect(VOID)
{
    static const ULONG versions[] = {
        VMBUS_VERSION_WIN10_V4_1, VMBUS_VERSION_WIN10, VMBUS_VERSION_WIN8_1
    };
    VMBUS_INITIATE_CONTACT  ic;
    VMBUS_VERSION_RESPONSE  vr;
    VMBUS_MSG_HEADER        req;
    ULONG i, vp;

    g_IntPage      = AllocZeroPage();
    g_MonitorPage1 = AllocZeroPage();
    g_MonitorPage2 = AllocZeroPage();
    if (!g_IntPage || !g_MonitorPage1 || !g_MonitorPage2) {
        FreeVmbusPages();
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    vp = HvGetVpIndex();
    g_VpIndex = vp;
    HVLOG(2, ("hvxp: VP index of this CPU = %lu\n", vp));

    for (i = 0; i < sizeof(versions) / sizeof(versions[0]); i++) {
        RtlZeroMemory(&ic, sizeof(ic));
        ic.Header.MessageType = CHANNELMSG_INITIATE_CONTACT;
        ic.VersionRequested   = versions[i];
        ic.TargetVcpu         = vp;
        ic.InterruptPage      = Pa(g_IntPage);
        ic.MonitorPage1       = Pa(g_MonitorPage1);
        ic.MonitorPage2       = Pa(g_MonitorPage2);

        HVLOG(2, ("hvxp: INITIATE_CONTACT version %lu.%lu ...\n",
                 versions[i] >> 16, versions[i] & 0xFFFF));
        if (!VmbusPost(&ic, sizeof(ic))) {
            continue;
        }
        if (!VmbusWaitFor(CHANNELMSG_VERSION_RESPONSE, 5000, &vr, sizeof(vr))) {
            HVLOG(0, ("hvxp:   no VERSION_RESPONSE within 5 s\n"));
            continue;
        }
        HVLOG(2, ("hvxp:   VERSION_RESPONSE supported=%u state=%u\n",
                 vr.VersionSupported, vr.ConnectionState));
        if (vr.VersionSupported) {
            g_Version   = versions[i];
            g_Connected = TRUE;
            break;
        }
    }

    if (!g_Connected) {
        HVLOG(0, ("hvxp: VMBus connection FAILED\n"));
        FreeVmbusPages();
        return STATUS_UNSUCCESSFUL;
    }
    HVLOG(0, ("hvxp: VMBus CONNECTED, protocol %lu.%lu\n", g_Version >> 16, g_Version & 0xFFFF));

    RtlZeroMemory(&req, sizeof(req));
    req.MessageType = CHANNELMSG_REQUESTOFFERS;
    if (VmbusPost(&req, sizeof(req))) {
        if (!VmbusWaitFor(CHANNELMSG_ALLOFFERS_DELIVERED, 10000, NULL, 0)) {
            HVLOG(0, ("hvxp: WARNING: ALLOFFERS_DELIVERED not received within 10 s\n"));
        }
    }
    return STATUS_SUCCESS;
}

VOID VmbusDisconnect(VOID)
{
    VMBUS_MSG_HEADER req;

    if (!g_Connected) {
        return;
    }
    RtlZeroMemory(&req, sizeof(req));
    req.MessageType = CHANNELMSG_UNLOAD;
    if (VmbusPost(&req, sizeof(req)) &&
        VmbusWaitFor(CHANNELMSG_UNLOAD_RESPONSE, 3000, NULL, 0)) {
        HVLOG(2, ("hvxp: VMBus UNLOAD complete\n"));
        FreeVmbusPages();
        HvsShutdown(TRUE);
        UtilShutdown(TRUE);
    } else {
        /* The host may still touch these pages; leaking is safer than freeing. */
        HVLOG(0, ("hvxp: WARNING: no UNLOAD_RESPONSE, VMBus pages intentionally leaked\n"));
        g_IntPage = g_MonitorPage1 = g_MonitorPage2 = NULL;
        HvsShutdown(FALSE);
        UtilShutdown(FALSE);
    }
    g_Connected = FALSE;
    g_OfferCount = 0;
}

/* ---- Background polling thread --------------------------------------- */

/*
 * Polling thread.
 *
 * Idle: wake every POLL_INTERVAL_MS (or when kicked) - almost no CPU.
 * Hot:  while data is moving (file copy, drive redirection, ...) the host
 *       waits for our reply before it sends more, so a 2 ms sleep per round
 *       trip caps the throughput at a few MB/s.  For HOT_WINDOW_MS after the
 *       last activity the thread polls continuously instead, giving the CPU
 *       to other ready threads between polls (zero-length delay = yield).
 */
static VOID NTAPI PollThread(PVOID Context)
{
    ULONG64 buf[HV_MESSAGE_PAYLOAD_QWORDS];
    ULONG size, type;
    LARGE_INTEGER timeout, yield;
    ULONGLONG lastBusy = 0, now;
    BOOLEAN busy, hot = FALSE;
    NTSTATUS st;
    PVOID objs[2];

    UNREFERENCED_PARAMETER(Context);
    timeout.QuadPart = -10000 * (LONGLONG)POLL_INTERVAL_MS;
    yield.QuadPart = 0;
    objs[0] = &g_StopEvent;
    objs[1] = &g_KickEvent;

    for (;;) {
        if (hot) {
            if (KeReadStateEvent(&g_StopEvent)) {
                break;
            }
            KeDelayExecutionThread(KernelMode, FALSE, &yield);
        } else {
            st = KeWaitForMultipleObjects(2, objs, WaitAny, Executive, KernelMode,
                                          FALSE, &timeout, NULL);
            if (st == STATUS_WAIT_0) {
                break;
            }
        }
        busy = FALSE;
        while (HvSynicPollMessage(buf, &size, &type)) {
            VmbusHandleMessage(buf, size);
        }
        if (HvsPoll()) {
            busy = TRUE;
        }
        if (UtilPoll()) {
            busy = TRUE;
        }
        now = KeQueryInterruptTime();           /* 100 ns units */
        if (busy) {
            lastBusy = now;
            hot = TRUE;
        } else if (hot && now - lastBusy > (ULONGLONG)HOT_WINDOW_MS * 10000) {
            hot = FALSE;
        }
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

VOID VmbusKick(VOID)
{
    if (g_Polling) {
        KeSetEvent(&g_KickEvent, IO_NO_INCREMENT, FALSE);
    }
}

NTSTATUS VmbusStartPolling(VOID)
{
    HANDLE h;
    NTSTATUS st;

    KeInitializeEvent(&g_StopEvent, NotificationEvent, FALSE);
    KeInitializeEvent(&g_KickEvent, SynchronizationEvent, FALSE);
    st = PsCreateSystemThread(&h, THREAD_ALL_ACCESS, NULL, NULL, NULL, PollThread, NULL);
    if (!NT_SUCCESS(st)) {
        return st;
    }
    g_Polling = TRUE;
    st = ObReferenceObjectByHandle(h, THREAD_ALL_ACCESS, NULL, KernelMode, &g_PollThread, NULL);
    ZwClose(h);
    if (!NT_SUCCESS(st)) {
        /* Should never happen. Stop the thread and give it time to exit. */
        g_PollThread = NULL;
        KeSetEvent(&g_StopEvent, IO_NO_INCREMENT, FALSE);
        SleepMs(500);
        g_Polling = FALSE;
        return st;
    }
    HVLOG(2, ("hvxp: polling thread started (every %u ms)\n", POLL_INTERVAL_MS));
    return STATUS_SUCCESS;
}

VOID VmbusStopPolling(VOID)
{
    if (!g_Polling) {
        return;
    }
    g_Polling = FALSE;
    KeSetEvent(&g_StopEvent, IO_NO_INCREMENT, FALSE);
    if (g_PollThread != NULL) {
        KeWaitForSingleObject(g_PollThread, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(g_PollThread);
        g_PollThread = NULL;
    }
}
