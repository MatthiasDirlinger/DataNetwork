#!/usr/bin/env python3
"""Smoke-Test fuer winlinkgw ohne Funk: Fake-XARA (VARA-Host-API) + Echo-Server
als winlinkserver-Ersatz. Prueft Kommandos, Datenfluss in beide Richtungen,
Link-Abbau von beiden Seiten und Wiederverwendung.

Aufruf: python3 tests/smoke_test.py <pfad/zu/winlinkgw>
"""

import os
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time

CALL = "OE3XVR"


def free_port_pair():
    for _ in range(500):
        s = socket.socket()
        s.bind(("127.0.0.1", 0))
        port = s.getsockname()[1]
        s.close()
        if port >= 60000:
            continue
        s2 = socket.socket()
        try:
            s2.bind(("127.0.0.1", port + 1))
        except OSError:
            s2.close()
            continue
        s2.close()
        return port
    raise RuntimeError("kein freies Portpaar gefunden")


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


class FakeXara:
    def __init__(self, base_port):
        self.lock = threading.Lock()
        self.commands = []
        self.cmd_conn = None
        self.data_conn = None
        self.cmd_srv = self._listen(base_port)
        self.data_srv = self._listen(base_port + 1)
        self.running = True
        threading.Thread(target=self._accept_cmd, daemon=True).start()
        threading.Thread(target=self._accept_data, daemon=True).start()

    @staticmethod
    def _listen(port):
        s = socket.socket()
        s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        s.bind(("127.0.0.1", port))
        s.listen(4)
        return s

    def _accept_cmd(self):
        while self.running:
            try:
                c, _ = self.cmd_srv.accept()
            except OSError:
                return
            self.cmd_conn = c
            threading.Thread(target=self._read_cmd, args=(c,), daemon=True).start()

    def _read_cmd(self, c):
        buf = b""
        while self.running:
            try:
                d = c.recv(1024)
            except OSError:
                return
            if not d:
                return
            buf += d
            while b"\r" in buf or b"\n" in buf:
                parts = []
                for sep in (b"\r", b"\n"):
                    if sep in buf:
                        parts.append(buf.index(sep))
                i = min(parts)
                line = buf[:i].decode(errors="replace").strip()
                buf = buf[i + 1:]
                if line:
                    with self.lock:
                        self.commands.append(line)
                    c.sendall(b"OK\r")

    def _accept_data(self):
        while self.running:
            try:
                c, _ = self.data_srv.accept()
            except OSError:
                return
            self.data_conn = c

    def send(self, line):
        self.cmd_conn.sendall((line + "\r").encode())

    def air_send(self, data):
        self.data_conn.sendall(data)

    def air_recv(self, timeout=3.0):
        self.data_conn.settimeout(timeout)
        return self.data_conn.recv(4096)

    def count(self, line):
        with self.lock:
            return sum(1 for c in self.commands if c == line)

    def wait_command(self, line, count_at_least=1, timeout=5.0):
        end = time.time() + timeout
        while time.time() < end:
            if self.count(line) >= count_at_least:
                return True
            time.sleep(0.05)
        return False

    def close(self):
        self.running = False
        for s in (self.cmd_srv, self.data_srv, self.cmd_conn, self.data_conn):
            try:
                if s:
                    s.close()
            except OSError:
                pass


class EchoServer:
    """winlinkserver-Ersatz: nimmt Verbindungen an und echot alle Bytes."""

    def __init__(self, port):
        self.lock = threading.Lock()
        self.conns = []
        self.received = []
        self.logins = []
        self.srv = FakeXara._listen(port)
        self.running = True
        threading.Thread(target=self._accept, daemon=True).start()

    def _accept(self):
        while self.running:
            try:
                c, _ = self.srv.accept()
            except OSError:
                return
            with self.lock:
                self.conns.append(c)
            threading.Thread(target=self._serve, args=(c,), daemon=True).start()

    @staticmethod
    def _readline(c):
        buf = b""
        while b"\r" not in buf and b"\n" not in buf:
            d = c.recv(64)
            if not d:
                raise OSError("eof")
            buf += d
        return buf.split(b"\r")[0].split(b"\n")[0].decode(errors="replace").strip()

    def _serve(self, c):
        """Erst winlinkserver-Login (Callsign/Password), dann Echo."""
        try:
            c.settimeout(5)
            c.sendall(b"Callsign :\r")
            call = self._readline(c)
            c.sendall(b"Password :\r")
            pw = self._readline(c)
            with self.lock:
                self.logins.append((call, pw))
            c.sendall(b"[WL2K-1.0-B2FWIHJM$]\r; OE1KBC (JN78AA)>\r")
            c.settimeout(None)
        except OSError:
            return
        self._echo(c)

    def _echo(self, c):
        while self.running:
            try:
                d = c.recv(4096)
            except OSError:
                return
            if not d:
                return
            with self.lock:
                self.received.append(d)
            try:
                c.sendall(d)
            except OSError:
                return

    def wait_conn(self, n, timeout=5.0):
        end = time.time() + timeout
        while time.time() < end:
            with self.lock:
                if len(self.conns) >= n:
                    return self.conns[n - 1]
            time.sleep(0.05)
        return None

    def wait_received(self, needle, timeout=3.0):
        end = time.time() + timeout
        while time.time() < end:
            with self.lock:
                if needle in b"".join(self.received):
                    return True
            time.sleep(0.05)
        return False

    def close_current(self):
        with self.lock:
            c = self.conns[-1]
        try:
            c.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        c.close()

    def close(self):
        self.running = False
        try:
            self.srv.close()
        except OSError:
            pass
        with self.lock:
            for c in self.conns:
                try:
                    c.close()
                except OSError:
                    pass


def wait_file_line(path, needle, timeout=5.0):
    end = time.time() + timeout
    while time.time() < end:
        try:
            with open(path, "rb") as f:
                if needle.encode() in f.read():
                    return True
        except OSError:
            pass
        time.sleep(0.05)
    return False


def main():
    if len(sys.argv) != 2:
        print("usage: smoke_test.py <winlinkgw>", file=sys.stderr)
        return 2
    binary = os.path.abspath(sys.argv[1])

    base = free_port_pair()
    wl_port = free_port()
    xara = FakeXara(base)
    echo = EchoServer(wl_port)

    tmp = tempfile.mkdtemp(prefix="winlinkgw-test-")
    conf = os.path.join(tmp, "winlinkgw.conf")
    log = os.path.join(tmp, "winlinkgw.log")
    with open(conf, "w") as f:
        f.write(f"""
[station]
callsign = {CALL}
bandwidth = 2300

[xara]
host = 127.0.0.1
command_port = {base}

[winlink]
host = 127.0.0.1
port = {wl_port}

[session]
connect_timeout = 2
idle_timeout = 30
max_duration = 60

[log]
level = debug
""")

    logf = open(log, "wb")
    proc = subprocess.Popen([binary, "-c", conf], stdout=logf, stderr=logf)
    ok = True

    def check(cond, msg):
        nonlocal ok
        if cond:
            print(f"ok   {msg}")
        else:
            print(f"FAIL {msg}")
            ok = False

    try:
        check(xara.wait_command("MYCALL " + CALL), "MYCALL gesendet")
        check(xara.wait_command("BW2300"), "BW2300 gesendet")
        check(xara.wait_command("WINLINK SESSION"), "WINLINK SESSION gesendet")
        check(xara.wait_command("LISTEN ON"), "LISTEN ON gesendet")
        end = time.time() + 3
        while time.time() < end and xara.data_conn is None:
            time.sleep(0.05)
        check(xara.data_conn is not None, "Data-Port verbunden")

        # Session 1: eingehender Ruf, Daten in beide Richtungen
        xara.send("CONNECTED N0CALL " + CALL + " 2300")
        c1 = echo.wait_conn(1)
        check(c1 is not None, "Verbindung zu winlinkserver aufgebaut")
        greet = xara.air_recv()
        check(b"B2FWIHJM" in greet, f"winlinkserver-Login automatisch beantwortet, Greeting kam an ({greet!r})")
        check(echo.logins[:1] == [("N0CALL", "CMSTelnet")], f"Login-Daten korrekt ({echo.logins[:1]})")
        xara.air_send(b"hello air 1")
        check(echo.wait_received(b"hello air 1"), "Daten Luft->winlink angekommen")
        back = xara.air_recv()
        check(back == b"hello air 1", f"Daten winlink->Luft zurueck ({back!r})")

        # Gegenstelle trennt
        xara.send("DISCONNECTED")
        c1.settimeout(3)
        try:
            eof = c1.recv(16) == b""
        except OSError:
            eof = True
        check(eof, "winlinkserver-Verbindung nach DISCONNECTED geschlossen")
        check(xara.wait_command("LISTEN ON", 2), "LISTEN ON nach Session 1 erneut gesendet")

        # Session 2: winlinkserver schliesst zuerst -> DISCONNECT
        xara.send("CONNECTED N0CALL " + CALL + " 2300")
        c2 = echo.wait_conn(2)
        check(c2 is not None, "zweite Verbindung zu winlinkserver aufgebaut")
        greet2 = xara.air_recv()
        check(b"B2FWIHJM" in greet2, "zweites Greeting kam an")
        # kurzer Datenfluss
        xara.air_send(b"second")
        check(echo.wait_received(b"second"), "zweite Session: Daten angekommen")
        back = xara.air_recv()
        check(back == b"second", "zweite Session: Echo zurueck")
        time.sleep(0.1)
        echo.close_current()
        check(xara.wait_command("DISCONNECT", 1), "DISCONNECT nach winlinkserver-Ende gesendet")
        xara.send("DISCONNECTED")
        check(xara.wait_command("LISTEN ON", 3), "LISTEN ON nach Session 2 erneut gesendet")

        # Beenden per SIGTERM
        proc.send_signal(signal.SIGTERM)
        try:
            rc = proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
            rc = -9
        check(rc == 0, f"winlinkgw sauber beendet (rc={rc})")
    finally:
        try:
            proc.kill()
        except OSError:
            pass
        logf.close()
        xara.close()
        echo.close()

    if not ok:
        print("\n--- winlinkgw.log ---")
        with open(log, "rb") as f:
            sys.stdout.buffer.write(f.read())
        return 1
    print("\nAlle Tests ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
