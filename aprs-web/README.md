# aprs-web

APRS-Karte (OpenLayers 2 + OpenStreetMap) fuer die APRS-Datenbank (siehe
docs/aprs-db.md): Karte mit Positionen/Radiosonden/Tracks, Detailseite,
DB-Abfragen ueber PHP-PDO.

- index.php      Karte mit Ansicht-Panel (Positionen / Radiosonden / Tracks)
                 und Button zur Datanet-Seite
- position.php   GeoJSON der aktuellen Positionen (?sonde=1 nur Radiosonden)
- track.php      Tracks aus station_history (?sonde=1 nur Radiosonden)
- detail.php     Stationsdetail mit Karte, Positionen und Rohpaket (raw_line)
- map.js, map.css  Kartenlogik und Styling
- openlayers/    OpenLayers 2 (BSD, siehe Dateikopf) + OSM-Layer
- img/           Karten-/Marker-Symbole

Die Seiten lesen die Tabellen stations und station_history der Datenbank
aprs (Zugang aprs/aprsgate, 127.0.0.1); zusaetzlich liegt unter /datanet/
das allgemeine Datanet-Dashboard (siehe web/).
