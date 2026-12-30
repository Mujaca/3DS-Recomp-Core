/* Lokaler Funk ueber UDP auf 127.0.0.1, siehe uds_net.h.
 *
 * Der Host ist wie auf der Konsole Zugangspunkt und Verteiler: Clients reden
 * nur mit ihm, er reicht Pakete weiter. Sein Leuchtfeuer (alle 100 ms, sofort
 * bei Aenderungen) traegt Netz und Knotenliste; damit gleichen Clients ihren
 * Stand ab und merken, dass der Host weg ist. */
#include <winsock2.h>
#include <windows.h>

#include <stdlib.h>
#include <string.h>

#include "uds_net.h"
#include "relay.h"

#define MAGIC 0x31534455u            /* "UDS1" */
#define BEACON_MS 100
#define PING_MS 500
#define BEACON_KEEP_MS 1500          /* so lange gilt ein Netz als in Reichweite */
#define LOST_MS 5000
#define CONNECT_RETRY_MS 50
#define QUEUE_MIN 0x10000u           /* Sockel je Bind: der Port liest nur im Bildtakt */
#define MAX_SPECTATORS 4
#define MAX_PEERS (UDS_MAX_NODES + MAX_SPECTATORS)
#define MAX_NETS UDS_PORTS

#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif

enum { P_PROBE = 1, P_BEACON, P_CONNECT, P_ACCEPT, P_REJECT, P_DATA, P_PING, P_BYE };

typedef struct {
    uint32_t magic;
    uint16_t type, src;              /* Absender-Id; der Host traegt sie selbst ein */
    uint32_t net_id;                 /* wie im Netz-Block, unveraendert */
    uint32_t nonce;                  /* CONNECT/ACCEPT/REJECT: Versuch */
    uint32_t key;                    /* CONNECT: Hash des Passworts */
    uint16_t dst, id;                /* DATA: Ziel; ACCEPT: vergebene Id */
    uint8_t channel, spectator, pad[2];
} Head;

typedef struct {
    int used, spectator;
    uint16_t id;
    uint32_t nonce;
    ULONGLONG seen;
    struct sockaddr_in addr;
} Peer;

typedef struct Frame {
    struct Frame *next;
    uint32_t size;
    uint16_t src;
    uint8_t data[];
} Frame;

typedef struct {
    int used, fresh;
    uint32_t id, limit, bytes;
    uint8_t channel;
    uint16_t node;
    Frame *head, **tail;
} Bind;

struct UdsNet {
    CRITICAL_SECTION cs;
    HANDLE thread, answer;           /* answer: CONNECT beantwortet */
    volatile LONG stop;
    SOCKET sock;
    int port_base, port;
    Relay *relay;                    /* NULL oder abgeschaltet: 127.0.0.1 */

    int state;
    int status_event;
    uint32_t reason;
    uint16_t my_id, mask, changed;
    UdsBeacon cur;                   /* eigenes bzw. verbundenes Netz */
    uint8_t me[UDS_NODE_SIZE];
    uint32_t key, seed;

    Peer peers[MAX_PEERS];           /* Host: Clients und Zuschauer */
    struct sockaddr_in host_addr;    /* Client */
    ULONGLONG host_seen, next_beacon, next_ping;

    int connecting;                  /* 1 laeuft, 2 angenommen, -1 abgelehnt */
    uint32_t nonce;
    Head request;

    struct { int used; UdsBeacon b; ULONGLONG seen; } nets[MAX_NETS];
    Bind binds[UDS_MAX_BINDS];
};

/* ---- Hilfen ------------------------------------------------------------- */

static uint32_t be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static uint32_t raw32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

static uint16_t node_id(const uint8_t *n) { return (uint16_t)(n[0x20] | n[0x21] << 8); }

static uint32_t next_random(UdsNet *u) {
    u->seed ^= u->seed << 13; u->seed ^= u->seed >> 17; u->seed ^= u->seed << 5;
    return u->seed;
}

static uint32_t hash_key(const void *p, uint32_t n) {
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < n; i++) h = (h ^ ((const uint8_t *)p)[i]) * 16777619u;
    return h;
}

/* SHA-1 fuer die Pruefsumme im Netz-Block; Eingabe hoechstens 0xFC Byte. */
static void sha1_short(const uint8_t *in, uint32_t n, uint8_t *out) {
    uint32_t h[5] = {0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u};
    uint8_t m[320] = {0};
    uint32_t total = (n + 9 + 63) & ~63u;
    memcpy(m, in, n);
    m[n] = 0x80;
    m[total - 2] = (uint8_t)(n * 8 >> 8);
    m[total - 1] = (uint8_t)(n * 8);
    for (uint32_t o = 0; o < total; o += 64) {
        uint32_t w[80], a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; i++) {
            uint32_t f, k, t;
            if (i < 16) w[i] = be32(m + o + i * 4);
            else { t = w[i-3] ^ w[i-8] ^ w[i-14] ^ w[i-16]; w[i] = t << 1 | t >> 31; }
            if (i < 20) { f = (b & c) | (~b & d); k = 0x5A827999u; }
            else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1u; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDCu; }
            else { f = b ^ c ^ d; k = 0xCA62C1D6u; }
            t = (a << 5 | a >> 27) + f + e + k + w[i];
            e = d; d = c; c = b << 30 | b >> 2; b = a; a = t;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
    }
    for (int i = 0; i < 20; i++) out[i] = (uint8_t)(h[i / 4] >> (24 - i % 4 * 8));
}

/* Ein Block aus dem Netz darf nie ueber die Puffer hinaus zeigen. */
static int net_valid(const uint8_t *net) {
    return net[0x3F] <= UDS_APPDATA_MAX && net[0x1D] <= UDS_MAX_NODES;
}

static void net_seal(UdsNet *u) {
    uint8_t *net = u->cur.net;
    int n = 0;
    for (int i = 0; i < UDS_MAX_NODES; i++) n += u->mask >> i & 1;
    net[0x1C] = (uint8_t)n;
    memset(net + 0x2B, 0, 20);
    sha1_short(net + 0x0C, 0x34u + net[0x3F], net + 0x2B);
}

static void status_changed(UdsNet *u, uint32_t reason) {
    u->reason = reason;
    u->status_event = 1;
}

/* ---- Senden ------------------------------------------------------------- */

static struct sockaddr_in port_addr(int port) {
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons((uint16_t)port);
    return a;
}

/* Teilnehmer hinter dem Server: Adresse 0.0.0.0, "Port" = Platz + 1. Echte
 * Ports liegen weit darueber, find_peer kommt also mit dem Port aus. */
static struct sockaddr_in slot_addr(int slot) {
    struct sockaddr_in a = port_addr(slot + 1);
    a.sin_addr.s_addr = 0;
    return a;
}

static int online(UdsNet *u) { return u->relay != NULL && relay_active(u->relay); }

static Head make_head(UdsNet *u, uint16_t type) {
    Head h;
    memset(&h, 0, sizeof(h));
    h.magic = MAGIC;
    h.type = type;
    h.src = u->my_id;
    h.net_id = raw32(u->cur.net + 0x18);
    return h;
}

static void send_packet(UdsNet *u, const struct sockaddr_in *to, const Head *h,
                        const void *body, uint32_t size) {
    uint8_t b[sizeof(Head) + sizeof(UdsBeacon) + UDS_MAX_DATA];
    if (to->sin_addr.s_addr == 0) {
        if (u->relay != NULL)
            relay_send(u->relay, ntohs(to->sin_port) - 1, h, sizeof(*h), body, size);
        return;
    }
    memcpy(b, h, sizeof(*h));
    if (size) memcpy(b + sizeof(*h), body, size);
    sendto(u->sock, (const char *)b, (int)(sizeof(*h) + size), 0,
           (const struct sockaddr *)to, sizeof(*to));
}

static void send_all(UdsNet *u, const Head *h, const void *body, uint32_t size) {
    if (online(u)) {
        relay_send(u->relay, RELAY_ALL, h, sizeof(*h), body, size);
        return;
    }
    for (int i = 0; i < UDS_PORTS; i++) {
        struct sockaddr_in a = port_addr(u->port_base + i);
        if (u->port_base + i != u->port) send_packet(u, &a, h, body, size);
    }
}

static void send_beacon(UdsNet *u) {
    Head h = make_head(u, P_BEACON);
    send_all(u, &h, &u->cur, sizeof(u->cur));
    u->next_beacon = GetTickCount64() + BEACON_MS;
}

/* ---- Datenpakete -------------------------------------------------------- */

static void deliver(UdsNet *u, uint16_t src, uint8_t channel, const uint8_t *data, uint32_t size) {
    for (int i = 0; i < UDS_MAX_BINDS; i++) {
        Bind *b = &u->binds[i];
        Frame *f;
        if (!b->used || b->channel != channel) continue;
        if (b->node != UDS_BROADCAST && b->node != src) continue;
        if (b->bytes + size > b->limit) continue;       /* voll: wie auf der Konsole weg */
        f = malloc(sizeof(*f) + size);
        if (f == NULL) continue;
        f->next = NULL;
        f->size = size;
        f->src = src;
        memcpy(f->data, data, size);
        *b->tail = f;
        b->tail = &f->next;
        b->bytes += size;
        b->fresh = 1;
    }
}

/* Host: Paket an alle passenden Teilnehmer ausser dem Absender. */
static void host_route(UdsNet *u, const Head *in, uint16_t src, const uint8_t *data, uint32_t size) {
    Head h = *in;
    h.src = src;
    if (src != UDS_HOST_ID && (h.dst == UDS_BROADCAST || h.dst == UDS_HOST_ID))
        deliver(u, src, h.channel, data, size);
    for (int i = 0; i < MAX_PEERS; i++) {
        Peer *p = &u->peers[i];
        if (!p->used || (!p->spectator && p->id == src)) continue;
        if (h.dst == UDS_BROADCAST || (!p->spectator && p->id == h.dst))
            send_packet(u, &p->addr, &h, data, size);
    }
}

/* ---- Teilnehmer --------------------------------------------------------- */

static Peer *find_peer(UdsNet *u, const struct sockaddr_in *a) {
    for (int i = 0; i < MAX_PEERS; i++)
        if (u->peers[i].used && u->peers[i].addr.sin_port == a->sin_port) return &u->peers[i];
    return NULL;
}

static void drop_peer(UdsNet *u, Peer *p) {
    p->used = 0;
    if (p->spectator) return;
    u->mask &= (uint16_t)~(1u << (p->id - 1));
    u->changed |= (uint16_t)(1u << (p->id - 1));
    memset(u->cur.nodes[p->id - 1], 0, UDS_NODE_SIZE);
    net_seal(u);
    status_changed(u, 1);
    send_beacon(u);
}

static void reset_net(UdsNet *u) {
    u->state = UDS_IDLE;
    u->my_id = u->mask = u->changed = 0;
    u->status_event = 0;
    u->reason = 0;
    memset(&u->cur, 0, sizeof(u->cur));
    memset(u->peers, 0, sizeof(u->peers));
}

static void lost_host(UdsNet *u) {
    reset_net(u);
    status_changed(u, 4);
}

static void on_connect(UdsNet *u, const Head *h, const uint8_t *node, const struct sockaddr_in *from) {
    Head r = make_head(u, P_REJECT);
    Peer *p = find_peer(u, from), *slot = NULL;
    uint16_t id = UDS_BROADCAST;
    int attr = u->cur.net[0x17], ok;
    r.nonce = h->nonce;
    if (p != NULL && p->nonce == h->nonce) {        /* Antwort ging verloren */
        r.type = P_ACCEPT;
        r.id = p->id;
        send_packet(u, from, &r, &u->cur, sizeof(u->cur));
        return;
    }
    if (p != NULL) drop_peer(u, p);
    for (int i = 0; i < MAX_PEERS && slot == NULL; i++)
        if (!u->peers[i].used) slot = &u->peers[i];
    ok = slot != NULL && h->key == u->key && !(attr & (h->spectator ? 1 : 2));
    if (ok && !h->spectator) {
        int i = 0;
        while (i < u->cur.net[0x1D] && (u->mask >> i & 1)) i++;
        ok = i < u->cur.net[0x1D];
        id = (uint16_t)(i + 1);
    }
    if (!ok) {
        send_packet(u, from, &r, NULL, 0);
        return;
    }
    memset(slot, 0, sizeof(*slot));
    slot->used = 1;
    slot->spectator = h->spectator != 0;
    slot->id = id;
    slot->nonce = h->nonce;
    slot->seen = GetTickCount64();
    slot->addr = *from;
    if (!slot->spectator) {
        uint8_t *n = u->cur.nodes[id - 1];
        memcpy(n, node, UDS_NODE_SIZE);
        n[0x20] = (uint8_t)id;
        n[0x21] = 0;
        u->mask |= (uint16_t)(1u << (id - 1));
        u->changed |= (uint16_t)(1u << (id - 1));
        net_seal(u);
        status_changed(u, 1);
    }
    r.type = P_ACCEPT;
    r.id = id;
    send_packet(u, from, &r, &u->cur, sizeof(u->cur));
    send_beacon(u);
}

/* Client: Stand des Hosts uebernehmen. */
static void take_beacon(UdsNet *u, const UdsBeacon *b) {
    uint16_t mask = 0;
    for (int i = 0; i < UDS_MAX_NODES; i++)
        if (node_id(b->nodes[i]) == i + 1) mask |= (uint16_t)(1u << i);
    u->cur = *b;
    u->host_seen = GetTickCount64();
    if (mask != u->mask) {
        u->changed |= mask ^ u->mask;
        u->mask = mask;
        status_changed(u, 1);
    }
}

static void remember_net(UdsNet *u, const UdsBeacon *b) {
    int slot = -1;
    for (int i = 0; i < MAX_NETS; i++) {
        if (u->nets[i].used && memcmp(u->nets[i].b.net, b->net, 6) == 0) { slot = i; break; }
        if (!u->nets[i].used && slot < 0) slot = i;
    }
    if (slot < 0) return;
    u->nets[slot].used = 1;
    u->nets[slot].b = *b;
    u->nets[slot].seen = GetTickCount64();
}

static void forget_net(UdsNet *u, uint32_t net_id) {
    for (int i = 0; i < MAX_NETS; i++)
        if (u->nets[i].used && raw32(u->nets[i].b.net + 0x18) == net_id) u->nets[i].used = 0;
}

static void on_packet(UdsNet *u, const uint8_t *buf, uint32_t len, const struct sockaddr_in *from) {
    Head h;
    UdsBeacon b;
    const uint8_t *body = buf + sizeof(h);
    uint32_t size = len - (uint32_t)sizeof(h);
    int is_client = u->state == UDS_IS_CLIENT || u->state == UDS_IS_SPECTATOR;
    int from_host, mine;
    if (len < sizeof(h)) return;
    memcpy(&h, buf, sizeof(h));
    if (h.magic != MAGIC) return;
    from_host = is_client && from->sin_port == u->host_addr.sin_port
                && h.net_id == raw32(u->cur.net + 0x18);
    mine = u->state == UDS_IS_HOST && h.net_id == raw32(u->cur.net + 0x18);
    if (h.type == P_BEACON || h.type == P_ACCEPT) {
        if (size != sizeof(b)) return;
        memcpy(&b, body, sizeof(b));
        if (!net_valid(b.net)) return;
    }
    switch (h.type) {
    case P_PROBE:
        if (u->state == UDS_IS_HOST) {
            Head r = make_head(u, P_BEACON);
            send_packet(u, from, &r, &u->cur, sizeof(u->cur));
        }
        break;
    case P_BEACON:
        remember_net(u, &b);
        if (from_host) take_beacon(u, &b);
        break;
    case P_CONNECT:
        if (mine && size == UDS_NODE_SIZE) on_connect(u, &h, body, from);
        break;
    case P_ACCEPT:
        if (u->connecting != 1 || h.nonce != u->nonce) break;
        if (!u->request.spectator && (h.id < 2 || h.id > UDS_MAX_NODES)) break;
        u->state = u->request.spectator ? UDS_IS_SPECTATOR : UDS_IS_CLIENT;
        u->my_id = u->request.spectator ? UDS_BROADCAST : h.id;
        u->host_addr = *from;
        u->mask = u->changed = 0;
        take_beacon(u, &b);
        status_changed(u, 1);
        u->next_ping = 0;
        u->connecting = 2;
        SetEvent(u->answer);
        break;
    case P_REJECT:
        if (u->connecting == 1 && h.nonce == u->nonce) {
            u->connecting = -1;
            SetEvent(u->answer);
        }
        break;
    case P_DATA:
        if (size > UDS_MAX_DATA) break;
        if (from_host) {
            u->host_seen = GetTickCount64();
            deliver(u, h.src, h.channel, body, size);
        } else if (mine) {
            Peer *p = find_peer(u, from);
            if (p == NULL || p->spectator) break;
            p->seen = GetTickCount64();
            host_route(u, &h, p->id, body, size);
        }
        break;
    case P_PING:
        if (mine) {
            Peer *p = find_peer(u, from);
            if (p != NULL) p->seen = GetTickCount64();
            else {                                  /* haelt sich irrtuemlich fuer verbunden */
                Head r = make_head(u, P_BYE);
                send_packet(u, from, &r, NULL, 0);
            }
        }
        break;
    case P_BYE:
        if (from_host) lost_host(u);
        else if (mine) {
            Peer *p = find_peer(u, from);
            if (p != NULL) drop_peer(u, p);
        } else forget_net(u, h.net_id);
        break;
    default:
        break;
    }
}

static void tick(UdsNet *u) {
    ULONGLONG now = GetTickCount64();
    for (int i = 0; i < MAX_NETS; i++)
        if (u->nets[i].used && now - u->nets[i].seen > BEACON_KEEP_MS) u->nets[i].used = 0;
    if (u->state == UDS_IS_HOST) {
        for (int i = 0; i < MAX_PEERS; i++)
            if (u->peers[i].used && now - u->peers[i].seen > LOST_MS) drop_peer(u, &u->peers[i]);
        if (now >= u->next_beacon) send_beacon(u);
    } else if (u->state == UDS_IS_CLIENT || u->state == UDS_IS_SPECTATOR) {
        if (now - u->host_seen > LOST_MS) lost_host(u);
        else if (now >= u->next_ping) {
            Head h = make_head(u, P_PING);
            send_packet(u, &u->host_addr, &h, NULL, 0);
            u->next_ping = now + PING_MS;
        }
    }
}

/* Laeuft im Empfangs-Thread des Relays. */
static void from_relay(void *ctx, int slot, const uint8_t *data, uint32_t size) {
    UdsNet *u = ctx;
    struct sockaddr_in from = slot_addr(slot);
    EnterCriticalSection(&u->cs);
    if (online(u)) on_packet(u, data, size, &from);
    LeaveCriticalSection(&u->cs);
}

static DWORD WINAPI net_thread(LPVOID arg) {
    UdsNet *u = arg;
    uint8_t buf[4096];
    while (!u->stop) {
        fd_set set;
        struct timeval tv = {0, 20000};
        FD_ZERO(&set);
        FD_SET(u->sock, &set);
        if (select(0, &set, NULL, NULL, &tv) > 0) {
            struct sockaddr_in from;
            int fl = sizeof(from);
            int n = recvfrom(u->sock, (char *)buf, sizeof(buf), 0, (struct sockaddr *)&from, (void *)&fl);
            if (n > 0) {
                EnterCriticalSection(&u->cs);
                if (!online(u)) on_packet(u, buf, (uint32_t)n, &from);
                LeaveCriticalSection(&u->cs);
            }
        }
        EnterCriticalSection(&u->cs);
        tick(u);
        LeaveCriticalSection(&u->cs);
    }
    return 0;
}

/* ---- Oeffentliche Funktionen -------------------------------------------- */

UdsNet *uds_open(int port_base, const uint8_t *node) {
    WSADATA wd;
    UdsNet *u;
    LARGE_INTEGER qpc;
    DWORD off = 0, got;
    int size = 1 << 20, i;
    Head h;
    if (WSAStartup(MAKEWORD(2, 2), &wd) != 0) return NULL;
    u = calloc(1, sizeof(*u));
    if (u == NULL) { WSACleanup(); return NULL; }
    u->port_base = port_base;
    u->sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    for (i = 0; u->sock != INVALID_SOCKET && i < UDS_PORTS; i++) {
        struct sockaddr_in a = port_addr(port_base + i);
        if (bind(u->sock, (struct sockaddr *)&a, sizeof(a)) == 0) break;
    }
    if (u->sock == INVALID_SOCKET || i == UDS_PORTS) {
        if (u->sock != INVALID_SOCKET) closesocket(u->sock);
        free(u);
        WSACleanup();
        return NULL;
    }
    u->port = port_base + i;
    /* Ein freier Port am anderen Ende ist normal und kein Empfangsfehler. */
    WSAIoctl(u->sock, SIO_UDP_CONNRESET, &off, sizeof(off), NULL, 0, &got, NULL, NULL);
    setsockopt(u->sock, SOL_SOCKET, SO_RCVBUF, (const char *)&size, sizeof(size));
    InitializeCriticalSection(&u->cs);
    u->answer = CreateEventA(NULL, FALSE, FALSE, NULL);
    QueryPerformanceCounter(&qpc);
    u->seed = ((uint32_t)qpc.QuadPart ^ GetCurrentProcessId() * 2654435761u ^ (uint32_t)u->port) | 1u;
    memcpy(u->me, node, UDS_NODE_SIZE);
    reset_net(u);
    h = make_head(u, P_PROBE);
    send_all(u, &h, NULL, 0);
    u->thread = CreateThread(NULL, 0, net_thread, u, 0, NULL);
    return u;
}

void uds_set_relay(UdsNet *u, Relay *relay) {
    Relay *old;
    uds_leave(u);
    EnterCriticalSection(&u->cs);
    old = u->relay;
    u->relay = relay;
    LeaveCriticalSection(&u->cs);
    if (old != NULL && old != relay) relay_receiver(old, NULL, NULL);
    if (relay != NULL) relay_receiver(relay, from_relay, u);
}

void uds_close(UdsNet *u) {
    if (u == NULL) return;
    uds_set_relay(u, NULL);
    InterlockedExchange(&u->stop, 1);
    WaitForSingleObject(u->thread, INFINITE);
    CloseHandle(u->thread);
    CloseHandle(u->answer);
    closesocket(u->sock);
    for (int i = 0; i < UDS_MAX_BINDS; i++)
        if (u->binds[i].used) uds_unbind(u, u->binds[i].id);
    DeleteCriticalSection(&u->cs);
    free(u);
    WSACleanup();
}

void uds_host(UdsNet *u, const uint8_t *net, const void *pass, uint32_t pass_len) {
    uint32_t id;
    uds_leave(u);
    EnterCriticalSection(&u->cs);
    memcpy(u->cur.net, net, UDS_NET_SIZE);
    if (u->cur.net[0x1D] > UDS_MAX_NODES) u->cur.net[0x1D] = UDS_MAX_NODES;
    if (u->cur.net[0x3F] > UDS_APPDATA_MAX) u->cur.net[0x3F] = 0;
    memcpy(u->cur.net, "\x40\xF4\x07\x00\x00", 5);  /* MAC; letztes Byte je Instanz */
    u->cur.net[5] = (uint8_t)(u->port - u->port_base + 1);
    if (online(u)) {                 /* Platz im Raum: auch ueber PCs hinweg eindeutig */
        int slot;
        relay_state(u->relay, &slot, NULL);
        u->cur.net[5] = (uint8_t)(0x81 + slot);
    }
    if (u->cur.net[6] == 0) u->cur.net[6] = 11;
    u->cur.net[8] = 1;
    id = next_random(u);
    memcpy(u->cur.net + 0x18, &id, 4);
    memcpy(u->cur.nodes[0], u->me, UDS_NODE_SIZE);
    u->cur.nodes[0][0x20] = UDS_HOST_ID;
    u->cur.nodes[0][0x21] = 0;
    u->key = hash_key(pass, pass_len);
    u->state = UDS_IS_HOST;
    u->my_id = UDS_HOST_ID;
    u->mask = u->changed = 1;
    net_seal(u);
    status_changed(u, 1);
    send_beacon(u);
    LeaveCriticalSection(&u->cs);
}

int uds_connect(UdsNet *u, const uint8_t *net, const void *pass, uint32_t pass_len,
                int spectator, unsigned timeout_ms) {
    ULONGLONG end = GetTickCount64() + timeout_ms;
    int r;
    uds_leave(u);
    EnterCriticalSection(&u->cs);
    u->nonce = next_random(u);
    u->request = make_head(u, P_CONNECT);
    u->request.net_id = raw32(net + 0x18);
    u->request.nonce = u->nonce;
    u->request.key = hash_key(pass, pass_len);
    u->request.spectator = (uint8_t)(spectator != 0);
    u->connecting = 1;
    ResetEvent(u->answer);
    while (u->connecting == 1 && GetTickCount64() < end) {
        send_all(u, &u->request, u->me, UDS_NODE_SIZE);
        LeaveCriticalSection(&u->cs);
        WaitForSingleObject(u->answer, CONNECT_RETRY_MS);
        EnterCriticalSection(&u->cs);
    }
    r = u->connecting == 2 ? 1 : u->connecting == -1 ? -1 : 0;
    u->connecting = 0;
    if (r == 0) {                    /* falls die Zusage nur zu spaet kommt */
        Head h = u->request;
        h.type = P_BYE;
        send_all(u, &h, NULL, 0);
    }
    LeaveCriticalSection(&u->cs);
    return r;
}

void uds_leave(UdsNet *u) {
    EnterCriticalSection(&u->cs);
    if (u->state != UDS_IDLE) {
        Head h = make_head(u, P_BYE);
        if (u->state == UDS_IS_HOST) send_all(u, &h, NULL, 0);
        else send_packet(u, &u->host_addr, &h, NULL, 0);
        reset_net(u);
    }
    LeaveCriticalSection(&u->cs);
}

static void eject(UdsNet *u, int spectators, uint16_t id) {
    for (int i = 0; i < MAX_PEERS; i++) {
        Peer *p = &u->peers[i];
        if (!p->used || p->spectator != spectators) continue;
        if (id != UDS_BROADCAST && p->id != id) continue;
        Head h = make_head(u, P_BYE);
        send_packet(u, &p->addr, &h, NULL, 0);
        drop_peer(u, p);
    }
}

void uds_eject(UdsNet *u, uint16_t id) {
    EnterCriticalSection(&u->cs);
    if (u->state == UDS_IS_HOST) eject(u, 0, id);
    LeaveCriticalSection(&u->cs);
}

void uds_eject_spectators(UdsNet *u) {
    EnterCriticalSection(&u->cs);
    if (u->state == UDS_IS_HOST) {
        eject(u, 1, UDS_BROADCAST);
        u->cur.net[0x17] |= 1;
        net_seal(u);
    }
    LeaveCriticalSection(&u->cs);
}

int uds_state(UdsNet *u) {
    int s;
    EnterCriticalSection(&u->cs);
    s = u->state;
    LeaveCriticalSection(&u->cs);
    return s;
}

void uds_status(UdsNet *u, uint8_t *out) {
    uint32_t w;
    EnterCriticalSection(&u->cs);
    memset(out, 0, UDS_STATUS_SIZE);
    w = (uint32_t)u->state;
    memcpy(out, &w, 4);
    memcpy(out + 4, &u->reason, 4);
    memcpy(out + 8, &u->my_id, 2);
    memcpy(out + 10, &u->changed, 2);
    for (int i = 0; i < UDS_MAX_NODES; i++)
        if (u->mask >> i & 1) out[0x0C + i * 2] = (uint8_t)(i + 1);
    for (int i = 0; i < UDS_MAX_NODES; i++) out[0x2C] += u->mask >> i & 1;
    out[0x2D] = u->cur.net[0x1D];
    memcpy(out + 0x2E, &u->mask, 2);
    u->changed = 0;
    LeaveCriticalSection(&u->cs);
}

int uds_node(UdsNet *u, uint16_t id, uint8_t *out) {
    int ok;
    EnterCriticalSection(&u->cs);
    ok = id >= 1 && id <= UDS_MAX_NODES && (u->mask >> (id - 1) & 1);
    if (ok) memcpy(out, u->cur.nodes[id - 1], UDS_NODE_SIZE);
    LeaveCriticalSection(&u->cs);
    return ok;
}

int uds_channel(UdsNet *u) {
    int c;
    EnterCriticalSection(&u->cs);
    c = u->state == UDS_IDLE ? 0 : u->cur.net[6];
    LeaveCriticalSection(&u->cs);
    return c;
}

void uds_attributes(UdsNet *u, uint16_t mask, int set) {
    EnterCriticalSection(&u->cs);
    if (u->state == UDS_IS_HOST) {
        uint16_t a = (uint16_t)(u->cur.net[0x16] << 8 | u->cur.net[0x17]);
        if (!(mask & 4)) a &= (uint16_t)~4u;
        a = set ? (a | mask) : (uint16_t)(a & ~mask);
        u->cur.net[0x16] = (uint8_t)(a >> 8);
        u->cur.net[0x17] = (uint8_t)a;
        net_seal(u);
        send_beacon(u);
    }
    LeaveCriticalSection(&u->cs);
}

void uds_set_appdata(UdsNet *u, const uint8_t *data, uint32_t size) {
    if (size > UDS_APPDATA_MAX) return;
    EnterCriticalSection(&u->cs);
    if (u->state == UDS_IS_HOST) {
        memset(u->cur.net + 0x40, 0, UDS_APPDATA_MAX);
        memcpy(u->cur.net + 0x40, data, size);
        u->cur.net[0x3F] = (uint8_t)size;
        net_seal(u);
        send_beacon(u);
    }
    LeaveCriticalSection(&u->cs);
}

uint32_t uds_get_appdata(UdsNet *u, uint8_t *out) {
    uint32_t n;
    EnterCriticalSection(&u->cs);
    n = u->cur.net[0x3F];
    memcpy(out, u->cur.net + 0x40, n);
    LeaveCriticalSection(&u->cs);
    return n;
}

int uds_scan(UdsNet *u, uint32_t comm_id, uint8_t id8, const uint8_t *mac,
             UdsBeacon *out, int max) {
    static const uint8_t any[6] = {255, 255, 255, 255, 255, 255};
    int n = 0;
    EnterCriticalSection(&u->cs);
    for (int i = 0; i < MAX_NETS && n < max; i++) {
        const uint8_t *net = u->nets[i].b.net;
        if (!u->nets[i].used || be32(net + 0x10) != comm_id || net[0x14] != id8) continue;
        if (mac != NULL && memcmp(mac, any, 6) != 0 && memcmp(mac, net, 6) != 0) continue;
        out[n++] = u->nets[i].b;
    }
    LeaveCriticalSection(&u->cs);
    return n;
}

static uint8_t *put_tag(uint8_t *p, int id, int type, const void *data, uint32_t n) {
    *p++ = (uint8_t)id;
    *p++ = (uint8_t)(n + (type >= 0 ? 4 : 0));
    if (type >= 0) {
        *p++ = 0x00; *p++ = 0x1F; *p++ = 0x32; *p++ = (uint8_t)type;
    }
    memcpy(p, data, n);
    return p + n;
}

#define LIST_HEAD 0x12               /* Pruefsumme, Bitmaske */
#define LIST_NODE 0x1E               /* Seed, Id, Name */
#define LIST_PART 0xFA               /* Nutzdaten je Tag */

uint32_t uds_entry(const UdsBeacon *b, uint8_t *out) {
    static const char hex[] = "0123456789ABCDEF";
    uint8_t list[LIST_HEAD + UDS_MAX_NODES * LIST_NODE] = {0};
    uint32_t n = LIST_HEAD + b->net[0x1D] * LIST_NODE, size, w;
    uint32_t id = be32(b->net + 0x18);
    uint8_t *p = out + 0x1C;
    char ssid[8];
    for (int i = 0; i < b->net[0x1D]; i++) {
        uint8_t *e = list + LIST_HEAD + i * LIST_NODE;
        memcpy(e, b->nodes[i], 8);
        memcpy(e + 8, b->nodes[i] + 0x20, 2);
        memcpy(e + 10, b->nodes[i] + 8, 20);
    }
    for (int i = 0; i < 8; i++) ssid[i] = hex[id >> (28 - i * 4) & 15];
    memset(out, 0, 0x1C + 12);
    p[8] = 100;                      /* Abstand der Leuchtfeuer */
    p[10] = 0x31; p[11] = 0x04;      /* Faehigkeiten */
    p += 12;
    p = put_tag(p, 0x00, -1, ssid, 8);
    p = put_tag(p, 0xDD, 20, "\x0A\0\0", 3);
    p = put_tag(p, 0xDD, 21, b->net + 0x10, 0x30u + b->net[0x3F]);
    p = put_tag(p, 0xDD, 24, list, n < LIST_PART ? n : LIST_PART);
    if (n > LIST_PART) p = put_tag(p, 0xDD, 25, list + LIST_PART, n - LIST_PART);
    while ((p - out) & 3) *p++ = 0;
    size = (uint32_t)(p - out);
    memcpy(out, &size, 4);
    out[5] = b->net[6];
    memcpy(out + 8, b->net, 6);
    memcpy(out + 0x14, &size, 4);
    w = 0x1C;
    memcpy(out + 0x18, &w, 4);
    return size;
}

void uds_entry_nodes(const uint8_t *net, const uint8_t *tag24, const uint8_t *tag25,
                     uint8_t *out) {
    uint8_t list[2 * LIST_PART];
    int n = net[0x1D] < UDS_MAX_NODES ? net[0x1D] : UDS_MAX_NODES;
    memcpy(list, tag24 + 4, LIST_PART);
    memcpy(list + LIST_PART, tag25 + 4, LIST_PART);
    memset(out, 0, UDS_MAX_NODES * UDS_NODE_SIZE);
    for (int i = 0; i < n; i++, out += UDS_NODE_SIZE) {
        const uint8_t *e = list + LIST_HEAD + i * LIST_NODE;
        memcpy(out, e, 8);
        memcpy(out + 0x20, e + 8, 2);
        memcpy(out + 8, e + 10, 20);
    }
}

static Bind *find_bind(UdsNet *u, uint32_t id) {
    for (int i = 0; i < UDS_MAX_BINDS; i++)
        if (u->binds[i].used && u->binds[i].id == id) return &u->binds[i];
    return NULL;
}

int uds_bind(UdsNet *u, uint32_t bind_id, uint32_t buffer, uint8_t channel, uint16_t node) {
    int ok = 0;
    EnterCriticalSection(&u->cs);
    if (find_bind(u, bind_id) == NULL) {
        for (int i = 0; i < UDS_MAX_BINDS && !ok; i++) {
            Bind *b = &u->binds[i];
            if (b->used) continue;
            memset(b, 0, sizeof(*b));
            b->used = ok = 1;
            b->id = bind_id;
            b->limit = buffer > QUEUE_MIN ? buffer : QUEUE_MIN;
            b->channel = channel;
            b->node = node;
            b->tail = &b->head;
        }
    }
    LeaveCriticalSection(&u->cs);
    return ok;
}

int uds_unbind(UdsNet *u, uint32_t bind_id) {
    Bind *b;
    EnterCriticalSection(&u->cs);
    b = find_bind(u, bind_id);
    if (b != NULL) {
        while (b->head != NULL) {
            Frame *f = b->head;
            b->head = f->next;
            free(f);
        }
        b->used = 0;
    }
    LeaveCriticalSection(&u->cs);
    return b != NULL;
}

int uds_pull(UdsNet *u, uint32_t bind_id, void *out, uint32_t max, uint16_t *src, int *more) {
    Bind *b;
    int r = 0;
    *src = 0;
    *more = 0;
    EnterCriticalSection(&u->cs);
    b = find_bind(u, bind_id);
    if (b == NULL) r = -1;
    else if (b->head != NULL) {
        Frame *f = b->head;
        if (f->size > max) r = -2;
        else {
            r = (int)f->size;
            *src = f->src;
            memcpy(out, f->data, f->size);
            b->head = f->next;
            if (b->head == NULL) b->tail = &b->head;
            b->bytes -= f->size;
            free(f);
        }
        *more = b->head != NULL;
    }
    LeaveCriticalSection(&u->cs);
    return r;
}

int uds_send(UdsNet *u, uint16_t dst, uint8_t channel, const void *data, uint32_t size) {
    int ok;
    if (size > UDS_MAX_DATA) return 0;
    EnterCriticalSection(&u->cs);
    ok = u->state == UDS_IS_HOST || u->state == UDS_IS_CLIENT;
    if (ok) {
        Head h = make_head(u, P_DATA);
        h.dst = dst;
        h.channel = channel;
        if (u->state == UDS_IS_HOST) host_route(u, &h, UDS_HOST_ID, data, size);
        else send_packet(u, &u->host_addr, &h, data, size);
    }
    LeaveCriticalSection(&u->cs);
    return ok;
}

int uds_events(UdsNet *u, uint32_t *binds, int *n) {
    int r;
    *n = 0;
    EnterCriticalSection(&u->cs);
    r = u->status_event;
    u->status_event = 0;
    for (int i = 0; i < UDS_MAX_BINDS; i++) {
        if (u->binds[i].used && u->binds[i].fresh) binds[(*n)++] = u->binds[i].id;
        u->binds[i].fresh = 0;
    }
    LeaveCriticalSection(&u->cs);
    return r;
}
