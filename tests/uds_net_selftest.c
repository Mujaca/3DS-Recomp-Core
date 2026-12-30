/* Selbsttest fuer runtime/net/uds_net.c, siehe uds_net_test.py. Mit einer
 * Serveradresse als Argument laeuft dasselbe ueber net/relay.c. */
#include <winsock2.h>
#include <windows.h>

#include <stdio.h>
#include <string.h>

#include "uds_net.h"
#include "relay.h"

static int bad, checks;
#define CHECK(x) do { checks++; if (!(x)) { bad++; printf("FEHLER Zeile %d: %s\n", __LINE__, #x); } } while (0)
/* Der Funk laeuft in eigenen Threads: bis zu 2 s auf das Ergebnis warten. */
#define SOON(x) do { int ok_ = 0; for (int t_ = 0; t_ < 400 && !(ok_ = (x)); t_++) Sleep(5); \
    checks++; if (!ok_) { bad++; printf("FEHLER Zeile %d: %s\n", __LINE__, #x); } } while (0)

#define COMM 0x00112233u

static int base;
static const char *g_url;
static char g_room[17];
static Relay *g_relays[8];
static int g_relay_n;

static UdsNet *open_as(const char *name) {
    uint8_t n[UDS_NODE_SIZE] = {0};
    n[0] = (uint8_t)name[0];
    for (int i = 0; name[i]; i++) n[8 + i * 2] = (uint8_t)name[i];
    if (g_url != NULL) {
        Relay *r = g_relays[g_relay_n++] = relay_new();
        UdsNet *u = uds_open(base, n);
        relay_set(r, g_url, "selbsttest", g_room);
        SOON(relay_state(r, NULL, NULL) == RELAY_ONLINE);
        if (u != NULL) uds_set_relay(u, r);
        return u;
    }
    return uds_open(base, n);
}

static void make_net(uint8_t *net, int max) {
    memset(net, 0, UDS_NET_SIZE);
    memcpy(net + 8, "\1\0\0\0\0\x1F\x32\x15\x00\x11\x22\x33\x07", 13);
    net[0x16] = 0x80;
    net[0x1D] = (uint8_t)max;
}

static uint32_t st(UdsNet *u, int off, int n) {
    uint8_t s[UDS_STATUS_SIZE];
    uint32_t v = 0;
    uds_status(u, s);
    memcpy(&v, s + off, (size_t)n);
    return v;
}

static int event(UdsNet *u) {
    uint32_t ids[UDS_MAX_BINDS];
    int n;
    return uds_events(u, ids, &n);
}

static int pull(UdsNet *u, char *out, uint16_t *src) {
    int more, r = uds_pull(u, 2, out, UDS_MAX_DATA, src, &more);
    return r;
}

static int next_is(UdsNet *u, const char *want, uint16_t from) {
    char b[UDS_MAX_DATA];
    uint16_t src;
    int r = pull(u, b, &src);
    return r == (int)strlen(want) && memcmp(b, want, (size_t)r) == 0 && src == from;
}

static void garbage(void) {
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    struct sockaddr_in a = {0};
    uint8_t b[2048];
    uint32_t x = 12345;
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    for (int i = 0; i < 4000; i++) {
        int len;
        for (int k = 0; k < (int)sizeof(b); k++) { x = x * 1103515245u + 12345u; b[k] = (uint8_t)(x >> 16); }
        len = 1 + (int)(x >> 8) % (int)sizeof(b);
        if (i & 1) { memcpy(b, "UDS1", 4); b[4] = (uint8_t)(1 + i / 2 % 9); b[5] = 0; }
        if (i % 4 == 3) len = 32 + (int)sizeof(UdsBeacon);
        a.sin_port = htons((uint16_t)(base + i % 4));
        sendto(s, (char *)b, len, 0, (struct sockaddr *)&a, sizeof(a));
        if (i % 64 == 0) Sleep(1);
    }
    closesocket(s);
}

/* Beliebige Pakete eines Fremden im selben Raum */
static void relay_garbage(void) {
    Relay *r = relay_new();
    uint8_t b[RELAY_MAX_DATA];
    uint32_t x = 999;
    relay_set(r, g_url, "selbsttest", g_room);
    SOON(relay_state(r, NULL, NULL) == RELAY_ONLINE);
    for (int i = 0; i < 1500; i++) {
        int len;
        for (int k = 0; k < (int)sizeof(b); k++) { x = x * 1103515245u + 12345u; b[k] = (uint8_t)(x >> 16); }
        len = 1 + (int)(x >> 8) % (int)sizeof(b);
        if (i & 1) { memcpy(b, "UDS1", 4); b[4] = (uint8_t)(1 + i / 2 % 9); b[5] = 0; }
        if (i % 4 == 3) len = 32 + (int)sizeof(UdsBeacon);
        relay_send(r, RELAY_ALL, b, (uint32_t)len, NULL, 0);
        if (i % 8 == 0) Sleep(10);
    }
    relay_free(r);
}

static void relay_states(void) {
    Relay *r = relay_new();
    int members;
    CHECK(relay_state(r, NULL, NULL) == RELAY_OFF && !relay_active(r));
    relay_set(r, "http://x", "selbsttest", g_room);
    SOON(relay_state(r, NULL, NULL) == RELAY_BAD_ADDRESS);
    relay_set(r, "127.0.0.1:99999", "selbsttest", g_room);
    SOON(relay_state(r, NULL, NULL) == RELAY_BAD_ADDRESS);
    relay_set(r, g_url, "selbsttest", "abc");
    SOON(relay_state(r, NULL, NULL) == RELAY_REFUSED_NAME);
    relay_set(r, g_url, "selbsttest", "a b!c");
    SOON(relay_state(r, NULL, NULL) == RELAY_REFUSED_NAME);
    relay_set(r, g_url, "selbsttest", "ALLEIN");
    SOON(relay_state(r, NULL, &members) == RELAY_ONLINE && members == 1);
    relay_set(r, "127.0.0.1:1", "selbsttest", g_room);
    for (int i = 0; i < 100 && relay_state(r, NULL, NULL) != RELAY_NO_SERVER; i++) Sleep(50);
    CHECK(relay_state(r, NULL, NULL) == RELAY_NO_SERVER && relay_active(r));
    relay_set(r, NULL, NULL, NULL);
    CHECK(relay_state(r, NULL, NULL) == RELAY_OFF);
    for (int i = 0; i < 20; i++) relay_set(r, i & 1 ? g_url : NULL, "selbsttest", "WECHSEL");
    SOON(relay_state(r, NULL, NULL) == RELAY_ONLINE);
    relay_free(r);
}

int main(int argc, char **argv) {
    uint8_t net[UDS_NET_SIZE], node[UDS_NODE_SIZE], entry[UDS_ENTRY_MAX];
    UdsBeacon found[4];
    UdsNet *h, *a, *b, *w;
    uint16_t src;
    char buf[UDS_MAX_DATA], big[UDS_MAX_DATA];
    int more;
    base = 40000 + (int)(GetCurrentProcessId() % 2000) * 8;

    if (argc > 1) {
        g_url = argv[1];
        snprintf(g_room, sizeof(g_room), "T%lu", (unsigned long)GetCurrentProcessId() + 100000);
        relay_states();
    }
    h = open_as("Host"); a = open_as("Anna"); b = open_as("Bert"); w = open_as("Watch");
    CHECK(h && a && b && w);
    if (!(h && a && b && w)) return 1;
    CHECK(st(a, 0, 4) == UDS_IDLE && st(a, 4, 4) == 0 && !event(a));
    CHECK(uds_scan(a, COMM, 7, NULL, found, 4) == 0);
    CHECK(!uds_send(a, 1, 1, "x", 1));

    /* Netz aufmachen und finden */
    make_net(net, 3);
    uds_host(h, net, "geheim", 7);
    CHECK(event(h) && st(h, 0, 4) == UDS_IS_HOST);
    CHECK(uds_channel(h) == 11 && uds_channel(a) == 0);
    uds_set_appdata(h, (const uint8_t *)"Welt", 4);
    SOON(uds_scan(a, COMM, 7, NULL, found, 4) == 1 && found[0].net[0x3F] == 4);
    CHECK(memcmp(found[0].net + 0x40, "Welt", 4) == 0);
    CHECK(uds_scan(a, COMM, 8, NULL, found, 4) == 0 && uds_scan(a, COMM + 1, 7, NULL, found, 4) == 0);
    CHECK(uds_scan(a, COMM, 7, (const uint8_t *)"\1\2\3\4\5\6", found, 4) == 0);
    CHECK(uds_scan(a, COMM, 7, NULL, found, 4) == 1);
    memcpy(net, found[0].net, sizeof(net));

    /* Eintrag wie ihn Spiele zerlegen: Tags 21 und 24 */
    {
        uint8_t t24[0xFE] = {0}, t25[0xFE] = {0}, list[UDS_MAX_NODES * UDS_NODE_SIZE], *p;
        uint32_t size = uds_entry(&found[0], entry);
        int seen21 = 0;
        CHECK(size % 4 == 0 && size <= UDS_ENTRY_MAX && entry[0x18] == 0x1C);
        for (p = entry + 0x1C + 12; p + 2 < entry + size && p[1]; p += 2 + p[1]) {
            if (p[0] != 0xDD) continue;
            if (p[5] == 21) seen21 = p[1] == 0x34 + 4 && memcmp(p + 2, net + 0x0C, p[1]) == 0;
            if (p[5] == 24) memcpy(t24, p + 2, p[1]);
            if (p[5] == 25) memcpy(t25, p + 2, p[1]);
        }
        CHECK(seen21);
        uds_entry_nodes(net, t24, t25, list);
        CHECK(list[8] == 'H' && list[0x20] == 1 && list[UDS_NODE_SIZE + 0x20] == 0);
        /* volle Liste geht ueber zwei Tags */
        UdsBeacon full = found[0];
        full.net[0x1D] = 16;
        for (int i = 0; i < 16; i++) { full.nodes[i][8] = (uint8_t)('a' + i); full.nodes[i][0x20] = (uint8_t)(i + 1); }
        size = uds_entry(&full, entry);
        CHECK(size <= UDS_ENTRY_MAX);
        for (p = entry + 0x1C + 12; p + 2 < entry + size && p[1]; p += 2 + p[1]) {
            if (p[0] == 0xDD && p[5] == 24) memcpy(t24, p + 2, p[1]);
            if (p[0] == 0xDD && p[5] == 25) memcpy(t25, p + 2, p[1]);
        }
        uds_entry_nodes(full.net, t24, t25, list);
        for (int i = 0; i < 16; i++)
            CHECK(list[i * UDS_NODE_SIZE + 8] == 'a' + i && list[i * UDS_NODE_SIZE + 0x20] == i + 1);
    }

    /* Verbinden, Passwort, gesperrt, voll */
    CHECK(uds_bind(h, 2, 0x2E30, 1, UDS_BROADCAST) && !uds_bind(h, 2, 0x2E30, 1, 1));
    CHECK(uds_bind(a, 2, 0x2E30, 1, UDS_BROADCAST) && uds_bind(b, 2, 0x2E30, 1, UDS_BROADCAST));
    CHECK(uds_bind(w, 2, 0x2E30, 1, UDS_BROADCAST));
    CHECK(uds_connect(a, net, "falsch", 7, 0, 1000) == -1);
    st(h, 0, 4);
    CHECK(uds_connect(a, net, "geheim", 7, 0, 1000) == 1);
    CHECK(event(a) && st(a, 8, 2) == 2 && st(a, 0, 4) == UDS_IS_CLIENT);
    SOON(event(h));
    CHECK(st(h, 0x0A, 2) == 2 && st(h, 0x0A, 2) == 0 && st(h, 0x2C, 1) == 2 && st(h, 0x2E, 2) == 3);
    CHECK(uds_node(h, 2, node) && node[8] == 'A' && node[0x20] == 2 && !uds_node(h, 3, node));
    CHECK(uds_node(a, 1, node) && node[8] == 'H');
    uds_attributes(h, 2, 1);
    CHECK(uds_connect(b, net, "geheim", 7, 0, 1000) == -1);
    uds_attributes(h, 2, 0);
    CHECK(uds_connect(b, net, "geheim", 7, 0, 1000) == 1 && st(b, 8, 2) == 3);
    SOON(event(a));
    CHECK(st(a, 0x0A, 2) == 4 && st(a, 0x2E, 2) == 7);
    CHECK(uds_connect(w, net, "geheim", 7, 0, 1000) == -1);
    CHECK(uds_connect(w, net, "geheim", 7, 1, 1000) == 1 && st(w, 0, 4) == UDS_IS_SPECTATOR);
    CHECK(st(h, 0x2C, 1) == 3 && !uds_send(w, 1, 1, "x", 1));

    /* Daten: gezielt, an alle, ueber den Host, Kanalfilter, Groesse */
    CHECK(uds_send(a, 1, 1, "an Host", 7));
    SOON(next_is(h, "an Host", 2));
    CHECK(uds_send(a, 3, 1, "an Bert", 7));
    SOON(next_is(b, "an Bert", 2));
    CHECK(uds_send(a, UDS_BROADCAST, 1, "an alle", 7));
    SOON(next_is(h, "an alle", 2));
    SOON(next_is(b, "an alle", 2));
    SOON(next_is(w, "an alle", 2));
    CHECK(uds_send(h, 2, 9, "Kanal 9", 7) && uds_send(h, 2, 1, "Kanal 1", 7));
    SOON(next_is(a, "Kanal 1", 1));
    CHECK(pull(a, buf, &src) == 0 && src == 0 && pull(h, buf, &src) == 0);
    memset(big, 'z', sizeof(big));
    CHECK(uds_send(h, 2, 1, big, UDS_MAX_DATA) && !uds_send(h, 2, 1, big, UDS_MAX_DATA + 1));
    SOON(uds_pull(a, 2, buf, 10, &src, &more) == -2);
    CHECK(pull(a, buf, &src) == UDS_MAX_DATA && memcmp(buf, big, sizeof(big)) == 0);
    CHECK(uds_pull(a, 4, buf, 10, &src, &more) == -1);

    /* Reihenfolge und Vollstaendigkeit bei 3000 Paketen */
    {
        int got = 0, order = 1;
        uint32_t v;
        for (uint32_t i = 0; i < 3000; i++) {
            uds_send(a, 3, 1, &i, 4);
#ifndef _WIN32
            /* Linux begrenzt den Empfangspuffer (net.core.rmem_max) auf
               wenige hundert Pakete; so dicht sendet kein Spiel. Also nie
               mehr als 64 unterwegs, auch wenn der Rechner ausgelastet ist. */
            for (int t = 0; t < 1000 && (int)i - got >= 64; t++) {
                while (pull(b, (char *)&v, &src) == 4) { order &= v == (uint32_t)got; got++; }
                if ((int)i - got >= 64) Sleep(1);
            }
#endif
            while (pull(b, (char *)&v, &src) == 4) { order &= v == (uint32_t)got; got++; }
        }
        for (int t = 0; t < 200 && got < 3000; t++) {
            while (pull(b, (char *)&v, &src) == 4) { order &= v == (uint32_t)got; got++; }
            Sleep(5);
        }
        CHECK(got == 3000 && order);
    }

    if (g_url != NULL) relay_garbage();
    garbage();
    CHECK(st(h, 0, 4) == UDS_IS_HOST && st(h, 0x2C, 1) == 3 && st(a, 0, 4) == UDS_IS_CLIENT);
    CHECK(uds_send(a, 1, 1, "noch da", 7));
    SOON(next_is(h, "noch da", 2));

    /* Gehen, freier Platz wird wieder vergeben, Host wirft raus */
    event(h); st(h, 0, 4);
    uds_leave(a);
    CHECK(st(a, 0, 4) == UDS_IDLE && !event(a));
    SOON(event(h));
    CHECK(st(h, 0x0A, 2) == 2 && st(h, 0x2E, 2) == 5);
    CHECK(uds_connect(a, net, "geheim", 7, 0, 1000) == 1 && st(a, 8, 2) == 2);
    uds_eject(h, 3);
    SOON(uds_state(b) == UDS_IDLE);
    CHECK(event(b) && st(b, 4, 4) == 4);
    uds_eject_spectators(h);
    SOON(uds_state(w) == UDS_IDLE);
    CHECK(uds_connect(w, net, "geheim", 7, 1, 1000) == -1);

    /* Host schliesst: Client merkt es, Netz verschwindet */
    event(a);
    uds_close(h);
    SOON(uds_state(a) == UDS_IDLE);
    CHECK(event(a) && st(a, 4, 4) == 4);
    SOON(uds_scan(a, COMM, 7, NULL, found, 4) == 0);
    CHECK(uds_connect(a, net, "geheim", 7, 0, 200) == 0);

    uds_close(a); uds_close(b); uds_close(w);
    for (int i = 0; i < g_relay_n; i++) relay_free(g_relays[i]);
    printf("%d Pruefungen, %d Fehler\n", checks, bad);
    return bad != 0;
}
