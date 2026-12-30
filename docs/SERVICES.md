# Dienste: Entwurf fuer gemeinsame Grundlagen

**Stand: Entwurf, noch nichts davon umgesetzt.** Er beschreibt, wie die
Systemdienste des 3DS (`frd:u`, `am:u`, `fs:USER`, ...) im Core kuenftig
aufgebaut sein sollen, damit neue Spiele weniger Handarbeit brauchen.

## Ausgangslage

* Fast alles steht in `runtime/kernel/hle.c` (rund 7200 Zeilen). Jeder Dienst
  ist ein `switch` ueber die Kommandonummer.
* Unbekannte Kommandos beantwortet `generic_command`: Result 0, der Rest des
  Kommandopuffers ist null. Das Protokoll meldet sie als `UNIMPLEMENTIERT`
  (hoechstens achtmal je Kommando).
* Das geht oft gut, weil Spiele daraus "0 Eintraege" lesen. Es ist aber falsch,
  wenn das Kommando einen Puffer im Spielspeicher fuellen soll: gemeldet wird
  Erfolg, geschrieben wird nichts.

In Fantasy Life sind es 15 Kommandos, unter Windows, Linux und macOS dieselben:

| Dienst | Kommandos | Aufgabe | Richtige Antwort |
|---|---|---|---|
| `frd:u` | 0005, 0008, 0009, 0011, 0015, 0017, 0032 | eigenes Profil, Freunde, SDK-Version | keine Freunde |
| `am:u` | 1001, 1005, 1007, 100D | DLC und Updates suchen | nicht installiert, spaeter aus der Titelverwaltung |
| `nim:aoc` | 0021 | DLC-Kauf vorbereiten | ok |
| `cecd:u` | 0012 | StreetPass-Box lesen | leer; Fehlercode noch zu klaeren |
| `soc:U` | 0001 | Netzwerk vorbereiten | ok, bis ein Spiel Sockets braucht |
| `srv:` | 0009 | Benachrichtigung abonnieren | ok, stimmt schon |

## 1. Eine Tabelle je Dienst

Jeder Dienst bekommt eine eigene Datei, jedes Kommando eine Zeile:

```c
static const IpcCmd frd_cmds[] = {
    { 0x0011, "GetFriendKeyList",    frd_friend_list, ECHT },
    { 0x0032, "SetClientSdkVersion", ipc_ok,          ECHT },
    { 0x0015, "GetFriendProfile",    ipc_ok,          PLATZHALTER },
};
```

Name, Funktion und Stand stehen an einer Stelle. Fuer einfache Antworten gibt es
fertige Funktionen: ok, 0 Eintraege, nicht vorhanden.

## 2. Gepruefte Ein- und Ausgabe

Alle Dienste lesen Parameter und fuellen Puffer im Spielspeicher ueber dieselben
Funktionen. Sie pruefen Adresse und Laenge und kennen die Pufferarten (statisch,
gemappt). Ein `ECHT`es Kommando mit Ausgabepuffer muss ihn auch beschreiben.

## 3. Bausteine hinter den Diensten

* **Titelverwaltung:** welches Spiel, welche Updates und welche DLCs vorhanden
  sind. `am`, `nim` und das Dateisystem fragen dort nach; ein DLC ist dann vor
  allem ein Eintrag.
* **Profil:** Name, Mii und Freundescode an einer Stelle fuer `cfg` und `frd`.
* **Netz:** `net/uds_net.c` und `net/relay.c` bleiben. StreetPass und eine
  Freundesliste koennten spaeter ueber denselben Server laufen.

## 4. Protokoll

* Name des Kommandos statt nur `cmd=0x0011`.
* `PLATZHALTER` und voellig unbekannte Kommandos getrennt.
* Beim Beenden eine Liste: was fehlt, wie oft es gerufen wurde.

## Reihenfolge

1. Tabellen, Ein-/Ausgabe und Protokoll; darauf zuerst `frd`, `am`, `nim`,
   `cecd` und `soc` umstellen (kleines Risiko).
2. Titelverwaltung, zunaechst mit der Antwort "kein DLC".
3. `fs`, `gsp`, `dsp` und die anderen grossen Dienste erst umziehen, wenn dort
   ohnehin etwas geaendert wird.

Nach jedem Schritt laufen `tools/check.py` und eine aufgezeichnete Spielsitzung.
Dazu kommt ein Test, der Kommandos direkt an die Dienste schickt und die
Antworten prueft, ohne Spiel.

Vorerst nicht: Dienste, die noch kein Spiel braucht (Kamera, NFC, Webzugriffe).
Das Protokoll meldet, wenn eines sie ruft.
