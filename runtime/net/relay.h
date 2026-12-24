/* Verbindung zu einem Vermittlungsserver (WebSocket ueber WinHTTP), der
 * Pakete zwischen Spielern im selben Raum weiterreicht. Protokoll: README.md
 * des Servers. uds_net.c nutzt sie als "Funk" ueber das Internet.
 *
 * Verbindet in eigenen Threads und nach einem Abbruch von selbst neu; kein
 * Aufruf hier wartet auf das Netz. Alle Funktionen sind threadsicher. */
#ifndef RELAY_H
#define RELAY_H

#include <stdint.h>

enum { RELAY_ALL = 0xFF, RELAY_MAX_DATA = 2048, RELAY_SLOTS = 8,
       RELAY_URL_MAX = 200, RELAY_ROOM_MIN = 4, RELAY_ROOM_MAX = 16 };
typedef enum {
    RELAY_OFF, RELAY_CONNECTING, RELAY_ONLINE,
    RELAY_NO_SERVER,                    /* nicht erreichbar, versucht es weiter */
    RELAY_BAD_ADDRESS,
    RELAY_REFUSED_VERSION, RELAY_REFUSED_FULL, RELAY_REFUSED_NAME, RELAY_REFUSED_BUSY
} RelayState;

typedef struct Relay Relay;
typedef void (*RelayReceiver)(void *ctx, int slot, const uint8_t *data, uint32_t size);

Relay *relay_new(void);
void relay_free(Relay *r);
void relay_flush(Relay *r);             /* Wartendes abschicken, hoechstens 0,3 s */
/* url: "ws://host:port/pfad", "wss://...", oder nur "host[:port]".
 * url NULL: trennen. game: a-z, 0-9, '-'. */
void relay_set(Relay *r, const char *url, const char *game, const char *room);
int relay_active(Relay *r);             /* eingeschaltet, ob verbunden oder nicht */
RelayState relay_state(Relay *r, int *slot, int *members);
/* Ohne Verbindung, ohne Mitspieler oder bei vollem Puffer geht das Paket
 * verloren, wie im Funk. */
void relay_send(Relay *r, int slot, const void *head, uint32_t head_size,
                const void *body, uint32_t body_size);
/* Ruft fn in einem Netz-Thread auf. Nach der Rueckkehr laeuft der vorige
 * Empfaenger nicht mehr; nicht aufrufen, waehrend man eine Sperre haelt, die
 * er selbst braucht. */
void relay_receiver(Relay *r, RelayReceiver fn, void *ctx);

#endif
