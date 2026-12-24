/* Schnittstelle fuer spielspezifischen Code. Er liegt im Spiel-Repo unter
 * port/ (alle *.c dort baut tools/build.py mit) und nicht im Core. Ohne
 * port/ entfaellt alles hier (GAME_PORT nicht definiert). */
#ifndef GAME_PORT_H
#define GAME_PORT_H

#include <stdint.h>

struct ArmCpu;

/* Vom Spiel-Port bereitgestellt: einmal vor dem Start des Gastcodes. */
void game_port_init(void);

/* Vom Spiel-Port bereitgestellt: Knopf zum Optionsmenue in den Bildschirmen
 * des Spiels. Je Host-Bild im Fenster-Thread gerufen, darf mem (Gast-RAM) nur
 * lesen. Liefert OPT_BTN_* (options_menu.h) und die Knopfmitte in Pixeln des
 * unteren Bildschirms. */
int game_port_options_button(const uint8_t *mem, float *cx, float *cy);

/* Vom Spiel-Port bereitgestellt, gleich danach im selben Thread gerufen:
 * 1, solange das Spiel den unteren Bildschirm braucht (Menue, Auswahl), -1,
 * solange er nichts Brauchbares zeigt (Gespraech, Filmszene), sonst 0. In der
 * Anordnung pip ist er dann gross bzw. weg. */
int game_port_touch_wanted(const uint8_t *mem);

/* Vom Spiel-Port bereitgestellt: Zustand des Spiels fuer die Fernsteuerung
 * (--live, Zeile "state") als JSON-Felder ohne aeussere Klammern, z. B.
 * "\"pos\":[1,2]". what ist das Wort nach "state" oder "". Darf mem nur lesen. Liefert die Laenge, 0 = nichts. */
int game_port_state(const uint8_t *mem, const char *what, char *out, int size);

/* Vom Core: SVC im Namen des laufenden Gast-Threads ausfuehren (aus einem
 * nativen Hook, arm_hook_native). */
void game_port_svc(struct ArmCpu *c, uint32_t imm);

#endif
