# winlinkserver

B2F-Gateway (Winlink) im DataNetwork: Telnet auf Port 8772, Web-API auf
Port 8011, optional AX.25/AXUDP. Nachrichten werden pro Rufzeichen im Spool
gespeichert und über den datarouter (DRTR Typ 11) zwischen den Standorten
verteilt.

## Rufzeichen-Routing im Winlink-Netz (Kurzüberblick)

* winlinkserver speichert Nachrichten rufzeichenbezogen
  (spool/<CALL>/<mid>.msg), kennt Presence (Default 1 h) und kündigt nur
  eigene (lokal angemeldete) Calls per Typ 4 an.
* Meldet sich ein Client an, broadcastet der Login-Server CALL <call>.
  Halter von Nachrichten schicken Kopien gezielt an die announced Route des
  Zielrufs; gelöscht wird eine Nachricht erst nach bestätigter Abholung
  (PICKED/Tombstone) – Halter behalten Kopien bis dahin.
* posyncd stellt die Brücke zu RMS-Relay/PoSync dar: lernt Absender aus
  eingehenden Transaktionen (Rückweg), verteilt eingehende Nachrichten an
  Winlinkserver und kann selbst als Distributor/Reflektor arbeiten.
