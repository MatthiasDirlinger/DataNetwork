# aprsbridge

Regelbasierte APRS-IS-zu-APRS-IS-Bridge (zwei Server-Verbindungen, Client-
Login). Regeln stehen in einer Config-Datei:

    if <Bedingung> [then <Aktion>] [; accept|reject]   (mehrere erlaubt)
    ...
    reject | accept

Bedingungen: src/dst/path (Komma = ODER, * = Platzhalter), symbol=/O,
ptype (z.B. ";" fuer APRS-Objekte), posvalid, has="...".
Aktionen: replace mit {src}{dst}{path}{obj}, setsrc, setdst, addpath, delpath.
Max. 4 src-Muster.

- Optionen: --config <file>, --srchost/--srcport/--srclogin/--srcpasscode,
  --dsthost/--dstport/--dstlogin/--dstpasscode, --vers, --filter,
  --test (stdin -> stdout), --verbose
- Build: make
