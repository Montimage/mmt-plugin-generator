# Changelog

All notable changes to `mmt-plugin` are recorded here. The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and the project
uses [semantic versioning](https://semver.org/) for its command line, its
`--json` contract and its model format.

## [Unreleased]

### Added

- `examples/kafka` (#201): flexible (KIP-482) versions and the
  consumer-group and offset APIs of the Kafka plugin — Produce 0-11,
  Fetch 0-17, Metadata 0-12, OffsetCommit 0-9, OffsetFetch 0-9,
  FindCoordinator 0-6, JoinGroup 0-9, Heartbeat 0-4, LeaveGroup 0-5,
  SyncGroup 0-5 and ApiVersions 0-4, with request header v2, response
  header v1 (ApiVersions keeps v0, KIP-511), compact strings, arrays
  and bytes, and nested tagged buffers. The first-frame classifier now
  parses the request body strictly to the last byte under the exact
  per-version schema — truncation, a malformed compact varint, a
  trailing byte or an unsupported api key all fail — while an already
  claimed session tolerates unsupported apis (reported without
  `api_name`). Response error extraction skips the flexible header's
  tagged buffer and reads the version-correct error position of every
  supported api. `tests/make_pcaps.py` adds a deterministic flexible
  consumer-group capture and truncated/malformed flexible negative
  controls; `tests/record_pcaps.sh` records a real `apache/kafka:3.9.1`
  broker and console clients in containers (`sa-k-*`), and the
  committed `tests/recorded/kafka-lab.pcap` is pinned by
  `recorded/manifest.json` (sha256, image digests, tshark version) and
  re-verified by `tests/validate_recorded.py`.

- `examples/kafka` (#193): a Kafka wire-protocol example plugin,
  `kafka_example` (id 952, SDK profile 1.10.2), for east-west visibility
  of broker traffic that classified as `unknown`. Its hook classifier
  recognizes conservative request-shaped wire content on any TCP port
  (a complete first frame, a supported non-flexible api key/version —
  Produce 0-8, Fetch 0-11, Metadata 0-8, ApiVersions 0-2 — a plausible
  client id and the api-specific body shape), ahead of mmt-dpi's
  built-in dissectors at weight 4; port 9092 is not trusted. Session
  state reassembles each direction's frame stream across TCP
  segmentation and keeps a bounded pending-request table keyed by
  correlation id, so a response (which carries no api key) reports its
  matched request's api key/name/version and its first error code; an
  unmatched response reports no request context. Hook-extracted
  attributes cover direction, request/response frame type, declared
  length, per-segment frame count, api key/name/version, correlation
  id, client id, declared topic count and the first 3 topic names of
  Produce/Fetch/Metadata requests, and the response error code. Packet
  and session tests cover Produce, Fetch, Metadata and ApiVersions
  exchanges, a request split just inside its body, a retransmission, an
  orphan response, an error response and a four-topic request;
  `tests/make_pcaps.py` deterministically generates the committed
  synthetic captures, and `tests/check_pcaps.sh` validates them against
  tshark (`tests/check_tshark_fields.py` compares request and response
  fields occurrence by occurrence and fails on a malformed frame) plus
  HTTP/SSH/TLS/Modbus/MQTT and Kafka-shaped negative controls.
  `examples/README.md` and `docs/use-cases/kafka.md` document the
  design, correlation model, evaluation and limitations.

- `examples/postgresql` (#192): a PostgreSQL frontend/backend example
  plugin, `postgresql_example` (id 951, SDK profile 1.10.2). Its hook
  classifier recognizes conservative wire content on any TCP port (a
  valid SSLRequest or startup packet, or consistent typed messages), ahead
  of mmt-dpi's built-in PostgreSQL classifier but without unregistering
  it. Session state reassembles each direction across TCP segmentation
  and tracks retransmissions, SSL negotiation, authentication state and
  cumulative CopyData bytes. Hook-extracted attributes cover message
  type/length/count, startup user and database, SSLRequest seen,
  authentication method/result, ErrorResponse SQLSTATE and class,
  CopyOutResponse, per-segment and total CopyData byte counts, and
  CommandComplete tag/row count. Simple queries expose only the leading
  keyword (plus a fixed object keyword such as `CREATE ROLE`), never
  query text. Packet and session tests cover MD5, SCRAM, authentication
  failure, COPY and CREATE ROLE; `tests/make_pcaps.py` deterministically
  generates the committed synthetic captures, and `tests/check_pcaps.sh`
  validates them against tshark and HTTP/SSH/TLS/Modbus/MQTT negative
  controls. `examples/README.md` documents the design, privacy limit,
  evaluation and limitations.

- `examples/modbus` (#183, extended by #189): a Modbus/TCP example
  plugin, `modbus_example` (id 950, SDK profile 1.11.0). It keeps its
  TCP-port-502 behavior and, on another TCP port, classifies only
  well-formed MBAP content: protocol identifier 0, a valid length and
  public function code, and conservative PDU byte-count checks. The
  first ADU must be complete; only a trailing ADU may be partial.
  Per-session state
  keeps the request direction for function-code-dependent fields. Every
  attribute is hook-extracted: the MBAP header, the function code and
  exception bit/code, and the start address, quantity and written value
  or values of the read and write function codes. Its packet tests use
  specification values on cyberlab and public captures; its session
  tests cover port-5020 Modbus and non-Modbus traffic, and
  `examples/README.md` documents the design and its evaluation.
- `examples/s7comm_ext` (#184): an mmt-dpi 1.11.0 extension example
  that registers S7comm function, item and userdata fields on mmt-dpi's
  own `s7comm` protocol (`s7comm.function_code`, `s7comm.item_count`,
  first-item `area`, `db_number` and `address`, userdata
  `function_group` and `subfunction`). Its hook also sets 1.11.0's
  process-claimed-layer flag on mmt-dpi's TPKT so the built-in
  TPKT/COTP/S7comm chain runs from the first segment; it registers no
  classifier and changes no existing attribute.
- `examples/mqtt_ext` (#185): an mmt-dpi 1.11.0 extension example that
  registers fourteen MQTT fields on mmt-dpi's own `mqtt` protocol
  (`mqtt.packet_type`, `flags`, `remaining_length`, CONNECT's
  `protocol_level`, `connect_flags`, `keep_alive`, `client_id` and
  `username_present`, CONNACK's `return_code`, the packet identifier,
  SUBSCRIBE's first `topic_filter`, `qos` and `wildcard`, and PUBLISH's
  `topic`). It registers no classifier and changes no existing attribute;
  the hooks parse the first control packet at the MQTT layer and do not
  reassemble TCP.
- Community and contributor docs: `CODE_OF_CONDUCT.md` (Contributor
  Covenant), `SECURITY.md` (report to developer@montimage.eu or through
  GitHub private vulnerability reporting), issue forms and a pull request
  template under `.github/`, `docs/architecture.md` (how a model becomes
  a loaded plugin) and `docs/development.md` (setting up, the checks, the
  SDK suites, regenerating goldens and examples).
- The project site, `landing-page/` (landing page, docs, changelog,
  privacy; no web fonts or third-party scripts, a Copy button on each
  command block of the docs page, and the Montimage logo, linking to
  montimage.eu, in every page's footer), and `.github/workflows/pages.yml`,
  which deploys it to GitHub Pages on a push to `main` that changes the
  site or the workflow, and by manual dispatch; every action is pinned,
  and only the deploy job can write to Pages.

- Six example plugins for the US26 batch 3 MMT rules (#178-#181), all
  pinned to profile 1.10.2: `examples/smtp` (commands, replies with their
  enhanced status and the command they answer, MIME attachments),
  `examples/tftp` (requests and the transfers they open),
  `examples/snmp` (version, community, PDU type, first OID),
  `examples/ldap` (search base, scope and RFC 4515 filter, bind type),
  `examples/dcerpc` (PDU header, opnum and the bound interface, over TCP
  and SMB2 named pipes) and `examples/dns_answers`, which adds question
  name, A records and TTLs to mmt-dpi's own `dns`.
  `docs/use-cases/us26-batch3.md` has the batch-3 rules rewritten on
  their fields, with the same verdicts on the batch-3 traces;
  `docs/extending-builtin-protocols.md` says how a plugin extends a
  protocol mmt-dpi parses and which fields need mmt-dpi changes.

## [0.2.0] - 2026-12-01

### Added

- `mmt-plugin install` and `doctor` check a plugin's plugin parents
  (#170). `install` warns with the new code `sdk.parent-not-installed`
  (exit 0) about each plugin that `plugins:` names, or that those
  projects name, that is not in `<prefix>/plugins/`; the hint is that
  project's `install` command. It records them in the install manifest's
  new optional key `plugins`, which is written only when there are some
  (`manifest_version` stays 1; mmt-plugin 0.1.0 refuses a manifest with
  that key as `state.invalid-manifest`).
  `doctor` has an eleventh check, `plugin-parents`, which fails (exit 4)
  for every installed plugin whose parents are missing from its plugin
  directory and lists them in `result.missing_parents`.

- SDK profile 1.11.0 (#167): mmt-dpi v1.11.0's headers, checked in CI with
  gcc and clang and against its run-time registry; the generated-code
  matrix runs v1.10.2 (oldest) and v1.11.0 (newest). With no SDK and no
  pin, the newest profile is now 1.11.0 (`sdk.profile-default`).
- `plugin.yaml` key `protocol.process_claimed_layer` (#167): the generated
  init calls `mmt_protocol_set_process_claimed_layer()`, so the plugins
  attached under this protocol are tried from the first packet of a TCP or
  UDP session, not after its first 40. It needs SDK profile 1.11.0; on an
  older one `generate` fails with the new code `model.sdk-feature`
  (exit 3). A model without the key generates the same C as before.
- `mmt-plugin test`: a `through` naming a plugin parent takes the key
  `offset=N` (#96), the first `N` bytes of the parent's header;
  `offset=0` puts the test's bytes at the parent's first byte, for a
  child its parent classifies there. A session test's `session.through`
  may name a plugin parent above TCP with `offset=0`: the connection is
  the one of that parent's packet test, and each packet of the plugin's
  is checked directly above the parent.

- `mmt-plugin-agent` (#161, `docs/agent-api.md`): a LangGraph agent
  (deepagents) that runs the mmt-plugin-generator skill headless, with any
  LangChain chat model (`anthropic:`, `openai:` with `OPENAI_BASE_URL` for
  vLLM, `ollama:`). The `agent` extra, Python 3.11+ only; without it
  `mmt-plugin` still installs only jinja2. Commands `new` (`--spec`,
  `--pcap`, `--pdl`), `update`, `doctor` and `eval` (every eval case per
  model, a results table), a `--json` envelope in the style of
  `docs/design/cli.md`, and a Python API (`PluginAgent`, `build_graph`).
  Unattended runs write each question to `questions.md` and never wait for
  input or use `--force`; `--interactive` stops at a question and resumes.
  The agent cannot write the skills: its file tools refuse them, it reads a
  read-only copy, and a run that changed them is restored and failed. The
  `Dockerfile`'s `agent` stage (`make agent-image`) is its sandbox.
- `docs/use-cases/local-models.md`: the DGX Spark local-model agent runs
  (#163): the vLLM and Ollama setups and context settings, the direct
  `spec-telem` outcomes, the eval tables and the Ollama context-overflow
  reproduction; raw run output is not committed.
- The skill's run modes (#161): unattended runs record each question with
  its recommended answer in `<work>/questions.md` and go on with the safe
  default; every synthetic capture needs leave (the capture question), and
  without it the evaluation is skipped and reported as not done. A cyberlab
  installed locally (`$CYBERLAB_DIR`) is used before `asm`. Skill version
  0.4.0.

- `plugin.yaml` key `plugins`: the other plugins to load with this one, a
  parent plugin first, each a project directory or a built `.so` file
  relative to the directory of `plugin.yaml` (#145). `mmt-plugin test`
  builds each named project that is stale and loads them, in that order,
  before the plugin in every harness run, so a plugin whose hook attaches it
  under another plugin can be tested; `result.plugins` lists them. A bad
  entry is the new code `model.bad-plugin` (exit 3).
- A packet test's `through` can name a plugin parent, by the label of a
  project `plugins` names (#147): `through: "parent"`, or
  `"parent:test=<id>"`. The frame is one of that project's packet tests
  that runs through an mmt-dpi protocol (the first, or the one `test=`
  names), its bytes the parent's header, then the test's bytes; the plugin
  must be classified directly above the parent's protocol where that header
  ends (`<parent>`).

### Changed

- `mmt-plugin install` refuses an entry of `plugin.yaml`'s `plugins:`
  that it cannot use, with `model.bad-plugin` (exit 3), as `validate` and
  `test` do (#170): it resolves the list to record and check the plugin
  parents.

- `mmt-plugin validate`'s `load-order` (#167): with a profile that has
  `register_classification_function_with_parent_protocol_deferred()`
  (1.11.0), a named plugin whose file sorts after this one is a warning,
  not a failure, its hint the deferred call: attached with it, the order of
  the plugin files does not matter. On 1.10.2 it still fails.
- `mmt-plugin validate` reads `plugins` too (#146). `parents-exist`
  accepts a parent that is the label of a named project (or of a project
  one of them names), without an installed copy and with `--no-sdk`; a bad
  entry fails it with `model.bad-plugin`. `load-order` also requires
  `mmtp_<label>.so` to sort after the plugin file of every named plugin
  (`model.load-order`), as mmt-dpi loads the plugins of a directory in
  file name order: `mmtp_ocpp_example.so` loads before
  `mmtp_websocket_example.so`.
- `examples/ocpp` is a child of `examples/websocket` (#96): both pin SDK
  profile 1.11.0, `websocket_example` sets `process_claimed_layer`, and
  a session whose handshake offers `ocpp1.6` is
  `tcp.websocket_example.ocpp_example` (a session joined after its
  handshake stays `ocpp_example` directly above TCP, now at weight 6).
  `ocpp_example` now loads only with `websocket_example`. Their SDK
  tests skip on mmt-dpi 1.10.2.
- The build and test container (and so the release image) installs
  pkg-config, and its build fails unless pkg-config finds mmt-dpi at the
  package's version, with its headers where `mmt-dpi.pc` says. CI's
  runner-based NDN job is gone: the container job, `make test-container` on
  amd64 and arm64, is the NDN check. The NDN check's macro scan also covers
  `docs/`, `skills/`, `ocip-plugin/` and the C templates in `src/`, and a
  unit test fails when a tracked C source or C template lies outside the
  directories it scans, or under a `build/` directory, which the scan
  skips (#42).

### Removed

- `telem-agent-output/`, a work folder of one `mmt-plugin-agent` run that
  #161 committed by mistake: its captures, evaluation, `.so` files and
  binaries are run output, like `make agent-run`'s `/agent-work/`, which
  is never committed. The NDN check no longer scans it.

### Fixed

- `mmt-plugin-agent` (#163): an `ollama:` model's profile gets
  `max_input_tokens` = `num_ctx` (`MMT_PLUGIN_AGENT_NUM_CTX`, 65536 by
  default), so deepagents summarizes the history before it outgrows the
  context. Without it, deepagents waited for 170000 tokens and Ollama
  dropped the start of the conversation first ("No user query found in
  messages").
- `mmt-plugin-agent` (#162): the result's loop and evaluation fail closed.
  Trusted evidence comes only from executions the backend controls: a
  shell command in the strict form (`[timeout N] mmt-plugin ARGS...` or
  the evaluation's `pcap_eval.py`, optionally with a single trailing
  `| tee PATH`) is not run through the shell — the backend runs this
  installation's own `mmt_plugin` module with exactly the parsed
  arguments, captures the process's real exit code and output, and
  performs the tee itself. Shell loops, extra operators, redirections,
  substitutions, echoed envelopes, shadowing or indirect executables may
  still run but prove nothing, and the envelopes in `runs/run-<n>/` are
  audit artifacts only. The interpreter runs in isolated mode (the eval
  harness's too) so the model-writable work folder cannot shadow the
  `mmt_plugin` module; a trusted record counts as a loop step's success
  only with a parseable envelope of the same command whose exit code is
  the process's (exit 0 alone — `--help` — proves nothing). And the
  strict form is not enough: the arguments must bind the run. A loop
  command is trusted only as the skill's exact shapes (`-C <project>
  --json validate|generate --sdk <sdk>`, `build|test` with `--cc <cc>`
  too; without an SDK `--no-sdk --sdk-profile <profile>` or
  `--sdk-profile <profile>`), with the run's own project — its `-C`
  resolved with every link followed, so a symlink planted at
  `<work>/project` is never the project — SDK and compiler; another
  project, SDK or compiler, or any further argument, is no evidence.
  Green needs validate's `parents-exist` check `pass`, as the skill's
  Done says. The evaluation's verdict is the backend's own executions,
  never `manifest.json` (audit only): the strict form of the skill's
  `scripts/pcap_eval.py`, resolved inside the read-only skills copy,
  byte for byte the script the run started with, with the run's SDK,
  compiler and capture, its output under the work folder, no `--help`,
  and `--plugin` inside `<project>/build`, named `mmtp_*.so` and byte
  for byte the `.so` the last trusted build or test
  left there — and only after a trusted green loop of the
  same run and before any later trusted build or test: the evaluation of
  that build, never of a binary a rebuild replaced. Exit 0 is its PASS,
  exit 1 its FAIL, the last verdict decides. A thread id is validated as
  a safe
  file-name component, two active runs of one `PluginAgent` cannot share
  one (`agent.duplicate-thread`), and a run that ends or is released
  deletes its thread's checkpoints. `new --pcap FILE` is the evaluation's
  capture when `--capture` is absent. The skills tree's digest records
  each entry's kind, executable bit and directories, the snapshot keeps
  the executable bit, restore puts it back, and a special file is never
  silently ignored (`agent.skills-special` in the source, removed when
  planted). `mmt-plugin-agent eval --case` with a name that matches no
  case is a usage error (exit 2, `agent.bad-case`), never a vacuous pass.
- `mmt-plugin test`: a session test with an unknown key in its `session`
  mapping (a misspelt `atributes`, which turned off the check that
  unlisted attributes are absent) is `model.bad-packet-test` (exit 3), and
  so is a segment whose payload does not fit one IPv4/TCP frame (more
  than 65495 bytes), which was `internal.unexpected` (exit 1) when its
  frames were built (#124).
- `ocip-plugin/project`, the Cisco BroadWorks OCI-P plugin: its
  mmt-security rule is numbered 232, not 231 (#154); a filler segment
  that arrives in order but that the server drops no longer hides a
  `<!DOCTYPE` split across it from `has_dtd` (#140); and
  `inputs/SOURCES.md` records the current hash of `gen_pcaps.py`, which a
  test now checks with every sha256 it and `manifest.json` record (#155).

## [0.1.0] - 2026-11-19

The first release of the Python generator, `mmt-plugin`. It replaces the
2015 Java generator (`MMTPluginGenerator.jar`), which is no longer part of
the repository (its sources and jar are in `legacy/` at commit 4076899).
The work is plan epic #4, tasks T0.1 to T5.4, described in
[`docs/design/workflow-redesign.md`](docs/design/workflow-redesign.md),
and the issues that followed on `dev` up to #148.

### Compared with the Java tool

The Java tool did one thing: turn a PDL model into C sources, whether or
not they compiled, and exit 0. `mmt-plugin` covers the whole life of a
plugin, from a new project to a plugin that mmt-dpi loads:

- **Code that compiles and loads.** Only 4 of the 16 example models gave
  Java output that compiled against mmt-dpi 1.10.2. Every example and
  corpus model that `mmt-plugin generate` accepts compiles with
  `-Wall -Wextra -Werror` (gcc and clang, amd64 and arm64), registers
  every attribute and loads through `init_extraction()`; CI checks it on
  every change.
- **Same meaning where Java was right.** For abb, cotp, s7com and tpkt the
  generated C means to mmt-dpi what the Java output meant (protocol,
  attributes, reads, structs, registrations), apart from Java's
  `register_protocol_stack` (bug 22); `tests/unit/generate/test_parity.py`
  checks it. Every other difference, and the Java bug it fixes, is in
  [`docs/behaviour-changes.md`](docs/behaviour-changes.md).
- **Safe packet reads.** Each attribute is read by a generated function
  that only touches bytes inside the captured packet, byte by byte in the
  model's byte order; no C struct is overlaid on packet bytes.
- **User code kept apart.** Generated files are never edited by hand: what
  the model cannot say goes in hooks in `src/<label>_impl.c`, and a missing
  hook is a build error, not a link failure.
- **Errors instead of silence.** A syntax error, a taken protocol id or
  name, or a type mmt-dpi cannot register is a model error (exit 3) with a
  file, line and column, and nothing is written. Java recovered silently
  and could write `null` or nothing.
- **A versioned SDK.** Every mmt-dpi name and type comes from an SDK
  profile (mmt-dpi 1.10.2 is bundled), checked against the real headers.
- **A scriptable contract.** Stable exit codes, a `--json` envelope with a
  published JSON Schema for every command, diagnostic codes that are never
  reused, and nothing ever prompted for.

### Added

- `plugin.yaml`, the model format, with its JSON Schema
  (`schemas/model/v1/plugin.json`), documented in
  [`docs/plugin-yaml.md`](docs/plugin-yaml.md) and
  [`docs/model-reference.md`](docs/model-reference.md). PDL v1 is still
  read, and `import` converts it without loss.
- Commands:
  - `init`: a project that builds and passes its packet test unmodified.
  - `import`: PDL v1 to `plugin.yaml`; constructs that relied on Java
    bugs are `model.legacy-*` warnings.
  - `validate`: schema, semantics, SDK profile, free id and name (in the
    profile and among the installed plugins), parents and load order.
  - `generate`: the plugin header and source and a `plugin.lock`;
    `--check` reports stale output, a hand-edited file is not overwritten
    without `--force`, and writes are atomic.
  - `build`: `mmtp_<label>.so` against an SDK, with fixed hardened flags
    and incremental rebuilds.
  - `test`: packet tests through a generated harness that loads the plugin
    into mmt-dpi, with each failing attribute's expected and actual value;
    `--sanitize` (ASan, UBSan and fuzzed packets) and `--bench`.
  - `install`, `uninstall`: a plugin and its manifest into a user prefix
    by default, never with root; only files whose hash still matches are
    removed.
  - `doctor`: toolchain, SDK, the directory mmt-dpi scans, load order,
    registry and clashes.
  - `scaffold --from-pcap`: packet tests and a field skeleton from a pcap
    or pcapng capture.
  - `completion`: bash, zsh and fish completion scripts.
- 16 example projects in [`examples/`](examples/README.md), ported from
  the `plugins/` models, each with packet tests whose expected values come
  from the protocol specifications; CI builds and tests every one.
- A test corpus (`tests/corpus/`): every example model plus a model per
  construct, with packet fixtures.
- The `mmt-plugin-author` agent skill
  (`skills/mmt-plugin-author/`, now
  [`skills/mmt-plugin-generator/`](skills/mmt-plugin-generator/SKILL.md)), which
  drafts and iterates a plugin from a spec, a capture or a PDL v1 model,
  with scripted evals.
- Documentation: the [user guide](docs/user-guide.md), the
  [migration guide](docs/migration.md) from the Java tool, and
  [releasing](docs/releasing.md).
- The Apache License 2.0 (`LICENSE`), as for mmt-dpi: in the package
  metadata (`License-Expression`, with `README.md` as the long
  description) and in the image's `org.opencontainers.image.licenses`
  label.
- Release assets: a wheel and an sdist, a tarball of every JSON Schema,
  `SHA256SUMS` with a provenance attestation, and the container image
  `ghcr.io/montimage/mmt-plugin` (gcc, clang and mmt-dpi 1.10.2, amd64
  and arm64).
- CI: shellcheck, the corpus validator, ruff, mypy and pytest on Python
  3.10, 3.12 and 3.14, the generated-code matrix against a real mmt-dpi,
  a pinned build and test container, and a release dry run on every pull
  request.

- The user guide has a section "Use the plugin in mmt-security rules"
  (#108): mmt-security must be rebuilt with the plugin installed (`make
  gen_dpi` writes its protocol table, `src/dpi/mmt_dpi.h`, at build time;
  `make clean-all && make && make install`), the probe must load the same
  `.so`, and a rule names the protocol by its registered name, the label
  upper-cased (`OCPP_EXAMPLE.action`), which mmt-security compares
  case-sensitively; `rule_info` shows the resolved ids. The registered
  name stays the label upper-cased; `docs/plugin-yaml.md` and the model
  schema's `protocol.label` description say so, and `examples/README.md`
  points to the OCPP example's mmt-security rules
  (Montimage/mmt-security#25).

- A session test's segment can arrive late (#137): `back: N` sends it `N`
  bytes before that side's next sequence number without moving it, so a
  test can send the second half of a message before the first, or a
  filler over bytes already sent (`tests/corpus/README.md`, "Session
  files").

- The WebSocket and OCPP 1.6-J examples read permessage-deflate (RFC 7692,
  #107): both parse the 101 answer's `Sec-WebSocket-Extensions`
  (`*_no_context_takeover`, `*_max_window_bits` 8 to 15; any other
  extension or parameter turns inflation off), collect each compressed
  message over its frames and segments (up to 64 KiB) and inflate it at
  its last frame (up to 1 MiB) through a per-direction 32 KiB window, with
  one RFC 1951 decoder of their own, `src/ws_inflate.c`, the same file in
  both projects. `websocket_example` gains the attribute
  `payload_inflated` (1 the message inflated, 0 a plain frame's bytes, 2
  compressed bytes not inflated); `ocpp_example` reports a compressed
  OCPP-J message in the segment where it ends, linked to its CALL like an
  uncompressed one, and also claims a session captured without its
  handshake on a compressed text frame whose start inflates to an OCPP-J
  array. A message with a byte or the history it refers to not seen is
  not reported, never reported wrong. On capture A4 of the use case, which
  negotiated permessage-deflate, `ocpp_example` now reports tshark's 32
  CALLs and 32 CALLRESULTs of that session, and the two of each of a
  session captured without its handshake
  (`docs/use-cases/websocket-ocpp.md`).

- `mmt-plugin scaffold --tshark` drafts a plugin from tshark's dissection
  of a capture (#125): the protocol tshark dissects at the start of the
  payloads under `--parent` (`--protocol NAME` when it dissects several,
  `--decode-as RULE` for a port it does not know), each of its fields that
  every payload has at one offset as an attribute named after it (unsigned
  integers, bit fields of 1-, 2- and 4-byte units, IPv4, IPv6 and MAC
  addresses, bytes), and packet tests that expect the values tshark
  decodes. `plugin.proposed.yaml` names each field not proposed and why,
  and so does `result.tshark`. Without tshark on `PATH` it is
  `sdk.tshark-not-found` (exit 4), without a dissector for the payloads
  `model.no-dissector` (exit 3), and nothing is written.
- The mmt-plugin-generator skill checks a plugin for drift against tshark
  (#123): `scripts/pcap_eval.py` reports each difference from tshark on
  the capture (a `--field` attribute whose value differs, expected frames
  the plugin misses, `missed`, and claimed frames outside its traffic,
  `foreign`) in `report.json`, `report.md` and, frame by frame,
  `drift.jsonl`. A drift is a defect, and the evaluation a FAIL, until
  `--accept <key>=<reason>` accepts it with its reason; the skill never
  reports a plugin done with a defect open, and records each drift in the
  work folder's `REPORT.md`. tshark is the only reference tool; without it
  the drift is not checked and the report says so. The user guide has the
  step ("Check the plugin against tshark").
- `mmt-plugin test` runs session tests (#99): a file in `tests/` with
  `session` (a `tcp` selector, the protocol, its id, the attributes every
  packet checks) and `packets` (the three-way handshake, idle time, and
  client or server segments, with retransmissions and lost bytes) is one
  TCP connection, whose frames `test` builds and runs in order in one
  harness, so a plugin's session state is tested. It is one
  `result.packets` entry with `session`, and each failure names its step
  (`packet`); `--sanitize` also runs corrupted copies of the session.
  `tests/corpus/README.md` ("Session files"), the user guide and the
  skill's `drafting.md` describe it. The WebSocket and OCPP examples' TCP
  session replays, which were Python in `tests/unit/examples/test_sdk.py`,
  are now their session tests, `examples/*/tests/session-*.yaml`.
- `mmt-plugin run PCAP` runs the project's plugin, built when stale, over
  a pcap or pcapng capture through mmt-dpi's stack, with the SDK's plugins
  and any `--plugin`, and reports the protocol paths with their packet
  counts and, per attribute of the plugin's protocol (and each
  `--protocol`), how many packets have it, as text and in its `--json`
  `result` (#103). The capture is streamed to a generated runner one frame
  at a time, so a capture of several gigabytes runs in constant memory.
  It reads Ethernet and Linux cooked (`tcpdump -i any`) captures; another
  link type is the new error `model.unsupported-linktype`. New codes
  `build.runner-failed`, and the warnings `test.no-match`,
  `test.other-linktype` and `test.unknown-protocol`; `--max-packets`,
  `--timeout`, `--dry-run`, `--strict`. The user guide and the
  mmt-plugin-generator skill (Step 6) describe it.
- The pcap reader gives each frame's time stamp (nanoseconds since the
  epoch: pcap's microseconds or nanoseconds, pcapng's `if_tsresol` and
  `if_tsoffset`), which `run` hands to mmt-dpi (#103).
- `plugin.yaml`: a `tcp` parent's `classify` can name ports, `port` (the
  source or the destination port), `sport` and `dport`, with optional
  `match`es on the payload's first bytes (#100). The generated
  classification finds the payload after the TCP header and its options
  (the header's data offset), and classifies only a segment with a payload
  (its end from the IP header, so Ethernet padding is not one). `init
  --parent tcp:...` and `scaffold --parent tcp:...` write it, and `init`'s
  packet test also runs `through` the selector. A port under another parent
  is the new error `model.classify-port`. The model reference has the two
  forms as `classify_fixed` and `classify_tcp`.
- `examples/websocket/`: a WebSocket (RFC 6455) plugin, `websocket_example`
  (id 992), made with `mmt-plugin init` (#40). It claims a TCP session on
  any port from its opening handshake and follows it across segments: the
  frame header fields, the unmasked payload, close codes, fragmented
  messages, the handshake's key, accept and the negotiated subprotocol.
  Its packet tests come from RFC 6455; `tests/unit/examples/test_sdk.py`
  also replays TCP sessions through it.
- `examples/ocpp/`: an OCPP 1.6-J plugin, `ocpp_example` (id 993), made
  with `mmt-plugin init` (#41). Directly above TCP, it claims a session
  whose WebSocket handshake offers `ocpp1.6` (or, mid-capture, a text frame
  with the OCPP-J array shape), and reports per segment the message type,
  UniqueId, action, error code and description, payload, `connectorId`,
  `idTag` and the charging limit and unit of a CALL; a CALLRESULT or
  CALLERROR reports the action of the CALL it answers, matched by UniqueId
  and direction in the session. Its packet tests come from OCPP-J 1.6 and
  OCPP 1.6; `tests/unit/examples/test_sdk.py` replays TCP sessions through
  it, also next to `websocket_example`.
- `docs/use-cases/websocket-ocpp.md`: the WebSocket and OCPP 1.6-J use
  case of the workflow (#39): the steps used, both examples against tshark
  on the four captures of Zenodo record 14887131, the answers to its open
  questions and the gaps found, with the counter it was measured with.
- The agent skill gets a capture of the protocol when the user gives none
  (found in public sources, recorded from a real implementation, or
  generated from the spec with the new `scripts/make_pcap.py` and marked
  synthetic), evaluates the green plugin on it with the new
  `scripts/pcap_eval.py` (mmt-dpi without and with the plugin: recall,
  foreign frames, attribute values and, with tshark, field agreement), and
  keeps a work folder with the request, the inputs and their sources, the
  capture, each loop run's envelopes and notes, the evaluation and a
  report, to review or resume the work later.
- Two semantic checks left out of #51 (#53), run by every command that
  analyses a model. A define named like a macro, constant, type or
  protocol macro that the SDK profile records (ethernet's
  `PROTO_IP = 15`) is the new error `model.define-sdk-name`, its related
  location the SDK header: the generated header would redefine the SDK's
  macro, and the model's expressions would read the define's value where
  they name the SDK's. A constant `data_len` other than a fixed-width
  type's width (`MMT_U16_DATA` with `data_len="4"`, `MMT_U32_DATA` with 3)
  is the new warning `model.data-len-width`, naming both widths
  (`docs/behaviour-changes.md`, rows 36 and 37). Decisions: the define
  check is an error, not a warning, since the C would silently use another
  protocol id; it is case-sensitive, as C is, so `define proto_ip` is
  accepted, and an expression that names `PROTO_IP` exactly now reads the
  SDK's macro, not that define (PDL names are otherwise case-insensitive).
  `MMT_DATA_POINTER` is not width-checked: it is stored as a pointer into
  the packet whatever its length. The width check is a warning, not an
  error: a field narrower than its integer type (24 bits in
  `MMT_U32_DATA`) is read correctly from `data_len` bytes by the new
  generator, unlike Java's fixed-width reads, and a longer integer is
  already the error `model.integer-length` at generation. A user hook's
  `data_len` (no offset) is not checked, as it only places what follows.
  No corpus model or example is affected (ethernet's model does not parse).
  Importing a PDL v1 model with such a define now exits 3.
- `tests/corpus/README.md` moves its "still open" rules to "Decided
  rules", worded as T1.3 (#51) implements them: `offset()`/`len()`,
  literal in-struct offsets after alignment stops and, also implemented
  (T1.5, behaviour change 19) though #53 did not list it, field names that
  are C keywords. The section had no other entry, so it is removed.
- `scaffold --skip-until HEX` (a `tcp` parent only; another is
  `usage.conflicting-options`, exit 2) skips each direction's bytes of
  each TCP session up to the end of a byte pattern, found across segments:
  `0d0a0d0a` skips a WebSocket session's HTTP upgrade, and a frame in the
  segment of the 101 answer becomes a payload of its own (#102). The
  `--json` result has `skip_until`, the pattern in hex or null.
- `scaffold` proposes bit fields (#102): a byte whose bits vary
  independently is cut into `field_<offset>_b<bit>` fields in a struct
  `bits_<offset>` of `plugin.proposed.yaml`, and the packet tests give
  their `bit_offset` and `bit_width`, as `result.skeleton.fields` does.
  Runs of varying bits are groups, a constant bit between two varying ones
  is taken as varying, two groups that do not vary independently (one's
  value seen with two of the other, both ways) are merged, and the top bit
  of a run is a flag of its own when the two directions of each
  connection seen both ways set it to opposite values and the rest of the
  run varies within a direction (WebSocket's MASK, DNS's QR); a byte
  constant within each direction (a per-flow identifier such as RTP's
  SSRC), or unrelated one-way flows, are never cut by this rule, so a
  4-byte identifier stays one field. On a WebSocket session it
  proposes FIN, RSV1-3, the opcode, MASK and the 7-bit length
  (`tests/unit/scaffold/test_command.py`, `test_sdk.py`). A byte left with
  one varying group, or with fewer than 4 distinct values (too little
  evidence), stays one field, so the proposals of the demo captures are
  unchanged.

### Changed

Changes made on `dev` after this entry was first drafted (2026-11-15),
relative to that draft. None of it was released before 0.1.0.

- The mmt-plugin-generator skill (0.3.0) records and crafts captures
  through the `cyberlab` skill (`montimage-projects/cyberlab`,
  `skills/cyberlab`), declared in its frontmatter `dependencies`
  and acquired with `asm deps acquire` only when Step 1 needs it: a
  protocol-capture mission in an isolated Docker lab (`lab capture`, the
  capture's origin **recorded**) or `cyberlab craft` (`crafted
  (synthetic)`, **synthetic**), each verified against expectations written
  before it exists and handed back with its provenance. Recording on the
  host's loopback interface is gone. Without cyberlab the skill generates
  the capture with `scripts/make_pcap.py`, marked synthetic, and says why.
- CI runs the tshark tests with the real tshark (#128): every leg of the
  "Generated code" job installs the distribution's tshark without prompts
  (step "Install tshark"), then runs `scaffold --tshark` on the DNS, ARP
  and WebSocket samples (`tests/unit/scaffold/test_sdk.py`) and
  `pcap_eval.py`'s drift check against tshark
  (`tests/unit/skill/test_sdk.py`). Both steps set `MMT_REQUIRE_TSHARK=1`,
  which makes those tests fail instead of skipping when tshark is missing;
  without it they still skip, as in the Python jobs.
- `pcap_eval.py` with tshark (#123): every missed or foreign frame and
  every field mismatch is a drift to fix or accept, so `--min-recall`
  applies only without tshark, and `--min-agreement` and `--max-foreign`
  are accepted and ignored (`report.json`'s `thresholds` keeps
  `min_recall` only). The evaluation guide accepts a field drift with
  `--accept` instead of dropping its `--field`.

- `scaffold` under a `tcp` parent follows each direction of each
  connection as a stream (`src/mmt_plugin/pcap/streams.py`, #102): a
  payload is a segment's new bytes in sequence order (from the SYN, or
  the first segment seen), a retransmission is skipped and an overlap cut
  off, a segment after missing bytes waits for them, and a SYN with a new
  initial sequence number starts a new session. `result.packets.skipped`
  has three new reasons, `retransmission`, `gap` (more than 64 segments
  waiting in a direction, or 1024 in all directions, which gives the
  direction up until a new SYN, so memory is bounded by these caps, or
  still waiting when the capture ends) and `skip-until`. Before, each
  segment was a payload as captured, retransmissions and handshakes
  included. Decided, of what #102 lists: segments are not split into
  messages nor joined (several WebSocket frames in one segment stay one
  payload, one frame over several segments stays several): that needs the
  protocol's length rule, which is what the proposal is drafting, so it
  is left to the user's hooks, as `examples/websocket/` does. A length
  field that selects the header's length (WebSocket's 126 and 127) is not
  proposed either: the length rule still looks for one fixed field whose
  value is the payload length minus a constant. `--skip-until` takes a
  byte pattern only, not a number of payloads per session: a pattern also
  finds the end of a handshake whose last segment carries the first
  message, which a count cannot.
- SDK profiles have an `entry_point` (#56, N12): the callback role, the
  symbol mmt-dpi looks up in a plugin (`init_proto`) and the macro of a
  plugin built into the core (`CORE`). The generator takes both names
  from it instead of writing them itself; the generated code is
  unchanged. The template test also refuses an SDK struct field written
  as a member access (`->caplen`). Decided: `headercheck` does not check
  `entry_point`, which no header declares; loading every generated plugin
  (`test_compile.py`) does.
- The agent skill `skills/mmt-plugin-author/` is renamed
  `skills/mmt-plugin-generator/`. Its steps are renumbered: 0, the work
  folder; 1, the capture; 2, the project; 3, the drafts; 4, the loop; 5, the
  envelope; 6, the capture evaluation.
- Styled output (#54, N5): the width that boxes and tables are drawn to is
  at most 500 cells (`ui.streams.MAX_WIDTH`), whatever `COLUMNS` or the
  terminal says; `COLUMNS=100000` draws a 500-cell box
  (`docs/design/cli.md`, section 10).
- zsh completion (#54, N8): `-h`, `--help` and `--version` are no longer
  offered once another option is on the line, and an option of an argparse
  mutually exclusive group no longer offers the group's other options.
  Decided: `--version` is excluded after another option although
  `mmt-plugin --json --version` is valid (it prints the version envelope);
  typing it in full still works. bash and fish completion are unchanged:
  the issue asked for zsh, whose `_arguments` has exclusion lists. No
  built-in command has a mutually exclusive group yet; the test command
  of `tests/unit/test_completion.py` has one.

### Removed

- The Java generator: its sources, jars, ANTLR grammar and NetBeans
  project (#31). The frozen Java output the parity test reads is kept in
  `tests/java-output/`.

### Fixed

Changes made on `dev` after this entry was first drafted (2026-11-15),
relative to that draft. None of it was released before 0.1.0.

- The mmt-plugin-generator skill's `scripts/pcap_eval.py` compares a
  tshark boolean field (a flag bit, which tshark 4.x prints as `True` or
  `False`) with the plugin's `1` or `0` by value, so a correct flag
  attribute is no longer reported as drift. Seen on the DNS example's
  header flags against a recorded capture.
- `mmt-plugin scaffold --tshark` (#129) reports a tshark that its timer
  killed as a timeout ("tshark did not finish ... in N seconds", with its
  hint), not as "tshark's PDML output does not parse" when the output the
  kill cut short does not parse. Output that does not parse from a tshark
  the timer did not kill is still a parse error. Both are
  `sdk.tshark-failed` (exit 4), as before.
- The mmt-plugin-generator skill's `scripts/pcap_eval.py` (#130) compares
  each `--field` with tshark once per evaluation instead of twice, and an
  `--accept <key>=<reason>` whose reason has a `|` or a line break stays
  in its cell of the "Drift against tshark" table of `report.md` (the `|`
  escaped, each line break a space). `report.json` keeps the reason as
  given.
- `generate` after an interrupted run (#56, N2): it writes a journal,
  `plugin.lock.pending`, next to `plugin.lock` before its first write
  (each file it is about to write or remove, with its sha256 before and
  after), and removes it after the lock. The next run, with the old model
  or the new one, accepts a file whose sha256 the lock or the journal
  lists, so it no longer reports `state.modified` for files nobody edited
  and needs no `--force`; `--check` reports `state.stale`. A run keeps the
  entries of the journal it finds (two interruptions in a row), journals a
  file `--force` overwrites only as it writes it (an interrupted `--force`
  run does not adopt the hand edit), counts a leftover journal as drift
  for `--check`, and refuses a directory in its place
  (`state.invalid-lock`). Decided: fix
  the code rather than correct `docs/design/cli.md` section 8 to the old
  guarantee; a journal that cannot be read is ignored (the run is then as
  strict as before); `init`'s `.gitignore` does not list the journal,
  which exists only after an interrupted run.
- `generate --strict` (#56, N3) also fails, before anything is written, on
  the warnings found while planning the writes: `state.kept` and the
  `--force` warnings, exit 7. The model's and the profile's warnings are
  still checked first. `docs/design/cli.md` ("Details fixed by #14") is
  the repository's record of #55's decision 13 and says so; #55's own
  description is not edited.
- `generate` and what is in the way (#56, N4): a directory (or any file
  that is neither a regular file nor a symbolic link) where a generated
  file goes is `state.modified`, and a directory named `plugin.lock` is
  `state.invalid-lock`, both exit 7, also with `--check`, and never
  replaced, even with `--force`; the hint is to move or delete it, no
  longer `--force`. An `--output` (or a default `generated/`) that is, or
  is under, an existing file is `usage.invalid-value` (exit 2), no longer
  `internal.io` (exit 1). Decided: no new code; `state.modified` and
  `state.invalid-lock` say "(a directory, never)" as `init`'s
  `state.file-differs` and `import`'s `state.output-differs` already do.
- `generate -o DIR` from inside a project with a `DIR` outside it (#56,
  N10) writes its own `plugin.lock` in `DIR` and no longer rewrites the
  project's. An output is the project's when its path or its real path is
  inside the project, so a `generated/` linked elsewhere keeps the
  project's lock.
- `generate --force` with `--check`, `--dry-run` or a refused run (#56,
  N11) says `would be overwritten (--force)` or `would be removed
  (--force)`; the warning of an invalid lock that `--force` ignores no
  longer repeats the lock's name, which is its location.
- `docs/design/cli.md` (#56, N9): a modified file that the lock lists and
  that is no longer generated is refused (`state.modified`, exit 7,
  `--force` removes it), as the code always did; `state.kept` is for one
  that is not a regular file of the output directory. Decided: keep the
  code and fix the sentence, as the review proposed; a maintainer may
  still choose the other way.
- `val()` of 2^63 or more (#56, N7): already fixed on `dev` by #55 (the
  value fails the evaluation). Added: the rule in `docs/plugin-yaml.md`
  (Expressions) and a packet test against the SDK on `ff` x 8, where both
  branches of `if (val(big) > 0)` are absent
  (`tests/unit/packettest/test_sdk.py`). Decided: a test there rather
  than a corpus model, since the corpus describes the Java tool's
  constructs.
- Styled output (#54, N1): `cell_width`, and `fit`, `box` and `table`
  with it, count an emoji sequence as the 2 cells a terminal draws: a ZWJ
  sequence, a regional-indicator flag, an emoji with a skin-tone modifier,
  a character with VS16, a keycap; `fit` never cuts one in the middle. It
  uses `unicodedata` only, with an approximation of
  Extended_Pictographic (the emoji blocks), so an emoji outside them is
  not joined. Decided: user text keeps its ZWJ escaped as `\u200d`
  (`ui.render.escape` escapes every format character, #46), so a ZWJ
  sequence draws joined only in text a renderer wrote; a lone regional
  indicator counts 1, as `unicodedata` says.
- Styled output (#54, N2): a table given a width below its minimum (one
  cell per column plus the gaps) cuts each line to that width with an
  ellipsis, instead of drawing it wider. Decided against dropping columns
  or gaps first: a cut line keeps the first columns readable and the
  rule is the one `box` already applies to a long line.
- Styled output (#54, N3, N4): `meter(nan)` draws every cell empty and
  ` n/a` instead of 100%, and an infinity clamps to 0% or 100%.
  `sparkline` no longer raises on a NaN or infinite sample: a NaN is a gap,
  an infinity clamps, `min` and `max` are of the finite samples (`n/a`
  when there is none) and a NaN, infinite or non-positive `ceiling` draws
  every level 0. `gradient_rgb` takes any float the same way.
- Tests (#54, N7): already done on `dev` before this change (#55, which
  found completion by name); the contract test now also finds the dummy
  command by name, and the completion tests derive the command list from
  the registry, so registering a command breaks none of them. The zsh
  completion test (#54, R1, R2) also has a file next to the directory, to
  show `-C` and `--project=` complete directories only, clears an
  exported `FPATH`, and gives each line 10 s inside an outer limit of
  10 s per line plus 60 s, so a broken setup ends in a readable diff.
  N6 (bidi controls) was #46, closed.

- `examples/websocket/` and `examples/ocpp/` (#104): their sessions get
  mmt-dpi's long session timeout (600 s, as its HTTP's), so a connection
  idle for more than a minute keeps its state: `websocket_example` no
  longer loses the rest of such a stream, and `ocpp_example` no longer
  reports a CALL retransmitted after a long silence as a new one. After a
  lost frame header, both start again at the first segment that starts
  with a valid header, not inside a frame. `permessage-deflate` frames
  stay unread (a documented limit). The use case's A1 and A4 counts are
  measured again: A1 is within 31 frames and 5 messages of tshark.
- PDL v1 (#48): an error inside a quoted value whose closing quote is
  missing is reported once. `offset="BAD scope="packet"` gave a second,
  spurious `model.syntax.unexpected-token` at `packet`; the parse now stops
  at the first error (`docs/behaviour-changes.md`, row 42). Branch
  coverage, #48's optional N7, was decided against: it needs a new dev
  dependency, a `uv.lock` change and CI changes, while the parser's
  constructs are already enumerated by `@covers` and each syntax code has a
  test. It can be added later, project-wide, as its own change.
- SDK detection (#50, F6): the SDK version is read from the `VERSION`
  macro of `mmt_core.h` outside its comments, so a `#define VERSION`
  inside a `/* */` or `//` comment before the real one is no longer taken
  for it. The header check strips comments the same way, leaving string
  literals alone (`"/*"` starts no comment), after joining continued
  lines, so a `//` comment ending in a backslash also hides the next line.
- SDK profiles (#50, F7): the loader rejects a `$comment` that is not a
  string, and one below the top level, as the schema does, and the schema
  rejects an empty `c_std`, as the loader does. A test runs both on about
  2,200 mutations of the bundled profile; they agree on every one except
  the loader's cross-reference checks.
- `python -m mmt_plugin.sdk.headercheck` (#50): the completeness check of
  `parents.ids` counts every `PROTO_*` macro a header defines, whatever its
  value (`(PROTO_NAS5G + 1)`) and on continued lines, not only literal
  one-line numbers: each must be an id, in `not_ids`, the `_ALIAS` of a
  listed id or a `PROTO_CLASS_*` macro. mmt-dpi 1.10.2's headers pass
  unchanged. `tests/check_headercheck_mutations.sh` also changes
  `PROTO_MAX_IDENTIFIER`, `PROTO_UNKNOWN`, `PROTO_META` and adds such
  definitions, and must see each fail.
- SDK profile values (#50, F3): already done on `dev` before this change
  (#49, #51): the profile records, and the header check asserts, the value
  of `Max_Alias_Len`, `PROTO_MAX_IDENTIFIER`, `PROTO_UNKNOWN`,
  `PROTO_META` and every id of `parents.ids`, the values the tool uses as
  numbers. Decided: the other constants (`Classified`,
  `MMT_CLASSIFY_MATCHED`, `SCOPE_PACKET`, the `MMT_*` data types...) keep
  no value, since generated code names them and the header gives their
  value at compile time; the profile's `$comment` says so, and a test fails
  when the code reads the value of a constant whose value is not recorded.
  A new test also checks the run-time registry against the profile (#50,
  review of #51): with all the package's plugins loaded, mmt-dpi registers
  exactly the profile's ids, under their aliases. It runs, with
  `MMT_GOLDEN_SDK`, in `tests/unit/test_sdk_registry.py`, which CI's SDK
  jobs already run; the `sdk-profile` CI job also runs it and requires it
  to pass (#115).
- Profile choice (#50): decided to keep the order and document it: a
  detected version with any suffix after its number, also `1.10.2.post1`,
  `1.10.2+git` or a Debian revision `1.10.2-1`, ranks below its release,
  like a pre-release (`docs/design/cli.md`, section 9). The version comes
  from the `VERSION` macro, which a release sets to its plain number, and
  a profile too old is the safe side.

[Unreleased]: https://github.com/Montimage/mmt-plugin-generator/compare/v0.2.0...HEAD
[0.2.0]: https://github.com/Montimage/mmt-plugin-generator/compare/v0.1.0...v0.2.0
[0.1.0]: https://github.com/Montimage/mmt-plugin-generator/releases/tag/v0.1.0
