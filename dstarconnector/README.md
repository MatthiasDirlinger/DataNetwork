# dstarconnector

Peering fuer den D-Star-Reflektor: liest die Peerliste (Format wie
`/xlxd/xlxd.interlink`) und haelt je Peer und Modul eine DExtra-Verbindung.
Sprache laeuft als DRTR Typ 33 ueber den Router.

## Peerliste

    XLX232 xlx232.oevsv.at BEFGKWN
    XLX019 dcs019.xreflector.net A

Je Buchstabe in der Modulspalte wird eine eigene Verbindung aufgebaut.
Zeilen mit `#` am Anfang sind auskommentiert.

## Aufbau der Verbindung

Wie bei XLXd fuer XRF-Peers: Verbindungspaket mit dem eigenen Rufzeichen
(`XRF030`), eigenes Modul und Zielmodul gleich, danach Sprachrahmen im
DExtra-Format (56 Byte Kopf, 27 Byte Rahmen, 9 Byte Keepalive).

## Aufruf

    dstarconnector --router 127.0.0.1:4500 --interlink /xlxd/xlxd.interlink \
                   --reflector XRF030 --api 8133

    --router      Router-Endpunkt (TCP Default, --udp erzwingt UDP)
    --interlink   Peerliste (Default /xlxd/xlxd.interlink)
    --reflector   eigenes Rufzeichen fuer die Peers (Default XRF030)
    --modules     nur diese Module verlinken (Default: wie in der Datei)
    --peer-port   DExtra-Port der Peers (Default 30001)
    --api         Webstatistik (Default 8133, 0 = aus)
    --verbose     Verbindungsaufbau und Verteilung loggen

## Router-Konfiguration

    interface dataN
     name dstarconnector
     port <port>
     protocol tcp
     timeout 30
     permit type 4
     permit type 33

## Zaehler

    /api/status   links, links_up, connects, rx/tx_header, rx/tx_frames, bad
    /api/links    je Link Peer, Host, Modul, verbunden, rx, tx, zuletzt

Verbindungen werden alle 30 s erneuert, wenn keine Bestaetigung kam; ein
Link ohne Verkehr gilt nach 60 s als getrennt und wird neu aufgebaut.

## Build

    make
