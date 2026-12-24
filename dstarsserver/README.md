# dstarsserver

D-Star-Reflektor fuer den datarouter. Nimmt Clients ueber DExtra und DCS an
und schickt alles als DRTR Typ 33 in den Router; was aus dem Router kommt,
geht an alle Clients des betroffenen Moduls.

## Wire-Formate

    DExtra Kopf    56 Byte  "DSVT", 0x10 bei 4, 0x20 bei 8, Stream bei 12,
                            D-Star-Kopf ab 15
    DExtra Rahmen  27 Byte  "DSVT", 0x20 bei 4 und 8, Stream bei 12,
                            Flags bei 14 (0x40 = letzter), Daten ab 15
    DExtra Alive    9 Byte  Rufzeichen
    DCS           100 Byte  "0001", 39 Byte Kopf ab 4 (ohne CRC), Stream bei 43,
                            Flags bei 45, Daten ab 46, Rest Null

D-Star-Kopf (41 Byte): 3 Flags, RPT2, RPT1, UR, MY (je 8), Suffix (4), CRC (2).
Das Modul steht im achten Zeichen von RPT1.

## DRTR Typ 33

    0      Art: 0 Kopf, 1 Sprachrahmen, 2 letzter Rahmen, 3 Keepalive
    1      Modul (ASCII A..Z)
    2..3   Stream (big endian)
    4..15  12 Byte Nutzlast (9 AMBE + 3 Slowdata)
    16..56 41 Byte D-Star-Kopf, nur bei Art 0

Geroutet wird ueber `dst_id = Modul` (65..90). Wer ein Modul bedient,
kuendigt es an; damit landet ein Rahmen bei allen Teilnehmern des Moduls -
genau das Verhalten eines Reflektors.

## Aufruf

    dstarsserver --router 127.0.0.1:4500 --modules ABC \
                 --dextra 30001 --dcs 30051 --api 8033

    --router      Router-Endpunkt (TCP Default, --udp erzwingt UDP)
    --reflector   eigener Name (Default XLX030)
    --modules     bediente Module (Default A..Z), werden angekuendigt
    --dextra      DExtra-Port (Default 30001, 0 = aus)
    --dcs         DCS-Port (Default 30051, 0 = aus)
    --api         Webstatistik (Default 8033, 0 = aus)
    --verbose     jede Rahmenzeile

## Router-Konfiguration

    interface dataN
     name dstarsserver
     port <port>
     protocol tcp
     timeout 30
     permit type 4
     permit type 33

## Zaehler in /api/status

    clients                          verbundene Clients
    rx_header, rx_frame, rx_last     vom Client hereingekommen
    tx_header, tx_frame, tx_last     an Clients hinausgegangen
    rx_bad, tx_fail                  verworfen bzw. Sendefehler

`/api/clients` listet Rufzeichen, Modul, Protokoll, Adresse und Alter.

Eigene Streams werden 5 Sekunden lang gemerkt, damit der Absender sein
eigenes Echo nicht hoert - dasselbe Verfahren wie im Reflektor.

## Noch nicht drin

    dstarconnector  liest /xlxd/xlxd.interlink und haelt die Verbindungen
                    zu den anderen Reflektoren (Peer-Betrieb)
    DPlus           eigenes Protokoll auf Port 20001

## Build

    make
