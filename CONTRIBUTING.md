# Contributing

## Pull requests target `main`

Open every pull request against the `main` branch:

1. Fork your branch from `origin/main`.
2. Open the PR with base `main`.
3. A PR is merged after an independent review and green CI, as a squash merge
   with a hand-written message.

Releases are tagged on `main` ([docs/releasing.md](docs/releasing.md)).

Commit messages and PR bodies must not carry AI co-author trailers or
"Generated with" footers.

## Python package

The Python rewrite (`pyproject.toml`, `src/`, `tests/unit/`) uses
[uv](https://docs.astral.sh/uv/). Set up and check it with:

```sh
uv sync
uv run ruff check
uv run ruff format --check
uv run mypy
uv run pytest
uv run mmt-plugin --version
```

CI runs the same commands on Python 3.10, 3.12 and 3.14 and fails if
`uv.lock` is out of date.

[docs/development.md](docs/development.md) covers the rest of the setup
(a private mmt-dpi prefix, the SDK suites, regenerating goldens and
examples, the CI jobs), [docs/architecture.md](docs/architecture.md) how
the code is laid out, and `AGENTS.md` every build and test command.

## Reporting issues

Use the issue forms (bug report, feature request). For a bug, include:

- the output of `mmt-plugin --version --json`;
- the mmt-dpi version or SDK profile, and how mmt-dpi was installed;
- the OS, the architecture and the Python version;
- the failing command and its `--json` envelope;
- the model (`plugin.yaml` or PDL v1), or a minimal one that shows the
  problem.

Report security vulnerabilities as [SECURITY.md](SECURITY.md) says, never
in a public issue.

## Commit messages

Use [Conventional Commits](https://www.conventionalcommits.org/), as the
history does: `feat(scope): ...`, `fix: ...`, `docs: ...`, `chore: ...`,
`ci: ...`. The squash merge's message is written by hand. No AI co-author
trailers and no "Generated with" footers.

## What a change must include

- Tests in `tests/unit/` for the new or changed behaviour.
- A `CHANGELOG.md` entry under `[Unreleased]` for a user-visible change.
- The docs updated: the user guide's command blocks, `AGENTS.md`, and the
  skill's `references/contract.md` for a new command, flag or diagnostic
  code.
- The examples and `ocip-plugin/project` regenerated after a generator
  change (`examples/README.md`, "Regenerating").
- Each file's line endings kept: `README.md` uses CRLF.

## Code of conduct

This project follows the [code of conduct](CODE_OF_CONDUCT.md); by taking
part you agree to it.
