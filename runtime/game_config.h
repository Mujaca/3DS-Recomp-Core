#ifndef GAME_CONFIG_H
#define GAME_CONFIG_H
/* Spielabhaengige Texte. tools/build.py setzt sie aus game.json (erzeugter
 * Header per -include); ohne Spiel (Selbsttests) gelten diese Standardwerte. */
#ifndef GAME_TITLE
#define GAME_TITLE "3DS-Port"
#endif
#ifndef GAME_USERNAME          /* Konsolen-Benutzername, hoechstens 10 Zeichen */
#define GAME_USERNAME "PLAYER"
#endif
#endif
