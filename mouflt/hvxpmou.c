/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * hvxpmou.c - Mouse upper filter for Windows XP (milestone 8).
 *
 * Sits between i8042prt (PS/2 mouse) and mouclass, like the WDK "moufiltr"
 * sample: it intercepts IOCTL_INTERNAL_MOUSE_CONNECT to learn mouclass's
 * service callback, passes PS/2 input through unchanged, and additionally
 * injects absolute positions coming from hvxp.sys (Hyper-V synthetic mouse)
 * through the callback object \Callback\HvxpMouseInput.
 *
 * Installed as a class upper filter of the Mouse class, listed before
 * mouclass:  UpperFilters = hvxpmou, mouclass   (see xp\install.cmd)
 *
 * Keep this file ASCII only.
 */
#include <ntddk.h>
#include <kbdmou.h>
#include <ntddmou.h>
#include "hvxpmouse.h"

#define WHEEL_DELTA 120         /* one wheel detent (winuser.h) */

typedef struct _DEV_EXT {
    PDEVICE_OBJECT Self;
    PDEVICE_OBJECT Lower;
    CONNECT_DATA   Upper;           /* mouclass's device + service callback */
    BOOLEAN        Connected;
    ULONG          LastButtons;
} DEV_EXT, *PDEV_EXT;

DRIVER_INITIALIZE DriverEntry;

static PDEV_EXT         g_Ext = NULL;       /* the PS/2 mouse stack (only one in the VM) */
static PCALLBACK_OBJECT g_Cb = NULL;
static PVOID            g_CbReg = NULL;

/* ---- PS/2 input: pass through ------------------------------------------- */

static VOID NTAPI ServiceCallback(PDEVICE_OBJECT DeviceObject, PMOUSE_INPUT_DATA Start,
                                  PMOUSE_INPUT_DATA End, PULONG Consumed)
{
    PDEV_EXT ext = (PDEV_EXT)DeviceObject->DeviceExtension;
    (*(PSERVICE_CALLBACK_ROUTINE)ext->Upper.ClassService)(
        ext->Upper.ClassDeviceObject, Start, End, Consumed);
}

/* ---- injection from hvxp.sys (PASSIVE_LEVEL) ----------------------------- */

static VOID NTAPI InjectCallback(PVOID Context, PVOID Arg1, PVOID Arg2)
{
    const HVXP_MOUSE_EVENT *ev = (const HVXP_MOUSE_EVENT *)Arg1;
    PDEV_EXT ext = g_Ext;
    MOUSE_INPUT_DATA in[1];
    ULONG consumed = 0, changed;
    KIRQL old;

    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(Arg2);
    if (ev == NULL || ext == NULL || !ext->Connected) {
        return;
    }

    RtlZeroMemory(in, sizeof(in));
    in[0].UnitId = 0;
    in[0].Flags  = (USHORT)MOUSE_MOVE_ABSOLUTE;
    in[0].LastX  = (LONG)ev->X;
    in[0].LastY  = (LONG)ev->Y;

    changed = ev->Buttons ^ ext->LastButtons;
    if (changed & HVXP_MOUSE_LEFT)
        in[0].ButtonFlags |= (USHORT)((ev->Buttons & HVXP_MOUSE_LEFT) ? MOUSE_LEFT_BUTTON_DOWN : MOUSE_LEFT_BUTTON_UP);
    if (changed & HVXP_MOUSE_RIGHT)
        in[0].ButtonFlags |= (USHORT)((ev->Buttons & HVXP_MOUSE_RIGHT) ? MOUSE_RIGHT_BUTTON_DOWN : MOUSE_RIGHT_BUTTON_UP);
    if (changed & HVXP_MOUSE_MIDDLE)
        in[0].ButtonFlags |= (USHORT)((ev->Buttons & HVXP_MOUSE_MIDDLE) ? MOUSE_MIDDLE_BUTTON_DOWN : MOUSE_MIDDLE_BUTTON_UP);
    if (changed & HVXP_MOUSE_BUTTON4)
        in[0].ButtonFlags |= (USHORT)((ev->Buttons & HVXP_MOUSE_BUTTON4) ? MOUSE_BUTTON_4_DOWN : MOUSE_BUTTON_4_UP);
    if (changed & HVXP_MOUSE_BUTTON5)
        in[0].ButtonFlags |= (USHORT)((ev->Buttons & HVXP_MOUSE_BUTTON5) ? MOUSE_BUTTON_5_DOWN : MOUSE_BUTTON_5_UP);
    if (ev->Wheel != 0) {
        in[0].ButtonFlags |= (USHORT)MOUSE_WHEEL;
        in[0].ButtonData = (USHORT)(SHORT)(ev->Wheel * WHEEL_DELTA);
    }
    ext->LastButtons = ev->Buttons;

    /* mouclass expects to be called at DISPATCH_LEVEL (like from the i8042 DPC) */
    KeRaiseIrql(DISPATCH_LEVEL, &old);
    (*(PSERVICE_CALLBACK_ROUTINE)ext->Upper.ClassService)(
        ext->Upper.ClassDeviceObject, &in[0], &in[1], &consumed);
    KeLowerIrql(old);
}

/* ---- IRP handling --------------------------------------------------------- */

static NTSTATUS NTAPI DispatchPass(PDEVICE_OBJECT Dev, PIRP Irp)
{
    PDEV_EXT ext = (PDEV_EXT)Dev->DeviceExtension;
    IoSkipCurrentIrpStackLocation(Irp);
    return IoCallDriver(ext->Lower, Irp);
}

static NTSTATUS NTAPI DispatchPower(PDEVICE_OBJECT Dev, PIRP Irp)
{
    PDEV_EXT ext = (PDEV_EXT)Dev->DeviceExtension;
    PoStartNextPowerIrp(Irp);
    IoSkipCurrentIrpStackLocation(Irp);
    return PoCallDriver(ext->Lower, Irp);
}

static NTSTATUS NTAPI DispatchPnp(PDEVICE_OBJECT Dev, PIRP Irp)
{
    PDEV_EXT ext = (PDEV_EXT)Dev->DeviceExtension;
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    NTSTATUS st;

    if (sp->MinorFunction == IRP_MN_REMOVE_DEVICE) {
        if (g_Ext == ext) {
            g_Ext = NULL;
        }
        ext->Connected = FALSE;
        IoSkipCurrentIrpStackLocation(Irp);
        st = IoCallDriver(ext->Lower, Irp);
        IoDetachDevice(ext->Lower);
        IoDeleteDevice(Dev);
        return st;
    }
    IoSkipCurrentIrpStackLocation(Irp);
    return IoCallDriver(ext->Lower, Irp);
}

static NTSTATUS NTAPI DispatchInternalIoctl(PDEVICE_OBJECT Dev, PIRP Irp)
{
    PDEV_EXT ext = (PDEV_EXT)Dev->DeviceExtension;
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    PCONNECT_DATA cd;

    if (sp->Parameters.DeviceIoControl.IoControlCode == IOCTL_INTERNAL_MOUSE_CONNECT) {
        if (ext->Upper.ClassService != NULL ||
            sp->Parameters.DeviceIoControl.InputBufferLength < sizeof(CONNECT_DATA)) {
            Irp->IoStatus.Status = STATUS_SHARING_VIOLATION;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return STATUS_SHARING_VIOLATION;
        }
        /* remember mouclass, and put ourselves in between */
        cd = (PCONNECT_DATA)sp->Parameters.DeviceIoControl.Type3InputBuffer;
        ext->Upper = *cd;
        cd->ClassDeviceObject = Dev;
        cd->ClassService = (PVOID)ServiceCallback;
        ext->Connected = TRUE;
        g_Ext = ext;
    } else if (sp->Parameters.DeviceIoControl.IoControlCode == IOCTL_INTERNAL_MOUSE_DISCONNECT) {
        Irp->IoStatus.Status = STATUS_NOT_IMPLEMENTED;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_NOT_IMPLEMENTED;
    }
    IoSkipCurrentIrpStackLocation(Irp);
    return IoCallDriver(ext->Lower, Irp);
}

static NTSTATUS NTAPI AddDevice(PDRIVER_OBJECT Driver, PDEVICE_OBJECT Pdo)
{
    PDEVICE_OBJECT dev;
    PDEV_EXT ext;
    NTSTATUS st;

    st = IoCreateDevice(Driver, sizeof(DEV_EXT), NULL, FILE_DEVICE_MOUSE, 0, FALSE, &dev);
    if (!NT_SUCCESS(st)) {
        return st;
    }
    ext = (PDEV_EXT)dev->DeviceExtension;
    RtlZeroMemory(ext, sizeof(*ext));
    ext->Self  = dev;
    ext->Lower = IoAttachDeviceToDeviceStack(dev, Pdo);
    if (ext->Lower == NULL) {
        IoDeleteDevice(dev);
        return STATUS_DEVICE_NOT_CONNECTED;
    }
    dev->Flags |= (ext->Lower->Flags & (DO_BUFFERED_IO | DO_DIRECT_IO | DO_POWER_PAGABLE));
    dev->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
}

static VOID NTAPI Unload(PDRIVER_OBJECT Driver)
{
    UNREFERENCED_PARAMETER(Driver);
    if (g_CbReg != NULL) {
        ExUnregisterCallback(g_CbReg);
        g_CbReg = NULL;
    }
    if (g_Cb != NULL) {
        ObDereferenceObject(g_Cb);
        g_Cb = NULL;
    }
}

NTSTATUS DriverEntry(PDRIVER_OBJECT Driver, PUNICODE_STRING RegistryPath)
{
    OBJECT_ATTRIBUTES oa;
    UNICODE_STRING name;
    ULONG i;

    UNREFERENCED_PARAMETER(RegistryPath);

    for (i = 0; i <= IRP_MJ_MAXIMUM_FUNCTION; i++) {
        Driver->MajorFunction[i] = DispatchPass;
    }
    Driver->MajorFunction[IRP_MJ_POWER] = DispatchPower;
    Driver->MajorFunction[IRP_MJ_PNP] = DispatchPnp;
    Driver->MajorFunction[IRP_MJ_INTERNAL_DEVICE_CONTROL] = DispatchInternalIoctl;
    Driver->DriverExtension->AddDevice = AddDevice;
    Driver->DriverUnload = Unload;

    /* Same named callback object as hvxp.sys; whichever loads first creates it. */
    RtlInitUnicodeString(&name, HVXP_MOUSE_CALLBACK_NAME);
    InitializeObjectAttributes(&oa, &name, OBJ_CASE_INSENSITIVE | OBJ_PERMANENT, NULL, NULL);
    if (NT_SUCCESS(ExCreateCallback(&g_Cb, &oa, TRUE, TRUE))) {
        g_CbReg = ExRegisterCallback(g_Cb, InjectCallback, NULL);
    } else {
        g_Cb = NULL;
    }
    return STATUS_SUCCESS;
}
