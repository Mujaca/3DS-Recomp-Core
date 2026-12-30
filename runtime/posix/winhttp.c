/* WebSocket-Client hinter include/winhttp.h: eigene Rahmen ueber einem
 * Socket, TLS mit dem OpenSSL des Systems (erst bei wss:// geladen).
 *
 * Wie bei WinHTTP darf ein anderer Thread ein Handle schliessen, waehrend
 * eines hier wartet: Schliessen trennt nur die Leitung, freigegeben wird
 * alles zusammen mit der Sitzung. */
#include <winhttp.h>

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0          /* macOS: SIGPIPE ist ohnehin aus (win32.c) */
#endif

enum { H_SESSION, H_CONN, H_SOCK };

typedef struct Net {
    int kind;
    struct Net *session, *next;         /* Sitzung: Liste aller ihrer Handles */
    int timeout, keep;
    char host[256], path[256];
    int port, tls, status;
    int fd;
    volatile int closed;
    void *ctx, *ssl;
    CRITICAL_SECTION io, out;           /* ein SSL-Aufruf / eine Nachricht zur Zeit */
    uint8_t in[4096];                   /* schon gelesen, noch nicht verbraucht */
    size_t in_n, in_o;
    uint64_t left;                      /* Rest des laufenden Datenrahmens */
    int fin, idle;
} Net;

/* ---- OpenSSL ---- */
static struct {
    int tried, ok;
    const void *(*TLS_client_method)(void);
    void *(*SSL_CTX_new)(const void *);
    void (*SSL_CTX_free)(void *);
    int (*SSL_CTX_set_default_verify_paths)(void *);
    void (*SSL_CTX_set_verify)(void *, int, void *);
    void *(*SSL_new)(void *);
    void (*SSL_free)(void *);
    int (*SSL_set_fd)(void *, int);
    int (*SSL_connect)(void *);
    int (*SSL_read)(void *, void *, int);
    int (*SSL_write)(void *, const void *, int);
    int (*SSL_get_error)(const void *, int);
    long (*SSL_ctrl)(void *, int, long, void *);
    int (*SSL_set1_host)(void *, const char *);
} T;

static int tls_load(void)
{
    static const char *const names[] = { "libssl.so.3", "libssl.so.1.1", "libssl.3.dylib",
                                         "/opt/homebrew/lib/libssl.3.dylib", "/usr/local/lib/libssl.3.dylib" };
    HMODULE m = NULL;
    size_t i;
    if (T.tried) return T.ok;
    T.tried = 1;
    for (i = 0; !m && i < sizeof(names) / sizeof(names[0]); i++) m = LoadLibraryA(names[i]);
    if (!m) { printf("[online] OpenSSL (libssl) fehlt, wss:// geht nicht\n"); return 0; }
    T.ok = 1;
#define L(n) if ((T.n = (__typeof__(T.n))GetProcAddress(m, #n)) == NULL) T.ok = 0;
    L(TLS_client_method) L(SSL_CTX_new) L(SSL_CTX_free) L(SSL_CTX_set_default_verify_paths)
    L(SSL_CTX_set_verify) L(SSL_new) L(SSL_free) L(SSL_set_fd) L(SSL_connect) L(SSL_read) L(SSL_write)
    L(SSL_get_error) L(SSL_ctrl) L(SSL_set1_host)
#undef L
    return T.ok;
}

/* ---- Leitung ---- */
/* Bereit zum Lesen (POLLIN) bzw. Schreiben? 1 ja, 0 Zeit um, -1 zu */
static int ready(Net *s, short ev, int ms)
{
    struct pollfd p = { s->fd, ev, 0 };
    int r;
    do r = poll(&p, 1, ms); while (r < 0 && errno == EINTR && !s->closed);
    return s->closed || r < 0 ? -1 : r;
}

/* > 0 Bytes, 0 = spaeter (*ev: worauf warten), -1 = Ende */
static int io_once(Net *s, int wr, void *b, size_t n, short *ev)
{
    int r;
    if (s->closed) return -1;
    if (!s->ssl) {
        ssize_t k = wr ? send(s->fd, b, n, MSG_NOSIGNAL) : recv(s->fd, b, n, 0);
        *ev = wr ? POLLOUT : POLLIN;
        if (k > 0) return (int)k;
        return k < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) ? 0 : -1;
    }
    EnterCriticalSection(&s->io);
    r = wr ? T.SSL_write(s->ssl, b, (int)n) : T.SSL_read(s->ssl, b, (int)n);
    if (r <= 0) {
        int e = T.SSL_get_error(s->ssl, r);
        *ev = e == 3 ? POLLOUT : POLLIN;
        r = e == 2 || e == 3 ? 0 : -1;
    }
    LeaveCriticalSection(&s->io);
    return r;
}

static int put(Net *s, const uint8_t *b, size_t n)
{
    while (n > 0) {
        short ev = POLLOUT;
        int k = io_once(s, 1, (void *)(uintptr_t)b, n, &ev);
        if (k < 0 || (k == 0 && ready(s, ev, s->timeout) <= 0)) return 0;
        b += k;
        n -= (size_t)k;
    }
    return 1;
}

static int frame(Net *s, int op, const uint8_t *d, size_t n)
{
    uint8_t *b = (uint8_t *)malloc(n + 14), mask[4];
    size_t h = 2, i;
    int ok;
    if (!b || !SystemFunction036(mask, 4)) { free(b); return 0; }
    b[0] = (uint8_t)(0x80 | op);
    if (n < 126) b[1] = (uint8_t)(0x80 | n);
    else { b[1] = 0x80 | 126; b[2] = (uint8_t)(n >> 8); b[3] = (uint8_t)n; h = 4; }  /* nie ueber 64 KB */
    memcpy(b + h, mask, 4);
    h += 4;
    for (i = 0; i < n; i++) b[h + i] = d[i] ^ mask[i & 3];
    EnterCriticalSection(&s->out);
    ok = put(s, b, h + n);
    LeaveCriticalSection(&s->out);
    free(b);
    return ok;
}

/* Mindestens ein Byte in s->in; beim Warten ab und zu ein Ping. */
static int more(Net *s)
{
    if (s->in_o < s->in_n) return 1;
    s->in_o = s->in_n = 0;
    for (;;) {
        short ev = POLLIN;
        int k = io_once(s, 0, s->in, sizeof(s->in), &ev);
        if (k < 0) return 0;
        if (k > 0) { s->in_n = (size_t)k; s->idle = 0; return 1; }
        k = ready(s, ev, s->keep ? s->keep : s->timeout);
        if (k < 0 || (k == 0 && (!s->keep || ++s->idle > 2 || !frame(s, 9, NULL, 0)))) return 0;
    }
}

static int byte(Net *s) { return more(s) ? s->in[s->in_o++] : -1; }

static int dial(Net *s)
{
    struct addrinfo hints, *list = NULL, *a;
    char port[8], host[256];
    int one = 1;
    size_t n;
    snprintf(host, sizeof(host), "%s", s->host[0] == '[' ? s->host + 1 : s->host);
    if (s->host[0] == '[' && (n = strlen(host)) > 0 && host[n - 1] == ']') host[n - 1] = 0;
    snprintf(port, sizeof(port), "%d", s->port);
    memset(&hints, 0, sizeof(hints));
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, port, &hints, &list) != 0) return 0;
    for (a = list; a && !s->closed; a = a->ai_next) {
        int e = 0, fd = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
        socklen_t el = sizeof(e);
        if (fd < 0) continue;
        fcntl(fd, F_SETFD, FD_CLOEXEC);
        fcntl(fd, F_SETFL, O_NONBLOCK);
        s->fd = fd;
        if ((connect(fd, a->ai_addr, a->ai_addrlen) == 0 || errno == EINPROGRESS) &&
            ready(s, POLLOUT, s->timeout) == 1 &&
            getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &el) == 0 && e == 0) break;
        s->fd = -1;
        close(fd);
    }
    freeaddrinfo(list);
    if (s->fd < 0 || s->closed) return 0;
    setsockopt(s->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    if (!s->tls) return 1;
    if (!tls_load() || (s->ctx = T.SSL_CTX_new(T.TLS_client_method())) == NULL) return 0;
    T.SSL_CTX_set_default_verify_paths(s->ctx);
    T.SSL_CTX_set_verify(s->ctx, 1, NULL);              /* SSL_VERIFY_PEER */
    if ((s->ssl = T.SSL_new(s->ctx)) == NULL) return 0;
    T.SSL_ctrl(s->ssl, 55, 0, host);                    /* Servername (SNI) */
    if (!T.SSL_set1_host(s->ssl, host) || !T.SSL_set_fd(s->ssl, s->fd)) return 0;
    for (;;) {
        int r = T.SSL_connect(s->ssl), e;
        if (r == 1) return 1;
        e = T.SSL_get_error(s->ssl, r);
        if ((e != 2 && e != 3) || ready(s, e == 3 ? POLLOUT : POLLIN, s->timeout) <= 0) {
            printf("[online] TLS-Verbindung abgelehnt\n");
            return 0;
        }
    }
}

/* ---- Schnittstelle ---- */
static Net *net_new(int kind, Net *session)
{
    Net *n = (Net *)calloc(1, sizeof(*n));
    if (!n) return NULL;
    n->kind = kind;
    n->fd = -1;
    InitializeCriticalSection(&n->io);
    InitializeCriticalSection(&n->out);
    if (session) {
        n->session = session;
        n->timeout = session->timeout;
        n->next = session->next;
        session->next = n;
    }
    return n;
}

static void narrow(const wchar_t *s, char *out, size_t n) { WideCharToMultiByte(CP_UTF8, 0, s, -1, out, (int)n, NULL, NULL); }

HINTERNET WinHttpOpen(LPCWSTR agent, DWORD access, LPCWSTR proxy, LPCWSTR bypass, DWORD flags)
{
    Net *n = net_new(H_SESSION, NULL);
    (void)agent; (void)access; (void)proxy; (void)bypass; (void)flags;
    if (n) n->timeout = 5000;
    return n;
}

BOOL WinHttpSetTimeouts(HINTERNET s, int resolve, int connect, int send, int receive)
{
    (void)resolve; (void)send; (void)receive;
    ((Net *)s)->timeout = connect;
    return TRUE;
}

HINTERNET WinHttpConnect(HINTERNET s, LPCWSTR host, INTERNET_PORT port, DWORD r)
{
    Net *n = net_new(H_CONN, (Net *)s);
    (void)r;
    if (!n) return NULL;
    narrow(host, n->host, sizeof(n->host));
    n->port = port;
    return n;
}

HINTERNET WinHttpOpenRequest(HINTERNET c, LPCWSTR verb, LPCWSTR path, LPCWSTR version, LPCWSTR ref,
                             LPCWSTR *accept, DWORD flags)
{
    Net *p = (Net *)c, *n = net_new(H_SOCK, p->session);
    (void)verb; (void)version; (void)ref; (void)accept;
    if (!n) return NULL;
    memcpy(n->host, p->host, sizeof(n->host));
    n->port = p->port;
    n->tls = (flags & WINHTTP_FLAG_SECURE) != 0;
    narrow(path, n->path, sizeof(n->path));
    return n;
}

BOOL WinHttpSetOption(HINTERNET h, DWORD opt, LPVOID v, DWORD n)
{
    if (opt == WINHTTP_OPTION_WEB_SOCKET_KEEPALIVE_INTERVAL && n == 4) ((Net *)h)->keep = (int)*(DWORD *)v;
    return TRUE;
}

BOOL WinHttpSendRequest(HINTERNET r, LPCWSTR headers, DWORD nh, LPVOID body, DWORD nb, DWORD total, DWORD_PTR ctx)
{
    static const char abc[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    Net *s = (Net *)r;
    uint8_t k[18] = { 0 };
    char key[25], b[900];
    int i, n;
    (void)headers; (void)nh; (void)body; (void)nb; (void)total; (void)ctx;
    if (!dial(s) || !SystemFunction036(k, 16)) return FALSE;
    for (i = 0; i < 6; i++) {
        uint32_t v = (uint32_t)k[i * 3] << 16 | (uint32_t)k[i * 3 + 1] << 8 | k[i * 3 + 2];
        int j;
        for (j = 0; j < 4; j++) key[i * 4 + j] = abc[v >> (18 - 6 * j) & 63];
    }
    key[22] = key[23] = '=';
    key[24] = 0;
    n = snprintf(b, sizeof(b), "GET %s HTTP/1.1\r\nHost: %s:%d\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                 "Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n\r\n", s->path, s->host, s->port, key);
    return n > 0 && n < (int)sizeof(b) && put(s, (const uint8_t *)b, (size_t)n);
}

BOOL WinHttpReceiveResponse(HINTERNET r, LPVOID res)
{
    Net *s = (Net *)r;
    char line[1024];
    size_t n = 0;
    int first = 1, total = 0;
    (void)res;
    for (;;) {
        int c = byte(s);
        if (c < 0 || ++total > 16384) return FALSE;
        if (c != '\n') { if (c != '\r' && n + 1 < sizeof(line)) line[n++] = (char)c; continue; }
        line[n] = 0;
        if (n == 0) return s->status != 0;
        if (first && sscanf(line, "HTTP/1.%*d %d", &s->status) != 1) return FALSE;
        first = 0;
        n = 0;
    }
}

BOOL WinHttpQueryHeaders(HINTERNET r, DWORD what, LPCWSTR name, LPVOID out, LPDWORD n, LPDWORD index)
{
    (void)what; (void)name; (void)n; (void)index;
    *(DWORD *)out = (DWORD)((Net *)r)->status;
    return TRUE;
}

/* Die Leitung geht auf ein neues Handle ueber. */
HINTERNET WinHttpWebSocketCompleteUpgrade(HINTERNET r, DWORD_PTR ctx)
{
    Net *s = (Net *)r, *w = net_new(H_SOCK, s->session);
    (void)ctx;
    if (!w) return NULL;
    w->fd = s->fd; w->ssl = s->ssl; w->ctx = s->ctx; w->tls = s->tls;
    memcpy(w->in, s->in, sizeof(w->in));
    w->in_n = s->in_n; w->in_o = s->in_o;
    s->fd = -1; s->ssl = s->ctx = NULL;
    return w;
}

DWORD WinHttpWebSocketSend(HINTERNET w, WINHTTP_WEB_SOCKET_BUFFER_TYPE t, const void *data, DWORD n)
{
    (void)t;
    return n <= 65535 && frame((Net *)w, 2, (const uint8_t *)data, n) ? 0 : 1;
}

DWORD WinHttpWebSocketReceive(HINTERNET w, void *out, DWORD cap, DWORD *got, WINHTTP_WEB_SOCKET_BUFFER_TYPE *t)
{
    Net *s = (Net *)w;
    DWORD n = 0;
    *got = 0;
    while (s->left == 0) {
        int a = byte(s), b = a < 0 ? -1 : byte(s), op = a & 15, i, x;
        uint64_t len = (uint64_t)(b & 127);
        if (b < 0 || (b & 128)) return 1;               /* der Server maskiert nie */
        if (len >= 126) {
            int k = len == 126 ? 2 : 8;
            for (len = 0, i = 0; i < k; i++) { if ((x = byte(s)) < 0) return 1; len = len << 8 | (uint64_t)x; }
        }
        if (op >= 8) {
            uint8_t c[125];
            if (len > sizeof(c)) return 1;
            for (i = 0; i < (int)len; i++) { if ((x = byte(s)) < 0) return 1; c[i] = (uint8_t)x; }
            if (op == 8) { *t = WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE; frame(s, 8, c, len > 2 ? 2 : (size_t)len); return 0; }
            if (op == 9 && !frame(s, 10, c, (size_t)len)) return 1;
            continue;
        }
        if (op == 1) { *t = WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE; return 0; }     /* kommt nie */
        s->fin = (a & 128) != 0;
        s->left = len;
        if (len == 0 && s->fin) { *t = WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE; return 0; }
    }
    while (n < cap && s->left > 0) {
        size_t k;
        if (!more(s)) return 1;
        k = s->in_n - s->in_o;
        if (k > cap - n) k = cap - n;
        if (k > s->left) k = (size_t)s->left;
        memcpy((uint8_t *)out + n, s->in + s->in_o, k);
        s->in_o += k;
        s->left -= k;
        n += (DWORD)k;
    }
    *got = n;
    *t = s->left == 0 && s->fin ? WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE
                                : WINHTTP_WEB_SOCKET_BINARY_FRAGMENT_BUFFER_TYPE;
    return 0;
}

BOOL WinHttpCloseHandle(HINTERNET h)
{
    Net *n = (Net *)h;
    if (n->kind != H_SESSION) {
        n->closed = 1;
        if (n->fd >= 0) shutdown(n->fd, SHUT_RDWR);     /* weckt Wartende */
        return TRUE;
    }
    while (n) {
        Net *next = n->next;
        if (n->ssl) T.SSL_free(n->ssl);
        if (n->ctx) T.SSL_CTX_free(n->ctx);
        if (n->fd >= 0) close(n->fd);
        DeleteCriticalSection(&n->io);
        DeleteCriticalSection(&n->out);
        free(n);
        n = next;
    }
    return TRUE;
}
