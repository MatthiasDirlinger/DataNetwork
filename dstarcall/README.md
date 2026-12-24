# dstarcall

Testruf fuer D-Star ohne Funkgeraet: bucht sich als DCS-Client am
dstarsserver ein (Port 30051) und sendet einen synthetischen D-Star-
Sprachstrom (Ton oder WAV-Datei) ueber die Kette Server -> Router -> Bruecke.
Damit lassen sich Weiterleitung und Transcoding pruefen.

- Optionen: --host <host>, --port <port> (30051), --call <call>,
  --module <A..Z> (Z), --name <text>, --seconds <n>, --repeat <n>,
  --wav <datei>, --replay <datei>, --lsb/--bitoff
- Build: make (benoetigt third_party/mbevocoder)
