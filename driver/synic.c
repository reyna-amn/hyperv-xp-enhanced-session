/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * synic.c - Synthetic Interrupt Controller (SynIC) setup and message I/O.
 *
 * Milestone 2 uses POLLING mode: the SINT "Polling" bit (bit 18, TLFS 5.0c)
 * unmasks the source so messages ARE delivered into the SIM page, but the
 * hypervisor never injects an interrupt into XP (that would need our own IDT
 * vector). We pick messages up from a timer loop.
 * Note: a plain MASKED SINT does not work - the host never delivers messages
 * (confirmed on a Windows 11 build 26100 host, hvxp 0.2.0).
 *
 * Reference: Linux drivers/hv/hv.c (hv_synic_enable_regs, vmbus_signal_eom)
 */
#include "hv.h"

static PVOID   g_SimPage   = NULL;   /* SynIC message page  (16 x 256 bytes) */
static PVOID   g_SiefPage  = NULL;   /* SynIC event flags page              */
static ULONG   g_Sint      = 0;
static BOOLEAN g_SynicOn   = FALSE;
static PHV_POST_MESSAGE_INPUT g_PostPage = NULL;   /* hypercall input page */

static PVOID AllocPage(PHYSICAL_ADDRESS *Pa)
{
    PHYSICAL_ADDRESS highest;
    PVOID va;

    highest.QuadPart = 0xFFFFFFFF;
    va = MmAllocateContiguousMemory(PAGE_SIZE, highest);
    if (va != NULL) {
        RtlZeroMemory(va, PAGE_SIZE);
        *Pa = MmGetPhysicalAddress(va);
    }
    return va;
}

ULONG HvGetVpIndex(VOID)
{
    return (ULONG)HvReadMsr(HV_X64_MSR_VP_INDEX);
}

NTSTATUS HvSynicInit(ULONG Sint)
{
    PHYSICAL_ADDRESS simPa, siefPa, postPa;
    ULONG64 v;

    g_Sint = Sint;
    g_SimPage   = AllocPage(&simPa);
    g_SiefPage  = AllocPage(&siefPa);
    g_PostPage  = (PHV_POST_MESSAGE_INPUT)AllocPage(&postPa);
    if (g_SimPage == NULL || g_SiefPage == NULL || g_PostPage == NULL) {
        HvSynicShutdown();
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    HVLOG(2, ("hvxp: SynIC version 0x%I64X\n", HvReadMsr(HV_X64_MSR_SVERSION)));

    /* SIMP: message page */
    v = HvReadMsr(HV_X64_MSR_SIMP);
    v = (v & 0xFFEULL) | ((ULONG64)simPa.QuadPart & ~0xFFFULL) | HV_SYNIC_ENABLE;
    HvWriteMsr(HV_X64_MSR_SIMP, v);

    /* SIEFP: event flags page */
    v = HvReadMsr(HV_X64_MSR_SIEFP);
    v = (v & 0xFFEULL) | ((ULONG64)siefPa.QuadPart & ~0xFFFULL) | HV_SYNIC_ENABLE;
    HvWriteMsr(HV_X64_MSR_SIEFP, v);

    /* SINTx: Polling=1, Masked=0, AutoEOI=0, Vector=0.
     * Hyper-V ignores the vector when Polling is set. If a host did NOT
     * support Polling, vector 0 makes this write fail with #GP right here
     * (a clear failure) instead of injecting a stray interrupt into XP. */
    v = HvReadMsr(HV_X64_MSR_SINT0 + Sint);
    v = (v & ~(0xFFULL | HV_SINT_MASKED | HV_SINT_AUTO_EOI | HV_SINT_POLLING))
        | HV_SINT_POLLING;
    HvWriteMsr(HV_X64_MSR_SINT0 + Sint, v);

    /* SCONTROL: enable SynIC */
    v = HvReadMsr(HV_X64_MSR_SCONTROL);
    HvWriteMsr(HV_X64_MSR_SCONTROL, v | HV_SYNIC_ENABLE);

    g_SynicOn = TRUE;
    HVLOG(2, ("hvxp: SynIC on. SIMP=0x%I64X SIEFP=0x%I64X SINT%u=0x%I64X (polling)\n",
             HvReadMsr(HV_X64_MSR_SIMP), HvReadMsr(HV_X64_MSR_SIEFP),
             Sint, HvReadMsr(HV_X64_MSR_SINT0 + Sint)));
    return STATUS_SUCCESS;
}

VOID HvSynicShutdown(VOID)
{
    ULONG64 v;

    if (g_SynicOn) {
        v = HvReadMsr(HV_X64_MSR_SINT0 + g_Sint);
        HvWriteMsr(HV_X64_MSR_SINT0 + g_Sint, (v & ~HV_SINT_POLLING) | HV_SINT_MASKED);

        v = HvReadMsr(HV_X64_MSR_SIMP);
        HvWriteMsr(HV_X64_MSR_SIMP, v & 0xFFEULL);
        v = HvReadMsr(HV_X64_MSR_SIEFP);
        HvWriteMsr(HV_X64_MSR_SIEFP, v & 0xFFEULL);

        v = HvReadMsr(HV_X64_MSR_SCONTROL);
        HvWriteMsr(HV_X64_MSR_SCONTROL, v & ~HV_SYNIC_ENABLE);
        g_SynicOn = FALSE;
        HVLOG(2, ("hvxp: SynIC off\n"));
    }
    if (g_SimPage)  { MmFreeContiguousMemory(g_SimPage);  g_SimPage  = NULL; }
    if (g_SiefPage) { MmFreeContiguousMemory(g_SiefPage); g_SiefPage = NULL; }
    if (g_PostPage) { MmFreeContiguousMemory(g_PostPage); g_PostPage = NULL; }
}

BOOLEAN HvSynicPollMessage(PVOID Buffer, PULONG Size, PULONG MessageType)
{
    volatile HV_MESSAGE *msg;
    ULONG len;

    if (!g_SynicOn) {
        return FALSE;
    }
    msg = (volatile HV_MESSAGE *)((PUCHAR)g_SimPage + g_Sint * sizeof(HV_MESSAGE));
    if (msg->MessageType == HVMSG_NONE) {
        return FALSE;
    }

    len = msg->PayloadSize;
    if (len > HV_MESSAGE_PAYLOAD_BYTES) {
        len = HV_MESSAGE_PAYLOAD_BYTES;
    }
    *MessageType = msg->MessageType;
    *Size = len;
    RtlCopyMemory(Buffer, (const void *)msg->Payload, len);

    /* Free the slot, then tell the hypervisor if more messages are queued. */
    msg->MessageType = HVMSG_NONE;
    KeMemoryBarrier();
    if (msg->MessageFlags & HV_MSGFLAG_PENDING) {
        HvWriteMsr(HV_X64_MSR_EOM, 0);
    }
    return TRUE;
}

USHORT HvPostMessage(ULONG ConnectionId, ULONG MessageType, PVOID Payload, ULONG Size)
{
    PHYSICAL_ADDRESS pa;
    USHORT status = HV_STATUS_INVALID_HYPERCALL_INPUT;
    LARGE_INTEGER delay;
    int retry;

    if (g_PostPage == NULL || Size > HV_MESSAGE_PAYLOAD_BYTES) {
        return status;
    }
    pa = MmGetPhysicalAddress(g_PostPage);

    for (retry = 0; retry < 20; retry++) {
        RtlZeroMemory(g_PostPage, sizeof(HV_POST_MESSAGE_INPUT));
        g_PostPage->ConnectionId = ConnectionId;
        g_PostPage->MessageType  = MessageType;
        g_PostPage->PayloadSize  = Size;
        RtlCopyMemory(g_PostPage->Payload, Payload, Size);

        status = (USHORT)HvDoHypercall(HVCALL_POST_MESSAGE, (ULONG64)pa.QuadPart, 0);
        if (status != HV_STATUS_INSUFFICIENT_BUFFERS &&
            status != HV_STATUS_INSUFFICIENT_MEMORY) {
            break;
        }
        delay.QuadPart = -10 * 1000 * 10;   /* 10 ms, then retry */
        KeDelayExecutionThread(KernelMode, FALSE, &delay);
    }
    return status;
}
