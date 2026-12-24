# dmropenbridge

OpenBridge-Peer (BrandMeister) fuer den datarouter. Verbindet den Router mit
einem OpenBridge-Master und uebersetzt zwischen dessen Paketen und DRTR Typ 32.

## Paketformat (73 Byte, UDP, Standardport 62035)

    0..3    "DMRD"
    4       Sequenz
    5..7    Quelle  (24 Bit)
    8..10   Ziel    (24 Bit, Talkgroup)
    11..14  Peer-Kennung (32 Bit)
    15      Flags: 0x80 Slot 2, 0x40 Einzelruf
    16..19  Stream
    20..52  Nutzdaten (33 Byte, DMR-Standard)
    53..72  HMAC-SHA1 des Schluessels ueber Byte 0..52

Die Signatur ist Pflicht: ohne passenden Schluessel verwirft der Master die
Pakete. Eingehende Pakete werden geprueft und bei Abweichung verworfen
(Zaehler `rx_hmac_fail`).

## Aufruf

    dmropenbridge --master <host:port> --id <peer-id> --key <schluessel> \
                  --router 127.0.0.1:4500 --tg 232,2323 --api 8033

    --master      OpenBridge-Master (Port default 62035)
    --id          Peer-Kennung, steht in jedem Paket
    --key         Schluessel fuer HMAC-SHA1
    --router      Router-Endpunkt (TCP ist Default, --udp erzwingt UDP)
    --local-port  festen lokalen Port binden (fuer NAT/Firewall)
    --tg          Talkgroups, die dem Router angekuendigt werden
    --api         Webstatistik und /api/status (Default 8033, 0 = aus)
    --verbose     Logging pro Rahmen

## Router-Konfiguration

    interface dataN
     name dmropenbridge
     port <port>
     protocol tcp
     timeout 30
     permit type 4
     permit type 32

## Zaehler in /api/status

    rx_frames, tx_frames      Rahmen je Richtung
    rx_bad, rx_hmac_fail      verworfene Pakete (Format, Signatur)
    tx_fail                   Sendefehler
    calls[]                   src, dst, frames, expected, loss, span, age

`loss` ist wie bei dmrinterlink eine Schaetzung aus der Laufzeit des Rufes
(60 ms je Sprachrahmen), keine Zaehlung pro Rahmen.

## Build

    make

Keine externen Bibliotheken; SHA-1 und HMAC-SHA1 liegen in `src/sha1.c`.

## Testen ohne Gegenstelle: obpstub

`obpstub` ist ein kleiner OpenBridge-Master zum Pruefen. Er nimmt Pakete an,
prueft die Signatur und wirft jeden Sprachrahmen als Echo zum Absender
zurueck. Damit laesst sich die ganze Kette ohne fremden Server testen:

    # auf einem beliebigen Rechner im Netz
    ./obpstub --port 62035 --key testkey --verbose

    # auf dem Router-Rechner
    ./dmropenbridge --master <ip-des-stub>:62035 --id 2323045 --key testkey
                    --router 127.0.0.1:4500 --tg 232 --api 8033

Danach auf TG 232 sprechen: der Stub spiegelt die Rahmen zurueck, der Router
stellt sie an den Hotspot zu, man hoert sich selbst.

    --port      UDP-Port (Default 62035)
    --key       Schluessel fuer die Signaturpruefung (leer = keine Pruefung)
    --no-echo   nur zuhoeren, nichts zurueckschicken
    --verbose   jede Frame-Zeile mit Quelle, Ziel, Slot, Stream

Der Stub ist ein Pruefwerkzeug, kein Master: er kennt keine Talkgroups und
spiegelt blind.
