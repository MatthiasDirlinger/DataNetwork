# aprsconnector

Verbindet den Router (DRTR Typ 10) mit einem entfernten APRS-IS-Server
(Upstream). Eingehende APRS-IS-Zeilen gehen in den Router, DRTR-Typ-10-
Pakete werden an den Upstream gesendet.

- Optionen: --upstream <host:port> (Pflicht), --login <call-ssid>,
  --passcode <code> (-1 = nur empfangen), --filter <text>,
  --router <host:port>, --udp/--tcp, --api <port> (8110), --verbose
- Build: make

Die Web-API (/api/status) liefert zusaetzlich den verbundenen Upstream-Server
(server/server_spec) und eine last_heard-Liste der zuletzt gesehenen
APRS-Stationen (Call, Ziel, Pfad, Pakete, Richtung).

Filter (APRS-IS-Format): --in-filter <text> (bzw. --filter) wird beim Login
an den Upstream-Server geschickt; --out-filter <text> filtert lokal den Weg
Router -> Upstream (r/lat/lon/km, r/km mit --position, t/p|m|o|w|s).
--in-only / --out-only schalten eine Richtung komplett ab.
