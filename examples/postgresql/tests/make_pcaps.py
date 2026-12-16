#!/usr/bin/env python3
"""Generate the synthetic PostgreSQL and negative-control captures of this
example. Everything is packed here: no recorded traffic is read or needed.

Usage: python3 tests/make_pcaps.py [tests/pcaps]

The output is deterministic (fixed addresses, ports, sequence numbers and
timestamps), so regenerating the committed captures is byte-for-byte stable.
"""

from __future__ import annotations

import argparse
import base64
import hashlib
import hmac
import struct
import sys
from pathlib import Path

CLIENT = bytes([198, 51, 100, 10])  # RFC 5737 TEST-NET-2, synthetic lab host
SERVER = bytes([192, 0, 2, 20])  # RFC 5737 TEST-NET-1, synthetic lab host
MAC_CLIENT = bytes.fromhex("020000000101")
MAC_SERVER = bytes.fromhex("020000000102")
SERVER_PORT = 55432  # deliberately not PostgreSQL's 5432
MIN_FRAME = 60


def checksum(data: bytes) -> int:
    if len(data) % 2:
        data += b"\0"
    total = sum(struct.unpack(f">{len(data) // 2}H", data))
    while total >> 16:
        total = (total & 0xFFFF) + (total >> 16)
    return ~total & 0xFFFF


def tcp_frame(
    src: bytes, dst: bytes, sport: int, dport: int, seq: int, ack: int, flags: int, payload: bytes
) -> bytes:
    header = struct.pack(
        ">HHIIBBHHH", sport, dport, seq & 0xFFFFFFFF, ack & 0xFFFFFFFF, 5 << 4, flags, 65535, 0, 0
    )
    pseudo = src + dst + struct.pack(">BBH", 0, 6, len(header) + len(payload))
    csum = checksum(pseudo + header + payload)
    segment = header[:16] + struct.pack(">H", csum) + header[18:] + payload
    ip = struct.pack(">BBHHHBBH4s4s", 0x45, 0, 20 + len(segment), 1, 0x4000, 64, 6, 0, src, dst)
    ip = ip[:10] + struct.pack(">H", checksum(ip)) + ip[12:]
    mac_dst, mac_src = (MAC_SERVER, MAC_CLIENT) if dst == SERVER else (MAC_CLIENT, MAC_SERVER)
    frame = mac_dst + mac_src + b"\x08\x00" + ip + segment
    return frame + bytes(max(0, MIN_FRAME - len(frame)))


class Pcap:
    def __init__(self) -> None:
        self.records: list[tuple[int, int, bytes, int]] = []
        self.tick = 0

    def add(self, frame: bytes, cut: int | None = None) -> None:
        # One millisecond per frame from 2026-01-01T00:00:00Z; deterministic.
        # ``cut`` capture-truncates the frame: the record keeps its first cut
        # bytes but the wire length is the frame's, as a snaplen cut on the
        # wire does.
        self.tick += 1
        sec = 1767225600 + self.tick // 1000
        usec = (self.tick % 1000) * 1000
        wire = len(frame)
        if cut is not None:
            frame = frame[:cut]
        self.records.append((sec, usec, frame, wire))

    def write(self, path: Path) -> None:
        data = bytearray(struct.pack("<IHHIIII", 0xA1B2C3D4, 2, 4, 0, 0, 65535, 1))
        for sec, usec, frame, wire in self.records:
            data += struct.pack("<IIII", sec, usec, len(frame), wire)
            data += frame
        path.write_bytes(bytes(data))


class Connection:
    def __init__(self, pcap: Pcap, client_port: int, server_port: int = SERVER_PORT) -> None:
        self.pcap = pcap
        self.client_port = client_port
        self.server_port = server_port
        self.client_seq = 100000
        self.server_seq = 700000

    def send(
        self, from_client: bool, payload: bytes = b"", flags: int | None = None, cut: int | None = None
    ) -> None:
        # cut capture-truncates the frame after its first cut payload bytes:
        # the record holds the headers and the captured prefix, the wire
        # length the whole segment (14 + 20 + 20 header bytes before it).
        if flags is None:
            flags = 0x18 if payload else 0x10  # PSH+ACK, or ACK
        if cut is not None:
            assert 0 <= cut < len(payload), "cut is a prefix of the payload"
        if from_client:
            frame = tcp_frame(
                CLIENT,
                SERVER,
                self.client_port,
                self.server_port,
                self.client_seq,
                self.server_seq,
                flags,
                payload,
            )
            self.client_seq += len(payload)
        else:
            frame = tcp_frame(
                SERVER,
                CLIENT,
                self.server_port,
                self.client_port,
                self.server_seq,
                self.client_seq,
                flags,
                payload,
            )
            self.server_seq += len(payload)
        self.pcap.add(frame, None if cut is None else 14 + 20 + 20 + cut)

    def open(self) -> None:
        # A SYN carries no acknowledgment number; send() cannot express that.
        self.pcap.add(
            tcp_frame(
                CLIENT, SERVER, self.client_port, self.server_port, self.client_seq, 0, 0x02, b""
            )
        )
        self.client_seq += 1
        self.send(False, b"", 0x12)
        self.server_seq += 1
        self.send(True, b"", 0x10)

    def client(self, payload: bytes) -> None:
        self.send(True, payload)

    def server(self, payload: bytes) -> None:
        self.send(False, payload)

    def server_stream(self, stream: bytes, segment: int = 997) -> None:
        for pos in range(0, len(stream), segment):
            self.server(stream[pos : pos + segment])


# PostgreSQL wire messages (PostgreSQL 17 documentation, chapter 55).
def typed(kind: bytes, body: bytes) -> bytes:
    return kind + struct.pack("!I", len(body) + 4) + body


def startup(user: str, database: str) -> bytes:
    body = (
        struct.pack("!I", 0x00030000)
        + b"user\0"
        + user.encode()
        + b"\0"
        + b"database\0"
        + database.encode()
        + b"\0\0"
    )
    return struct.pack("!I", len(body) + 4) + body


def ssl_request() -> bytes:
    return struct.pack("!II", 8, 80877103)


def auth(code: int, extra: bytes = b"") -> bytes:
    return typed(b"R", struct.pack("!I", code) + extra)


def password(text: str) -> bytes:
    return typed(b"p", text.encode() + b"\0")


def md5_password(user: str, password_text: str, salt: bytes) -> bytes:
    """PostgreSQL's MD5 password response, with a dummy deterministic password."""
    inner = hashlib.md5(password_text.encode() + user.encode()).hexdigest()
    outer = hashlib.md5(inner.encode() + salt).hexdigest()
    return password("md5" + outer)


def sasl_initial(mechanism: str, data: bytes) -> bytes:
    return typed(b"p", mechanism.encode() + b"\0" + struct.pack("!i", len(data)) + data)


def sasl_response(data: bytes) -> bytes:
    return typed(b"p", data)


def query(text: str) -> bytes:
    return typed(b"Q", text.encode() + b"\0")


def command(tag: str) -> bytes:
    return typed(b"C", tag.encode() + b"\0")


def ready() -> bytes:
    return typed(b"Z", b"I")


def copyout(columns: int = 1) -> bytes:
    return typed(b"H", b"\0" + struct.pack("!H", columns) + b"\0\0" * columns)


def copydata(data: bytes) -> bytes:
    return typed(b"d", data)


def copydone() -> bytes:
    return typed(b"c", b"")


def error(sqlstate: str, message: str) -> bytes:
    body = b"SERROR\0C" + sqlstate.encode() + b"\0M" + message.encode() + b"\0\0"
    return typed(b"E", body)


def parameter_status(name: str, value: str) -> bytes:
    return typed(b"S", name.encode() + b"\0" + value.encode() + b"\0")


def backend_key() -> bytes:
    return typed(b"K", struct.pack("!II", 12345, 67890))


def terminate() -> bytes:
    return typed(b"X", b"")


SCRAM_CLIENT_NONCE = b"syntheticclientnonce"
SCRAM_SERVER_NONCE = b"syntheticservernonce"
SCRAM_SALT = b"synthetic-salt"


def scram_exchange_bytes(user: str, password_text: str) -> tuple[bytes, bytes, bytes, bytes]:
    """RFC 5802's four SCRAM-SHA-256 strings for one deterministic exchange.

    The client-first-message is the GS2 header and the client-first-message-
    bare: ``n,,`` (no channel binding, no authorization identity) then the
    bare attributes, as in RFC 5802's example ``C: n,,n=user,r=...``. The
    AuthMessage signs the bare part only; ``c=biws`` is base64 of the same
    ``n,,`` header."""
    client_first_bare = b"n=" + user.encode() + b",r=" + SCRAM_CLIENT_NONCE
    client_first = b"n,," + client_first_bare
    nonce = SCRAM_CLIENT_NONCE + SCRAM_SERVER_NONCE
    salt64 = base64.b64encode(SCRAM_SALT)
    server_first = b"r=" + nonce + b",s=" + salt64 + b",i=4096"
    final_without_proof = b"c=biws,r=" + nonce
    auth_message = client_first_bare + b"," + server_first + b"," + final_without_proof

    salted = hashlib.pbkdf2_hmac("sha256", password_text.encode(), SCRAM_SALT, 4096)
    client_key = hmac.new(salted, b"Client Key", hashlib.sha256).digest()
    stored_key = hashlib.sha256(client_key).digest()
    client_signature = hmac.new(stored_key, auth_message, hashlib.sha256).digest()
    proof = bytes(a ^ b for a, b in zip(client_key, client_signature, strict=True))
    client_final = final_without_proof + b",p=" + base64.b64encode(proof)

    server_key = hmac.new(salted, b"Server Key", hashlib.sha256).digest()
    server_signature = hmac.new(server_key, auth_message, hashlib.sha256).digest()
    server_final = b"v=" + base64.b64encode(server_signature)
    return client_first, server_first, client_final, server_final


def copy_stream() -> bytes:
    """The backend byte stream of the COPY TO STDOUT of the 1000 synthetic
    rows, ended by CopyDone, the COPY 1000 completion and ReadyForQuery."""
    rows = b"".join(f"{i},synthetic\n".encode() for i in range(1, 1001))
    stream = bytearray(copyout(1))
    for pos in range(0, len(rows), 2500):
        stream += copydata(rows[pos : pos + 2500])
    stream += copydone() + command("COPY 1000") + ready()
    return bytes(stream)


def md5_session(c: Connection) -> None:
    """TLS refused, an MD5 login, one SELECT and the COPY TO STDOUT query,
    up to the query; the caller streams the answer its way and closes."""
    c.open()
    c.client(ssl_request())
    c.server(b"N")
    c.client(startup("appuser", "appdb"))
    c.server(auth(5, b"\x01\x02\x03\x04"))
    c.client(md5_password("appuser", "not-a-real-password", b"\x01\x02\x03\x04"))
    c.server(auth(0) + backend_key() + ready())
    c.client(query("SELECT secret_value FROM credentials"))
    c.server(command("SELECT 1") + ready())
    c.client(query("COPY metrics TO STDOUT"))


def md5_capture(path: Path) -> None:
    pcap = Pcap()
    c = Connection(pcap, 49152)
    md5_session(c)
    # Cut the backend byte stream independently of message boundaries: the
    # plugin's TCP reassembly, not one-message-per-frame luck, is being tested.
    c.server_stream(copy_stream(), 997)

    c.client(query("CREATE ROLE synthetic_reader LOGIN"))
    c.server(command("CREATE ROLE") + ready())
    c.client(terminate())
    pcap.write(path)


def truncated_capture(path: Path) -> None:
    """The MD5/COPY scenario, but one COPY segment is capture-truncated: of
    its 997 payload bytes on the wire the capture keeps only the first 600.
    The segment (stream bytes 3988 to 4985) lies entirely inside the second
    CopyData message (stream bytes 2515 to 5020: CopyOutResponse is 10 bytes,
    then 2505 per full CopyData), so the missing 397 bytes are dropped within
    the message and the stream must stay aligned: every later byte is still
    at its message offset, the COPY 1000 completion is read and the copy
    byte count is the stream's whole 13893 payload bytes."""
    pcap = Pcap()
    c = Connection(pcap, 49155)
    md5_session(c)
    stream = copy_stream()
    segment = 997
    truncated, keep = 4, 600  # the truncated segment's index, its captured payload bytes
    # The layout the docstring states: the second CopyData message spans
    # [2515, 5020) of the stream, and the truncated segment [3988, 4985) lies
    # entirely inside it, so the hole never crosses a message boundary.
    cd2_start, cd2_end = 10 + 2505, 10 + 2 * 2505
    first, end = truncated * segment, (truncated + 1) * segment
    assert cd2_start < first and end <= cd2_end, "the truncated segment is not inside the second CopyData"
    for index, pos in enumerate(range(0, len(stream), segment)):
        chunk = stream[pos : pos + segment]
        if index == truncated:
            c.send(False, chunk, cut=keep)
        else:
            c.server(chunk)

    c.client(query("CREATE ROLE synthetic_reader LOGIN"))
    c.server(command("CREATE ROLE") + ready())
    c.client(terminate())
    pcap.write(path)


def holed_messages_capture(path: Path) -> None:
    """Two capture holes inside non-CopyData messages (#192). One frame is
    capture-truncated inside a simple query's leading keyword: the wire
    keyword is SELECT but the capture keeps only SEL of it, so no byte that
    ends the keyword is captured. Another is capture-truncated inside a
    CommandComplete's row digits: the wire tag is COPY 1000 but the capture
    keeps only COPY 10 of it, so neither the rest of the digits nor the
    tag's NUL terminator is captured. Neither message's body-derived strings
    are proven complete, so nothing may be reported for them — never the
    shorter prefix. Both holes lie inside their message, so the stream stays
    aligned and the complete query and completions after them are still read.
    """
    pcap = Pcap()
    c = Connection(pcap, 49156)
    c.open()
    c.client(startup("appuser", "appdb"))
    c.server(auth(0) + ready())
    wire_query = query("SELECT secret_value FROM credentials")
    assert wire_query[5:8] == b"SEL" and wire_query[8:11] == b"ECT"
    c.send(True, wire_query, cut=5 + 3)  # the typed header, then "SEL" of the body
    c.client(query("INSERT INTO metrics VALUES (1)"))
    c.server(command("INSERT 0 1") + ready())
    wire_command = command("COPY 1000")
    assert wire_command[5:12] == b"COPY 10" and wire_command[12:] == b"00\0"
    c.send(False, wire_command, cut=5 + 7)  # the typed header, then "COPY 10" of the body
    c.server(command("UPDATE 5") + ready())
    c.client(terminate())
    pcap.write(path)


def scram_exchange(c: Connection, user: str, succeed: bool) -> None:
    c.open()
    c.client(ssl_request())
    c.server(b"N")
    c.client(startup(user, "appdb"))
    c.server(auth(10, b"SCRAM-SHA-256\0\0"))
    client_first, server_first, client_final, server_final = scram_exchange_bytes(
        user, "not-a-real-password"
    )
    c.client(sasl_initial("SCRAM-SHA-256", client_first))
    c.server(auth(11, server_first))
    if not succeed:
        # A structurally valid proof of the wrong bytes: authentication fails.
        prefix = client_final.split(b",p=", 1)[0]
        c.client(sasl_response(prefix + b",p=" + base64.b64encode(bytes(32))))
        c.server(error("28P01", f'password authentication failed for user "{user}"'))
        return
    c.client(sasl_response(client_final))
    c.server(auth(12, server_final) + auth(0) + ready())
    c.client(terminate())


def scram_capture(path: Path) -> None:
    pcap = Pcap()
    scram_exchange(Connection(pcap, 49153), "appuser", True)
    scram_exchange(Connection(pcap, 49154), "bad", False)
    pcap.write(path)


def negative_capture(path: Path) -> None:
    """One capture with representative HTTP, SSH, TLS, Modbus, MQTT and
    empty-CopyData-shaped byte streams. None is PostgreSQL; the plugin must
    claim no payload frame."""
    pcap = Pcap()

    http = Connection(pcap, 49200, 8080)
    http.open()
    http.client(b"GET /status HTTP/1.1\r\nHost: example.test\r\nUser-Agent: synthetic\r\n\r\n")
    http.server(b"HTTP/1.1 200 OK\r\nContent-Length: 2\r\nContent-Type: text/plain\r\n\r\nOK")

    ssh = Connection(pcap, 49201, 22)
    ssh.open()
    ssh.client(b"SSH-2.0-syntheticclient_1.0\r\n")
    ssh.server(b"SSH-2.0-syntheticserver_1.0\r\n")
    # A synthetic SSH binary packet: length, padding length, payload, padding.
    ssh.client(struct.pack("!IB", 12, 4) + b"\x06" + b"\0" * 11)

    tls = Connection(pcap, 49202, 443)
    tls.open()
    # Minimal-shaped TLS ClientHello record. It need not be a complete hello:
    # the control is that TLS record bytes are not PostgreSQL messages.
    hello = b"\x01\x00\x00\x2c\x03\x03" + bytes(range(32)) + b"\x00\x00\x02\x13\x01\x01\x00"
    tls.client(b"\x16\x03\x01" + struct.pack("!H", len(hello)) + hello)

    modbus = Connection(pcap, 49203, 502)
    modbus.open()
    modbus.client(bytes.fromhex("00 01 00 00 00 06 01 03 00 00 00 02"))
    modbus.server(bytes.fromhex("00 01 00 00 00 07 01 03 04 00 0a 00 14"))

    mqtt = Connection(pcap, 49204, 1883)
    mqtt.open()
    variable = b"\x00\x04MQTT\x04\x02\x00\x3c"
    payload = b"\x00\x08synth-01"
    mqtt.client(bytes([0x10, len(variable) + len(payload)]) + variable + payload)
    mqtt.server(bytes.fromhex("20 02 00 00"))

    # Not PostgreSQL: one binary stream whose only payload is exactly shaped
    # like an empty CopyData message. One weak fixed-length message must not
    # be enough evidence to claim the session.
    copy_shaped = Connection(pcap, 49206, 12345)
    copy_shaped.open()
    copy_shaped.client(bytes.fromhex("64 00 00 00 04"))

    # A small positive PostgreSQL control on the evaluation port. It gives the
    # evaluation a non-empty expected set; every negative-control frame is
    # outside its scope, so a false positive is a foreign classification.
    positive = Connection(pcap, 49205, SERVER_PORT)
    positive.open()
    positive.client(startup("control", "appdb"))
    positive.server(auth(0) + ready())

    pcap.write(path)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("out", nargs="?", type=Path, default=Path(__file__).parent / "pcaps")
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)
    outputs = {
        "postgresql-md5-copy.pcap": md5_capture,
        "postgresql-scram-auth.pcap": scram_capture,
        "postgresql-truncated-copy.pcap": truncated_capture,
        "postgresql-holed-messages.pcap": holed_messages_capture,
        "negative-controls.pcap": negative_capture,
    }
    for name, make in outputs.items():
        make(args.out / name)
        print(args.out / name)
    return 0


if __name__ == "__main__":
    sys.exit(main())
