# Development

How to set up a checkout, run the checks CI runs, and regenerate the
checked-in output. [`CONTRIBUTING.md`](../CONTRIBUTING.md) has the pull
request rules, [`architecture.md`](architecture.md) the layout of the
code, and [`AGENTS.md`](../AGENTS.md#commands) the full list of commands.

## Requirements

- [uv](https://docs.astral.sh/uv/) (CI pins 0.12.10).
- Python 3.10 or newer; `.python-version` picks 3.12, as in the build
  container. The `agent` extra needs 3.11 or newer.
- gcc or clang, for anything that compiles a plugin.
- Linux for anything that compiles or loads against mmt-dpi: mmt-dpi does
  not support macOS. On another host, use the container
  (`make test-container`, docker or podman).

The pure-Python checks (ruff, mypy, the unit tests without an SDK, the docs
tests) run on any host.

## Set up and run the checks

```sh
uv sync
uv run ruff check
uv run ruff format --check
uv run mypy
uv run pytest
uv run mmt-plugin --version
```

CI runs these on Python 3.10, 3.12 and 3.14 and fails if `uv.lock` is out
of date: commit the updated `uv.lock` with any dependency change.
`pyproject.toml` sets an `exclude-newer` date under `[tool.uv]`, so uv
resolves only releases older than it.

The agent package needs its extra and has its own mypy configuration:

```sh
uv sync --extra agent
uv run mypy --config-file mypy-agent.ini
uv run pytest tests/unit/agent
```

After any change under `tests/corpus/`, check the corpus (Python 3.8+, no
dependencies):

```sh
python3 tests/corpus/validate.py
```

## A private mmt-dpi prefix

The SDK suites need an mmt-dpi prefix. Never use `sudo` and never write to
`/opt/mmt`: extract the published package into a directory of your own, on
Linux (`<dir>` absolute):

```sh
deb="$(bash tests/fetch_mmt_dpi_package.sh <download dir>)"
dpkg-deb -x "$deb" <dir>
for l in <dir>/opt/mmt/dpi/lib/*.so; do ln -sfn "$(basename "$(readlink "$l")")" "$l"; done
```

`tests/fetch_mmt_dpi_package.sh` downloads the package from its GitHub
Release and verifies it against a pinned `SHA256SUMS` hash; it never
installs anything. The loop makes the package's absolute `/opt/mmt/...`
library links relative, so the prefix links on its own. The prefix is then
`<dir>/opt/mmt`.

## SDK suites

The tests that compile, load or run a plugin skip unless `MMT_GOLDEN_SDK`
names a prefix; `MMT_GOLDEN_CC` picks the compiler:

```sh
MMT_GOLDEN_SDK=<dir>/opt/mmt MMT_GOLDEN_CC=gcc uv run pytest tests/unit/generate/test_compile.py
MMT_GOLDEN_SDK=<dir>/opt/mmt MMT_GOLDEN_CC=gcc uv run pytest tests/unit/build/test_sdk.py
MMT_GOLDEN_SDK=<dir>/opt/mmt MMT_GOLDEN_CC=gcc uv run pytest tests/unit/packettest/test_sdk.py
MMT_GOLDEN_SDK=<dir>/opt/mmt MMT_GOLDEN_CC=gcc uv run pytest tests/unit/examples/test_sdk.py
```

The same variables enable the other `test_sdk.py` files (`init`,
`install`, `pluginyaml`, `scaffold`, `run`, `ocip`, `skill`) and
`tests/unit/test_sdk_registry.py`. Three more variables turn skips into
failures or enable slow blocks:

- `MMT_REQUIRE_TSHARK=1`: the `scaffold --tshark` and `pcap_eval.py`
  tests fail instead of skipping when tshark is missing.
- `MMT_REQUIRE_SHELLS=1`: the zsh and fish completion tests fail instead of
  skipping.
- `MMT_DOCS_INSTALL=1`: `tests/unit/docs/test_commands.py` also runs the
  docs' `install` blocks (`uv tool install` into a sandbox).

Check a bundled SDK profile against the prefix's headers:

```sh
uv run python -m mmt_plugin.sdk.headercheck --sdk <dir>/opt/mmt --cc gcc
```

## The build and test container

From the `Makefile` (docker by default, `CONTAINER=podman` also works):

- `make container`: build the pinned build and test image.
- `make test-container`: build it, then run `tests/check_ndn_plugin.sh`
  inside.
- `make release-image`: build this checkout's wheel into `dist/`, then the
  release image with it ([`releasing.md`](releasing.md)).
- `make agent-image`: the same wheel, then the `mmt-plugin-agent` image
  with its extra ([`agent-api.md`](agent-api.md)).
- `make agent-run AGENT_ARGS='...'`: run the agent image on the current
  directory, mounted read-only at `/in`, with every `.env` and `.env.*`
  masked.

## Regenerating checked-in output

- Golden model dumps and golden C, after a parser or generator change:

  ```sh
  MMT_UPDATE_GOLDEN=1 uv run pytest tests/unit/pdl
  MMT_UPDATE_GOLDEN=1 uv run pytest tests/unit/generate
  ```

- `docs/model-reference.md`, after a change to
  `src/mmt_plugin/schemas/model/v1/plugin.json` (never edit the page by
  hand):

  ```sh
  uv run python -m mmt_plugin.pluginyaml.reference --write docs/model-reference.md
  ```

- The examples and `ocip-plugin/project`, after a generator change or a
  version bump: [`examples/README.md`](../examples/README.md#regenerating)
  says how.

Never edit `tests/java-output/`: it is the Java tool's frozen output, and
the tests check it against its `MANIFEST`.

## Docs rules

- `tests/unit/docs/test_links.py` checks every relative link and
  `#anchor` of every tracked `*.md`.
- In `README.md`, `docs/user-guide.md` and `docs/migration.md`, every
  fenced block has a language and every `sh` block a
  `<!-- doc:run no-sdk|sdk|install -->` or `<!-- doc:skip REASON -->`
  marker on the line before its fence; `tests/unit/docs/test_commands.py`
  runs the `doc:run` blocks. When you change a command, update them.
- `README.md` uses CRLF line endings; every other file keeps its own.
  Check with `cat -A` (or `od -c`) before and after editing.
- When `generate` changes what the Java tool did, add a row to
  [`behaviour-changes.md`](behaviour-changes.md).
- When a command, a flag or a diagnostic code changes, update the skill's
  [`references/contract.md`](../skills/mmt-plugin-generator/references/contract.md);
  `tests/unit/skill/test_evals.py` fails until every code has a row.

```sh
uv run pytest tests/unit/docs
```

## CI map

`.github/workflows/ci.yml`, on pull requests to `main` and pushes to
`main`:

- `shellcheck`: shellcheck on every tracked `*.sh`.
- `corpus`: `tests/corpus/validate.py`.
- `python`: ruff, mypy and pytest on Python 3.10, 3.12 and 3.14 (3.12 also
  with zsh and fish, `MMT_REQUIRE_SHELLS=1`).
- `agent`: the `agent` extra on 3.12: ruff, `mypy-agent.ini`,
  `tests/unit/agent`, `tests/unit/skill`, `tests/unit/docs`, then the
  agent image and its guard.
- `container`: `make test-container` on amd64 and arm64 (the NDN check).
- `sdk-profile`: `headercheck` and the run-time registry per bundled
  profile's mmt-dpi, amd64 and arm64.
- `generated-code`: `test_compile.py` and the SDK suites per mmt-dpi
  (v1.10.2, v1.11.0), compiler (gcc, clang) and arch, with tshark and
  `MMT_REQUIRE_TSHARK=1`.

`.github/workflows/release.yml`, a dry run on every pull request, push
to `main` and manual run: `build` (the release assets), `verify` (`uv tool install` of
the wheel and the sdist), `container` (the release image, amd64 and
arm64) and `image-dry-run` (its push to a local registry). The
`publish-github`, `publish-image` and `publish-pypi` jobs run only on a
pushed `v*` tag; see [`releasing.md`](releasing.md).

`.github/workflows/pages.yml`, on a push to `main` that changes `landing-page/`
or the workflow, and by manual dispatch: `build` (uploads
`landing-page/`, a static site whose one script, `assets/copy.js`, adds
the docs page's Copy buttons) and `deploy` (the only job
that can write to GitHub Pages; needs Settings > Pages > Source: GitHub
Actions). Every action is pinned to its tag's commit.
