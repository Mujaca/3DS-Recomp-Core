/* Schickt Kommandos direkt an die Tabellen-Dienste (runtime/kernel/ipc.h) und
 * prueft Antwort und Gastspeicher. Start: tests/service_test.py */
#include "ipc.h"
#include "titles.h"

#include <stdio.h>
#include <string.h>

static int g_checks, g_bad;
#define CHECK(x) do { g_checks++; if (!(x)) { g_bad++; printf("FEHLER Zeile %d: %s\n", __LINE__, #x); } } while (0)

/* Kernel-Ersatz */
static uint32_t g_events;
uint32_t hle_new_event(const char *name) { (void)name; return 100 + ++g_events; }
void ipc_put_handle_copy(Ipc *r, uint32_t h) { ipc_put(r, 0); ipc_put(r, h); }
void hle_username(uint16_t n[11]) { int i; memset(n, 0, 22); for (i = 0; "PLAYER"[i]; i++) n[i] = (uint8_t)"PLAYER"[i]; }

#define MEM 0x10000u
#define BUF 0x4000u             /* Gastpuffer der Pruefungen */
static uint8_t g_mem[MEM + 64];
static uint32_t *cmd;           /* Kommandopuffer im Gastspeicher */
static Ipc r;

static void call(const IpcService *s, uint32_t c, int normal, int translate)
{
    memset(&r, 0, sizeof(r));
    r.buf = cmd; r.cmd = c; r.normal = normal; r.translate = translate;
    ipc_run(&r, s, g_mem, MEM);
}

static void fresh(void)
{
    memset(g_mem, 0xEE, sizeof(g_mem));
    cmd = (uint32_t *)(g_mem + 0x1000);
}

static int all(uint32_t at, uint32_t n, uint8_t v)
{
    while (n--) if (g_mem[at++] != v) return 0;
    return 1;
}

static void need(uint32_t n, uint32_t addr) { cmd[0x40] = n << 14 | 2; cmd[0x41] = addr; }

/* Ordner aus tests/service_test.py: DLC 0004008C00012300, Version 3, Inhalte
 * 0 (ExeFS "icon" und RomFS), 1 (nur RomFS) und 5 (Datei fehlt) */
static void check_titles(const char *dir)
{
    const uint32_t lo = 0x12300, hi = 0x4008C;
    char path[600], text[16] = { 0 };
    uint32_t off, size;
    FILE *f;
    titles_init(dir);
    CHECK(titles_find(0x0004008C00012300u) && !titles_find(0x0004008C00012400u));

    /* zwei Titel gefragt, der zweite fehlt */
    fresh(); cmd[1] = 1; cmd[2] = 1; cmd[3] = 8 << 4 | 0xA; cmd[4] = 0x8000; cmd[5] = 24 << 4 | 0xC; cmd[6] = BUF;
    memcpy(g_mem + 0x8000, (uint32_t[]){ lo, hi, 1, 1 }, 16);
    call(&svc_am, 0x1005, 2, 4);
    CHECK(cmd[1] == 0 && memcmp(g_mem + BUF, (uint32_t[]){ lo, hi, 0x3000, 0, 3, 0x40 }, 24) == 0);
    CHECK(all(BUF + 24, 16, 0xEE));
    fresh(); cmd[1] = 1; cmd[2] = 2; cmd[3] = 16 << 4 | 0xA; cmd[4] = 0x8000; cmd[5] = 48 << 4 | 0xC; cmd[6] = BUF;
    memcpy(g_mem + 0x8000, (uint32_t[]){ lo, hi, 1, 1 }, 16);
    call(&svc_am, 0x1005, 2, 4);
    CHECK(cmd[1] == 0xD8A083FAu);

    fresh(); cmd[1] = 1; cmd[2] = lo; cmd[3] = hi;
    call(&svc_am, 0x1001, 3, 0);
    CHECK(cmd[1] == 0 && cmd[2] == 3);
    /* ab dem zweiten, mehr verlangt als da; dann ein zu kleiner Puffer; dann hinter dem Ende */
    fresh(); cmd[1] = 9; cmd[2] = 1; cmd[3] = lo; cmd[4] = hi; cmd[5] = 1; cmd[6] = 72 << 4 | 0xC; cmd[7] = BUF;
    call(&svc_am, 0x1003, 5, 2);
    CHECK(cmd[1] == 0 && cmd[2] == 2 && g_mem[BUF] == 1 && g_mem[BUF + 24] == 5 && g_mem[BUF + 16] == 3);
    CHECK(all(BUF + 48, 24, 0) && all(BUF + 72, 16, 0xEE));
    fresh(); cmd[1] = 9; cmd[2] = 1; cmd[3] = lo; cmd[4] = hi; cmd[5] = 0; cmd[6] = 30 << 4 | 0xC; cmd[7] = BUF;
    call(&svc_am, 0x1003, 5, 2);
    CHECK(cmd[2] == 1 && all(BUF + 30, 16, 0xEE));
    fresh(); cmd[1] = 9; cmd[2] = 1; cmd[3] = lo; cmd[4] = hi; cmd[5] = 0xFFFFFFFFu; cmd[6] = 72 << 4 | 0xC; cmd[7] = BUF;
    call(&svc_am, 0x1003, 5, 2);
    CHECK(cmd[1] == 0 && cmd[2] == 0);

    /* einzelne Inhalte: vorhanden, und einer, den es nicht gibt */
    for (int bad = 0; bad < 2; bad++) {
        fresh(); cmd[1] = 1; cmd[2] = lo; cmd[3] = hi; cmd[4] = 2; cmd[5] = 4 << 4 | 0xA; cmd[6] = 0x8000;
        cmd[7] = 48 << 4 | 0xC; cmd[8] = BUF;
        memcpy(g_mem + 0x8000, (uint16_t[]){ 5, bad ? 2 : 0 }, 4);
        call(&svc_am, 0x1002, 4, 4);
        CHECK(cmd[1] == (bad ? 0xD8A083FAu : 0u) && g_mem[BUF] == 5 && all(BUF + 48, 16, 0xEE));
    }

    fresh(); cmd[1] = lo; cmd[2] = hi; call(&svc_am, 0x1006, 2, 0); CHECK(cmd[2] == 1);
    fresh(); cmd[1] = 1; cmd[2] = lo; cmd[3] = hi; cmd[4] = 0; cmd[5] = 24 << 4 | 0xC; cmd[6] = BUF;
    call(&svc_am, 0x1007, 4, 2);
    CHECK(cmd[1] == 0 && cmd[2] == 1 && memcmp(g_mem + BUF, (uint32_t[]){ lo, hi }, 8) == 0);

    /* Bereiche in den Inhalten */
    CHECK(titles_region(0x0004008C00012300u, 1, NULL, path, sizeof(path), &off, &size));
    f = fopen(path, "rb");
    CHECK(f && fseek(f, (long)off, SEEK_SET) == 0 && fread(text, 1, 7, f) == 7 && strcmp(text, "INHALT1") == 0);
    if (f) fclose(f);
    memset(text, 0, sizeof(text));
    CHECK(titles_region(0x0004008C00012300u, 0, "icon", path, sizeof(path), &off, &size) && size == 4);
    f = fopen(path, "rb");
    CHECK(f && fseek(f, (long)off, SEEK_SET) == 0 && fread(text, 1, 4, f) == 4 && strcmp(text, "BILD") == 0);
    if (f) fclose(f);
    CHECK(!titles_region(0x0004008C00012300u, 1, "icon", path, sizeof(path), &off, &size));
    CHECK(!titles_region(0x0004008C00012300u, 0, "logo", path, sizeof(path), &off, &size));
    CHECK(!titles_region(0x0004008C00012300u, 5, NULL, path, sizeof(path), &off, &size));
    CHECK(!titles_region(0x0004008C00012400u, 0, NULL, path, sizeof(path), &off, &size));
    titles_init("gibt/es/nicht");
    CHECK(!titles_find(0x0004008C00012300u));
}

int main(int argc, char **argv)
{
    static const uint16_t name[12] = { 'P', 'L', 'A', 'Y', 'E', 'R' };
    setvbuf(stdout, NULL, _IONBF, 0);

    /* Freundesliste: 0 Freunde, Puffer genullt, dahinter nichts beruehrt */
    fresh(); cmd[1] = 0; cmd[2] = 100; need(1600, BUF);
    call(&svc_frd, 0x0011, 2, 0);
    CHECK(r.written == 3 && r.normal == 2 && cmd[1] == 0 && cmd[2] == 0);
    CHECK(all(BUF, 1600, 0) && all(BUF + 1600, 64, 0xEE) && all(BUF - 64, 64, 0xEE));
    /* Anzahl zu gross fuer den Puffer: der Puffer entscheidet */
    fresh(); cmd[1] = 0; cmd[2] = 100; need(32, BUF);
    call(&svc_frd, 0x0011, 2, 0);
    CHECK(all(BUF, 32, 0) && all(BUF + 32, 64, 0xEE));
    /* Puffer fehlt oder ragt aus dem Speicher: nichts schreiben, trotzdem antworten */
    fresh(); cmd[1] = 0; cmd[2] = 100; cmd[0x40] = cmd[0x41] = 0;
    call(&svc_frd, 0x0011, 2, 0);
    CHECK(r.written == 3 && all(0, 64, 0xEE));
    fresh(); cmd[1] = 0; cmd[2] = 100; need(1600, MEM - 100);
    call(&svc_frd, 0x0011, 2, 0);
    CHECK(r.written == 3 && all(MEM - 100, 164, 0xEE));

    fresh(); cmd[1] = 100; cmd[2] = 1600 << 14 | 2; cmd[3] = 0x8000; need(800, BUF);
    call(&svc_frd, 0x0015, 1, 2);
    CHECK(r.written == 2 && cmd[1] == 0 && all(BUF, 800, 0) && all(BUF + 800, 16, 0xEE));
    fresh(); cmd[1] = 100; cmd[2] = 1600 << 14 | 2; cmd[3] = 0x8000; need(400, BUF);
    call(&svc_frd, 0x0017, 1, 2);
    CHECK(all(BUF, 400, 0) && all(BUF + 400, 16, 0xEE) && all(0x8000, 1600, 0xEE));
    fresh(); need(0x12C, BUF);
    call(&svc_frd, 0x0008, 0, 0);
    CHECK(r.written == 2 && all(BUF, 0x12C, 0) && all(BUF + 0x12C, 16, 0xEE));
    fresh(); call(&svc_frd, 0x0005, 0, 0);
    CHECK(r.written == 6 && r.normal == 5 && cmd[1] == 0 && cmd[5] == 0);
    fresh(); call(&svc_frd, 0x0009, 0, 0);
    CHECK(r.written == 8 && cmd[1] == 0 && memcmp(cmd + 2, name, 24) == 0);

    /* DLC: Eingabe wird uebersprungen, die Ausgabe genullt, "nicht installiert" */
    fresh(); cmd[1] = 1; cmd[2] = 1; cmd[3] = 8 << 4 | 0xA; cmd[4] = 0x8000; cmd[5] = 24 << 4 | 0xC; cmd[6] = BUF;
    call(&svc_am, 0x1005, 2, 4);
    CHECK(r.written == 2 && cmd[1] == 0xD8A083FAu);
    CHECK(all(BUF, 24, 0) && all(BUF + 24, 16, 0xEE) && all(0x8000, 8, 0xEE));
    fresh(); cmd[1] = 1; cmd[2] = 0x113100; cmd[3] = 0x4008C;
    call(&svc_am, 0x1001, 3, 0);
    CHECK(r.written == 3 && cmd[1] == 0 && cmd[2] == 0);

    if (argc > 1) check_titles(argv[1]);

    /* StreetPass: Prozess-Id vor dem Puffer, keine Daten; Handles bleiben gleich */
    fresh(); cmd[1] = 0x60; cmd[2] = 0x113100; cmd[3] = 2; cmd[4] = 0x12; cmd[5] = 0x20; cmd[6] = 7;
    cmd[7] = 0x60 << 4 | 0xC; cmd[8] = BUF;
    call(&svc_cecd, 0x0012, 4, 4);
    CHECK(r.written == 3 && cmd[1] == 0xC8810BEFu && cmd[2] == 0);
    fresh(); call(&svc_cecd, 0x000F, 0, 0);
    CHECK(r.written == 4 && r.translate == 2 && cmd[1] == 0 && cmd[3] == 101);
    call(&svc_cecd, 0x000F, 0, 0);
    CHECK(cmd[3] == 101);
    call(&svc_cecd, 0x0010, 0, 0);
    CHECK(cmd[3] == 102);

    fresh(); call(&svc_soc, 0x0001, 1, 4); CHECK(r.written == 2 && cmd[1] == 0);
    fresh(); call(&svc_nim, 0x0021, 0, 0); CHECK(r.written == 2 && cmd[1] == 0);

    /* Puffersuche: Handles ueberspringen, Eingabe und Ausgabe getrennt */
    {
        uint32_t req[0x40] = { 5, 1u << 26, 11, 12, 0x20, 7, 40u << 14 | 2, 0x5000, 48u << 4 | 0xE, 0x6000 };
        Ipc q;
        memset(&q, 0, sizeof(q));
        q.req = req; q.req_normal = 1; q.req_translate = 9; q.mem = g_mem; q.mem_size = MEM;
        CHECK(ipc_in(&q, 0).addr == 0x5000 && ipc_in(&q, 0).size == 40 && ipc_in(&q, 0).ptr == g_mem + 0x5000);
        CHECK(ipc_in(&q, 1).addr == 0x6000 && ipc_out(&q, 0).addr == 0x6000 && ipc_out(&q, 0).size == 48);
        CHECK(ipc_in(&q, 2).ptr == NULL && ipc_out(&q, 1).ptr == NULL);
    }
    /* Unsinnige Laengen im Kopf duerfen nicht ueber die Anfrage hinaus lesen */
    fresh(); call(&svc_am, 0x1005, 0x3F, 0x3F); CHECK(r.written == 2);

    /* Bekannt ohne Umsetzung und unbekannt: Result 0, steht am Ende im Bericht */
    fresh(); call(&svc_frd, 0x000A, 0, 0); CHECK(r.written == 2 && cmd[1] == 0);
    fresh(); cmd[1] = 0x1234; call(&svc_frd, 0x0777, 1, 0); CHECK(r.written == 2 && cmd[1] == 0);
    ipc_report();
    printf("Dienste: %d Pruefungen, %d Fehler\n", g_checks, g_bad);
    return g_bad != 0;
}
