#!/usr/bin/env python3
"""Connect to Xvnc's websocket as a viewer and report whether TEXT arrives.

Usage: rfbwatch.py PORT TEXT SECONDS

Opens ws://127.0.0.1:PORT/websockify, does the RFB handshake with security
type None, then reads everything the server sends for SECONDS. Prints
"seen" if TEXT appears in the stream (as it does in a clipboard message),
"not seen" otherwise. Exits 2 if the handshake fails.

Standard library only, so it runs in a bare build or session container.
"""
import base64
import os
import socket
import sys
import time


def recv_exact(sock, n):
    buf = b""
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise EOFError("connection closed")
        buf += chunk
    return buf


class WS:
    def __init__(self, port):
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=10)
        key = base64.b64encode(os.urandom(16)).decode()
        req = (
            "GET /websockify HTTP/1.1\r\n"
            f"Host: 127.0.0.1:{port}\r\n"
            f"Origin: http://127.0.0.1:{port}\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            f"Sec-WebSocket-Key: {key}\r\n"
            "Sec-WebSocket-Version: 13\r\n"
            "Sec-WebSocket-Protocol: binary\r\n"
            "\r\n"
        )
        self.sock.sendall(req.encode())
        resp = b""
        while b"\r\n\r\n" not in resp:
            chunk = self.sock.recv(4096)
            if not chunk:
                raise EOFError("closed during websocket handshake")
            resp += chunk
        head, self.pending = resp.split(b"\r\n\r\n", 1)
        if b" 101 " not in head.split(b"\r\n")[0]:
            raise RuntimeError("websocket refused: " + head.split(b"\r\n")[0].decode())
        self.data = b""

    def _raw(self, n):
        out = self.pending[:n]
        self.pending = self.pending[n:]
        if len(out) < n:
            out += recv_exact(self.sock, n - len(out))
        return out

    def frame(self):
        b0, b1 = self._raw(2)
        n = b1 & 0x7F
        if n == 126:
            n = int.from_bytes(self._raw(2), "big")
        elif n == 127:
            n = int.from_bytes(self._raw(8), "big")
        mask = self._raw(4) if b1 & 0x80 else None
        payload = self._raw(n)
        if mask:
            payload = bytes(c ^ mask[i % 4] for i, c in enumerate(payload))
        return b0 & 0x0F, payload

    def read(self, n):
        while len(self.data) < n:
            op, payload = self.frame()
            if op == 8:
                raise EOFError("websocket closed")
            if op in (0, 1, 2):
                self.data += payload
        out, self.data = self.data[:n], self.data[n:]
        return out

    def send(self, payload):
        mask = os.urandom(4)
        n = len(payload)
        head = bytes([0x82])
        if n < 126:
            head += bytes([0x80 | n])
        else:
            head += bytes([0x80 | 126]) + n.to_bytes(2, "big")
        body = bytes(c ^ mask[i % 4] for i, c in enumerate(payload))
        self.sock.sendall(head + mask + body)


def main():
    port, text, seconds = int(sys.argv[1]), sys.argv[2].encode(), float(sys.argv[3])
    try:
        ws = WS(port)
        version = ws.read(12)
        ws.send(version)
        ntypes = ws.read(1)[0]
        types = ws.read(ntypes)
        if 1 not in types:
            raise RuntimeError(f"security type None not offered: {list(types)}")
        ws.send(b"\x01")
        if int.from_bytes(ws.read(4), "big") != 0:
            raise RuntimeError("security result: failed")
        ws.send(b"\x01")  # ClientInit, shared
        head = ws.read(24)
        ws.read(int.from_bytes(head[20:24], "big"))  # desktop name
    except Exception as e:  # noqa: BLE001 - any handshake failure is fatal
        print(f"handshake failed: {e}", file=sys.stderr)
        sys.exit(2)

    print("connected", flush=True)
    # Server frames are unmasked, so a clipboard message's text appears as is
    # in the raw stream.
    seen = ws.pending + ws.data
    end = time.time() + seconds
    ws.sock.settimeout(0.5)
    while time.time() < end and text not in seen:
        try:
            chunk = ws.sock.recv(65536)
        except socket.timeout:
            continue
        if not chunk:
            break
        seen += chunk
    print("seen" if text in seen else "not seen")


if __name__ == "__main__":
    main()
