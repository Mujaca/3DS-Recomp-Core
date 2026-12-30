/* Grundlage der Systemdienste (docs/SERVICES.md): Kommandopuffer, gepruefte
 * Gastpuffer und eine Tabelle je Dienst. Ohne Abhaengigkeit vom Rest des
 * Kernels, damit die Dienste ohne Spiel pruefbar sind (tests/service_test.py). */
#ifndef IPC_H
#define IPC_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t header;
    uint32_t cmd;
    int normal;
    int translate;
    uint32_t *buf;
    int written;     /* Anzahl geschriebener Woerter (inkl. Header) */
    /* Nur in Tabellen-Diensten gesetzt (ipc_run): Anfrage und Gastspeicher */
    const uint32_t *req;        /* Kopie der Parameter ab Wort 1 */
    int req_normal, req_translate;
    uint8_t *mem;
    uint64_t mem_size;
} Ipc;

/* ---- Antwort ---- */
/* Beginnt eine Antwort. Layout wie Azahar IPC::RequestBuilder:
 *   Wort 0 : Header (wird erst in ipc_finish geschrieben)
 *   Wort 1 : Result
 *   danach : Normal-Parameter
 *   zuletzt: Translate-Parameter (Puffer-/Handle-Deskriptoren)
 * ipc_begin() reserviert nur das Header-Wort; das erste ipc_put() ist
 * deshalb bereits der Result-Slot.  `normal`/`translate` sind Sollwerte
 * (normal inkl. Result, translate inkl. Deskriptor-Woerter). */
void ipc_begin(Ipc *r, uint32_t cmd, int normal, int translate);
void ipc_put(Ipc *r, uint32_t v);
void ipc_result(Ipc *r, uint32_t result);                 /* Antwort nur aus Result */
void ipc_result_value(Ipc *r, uint32_t result, uint32_t v);

/* ---- Puffer im Gastspeicher ---- */
/* ptr ist NULL, wenn der Puffer fehlt oder nicht ganz im Speicher liegt;
 * size ist die Groesse aus dem Deskriptor. */
typedef struct { uint8_t *ptr; uint32_t addr, size; } IpcBuf;

IpcBuf ipc_in(const Ipc *r, int i);         /* i-ter Eingabepuffer (statisch oder gemappt) */
IpcBuf ipc_out(const Ipc *r, int i);        /* i-ter gemappter Ausgabepuffer */
IpcBuf ipc_out_static(const Ipc *r, int id);/* Antwortpuffer, den der Aufrufer bereitstellt */
/* Schreibt hoechstens b.size Bytes und nullt den Rest bis fill. */
void ipc_write(IpcBuf b, const void *data, uint32_t n, uint32_t fill);

/* ---- Tabellen ---- */
typedef enum {
    IPC_PLATZHALTER,    /* Antwort haelt das Spiel am Laufen, die Funktion fehlt */
    IPC_ECHT            /* wie auf der Konsole */
} IpcStand;

typedef void (*IpcFn)(Ipc *r, const uint32_t *p);   /* p: Kopie der Parameter */
typedef struct {
    uint16_t cmd;
    const char *name;
    IpcFn fn;           /* NULL: nur der Name ist bekannt */
    IpcStand stand;
} IpcCmd;

typedef struct {
    const char *name;
    const IpcCmd *cmds; /* endet mit { 0 } */
} IpcService;

/* Fertige Antworten */
void ipc_ok(Ipc *r, const uint32_t *p);     /* Result 0 */
void ipc_zero(Ipc *r, const uint32_t *p);   /* Result 0 und ein Wert 0, z. B. "0 Eintraege" */

/* Kommando in r->buf ausfuehren; beantwortet auch unbekannte. */
void ipc_run(Ipc *r, const IpcService *s, uint8_t *mem, uint64_t mem_size);

/* Fehlendes melden: sofort (begrenzt) und als Liste beim Beenden. */
void ipc_missing(const char *service, const char *name, const Ipc *r, const uint32_t *p);
void ipc_report(void);

/* ---- Dienste ---- */
extern const IpcService svc_frd, svc_am, svc_nim, svc_cecd, svc_soc;

/* ---- Vom Kernel (hle.c) ---- */
uint32_t hle_new_event(const char *name);           /* OneShot, nicht signalisiert */
void ipc_put_handle_copy(Ipc *r, uint32_t handle);  /* Deskriptor + Handle */
void hle_username(uint16_t name[11]);               /* UTF-16, mit Null am Ende */

#endif
