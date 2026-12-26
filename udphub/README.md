# udphub

AX.25/AXUDP-Hub: nimmt rohe AX.25-Frames per UDP an (Vorgabe Port 93, inkl.
2 Byte FCS), lernt User aus dem Quellrufzeichen, leitet an bekannte User und
optional an den datarouter weiter (DRTR Typ 8). Routing ueber Zielruf bzw.
ersten Digipeater ohne H-Bit; Via-Pfade werden hopweise ueber den Router
geleitet (H-Bit setzen, FCS neu, naechstes Ziel).

- UDP-Port: 93 (-p), Web-API: 8008 (--api)
- Optionen: -a Peer-to-Peer, -b <call> Broadcast-Zielruf, -i <static.cfg>,
  -w <hosts-Datei>, -O, -v, -d <ms> Dupe-Fenster, --router <host:port>,
  --udp/--tcp, --no-crc, --reorder <ms>, --trace, --aprs
- --aprs: empfangene AX.25-UI-Frames (PID 0xF0) zusaetzlich als APRS-IS-Zeile
  (DRTR Typ 10, Rundruf) direkt in den Router schicken; macht aprsax25bridge
  auf dem Host entbehrlich (5-s-Dupefilter gegen Echos)
- static.cfg-Format: CALL [Flags] IP:PORT (hostspezifisch, nicht im Repo)
  Flags u.a. p (no-spoof), A (get-all), b (broadcast-in), B (broadcast-out)
- Build: make
