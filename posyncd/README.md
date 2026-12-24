# posyncd

PoSync-Gateway zu RMS-Relay-Knoten: spricht das PoSync-Protokoll (Port 8780,
POSYNCHELLO/POSYNCLOGON mit WinlinkAuth-MD5, TR-Transaktionen add_message/
remove_message/delivered) und verbindet die Transaktionen mit dem Router
(DRTR Typ 11). Gelernte Absender-Rufe bleiben persistent (calls.dat, TTL
--call-ttl Tage) und werden per Typ 4 angekuendigt.

- PoSync-Server: 8780 (--port), Datenverzeichnis: --data (calls.dat,
  processed.txt, inbox_*, TX-Dateien), Peers: --conf <posync.conf>
- Optionen: --call <call>, --password <pw>, --router <host:port>,
  --call-ttl <tage> (30), --poll <sek>, --verbose
- Build: make
