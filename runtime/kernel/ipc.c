#include "ipc.h"

#include <stdio.h>
#include <string.h>

/* ---- Antwort ---- */

void ipc_begin(Ipc *r, uint32_t cmd, int normal, int translate) {
    r->cmd = cmd;
    r->normal = normal;
    r->translate = translate;
    r->written = 1;             /* Wort 0, den Header, schreibt ipc_finish */
    r->buf[0] = 0;
}

void ipc_put(Ipc *r, uint32_t v) {
    r->buf[r->written++] = v;
}

void ipc_result(Ipc *r, uint32_t result) {
    ipc_begin(r, r->cmd, 1, 0);
    ipc_put(r, result);
}

void ipc_result_value(Ipc *r, uint32_t result, uint32_t v) {
    ipc_begin(r, r->cmd, 2, 0);
    ipc_put(r, result);
    ipc_put(r, v);
}

void ipc_ok(Ipc *r, const uint32_t *p) { (void)p; ipc_result(r, 0); }
void ipc_zero(Ipc *r, const uint32_t *p) { (void)p; ipc_result_value(r, 0, 0); }

/* ---- Puffer ---- */

static IpcBuf buf_at(const Ipc *r, uint32_t addr, uint32_t size) {
    IpcBuf b;
    uint64_t a = addr & 0x1FFFFFFFu;
    b.addr = addr;
    b.size = size;
    b.ptr = addr != 0u && r->mem && a + size <= r->mem_size ? r->mem + a : NULL;
    return b;
}

/* Translate-Teil der Anfrage: Handles (0x0), Prozess-Id (0x20), statischer
 * Puffer (0x2), gemappt (0x8 mit 2 = Dienst liest, 4 = Dienst schreibt). */
static IpcBuf find(const Ipc *r, int i, int out) {
    int k = 0;
    while (k + 1 < r->req_translate) {
        uint32_t d = r->req[r->req_normal + k], a = r->req[r->req_normal + k + 1];
        int hit = 0;
        uint32_t size = 0;
        if ((d & 0x8u) != 0u) {
            size = d >> 4;
            hit = (d & (out ? 0x4u : 0x2u)) != 0u;
        } else if ((d & 0xFu) == 0x2u) {
            size = d >> 14;
            hit = !out;
        }
        if (hit && i-- == 0) return buf_at(r, a, size);
        k += (d & 0x2Fu) == 0u ? 2 + (int)(d >> 26) : 2;
    }
    return buf_at(r, 0, 0);
}

IpcBuf ipc_in(const Ipc *r, int i) { return find(r, i, 0); }
IpcBuf ipc_out(const Ipc *r, int i) { return find(r, i, 1); }

/* Tabelle hinter dem Kommandopuffer: je Id Deskriptor und Adresse. */
IpcBuf ipc_out_static(const Ipc *r, int id) {
    uint32_t d = r->buf[0x40 + 2 * id], a = r->buf[0x41 + 2 * id];
    return (d & 0xFu) == 0x2u ? buf_at(r, a, d >> 14) : buf_at(r, 0, 0);
}

void ipc_write(IpcBuf b, const void *data, uint32_t n, uint32_t fill) {
    if (!b.ptr) return;
    if (n > b.size) n = b.size;
    if (fill > b.size) fill = b.size;
    if (n) memcpy(b.ptr, data, n);
    if (fill > n) memset(b.ptr + n, 0, fill - n);
}

/* ---- Fehlendes ---- */

typedef struct {
    const char *service, *name;     /* name NULL: unbekannt */
    uint32_t cmd;
    int count;
} Missing;
static Missing g_missing[128];
static int g_n_missing;

void ipc_missing(const char *service, const char *name, const Ipc *r, const uint32_t *p) {
    Missing *m = NULL;
    int i, first;
    for (i = 0; i < g_n_missing && !m; i++)
        if (g_missing[i].cmd == r->cmd && strcmp(g_missing[i].service, service) == 0) m = &g_missing[i];
    if (!m) {
        if (g_n_missing == (int)(sizeof(g_missing) / sizeof(g_missing[0]))) return;
        m = &g_missing[g_n_missing++];
        m->service = service;
        m->name = name;
        m->cmd = r->cmd;
        m->count = 0;
    }
    first = m->count++ == 0;
    if (name && first) printf("[ipc] Platzhalter: %s %s (0x%04X)\n", service, name, r->cmd);
    if (!name && m->count <= 8) {
        printf("[ipc] UNBEKANNT %s cmd=0x%04X n=%d t=%d", service, r->cmd, r->normal, r->translate);
        for (i = 0; i < r->normal && i < 12; i++) printf(" p%d=%08X", i, p[i]);
        printf("\n");
    }
    fflush(stdout);
}

void ipc_report(void) {
    int i, k;
    if (g_n_missing == 0) return;
    printf("[ipc] Nicht oder nur als Platzhalter umgesetzt:\n");
    for (k = 0; k < 2; k++)
        for (i = 0; i < g_n_missing; i++) {
            const Missing *m = &g_missing[i];
            if ((m->name != NULL) != k) continue;
            printf("   %-9s 0x%04X %-28s %d-mal\n", m->service, m->cmd, m->name ? m->name : "UNBEKANNT", m->count);
        }
}

/* ---- Ausfuehren ---- */

void ipc_run(Ipc *r, const IpcService *s, uint8_t *mem, uint64_t mem_size) {
    uint32_t req[0x40];
    const IpcCmd *c;
    memcpy(req, r->buf + 1, 0x3F * 4);      /* die Antwort ueberschreibt die Anfrage */
    req[0x3F] = 0;
    r->req = req;
    r->req_normal = r->normal;
    r->req_translate = r->normal + r->translate > 0x3F ? 0 : r->translate;
    r->mem = mem;
    r->mem_size = mem_size;
    for (c = s->cmds; c->name && c->cmd != r->cmd; c++) {}
    if (!c->name || !c->fn || c->stand != IPC_ECHT) ipc_missing(s->name, c->name, r, req);
    if (c->name && c->fn) c->fn(r, req);
    else ipc_result(r, 0);
    r->req = NULL;
}
