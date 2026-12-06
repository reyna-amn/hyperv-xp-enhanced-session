/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * hv.h - Minimal Hyper-V definitions for a Windows XP (x86) guest driver.
 *
 * References:
 *   - Hyper-V Top Level Functional Specification (TLFS)
 *   - Linux: arch/x86/include/asm/hyperv-tlfs.h, drivers/hv/
 *
 * NOTE: Keep this file ASCII only. The WDK 7.1 compiler on a Japanese
 *       system reads sources as CP932 and non-ASCII text can break the build.
 */
#ifndef HVXP_HV_H
#define HVXP_HV_H

#include <ntddk.h>

/* ---- Logging ------------------------------------------------------------
 * HKLM\SYSTEM\CurrentControlSet\Services\hvxp  LogLevel (REG_DWORD)
 *   0 = errors only, 1 = connections (default), 2 = everything
 * Usage: HVLOG(1, ("format", args...));
 */
extern ULONG g_LogLevel;
#define HVLOG(lvl, args)  do { if ((LONG)g_LogLevel >= (LONG)(lvl)) { DbgPrint args; } } while (0)
/* (signed compare: with level 0 an unsigned ">= 0" trips warning C4296) */

/* ---- CPUID leaves ---------------------------------------------------- */
#define HV_CPUID_VENDOR_AND_MAX     0x40000000
#define HV_CPUID_INTERFACE          0x40000001
#define HV_CPUID_VERSION            0x40000002
#define HV_CPUID_FEATURES           0x40000003
#define HV_CPUID_ENLIGHTENMENT      0x40000004

#define HV_INTERFACE_SIGNATURE      0x31237648  /* "Hv#1" */

/* CPUID 0x40000003 EAX: partition privileges */
#define HV_PRIV_VP_RUNTIME          0x00000001
#define HV_PRIV_REF_COUNTER         0x00000002
#define HV_PRIV_SYNIC_REGS          0x00000004
#define HV_PRIV_SYNTIMER_REGS       0x00000008
#define HV_PRIV_APIC_REGS           0x00000010
#define HV_PRIV_HYPERCALL_MSRS      0x00000020
#define HV_PRIV_VP_INDEX            0x00000040

/* ---- MSRs ------------------------------------------------------------- */
#define HV_X64_MSR_GUEST_OS_ID      0x40000000
#define HV_X64_MSR_HYPERCALL        0x40000001
#define HV_X64_MSR_VP_INDEX         0x40000002
#define HV_X64_MSR_TIME_REF_COUNT   0x40000020  /* 100 ns since partition start */

#define HV_HYPERCALL_ENABLE         0x1ULL

/* SynIC MSRs */
#define HV_X64_MSR_SCONTROL         0x40000080
#define HV_X64_MSR_SVERSION         0x40000081
#define HV_X64_MSR_SIEFP            0x40000082
#define HV_X64_MSR_SIMP             0x40000083
#define HV_X64_MSR_EOM              0x40000084
#define HV_X64_MSR_SINT0            0x40000090

#define HV_SYNIC_ENABLE             0x1ULL
#define HV_SINT_MASKED              (1ULL << 16)
#define HV_SINT_AUTO_EOI            (1ULL << 17)
#define HV_SINT_POLLING             (1ULL << 18)  /* TLFS 5.0c: unmasked, but no interrupt */
#define HV_SYNIC_SINT_COUNT         16

/*
 * Guest OS ID (TLFS "Microsoft" format):
 *   63:48 vendor (0x0001 = Microsoft), 47:40 OS (0x04 = Windows NT),
 *   39:32 major, 31:24 minor, 23:16 service pack, 15:0 build.
 * Windows XP SP3 = 5.1 SP3 build 2600 (0x0A28).
 */
#define HVXP_GUEST_OS_ID            0x0001040501030A28ULL

/* ---- Hypercalls ------------------------------------------------------- */
#define HV_HYPERCALL_FAST_BIT       (1ULL << 16)

#define HVCALL_NOTIFY_LONG_SPIN_WAIT  0x0008
#define HVCALL_POST_MESSAGE           0x005C
#define HVCALL_SIGNAL_EVENT           0x005D

/* Hypercall status (low 16 bits of the result) */
#define HV_STATUS_SUCCESS                 0x0000
#define HV_STATUS_INVALID_HYPERCALL_CODE  0x0002
#define HV_STATUS_INVALID_HYPERCALL_INPUT 0x0003
#define HV_STATUS_ACCESS_DENIED           0x0006
#define HV_STATUS_INSUFFICIENT_MEMORY     0x000B
#define HV_STATUS_INVALID_CONNECTION_ID   0x0012
#define HV_STATUS_INSUFFICIENT_BUFFERS    0x0013

/* ---- SynIC message format -------------------------------------------- */
#define HV_MESSAGE_PAYLOAD_QWORDS   30
#define HV_MESSAGE_PAYLOAD_BYTES    240
#define HVMSG_NONE                  0x00000000
#define HV_MSGFLAG_PENDING          0x01

#include <pshpack1.h>
typedef struct _HV_MESSAGE {
    ULONG   MessageType;
    UCHAR   PayloadSize;
    UCHAR   MessageFlags;
    UCHAR   Reserved[2];
    ULONG64 Origin;
    ULONG64 Payload[HV_MESSAGE_PAYLOAD_QWORDS];
} HV_MESSAGE, *PHV_MESSAGE;               /* 256 bytes */

typedef struct _HV_POST_MESSAGE_INPUT {
    ULONG   ConnectionId;
    ULONG   Reserved;
    ULONG   MessageType;
    ULONG   PayloadSize;
    ULONG64 Payload[HV_MESSAGE_PAYLOAD_QWORDS];
} HV_POST_MESSAGE_INPUT, *PHV_POST_MESSAGE_INPUT;   /* 256 bytes */
#include <poppack.h>

/* ---- Functions (hv.c) ------------------------------------------------- */
typedef struct _HV_INFO {
    ULONG MaxLeaf;
    CHAR  Vendor[13];
    ULONG Privileges;         /* CPUID 0x40000003 EAX */
    ULONG Features;           /* CPUID 0x40000003 EDX */
    ULONG Recommendations;    /* CPUID 0x40000004 EAX */
    ULONG BuildNumber;        /* CPUID 0x40000002 EAX */
    ULONG Version;            /* CPUID 0x40000002 EBX (major << 16 | minor) */
} HV_INFO, *PHV_INFO;

VOID     HvCpuid(ULONG Leaf, ULONG Regs[4]);
ULONG64  HvReadMsr(ULONG Msr);
VOID     HvWriteMsr(ULONG Msr, ULONG64 Value);

NTSTATUS HvDetect(PHV_INFO Info);
NTSTATUS HvInitHypercall(VOID);
VOID     HvShutdownHypercall(VOID);

/* Returns the raw 64-bit hypercall result. Status = (USHORT)result. */
ULONG64  HvDoHypercall(ULONG64 Control, ULONG64 InputGpa, ULONG64 OutputGpa);
ULONG64  HvDoFastHypercall(ULONG64 Control, ULONG64 Input1, ULONG64 Input2);

/* ---- SynIC (synic.c) -------------------------------------------------- */
ULONG    HvGetVpIndex(VOID);
NTSTATUS HvSynicInit(ULONG Sint);
VOID     HvSynicShutdown(VOID);
/* Polls the SINT slot. Copies the payload and returns TRUE if a message was there. */
BOOLEAN  HvSynicPollMessage(PVOID Buffer, PULONG Size, PULONG MessageType);
/* HvCallPostMessage with retry. Returns the 16-bit hypercall status. */
USHORT   HvPostMessage(ULONG ConnectionId, ULONG MessageType, PVOID Payload, ULONG Size);

#endif /* HVXP_HV_H */
