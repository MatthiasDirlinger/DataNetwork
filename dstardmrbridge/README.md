# dstardmrbridge

Bruecke zwischen D-Star (DRTR Typ 33) und DMR (Typ 32).

## Warum kein PCM-Codec noetig ist

D-Star und DMR tragen denselben Nutzinhalt: 49 Bit je 20-ms-Rahmen, Golay-
geschuetzt zu 72 Bit. Unterschiedlich ist nur die Bitordnung (DVSI34 bei
D-Star, MOTOTR bei DMR) und die Verpackung (9 Byte je Rahmen gegen drei
Codewoerter in 33 Byte). Die Bruecke sortiert daher um, sie dekodiert nicht
nach PCM - derselbe Weg, den MMDVM im Cross-Modus geht. Der Umschlag ist
bitgenau: 49 Bit rein, 49 Bit raus, 0 Abweichungen.

## Abbildung

    Modul A..Z  <->  Talkgroup tg_base .. tg_base+25 (Default 6..31, wie XLX)
    Rufzeichen  <->  DMR-Kennung ueber --dmrid (Zeilen 'RUFZEICHEN KENNUNG')

Der DMR-Pfad braucht zwingend eine Kennung; fehlt sie in der Liste, wird
die Bruecke selbst als Absender eingetragen (--id).

## Rahmen

    D-Star -> DMR : Kopf merken, 3 Sprachrahmen sammeln, je 72 -> 49 -> 72 Bit,
                   als 33-Byte-Nutzlast in ein DMRD setzen (Slot 2, N 0..5)
    DMR -> D-Star : Kopf erzeugen (RPT1/RPT2 eigener Reflektor + Modul,
                   UR CQCQCQ, MY aus der Kennung), 33 Byte in 3 Codewoerter
                   teilen, je 72 -> 49 -> 72 Bit, als 12-Byte-Rahmen senden

## Aufruf

    dstardmrbridge --router 127.0.0.1:4500 --tg-base 6 \
                   --dmrid /programs/dstarsserver/dmrid.txt \
                   --call XLX030 --api 8233

    --router    Router-Endpunkt (TCP Default, --udp erzwingt UDP)
    --tg-base   Talkgroup fuer Modul A (Default 6)
    --dmrid     Liste 'Rufzeichen Kennung' je Zeile
    --id        eigene DMR-Kennung, wenn kein Rufzeichen zugeordnet ist
    --call      eigenes Rufzeichen fuer D-Star-Koepfe (Default XLX030)
    --api       Webstatistik (Default 8233, 0 = aus)
    --verbose   Umsetzung loggen

## Router

    interface dataN
     name dstardmrbridge
     port <port>
     protocol tcp
     timeout 30
     permit type 4
     permit type 32
     permit type 33

Die Bruecke kuendigt beide Seiten an: die Modulbuchstaben als Typ 33 und die
Talkgroups als Typ 32. Damit finden D-Star-Server und DMR-Server den Weg.

## Zaehler

    ds_to_dmr, dmr_to_ds      umgesetzte Rahmen
    ds_header, dmr_header     Kopfrachen je Richtung
    bad                       verworfene Pakete

## Build

    make
