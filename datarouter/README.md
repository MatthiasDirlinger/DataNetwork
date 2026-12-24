# datarouter

Kern des DataNetwork: vermittelt DRTR-Pakete zwischen lokalen Diensten und
Peer-Routern. Typ 1 = Heartbeat, Typ 4 = Routing-Information, 8..255 =
Nutzdaten. Adressierte Zustellung nach Ziel-ID und Typ; Broadcast nur bei
dst_id 0. Hop-Counter, Zeitstempel und Loop-Cache begrenzen die Ausbreitung.

- Telnet-CLI: Port 5000 (Konfiguration: datarouter.conf)
- Web-API: Port 8001
- Build: make
- Start: ./datarouter -c datarouter.conf (optional -d als Daemon)

Vollstaendige Dokumentation (Konfigurationsdatei, CLI, Web-API, Paketformat,
udphub/AX.25, DMR, MQTT): siehe ../docs/datarouter.md
