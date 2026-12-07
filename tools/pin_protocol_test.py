#!/usr/bin/env python3
"""AirPlay PIN pairing check without an Apple device.

Starts vkr_airplay with VKR_PIN set, reads its RAOP port from the log, and
speaks the pair-pin protocol to it the way an Apple sender does:

  POST /pair-pin-start                     -> the receiver shows a PIN
  POST /pair-setup-pin {method, user}      -> SRP salt + B
  POST /pair-setup-pin {pk: A, proof: M1}  -> 200 + server proof (right PIN)
                                              470 (wrong PIN)

It covers the right PIN (a real SRP-6a client, Apple's variant: SHA-1, the
RFC 5054 2048-bit group, 40-byte session key), a wrong PIN twice on one
connection, and malformed requests (no plist, an oversized proof, short or
orphan step-3 fields). After every case it checks that the receiver process is
still alive and still answers GET /info on a new connection.

The receiver needs a renderer service to attach to: pass --renderer to start
`vkrenderer --serve <pipe> --headless -1` for the run, or start one yourself
with the same pipe name (<name>pipe).

Usage: python pin_protocol_test.py --exe build/Release/vkr_airplay.exe
           [--renderer path/to/vkrenderer.exe] [--pin 1234]
Exit status: number of failed checks (0 = all passed).
"""
import argparse
import hashlib
import os
import plistlib
import re
import secrets
import socket
import subprocess
import sys
import threading
import time

N = int(
    "AC6BDB41324A9A9BF166DE5E1389582FAF72B6651987EE07FC3192943DB56050A37329CBB4"
    "A099ED8193E0757767A13DD52312AB4B03310DCD7F48A9DA04FD50E8083969EDB767B0CF60"
    "95179A163AB3661A05FBD5FAAAE82918A9962F0B93B855F97993EC975EEAA80D740ADBF4FF"
    "747359D041D5C33EA71D281E446B14773BCA97B43A23FB801676BD207A436C6481F1D2B907"
    "8717461A5B9D32E688F87748544523B524B0D57D5EA77A2775D2ECFA032CFBDBF52FB37861"
    "60279004E57AE6AF874E7303CE53299CCC041C7BC308D82A5698F3A8D0C38271AE35F8E9DB"
    "FBB694B5C803D89F7AE435DE236D525F54759B65E372FCD68EF20FA7111F9E4AFF73", 16)
G = 2
NLEN = (N.bit_length() + 7) // 8


def b(n):  # BN_bn2bin: minimal big-endian bytes
    return n.to_bytes(max(1, (n.bit_length() + 7) // 8), "big")


def pad(n):
    return n.to_bytes(NLEN, "big")


def sha1(*parts):
    h = hashlib.sha1()
    for p in parts:
        h.update(p)
    return h.digest()


def srp_client_proof(user, pin, salt, B):
    """Apple-variant SRP-6a client: returns (A bytes, M1 bytes)."""
    k = int.from_bytes(sha1(pad(N), pad(G)), "big")
    a = int.from_bytes(secrets.token_bytes(32), "big")
    A = pow(G, a, N)
    u = int.from_bytes(sha1(pad(A), pad(B)), "big")
    s = int.from_bytes(salt, "big")
    x = int.from_bytes(sha1(b(s), sha1(user.encode() + b":" + pin.encode())), "big")
    S = pow((B - k * pow(G, x, N)) % N, a + u * x, N)
    K = sha1(b(S), b"\0\0\0\0") + sha1(b(S), b"\0\0\0\1")
    hxor = bytes(p ^ q for p, q in zip(sha1(b(N)), sha1(b(G))))
    M1 = sha1(hxor, sha1(user.encode()), b(s), b(A), b(B), K)
    return b(A), M1


class Conn:
    def __init__(self, port):
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=5)
        self.cseq = 0

    def request(self, method, url, body=b"", ctype=None):
        self.cseq += 1
        head = f"{method} {url} RTSP/1.0\r\nCSeq: {self.cseq}\r\nUser-Agent: AirPlay/550.10\r\n"
        if ctype:
            head += f"Content-Type: {ctype}\r\n"
        head += f"Content-Length: {len(body)}\r\n\r\n"
        self.sock.sendall(head.encode() + body)
        data = b""
        while b"\r\n\r\n" not in data:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise ConnectionError("closed before a response")
            data += chunk
        header, rest = data.split(b"\r\n\r\n", 1)
        status = int(header.split(b" ", 2)[1])
        m = re.search(rb"Content-Length:\s*(\d+)", header, re.I)
        length = int(m.group(1)) if m else 0
        while len(rest) < length:
            chunk = self.sock.recv(65536)
            if not chunk:
                break
            rest += chunk
        return status, rest[:length]

    def plist(self, url, obj):
        return self.request("POST", url, plistlib.dumps(obj, fmt=plistlib.FMT_BINARY),
                            "application/x-apple-binary-plist")

    def close(self):
        self.sock.close()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--exe", required=True)
    ap.add_argument("--pin", default="1234")
    ap.add_argument("--name", default="pintest")
    ap.add_argument("--renderer", help="vkrenderer.exe to start as the service for this run")
    args = ap.parse_args()

    renderer = None
    if args.renderer:
        renderer = subprocess.Popen([args.renderer, "--serve", args.name + "pipe", "--headless", "-1",
                                     "--control-port", "0"],
                                    cwd=os.path.dirname(os.path.abspath(args.renderer)),
                                    stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        time.sleep(3)
        if renderer.poll() is not None:
            print(f"FAIL renderer exited ({renderer.returncode})")
            return 1

    env = dict(os.environ, VKR_PIN=args.pin)
    proc = subprocess.Popen([args.exe, args.name + "pipe", args.name], env=env,
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                            errors="replace")
    log, port = [], [None]

    def reader():
        for line in proc.stdout:
            log.append(line.rstrip())
            m = re.search(r"on port (\d+)", line)
            if m:
                port[0] = int(m.group(1))
    threading.Thread(target=reader, daemon=True).start()
    for _ in range(200):
        if port[0] or proc.poll() is not None:
            break
        time.sleep(0.05)
    if not port[0]:
        print("FAIL receiver did not report a port")
        print("\n".join(log[-20:]))
        proc.kill()
        if renderer:
            renderer.kill()
        return 1
    print(f"receiver pid {proc.pid}, RAOP port {port[0]}, VKR_PIN={args.pin}")

    failed = 0

    def check(ok, what):
        nonlocal failed
        print(f"{'PASS' if ok else 'FAIL'} {what}")
        if not ok:
            failed += 1

    def alive(after):
        time.sleep(0.3)
        ok = proc.poll() is None
        if ok:
            try:
                c = Conn(port[0])
                st, _ = c.request("GET", "/info")
                c.close()
                ok = st == 200
            except OSError:
                ok = False
        check(ok, f"receiver alive and answering GET /info after {after}")
        return ok

    def case(name, fn):
        try:
            fn()
        except (OSError, ConnectionError, ValueError) as e:
            check(False, f"{name}: {type(e).__name__}: {e}")
        return alive(name)

    def pin_start_shows_pin():
        c = Conn(port[0])
        n = len(log)
        st, _ = c.request("POST", "/pair-pin-start")
        c.close()
        check(st == 200, f"pair-pin-start -> {st}")
        time.sleep(0.3)
        shown = [l for l in log[n:] if "PIN required - showing" in l]
        check(bool(shown) and f"showing {args.pin} " in shown[-1] + " ",
              f"receiver shows the fixed PIN {args.pin} ({shown[-1] if shown else 'nothing'})")

    def pair(pin, user="AA:BB:CC:DD:EE:FF", conn=None):
        c = conn or Conn(port[0])
        st, body = c.plist("/pair-setup-pin", {"method": "pin", "user": user})
        if st != 200:
            return st, c
        res = plistlib.loads(body)
        A, M1 = srp_client_proof(user, pin, res["salt"], int.from_bytes(res["pk"], "big"))
        st, body = c.plist("/pair-setup-pin", {"pk": A, "proof": M1})
        return st, c

    def right_pin():
        c = Conn(port[0])
        c.request("POST", "/pair-pin-start")
        st, c = pair(args.pin, conn=c)
        c.close()
        check(st == 200, f"right PIN: step 2 -> {st} (200 = SRP proof accepted)")

    def wrong_pin_twice():
        c = Conn(port[0])
        c.request("POST", "/pair-pin-start")
        wrong = f"{(int(args.pin) + 1) % 10000:04d}"
        st, c = pair(wrong, conn=c)
        check(st == 470, f"wrong PIN: step 2 -> {st} (470 expected)")
        # Retry the proof on the same connection: the failed attempt freed the
        # SRP state, so this used to dereference NULL.
        A, M1 = srp_client_proof("AA:BB:CC:DD:EE:FF", wrong, b"\x01" * 16, 5)
        st, _ = c.plist("/pair-setup-pin", {"pk": A, "proof": M1})
        check(st == 470, f"wrong PIN again on the same connection -> {st} (470 expected)")
        c.close()

    def no_plist():
        c = Conn(port[0])
        st, _ = c.request("POST", "/pair-setup-pin", b"hello", "text/plain")
        c.close()
        check(st == 470, f"non-plist body -> {st} (470 expected)")

    def long_proof():
        c = Conn(port[0])
        c.plist("/pair-setup-pin", {"method": "pin", "user": "AA:BB:CC:DD:EE:FF"})
        st, _ = c.plist("/pair-setup-pin", {"pk": b"\x02" * 256, "proof": b"\x41" * 4096})
        c.close()
        check(st == 470, f"4096-byte proof -> {st} (470 expected; overflowed a 64-byte stack buffer)")

    def short_step3():
        c = Conn(port[0])
        st, _ = c.plist("/pair-setup-pin", {"epk": b"\x01" * 5, "authTag": b"\x02" * 3})
        c.close()
        check(st == 470, f"short epk/authTag -> {st} (470 expected; over-read before)")

    def orphan_step3():
        c = Conn(port[0])
        st, _ = c.plist("/pair-setup-pin", {"epk": b"\x01" * 32, "authTag": b"\x02" * 16})
        c.close()
        check(st == 470, f"step 3 with no SRP state -> {st} (470 expected; NULL dereference before)")

    for name, fn in [("pair-pin-start", pin_start_shows_pin), ("right PIN", right_pin),
                     ("wrong PIN twice", wrong_pin_twice), ("non-plist body", no_plist),
                     ("oversized proof", long_proof), ("short step 3", short_step3),
                     ("orphan step 3", orphan_step3)]:
        print(f"--- {name}")
        if not case(name, fn):
            print("receiver is down; remaining cases skipped")
            print("\n".join("  log: " + l for l in log[-8:]))
            failed += 1
            break

    proc.kill()
    if renderer:
        renderer.kill()
    print(f"{failed} failed")
    return failed


if __name__ == "__main__":
    sys.exit(main())
