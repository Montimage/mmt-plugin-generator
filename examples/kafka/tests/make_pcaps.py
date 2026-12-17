#!/usr/bin/env python3
"""Generate the synthetic Kafka and negative-control captures of this
example. Everything is packed here: no recorded traffic is read or needed.

Usage: python3 tests/make_pcaps.py [tests/pcaps]

The output is deterministic (fixed addresses, ports, sequence numbers and
timestamps), so regenerating the committed captures is byte-for-byte stable.
"""

from __future__ import annotations

import argparse
import struct
import sys
from pathlib import Path

CLIENT = bytes([198, 51, 100, 11])  # RFC 5737 TEST-NET-2, synthetic lab host
SERVER = bytes([192, 0, 2, 21])  # RFC 5737 TEST-NET-1, synthetic lab host
MAC_CLIENT = bytes.fromhex("020000000201")
MAC_SERVER = bytes.fromhex("020000000202")
SERVER_PORT = 29092  # deliberately not Kafka's 9092: content, not the port, classifies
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

    def add(self, frame: bytes) -> None:
        # One millisecond per frame from 2026-01-01T00:00:00Z; deterministic.
        self.tick += 1
        sec = 1767225600 + self.tick // 1000
        usec = (self.tick % 1000) * 1000
        self.records.append((sec, usec, frame, len(frame)))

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

    def send(self, from_client: bool, payload: bytes = b"", flags: int | None = None) -> None:
        if flags is None:
            flags = 0x18 if payload else 0x10  # PSH+ACK, or ACK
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
        self.pcap.add(frame)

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

    def client_stream(self, stream: bytes, segment: int = 997) -> None:
        """Cut the client byte stream independently of frame boundaries: the
        plugin's TCP reassembly, not one-frame-per-segment luck, is tested."""
        for pos in range(0, len(stream), segment):
            self.client(stream[pos : pos + segment])


# Kafka wire messages (Apache Kafka protocol guide). A frame is an int32
# length that does not count itself, then the message.
def frame(message: bytes) -> bytes:
    return struct.pack("!i", len(message)) + message


def request_header(api_key: int, version: int, correlation: int, client_id: str | None) -> bytes:
    header = struct.pack("!hhi", api_key, version, correlation)
    if client_id is None:
        return header + struct.pack("!h", -1)
    return header + struct.pack("!h", len(client_id)) + client_id.encode()


def request(
    api_key: int, version: int, correlation: int, client_id: str | None, body: bytes
) -> bytes:
    return frame(request_header(api_key, version, correlation, client_id) + body)


def response(correlation: int, body: bytes) -> bytes:
    return frame(struct.pack("!i", correlation) + body)


def string(text: str) -> bytes:
    return struct.pack("!h", len(text)) + text.encode()


# Flexible (KIP-482) encodings: compact strings/arrays/bytes carry an
# unsigned varint length-plus-one (0 means null, where null is allowed),
# and every struct ends with a tagged buffer — empty in these messages.
TAG = b"\x00"


def uvarint(n: int) -> bytes:
    out = bytearray()
    while True:
        b = n & 0x7F
        n >>= 7
        if n:
            out.append(b | 0x80)
        else:
            out.append(b)
            return bytes(out)


def cstring(text: str) -> bytes:
    return uvarint(len(text) + 1) + text.encode()


def cstring_or_null(text: str | None) -> bytes:
    return b"\x00" if text is None else cstring(text)


def cbytes(data: bytes | None) -> bytes:
    return b"\x00" if data is None else uvarint(len(data) + 1) + data


def carray(items: list[bytes]) -> bytes:
    return uvarint(len(items) + 1) + b"".join(items)


def carray_or_null(items: list[bytes] | None) -> bytes:
    return b"\x00" if items is None else carray(items)


def carray_i32(values: list[int]) -> bytes:
    return uvarint(len(values) + 1) + struct.pack(f"!{len(values)}i", *values)


def uuid16(n: int) -> bytes:
    return n.to_bytes(16, "big")


# A request header v2: the client id stays a legacy nullable string, then
# the header's own tagged buffer.
def flex_request(
    api_key: int, version: int, correlation: int, client_id: str, body: bytes
) -> bytes:
    header = request_header(api_key, version, correlation, client_id) + TAG
    return frame(header + body + TAG)


# A flexible response header v1: the correlation id, then the tagged
# buffer. ApiVersions responses keep header v0 (KIP-511) and use
# response() instead.
def flex_response(correlation: int, body: bytes) -> bytes:
    # The body carries its own fields and ends with the root tagged buffer.
    return frame(struct.pack("!i", correlation) + TAG + body + TAG)


# ApiVersions (api_key 18), versions 0-2 have an empty request body.
def api_versions_request(correlation: int, client_id: str) -> bytes:
    return request(18, 0, correlation, client_id, b"")


def api_versions_response(correlation: int) -> bytes:
    # The supported non-flexible ranges the plugin claims: Fetch stops at
    # 11 (v12 is flexible, KIP-482).
    ranges = ((0, 0, 8), (1, 0, 11), (3, 0, 8), (18, 0, 2))
    entries = b"".join(struct.pack("!hhh", key, low, high) for key, low, high in ranges)
    return response(correlation, struct.pack("!h", 0) + struct.pack("!i", len(ranges)) + entries)


# Produce (api_key 0) v3-8: transactional_id (null), acks, timeout, [topics].
def produce_request(
    version: int, correlation: int, client_id: str, topics: list[str], records: bytes
) -> bytes:
    assert 3 <= version <= 8
    body = struct.pack("!h", -1) + struct.pack("!hi", 1, 5000) + struct.pack("!i", len(topics))
    for topic in topics:
        partition = struct.pack("!ii", 0, len(records)) + records
        body += string(topic) + struct.pack("!i", 1) + partition
    return request(0, version, correlation, client_id, body)


# ProduceResponse v3-8: [responses]: topic, [{partition, error_code,
# base_offset, log_append_time, log_start_offset}].
def produce_response(version: int, correlation: int, topics: list[str], error: int = 0) -> bytes:
    assert 3 <= version <= 8
    body = struct.pack("!i", len(topics))
    for topic in topics:
        body += string(topic) + struct.pack("!i", 1) + struct.pack("!ihqqq", 0, error, 100, -1, 0)
    body += struct.pack("!i", 0)  # throttle_time_ms
    return response(correlation, body)


# A synthetic record batch: its 61-byte header (Apache Kafka record batch
# format) with the magic byte 2 and no records.
def record_batch() -> bytes:
    """A synthetic v2 record batch: a 61-byte header (base offset,
    batch_length, leader epoch, magic 2, crc, attributes, offset delta,
    timestamps, producer id/epoch, base sequence) whose records count is
    0 — tshark checks batch_length against the bytes that follow."""
    batch = bytearray(61)
    batch[8:12] = (len(batch) - 12).to_bytes(4, "big")  # batch_length
    batch[16] = 2  # magic at offset 16
    return bytes(batch)


# Fetch (api_key 1) v7-11: replica_id, max_wait, min_bytes, max_bytes,
# isolation_level, session_id, session_epoch, [topics], [forgotten], rack_id.
# v12 is flexible (KIP-482: compact strings/arrays, tagged fields) and out
# of scope.
def fetch_request(version: int, correlation: int, client_id: str, topics: list[str]) -> bytes:
    assert 7 <= version <= 11
    body = struct.pack("!iiiibii", -1, 500, 1, 1048576, 0, 0, 0)
    body += struct.pack("!i", len(topics))
    for topic in topics:
        # partition:int32, current_leader_epoch:int32, fetch_offset:int64,
        # log_start_offset:int64, partition_max_bytes:int32
        partition = struct.pack("!iiqqi", 0, 0, 0, -1, 1048576)
        body += string(topic) + struct.pack("!i", 1) + partition
    body += struct.pack("!i", 0) + string("")  # [forgotten_topics_data], rack_id
    return request(1, version, correlation, client_id, body)


# FetchResponse v7-11: throttle_time_ms, error_code, session_id, [responses]:
# topic, [{partition, error_code, high_watermark, last_stable_offset,
# log_start_offset, [aborted_transactions], preferred_read_replica, records}].
def fetch_response(version: int, correlation: int, topics: list[str], error: int = 0) -> bytes:
    assert 7 <= version <= 11
    body = struct.pack("!ihi", 0, error, 0)
    body += struct.pack("!i", len(topics))
    for topic in topics:
        partition = struct.pack("!ihqqq", 0, 0, 100, 100, 0)
        partition += struct.pack("!i", -1)  # aborted_transactions: null
        partition += struct.pack("!i", -1)  # preferred_read_replica
        partition += struct.pack("!i", 0)  # records: none
        body += string(topic) + struct.pack("!i", 1) + partition
    return response(correlation, body)


# Metadata (api_key 3) v4-7: [topics], allow_auto_topic_creation.
def metadata_request(version: int, correlation: int, client_id: str, topics: list[str]) -> bytes:
    assert 4 <= version <= 7
    body = struct.pack("!i", len(topics))
    for topic in topics:
        body += string(topic)
    body += b"\x01"  # allow_auto_topic_creation
    return request(3, version, correlation, client_id, body)


# MetadataResponse v4-7: throttle_time_ms (v3+), [brokers] (node_id, host,
# port, rack), cluster_id (v2+), controller_id (v1+), [topics]: error_code,
# name, is_internal, [partitions]: error_code, partition, leader,
# leader_epoch (v7+), [replicas], [isr], [offline_replicas] (v5+).
def metadata_response(version: int, correlation: int, results: list[tuple[str, int]]) -> bytes:
    assert 4 <= version <= 7
    body = b""
    if version >= 3:
        body += struct.pack("!i", 0)  # throttle_time_ms
    body += struct.pack("!i", 1)  # one broker
    body += struct.pack("!i", 1) + string("broker1.lab") + struct.pack("!i", SERVER_PORT)
    body += struct.pack("!h", -1)  # rack: null
    body += string("synthetic-cluster") + struct.pack("!i", 1)  # cluster_id, controller_id
    body += struct.pack("!i", len(results))
    for name, error in results:
        body += struct.pack("!h", error) + string(name) + b"\x00"
        if error == 0:
            partition = struct.pack("!hii", 0, 0, 1)
            if version >= 7:
                partition += struct.pack("!i", 0)  # leader_epoch
            partition += struct.pack("!i", 1) + struct.pack("!i", 1)  # [replicas]
            partition += struct.pack("!i", 1) + struct.pack("!i", 1)  # [isr]
            if version >= 5:
                partition += struct.pack("!i", 0)  # [offline_replicas]
            body += struct.pack("!i", 1) + partition
        else:
            body += struct.pack("!i", 0)  # an errored topic reports no partitions
    return response(correlation, body)


# --- flexible-version messages (KIP-482), Kafka 3.9.1's own versions ---
#
# The versions below are what a Kafka 3.9.1 client negotiates: ApiVersions
# v4, Metadata v12, Produce v11, FindCoordinator v6, JoinGroup v9,
# SyncGroup v5, OffsetFetch v9, Fetch v17, OffsetCommit v9, Heartbeat v4,
# LeaveGroup v5. The synthetic session still uses FindCoordinator v3, not as
# the negotiated version but to cover the pre-array request shape.


def api_versions_request_v4(correlation: int, client_id: str) -> bytes:
    body = cstring("synthetic-cli") + cstring("1.0.0")
    return flex_request(18, 4, correlation, client_id, body)


def api_versions_response_v4(correlation: int) -> bytes:
    # Header v0 even for v4 (KIP-511). Body: error_code, [api_keys],
    # throttle_time_ms, then the tagged buffer.
    keys = [
        (k, lo, hi)
        for k, lo, hi in (
            (0, 0, 11),
            (1, 0, 17),
            (3, 0, 12),
            (8, 0, 9),
            (9, 0, 9),
            (10, 0, 6),
            (11, 0, 9),
            (12, 0, 4),
            (13, 0, 5),
            (14, 0, 5),
            (18, 0, 4),
        )
    ]
    entries = carray([struct.pack("!hhh", k, lo, hi) + TAG for k, lo, hi in keys])
    return response(correlation, struct.pack("!h", 0) + entries + struct.pack("!i", 0) + TAG)


def record_batch_v2() -> bytes:
    """Alias kept for readability: record_batch() now sets batch_length."""
    return record_batch()


def produce_request_v11(
    correlation: int, client_id: str, topic: str, records: bytes | None
) -> bytes:
    partition = struct.pack("!i", 0) + cbytes(records) + TAG
    body = cstring_or_null(None) + struct.pack("!hi", 1, 5000)
    body += carray([cstring(topic) + carray([partition]) + TAG])
    return flex_request(0, 11, correlation, client_id, body)


def produce_response_v11(correlation: int, topic: str, error: int = 0) -> bytes:
    # [responses]: name, [{index, error_code, base_offset, log_append_time,
    # log_start_offset, record_errors(empty, non-null), error_message(null),
    # tags}], tags; throttle_time_ms; (NodeEndpoints is tagged).
    partition = (
        struct.pack("!ihqqq", 0, error, 100, -1, 0) + carray([]) + cstring_or_null(None) + TAG
    )
    body = carray([cstring(topic) + carray([partition]) + TAG]) + struct.pack("!i", 0)
    return flex_response(correlation, body)


def metadata_request_v12(correlation: int, client_id: str, topics: list[str]) -> bytes:
    entries = [uuid16(0) + cstring_or_null(t) + TAG for t in topics]
    # auto-creation, include_topic_authorized_operations
    body = carray(entries) + b"\x01" + b"\x00"
    return flex_request(3, 12, correlation, client_id, body)


def metadata_response_v12(correlation: int, results: list[tuple[str, int]]) -> bytes:
    broker = struct.pack("!i", 1) + cstring("broker1.lab") + struct.pack("!i", SERVER_PORT)
    broker += cstring_or_null(None) + TAG  # rack
    body = struct.pack("!i", 0) + carray([broker])  # throttle, [brokers]
    body += cstring_or_null("synthetic-cluster") + struct.pack("!i", 1)  # cluster_id,
    # controller_id
    entries = []
    for name, error in results:
        entry = struct.pack("!h", error) + cstring(name) + uuid16(0) + b"\x00"  # is_internal
        if error == 0:
            partition = struct.pack("!hiii", 0, 0, 1, 0)  # error, index, leader, leader_epoch
            partition += carray_i32([1]) + carray_i32([1]) + carray_i32([]) + TAG
            entry += carray([partition])
        else:
            entry += carray([])  # an errored topic reports no partitions
        entry += struct.pack("!i", -2147483648)  # topic_authorized_operations
        entries.append(entry + TAG)
    return flex_response(correlation, body + carray(entries))


def fetch_request_v17(correlation: int, client_id: str, topic_id: int) -> bytes:
    # v17: ReplicaState is tagged, never inline; topics carry topic_id.
    partition = struct.pack("!iiqiq", 0, -1, 0, -1, -1) + struct.pack("!i", 1048576) + TAG
    topic = uuid16(topic_id) + carray([partition]) + TAG
    body = struct.pack("!iiibii", 500, 1, 1048576, 0, 0, 0)
    body += carray([topic]) + carray([]) + cstring("")  # [topics], [forgotten], rack_id
    return flex_request(1, 17, correlation, client_id, body)


def fetch_response_v17(correlation: int, topic_id: int, error: int = 0) -> bytes:
    # throttle, session error_code, session_id, [responses]: topic_id,
    # [partitions]: index, error, high_watermark, last_stable, log_start,
    # aborted(null), preferred_read_replica, records(null), tags; tags.
    partition = struct.pack("!ihqqq", 0, error, 100, 100, 0)
    partition += b"\x00" + struct.pack("!i", -1) + b"\x00" + TAG
    topics = uuid16(topic_id) + carray([partition]) + TAG
    body = struct.pack("!ihi", 0, error, 0) + carray([topics])
    return flex_response(correlation, body)


def find_coordinator_request_v3(correlation: int, client_id: str, group: str) -> bytes:
    # v0-3: key, key_type (v1+); the coordinator_keys array is v4+.
    return flex_request(10, 3, correlation, client_id, cstring(group) + b"\x00")


def find_coordinator_response_v3(correlation: int, error: int = 0) -> bytes:
    # throttle (v1+), error_code, error_message (nullable, v1-3), node_id,
    # host, port; the coordinators array is v4+.
    body = struct.pack("!ih", 0, error) + cstring_or_null(None)
    body += struct.pack("!i", 1) + cstring("broker1.lab") + struct.pack("!i", SERVER_PORT)
    return flex_response(correlation, body)


def join_group_request_v9(correlation: int, client_id: str, group: str, member: str) -> bytes:
    protocol = cstring("range") + cbytes(b"\x00\x01") + TAG
    body = cstring(group) + struct.pack("!ii", 30000, 30000) + cstring(member)
    body += cstring_or_null(None) + cstring("consumer") + carray([protocol])
    body += cstring_or_null(None)  # reason
    return flex_request(11, 9, correlation, client_id, body)


def join_group_response_v9(correlation: int, member: str, error: int = 0) -> bytes:
    # throttle, error, generation_id, protocol_type (nullable, v7+),
    # protocol_name (nullable, v7+), leader, skip_assignment (v9),
    # member_id, [members], tags.
    m = cstring(member) + cstring_or_null(None) + cbytes(b"\x00\x01") + TAG
    body = struct.pack("!ihi", 0, error, 1) + cstring_or_null("consumer")
    body += cstring_or_null("range") + cstring(member) + b"\x01" + cstring(member) + carray([m])
    return flex_response(correlation, body)


def sync_group_request_v5(correlation: int, client_id: str, group: str, member: str) -> bytes:
    assignment = cstring(member) + cbytes(b"\x00") + TAG
    body = cstring(group) + struct.pack("!i", 1) + cstring(member) + cstring_or_null(None)
    body += cstring_or_null("consumer") + cstring_or_null("range") + carray([assignment])
    return flex_request(14, 5, correlation, client_id, body)


def sync_group_response_v5(correlation: int, error: int = 0) -> bytes:
    body = struct.pack("!ih", 0, error)
    body += cstring_or_null("consumer") + cstring_or_null("range") + cbytes(b"\x00")
    return flex_response(correlation, body)


def offset_fetch_request_v9(correlation: int, client_id: str, group: str, topic: str) -> bytes:
    t = cstring(topic) + carray_i32([0]) + TAG
    g = cstring(group) + cstring_or_null(None) + struct.pack("!i", -1)
    g += carray_or_null([t]) + TAG
    body = carray([g]) + b"\x00"  # require_stable
    return flex_request(9, 9, correlation, client_id, body)


def offset_fetch_response_v9(correlation: int, group: str, topic: str, error: int = 0) -> bytes:
    partition = (
        struct.pack("!iqi", 0, 42, 0) + cstring_or_null(None) + struct.pack("!h", error) + TAG
    )
    t = cstring(topic) + carray([partition]) + TAG
    g = cstring(group) + carray([t]) + struct.pack("!h", error) + TAG
    return flex_response(correlation, struct.pack("!i", 0) + carray([g]))


def offset_commit_request_v9(correlation: int, client_id: str, group: str, topic: str) -> bytes:
    partition = struct.pack("!iqi", 0, 42, 0) + cstring_or_null(None) + TAG
    body = cstring(group) + struct.pack("!i", 1) + cstring("synthetic-member")
    body += cstring_or_null(None) + carray([cstring(topic) + carray([partition]) + TAG])
    return flex_request(8, 9, correlation, client_id, body)


def offset_commit_response_v9(correlation: int, topic: str, error: int = 0) -> bytes:
    partition = struct.pack("!ih", 0, error) + TAG
    body = struct.pack("!i", 0) + carray([cstring(topic) + carray([partition]) + TAG])
    return flex_response(correlation, body)


def heartbeat_request_v4(correlation: int, client_id: str, group: str, member: str) -> bytes:
    body = cstring(group) + struct.pack("!i", 1) + cstring(member) + cstring_or_null(None)
    return flex_request(12, 4, correlation, client_id, body)


def heartbeat_response_v4(correlation: int, error: int = 0) -> bytes:
    return flex_response(correlation, struct.pack("!ih", 0, error))


def leave_group_request_v5(correlation: int, client_id: str, group: str, member: str) -> bytes:
    m = cstring(member) + cstring_or_null(None) + cstring_or_null(None) + TAG
    body = cstring(group) + carray([m])
    return flex_request(13, 5, correlation, client_id, body)


def leave_group_response_v5(correlation: int, member: str, error: int = 0) -> bytes:
    m = cstring(member) + cstring_or_null(None) + struct.pack("!h", error) + TAG
    return flex_response(correlation, struct.pack("!ih", 0, error) + carray([m]))


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("out", nargs="?", type=Path, default=Path(__file__).parent / "pcaps")
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)
    outputs = {
        "kafka-produce-fetch-metadata.pcap": kafka_capture,
        "kafka-consumer-group.pcap": consumer_group_capture,
        "kafka-error-response.pcap": error_capture,
        "negative-controls.pcap": negative_capture,
    }
    for name, make in outputs.items():
        make(args.out / name)
        print(args.out / name)
    return 0


def kafka_capture(path: Path) -> None:
    """ApiVersions, Produce, Fetch and Metadata exchanges on port 29092; the
    Produce request is streamed in chunks that ignore frame boundaries so the
    plugin's own reassembly is exercised."""
    pcap = Pcap()
    c = Connection(pcap, 49152)
    c.open()
    c.client(api_versions_request(1, "synthetic-consumer"))
    c.server(api_versions_response(1))
    # Produce v7: two topics, one record batch each; two segments on the wire.
    produce = produce_request(7, 2, "synthetic-producer", ["metrics", "events"], record_batch())
    mid = 4 + 30  # a cut just inside the request body
    c.client(produce[:mid])
    c.client(produce[mid:])
    c.server(produce_response(7, 2, ["metrics", "events"]))
    # Fetch v11: two topics.
    c.client(fetch_request(11, 3, "synthetic-consumer", ["metrics", "events"]))
    c.server(fetch_response(11, 3, ["metrics", "events"]))
    # Metadata v4: three topics.
    c.client(metadata_request(4, 4, "synthetic-admin", ["metrics", "events", "logs"]))
    c.server(metadata_response(4, 4, [("metrics", 0), ("events", 0), ("logs", 0)]))
    pcap.write(path)


def consumer_group_capture(path: Path) -> None:
    """A flexible-version session on port 29092 at a Kafka 3.9.1 client's
    versions: ApiVersions v4, JoinGroup v9, SyncGroup v5, OffsetFetch v9,
    Produce v11, Fetch v17 (topic_id, no names), OffsetCommit v9, Heartbeat
    v4, a Metadata v12 error and LeaveGroup v5. FindCoordinator is v3 here,
    not the v6 a Kafka 3.9.1 client negotiates, to cover the pre-array
    request shape."""
    pcap = Pcap()
    c = Connection(pcap, 49154)
    c.open()
    group, member, topic = "lab-group", "synthetic-member", "lab-events"
    c.client(api_versions_request_v4(20, "synthetic-cli"))
    c.server(api_versions_response_v4(20))
    c.client(find_coordinator_request_v3(21, "synthetic-cli", group))
    c.server(find_coordinator_response_v3(21))
    c.client(join_group_request_v9(22, "synthetic-cli", group, member))
    c.server(join_group_response_v9(22, member))
    c.client(sync_group_request_v5(23, "synthetic-cli", group, member))
    c.server(sync_group_response_v5(23))
    c.client(offset_fetch_request_v9(24, "synthetic-cli", group, topic))
    c.server(offset_fetch_response_v9(24, group, topic))
    c.client(produce_request_v11(25, "synthetic-producer", topic, None))
    c.server(produce_response_v11(25, topic))
    c.client(fetch_request_v17(26, "synthetic-cli", 0x0102))
    c.server(fetch_response_v17(26, 0x0102))
    c.client(offset_commit_request_v9(27, "synthetic-cli", group, topic))
    c.server(offset_commit_response_v9(27, topic))
    c.client(heartbeat_request_v4(28, "synthetic-cli", group, member))
    c.server(heartbeat_response_v4(28))
    # A missing topic: Metadata v12 answers UNKNOWN_TOPIC_OR_PARTITION (3).
    c.client(metadata_request_v12(29, "synthetic-cli", ["ghost"]))
    c.server(metadata_response_v12(29, [("ghost", 3)]))
    c.client(leave_group_request_v5(30, "synthetic-cli", group, member))
    c.server(leave_group_response_v5(30, member))
    pcap.write(path)


def error_capture(path: Path) -> None:
    """A Metadata request for a topic that does not exist, answered with
    UNKNOWN_TOPIC_OR_PARTITION (error code 3), on port 29092."""
    pcap = Pcap()
    c = Connection(pcap, 49153)
    c.open()
    c.client(api_versions_request(10, "synthetic-admin"))
    c.server(api_versions_response(10))
    c.client(metadata_request(4, 11, "synthetic-admin", ["ghost"]))
    c.server(metadata_response(4, 11, [("ghost", 3)]))
    pcap.write(path)


def negative_capture(path: Path) -> None:
    """Representative HTTP, SSH, TLS, Modbus and MQTT streams, a stream that
    is a plausible Kafka request but for an unsupported api key, and a
    response-shaped stream with no request: none is Kafka. A small positive
    Kafka control on the evaluation port gives the evaluation a non-empty
    expected set."""
    pcap = Pcap()

    http = Connection(pcap, 49200, 8080)
    http.open()
    http.client(b"GET /status HTTP/1.1\r\nHost: example.test\r\nUser-Agent: synthetic\r\n\r\n")
    http.server(b"HTTP/1.1 200 OK\r\nContent-Length: 2\r\nContent-Type: text/plain\r\n\r\nOK")

    ssh = Connection(pcap, 49201, 22)
    ssh.open()
    ssh.client(b"SSH-2.0-syntheticclient_1.0\r\n")
    ssh.server(b"SSH-2.0-syntheticserver_1.0\r\n")

    tls = Connection(pcap, 49202, 443)
    tls.open()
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

    # Not Kafka: a well-formed request frame for DescribeConfigs (api_key 32,
    # not in the supported set), on Kafka's own port 9092 — the api key, not
    # the port, decides.
    unsupported = Connection(pcap, 49205, 9092)
    unsupported.open()
    unsupported.client(request(32, 4, 7, "synthetic-client", struct.pack("!i", 0)))

    # Not Kafka: a lone response-shaped frame, its correlation id matching no
    # request this capture shows — a stream that starts with a response is
    # not evidence of Kafka.
    orphan = Connection(pcap, 49206, 9092)
    orphan.open()
    orphan.client(response(42, struct.pack("!i", 8) + b"\0" * 8))

    # Not Kafka: a flexible-version request truncated inside its compact
    # body (a FetchRequest v17 cut before its rack_id and the root tagged
    # buffer), one with a malformed compact count (an unterminated varint
    # where the topics array starts), and one whose declared frame body
    # carries a trailing byte. Strict parsing rejects all three.
    truncated = Connection(pcap, 49208, 9092)
    truncated.open()
    good = fetch_request_v17(7, "synthetic-client", 0x0102)
    truncated.client(good[:-3])

    malformed = Connection(pcap, 49209, 9092)
    malformed.open()
    body = struct.pack("!iiibii", 500, 1, 1048576, 0, 0, 0)
    body += b"\xff\xff\xff\xff\xff\x0f"  # an unterminated varint as the topics count
    bad = flex_request(1, 17, 8, "synthetic-client", body)
    malformed.client(bad)

    # Not Kafka: an otherwise valid flexible FetchRequest v17 whose
    # declared frame body carries one trailing byte (the int32 length is
    # bumped by one and one extra byte follows). Strict parsing requires
    # the frame to end exactly where the message does, so it rejects it.
    trailing = Connection(pcap, 49210, 9092)
    trailing.open()
    good = fetch_request_v17(9, "synthetic-client", 0x0102)
    stretched = struct.pack("!i", struct.unpack("!i", good[:4])[0] + 1) + good[4:] + b"\x00"
    trailing.client(stretched)

    # A small positive Kafka control on the evaluation port: a Metadata
    # exchange. Every negative-control frame is outside its scope, so a false
    # positive is a foreign classification.
    positive = Connection(pcap, 49207)
    positive.open()
    positive.client(metadata_request(4, 1, "synthetic-admin", ["metrics"]))
    positive.server(metadata_response(4, 1, [("metrics", 0)]))

    pcap.write(path)


if __name__ == "__main__":
    sys.exit(main())
