/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * device.c - \\.\HvSock control device for the user-mode relay (milestone 4).
 * See include/hvxpioctl.h for the request formats.
 */
#include "hvsock.h"
#include "hvxpioctl.h"
#include "util.h"

static PDEVICE_OBJECT g_Device = NULL;
static UNICODE_STRING g_LinkName;

static NTSTATUS Complete(PIRP Irp, NTSTATUS Status, ULONG_PTR Info)
{
    Irp->IoStatus.Status = Status;
    Irp->IoStatus.Information = Info;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return Status;
}

static NTSTATUS NTAPI DispatchCreateClose(PDEVICE_OBJECT Dev, PIRP Irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    UNREFERENCED_PARAMETER(Dev);

    if (sp->MajorFunction == IRP_MJ_CREATE) {
        HvsListenerAdd(1);
    } else if (sp->MajorFunction == IRP_MJ_CLOSE) {
        HvsListenerAdd(-1);
    }
    return Complete(Irp, STATUS_SUCCESS, 0);
}

static NTSTATUS NTAPI DispatchIoctl(PDEVICE_OBJECT Dev, PIRP Irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    ULONG code   = sp->Parameters.DeviceIoControl.IoControlCode;
    ULONG inLen  = sp->Parameters.DeviceIoControl.InputBufferLength;
    ULONG outLen = sp->Parameters.DeviceIoControl.OutputBufferLength;
    PUCHAR buf   = (PUCHAR)Irp->AssociatedIrp.SystemBuffer;
    HVXP_IO io;
    ULONG n = 0, timeout;
    NTSTATUS st;

    UNREFERENCED_PARAMETER(Dev);

    if (inLen < sizeof(HVXP_IO) || buf == NULL) {
        return Complete(Irp, STATUS_INVALID_PARAMETER, 0);
    }
    /* METHOD_BUFFERED: input and output share the buffer, so copy the header first. */
    RtlCopyMemory(&io, buf, sizeof(io));
    timeout = io.TimeoutMs;
    if (timeout > 10000) {
        timeout = 10000;
    }

    switch (code) {
    case IOCTL_HVXP_ACCEPT:
        if (outLen < sizeof(ULONG)) {
            return Complete(Irp, STATUS_BUFFER_TOO_SMALL, 0);
        }
        st = HvsAccept(timeout, &n);
        *(PULONG)buf = n;
        return Complete(Irp, st, sizeof(ULONG));

    case IOCTL_HVXP_READ:
        if (outLen > HVXP_MAX_IO) {
            outLen = HVXP_MAX_IO;
        }
        st = HvsRead(io.Id, buf, outLen, timeout, &n);
        return Complete(Irp, st, NT_SUCCESS(st) ? n : 0);

    case IOCTL_HVXP_WRITE:
        if (outLen < sizeof(ULONG)) {
            return Complete(Irp, STATUS_BUFFER_TOO_SMALL, 0);
        }
        st = HvsWrite(io.Id, buf + sizeof(HVXP_IO), inLen - sizeof(HVXP_IO), timeout, &n);
        if (NT_SUCCESS(st)) {
            *(PULONG)buf = n;
            return Complete(Irp, st, sizeof(ULONG));
        }
        return Complete(Irp, st, 0);

    case IOCTL_HVXP_SHUTDOWN:
        return Complete(Irp, HvsShutdownSend(io.Id), 0);

    case IOCTL_HVXP_CLOSE:
        return Complete(Irp, HvsClose(io.Id), 0);

    case IOCTL_HVXP_GET_EVENT:
        if (outLen < sizeof(HVXP_EVENT)) {
            return Complete(Irp, STATUS_BUFFER_TOO_SMALL, 0);
        }
        st = UtilGetEvent(timeout, buf);
        return Complete(Irp, st, sizeof(HVXP_EVENT));
    }
    return Complete(Irp, STATUS_INVALID_DEVICE_REQUEST, 0);
}

NTSTATUS DeviceCreate(PDRIVER_OBJECT DriverObject)
{
    UNICODE_STRING name;
    NTSTATUS st;

    RtlInitUnicodeString(&name, L"\\Device\\HvSock");
    RtlInitUnicodeString(&g_LinkName, L"\\DosDevices\\HvSock");

    st = IoCreateDevice(DriverObject, 0, &name, FILE_DEVICE_UNKNOWN, 0, FALSE, &g_Device);
    if (!NT_SUCCESS(st)) {
        return st;
    }
    st = IoCreateSymbolicLink(&g_LinkName, &name);
    if (!NT_SUCCESS(st)) {
        IoDeleteDevice(g_Device);
        g_Device = NULL;
        return st;
    }
    DriverObject->MajorFunction[IRP_MJ_CREATE]         = DispatchCreateClose;
    DriverObject->MajorFunction[IRP_MJ_CLOSE]          = DispatchCreateClose;
    DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL] = DispatchIoctl;
    g_Device->Flags &= ~DO_DEVICE_INITIALIZING;
    HVLOG(2, ("hvxp: device \\\\.\\HvSock ready\n"));
    return STATUS_SUCCESS;
}

VOID DeviceDelete(VOID)
{
    if (g_Device != NULL) {
        IoDeleteSymbolicLink(&g_LinkName);
        IoDeleteDevice(g_Device);
        g_Device = NULL;
    }
}
