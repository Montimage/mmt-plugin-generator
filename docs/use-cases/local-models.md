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
output records mmt-dpi 1.10.2 in `/opt/sdk` and gcc 13.3.0. The recorded
image was a working-tree build, not a release: its revision label is
`85b6d21f38e80d784de40cc85e99f24c1e41e70a`, the commit just before
the Ollama context fix of PR #166 (`cd4c6c2`, now in `dev`). A working
tree can carry uncommitted changes, and a local image name can be
rebuilt, so neither the label nor the name says what every leg really
contained. Some legs overlapped on the one GPU host, so their durations
are evidence of what happened, not benchmarks.

The decisive image timeline is:

| UTC time | Object or leg | Provenance |
|---|---|---|
| 13:16:59 | the direct `new` legs start | before the recorded image build |
| 13:29:50 | the A/B legs start | before the recorded image build |
| 14:00:44.813013394 | the current `mmt-plugin-agent:local` on the host is created; local timestamp `2026-11-27T15:00:44.813013394+01:00` | image id `sha256:9a52f3639dbdbdbc5fb03ecbe377c5069cc97cb768e23c32d44bc3ec7e087749`, revision label `85b6d21f38e80d784de40cc85e99f24c1e41e70a` |
| 14:00:45 | eval-vllm starts | after the recorded image build |
| 14:51:03 | eval-ollama starts | after the recorded image build |

Each pre-rebuild leg used an earlier image under the same local name
(`mmt-plugin-agent:local`); the exact contents of that image are not
preserved in the artifacts. The fixed/unfixed assignment of the A/B legs
below is as PR #166 records it. The eval legs started after the recorded
build, and this page does not infer what that earlier image contained.

## Models

| Agent model | Serving | Size | Context setting |
|---|---|---|---|
| `openai:montimage-dgx-spark` | vLLM serving `unsloth/Qwen3.6-35B-A3B-NVFP4` (NVFP4) | 26 529 057 636 bytes (24.71 GiB) in the Hugging Face cache | server `--max-model-len 262144`; no client `num_ctx`; the agent-side trigger is described below |
| `ollama:nimble:latest` | Ollama, qwen35 family, 9.0B parameters, Q8_0 | 9 527 502 277 bytes (8.87 GiB) | model metadata `context_length` 262144; the harness ran with `num_ctx` 65536 |

For this OpenAI-compatible vLLM run,
`init_chat_model('openai:montimage-dgx-spark')` with
`OPENAI_API_KEY=unused` yields a ChatOpenAI whose profile is `None`,
and the agent sets `max_input_tokens` only for `ollama:` models. This run
therefore had no profiled `max_input_tokens`: deepagents' effective
summarization trigger was the 170000-token fallback (keep 6 messages),
below the server's `max_model_len` 262144.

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
| `ollama:nimble:latest`, fixed-context A/B leg | 13:29:50-17:10:45 | the wrapper hit its timeout, exit 124, after 3 h 40 min 55 s; the captured JSON records exit 6, status `not_green`, one trusted loop run, evaluation `not_done` | `agent.not-green`; the run did not end in the context-overflow provider error below |

The first Ollama leg and the vLLM leg ran concurrently. Neither model
produced a `done` `spec-telem` run.

## Model evals

The eval harness ran each model over the four cases of
`skills/mmt-plugin-generator/evals/cases/`, unattended and without the
capture evaluation, and judged the drafts with `run_evals.py`. The vLLM leg
ran 14:00:45-14:30:46 UTC (exit 6); the Ollama leg ran
14:51:03-17:54:31 UTC (exit 6). The tables below are concise
transcriptions of the tables it wrote, not byte-verbatim copies: long
diagnostics are shortened to stable codes or messages.
The original Markdown files stayed with the host artifacts; the rows
preserve every case, verdict, status, loop count, duration and pass count.

### vLLM: `openai:montimage-dgx-spark`

| Model | Case | Result | Green | Status | Loop runs | Seconds | Problems |
|---|---|---|---|---|---:|---:|---|
| openai:montimage-dgx-spark | pcap-demo | PASS | yes | not_green | 0 | 779 | none |
| openai:montimage-dgx-spark | pdl-rfc1006 | PASS | yes | not_green | 0 | 355 | none |
| openai:montimage-dgx-spark | spec-telem | FAIL | no | not_green | 0 | 236 | final: the loop stops at validate (`model.schema`: `1 error in plugin.yaml (schema failed)`) |
| openai:montimage-dgx-spark | telem-update | FAIL | yes | done | 2 | 430 | runs/run-1: generate: no envelope (generate.json) |

- `openai:montimage-dgx-spark`: 2 of 4 cases pass

### Ollama: `ollama:nimble:latest`

| Model | Case | Result | Green | Status | Loop runs | Seconds | Problems |
|---|---|---|---|---|---:|---:|---|
| ollama:nimble:latest | pcap-demo | FAIL | no | not_green | 1 | 1505 | final: the loop stops at test (`test.packet-failed`: `1 of 5 packets failed`); run 2 also missed validate, build and test envelopes |
| ollama:nimble:latest | pdl-rfc1006 | FAIL | no | not_green | 0 | 1519 | green: plugin.yaml pins no sdk.profile |
| ollama:nimble:latest | spec-telem | FAIL | no | failed | 0 | 7767 | error: `llama-server returned invalid tool call arguments for "edit_file": unexpected end of JSON input` |
| ollama:nimble:latest | telem-update | FAIL | yes | not_green | 0 | 215 | run 2: validate: no envelope in its output, and the work folder's runs/ records no run |

- `ollama:nimble:latest`: 0 of 4 cases pass

## Ollama context overflow

The two A/B legs started together at 13:29:50, one without the context
fix and one with it. The leg without the fix ran 13:29:50-13:47:48 UTC
and failed with exit 1, `agent.unexpected`: the provider returned HTTP 500
with the Jinja error `No user query found in messages`. That is the
failure mode of Ollama dropping the start of the conversation once the
request passes `num_ctx`, the user message with it: deepagents' default
summarization threshold is 170000 tokens, far above the `num_ctx` 65536
in use, so nothing had summarized before Ollama truncated. The leg with
the fix is the fixed-context leg of the outcomes table: it ran without
the error until the wrapper's timeout.

PR #166 fixed the defect in `src/mmt_plugin_agent/models.py`: for an
`ollama:` model the same `num_ctx` is also the chat model profile's
`max_input_tokens`, so deepagents summarizes at about 85% of `num_ctx`,
before Ollama truncates. Its unit tests pin the profile. The fix is merged
in `dev` as `cd4c6c2`, so the issue's context overflow is fixed rather
than filed.

## What this does and does not show

The evidence is enough for #163: both local models were exercised end to
end, their `spec-telem` outcomes are recorded with their context settings,
and the eval tables are preserved. It is not a model-quality benchmark: the
legs overlapped, the image was a working-tree build, and the eval harness
measures strict command and evidence behaviour as much as model capability.
