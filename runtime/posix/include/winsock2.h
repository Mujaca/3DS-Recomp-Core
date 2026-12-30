/* Sockets fuer net/uds_net.c, siehe windows.h. */
#ifndef POSIX_WINSOCK2_H
#define POSIX_WINSOCK2_H
#include <windows.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int SOCKET;
typedef struct { int unused; } WSADATA;
#define INVALID_SOCKET (-1)
#define SOCKET_ERROR (-1)
#define MAKEWORD(a, b) ((WORD)((a) | (b) << 8))
#define WSAStartup(v, d) ((void)(d), 0)
#define WSACleanup() ((void)0)
#define closesocket close
#define IOC_VENDOR 0x18000000
#define _WSAIOW(x, y) (x | y)
/* UDP ohne "Port nicht erreichbar"-Fehler: beim nicht verbundenen Socket ist
 * das hier ohnehin so. */
static inline int WSAIoctl(SOCKET s, DWORD c, void *in, DWORD n, void *out, DWORD m, DWORD *got, void *o, void *f)
{
    (void)s; (void)c; (void)in; (void)n; (void)out; (void)m; (void)got; (void)o; (void)f;
    return 0;
}
/* Windows ignoriert das erste Argument. */
static inline int px_select(int n, fd_set *r, fd_set *w, fd_set *e, struct timeval *t)
{
    (void)n;
    return select(FD_SETSIZE, r, w, e, t);
}
#define select px_select
#endif
