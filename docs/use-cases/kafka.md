# Kafka: east-west visibility for broker traffic classified as unknown

Issue #193. Kafka traffic in lab captures was classified `unknown`, and
the captures could not be shared — so there was no way to see what the
brokers were actually doing. `examples/kafka` is a wire-content plugin
that recognizes Kafka request/response traffic on **any** TCP port and
exposes the fields an analyst needs to tell sessions apart:

| attribute | content |
|---|---|
| `is_client` | 1: client to broker (request direction); 0: broker to client |
| `frame_type` | `request` or `response` — the first complete frame that ends in the segment |
| `frame_length` | the frame's declared int32 length field |
| `frame_count` | complete Kafka frames that end in the segment |
| `api_key` / `api_name` / `api_version` | the request's; a response reports its matched request's |
| `correlation_id` | the frame's correlation id (requests and responses) |
| `client_id` | the request header's client id |
| `topic_count` / `topics` | Produce/Fetch/Metadata requests: declared topic count, first 3 names |
| `error_code` | the response's first error code (requests and unmatched responses: absent) |

The protocol name in rules is `KAFKA_EXAMPLE` (id 952, parent `tcp`).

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
supported non-flexible api key/version (Produce 0-8, Fetch 0-11,
Metadata 0-8, ApiVersions 0-2; flexible versions with tagged fields are
out of scope), a plausible printable client id and the api-specific body
shape. Port 9092 is not trusted and a lone response-shaped first frame
does not claim a session — the negative-control capture (HTTP, SSH,
TLS, Modbus, MQTT, an unsupported api key on 9092, an orphan response)
proves none of them become Kafka.

## How it was checked

`examples/kafka/tests/` holds the packet tests (Produce, Fetch,
Metadata and ApiVersions requests, an unmatched response), three
session tests (split Produce request, matched responses,
retransmission, orphan response, an error response, a four-topic
request reporting only the first three names, a sequence gap
desynchronizing the direction), the stdlib-only capture generator
`make_pcaps.py`, the three committed synthetic captures and
`check_pcaps.sh` — which verifies the captures are byte-for-byte
reproducible and, with tshark, compares the plugin's fields against
`kafka`-decoded frames (and fails when tshark is not on PATH: the
comparison is the check). Full details in
`examples/README.md`, "Kafka".
