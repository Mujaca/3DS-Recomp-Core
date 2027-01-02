# Systemdienste

Wie die Systemdienste des 3DS (`frd:u`, `am:u`, `fs:USER`, ...) aufgebaut sind
und wohin es weitergeht.

**Stand:** Tabellen, gepruefte Puffer und Protokoll gibt es
(`runtime/kernel/ipc.h`). Darauf laufen `frd:u`, `cecd:u`, `soc:U`
(`svc_online.c`), `am:u` und `nim:aoc` (`svc_title.c`). Die uebrigen Dienste
stehen noch als `switch` in `kernel/hle.c`. Die Titelverwaltung kennt DLCs
(Abschnitt 3); das Profil ist offen.

## Warum die Antworten genau sein muessen

Ein unbekanntes Kommando bekommt Result 0 und sonst nichts. Das geht oft gut,
weil Spiele daraus "0 Eintraege" lesen, aber nicht, wenn sie einen Puffer
erwarten: Fantasy Life las nach `am:u GetPatchTitleInfos` zufaellige Reste als
Versionsnummer, hielt ein Update fuer noetig und legte fuer den Rest des Spiels
eine unsichtbare Bildschirmebene an. Richtig ist hier der Fehler "nicht
installiert".

| Dienst | Kommando | Antwort ohne Freunde, DLC und Netz |
|---|---|---|
| `frd:u` | 0011 GetFriendKeyList | 0 Freunde, Puffer genullt |
| `frd:u` | 0015, 0017 | je Freund ein leerer Eintrag |
| `frd:u` | 0009 GetMyScreenName | Name aus dem Profil (`cfg`) |
| `am:u` | 1005, 100D | `0xD8A083FA`, nicht installiert |
| `am:u` | 1001, 1003, 1006, 1007 | 0 Eintraege |
| `cecd:u` | 0012 OpenAndRead | `0xC8810BEF`, keine Daten |
| `soc:U` | 0001 | ok; Sockets selbst fehlen |

## Neues Kommando einbauen

1. Das Protokoll nennt es: `[ipc] UNBEKANNT frd:u cmd=0x0777 ...`, am Ende des
   Laufs noch einmal als Liste mit Anzahl.
2. Eine Zeile in die Tabelle des Dienstes; fuer "ok" und "0" reichen `ipc_ok` und
   `ipc_zero`. Antworten nach 3dbrew oder Azahar, nicht geraten.
3. Eine Pruefung in `tests/service_selftest.c`.

## 1. Eine Tabelle je Dienst

Jedes Kommando ist eine Zeile:

```c
static const IpcCmd frd_cmds[] = {
    { 0x0011, "GetFriendKeyList",    frd_list,        IPC_ECHT },
    { 0x0032, "SetClientSdkVersion", ipc_ok,          IPC_ECHT },
    { 0x0006, "GetMyPreference",     NULL,            0 },     /* nur der Name bekannt */
};
```

Name, Funktion und Stand stehen an einer Stelle. `IPC_PLATZHALTER` heisst: die
Antwort haelt das Spiel am Laufen, die Funktion fehlt.

## 2. Gepruefte Ein- und Ausgabe

`ipc_in`, `ipc_out` und `ipc_out_static` finden den Puffer und pruefen Adresse und
Laenge, `ipc_write` schreibt nie darueber hinaus. Ein `IPC_ECHT`es Kommando mit
Ausgabepuffer muss ihn auch beschreiben. `p` ist eine Kopie der Anfrage; die
Antwort ueberschreibt sie nicht.

## 3. Bausteine hinter den Diensten

* **Titelverwaltung** (`kernel/titles.h`): welche DLCs vorhanden sind. `am:u`
  fragt dort nach, und das Dateisystem oeffnet darueber die Inhalte (Archiv
  `0x2345678A`, RomFS und ExeFS).

  `python tools/titles.py --game <spielordner>` prueft die entschluesselten
  `.cia`, `.cxi`, `.cfa` und `.app` im Spielordner und legt sie nach
  `out/titles`. Eine verschluesselte `.cia` neben den entschluesselten `.cxi`
  liefert Version und Liste der Inhalte. Ohne `out/titles` ist nichts
  installiert (`tools/build.py` ruft es bei jedem Bau mit auf, `--dlc <pfad>` fuer
  andere Orte); `--titles none` blendet beim Start alles aus.

  Updates (`0004000E...`) nimmt das Werkzeug nicht an: sie ersetzen Code, und der
  muesste mit uebersetzt werden.
* **Profil (offen):** Name, Mii und Freundescode an einer Stelle fuer `cfg` und `frd`.
* **Netz:** `net/uds_net.c` und `net/relay.c` bleiben. StreetPass und eine
  Freundesliste koennten spaeter ueber denselben Server laufen.

## 4. Protokoll

* Platzhalter einmal mit Namen, unbekannte Kommandos bis zu achtmal mit
  Parametern.
* Beim Beenden eine Liste: was fehlt, wie oft es gerufen wurde.

## Wie es weitergeht

`fs`, `gsp`, `dsp` und die anderen grossen Dienste erst umziehen, wenn dort ohnehin
etwas geaendert wird.

Nach jedem Schritt laufen `tools/check.py` (darin `tests/service_test.py`) und
eine aufgezeichnete Spielsitzung. Aendert sich eine Antwort, kann sich auch der
Spielablauf aendern.

Vorerst nicht: Dienste, die noch kein Spiel braucht (Kamera, NFC, Webzugriffe).
Das Protokoll meldet, wenn eines sie ruft.
