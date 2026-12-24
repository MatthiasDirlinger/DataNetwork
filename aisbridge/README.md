# aisbridge

Holt AIS-Ziele aus MQTT (OpenWebRX legt sie als JSON auf ein Topic, Vorgabe
openwebrx/AIS) und schickt sie als fertige APRS-Objekt-Zeilen (DRTR Typ 10)
in den Router - so, wie sie ein Funkgateway einliefern wuerde. Im Feld "raw"
steht der komplette AX.25-Rahmen als Hex; aisbridge setzt eigenen Absender,
Zielruf und Pfad.

- Optionen: --mqtt <host[:port]> (127.0.0.1:1883), --topic <liste>
  (Vorgabe openwebrx/AIS), --user/--pass, --id <client-id>,
  --call <absender> (OE3XVR-10), --dest <tocall> (APDW16),
  --path <pfad> (TCPIP*), --min-interval <sek> (30, 0 = aus),
  --router <host:port>, --api <port> (8119), --test, --verbose
- Build: make
