# dapnetserver

Ersetzt den DAPNET-Core fuer POCSAG-Gateways: Login/Relay der Gateways und
Verteilung der POCSAG-Nachrichten ueber den Router (DRTR Typ 9, standardmaessig
Broadcast; optional an die RIC adressiert mit --no-broadcast). Web-API mit
/api/send fuer Nachrichten an die Gateways.

- TCP-Port fuer Gateways: 43434 (--port), Web-API: 8009 (--api)
- Optionen: --router <host:port>, --ric-file <path> (callsign -> RIC,
  Vorgabe ./ric.map), --udp/--tcp, --verbose
- Build: make
