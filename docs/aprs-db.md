# APRS-Datenbank (aprs)

Die APRS-Karte (aprs-web) und der Dienst aprs2mysql nutzen die MariaDB-
Datenbank aprs (InnoDB, utf8mb4, utf8mb4_general_ci). aprs2mysql schreibt
die empfangenen APRS-IS-Zeilen, die Seiten in aprs-web lesen daraus.

## Tabellen

- stations - aktuelle Position je Station (Primary Key ist der Name):
  name (Rufzeichen/Objektname), last_seen (Unix-Zeit), lat/lon
  (decimal 9,6), symbolgroup/symbol, course, speed, comment.
  Index idx_stations_seen (last_seen, lat, lon) fuer die Kartenabfrage.
- station_history - Positionsverlauf fuer Tracks: id (Auto-Increment),
  name, ts (Unix-Zeit), lat, lon, symbolgroup, symbol, course, speed,
  comment, raw_line (vollstaendige APRS-Zeile).
  Unique Key (name, ts) gegen Dubletten sowie Indizes auf (name, ts)
  und ts.

## Schema-Dump

    CREATE TABLE stations (
      name varchar(16) NOT NULL,
      last_seen int(10) unsigned NOT NULL,
      lat decimal(9,6) DEFAULT NULL,
      lon decimal(9,6) DEFAULT NULL,
      symbolgroup char(1) DEFAULT NULL,
      symbol char(1) DEFAULT NULL,
      course smallint(6) DEFAULT NULL,
      speed smallint(6) DEFAULT NULL,
      comment varchar(255) DEFAULT NULL,
      PRIMARY KEY (name),
      KEY idx_stations_seen (last_seen,lat,lon)
    ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_general_ci;

    CREATE TABLE station_history (
      id bigint(20) unsigned NOT NULL AUTO_INCREMENT,
      name varchar(16) NOT NULL,
      ts int(10) unsigned NOT NULL,
      lat decimal(9,6) DEFAULT NULL,
      lon decimal(9,6) DEFAULT NULL,
      symbolgroup char(1) DEFAULT NULL,
      symbol char(1) DEFAULT NULL,
      course smallint(6) DEFAULT NULL,
      speed smallint(6) DEFAULT NULL,
      comment varchar(255) DEFAULT NULL,
      raw_line varchar(255) DEFAULT NULL,
      PRIMARY KEY (id),
      UNIQUE KEY uq_station_ts (name,ts),
      KEY idx_station_ts (name,ts),
      KEY idx_station_history_ts (ts)
    ) ENGINE=InnoDB AUTO_INCREMENT=1211097 DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_general_ci;

(Die AUTO_INCREMENT-Angabe stammt aus dem laufenden Stand und kann beim
Neuaufbau entfallen.)
