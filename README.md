# DataNetwork

DataNetwork ist ein verteiltes Amateurfunk-Datennetz: Der **datarouter** (DRTR)
vermittelt Pakete zwischen Standorten und Diensten, alle Dienste sprechen
über ein gemeinsames, schlankes Binärprotokoll mit ihm. Jedes Programm ist in
C geschrieben, verwendet nur libc/POSIX (Sockets, pthreads) und wird statisch
gebaut.

## Architektur

    Standort A                               Standort B
    +--------------------------+             +--------------------------+
    |  Dienste (udphub, APRS,  |             |  Dienste (udphub, ...)   |
    |  DMR, D-Star, Winlink…)  |             |                          |
    |        │ DRTR            |             |        │ DRTR            |
    |   +----▼----+  Typ 4     |  Peer-Link  |   +----▼----+             |
    |   |datarouter|<──────────┼─────────────┼──>|datarouter|             |
    +---+---------+------------+             +---+---------+-------------+
             │                                        │
         Telnet-CLI / Web-API                    Telnet-CLI / Web-API

* **DRTR (datarouter)** vermittelt nach Ziel-ID und Datentyp (1–255).
  Typ 1 = Heartbeat, Typ 4 = Routing-Information (Announcements).
  Jedes Paket hat Hop-Counter, Zeitstempel und Loop-Cache.
* **Adressierte Zustellung:** Dienste kündigen ihre Ziele per Typ 4 an
  (z. B. Rufzeichen bei AX.25/Winlink, Talkgroups/IDs bei DMR, Module bei
  D-Star). Broadcast (dst_id = 0) nur wo ausdrücklich nötig.
* Kein Flood für unbekannte Ziele: Wer nichts ankündigt, ist nicht erreichbar.

## Protokolle / Datentypen

| Typ | Protokoll | typische Dienste |
|-----|-----------|------------------|
| 1 | Heartbeat / Client-Label | alle Router-Clients |
| 4 | Routing-Information | Router, map, udphub, winlinkserver, posyncd |
| 8 | AX.25 (Frames + Digipeater-Pfad) | udphub, ax25bridge, aprsax25bridge, winlinkserver (AX.25) |
| 9 | POCSAG | dapnetserver, pocsagbridge (archiviert) |
| 10 | APRS (APRS-IS-Zeilen) | aprsserver, aprsconnector, aprsbridge, aprs2mysql |
| 11 | Winlink B2F / PoSync-Steuerung | winlinkserver, posyncd, winlinkgw |
| 16 | MQTT | mqttserver, mqttconnector |
| 32 | DMR (DMRD, 55 Byte) | mmdvmserver, mmdvmconnector, dmrinterlink, dmrparrot, dmropenbridge, dstardmrbridge |
| 33 | D-Star (DSVT-Streams) | dstarsserver, dstarconnector |

## Programme

| Verzeichnis | Aufgabe | Ports (Daten / API) |
|-------------|---------|---------------------|
| datarouter | Kern-Router, Telnet-CLI, Web-API, Peer-Links | 5000 / 8001 |
| udphub | AX.25/AXUDP-Hub, Routing über Zielruf oder ersten Digi ohne H-Bit | 93 UDP / 8008 |
| ax25bridge, ax25conn | transparente AX.25-Bridge, AX.25-Testclient | – |
| aprsserver | APRS-IS-Server, Client-/Heard-Listen | 14580 / 8010 |
| aprsconnector | APRS-IS-Uplink (CBAPRS) | 8110 |
| aprsbridge | Regelbasierte APRS-IS-Bridge (if/then-Regeln, Filter) | – |
| aprsax25bridge | APRS über AX.25 | 8118 |
| aprs2mysql | schreibt APRS-Positionsdaten in MariaDB (stations, station_history) | – |
| dapnetserver | DAPNET-Core-Protokoll (POCSAG-Gateways) | 43434 / 8009 |
| dapnetconnector | DAPNET-Core-Client/Relay | 8109 |
| mmdvmserver | MMDVM-Hotspot-Server (HBP: RPTL/RPTK/RPTC/RPTO, DMRD) | 62031 UDP / 8032 |
| mmdvmconnector | HBP-Master-Client | – |
| dmrinterlink | IPSC2-Interlink-Peer | 8031 |
| dmrparrot | Echo-/Parrot-Dienst | – |
| dmropenbridge | DMR-Open-Bridge | – |
| dstardmrbridge | D-Star ↔ DMR (Transcoding optional via mbevocoder) | – |
| dstarsserver | D-Star-Reflektor | 30001/30051 / 8033 |
| dstarconnector | D-Star-Registry-Peering | 8133 |
| mqttserver, mqttconnector | MQTT-Broker bzw. Router-Bridge | 1883 / 8016 |
| map | Topologie-/Netzübersicht aus Typ-4-Ankündigungen | 8004 |
| winlinkserver | B2F-Gateway (Telnet und optional AX.25/AXUDP), Rufzeichen-Routing mit Presence | 8772 / 8011 |
| posyncd | PoSync-Gateway zu RMS-Relay-Knoten, lernt Absender-Calls | 8780 / – |
| winlinkgw | VARA-HF-Gateway (XARA Host-API → winlinkserver) | – |
| ircgate | AX.25-zu-IRC-Gateway über AXUDP | 50093 UDP |
| aisbridge | AIS aus MQTT als APRS-Objekt | – |
| hyteraserver | Hytera-IPSC-Server | – |
| third_party/mbevocoder | AMBE/AMBE+2-Vocoder (für D-Star↔DMR-Transcoding) | – |

## Bauen

Voraussetzung: C-Compiler (gcc), make. Offizielle Artefakte sind statisch
gelinkt.

    ./build.sh              # alle Programme bauen (make clean && make)
    ./build.sh --no-clean   # inkrementell
    ./deploy.sh             # bauen und installieren (Ziel ueber DEST waehlbar)

Einzelnes Programm:

    cd winlinkserver && make
    cd datarouter && ./datarouter -c datarouter.conf

Die 32-Bit-Builds (i686, statisch) werden auf dem dafür vorgesehenen
32-Bit-Build-Server erstellt; die Quellen sind plattformneutral.

## Betrieb

Auf den Standorten liegen die Programme unter `/programs/<name>/` mit
Startskripten (screen-Sessions) und eigenen Configs; der Router läuft mit
-c datarouter.conf. Webfrontends (datanetwork.hamweb.at und die lokalen
Kopien auf den Standorten) zeigen Router-, Dienst- und Winlink-Zustand über
die JSON-APIs.

Details zum Router (Konfigurationsdatei, CLI, Web-API, Paketformat,
udphub/AX.25, DMR, MQTT) stehen in [docs/datarouter.md](docs/datarouter.md).
Weitere Modul-Dokumentationen liegen in den jeweiligen Unterordnern
(z. B. winlinkgw, ircgate, hyteraserver, dstarconnector, dstardmrbridge).

## Web-Oberflaechen

- web/ - Datanet-Dashboard (datanetwork.hamweb.at, lokale Kopien unter
  /datanet/): Status/Routen/Peers/Winlink/APRS-Connector usw. ueber die
  JSON-APIs der Dienste.
- aprs-web/ - APRS-Karte (OpenLayers/OSM) mit Positionen, Radiosonden,
  Tracks und Detailseite; nutzt die Datenbank aprs
  (Schema: docs/aprs-db.md).

---

*Dieses Repository enthält die Quellen (C, Konfigurationsbeispiele,
Dokumentation). Binaries, erzeugte Artefakte und standortspezifische
Konfigurationen sind nicht eingecheckt.*
