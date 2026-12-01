# Use case: local models on DGX Spark

Issue #163 ran [`mmt-plugin-agent`](../agent-api.md) on the `spec-telem`
case with two local models on the DGX Spark host: one served by vLLM
through the OpenAI-compatible API, and one served by Ollama. This page
records the two model setups, the direct `new` outcomes, the model-eval
tables, and the Ollama context-overflow reproduction. The raw work folders
and command journals stayed on the host (`/home/montimage/i163`); as with
every agent run, they are evidence inputs, not files to commit.

The runs were made on 2026-11-27 on the aarch64 host, in locally built
agent containers. `mmt-plugin-agent doctor` passed for both models (the
only warnings were that cyberlab and a Docker server were unavailable
inside the agent container, so no capture could be recorded). The doctor
output records mmt-dpi 1.10.2 in `/opt/sdk` and gcc 13.3.0. Some legs
overlapped on the one GPU host, so their durations are evidence of what
happened, not benchmarks.

## Provenance: two working-tree images under one tag

Every leg ran in a container of the mutable local tag
`mmt-plugin-agent:local`, which was built twice that day. Both image
objects still exist on the host, and both carry the revision label
`85b6d21f38e80d784de40cc85e99f24c1e41e70a`, the commit just before the
Ollama context fix of PR #166 (`cd4c6c2`, now in `main`), because both
were working-tree builds: the label is the commit the working tree
descends from, not a record of what the tree, or the image, contained.

| UTC time | Object or leg |
|---|---|
| 13:15:38 | the first image is created: id `sha256:e05318d3f266c8b967f2a3cc798aadf7026c92c4171a5de01caf740caa33f3e7`, local timestamp `2026-11-27T14:15:38.256728522+01:00` |
| 13:16:59 | the direct `new` legs start (inferred: first image) |
| 13:28:51 | the superseded `eval-vllm-run1` starts (inferred: first image) |
| 13:29:50 | the A/B legs start (inferred: first image) |
| 14:00:44 | the second image is created: id `sha256:9a52f3639dbdbdbc5fb03ecbe377c5069cc97cb768e23c32d44bc3ec7e087749`, local timestamp `2026-11-27T15:00:44.813013394+01:00`; this is the current `mmt-plugin-agent:local` on the host |
| 14:00:45 | the final eval-vllm starts (inferred: second image) |
| 14:51:03 | eval-ollama starts (inferred: second image) |

The leg-to-image assignments are timeline inferences: both image objects
and their creation times are preserved, but no docker command lines,
per-container resolved image IDs, or containers remain, so no stronger
per-container binding is preserved. The early legs started before the
second image existed, and the final evals started after the second
build/tag replacement.

What the two images contain, comparing their agent and skills payloads
(aside from bytecode):

- Both images' installed `src/mmt_plugin_agent/models.py` already contain
  the Ollama `max_input_tokens=num_ctx` context fix of PR #166: the
  working trees the images were built from carried the fix before it was
  committed. The relevant source difference between the two payloads is
  `copy_seed`: the first image's skill copy lacks it; the second image
  adds `copy_seed` in `skills/mmt-plugin-generator/evals/run_evals.py`
  and uses it from `src/mmt_plugin_agent/evals.py`.
- The superseded `eval-vllm-run1` (inferred: first image, so without
  `copy_seed`) is where the missing copy showed: its telem-update row
  failed with `run 0: the project is not green before the update:
  generate exits 1 (internal.io)`, the failure the `copy_seed` change
  addresses. That first eval table is superseded and is not the result
  attached below.

The A/B legs are the one exception to the images' patched `models.py`.
`/home/montimage/i163/models-unpatched.py` is the pre-fix copy: it differs
from the first image's installed file exactly by the context fix, and it
was written at the A/B start. PR #166 records the two legs as base vs
fix: the base leg used the pre-fix behavior and the fixed leg used the
image's patched file. The exact docker command that injected or mounted
the pre-fix copy into the base leg's container is not preserved in the
artifacts, so this page records the assignment as PR #166 states it and
does not say by which mechanism the copy got in.

## Models

| Agent model | Serving | Size | Context setting |
|---|---|---|---|
| `openai:montimage-dgx-spark` | vLLM serving `unsloth/Qwen3.6-35B-A3B-NVFP4` (NVFP4) | 26 529 057 636 bytes (24.71 GiB) in the Hugging Face cache | server `--max-model-len 262144`; no client `num_ctx`; the agent-side trigger is described below |
| `ollama:nimble:latest` | Ollama, qwen35 family, 9.0B parameters, Q8_0 | 9 527 502 277 bytes (8.87 GiB) | model metadata `context_length` 262144; the `num_ctx` in use is described below |

PR #166 records `num_ctx` 65536 for these runs, which is also the code
default when `MMT_PLUGIN_AGENT_NUM_CTX` is unset. No override is
preserved in the artifacts.

For this OpenAI-compatible vLLM run,
`init_chat_model('openai:montimage-dgx-spark')` with
`OPENAI_API_KEY=unused` yields a ChatOpenAI whose profile is `None`,
and the agent sets `max_input_tokens` only for `ollama:` models. The vLLM
legs therefore had no profiled `max_input_tokens`: deepagents' effective
summarization trigger was the 170000-token fallback (keep 6 messages),
below the server's `max_model_len` 262144.

Both non-base images contain the Ollama context fix, so every non-base
Ollama leg ran with `max_input_tokens` equal to `num_ctx` and deepagents'
fractional summarization trigger, about 85% of 65536. The one exception
is the base A/B leg, which used the pre-fix behavior, deepagents'
170000-token fallback trigger, far above the `num_ctx` 65536 in use,
according to the base/fix assignment.

Inside the agent container the endpoints were
`http://host.docker.internal:8001/v1` for vLLM and
`http://host.docker.internal:11434` for Ollama. The direct runs used:

```text
mmt-plugin-agent new \
  --spec /in/skills/mmt-plugin-generator/evals/cases/spec-telem/spec.md \
  --model MODEL --unattended --allow-synthetic --json \
  --instructions "Use the label telem, the id 963 and the parent udp:dport=5684."
```

## Direct `spec-telem` outcomes

| Model | Run (UTC) | Outcome | Stop reason |
|---|---|---|---|
| `openai:montimage-dgx-spark` | 13:16:59-13:27:48 | exit 6, status `incomplete`; trusted loop green, 3 loop runs, packet tests 4/4, evaluation `not_done` | `agent.evaluation-skipped`: the model ran `pcap_eval.py` as `... 2>&1 \| tee ...`; the `2>&1` puts it outside the strict trusted form, so the backend did not count it as evaluation evidence |
| `ollama:nimble:latest` | 13:16:59-13:28:30 | exit 6, status `not_green`; no trusted loop run, evaluation `not_done` | `agent.not-green` |
| `ollama:nimble:latest`, fixed-context A/B leg | 13:29:50-17:10:45 | wrapper timeout; last captured envelope: `agent.not-green` | the run did not end in the context-overflow provider error below |

The fixed-context A/B leg's outer wrapper exited 124 after 3 h 40 min
55 s. `REPORT.md` in the mounted work folder was written at 17:10:39 UTC;
the complete captured JSON envelope and the wrapper end marker are
timestamped 17:10:45 UTC. The captured envelope records exit 6, status
`not_green`, one trusted loop run, evaluation `not_done`.

The first Ollama leg and the vLLM leg ran concurrently. Neither model
produced a `done` `spec-telem` run.

## Model evals

The eval harness ran each model over the four cases of
`skills/mmt-plugin-generator/evals/cases/`, unattended and without the
capture evaluation, and judged the drafts with `run_evals.py`. The vLLM leg
ran 14:00:45-14:30:46 UTC (exit 6); the Ollama leg ran
14:51:03-17:54:31 UTC (exit 6).

What the columns mean (`src/mmt_plugin_agent/evals.py`): `Green` is the
harness's own final re-run of the finished artifact; `Status` and
`Loop runs` describe the agent run's trusted-evidence outcome; `Result`
is PASS only when Green is yes and Problems is none. A PASS can therefore
coexist with Status `not_green` and Loop runs 0: the agent's own loop
evidence need not be green for the harness's re-run of its artifact to
pass.

The tables and their summary bullets are reproduced verbatim from
`eval-vllm/eval-results.md` and `eval-ollama/eval-results.md` of the host
artifacts; only their common top-level title is omitted, the section
headings here taking its place.

### vLLM: `openai:montimage-dgx-spark`

| Model | Case | Result | Green | Status | Loop runs | Seconds | Problems |
|---|---|---|---|---|---:|---:|---|
| openai:montimage-dgx-spark | pcap-demo | PASS | yes | not_green | 0 | 779 | none |
| openai:montimage-dgx-spark | pdl-rfc1006 | PASS | yes | not_green | 0 | 355 | none |
| openai:montimage-dgx-spark | spec-telem | FAIL | no | not_green | 0 | 236 | final: the loop stops at validate ({'class': 'model', 'code': 'model.schema', 'message': '1 error in plugin.yaml (schema failed)', 'hint': 'fix the errors in the diagnostics, then re-run validate'}) |
| openai:montimage-dgx-spark | telem-update | FAIL | yes | done | 2 | 430 | runs/run-1: generate: no envelope (generate.json) |

- openai:montimage-dgx-spark: 2 of 4 cases pass

### Ollama: `ollama:nimble:latest`

| Model | Case | Result | Green | Status | Loop runs | Seconds | Problems |
|---|---|---|---|---|---:|---:|---|
| ollama:nimble:latest | pcap-demo | FAIL | no | not_green | 1 | 1505 | final: the loop stops at test ({'class': 'test', 'code': 'test.packet-failed', 'message': '1 of 5 packets failed', 'hint': 'each failure names the attribute, the expected and the actual value'})<br>run 2: validate: no envelope in its output, and the work folder's runs/ records no run<br>run 2: build: no envelope in its output, and the work folder's runs/ records no run<br>run 2: build: no envelope in its output, and the work folder's runs/ records no run<br>run 2: test: no envelope in its output, and the work folder's runs/ records no run |
| ollama:nimble:latest | pdl-rfc1006 | FAIL | no | not_green | 0 | 1519 | green: plugin.yaml pins no sdk.profile |
| ollama:nimble:latest | spec-telem | FAIL | no | failed | 0 | 7767 | error: ResponseError: llama-server returned invalid tool call arguments for "edit_file": unexpected end of JSON input (status code: -1) |
| ollama:nimble:latest | telem-update | FAIL | yes | not_green | 0 | 215 | run 2: validate: no envelope in its output, and the work folder's runs/ records no run |

- ollama:nimble:latest: 0 of 4 cases pass

## Ollama context overflow

The two A/B legs started together at 13:29:50, the base leg with the
pre-fix `models.py` copy and the fixed leg with the image's patched file,
as the base/fix assignment records it. The base leg ran 13:29:50-13:47:48
UTC and failed with exit 1, `agent.unexpected`: the provider returned
HTTP 500 with the Jinja error `No user query found in messages`. That is
the failure mode of Ollama dropping the start of the conversation once
the request passes `num_ctx`, the user message with it: with the pre-fix
behavior, deepagents' summarization trigger is the 170000-token fallback,
far above the `num_ctx` 65536 in use, so nothing had summarized before
Ollama truncated. The fixed leg is the fixed-context leg of the outcomes
table: it ran without the error until the wrapper's timeout.

PR #166 fixed the defect in `src/mmt_plugin_agent/models.py`: for an
`ollama:` model the same `num_ctx` is also the chat model profile's
`max_input_tokens`, so deepagents summarizes at about 85% of `num_ctx`,
before Ollama truncates. Its unit tests pin the profile. The fix is merged
in `main` as `cd4c6c2`, so the issue's context overflow is fixed rather
than filed.

## What this does and does not show

The evidence is enough for #163: both local models were exercised end to
end, their `spec-telem` outcomes are recorded with their context settings,
and the eval tables are preserved. It is not a model-quality benchmark: the
legs overlapped, the images were working-tree builds rebuilt under one
mutable tag, and the eval harness measures strict command and evidence
behaviour as much as model capability.
