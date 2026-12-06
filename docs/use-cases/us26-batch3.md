# US26 batch 3: plugins for the MMT rules that parsed payloads by hand

Issues #178, #179, #180 and #181. In the US26 batch 3 benchmark
(security-rule-generator#91, branch `feat/91-attack-us26-batch3`,
`examples/2026-12-06-attack-us26-batch3`), mmt-dpi 1.10.3 exposed no field
of SMTP, TFTP, SNMP, DCE/RPC or LDAP, so the MMT rules read `tcp.p_payload`
or `udp.p_payload` in embedded C. Five example plugins now give those
fields, and a sixth adds fields to mmt-dpi's own DNS:

| plugin | issue | protocol name in rules |
|---|---|---|
| [`examples/smtp`](../../examples/smtp) | #178 | `SMTP_EXAMPLE` |
| [`examples/tftp`](../../examples/tftp) | #179 | `TFTP_EXAMPLE` |
| [`examples/snmp`](../../examples/snmp) | #179 | `SNMP_EXAMPLE` |
| [`examples/dcerpc`](../../examples/dcerpc) | #180 | `DCERPC_EXAMPLE` |
| [`examples/ldap`](../../examples/ldap) | #180 | `LDAP_EXAMPLE` |
| [`examples/dns_answers`](../../examples/dns_answers) | #181 | `dns` (mmt-dpi's, extended) |

`examples/README.md` ("US26 batch 3") describes each one; the decision for
the fields of protocols mmt-dpi already parses is
[`docs/extending-builtin-protocols.md`](../extending-builtin-protocols.md).
The rules rewritten on the new fields are in [`rules/`](us26-batch3/rules),
each with a `Strength:` line and a `Fields:` paragraph saying what changed.
The traces are not committed: the packet tests hold the frames they use,
each naming its trace and sha256.

## How it was checked

All of it ran in Linux containers on an arm64 host, never on macOS:

- **The plugins.** Each project went through the skill's loop
  (`validate`, `generate`, `build`, `test`, then `test --sanitize`)
  against mmt-dpi 1.10.2 (the published package, as CI) and 1.10.3, and
  `tests/unit/examples` (with `MMT_GOLDEN_SDK`) against 1.10.2 and 1.11.0
  with gcc and clang (CI's matrix, on arm64) and against 1.10.3 with gcc. Then
  `skills/mmt-plugin-generator/scripts/pcap_eval.py` ran the five protocol
  plugins over their batch-3 traces through mmt-dpi 1.10.3 and compared
  their fields with tshark 4.2.2 frame by frame (SMTP `reply_code` and
  `command`; TFTP `opcode`, `block`; SNMP `version`, `community`,
  `pdu_type`, `request_id`, `error_status`, `error_index`; LDAP
  `message_id`, `operation`, `scope`, `result_code`, `base_dn`; DCE/RPC
  `ptype`, `call_id`, `context_id`, `opnum`, `interface_uuid`,
  `auth_level`, `frag_length`): every expected frame was classified, with
  no open drift. One drift is accepted: `ldap_example.base_dn` keeps 63
  bytes, the limit of `MMT_STRING_DATA`. On `tftp-config.pcap`, tshark
  does not follow the configuration transfer by itself (frames 7 and 8,
  which `-d udp.port==33299,tftp` decodes as DATA and ACK of block 1), so
  `pcap_eval` warns that the plugin claims them. `dns_answers`' own
  protocol is never classified on real traffic, so it was checked with
  `mmt-plugin run --protocol dns` (its six attributes on mmt-dpi's `dns`
  in every DNS packet of the two DNS traces) and by the rule 440 replay.
- **The engine.** `attack-us26-b2/mmt:1.2.20`, the batch-3 image (MMT-DPI
  1.10.3 6a0afb46, mmt-security 1.2.20 a78a4fd), and a derived image that
  loads the plugins, built from it with the plugins compiled against its own
  `/opt/mmt` (profile 1.10.2 pinned):

  ```dockerfile
  FROM attack-us26-b2/mmt:1.2.20
  COPY so/ /opt/mmt/plugins/          # mmtp_<label>.so of the six plugins
  RUN cd /opt/mmt-security && make gen_dpi \
   && rm -f src/*.o src/lib/*.o compile_rule rule_info mmt_sec_standalone \
   && make compile_rule rule_info standalone
  ```

  `make gen_dpi` regenerates mmt-security's `mmt_dpi.h` with the plugins'
  protocols and attributes; without it `compile_rule` refuses the rules.
- **The replay.** For each rule, `compile_rule <id>.so <rule>.xml -Werror`,
  then `mmt_sec_standalone -t <pcap>` on each trace from a directory holding
  `rules/<id>.so`, counting the CSV alerts with the rule's id: the 57
  batch-3 traces, the 4 `lab/mmt/G1/pcap` extras (gpo-objcat,
  gpo-base-benign, smb-files-benign, winreg-net-setvalue) and the batch-2
  DCSync and trust-discovery traces, 64 in all. The batch-3 rules ran in the
  batch-3 image, the rewritten ones in the derived image.

## Results

Every rewritten rule gives the batch-3 rule's alert count on each of the 64
traces (alerts listed; 0 on every other trace, both ways;
[`replay.tsv`](us26-batch3/replay.tsv) has every rule and trace):

| rule | plugin fields | batch-3 rule | rewritten rule |
|---|---|---|---|
| 382 WINREG write | `DCERPC_EXAMPLE` ptype, first_frag, interface_uuid, opnum | winreg-modify 2, winreg-net-setvalue 2 | the same |
| 383 DCShadow DRSReplicaAdd | the same fields | dcshadow 1 | the same |
| 384 LDAP GPO enumeration | `LDAP_EXAMPLE` operation, scope, filter | gpo-discovery 1, gpo-objcat 1 | the same |
| 395 internal phish link | `SMTP_EXAMPLE` is_client (gate only) | internal-phish 1 | the same |
| 396 macro attachment | `SMTP_EXAMPLE` in_data, filename, content_type | phish-attachment 1 | the same |
| 398 SMTP recipient enumeration | `SMTP_EXAMPLE` is_client, command, rcpt_count, reply_code, enhanced_status, reply_text | email-enum 1 | the same |
| 435 SNMP MIB walk | `SNMP_EXAMPLE` pdu_type | snmp-enum 1 | the same |
| 437 TFTP OS image | `TFTP_EXAMPLE` is_request, mode, extension | tftp-os-image 1, tftp-os-upload 1 | the same |
| 440 DNS fast flux | `dns` qr, opcode, rcode, qdcount, ancount and the extension's qname, a_count, a_ttl_max, a_addresses | dns-fastflux 1 | the same |

The same nine rules, batch-3 and rewritten, also agree on every one of the
113 `profiles/` variants of the traces (bad checksums, pcapng): 1017 runs,
no difference.

The threshold rules were also swept through their environment variables on
the attack trace, the batch-3 rule and the rewritten one side by side: 435
fires up to `MMT_SEC_SNMPWALK_NEED=122` and not from 123 (snmp-enum has 122
GetNext requests), 398 fires at 5 rejections and at 10 abandoned probes and
not at 6 or 11, 440 fires at `MMT_SEC_FLUX_TTL=30` and not at 29 (both ways
each time). 382, 383, 384 and 437 no longer need an embedded function;
398, 435 and 440 keep one only for their counters; 395 still reads the
message body from `tcp.p_payload` (the body is not a plugin field).

## What loading the plugins changes

The protocol plugins claim their sessions before mmt-dpi's dissector, so
mmt-dpi no longer classifies them: with the six plugins loaded, the batch-3
rules 395, 396 and 398 (gated on `smtp.packet_count`) gave no alert,
hence the 395 and 396 above, while 380, 382, 383, 384, 399, 435, 437 and
440 kept their verdicts (they read `tcp.*`, `udp.*` or `dns.*`).
`dcerpc_example` takes port 445 from mmt-dpi's `smb` (no batch-3 rule
reads `smb.*`). The DNS extension changes nothing for mmt-dpi's `dns`.

## Limits

- A segment reports the first command, reply, message or PDU that ends in
  it, with counts of the rest: the batch-3 traffic has one per segment, but
  pipelined SMTP or stacked LDAP and RPC can hide a second one from a rule.
- Rule-readable strings hold 63 bytes; longer values (an LDAP filter, a
  TFTP file name, an SMTP argument) are `MMT_BINARY_VAR_DATA` and need an
  embedded function (`docs/extending-builtin-protocols.md`, "What
  mmt-security can read").
- Cleartext only: a signed or sealed LDAP session reports `sasl_wrapped`;
  an SMB 3 encrypted message, `smb2_encrypted`; SMTP after STARTTLS,
  `tls`. A sealed DCE/RPC request (auth_level 6) still shows its interface
  and opnum.
- `dcerpc_example` keeps a binding for the session's life (the batch-3
  rules, 3600 s) and 16 pipes per session.
