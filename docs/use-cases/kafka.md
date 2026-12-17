# Kafka: east-west visibility for broker traffic classified as unknown

Issues #193 and #201. Kafka traffic in lab captures was classified
`unknown`, and the captures could not be shared — so there was no way to
see what the brokers were actually doing. `examples/kafka` is a
wire-content plugin that recognizes Kafka request/response traffic on
**any** TCP port and exposes the fields an analyst needs to tell
sessions apart:

| attribute | content |
|---|---|
| `is_client` | 1: client to broker (request direction); 0: broker to client |
| `frame_type` | `request` or `response` — the first complete frame that ends in the segment |
| `frame_length` | the frame's declared int32 length field |
| `frame_count` | complete Kafka frames that end in the segment |
| `api_key` / `api_name` / `api_version` | the request's; a response reports its matched request's |
| `correlation_id` | the frame's correlation id (requests and responses) |
| `client_id` | the request header's client id |
| `topic_count` / `topics` | Produce/Fetch/Metadata/OffsetCommit/OffsetFetch requests: declared topic count, first 3 names (Fetch v13+ addresses topics by uuid: the count reports, `topics` is absent) |
| `error_code` | the response's first error code (requests and unmatched responses: absent) |

The protocol name in rules is `KAFKA_EXAMPLE` (id 952, parent `tcp`).

## Supported api keys and versions

Non-flexible and KIP-482 flexible versions; "flexible from" is where the
compact encodings and tagged buffers start:

| api key | name | versions | flexible from |
|---|---|---|---|
| 0 | Produce | 0-11 | 9 |
| 1 | Fetch | 0-17 | 12 |
| 3 | Metadata | 0-12 | 9 |
| 8 | OffsetCommit | 0-9 | 8 |
| 9 | OffsetFetch | 0-9 | 6 |
| 10 | FindCoordinator | 0-6 | 3 |
| 11 | JoinGroup | 0-9 | 6 |
| 12 | Heartbeat | 0-4 | 4 |
| 13 | LeaveGroup | 0-5 | 4 |
| 14 | SyncGroup | 0-5 | 4 |
| 18 | ApiVersions | 0-4 | 3 |

That is the set a Kafka 3.9.1 client speaks on a normal produce/consume
session. Request header v2 (flexible) is parsed with its tagged buffer;
response header v1's tagged buffer is skipped before the error field —
except ApiVersions, which keeps response header v0 on every version
(KIP-511).

## Why a session plugin

A Kafka response header carries only a correlation id — no api key, no
version. To say *what* a response answers, the plugin keeps a
pending-request table of up to 64 entries per session; the response's
api key, name, version and error-code position come from the matched
request. An unmatched response reports only its direction, type, length
and correlation id — no invented context.

Frames also ignore TCP segmentation: each direction's stream is
reassembled (a frame may span segments, several may share one), a
retransmitted segment reports nothing, and a sequence gap or a capture
hole stops the direction rather than guessing — where the next frame
starts after lost bytes is not provable, so nothing past the hole is
parsed.

## Classification scope

Conservative, request-shaped evidence only: a complete first frame, a
supported api key/version from the table, a plausible printable client
id, and the request body parsed **strictly to the last byte** under that
version's exact schema — legacy and compact lengths, nested tagged
buffers included. A truncated frame, a malformed compact varint, a
trailing byte or an unsupported api key all fail. Port 9092 is not
trusted and a lone response-shaped first frame does not claim a session
— the negative-control capture (HTTP, SSH, TLS, Modbus, MQTT, an
unsupported api key on 9092, an orphan response, a truncated flexible
FetchRequest and one with a malformed compact count) proves none of them
become Kafka.

## How it was checked

`examples/kafka/tests/` holds the packet tests (Produce, Fetch,
Metadata and ApiVersions requests, an unmatched response, and flexible
FindCoordinator v6, Metadata v12 and OffsetCommit v9 requests), session
tests (split Produce request, matched responses, retransmission, orphan
response, an error response, a four-topic request reporting only the
first three names, a sequence gap desynchronizing the direction, and a
full flexible consumer-group session), the stdlib-only capture
generator `make_pcaps.py`, the four committed synthetic captures and
`check_pcaps.sh` — which verifies the captures are byte-for-byte
reproducible and, with tshark, compares the plugin's fields against
`kafka`-decoded frames. tshark runs pinned: a temporary container of
the same digest-pinned netshoot image `record_pcaps.sh` uses, reached
through a `tshark` wrapper the script puts on PATH (docker is
required), and `validate_recorded.py` refuses any other version than
the manifest's `tshark_version`.

`tests/record_pcaps.sh` runs the real check in containers: an
`apache/kafka:3.9.1@sha256:4ceccc577f03f51f6af8dbfda55194d0d892f4fa7913ffbded567ce3895622ed`
broker, a console producer and a consumer group, captured by a pinned
netshoot image; the committed `tests/recorded/kafka-lab.pcap` (sha256 in
`recorded/manifest.json`, re-verified by `validate_recorded.py`) carries
every supported api the client speaks — Produce, Fetch, Metadata,
ApiVersions and the whole consumer-group set — including a Metadata
`UNKNOWN_TOPIC_OR_PARTITION` (3) error. The lab capture's ListOffsets,
InitProducerId and OffsetForLeaderEpoch traffic is outside the supported
set: `check_tshark_fields.py --supported-keys` does not field-compare it,
while supported frames are compared exactly (a malformed supported frame
fails; a supported response's error code, including the Metadata error 3,
must match). Full details in `examples/README.md`, "Kafka".

## Limitations

Only the api keys and versions in the table are classified — a frame for
ListOffsets, InitProducerId, OffsetForLeaderEpoch or any other api is
not. Frames longer than
16384 bytes are read only from their first bytes, a sequence gap
desynchronizes its direction rather than resynchronizing, at most 64
unanswered requests are remembered, and a session joined
mid-conversation reports a request-shaped first frame only.
