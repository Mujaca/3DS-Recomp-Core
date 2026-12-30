/* am:u / am:app und nim:aoc: installierte Updates und DLCs. Was da ist, weiss
 * die Titelverwaltung (titles.h). Aufbau der Antworten wie Azahar service/am. */
#include "ipc.h"
#include "titles.h"

#include <string.h>

#define AM_NOT_FOUND 0xD8A083FAu    /* Titel nicht installiert */
#define INFO 24u                    /* TitleInfo, ContentInfo und TicketInfo */
#define OWNED_AND_THERE 3u          /* ContentInfo: 1 = heruntergeladen, 2 = gekauft */

static uint64_t tid(const uint32_t *p) { return p[0] | (uint64_t)p[1] << 32; }

static void put(uint8_t *b, uint32_t at, uint64_t v, int n) {
    while (n--) { b[at++] = (uint8_t)v; v >>= 8; }
}

/* Teil i eines Ausgabepuffers; ptr NULL, wenn er nicht mehr hineinpasst */
static IpcBuf entry(IpcBuf b, uint32_t i) {
    uint64_t at = (uint64_t)i * INFO;
    if (at + INFO > b.size) b.ptr = NULL;
    else if (b.ptr) { b.ptr += at; b.size = INFO; }
    return b;
}

static void write_content(IpcBuf out, uint32_t i, const TitleContent *c) {
    uint8_t e[INFO] = { 0 };
    put(e, 0, c->index, 2);
    put(e, 2, c->type, 2);
    put(e, 4, c->id, 4);
    put(e, 8, c->size, 8);
    e[16] = OWNED_AND_THERE;
    ipc_write(entry(out, i), e, INFO, INFO);
}

/* (Medium, Anzahl, Titel-Ids[], TitleInfo[]). Fehlt einer, gilt der Fehler fuer alle. */
static void am_title_infos(Ipc *r, const uint32_t *p) {
    IpcBuf in = ipc_in(r, 0), out = ipc_out(r, 0);
    uint32_t n = p[1] < 0x1000u ? p[1] : 0x1000u, res = 0;
    ipc_write(out, NULL, 0, n * INFO);
    for (uint32_t i = 0; i < n; i++) {
        uint8_t e[INFO] = { 0 };
        uint32_t id[2] = { 0, 0 };
        const Title *t;
        if (in.ptr && (i + 1u) * 8u <= in.size) memcpy(id, in.ptr + i * 8u, 8);
        t = titles_find(tid(id));
        if (!t) { res = AM_NOT_FOUND; break; }
        put(e, 0, t->id, 8);
        put(e, 8, t->size, 8);
        put(e, 16, t->version, 2);
        put(e, 20, t->type, 4);
        ipc_write(entry(out, i), e, INFO, INFO);
    }
    ipc_result(r, res);
}

/* (Medium, Titel-Id) -> Anzahl */
static void am_content_count(Ipc *r, const uint32_t *p) {
    const Title *t = titles_find(tid(p + 1));
    ipc_result_value(r, 0, t ? (uint32_t)t->n_contents : 0u);
}

/* (Medium, Titel-Id, Anzahl, u16 index[], ContentInfo[]) */
static void am_find_contents(Ipc *r, const uint32_t *p) {
    IpcBuf in = ipc_in(r, 0), out = ipc_out(r, 0);
    const Title *t = titles_find(tid(p + 1));
    uint32_t n = p[3] < 0x10000u ? p[3] : 0x10000u;
    ipc_write(out, NULL, 0, n * INFO);
    for (uint32_t i = 0; i < n; i++) {
        uint16_t index = 0;
        const TitleContent *c;
        if (!in.ptr || (i + 1u) * 2u > in.size) { ipc_result(r, AM_NOT_FOUND); return; }
        memcpy(&index, in.ptr + i * 2u, 2);
        c = title_content(t, index);
        if (!c) { ipc_result(r, AM_NOT_FOUND); return; }
        write_content(out, i, c);
    }
    ipc_result(r, 0);
}

/* (Anzahl, Medium, Titel-Id, erster, ContentInfo[]) -> geschriebene */
static void am_list_contents(Ipc *r, const uint32_t *p) {
    IpcBuf out = ipc_out(r, 0);
    const Title *t = titles_find(tid(p + 2));
    uint32_t n = 0;
    ipc_write(out, NULL, 0, p[0] < 0x10000u ? p[0] * INFO : 0u);
    while (t && n < p[0] && n < out.size / INFO && p[4] < (uint32_t)t->n_contents - n) {
        write_content(out, n, &t->contents[p[4] + n]);
        n++;
    }
    ipc_result_value(r, 0, n);
}

/* Je installiertem Titel gibt es ein Ticket. */
static void am_ticket_count(Ipc *r, const uint32_t *p) {
    ipc_result_value(r, 0, titles_find(tid(p)) != NULL);
}

/* (Anzahl, Titel-Id, erstes, TicketInfo[]) -> geschriebene */
static void am_list_tickets(Ipc *r, const uint32_t *p) {
    IpcBuf out = ipc_out(r, 0);
    const Title *t = titles_find(tid(p + 1));
    uint32_t n = t && p[0] > 0u && p[3] == 0u && out.size >= INFO;
    ipc_write(out, NULL, 0, p[0] < 0x10000u ? p[0] * INFO : 0u);
    if (n) {
        uint8_t e[INFO] = { 0 };
        put(e, 0, t->id, 8);
        put(e, 16, t->version, 2);
        ipc_write(entry(out, 0), e, INFO, INFO);
    }
    ipc_result_value(r, 0, n);
}

static const IpcCmd am_cmds[] = {
    { 0x1001, "GetDLCContentInfoCount",   am_content_count, IPC_ECHT },
    { 0x1002, "FindDLCContentInfos",      am_find_contents, IPC_ECHT },
    { 0x1003, "ListDLCContentInfos",      am_list_contents, IPC_ECHT },
    { 0x1004, "DeleteContents",           NULL,             0 },
    { 0x1005, "GetDLCTitleInfos",         am_title_infos,   IPC_ECHT },
    { 0x1006, "GetNumDataTitleTickets",   am_ticket_count,  IPC_ECHT },
    { 0x1007, "ListDataTitleTicketInfos", am_list_tickets,  IPC_ECHT },
    { 0x1008, "GetItemRights",            NULL,             0 },
    { 0x1009, "IsDataTitleInUse",         ipc_zero,         IPC_ECHT },
    { 0x100D, "GetPatchTitleInfos",       am_title_infos,   IPC_ECHT },
    { 0 }
};
const IpcService svc_am = { "am:u", am_cmds };

/* Einkauf und Download gibt es nicht mehr. */
static const IpcCmd nim_cmds[] = {
    { 0x0021, "Initialize", ipc_ok, IPC_ECHT },
    { 0 }
};
const IpcService svc_nim = { "nim:aoc", nim_cmds };
