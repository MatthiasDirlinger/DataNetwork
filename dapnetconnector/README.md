# dapnetconnector

DAPNET-Core-Client bzw. -Relay: haelt die Verbindung zum DAPNET-Core
(Login mit Callsign + Authkey), spiegelt den Core-Verkehr als DRTR Typ 9 in
den Router und injiziert Typ-9-Pakete aus dem Router in die Gateway-Session.
Im Relay-Modus koennen lokale Gateways auf Port --port andocken.

- Optionen: --dapnet <host:port>, --callsign <call>, --authkey <key>,
  --router <host:port>, --udp/--tcp, --port <port> (Relay), --no-broadcast
  (Typ 9 an RIC adressieren), --api <port> (8109), --verbose
- Build: make
