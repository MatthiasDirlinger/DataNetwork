# dmrparrot

Echo-/Parrot-Dienst fuer DMR: nimmt DMRD-Frames an eine konfigurierte
Talkgroup oder Teilnehmer-ID an, puffert sie und spielt sie nach einer
kurzen Pause zurueck (DRTR Typ 32).

- Optionen: --router <host:port>, --id <id> (mehrfach, Vorgabe 262997),
  --delay <ms> (400), --udp/--tcp, --stats <sekunden>, --verbose
- Build: make
