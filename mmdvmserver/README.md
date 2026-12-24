# mmdvmserver

MMDVM-Hotspot-Server (HBP): Login/Auth der Hotspots per RPTL/RPTK/RPTC/RPTO,
DMRD-Frames in den Router (DRTR Typ 32) und aus dem Router an die Hotspots.
Zustellung ist adressiert (dst_id = Talkgroup/Teilnehmer-ID); Talkgroups
werden pro Hotspot gebucht (RPTC-Options, Laufzeit-Abgleich) und nur fuer
aktuell verbundene Hotspots im Router angekuendigt.

- Hotspot-Port: 62031 UDP (--port), Web-API: 8032 (--api host:port)
- Login-IDs: 24-Bit-DMR-IDs; BrandMeister-Konvention ID*100+SSID wird
  akzeptiert (Basis-ID fuer Routing, Roh-ID nur fuer Login/Session)
- Optionen: --router <host:port>, --password <pw> (Auth), --tg <tg>,
  --echo <tg>, --options <text>, --state <datei>, --callsigns <datei>,
  --api-token <token>, --stats <sek>, --udp/--tcp, --verbose
- Build: make
