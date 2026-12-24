# ircgate

AX.25-zu-IRC-Gateway ueber AXUDP (udphub).

Ein Packet-Radio-Teilnehmer verbindet sich im AX.25-Connected-Mode zu
\`--axcall\`, gibt einen Raum (= IRC-Kanal, exakt wie gewuenscht, z. B. \`#test\`)
ein und ist danach im IRC-Kanal. Jede AX-Session bekommt eine eigene
IRC-Verbindung; der Nick wird aus dem AX-Rufzeichen abgeleitet (klein
geschrieben, z. B. \`oe3muc-10\`).

## Bauen

\`\`\`
make                    # lokale Binary (x64)
cc -m32 -static -O2 -Wall -Wextra -std=gnu99 -D_GNU_SOURCE \
   -o /tmp/ircgate-i686 src/ircgate.c src/ax25.c -pthread -lrt   # i686 statisch
\`\`\`

Der AX.25-Connected-Mode-Server (\`src/ax25.c/.h\`) ist aus
\`winlinkserver/src\` uebernommen (SABM/UA, I-Frames PID 0xF0, Fenster 4,
N1 256, T1 5 s). Digipeater-Pfade aus dem SABM werden uebernommen und in
allen Antworten umgekehrt (H-Bit geloescht) mitgesendet. C-Bits: UA/DM als
Response (C=0 im Ziel, C=1 in Quelle), I-/S-Frames und DISC als Kommando
(C=1 im Ziel, C=0 in Quelle) – wichtig fuer XNET. Default-Raum bei leerer
Eingabe: `--default-channel` (Vorgabe `#matthias`).

Digipeater-Hinweis: Clients, die ueber einen Digipeater (z.B. via OE3XSA)
verbinden, bekommen die Antwort mit umgekehrtem Rueckweg.

## Aufruf

\`\`\`
./ircgate --axudp 50093 --axcall OE3XVR-10 --irc irc.dirlinger.at:6667 [--verbose]
\`\`\`

| Option | Bedeutung | Vorgabe |
|---|---|---|
| \`--axudp <port>\` | lokaler UDP-Port fuer AXUDP (udphub) | 50093 |
| \`--axcall <CALL-SSID>\` | eigener AX.25-Ruf | OE3XVR-10 |
| \`--irc <host[:port]>\` | IRC-Server, Port optional | irc.dirlinger.at:6667 |
| \`--beacon <sek>\` | Beacon-Intervall in Sekunden (0 = aus) | 1800 (30 min) |
| \`--beacon-to <host[:port]>\` | Ziel fuer den UI-Beacon (udphub) | 127.0.0.1:93 |
| \`--beacon-dst <call>\` | AX.25-Zielruf des Beacons | BEACON |
| \`--beacon-text <text>\` | Beacon-Text | ircgate |
| \`--default-channel <kanal>\` | Raum bei leerer Eingabe (leer = keiner) | #matthias |
| \`--verbose\` | Meldungen auf stderr | aus |

## Ablauf

1. AX.25-Connect (SABM) zu \`OE3XVR-10\`.
2. Eingabeaufforderung \`Raum ...>\`; Kanalname eintippen (z. B. \`#test\`).
3. Gateway verbindet sich zum IRC-Server, meldet sich mit Nick = AX-Ruf an
   und joint den Kanal.
5. Danach bidirektional:
   - AX-Eingabe -> \`PRIVMSG #kanal :text\`
   - IRC-Kanal -> \`nick: text\` (auf ~58 Zeichen umbrochen)
   - Join/Part/Quit/Nick/Topic/Notice werden als kurze Zeilen angezeigt,
     Private Messages als \`PM <nick>: ...\`.
6. Befehle im Kanal: \`/quit\` bzw. \`/part\` (zurueck zum Raum-Prompt),
   \`/nick <name>\`, \`/names\`, \`/topic [text]\`, \`/me <text>\`,
   \`/msg <ziel> <text>\`, \`/help\`.

## Betrieb auf OE3XVR

- Binary: \`/programs/ircgate/ircgate\` (i686, static), Startskript
  \`/programs/ircgate/start\` (Screen-Session \`ircgate\`, Log
  \`/programs/ircgate/ircgate.log\`).
- udphub-Eintrag in \`/programs/udphub/static.cfg\`:
  \`OE3XVR-10 p 127.0.0.1:50093\`.
- UI-Beacon alle 30 min (Default) an 127.0.0.1:93 (udphub), Zielruf BEACON,
  Text \`ircgate\`; per \`--beacon\`, \`--beacon-to\`, \`--beacon-dst\`,
  \`--beacon-text\` aenderbar. Der erste Beacon geht sofort nach dem Start raus.
- Eingetragen in \`/programs/start\` (Autostart).
- Getestet von OE3MUC-10 ueber \`44.143.70.5:93\` -> Raum \`#test\` ->
  Nachricht im Kanal -> \`/quit\`.
