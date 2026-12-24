# aprsax25bridge

Bridge zwischen APRS (DRTR Typ 10) und AX.25 ueber AXUDP. Wandelt APRS-IS-
Zeilen in AX.25-UI-Frames (Destination APRS, Path) und AX.25-Frames zurueck.
Mit Dublettenfilter.

- Optionen: --router <host:port> (127.0.0.1:4500), --port <n> UDP-Port fuer
  AX.25 (93), --bind <adresse>, --udp, --api <port> (8118, 0 = aus),
  --no-dupe, --test <hex>, --verbose
- Build: make
