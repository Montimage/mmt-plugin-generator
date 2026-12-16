# mmt-plugin user guide

`mmt-plugin` turns a protocol model, `plugin.yaml`, into an
[mmt-dpi](https://github.com/Montimage/mmt-dpi) protocol plugin: it
generates the C sources, builds `mmtp_<label>.so` against an installed
mmt-dpi, tests it on packets whose expected values you write down, and
installs it where mmt-dpi loads plugins. This guide walks through a project
from `init` to `install`, then covers the other commands and the
machine-readable output.

- [Install mmt-plugin](#install-mmt-plugin)
- [Get mmt-dpi](#get-mmt-dpi)
- [Create a project](#create-a-project)
- [Write the model](#write-the-model)
- [Validate and generate](#validate-and-generate)
- [Your code: the hooks](#your-code-the-hooks)
- [Build](#build)
- [Packet tests](#packet-tests)
- [Install the plugin](#install-the-plugin)
- [Use the plugin in mmt-security rules](#use-the-plugin-in-mmt-security-rules)
- [Draft a model from a capture](#draft-a-model-from-a-capture)
- [Run the plugin over a capture](#run-the-plugin-over-a-capture)
- [Check the plugin against tshark](#check-the-plugin-against-tshark)
- [Start from a PDL v1 model](#start-from-a-pdl-v1-model)
- [Shell completion](#shell-completion)
- [Scripts, CI and agents: `--json`](#scripts-ci-and-agents---json)
- [Settings and where they come from](#settings-and-where-they-come-from)
- [The example projects](#the-example-projects)

The commands below run from the root of a checkout of this repository: some
use its files (`examples/`, `tests/corpus/`, a sample capture). CI runs every one
of them (`tests/unit/docs/test_commands.py`) except the blocks marked
`doc:skip`: they need the network to clone the repository or download
mmt-dpi (CI's own SDK jobs fetch and verify the package with the same
script, `tests/fetch_mmt_dpi_package.sh`), or a published release.

## Install mmt-plugin

`mmt-plugin` is not published yet: there is no PyPI package and no release
(the first release is plan task T5.5, #32). Until then, install it from a
checkout of this repository. It needs Python 3.10 or later and Linux (amd64
or arm64); building and testing plugins also need gcc or clang.

<!-- doc:skip needs the network -->
```sh
git clone https://github.com/Montimage/mmt-plugin-generator.git
cd mmt-plugin-generator
```

With [uv](https://docs.astral.sh/uv/), install the checkout as a tool, which
puts `mmt-plugin` on your `PATH` (`pipx install .` does the same with pipx):

<!-- doc:run install -->
```sh
uv tool install .
mmt-plugin --version
```

Or build a wheel and install that, for example on another machine:

<!-- doc:run install -->
```sh
uv build --wheel --out-dir dist
uv tool install --reinstall dist/mmt_plugin-*-py3-none-any.whl
mmt-plugin --version
```

Inside the checkout, `uv run mmt-plugin ...` runs the checkout's code
without installing it (that is how `AGENTS.md` runs it).

### From a release

Once a release is published ([`docs/releasing.md`](releasing.md)), each
GitHub release of this repository carries the wheel, the sdist, the JSON
Schemas of the `--json` output and of `plugin.yaml`
(`mmt-plugin-schemas-<version>.tar.gz`), a `SHA256SUMS` and a provenance
attestation. Install the wheel straight from the release:

<!-- doc:skip needs a published release -->
```sh
uv tool install https://github.com/Montimage/mmt-plugin-generator/releases/download/v0.2.0/mmt_plugin-0.2.0-py3-none-any.whl
mmt-plugin --version
```

mmt-plugin is not on PyPI yet. Once a release is also published there
([`docs/releasing.md`](releasing.md), "Setup before the first release"),
`uv tool install mmt-plugin` installs it too.

`0.2.0` stands for the release's version. To check a downloaded asset,
`sha256sum -c SHA256SUMS`, then
`gh attestation verify <file> --repo Montimage/mmt-plugin-generator`.

The release also publishes a container image with mmt-plugin, gcc, clang
and mmt-dpi v1.10.2 in `/opt/mmt`, for amd64 and arm64. Run it on a
project directory as your uid:

<!-- doc:skip needs a published release and docker -->
```sh
docker run --rm --user "$(id -u):$(id -g)" -v "$PWD:/work" -w /work \
    ghcr.io/montimage/mmt-plugin:0.2.0 mmt-plugin -C demo test
```

## Get mmt-dpi

`generate` and `validate --no-sdk` need no SDK: the generator knows each
supported mmt-dpi version from a bundled *SDK profile* (1.10.2 and 1.11.0).
`build`, `test`, `install` and `doctor` need mmt-dpi 1.10.2 or later
installed: its headers, `libmmt_core` and its plugins (`libmmt_tcpip.so`).

Install it into a private prefix, without root: either build it from an
mmt-dpi checkout (the [README](../README.md#install-mmt-dpi) has the
commands), or extract the published `.deb`. `tests/fetch_mmt_dpi_package.sh`
downloads the ubuntu-24.04 package and checks its hashes; the package's
library links point to `/opt/mmt`, so make them relative:

<!-- doc:skip needs the network -->
```sh
deb="$(bash tests/fetch_mmt_dpi_package.sh "$HOME/mmt-download")"
dpkg-deb -x "$deb" "$HOME/mmt"
for l in "$HOME"/mmt/opt/mmt/dpi/lib/*.so; do ln -sfn "$(basename "$(readlink "$l")")" "$l"; done
export MMT_BASE="$HOME/mmt/opt/mmt"
```

`mmt-plugin` finds the SDK from `--sdk PREFIX`, else `MMT_BASE`, else an
`mmt-dpi.pc` on pkg-config's search path, else `/opt/mmt`. The prefix must be
absolute and hold `dpi/include/mmt_log.h`. Below, `MMT_BASE` is set, and so
is `CC` when you want clang (gcc is the default).

## Create a project

`init` creates a project directory that builds and tests green: a model, the
file for your C code and one packet test.

<!-- doc:run no-sdk -->
```sh
mmt-plugin init demo --id 960 --parent udp:dport=4433 --sdk-profile 1.11.0
```

- `demo/plugin.yaml`: the model, every command's default, of a 4-byte
  header (`version`, `kind`, `length`);
- `demo/src/demo_impl.c`: your code, one function per hook;
- `demo/tests/demo-basic.yaml`: a packet test of that header;
- `demo/.gitignore`: `build/`.

The label (`demo`) names the plugin, `mmtp_demo.so`, and the registered
protocol name, `DEMO` (always the label upper-cased: `--name` accepts no
other). mmt-security rules name the protocol that way, `DEMO.kind`, never
`demo.kind`
([Use the plugin in mmt-security rules](#use-the-plugin-in-mmt-security-rules)).
Third-party plugins use ids 950 to 999; with an SDK, `init` picks
the lowest free one when you leave out `--id`. Re-running `init` changes
nothing; it never replaces a file with other content unless you pass
`--force`. A project that an older `init` created, with a PDL v1
`model.pdl` and no `plugin.yaml`, is never written into, even with
`--force`: convert it with `mmt-plugin -C <dir> import <dir>/model.pdl`.

## Write the model

`init` wrote `demo/plugin.yaml`. It pins the SDK profile the scaffold is
written for, and declares the parent: `--parent udp:dport=4433` became a
`classify` that attaches the protocol to UDP destination port 4433 in
generated code. A parent that one match of its header identifies (an
EtherType, a UDP source or destination port) gets one, and so do TCP ports
(`tcp:port=102` is a `classify` by port, the protocol starting after the
TCP header and its options); any other (`udp:port=4433`, which matches
either port, `ip:proto=17`) is listed without `classify`, for your code to
attach:

```yaml
# The DEMO protocol plugin's model, created by mmt-plugin init. Every
# mmt-plugin command of the project reads it (docs/plugin-yaml.md): describe
# the protocol here, and keep the label and the id, which src/ is written for.
schema: 1
protocol:
  label: "demo"
  id: 960
  encoding: network    # big-endian integers
sdk:
  profile: "1.11.0"
parents:
  - protocol: udp    # udp:dport=4433
    classify:
      match:
        - {offset: 2, length: 2, value: 4433}
      offset: 8
attributes:
  - struct: demo_hdr    # at offset 0
    fields:
      - name: version
        type: uint8_t
      - name: kind
        type: uint8_t
      - name: length
        type: uint16_t
```

Edit it to describe your protocol. `-C demo` makes `demo` the project
directory, whose `plugin.yaml` every command reads; paths given as
arguments stay relative to where you run the command.

What goes in a model:

- `protocol`: the label, the id, the byte order, and the flags that add
  hooks (`context`, `session_context`, `session`, `encapsulation`);
- `attributes`: attributes at fixed or computed offsets, structs of packed
  fields and bitfields, and `if`/`then`/`else` blocks; an attribute without
  an `offset` is extracted by a hook;
- `classify_next`: which protocol comes next, and where;
- `parents`: what this protocol runs on. A parent with `classify` (a fixed
  header such as Ethernet or UDP, or TCP ports) is attached by the
  generated code; one without is attached by your code;
- `sdk.profile`: the profile to generate for.

[`plugin-yaml.md`](plugin-yaml.md) explains the format with a complete
example (expressions, offsets, the YAML subset it accepts), and the
[model reference](model-reference.md), generated from the JSON Schema, lists
every key. A model error is reported at its line and column, with a code
such as `model.schema` or `model.duplicate-name` and a hint.

## Validate and generate

`validate` checks the model and reports each check as `pass`, `warn`,
`fail` or `skip`. Without an SDK, `--no-sdk` skips the checks that need one:

<!-- doc:run no-sdk -->
```sh
mmt-plugin -C demo validate --no-sdk
```

With an SDK it also checks that the id and the name are free, both in the
SDK and among the plugins installed next to it, that the parents exist and
that the plugin file loads after `libmmt_tcpip.so`:

<!-- doc:run sdk -->
```sh
mmt-plugin -C demo validate
```

A parent that is another plugin's protocol is checked from that plugin's
project, named under `plugins` in `plugin.yaml` (see
[A parent that is another plugin](#a-parent-that-is-another-plugin)):

- `parents-exist` accepts a parent that is the label of a named project,
  or of a project one of them names, compared case-insensitively. The
  project need not be built or installed, and the check passes with
  `--no-sdk` too. A `.so` entry proves no parent (its protocol is known
  only once it loads), and an entry `validate` cannot use fails the check
  with `model.bad-plugin`, exit 3.
- `load-order` also checks that `mmtp_<label>.so` sorts after the plugin
  file of every named plugin (a project's `mmtp_<label>.so`, a `.so`
  entry's own name), since mmt-dpi loads the plugins of a directory in file
  name order and a parent must be registered first. A child labelled
  `ocpp_example` under a parent labelled `websocket_example` fails it
  (`model.load-order`, exit 3): `mmtp_ocpp_example.so` sorts first.
  With SDK profile 1.11.0 or newer the check is `warn` instead: attach
  with `register_classification_function_with_parent_protocol_deferred()`
  and the order of the files does not matter
  ([`docs/plugin-yaml.md`](plugin-yaml.md#parents)).

`generate` writes `generated/demo_mmt_plugin.h` and `.c`, and `plugin.lock`,
which records their hashes, the tool version and the profile. Commit all
three. Re-running it on an unchanged model writes nothing, and
`generate --check` (exit 7 when something would change) is a CI check that
the committed files are current:

<!-- doc:run no-sdk -->
```sh
mmt-plugin -C demo generate
mmt-plugin -C demo generate --check
```

Never edit `generated/`: `generate` refuses to overwrite a generated file
that changed since it wrote it (exit 7) unless you pass `--force`. An
interrupted `generate` leaves its journal, `plugin.lock.pending`, next to
`plugin.lock`: run `generate` again, with the old model or the new one, and
it finishes without `--force` and removes the journal. `generate -o DIR`
with a `DIR` outside the project writes its own `plugin.lock` in `DIR` and
leaves the project's alone.

## Your code: the hooks

`generate` never writes under `src/`. The generated header declares a hook
for each thing the model leaves to you, and `src/<label>_impl.c` defines
them: `init` writes it once, with every hook of the model it created. When a
model change adds a hook (an attribute without `offset`, `context: true`,
`encapsulation` without `classify_next`, ...), `build` fails with
`build.missing-hook` until you define it; its declaration is in the
generated header.

Every project has `<label>_hook_register_parents`, which the generated init
calls after attaching the parents that have `classify`. Attach the others
there (a parent whose header has a variable length, such as TCP or IPv4),
and return 0 when a registration fails, so that mmt-dpi refuses to load the
plugin instead of loading one that classifies nothing. The comment in the
scaffold shows how; `examples/tcp/` does it.

## Build

`build` compiles `build/mmtp_demo.so` from `generated/` and every
`src/*.c`, with fixed flags (`-Wall -Wextra -Werror`, hardening, and
`-Wl,-z,defs` against `libmmt_core`). It regenerates first when the
generated files are stale, and an unchanged build is a no-op (`--rebuild`
forces one). `--dry-run` prints the compiler commands:

<!-- doc:run sdk -->
```sh
mmt-plugin -C demo build --dry-run
mmt-plugin -C demo build
```

Compiler errors are reported at their file, line and column (code
`build.cc`, exit 5).

## Packet tests

A packet test is a YAML file in `tests/`: the packet's bytes (the bytes of
this protocol, from its first byte), then what the plugin must report, the
protocol, the next protocol and each attribute's value:

```yaml
schema: 1
id: "demo/basic"
summary: "One DEMO header: version 1, kind 2, length 4"
through: "udp:dport=4433"
bytes:
  - "01 02 00 04"
expect:
  protocol: "DEMO"
  proto_id: 960
  next:
    kind: "none"
  attributes:
    - name: "version"
      type: "MMT_U8_DATA"
      offset: 0
      length: 1
      value: 1
    - name: "kind"
      type: "MMT_U8_DATA"
      offset: 1
      length: 1
      value: 2
    - name: "length"
      type: "MMT_U16_DATA"
      offset: 2
      length: 2
      value: 4
```

Take the expected values from the protocol's specification, not from what
the plugin prints. The format is the test corpus's,
[`tests/corpus/README.md`](../tests/corpus/README.md#packet-files). `init`
wrote `demo/tests/demo-basic.yaml` for the model above with the id given to
`init`, so it passes as it is; it has `through` (below) because the
parent has a `classify`.

`test` builds the plugin when it is stale, loads it into a generated host
program next to the SDK's `libmmt_tcpip.so`, feeds it each packet and
compares. A failure names the attribute with its expected and actual value
(`test.packet-failed`, exit 6). `--sanitize` rebuilds with AddressSanitizer
and UndefinedBehaviorSanitizer and also runs truncated and random packets
(`--seed` and `--fuzz-count` make them reproducible); `--bench` reports
packets per second against an empty plugin and never fails:

<!-- doc:run sdk -->
```sh
mmt-plugin -C demo test
mmt-plugin -C demo test --sanitize --seed 42 --fuzz-count 200
mmt-plugin -C demo test --bench
```

For each packet test, `test` attaches the plugin to Ethernet itself
(EtherType 0x88b5), so the packets need no parent headers and the parent
classification does not run;
it is registered when the plugin loads, so a registration that fails fails
the test.

To test the parent classification too, give a packet test `through`, a
selector with `init --parent`'s syntax: `ethernet:ethertype=N`,
`ip:proto=N`, `ipv6:proto=N`, or `udp`/`tcp` with `dport` (or `port`) and
`sport`. The test then also runs as a whole frame: `test` puts the
Ethernet, IPv4 (or IPv6) and UDP or TCP headers it names in front of the
bytes and hands the frame to mmt-dpi's own stack, so your plugin must
classify it, directly above that protocol, at the offset those headers end
at (the `<parent>` failure), with the same attribute values:

```yaml
through: "udp:dport=4433"   # Ethernet, IPv4, UDP to port 4433, then bytes
bytes:
  - "01 02 00 04"
```

`init` writes it into its packet test when its parent has a `classify`,
so `test` checks the generated classification from the start. That run is
a second entry in `result.packets`, with `through`. It does
not check `next`: mmt-dpi 1.10.2 does not classify past a protocol a plugin
attached under its TCP or UDP. With `--sanitize`, its random packets run
behind the same headers.

### A parent that is another plugin

`test` loads the plugin next to the SDK's `libmmt_tcpip.so` only. When
`<label>_hook_register_parents` attaches it under another plugin's
protocol, that plugin must load first, or the registration fails and so
does the load (`test.load-failed`, exit 6). Name it under `plugins` in
`plugin.yaml`, a parent first: a project directory, or a built `.so` file,
relative to the directory of `plugin.yaml`
([`docs/plugin-yaml.md`](plugin-yaml.md#plugins)):

```yaml
plugins:
  - "../parent"      # the parent plugin's project
```

`test` then builds each named project that is stale (as
`mmt-plugin -C ../parent build` would, with that project's own
`sdk.profile` unless `--sdk-profile` or `MMT_PLUGIN_SDK_PROFILE` says
otherwise; with `--no-deps`, a stale one is `state.stale`, exit 7),
and every harness run (the packets, the session tests, `--sanitize` and
`--bench`) loads them, in that order, before the plugin, whatever their
file names. `result.plugins` lists them in that order, each with its
`project` and its `build` (`ran`, `up-to-date`, or `null` for a `.so`
file). A plugin the named projects themselves name loads first, once. An
entry that `test` cannot use (missing, neither a project nor a `.so` file,
named twice, a cycle, this plugin's label) is `model.bad-plugin`, exit 3.
The named plugins are not rebuilt with the sanitizers. `validate` reads the
same list: it finds the parent in its project and checks that the plugin
loads after it ([Validate and generate](#validate-and-generate)).

A packet test's `through` can name such a parent by its label, when its
project is named under `plugins` (a `.so` file named directly cannot be
one):

```yaml
through: "parent"                     # parent's first packet test with through
through: "parent:test=parent/basic"   # or the one with that id
through: "parent:offset=0"            # your bytes at the parent's first byte
```

The frame then starts with one of the parent project's packet tests
(`tests/*.yaml`, in file order) whose own `through` names an mmt-dpi
protocol: its lower layers (`ethernet:ethertype=0x88b6`, say), then its
bytes up to its `expect.next` offset, or all of them when it names no next
protocol, as the parent's header, then your test's bytes. `test=` picks
that test by its id; without it, it is the first. `offset=N` keeps only the
first `N` bytes of that header, from 0 to its length: with `offset=0`
your bytes start where the parent's do, for a child that its parent
classifies at its own first byte (`next.offset` 0, as `ocpp_example`
under `websocket_example` in `examples/`), so the parent's classifier
sees your bytes. Your plugin must be classified directly above the
parent's protocol (its id from the parent's `plugin.yaml`), where the
parent's header ends (`<parent>`, shown with the parent's label), and that
run checks the attributes, not `next`, as above. A label that names no
such project, or a project with no such packet test, is
`model.bad-packet-test`, exit 3. mmt-dpi 1.10.2 does not classify a layer
above a plugin it classified under TCP or UDP, so there a parent plugin
above TCP or UDP cannot be tested this way; one above Ethernet can.
mmt-dpi 1.11.0 does, for a parent with `process_claimed_layer`
([`docs/plugin-yaml.md`](plugin-yaml.md#a-parent-of-other-plugins)).

### Session tests

A packet test is one packet, with no session around it. When what your
plugin reports depends on earlier packets of the connection (an opening
handshake, a message over two segments, an answer linked to its
request), write a session test: a file in `tests/` with `session` and
`packets` instead of `bytes` and `expect`, the packets of one TCP
connection, in order, each with what the plugin must report. `test`
builds the frames for you (Ethernet, IPv4 and TCP, both directions, the
sequence and acknowledgment numbers of a connection without loss) and
runs them in one harness, through mmt-dpi's TCP and your plugin's parent
classification, so the plugin keeps its session state from one packet to
the next:

```yaml
schema: 1
id: "chat/session-login"
summary: "A login, then the server's answer, which reports the user of the session"
session:
  through: "tcp:dport=6667"
  protocol: "CHAT"
  proto_id: 970
  attributes:
    - name: "command"
      type: "MMT_STRING_DATA"
    - name: "user"
      type: "MMT_STRING_DATA"
packets:
  - open: true
  - from: "client"
    bytes:
      - "55 53 45 52 20 61 6c 69 63 65 0d 0a"
    expect:
      attributes:
        - name: "command"
          value: "55 53 45 52"
        - name: "user"
          value: "61 6c 69 63 65"
  - from: "server"
    expect: "none"
  - from: "server"
    bytes:
      - "4f 4b 0d 0a"
    expect:
      attributes:
        - name: "user"
          value: "61 6c 69 63 65"
```

- `session.through` is the connection, `tcp` with the server's port
  (`dport`) and optionally the client's (`sport`); `protocol` and
  `proto_id` are the plugin's. For a plugin whose parent is a plugin
  above TCP, it is that parent, as for a packet test, with `offset=0`
  (`parent:offset=0`, or `parent:test=parent/basic,offset=0`): the
  connection is the one of the parent's packet test, whose `through` must
  be `tcp` with the server's port, and each packet of your plugin's must
  be classified directly above the parent, both starting at the TCP
  payload.
- `session.attributes` lists attributes every packet of the plugin's
  checks: one a packet does not list must be absent there. `session` has
  no other key (`note` is a comment), so a misspelt one is an error.
- Each step of `packets` is `open: true` (the three-way handshake),
  `idle: N` (N seconds of other traffic, for mmt-dpi's timers), or a
  segment `from` the client or the server, its TCP payload in `bytes`
  (none: a pure ACK; at most 65495 bytes, one IPv4/TCP frame), with `retransmit: true` to send it again at that
  side's previous sequence number, `lost: N` for bytes the capture
  lost before it, or `back: N` to send it `N` bytes before that side's
  next sequence number (a segment that arrives late, or one sent over
  bytes already sent; at most `N` bytes).
- A segment's `expect` is `"none"` when it must not be your protocol's
  packet, or the attributes it reports, as in a packet test (`offset`
  and `length` are optional here, and so is `type` for an attribute the
  session lists). Without `expect`, the segment is your protocol's with
  every attribute of `session.attributes` absent. The packets of `open`
  and `idle` steps must not be your protocol's.

Every packet of your protocol's must be classified directly above TCP, or
above the plugin parent `session.through` names (`<parent>`). A session test is one entry of `result.packets`, with
`session` (its packet count), and each failure names its step
(`packet`, the index in `packets`). With `--sanitize`, `test` runs the
session under the sanitizers as it is, then corrupted copies of it
(payload bytes changed, segments cut short) until they make
`--fuzz-count` packets; `--bench` measures the packet tests only. The
format is in
[`tests/corpus/README.md`](../tests/corpus/README.md#session-files);
`examples/websocket/tests/session-*.yaml` and
`examples/ocpp/tests/session-*.yaml` are session tests of the example
projects.

## Install the plugin

`install` copies `mmtp_demo.so` into `<prefix>/plugins/` and records it in
the manifest `<prefix>/plugins/.mmt-plugin/demo.json`, which `uninstall`
follows; it builds first when the plugin is stale. The prefix is `--prefix`,
else `MMT_PLUGIN_PREFIX`, else `${XDG_DATA_HOME:-~/.local/share}/mmt`.
`--system` means `/opt/mmt`; `mmt-plugin` never runs `sudo`, and a prefix it
cannot write is exit 4.

mmt-dpi 1.10.2 loads the plugins of one directory: `MMT_DPI_PLUGINS_DIR`,
else the one compiled into `libmmt_core` (`/opt/mmt/plugins` in the
package). To use a private plugin directory, point `MMT_DPI_PLUGINS_DIR` at
it and put the SDK's own plugins there too, since it replaces the default
one. `doctor` reports the plugin directory mmt-dpi scans and whether it is
the install prefix's, the load order, and id or name clashes:

<!-- doc:run sdk -->
```sh
mmt-plugin -C demo install --prefix "$PWD/plugins-prefix" --dry-run
mmt-plugin -C demo install --prefix "$PWD/plugins-prefix"
ln -sf "$MMT_BASE"/plugins/*.so "$PWD/plugins-prefix/plugins/"
MMT_DPI_PLUGINS_DIR="$PWD/plugins-prefix/plugins" mmt-plugin -C demo doctor --prefix "$PWD/plugins-prefix"
mmt-plugin -C demo uninstall --prefix "$PWD/plugins-prefix"
```

Installing the same file again changes nothing. `install` refuses (exit 7)
to replace a file that no manifest lists or that changed since it was
installed, unless you pass `--force`, and refuses a plugin whose id or name
another installed plugin has (exit 3). `uninstall` removes only the files
whose hash is still the one it recorded.

A plugin whose `plugin.yaml` names other plugins under `plugins:` (a child
of a plugin, such as `examples/ocpp` under `examples/websocket`) needs them
in the same plugin directory: without its parent, the child is never
classified, and on mmt-dpi 1.11.0 a parent that a plugin registers under
with the deferred call and that no plugin registers makes
`init_extraction()` fail, so mmt-dpi loads no protocol at all. `install`
warns (`sdk.parent-not-installed`, exit 0) about each of them, and the
ones those projects name, that is not in `<prefix>/plugins/`; the hint is
the `install` command of that project. Install the parents too, in any
order. The manifest records them (its `plugins` key), and `doctor`'s
`plugin-parents` check fails (exit 4, `sdk.parent-not-installed`,
`result.missing_parents`) for every installed plugin whose parents are
missing from its plugin directory, naming each one.

## Use the plugin in mmt-security rules

[mmt-security](https://github.com/Montimage/mmt-security) rules, which
mmt-probe's security module runs, can test the attributes of a plugin's
protocol. Two things differ from rules on the built-in protocols.

**mmt-security must be built with the plugin installed.** It does not look
protocols up at run time: its `make gen_dpi` writes `src/dpi/mmt_dpi.h`
from the protocols mmt-dpi loads while mmt-security is built, and
`compile_rule`, `libmmt_security2` and mmt-probe use that table. Install
the plugin first, into the plugin directory mmt-dpi scans (above: `doctor`
reports it; for a private one, `MMT_DPI_PLUGINS_DIR` must name it for the
build too), then rebuild mmt-security from a clean tree in its checkout
(`clean-all` removes the old header; `make install` writes
`$MMT_BASE/security`, `/opt/mmt/security` by default):

<!-- doc:skip needs an mmt-security checkout and its build dependencies -->
```sh
make clean-all && make && make install
```

With a build made without the plugin, `compile_rule` stops on a rule that
names its protocol with `Protocol OCPP_EXAMPLE has not implemented yet`,
even though mmt-probe loads the plugin and reports its attributes. The
table holds the plugin's protocol id and attribute ids, so the probe must
load the same `.so` at run time (from the plugin directory mmt-dpi scans),
and mmt-security is rebuilt, and the rules compiled again, when the
plugin's id or attributes change.

**A rule names the protocol by its registered name, the label
upper-cased:** `<LABEL>.<attribute>`, so `OCPP_EXAMPLE.action` for the
label `ocpp_example`, `DEMO.kind` for this guide's `demo`. mmt-security
compares names case-sensitively (`strcmp`); mmt-probe's reports go
through mmt-dpi's lookup, which ignores case, so `ocpp_example.action`
works there and not in a rule. The built-in protocols are lower case
(`tcp.dest_port`), the plugins' upper case. An event of the OCPP example's
rule `231.ocpp_charging_limit.xml`:

```text
<event description="OCPP SetChargingProfile CALL with a limit above the maximum"
    boolean_expression="((OCPP_EXAMPLE.message_type_id == 2) &amp;&amp; ((OCPP_EXAMPLE.action == 'SetChargingProfile') &amp;&amp; (#em_ocpp_limit_too_high(OCPP_EXAMPLE.charging_limit_x10, OCPP_EXAMPLE.charging_rate_unit) == 1)))"/>
```

Compile the rule with mmt-security's `compile_rule`, then check with
`rule_info` that its names were resolved: it lists each variable as
`proto.att (proto_id.att_id)`, here `OCPP_EXAMPLE.action (993.3)` among
them (993 is the plugin's id):

<!-- doc:skip needs an mmt-security build with the OCPP example installed -->
```sh
./compile_rule rules/231.ocpp_charging_limit.so rules/properties_all/231.ocpp_charging_limit.xml
./rule_info rules/231.ocpp_charging_limit.so
```

The OCPP example's two rules, `230.ocpp_heartbeat_flood.xml` and
`231.ocpp_charging_limit.xml`, are proposed in
[Montimage/mmt-security#25](https://github.com/Montimage/mmt-security/pull/25)
(#97); its `doc/rule.md`, "Rules on a protocol plugin", is the
mmt-security side of this section. Rules on plugins are not compiled by
mmt-security's `make sample_rules`: compile them by hand, as above.

## Draft a model from a capture

`scaffold --from-pcap` reads a pcap or pcapng capture, takes the payloads
under a parent (`ethernet:ethertype=`, `ip:proto=`, `ipv6:proto=`,
`udp:port=`, `udp:sport=`, `udp:dport=`, the same for `tcp`), and writes
one packet test per payload (`tests/<label>-pcap-<n>.yaml`, at most
`--max-packets`) and a proposed model, `plugin.proposed.yaml`: the fields
that every payload has, named `field_<offset>` (a length field is named
`length`), with a comment saying what it saw. It never edits `plugin.yaml`.

A byte whose bits vary independently (a flag that is set with several
values of the rest of the byte, or one that the two directions of a
connection set to opposite values beside bits that vary within a
direction, such as WebSocket's MASK) is proposed as bit fields, `field_<offset>_b<bit>` (bits
counted from the most significant), in a struct `bits_<offset>`. A byte
whose varying bits form one number stays one field, and so does a byte
that is constant within each direction (a per-flow identifier such as
RTP's SSRC).

With a TCP parent (`tcp:port=80`), `scaffold` follows each direction of
each connection as a stream: the payloads are the segments' bytes in
sequence order, a retransmitted segment is skipped and only the new bytes of
an overlapping one are kept, and a segment after bytes the capture lacks is
skipped (`gap`). Each payload is still what one segment carries: several
messages in one segment, or one message over several, are not split or
joined. `--skip-until HEX` skips each direction's bytes up to the end of a
byte pattern, in every session: after an HTTP upgrade (WebSocket),
`0d0a0d0a` skips the request and the answer, and a frame in the answer's
segment becomes a payload of its own. A direction that never sends the
pattern gives no payload.

<!-- doc:skip needs a capture of a WebSocket session -->
```sh
mmt-plugin -C ws scaffold --from-pcap websocket.pcap --parent tcp:port=80 --skip-until 0d0a0d0a
```

<!-- doc:run no-sdk -->
```sh
mmt-plugin init capture --id 961 --parent udp:dport=4433 --sdk-profile 1.11.0
mmt-plugin -C capture scaffold --from-pcap tests/unit/scaffold/data/demo-tcpdump.pcap --parent udp:dport=4433
```

### Draft from tshark's dissection

When tshark (Wireshark's command line) knows the protocol, `--tshark`
drafts the proposal from its dissection instead: `scaffold` runs tshark on
the frames it read (`tshark -n -r PCAP -c N -T pdml`, TCP reassembly off,
so each segment is dissected where it is), takes the protocol tshark
dissects at the start of the payloads, and maps each of its fields that
every payload has at the same offset to an attribute named after it
(`dns.flags.response` is `flags_response`): an unsigned integer in network
byte order (`MMT_U8_DATA` to `MMT_U64_DATA`), a bit field (a field with a
bitmask, in a struct `bits_<offset>` of its 1-, 2- or 4-byte unit), an
IPv4, IPv6 or MAC address, or bytes up to 64 (`MMT_BINARY_DATA`). A
comment names each other field and why it is not proposed (in some
payloads only, a length tshark computes, a signed or little-endian
integer). The packet tests, one per payload tshark dissects, expect the
values tshark decodes, and the proposal extracts them.

When tshark dissects several protocols at the start of the payloads (an
HTTP upgrade, then WebSocket), `scaffold` lists them and stops: choose one
with `--protocol`. A protocol on a port tshark does not know needs a
`--decode-as` rule, passed to tshark as `-d`: tshark runs without your
Wireshark profile (preferences, decode-as entries, disabled protocols), so
the draft is the same on every machine. Without tshark on `PATH`
the command stops with `sdk.tshark-not-found` (exit 4), and without a
dissector for the payloads with `model.no-dissector` (exit 3); nothing is
written in either case.

<!-- doc:skip needs tshark on PATH and the captures it names -->
```sh
mmt-plugin -C dns scaffold --from-pcap dns.pcap --parent udp:port=53 --tshark
mmt-plugin -C ws scaffold --from-pcap websocket.pcap --parent tcp:port=80 --tshark --protocol websocket
mmt-plugin -C demo scaffold --from-pcap capture.pcap --parent udp:port=4433 --tshark --decode-as udp.port==4433,dns
```

### Use the proposal

The packet tests expect what the proposal extracts, so they pass against it.
Rename the fields after the protocol's specification (in the model and in
the tests), and copy what you keep into `plugin.yaml`. Here the proposal is
taken as it is, in place of `init`'s sample model, and `init`'s test, which
describes another header, is removed:

<!-- doc:run no-sdk -->
```sh
cp capture/plugin.proposed.yaml capture/plugin.yaml
rm capture/tests/capture-basic.yaml
mmt-plugin -C capture validate --no-sdk --sdk-profile 1.11.0
```

<!-- doc:run sdk -->
```sh
mmt-plugin -C capture test
```

## Run the plugin over a capture

`run` shows what the plugin does on real traffic. It builds the plugin when
it is stale, then runs it over a pcap or pcapng capture through mmt-dpi's
own stack, with the SDK's plugins (`<sdk>/plugins/*.so`): nothing attaches
it, so your parent classification (the generated `classify`, or
`<label>_hook_register_parents`) must find its packets. It reports the
protocol paths mmt-dpi gave the packets, with their counts, and, for each
attribute of the plugin's protocol, how many of its packets have it:

<!-- doc:run sdk -->
```sh
mmt-plugin -C demo run tests/unit/scaffold/data/demo-tcpdump.pcap
mmt-plugin -C demo --json run tests/unit/scaffold/data/demo-tcpdump.pcap --strict > run.json
python3 -c 'import json; r = json.load(open("run.json"))["result"]; print(r["summary"]["classified"], [p["path"] for p in r["paths"]])'
```

- `--plugin FILE` loads another plugin too, such as the one your protocol
  sits on (one with the name of an SDK plugin replaces it); `--protocol
  NAME` also counts that protocol's attributes:
  `mmt-plugin -C examples/ocpp run ocpp.pcap --plugin
  examples/websocket/build/mmtp_websocket_example.so --protocol
  websocket_example`.
- `--max-packets N` stops after the first N frames; `--timeout SECONDS`
  stops a run that takes longer (a crash, exit 6).
- The capture is read one frame at a time and the counts are bounded (at
  most 1024 paths, the packets of the others in `result.paths_other`), so a
  capture of several gigabytes runs in the same memory as a small one.
  Frames keep their time stamps, so mmt-dpi expires sessions as it would
  on the wire.
- mmt-dpi 1.10.2 reads Ethernet and Linux cooked captures (`tcpdump -i
  any`); a capture whose first frame has another link type is
  `model.unsupported-linktype` (exit 3). It reads one link type per run,
  the first frame's: frames of another one are counted in
  `summary.skipped` (`test.other-linktype`).
- No packet of the plugin's protocol is the warning `test.no-match`; a
  plugin that does not load is `test.load-failed`, and a crash or a
  `--timeout` is `test.crash` (exit 6): a crash names its frame, and the
  counts of a run that stopped are only the frames before; a capture broken after its header is
  `model.bad-pcap` (exit 3), reported with the counts of the frames before.
  `--strict` fails on a warning.

The runner is generated into `<build-dir>/run/` and loads the plugins from
a directory of its own (`MMT_DPI_PLUGINS_DIR`), never the host's.

## Check the plugin against tshark

Packet tests check the values you wrote down; a capture shows whether the
plugin agrees with another dissector on real traffic. Before you accept a
plugin, run it over a capture of its protocol and compare what it
classifies and extracts with tshark, the reference tool: every difference
is a drift, to fix or to accept with a reason. The agent skill's
`pcap_eval.py` does it (it needs a C compiler, the libpcap headers,
`libpcap-dev`, and tshark):

<!-- doc:run no-sdk -->
```sh
python3 skills/mmt-plugin-generator/scripts/pcap_eval.py --help
```

<!-- doc:skip needs tshark, libpcap-dev and a capture of the protocol -->
```sh
python3 skills/mmt-plugin-generator/scripts/pcap_eval.py --sdk <prefix> \
    --plugin demo/build/mmtp_demo.so --label demo --parent udp:dport=4433 \
    --capture demo.pcap --out demo-eval --field length=<tshark field>
```

It runs the capture through mmt-dpi without and with the plugin, then
compares with tshark:

- `missed`: frames tshark's filter for the parent selects (by default the
  frames with a payload on the parent's port, EtherType or IP protocol)
  that the plugin does not classify;
- `foreign`: frames the plugin classifies outside that traffic;
- each `--field <attribute>=<tshark field>`: the frames where the
  attribute's value differs from tshark's field (`--decode-as` gives
  tshark a dissector for an unusual port).

`demo-eval/report.md` lists each drift and `demo-eval/drift.jsonl` each of
its frames. Judge each one from the protocol's spec: when the plugin is
wrong, it is a defect: write the frame's bytes as a packet test with the
spec's values and fix the model. When tshark is wrong, or describes the
field otherwise (another unit, a masked value), accept it with
`--accept <key>=<reason>` (`<key>` an attribute, `missed` or `foreign`):
it stays in the report, with the reason. The script exits 1 (FAIL) on any
problem, a drift not accepted among them, and 0 when there is none.

tshark is the only reference tool supported. Without it the evaluation
still runs, but the drift is not checked: the report says so, and
`--field` is an error. The
[skill's evaluation guide](../skills/mmt-plugin-generator/references/evaluation.md#drift-against-tshark)
has the details.

## Start from a PDL v1 model

`import` converts a model of the Java tool to `plugin.yaml`. The
[migration guide](migration.md) covers it, and what changed from the Java
tool.

## Shell completion

`completion` prints a completion script for bash, zsh or fish, generated
from the command's parser; loading it never runs `mmt-plugin`:

<!-- doc:run no-sdk -->
```sh
mkdir -p ~/.local/share/bash-completion/completions
mmt-plugin completion bash > ~/.local/share/bash-completion/completions/mmt-plugin
```

For zsh, write `_mmt-plugin` into a directory of your `fpath` (before
`compinit`); for fish, write `~/.config/fish/completions/mmt-plugin.fish`.
`mmt-plugin completion --help` shows the three lines.

## Scripts, CI and agents: `--json`

Every command takes the global options `-C DIR` (the project), `--json`,
`--no-color`, `-q` and `-v`/`-vv`, before or after the command name. No
command ever prompts: a choice it cannot make is an error whose hint names
the option (`--force`, `--id`, ...). The result goes to stdout and
everything else (diagnostics, warnings, logs) to stderr.

With `--json`, stdout is exactly one JSON document, the *envelope*:
`schema_version` (1), `tool`, `command`, `ok`, `exit_code`, `error` (`null`,
or its `class`, `code`, `message` and `hint`), `diagnostics` (each with
`severity`, `code`, `message`, `hint` and a `location`: file, line, column),
`context` (the project and the SDK, and where each setting came from) and
`result`, which depends on the command. Decide from `exit_code` and the
codes, never from the messages:

<!-- doc:run no-sdk -->
```sh
mmt-plugin -C demo --json validate --no-sdk > validate.json
python3 -c 'import json; d = json.load(open("validate.json")); print(d["exit_code"], d["result"]["protocol"])'
```

| Exit | Class | Meaning |
|---|---|---|
| 0 | | success (warnings allowed, unless `--strict`) |
| 1 | `internal` | a bug, or an I/O error with no better class |
| 2 | `usage` | bad arguments or option combination |
| 3 | `model` | the model or the data is wrong |
| 4 | `sdk` | SDK, toolchain or install prefix problem |
| 5 | `build` | the compiler or the linker failed |
| 6 | `test` | a packet test failed, or a crash |
| 7 | `state` | files on disk are not what the command needs |
| 130 | `interrupted` | interrupted (SIGINT) |

`--strict` makes warnings fail with their class's code. Each command's
`--help` lists the codes it can return. The envelope and each command's
`result` have JSON Schemas, shipped in the package
(`mmt_plugin/schemas/cli/v1/`); the design is in
[`docs/design/cli.md`](design/cli.md#6-the---json-envelope-shared-by-every-command).
To write plugins with an AI agent, or to update an existing project, see
the [mmt-plugin-generator skill](../skills/mmt-plugin-generator/SKILL.md).
To run that skill without a coding assistant, see the next section.

## Run the skill headless: mmt-plugin-agent

`mmt-plugin-agent` runs the mmt-plugin-generator skill with a LangGraph
agent and any chat model LangChain supports, from the command line or
from Python. It is the `agent` extra, which needs Python 3.11 or newer;
`mmt-plugin` alone still installs only jinja2. From a checkout:

<!-- doc:skip needs the agent extra, an mmt-dpi SDK and a model key -->
```sh
uv sync --extra agent
uv run mmt-plugin-agent doctor --sdk "$MMT_BASE"
uv run mmt-plugin-agent new --spec skills/mmt-plugin-generator/evals/cases/spec-telem/spec.md \
    --sdk "$MMT_BASE" --model anthropic:claude-sonnet-5-5 --unattended --allow-synthetic --json
```

- Models: `anthropic:<model>` (`ANTHROPIC_API_KEY`), `openai:<model>` with
  `OPENAI_BASE_URL` for vLLM or another OpenAI-compatible server, and
  `ollama:<model>` (its context length, `num_ctx`, is 65536 tokens unless
  `MMT_PLUGIN_AGENT_NUM_CTX` says otherwise); `--model` or
  `MMT_PLUGIN_AGENT_MODEL`.
- Modes: `--unattended` (the default) writes each question the skill asks
  to `<work>/questions.md` with the default it takes, never waits for
  input and never uses `--force`; `--interactive` asks on the terminal.
  Without a capture and without `--allow-synthetic`, the evaluation is
  not done, and the result says so. With either, a green run that did
  not evaluate the plugin exits 6 (`agent.evaluation-skipped`).
- Exit codes are `mmt-plugin`'s classes: 0 done (or green with the
  evaluation not done and no leave for it), 2 usage, 3 input, 4 environment (no extra, no
  skills, a failed `doctor` check), 6 not green or failed.
- The agent's shell has no isolation: it can do what you can. Run it in the
  agent container (`make agent-image`), where its user is not root and the
  skills are read-only; a mounted Docker socket gives it root on the host.

[`docs/agent-api.md`](agent-api.md) has the command line, the Python API
(`PluginAgent`, `build_graph` as a LangGraph subgraph), the model evals
and the sandbox in full.

## Settings and where they come from

A command-line option wins over an environment variable, which wins over
`plugin.yaml`, which wins over the default. Nothing machine-specific goes in
`plugin.yaml`, which is committed.

| Setting | Option | Environment | `plugin.yaml` | Default |
|---|---|---|---|---|
| Project | `-C` | | | `.` |
| SDK prefix | `--sdk` | `MMT_BASE` | | `mmt-dpi.pc`, then `/opt/mmt` |
| SDK profile | `--sdk-profile` | `MMT_PLUGIN_SDK_PROFILE` | `sdk.profile` | the SDK's version, else the newest bundled profile (a warning) |
| Compiler | `--cc` | `CC` | | `gcc` |
| Install prefix | `--prefix`, `--system` | `MMT_PLUGIN_PREFIX` | | `${XDG_DATA_HOME:-~/.local/share}/mmt` |
| Color | `--no-color` | `NO_COLOR`, `FORCE_COLOR` | | on a terminal |

[`docs/design/cli.md`](design/cli.md#9-config-strategy-precedence-cli--env--pluginyaml--defaults)
has the details.

## The example projects

[`examples/`](../examples/README.md) holds 28 complete projects, each with
its hooks and packet tests: the models of the Java tool's 16 examples ported
to `plugin.yaml`, and twelve plugins written with `init`: Modbus/TCP;
PostgreSQL, whose hooks classify wire content on any TCP port, reassemble
the stream and export only a simple query's leading keyword; WebSocket (RFC
6455) and OCPP 1.6-J, whose hooks follow the TCP session
([the use case](use-cases/websocket-ocpp.md) runs them over public OCPP
captures and compares them with tshark); an MQTT extension of mmt-dpi's
own `mqtt`; an S7comm extension of mmt-dpi's own `s7comm`; and six
examples for SMTP, TFTP, SNMP, LDAP, DCE/RPC and DNS answers. Their
generated files are committed:

<!-- doc:run no-sdk -->
```sh
mmt-plugin -C examples/dns generate --check
```

<!-- doc:run sdk -->
```sh
mmt-plugin -C examples/dns test --sanitize
```
