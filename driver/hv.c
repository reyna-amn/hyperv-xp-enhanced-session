/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * hv.c - Hyper-V detection and hypercall page setup (x86 only).
 *
 * x86 (32-bit) hypercall register convention (TLFS):
 *   EDX:EAX = hypercall control (input value)
 *   EBX:ECX = input GPA        (fast call: input parameter 1)
 *   EDI:ESI = output GPA       (fast call: input parameter 2)
 *   result  -> EDX:EAX
 */
#include "hv.h"

static PVOID            g_HypercallPage = NULL;
static PHYSICAL_ADDRESS g_HypercallPa;

/* ---- Low level helpers (inline asm, x86 only) ------------------------- */

VOID HvCpuid(ULONG Leaf, ULONG Regs[4])
{
    ULONG a, b, c, d;
    __asm {
        mov eax, Leaf
        xor ecx, ecx
        cpuid
        mov a, eax
        mov b, ebx
        mov c, ecx
        mov d, edx
    }
    Regs[0] = a; Regs[1] = b; Regs[2] = c; Regs[3] = d;
}

ULONG64 HvReadMsr(ULONG Msr)
{
    ULONG lo, hi;
    __asm {
        mov ecx, Msr
        rdmsr
        mov lo, eax
        mov hi, edx
    }
    return ((ULONG64)hi << 32) | lo;
}

VOID HvWriteMsr(ULONG Msr, ULONG64 Value)
{
    ULONG lo = (ULONG)Value;
    ULONG hi = (ULONG)(Value >> 32);
    __asm {
        mov ecx, Msr
        mov eax, lo
        mov edx, hi
        wrmsr
    }
}

static ULONG64 HvpCall(ULONG64 Control, ULONG64 P1, ULONG64 P2)
{
    ULONG ctlLo = (ULONG)Control, ctlHi = (ULONG)(Control >> 32);
    ULONG p1Lo  = (ULONG)P1,      p1Hi  = (ULONG)(P1 >> 32);
    ULONG p2Lo  = (ULONG)P2,      p2Hi  = (ULONG)(P2 >> 32);
    PVOID page  = g_HypercallPage;
    ULONG retLo, retHi;

    __asm {
        mov eax, ctlLo
        mov edx, ctlHi
        mov ecx, p1Lo
        mov ebx, p1Hi
        mov esi, p2Lo
        mov edi, p2Hi
        call dword ptr [page]
        mov retLo, eax
        mov retHi, edx
    }
    return ((ULONG64)retHi << 32) | retLo;
}

ULONG64 HvDoHypercall(ULONG64 Control, ULONG64 InputGpa, ULONG64 OutputGpa)
{
    if (g_HypercallPage == NULL) {
        return HV_STATUS_INVALID_HYPERCALL_CODE;
    }
    return HvpCall(Control & ~HV_HYPERCALL_FAST_BIT, InputGpa, OutputGpa);
}

ULONG64 HvDoFastHypercall(ULONG64 Control, ULONG64 Input1, ULONG64 Input2)
{
    if (g_HypercallPage == NULL) {
        return HV_STATUS_INVALID_HYPERCALL_CODE;
    }
    return HvpCall(Control | HV_HYPERCALL_FAST_BIT, Input1, Input2);
}

/* ---- Detection -------------------------------------------------------- */

NTSTATUS HvDetect(PHV_INFO Info)
{
    ULONG r[4];

    RtlZeroMemory(Info, sizeof(*Info));

    /* CPUID.1:ECX[31] = hypervisor present */
    HvCpuid(1, r);
    if ((r[2] & 0x80000000) == 0) {
        HVLOG(0, ("hvxp: no hypervisor present (CPUID.1:ECX[31]=0)\n"));
        return STATUS_NOT_SUPPORTED;
    }

    HvCpuid(HV_CPUID_VENDOR_AND_MAX, r);
    Info->MaxLeaf = r[0];
    RtlCopyMemory(&Info->Vendor[0], &r[1], 4);
    RtlCopyMemory(&Info->Vendor[4], &r[2], 4);
    RtlCopyMemory(&Info->Vendor[8], &r[3], 4);
    Info->Vendor[12] = '\0';

    HvCpuid(HV_CPUID_INTERFACE, r);
    if (r[0] != HV_INTERFACE_SIGNATURE) {
        HVLOG(0, ("hvxp: hypervisor '%s' is not Hyper-V compatible (if=0x%08X)\n",
                 Info->Vendor, r[0]));
        return STATUS_NOT_SUPPORTED;
    }

    if (Info->MaxLeaf >= HV_CPUID_VERSION) {
        HvCpuid(HV_CPUID_VERSION, r);
        Info->BuildNumber = r[0];
        Info->Version     = r[1];
    }
    if (Info->MaxLeaf >= HV_CPUID_FEATURES) {
        HvCpuid(HV_CPUID_FEATURES, r);
        Info->Privileges = r[0];
        Info->Features   = r[3];
    }
    if (Info->MaxLeaf >= HV_CPUID_ENLIGHTENMENT) {
        HvCpuid(HV_CPUID_ENLIGHTENMENT, r);
        Info->Recommendations = r[0];
    }

    if ((Info->Privileges & HV_PRIV_HYPERCALL_MSRS) == 0) {
        HVLOG(0, ("hvxp: hypercall MSRs not available (priv=0x%08X)\n", Info->Privileges));
        return STATUS_NOT_SUPPORTED;
    }
    return STATUS_SUCCESS;
}

/* ---- Hypercall page --------------------------------------------------- */

NTSTATUS HvInitHypercall(VOID)
{
    PHYSICAL_ADDRESS highest;
    ULONG64 osId, msr;

    osId = HvReadMsr(HV_X64_MSR_GUEST_OS_ID);
    if (osId != 0) {
        /* Someone (e.g. old Microsoft Integration Services) already owns it. */
        HVLOG(0, ("hvxp: GUEST_OS_ID already set (0x%I64X). "
                 "Uninstall other Hyper-V integration drivers first.\n", osId));
        return STATUS_DEVICE_BUSY;
    }

    highest.QuadPart = 0xFFFFFFFF;
    g_HypercallPage = MmAllocateContiguousMemory(PAGE_SIZE, highest);
    if (g_HypercallPage == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(g_HypercallPage, PAGE_SIZE);
    g_HypercallPa = MmGetPhysicalAddress(g_HypercallPage);

    /* 1. Identify ourselves. Must be non-zero before enabling hypercalls. */
    HvWriteMsr(HV_X64_MSR_GUEST_OS_ID, HVXP_GUEST_OS_ID);

    /* 2. Map the hypercall page: keep reserved bits 11:1, set GPA + enable. */
    msr = HvReadMsr(HV_X64_MSR_HYPERCALL);
    msr = (msr & 0xFFEULL)
        | ((ULONG64)g_HypercallPa.QuadPart & ~0xFFFULL)
        | HV_HYPERCALL_ENABLE;
    HvWriteMsr(HV_X64_MSR_HYPERCALL, msr);

    msr = HvReadMsr(HV_X64_MSR_HYPERCALL);
    if ((msr & HV_HYPERCALL_ENABLE) == 0) {
        HVLOG(0, ("hvxp: failed to enable hypercall page (msr=0x%I64X)\n", msr));
        HvWriteMsr(HV_X64_MSR_GUEST_OS_ID, 0);
        MmFreeContiguousMemory(g_HypercallPage);
        g_HypercallPage = NULL;
        return STATUS_UNSUCCESSFUL;
    }

    HVLOG(2, ("hvxp: hypercall page at VA %p PA 0x%I64X (msr=0x%I64X)\n",
             g_HypercallPage, g_HypercallPa.QuadPart, msr));
    return STATUS_SUCCESS;
}

VOID HvShutdownHypercall(VOID)
{
    ULONG64 msr;

    if (g_HypercallPage == NULL) {
        return;
    }
    msr = HvReadMsr(HV_X64_MSR_HYPERCALL);
    HvWriteMsr(HV_X64_MSR_HYPERCALL, msr & 0xFFEULL);   /* disable, clear GPA */
    HvWriteMsr(HV_X64_MSR_GUEST_OS_ID, 0);

    MmFreeContiguousMemory(g_HypercallPage);
    g_HypercallPage = NULL;
    HVLOG(2, ("hvxp: hypercall page released\n"));
}
