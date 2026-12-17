# Examples

The 16 example models of the Java tool (`plugins/*_plugin`), ported to
mmt-plugin projects (plan task T5.1, `docs/design/workflow-redesign.md`),
and twelve plugins written with the tool: Modbus/TCP (#183, below,
"Modbus/TCP"), PostgreSQL (#192, below, "PostgreSQL"), WebSocket (RFC
6455, #40, below, "WebSocket"), OCPP
1.6-J (#41, below, "OCPP 1.6-J"), the MQTT extension (#185, below,
"MQTT extension"), the S7comm extension (#184, below, "S7comm
extension") and the six of US26 batch 3 (#178-#181, below, "US26 batch
3": SMTP, TFTP, SNMP, LDAP, DCE/RPC, and DNS answers added to mmt-dpi's
own DNS). Each one builds with `mmt-plugin build` and passes its packet
tests with `mmt-plugin test` against mmt-dpi 1.10.2, or 1.11.0 for the
five that pin it (Modbus, WebSocket, OCPP and the MQTT and S7comm
extensions: OCPP is WebSocket's child, #96, Modbus pins the 1.11.0
profile, the MQTT extension targets mmt-dpi 1.11.0, and the S7comm
extension needs its process-claimed-layer call), with gcc and clang, so
no example is left out. The Java tool was retired (T5.4, #31) and
`plugins/` removed
(#78): the test corpus keeps the models, and these projects replace the
hand-written C (below, "The Java tool's C sources").

Each directory is a project:

- `plugin.yaml`: the model. `mmt-plugin import` converted the PDL model
  (`tests/corpus/models/<name>/model.pdl`, the Java tool's
  `plugins/<name>_plugin` byte for byte); the table below lists what
  changed after that. Its first line still names `plugins/<name>_plugin`.
  The Modbus, PostgreSQL, WebSocket, OCPP, MQTT extension, S7comm
  extension and batch-3 examples were written from their specifications
  or protocol descriptions, after `mmt-plugin init`.
- `plugin.lock` and `generated/`: written by `mmt-plugin generate`, and
  committed, so that `generate --check` shows when they are stale.
- `src/<label>_impl.c`: the hooks that the generated header declares.
- `tests/*.yaml`: the packet tests, ported from the corpus fixtures in
  `tests/corpus/models/<name>/packets/`, same bytes (the WebSocket
  example's are RFC 6455's examples, the OCPP example's OCPP-J 1.6
  messages, the Modbus example's ADUs of the cyberlab and public captures
  named in them, the MQTT extension's lab capture frames, the S7comm
  extension's lab and public capture frames, the PostgreSQL example's
  messages packed from its specification, and the batch-3 examples'
  frames of the batch-3 traces or bytes packed from the RFCs). Their
  expected values come from the protocol specifications, by the rules of
  `tests/corpus/README.md`; each one names its source. In an example with a
  parent, one of them also runs through it (`through`, below). The Modbus,
  PostgreSQL, WebSocket, OCPP, SMTP and DCE/RPC examples also have session tests,
  `tests/session-*.yaml` (#99): TCP sessions, packet by packet, written
  from the same specifications.
- `.gitignore`: `build/`.

Build and test one, with an SDK in a private prefix (`AGENTS.md`, "A
private prefix can also come from the published package"):

```
uv run mmt-plugin -C examples/dns test --sdk <dir>/opt/mmt --cc gcc --sanitize
```

`tests/unit/examples/` checks every example without an SDK (the models,
`generate --check`, the packet tests' bytes) and, with `MMT_GOLDEN_SDK`, runs
`validate`, `build` and `test --sanitize` on each one, then breaks each
parent's classification and checks that only the run through the parent
fails (and the session tests, which run through it too), runs the
WebSocket and OCPP examples' deeper session-test suites under the sanitizers, and an
OCPP session with the two plugins side by side; CI runs both.

## The ports

Every label is `<protocol>_example`, and every id is in the third-party
range 950-999 (plan decision 5): the SDK has most of the models' own names
and ids (`model.legacy-sdk-conflict`). Every `plugin.yaml` pins the SDK
profile `1.10.2` and declares its parent, which the models did not have.

| example | label | id | parent | changes from the PDL model |
|---|---|---|---|---|
| `abb` | `abb_example` | 976 | `udp`, destination port 12118 | none |
| `arp` | `arp_example` | 977 | `ethernet`, EtherType 0x0806 | the else branch's second `ar_pro` (inventory bug 12) is the sender hardware address, renamed `SRC_HARD`; `unsigned short`, `unsigned char` and `int` fields are `uint16_t`, `uint8_t` and `uint32_t` |
| `cam` | `cam_example` | 978 | `udp`, payload starting 02 02 | none |
| `cotp` | `cotp_example` | 979 | none: `tpkt_example` classifies it | `encapsulation` and a `classify_next`: a DT TPDU (0xf0) carries `s7comm_example` at LI + 1; struct `cotphdr` is `cotp_hdr` |
| `cpm` | `cpm_example` | 981 | `udp`, payload starting 02 0e | none |
| `dns` | `dns_example` | 982 | `udp`, destination port 53 | none |
| `ethernet` | `ethernet_example` | 983 | none: the link layer | `src` and `dst` had `sizeof (mac_addr_t)`, not a PDL type, at offsets 0 and 2: they are the source (6) and destination (0) addresses; the next protocols are mmt-dpi's `PROTO_IP`, `PROTO_ARP` and `PROTO_IPV6`, not the model's own 15, 11 and 16 |
| `ip` | `ip_example` | 984 | `ethernet`, EtherType 0x0800 | `ihl:4, version:4` is `version:4, ihl:4` (plan decision 8) |
| `mongodb` | `mongodb_example` | 985 | `tcp`, port 27017 (hook) | the offsets were `POSITION_NOT_KNOWN`, not an expression: 0, 4, 8 and 12; the encoding is `host` (little-endian), not `network` |
| `ndn` | `ndn_example` | 980 | `ethernet`, EtherType 0x8624 | none (it had its own label and id) |
| `quic` | `quic_example` | 986 | `udp`, destination port 443 | none |
| `radius` | `radius_example` | 987 | `udp`, destination port 1812 | none: the hooks find the TLV attributes |
| `s7com` | `s7comm_example` | 988 | none: `cotp_example` classifies it | struct `s7commphdr` is `s7comm_hdr` |
| `tcp` | `tcp_example` | 989 | `ip`, protocol 6 (hook) | the struct follows RFC 9293 section 3.1 (it had fields `a` to `h` and put `seq` at byte 12): `seq`, `ack_seq`, `doff`, `reserved`, `flags`, `window`, `check`, `urg_ptr` |
| `topo_ind_sch` | `topo_ind_sch_example` | 990 | none known | none (the label was `MSG_TOPO_IND_SCH`) |
| `tpkt` | `tpkt_example` | 991 | `tcp`, port 102 (hook) | `encapsulation` and a `classify_next`: version 3 carries `cotp_example` at 4; struct `tpkthdr` is `tpkt_hdr` |

The three structs renamed after the SDK's: `tcpip/mmt_tcpip_attributes.h`
defines `struct tpkthdr`, `struct cotphdr` and `struct s7commphdr`, so a
hook file that includes `tcpip/mmt_tcpip.h` would not compile.

A parent with a fixed header (Ethernet, UDP), or a TCP parent matched by
port alone, is attached by the generated code (`parents[].classify`). TCP
and IPv4 have a header of variable length, so the examples whose
classification reads their payload (`tcp`, `tpkt`, `modbus`, `mongodb`,
`postgresql`, `kafka`, `websocket`, `ocpp`, `smtp`, `ldap` and `dcerpc`) attach theirs in
`<label>_hook_register_parents`. The UDP parents of `plugin.yaml` match the
destination port only, so they classify requests, not the answers; the
`tftp` and `snmp` hooks match either side.

## Hooks

- `radius`: each TLV attribute (RFC 2865 section 5, RFC 2866, RFC 2869, RFC
  3162) is found by its type, inside the packet's Length and the captured
  bytes.
- `tcp`, `tpkt`, `mongodb`: the parent registration, as above.
- `modbus`: every attribute, the parent registration and the session
  data. The classifier keeps port 502 and recognizes well-formed MBAP
  content on another TCP port; the session data remembers the request
  direction (below, "Modbus/TCP").
- `postgresql`: every attribute, the parent registration and the session
  data. The classifier recognizes PostgreSQL wire content on any TCP port;
  the session data reassembles each direction's message stream (below,
  "PostgreSQL").
- `kafka`: every attribute, the parent registration and the session
  data. The classifier recognizes Kafka wire content on any TCP port;
  the session data reassembles each direction's frame stream and keeps a
  pending-request table so a response gains its request context (below,
  "Kafka").
- `websocket`: every attribute, the parent registration and the session
  data, which follow the TCP session (below, "WebSocket").
- `ocpp`: the same, with its own WebSocket framing and the CALLs waiting
  for their answers (below, "OCPP 1.6-J").
- `mqtt_ext`: every attribute, and the extension registration on mmt-dpi's
  own `mqtt` (below, "MQTT extension").
- `s7comm_ext`: every attribute, and the extension registration on mmt-dpi's
  own `s7comm` (below, "S7comm extension").
- `smtp`, `ldap` and `dcerpc`: every attribute, the parent registration and
  the session data (below, "US26 batch 3").
- `tftp`: every attribute, the parent registration and the transfer table.
- `snmp`: every attribute and the parent registration.
- `dns_answers`: every attribute, and the extension registration on mmt-dpi's
  own `dns` (below, "US26 batch 3").
- `dns`, `ndn`, `ip`: the model sets `session_context`, `session` or
  `context`, so these have the session and context hooks, which keep no
  data. Write your analysis there.
- `ip`: `encapsulation` without `classify_next`, as in the model, so the
  next protocol is the `classify_next` hook, which classifies nothing:
  with mmt-dpi 1.10.2, handing the payload to mmt-dpi's own UDP after this
  plugin crashes `libmmt_tcpip` (`udp_pre_classification_function`,
  SIGSEGV), whose transport protocols expect mmt-dpi's own IP below them.
- The others have only the parent registration.

## Through the parent

`mmt-plugin test` attaches the plugin to Ethernet itself (EtherType 0x88b5)
and hands it the packet's bytes, so most packet tests do not run the parent
classification (the `classify` of `plugin.yaml` or the hook's function).
One test of each example with a parent also runs through it (one per
parent: OCPP has two): its `through` key names the parent, and `test`
builds the lower layers, hands the frame to mmt-dpi's stack and checks that
the plugin is classified directly above that parent, where the layers end,
with the same values.

| example | test | `through` |
|---|---|---|
| `abb` | `frame` | `udp:dport=12118` |
| `arp` | `request-ethernet-ipv4` | `ethernet:ethertype=0x0806` |
| `cam` | `header` | `udp` (any port: the classify matches the payload) |
| `cpm` | `header` | `udp` |
| `dcerpc` | `bind-epmapper` | `tcp:dport=135` (one segment, its own session: a bind to the endpoint mapper) |
| `dns` | `query-a` | `udp:dport=53` (a query: the parent matches the destination port) |
| `ip` | `udp-df` | `ethernet:ethertype=0x0800` |
| `ldap` | `bind-simple` | `tcp:dport=389` (one segment, its own session: a request to port 389) |
| `modbus` | `read-holding-registers-request` | `tcp:port=502` |
| `mongodb` | `op-msg-ping` | `tcp:dport=27017` |
| `ndn` | `interest` | `ethernet:ethertype=0x8624` |
| `ocpp` | `call-boot-notification` | `tcp:dport=80` (one segment, its own session, no handshake: the OCPP-J array shape claims it; 80 is a `ws` URI's default port, RFC 6455 section 3) |
| `postgresql` | `classification-startup` | `tcp:dport=55432,sport=49152` (a startup packet on a non-standard port: wire content, not the port, claims the session) |
| `kafka` | `produce-request` | `tcp:dport=29092,sport=49152` (a ProduceRequest on a non-standard port: wire content, not port 9092, claims the session) |
| `ocpp` | `handshake-request` | `websocket_example:offset=0` (#96: the frame of `websocket`'s `handshake-request`, through `tcp:dport=80`, with OCPP-J 1.6's handshake offering `ocpp1.6` at WebSocket's first byte: WebSocket claims the session, then OCPP under it, both at the TCP payload) |
| `quic` | `initial-prefix` | `udp:dport=443` |
| `radius` | `access-request` | `udp:dport=1812` |
| `smtp` | `ehlo` | `tcp:dport=25` (one segment, its own session: a command to port 25) |
| `snmp` | `get-v1` | `udp:dport=161` (a GetRequest to the agent) |
| `tcp` | `syn-ack-options` | `ip:proto=6` |
| `tftp` | `rrq-os-image` | `udp:dport=69` (a read request: the hook claims a request to port 69) |
| `tpkt` | `cr` | `tcp:dport=102` (one segment, no handshake) |
| `websocket` | `handshake-request` | `tcp:dport=80` (one segment, its own session: the Upgrade request opens it; any port would do) |

`tests/unit/examples/test_sdk.py` removes each `classify` (or attaches each
hook's function to another protocol, or moves the `dns` classify's offset)
and checks that the run through the parent then fails, and only it
(for OCPP, it also attaches the function of its WebSocket registration to
another protocol: only the run through `websocket_example` then fails).

That run does not check the next protocol. mmt-dpi 1.10.2's TCP and UDP
stop a packet at a layer that a plugin, not their own detection,
classified above them (`tcp_post_classification_function` and
`udp_post_classification_function` return 0), so that layer's
`classify_next` never runs there: installed, `tpkt_example` would not hand
a segment to `cotp_example`. The harness's run checks `tpkt`'s next
protocol. On mmt-dpi 1.11.0, a protocol whose `plugin.yaml` sets
`process_claimed_layer` is processed from the packet that claims it:
`websocket_example` is, so `ocpp_example` is classified above it (below).

## Modbus/TCP

Not a port: the corpus has no Modbus model. `mmt-plugin init
modbus_example --id 950 --parent tcp:port=502` made the project; then
`plugin.yaml` got the attributes and session context, and
`src/modbus_example_impl.c` their hooks and the parent registration. The
packet tests are ADUs of the cyberlab traces and the public CC BY 4.0
captures named in them, each expected value written from the MODBUS
Application Protocol Specification V1.1b3 or the Modbus Messaging on
TCP/IP Implementation Guide V1.0b.

| example | label | id | parent | what it reports |
|---|---|---|---|---|
| `modbus` | `modbus_example` | 950 | `tcp`, port 502 or well-formed MBAP content | the MBAP header, the function code and exception bit/code, and the address, quantity and written value or values the function code and direction carry |

Every attribute is a hook, without an offset: a read response does not
repeat its start address and quantity, while the write responses of
function codes 5, 6, 15 and 16 echo them, so whether a field is present
depends on the function code and the direction. The id 950 is the first
free id of the third-party range, below the ports' 976-993.

- **Classification.** The hook registers the classifier above TCP. On
  port 502 it keeps the behavior of #183: a segment with a payload is
  Modbus when either port is 502, so existing deployments and malformed
  traffic on the assigned port behave exactly as before. On another port
  the segment itself has to be evidence: it starts with an MBAP header
  whose protocol identifier is 0, whose length is 2 to 254 and whose
  function code is a public Modbus function; a complete ADU also passes
  conservative PDU shape checks (the fixed request/response lengths of
  functions 5 and 6 and the byte counts of read and write-multiple
  PDUs), and later ADUs in the same segment are checked the same way.
  The first ADU must be complete: a header and function code continuing
  into the next segment are not enough evidence. A partial ADU trailing
  a complete ADU is accepted because TCP may segment the stream anywhere.
  This strict chain of length, function and byte-count checks, rather
  than a configurable port list, is what keeps TCP traffic without a
  complete, well-formed ADU on a non-standard port from becoming Modbus.
- **Direction and attributes.** On port 502 the direction is the port,
  as before. Elsewhere the session remembers which packet direction is
  the request's, first from a definite PDU shape (an exception, a
  non-length-6 read response, or a write-multiple request or response),
  then from the service/ephemeral port pair, then from the session's
  opening direction. Later definite evidence that contradicts the first
  inference flips it; function codes 5 and 6 echo the same fields in
  both directions and need no distinction. In the harness's direct
  packet tests, which have no TCP session, the PDU shape is the
  fallback. `transaction_id`, `protocol_id`, `length` and `unit_id` are
  the MBAP header (implementation guide section 3.1). `function_code`
  is the function code without the 0x80 exception bit, as tshark reports
  it; `exception` is that bit, and `exception_code` is present in an
  exception response. `start_address` and `quantity` are present in read
  and write-multiple requests and in the write responses that echo them;
  `write_value` is the value of function codes 5 and 6; `write_values`
  the written bytes of function codes 15 and 16 (the packed coil bits or
  the register bytes), at most one byte count.
- **One ADU at a time.** mmt-dpi has no TCP reassembly for plugins, so
  an ADU split over segments reports nothing and, when it is the first
  ADU the classifier sees, does not classify the session either; a
  segment with several ADUs reports the first one. A packet whose
  captured bytes do not hold the whole first ADU, whose protocol
  identifier is not 0, or whose MBAP length is impossible reports
  nothing. The GSBP-CP captures of #189 put each ADU in one segment.
- **Evaluation.** `skills/mmt-plugin-generator/scripts/pcap_eval.py`
  passed against tshark on all four public GSBP-CP captures of #189
  (Modbus/TCP on port 5020): every expected payload frame was classified
  (S0 63298/63298, S1 15890/15890, S3 5460/5460 and S4 6862/6862), every
  compared MBAP, function, exception-code, address and quantity field
  agreed with tshark, and no frame outside the port-5020 scope was
  classified. tshark ran with `tcp.port==5020` decoded as `mbtcp` and
  its Modbus/TCP port preference set to 5020 so it populated the PDU
  fields. On the port-502 cyberlab and public traces of #183 the packet counts,
  attribute values and tshark drift were unchanged from `main`; on the
  MQTT and S7comm controls the new classifier reported zero Modbus
  packets. The run notes are in the pull request, not in
  the repository.

Its packet tests cover a Read Holding Registers request and response, a
Write Single Register request, an exception response, and Write Multiple
Coils and Write Multiple Registers requests and responses. Its session
tests cover a port-5020 request/response exchange (including the
direction-ambiguous length-6 read response) and non-Modbus payloads on
the same port. They do not cover a segmented ADU (not
reassembled, above), a segment with several ADUs (the first is reported)
or broadcast unit identifier 0.

## PostgreSQL

Not a port: the corpus has no PostgreSQL model. `mmt-plugin init
postgresql_example --id 951 --parent tcp` made the project; then
`plugin.yaml` got the attributes and session context, and
`src/postgresql_example_impl.c` their hooks and the parent registration.
PostgreSQL 17 documentation chapter 55 (Frontend/Backend Protocol) is the
specification the messages, packet tests, session tests and synthetic
captures are packed from.

| example | label | id | parent | what it reports |
|---|---|---|---|---|
| `postgresql` | `postgresql_example` | 951 | `tcp`, PostgreSQL wire content on any port (hook) | the first complete message that ends in a segment (type, length and count), startup `user` and `database`, whether an SSLRequest was seen, authentication method and result, ErrorResponse SQLSTATE and class, a simple query's leading keyword only, CopyOutResponse and CopyData byte counts, and CommandComplete's tag and row count |

Every attribute is a hook, without an offset: a PostgreSQL message may
span TCP segments and several may share one, so where its fields are
depends on the stream, which no `plugin.yaml` expression can read. The id
951 is free in the third-party range, below the ports' 976-993.

- **Classification.** The hook registers the classifier above TCP at
  weight 4, before mmt-dpi's built-in PostgreSQL classifier (weight 40);
  the built-in protocol and its registration are unchanged. A segment
  claims its session only on conservative wire evidence: a complete
  SSLRequest or GSSENCRequest, a complete protocol-3 startup packet with
  a `user` parameter and well-formed NUL-terminated parameters, or a
  typed-message stream with at least one structurally strong complete
  message or at least two complete consistent typed messages. No port
  list is needed: port 5432 and non-standard ports are treated the same.
  The negative control below keeps HTTP, SSH, TLS, Modbus, MQTT and a
  lone empty-CopyData-shaped binary stream out even though some of their
  length bytes can look plausible in isolation.
- **Stream state.** After classification the session keeps each
  direction's next TCP sequence number and the bytes of the message being
  received (at most 16384). A retransmitted segment reports nothing; a
  gap drops the partial message before it. A segment reports the first
  complete message that ends in it and `message_count` counts every
  complete message that ends there. CopyData is counted as its payload
  bytes arrive, so a multi-thousand-row COPY stream split over segments
  still has correct `copy_bytes` and cumulative `copy_total_bytes`.
  A capture-truncated segment (fewer bytes captured than the IP length
  says were on the wire) is accounted by positions, never parsed at a
  wrong offset: bytes missing inside the current message are dropped
  within it, so the stream stays aligned and their CopyData positions
  count as wire bytes; bytes missing anywhere else lose the direction.
  A message incomplete that way is parsed only up to its contiguous
  captured prefix (as it already is past the 16384-byte buffer), and a
  body-derived string is reported only when it is provably complete
  within those bytes: a CommandComplete tag and its row count only with
  the tag's NUL terminator, a query keyword only with the byte that ends
  it — a prefix cut short inside either is reported as nothing, never
  as a shorter value. Authentication state also interprets a frontend
  `p` message as a password, SASLInitialResponse or SASLResponse, as the
  protocol makes that type byte contextual.
- **Attributes and privacy.** `ssl_request` is a session fact: once the
  negotiation is known it is reported on later packets too (1 after an
  SSLRequest, 0 after a cleartext startup without one). `auth_type` is
  the numeric PostgreSQL authentication code; `auth_method` is a short
  normalized name (`md5`, `cleartext`, `scram-sha-256`). `auth_result` is
  `AuthenticationOk` (only the authentication request whose code is 0 —
  AuthenticationSASLFinal ends the SASL exchange, not the authentication)
  or `ErrorResponse`, and the failure is reported only with evidence of
  authentication: the session is in its startup phase (it never is for a
  session joined midstream, unless one of its authentication requests is
  seen), or the error's SQLSTATE class is 28, the authentication-specific
  one; an ordinary query's error is never an authentication result. An
  ErrorResponse also exposes
  `sqlstate` (for example `28P01`) and `sqlstate_class` (`28`). A simple
  query exports only `query_keyword`: the first SQL keyword, plus a fixed
  object keyword for CREATE, ALTER and DROP (`CREATE ROLE`, for example).
  Identifiers, literals, passwords, query parameters and the remainder of
  the query text are never copied into an attribute. This privacy limit
  is deliberate and is why the capture evaluation accepts the documented
  `query_keyword` drift from tshark's full `pgsql.query` field.
- **Packet and session tests.** `tests/*.yaml` covers SSLRequest,
  startup parameters, MD5 and SCRAM authentication requests,
  AuthenticationOk, a 28P01 authentication failure, SELECT and CREATE
  ROLE keyword extraction, CopyOutResponse, CopyData, and CommandComplete
  row counts. `tests/session-md5-auth.yaml` covers TLS refusal, MD5
  login and several messages sharing one segment on non-standard port
  55432. `tests/session-copy-create-role.yaml` covers cleartext startup,
  COPY data and a CREATE ROLE query split across TCP segments.
  `tests/session-scram-success.yaml` and `tests/session-scram-failure.yaml`
  cover a successful SCRAM-SHA-256 login and one ending in ErrorResponse
  28P01. `tests/session-gssapi-first.yaml` covers a session whose very
  first bytes are a GSSENCRequest refused with `N`: the startup that
  follows parses, without marking the session as an SSLRequest one.
  `tests/session-gssapi-refused.yaml` covers the same refusal after the
  SSL refusal, and `tests/session-gssapi-accepted.yaml` covers the `G`
  answer: the rest of the stream is opaque, even bytes shaped like a
  query. `tests/session-midstream-describe.yaml` covers a midstream
  session whose first claimed packet is a frontend Describe of a named
  portal: the exact message shape, not its length, decides the session's
  direction (a backend DataRow of the same length must not claim it).
  `tests/session-midstream-execute.yaml` covers a midstream session whose
  first claimed packet is a valid frontend Execute: it must not be
  direction-inverted into a backend ErrorResponse.
  `tests/session-midstream-command-complete.yaml` covers the converse: a
  backend CommandComplete of START TRANSACTION must not be read as a
  frontend Close merely because the type letter and C-string shape overlap.
  `tests/session-midstream-error.yaml` covers a session joined midstream
  whose ordinary query ErrorResponse (42P01) is not an authentication
  result, and `tests/session-scram-final-error.yaml` covers an
  AuthenticationSASLFinal that is not AuthenticationOk: the ErrorResponse
  28P01 after it is the authentication's failure.
- **Synthetic captures and tshark.** `tests/make_pcaps.py` (stdlib only)
  deterministically writes the five committed captures in
  `tests/pcaps/`; no recorded traffic is used. `tests/check_pcaps.sh`
  first checks that regeneration is byte-for-byte stable, builds the
  plugin against `MMT_BASE`, and runs
  `skills/mmt-plugin-generator/scripts/pcap_eval.py`. On this change it
  passed: `postgresql-md5-copy.pcap` (TLS refused, MD5 login, SELECT,
  COPY TO STDOUT of 1,000 rows, CREATE ROLE) classified 27/27 expected
  frames, with 19/19 message lengths, 2/2 authentication types, 1/1
  startup user and 3/3 command tags agreeing with tshark; only the
  intentional full-query/keyword drift is accepted. The COPY stream
  totals 13,893 CopyData payload bytes and the COPY completion row count
  is 1,000. `postgresql-scram-auth.pcap` (successful SCRAM login and a
  failed login) classified 17/17 expected frames, with 15/15 message
  lengths, 5/5 authentication types, 2/2 startup users and the 28P01
  SQLSTATE agreeing. `postgresql-truncated-copy.pcap` is the MD5/COPY
  scenario with one COPY segment capture-truncated (600 of its 997
  payload bytes captured, the hole inside one CopyData message): the
  stream must stay aligned across it — the COPY 1000 completion is read,
  the copy byte count reaches the stream's whole 13,893 payload bytes
  and the CREATE ROLE after it still completes — which
  `tests/unit/examples/test_sdk.py`'s
  `test_postgresql_copy_reassembly_survives_a_capture_truncated_segment`
  checks (tshark is no reference there: its own reassembly breaks on the
  same hole). `postgresql-holed-messages.pcap` puts two capture holes
  inside non-CopyData messages: one frame is capture-truncated inside a
  simple query's leading keyword (the wire keyword is SELECT, the
  capture keeps only SEL of it), one inside a CommandComplete's row
  digits (the wire tag is COPY 1000, the capture keeps only COPY 10 of
  it, neither the rest of the digits nor the NUL). Neither message's
  body-derived strings may be reported — never the shorter prefix —
  while the complete messages past the holes are still read, which
  `tests/unit/examples/test_sdk.py`'s
  `test_postgresql_holed_messages_report_no_unproven_strings` checks.
  `negative-controls.pcap` adds a two-packet positive
  control around representative HTTP, SSH, TLS, Modbus and MQTT streams
  and a binary stream whose only payload is exactly empty-CopyData-shaped
  bytes: both positive packets classified and no negative packet became
  PostgreSQL. Run it with:

  ```
  MMT_BASE=<private prefix> bash examples/postgresql/tests/check_pcaps.sh
  ```

Its limitations are the example's documented scope: cleartext PostgreSQL
only (an accepted SSL or GSSAPI encryption response makes the rest of the
stream opaque), messages longer than 16384 bytes are read only from their
first bytes, after a sequence gap the partial message is dropped rather
than resynchronized, and the extended query protocol's row values are not
decoded. Query text beyond the leading keyword is never exported by
design.

## Kafka

Not a port: the corpus has no Kafka model. `mmt-plugin init
kafka_example --id 952 --parent tcp` made the project; then
`plugin.yaml` got the attributes and session context, and
`src/kafka_example_impl.c` their hooks and the parent registration. The
Apache Kafka protocol guide ("The Network" and the per-API message
schemas) is the specification the frames, packet tests, session tests
and synthetic captures are packed from.

| example | label | id | parent | what it reports |
|---|---|---|---|---|
| `kafka` | `kafka_example` | 952 | `tcp`, Kafka wire content on any port (hook) | the first complete frame that ends in a segment (request or response, declared length and frame count), request api key/name/version, correlation id, client id, declared topic count and first 3 topic names of Produce/Fetch/Metadata/OffsetCommit/OffsetFetch requests, and the response's first error code |

Every attribute is a hook, without an offset: a Kafka frame may span TCP
segments and several may share one, and a response carries no api key at
all — its context exists only through correlation — so no `plugin.yaml`
expression can read any of it. The id 952 is free in the third-party
range, below the ports' 976-993.

- **Wire format.** A frame is a big-endian int32 length prefix (not
  counting itself), then the message. A request header v0/v1 is
  api_key:int16, api_version:int16, correlation_id:int32 and a nullable
  client id (int16 length, -1 for null); a request header v2 (KIP-482
  flexible versions) appends a tagged buffer and switches the body's
  strings, arrays and bytes to compact unsigned-varint encodings. A
  response header v0 is the correlation id alone; a response header v1
  (the flexible versions) adds a tagged buffer — except ApiVersions,
  which keeps header v0 on every version (KIP-511). The supported api
  keys and versions (#201 extends #193's non-flexible ranges):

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

- **Classification.** The hook registers the classifier above TCP at
  weight 4, before mmt-dpi's built-in dissectors, as the other stream
  examples. A segment claims its session only on request-shaped wire
  evidence: a complete first frame whose declared length is in range
  (10 to 100 MiB, Kafka's default socket.request.max.bytes), whose api
  key and version are in the supported ranges above, whose client id is
  plausible printable ASCII, and whose request body parses strictly to
  the last byte under that key and version's exact schema — legacy or
  compact lengths, nested tagged buffers included; a truncated,
  malformed or over-long frame, a trailing byte and an unsupported api
  key all fail. Port 9092 is not trusted: wire content alone decides,
  on any TCP port. A lone response-shaped first frame is not enough to
  claim a session.
- **Stream state.** After classification the session keeps each
  direction's next TCP sequence number, the bytes of the frame being
  received (at most 16384) and a pending-request table of at most 64
  entries keyed by correlation id. A retransmitted segment reports
  nothing; a gap desynchronizes the direction. A segment reports
  the first complete frame that ends in it and `frame_count` counts
  every complete frame that ends there. A sequence gap or a
  capture-truncated segment desynchronizes the direction: where the
  next frame starts is not provable, so nothing past the hole is
  parsed.
- **Correlation.** Each complete request pushes its correlation id,
  api key and version onto the pending table. A response takes the
  pending entry its correlation id matches — one to one, so a used
  match is spent — and reports that request's api key, name and version
  plus the response's first error code in wire order (Produce,
  OffsetCommit and Fetch v0-6: the first partition error across the
  topic entries; Fetch v7+: the session-level error, which precedes the
  partitions; OffsetFetch: the first partition error, or the enclosing
  top-level/group error only when no earlier partition error exists;
  Metadata: the first topic's; the group APIs and FindCoordinator: the
  top-level error; ApiVersions: the response's own). The response
  header's tagged buffer is skipped
  before the error field — except ApiVersions, which keeps response
  header v0. An unmatched response reports only its direction, type,
  declared length and correlation id — no request context and no error
  code, because the error code's position depends on the request's api
  key and version.
- **Topics.** `topic_count` is the request's declared array size
  (absent for a null "all topics" array); `topics` is the first 3
  names, comma-separated, at most 63 bytes, each copied only when
  completely within the contiguous bytes. Fetch v13+ addresses topics
  by 16-byte uuid, not name — `topics` is absent there (the count still
  reports the array size). Message payloads beyond the header, topic
  names and the error code are never exported.
- **Evaluation.** `examples/kafka/tests/make_pcaps.py` (stdlib only)
  generates four deterministic synthetic captures: an ApiVersions /
  Produce / Fetch / Metadata exchange on non-standard port 29092 with
  the Produce request split just inside its body, a flexible-version
  consumer-group exchange (ApiVersions v4, JoinGroup, SyncGroup,
  OffsetFetch, Produce v11, Fetch v17, OffsetCommit v9, Heartbeat, a
  Metadata v12 error and LeaveGroup — the api versions a Kafka 3.9.1
  client speaks — plus FindCoordinator v3, kept there only to cover the
  pre-array request shape although the client negotiates v6), a
  Metadata error response
  (UNKNOWN_TOPIC_OR_PARTITION, code 3), and a negative-control capture
  carrying HTTP, SSH, TLS, Modbus and MQTT streams, a well-formed but
  unsupported request (DescribeConfigs, api_key 32) on port 9092
  itself, an orphan response, a truncated flexible FetchRequest and one
  whose compact topics count is an unterminated varint — and a small
  positive Kafka control on the evaluation port.
  `examples/kafka/tests/record_pcaps.sh` reproduces the real check:
  containers named `sa-k-*` run an
  `apache/kafka:3.9.1@sha256:4ceccc577f03f51f6af8dbfda55194d0d892f4fa7913ffbded567ce3895622ed`
  broker, a console producer and a consumer group while a pinned
  netshoot image captures the traffic; the committed
  `examples/kafka/tests/recorded/kafka-lab.pcap` (sha256 and provenance
  in `recorded/manifest.json`, re-verified by `validate_recorded.py`)
  carries every supported api the client speaks, including the Metadata
  error for a missing topic. `check_pcaps.sh` verifies the committed
  synthetic captures are byte-for-byte reproducible, builds the plugin
  and compares fields against `kafka`-decoded frames
  (`--decode-as tcp.port==29092,kafka`), and `check_tshark_fields.py`
  then checks no in-scope Kafka frame is malformed and that the requests'
  api key, version, correlation id, client id, declared length and full
  topic list and the responses' api key, correlation id, declared
  length and first error code match tshark's. In the synthetic flexible
  session, tshark 4.6.9 does not correlate the Produce v11 response
  (frame 15), so only that frame's api key and error code are excluded;
  every other response error code must match exactly. The recorded lab
  capture's ListOffsets (2), InitProducerId (22) and OffsetForLeaderEpoch
  (23) traffic is outside the supported set:
  `check_tshark_fields.py --supported-keys` filters it out by the api key
  tshark decoded, while every frame of the supported keys is compared,
  supported malformed frames fail and supported response error codes —
  including the Metadata error 3 — must match exactly. tshark is
  required: the differential comparisons are the check. Run it with:

  ```
  MMT_BASE=<private prefix> bash examples/kafka/tests/check_pcaps.sh
  ```

Its limitations are the example's documented scope: only the api keys
and versions in the table above (a frame for another api — ListOffsets,
InitProducerId, OffsetForLeaderEpoch and the rest — is not classified),
frames longer than 16384 bytes are read only from their first bytes, a
sequence gap desynchronizes its direction rather than resynchronizing,
and at most 64 unanswered requests are remembered (the oldest is evicted past
that). A session joined mid-conversation only reports a request-shaped
first frame.

## WebSocket

Not a port: the corpus has no WebSocket model. `mmt-plugin init
websocket_example --id 992 --parent tcp` made the project; then
`plugin.yaml` got the attributes and `session_context`, and
`src/websocket_example_impl.c` its hooks. The packet tests are the
examples of RFC 6455 sections 1.2, 4.4 and 5.7, and a close frame of
section 5.5.1 (`tests/*.yaml`, each value with its section).

| example | label | id | parent | what it reports |
|---|---|---|---|---|
| `websocket` | `websocket_example` | 992 | `tcp`, any port, from the opening handshake (hook) | the handshake's fields; per segment, the first frame's header, its unmasked payload (or a compressed message inflated, permessage-deflate), the number of frames, the bytes of an earlier frame |

Every attribute is a hook, without an offset: where a frame starts in a
segment depends on the session (the handshake before it, a frame begun in
an earlier segment), which no `plugin.yaml` expression can read.

- **Classification.** A TCP segment that starts with `GET ` and has an
  `Upgrade` field with the token `websocket` (RFC 6455 section 4.1), or an
  `HTTP/1.x 101` answer with it (a capture without the request), claims
  the session above TCP, on any port, at weight 5 (mmt-dpi's HTTP is at
  20). Plain HTTP is left to mmt-dpi.
- **Attributes.** `handshake` is 1 on the request (`key`, `subprotocol`:
  the client's list as written), 2 on the answer (`status_code`, `accept`,
  `subprotocol`: the server's choice), 0 on frame data. A segment reports
  the first frame whose header ends in it (`fin`, `rsv1`-`rsv3`, `opcode`,
  `mask`, `payload_len` up to 2^63 - 1, `masking_key`, `payload_offset`
  from the segment's first byte, `payload`: its bytes in the segment,
  unmasked, at most 1024, `close_code`, `message_opcode`: the first
  fragment's opcode on a continuation frame), `frame_count` (frames whose
  header ends in the segment) and `carried_len` (bytes at its start of a
  frame whose header ended earlier, 0 when it starts with a header). A
  header split across segments counts in the segment where it ends. On
  frames, `subprotocol` is the one the 101 answer selected. A pure ACK, a retransmission, client data before the
  answer and anything after a refused upgrade (a status other than 101)
  report nothing. `payload_inflated` says what `payload` carries
  (permessage-deflate, below), absent with it: 1, `payload` is the message
  inflated (RFC 7692 section 7.2.2), its frames all in the segment or
  collected over earlier ones: the compressed message that ended in the
  segment (the first, when several did), at most 1024 bytes, even in a
  segment without a frame header (the frame fields still describe the
  first frame, whatever message it belongs to); 0, `payload` is the first
  frame's bytes as sent, its message plain (RSV1 0 on its first frame,
  section 6); 2, `payload` is compressed bytes not inflated (the message
  ends in a later segment, or did not inflate: a distance past the history
  the window holds, RFC 1951 section 3.2, a corrupt or too long message),
  or bytes of a message whose first frame was not seen, unless the answer
  negotiated no extension (then nothing is compressed, and they are 0).
- **permessage-deflate** (RFC 7692, #107). The 101 answer's
  `Sec-WebSocket-Extensions` fields (every one, at any length, in the
  answer's first segment or the next) decide (section 7.1):
  `permessage-deflate` with `server_no_context_takeover`,
  `client_no_context_takeover` (no value), `server_max_window_bits` and
  `client_max_window_bits` (8 to 15), each at most once, inflates; the
  `server_*` parameters are the server's messages', `client_*` the
  client's. Any other extension or parameter, a value out of range or a
  parameter twice, and the session inflates nothing (every compressed
  frame reports 2). A message is compressed when its first frame has RSV1
  (section 6). Each direction collects a compressed message's payload,
  unmasked, over its frames and segments (continuation frames, the bytes of
  a frame begun in an earlier segment), up to 64 KiB
  (`WS_INFLATE_IN_MAX`, a buffer grown as needed), and inflates it at its
  last frame with `00 00 ff ff` appended (section 7.2.2), to at most 1 MiB
  (`WS_INFLATE_OUT_MAX`), through the direction's 32 KiB window (context
  takeover, section 7.2.3.2; emptied before each message under
  `*_no_context_takeover`, section 7.1.1; a 32 KiB window decodes any
  window bits). The buffers and the window are allocated at the
  direction's first compressed message and freed with the session.
  `src/ws_inflate.c` is the decoder (RFC 1951: stored, fixed and dynamic
  Huffman blocks), the same file in `examples/ocpp/src/`
  (`tests/unit/examples/test_examples.py` checks that the two copies are
  identical). It never builds output from history it did not see: a byte
  missing inside a compressed message (lost, past the capture's end, a
  header lost and the parse started again) drops that message and empties
  the window, and so does a missing byte between messages, a message
  that does not inflate or one longer than the caps. The messages after
  are inflated when they are self-contained; the others report 2: no
  message rather than a wrong one. A session joined after the handshake
  (no answer seen) inflates the same way, context takeover assumed, from
  an empty window. Without a session, a compressed message whose frames
  are all in the segment is inflated from an empty window, to at most 64
  KiB (`WS_INFLATE_ALONE_MAX`).
- **State.** mmt-dpi has no TCP reassembly for plugins. Per direction, the
  session data keeps the next sequence number, the bytes the current frame
  still owes, a split header and the message in progress. A retransmitted
  segment reports nothing (the new bytes after an overlap are parsed);
  after lost bytes the parse stays in step when they were the current
  frame's payload; otherwise (a header was lost) it starts again at the
  first segment that starts with a whole valid frame header (RSV2 and RSV3
  0, a defined opcode, a control frame with FIN set and at most 125
  bytes), and the segments before it, which start inside a frame, report
  no frame (#104). The segment ends where the IP length says, so Ethernet
  padding is not parsed. Without a session (the harness's packets behind
  Ethernet), a segment is parsed alone.
- **Session timeout.** The state lives as long as mmt-dpi's session, which
  ends after a silence: 60 s by default, the long timeout (600 s, as
  mmt-dpi's HTTP gives an HTTP session) for the sessions this plugin
  claims (`set_session_timeout_delay()`). A WebSocket connection is often
  idle for longer than a minute; after mmt-dpi ends a session, the next
  segment opens a new one, mid-stream, which this plugin does not claim
  (no handshake) (#104).
- **Children** (#96, mmt-dpi 1.11.0). `plugin.yaml` sets
  `process_claimed_layer`, so TCP processes this layer from the packet
  that claims the session, and mmt-dpi tries the protocols attached under
  it there, from the opening handshake on: `ocpp_example` (below, "OCPP
  1.6-J") claims a session whose handshake offers `ocpp1.6`, at this
  layer's first byte; the other sessions stay here.
- **Where it runs in mmt-dpi 1.11.0** (checked empirically, and kept by the
  session tests, `tests/session-*.yaml`): while TCP classifies the
  session, mmt-dpi calls the session's owner, this classification
  function, directly on every packet, pure ACKs included, and it parses
  the segment without classifying it again (that would be an update, which
  calls `session_data_init` again). With `process_claimed_layer`, the
  layer's session data hooks run on those packets too: `session_data_init`
  keeps the state the classification created, and `session_data_analysis`
  finds the packet parsed. (On mmt-dpi 1.10.2, TCP stops a packet at a
  layer a plugin classified, above, "Through the parent", so the hooks run
  only after 40 packets of a session its own detection did not identify,
  when TCP stops classifying it.) Each packet is parsed once.

The session tests (`tests/session-*.yaml`, #99: `mmt-plugin test` builds
the TCP frames, handshake, sequence numbers, checksums, Ethernet padding)
run on port 8080 and check every attribute of every packet: the handshake, masked and unmasked frames, two
frames in a segment, a fragmented message, a 16-bit frame over two
segments, a split header, a retransmission, lost payload bytes, a lost
frame header, close frames, more than 40 packets, a refused upgrade, plain
HTTP, a capture that starts at the answer, an answer's header block over
two segments, and a session idle for 70 s; and permessage-deflate
(`tests/session-deflate-*.yaml`, #107): compressed messages each way,
masked and not, context takeover (two messages in a segment, a
back-reference 32 424 bytes away after the window wrapped), both and one
`*_no_context_takeover`, window bits in a field over 63 bytes in the
answer's second segment, an unknown extension or parameter and bits out of
range (nothing inflated), no extension at all, a fragmented message, a
frame over two segments, a message's end then a ping, lost messages, lost
bytes inside a frame, a lost first fragment, dynamic Huffman codes and a
message that inflates past 1 MiB; with and without the sanitizers, then
corrupted and cut short. The packet tests `tests/deflate-*.yaml` are RFC
7692 section 7.2.3's examples, each in one segment.

Not covered, or open:

- Out-of-order segments are not reordered: after a gap the parse goes on
  as after lost bytes, and the late segment is then a retransmission. A header field line split across segments is lost; only
  the first segment of the request is read.
- Extensions other than `permessage-deflate` (RFC 6455 section 9): `rsv1`
  is reported, the payload is not inflated. A compressed message is not
  inflated (2) when a byte of it, or the history it refers to, was not
  seen, or when it is over the caps (above): it is a message missing,
  never a wrong one.
- A refused upgrade keeps the session as `WEBSOCKET_EXAMPLE` with nothing
  to report: this plugin gives no session back.
- When mmt-dpi's HTTP claims a session first (an Upgrade request after
  other HTTP requests in the same session), or another plugin does (a
  weight below 5), the session is not WebSocket here: once a session is
  classified, mmt-dpi calls only its owner. Handing an Upgrade session
  from HTTP to a plugin is not done here.
- Checking it against real captures (the Zenodo datasets of #40) is a
  manual run, not CI. The run of #39 (counts against tshark, measured
  again after #104) is in
  [`docs/use-cases/websocket-ocpp.md`](../docs/use-cases/websocket-ocpp.md).

## OCPP 1.6-J

Not a port either: `mmt-plugin init ocpp_example --id 993 --parent tcp`
made the project; then `plugin.yaml` got the attributes and
`session_context`, and `src/ocpp_example_impl.c` its hooks. OCPP 1.6-J is
OCPP 1.6 over WebSocket: the OCPP-J 1.6 specification (Open Charge
Alliance) gives the handshake (section 3) and the messages, JSON arrays
in text frames (section 4); OCPP 1.6 gives their payloads (section 6) and
types (section 7). The packet tests are messages of those sections in
WebSocket frames (`tests/*.yaml`, each value with its section).

| example | label | id | parent | what it reports |
|---|---|---|---|---|
| `ocpp` | `ocpp_example` | 993 | `websocket_example`, from an opening handshake offering `ocpp1.6`; `tcp`, any port, a session joined after its handshake (both in the hook) | per segment, the first OCPP-J message completed in it (compressed ones inflated): its type, UniqueId, action (on an answer, its CALL's), error code and description, payload, typed fields; the number of messages |

`ocpp_example` is a child of `websocket_example` (#96): it pins the SDK
profile 1.11.0, its `plugins` names `../websocket`, and its hook attaches
it under `websocket_example` with
`register_classification_function_with_parent_protocol_deferred()`
(`mmtp_ocpp_example.so` loads before `mmtp_websocket_example.so`, so
`validate`'s `load-order` is a warning). A session whose handshake
offers `ocpp1.6` is `tcp.websocket_example.ocpp_example`, both layers
starting at the TCP payload (`next.offset` 0). The hook also attaches it
directly above TCP, at weight 6 (after `websocket_example`'s 5, before
mmt-dpi's HTTP's 20), for a session joined after its handshake, which
WebSocket does not claim. mmt-dpi gives a child no access to its parent's
state, so it parses the WebSocket framing itself either way, with
`websocket_example`'s code for it (the handshake, the frame header, the
unmasking, the TCP state), trimmed.

- **Classification.** Under `websocket_example`, a handshake segment of
  a session WebSocket owns: the client's opening handshake, a GET with
  `Upgrade: websocket` whose `Sec-WebSocket-Protocol` offers the token
  `ocpp1.6` (OCPP-J 1.6 section 3.1.2; case-sensitive), on any port, or a
  101 answer that selects `ocpp1.6` (a capture without the request). Any
  other WebSocket session stays `websocket_example`, whatever its frames
  look like: a frame never claims a session there. mmt-dpi keeps a layer's
  classification for the session, so the decision cannot wait for the
  answer. Directly above TCP, a session WebSocket did not claim, joined
  after its handshake: a segment that starts with an unfragmented text frame holding an OCPP-J
  message (`[`, then 2, 3 or 4, then `,`, then a complete string, with
  JSON whitespace around them) claims it. A
  compressed text frame (RSV1) claims it only when the whole frame is in
  the segment and its first 64 bytes, inflated from an empty window (from
  at most 512 bytes of the frame), start with that shape up to the
  string's opening quote; a compressed frame that is not OCPP-J (another
  JSON text, bytes that are not DEFLATE data) or ends in a later segment
  claims nothing.
- **Attributes.** A segment reports the first OCPP-J message completed in
  it, in the order of its bytes: an uncompressed one where its frame
  header ends, parsed from the frame's bytes in the segment, unmasked; a
  compressed one (permessage-deflate, below) where its last frame ends,
  parsed from the whole message inflated. `message_type_id` (2 CALL, 3 CALLRESULT, 4 CALLERROR),
  `unique_id`, `action` (a CALL's Action; on a CALLRESULT or CALLERROR,
  the Action of the CALL it answers, absent when that CALL was not seen),
  `error_code` and `error_description` (CALLERROR), `payload` (the Payload,
  or a CALLERROR's errorDetails, as sent or as inflated), and
  `message_count`, the OCPP-J messages completed in the segment, of both
  kinds. The typed fields come
  from a CALL's payload, at their place in it, never from a key found
  anywhere: `connector_id`, the top-level `connectorId`; `id_tag`, the
  top-level `idTag` of Authorize, StartTransaction and
  RemoteStartTransaction; `charging_limit_x10` and `charging_rate_unit`,
  the first `chargingSchedulePeriod`'s `limit` and the
  `chargingRateUnit` (`A` or `W`) of SetChargingProfile's
  `csChargingProfiles.chargingSchedule` or RemoteStartTransaction's
  `chargingProfile.chargingSchedule`. A limit has at most one fractional
  digit (OCPP 1.6 section 7.14), so it is in tenths of the unit: 110005
  for 11000.5 W; more digits are cut (rounded toward zero), and a
  negative limit or one with an exponent is not reported. Strings are the
  bytes between the quotes as sent (escapes not decoded), at most the
  first 63 (`MMT_STRING_DATA`); `payload` at most the first 1024
  (`MMT_BINARY_VAR_DATA`). The handshake, a pure ACK, a retransmission and
  a frame that is not an OCPP-J message (a ping, `[5,...`, `[2,3]`)
  report nothing.
- **Links.** Per session, the CALLs not answered yet, by direction and
  UniqueId (OCPP-J 1.6 section 4.1.4), at most 16, the oldest dropped
  first: a CALLRESULT or CALLERROR takes the action of the CALL sent the
  other way with its UniqueId, and removes it. Both sides may use the
  same UniqueId at once. A UniqueId over 36 bytes, the specification's
  maximum, is not kept, so its answer has no action. Without a session
  (the harness's packets), nothing is linked, so the packet tests'
  answers have no action; the session tests check the links.
- **State and where it runs** are `websocket_example`'s (above): the TCP
  sequence numbers per direction, a frame over segments, a split header,
  the parse starting again after a lost header, the segment's end at the
  IP length, mmt-dpi's long session timeout (so a CALL retransmitted after
  minutes of silence is still a retransmission, #104). Directly above TCP,
  mmt-dpi calls the classification function, then after 40 packets the
  session data hooks; under `websocket_example`, the classification
  function claims the session and parses that packet, then the session
  data hooks run on every packet (and mmt-dpi calls the function, the
  owner, too). Each packet is parsed once, with TCP found below this layer
  or below WebSocket.
- **permessage-deflate** (RFC 7692, #107) is `websocket_example`'s
  (above), with the same decoder, `src/ws_inflate.c`: the answer's
  `Sec-WebSocket-Extensions` decide, per direction (in the answer's first
  segment or the next); an extension or parameter this plugin does not
  know, and a compressed message is no OCPP-J message. Each direction
  collects a compressed message (up to 64 KiB, `OC_INFLATE_IN_MAX`) over its
  frames and segments and inflates it at its last frame (up to 1 MiB,
  `OC_INFLATE_OUT_MAX`) into its own buffer, which the next message reuses
  (grown to the largest message; when it was too small, the window gets
  its history back and the message is decoded again); a text message is
  then parsed like an uncompressed one, linked to its CALL the same way,
  and its first 1024 payload bytes are copied into the segment's view for
  `payload`. The window and the buffers are allocated at the direction's
  first compressed message and freed with the session. A byte missing inside a
  compressed message or between messages (lost, past the capture's end, a
  header lost and the parse started again), a message that does not
  inflate or one over the caps: that message is not reported and the
  window is emptied, so the messages after are reported only when they are
  self-contained, never a message built from bytes the plugin did not see.
  A session claimed without its handshake (on a frame, or joined by
  `session_data_init`) treats RSV1 as permessage-deflate, context takeover
  assumed, from an empty window. Without a session (the harness's packet
  tests) a compressed message is not inflated, and nothing is allocated:
  it reports nothing.

Its session tests (`tests/session-*.yaml`, #99) run TCP sessions through
it, through `websocket_example:offset=0` when WebSocket claims the session
(a handshake or a 101 answer; on port 80, the port of `websocket`'s
packet test through `tcp`) and through `tcp:dport=9000` otherwise (a
capture that starts after the handshake, plain HTTP), and check every
attribute of every packet: CALL then
CALLRESULT and CALLERROR with their action, an answer seen twice, from
the CALL's own side or for an unknown UniqueId, the same UniqueId sent by
both sides, two messages in a segment, the typed fields, a decoy
`connectorId` in a string and a nested object, an escaped quote in a
UniqueId, UniqueIds of 36 and 40 bytes, a frame over two segments, a
ping, more than 40 packets, more than 16 CALLs waiting, an answer
selecting `ocpp2.0.1`, a refused upgrade, a chat WebSocket session, an
`OCPP1.6` offer and plain HTTP (none of them claimed), a capture that
starts after the handshake or at the answer, an answer's header block
over two segments, a CALL retransmitted after 70 s of silence and a lost
frame header; and permessage-deflate (`tests/session-deflate-*.yaml`,
#107): a compressed CALL and its CALLRESULT linked, its payload the plain
text, two Heartbeats whose second refers to the first (context takeover),
both `*_no_context_takeover` with window bits in the answer's second
segment, `server_no_context_takeover` alone (the server's messages only),
an unknown parameter (nothing inflated), a lost message and lost
bytes inside a frame then a message that refers to them (not reported)
and a self-contained one (reported), a lost first fragment, a message over
two segments (reported in the second), a segment with the end of one
message, a whole one and the start of a third, a RemoteStartTransaction
with dynamic Huffman codes and its typed fields, and a capture that starts
after the handshake, claimed on a compressed CALL, or not claimed by
compressed frames that are not OCPP-J; with and without the sanitizers,
then corrupted and cut short. `tests/unit/examples/test_sdk.py` also loads `mmtp_ocpp_example.so` and
`mmtp_websocket_example.so` in one plugin directory: the `ocpp1.6`
session is `OCPP_EXAMPLE` above `WEBSOCKET_EXAMPLE`, the chat session
`WEBSOCKET_EXAMPLE`, all at the TCP payload.

mmt-security rules on these attributes are in that repository:
`230.ocpp_heartbeat_flood.xml` (a Heartbeat flood from one charge point)
and `231.ocpp_charging_limit.xml` (a SetChargingProfile limit above the
site maximum), proposed in
[Montimage/mmt-security#25](https://github.com/Montimage/mmt-security/pull/25)
(#97). They name the protocol `OCPP_EXAMPLE`, the registered name (the
label upper-cased), and need an mmt-security built with this plugin
installed: the user guide,
[Use the plugin in mmt-security rules](../docs/user-guide.md#use-the-plugin-in-mmt-security-rules).

Not covered, or open:

- It needs `websocket_example` loaded with it, on mmt-dpi 1.11.0 or
  newer: its registration under `websocket_example` is deferred, and
  mmt-dpi's `init_extraction()` fails when no plugin registers that
  protocol. Directly above TCP it covers only a session joined after its
  handshake.
- A request whose `Sec-WebSocket-Protocol` line is in its second TCP
  segment is not claimed (only the first segment of the request is read,
  as for `websocket_example`); neither is one after other HTTP requests in
  the session, which mmt-dpi's HTTP has claimed.
- A 101 answer that selects another subprotocol (or none), or a refused
  upgrade, keeps the session as `OCPP_EXAMPLE` with nothing to report:
  this plugin gives no session back.
- One message is described per segment (`message_count` counts the
  others, which are linked too). A message is read from its first frame,
  in the segment where that frame's header ends: continuation frames and
  the bytes of a frame in later segments are not reassembled, so a field
  after them is not reported. A compressed message is reassembled (it
  must be, to inflate) and reported where it ends; one that cannot be
  inflated (a byte or the history it refers to not seen, over the caps,
  an extension not known) is not reported: a message missing, never a
  wrong one.
- Checking per-action CALL counts and links against real captures (the
  Zenodo record 14887131 of #41, against tshark) is a manual run, not CI:
  the run of #39 is in
  [`docs/use-cases/websocket-ocpp.md`](../docs/use-cases/websocket-ocpp.md)
  (and its findings in #104); the mmt-security rules on these attributes
  are in that repository, not here (above; #97).

## US26 batch 3: plugins for mmt-security rules

Written with `mmt-plugin init` for issues #178-#181: in the US26 batch 3
benchmark (security-rule-generator#91), mmt-dpi 1.10.3 exposed no field of
these protocols, so the MMT rules parsed `tcp.p_payload` or
`udp.p_payload` by hand. Each plugin but `dns_answers` (below) claims its sessions above TCP or UDP
before mmt-dpi's own dissector of the protocol (a lower weight), so, with
the plugin loaded, those sessions report the plugin's protocol and not
mmt-dpi's (`tftp`, `snmp`, `smtp`, `ldap`, `dcerpc`): a rule on
mmt-dpi's attributes of that protocol no longer sees them.
`docs/use-cases/us26-batch3.md` has the rules rewritten on the new fields
and their replay on the batch-3 traces. The packet tests' bytes are frames
of those traces (each names its file, sha256 and frame) or packed from the
RFC; the traces are not committed.

| example | label | id | parent | what it reports |
|---|---|---|---|---|
| `dns_answers` | `dns_answers_example` | 999 | none: it adds its attributes to mmt-dpi's own `dns` (hook) | on mmt-dpi's `dns`, as `dns.qname`, `dns.a_count`, ...: the first question's name, the answer section's A records (count, smallest and largest TTL, addresses) and its smallest TTL |
| `dcerpc` | `dcerpc_example` | 997 | `tcp`: port 445 (SMB2), port 135, or a bind or alter_context on any port (hook) | per segment, the first PDU: type, flags, call_id, context, opnum (a response's from its request), the interface its context was bound to (UUID, version, name, per connection and SMB2 pipe), the verifier's auth type and level; the SMB2 pipe's name; the PDU count; whether an SMB2 message is encrypted |
| `ldap` | `ldap_example` | 998 | `tcp`, port 389 or 3268 on either side (hook) | per segment, the first LDAPMessage: messageID, operation, a search's base DN, scope and RFC 4515 filter, the entry it names, the bind type and SASL mechanism, the first result code; the message count; whether the bytes are SASL-wrapped |
| `smtp` | `smtp_example` | 994 | `tcp`, port 25, 587 or 2525 on either side (hook) | per segment, the first command (verb, argument, MAIL FROM and RCPT TO addresses) and the first reply (code, enhanced status, text, the command it answers), their counts, and in message content the MIME type and file name of the first attachment |
| `snmp` | `snmp_example` | 996 | `udp`, port 161 or 162 on either side, an SNMP message (hook) | version, community, USM user, PDU type, request-id, error-status and -index, GetBulk's non-repeaters and max-repetitions, the variable bindings' count and the first name |
| `tftp` | `tftp_example` | 995 | `udp`, a request to port 69 and the transfer it opens (hook) | opcode, file name and its extension, mode, option count, block, data length, error code and message |

- **DNS answers** (RFC 1035; issue #181). Not a protocol of its own: an
  extension of mmt-dpi's `dns`, which parses DNS but gives rules no
  question name, no TTL and its answers only as an `MMT_DATA_POINTER`.
  `dns_answers_example_hook_register_parents` registers the six
  attributes, with the same extraction hooks, on mmt-dpi's `PROTO_DNS`
  (`get_protocol_struct_by_id`, `register_attribute_with_protocol`,
  ids 101 to 106), so rules read `dns.qname`, `dns.a_count`,
  `dns.a_ttl_max`, ...; the plugin's own protocol, which nothing
  classifies on real traffic, carries them for the packet tests.
  mmt-dpi keeps classifying DNS, so its rules on `dns.*` are unchanged.
  `docs/extending-builtin-protocols.md` says when an extension works.
- **DCE/RPC** (C706 chapter 12, MS-RPCE, MS-SMB2). A segment with a
  payload to or from port 445 or 135, or one that starts with a bind or
  alter_context PDU (the endpoints the mapper hands out), claims its
  session at weight 4, so, with the plugin loaded, mmt-dpi's `smb` no
  longer sees a port-445 session (no batch-3 rule reads `smb.*`). On
  445 the plugin reads SMB2 itself: CREATE names a pipe (its FileId from
  the response, by MessageId), and PDUs ride in WRITE requests, READ
  responses (their request's FileId) and IOCTL FSCTL_PIPE_TRANSCEIVE.
  Each pipe, and each direct TCP connection, is a channel that records
  which interface each presentation context was bound to and which opnum
  each call carries, so a request reports its interface (svcctl and winreg
  on two pipes of one SMB connection stay apart) and a response its
  opnum. Each direction is a stream of units (SMB2 messages or PDUs), the
  first 1024 bytes of each read. A sealed PDU (auth_level 6) still shows
  its header; an encrypted SMB2 message (SMB 3 transform header) shows
  only `smb2_encrypted`. Two session tests replay frames of the
  batch-3 traces: DCShadow's DRSUAPI connection and the svcctl and winreg
  pipes.
- **LDAP** (RFC 4511, RFC 4515, RFC 4513). A segment with a payload to
  or from port 389 or 3268 claims its session at weight 4 (mmt-dpi 1.10.3
  does not classify LDAP on the batch-3 traces at all). The session's
  state follows each direction as a stream of BER messages (the first
  16384 bytes of each kept: a longer searchResEntry is read from those),
  so a message may span segments and several may share one; the first
  that ends in a segment is reported, `result_code` from the first
  LDAPResult. `filter` is written as an RFC 4515 string, values escaped,
  in an `MMT_BINARY_VAR_DATA` (1024 bytes) so a long filter is not cut;
  `base_dn` and `object_dn` keep their first 63 bytes (an
  `MMT_STRING_DATA`), and an empty DN is absent. Cleartext only: a
  direction whose message would not start with a SEQUENCE is SASL-wrapped
  (a signed or sealed session, RFC 4513 section 5.2.1.3) or TLS, and reports
  only `sasl_wrapped`. Without a session, `is_client` comes from the
  operation (a request is the client's).
- **SMTP** (RFC 5321, RFC 3463, RFC 2920, RFC 3030, RFC 3207, RFC 2045,
  RFC 2183). A segment with a payload to or from port 25, 587 or 2525
  claims its session at weight 4. The session's state follows each
  direction as a stream of lines (a line may span segments; a
  retransmitted segment reports nothing, a gap drops the line begun
  before it), matches each reply with the oldest command waiting for one
  (pipelining; DATA has two, 354 and the final one), and follows the DATA
  content to its "." line and BDAT chunks by size; after STARTTLS and its
  220, only `tls` is reported. In message content, each MIME part's
  headers (folded lines too) give its Content-Type and file name. A
  packet parsed alone (no session) has no `reply_to`, and a first line
  that is no command is message content. One session test,
  `tests/session-enum-then-attachment.yaml`, checks `reply_to`, the
  retransmission and the DATA state.
- **SNMP** (RFC 1157, RFC 1901, RFC 3412, RFC 3414, RFC 3416). A UDP
  payload to or from port 161 or 162 whose BER starts an SNMP message (a
  version 0, 1 or 3, then a community and a PDU, or v3's header) claims its
  session at weight 4. The hooks decode the BER of each packet: an
  encrypted v3 ScopedPDU leaves the PDU's attributes absent (the USM user
  is still read), and the variable bindings count only those complete in
  the captured bytes. `oid` is dotted and, like `community` and `user`,
  at most 63 bytes.
- **TFTP** (RFC 1350, RFC 2347). A read or write request to port 69 with
  a file name and one of RFC 1350's modes claims its UDP session at weight
  4; the server answers from a new port (the transfer identifiers), so
  each request is recorded in a table of 256 transfers per thread, and a
  DATA, ACK, ERROR or OACK packet between that client's address and port
  and the server's address claims the transfer's session (an entry expires
  120 s after its last packet). `mode` and `extension` (the file name's
  last suffix) are lower-cased: RFC 1350 compares modes case-insensitively,
  and a rule compares strings exactly.

## MQTT extension

Not a port either, and not a protocol that claims traffic: `mmt-plugin init
mqtt_ext_example --id 974` made the project; then `plugin.yaml` got the
attributes and `src/mqtt_ext_example_impl.c` their hooks. It is an
extension of mmt-dpi's own `mqtt` (#185): the hook registers fourteen
attributes on mmt-dpi's protocol, where rules read them as
`mqtt.packet_type`, `mqtt.flags`, `mqtt.remaining_length`,
`mqtt.protocol_level`, `mqtt.connect_flags`, `mqtt.keep_alive`,
`mqtt.client_id`, `mqtt.username_present`, `mqtt.return_code`,
`mqtt.packet_id`, `mqtt.topic_filter`, `mqtt.qos`, `mqtt.wildcard` and
`mqtt.topic` (ids 101 to 114; mmt-dpi 1.11.0's `mqtt` defines no
attributes). The plugin's own protocol carries the same attributes only so
`mmt-plugin test` can test them; nothing classifies it on real traffic.

| example | label | id | parent | what it reports |
|---|---|---|---|---|
| `mqtt_ext` | `mqtt_ext_example` | 974 | none: extends mmt-dpi's `mqtt` | the fixed-header type, flags and remaining length; CONNECT's protocol level, connect flags, keep-alive, client identifier and user-name flag; CONNACK's return/reason code; the packet identifier where a control packet carries one; SUBSCRIBE's first topic filter, requested QoS and wildcard presence; PUBLISH's topic name |

The packet tests (`tests/*.yaml`) are frames of the secAnoD P13 MQTT lab
traces `UC4-mqtt-benign`, `UC4-mqtt-clientid-clone` and
`UC4-mqtt-wildcard-subscribe` (each trace's sha256 in `bytes_source`);
every expected value names the MQTT 3.1.1 or MQTT 5.0 specification section
it comes from. The hooks parse the first MQTT control packet whose fixed
header starts at the layer mmt-dpi gives them. TCP port 8883 is MQTT over
TLS, whose records are opaque: no field is read there. They do not
reassemble TCP: when a message starts or ends in another segment, or several
messages share one segment, only fields of that first bounded message can be
reported. A field whose bytes are cut by the capture is absent.

MQTT 5.0 properties are skipped where the packet layout requires it (after
the CONNECT variable header and before a SUBSCRIBE payload). A SUBSCRIBE
packet itself carries no protocol version and the hooks keep no session
state, so its first topic filter is read as MQTT 3.1.1 when that layout
fits, otherwise as MQTT 5.0 when the properties-plus-filter layout fits.
The plugin registers no classifier, sets no processing flag and changes no
existing attribute; mmt-dpi's own MQTT classification is unchanged.

## S7comm extension

Not a port either, and not a protocol that claims traffic: `mmt-plugin init
s7comm_ext_example --id 975` made the project; then `plugin.yaml` got the
attributes and `src/s7comm_ext_example_impl.c` their hooks. It is an
extension of mmt-dpi's own `s7comm` (#184): the hook registers
seven attributes on mmt-dpi's protocol, where rules read them as
`s7comm.function_code`, `s7comm.item_count`, `s7comm.area`,
`s7comm.db_number`, `s7comm.address`, `s7comm.function_group` and
`s7comm.subfunction` (ids 101 to 107; mmt-dpi 1.11.0's own are 1 to 6 and
4096 and up). The plugin's own protocol carries the same attributes only so
`mmt-plugin test` can test them; nothing classifies it on real traffic.

| example | label | id | parent | what it reports |
|---|---|---|---|---|
| `s7comm_ext` | `s7comm_ext_example` | 975 | none: extends mmt-dpi's `s7comm` | the parameter function code, the item count where the function carries one, the first S7ANY item's area, DB number and 3-byte bit address, and userdata's function group and subfunction |

The packet tests (`tests/*.yaml`) are frames of the secAnoD P13 lab trace
`UC2-s7comm-write-stop` (its sha256 in each `bytes_source`) and one userdata
packet of the public KIT S7 dataset (Zenodo 15373938, CC BY 4.0); every
expected value names the public S7 protocol description or Wireshark's
`packet-s7comm.c` layout it comes from. The item fields are extracted only
from a Job Read Var or Write Var whose first item is in the S7ANY syntax
(variable specification 0x12, length 10, syntax id 0x10); a response's data
items are not address items. A field whose parameter is cut by the capture
is absent.

mmt-dpi 1.11.0's TPKT checker claims its layer directly instead of feeding
TCP's detected-protocol stack, and TCP does not process such a claimed layer
by default, so its COTP and S7comm checkers do not run on the first S7
segments. The hook therefore calls 1.11.0's
`mmt_protocol_set_process_claimed_layer()` on mmt-dpi's own TPKT protocol.
That is the point of the 1.11.0 pin: the built-in `tpkt`, `cotp` and
`s7comm` classifiers then run in their existing order. The setting is
process-wide, so TPKT's other child protocols are tried from the first packet
too. The plugin registers no classifier and no replacement attribute; on
traffic mmt-dpi already classifies as S7comm, mmt-dpi's own header attributes
are unchanged.

## What the packet tests do not cover

- The other packet tests run where the harness attaches the plugin, so
  only one packet per example exercises the parent's checks (the port, the
  IHL, the data offset), and with one value of each.
- `cotp` and `s7com` are tested alone: `tpkt_example` and `cotp_example`
  report the next protocol's id and offset, which their tests check.
- The values of `cam`, `cpm` (after byte 7) and `quic` are what the model
  declares: the specifications have no byte-aligned field there (ETSI UPER)
  or another layout (RFC 9000). The tests say so in each `source`.

## The Java tool's C sources

`plugins/` held, next to the models, C that the Java tool generated and
someone then edited, or wrote by hand. It was removed in #78; every file is
in the tree at commit f081d43, for example
`git show f081d43:plugins/http2_src/http2_mmt_plugin.c`. The `source` of a
packet test and the first line of a `plugin.yaml` that name a `plugins/`
file mean that commit's.

| directory at f081d43 | what it was | its port |
|---|---|---|
| `plugins/abb_src/` | the abb plugin, attached to UDP port 12118 (source or destination) | `abb`: `parents[].classify` (destination port 12118) |
| `plugins/arp_src/` | the arp plugin, attached to Ethernet, EtherType 0x0806 | `arp`: `parents[].classify` |
| `plugins/cam_plugin_src/` | the cam plugin, attached to UDP, payload starting 02 02 | `cam`: `parents[].classify` |
| `plugins/cotp/` | the cotp plugin, attached to TPKT | `cotp`: `tpkt_example`'s `classify_next` |
| `plugins/cpm_plugin_src/` | the cpm plugin, attached to UDP, payload starting 01 32 | `cpm`: `parents[].classify` (02 0e, the ETSI header: `tests/corpus/index.yaml`) |
| `plugins/mongodb_src/` | the mongodb plugin, attached to TCP, on the header's `opCode` | `mongodb`: `<label>_hook_register_parents` (port 27017) |
| `plugins/quic_src/` | the quic plugin, attached to UDP ports 80 and 443 | `quic`: `parents[].classify` (destination port 443 only) |
| `plugins/s7comm/` | the s7com plugin, attached to COTP | `s7com`: `cotp_example`'s `classify_next` |
| `plugins/tpkt/` | the tpkt plugin, attached to TCP port 102 (source or destination) | `tpkt`: `<label>_hook_register_parents` |
| `plugins/tptk_src/` | an older tpkt plugin (id 636, registered as a protocol stack, no parent) | none: `plugins/tpkt/` superseded it |
| `plugins/new_abb_src/` | `ABB_CAMERA` (id 800), a variant of abb with no model | none: no model to port, and `abb` covers the protocol |
| `plugins/http2_src/` | an HTTP/2 plugin (id 700) with no model | none: mmt-dpi 1.10.2 has `PROTO_HTTP2`, id 700, in `libmmt_tcpip` |
| `plugins/mongodb_extraction.c`, `plugins/quic_extraction.c` | programs that read a pcap with `libmmt_core` and print the mongodb or quic attributes, not plugins | none: `mmt-plugin test` prints each attribute of a packet test, and `scaffold --from-pcap` reads a capture |

## Installing

`mmt-plugin install` copies an example into a plugin directory. Most of
them re-implement a protocol mmt-dpi has, and their parent classification
runs first, so an installed `ip_example` takes the IPv4 traffic from
mmt-dpi's IP: install the examples into a private prefix only, never next
to an mmt-dpi in use (`websocket_example` takes every TCP session that
upgrades to WebSocket, on any port, and `ocpp_example` every one whose
handshake offers `ocpp1.6`; install `ocpp_example` with
`websocket_example`, its parent, or mmt-dpi does not load it).
`ndn_example` has the id and the name
of the NDN plugin in `ndn_src/`, so only one of the two can be installed.

## Regenerating

`plugin.lock` records the mmt-plugin version, so a change to the generator
or to its version makes `generate --check` fail on every example. Then
regenerate them all and commit the result:

```
for d in examples/*/ ocip-plugin/project/; do uv run mmt-plugin -C "$d" generate; done
```

`ocip-plugin/project` (the OCI-P plugin of mmt-security rule 232, not an
example) is regenerated with them, and `tests/unit/ocip/` checks it the
same way (#138).

A release bumps the version, so it regenerates them in the same change;
the release workflow's `verify` job runs `generate --check` on every
example and on `ocip-plugin/project` with the built wheel ([`docs/releasing.md`](../docs/releasing.md)).
