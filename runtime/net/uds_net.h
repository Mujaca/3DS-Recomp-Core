/* Lokaler Funk (UDS) zwischen mehreren port.exe auf demselben Rechner.
 *
 * Ersetzt das WLAN der Konsole durch UDP auf 127.0.0.1: jede Instanz belegt
 * den ersten freien von UDS_PORTS Ports, "senden an alle" geht an alle
 * anderen. Nichts verlaesst den Rechner. Mit einem eingeschalteten Relay
 * (uds_set_relay) gehen dieselben Pakete stattdessen an den Raum auf dem
 * Vermittlungsserver, und nur dorthin. Ein eigener Thread empfaengt und
 * beantwortet Verbindungswuensche, auch waehrend der Gast laedt oder steht.
 *
 * Kein Gastwissen: hle.c (nwm::UDS) uebersetzt IPC <-> dieses Modul.
 * Formate nach 3dbrew "NWM Services":
 *   Netz   0x108 Byte, big-endian: MAC, Kanal, wlancommID, id8, Attribute ...
 *   Knoten 0x28 Byte, little-endian: Seed, Name (UTF-16), Id bei +0x20
 * Alle Funktionen sind threadsicher. */
#ifndef UDS_NET_H
#define UDS_NET_H

#include <stdint.h>

enum {
    UDS_NET_SIZE = 0x108, UDS_NODE_SIZE = 0x28, UDS_STATUS_SIZE = 0x30,
    UDS_MAX_NODES = 16, UDS_MAX_BINDS = 16, UDS_MAX_DATA = 0x5C6,
    UDS_APPDATA_MAX = 0xC8, UDS_BROADCAST = 0xFFFF, UDS_HOST_ID = 1,
    UDS_PORT_BASE = 27300, UDS_PORTS = 8,
    UDS_ENTRY_MAX = 0x400           /* groesster Eintrag von uds_entry */
};
enum { UDS_IDLE = 3, UDS_IS_HOST = 6, UDS_IS_CLIENT = 9, UDS_IS_SPECTATOR = 10 };

typedef struct UdsNet UdsNet;
typedef struct {
    uint8_t net[UDS_NET_SIZE];
    uint8_t nodes[UDS_MAX_NODES][UDS_NODE_SIZE];   /* Platz i = Id i+1 */
} UdsBeacon;

struct Relay;
UdsNet *uds_open(int port_base, const uint8_t *node);   /* NULL: kein Port frei */
/* Das Relay muss laenger leben als u; ob es an ist, darf jederzeit wechseln. */
void uds_set_relay(UdsNet *u, struct Relay *relay);
void uds_close(UdsNet *u);

void uds_host(UdsNet *u, const uint8_t *net, const void *pass, uint32_t pass_len);
/* 1 verbunden, 0 keine Antwort, -1 abgelehnt. Wartet hoechstens timeout_ms. */
int uds_connect(UdsNet *u, const uint8_t *net, const void *pass, uint32_t pass_len,
                int spectator, unsigned timeout_ms);
void uds_leave(UdsNet *u);          /* Netz beenden bzw. verlassen */
void uds_eject(UdsNet *u, uint16_t id);     /* Host: Client oder alle trennen */
void uds_eject_spectators(UdsNet *u);

int uds_state(UdsNet *u);
void uds_status(UdsNet *u, uint8_t *out);   /* setzt "geaenderte Knoten" zurueck */
int uds_node(UdsNet *u, uint16_t id, uint8_t *out);
int uds_channel(UdsNet *u);
void uds_attributes(UdsNet *u, uint16_t mask, int set);
void uds_set_appdata(UdsNet *u, const uint8_t *data, uint32_t size);
uint32_t uds_get_appdata(UdsNet *u, uint8_t *out);  /* out: UDS_APPDATA_MAX */

/* Netze in Reichweite; mac NULL oder FF..FF = alle. */
int uds_scan(UdsNet *u, uint32_t comm_id, uint8_t id8, const uint8_t *mac,
             UdsBeacon *out, int max);
/* Eintrag der BeaconDataReply-Struktur; Rueckgabe Groesse. */
uint32_t uds_entry(const UdsBeacon *b, uint8_t *out);
/* Knotenliste aus den Tags 24 und 25 (je 0xFE Byte ab OUI), 16 Knoten. */
void uds_entry_nodes(const uint8_t *net, const uint8_t *tag24, const uint8_t *tag25,
                     uint8_t *out);

int uds_bind(UdsNet *u, uint32_t bind_id, uint32_t buffer, uint8_t channel, uint16_t node);
int uds_unbind(UdsNet *u, uint32_t bind_id);
/* Groesse des naechsten Pakets, 0 = nichts da, -1 = kein Bind, -2 = max zu
 * klein (Paket bleibt). *more: es liegt noch etwas an. */
int uds_pull(UdsNet *u, uint32_t bind_id, void *out, uint32_t max, uint16_t *src, int *more);
int uds_send(UdsNet *u, uint16_t dst, uint8_t channel, const void *data, uint32_t size);

/* Seit dem letzten Aufruf: 1, wenn sich der Status geaendert hat. binds[]
 * bekommt die Ids der Binds mit neuen Daten, *n deren Zahl. */
int uds_events(UdsNet *u, uint32_t *binds, int *n);
#endif
