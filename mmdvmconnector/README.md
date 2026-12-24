# mmdvmconnector

HBP-Master-Client: verbindet sich als MMDVM-Hotspot bzw. Gateway zu einem
entfernten MMDVM-Master (RPTL/RPTK/RPTC/RPTO, DMRD) und bridged DMR-Verkehr
in beide Richtungen auf DRTR Typ 32.

- Optionen: --master host:port (127.0.0.1:62031), --id <dmr-id>,
  --password <pw>, --options <tg-liste>, --callsign <call>, --tg <tg>
  (mehrfach), --book/--book-always/--book-src, --listen <port>,
  --noin/--noout, --router <host:port>, --udp/--tcp, --api <port> (8132),
  --hash <pw-hash>, --le-id, --verbose
- Build: make
