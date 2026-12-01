# Architecture

How a model becomes a loaded mmt-dpi plugin, module by module. This page is
an overview for contributors who want to change the generator; the
per-module detail, with the tests that pin each part, is in
[`AGENTS.md`](../AGENTS.md).

## Overview

One distribution, `mmt-plugin`, ships two packages
(`[tool.uv.build-backend] module-name` in `pyproject.toml`) and two
console scripts:

- `mmt-plugin = "mmt_plugin.cli:main"`: the command line that generates,
  builds, tests and installs a plugin. Its only run-time dependency is
  jinja2.
- `mmt-plugin-agent = "mmt_plugin_agent.cli:main"`: the agent skill
  `skills/mmt-plugin-generator/` run headless with LangGraph. It needs the
  `agent` extra (Python 3.11+), so a plain install still pulls only jinja2.

Both live in `src/` (uv_build's default layout); the unit tests are in
`tests/unit/`.

## The pipeline

```text
plugin.yaml                               PDL v1 (legacy)
  pluginyaml/nodes.py   YAML subset         pdl/lexer.py
  pluginyaml/schema.py  JSON Schema         pdl/parser.py
  pluginyaml/load.py                           |
        |                                      |
        +---------------> pdl/model.py <-------+
                          typed model
                              |
              semantics.analyse(model, profile=...)
              types, offsets, bitfields, folded expressions,
              resolved references; model.* diagnostics
                              |
              codegen.generate(analysed, profile)
              codegen/templates/plugin.{h,c}.j2, in memory
                              |
              commands/generate.py
              writes generated/ and plugin.lock (lock.py,
              journal plugin.lock.pending)
                              |
              commands/build.py
              compile, codegen/hooks.py (missing hooks), link
              build/mmtp_<label>.so
                              |
              commands/test.py
              testing/: harness.c.j2, packets.py, frames.py,
              session.py, fuzz.py
                              |
              commands/install.py
              copies the .so, writes the manifest (manifest.py)
```

The model schema is `src/mmt_plugin/schemas/model/v1/plugin.json`; the
format is described in [`docs/plugin-yaml.md`](plugin-yaml.md) and the
generated [model reference](model-reference.md). Both input formats end in
the same typed model, so everything after `pdl/model.py` is shared.
`pluginyaml/convert.py` (`mmt-plugin import`) turns a PDL v1 model into
`plugin.yaml`, and `pluginyaml/dump.py` writes an analysed model back as
YAML.

Each stage is a plain function with no file I/O; only the commands in
`commands/` read and write files, through `fsio.py` (atomic writes).
`build`, `test`, `install` and `run` run the earlier stages when their
output is stale (`--no-deps` exits 7 instead).

## Generated code and user code

A project has two kinds of C:

- `generated/`: the plugin header and source. `generate` rewrites them
  every time; never edit them. `plugin.lock` records what they were made
  from, so `generate --check` can tell when they are stale.
- `src/<label>_impl.c`: the user's code. `init` writes it once from
  `codegen/templates/impl.c.j2` (`codegen/scaffold.py`); nothing else
  writes under `src/`.

The generated header declares every hook the model asks for, including
`<label>_hook_register_parents`, which the generated init calls to attach
the protocol to its parents. A parent with `classify` in `plugin.yaml`
gets a generated classification function instead (matches at fixed
offsets of the parent, or, under `tcp`, ports and matches on the payload),
registered before the hook runs. `codegen/hooks.py` finds the
hooks the compiled user objects do not define, which `build` reports as
`build.missing-hook` before it links.

## SDK profiles

`src/mmt_plugin/sdk/` knows what each mmt-dpi version offers:

- `sdk/profiles/`: one JSON file per mmt-dpi version (`1.10.2.json`,
  `1.11.0.json`), schema `schemas/sdk/v1/profile.json`. Every SDK name in
  the generated C (types, calls, protocol ids) comes from the profile.
- `detect.py`, `resolve.py`: SDK prefix detection and the choice of a
  profile (`--sdk-profile`, `MMT_PLUGIN_SDK_PROFILE`, `sdk.profile` in
  `plugin.yaml`, the detected SDK's version, or the newest bundled
  profile).
- `registry.py`, `_registry_probe.py`: the ids and names that
  `init_extraction()` registers at run time, read in a child process.
- `headercheck.py`: checks a profile against real mmt-dpi headers (run in
  CI per bundled profile).

## The CLI contract

`cli.py` dispatches to the commands of `commands/`. Each command declares
its `exit_codes` and ships its `result` schema as
`src/mmt_plugin/schemas/cli/v1/<command>.json`. The shared pieces are
`exitcodes.py` (the exit classes), `diagnostics.py` (`CODES`, every
diagnostic code), `envelope.py` (the `--json` envelope) and `ui/` (the
styled terminal output). The full contract is
[`docs/design/cli.md`](design/cli.md), with its own module table in
[section 13](design/cli.md#13-where-it-is-implemented).

## Captures

- `pcap/` (`reader.py`, `layers.py`, `streams.py`, `skeleton.py`,
  `tshark.py`): reads pcap and pcapng without dependencies, slices the
  payloads under a parent, orders TCP streams and proposes a field skeleton
  and packet tests for `mmt-plugin scaffold`.
- `capture/` (`runner.py`, `templates/runner.c.j2`): the C runner that
  `mmt-plugin run` streams a capture through, with mmt-dpi's whole stack.

## The agent layer

- `skills/mmt-plugin-generator/`: the agent skill.
  [`SKILL.md`](../skills/mmt-plugin-generator/SKILL.md) gives the commands
  and the loop, `references/contract.md` the action for every exit class
  and diagnostic code, and `evals/run_evals.py` runs the skill's blocks on
  scripted cases.
- `src/mmt_plugin_agent/`: the headless agent. `graph.py` builds the
  LangGraph graph, `backend.py` and `policy.py` the shell and file policy
  (no `sudo`, no `/opt/mmt`, writes only in the work folder),
  `questions.py` the `ask_user` tool and `evals.py` the model evals. See
  [`docs/agent-api.md`](agent-api.md).

## Where to change what

| Change | Where |
|---|---|
| A `plugin.yaml` key | `schemas/model/v1/plugin.json`, `pluginyaml/load.py`, `semantics/`, `codegen/` templates; regenerate `docs/model-reference.md` |
| A command or a flag | `commands/`, its `schemas/cli/v1/<command>.json`, `docs/user-guide.md`, the skill's `references/contract.md` |
| A diagnostic code | `diagnostics.py` (`CODES`), the skill's `references/contract.md` |
| A new mmt-dpi version | `sdk/profiles/`, `schemas/sdk/v1/profile.json` if the format changes, the CI matrix |
| Generated C | `codegen/templates/`; regenerate the goldens and the examples, and add a row to [`docs/behaviour-changes.md`](behaviour-changes.md) when it changes what the Java tool did |

[`docs/development.md`](development.md) has the commands to regenerate
and check each of these.
