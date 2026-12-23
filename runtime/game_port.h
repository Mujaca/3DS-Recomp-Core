/* Schnittstelle fuer spielspezifischen Code. Er liegt im Spiel-Repo unter
 * port/ (alle *.c dort baut tools/build.py mit) und nicht im Core. Ohne
 * port/ entfaellt alles hier (GAME_PORT nicht definiert). */
#ifndef GAME_PORT_H
#define GAME_PORT_H

#include <stdint.h>

struct ArmCpu;

/* Vom Spiel-Port bereitgestellt: einmal vor dem Start des Gastcodes. */
void game_port_init(void);

/* Vom Core: SVC im Namen des laufenden Gast-Threads ausfuehren (aus einem
 * nativen Hook, arm_hook_native). */
void game_port_svc(struct ArmCpu *c, uint32_t imm);

#endif
