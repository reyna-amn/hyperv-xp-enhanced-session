/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * hvrelay.c - Relay Hyper-V socket connections (\\.\HvSock) to XP's own
 *             RDP server. Runs as a Windows service or in a console.
 *
 *   hvrelay                 run in this console (Ctrl+C to stop)
 *   hvrelay -install        install the "hvrelay" service (auto start)
 *   hvrelay -remove         stop and remove the service
 *   hvrelay -service        (used by the service control manager)
 *
 * For every connection VMConnect makes over the Hyper-V socket:
 *   - connect a TCP socket to 127.0.0.1:3389 (XP's RDP server)
 *   - thread A: HvSock READ  -> TCP send      (host -> RDP server)
 *   - thread B: TCP recv     -> HvSock WRITE  (RDP server -> host)
 *   - each side's end-of-stream is passed on (FIN / shutdown)
 *
 * Each thread opens its own handle to \\.\HvSock, because requests on one
 * synchronous handle are serialized by the I/O manager.
 *
 * It also carries out integration-service requests from hvxp.sys
 * (IOCTL_HVXP_GET_EVENT): shut down / restart XP when Hyper-V asks, and
 * keep XP's clock in sync with the host.
 *
 * Service log: %SystemRoot%\hvrelay.log (restarted when larger than 1 MB).
 *
 * Keep this file ASCII only (WDK 7.1 / CP932 build environment).
 */
#include <winsock2.h>
#include <windows.h>
#include <winioctl.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include "hvxpioctl.h"

#define SERVICE_NAME    "hvrelay"
#define SERVICE_DISPLAY "Hyper-V Enhanced Session Relay (hvxp)"
#define SERVICE_DESC    "Relays VMConnect enhanced session (Hyper-V socket) to the local RDP server."
#define IO_TIMEOUT_MS   1000
#define BUF_SIZE        (64 * 1024)
#define LOG_MAX_SIZE    (1024 * 1024)

typedef struct _CONN {
    ULONG Id;
    SOCKET Sock;
    volatile LONG TcpDone;      /* thread B finished */
} CONN;

static struct sockaddr_in g_Target;
static volatile LONG g_Active = 0;
static volatile LONG g_RdpDown = 0;     /* a connection found the RDP server down */
static HANDLE g_StopEvent = NULL;
static BOOL g_IsService = FALSE;
static CRITICAL_SECTION g_LogLock;
static char g_LogPath[MAX_PATH];

static SERVICE_STATUS_HANDLE g_Ssh = NULL;
static SERVICE_STATUS g_Ss;

/* ---- logging ------------------------------------------------------------ */

static void Log(const char *fmt, ...)
{
    char line[512];
    SYSTEMTIME t;
    va_list ap;
    FILE *f;
    int n;

    GetLocalTime(&t);
    n = _snprintf(line, sizeof(line) - 2, "%04u-%02u-%02u %02u:%02u:%02u ",
                  t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    va_start(ap, fmt);
    _vsnprintf(line + n, sizeof(line) - 2 - n, fmt, ap);
    va_end(ap);
    line[sizeof(line) - 2] = '\0';

    EnterCriticalSection(&g_LogLock);
    if (g_IsService) {
        f = fopen(g_LogPath, "a");
        if (f != NULL && fseek(f, 0, SEEK_END) == 0 && ftell(f) > LOG_MAX_SIZE) {
            fclose(f);
            f = fopen(g_LogPath, "w");     /* start over */
        }
        if (f != NULL) {
            fputs(line, f);
            fclose(f);
        }
    } else {
        fputs(line, stdout);
    }
    LeaveCriticalSection(&g_LogLock);
}

/* ---- device helpers ----------------------------------------------------- */

static HANDLE OpenDev(void)
{
    return CreateFileA("\\\\.\\HvSock", GENERIC_READ | GENERIC_WRITE, 0, NULL,
                       OPEN_EXISTING, 0, NULL);
}

/* Request with only the HVXP_IO header as input. */
static BOOL Ioctl(HANDLE h, DWORD code, ULONG id, ULONG timeout,
                  void *out, DWORD outLen, DWORD *got)
{
    HVXP_IO io;
    io.Id = id;
    io.TimeoutMs = timeout;
    *got = 0;
    return DeviceIoControl(h, code, &io, sizeof(io), out, outLen, got, NULL);
}

static void Ctl(ULONG id, DWORD code)
{
    HANDLE h = OpenDev();
    DWORD got;
    ULONG dummy;
    if (h != INVALID_HANDLE_VALUE) {
        Ioctl(h, code, id, 0, &dummy, sizeof(dummy), &got);
        CloseHandle(h);
    }
}

/* ---- relay -------------------------------------------------------------- */

/* thread B: RDP server -> host */
static DWORD WINAPI TcpToHv(LPVOID p)
{
    CONN *c = (CONN *)p;
    HANDLE h = OpenDev();
    /* [HVXP_IO header][data]: recv() fills the data part. */
    char *buf = (char *)malloc(sizeof(HVXP_IO) + BUF_SIZE);
    char *data = buf + sizeof(HVXP_IO);
    unsigned long total = 0;
    int n, off;
    DWORD got;
    ULONG put;
    HVXP_IO *io;

    if (h == INVALID_HANDLE_VALUE || buf == NULL) {
        goto out;
    }
    for (;;) {
        n = recv(c->Sock, data, BUF_SIZE, 0);
        if (n <= 0) {
            break;
        }
        for (off = 0; off < n; ) {
            /* Put the header right in front of the unsent bytes (the bytes it
             * overwrites were already sent). */
            io = (HVXP_IO *)(data + off - sizeof(HVXP_IO));
            io->Id = c->Id;
            io->TimeoutMs = IO_TIMEOUT_MS;
            put = 0;
            if (!DeviceIoControl(h, IOCTL_HVXP_WRITE, io,
                                 (DWORD)(sizeof(HVXP_IO) + n - off),
                                 &put, sizeof(put), &got, NULL)) {
                Log("  [%lX] write to host failed (error %lu)\n", c->Id, GetLastError());
                goto out;
            }
            off += (int)put;        /* put == 0: buffer full, retry */
        }
        total += (unsigned long)n;
    }
out:
    Log("  [%lX] RDP server -> host: %lu bytes\n", c->Id, total);
    if (h != INVALID_HANDLE_VALUE) {
        Ioctl(h, IOCTL_HVXP_SHUTDOWN, c->Id, 0, &put, sizeof(put), &got);
        CloseHandle(h);
    }
    free(buf);
    InterlockedExchange((LONG *)&c->TcpDone, 1);
    return 0;
}

/*
 * Loopback socket tuning (v0.10).
 * - TCP_NODELAY: drive redirection is request/response; Nagle plus delayed
 *   ACK can hold a small reply for up to 200 ms.
 * - 256 KB buffers: XP's defaults (8 KB) stall a fast sender on loopback.
 */
static void TuneSocket(SOCKET s)
{
    int one = 1, size = 256 * 1024;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof(one));
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, (const char *)&size, sizeof(size));
    setsockopt(s, SOL_SOCKET, SO_SNDBUF, (const char *)&size, sizeof(size));
}

/* connection thread: also runs thread A (host -> RDP server) */
static DWORD WINAPI ConnThread(LPVOID p)
{
    CONN *c = (CONN *)p;
    HANDLE h = INVALID_HANDLE_VALUE, tb = NULL;
    char *buf = NULL;
    unsigned long total = 0;
    int idle = 0, off, w;
    DWORD got, err;

    c->Sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (c->Sock == INVALID_SOCKET ||
        connect(c->Sock, (struct sockaddr *)&g_Target, sizeof(g_Target)) != 0) {
        Log("[%lX] cannot connect to the RDP server (WSA error %d). "
            "Is Remote Desktop enabled?\n", c->Id, WSAGetLastError());
        InterlockedExchange((LONG *)&g_RdpDown, 1);
        goto done;
    }
    TuneSocket(c->Sock);

    tb = CreateThread(NULL, 0, TcpToHv, c, 0, NULL);
    h = OpenDev();
    buf = (char *)malloc(BUF_SIZE);
    if (tb == NULL || h == INVALID_HANDLE_VALUE || buf == NULL) {
        goto done;
    }

    for (;;) {
        if (!Ioctl(h, IOCTL_HVXP_READ, c->Id, IO_TIMEOUT_MS, buf, BUF_SIZE, &got)) {
            err = GetLastError();
            if (err != ERROR_HANDLE_EOF) {
                Log("  [%lX] read from host failed (error %lu)\n", c->Id, err);
            }
            break;
        }
        if (got == 0) {
            /* timeout; give up 10 s after the RDP server side has finished */
            if (c->TcpDone && ++idle >= 10) {
                break;
            }
            continue;
        }
        idle = 0;
        for (off = 0; off < (int)got; off += w) {
            w = send(c->Sock, buf + off, (int)got - off, 0);
            if (w <= 0) {
                goto send_failed;
            }
        }
        total += got;
    }
send_failed:
    Log("  [%lX] host -> RDP server: %lu bytes\n", c->Id, total);
    shutdown(c->Sock, SD_SEND);

    /* let thread B finish; force it after 10 s */
    if (WaitForSingleObject(tb, 10000) == WAIT_TIMEOUT) {
        closesocket(c->Sock);
        c->Sock = INVALID_SOCKET;
        WaitForSingleObject(tb, INFINITE);
    }

done:
    if (tb != NULL) {
        CloseHandle(tb);
    }
    if (h != INVALID_HANDLE_VALUE) {
        CloseHandle(h);
    }
    if (c->Sock != INVALID_SOCKET) {
        closesocket(c->Sock);
    }
    Ctl(c->Id, IOCTL_HVXP_CLOSE);
    Log("[%lX] closed\n", c->Id);
    free(buf);
    free(c);
    InterlockedDecrement((LONG *)&g_Active);
    return 0;
}

/* TRUE if XP's RDP server accepts TCP connections right now. */
static BOOL RdpReady(void)
{
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    BOOL ok;
    if (s == INVALID_SOCKET) {
        return FALSE;
    }
    ok = connect(s, (struct sockaddr *)&g_Target, sizeof(g_Target)) == 0;
    closesocket(s);
    return ok;
}

/* ---- integration-service requests (shutdown, time sync) --------------- */

static BOOL EnablePrivilege(const char *name)
{
    HANDLE tok;
    TOKEN_PRIVILEGES tp;
    BOOL ok;

    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &tok)) {
        return FALSE;
    }
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    ok = LookupPrivilegeValueA(NULL, name, &tp.Privileges[0].Luid) &&
         AdjustTokenPrivileges(tok, FALSE, &tp, 0, NULL, NULL) &&
         GetLastError() == ERROR_SUCCESS;
    CloseHandle(tok);
    return ok;
}

static void HandleTime(const HVXP_EVENT *ev)
{
    FILETIME now, host;
    SYSTEMTIME st;
    ULARGE_INTEGER a, b;
    LONGLONG diffMs;

    GetSystemTimeAsFileTime(&now);
    a.LowPart = now.dwLowDateTime;
    a.HighPart = now.dwHighDateTime;
    b.QuadPart = ev->HostTime;
    diffMs = ((LONGLONG)b.QuadPart - (LONGLONG)a.QuadPart) / 10000;

    /* SYNC (boot, resume): always. SAMPLE (every few seconds): only if off by > 2 s. */
    if (ev->Flags != 1 && diffMs > -2000 && diffMs < 2000) {
        return;
    }
    host.dwLowDateTime  = b.LowPart;
    host.dwHighDateTime = b.HighPart;
    if (!FileTimeToSystemTime(&host, &st)) {
        return;
    }
    EnablePrivilege("SeSystemtimePrivilege");
    if (SetSystemTime(&st)) {
        Log("time sync (%s): clock corrected by %ld ms\n",
            ev->Flags == 1 ? "sync" : "sample", (long)diffMs);
    } else {
        Log("time sync: SetSystemTime failed (error %lu)\n", GetLastError());
    }
}

static void HandleShutdown(const HVXP_EVENT *ev)
{
    BOOL reboot = (ev->Type == HVXP_EVENT_RESTART);
    BOOL force  = (ev->Flags & 1) != 0;

    Log("%s requested by Hyper-V%s\n", reboot ? "restart" : "shutdown",
        force ? " (force)" : "");
    EnablePrivilege("SeShutdownPrivilege");
    if (!InitiateSystemShutdownExA(NULL, (LPSTR)"Hyper-V integration services request",
                                   0, force, reboot, 0x80000000 /* planned */)) {
        Log("InitiateSystemShutdownEx failed (error %lu)\n", GetLastError());
    }
}

/* Runs until g_StopEvent. Polling GET_EVENT also tells the driver we are alive. */
static DWORD WINAPI IcThread(LPVOID unused)
{
    HANDLE h = INVALID_HANDLE_VALUE;
    HVXP_EVENT ev;
    DWORD got;

    (void)unused;
    while (WaitForSingleObject(g_StopEvent, 0) != WAIT_OBJECT_0) {
        if (h == INVALID_HANDLE_VALUE) {
            h = OpenDev();
            if (h == INVALID_HANDLE_VALUE) {
                WaitForSingleObject(g_StopEvent, 2000);
                continue;
            }
        }
        if (!Ioctl(h, IOCTL_HVXP_GET_EVENT, 0, IO_TIMEOUT_MS, &ev, sizeof(ev), &got)) {
            CloseHandle(h);
            h = INVALID_HANDLE_VALUE;
            WaitForSingleObject(g_StopEvent, 2000);
            continue;
        }
        if (got < sizeof(ev)) {
            continue;
        }
        switch (ev.Type) {
        case HVXP_EVENT_TIME:
            HandleTime(&ev);
            break;
        case HVXP_EVENT_SHUTDOWN:
        case HVXP_EVENT_RESTART:
            HandleShutdown(&ev);
            break;
        }
    }
    if (h != INVALID_HANDLE_VALUE) {
        CloseHandle(h);
    }
    return 0;
}

/* Accept loop. Returns when g_StopEvent is signaled.
 *
 * \\.\HvSock is only kept open while XP's RDP server is up: the driver
 * accepts the host's connections only while it is open. Otherwise, at boot,
 * VMConnect's first "is the guest listening?" probe would reach us before
 * the RDP server is ready, fail, and VMConnect would stay in basic session. */
static void RelayLoop(void)
{
    HANDLE h = INVALID_HANDLE_VALUE, th;
    ULONG id;
    DWORD got;
    CONN *c;
    BOOL warned = FALSE;

    HANDLE ic;

    Log("hvrelay started: Hyper-V socket (RDP) -> 127.0.0.1:%u\n", ntohs(g_Target.sin_port));
    ic = CreateThread(NULL, 0, IcThread, NULL, 0, NULL);

    while (WaitForSingleObject(g_StopEvent, 0) != WAIT_OBJECT_0) {
        if (g_RdpDown && h != INVALID_HANDLE_VALUE) {
            Log("RDP server is down: not accepting connections until it is back\n");
            CloseHandle(h);
            h = INVALID_HANDLE_VALUE;
        }
        if (h == INVALID_HANDLE_VALUE) {
            if (!RdpReady()) {
                if (!g_RdpDown) {
                    Log("waiting for the RDP server (127.0.0.1:%u)...\n",
                        ntohs(g_Target.sin_port));
                    InterlockedExchange((LONG *)&g_RdpDown, 1);
                }
                WaitForSingleObject(g_StopEvent, 1000);
                continue;
            }
            if (g_RdpDown) {
                Log("RDP server is ready\n");
                InterlockedExchange((LONG *)&g_RdpDown, 0);
            }
            h = OpenDev();
            if (h == INVALID_HANDLE_VALUE) {
                if (!warned) {
                    Log("cannot open \\\\.\\HvSock (error %lu), is hvxp.sys running? "
                        "retrying...\n", GetLastError());
                    warned = TRUE;
                }
                WaitForSingleObject(g_StopEvent, 2000);
                continue;
            }
            if (warned) {
                Log("\\\\.\\HvSock opened\n");
                warned = FALSE;
            }
        }

        id = 0;
        if (!Ioctl(h, IOCTL_HVXP_ACCEPT, 0, IO_TIMEOUT_MS, &id, sizeof(id), &got)) {
            Log("accept failed (error %lu), reopening the device\n", GetLastError());
            CloseHandle(h);
            h = INVALID_HANDLE_VALUE;
            WaitForSingleObject(g_StopEvent, 1000);
            continue;
        }
        if (id == 0) {
            continue;       /* timeout */
        }
        c = (CONN *)calloc(1, sizeof(CONN));
        if (c == NULL) {
            Ctl(id, IOCTL_HVXP_CLOSE);
            continue;
        }
        c->Id = id;
        c->Sock = INVALID_SOCKET;
        InterlockedIncrement((LONG *)&g_Active);
        Log("[%lX] new connection from VMConnect (%ld active)\n", id, g_Active);
        th = CreateThread(NULL, 0, ConnThread, c, 0, NULL);
        if (th == NULL) {
            Ctl(id, IOCTL_HVXP_CLOSE);
            InterlockedDecrement((LONG *)&g_Active);
            free(c);
        } else {
            CloseHandle(th);
        }
    }
    if (h != INVALID_HANDLE_VALUE) {
        CloseHandle(h);
    }
    if (ic != NULL) {
        WaitForSingleObject(ic, 5000);
        CloseHandle(ic);
    }
    Log("hvrelay stopped\n");
}

/* ---- service ------------------------------------------------------------ */

static void SetState(DWORD state)
{
    g_Ss.dwServiceType      = SERVICE_WIN32_OWN_PROCESS;
    g_Ss.dwCurrentState     = state;
    g_Ss.dwControlsAccepted = (state == SERVICE_RUNNING) ?
                              (SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN) : 0;
    g_Ss.dwWin32ExitCode    = NO_ERROR;
    g_Ss.dwWaitHint         = (state == SERVICE_RUNNING || state == SERVICE_STOPPED) ? 0 : 5000;
    g_Ss.dwCheckPoint       = (state == SERVICE_RUNNING || state == SERVICE_STOPPED) ? 0 : 1;
    SetServiceStatus(g_Ssh, &g_Ss);
}

static VOID WINAPI ServiceCtrl(DWORD code)
{
    if (code == SERVICE_CONTROL_STOP || code == SERVICE_CONTROL_SHUTDOWN) {
        SetState(SERVICE_STOP_PENDING);
        SetEvent(g_StopEvent);
    } else {
        SetServiceStatus(g_Ssh, &g_Ss);
    }
}

static VOID WINAPI ServiceMain(DWORD argc, LPSTR *argv)
{
    (void)argc;
    (void)argv;
    g_Ssh = RegisterServiceCtrlHandlerA(SERVICE_NAME, ServiceCtrl);
    if (g_Ssh == NULL) {
        return;
    }
    SetState(SERVICE_START_PENDING);
    SetState(SERVICE_RUNNING);
    RelayLoop();
    SetState(SERVICE_STOPPED);
}

static int InstallService(void)
{
    char path[MAX_PATH + 16];
    char exe[MAX_PATH];
    SC_HANDLE scm, svc;
    SERVICE_DESCRIPTIONA desc;
    SERVICE_FAILURE_ACTIONSA fa;
    SC_ACTION act[3];

    GetModuleFileNameA(NULL, exe, sizeof(exe));
    _snprintf(path, sizeof(path), "\"%s\" -service", exe);
    path[sizeof(path) - 1] = '\0';

    scm = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS);
    if (scm == NULL) {
        printf("OpenSCManager failed (error %lu). Run as Administrator.\n", GetLastError());
        return 1;
    }
    /* Depends on the hvxp driver, so the driver is started first. */
    svc = CreateServiceA(scm, SERVICE_NAME, SERVICE_DISPLAY, SERVICE_ALL_ACCESS,
                         SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START,
                         SERVICE_ERROR_NORMAL, path, NULL, NULL, "hvxp\0\0",
                         NULL, NULL);
    if (svc == NULL && GetLastError() == ERROR_SERVICE_EXISTS) {
        svc = OpenServiceA(scm, SERVICE_NAME, SERVICE_ALL_ACCESS);
        if (svc != NULL) {
            ChangeServiceConfigA(svc, SERVICE_NO_CHANGE, SERVICE_AUTO_START,
                                 SERVICE_NO_CHANGE, path, NULL, NULL, "hvxp\0\0",
                                 NULL, NULL, NULL);
        }
    }
    if (svc == NULL) {
        printf("CreateService failed (error %lu)\n", GetLastError());
        CloseServiceHandle(scm);
        return 1;
    }

    desc.lpDescription = (LPSTR)SERVICE_DESC;
    ChangeServiceConfig2A(svc, SERVICE_CONFIG_DESCRIPTION, &desc);

    /* Restart automatically if it ever crashes. */
    act[0].Type = SC_ACTION_RESTART; act[0].Delay = 5000;
    act[1].Type = SC_ACTION_RESTART; act[1].Delay = 5000;
    act[2].Type = SC_ACTION_RESTART; act[2].Delay = 30000;
    memset(&fa, 0, sizeof(fa));
    fa.dwResetPeriod = 86400;
    fa.cActions = 3;
    fa.lpsaActions = act;
    ChangeServiceConfig2A(svc, SERVICE_CONFIG_FAILURE_ACTIONS, &fa);

    printf("service '%s' installed (auto start)\n", SERVICE_NAME);
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return 0;
}

static int RemoveService(void)
{
    SC_HANDLE scm, svc;
    SERVICE_STATUS st;
    int i;

    scm = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS);
    if (scm == NULL) {
        printf("OpenSCManager failed (error %lu). Run as Administrator.\n", GetLastError());
        return 1;
    }
    svc = OpenServiceA(scm, SERVICE_NAME, SERVICE_ALL_ACCESS);
    if (svc == NULL) {
        printf("service '%s' is not installed\n", SERVICE_NAME);
        CloseServiceHandle(scm);
        return 0;
    }
    if (ControlService(svc, SERVICE_CONTROL_STOP, &st)) {
        for (i = 0; i < 20 && QueryServiceStatus(svc, &st) &&
                    st.dwCurrentState != SERVICE_STOPPED; i++) {
            Sleep(500);
        }
    }
    if (DeleteService(svc)) {
        printf("service '%s' removed\n", SERVICE_NAME);
    } else {
        printf("DeleteService failed (error %lu)\n", GetLastError());
    }
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return 0;
}

static BOOL WINAPI ConsoleCtrl(DWORD type)
{
    (void)type;
    SetEvent(g_StopEvent);
    return TRUE;
}

int __cdecl main(int argc, char **argv)
{
    WSADATA wsa;
    SERVICE_TABLE_ENTRYA table[2];

    InitializeCriticalSection(&g_LogLock);
    GetWindowsDirectoryA(g_LogPath, MAX_PATH - 16);
    strcat(g_LogPath, "\\hvrelay.log");

    if (argc > 1 && _stricmp(argv[1], "-install") == 0) {
        return InstallService();
    }
    if (argc > 1 && _stricmp(argv[1], "-remove") == 0) {
        return RemoveService();
    }

    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        return 1;
    }
    memset(&g_Target, 0, sizeof(g_Target));
    g_Target.sin_family      = AF_INET;
    g_Target.sin_port        = htons(3389);
    g_Target.sin_addr.s_addr = inet_addr("127.0.0.1");
    g_StopEvent = CreateEvent(NULL, TRUE, FALSE, NULL);

    if (argc > 1 && _stricmp(argv[1], "-service") == 0) {
        g_IsService = TRUE;
        table[0].lpServiceName = (LPSTR)SERVICE_NAME;
        table[0].lpServiceProc = ServiceMain;
        table[1].lpServiceName = NULL;
        table[1].lpServiceProc = NULL;
        if (!StartServiceCtrlDispatcherA(table)) {
            return 1;
        }
        return 0;
    }

    /* console mode */
    SetConsoleCtrlHandler(ConsoleCtrl, TRUE);
    printf("hvrelay (console mode, Ctrl+C to stop). "
           "Stop the hvrelay service first if it is running.\n");
    RelayLoop();
    WSACleanup();
    return 0;
}
