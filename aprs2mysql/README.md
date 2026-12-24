# aprs2mysql

Liest APRS-IS-Zeilen und schreibt Positionsdaten in eine MariaDB/MySQL-
Datenbank (Tabellen stations + station_history, optional sonde-Dataset).

- Optionen: --aprs-host/--aprs-port (127.0.0.1:14580), --login/--passcode,
  --filter, --db-host/--db-port (3306), --db-user/--db-pass/--db-name,
  --dataset <station|sonde>, --positions-table, --history-table,
  --limit <n>, --verbose
- Build: make
