# mmt-plugin CLI design

Status: approved by Luong on 2026-11-13, with decisions D1–D14 (section 12). D11 was provisional until #21 checked which plugin directories mmt-dpi 1.10.2 scans; it is kept, with the reason in section 12. Plan: [`workflow-redesign.md`](workflow-redesign.md) (tasks T1.1–T4.1, issues #10–#26 and #43).
Inputs: the plan, the Python skeleton, and four answers from the maintainer: no config file beyond `plugin.yaml`; shell completions under #22; Linux only; no interactive prompts.
Section 12 lists every point where this design goes beyond or against the plan, each as a decision with the recommendation that was approved. Section 13 says where each part is implemented.

## 1. Tool name and entry points

- Distribution: `mmt-plugin` (PyPI/uv name, unchanged). Binary: `mmt-plugin`. Module: `python -m mmt_plugin`. Entry: `mmt_plugin.cli:main(argv) -> int` (unchanged signature).
- Parser: **argparse** (stdlib, already in place). Decision D1.
- Platform: Linux (amd64, arm64). `--help` says so; macOS best-effort, no CI.
- `mmt-plugin-agent` (#161, [`docs/agent-api.md`](../agent-api.md)) ships in the same distribution, behind the `agent` extra (Python 3.11+). Its `--json` envelope follows sections 5 and 6 (`tool.name` `mmt-plugin-agent`, codes `agent.*`, its own schemas in `mmt_plugin_agent/schemas/v1/`); its event stream is API-only (`PluginAgent.stream()`): the CLI prints no NDJSON.

## 2. Command tree

```
mmt-plugin [global options] <command> [command options] [args]

  init        Create a plugin project that builds and tests green        T2.7  #23
  import      Convert a PDL v1 model to plugin.yaml                      T3.2  #25
  validate    Check a model: schema, semantics, SDK, ids, load order     T2.1  #17
  generate    Write the generated C sources and plugin.lock              T1.5  #14 (incl. --check)
  build       Compile build/mmtp_<label>.so                              T2.3  #19
  test        Run the packet tests (tests/*.yaml) against the plugin     T2.4  #20
  run         Run the plugin over a capture and count what it reports           #103
  install     Copy the plugin into a prefix and record a manifest        T2.5  #21
  uninstall   Remove an installed plugin by following its manifest       T2.5  #21
  doctor      Report toolchain, SDK, plugin directory, load order, clashes T2.5 #21
  scaffold    Draft packet tests and a field skeleton (--from-pcap)      T4.1  #26  (added in T4.1)
  completion  Print a shell completion script: bash, zsh or fish         T2.6  #22
```

The workflow is the plan's: `init` (or `import`) → `validate` → `generate` → `build` → `test` → `install`. `completion` (approved with the maintainer's answers, D9) and `run` (#103, found by the use case of #39) are outside the plan's list. A command that does not exist yet is not registered (no placeholder that exits 1): `--help` lists only what works.

## 3. Global options

Accepted before or after the command (`mmt-plugin --json validate` = `mmt-plugin validate --json`).

| Option | Type | Default | Help |
|---|---|---|---|
| `-h`, `--help` | flag | — | Show help for this level and exit 0. Help is always plain text. |
| `--version` | flag | — | Print `mmt-plugin <version>` and exit 0 (with `--json`: an envelope with `result.version`, `result.python`, `result.sdk_profiles`). Only when the rest of the command line parses: any usage error wins (`--bogus --version`, `--version init` without its `LABEL`: exit 2). |
| `-C`, `--project DIR` | path | `.` | The plugin project directory (holds `plugin.yaml`). All relative paths in output are relative to it. |
| `--json` | flag | off | Print exactly one JSON envelope (section 6) on stdout; nothing else on stdout. |
| `--no-color` | flag | off | No escape codes at all (same as `NO_COLOR=1`). |
| `-q`, `--quiet` | flag | off | Human mode: print nothing on stdout, only errors on stderr; the exit code is the result. Ignored with `--json`. |
| `-v`, `--verbose` | count | 0 | `-v`: each stage and every external command line (gcc, harness) on stderr. `-vv`: debug, plus tracebacks on internal errors. |

All parsers use `allow_abbrev=False` (an abbreviation would break when an option is added later). `--` ends options. No option is ever prompted for.

The command line parses the same on every supported Python (3.10 to 3.14), whose argparse versions differ; the CLI decides these cases itself before argparse runs (#46):

- `--` ends the options of a command, so it comes after the command name: a `--` before it (`mmt-plugin -- validate`) is `usage.unknown-command`. Python 3.13+ argparse would skip it and run the command.
- A flag takes no value: `--json=1` and `--json=` are `usage.invalid-value`, as is a cluster of short flags with a letter that is not a flag (`-vx`: `argument -v/--verbose: ignored explicit argument 'x'`, where Python 3.12+ argparse would report an unknown option `-x`). Clusters of flags (`-vv`, `-qv`) and a short option's value in the cluster (`-vCDIR`, `-vC DIR`) parse as usual.
- `-h`/`--help` prints the help as soon as argparse reaches it, left to right, so a usage error before it wins (`-vx --help` is exit 2) and nothing after it does: an unknown option (`--help --bogus`), a cluster with a letter that is not a flag (`--help -vx`, `validate --help -vx`) and a `--` (`--help --`) all print the help, exit 0 (#92). A help flag in a cluster counts (`-vh`); one given a value does not (`--help=1` and `-hx` are `usage.invalid-value`).
- One difference is left to argparse: in a cluster, `-vC=DIR` gives the project `=DIR` on Python 3.10 and `DIR` on 3.12+. Write `-vCDIR`, `-C DIR` or `--project=DIR`.

**Shared option groups** (only on the commands that use them; never accepted and ignored):

- *SDK*: `--sdk PREFIX` (an mmt-dpi prefix: `dpi/include`, `dpi/lib`, `plugins/`), `--sdk-profile VERSION` (e.g. `1.10.2`).
- *Write safety*: `--dry-run` (report every action, write nothing, exit as if it ran), `--force` (overwrite a file the tool would otherwise refuse to; see section 8).
- *Strictness*: `--strict` (warnings count as errors and fail with their class's exit code).
- *Chaining*: `--no-deps` (do not run a stale upstream stage; fail with exit 7 instead). See D5.

## 4. Arguments and options per command

`MODEL` everywhere: a `plugin.yaml` path, a PDL v1 file (for example `tests/corpus/models/tpkt/model.pdl`), or `-` for stdin. Default: `<project>/plugin.yaml`. The format is detected (`.yaml`/`.yml` → YAML, else PDL); `--model-format {auto,yaml,pdl}` overrides it (needed for `-`).
`SELECTOR` everywhere: `<proto>[:<key>=<value>[,<key>=<value>...]]`, for example `udp:port=4433`, `tcp:port=102`, `ethernet:ethertype=0x8624`.

### `init LABEL`
| Arg/option | Type | Req | Default | Help |
|---|---|---|---|---|
| `LABEL` | `[a-z][a-z0-9_]*` | yes | — | Protocol label; names `mmtp_<label>.so`, `src/<label>_impl.c`. |
| `--dir DIR` | path | no | `./<LABEL>` | Where to create the project (`.` allowed when empty or already this project). |
| `--id N` | int | no | lowest id in 950–999 free in the detected SDK; 950 with a warning if no SDK is found | Protocol id. |
| `--name NAME` | str | no | `LABEL` upper-cased | Registered protocol name; only `LABEL` upper-cased (section 13, #65). |
| `--parent SELECTOR` | selector | no | none (warning `model.no-parent`: the plugin is never handed packets) | Parent protocol. |
| `--sdk-profile VERSION` | str | no | newest bundled profile | Pinned into `plugin.yaml` (`sdk.profile`). |
| `--sdk PREFIX` | path | no | detected | The SDK whose free ids `--id` defaults to (added by #23). |
| `--dry-run`, `--force` | flags | no | off | Section 8. |

Creates `plugin.yaml`, `src/<label>_impl.c`, `tests/<label>-basic.yaml`, `.gitignore` (`build/`). Generated sources are not created by `init`: `build`/`test` generate them (D5). `plugin.yaml` pins `sdk.profile` and declares `--parent` under `parents` (section 13, #23 and #65).

### `import PDL`
| Arg/option | Type | Req | Default | Help |
|---|---|---|---|---|
| `PDL` | path or `-` | yes | — | PDL v1 model file. |
| `-o`, `--output FILE` | path or `-` | no | `<project>/plugin.yaml` | `-` writes the YAML to stdout (usage error with `--json`). |
| `--dry-run`, `--force`, `--strict` | flags | no | off | Warnings flag constructs that relied on Java bugs (`model.legacy-*`). |

### `validate [MODEL]`
| Option | Type | Default | Help |
|---|---|---|---|
| `--model-format` | enum | `auto` | See above. |
| `--sdk`, `--sdk-profile` | | detected | SDK used for the id/name, parent and load-order checks. |
| `--no-sdk` | flag | off | Skip the checks that need an installed SDK (reported as `skip`). Without it, a missing SDK is exit 4 (D12). |
| `--strict` | flag | off | Warnings fail. |

Checks (each reported pass/warn/fail/skip, with a stable `id`): `schema`, `semantics`, `sdk-profile`, `id-free`, `name-free` (case-insensitive; SDK headers plus installed plugins), `parents-exist` (SDK, installed plugins, or a project `plugins:` names, #146), `load-order` (`mmtp_<label>.so` after `libmmt_tcpip.so` and after every plugin `plugins:` names, in the C and the current `LC_COLLATE`), `id-range` (950–999, warning).

### `generate [MODEL]`
| Option | Type | Default | Help |
|---|---|---|---|
| `-o`, `--output DIR` | path | `<project>/generated/` | Output directory for the generated `.h`/`.c` (D6). |
| `--model-format` | enum | `auto` | |
| `--sdk-profile VERSION` | str | CLI > env > `plugin.yaml` > detected SDK > newest (warning) | Generation needs a profile, not an installed SDK. |
| `--sdk PREFIX` | path | detected | Only used to pick the profile. |
| `--check` | flag | off | Write nothing; exit 7 if any generated file or `plugin.lock` would change, 0 if up to date. |
| `--dry-run`, `--force`, `--strict` | flags | off | `--force` overwrites a generated file that was hand-edited. |

Writes `plugin.lock` at the project root; for a `MODEL` outside a project (no `plugin.yaml` in `--project`), or an output directory outside the project, by its path and by its real path (#56), into the output directory. Never writes under `src/`.

### `build [MODEL]`
| Option | Type | Default | Help |
|---|---|---|---|
| `MODEL` | path | `<project>/plugin.yaml` | As for `generate`; not `-` (#19). |
| `--model-format` | enum | `auto` | |
| `--sdk`, `--sdk-profile` | | detected | |
| `--cc CC` | str | `CC` env, else `gcc` | Compiler (gcc or clang). |
| `--build-dir DIR` | path | `<project>/build/` | Output: `<build-dir>/mmtp_<label>.so`. |
| `--rebuild` | flag | off | Compile even when the inputs are unchanged. |
| `--no-deps`, `--dry-run`, `--strict` | flags | off | `--dry-run` prints the compiler command lines and writes nothing. |

Flags: hardened (`-O2 -fPIC -shared -fstack-protector-strong -D_FORTIFY_SOURCE=2 -Wl,-z,relro,-z,now`) with `-Wall -Wextra -Werror`; the exact list is fixed in #19 (section 13) and reported in `result.cflags` and `result.ldflags`.

### `test [PACKETS...]`
| Arg/option | Type | Default | Help |
|---|---|---|---|
| `PACKETS` | paths/globs | `<project>/tests/*.yaml` | Packet tests (corpus schema 1): files, directories (their `*.yaml`) or globs. |
| `--model MODEL` | path | `<project>/plugin.yaml` | The model, as `build`'s `MODEL` (an option: the positionals are `PACKETS`; #20). |
| `--model-format`, `--build-dir` | | | As for `build`. |
| `--sanitize` | flag | off | Rebuild with ASan/UBSan and also run truncated and random packets; any crash fails. |
| `--seed N` | int | `0` | Seed for random packets: the same seed gives the same packets. |
| `--fuzz-count N` | int | `1000` | Random/truncated packets per test with `--sanitize`. |
| `--bench` | flag | off | Packets per second vs an empty-plugin baseline. Advisory: never changes the exit code. |
| `--fail-fast` | flag | off | Stop at the first failing packet. |
| `--sdk`, `--sdk-profile`, `--cc`, `--no-deps`, `--strict` | | | |

The harness (#20) is generated into `<build-dir>/test/` and compiled against the SDK. It loads the plugin with `init_extraction()` from a temporary plugin directory that holds only the SDK's `libmmt_tcpip.so` and the plugin (its own `MMT_DPI_PLUGINS_DIR`), attaches the protocol to Ethernet itself (EtherType 0x88b5), so packets are tested without the user code's parent registration, and checks the classification, the next protocol and each attribute value of every packet; it restarts after a crash, so every packet is reported. A packet test with `through` (a selector with `init --parent`'s syntax, #74: `ethernet:ethertype=N`, `ip:proto=N`, `ipv6:proto=N`, `udp` or `tcp` with `dport`/`port` and `sport`) runs a second time, as a whole Ethernet frame whose lower layers `mmt_plugin.testing.frames` builds from it (IPv4 below UDP and TCP, a lone PSH/ACK segment, an ephemeral port where none is given, a source address of its own per frame), through mmt-dpi's stack: the plugin's own parent classification (the generated `classify` or `<label>_hook_register_parents`) must find it (the harness's 0x88b5 attachment skips these frames, so `ethernet:ethertype=0x88b5` tests the plugin's own too), directly above the selector's protocol and at the offset those layers end at (`<parent>`), with the same attribute values. That run is its own `result.packets` entry, with `through`; it does not check `next`, since mmt-dpi 1.10.2's TCP and UDP stop the packet at a layer a plugin classified above them (`tcp_post_classification_function`, `udp_post_classification_function`), so that layer's `classify_next` never runs there. `--sanitize` runs a `through` test's packet and random packets again behind its lower layers. `--sanitize` builds `<build-dir>/sanitize/mmtp_<label>.so`; a crash names its test, its index for the seed, and its bytes.

### `run PCAP` (#103)
| Arg/option | Type | Default | Help |
|---|---|---|---|
| `PCAP` | path | | A pcap or pcapng capture; not `-`. |
| `--model MODEL` | path | `<project>/plugin.yaml` | As for `test`. |
| `--model-format`, `--build-dir` | | | As for `build`. |
| `--plugin FILE` | path, repeatable | | Another plugin to load (e.g. the one the protocol sits on); one named as an SDK plugin replaces it. |
| `--protocol NAME` | str, repeatable | | Also count this protocol's attributes. |
| `--max-packets N` | int | all | Stop after the first N frames. |
| `--timeout SECONDS` | number | `0` (none) | Stop the runner after this long: `test.crash`. |
| `--sdk`, `--sdk-profile`, `--cc`, `--no-deps`, `--dry-run`, `--strict` | | | `--dry-run` reads the model and the capture's header and checks whether the plugin is up to date; it compiles and runs nothing. |

Stages `build` (as `test`), `runner` and `capture`. The runner (`mmt_plugin.capture`) is generated into `<build-dir>/run/` and compiled against the SDK (`build.runner-failed`, exit 5). It loads, from a plugin directory of its own (`MMT_DPI_PLUGINS_DIR`), every `*.so` of the SDK's `plugins/`, the plugin and each `--plugin`, opens a handler for the first frame's link type (Ethernet, or Linux cooked capture as mmt-dpi's SLL stack, 624; any other is `model.unsupported-linktype`, exit 3, before anything is built), and processes the frames through mmt-dpi's stack: nothing attaches the plugin, its own parent classification runs. The capture is read one record at a time (`mmt_plugin.pcap.reader`, with each frame's time stamp) and streamed to the runner's stdin, which keeps one frame buffer and bounded counts (at most 1024 paths), so memory does not grow with the capture. It reports the protocol paths with packet counts and, per attribute of the plugin's protocol (and each `--protocol`), the packets in which mmt-dpi extracted it. Frames of another link type are skipped (`test.other-linktype`); no packet of the protocol is `test.no-match`; a `--protocol` no plugin registers is `test.unknown-protocol` (warnings). A plugin that does not load is `test.load-failed`; a crash (naming its frame) or a `--timeout` is `test.crash` (exit 6), and the counts are then those of the frames before; a capture broken after its header is `model.bad-pcap` (exit 3), with the counts of the frames before.

### `install` / `uninstall [LABEL]`
| Option | Type | Default | Help |
|---|---|---|---|
| `--prefix DIR` | path | `MMT_PLUGIN_PREFIX`, else `${XDG_DATA_HOME:-~/.local/share}/mmt` (D11) | Install prefix; the plugin goes to `<prefix>/plugins/`. |
| `--system` | flag | off | Prefix `/opt/mmt`. Never uses sudo; not writable → exit 4. Exclusive with `--prefix`. |
| `--sdk` | path | detected | (`install`) for the load-order and clash checks. |
| `--no-deps`, `--dry-run`, `--force` | flags | off | |
| `LABEL` | str | the project's label | (`uninstall`) which plugin to remove. |

Both read/write the manifest `<prefix>/plugins/.mmt-plugin/<label>.json` (files, sha256, tool version). `uninstall` removes only files listed there whose hash still matches; a modified file is kept and is exit 7 unless `--force`. Uninstalling something not installed: exit 0, `result.removed: []`, warning `state.not-installed`.

### `doctor`
Options: `--sdk`, `--prefix`/`--system`, `--cc`. Runs inside or outside a project. Checks: Python, compiler and version, SDK prefix/version/profile (and where each came from), plugin directories, load order of the installed plugins, id/name clashes among them (and with this project's model when run in one), and the plugin parents each installed plugin needs that are missing from its directory (#170). Exit 0 when nothing fails (warnings allowed), 4 otherwise.

### `scaffold --from-pcap PCAP --parent SELECTOR` (T4.1)
Options: `--max-packets N` (default 20), `--skip-until HEX` (a `tcp` parent only, #102), `--tshark`, `--protocol NAME` and `--decode-as RULE` (repeatable; both with `--tshark` only, #125), `--tests-dir DIR` (default `<project>/tests/`), `--dry-run`, `--force`; `--model MODEL` and `--model-format` (#26: the label and the id, default `<project>/plugin.yaml`). Writes packet tests and `plugin.proposed.yaml`; never edits `plugin.yaml`. A malformed pcap is exit 3; with `--tshark`, no tshark on `PATH` is exit 4 (`sdk.tshark-not-found`) and no dissector for the payloads exit 3 (`model.no-dissector`).

### `completion {bash,zsh,fish}`
Prints the script on stdout, generated from the argparse tree (so it cannot drift from the parser). Install: `mmt-plugin completion bash > ~/.local/share/bash-completion/completions/mmt-plugin`.

## 5. Exit codes (D2)

Aligned with the cli-builder skill's canonical table (0, 1, 2, 3, 130) and the plan's classes (usage, model, SDK, build, test), plus one class for on-disk state.

| Code | Class (`error.class`) | Meaning | Examples (`error.code`) |
|---|---|---|---|
| 0 | — | Success (warnings allowed unless `--strict`) | |
| 1 | `internal` | Unexpected failure: a bug, an I/O error with no better class | `internal.unexpected`, `internal.io` |
| 2 | `usage` | Bad arguments or option combination | `usage.unknown-option`, `usage.conflicting-options` |
| 3 | `model` | The input model or data is wrong (= skill "input error") | `model.syntax`, `model.schema`, `model.duplicate-name`, `model.id-taken`, `model.bad-pcap` |
| 4 | `sdk` | SDK, toolchain or prefix problem | `sdk.not-found`, `sdk.invalid-prefix`, `sdk.profile-not-found`, `sdk.cc-not-found`, `sdk.prefix-not-writable` |
| 5 | `build` | The compiler or linker failed | `build.compile-failed`, `build.missing-hook` |
| 6 | `test` | A packet test failed, or a sanitizer/crash | `test.packet-failed`, `test.crash` |
| 7 | `state` | Files on disk are not what the command needs | `state.stale` (`generate --check`, `--no-deps`), `state.exists`, `state.modified` |
| 130 | `interrupted` | SIGINT; temp files removed, child processes killed | `interrupted` |

Rules:
- A command runs its stages in order and stops at the first failing stage; the exit code is that stage's class. A taken id or name is `model` (3): the fix is in the model.
- Warnings never change the exit code, except with `--strict`.
- A closed stdout (`| head`) ends the run quietly (no traceback).
- `--help` lists the codes; each command's help lists only the codes it can return.

Per command (besides 0, 1, 2, 130 everywhere):

| | 3 | 4 | 5 | 6 | 7 |
|---|---|---|---|---|---|
| init | ✓ | ✓ | | | ✓ |
| import | ✓ | | | | ✓ |
| validate | ✓ | ✓ | | | |
| generate | ✓ | ✓ | | | ✓ |
| build | ✓ | ✓ | ✓ | | ✓ |
| test | ✓ | ✓ | ✓ | ✓ | ✓ |
| install | ✓ | ✓ | ✓ | | ✓ |
| uninstall | | ✓ | | | ✓ |
| doctor | | ✓ | | | |
| scaffold | ✓ | | | | ✓ |
| completion | | | | | |

## 6. The `--json` envelope (shared by every command)

One JSON document on stdout, UTF-8, keys in schema order, ending in one newline. Paths relative to the project when inside it (POSIX separators), absolute otherwise. No timestamps or durations outside `result.stats` (so two runs on the same inputs give the same bytes, timings aside). The one exception is `test --bench`, whose `result.bench` is a measurement (#20).

```json
{
  "schema_version": 1,
  "tool": {"name": "mmt-plugin", "version": "0.3.0"},
  "command": "validate",
  "ok": false,
  "exit_code": 3,
  "error": {
    "class": "model",
    "code": "model.duplicate-name",
    "message": "1 error in plugin.yaml",
    "hint": "fix the errors in diagnostics, then re-run validate"
  },
  "diagnostics": [
    {
      "severity": "error",
      "code": "model.duplicate-name",
      "message": "attribute name \"LEN\" is already used by \"len\" (names are case-insensitive)",
      "hint": "rename one of the two attributes",
      "location": {"file": "plugin.yaml", "line": 14, "column": 9, "end_line": 14, "end_column": 12},
      "related": [{"message": "first defined here", "location": {"file": "plugin.yaml", "line": 9, "column": 9}}]
    }
  ],
  "context": {
    "project": ".",
    "sdk": {"prefix": "/home/u/mmt/opt/mmt", "version": "1.10.2", "profile": "1.10.2", "source": "MMT_BASE", "profile_source": "sdk"}
  },
  "result": {"...": "command-specific, below"}
}
```

- `schema_version` (int): bumped only on a breaking change (a key removed, renamed or changing meaning). New keys are additive and do not bump it. Consumers must ignore unknown keys.
- `ok` = (`exit_code` == 0). `error` is `null` when `ok`. `diagnostics` is always an array (sorted by file, line, column, code).
- `severity`: `error` | `warning` | `note`. `location` is `null` for diagnostics with no file. `line`/`column` are 1-based; columns count Unicode code points. Compiler diagnostics are mapped into the same shape (`code: "build.cc"`, the compiler's file:line:col relative to the project).
- Codes (`error.code`, `diagnostics[].code`) are stable dotted slugs whose prefix is the class (D8). The list is documented and tested; a code is never reused for another meaning.
- `context`: the resolved settings and where each came from (`source`: `--sdk`, `MMT_BASE`, `pkg-config`, `/opt/mmt`, `plugin.yaml`, `default`). `sdk` is `null` for commands that do not use it. In `sdk` (#13), `source` is where the prefix came from (`null` with no SDK), `version` is the SDK's `VERSION` macro (`null` when unknown), and `profile_source` is where the profile came from: `--sdk-profile`, `MMT_PLUGIN_SDK_PROFILE`, `plugin.yaml`, `sdk` (the detected version) or `default` (no SDK).
- `result` is `null` on usage errors. With `--json`, a usage error is still an envelope (the CLI checks for a `--json` token before `--` before parsing; `--json=<anything>` counts, so its own usage error is an envelope too). `--help --json` prints plain help.
- JSON Schemas: one for the envelope and one per command's `result`, shipped in the package (`mmt_plugin/schemas/cli/v1/*.json`) and in each release; contract tests validate every command's output against them (#22).

`result` per command (main keys; lists sorted by path or id):

| Command | `result` |
|---|---|
| init | `project`, `files: [{path, action}]` (`created`/`unchanged`/`would-create`) (#23 adds `protocol`, `parent`, `profile`, `model`, `next`, `dry_run`, `files[].sha256`, and `updated`/`would-update` with `--force`) |
| import | `input`, `output`, `model_hash`, `files: [{path, action}]` (#25 adds `protocol`, `offsets`, `dry_run`, `files[].sha256`) |
| validate | `model`, `format` (`yaml`/`pdl`), `protocol: {label, name, id}`, `checks: [{id, status, detail}]` |
| generate | `profile`, `files: [{path, action, sha256}]` (`created`/`updated`/`unchanged`/`removed`/`would-*`), `lock`, `check`, `dry_run` |
| build | `stages: [{name, status}]`, `artifact: {path, sha256}`, `cc: {path, version}`, `cflags`, `up_to_date` (#19 adds `model`, `profile`, `build_dir`, `ldflags`, `commands`, `dry_run`) |
| test | `stages`, `summary: {total, passed, failed, skipped}`, `packets: [{id, file, status, failures: [{attribute, expected, actual}]}]`, `sanitize: {seed, count, crashes}` or `null`, `bench: {pps, baseline_pps, ratio, samples}` or `null`, `stats: {elapsed_ms}` (#20 adds `model`, `profile`, `build_dir`, `packets[].attributes`; `crashes` is a list of `{test, index, length, reason, bytes}`; #74 adds `through` to the entry of a run through the parent and to its crashes) |
| run | `model`, `profile`, `build_dir`, `capture: {path, format, linktype}`, `dry_run`, `stages`, `plugins`, `summary: {frames, processed, skipped, classified}`, `protocols: [{name, id, packets, attributes: [{id, name, type, packets}]}]`, `paths: [{path, ids, packets}]`, `paths_other`, `stats: {elapsed_ms, frames_per_second}` (#103) |
| install | `prefix`, `manifest`, `files: [{path, action, sha256}]` (#21 adds `model`, `label`, `protocol`, `build`, `dry_run`) |
| uninstall | `prefix`, `removed`, `kept`, `missing` (#21 adds `label`, `manifest`, `dry_run`) |
| doctor | `checks: [{id, status, detail}]`, `toolchain`, `plugin_dirs`, `load_order`, `clashes`, `missing_parents` (#170) |
| scaffold | `pcap`, `parent`, `files: [{path, action}]`, `skeleton` (#26 adds `format`, `model`, `protocol`, `packets`, `proposed`, `tests_dir`, `dry_run`, `files[].sha256`) |
| completion | `shell`, `script` |

Not used: NDJSON/streaming events. One document at the end is enough for the loop the agent skill (T4.2) runs (validate → generate → build → test); long commands show progress only on a TTY stderr.

## 7. I/O behaviour

- **stdout**: the command's result only: the human summary (styled or plain, section 10) or the JSON envelope. Nothing else, ever, so `--json` output always parses.
- **stderr**: everything for humans that is not the result: diagnostics in compiler style, warnings, `-v` logs, progress. With `--json`, stderr carries nothing except `-v`/`-vv` logs (diagnostics are in the envelope).
- **Diagnostics on stderr** (human mode), one per line, editors can jump to them:
  ```
  plugin.yaml:14:9: error: attribute name "LEN" is already used by "len" (names are case-insensitive) [model.duplicate-name]
    plugin.yaml:9:9: note: first defined here
    hint: rename one of the two attributes
  ```
- **stdin**: `-` as `MODEL` (`validate -`, `generate -`) or `PDL` (`import -`); the location's file is `<stdin>`. `import PDL -o -` writes YAML to stdout.
- **Compiler output**: captured, parsed into diagnostics, and shown on stderr (human) or in the envelope (`--json`); `-v` also echoes the raw compiler output on stderr.
- **No prompts**: no command ever reads from the terminal. A choice the tool cannot make is a usage error or an exit 7 with a hint naming the flag (`--force`, `--id`, ...).
- **Signals**: SIGINT kills the compiler/harness process group, removes temp files, prints the envelope (`--json`) or one line on stderr, exit 130. A closed stdout pipe ends quietly.

## 8. Idempotency, atomic writes and `--dry-run`

| Command | Re-run on unchanged inputs | Refuses (exit 7) unless `--force` | `--dry-run` |
|---|---|---|---|
| init | no-op (files with identical content are `unchanged`) | a target file exists with other content | yes |
| import | no-op | output exists with other content | yes |
| generate | no-op: unchanged files are not rewritten (mtimes kept) | a generated file was hand-edited (hash ≠ `plugin.lock`) | yes; `--check` = dry run + exit 7 on drift |
| build | no-op when the input hash (sources, flags, cc, profile) is unchanged | — | yes (prints commands) |
| test | always runs the tests; builds only if stale | — | no |
| install | no-op when the same file is installed | a different file at the target that is not in the manifest | yes |
| uninstall | no-op when not installed | a manifest file was modified since install | yes |
| scaffold | no-op | output exists with other content | yes |

- Atomic writes: each file is written to a temp file in the same directory, fsynced, then `os.replace`d. `generate` renders the whole set first, writes the journal `plugin.lock.pending` next to the lock (each file it is about to write or remove, with its sha256 before and after), then the files, then `plugin.lock`, and removes the journal last. An interrupted run leaves each file either as it was or as the run wrote it (a mix of the old set and the new one) and the old lock; the next run, with the old model or the new one, accepts a file whose sha256 the lock or the journal lists, so it finishes the job without `--force`, and `--check` reports `state.stale`, not `state.modified` (#56). A run keeps the entries of the journal it finds, so a second interrupted run still knows what the first one wrote; a file that `--force` overwrites is journaled only as the run writes it, so an interrupted `--force` run does not make the hand edit pass for generated. A journal that cannot be read is ignored; one left on disk is drift for `--check` (`state.stale`) until a run removes it; a directory in its place is `state.invalid-lock` (exit 7). `build` links to a temp name and renames, so a failed build never leaves a broken `.so`.
- Symbolic links (`mmt_plugin.fsio.write_atomic`, #46): a write never goes through a link. The files the user owns (a generated file, `init`'s, `import`'s and `scaffold`'s outputs, the installed plugin) are checked by the command first: a link there is refused (`state.modified`, `state.file-differs`, `state.output-differs`, `state.exists` or `state.installed-modified`) unless `--force`, which replaces the link itself by a regular file (`updated`) and leaves the file it led to alone. The files the tool owns (`plugin.lock`, `build/` stamps and harness sources, install manifests) are replaced the same way without asking. A future writer that decides neither is refused by `write_atomic` itself (`internal.io`, `ELOOP`), unless the link already leads to a regular file with the same content (`unchanged`).
- A rewritten file is a new inode: it keeps the old file's permission bits, but not its owner and group (it belongs to the user who ran the command), and other hard links to the old file keep the old content.
- Output is deterministic: byte-identical on re-run (plan T1.5); staleness is hash-based, never mtime-based.
- `generate` removes a file it generated before and no longer produces only when `plugin.lock` (or the journal of an interrupted run) lists it and it is unmodified.

## 9. Config strategy (precedence: CLI > env > `plugin.yaml` > defaults)

No other config file (maintainer's answer). Machine-specific values (prefixes, compiler) are never read from `plugin.yaml`, which is committed.

| Setting | CLI | Env | `plugin.yaml` | Default |
|---|---|---|---|---|
| Project dir | `-C` | — | — | `.` |
| SDK prefix | `--sdk` | `MMT_BASE` | — | `mmt-dpi.pc` on pkg-config's search path, then `/opt/mmt` |
| SDK profile | `--sdk-profile` | `MMT_PLUGIN_SDK_PROFILE` | `sdk.profile` | detected SDK version → nearest profile (warning `sdk.profile-fallback`); no SDK → newest profile (warning) |
| Compiler | `--cc` | `CC` | — | `gcc` |
| Install prefix | `--prefix` / `--system` | `MMT_PLUGIN_PREFIX` | — | `${XDG_DATA_HOME:-~/.local/share}/mmt` (D11) |
| Color | `--no-color` | `NO_COLOR`, `FORCE_COLOR`, `TERM` | — | auto (section 10) |
| Width | — | `COLUMNS` | — | terminal size, else 80; at most 500 |
| Strictness | `--strict` | — | — | off |

Relative paths in `--sdk`/`MMT_BASE`/`--prefix` are resolved against the current directory and reported absolute in `context`. A prefix without `dpi/include/mmt_log.h` is `sdk.invalid-prefix` (exit 4) with a hint.

SDK detection and profiles (#13, `mmt_plugin.sdk`):

- The pkg-config file is `mmt-dpi.pc` (the package installs `/usr/share/pkgconfig/mmt-dpi.pc`). It is read, not run: the directories of `PKG_CONFIG_PATH`, then of `PKG_CONFIG_LIBDIR` when set or else pkg-config's default search path, are searched in order, and the prefix is the file's `includedir` without its final `/dpi/include`. A file whose `includedir` is not such an absolute path is `sdk.invalid-pkg-config` (exit 4).
- An explicit prefix that is not valid (`--sdk`, `MMT_BASE`, the `.pc` file) is an error, never a fall-through to the next source; an empty `--sdk` is `sdk.invalid-prefix`, not the current directory (an empty `MMT_BASE` is unset). `/opt/mmt` is only looked at when it exists; no SDK at all is `sdk.not-found` (exit 4) for the commands that need one.
- The SDK version is the `VERSION` string macro of `dpi/include/mmt_core.h`, read from the prefix itself.
- An explicit profile (CLI, env or `plugin.yaml`) that is not bundled is `sdk.profile-not-found` (exit 4). A detected version with no bundled profile gets the nearest one, with the warning `sdk.profile-fallback`: the newest bundled profile not above that version, else the oldest (a version with any suffix is just below its release `1.10.2`: a pre-release such as `1.10.2-rc1`, and also `1.10.2.post1`, `1.10.2+git` or a Debian revision `1.10.2-1`, since the version comes from the `VERSION` macro, which a release sets to its plain number, and a profile too old is the safe side); an unknown version gets the newest. With no SDK and nothing pinned, the newest profile is used with the warning `sdk.profile-default`.
- The profiles are `mmt_plugin/sdk/profiles/<version>.json` (schema: `mmt_plugin/schemas/sdk/v1/profile.json`). CI checks each entry against the published mmt-dpi headers with `python -m mmt_plugin.sdk.headercheck --sdk PREFIX` (gcc and clang, amd64 and arm64).

## 10. Visual style (btop)

**Components per command** (stdout, styled mode; plain mode prints the same records, tab-separated):

| Command | Styled stdout | Plain stdout records |
|---|---|---|
| validate | box `validate <label>`, checks table with status symbols, footer `N checks · N pass · N warnings` | `check⇥status⇥detail` |
| generate | box `generate <label>`, files table (`● created`, `● unchanged`, `▲ updated`, `✗ stale` for `--check`) | `action⇥path` |
| build | box `build <label>`: stages, artifact, size, cc, flags | `stage⇥status`, then `artifact⇥path⇥sha256` |
| test | box `test <label>`: packets table, pass meter; with `--bench` a pps meter vs baseline and a braille sparkline of the samples (with min/max/last numbers) | `packet⇥status⇥detail`; bench `bench⇥pps⇥baseline_pps⇥ratio` |
| install / uninstall | box with prefix and files table | `action⇥path` |
| doctor | one box, four sections divided by `├───┤` (toolchain, SDK, plugin dirs, load order/clashes), each with its own border role, status symbols | `check⇥status⇥detail` |
| init / import / scaffold | box with files table | `action⇥path` |
| completion, `--version`, `--help` | plain text only | same |

stderr: errors `✗ error:` (high, bold) + `hint:` (dim), compiler-style locations first; warnings `▲ warning:` (mid). Progress (TTY stderr only, operations > 2 s): one `\r`-redrawn line, `compiling mmtp_tpkt.so · 3.1s`, or a meter `■■■■■····· 52/100 packets` in `test`; cleared before the result prints. Append-only otherwise; no alternate screen, no cursor movement upward.

**Theme**: the cli-builder skill's btop roles, unchanged: `text` (terminal default), `title` (bold), `accent` (`#b54040` bold / 16-color `91` bold), `dim` (faint), `border` (`cpu_box #556d59`/`32` by default; `mem_box`, `net_box`, `proc_box` for doctor's sections), `low → mid → high` (`#77ca9b → #cbc06c → #dc4c4c` / `92 93 91`) for meters and pass/warn/fail. Statuses always print their word, so color never carries meaning alone.

**Fallbacks** (decided per stream, once, right after parsing; commands never probe the terminal):
- stdout is plain with `--json` (wins over `FORCE_COLOR`), when `TERM=dumb`, or when it is not a TTY and `FORCE_COLOR` is unset/empty/`0`. Plain = records only, tab-separated, no header, no frames or escape codes; control characters in user text escaped (`\t`, `\n`, `\xNN`, `\\`), and so are the characters that can disguise a line: format characters (Unicode category Cf, such as U+202E, the right-to-left override) and U+2028/U+2029 are `\uXXXX` (`\UXXXXXXXX` above U+FFFF). A byte that is not valid in the locale's encoding (argv and file names are decoded with `surrogateescape`) prints as `\xNN` of that byte whatever the locale (`LC_ALL=C`, `C.UTF-8` or a strict UTF-8 one), so no raw 8-bit C1 control (0x80-0x9F) reaches the terminal; any other lone surrogate is `\uXXXX` (#46). Styled output and the comments `scaffold` writes escape user text the same way. `--json` is unchanged: JSON escapes, ASCII only.
- Color tier: `--no-color` or non-empty `NO_COLOR` → none (no SGR at all, not even bold); `COLORTERM=truecolor|24bit` → 24-bit; `TERM=*256color*` → 256; else 16.
- Glyphs: Unicode when the stream encoding is UTF-8, else ASCII (`+ - |`, `[title]`, `#`/`.` meters, `+ ! x` statuses).
- `--help` stays plain: argparse on Python 3.10–3.13 has no styling hook, and on 3.14+ the CLI passes `color=False` so help never carries escape codes (it would otherwise follow its own environment rules).
- Guarantee: `--json`, piped and `NO_COLOR` output contain no ESC (0x1b) byte (tested).

**Implementation**: a zero-dependency module `mmt_plugin/ui/style.py` (#22) (SGR codes, the three per-stream decisions, box/table/status/meter/sparkline/error/progress renderers, each taking an explicit mode). Width function: `cell_width()` from `unicodedata` (East Asian Wide/Fullwidth = 2, combining and zero-width = 0). No `rich` dependency (D7).

**Mockup** — `mmt-plugin validate` in a project with id 900. Styled, Unicode, color tier none (with color: green border, bold title, `●` green, `▲` yellow):

```text
╭─┐validate tpkt┌────────────────────────────────────────────────╮
│ check              status    detail                            │
│ schema             ● pass    plugin.yaml, schema 1             │
│ semantics          ● pass    7 attributes, 0 hooks             │
│ sdk profile        ● pass    1.10.2 (MMT_BASE)                 │
│ id free            ● pass    900: not in SDK or installed      │
│ name free          ● pass    TPKT: not taken                   │
│ parents exist      ● pass    tcp                               │
│ load order         ● pass    after libmmt_tcpip.so             │
│ reserved id range  ▲ warn    900 outside 950-999               │
╰─┘8 checks · 7 pass · 1 warning└────────────────────────────────╯
```

ASCII glyphs:

```text
+-[validate tpkt]------------------------------------------------+
| check              status    detail                            |
| schema             + pass    plugin.yaml, schema 1             |
| semantics          + pass    7 attributes, 0 hooks             |
| sdk profile        + pass    1.10.2 (MMT_BASE)                 |
| id free            + pass    900: not in SDK or installed      |
| name free          + pass    TPKT: not taken                   |
| parents exist      + pass    tcp                               |
| load order         + pass    after libmmt_tcpip.so             |
| reserved id range  ! warn    900 outside 950-999               |
+-[8 checks, 7 pass, 1 warning]----------------------------------+
```

Plain (piped; `⇥` marks a tab): 

```text
schema⇥pass⇥plugin.yaml, schema 1
semantics⇥pass⇥7 attributes, 0 hooks
sdk-profile⇥pass⇥1.10.2 (MMT_BASE)
id-free⇥pass⇥900: not in SDK or installed
name-free⇥pass⇥TPKT: not taken
parents-exist⇥pass⇥tcp
load-order⇥pass⇥after libmmt_tcpip.so
id-range⇥warn⇥900 outside 950-999
```

`mmt-plugin test` with one failing packet (exit 6), styled, tier none:

```text
╭─┐test tpkt┌────────────────────────────────────────────────────╮
│ packet                 status    detail                        │
│ tpkt/cotp-cr           ● pass    4 attributes                  │
│ tpkt/cotp-dt           ● pass    4 attributes                  │
│ tpkt/short-header      ✗ fail    length: expected 7, got 1792  │
│ tpkt/version-3         ● pass    4 attributes                  │
│                                                                │
│ passed   ■■■■■■■■■■■■■■■·····  75%   3 of 4 packets            │
╰─┘4 packets · 1 failed · build up to date└──────────────────────╯
```

## 11. Example invocations

```sh
# 1. New plugin, then the whole loop (build and test generate/build first if stale)
mmt-plugin init tpkt --id 961 --parent tcp:port=102
cd tpkt
MMT_BASE=$HOME/mmt/opt/mmt mmt-plugin test

# 2. Agent / CI loop: every step machine-readable, exit code = class
mmt-plugin -C tpkt validate --json | jq '.diagnostics[] | select(.severity == "error")'
mmt-plugin -C tpkt test --json --sdk "$HOME/mmt/opt/mmt" > result.json; echo "exit $?"

# 3. Migrate a legacy PDL model, and generate from PDL without a project (old jar workflow)
mmt-plugin import tests/corpus/models/tpkt/model.pdl -o tpkt/plugin.yaml
mmt-plugin generate tests/corpus/models/tpkt/model.pdl -o /tmp/tpkt-out --sdk-profile 1.10.2

# 4. CI drift gate: fails with exit 7 if committed generated files are stale
mmt-plugin generate --check

# 5. Install into a private prefix, preview first; then check the environment
mmt-plugin install --prefix "$HOME/mmt/opt/mmt" --dry-run
mmt-plugin install --prefix "$HOME/mmt/opt/mmt"
mmt-plugin doctor --sdk "$HOME/mmt/opt/mmt"

# 6. Fuzz under sanitizers, reproducibly; completions
mmt-plugin test --sanitize --seed 42 --fuzz-count 5000
mmt-plugin completion zsh > ~/.zfunc/_mmt-plugin
```

## 12. Decisions for the maintainer

Each is where this design goes beyond the plan, conflicts with it, or follows the cli-builder skill where the plan is silent. Recommendation first.

| # | Decision | Recommendation | Alternative |
|---|---|---|---|
| D1 | Parser | **Keep argparse**: already in place and tested, stdlib (no major-version churn), full control of usage errors (needed to put them in the `--json` envelope), small fixed tree so completions are generated from it in-house. | click: built-in bash/zsh/fish completions and `CliRunner`, but a new dependency, help formatting we do not control, and the 5 existing tests rewritten. |
| D2 | Exit codes | **Table in section 5**: 0, 1 internal, 2 usage, 3 model, 4 SDK, 5 build, 6 test, 7 state, 130. Keeps the plan's five classes and the skill's 0/1/2/3/130; adds 7 for `generate --check` drift and refused overwrites. | Fold "state" into 3 (model): but then `--check` drift and a hand-edited file look like a broken model to CI and agents. |
| D3 | JSON flag | **`--json`** (plan), accepted before or after the command; no `--format`. The skill's `--format json` wording is satisfied by `--json`. | Also accept `--format json\|text`: two ways to say one thing. |
| D4 | Streams | **Human diagnostics on stderr in compiler style, result on stdout; `--json` = one envelope on stdout, usage errors included.** | Diagnostics on stdout (ruff style): mixes result and diagnostics for pipes. |
| D5 | Stage chaining | **`build` runs `generate` when stale, `test` and `install` run `build` when stale** (hash-based, reported in `result.stages`); `--no-deps` turns that off (exit 7 when stale). Shortens the agent loop; commands and their order are the plan's. | Strict stages: each command fails with exit 7 if its input is stale; the agent always runs all four. |
| D6 | Project layout | **`plugin.yaml`, `plugin.lock`, `src/<label>_impl.c` (user), `generated/` (generated, committed so `generate --check` gates CI), `tests/*.yaml`, `build/` (ignored).** The plan names `src/`, `tests/`, `plugin.lock` but not where generated code goes. | `gen/`, or generated files under `build/` (not committed; then `--check` has nothing to compare in CI). |
| D7 | Visual style | **btop style, zero-dependency module, help plain** (section 10). | `rich`: less code, but a runtime dependency with its own detection to override. Or decline the btop style (plain text only). |
| D8 | Error codes | **Dotted slugs** (`model.duplicate-name`), prefix = exit class; documented and never reused. | Numeric codes (`M201`): shorter, need a lookup table. |
| D9 | `completion` command | **Add it** (maintainer's answer), under #22. | A hidden `--completion` flag. |
| D10 | `--strict` | **Add it** on validate/import/generate/build/test (warnings fail). For CI and agents that want a warning-free model. | No flag; warnings never fail. |
| D11 | Default user install prefix | **`${XDG_DATA_HOME:-~/.local/share}/mmt`, manifest in `<prefix>/plugins/.mmt-plugin/`, `doctor` reports whether mmt-dpi scans that directory.** Checked in #21 (section 13): mmt-dpi 1.10.2 scans one directory, `MMT_DPI_PLUGINS_DIR` or the one compiled into `libmmt_core` (`/opt/mmt/plugins` in the package), and loads a plugin installed under this prefix through `MMT_DPI_PLUGINS_DIR` (load test `tests/unit/install/test_sdk.py`), so the default is kept. | Default to the detected SDK prefix (`MMT_BASE`) when writable: for the published package, extracted or not, that is not the scanned directory either, and on a host with `/opt/mmt` it would be `--system` by another name. |
| D12 | `validate` without an SDK | **Exit 4 unless `--no-sdk`**: a silently skipped id/name check is how the #2 pitfalls ship. | Skip SDK checks with a warning, exit 0. |
| D13 | `init` defaults | **`--id` = lowest free id in 950–999 from the detected SDK (950 + warning without one); `--parent` optional with a `model.no-parent` warning**, so `init <label>` alone works. | Require `--id` and `--parent`. |
| D14 | Registered commands | **Only implemented commands appear**; each issue registers its command. | Register all now as stubs exiting 1 "not implemented". |

Changes to the existing skeleton (`src/mmt_plugin/cli.py`): none breaking. `--version`, `--help`, the no-command usage error (exit 2) and `python -m` stay as they are (#46 later made any usage error win over `--version`, section 3); the epilog grows to the full exit-code table.

## 13. Where it is implemented

The contract core is in #43; each command arrives with its own issue (section 2, D14) and adds its codes to `CODES`, its `result` schema and its tests.

| Part | Module | Issue |
|---|---|---|
| Command tree, global options, stream rules (sections 2, 3, 7) | `mmt_plugin.cli`, the registry `mmt_plugin.commands` (`register(subparsers)`, `run(args, ctx) -> Outcome`) | #43 |
| Exit codes (section 5) | `mmt_plugin.exitcodes` | #43 |
| Diagnostics, `CliError`, the code registry `CODES` (sections 5, 6, D8) | `mmt_plugin.diagnostics` | #43 |
| Envelope and its schema (section 6) | `mmt_plugin.envelope`, `mmt_plugin/schemas/cli/v1/envelope.json` | #43 |
| Atomic writes, created/updated/unchanged by sha256 (section 8) | `mmt_plugin.fsio` | #43 |
| Per-stream decisions, plain records, compiler-style diagnostics (section 10) | `mmt_plugin.ui.streams`, `mmt_plugin.ui.render` | #43 |
| A command's `result` schema | `mmt_plugin/schemas/cli/v1/<command>.json` | the command's own issue (for example `validate.json` in #17, `generate.json` in #14) |
| btop style, the registry of `result` schemas and the cross-command contract tests, `completion` | `mmt_plugin.ui.style`; the schema registry `mmt_plugin/schemas/cli/v1/` (read by `mmt_plugin.schemas`); the contract tests `tests/unit/test_contract.py`; `mmt_plugin.commands.completion` | #22 |
| `plugin.lock`, `generate --check` | `mmt_plugin.commands.generate`, `mmt_plugin.lock` | #14 |
| Generated vs user code: the hooks, the scaffold `src/<label>_impl.c`, the missing-hook check (`build.missing-hook`) | `mmt_plugin.codegen` (`scaffold`, `templates/impl.c.j2`), `mmt_plugin.codegen.hooks` | #18 |
| `build`: stages, flags, compiler diagnostics, the input hash | `mmt_plugin.commands.build` | #19 |
| `test`: packet tests, the host harness, `--sanitize`'s random packets, the bench baseline | `mmt_plugin.commands.test`, `mmt_plugin.testing` | #20 |
| `init`: the project files, the default id | `mmt_plugin.commands.init` | #23 |
| `install`, `uninstall`, the install manifest and prefix; `doctor` | `mmt_plugin.commands.install`, `mmt_plugin.manifest`, `mmt_plugin/schemas/install/v1/manifest.json`; `mmt_plugin.commands.doctor` | #21 |
| `plugin.yaml`: the YAML subset, the JSON Schema and its validator, reading it into the typed model, writing a model as `plugin.yaml` | `mmt_plugin.pluginyaml`, `mmt_plugin/schemas/model/v1/plugin.json`; the format in [`docs/plugin-yaml.md`](../plugin-yaml.md) | #24 |
| `import`: converting PDL v1 to `plugin.yaml`, the `model.legacy-*` warnings | `mmt_plugin.commands.import_pdl`, `mmt_plugin.pluginyaml.convert` | #25 |
| `scaffold --from-pcap`: reading pcap and pcapng, slicing payloads under a parent, the field skeleton | `mmt_plugin.commands.scaffold`, `mmt_plugin.pcap` (`reader`, `layers`, `skeleton`) | #26 |
| `run PCAP`: the plugin over a capture, the generated runner, streaming the frames and counting paths and attributes | `mmt_plugin.commands.run`, `mmt_plugin.capture` (`runner`, `templates/runner.c.j2`), the time stamps of `mmt_plugin.pcap.reader` | #103 |
| The agent skill that runs the loop of section 6 (validate → generate → build → test, `--json`), its contract tables and its evals | `skills/mmt-plugin-generator/` (`SKILL.md`, `references/contract.md`, `evals/run_evals.py`; the capture scripts `scripts/make_pcap.py` and `scripts/pcap_eval.py`); the tests `tests/unit/skill/` | #27 |
| SDK profiles, prefix detection and profile choice (sections 6, 9), `--version`'s `sdk_profiles` | `mmt_plugin.sdk`, `mmt_plugin/sdk/profiles/<version>.json`, `mmt_plugin/schemas/sdk/v1/profile.json` | #13 |

Details fixed by #43 where section 6 or 7 leaves a choice:

- The envelope is ASCII-only JSON (non-ASCII text as `\uXXXX` escapes), two-space indented, so its bytes do not depend on the stream encoding.
- `command` is `null` when no command was dispatched (`--version`, or a usage error); `context.project` is `null` on usage errors.
- `--version --json` returns `result.sdk_profiles`, the bundled SDK profiles, oldest first: `["1.10.2"]` since #13.
- The interrupt code is `interrupted` (its class name alone).
- Diagnostics without a location sort first.
- A closed stdout keeps the run's exit code (0 for `mmt-plugin --version | head -c0`).
- The schema is closed (`additionalProperties: false`) except `context` and `result`; a new key is added to the schema in the same change.

Details fixed by #22 where sections 4, 5, 6 or 10 leave a choice:

- Human output (`Outcome`): `records` print when stdout is plain, and by a command with no `view`; `view(style)` renders the styled output with `mmt_plugin.ui.style` and is called only when stdout is styled; `text` prints as is in every mode (the completion script). A view that raises is `internal.unexpected` (exit 1). A new command adds only its view: the CLI makes the stream decisions and picks the mode. A view combines pieces with `style.join` (styled parts kept, text escaped), never `+` or an f-string.
- The stream decision also carries `width` (`COLUMNS` when a positive number, else the terminal's width, else 80, at most 500 cells) and `tty`. Boxes take the full width, at least 8 cells.
- User text is escaped with `ui.render.escape` in styled output too, backslashes included (`\\`), so a value reads the same in both modes.
- Statuses: `pass`/ok `●` (low), `warn` `▲` (mid), `fail` `✗` (high), and `skip` `○` in the dim role (ASCII `+ ! x -`). Footer items are joined by ` · ` (ASCII `, `). The meter prints its value right after the cells, three digits wide (`■■■■■····· 50%`, `■■■■■■■■■■100%`). A sparkline prints `min N  max N  last N`.
- Styled stderr: `<location or mmt-plugin>: ✗ error: <message> [<code>]` (the symbol and word high and bold, the code dim), `▲ warning:` (mid), `note:` (dim), and a dim `hint:` line. A plain stderr keeps the compiler-style lines byte for byte. A usage error is styled from `--no-color`, `NO_COLOR` and the stream, decided before parsing.
- Progress is `Context.progress(label, total=None)`: drawn after 2 s, only on a styled TTY stderr, never with `--json` or `-q`, and erased with spaces (no escape code) before the result.
- Exit codes: each command declares `exit_codes`, the codes it returns besides 0, 1, 2 and 130; its `--help` ends with an `exit codes:` list of exactly those, in the root `--help` format.
- `result` schemas are closed (`additionalProperties: false`), like the envelope. A command's is `schemas/cli/v1/<command>.json`; `--version --json` has `version.json`, so no command may be named `version` or `envelope`.
- `completion SHELL`: static scripts. Loading one only defines its functions and registers them (zsh: as an autoloaded `_mmt-plugin` from `fpath`, or `compdef` when sourced after `compinit`), and completing never runs `mmt-plugin`. Values complete from the parser: `choices`; directories for a `DIR`/`PREFIX` metavar and `--project`; files for `FILE`, `PATH`, `MODEL`, `PDL`, `PCAP`, `PACKETS`, `OUTPUT`; nothing otherwise. Options with `help=SUPPRESS` are left out. bash and zsh also complete a long option's value after `=` (`--project=DIR`). Command names, flags and choices are limited to letters, digits, `_`, `.`, `+` and `-` (the shells expand completion words, so a metacharacter could run code when completed); `completion` fails with `internal.unexpected` on any other. With `--json`: `result.shell` and `result.script`.

Details fixed by #14 where sections 4, 6 and 8 leave a choice:

- `generate` reads a PDL v1 `MODEL` (or `-`), and since #24 a `plugin.yaml` one (the default `MODEL`, a `.yaml`/`.yml` file, or `--model-format yaml`). With a pinned profile (`--sdk-profile`, `MMT_PLUGIN_SDK_PROFILE` or, since #24, `plugin.yaml`'s `sdk.profile`) and no `--sdk`, no SDK is looked for; `context.sdk.prefix` is then `null`.
- The generated files are `<output>/<label>_mmt_plugin.h` and `.c`. `result` also carries `model` (the path, or `<stdin>`), `format` and `output`; `lock` is `{path, action, sha256}` like a file. Actions are `created`, `updated`, `unchanged`, `removed`, or `would-create`, `would-update`, `would-remove` when nothing is written (`--check`, `--dry-run`, or a refused run).
- A file in the way that `plugin.lock` does not list, or whose sha256 is neither the new one nor the lock's (nor, after an interrupted run, the journal's), is hand-edited: the run writes nothing and exits 7 (`state.modified`, one diagnostic per file) unless `--force`. `--check` reports such a file as `state.modified`, any other drift as `state.stale`. A directory (or another file that is neither a regular file nor a symbolic link) where a generated file goes is `state.modified` too, even with `--force`, which never replaces it; its hint is to move or delete it (#56). An unreadable `plugin.lock`, or one with a newer `lock_version`, is `state.invalid-lock` (exit 7); `--force` ignores it. A directory named `plugin.lock` is `state.invalid-lock` (exit 7) even with `--force` or `--check` (#56). The warning `--force` gives for a file it overwrites or removes says `overwritten (--force)` or `removed (--force)` when the run writes, `would be overwritten (--force)` or `would be removed (--force)` when it does not (`--check`, `--dry-run`, a refused run).
- A file the lock lists that is no longer generated is removed only when it is unmodified, a regular file, inside the output directory and not under `src/`. When it is modified (its sha256 is not the lock's), the run is refused like a hand-edited generated file: `state.modified`, exit 7, nothing written, and `--force` removes it. When it is not a regular file, is outside the output directory or is under `src/`, it is kept with the warning `state.kept` (#56: this sentence used to say a modified file is kept too; the code always refused it). `--output` under `<project>/src/` (also through a symbolic link) is `usage.invalid-value` (exit 2), and so is an `--output` (or a default `generated/`) that is, or is under, an existing file that is not a directory (#56).
- `--strict` fails before anything is written, with the code (and so the class) of the first warning: `sdk.profile-default` is exit 4, `model.*` warnings exit 3. That includes the warnings found while planning the writes (#56): `state.kept` and the `--force` warnings (`state.modified`, `state.invalid-lock`) are exit 7. The model's and the profile's warnings are checked first, so a run with both fails with the first of those.

Details fixed by #17 where sections 4, 5, 6 and 10 leave a choice:

- `validate` reads `MODEL` (or `-`) like `generate`; both read it through `mmt_plugin.commands.modelio`. Nothing is written.
- Every run reports the eight checks, in the order of section 4. When the model does not parse, the other seven are `skip`. Otherwise all of them run, and the exit code is the class of the first failing one (`schema`, `semantics`: the first error's code; `sdk-profile`: the SDK or profile error; `id-free`/`name-free`: `model.id-taken`/`model.name-taken`; `parents-exist`: `model.unknown-parent`, or `model.bad-plugin` for an entry of `plugins` it cannot use; `load-order`: `model.load-order`). `error.message` counts the error diagnostics and names the failing checks; an SDK or profile error is reported as it is.
- `semantics` runs the semantic passes with the SDK conflicts allowed, and those conflicts are reported by `id-free` and `name-free`. The id and the name are checked against the profile (the SDK headers, `model.id-taken`/`model.name-taken` from `mmt_plugin.semantics`) and then against the run-time registry (`mmt_plugin.sdk.registry`): a child `python -I` process loads the SDK's `libmmt_core` with ctypes, calls `init_extraction()` with `MMT_DPI_PLUGINS_DIR` set to a temporary directory that links every `*.so` of the plugin directory (`$MMT_DPI_PLUGINS_DIR`, else `<prefix>/plugins`) except `mmtp_<label>.so`, so an installed copy of the plugin does not take its own id and name, and lists every registered id and name. Names are compared case-insensitively. A registry that cannot be read (no `libmmt_core`, `init_extraction()` fails, a crash, 60 s) is the warning `sdk.registry-unavailable`, and the two checks are `warn`.
- The reserved-range warning keeps its semantic code `model.id-outside-reserved-range`: `model.id-out-of-range` already means an id that is not positive and below `PROTO_MAX_IDENTIFIER` (an error), and a code is never reused for another meaning (D8). `--strict` makes it exit 3.
- With `--no-sdk` (exclusive with `--sdk`, `usage.conflicting-options`), no SDK is looked for: `id-free` and `name-free` are `skip` when the profile shows no conflict and `fail` when it does, and `parents-exist` is `skip`, unless every parent is a named project's (below): then it is `pass`. Without `--no-sdk`, a missing or invalid SDK fails `sdk-profile` (exit 4) and the checks that need it are `skip`; the model is still checked against the pinned or newest profile, without the `sdk.profile-default` warning.
- `parents-exist` is `skip` for a PDL v1 model, which declares no parent; for `plugin.yaml` (#24) it checks each of `parents` (`parents_check`): a parent exists when it is the label (case-insensitively) of a project that `plugins` names, or that one of those projects names (#146, `mmt_plugin.plugins.resolve`: no build and no installed copy needed, with or without `--no-sdk`), when the profile names it, or when an installed plugin registers its name. A `.so` entry of `plugins` proves no parent: its protocol is known only once it loads. An entry `resolve` refuses fails the check with `model.bad-plugin` at the entry, even without parents. The entries are relative to the directory of `MODEL`, the project directory for stdin.
- `load-order` compares `mmtp_<label>.so` (lower case) with `libmmt_tcpip.so`, then with the plugin file of every plugin `plugins` names (a project's `mmtp_<label>.so`, a `.so` entry's own name; #146), byte by byte (the C locale) and, when the environment's `LC_COLLATE` is another available locale, with `strxfrm` in it; the process's locale is restored.
- `result.protocol` is `null` when the model does not parse; `name` is the label in upper case, the name the generated plugin registers. The styled footer counts checks, passes, warnings, failures and skips (`8 checks · 7 pass · 1 warning`).

Details fixed by #18 where sections 4, 5 and D6 leave a choice:

- Every hook the user defines is declared in the generated header `<label>_mmt_plugin.h`, and every plugin has one more, `int <label>_hook_register_parents(protocol_t *protocol_struct)` (types from the SDK profile): `init_<label>_proto_struct()` calls it once the protocol is registered, and a 0 fails the load. PDL v1 names no parent, so this is where user code attaches the protocol to its parents; since #24 the generated init attaches the `plugin.yaml` parents that have a `classify` first, and the hook attaches the others.
- `mmt_plugin.codegen.scaffold(generation, profile)` renders `src/<label>_impl.c` in memory: a stub of every hook, which compiles with `-Wall -Wextra -Werror` and loads (an extraction hook extracts nothing; `register_parents` returns 1), and in `register_parents` a commented example that attaches the protocol to Ethernet with `register_classification_function_with_parent_protocol`. `init` (#23) writes it; nothing else does. `generate` never writes under `src/`, so regeneration leaves an edited scaffold as it is, and a model change that adds a hook leaves it without that hook.
- Load order: mmt-dpi loads the plugins of a directory in file name order, so a plugin whose parent is a `libmmt_tcpip` protocol must sort after `libmmt_tcpip.so` (`mmtp_<label>.so` does, as in `ndn_src/`), or the parent registration fails and the plugin does not load (`validate`'s `load-order` check). The same holds for a parent that is another plugin's protocol: `mmtp_ocpp_example.so` loads before `mmtp_websocket_example.so` (#96), so `validate` also checks the child's file against every plugin `plugins:` names (#146). Weight: a parent runs its classification functions in increasing weight, and mmt-dpi documents 0 to 9 and 90 to 100; with mmt-dpi 1.10.2, weight 50 lost to the built-in Ethernet classifier (#55) while 1 and 5 worked, so the example uses 5.
- `mmt_plugin.codegen.hooks.missing_hooks(hooks, objects)` reads the global function symbols of the compiled user objects (ELF, with the standard library) and returns the hooks none defines; `missing_hook_error` makes them `build.missing-hook` (exit 5): one error diagnostic per hook at `src/<label>_impl.c`, whose hint gives the hook's declaration. `build` (#19) runs it after compiling and before linking.

Details fixed by #19 where sections 4, 5, 6, 7 and 8 leave a choice:

- `build` takes `MODEL` and `--model-format` like `generate` (a PDL v1 model or, since #24, `plugin.yaml`), but not `-`: it compares the generated files with the model. It needs an SDK (`--sdk`, `MMT_BASE`, `mmt-dpi.pc`, `/opt/mmt`; none is `sdk.not-found`, exit 4), its `libmmt_core` (`sdk.invalid-prefix` without one) and the compiler `--cc` > `CC` > `gcc`, one program name or path with no arguments (so not `CC="ccache gcc"`; `sdk.cc-not-found`, exit 4, when it is not found or its `--version` fails; an empty `--cc` is `usage.invalid-value`).
- The sources are the generated `.c` (`<project>/generated/`) and every `<project>/src/*.c`, compiled one by one into `<build-dir>/obj/{generated,src}/<name>.o` with `-std=<profile c_std> -O2 -fPIC -fstack-protector-strong -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=2 -Wall -Wextra -Werror` and `-I` the generated directory, `src/` and the SDK's `dpi/include`, then linked with `-shared -Wl,-z,relro -Wl,-z,now -Wl,-z,defs` and `libmmt_core`, so every symbol resolves at link time: user code can call `libmmt_core` functions, not those only `libmmt_tcpip.so` exports. `-U_FORTIFY_SOURCE` drops a distribution's own level first (redefining it is an error with `-Werror`). `result.cflags` is the compile list, `result.ldflags` the link list.
- `result.stages` always lists `generate`, `compile`, `hooks` and `link`, each `ran`, `up-to-date`, `would-run` (`--dry-run`), `failed`, `stale` (`generate` with `--no-deps`) or `skipped` (not reached). `generate` runs `generate --check` and, when it reports `state.stale`, `generate` itself, writing the default `generated/` and `plugin.lock`; a hand-edited generated file is `state.modified` (exit 7) as for `generate`. `hooks` is `mmt_plugin.codegen.hooks` on the `src/` objects: `build.missing-hook` (exit 5), whose message says so when there is no `src/*.c` at all.
- Compiler and linker output is captured (`LC_ALL=C`): each `file:line[:column]: severity: message` line is a `build.cc` diagnostic, its file relative to the project; in a failing run a line with no location that names an error (`undefined reference`) is one without a location, so a failure always has one. A location-less `warning:` line (`ld: warning: ...`) is a warning even when the run succeeds. A failure is `build.compile-failed` or `build.link-failed` (exit 5). `--strict` applies to the warnings known before compiling (the profile's and the model's); with `-Werror` a compiler warning already fails the build. `-v` logs each command line and echoes the raw output.
- The link writes `<build-dir>/.mmtp_<label>.so.tmp`, renamed over `mmtp_<label>.so` only when it succeeds, and removed on any failure or SIGINT. The compiler runs in its own process group; SIGINT kills the group and exits 130.
- The input hash covers the tool version, the compiler's path and `--version` line, both flag lists and the command lines, the compiler's environment variables `CPATH`, `C_INCLUDE_PATH`, `GCC_EXEC_PREFIX`, `COMPILER_PATH`, `LIBRARY_PATH` and `SOURCE_DATE_EPOCH`, the profile, the SDK prefix, version, headers and `libmmt_core` (sha256), and the sha256 of every generated file and `src/*.c`/`src/*.h`. Each compile also writes a dependency file (`-MD -MF <obj>.d`, outside `result.cflags`): every file the compiler read, user headers in any directory and system headers included. After a link the hash, the plugin's sha256 and each such file's sha256 are written to `<build-dir>/.mmtp_<label>.build.json`; a build whose hash, plugin and dependencies all match it is a no-op (as with make, a new header that would shadow one the last build found elsewhere is not seen; `--rebuild` covers it) (`up_to_date`, every stage `up-to-date`, `commands` empty) unless `--rebuild`. `--dry-run` writes nothing and reports in `result.commands` (and as `command⇥…` records) the command lines it would run; their object and temporary paths are fixed, so a dry run prints the same bytes twice.
- `result.artifact` is the plugin this run built or found up to date, else `null`: a failed build keeps the previous `mmtp_<label>.so` but reports `null`. The styled view is the box `build <label>`: the stages, then the artifact, its sha256 and size, the compiler, the flags and, with `--dry-run`, the commands; the footer says `built`, `up to date`, `dry run · N commands` or which stage failed.

Details fixed by #21 where sections 4, 5, 6, 8, 9 and D11 leave a choice:

- Which plugin directories mmt-dpi 1.10.2 scans (D11). `load_plugins()` in `src/mmt_core/src/plugins_engine.c` reads one directory, `plugins_directory()`: `MMT_DPI_PLUGINS_DIR` (read with `secure_getenv`) when set and not empty, which must be absolute (a relative one loads nothing and fails `init_extraction()`), else `PLUGINS_REPOSITORY_OPT`, which `rules/common.mk` sets to `$(MMT_PLUGINS)`, `$(MMT_BASE)/plugins`, when the library is built (`private_include/plugins_engine.h` defaults it to `/opt/mmt/plugins`). The working directory is never scanned. So the published package scans `/opt/mmt/plugins` even when it is extracted into another prefix, and nothing scans `~/.local/share/mmt/plugins` by itself. An unmodified 1.10.2 `libmmt_core` does load a plugin installed under the default prefix once `MMT_DPI_PLUGINS_DIR=<prefix>/plugins` (`tests/unit/install/test_sdk.py`), so the default is kept. Because the variable replaces the compiled-in directory, the SDK's own plugins (`libmmt_tcpip.so`, ...) must be linked into `<prefix>/plugins` too for a plugin whose parents they register; `doctor` says so.
- `doctor` reads the compiled-in directory from `libmmt_core` itself: the one NUL-terminated absolute path ending in `/plugins` in the library (`mmt_plugin.sdk.registry.compiled_plugin_dir`; none or several is the warning `sdk.plugin-dir-unknown`). Its checks, in order and in four sections: `python`, `compiler`; `sdk`, `sdk-profile`; `plugin-dir` (the scanned directory: `fail` with `sdk.invalid-plugin-dir` for a relative or unreadable `MMT_DPI_PLUGINS_DIR`, `warn` with `sdk.no-tcpip-plugin` when it has no `libmmt_tcpip.so`), `install-dir` (`<prefix>/plugins`; `warn` with `sdk.install-dir-not-scanned` and the `export MMT_DPI_PLUGINS_DIR=...` and `ln -s` lines as hint when mmt-dpi does not scan it); `load-order` (every non-SDK `*.so` of the scanned and the install directory after `libmmt_tcpip.so`, else `sdk.plugin-load-order`), `registry` (`init_extraction()` with the scanned directory, `mmt_plugin.sdk.registry`; `warn` `sdk.registry-unavailable` when it cannot be read), `project` (`--model`, else `<project>/plugin.yaml` when it exists; a model that cannot be read is `warn`, not checked), `clashes` (the install manifests of both directories and the project's model, by id and by name case-insensitively, `sdk.plugin-clash`; the project's own installed copy, same label, is not a clash) and `plugin-parents` (#170: each install manifest's `plugins` against the files of its own directory; `fail` with `sdk.parent-not-installed` for each one missing, `skip` when no manifest has `plugins`). Exit 4 with the first failing check's code. `result.plugin_dirs` is `{scanned: {path, source} | null, install: {path, source, plugins, scanned, writable}}`, `result.load_order` each directory's `*.so` files in load order, `result.clashes` `[{kind, value, plugins}]`, `result.missing_parents` `[{label, directory, manifest, missing}]`. Nothing is written.
- `install` takes `MODEL`, `--model-format`, `--sdk`, `--sdk-profile`, `--cc` and `--build-dir` as `build`, which it runs (`result.build`: `ran`, `up-to-date`, `would-run` with `--dry-run`, `stale` with `--no-deps`, exit 7, or `failed`). The prefix (`context.prefix: {path, source}`) is checked first: `<prefix>/plugins`, or its nearest existing parent, must be a directory this user can write, else `sdk.prefix-not-writable` (exit 4, `--dry-run` too). Then `mmtp_<label>.so` must sort after `libmmt_tcpip.so` (`model.load-order`, exit 3) and its id and name must not be those of another manifest of `<prefix>/plugins` (`model.id-taken`, `model.name-taken`, exit 3, even with `--force`). The plugin is written with mode 0755, then the manifest. A target with the plugin's sha256, or the one its manifest records, is replaced or kept as is; any other is `state.exists` (no manifest lists it) or `state.installed-modified` (exit 7) unless `--force`; a target that is a directory is `state.exists` even with `--force`. An own manifest that cannot be read is `state.invalid-manifest` (exit 7), rewritten with `--force`. The plugins the model needs loaded with it (`plugin.yaml`'s `plugins` and the ones those projects name, `mmt_plugin.plugins.resolve`; an entry it refuses is `model.bad-plugin`, exit 3) that are not in `<prefix>/plugins` are each the warning `sdk.parent-not-installed` (#170), whose hint installs that project into the same prefix; they never stop the install, so parents and children install in any order. A dry run whose plugin is not built yet reports `sha256: null`.
- The manifest is `manifest_version` 1: `tool {name, version}`, `label`, `protocol {id, name}`, `files [{path, sha256}]` and, only when the model names other plugins (#170), `plugins`, the file names of the plugins it needs loaded with it in load order (`mmtp_<label>.so` for a project, the file's name for a `.so` entry), each `path` and each of `plugins` a bare file name in `<prefix>/plugins`; a manifest with any other path is `state.invalid-manifest`, so `uninstall` never removes anything outside that directory.
- `uninstall [LABEL]`: `LABEL` must match `[a-z][a-z0-9_]*` (`usage.invalid-value`); without it, the label is the one of the header `<label>_mmt_plugin.h` that `<project>/plugin.lock` (else `<project>/generated/plugin.lock`) lists, else `usage.missing-argument`. A file whose sha256 is the manifest's is removed (`--force`: any regular file or symbolic link), one already gone is `missing`, any other is `kept` with `state.installed-modified` (exit 7) and stays in the rewritten manifest; with nothing kept, the manifest goes, and `.mmt-plugin/` when it is empty. The prefix's writability is checked only when there is a manifest, so uninstalling what is not installed (`state.not-installed`) is exit 0 anywhere.

Details fixed by #23 where sections 4, 6, 8 and D13 leave a choice:

- `init` writes `plugin.yaml` (#65; until then a PDL v1 `model.pdl`, since `plugin.yaml` did not exist yet). The model is a 4-byte header (`version`, `kind`, `length`, network byte order), with the profile the scaffold is written for pinned in `sdk.profile`, and `tests/<label>-basic.yaml` one packet of it, so `mmt-plugin -C <dir> test` passes out of the box (`result.next` is that command line, as argv, its paths relative to the current directory, with `--sdk` when given; no `--model` and no `--sdk-profile`, which the file makes unneeded). `--parent` is checked (its syntax, each key once: `usage.invalid-value`; for a parent that `scaffold` decodes, `ethernet`, `ip`, `ipv6`, `udp` and `tcp`, its keys must be that parent's and their values numbers in range, `usage.invalid-value`; its protocol must be in the profile: `model.unknown-parent`, exit 3) and becomes the model's `parents` entry, the one `scaffold` proposes for the same selector (`mmt_plugin.pcap.skeleton.parent_yaml`): `ethernet:ethertype=N`, `udp` with `sport` and/or `dport`, and `tcp` with `port`, `sport` and/or `dport` (not `port` with `dport`; a `classify` by port, #100) get a `classify` (the generated code attaches the protocol), and the packet test also runs `through` the selector, so `test` checks that classification in a whole frame; any other parent (`udp:port`, which matches either port, `tcp` without a port, `ip`, `ipv6`, any other SDK protocol) is listed without `classify`, for `<label>_hook_register_parents`. `plugin.yaml` has no key for a registered name other than the label upper-cased, so `--name` is accepted only as the label upper-cased (`usage.invalid-value` otherwise, with a hint saying so).
- `--dir` is resolved against the current directory, like every path argument; paths in `result` are relative to `-C`. The model is generated in memory before anything is written, so a label or id that the profile or the installed plugins take (`model.name-taken`, `model.id-taken`) or any other model error is exit 3 with nothing written.
- The SDK is looked for only when it is needed: without `--id`, with `--sdk`, or without a pinned profile; an invalid SDK prefix is exit 4. `--id` defaults to the id of an existing `plugin.yaml` with the same label (so re-running `init` keeps it), else to the lowest id in 950–999 that neither the profile nor the run-time registry (`mmt_plugin.sdk.registry`, the project's own `mmtp_<label>.so` excluded) takes; without an SDK, the lowest the profile leaves free, with the warning `sdk.id-unchecked`; a registry that cannot be read is the warning `sdk.registry-unavailable`. With an SDK, an explicit `--id` and the name are also checked against the registry.
- Each file is `created`, `unchanged` (same bytes; not rewritten) or, when it has other content or is a symbolic link, `state.file-differs` (exit 7, nothing written) unless `--force` replaces it (`updated`); a directory in the way, or a file or symbolic link where a directory of the project goes (`src/`, `tests/`), is exit 7 even with `--force`, so nothing is written outside `--dir`. A `--dir` below a file, or that is or is below a symbolic link that does not point to a directory, is `state.not-a-project`. A `--dir` that is a file, or a directory with entries other than `.git` and no `plugin.yaml`, is `state.not-a-project` (exit 7; `--force` writes into such a directory). A project of an `init` before #65, a `model.pdl` and no `plugin.yaml`, is `state.file-differs` at `model.pdl` (exit 7) even with `--force`, which would replace the user's code and shadow their model with the starter `plugin.yaml`; its hint converts it, `mmt-plugin -C <dir> import <dir>/model.pdl`, after which the project needs no new `init`. `--dry-run` and refused runs report `would-create`/`would-update`.

Details fixed by #24 where sections 4, 6 and 9 leave a choice:

- `plugin.yaml` is defined by its JSON Schema, `mmt_plugin/schemas/model/v1/plugin.json` (draft 2020-12), shipped in the package and so in each release; [`docs/plugin-yaml.md`](../plugin-yaml.md) describes it. `schema: 1` is required, and a reader refuses another version. It says everything PDL v1 says (the Properties block is `protocol`, defines, attributes, structs with their bitfield runs, conditionals, `classify_next`), with PDL v1's expressions as strings, plus `parents`, `sdk.profile` and `offsets`. It has no machine-specific key (prefix, compiler): the schema is closed (`additionalProperties: false`) everywhere.
- Offsets are absolute by default: from the start of the protocol, and a struct has its own `offset`. `offsets: running` keeps PDL v1's running offset (no struct `offset`). A variable-length attribute is one whose `length` reads the packet (`val(len) - 4`), of a byte type (`MMT_BINARY_DATA`, ...).
- `parents` names each parent by its registered name. One with `classify` (byte matches on the parent's header and this protocol's offset in it, or, under `tcp`, ports and byte matches on the payload, which starts after the TCP header's data offset; optional `weight`, default 5) is attached by the generated init, with a generated classification function, and must be a protocol of the SDK profile (`model.unknown-parent` otherwise); the others are attached in `<label>_hook_register_parents`, and `validate` checks them all (`parents-exist`).
- `mmt-plugin` reads `plugin.yaml` without a YAML library: a subset of YAML (block mappings and sequences, one-line flow collections of scalars, plain and quoted scalars, comments), whose scalars every YAML 1.1 and 1.2 reader resolves the same way. Text outside it is `model.yaml-syntax`; a document that does not follow the schema is `model.schema`, one diagnostic per violation at the offending node's line and column, checked by the package's validator of the schema's keywords (a test checks that `jsonschema` agrees); an expression is parsed as PDL v1 at its place in the YAML (`model.syntax.*`). All are exit 3, and `model.unsupported-format` is gone.
- `sdk.profile` pins the profile below `--sdk-profile` and `MMT_PLUGIN_SDK_PROFILE` (`context.sdk.profile_source` `plugin.yaml`); one that is not bundled is `sdk.profile-not-found` (exit 4). `validate`'s `schema` check reports `<model>, schema 1`. Every command that reads a model (`generate`, `validate`, `build`, `test`, `install`, `doctor`) reads both formats into the same typed model, so a model generates the same C from either; the generated files say "from the protocol model".

Details fixed by #25 where sections 4, 5, 6 and 8 leave a choice:

- `import PDL` reads a PDL v1 file or `-` (stdin, `<stdin>` in diagnostics) and writes `-o FILE`, by default `<project>/plugin.yaml`, as `mmt_plugin.pluginyaml.dumps` writes it: absolute offsets, no `sdk.profile`. It needs no SDK: the model is analysed against the newest bundled profile (`context.sdk.profile_source` `default`, with no `sdk.profile-default` warning, since nothing is generated or pinned), so it has no `--sdk-profile` and no exit 4. To pin a profile, add `sdk.profile` to the file it writes.
- Every construct whose meaning relied on a Java bug is a warning, `model.legacy-*` (the table in [`docs/plugin-yaml.md`](../plugin-yaml.md), "From PDL v1"). An SDK id or name conflict (`model.id-taken`, `model.name-taken`, errors for `generate`) is `model.legacy-sdk-conflict`, so the Java tool's example models (`tests/corpus/models/`) import. A duplicate name the Java tool accepted (a conditional attribute, or a name differing only in case) is `model.legacy-duplicate-name`; the analysis cannot place the attributes then, so the model is written with `offsets: running` (`result.offsets`). Any other model error is exit 3 with nothing written. `model.default-scope` is not reported: an omitted `scope` is packet in `plugin.yaml`.
- `--strict` fails before anything is written, with the code of the first warning (all `model.*`, exit 3).
- An output with the same bytes is `unchanged` and not rewritten. One with other content, or a symbolic link, is `state.output-differs` (exit 7, nothing written) unless `--force` replaces it (`updated`); a directory is exit 7 even with `--force`. `--dry-run` reports `would-create`/`would-update`.
- `-o -` prints the YAML as is on stdout (`result.output` `-`, `files` empty), and is `usage.conflicting-options` (exit 2) with `--json`. `result.model_hash` is the sha256 of the PDL v1 input; `files[].sha256` is the `plugin.yaml`'s.
- Every corpus model that the PDL v1 parser reads imports, and `generate` gives the same header and source from it and from its `plugin.yaml` (`tests/unit/importpdl/test_corpus.py`); ethernet and mongodb have PDL v1 syntax errors and do not import.

Details fixed by #26 where sections 4, 5, 6 and 8 leave a choice:

- `scaffold` reads the capture with its own reader (`mmt_plugin.pcap.reader`, no run-time dependency): classic pcap (both byte orders, micro- and nanosecond time stamps) and pcapng (section header, interface description, enhanced, simple and obsolete packet blocks; other blocks are skipped). It reads the file record by record (block by block in pcapng), each length checked against the bytes left before the record is read, and nothing past the record of the `--max-packets`th payload. What it holds is bounded by `--max-packets` and, under a `tcp` parent, by the segments waiting for missing bytes (at most 64 per direction and 1024 in all, `mmt_plugin.pcap.streams`), not by the size of the capture; only each TCP direction's state (a few numbers) is kept for every direction seen. A file that cannot be read, is neither format, or is broken (a truncated record or block, lengths that disagree, a packet of an undescribed interface) before `--max-packets` payloads are found is `model.bad-pcap` (exit 3); the error says at which byte.
- `--parent` has `init --parent`'s syntax (`mmt_plugin.commands.init.parse_selector`); `scaffold` decodes `ethernet` (key `ethertype`, after any 802.1Q/802.1ad tags), `ip` and `ipv6` (`proto`), `udp` and `tcp` (`port`, either direction, `sport`, `dport`), on the link types Ethernet, Linux cooked v1 and v2, BSD loopback and raw IP. Another parent or key, or a value out of range, is `usage.invalid-value` (exit 2). The payload is that of the first layer the selector matches, cut to the IPv4, IPv6 and UDP lengths; IP fragments are skipped (not reassembled). Under `tcp` (#102), each direction of each connection is followed as a stream (`mmt_plugin.pcap.streams`): a payload is a segment's new bytes in sequence order, from the SYN or the first segment seen; bytes already delivered are cut off, a segment after missing bytes waits for them (more than 64 waiting, or still waiting at the end, are given up), a SYN with a new initial sequence number starts a new session. `--skip-until HEX` skips each direction's bytes of each session up to the end of the pattern's first occurrence (`0d0a0d0a` after an HTTP upgrade); with another parent it is `usage.conflicting-options` (exit 2), and `result.skip_until` is the pattern in hex or null. Segments are not split into messages nor joined. `result.packets.skipped` counts the frames read that gave none, by reason (`no-match`, `empty`, `fragment`, `malformed`, `truncated`, `unsupported-link`, and under `tcp` `retransmission`, `gap`, `skip-until`); reading stops at the `--max-packets`th payload. A byte whose bits vary independently is proposed as bit fields, `field_<offset>_b<bit>` in a struct `bits_<offset>` (`mmt_plugin.pcap.skeleton.bit_groups`), each with `bit_offset` and `bit_width` in `result.skeleton.fields`. No payload at all is `model.no-payloads` (exit 3).
- The label and the id come from the project's model (`--model`, as for `test`; a model that does not parse is exit 3). The proposal, `<project>/plugin.proposed.yaml`, is a `plugin.yaml` with that label and id, `encoding: network`, the parent, and the skeleton (`mmt_plugin.pcap.skeleton`): the first bytes every payload has (at most 16) as `MMT_U8_DATA`, `MMT_U16_DATA` and `MMT_U32_DATA` fields at absolute offsets — a 2- or 1-byte length field (`length`) when the payloads have at least two lengths, a 4-byte word at a multiple of 4 whose last byte varies, a 1-byte field per constant byte, and the other varying runs cut 4, 2, 1 — each with a comment saying what was seen. The parent is attached by the generated code (`classify`) when a match says it exactly (`ethernet:ethertype`, the type at offset 12, when no payload came through an 802.1Q/802.1ad tag; `udp:sport`/`dport`; `tcp` ports, by port), and by `<label>_hook_register_parents` otherwise. The proposal is generated in memory as `build` will (`make_generation`, the newest bundled profile, nothing pinned): one that does not generate (an SDK id or name) is exit 3, nothing written.
- One packet test per payload, `<tests-dir>/<label>-pcap-<n>.yaml` (`<n>` from 001, in frame order; id `<label>/pcap-<n>`), corpus schema 1: the payload's bytes, the protocol, `next: none`, and every proposed field with the value the proposal extracts, so the tests pass once the proposal is the model (`tests/unit/scaffold/test_sdk.py`). `parent` records the protocol path and the selector; `source` the frame. The files name the capture by its file name only.
- Writes follow `import` (section 8): the same bytes are `unchanged` and not rewritten; other content or a symbolic link is `state.output-differs` (exit 7, nothing written) unless `--force`; a directory, or a file where a directory goes, is exit 7 even with `--force`. A file that would replace the model itself is `usage.conflicting-options`. `--dry-run` reports `would-create`/`would-update`.
- `--tshark` (#125): `scaffold` finds tshark on `PATH` before it reads the capture (none is `sdk.tshark-not-found`, exit 4), runs `tshark -n -r PCAP -c <frames read> -T pdml -o tcp.desegment_tcp_streams:FALSE` (each `--decode-as` as `-d`; `HOME` and `XDG_CONFIG_HOME` an empty directory, so no Wireshark profile applies) and reads its PDML as it streams (`mmt_plugin.pcap.tshark`). A payload is dissected when a tshark protocol starts at its first byte (`Payload.start` + `cut`). The protocol drafted is `--protocol`, or the only one tshark dissects there besides `data`; none, or a `--protocol` it does not dissect there, is `model.no-dissector` (exit 3), several without `--protocol` `usage.missing-argument` (exit 2), each listing what tshark dissects. Its fields come from `tshark -G fields` (type, bitmask); one is proposed when every dissected payload has it at the same offset and length, with the payload's bytes and the value the attribute reads (module docstring of `mmt_plugin.pcap.tshark`), and none is `model.no-fields` (exit 3). Only the dissected payloads get packet tests, whose values are tshark's; bits of a struct no field covers in every payload are a field `<struct>_b<bit>` the tests do not check. tshark failing, or PDML that does not parse, is `sdk.tshark-failed` (exit 4). `result.tshark` gives the protocol, the rules, the payloads dissected and every field not proposed with why; it is `null` without `--tshark`. `--skip-until` is not with `--tshark` (`usage.conflicting-options`).
