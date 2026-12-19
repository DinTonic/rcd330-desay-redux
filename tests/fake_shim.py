#!/usr/bin/env python3
"""The desay-aa shim's side of the Android Auto lease (src/wcp/fixtures/README.md), for the emulator test
(emulator/wcp-test.sh). usage: fake_shim.py UI_SOCK IP [--hold SECS]

Asks `aa-session IP` and prints wcpd's reply. With --hold, a granted lease is kept open, as the shim keeps it for the
whole session, until wcpd sends `end WHY` (printed) or SECS pass; then `aa-ended` and the connection closes, as when
the session ends (the phone's Android Auto stopped)."""
import socket, sys

path, ip = sys.argv[1], sys.argv[2]
hold = float(sys.argv[sys.argv.index("--hold") + 1]) if "--hold" in sys.argv else 0
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.settimeout(5)
s.connect(path)
s.sendall(("aa-session %s\n" % ip).encode())
f = s.makefile("r")
reply = f.readline().strip()
print(reply, flush=True)
if reply.startswith("ok") and hold:
    s.settimeout(hold)
    try:
        line = f.readline().strip()
        if line:
            print(line, flush=True)
    except socket.timeout:
        print("held %g s" % hold, flush=True)
    try:
        s.sendall(b"aa-ended\n")
    except OSError:
        pass
s.close()
sys.exit(0 if reply.startswith("ok") else 1)
