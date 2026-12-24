# aprsserver

APRS-IS-Server im DataNetwork: nimmt lokale APRS-IS-Clients auf, reicht die
Zeilen als DRTR Typ 10 in den Router und verteilt eingehende APRS-Daten an
die Clients (inkl. Filter, Positionsdecoder fuer unkomprimiert/komprimiert/
Mic-E).

- APRS-IS-Port: 14580 (--port), Web-API: 8010 (--api), Router: 127.0.0.1:4500
- Optionen: --call <call>, --locator/--position, --filter, --tcp/--udp,
  --test-mice "<zeile>", --verbose
- Build: make
