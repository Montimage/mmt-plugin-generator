# Adding fields to protocols mmt-dpi already parses

Issue #181. In the US26 batch 3 benchmark (security-rule-generator#91), five
MMT rules needed fields of protocols that mmt-dpi 1.10.3 already dissects:
SMB2 file names (rule 380), DNS answers with their TTL (440), the TLS
certificate (418), the SSH banner (441) and the HTTP body (400-402). A
plugin that claimed those sessions would take them from mmt-dpi's own
dissector. This page records what a plugin can do instead, the decision for
each field, and the mmt-dpi changes the rest needs. Every finding below was
measured in a Linux container with mmt-dpi 1.10.3 and mmt-security 1.2.20 on
the batch-3 traces (`docs/use-cases/us26-batch3.md` has the setup).

## Three ways to get a field

1. **A protocol plugin that claims the session.** The plugin registers its
   own protocol under TCP or UDP with a lower weight than mmt-dpi's dissector,
   so its classification runs first (`examples/smtp`, `examples/ldap`,
   `examples/dcerpc`, `examples/tftp`, `examples/snmp`). The plugin
   then owns the whole session, so mmt-dpi no longer classifies it, and a
   rule on mmt-dpi's attributes of that protocol stops matching. Measured:
   with `smtp_example` loaded, the batch-3 rules 395, 396 and 398, gated on
   `smtp.packet_count`, gave no alert. Use this when mmt-dpi's dissector gives
   nothing a rule needs, or when it does not classify the traffic at all.
2. **An extension of mmt-dpi's protocol.** A plugin registers more
   attributes on a protocol that mmt-dpi already registered:

   ```c
   protocol_t *dns = get_protocol_struct_by_id(PROTO_DNS);
   register_attribute_with_protocol(dns, &metadata); /* id, alias, type, extraction function */
   ```

   Both functions are exported by `libmmt_core` 1.10.3 (`plugin_defs.h`).
   mmt-dpi keeps classifying the traffic, its own attributes and the rules on
   them are unchanged, and the new attributes are read as `dns.<alias>`.
   `examples/dns_answers` is the working example: its
   `<label>_hook_register_parents` registers six attributes on mmt-dpi's
   `dns`, and rule 440, rewritten on them, keeps its batch-3 verdicts. The
   limits:
   - the extraction function runs only on packets that mmt-dpi classifies as
     that protocol: an extension cannot fix a classification that mmt-dpi
     misses;
   - it sees the packet, at that protocol's offset, and keeps no state of
     mmt-dpi's dissector (a field that needs TCP reassembly needs the plugin's
     own state, as the protocol plugins keep);
   - the attribute ids must be free in that protocol: mmt-dpi publishes no
     range for them (1.10.3's `dns` uses 1 to 18 and 4096 and up; the
     example uses 101 to 106), and `register_attribute_with_protocol` fails
     on an id or a name already taken, which fails the plugin's load;
   - the plugin's file must load after mmt-dpi's (`mmtp_<label>.so` sorts
     after `libmmt_tcpip.so`).

   `mmt-plugin` has no model key for an extension yet: the plugin is an
   ordinary project whose own protocol (no parent, so nothing classifies it)
   carries the same attributes, so that `mmt-plugin test` can test the
   extraction on packet tests, and its hook registers them on mmt-dpi's
   protocol. A future `plugin.yaml` key (say `extends: dns`) could
   generate that registration; it is not needed for the example.
3. **A change in mmt-dpi.** Needed when mmt-dpi does not classify the
   traffic and a plugin cannot take it without breaking other rules, when the
   field needs mmt-dpi's own reassembly or state, or when an attribute exists
   but is never filled.

## What mmt-security can read

- A plugin's protocol and attributes reach rules only after mmt-security's
  `mmt_dpi.h` is regenerated with the plugin installed (`make gen_dpi`, then
  rebuild `compile_rule` and `mmt_sec_standalone`); without it,
  `compile_rule` stops with `Protocol ... has not implemented yet`.
- A plugin's registered name is its label upper-cased (`SMTP_EXAMPLE`); an
  extension's attributes keep the protocol's name (`dns.qname`).
- Strings: mmt-security compares `MMT_STRING_DATA` (at most 63 bytes, the
  only string type the generator's SDK profile gives) as a string.
  `MMT_BINARY_VAR_DATA` (1024 bytes) reaches a rule as the whole
  `mmt_binary_var_data_t` (a `uint32_t` length, then the bytes), usable only
  from an embedded C function (`src/lib/dpi_message_t.h` in mmt-security
  1.2.20). Long values (an LDAP filter, a file name) are therefore binary,
  and the rules read them in C.
- An event is checked only when every attribute it names is present;
  `#is_exist(proto.att)` takes an attribute out of that filter, so one event
  can read a command-only and a reply-only field (rule 398). An absent number
  reaches an embedded function as 0, an absent string as `NULL`.

## The decision per field

| field (rule) | mmt-dpi 1.10.3 on the batch-3 traces | decision |
|---|---|---|
| SMB2 tree and file name per CREATE (380) | Port 445 was classified `smb` only in sessions that open with an SMB1 NEGOTIATE (0x72): `winreg-modify.pcap`, 101 packets `tcp.smb`; `smb-collection.pcap`, SMB2 only, 132 packets `tcp.unknown`. `smb`'s attributes are SMB1's (`nt_create_file`). | **Plugin task (protocol plugin), and mmt-dpi.** An extension of `smb` would not run on `smb-collection.pcap`. A plugin that claims port 445 reads SMB2 itself: `examples/dcerpc` does, and already reads each CREATE's name (its `pipe`); SMB2 command, tree and file name fields belong there (only one plugin can own the port). mmt-dpi should classify SMB2 without an SMB1 negotiate and expose SMB2 fields (issue 1 below). |
| DNS answers with TTL (440) | `dns` is classified on every DNS packet. `dns.answers` is filled, but it is an `MMT_DATA_POINTER` to mmt-dpi's own list, which rules cannot read; there is no question name and no TTL. | **Plugin task (extension), done:** `examples/dns_answers` adds `dns.qname`, `dns.a_count`, `dns.a_ttl_min`, `dns.a_ttl_max`, `dns.answer_ttl_min` and `dns.a_addresses`; rule 440 rewritten on them keeps its verdicts. Typed answer attributes in mmt-dpi would serve every rule without a plugin (issue 2). |
| TLS SNI (418) | `ssl.server_name` is filled on the ClientHellos (3 packets of `g3-tls-c2/msf-tls.pcap`, 8 of `benign.pcap`), with `ssl.tls_sni_hidden`. | **Exists in mmt-dpi.** No plugin needed. |
| TLS certificate subject, issuer, SAN (418) | No attribute. The Certificate message of `msf-tls.pcap` fits one 1288-byte segment, but a real chain spans several, and TLS 1.3 encrypts it. | **mmt-dpi task** (issue 3): it needs the handshake reassembled, which a plugin under `ssl` does not get. An extension could read a Certificate that fits one segment; that would miss most real chains, so it was not written. TLS 1.3 certificates are out of reach for any passive reader. |
| SSH version banner (441) | `ssh-benign.pcap` (OpenSSH) is classified `ssh` (51 packets); `ssh-hw-addition.pcap` (`SSH-2.0-dropbear_2022.83`, port 22) is `tcp.unknown`. | **mmt-dpi task** (issue 4). An extension works where mmt-dpi classifies SSH: a test plugin registering `ssh.banner` (`get_protocol_struct_by_id(PROTO_SSH)`) loaded and extracted the OpenSSH banner. It cannot see the dropbear session, the one rule 441 is for. A protocol plugin claiming every session whose first bytes are `SSH-` would take OpenSSH sessions from mmt-dpi's `ssh` too. |
| HTTP response body (400-402) | `http.data` exists and is never filled: 0 of 14 `http` packets of `driveby-exe-download.pcap`, 0 of 19 of `webshell.pcap`. | **mmt-dpi task** (issue 5). A plugin cannot take HTTP from mmt-dpi without losing every `http.*` attribute (#98); an extension sees each segment but not where mmt-dpi's HTTP parser is in the message. |

## Proposed mmt-dpi issues

Not filed (issue #181 asks for the list):

1. **smb: classify SMB2 without an SMB1 negotiate, and expose SMB2 fields.**
   A port-445 session that starts with an SMB2 NEGOTIATE stayed `tcp.unknown`
   (`smb-collection.pcap`); one that opens with an SMB1 NEGOTIATE was
   classified (`winreg-modify.pcap`). Wanted: `smb.smb2_command`, the TREE_CONNECT
   path, the CREATE file name and FileId, per message.
2. **dns: answer records as typed attributes.** `dns.queries`,
   `dns.answers` and `dns.auth_records` are `MMT_DATA_POINTER`, which
   mmt-security cannot read. Wanted: the question name, per-type answer
   counts, the answers' TTLs (smallest, largest) and their A and AAAA
   addresses, as `examples/dns_answers` adds them.
3. **ssl: the certificate's subject, issuer and SAN (TLS 1.2 and earlier),**
   with the handshake reassembled across segments.
4. **ssh: classify every RFC 4253 identification string (dropbear), and add
   the client and server banners as attributes.**
5. **http: fill `http.data`, and add a numeric `http.status_code`.**
   `http.response` gives "200 OK" as a string.
6. **Plugin API: a reserved range of attribute ids for extensions,** so an
   extension cannot collide with a later mmt-dpi attribute, and a documented,
   supported way for a plugin's classifier to run under one of mmt-dpi's
   protocols (1.10.3 has none; 1.11.0's
   `mmt_protocol_set_process_claimed_layer` is set on the parent protocol and
   was not tried here on mmt-dpi's own).
