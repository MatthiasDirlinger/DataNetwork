# winlinkgw

Eingehendes VARA-HF-Gateway zwischen XARA und `winlinkserver`.

`winlinkgw` nimmt eingehende VARA-HF-Verbindungen ueber die VARA-kompatible
Host-Schnittstelle von XARA an und reicht den B2F-Datenstrom an den
`winlinkserver`-Telnet-Port (Vorgabe 8772) durch. Der B2F-/Login-Dialog laeuft
dabei direkt zwischen dem Winlink-Client und `winlinkserver`; `winlinkgw`
ist nur die Leitung zwischen Funk und Server.

Ausgehende Verbindungen (z. B. spaeter ueber Winlink Relay) sind nicht Teil
dieses Programms.

## Ablauf

1. Verbindet sich mit XARAs Command-Port (`command_port`, Vorgabe 8300) und
   Data-Port (`command_port + 1`, Vorgabe 8301).
2. Sendet `MYCALL <call>`, `BW500|BW2300|BW2750`, `WINLINK SESSION`,
   `LISTEN ON` (wie RMS Relay).
3. Bei `CONNECTED <peer> <mycall> ...` oeffnet es eine TCP-Verbindung zu
   `winlinkserver`, beantwortet dessen Login-Prompt (`Callsign :` mit dem
   Rufzeichen des Gegenuebers, `Password :` mit `client_password`) und leitet
   danach den B2F-Handshake und die Nutzdaten bidirektional durch. Mit leerem
   `client_password` wird der Login uebersprungen (Rohdurchleitung).
4. Link-Ende: schliesst der `winlinkserver` die Verbindung, sendet
   `winlinkgw` `DISCONNECT`; meldet XARA `DISCONNECTED`, wird aufgeraeumt.
   Danach wird wieder `LISTEN ON` gesendet.
5. Faellt die XARA-Verbindung weg (z. B. XARA-Neustart), versucht
   `winlinkgw` alle 3 s neu zu verbinden und die Initialisierung zu senden.

Timeouts: `idle_timeout` (kein Byte in beide Richtungen) und
`max_duration` (gesamte Session) beenden die Session mit `DISCONNECT`.
0 schaltet den jeweiligen Timeout ab.

## Konfiguration

Datei im Format `[sektion]`, `key = value`, Kommentare mit `#`, `!`, `;`.
Vorgabepfad: `/data/winlinkgw.conf`, aenderbar mit `-c FILE`.

```ini
[station]
callsign = OE3XVR
bandwidth = 2300          ; 500 | 2300 | 2750

[xara]
host = 127.0.0.1
command_port = 8300       ; Data-Port ist command_port + 1

[winlink]
host = 127.0.0.1
port = 8772
client_password = CMSTelnet  ; Login-Passwort fuer winlinkserver; leer = kein Auto-Login

[session]
connect_timeout = 10      ; Sekunden fuer Verbindungsaufbau
idle_timeout = 300
max_duration = 1800

[log]
level = info              ; debug | info | error
```

## Bauen

```sh
make                      # cc -O2 -g -Wall -Wextra -std=gnu99
make LDFLAGS=-static      # statisches Binary (fuer Testserver/Deployment)
make test                 # Smoke-Test ohne Funk (Fake-XARA + Echo-Server)
```

## Start

```sh
./winlinkgw -c /data/winlinkgw.conf
./winlinkgw -c /data/winlinkgw.conf -v    # Debug-Log
```

Beispiel fuer systemd (siehe `dist/winlinkgw.service`):

```ini
[Unit]
Description=Winlink HF Gateway (XARA -> winlinkserver)
After=network.target xara@OE3XVR.service
Wants=xara@OE3XVR.service

[Service]
ExecStart=/data/winlinkgw/winlinkgw -c /data/winlinkgw.conf
Restart=always
RestartSec=3

[Install]
WantedBy=multi-user.target
```

XARA-Einstellungen auf dem Testserver (Auszug):

```ini
call = OE3XVR
hf = 2300
audio = alsa
capture = plughw:CARD=Device,DEV=0
playback = plughw:CARD=Device,DEV=0
radio = on
drive-db = -10
ptt = dtr:/dev/serial/by-id/usb-XXXX
port = 8300
kiss-port = off
```

Wichtig: XARA muss auf demselben Host laufen (oder `xara.host` entsprechend
setzen) und der Command-Port darf nicht belegt sein. `winlinkgw` und
`xara` sollten mit demselben Rufzeichen laufen; `winlinkgw` setzt `MYCALL`
beim Start.

## Test

`tests/smoke_test.py` startet einen Fake-XARA (Command-/Data-Port) und einen
Echo-Server als `winlinkserver`-Ersatz und prueft:

- gesendete Kommandos (`MYCALL`, `BW2300`, `WINLINK SESSION`, `LISTEN ON`)
- Datenfluss Luft -> winlinkserver und zurueck
- Schliessen durch die Gegenstelle (`DISCONNECTED`)
- Schliessen durch den winlinkserver (`DISCONNECT` + erneutes `LISTEN ON`)
- sauberes Beenden per SIGTERM

Der Test braucht kein Audio und kein Funk.

## Offen

- Ausgehende Verbindungen (Client zu RMS-Gateways) spaeter zusammen mit
  Winlink-Relay-Ueberlegungen.
- Test auf dem Testserver mit echter HF und echtem `winlinkserver`.
