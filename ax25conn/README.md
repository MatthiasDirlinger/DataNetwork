# ax25conn

Kleiner AX.25-Connected-Mode-Testclient (SABM/UA/I-Frames, FCS).
Spricht entweder DRTR Typ 8 direkt am Router (--router) oder rohes AX.25
ueber AXUDP (--axudp host:port).

- Optionen: --src <call[-ssid]> (OE3MUC-10), --dst <call[-ssid]> (OE3XVR),
  --say <text> (mehrfach), --delay <ms>, --wait <sekunden>,
  --wait-text <text>, --quiet
- Build: make
