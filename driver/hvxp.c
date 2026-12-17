/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * hvxp.c - Driver entry for the hvxp project.
 *
 * Milestone 1: detect Hyper-V, enable the hypercall page, issue one
 * harmless hypercall, and print everything to the kernel debugger.
 * Milestone 2: enable the SynIC (polling), connect to the VMBus and log
 * every channel offer. A background thread keeps logging new messages.
 * Milestone 3-4: accept Hyper-V socket connections to the RDP port and
 * expose them to user mode through \\.\HvSock (see hvsock.c, device.c).
 *
 * Milestone 5: auto start at boot, log levels (LogLevel in the service key).
 * Milestone 6: heartbeat integration service (util.c).
 * Milestone 7: shutdown and time sync integration services.
 * Milestone 8: synthetic mouse (mouse.c) -> hvxpmou.sys filter.
 * Milestone 9: guest services file copy (fcopy.c) for Copy-VMFile.
 *
 * Installed as a legacy (non-PnP) auto-start driver by xp\install.cmd:
 *   sc create hvxp type= kernel start= auto binPath= system32\drivers\hvxp.sys
 * It is not loaded in Safe Mode, which is the way out if it ever breaks booting.
 */
#include "hvsock.h"
#include "util.h"
#include "mouse.h"

NTSTATUS DeviceCreate(PDRIVER_OBJECT DriverObject);
VOID     DeviceDelete(VOID);

#define HVXP_VERSION_STRING "0.10.0"

ULONG g_LogLevel = 1;

DRIVER_INITIALIZE DriverEntry;
DRIVER_UNLOAD     HvxpUnload;

static VOID HvxpPrintInfo(PHV_INFO Info)
{
    HVLOG(2, ("hvxp: vendor='%s' maxleaf=0x%08X\n", Info->Vendor, Info->MaxLeaf));
    HVLOG(2, ("hvxp: hypervisor version %u.%u build %u\n",
             Info->Version >> 16, Info->Version & 0xFFFF, Info->BuildNumber));
    HVLOG(2, ("hvxp: privileges=0x%08X features=0x%08X recommend=0x%08X\n",
             Info->Privileges, Info->Features, Info->Recommendations));
    HVLOG(2, ("hvxp:   SynIC regs   : %s\n",
             (Info->Privileges & HV_PRIV_SYNIC_REGS)     ? "yes" : "NO"));
    HVLOG(2, ("hvxp:   Hypercall MSR: %s\n",
             (Info->Privileges & HV_PRIV_HYPERCALL_MSRS) ? "yes" : "NO"));
    HVLOG(2, ("hvxp:   VP index MSR : %s\n",
             (Info->Privileges & HV_PRIV_VP_INDEX)       ? "yes" : "NO"));
}

/* Read LogLevel from the driver's service key (optional). */
static VOID HvxpReadSettings(PUNICODE_STRING RegistryPath)
{
    RTL_QUERY_REGISTRY_TABLE q[2];
    ULONG level = g_LogLevel, def = g_LogLevel;
    PWCHAR path;

    path = (PWCHAR)ExAllocatePoolWithTag(PagedPool,
                                         RegistryPath->Length + sizeof(WCHAR), 'gRvH');
    if (path == NULL) {
        return;
    }
    RtlCopyMemory(path, RegistryPath->Buffer, RegistryPath->Length);
    path[RegistryPath->Length / sizeof(WCHAR)] = L'\0';

    RtlZeroMemory(q, sizeof(q));
    q[0].Flags         = RTL_QUERY_REGISTRY_DIRECT;
    q[0].Name          = L"LogLevel";
    q[0].EntryContext  = &level;
    q[0].DefaultType   = REG_DWORD;
    q[0].DefaultData   = &def;
    q[0].DefaultLength = sizeof(ULONG);
    if (NT_SUCCESS(RtlQueryRegistryValues(RTL_REGISTRY_ABSOLUTE, path, q, NULL, NULL))) {
        g_LogLevel = level;
    }
    ExFreePool(path);
}

static ULONG HvxpCountCpus(VOID)
{
    KAFFINITY mask = KeQueryActiveProcessors();
    ULONG n = 0;
    while (mask) {
        n += (ULONG)(mask & 1);
        mask >>= 1;
    }
    return n;
}

static VOID HvxpTestHypercall(VOID)
{
    ULONG64 result;
    USHORT  status;

    /* HvCallNotifyLongSpinWait (fast): input = spin count. Has no side effects. */
    result = HvDoFastHypercall(HVCALL_NOTIFY_LONG_SPIN_WAIT, 1, 0);
    status = (USHORT)result;

    HVLOG(2, ("hvxp: test hypercall NotifyLongSpinWait -> status 0x%04X (%s)\n",
             status,
             status == HV_STATUS_SUCCESS ? "OK, hypercall path works" :
             status == HV_STATUS_INVALID_HYPERCALL_CODE ?
                 "reached hypervisor, code not accepted (path still works)" :
                 "unexpected"));
}

VOID HvxpUnload(PDRIVER_OBJECT DriverObject)
{
    UNREFERENCED_PARAMETER(DriverObject);
    DeviceDelete();
    VmbusStopPolling();
    VmbusDisconnect();
    HvSynicShutdown();
    HvShutdownHypercall();
    MouCleanup();
    ExSetTimerResolution(0, FALSE);
    HVLOG(1, ("hvxp: unloaded\n"));
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    HV_INFO  info;
    NTSTATUS status;

    HvxpReadSettings(RegistryPath);

    HVLOG(0, ("hvxp: ===== hvxp " HVXP_VERSION_STRING " loading (LogLevel %lu) =====\n",
              g_LogLevel));
    DriverObject->DriverUnload = HvxpUnload;

    if (HvxpCountCpus() != 1) {
        HVLOG(0, ("hvxp: WARNING: %u CPUs. This project assumes 1 virtual CPU.\n",
                 HvxpCountCpus()));
    }

    status = HvDetect(&info);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    HvxpPrintInfo(&info);

    status = HvInitHypercall();
    if (!NT_SUCCESS(status)) {
        return status;
    }

    HvxpTestHypercall();

    HvsInit();
    UtilInit();
    MouInit();
    /* 1 ms timer ticks so the 2 ms polling loop really runs every 2 ms */
    ExSetTimerResolution(10000, TRUE);

    status = HvSynicInit(VMBUS_MESSAGE_SINT);
    if (!NT_SUCCESS(status)) {
        goto fail_hypercall;
    }

    status = VmbusConnect();
    if (!NT_SUCCESS(status)) {
        goto fail_synic;
    }

    status = VmbusStartPolling();
    if (!NT_SUCCESS(status)) {
        goto fail_vmbus;
    }

    status = DeviceCreate(DriverObject);
    if (!NT_SUCCESS(status)) {
        VmbusStopPolling();
        goto fail_vmbus;
    }

    HVLOG(0, ("hvxp: running. Enhanced session is available while the hvrelay service runs.\n"));
    return STATUS_SUCCESS;

fail_vmbus:
    VmbusDisconnect();
fail_synic:
    HvSynicShutdown();
fail_hypercall:
    MouCleanup();
    ExSetTimerResolution(0, FALSE);
    HvShutdownHypercall();
    HVLOG(0, ("hvxp: load failed, status 0x%08X\n", status));
    return status;
}
