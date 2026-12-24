/* Einstellungen fuer den Online-Mehrspieler (port.ini [online]) und die eine
 * Serververbindung des Spiels. Bedient vom Optionsmenue, benutzt vom Funk in
 * hle.c. HLE_ONLINE="Adresse Raum" uebersteuert die Datei (Tests);
 * deterministische Laeufe sind sonst immer offline. */
#ifndef ONLINE_H
#define ONLINE_H

#include "relay.h"

void online_init(const char *game_title, int deterministic);
Relay *online_relay(void);              /* gilt bis Programmende */
int online_enabled(void);
void online_set_enabled(int on);
const char *online_room(void);
const char *online_server(void);
/* 0: ungueltig, nichts geaendert. */
int online_set_room(const char *room);
int online_set_server(const char *server);
void online_new_room(void);             /* zufaelliger Code */

#endif
