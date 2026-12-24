# dmrinterlink

IPSC2 server-to-server (INTLNK) peer client. Connects a datarouter to an
IPSC2 server as an interlink peer and bridges DMR voice both ways.

## Why 0x96 and not a login

An IPSC2 server inserts a peer with `ROS = 2` (dashboard label `INTLNK`)
only on its interlink path, and it does so on a plain `0x96` keepalive:

    if (buffer[0] == 0x96) {
        buffer[0] = 0x97;
        sendto(..., buffer, recvlen, ...);          /* echo back */
        Insert_Repeater(id, ..., 0, 2, 0, 2);       /* ROS = 2 -> INTLNK */
    }

A `0x91` (Motorola repeater) login instead creates the entry with `ROS = 0`,
which the dashboard shows as `DR3000`/`M3000`, and `Insert_Repeater` never
updates the type afterwards.  So: **never send 0x91 here**.

The 15 and 24 byte start packets a server returns for an unknown id are all
zero because they come from `Key_generator()` per configured master entry;
zeros simply mean "no entry in the remote table".  They are not needed for
the heartbeat session.

## Protocol

    out  0x96 + id (4 byte big endian) every 4 s
    in   0x97 + id                  heartbeat echo
    in   0x80..0x84                 voice bursts (0x81/0x84 = private call)

Voice burst layout:

    [0]      type        [1..4]  repeater id   [5]     sequence
    [6..8]   source id   [9..11] destination    [12..15] voice id
    [17]     slot flag (0x20 = TS2)             last 33 byte = AMBE payload

## Router side

Every burst is converted to a 55 byte DMRD frame and sent as DRTR type 32.
`--tg` subscribes talkgroups: they are announced as local destinations with
type 4 so the router delivers that traffic to this interface.

The transmit direction converts DMRD back to a 66 byte IPSC burst.  The IPSC
voice header carries fields that cannot be synthesised reliably (datatype at
byte 30, call flags at 16/17), so the header of the first received burst is
kept as a template and only the variable fields are patched.  Transmit is
therefore inactive until one burst has been received.

## Usage

    dmrinterlink --master 89.185.97.38:50020 --id 106797 \
                 --router 127.0.0.1:4792 --udp --tg 232,262,2323

    --master      IPSC2 interlink endpoint (UDP, usually 50020)
    --id          interlink id; must exist in the remote key file
    --router      datarouter data endpoint
    --udp         router transport is UDP (default TCP)
    --local-port  bind the master socket to a fixed port
    --tg          talkgroups to subscribe, comma separated
    --verbose     per frame logging

Router config needs the matching interface:

    interface data6
     name dmrinterlink
     port 4792
     protocol udp
     timeout 30
     permit type 1
     permit type 32

## Build

    gcc -O2 -Wall -Wextra -o dmrinterlink dmrinterlink.c

No external libraries.

## How MMDVM measures loss (and what we count)

MMDVM does not look at byte 4 of the DMRD frame.  Byte 4 is the sequence of
the network packet; MMDVM-Host only uses it as setSeqNo().  Loss is judged by
the frame number N inside the DMR superframe:

    byte 15   0x80 slot 2, 0x40 user-user, 0x20 data sync,
              0x10 voice sync, 0x0F = N (0..5)

    dataSync  -> N = 0
    voiceSync -> N = 0     (first frame of a superframe)
    otherwise -> N = byte15 & 0x0F, expected (last + 1) % 6

A jump means missing bursts, a repeat means a duplicate burst.

Our counters use exactly that rule, per stream and per timeslot:

    tx_frames / tx_gaps / tx_dups   router -> IPSC2, N based
    rx_frames                       IPSC2 -> router, count only

In the direction IPSC2 -> router there is no usable counter at all: byte 5 is
constant 0 and byte 1..4 is the repeater id.  An early attempt to check those
bytes reported 166 duplicates out of 168 frames - the signature of a field
that never moves.  Loss in that direction has to be read from the counters of
the neighbouring hops.

## Sprachdaten: 20 Byte bei Offset 33, nicht die letzten 33

Der IPSC-Sprachrahmen traegt seinen Nutzteil an fester Stelle:

    0        80..84        Typ (80/82/83 Gruppenruf, 81/84 Einzelruf)
    1..4     Interlink-ID
    5        01
    6..8     Quelle (24 Bit)
    9..11    Ziel   (24 Bit)
    12..15   Sprachstrom
    17       Slot (0x20 = TS2)
    18       0x80
    19       0x5d Sprachrahmen, 0xdd Kopf-Rahmen (Signalisierung)
    21       laufende Nummer
    22..25   Zeitstempel, +480 je Rahmen (Einheit 125 us)
    31       Laenge des Nutzteils (20)
    33..52   Nutzteil: drei AMBE+2-Rahmen zu 49 Bit
    53..     Abschlussblock, enthaelt Ziel und Quelle noch einmal

Fuer DMR muss der Nutzteil umkodiert werden: 49 Bit je Rahmen werden
Golay-geschuetzt auf 72 Bit gebracht und als drei Codewoerter in die
33 Byte der DMR-Nutzlast gelegt (Codewort 1 an Bit 0, Codewort 2 geteilt
um die 48 Bit eingebettete Signalisierung, Codewort 3 an Bit 192).

    src/ambe.c        Golay-Codierung 49 <-> 72 Bit
    src/ipscvoice.c   Aufteilung auf die 33 Byte DMR-Nutzlast

Ein einfaches Kopieren der letzten 33 Byte ergibt gueltige Rahmen mit
Muell im Vocoder - hoerbar als Knacken ohne Sprachdekodierung.

Der Kopf-Rahmen (Byte 19 = 0xdd) wird derzeit nicht umgesetzt: er traegt
die Signalisierung in einem anderen Aufbau. Er wird gezaehlt
(not_voice) und verworfen, damit keine Stoerung als Sprache rausgeht.

## Kopf-Rahmen beim Senden

Am Rufanfang wird ein Kopf-Rahmen (Byte 19 = 0xdd) vorangestellt. Er wird
wie der Sprachrahmen aus einer gelernten Vorlage gebaut, nur bleibt sein
Nutzteil unveraendert (dort steht die Signalisierung). Quelle, Ziel,
Stream und Slot werden ersetzt, ebenso die Kennungen im Abschlussblock.
Sequenz und Zeitstempel zaehlen nur bei Sprachrahmen hoch, damit Kopf und
erster Sprachrahmen denselben Zeitpunkt tragen.

Beide Vorlagen werden beim ersten eingehenden Rahmen mitgeschnitten und in
/var/tmp/dmrinterlink.hdr abgelegt.
