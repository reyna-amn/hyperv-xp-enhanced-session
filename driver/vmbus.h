/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * vmbus.h - VMBus channel management protocol (guest side).
 * Reference: Linux include/linux/hyperv.h, drivers/hv/connection.c, channel_mgmt.c
 */
#ifndef HVXP_VMBUS_H
#define HVXP_VMBUS_H

#include "hv.h"

#define VMBUS_MESSAGE_SINT              2
#define VMBUS_MESSAGE_CONNECTION_ID     1   /* protocol < 5.0 */
#define VMBUS_MESSAGE_TYPE              1   /* HvPostMessage message type */

/* Protocol versions (major << 16 | minor) */
#define VMBUS_VERSION_WIN8_1            0x00030000
#define VMBUS_VERSION_WIN10             0x00040000
#define VMBUS_VERSION_WIN10_V4_1        0x00040001

/* Channel message types */
#define CHANNELMSG_INVALID                  0
#define CHANNELMSG_OFFERCHANNEL             1
#define CHANNELMSG_RESCIND_CHANNELOFFER     2
#define CHANNELMSG_REQUESTOFFERS            3
#define CHANNELMSG_ALLOFFERS_DELIVERED      4
#define CHANNELMSG_OPENCHANNEL              5
#define CHANNELMSG_OPENCHANNEL_RESULT       6
#define CHANNELMSG_CLOSECHANNEL             7
#define CHANNELMSG_GPADL_HEADER             8
#define CHANNELMSG_GPADL_BODY               9
#define CHANNELMSG_GPADL_CREATED            10
#define CHANNELMSG_GPADL_TEARDOWN           11
#define CHANNELMSG_GPADL_TORNDOWN           12
#define CHANNELMSG_RELID_RELEASED           13
#define CHANNELMSG_INITIATE_CONTACT         14
#define CHANNELMSG_VERSION_RESPONSE         15
#define CHANNELMSG_UNLOAD                   16
#define CHANNELMSG_UNLOAD_RESPONSE          17
#define CHANNELMSG_18                       18
#define CHANNELMSG_19                       19
#define CHANNELMSG_20                       20
#define CHANNELMSG_TL_CONNECT_REQUEST       21
#define CHANNELMSG_MODIFYCHANNEL            22
#define CHANNELMSG_TL_CONNECT_RESULT        23

/* Offer flags */
#define VMBUS_CHANNEL_ENUMERATE_DEVICE_INTERFACE  0x0001
#define VMBUS_CHANNEL_NAMED_PIPE_MODE             0x0010
#define VMBUS_CHANNEL_LOOPBACK_OFFER              0x0100
#define VMBUS_CHANNEL_PARENT_OFFER                0x0200
#define VMBUS_CHANNEL_REQUEST_MONITORED_NOTIFICATION 0x0400
#define VMBUS_CHANNEL_TLNPI_PROVIDER_OFFER        0x2000   /* Hyper-V socket */

#include <pshpack1.h>

typedef struct _VMBUS_MSG_HEADER {
    ULONG MessageType;
    ULONG Padding;
} VMBUS_MSG_HEADER;

typedef struct _VMBUS_INITIATE_CONTACT {
    VMBUS_MSG_HEADER Header;
    ULONG   VersionRequested;
    ULONG   TargetVcpu;
    ULONG64 InterruptPage;      /* protocol < 5.0 */
    ULONG64 MonitorPage1;
    ULONG64 MonitorPage2;
} VMBUS_INITIATE_CONTACT;      /* 40 bytes */

typedef struct _VMBUS_VERSION_RESPONSE {
    VMBUS_MSG_HEADER Header;
    UCHAR   VersionSupported;
    UCHAR   ConnectionState;
    USHORT  Padding;
    ULONG   MsgConnId;          /* protocol >= 5.0 only */
} VMBUS_VERSION_RESPONSE;

typedef struct _VMBUS_CHANNEL_OFFER {
    GUID    InterfaceType;
    GUID    InterfaceInstance;
    ULONG64 Reserved1;
    ULONG64 Reserved2;
    USHORT  ChannelFlags;
    USHORT  MmioMegabytes;
    UCHAR   UserDefined[120];   /* pipe mode: ULONG PipeMode + 116 bytes */
    USHORT  SubChannelIndex;
    USHORT  Reserved3;
} VMBUS_CHANNEL_OFFER;         /* 176 bytes */

typedef struct _VMBUS_OFFER_CHANNEL {
    VMBUS_MSG_HEADER    Header;
    VMBUS_CHANNEL_OFFER Offer;
    ULONG   ChildRelId;
    UCHAR   MonitorId;
    UCHAR   MonitorFlags;       /* bit0: monitor allocated */
    USHORT  InterruptFlags;     /* bit0: dedicated interrupt */
    ULONG   ConnectionId;
} VMBUS_OFFER_CHANNEL;         /* 196 bytes */

typedef struct _VMBUS_RESCIND_OFFER {
    VMBUS_MSG_HEADER Header;
    ULONG   ChildRelId;
} VMBUS_RESCIND_OFFER;

/* Same layout for RELID_RELEASED and CLOSECHANNEL */
typedef struct _VMBUS_RELID_MSG {
    VMBUS_MSG_HEADER Header;
    ULONG   ChildRelId;
} VMBUS_RELID_MSG;

#define VMBUS_GPADL_MAX_HEADER_PFNS  26
typedef struct _VMBUS_GPADL_HEADER {
    VMBUS_MSG_HEADER Header;
    ULONG   ChildRelId;
    ULONG   Gpadl;
    USHORT  RangeBufLen;        /* sizeof(range) incl. PFNs */
    USHORT  RangeCount;         /* 1 */
    ULONG   ByteCount;          /* range[0] */
    ULONG   ByteOffset;
    ULONG64 PfnArray[VMBUS_GPADL_MAX_HEADER_PFNS];
} VMBUS_GPADL_HEADER;          /* send 28 + 8 * pages bytes */

typedef struct _VMBUS_GPADL_CREATED {
    VMBUS_MSG_HEADER Header;
    ULONG   ChildRelId;
    ULONG   Gpadl;
    ULONG   CreationStatus;
} VMBUS_GPADL_CREATED;

typedef struct _VMBUS_GPADL_TEARDOWN {
    VMBUS_MSG_HEADER Header;
    ULONG   ChildRelId;
    ULONG   Gpadl;
} VMBUS_GPADL_TEARDOWN;

typedef struct _VMBUS_GPADL_TORNDOWN {
    VMBUS_MSG_HEADER Header;
    ULONG   Gpadl;
} VMBUS_GPADL_TORNDOWN;

typedef struct _VMBUS_OPEN_CHANNEL {
    VMBUS_MSG_HEADER Header;
    ULONG   ChildRelId;
    ULONG   OpenId;
    ULONG   RingBufferGpadl;
    ULONG   TargetVp;
    ULONG   DownstreamPageOffset;
    UCHAR   UserData[120];
} VMBUS_OPEN_CHANNEL;          /* 148 bytes */

typedef struct _VMBUS_OPEN_RESULT {
    VMBUS_MSG_HEADER Header;
    ULONG   ChildRelId;
    ULONG   OpenId;
    ULONG   Status;
} VMBUS_OPEN_RESULT;

#include <poppack.h>

BOOLEAN  VmbusPost(PVOID Msg, ULONG Size);
ULONG    VmbusVpIndex(VOID);
NTSTATUS VmbusConnect(VOID);
VOID     VmbusDisconnect(VOID);
NTSTATUS VmbusStartPolling(VOID);
VOID     VmbusStopPolling(VOID);
VOID     VmbusKick(VOID);       /* wake the polling thread now */

#endif /* HVXP_VMBUS_H */
