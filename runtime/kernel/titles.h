/* Titelverwaltung: welche DLCs und Updates neben dem Spiel installiert sind.
 * am:u fragt hier nach, das Dateisystem oeffnet hier die Inhalte (Archiv
 * 0x2345678A). Den Ordner legt tools/titles.py an:
 *   <ordner>/index.txt                       Liste, siehe titles.c
 *   <ordner>/0004008C00113100/0001.cxi       Inhalt 1 (entschluesseltes NCCH) */
#ifndef TITLES_H
#define TITLES_H

#include <stdint.h>

typedef struct {
    uint16_t index, type;       /* wie im TMD */
    uint32_t id;
    uint64_t size;
} TitleContent;

typedef struct {
    uint64_t id;
    uint16_t version;
    uint32_t type;              /* title_type aus dem TMD */
    uint64_t size;              /* Summe der Inhalte */
    int n_contents;
    TitleContent *contents;     /* nach index geordnet */
} Title;

/* Liest <dir>/index.txt; ohne die Datei ist nichts installiert. */
void titles_init(const char *dir);
const Title *titles_find(uint64_t id);
const TitleContent *title_content(const Title *t, uint32_t index);

/* Sucht einen Bereich in einem Inhalt: section NULL = RomFS (ab den Dateidaten,
 * Level 3), sonst ein ExeFS-Abschnitt wie "icon". 1 bei Erfolg. */
int titles_region(uint64_t id, uint32_t index, const char *section,
                  char *path, int path_size, uint32_t *offset, uint32_t *size);

#endif
