#include "titles.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* index.txt, Zahlen hexadezimal:
 *   titel  <titel-id> <version> <typ>
 *   inhalt <index> <typ> <id> <groesse>        gehoert zum titel darueber */
#define MAX_TITLES 16
#define MAX_CONTENTS 1024
static Title g_titles[MAX_TITLES];
static int g_n;
static char g_dir[512];

static void drop(void) {
    while (g_n > 0) free(g_titles[--g_n].contents);
}

void titles_init(const char *dir) {
    char path[600], line[200];
    FILE *f;
    Title *t = NULL;
    drop();
    snprintf(g_dir, sizeof(g_dir), "%s", dir ? dir : "");
    snprintf(path, sizeof(path), "%s/index.txt", g_dir);
    f = fopen(path, "r");
    if (!f) return;
    while (fgets(line, sizeof(line), f)) {
        unsigned long long a, d;
        unsigned b, c;
        if (sscanf(line, "titel %llx %x %x", &a, &b, &c) == 3) {
            t = NULL;
            if (g_n == MAX_TITLES || titles_find(a)) continue;
            t = &g_titles[g_n++];
            memset(t, 0, sizeof(*t));
            t->id = a;
            t->version = (uint16_t)b;
            t->type = c;
        } else if (t && sscanf(line, "inhalt %llx %x %x %llx", &a, &b, &c, &d) == 4) {
            TitleContent *n;
            int i = t->n_contents;
            if (i == MAX_CONTENTS || a > 0xFFFFu || title_content(t, (uint32_t)a)) continue;
            n = realloc(t->contents, (size_t)(i + 1) * sizeof(*n));
            if (!n) break;
            t->contents = n;
            for (; i > 0 && n[i - 1].index > a; i--) n[i] = n[i - 1];
            n[i].index = (uint16_t)a;
            n[i].type = (uint16_t)b;
            n[i].id = c;
            n[i].size = d;
            t->n_contents++;
            t->size += d;
        }
    }
    fclose(f);
    for (int i = 0; i < g_n; i++)
        printf("[titel] %016llX Version %u, %d Inhalte\n", (unsigned long long)g_titles[i].id,
               g_titles[i].version, g_titles[i].n_contents);
}

const Title *titles_find(uint64_t id) {
    for (int i = 0; i < g_n; i++)
        if (g_titles[i].id == id) return &g_titles[i];
    return NULL;
}

const TitleContent *title_content(const Title *t, uint32_t index) {
    for (int i = 0; t && i < t->n_contents; i++)
        if (t->contents[i].index == index) return &t->contents[i];
    return NULL;
}

static uint32_t u32(const uint8_t *p) {
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

int titles_region(uint64_t id, uint32_t index, const char *section,
                  char *path, int path_size, uint32_t *offset, uint32_t *size) {
    uint8_t h[0x200], e[0x200];
    uint64_t off = 0, len = 0, end;
    int ok;
    FILE *f;
    if (!title_content(titles_find(id), index)) return 0;
    snprintf(path, (size_t)path_size, "%s/%016llX/%04X.cxi", g_dir, (unsigned long long)id, index);
    f = fopen(path, "rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END);
    end = (uint64_t)ftell(f);
    rewind(f);
    ok = fread(h, 1, sizeof(h), f) == sizeof(h) && memcmp(h + 0x100, "NCCH", 4) == 0;
    if (ok && !section) {
        off = (uint64_t)u32(h + 0x1B0) * 0x200u + 0x1000u;
        len = (uint64_t)u32(h + 0x1B4) * 0x200u;
        ok = len > 0x1000u;
        len -= 0x1000u;         /* davor liegen nur die Pruefsummen */
    } else if (ok) {
        uint64_t base = (uint64_t)u32(h + 0x1A0) * 0x200u;
        ok = u32(h + 0x1A4) != 0 && base < end && fseek(f, (long)base, SEEK_SET) == 0
            && fread(e, 1, sizeof(e), f) == sizeof(e);
        for (int i = 0; ok && i < 10 && !len; i++)
            if (strncmp((const char *)e + i * 16, section, 8) == 0) {
                off = base + 0x200u + u32(e + i * 16 + 8);
                len = u32(e + i * 16 + 12);
            }
    }
    fclose(f);
    if (!ok || len == 0 || off + len > end || end > 0x7FFFFFFFu) return 0;
    *offset = (uint32_t)off;
    *size = (uint32_t)len;
    return 1;
}
