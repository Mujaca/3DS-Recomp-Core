/* Verbindung zum Vermittlungsserver, siehe relay.h. */
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include <windows.h>
#include <winhttp.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "relay.h"

#define VERSION 1
#define DEFAULT_PORT 8787
#define QUEUE_MAX (256u * 1024u)
#define RETRY_MS 2000
#define RETRY_REFUSED_MS 15000
#define TIMEOUT_MS 5000

enum { M_HELLO = 0x01, M_DATA = 0x02, M_WELCOME = 0x81, M_PACKET = 0x82,
       M_MEMBERS = 0x83, M_REFUSED = 0x84 };

typedef struct Out {
    struct Out *next;
    uint32_t size;
    uint8_t data[];
} Out;

struct Relay {
    CRITICAL_SECTION cs;                /* alles ausser dem Empfaenger */
    CRITICAL_SECTION recv_cs;
    HANDLE thread, wake, out_ready;
    int stop, active;
    unsigned serial;                    /* steigt mit jedem relay_set */
    char url[RELAY_URL_MAX], game[33], room[RELAY_ROOM_MAX + 1];

    HINTERNET live;                     /* offene Anfrage bzw. WebSocket */
    int sending;                        /* Sender-Thread soll laufen */
    RelayState state;
    int slot, members;
    Out *head, **tail;
    uint32_t queued;

    RelayReceiver fn;
    void *ctx;
};

/* ---- Adresse ------------------------------------------------------------- */

typedef struct { int tls, port; wchar_t host[RELAY_URL_MAX], path[RELAY_URL_MAX]; } Address;

static int parse_url(const char *s, Address *a) {
    const char *end, *colon = NULL;
    size_t n;
    memset(a, 0, sizeof(*a));
    if (_strnicmp(s, "wss://", 6) == 0) { a->tls = 1; a->port = 443; s += 6; }
    else if (_strnicmp(s, "ws://", 5) == 0) { a->port = 80; s += 5; }
    else if (strstr(s, "://") != NULL) return 0;
    else a->port = DEFAULT_PORT;
    end = s + strcspn(s, "/");
    for (const char *p = s; p < end; p++) {
        if (*p == ':') colon = p;
        else if (*p == ']') colon = NULL;           /* [IPv6]:port */
        else if ((unsigned char)*p <= ' ' || *p == '@') return 0;
    }
    if (colon != NULL) {
        char *rest;
        long port = strtol(colon + 1, &rest, 10);
        if (rest != end || rest == colon + 1 || port < 1 || port > 65535) return 0;
        a->port = (int)port;
    }
    n = (size_t)((colon != NULL ? colon : end) - s);
    if (n == 0 || n >= RELAY_URL_MAX) return 0;
    for (size_t i = 0; i < n; i++) a->host[i] = (unsigned char)s[i];
    swprintf(a->path, RELAY_URL_MAX, L"%hs", end[0] == '/' && end[1] ? end : "/play");
    return 1;
}

/* ---- Senden -------------------------------------------------------------- */

static void clear_queue(Relay *r) {
    while (r->head != NULL) {
        Out *o = r->head;
        r->head = o->next;
        free(o);
    }
    r->tail = &r->head;
    r->queued = 0;
}

void relay_send(Relay *r, int slot, const void *head, uint32_t head_size,
                const void *body, uint32_t body_size) {
    uint32_t size = 2 + head_size + body_size;
    if (head_size + body_size > RELAY_MAX_DATA) return;
    EnterCriticalSection(&r->cs);
    if (r->state == RELAY_ONLINE && r->members > 1 && r->queued + size <= QUEUE_MAX) {
        Out *o = malloc(sizeof(*o) + size);
        if (o != NULL) {
            o->next = NULL;
            o->size = size;
            o->data[0] = M_DATA;
            o->data[1] = (uint8_t)slot;
            memcpy(o->data + 2, head, head_size);
            if (body_size) memcpy(o->data + 2 + head_size, body, body_size);
            *r->tail = o;
            r->tail = &o->next;
            r->queued += size;
            SetEvent(r->out_ready);
        }
    }
    LeaveCriticalSection(&r->cs);
}

typedef struct { Relay *r; HINTERNET ws; } Sender;

static DWORD WINAPI send_thread(LPVOID arg) {
    Sender *s = arg;
    Relay *r = s->r;
    for (;;) {
        Out *o;
        EnterCriticalSection(&r->cs);
        while (r->sending && r->head == NULL) {
            LeaveCriticalSection(&r->cs);
            WaitForSingleObject(r->out_ready, INFINITE);
            EnterCriticalSection(&r->cs);
        }
        if (!r->sending) { LeaveCriticalSection(&r->cs); return 0; }
        o = r->head;
        r->head = o->next;
        if (r->head == NULL) r->tail = &r->head;
        LeaveCriticalSection(&r->cs);
        /* Ein Fehler hier beendet auch das Empfangen; dort wird aufgeraeumt. */
        WinHttpWebSocketSend(s->ws, WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE, o->data, o->size);
        EnterCriticalSection(&r->cs);
        r->queued -= o->size < r->queued ? o->size : r->queued;
        LeaveCriticalSection(&r->cs);
        free(o);
    }
}

/* ---- Verbindung ---------------------------------------------------------- */

/* Genau einer schliesst das Handle: wer es hier herausnimmt. */
static void close_live(Relay *r) {
    HINTERNET h;
    EnterCriticalSection(&r->cs);
    h = r->live;
    r->live = NULL;
    LeaveCriticalSection(&r->cs);
    if (h != NULL) WinHttpCloseHandle(h);
}

/* Handle fuer close_live hinterlegen; 0, wenn schon etwas Neues gilt. */
static int set_live(Relay *r, HINTERNET h, unsigned serial) {
    int ok;
    EnterCriticalSection(&r->cs);
    ok = !r->stop && r->serial == serial;
    if (ok) r->live = h;
    LeaveCriticalSection(&r->cs);
    if (!ok) WinHttpCloseHandle(h);
    return ok;
}

static void set_state(Relay *r, unsigned serial, RelayState s) {
    EnterCriticalSection(&r->cs);
    if (r->serial == serial) {
        if (r->state != s) printf("[online] Zustand %d\n", (int)s);
        r->state = s;
        if (s != RELAY_ONLINE) { r->members = 0; r->slot = -1; }
    }
    LeaveCriticalSection(&r->cs);
}

/* Eine Nachricht; 0 = Verbindung beenden. */
static int on_message(Relay *r, unsigned serial, const uint8_t *m, uint32_t n, RelayState *end) {
    if (n >= 3 && m[0] == M_PACKET && m[1] < RELAY_SLOTS) {
        EnterCriticalSection(&r->recv_cs);
        if (r->fn != NULL) r->fn(r->ctx, m[1], m + 2, n - 2);
        LeaveCriticalSection(&r->recv_cs);
    } else if (n == 3 && m[0] == M_WELCOME && m[1] < RELAY_SLOTS) {
        EnterCriticalSection(&r->cs);
        if (r->serial == serial) {
            r->slot = m[1];
            r->members = m[2];
            r->state = RELAY_ONLINE;
            printf("[online] verbunden: Platz %d, %d im Raum\n", m[1], m[2]);
        }
        LeaveCriticalSection(&r->cs);
    } else if (n == 2 && m[0] == M_MEMBERS) {
        EnterCriticalSection(&r->cs);
        if (r->serial == serial) r->members = m[1];
        LeaveCriticalSection(&r->cs);
        printf("[online] %d im Raum\n", m[1]);
    } else if (n == 2 && m[0] == M_REFUSED) {
        *end = m[1] == 1 ? RELAY_REFUSED_VERSION : m[1] == 2 ? RELAY_REFUSED_FULL
             : m[1] == 3 ? RELAY_REFUSED_NAME : RELAY_REFUSED_BUSY;
        return 0;
    }
    return 1;
}

static void receive_loop(Relay *r, HINTERNET ws, unsigned serial, RelayState *end) {
    uint8_t buf[RELAY_MAX_DATA + 64];
    uint32_t have = 0;
    for (;;) {
        DWORD got = 0;
        WINHTTP_WEB_SOCKET_BUFFER_TYPE type;
        if (have == sizeof(buf)) return;            /* mehr schickt der Server nie */
        if (WinHttpWebSocketReceive(ws, buf + have, (DWORD)sizeof(buf) - have, &got, &type) != 0) return;
        if (type == WINHTTP_WEB_SOCKET_BINARY_FRAGMENT_BUFFER_TYPE) { have += got; continue; }
        if (type != WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE) return;
        if (!on_message(r, serial, buf, have + got, end)) return;
        have = 0;
    }
}

static HINTERNET open_socket(Relay *r, HINTERNET conn, const Address *a, unsigned serial) {
    DWORD status = 0, n = sizeof(status), keep = 15000;
    HINTERNET ws, req = WinHttpOpenRequest(conn, L"GET", a->path, NULL, WINHTTP_NO_REFERER,
                                           WINHTTP_DEFAULT_ACCEPT_TYPES,
                                           a->tls ? WINHTTP_FLAG_SECURE : 0);
    if (req == NULL || !set_live(r, req, serial)) return NULL;
    if (!WinHttpSetOption(req, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, NULL, 0) ||
        !WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, NULL, 0, 0, 0) ||
        !WinHttpReceiveResponse(req, NULL) ||
        !WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             NULL, &status, &n, NULL) || status != 101) {
        close_live(r);
        return NULL;
    }
    ws = WinHttpWebSocketCompleteUpgrade(req, 0);
    close_live(r);
    if (ws == NULL) return NULL;
    WinHttpSetOption(ws, WINHTTP_OPTION_WEB_SOCKET_KEEPALIVE_INTERVAL, &keep, sizeof(keep));
    return set_live(r, ws, serial) ? ws : NULL;
}

static RelayState run_once(Relay *r, const Address *a, const char *game, const char *room,
                           unsigned serial) {
    RelayState end = RELAY_NO_SERVER;
    HINTERNET ses, conn = NULL, ws = NULL;
    uint8_t hello[64];
    size_t g = strlen(game), m = strlen(room);
    /* Ohne Kennung des Nutzers und ohne Proxy: kurze Wege. */
    ses = WinHttpOpen(L"3ds-port", WINHTTP_ACCESS_TYPE_NO_PROXY, NULL, NULL, 0);
    if (ses != NULL) {
        WinHttpSetTimeouts(ses, TIMEOUT_MS, TIMEOUT_MS, TIMEOUT_MS, TIMEOUT_MS);
        conn = WinHttpConnect(ses, a->host, (INTERNET_PORT)a->port, 0);
    }
    if (conn != NULL) ws = open_socket(r, conn, a, serial);
    if (ws != NULL) {
        hello[0] = M_HELLO;
        hello[1] = VERSION;
        hello[2] = (uint8_t)g;
        memcpy(hello + 3, game, g);
        hello[3 + g] = (uint8_t)m;
        memcpy(hello + 4 + g, room, m);
        if (WinHttpWebSocketSend(ws, WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE, hello,
                                 (DWORD)(4 + g + m)) == 0) {
            Sender s = { r, ws };
            HANDLE t;
            EnterCriticalSection(&r->cs);
            r->sending = 1;
            clear_queue(r);
            LeaveCriticalSection(&r->cs);
            t = CreateThread(NULL, 0, send_thread, &s, 0, NULL);
            receive_loop(r, ws, serial, &end);
            EnterCriticalSection(&r->cs);
            r->sending = 0;
            LeaveCriticalSection(&r->cs);
            SetEvent(r->out_ready);
            close_live(r);              /* loest auch ein haengendes Senden */
            if (t != NULL) {
                WaitForSingleObject(t, INFINITE);
                CloseHandle(t);
            }
        }
        close_live(r);
    }
    if (conn != NULL) WinHttpCloseHandle(conn);
    if (ses != NULL) WinHttpCloseHandle(ses);
    return end;
}

static DWORD WINAPI link_thread(LPVOID arg) {
    Relay *r = arg;
    for (;;) {
        char url[RELAY_URL_MAX], game[33], room[RELAY_ROOM_MAX + 1];
        unsigned serial;
        int active, stop;
        Address a;
        DWORD wait = INFINITE;
        EnterCriticalSection(&r->cs);
        stop = r->stop;
        active = r->active;
        serial = r->serial;
        memcpy(url, r->url, sizeof(url));
        memcpy(game, r->game, sizeof(game));
        memcpy(room, r->room, sizeof(room));
        LeaveCriticalSection(&r->cs);
        if (stop) return 0;
        if (active) {
            size_t n = strlen(room);
            if (!parse_url(url, &a)) set_state(r, serial, RELAY_BAD_ADDRESS);
            else if (n < RELAY_ROOM_MIN) set_state(r, serial, RELAY_REFUSED_NAME);
            else {
                RelayState end = run_once(r, &a, game, room, serial);
                set_state(r, serial, end);
                wait = end == RELAY_NO_SERVER ? RETRY_MS : RETRY_REFUSED_MS;
            }
        }
        WaitForSingleObject(r->wake, wait);
    }
}

/* ---- Oeffentliche Funktionen --------------------------------------------- */

Relay *relay_new(void) {
    Relay *r = calloc(1, sizeof(*r));
    if (r == NULL) return NULL;
    InitializeCriticalSection(&r->cs);
    InitializeCriticalSection(&r->recv_cs);
    r->wake = CreateEventA(NULL, FALSE, FALSE, NULL);
    r->out_ready = CreateEventA(NULL, FALSE, FALSE, NULL);
    r->tail = &r->head;
    r->slot = -1;
    r->thread = CreateThread(NULL, 0, link_thread, r, 0, NULL);
    return r;
}

void relay_flush(Relay *r) {
    for (int i = 0; i < 30; i++) {
        uint32_t left;
        EnterCriticalSection(&r->cs);
        left = r->state == RELAY_ONLINE ? r->queued : 0;
        LeaveCriticalSection(&r->cs);
        if (left == 0) return;
        Sleep(10);
    }
}

void relay_free(Relay *r) {
    if (r == NULL) return;
    relay_receiver(r, NULL, NULL);
    relay_flush(r);
    EnterCriticalSection(&r->cs);
    r->stop = 1;
    LeaveCriticalSection(&r->cs);
    close_live(r);
    SetEvent(r->wake);
    WaitForSingleObject(r->thread, INFINITE);
    CloseHandle(r->thread);
    CloseHandle(r->wake);
    CloseHandle(r->out_ready);
    clear_queue(r);
    DeleteCriticalSection(&r->cs);
    DeleteCriticalSection(&r->recv_cs);
    free(r);
}

void relay_set(Relay *r, const char *url, const char *game, const char *room) {
    EnterCriticalSection(&r->cs);
    r->serial++;
    r->active = url != NULL;
    snprintf(r->url, sizeof(r->url), "%s", url != NULL ? url : "");
    snprintf(r->game, sizeof(r->game), "%s", game != NULL ? game : "");
    snprintf(r->room, sizeof(r->room), "%s", room != NULL ? room : "");
    r->state = r->active ? RELAY_CONNECTING : RELAY_OFF;
    r->members = 0;
    r->slot = -1;
    LeaveCriticalSection(&r->cs);
    close_live(r);
    SetEvent(r->wake);
}

int relay_active(Relay *r) {
    int a;
    EnterCriticalSection(&r->cs);
    a = r->active;
    LeaveCriticalSection(&r->cs);
    return a;
}

RelayState relay_state(Relay *r, int *slot, int *members) {
    RelayState s;
    EnterCriticalSection(&r->cs);
    s = r->state;
    if (slot != NULL) *slot = r->slot;
    if (members != NULL) *members = r->members;
    LeaveCriticalSection(&r->cs);
    return s;
}

void relay_receiver(Relay *r, RelayReceiver fn, void *ctx) {
    EnterCriticalSection(&r->recv_cs);
    r->fn = fn;
    r->ctx = ctx;
    LeaveCriticalSection(&r->recv_cs);
}
