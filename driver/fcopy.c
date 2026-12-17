/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * fcopy.c - "Guest Service Interface" integration service: file copy from
 *           the host (Copy-VMFile ... -FileSource Host), milestone 9.
 *
 * Channel 34D14BE3-DEE4-41C8-9AE7-6B174977C192, IC message type 7.
 * The host sends, one transaction at a time:
 *   START_FILE_COPY  file name + directory (UTF-16), flags, size
 *   WRITE_TO_FILE    offset + up to 6 KB of data          (repeated)
 *   COMPLETE_FCOPY   done
 *   CANCEL_FCOPY     abort (the partial file is deleted)
 * and expects an HRESULT in the IC header's status for each message.
 *
 * Linux hands these to a user-space daemon; here the polling thread
 * (PASSIVE_LEVEL) writes the file directly with Zw* calls.
 *
 * Reference: Linux drivers/hv/hv_fcopy.c, tools/hv/hv_fcopy_daemon.c,
 *            include/uapi/linux/hyperv.h
 */
#include "fcopy.h"

#define START_FILE_COPY     0
#define WRITE_TO_FILE       1
#define COMPLETE_FCOPY      2
#define CANCEL_FCOPY        3

#define OVER_WRITE          0x1
#define CREATE_PATH         0x2

#define W_MAX_PATH          260
#define DATA_FRAGMENT       (6 * 1024)

#define HV_S_OK                     0x00000000UL
#define HV_E_FAIL                   0x80004005UL
#define HV_INVALIDARG               0x80070057UL
#define HV_ERROR_ALREADY_EXISTS     0x80070050UL
#define HV_ERROR_DISK_FULL          0x80070070UL

#include <pshpack1.h>
typedef struct _FCOPY_HDR {
    ULONG Operation;
    UCHAR ServiceId0[16];
    UCHAR ServiceId1[16];
} FCOPY_HDR;                                    /* 36 bytes */

typedef struct _FCOPY_START {
    FCOPY_HDR Hdr;
    WCHAR     FileName[W_MAX_PATH];
    WCHAR     PathName[W_MAX_PATH];
    ULONG     CopyFlags;
    ULONG64   FileSize;
} FCOPY_START;                                  /* 1088 bytes */

typedef struct _FCOPY_DATA {
    FCOPY_HDR Hdr;
    ULONG     Pad;
    ULONG64   Offset;
    ULONG     Size;
    UCHAR     Data[DATA_FRAGMENT];
} FCOPY_DATA;                                   /* 52 + 6144 bytes */
#include <poppack.h>

static HANDLE  g_File = NULL;
static ULONG64 g_Written = 0;
static WCHAR   g_Name[W_MAX_PATH];              /* for the log */

static ULONG Hresult(NTSTATUS st)
{
    if (NT_SUCCESS(st))                      return HV_S_OK;
    if (st == STATUS_OBJECT_NAME_COLLISION)  return HV_ERROR_ALREADY_EXISTS;
    if (st == STATUS_DISK_FULL)              return HV_ERROR_DISK_FULL;
    if (st == STATUS_OBJECT_NAME_INVALID ||
        st == STATUS_OBJECT_PATH_SYNTAX_BAD) return HV_INVALIDARG;
    return HV_E_FAIL;
}

static ULONG WLen(const WCHAR *s, ULONG max)
{
    ULONG n = 0;
    while (n < max && s[n] != 0) n++;
    return n;
}

/*
 * Length of PathName without a trailing "\<FileName>".
 *
 * The host treats -DestinationPath as a folder (that is what Linux guests
 * expect), so "Copy-VMFile -DestinationPath C:\dir\a.txt" arrives as
 * PathName "C:\dir\a.txt" + FileName "a.txt".  Taken literally that makes a
 * folder "a.txt" holding the file.  Drop the duplicated name so the file
 * lands in C:\dir; a real folder path ("C:\dir") is left as it is.
 */
static ULONG DirLen(const WCHAR *Path, ULONG PathLen, const WCHAR *File, ULONG FileLen)
{
    ULONG i, start;

    while (PathLen > 3 && Path[PathLen - 1] == L'\\') {
        PathLen--;                      /* "C:\dir\" -> "C:\dir" */
    }
    if (PathLen < FileLen + 3) {
        return PathLen;
    }
    start = PathLen - FileLen;
    if (Path[start - 1] != L'\\') {
        return PathLen;
    }
    for (i = 0; i < FileLen; i++) {
        if (RtlUpcaseUnicodeChar(Path[start + i]) != RtlUpcaseUnicodeChar(File[i])) {
            return PathLen;
        }
    }
    return start - 1;                   /* "C:\dir\a.txt" -> "C:\dir" */
}

static NTSTATUS OpenDir(PUNICODE_STRING Path)
{
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK io;
    HANDLE h;
    NTSTATUS st;

    InitializeObjectAttributes(&oa, Path, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    st = ZwCreateFile(&h, FILE_LIST_DIRECTORY | SYNCHRONIZE, &oa, &io, NULL,
                      FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN_IF,
                      FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
    if (NT_SUCCESS(st)) {
        ZwClose(h);
    }
    return st;
}

/* Create every directory of "\??\C:\a\b\c" (Path->Buffer is modified temporarily). */
static NTSTATUS CreatePath(PUNICODE_STRING Path)
{
    USHORT n = Path->Length / sizeof(WCHAR), i, saved = Path->Length;
    NTSTATUS st = STATUS_SUCCESS;

    /* skip "\??\X:\" */
    for (i = 7; i <= n; i++) {
        if (i == n || Path->Buffer[i] == L'\\') {
            Path->Length = (USHORT)(i * sizeof(WCHAR));
            st = OpenDir(Path);
            if (!NT_SUCCESS(st)) {
                break;
            }
        }
    }
    Path->Length = saved;
    return st;
}

static VOID CloseFile(BOOLEAN Delete)
{
    IO_STATUS_BLOCK io;
    FILE_DISPOSITION_INFORMATION di;

    if (g_File == NULL) {
        return;
    }
    if (Delete) {
        di.DeleteFile = TRUE;
        ZwSetInformationFile(g_File, &io, &di, sizeof(di), FileDispositionInformation);
    }
    ZwClose(g_File);
    g_File = NULL;
}

static ULONG StartCopy(const FCOPY_START *m)
{
    ULONG fileLen = WLen(m->FileName, W_MAX_PATH);
    ULONG pathLen = WLen(m->PathName, W_MAX_PATH);
    ULONG bytes = (4 + pathLen + 1 + fileLen + 1) * sizeof(WCHAR);
    UNICODE_STRING full, dir;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK io;
    PWCHAR buf;
    NTSTATUS st;
    ULONG n = 0;

    CloseFile(TRUE);                    /* a previous copy that never completed */
    if (fileLen == 0 || pathLen < 2 || m->PathName[1] != L':') {
        return HV_INVALIDARG;           /* only "X:\..." paths */
    }
    HVLOG(2, ("hvxp: fcopy: path '%.*ws' file '%.*ws' flags 0x%lX\n",
             pathLen, m->PathName, fileLen, m->FileName, m->CopyFlags));
    pathLen = DirLen(m->PathName, pathLen, m->FileName, fileLen);

    buf = (PWCHAR)ExAllocatePoolWithTag(PagedPool, bytes, 'pcvH');
    if (buf == NULL) {
        return HV_E_FAIL;
    }
    RtlCopyMemory(buf, L"\\??\\", 4 * sizeof(WCHAR));
    n = 4;
    RtlCopyMemory(buf + n, m->PathName, pathLen * sizeof(WCHAR));
    n += pathLen;
    if (buf[n - 1] == L'\\') {
        n--;                            /* "C:\" -> "C:" */
    }

    dir.Buffer = buf;
    dir.Length = (USHORT)(n * sizeof(WCHAR));
    dir.MaximumLength = (USHORT)bytes;
    if (m->CopyFlags & CREATE_PATH) {
        st = CreatePath(&dir);
        if (!NT_SUCCESS(st)) {
            HVLOG(0, ("hvxp: fcopy: cannot create the folder (0x%08X)\n", st));
            ExFreePool(buf);
            return Hresult(st);
        }
    }

    buf[n++] = L'\\';
    RtlCopyMemory(buf + n, m->FileName, fileLen * sizeof(WCHAR));
    n += fileLen;
    full.Buffer = buf;
    full.Length = (USHORT)(n * sizeof(WCHAR));
    full.MaximumLength = (USHORT)bytes;

    InitializeObjectAttributes(&oa, &full, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    st = ZwCreateFile(&g_File, GENERIC_WRITE | DELETE | SYNCHRONIZE, &oa, &io, NULL,
                      FILE_ATTRIBUTE_NORMAL, 0,
                      (m->CopyFlags & OVER_WRITE) ? FILE_OVERWRITE_IF : FILE_CREATE,
                      FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT | FILE_SEQUENTIAL_ONLY,
                      NULL, 0);
    ExFreePool(buf);
    if (!NT_SUCCESS(st)) {
        g_File = NULL;
        HVLOG(0, ("hvxp: fcopy: cannot create the file (0x%08X)\n", st));
        return Hresult(st);
    }
    g_Written = 0;
    RtlZeroMemory(g_Name, sizeof(g_Name));
    RtlCopyMemory(g_Name, m->FileName, (fileLen < W_MAX_PATH - 1 ? fileLen : W_MAX_PATH - 1) * sizeof(WCHAR));
    HVLOG(1, ("hvxp: fcopy: receiving %ws (%I64u bytes)\n", g_Name, m->FileSize));
    return HV_S_OK;
}

static ULONG WriteData(const FCOPY_DATA *m, ULONG Avail)
{
    IO_STATUS_BLOCK io;
    LARGE_INTEGER off;
    NTSTATUS st;

    if (g_File == NULL) {
        return HV_E_FAIL;
    }
    if (m->Size > DATA_FRAGMENT || FIELD_OFFSET(FCOPY_DATA, Data) + m->Size > Avail) {
        return HV_INVALIDARG;
    }
    off.QuadPart = (LONGLONG)m->Offset;
    st = ZwWriteFile(g_File, NULL, NULL, NULL, &io, (PVOID)m->Data, m->Size, &off, NULL);
    if (NT_SUCCESS(st)) {
        g_Written += m->Size;
    } else {
        HVLOG(0, ("hvxp: fcopy: write failed (0x%08X)\n", st));
    }
    return Hresult(st);
}

ULONG FcopyMessage(PUCHAR Msg, ULONG Len)
{
    const FCOPY_HDR *h = (const FCOPY_HDR *)Msg;

    if (Len < sizeof(FCOPY_HDR)) {
        return HV_INVALIDARG;
    }
    switch (h->Operation) {
    case START_FILE_COPY:
        if (Len < sizeof(FCOPY_START)) {
            return HV_INVALIDARG;
        }
        return StartCopy((const FCOPY_START *)Msg);

    case WRITE_TO_FILE:
        if (Len < FIELD_OFFSET(FCOPY_DATA, Data)) {
            return HV_INVALIDARG;
        }
        return WriteData((const FCOPY_DATA *)Msg, Len);

    case COMPLETE_FCOPY:
        if (g_File != NULL) {
            HVLOG(1, ("hvxp: fcopy: %ws done (%I64u bytes)\n", g_Name, g_Written));
        }
        CloseFile(FALSE);
        return HV_S_OK;

    case CANCEL_FCOPY:
        HVLOG(1, ("hvxp: fcopy: cancelled by the host\n"));
        CloseFile(TRUE);
        return HV_S_OK;
    }
    return HV_INVALIDARG;
}

VOID FcopyCleanup(VOID)
{
    CloseFile(TRUE);
}
