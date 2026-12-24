# datarouter

Universeller Datenrouter in C. Cisco-IOS-ähnliche Konfiguration und CLI über
Telnet, Peer-Verbindungen über TCP oder UDP, 255 Datentypen (0–3 reserviert,
4 = Routing-Information), Hop-Counter, Zeitstempel und Loop-Erkennung per Cache.
Es werden ausschließlich libc/POSIX-Sockets/pthreads verwendet – keine externen
Bibliotheken.

## Aufbau

Jedes Programm liegt in einem eigenen Verzeichnis, die Quellen jeweils unter
`src/`:

    datarouter/src/*.c      der Router selbst (Binary: datarouter/datarouter)
    udphub/src/udphub.c     AX.25/AXUDP-Hub
    ax25bridge/src/         transparente Bridge
    aprsserver/src/         APRS-IS-Server
    mmdvmserver/src/        MMDVM-Hotspot-Server
    mmdvmconnector/src/     MMDVM-Master-Client
    dapnetserver/src/       DAPNET-Core-Ersatz
    dapnetconnector/src/       DAPNET-Core-Client (Login + Relay)
    dmrparrot/src/          Echo/Parrot-Dienst
    dmrinterlink/src/       IPSC2-Interlink-Peer
    hyteraserver/src/       Hytera-IPSC-Server
    ax25conn/src/           AX.25-Testclient

## Bauen und starten

Alle Programme auf einmal, jeweils frisch nach `make clean`:

    ./build.sh              # baut alle Programme
    ./build.sh --clean-only # nur aufraeumen
    ./deploy.sh             # bauen und installieren (Ziel ueber DEST waehlbar)

Einzelnes Programm:

    cd datarouter
    make                    # baut nur den Router

    cd ../udphub
    make                    # baut den AX.25/AXUDP-Hub udphub separat

    cd ../ax25bridge
    make                    # baut die einfache transparente Bridge

    cd ../router
    ./datarouter -c dr2.conf
    # optional als Daemon:
    ./datarouter -d -c dr2.conf

Die mitgelieferte datarouter.conf öffnet die CLI auf Port 5000:

    telnet 127.0.0.1 5000

Login: Benutzer aus der Config. Sobald mindestens ein username-Eintrag
existiert, wird automatisch login local verwendet. Ohne Benutzer ist kein
Login nötig.

## Konfigurationsdatei

    hostname DR1
    router-id 3626613992
    !
    max-hops 32
    max-age 300
    cache-ttl 60
    route-interval 10
    route-timeout 60
    !
    enable secret admin
    username admin secret admin
    !
    interface telnet
     port 5000
    !
    interface data0
     name Uplink-Port
     port 4500
     protocol tcp
     permit type 8
     permit type 9
    !
    interface data1
     name AX25-Bridge
     port 4710
     protocol udp
     permit type 8
    !
    interface peer0
     name Uplink-R2
     address 192.0.2.10
     local-port 4781
     remote-port 4791
     protocol tcp
     permit type 8
    !
    interface peer1
     name R3-Dynamic-NAT
     local-port 4782
     protocol tcp
     passive
     permit type 32
    !
    end

### Globale Parameter

* max-hops – maximaler Hop-Counter
* max-age – maximale Paketalterung in Sekunden
* cache-ttl – Lebensdauer der Loop-Cache-Einträge
* route-interval – Intervall der Typ-4-Routing-Informationen
  (Default 10 s, Alias: adv-interval, routing-heartbeat)
* route-timeout – Lebensdauer gelernter Routen (Default 60 s)
* enable secret – Passwort für den privileged-Modus
* username NAME secret PASS – lokale Benutzer, mehrere möglich

Ohne router-id wird beim ersten Start eine zufällige 32-Bit-ID erzeugt und
sofort in die Config geschrieben.

### data0 … data999

Ein data-Interface ist ein lokaler Datenport. Es benutzt dasselbe DRTR-
Paketformat wie die Peer-Links:

* port – lokaler UDP-/TCP-Port
* protocol tcp|udp – Transport
* name – optionale Beschriftung
* permit type N – nur diese Typen werden angenommen und ausgeliefert
* ohne permit – alle Typen
* maxconnect N – maximale Anzahl gelernter Endpunkte/Verbindungen
  (0 oder nicht gesetzt = unbegrenzt)
* timeout N – Idle-Timeout gelernter Endpunkte in Sekunden (Default 30,
  0 = aus). UDP-Einträge werden entfernt, TCP-Verbindungen geschlossen.
* remote <host:port> – ausgehende Verbindung zu einem anderen data-Interface
  (Data-Connector). Kein Listener; Heartbeats Typ 1 alle 10 s; Timeout
  standardmäßig aus.
* no announce-routes – keine Routing-Informationen an die Endpunkte dieses
  Interfaces senden. Standard ist AN: der Router announced seine lokalen
  Ziele (Typen und Ziel-IDs) alle 10 s an alle Endpunkte, damit ein dahinter
  hängender Router echte Routen lernt statt nur Flooding zu sehen.

Die Gegenstellen werden dynamisch gelernt: Bei UDP merkt sich der Router alle
Absender (Adresse/Port), bei TCP mehrere bestehende Verbindungen. Jeder
gelernte Endpunkt mit passendem permit erhält die Pakete. Nicht eingetragene
Peers und lokale Anwendungen können den Port als universellen User-Port
benutzen. Es gibt kein deliver und kein inject-port mehr.

### peer0 … peer999

Ein Peer-Interface ist eine Verbindung zu einem anderen Router:

* address – Remote-Adresse (bei passive optional)
* remote-port – Remote-Port (bei passive optional)
* local-port – eigener Listener; muss über alle Interfaces eindeutig sein
* protocol tcp|udp
* passive – nur bei TCP: es wird nie eine ausgehende Verbindung aufgebaut
* connector – roher Data-Connector: kein DRHELLO-Handshake, nur DRTR-Frames
* name – optionale Beschriftung
* permit type N – Filter für diesen Peer

Bei passive sind address und remote-port nicht erforderlich, z. B. für
Gegenstellen hinter NAT oder mit dynamischer IP. Identifiziert wird der Peer
über seinen eindeutigen local-port.

Mit connector verbindet sich der Peer ohne Handshake direkt auf ein
Data-Interface der Gegenseite. Beispiel:

    interface peer4
     name OE3XVR
     address 44.143.70.5
     local-port 4795
     remote-port 4500
     protocol udp
     connector
     permit type 8
     permit type 9

Damit läuft der Pfad AXUDP → udphub → datarouter → connector → datarouter
→ udphub, ohne auf der Gegenseite ein Peer-Interface anzulegen.

### Lernendes Routing

- Jeder Router sendet alle `route-interval` Sekunden (Default 10) ein
  Typ-4-Paket mit seinen lokal erreichbaren Datentypen und Ziel-IDs.
- Lokale Datentypen kommen aus den expliziten `permit type`-Listen der
  data-Interfaces. Der udphub meldet zusätzlich seine lokalen User-Callsigns
  als Ziel-IDs.
- Empfänger speichern pro Typ und pro Ziel-ID mehrere Next-Hops. Pakete mit
  gesetzter `dst_id` werden an alle gelernten Ziel-Next-Hops weitergegeben
  (Multicast/Gruppen), sonst greift das Routing über den Datentyp.
- Ohne passende Route wird geflutet; Permit-Filter gelten weiterhin.
- `route-timeout` (Default 60 s) legt fest, wann gelernte Routen verfallen.
- Der Paket-Cache (65536 Einträge, TTL `cache-ttl`) verwirft Duplikate und
  verhindert Schleifen.

## Web-API

Der Router kann seine Zustandsdaten über HTTP als JSON ausliefern, gedacht als
Datenquelle für ein Webinterface. Konfiguriert wird sie wie jede andere
Schnittstelle in Cisco-Syntax:

    interface http
     port 8001
    !

Die Portnummer folgt einem festen Schema: **Basis 8000, letzte Stelle ist der
Komponententyp**. Der Router belegt damit **8001**. Steht `interface http`
ohne `port` in der Konfiguration, wird dieser Default genommen; ohne den Block
(oder mit `port 0`) ist der Listener aus.

Der Port lässt sich auch live in der CLI ändern:

    configure terminal
    interface http
     port 8010
    end

Der Listener bindet auf allen Adressen. Er ist **read-only**; es gibt keinen
Schreibpfad, keine Authentifizierung und keine Möglichkeit, Konfiguration zu
ändern — die CLI bleibt der einzige Weg, etwas zu verstellen. Wer den Zugriff
beschränken will, macht das über die Firewall.

Endpunkte:

    /                  kleine eingebaute Übersicht (HTML, aktualisiert alle 5 s)
    /api               Verzeichnis der Endpunkte
    /api/status        hostname, router-id, uptime, Ports, Anzahl Objekte
    /api/interfaces    Data-Interfaces inklusive gelernter Endpunkte
    /api/peers         Peer-Verbindungen
    /api/routes        Ziel-Routen
    /api/statistics    Zähler
    /api/clock         Router-Zeit (Unix + UTC) und Uptime

Beispiel:

    curl http://127.0.0.1:8001/api/status
    {"hostname":"DR2","router_id":694402128,"router_id_hex":"2963BC50",
     "uptime":4,"telnet_port":5001,"web_port":8090,"interfaces":8,
     "peers":1,"routes":57,"version":"1.0"}

Alle Antworten tragen `Access-Control-Allow-Origin: *`, damit ein Frontend
auf einem anderen Port oder Host direkt zugreifen kann. In `show interfaces`
taucht die Schnittstelle als `http` auf.

## Kommandozeilen-Konventionen

Einheitlich fuer alle Programme:

    --port <n>        der Port, auf dem das Programm selbst lauscht
    --router <h:p>    Ziel im datarouter (entfernte Seite)
    --udp / --tcp     Transport zum datarouter
    --api <h:p>       HTTP-JSON-API (Portschema 8000 + DRTR-Typ)

Wo ein Programm mehrere Ports hat, bleibt der Hauptport `--port` und die
weiteren bekommen ein Suffix (`--rdac-port`, `--media-port`).

Alte Schreibweisen funktionieren weiter als Alias:

    --listen, --listen-port   gleichbedeutend mit --port
    --peer-port               gleichbedeutend mit --port (hyteraserver)
    -p                        gleichbedeutend mit --port (udphub)

`dmrinterlink --local-port` ist etwas anderes: das ist der Quellport der
ausgehenden Verbindung, kein Listener.

## CLI

Modi: > (EXEC), # (privileged), (config)#, (config-if)#.

Bedienung:

* Pfeil hoch/runter: Befehlshistorie (32 Einträge pro Sitzung)
* Tab: Kommando vervollständigen; bei eindeutigem Präfix wird direkt
  ergänzt (z. B. `show ver` → `show version `, `conf` → `configure `)
* Bei mehrdeutigem Präfix werden die Kandidaten aufgelistet
* Zeilen, die mit `!` oder `#` beginnen, werden ignoriert – dadurch lassen
  sich komplette Configs per Copy-and-Paste einfügen

    enable
    configure terminal

    hostname DR1
    max-hops 32
    max-age 300
    cache-ttl 60
    route-interval 10
    route-timeout 60

    enable secret admin
    username admin secret admin

    interface telnet
     port 5000
    exit

    interface data0
     name Uplink-Port
     port 4500
     protocol tcp
     permit type 8
     permit type 9
    exit

    interface peer0
     name Uplink-R2
     address 192.0.2.10
     local-port 4781
     remote-port 4791
     protocol tcp
     permit type 8
    exit

    interface peer1
     name R3-Dynamic-NAT
     local-port 4782
     protocol tcp
     passive
     permit type 32
    exit

    no interface peer1
    end
    write memory

Änderungen an data- und peer-Interfaces werden beim Verlassen des
Interface-Blocks angewendet. write memory schreibt die laufende Konfiguration.

show-Kommandos:

    show version
    show running-config
    show interfaces   # inkl. Peer-Interfaces und gelernten dataN:0-Endpunkten
    show peers        # Alias für show interfaces
    show routes
    show cache
    show statistics
    show clock

## Monitoring mit Filtern

    monitor
    monitor type 8
    monitor src 0x...
    monitor dst 0x...
    monitor peer peer0
    monitor text Hallo
    monitor status
    monitor off
    no monitor

Ausgabe pro Treffer:

    [MON] 17:15:22.594 RX peer=peer0 type=8 src=0x... dst=0x...
          hops=1 len=11 48 65 6c 6c 6f |Hello|

## Paketformat (Version 2)

Big Endian, 56 Byte Header + Payload:

| Offset | Größe | Feld |
|---:|---:|---|
| 0 | 4 | Magic DRTR |
| 4 | 1 | Version (2) |
| 5 | 1 | Datentyp (0,2,3 reserviert; 1 Heartbeat; 4 Routing; 5–255 Daten) |
| 6 | 1 | Flags (Bit 0 = weitergeleitet) |
| 7 | 1 | Hop-Counter |
| 8 | 1 | Max-Hops |
| 9 | 3 | reserviert |
| 12 | 8 | Packet-ID |
| 20 | 8 | Ursprungs-Zeitstempel (ms, UTC) |
| 28 | 4 | Origin-Router-ID |
| 32 | 8 | Endpoint-Quell-ID |
| 40 | 8 | Endpoint-Ziel-ID |
| 48 | 4 | Payload-Länge |
| 52 | 4 | CRC32 über Byte 0–51 |
| 56 | n | Payload |

Mehrfachzustellung: adressierte Pakete gehen an alle Wege, die das Ziel
anbieten. Ausnahme ist AX.25 (Typ 8) — dort geht nur der beste Weg (kleinste
Metrik) raus. Kommen dieselben Frames ueber zwei Wege an, sind sie doppelt und
out-of-order, und eine laufende AX.25-Session stirbt mit DM.

Die Endpoint-IDs sind protokollspezifisch: DMR/P25/NXDN als numerische
Radio-ID, D-Star als Callsign, AX.25 als gepackte Adresse plus SSID.

Heartbeat: udphub und ax25bridge senden alle 10 Sekunden ein DRTR-Paket
vom Typ 1 an das data-Interface. Der Router verbraucht es nur, aktualisiert
den Idle-Timer des Endpunkts und leitet es nicht weiter.

Loop-Erkennung: Packet-IDs werden für cache-ttl Sekunden gespeichert. Zusätzlich
wird geprüft, ob der Origin die eigene Router-ID ist (analog zur Node-ID-Prüfung
im CCCam-Protokoll von OSCam). Hop-Counter, max-hops und max-age begrenzen
die Ausbreitung.

## AX.25/AXUDP-Hub (udphub)

udphub ist eine vollständige, in sauberem C neu geschriebene Umsetzung des
dxlAPRS-udphub-Verhaltens (OE5DXL), erweitert um den Uplink zum datarouter.
Ein AXUDP-Datagramm ist ein rohes AX.25-Frame inklusive zweier FCS-Bytes
(CRC-16/X.25) am Ende.

Funktionen:

* Lernen der User aus dem AX.25-Quellrufzeichen (Call/IP/Port).
* Benutzertabelle mit Flags p (no-spoof), A (get-all), b (broadcast-in),
  B (broadcast-out), Lifetime und maximaler Eintragszahl.
* Routing über Destination-Call bzw. ersten Digi ohne H-Bit.
* Broadcast-Zielrufzeichen (-b) und Peer-to-Peer (-a); der Digi-Uplink ist entfallen.
* Dupe-Filter über FCS und Zeitfenster (-d).
* Init-Datei (-i) und periodisches Schreiben der Tabelle (-w).
* AX.25-FCS-Prüfung eingehender Frames.
* Optionaler Datarouter-Uplink (-router): jedes akzeptierte Frame wird als
DRTR-Paket Typ 8 an ein data-Interface gesendet; Frames vom Router werden in
den Hub eingespeist. Ohne -router ist der Uplink aus.

Bauen:

    cd udphub
    make

Beispiel mit deinen Parametern:

    ./udphub -a -i static.cfg -w udphub.hosts -p 93 -b ALL -O -d 50 -v

Mit Datarouter-Uplink zusätzlich:

    ./udphub -a -i static.cfg -w udphub.hosts -p 93 -b ALL -O -d 50 -v \
             -router 127.0.0.1:4710

Optionen:

* -a – zusätzlich User-zu-User routen
* -b <call> – Broadcast-Zielrufzeichen
* -d <ms> – Dupe-Filter-Zeitfenster
* -I / -O – Broadcast-In/Out für neue User einschalten
* -i <file> – Init-Routen
* -l <min> – Lifetime (Default 10080 Minuten)
* -m <max> – maximale User-Einträge (Default 1000)
* -p <port> – UDP-Port für User (Pflicht)
* --trace – eine Zeile pro Frame (Steuerfeld, Empfänger, out=Anzahl)
* --reorder <ms> – I-Frames puffern und in N(S)-Reihenfolge an den TNC geben
  (Default 150 ms, 0 = aus). Fängt doppelte und vertauschte Frames ab, die
  entstehen, wenn ein Ziel über mehrere Wege erreichbar ist.
* Jeder Frame vom User geht zusätzlich an den Router, auch wenn das Ziel im
  Hub lokal bekannt ist — der lokale Eintrag kann veraltet sein, und der
  Routerweg ist die Redundanz. Exakte Duplikate verwirft der Empfangs-Hub.
* -v / -V – verbose bzw. verbose mit Hexdump
* -w <file> – User-Tabelle alle 15 s schreiben
* -router <host:port> – Datarouter-Uplink einschalten (Default: aus)
* --udp / --tcp – Transport für den Datarouter-Uplink; Default: TCP
* --no-crc – AX.25-FCS-Prüfung abschalten

Der Datarouter-Uplink ist ausfallsicher: bricht die TCP-Verbindung ab (z. B.
weil der Router neu startet), beendet sich udphub nicht mehr, sondern
verbindet alle 3 Sekunden neu. Der User-Port bleibt dabei durchgehend offen,
Clients müssen sich nicht neu verbinden.

Init-Datei (Beispiel):

    # Call       Flags  IP:Port
    N0CALL-1     p b B  127.0.0.1:9100
    N0CALL-2     p B    127.0.0.1:9101
    b
    B

Die Flags können einzeln oder zusammenhängend stehen; ein Call ohne SSID
wird als all-SSID-Eintrag behandelt. Die Tabelle wird im gleichen Format
inklusive Statistikzeilen geschrieben.

## Einfache AX.25-Bridge

Die einfache Bridge ist bewusst transparent: Ein AXUDP-Datagramm wird als
datarouter-Paket Typ 8 verpackt und zum Router geschickt; Pakete vom Router
werden unverändert an das feste AXUDP-Ziel gesendet. Keine Routing-Tabelle,
keine FCS-Prüfung, keine User-Verwaltung.

Bauen:

    cd ax25bridge
    make

Aufruf:

    ./ax25bridge \
      --router 127.0.0.1:4730 \
      --axudp-port 10193 \
      --axremote 192.168.1.20:10093 \
      --verbose

Optionen:

* --router <host:port> – data-Interface des Routers (Default 127.0.0.1:4500)
* --udp / --tcp – Transport zum Router; Default: TCP
* --axudp-port <port> – lokaler AXUDP-Port (Default 93)
* --axremote <host:port> – AXUDP-Ziel für Pakete vom Router (Pflicht)
* --dupe-ms <ms> – Duplikatfilter-Fenster (Default 300, 0 = aus); schützt
  gegen Schleifen, wenn sich beide Enden gegenseitig zuliefern
* --stats <sek> – Zähler (to_router, to_axudp, duplicates, bad, odd)
  regelmäßig auf stderr ausgeben
* --verbose – jedes Datagramm loggen
* Aliase: -router, -port, -axremote, -v

Der Router-Uplink ist ausfallsicher: bricht die TCP-Verbindung ab, beendet
sich die Bridge nicht, sondern verbindet alle 3 s neu. Der AXUDP-Port bleibt
dabei offen. Heartbeats Typ 1 gehen alle 10 s raus und halten die
NAT-Zuordnung offen.

Ein data-Interface kann mehrere lokale Anwendungen und nicht eingetragene
Peers gleichzeitig bedienen: Alle gelernten Endpunkte mit passendem permit
bekommen die Pakete. Getrennte Filter oder Ports erreicht man einfach durch
mehrere data-Interfaces (z. B. data1 für udphub, data2 für die Bridge).

## DMR-Parrot (dmrparrot)

Kleiner Echo-Dienst, der direkt an einem data-Interface des Routers hängt:

    cd dmrparrot
    make
    ./dmrparrot --router 127.0.0.1:4740 --udp --tg 262997 --verbose

Optionen:

* --router <host:port> – data-Interface (Default 127.0.0.1:4710)
* --tg <id> – Talkgroup, die gespiegelt wird (Default 262997)
* --delay <ms> – Pause vor dem Rückspielen (Default 400)
* --udp / --tcp – Transport zum Router (Default: TCP)
* --stats <sek> – Zähler ausgeben
* --verbose – Aufnahmen und Wiedergaben loggen

Ablauf: Frames mit dieser Ziel-ID werden gesammelt; sobald der Terminator
kommt, wird der Puffer mit neuer Stream-ID zurück in den Router gespielt.
Der Router liefert sie an die Endpunkte desselben Interfaces aus (der
Absender selbst ist ausgenommen), also erreicht die Antwort den Hotspot.


## MQTT (Protokoll 16)

MeshCom/MeshCore und aehnliche Netze sprechen MQTT. Zwei Programme
bilden die Bruecke zum Router:

    mqttserver      MQTT-Broker fuer lokale Clients (Gateways, Apps)
    mqttconnector   MQTT-Client zu einem externen Broker (Uplink)

Beide nutzen Datentyp **16**. Payload:

| Offset | Groesse | Feld |
|---:|---:|---|
| 0 | 2 | Topic-Laenge (Big Endian) |
| 2 | n | Topic als UTF-8, ohne Nullbyte |
| 2+n | m | Nutzdaten unveraendert |

### mqttserver

    ./mqttserver --port 1883 --router 127.0.0.1:4500 [--user U --pass P]
                 [--api 8016] [--udp|--tcp] [--verbose]

- MQTT 3.1.1: CONNECT/CONNACK, SUBSCRIBE/SUBACK, PUBLISH QoS 0 und 1,
  PUBACK, PINGREQ/PINGRESP, DISCONNECT; Wildcards `+` und `#`
- kein Retain, kein QoS 2, keine Session ueber das Verbindungsende hinaus
- jede Client-Nachricht geht zusaetzlich als Typ 16 an den Router,
  Nachrichten vom Router werden an die passenden Abonnenten verteilt
- Webinterface auf `http://<host>:8016/`: Statuskarten (Clients, Abos, Zaehler),
  Client-Tabelle mit Abonnements und Zaehlern, Topic-Liste, Aktualisierung alle 3 s
- Web-API (Default 8016, `--api 0` schaltet ab):

| Pfad | Inhalt |
|---|---|
| `/api/status` | Port, Clients, Router-Verbindung, Zaehler, Build |
| `/api/clients` | pro Client: ID, User, seit, rx/tx, abonnierte Topics |
| `/metrics` | Prometheus: `mqttserver_clients`, `_subscriptions`, `_router_up`, `_messages_from_clients`, `_messages_from_router`, `_messages_to_clients`, `_messages_to_router` |

### mqttconnector

    ./mqttconnector --broker host:1883 --subscribe 'meshcore/#,meshcom/#'
                    --router 127.0.0.1:4500 [--client-id ID]
                    [--user U --pass P] [--api 8116] [--udp|--tcp] [--verbose]

- abonniert die Topics beim externen Broker und speist sie in den Router
- was aus dem Router kommt, wird als PUBLISH (QoS 0) an den Broker gesendet
- `--subscribe` nimmt eine kommagetrennte Liste
- Reconnect alle 10 Sekunden, Broker-Ping alle 25 Sekunden
- Web-API (Default 8116): `/api/status` und `/metrics` (Prometheus:
  `mqttconnector_broker_up`, `_router_up`, `_to_router`, `_to_broker`)

### Echo-Schutz

Ein lokal eingeliefertes Paket kommt ueber Broker und Router zurueck.
Beide Programme merken sich die letzten 64 Meldungen (Topic + Nutzdaten,
10 Sekunden) und verwerfen den Ruecklaeufer. Damit erscheint jede
Nachricht genau einmal.

### Ankuendigung und Routing

Der Broker kuendigt nicht pauschal "alles", sondern was wirklich abonniert
ist. Alle 10 Sekunden geht ein Typ-4-Paket an den Router:

- jeder **exakte** Filter als eigene Route: ID = FNV-1a-64 des Filterstrings,
  Typ 16, Metrik 0
- sobald ein Filter Wildcards (`+` oder `#`) enthaelt, zusaetzlich die
  Broadcast-Route `dst 0`, weil sich Muster nicht auf eine ID abbilden lassen
- `--announce 1,2,3` haengt eigene IDs an

Der Router nimmt `dst 0` nur zusammen mit einem Protokoll-Typ an
(Broadcast-Route); Einzelziel ohne Typ bleibt verworfen.

Die Zustellung selbst bleibt Broadcast: jedes Paket traegt Topic und Nutzdaten,
der empfangende Broker filtert lokal gegen seine Abonnements. Ein adressiertes
Zustellen nur an exakte Filter wuerde Wildcard-Abonnenten auf anderen Knoten
verlieren, deshalb ist es nicht voreingestellt.

`/api/topics` liefert die Filter mit ihrem Hash, damit das Frontend die
Route wieder beim Namen nennen kann:

```json
{"topics":[{"filter":"meshcore/at/OE3XVR/pos","wildcard":false,"clients":1,
            "hash":"8f55a69f52543a32"}]}
```

### Router-Konfiguration

    interface data0
     port 4610
     protocol tcp
     permit type 16

Ohne `permit type 16` verwirft der Router die MQTT-Pakete.
## Heartbeat-Inhalt

Heartbeats (Typ 1) tragen seit dem letzten Stand Zusatzinformationen:

    Byte 0     Client-Typ: 1=udphub 2=ax25bridge 3=mmdvmserver 4=dmrparrot
    Byte 1..n  Text "<name> <build-datum>"

Der Router merkt sich das pro Endpunkt und zeigt es in `show interfaces`
in der Spalte `Client`. Clients ohne Payload (z. B. ältere Builds) bleiben
kompatibel, dort steht dann "-".

## POCSAG (archiviert)

`pocsagbridge` liegt unter `archive/pocsagbridge` und ist **nicht** Teil der
Standardinstallation. Es übersetzte das lokale UDP-Format von MMDVMHost
(`"POCSAG"` + RIC + Function + Text) nach DRTR Typ 9 und zurück.

Auf Pi-Star ist das nicht nötig, weil dort das ebenfalls stock `DAPNETGateway`
mitläuft und die TCP-Verbindung zum Core hält. Typ 9 entsteht stattdessen in
`dapnetserver` (eigener Core) bzw. `dapnetconnector` (öffentlicher Core).

Nur wenn ein MMDVMHost **ohne** Gateway direkt gegen eine UDP-Adresse spricht,
wird das Werkzeug wieder gebraucht:

    [POCSAG Network]
    GatewayAddress=127.0.0.1
    GatewayPort=4800
    LocalPort=3800

## DMR / MMDVM-Bridge (mmdvmserver)

mmdvmserver macht aus einem MMDVM-Hotspot (MMDVMHost) einen Endpunkt am
datarouter. Hotspot-Seite ist UDP im Homebrew-Format, Router-Seite sind
DRTR-Pakete Typ 32 mit dem 55-Byte-DMRD-Frame als Payload.

    cd mmdvmserver
    make
    ./mmdvmserver --port 62031 --router 127.0.0.1:4720 --stats 60

Optionen:

* --router <host:port> – data-Interface des Routers (Default 127.0.0.1:4710)
* --port <port> – UDP-Port für Hotspots (Default 62031)
* --password <text> – Passwort für die RPTK-Prüfung; ohne Angabe wird jeder
  Login angenommen
* --udp / --tcp – Transport zum Router; Default: TCP
* --tg <liste> – feste Talkgroups (z.B. `--tg 232,262,2323`), ohne Ablauf
* --echo <tg> – Talkgroup, die der Parrot beantwortet
* --api [addr:]port – HTTP-JSON-API (Default 8032, 0 = aus)
* --api-token <text> – verlangt `?token=…` an der API
* --callsigns <datei> – DMR-ID-zu-Rufzeichen-Tabelle
* --stats <sek> – Zähler (to_router, to_peers, dropped) ausgeben
* --verbose – Logins und Frames loggen

Protokoll:

* Der Hotspot wird entweder über den DMR+-Login (RPTL → RPTACK mit Salt,
  RPTK mit SHA-256(Salt+Passwort) → RPTACK, RPTC → RPTACK) aufgenommen oder
  implizit beim ersten DMRD-Frame registriert. Aktuelle MMDVMHost-Versionen
  senden keinen Login mehr, sie werden also beim ersten Frame gelernt.
* Ereignisse: `RF <src> TG <tg> TS<n>` für Frames vom Hotspot, `NET <src> TG <tg> TS<n>`
  für Rufe, die aus dem Netz zum Hotspot gehen (Gruppen- und Einzelrufe).
* RPTPING wird mit MSTPONG beantwortet, DMRP-Pings werden ignoriert.
* Peers ohne Lebenszeichen verschwinden nach 60 s.
* Eingehende DMRD-Frames gehen als Typ 32 in den Router, wobei src_id die
  Subscriber-ID (24 Bit) und dst_id die Ziel-ID (Gruppen- oder Unit-Call)
  trägt. Bei der Auslieferung an einen Peer werden die Bytes 11–14 durch
  dessen Radio-ID ersetzt — so kann derselbe Frame an mehrere Hotspots gehen.

Der Eintrag im MMDVMHost sieht so aus:

    [DMR Network]
    Enabled=1
    Address=<datarouter-host>
    Port=62031
    Local=62032
    Password=secret

## Verzeichnis

    src/datarouter.h      gemeinsame Definitionen
    src/packet.c          Wire-Format, CRC32
    src/cache.c           Loop-Cache
    src/router.c          Forwarding, Routen, Typ-4-Protokoll
    src/net.c             Peer- und data-Interfaces, Telnet-Listener
    src/cli.c             Cisco-like CLI
    src/config.c          Konfigurationsdatei lesen/schreiben
    src/monitor.c         Live-Monitoring mit Filtern
    src/main.c            Start, Logging, Signale
    udphub/udphub.c            AX.25/AXUDP-Hub (separater Build)
    udphub/Makefile            Hub-Makefile
    ax25bridge/ax25bridge.c    einfache transparente AX.25-Bridge
    ax25bridge/Makefile        Bridge-Makefile
    mqttserver/src/mqttserver.c    MQTT-Broker (Typ 16)
    mqttconnector/src/mqttconnector.c  MQTT-Uplink (Typ 16)
