/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * hvsend.exe - "send to host" for the XP guest (v0.10).
 *
 * Installed as "(Okuru: "send to host").exe" on the desktop and in the Send To menu.
 * Files and folders dropped on it are copied to the folder named in
 * \\tsclient\C\hvxp\host\xp-dest.txt (the host's "XP-kara (from XP)" folder, written by
 * host\make-shortcut.ps1), through the enhanced session's drive redirection.
 *
 * The copy uses SHFileOperation, so XP shows its normal copy dialog with a
 * progress bar, the current file name, the time left and a Cancel button.
 *
 * Japanese text is written as \x escapes so this file stays ASCII.
 */
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#include <windows.h>
#include <shellapi.h>

#define CONF_PATH   L"\\\\tsclient\\C\\hvxp\\host\\xp-dest.txt"

static const WCHAR *TITLE = L"\x30db\x30b9\x30c8\x3078\x9001\x308b";

static void Msg(const WCHAR *text, UINT icon)
{
    MessageBoxW(NULL, text, TITLE, MB_OK | icon | MB_SETFOREGROUND);
}

/* Read the destination folder (one line, ANSI = Shift_JIS on Japanese XP). */
static BOOL ReadDest(WCHAR *dest, DWORD cch)
{
    HANDLE h;
    char raw[1024];
    DWORD got = 0, i;
    int n;

    h = CreateFileW(CONF_PATH, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        return FALSE;
    }
    ReadFile(h, raw, sizeof(raw) - 1, &got, NULL);
    CloseHandle(h);
    for (i = 0; i < got; i++) {
        if (raw[i] == '\r' || raw[i] == '\n') {
            break;
        }
    }
    while (i > 0 && (raw[i - 1] == ' ' || raw[i - 1] == '\\')) {
        i--;
    }
    if (i == 0) {
        return FALSE;
    }
    n = MultiByteToWideChar(CP_ACP, 0, raw, (int)i, dest, (int)cch - 1);
    if (n <= 0) {
        return FALSE;
    }
    dest[n] = 0;
    return TRUE;
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, LPWSTR cmdLine, int show)
{
    WCHAR dest[MAX_PATH + 2], full[MAX_PATH], *from, *p, *part;
    WCHAR text[MAX_PATH + 256];
    LPWSTR *argv;
    SHFILEOPSTRUCTW op;
    int argc, i, rc;
    SIZE_T cch = 1;
    DWORD len;

    UNREFERENCED_PARAMETER(inst);
    UNREFERENCED_PARAMETER(prev);
    UNREFERENCED_PARAMETER(cmdLine);
    UNREFERENCED_PARAMETER(show);

    argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv == NULL) {
        return 1;
    }
    if (argc < 2) {
        Msg(L"\x9001\x308b\x30d5\x30a1\x30a4\x30eb\x3084\x30d5\x30a9\x30eb\x30c0\x30fc\x3092\x3001\x3053\x306e\x30a2\x30a4\x30b3\x30f3\x306b\x30c9\x30e9\x30c3\x30b0\xff06\x30c9\x30ed\x30c3\x30d7\x3057\x3066\x304f\x3060\x3055\x3044\x3002", MB_ICONINFORMATION);
        return 1;
    }

    RtlZeroMemory(dest, sizeof(dest));
    if (!ReadDest(dest, MAX_PATH)) {
        Msg(L"\x30db\x30b9\x30c8\x306e C \x30c9\x30e9\x30a4\x30d6\x304c\x898b\x3048\x307e\x305b\x3093\x3002\r\n\r\n"
              L"\x62e1\x5f35\x30bb\x30c3\x30b7\x30e7\x30f3\x306e\x63a5\x7d9a\x753b\x9762\x3067\x300c\x30aa\x30d7\x30b7\x30e7\x30f3\x306e\x8868\x793a\x300d\x2192\x300c\x30ed\x30fc\x30ab\x30eb \x30ea\x30bd\x30fc\x30b9\x300d\x2192\x300c\x8a73\x7d30\x300d\x2192\x300c\x30c9\x30e9\x30a4\x30d6\x300d\x306e"
              L"\x300c\x30ed\x30fc\x30ab\x30eb \x30c7\x30a3\x30b9\x30af (C:)\x300d\x306b\x30c1\x30a7\x30c3\x30af\x3092\x5165\x308c\x3066\x3001\x63a5\x7d9a\x3057\x76f4\x3057\x3066\x304f\x3060\x3055\x3044\x3002\r\n"
              L"\xff08\x30db\x30b9\x30c8\x5074\x3067 make-shortcut.ps1 \x3092\x5b9f\x884c\x6e08\x307f\x3067\x3042\x308b\x3053\x3068\x3082\x78ba\x8a8d\x3057\x3066\x304f\x3060\x3055\x3044\xff09", MB_ICONWARNING);
        return 1;
    }
    CreateDirectoryW(dest, NULL);           /* the host may have deleted it */

    /* pFrom: full paths separated by NUL, ending with two NULs */
    for (i = 1; i < argc; i++) {
        cch += lstrlenW(argv[i]) + MAX_PATH + 1;
    }
    from = (WCHAR *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, cch * sizeof(WCHAR));
    if (from == NULL) {
        return 1;
    }
    p = from;
    for (i = 1; i < argc; i++) {
        len = GetFullPathNameW(argv[i], MAX_PATH, full, &part);
        if (len == 0 || len >= MAX_PATH) {
            lstrcpynW(full, argv[i], MAX_PATH);
        }
        lstrcpyW(p, full);
        p += lstrlenW(p) + 1;
    }
    *p = 0;

    RtlZeroMemory(&op, sizeof(op));
    op.wFunc  = FO_COPY;
    op.pFrom  = from;
    op.pTo    = dest;                       /* dest[] is zero-filled: double NUL */
    op.fFlags = FOF_NOCONFIRMATION | FOF_NOCONFIRMMKDIR;
    rc = SHFileOperationW(&op);

    if (op.fAnyOperationsAborted) {
        Msg(L"\x30ad\x30e3\x30f3\x30bb\x30eb\x3057\x307e\x3057\x305f\x3002\x9014\x4e2d\x307e\x3067\x9001\x3063\x305f\x30d5\x30a1\x30a4\x30eb\x304c\x6b8b\x3063\x3066\x3044\x308b\x5834\x5408\x304c\x3042\x308a\x307e\x3059\x3002", MB_ICONINFORMATION);
        return 1;
    }
    if (rc != 0) {
        wsprintfW(text, L"\x9001\x308c\x306a\x304b\x3063\x305f\x30d5\x30a1\x30a4\x30eb\x304c\x3042\x308a\x307e\x3059\xff08\x30a8\x30e9\x30fc %d\xff09\x3002\r\n%s", rc, dest);
        Msg(text, MB_ICONWARNING);
        return 1;
    }
    return 0;
}
