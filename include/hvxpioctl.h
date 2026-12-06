/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * hvxpioctl.h - Interface between hvxp.sys and user mode (hvrelay.exe).
 * Include <winioctl.h> (user mode) or <ntddk.h> (kernel) before this file.
 *
 * Device: \\.\HvSock
 *
 * Every request starts with HVXP_IO in the input buffer.
 *   ACCEPT   in: HVXP_IO(TimeoutMs)            out: ULONG Id (0 = timeout)
 *   READ     in: HVXP_IO(Id, TimeoutMs)        out: data. 0 bytes = timeout.
 *                                              ERROR_HANDLE_EOF = host closed.
 *   WRITE    in: HVXP_IO(Id, TimeoutMs) + data out: ULONG bytes accepted (0 = timeout)
 *   SHUTDOWN in: HVXP_IO(Id)   send FIN to the host after queued data
 *   CLOSE    in: HVXP_IO(Id)   release the connection
 *   GET_EVENT in: HVXP_IO(TimeoutMs)          out: HVXP_EVENT (Type 0 = timeout)
 *            Integration-service requests that user mode must carry out
 *            (shutdown, restart, set the clock). Polling it also tells the
 *            driver that the hvrelay service is alive.
 *
 * Keep this file ASCII only.
 */
#ifndef HVXP_IOCTL_H
#define HVXP_IOCTL_H

#define HVXP_DEVICE_TYPE    0x8337

#define IOCTL_HVXP_ACCEPT   CTL_CODE(HVXP_DEVICE_TYPE, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_HVXP_READ     CTL_CODE(HVXP_DEVICE_TYPE, 0x801, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_HVXP_WRITE    CTL_CODE(HVXP_DEVICE_TYPE, 0x802, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_HVXP_SHUTDOWN CTL_CODE(HVXP_DEVICE_TYPE, 0x803, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_HVXP_CLOSE    CTL_CODE(HVXP_DEVICE_TYPE, 0x804, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_HVXP_GET_EVENT CTL_CODE(HVXP_DEVICE_TYPE, 0x805, METHOD_BUFFERED, FILE_ANY_ACCESS)

#define HVXP_MAX_IO         (64 * 1024)

typedef struct _HVXP_IO {
    ULONG Id;
    ULONG TimeoutMs;
} HVXP_IO;

#define HVXP_EVENT_NONE         0
#define HVXP_EVENT_SHUTDOWN     1   /* Flags bit0: force */
#define HVXP_EVENT_RESTART      2   /* Flags bit0: force */
#define HVXP_EVENT_TIME         3   /* Flags: 1 = SYNC (set now), 2 = SAMPLE */

typedef struct _HVXP_EVENT {
    ULONG     Type;
    ULONG     Flags;
    ULONGLONG HostTime;     /* TIME: host UTC now, FILETIME units (100 ns since 1601) */
} HVXP_EVENT;

#endif /* HVXP_IOCTL_H */
