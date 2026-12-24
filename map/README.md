# map

Karte des Router-Netzes aus den Typ-4-Ankuendigungen: haengt als Endpunkt
am Router (Heartbeat mit Typ 4), sammelt Nachbar- und Standortbloecke (N/S)
aller Router und liefert die Topologie ueber die Web-API (/api/topology).
Schreibt selbst keine Dateien.

- Web-API: Port 8004 (--api), Router: 127.0.0.1:4500 (--router)
- Optionen: --stale <sekunden> (Eintraege verfallen lassen), --drop <n>,
  --verbose
- Build: make
