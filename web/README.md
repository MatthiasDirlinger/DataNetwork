# Webinterface (Datanetwork-Dashboard)

Das Webfrontend fuer datanetwork.hamweb.at sowie die lokalen Kopien auf den
Standorten (z.B. http://<host>/datanet/). Es holt die JSON-APIs der Dienste
serverseitig ueber proxy.php und stellt Router, APRS, DAPNET, DMR, D-Star,
MQTT, map und Winlink in einer Oberflaeche dar.

## Dateien

- index.php - Oberflaeche (HTML/CSS/JS eingebettet): Server-Baum/Dropdown,
  Status, Routen, Peers, Nachrichten, Log usw.; Service-Ansichten u.a.
  Winlink (Presence, Spool, Typ-11-Ziele mit Rufzeichen-Aufloesung).
- config.php - Serverliste: Name => base (API-URL), kind (router, aprs,
  winlink, ...), parent (Baum), note. Neue Dienste hier eintragen.
- proxy.php - serverseitiger Proxy: proxy.php?server=NAME&path=/api/...
  leitet an die in config.php hinterlegte base-Adresse weiter (CORS-frei,
  nur die konfigurierten Server).
- dmrid.php - loest DMR-IDs in Rufzeichen auf: dmrid.php?ids=2323045,232395
  (Daten aus dmrid.dat im Format id;call;).
- reflectors.php - XLX-Reflektorliste (gecacht).
- dstar/ - eigenes D-Star-Frontend (index.php, config.php mit Quellen).

## Deployment

- Dateien in ein PHP-faehiges Webroot kopieren (PHP 8.x, keine weiteren
  Abhaengigkeiten).
- config.php an die eigenen Server/Adressen anpassen (die mitgelieferte
  Datei ist die Konfiguration des OE3-Netzes).
- dmrid.dat muss neben dmrid.php liegen (id;call; pro Zeile); sie ist nicht
  im Repo (Datenbestand, von dstarconnector/DMR-ID-Liste uebernommen).
- Der Unterordner download/ (Binaries) ist nicht im Repo.

Hinweis: index.php, proxy.php usw. sind PHP-Dateien; die API-Aufrufe
erfolgen ueber fetch() im Browser gegen proxy.php?server=...&path=/api/...
