/* Dienste rund um Freunde, StreetPass und Internet, soweit Spiele sie ohne
 * Verbindung abfragen. Kommandos und Antworten nach 3dbrew ("Friends
 * Services", "CECD Services", "Socket Services") und Azahar. */
#include "ipc.h"

#include <string.h>

/* ---- frd:u: Konsole ohne Freunde ---- */

static void frd_my_key(Ipc *r, const uint32_t *p) {
    int i;
    (void)p;                    /* FriendKey { principalId, 0, Freundescode (64 Bit) } */
    ipc_begin(r, r->cmd, 5, 0);
    for (i = 0; i < 5; i++) ipc_put(r, 0);
}

static void frd_my_presence(Ipc *r, const uint32_t *p) {
    (void)p;
    ipc_write(ipc_out_static(r, 0), NULL, 0, 0x12C);
    ipc_result(r, 0);
}

static void frd_my_name(Ipc *r, const uint32_t *p) {
    uint16_t name[12] = { 0 };
    int i;
    (void)p;
    hle_username(name);
    ipc_begin(r, r->cmd, 7, 0);
    ipc_put(r, 0);
    for (i = 0; i < 6; i++) ipc_put(r, name[i * 2] | (uint32_t)name[i * 2 + 1] << 16);
}

static void frd_list(Ipc *r, const uint32_t *p) {   /* (Anfang, Anzahl) -> Anzahl, FriendKey[] */
    ipc_write(ipc_out_static(r, 0), NULL, 0, p[1] < 100u ? p[1] * 16u : 1600u);
    ipc_result_value(r, 0, 0);
}

/* (Anzahl, FriendKey[]) -> je Freund ein Eintrag; unbekannte Freunde sind leer */
static void frd_fill(Ipc *r, const uint32_t *p, uint32_t each) {
    ipc_write(ipc_out_static(r, 0), NULL, 0, p[0] < 100u ? p[0] * each : 100u * each);
    ipc_result(r, 0);
}
static void frd_profile(Ipc *r, const uint32_t *p) { frd_fill(r, p, 8); }
static void frd_attributes(Ipc *r, const uint32_t *p) { frd_fill(r, p, 4); }

static const IpcCmd frd_cmds[] = {
    { 0x0001, "HasLoggedIn",             ipc_zero,        IPC_ECHT },
    { 0x0002, "IsOnline",                ipc_zero,        IPC_ECHT },
    { 0x0003, "Login",                   NULL,            0 },
    { 0x0004, "Logout",                  ipc_ok,          IPC_ECHT },
    { 0x0005, "GetMyFriendKey",          frd_my_key,      IPC_ECHT },
    { 0x0006, "GetMyPreference",         NULL,            0 },
    { 0x0007, "GetMyProfile",            NULL,            0 },
    { 0x0008, "GetMyPresence",           frd_my_presence, IPC_ECHT },
    { 0x0009, "GetMyScreenName",         frd_my_name,     IPC_ECHT },
    { 0x000A, "GetMyMii",                NULL,            0 },
    { 0x0011, "GetFriendKeyList",        frd_list,        IPC_ECHT },
    { 0x0012, "GetFriendPresence",       NULL,            0 },
    { 0x0014, "GetFriendMii",            NULL,            0 },
    { 0x0015, "GetFriendProfile",        frd_profile,     IPC_ECHT },
    { 0x0017, "GetFriendAttributeFlags", frd_attributes,  IPC_ECHT },
    { 0x0032, "SetClientSdkVersion",     ipc_ok,          IPC_ECHT },
    { 0 }
};
const IpcService svc_frd = { "frd:u", frd_cmds };

/* ---- cecd:u: StreetPass-Box ist leer ---- */

#define CECD_NO_DATA 0xC8810BEFu    /* so antwortet die Konsole ohne Box */

/* Ohne diese Handles hing das Spiel nach dem Speichern in einer Warteschleife. */
static void cecd_event(Ipc *r, uint32_t *ev, const char *name) {
    if (*ev == 0u) *ev = hle_new_event(name);
    ipc_begin(r, r->cmd, 1, 2);
    ipc_put(r, 0);
    ipc_put_handle_copy(r, *ev);
}
static void cecd_info_event(Ipc *r, const uint32_t *p) {
    static uint32_t ev;
    (void)p;
    cecd_event(r, &ev, "cecd-info");
}
static void cecd_state_event(Ipc *r, const uint32_t *p) {
    static uint32_t ev;
    (void)p;
    cecd_event(r, &ev, "cecd-state");
}
static void cecd_state(Ipc *r, const uint32_t *p) { (void)p; ipc_result_value(r, 0, 1); }   /* NdmStatusIdle */
static void cecd_open_read(Ipc *r, const uint32_t *p) {     /* -> gelesene Bytes */
    (void)p;
    ipc_result_value(r, CECD_NO_DATA, 0);
}

static const IpcCmd cecd_cmds[] = {
    { 0x0001, "Open",                      NULL,             0 },
    { 0x0002, "Read",                      NULL,             0 },
    { 0x0005, "Write",                     NULL,             0 },
    { 0x0008, "Delete",                    NULL,             0 },
    { 0x000B, "Start",                     ipc_ok,           IPC_PLATZHALTER },
    { 0x000C, "Stop",                      ipc_ok,           IPC_ECHT },
    { 0x000D, "GetCecInfoBuffer",          NULL,             0 },
    { 0x000E, "GetCecdState",              cecd_state,       IPC_ECHT },
    { 0x000F, "GetCecInfoEventHandle",     cecd_info_event,  IPC_ECHT },
    { 0x0010, "GetChangeStateEventHandle", cecd_state_event, IPC_ECHT },
    { 0x0011, "OpenAndWrite",              NULL,             0 },
    { 0x0012, "OpenAndRead",               cecd_open_read,   IPC_ECHT },
    { 0 }
};
const IpcService svc_cecd = { "cecd:u", cecd_cmds };

/* ---- soc:U: Anmelden geht, Sockets gibt es noch nicht ---- */

static const IpcCmd soc_cmds[] = {
    { 0x0001, "InitializeSockets", ipc_ok, IPC_ECHT },
    { 0x0002, "Socket",            NULL,   0 },
    { 0x0019, "ShutdownSockets",   ipc_ok, IPC_ECHT },
    { 0 }
};
const IpcService svc_soc = { "soc:U", soc_cmds };
