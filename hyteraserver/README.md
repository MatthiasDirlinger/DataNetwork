# hyteraserver

Hytera IP Site Connect (IPSC) - Stand und Protokollnotizen.

## Was heute funktioniert

* Lauscht auf den drei IPSC-Ports (Default 50000/50001/50002).
* Erkennt die **TELLUS-Registrierung** eines Repeaters und merkt sich die von
  ihm angekuendigten Dienstports.
* Gibt im --verbose-Modus jeden Datagramm-Hexdump aus (Aufzeichnung).

Noch **nicht** implementiert: Sprachbruecke nach DRTR Typ 32. Dafuer fehlt ein
Repeater zum Gegenpruefen - die Frame-Layouts unten stammen aus dem
IPSC-Protokoll abgeleitet und ungetestet.

## TELLUS-Registrierung

Der Repeater schickt ein 224-Byte-Datagramm, in dem die Dienstports
angekuendigt werden:

    [8]     0x02        Kennung Registrierung
    [9]     0x02
    [18..19] SRV-Port   (Typ 0x10)  big endian
    [20..21] AUDIO-Port (Typ 0x12)  big endian
    [22..23] RDAC-Port  (Typ 0x11)  big endian

Die Ports sind **nicht fest** - der Repeater waehlt sie, der Server muss sie
sich pro Gegenstelle merken und dorthin zurueckschicken.

Danach kommen Datagramme mit [8] = 0x10 / 0x11 / 0x12 und [9] = 0x08, deren
Laenge in [16..17] (little endian) steht. Der Referenzserver reicht diese
ueber lokale Sockets 62005/62007/62006 weiter - also eine Weiterleitung
zwischen Repeater-Ports und Server-Ports.

## Sprachrahmen (ungetestet)

**Nativ, 72 Byte**

    [26..59]  AMBE (34 Byte)
    [64..66]  Ziel-ID   (umgekehrte Byte-Reihenfolge)
    [68..70]  Source-ID (umgekehrte Byte-Reihenfolge)

**HMTP-Variante (HM785), 76 Byte**

    [0..3]   HMTP
    [4..7]   0xBE 0xBE 0xBE 0xBE
    [8..9]   LFD#
    [12]     PacketType: (Typ & 0x0f) | 0xA0
    [14..17] 05 01 01 00
    [20..25] 01 00 01 00 01 00
    [28..30] Source-ID
    [32..34] Ziel-ID
    [38..71] AMBE (34 Byte)

Die Umrechnung nach DMRD (Typ 32) braucht 33 Byte Nutzlast; der Hytera-Rahmen
liefert 34. Welches Byte entfaellt, laesst sich nur mit echtem Mitschnitt
feststellen.

## Naechste Schritte

1. Repeater auf diesen Server zeigen, Registrierung und RDAC-Verkehr
   mitschneiden (--verbose).
2. Aus dem Mitschnitt das RDAC-Verfahren ableiten, damit der Repeater
   dauerhaft verbunden bleibt.
3. Sprachrahmen -> DMRD -> DRTR Typ 32 (und zurueck) implementieren.
4. Web-API ergaenzen, sobald das Protokoll steht.

## Aufruf

    ./hyteraserver --peer-port 50000 --rdac-port 50001 --media-port 50002 --tg TS1_1=262 --verbose
