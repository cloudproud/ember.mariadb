"""A local edge API that opens the evidence it receives, to test what a sealed export holds (tests/runner.py).

It provisions its own sealing key, kept in memory, and answers registrations and captures only. Envelope and messages:
the runtime's proto/ember/v1 and the contract's "Envelope".
"""

import base64
import gzip
import os
import threading
import time
import uuid
import zlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import padding, rsa
from cryptography.hazmat.primitives.ciphers.aead import AESGCM
from cryptography.hazmat.primitives.kdf.hkdf import HKDF


def field(number, value):
    """A length-delimited or varint protobuf field."""
    def varint(n):
        out = bytearray()
        while n > 0x7f:
            out.append(n & 0x7f | 0x80)
            n >>= 7
        return bytes(out + bytes([n]))
    if isinstance(value, int):
        return varint(number << 3) + varint(value)
    return varint(number << 3 | 2) + varint(len(value)) + value


def fields(data):
    """Field number → its values, in order."""
    out, i = {}, 0

    def varint():
        nonlocal i
        n = shift = 0
        while True:
            byte = data[i]
            i += 1
            n |= (byte & 0x7f) << shift
            shift += 7
            if byte < 0x80:
                return n
    while i < len(data):
        tag = varint()
        wire = tag & 7
        if wire == 0:
            value = varint()
        else:
            size = {1: 8, 5: 4}.get(wire) or varint()
            value = data[i:i + size]
            i += size
        out.setdefault(tag >> 3, []).append(value)
    return out


def text(message, number):
    return message.get(number, [b""])[0].decode()


def event(data):
    e = fields(data)
    parts = {}
    for p in map(fields, e.get(9, [])):
        pairs = {text(kv, 1): text(kv, 2) for kv in map(fields, p.get(4, []))}
        parts[text(p, 1)] = pairs or text(p, 5)
    return {"source": text(e, 6), "client": text(e, 10), "principal": text(e, 11), "parts": parts}


class Edge:
    def __init__(self):
        self.key = rsa.generate_private_key(public_exponent=65537, key_size=3072)
        self.node = uuid.uuid4()
        self.requests, self.wire, self.events, self.errors = [], [], [], []
        edge = self

        class Handler(BaseHTTPRequestHandler):
            def do_POST(self):
                body = self.rfile.read(int(self.headers["content-length"]))
                try:
                    status, answer = edge.answer(self.path, self.headers, body)
                except Exception as e:  # reported by the test, not by the server's thread
                    edge.errors.append(repr(e))
                    status, answer = 400, b""
                self.send_response(status)
                self.send_header("content-type", "application/x-protobuf")
                if status != 204:
                    self.send_header("content-length", str(len(answer)))
                self.end_headers()
                self.wfile.write(answer)

            def log_message(self, *_):
                pass

        self.http = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        threading.Thread(target=self.http.serve_forever, daemon=True).start()

    def connection_key(self):
        url = f"http://127.0.0.1:{self.http.server_port}".encode()
        message = field(1, url) + field(2, uuid.uuid4().bytes) + field(3, os.urandom(32))
        message += zlib.crc32(message).to_bytes(4, "big")
        return "emberkey1_" + base64.urlsafe_b64encode(message).decode().rstrip("=")

    def answer(self, path, headers, body):
        self.requests.append(path)
        if path == "/v1/instances":
            pem = self.key.public_key().public_bytes(serialization.Encoding.PEM,
                                                     serialization.PublicFormat.SubjectPublicKeyInfo)
            return 201, (field(1, str(uuid.uuid4()).encode()) + field(2, str(self.node).encode()) +
                         field(3, bytes([7]) * 32) + field(4, pem) + field(5, 1))
        if path != "/v1/capture":
            return 404, b""
        if headers.get("content-encoding") == "gzip":
            body = gzip.decompress(body)
        self.wire.append(body)
        batch = fields(body)
        oaep = padding.OAEP(mgf=padding.MGF1(hashes.SHA256()), algorithm=hashes.SHA256(), label=None)
        data_key = self.key.decrypt(batch[10][0], oaep)
        for sealed in map(fields, batch.get(11, [])):
            n = sealed.get(1, [0])[0].to_bytes(4, "big")
            key = HKDF(hashes.SHA256(), 32, None, b"ember/v1/seal/item" + n).derive(data_key)
            opened = AESGCM(key).decrypt(bytes(12), sealed[4][0], batch[3][0] + batch[8][0] + n)
            # Beside the evidence: the operation the runtime read, as the platform receives it (`Observation.operation`).
            read = {text(kv, 1): text(kv, 2) for kv in map(fields, fields(sealed[2][0]).get(20, []))}
            self.events.append({**event(opened), "operation": read})
        return 204, b""

    def statements(self):
        return [e["parts"].get("query", "") for e in self.events if e["source"] == "db"]

    def until(self, condition, what):
        for _ in range(600):
            if self.errors:
                raise RuntimeError(f"the edge API refused a request: {self.errors}")
            if condition():
                return
            time.sleep(0.05)
        raise RuntimeError(f"{what} did not arrive; received {self.events}")

    def close(self):
        self.http.shutdown()
        self.http.server_close()
