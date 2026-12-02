Closes #

## What and why

<!-- What this change does and why. -->

## Checklist

- [ ] Branched from `origin/main`; the base is `main`.
- [ ] `uv run ruff check`, `uv run ruff format --check`, `uv run mypy` and
      `uv run pytest` pass.
- [ ] Tests added or updated in `tests/unit/`.
- [ ] `CHANGELOG.md` has an `[Unreleased]` entry for a user-visible change.
- [ ] Docs updated: the command blocks of `docs/user-guide.md`, `AGENTS.md`,
      and the skill's `references/contract.md` for a new command, flag or
      diagnostic code.
- [ ] The examples and `ocip-plugin/project` regenerated after a generator
      change.
- [ ] Each file's line endings kept (`README.md` uses CRLF).
- [ ] No `Co-Authored-By` trailers and no "Generated with" footers.

A pull request is merged after an independent review and green CI, as a
squash merge with a hand-written message.
