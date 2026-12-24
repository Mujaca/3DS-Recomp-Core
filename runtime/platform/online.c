/* Online-Einstellungen, siehe online.h. */
#include "online.h"
#include "window.h"

#include <windows.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

BOOLEAN NTAPI SystemFunction036(PVOID buffer, ULONG size);      /* RtlGenRandom */

static Relay *g_relay;
static int g_on, g_save = 1;
static char g_game[33], g_room[RELAY_ROOM_MAX + 1], g_server[RELAY_URL_MAX];

static void apply(void)
{
    if (g_relay == NULL) return;
    relay_set(g_relay, g_on && g_server[0] && g_room[0] ? g_server : NULL, g_game, g_room);
}

static void save(const char *key, const char *value)
{
    if (g_save) win_config_set("online", key, value);
}

static int clean_room(const char *in, char *out)
{
    size_t n = 0;
    for (; *in; in++) {
        if (*in == ' ' || *in == '-') continue;
        if (!isalnum((unsigned char)*in) || (unsigned char)*in > 127 || n == RELAY_ROOM_MAX) return 0;
        out[n++] = (char)toupper((unsigned char)*in);
    }
    out[n] = 0;
    return n >= RELAY_ROOM_MIN;
}

static int server_ok(const char *s)
{
    size_t n = strlen(s);
    if (n >= RELAY_URL_MAX) return 0;
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)s[i] <= ' ' || (unsigned char)s[i] > 126) return 0;
    return 1;
}

void online_init(const char *title, int deterministic)
{
    const char *env = getenv("HLE_ONLINE"), *gap;
    char v[RELAY_URL_MAX];
    size_t n = 0;
    for (; *title && n < 32; title++) {
        int c = tolower((unsigned char)*title);
        if (c < 128 && isalnum(c)) g_game[n++] = (char)c;
        else if (n > 0 && g_game[n - 1] != '-') g_game[n++] = '-';
    }
    g_game[n] = 0;
    if (env != NULL && (gap = strchr(env, ' ')) != NULL) {
        g_save = 0;
        snprintf(g_server, sizeof(g_server), "%.*s", (int)(gap - env), env);
        g_on = clean_room(gap + 1, g_room);
    } else if (deterministic) {
        g_save = 0;
        return;
    } else {
        if (win_config_get("online", "server", v, sizeof(v)) && server_ok(v))
            snprintf(g_server, sizeof(g_server), "%s", v);
        if (win_config_get("online", "room", v, sizeof(v)) && !clean_room(v, g_room)) g_room[0] = 0;
        if (win_config_get("online", "enabled", v, sizeof(v))) g_on = atoi(v) != 0;
    }
    g_relay = relay_new();
    apply();
}

Relay *online_relay(void) { return g_relay; }
int online_enabled(void) { return g_on; }
const char *online_room(void) { return g_room; }
const char *online_server(void) { return g_server; }

void online_set_enabled(int on)
{
    g_on = on != 0;
    save("enabled", g_on ? "1" : "0");
    if (g_on && !g_room[0]) online_new_room();
    else apply();
}

int online_set_room(const char *room)
{
    char v[RELAY_ROOM_MAX + 1];
    if (!clean_room(room, v)) return 0;
    memcpy(g_room, v, sizeof(v));
    save("room", g_room);
    apply();
    return 1;
}

int online_set_server(const char *server)
{
    if (!server_ok(server)) return 0;
    snprintf(g_server, sizeof(g_server), "%s", server);
    save("server", g_server);
    apply();
    return 1;
}

void online_new_room(void)
{
    /* Ohne 0/O, 1/I/L und U/V: am Telefon verwechselbar. 28^8 Codes. */
    static const char abc[] = "ABCDEFGHJKMNPQRSTWXYZ2345678";
    char room[9] = {0};
    int n = 0;
    while (n < 8) {
        unsigned char b;
        if (!SystemFunction036(&b, 1)) return;
        if (b < 252) room[n++] = abc[b % 28];
    }
    online_set_room(room);
}
