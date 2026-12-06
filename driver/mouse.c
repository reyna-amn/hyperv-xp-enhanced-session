/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * mouse.c - Hyper-V synthetic mouse ("mouse integration", milestone 8).
 *
 * The host offers a VMBus channel CFA8B69E-5B4A-4CC0-B98B-8BA1A1F3F95A.
 * Once the guest connects to it, VMConnect stops capturing the mouse and
 * sends absolute positions as HID input reports instead of PS/2 movement.
 *
 * Protocol ("synthhid", Linux drivers/hid/hid-hyperv.c):
 *   guest -> PROTOCOL_REQUEST (version 2.0)
 *   host  -> PROTOCOL_RESPONSE (approved)
 *   host  -> INITIAL_DEVICE_INFO (HID descriptor + report descriptor)
 *   guest -> INITIAL_DEVICE_INFO_ACK
 *   host  -> INPUT_REPORT ...          (one HID report each)
 * Every message is wrapped in a pipe header {type = 1 (data), size}.
 *
 * The report descriptor is parsed (small HID parser below) to find the
 * buttons, X, Y and wheel fields. Each report becomes an HVXP_MOUSE_EVENT
 * that is passed through the callback object \Callback\HvxpMouseInput to
 * hvxpmou.sys, which injects it into XP's mouse stack.
 */
#include "mouse.h"
#include "util.h"
#include "hvxpmouse.h"

#define PIPE_MESSAGE_DATA               1
#define SYNTH_HID_PROTOCOL_REQUEST      0
#define SYNTH_HID_PROTOCOL_RESPONSE     1
#define SYNTH_HID_INITIAL_DEVICE_INFO   2
#define SYNTH_HID_INITIAL_DEVICE_INFO_ACK 3
#define SYNTH_HID_INPUT_REPORT          4
#define SYNTHHID_INPUT_VERSION          0x00020000      /* 2.0 */
#define PKT_FLAG_COMPLETION_REQUESTED   1

#include <pshpack1.h>
typedef struct _PIPE_HDR {
    ULONG Type;                 /* PIPE_MESSAGE_DATA */
    ULONG Size;                 /* bytes after this header */
} PIPE_HDR;

typedef struct _SYNTHHID_HDR {
    ULONG Type;
    ULONG Size;                 /* bytes after this header */
} SYNTHHID_HDR;

typedef struct _MOU_PROTOCOL_REQUEST {
    PIPE_HDR     Pipe;
    SYNTHHID_HDR Hdr;
    ULONG        Version;
} MOU_PROTOCOL_REQUEST;         /* 20 bytes */

typedef struct _MOU_DEVICE_INFO_ACK {
    PIPE_HDR     Pipe;
    SYNTHHID_HDR Hdr;
    UCHAR        Reserved;
} MOU_DEVICE_INFO_ACK;          /* 17 bytes */
#include <poppack.h>

#define DEVINFO_OFFSET      (sizeof(PIPE_HDR) + sizeof(SYNTHHID_HDR))   /* 16 */
#define HV_INPUT_DEV_INFO   32          /* struct hv_input_dev_info */

/* Where the fields we need live inside an input report (bit offsets). */
typedef struct _MOU_LAYOUT {
    BOOLEAN Valid;
    UCHAR   ReportId;           /* 0 = reports have no ID byte */
    ULONG   BtnOff, BtnCount;
    ULONG   XOff, XSize;  LONG XMax;
    ULONG   YOff, YSize;  LONG YMax;
    ULONG   WOff, WSize;        /* WSize 0 = no wheel */
} MOU_LAYOUT;

static PCALLBACK_OBJECT g_MouCb = NULL;
static MOU_LAYOUT       g_Lay;
static BOOLEAN          g_Ready = FALSE;
static ULONG            g_Reports = 0;

/* ---- init ---------------------------------------------------------------- */

VOID MouInit(VOID)
{
    OBJECT_ATTRIBUTES oa;
    UNICODE_STRING name;
    NTSTATUS st;

    RtlInitUnicodeString(&name, HVXP_MOUSE_CALLBACK_NAME);
    InitializeObjectAttributes(&oa, &name, OBJ_CASE_INSENSITIVE | OBJ_PERMANENT, NULL, NULL);
    st = ExCreateCallback(&g_MouCb, &oa, TRUE, TRUE);
    if (!NT_SUCCESS(st)) {
        g_MouCb = NULL;
        HVLOG(0, ("hvxp: mouse: ExCreateCallback failed 0x%08X\n", st));
    }
}

VOID MouCleanup(VOID)
{
    if (g_MouCb != NULL) {
        ObDereferenceObject(g_MouCb);
        g_MouCb = NULL;
    }
    g_Ready = FALSE;
}

/* ---- minimal HID report descriptor parser -------------------------------- */

static LONG ItemValue(const UCHAR *p, ULONG size, BOOLEAN Signed)
{
    switch (size) {
    case 1: return Signed ? (LONG)(CHAR)p[0] : (LONG)p[0];
    case 2: return Signed ? (LONG)(SHORT)(p[0] | (p[1] << 8)) : (LONG)(p[0] | (p[1] << 8));
    case 4: return (LONG)(p[0] | (p[1] << 8) | (p[2] << 16) | ((ULONG)p[3] << 24));
    }
    return 0;
}

static VOID ParseReportDescriptor(const UCHAR *d, ULONG len)
{
    ULONG i = 0, bit = 0, k, n;
    ULONG usagePage = 0, reportSize = 0, reportCount = 0;
    LONG  logMax = 0;
    ULONG usages[16], usageCount = 0, usageMin = 0, usageMax = 0;
    BOOLEAN haveRange = FALSE;
    UCHAR firstId = 0;

    RtlZeroMemory(&g_Lay, sizeof(g_Lay));

    while (i < len) {
        UCHAR b = d[i];
        ULONG size, type, tag;
        const UCHAR *v;

        if (b == 0xFE) {                    /* long item: skip */
            if (i + 1 >= len) break;
            i += 3 + d[i + 1];
            continue;
        }
        size = b & 3;
        if (size == 3) size = 4;
        type = (b >> 2) & 3;
        tag  = (b >> 4) & 15;
        v = d + i + 1;
        if (i + 1 + size > len) break;

        if (type == 1) {                    /* global */
            switch (tag) {
            case 0x0: usagePage   = (ULONG)ItemValue(v, size, FALSE); break;
            case 0x2: logMax      = ItemValue(v, size, size < 4 ? FALSE : TRUE); break;
            case 0x7: reportSize  = (ULONG)ItemValue(v, size, FALSE); break;
            case 0x9: reportCount = (ULONG)ItemValue(v, size, FALSE); break;
            case 0x8:                       /* report ID */
                if (firstId == 0) {
                    firstId = (UCHAR)ItemValue(v, size, FALSE);
                    g_Lay.ReportId = firstId;
                    bit = 8;                /* ID byte precedes the fields */
                } else {
                    goto done;              /* only the first report is used */
                }
                break;
            }
        } else if (type == 2) {             /* local */
            switch (tag) {
            case 0x0:
                if (usageCount < 16) usages[usageCount++] = (ULONG)ItemValue(v, size, FALSE) & 0xFFFF;
                break;
            case 0x1: usageMin = (ULONG)ItemValue(v, size, FALSE) & 0xFFFF; haveRange = TRUE; break;
            case 0x2: usageMax = (ULONG)ItemValue(v, size, FALSE) & 0xFFFF; haveRange = TRUE; break;
            }
        } else if (type == 0) {             /* main */
            if (tag == 0x8) {               /* Input */
                ULONG flags = (ULONG)ItemValue(v, size, FALSE);
                if (!(flags & 1)) {         /* not constant padding */
                    if (usagePage == 0x09) {            /* Button page */
                        if (g_Lay.BtnCount == 0) {
                            g_Lay.BtnOff = bit;
                            n = haveRange ? (usageMax - usageMin + 1) : reportCount;
                            g_Lay.BtnCount = n < reportCount ? n : reportCount;
                        }
                    } else if (usagePage == 0x01) {     /* Generic Desktop */
                        for (k = 0; k < reportCount; k++) {
                            ULONG u = k < usageCount ? usages[k] :
                                      (haveRange ? usageMin + k : 0);
                            ULONG off = bit + k * reportSize;
                            if (u == 0x30) { g_Lay.XOff = off; g_Lay.XSize = reportSize; g_Lay.XMax = logMax; }
                            if (u == 0x31) { g_Lay.YOff = off; g_Lay.YSize = reportSize; g_Lay.YMax = logMax; }
                            if (u == 0x38) { g_Lay.WOff = off; g_Lay.WSize = reportSize; }
                        }
                    }
                }
                bit += reportSize * reportCount;
            }
            if (tag == 0x8 || tag == 0x9 || tag == 0xB || tag == 0xA) {
                usageCount = 0;             /* locals reset after main items */
                haveRange = FALSE;
            }
        }
        i += 1 + size;
    }
done:
    g_Lay.Valid = g_Lay.XSize > 0 && g_Lay.YSize > 0 && g_Lay.XMax > 0 && g_Lay.YMax > 0;
    HVLOG(1, ("hvxp: mouse: layout id=%u buttons=%lu@%lu X=%lu@%lu max %ld "
              "Y=%lu@%lu max %ld wheel=%lu@%lu %s\n",
              g_Lay.ReportId, g_Lay.BtnCount, g_Lay.BtnOff,
              g_Lay.XSize, g_Lay.XOff, g_Lay.XMax, g_Lay.YSize, g_Lay.YOff, g_Lay.YMax,
              g_Lay.WSize, g_Lay.WOff, g_Lay.Valid ? "OK" : "INVALID"));
}

static ULONG GetBits(const UCHAR *r, ULONG len, ULONG off, ULONG size)
{
    ULONG v = 0, i;
    for (i = 0; i < size && i < 32; i++) {
        ULONG b = off + i;
        if ((b >> 3) >= len) break;
        if (r[b >> 3] & (1 << (b & 7))) v |= (1UL << i);
    }
    return v;
}

/* ---- protocol ------------------------------------------------------------ */

VOID MouOnOpen(PVOID Svc)
{
    MOU_PROTOCOL_REQUEST m;

    g_Ready = FALSE;
    RtlZeroMemory(&m, sizeof(m));
    m.Pipe.Type = PIPE_MESSAGE_DATA;
    m.Pipe.Size = sizeof(SYNTHHID_HDR) + sizeof(ULONG);
    m.Hdr.Type  = SYNTH_HID_PROTOCOL_REQUEST;
    m.Hdr.Size  = sizeof(ULONG);
    m.Version   = SYNTHHID_INPUT_VERSION;
    UtilSend(Svc, &m, sizeof(m), 1, PKT_FLAG_COMPLETION_REQUESTED);
}

static VOID OnDeviceInfo(PVOID Svc, const UCHAR *Buf, ULONG Len)
{
    const UCHAR *hid;
    ULONG bLength, descLen;
    MOU_DEVICE_INFO_ACK ack;

    if (Len < DEVINFO_OFFSET + HV_INPUT_DEV_INFO + 9) {
        HVLOG(0, ("hvxp: mouse: device info too short (%lu)\n", Len));
        return;
    }
    hid = Buf + DEVINFO_OFFSET + HV_INPUT_DEV_INFO;   /* struct hid_descriptor */
    bLength = hid[0];
    descLen = hid[7] | (hid[8] << 8);                 /* desc[0].wDescriptorLength */
    if (bLength < 9 || (ULONG)(hid - Buf) + bLength + descLen > Len) {
        HVLOG(0, ("hvxp: mouse: bad HID descriptor (bLength %lu, report %lu)\n",
                  bLength, descLen));
        return;
    }
    if (g_LogLevel >= 2) {
        ULONG i;
        DbgPrint("hvxp: mouse: report descriptor (%lu bytes):", descLen);
        for (i = 0; i < descLen; i++) {
            DbgPrint("%s%02X", (i % 16) ? " " : "\nhvxp:     ", hid[bLength + i]);
        }
        DbgPrint("\n");
    }
    ParseReportDescriptor(hid + bLength, descLen);

    RtlZeroMemory(&ack, sizeof(ack));
    ack.Pipe.Type = PIPE_MESSAGE_DATA;
    ack.Pipe.Size = sizeof(SYNTHHID_HDR) + 1;
    ack.Hdr.Type  = SYNTH_HID_INITIAL_DEVICE_INFO_ACK;
    ack.Hdr.Size  = 1;
    UtilSend(Svc, &ack, sizeof(ack), 2, PKT_FLAG_COMPLETION_REQUESTED);
    g_Ready = g_Lay.Valid;
    HVLOG(1, ("hvxp: mouse: connected, mouse integration %s\n",
              g_Ready ? "active" : "NOT available (unknown report layout)"));
}

static VOID OnInputReport(const UCHAR *r, ULONG len)
{
    HVXP_MOUSE_EVENT ev;
    ULONG x, y, btn;

    if (!g_Ready || g_MouCb == NULL) {
        return;
    }
    if (g_Lay.ReportId != 0) {
        if (len == 0 || r[0] != g_Lay.ReportId) {
            return;
        }
    }
    x   = GetBits(r, len, g_Lay.XOff, g_Lay.XSize);
    y   = GetBits(r, len, g_Lay.YOff, g_Lay.YSize);
    btn = g_Lay.BtnCount ? GetBits(r, len, g_Lay.BtnOff, g_Lay.BtnCount) : 0;

    RtlZeroMemory(&ev, sizeof(ev));
    ev.Buttons = btn & 0x1F;    /* HID button 1..5 = left, right, middle, 4, 5 */
    ev.X = (ULONG)(((ULONG64)(x > (ULONG)g_Lay.XMax ? (ULONG)g_Lay.XMax : x) * 0xFFFF) / (ULONG)g_Lay.XMax);
    ev.Y = (ULONG)(((ULONG64)(y > (ULONG)g_Lay.YMax ? (ULONG)g_Lay.YMax : y) * 0xFFFF) / (ULONG)g_Lay.YMax);
    if (g_Lay.WSize > 0) {
        ULONG w = GetBits(r, len, g_Lay.WOff, g_Lay.WSize);
        if (g_Lay.WSize < 32 && (w & (1UL << (g_Lay.WSize - 1)))) {
            w |= ~((1UL << g_Lay.WSize) - 1);   /* sign-extend */
        }
        ev.Wheel = (LONG)w;
    }
    if (g_Reports++ == 0) {
        HVLOG(1, ("hvxp: mouse: first report x=%lu y=%lu buttons=0x%lX\n", x, y, btn));
    }
    ExNotifyCallback(g_MouCb, &ev, NULL);
}

VOID MouOnPacket(PVOID Svc, const UCHAR *Buf, ULONG Len)
{
    const PIPE_HDR *pipe = (const PIPE_HDR *)Buf;
    const SYNTHHID_HDR *h;

    if (Len < DEVINFO_OFFSET || pipe->Type != PIPE_MESSAGE_DATA) {
        return;
    }
    h = (const SYNTHHID_HDR *)(Buf + sizeof(PIPE_HDR));

    switch (h->Type) {
    case SYNTH_HID_PROTOCOL_RESPONSE:
        HVLOG(1, ("hvxp: mouse: protocol 2.0 %s\n",
                  (Len > DEVINFO_OFFSET + 4 && Buf[DEVINFO_OFFSET + 4]) ? "approved" : "REJECTED"));
        break;
    case SYNTH_HID_INITIAL_DEVICE_INFO:
        OnDeviceInfo(Svc, Buf, Len);
        break;
    case SYNTH_HID_INPUT_REPORT:
        if (Len >= DEVINFO_OFFSET) {
            ULONG n = h->Size;
            if (n > Len - DEVINFO_OFFSET) {
                n = Len - DEVINFO_OFFSET;
            }
            OnInputReport(Buf + DEVINFO_OFFSET, n);
        }
        break;
    default:
        HVLOG(2, ("hvxp: mouse: message type %lu ignored\n", h->Type));
        break;
    }
}
