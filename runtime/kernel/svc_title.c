/* am:u / am:app und nim:aoc: installierte Updates und DLCs. Es gibt noch keine
 * Titelverwaltung (docs/SERVICES.md), also antworten beide wie eine Konsole,
 * auf der nur das Spiel selbst liegt. */
#include "ipc.h"

#define AM_NOT_FOUND 0xD8A083FAu    /* Titel nicht installiert */

/* (Medium, Anzahl, Titel-Ids[], TitleInfo[] zu 24 Byte) */
static void am_title_infos(Ipc *r, const uint32_t *p) {
    uint32_t n = p[1] < 0x1000u ? p[1] : 0x1000u;
    ipc_write(ipc_out(r, 0), NULL, 0, n * 24u);
    ipc_result(r, n ? AM_NOT_FOUND : 0u);
}

static const IpcCmd am_cmds[] = {
    { 0x1001, "GetDLCContentInfoCount",  ipc_zero,       IPC_ECHT },
    { 0x1002, "FindDLCContentInfos",     NULL,           0 },
    { 0x1003, "ListDLCContentInfos",     ipc_zero,       IPC_ECHT },
    { 0x1004, "DeleteContents",          NULL,           0 },
    { 0x1005, "GetDLCTitleInfos",        am_title_infos, IPC_ECHT },
    { 0x1006, "GetNumDataTitleTickets",  ipc_zero,       IPC_ECHT },
    { 0x1007, "ListDataTitleTicketInfos", ipc_zero,      IPC_ECHT },
    { 0x1008, "GetItemRights",           NULL,           0 },
    { 0x1009, "IsDataTitleInUse",        ipc_zero,       IPC_ECHT },
    { 0x100D, "GetPatchTitleInfos",      am_title_infos, IPC_ECHT },
    { 0 }
};
const IpcService svc_am = { "am:u", am_cmds };

/* Einkauf und Download gibt es nicht mehr. */
static const IpcCmd nim_cmds[] = {
    { 0x0021, "Initialize", ipc_ok, IPC_ECHT },
    { 0 }
};
const IpcService svc_nim = { "nim:aoc", nim_cmds };
