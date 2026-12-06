/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * tcprelay.c - Tiny TCP relay for Windows XP (milestone 0 test tool).
 *
 *   tcprelay <listen_port> <target_host> <target_port>
 *   e.g. tcprelay 13389 127.0.0.1 3389
 *
 * Purpose: check that XP's RDP server accepts a connection that arrives
 * from 127.0.0.1 (loopback). The final project will relay Hyper-V socket
 * connections to 127.0.0.1:3389 in exactly the same way.
 *
 * Keep this file ASCII only (WDK 7.1 / CP932 build environment).
 */
#include <winsock2.h>
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>

typedef struct _PUMP {
    SOCKET From;
    SOCKET To;
    const char *Name;
} PUMP;

typedef struct _CONN {
    SOCKET Client;
    struct sockaddr_in Target;
    LONG Id;
} CONN;

static volatile LONG g_ConnId = 0;
static volatile LONG g_Stop   = 0;
static SOCKET        g_Listener = INVALID_SOCKET;

static BOOL WINAPI CtrlHandler(DWORD Type)
{
    UNREFERENCED_PARAMETER(Type);
    InterlockedExchange((LONG *)&g_Stop, 1);
    if (g_Listener != INVALID_SOCKET) {
        closesocket(g_Listener);   /* makes accept() fail so main() can exit */
    }
    return TRUE;
}

static DWORD WINAPI PumpThread(LPVOID Param)
{
    PUMP *p = (PUMP *)Param;
    char  buf[16384];
    int   n, off, w;
    unsigned long total = 0;

    for (;;) {
        n = recv(p->From, buf, sizeof(buf), 0);
        if (n <= 0) {
            break;
        }
        for (off = 0; off < n; off += w) {
            w = send(p->To, buf + off, n - off, 0);
            if (w <= 0) {
                goto done;
            }
        }
        total += (unsigned long)n;
    }
done:
    shutdown(p->To, SD_SEND);
    printf("  [%s] closed after %lu bytes\n", p->Name, total);
    return 0;
}

static DWORD WINAPI ConnThread(LPVOID Param)
{
    CONN  *c = (CONN *)Param;
    SOCKET target;
    PUMP   up, down;
    HANDLE th[2];

    target = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (target == INVALID_SOCKET ||
        connect(target, (struct sockaddr *)&c->Target, sizeof(c->Target)) != 0) {
        printf("#%ld: connect to target failed (WSA error %d)\n", c->Id, WSAGetLastError());
        if (target != INVALID_SOCKET) {
            closesocket(target);
        }
        closesocket(c->Client);
        free(c);
        return 0;
    }
    printf("#%ld: connected to target\n", c->Id);

    up.From   = c->Client; up.To   = target;    up.Name   = "client->target";
    down.From = target;    down.To = c->Client; down.Name = "target->client";

    th[0] = CreateThread(NULL, 0, PumpThread, &up, 0, NULL);
    th[1] = CreateThread(NULL, 0, PumpThread, &down, 0, NULL);
    if (th[0] == NULL || th[1] == NULL) {
        printf("#%ld: CreateThread failed\n", c->Id);
        closesocket(target);
        closesocket(c->Client);
        if (th[0]) { WaitForSingleObject(th[0], INFINITE); CloseHandle(th[0]); }
        if (th[1]) { WaitForSingleObject(th[1], INFINITE); CloseHandle(th[1]); }
        free(c);
        return 0;
    }

    WaitForMultipleObjects(2, th, TRUE, INFINITE);
    CloseHandle(th[0]);
    CloseHandle(th[1]);
    closesocket(target);
    closesocket(c->Client);
    printf("#%ld: finished\n", c->Id);
    free(c);
    return 0;
}

int __cdecl main(int argc, char **argv)
{
    WSADATA wsa;
    SOCKET  listener;
    struct sockaddr_in local, target, peer;
    struct hostent *he;
    int     peerLen;
    BOOL    reuse = TRUE;

    if (argc != 4) {
        printf("usage: tcprelay <listen_port> <target_host> <target_port>\n");
        printf("  e.g. tcprelay 13389 127.0.0.1 3389\n");
        return 1;
    }
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        printf("WSAStartup failed\n");
        return 1;
    }

    memset(&target, 0, sizeof(target));
    target.sin_family = AF_INET;
    target.sin_port   = htons((u_short)atoi(argv[3]));
    target.sin_addr.s_addr = inet_addr(argv[2]);
    if (target.sin_addr.s_addr == INADDR_NONE) {
        he = gethostbyname(argv[2]);
        if (he == NULL) {
            printf("cannot resolve %s\n", argv[2]);
            return 1;
        }
        memcpy(&target.sin_addr, he->h_addr_list[0], sizeof(target.sin_addr));
    }

    listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listener == INVALID_SOCKET) {
        printf("socket failed (WSA error %d)\n", WSAGetLastError());
        return 1;
    }
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, (const char *)&reuse, sizeof(reuse));
    memset(&local, 0, sizeof(local));
    local.sin_family      = AF_INET;
    local.sin_port        = htons((u_short)atoi(argv[1]));
    local.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(listener, (struct sockaddr *)&local, sizeof(local)) != 0 ||
        listen(listener, SOMAXCONN) != 0) {
        printf("bind/listen on port %s failed (WSA error %d)\n", argv[1], WSAGetLastError());
        return 1;
    }

    printf("tcprelay: 0.0.0.0:%s -> %s:%s  (Ctrl+C to stop)\n", argv[1], argv[2], argv[3]);
    g_Listener = listener;
    SetConsoleCtrlHandler(CtrlHandler, TRUE);

    while (!g_Stop) {
        CONN  *c;
        HANDLE h;
        SOCKET s;

        peerLen = sizeof(peer);
        s = accept(listener, (struct sockaddr *)&peer, &peerLen);
        if (s == INVALID_SOCKET) {
            if (g_Stop) {
                break;
            }
            printf("accept failed (WSA error %d)\n", WSAGetLastError());
            continue;
        }
        c = (CONN *)malloc(sizeof(*c));
        if (c == NULL) {
            closesocket(s);
            continue;
        }
        c->Client = s;
        c->Target = target;
        c->Id     = InterlockedIncrement((LONG *)&g_ConnId);
        printf("#%ld: accepted from %s:%u\n", c->Id,
               inet_ntoa(peer.sin_addr), ntohs(peer.sin_port));

        h = CreateThread(NULL, 0, ConnThread, c, 0, NULL);
        if (h == NULL) {
            closesocket(s);
            free(c);
        } else {
            CloseHandle(h);
        }
    }

    printf("tcprelay: stopped\n");
    WSACleanup();
    return 0;
}
