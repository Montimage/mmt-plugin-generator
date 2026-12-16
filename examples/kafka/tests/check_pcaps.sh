#!/usr/bin/env bash
# Synthetic-capture check of examples/kafka (issue #193).
#
# Usage: MMT_BASE=<private mmt-dpi prefix> bash examples/kafka/tests/check_pcaps.sh
#
# Needs a C compiler and the libpcap headers (pcap_eval.py). When tshark is
# not on PATH the differential comparisons are skipped and only the
# reproducibility check runs. The captures are regenerated in a temporary
# directory and compared with the committed ones before the evaluations run.
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
PROJECT="$REPO_ROOT/examples/kafka"
MMT_BASE="${MMT_BASE:-}"
PCAP_EVAL="$REPO_ROOT/skills/mmt-plugin-generator/scripts/pcap_eval.py"

fail() { echo "FAIL: $*"; exit 1; }
[ -n "$MMT_BASE" ] || fail "set MMT_BASE to a private mmt-dpi prefix"
[ -f "$MMT_BASE/dpi/include/mmt_core.h" ] || fail "$MMT_BASE is not an mmt-dpi prefix"

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

python3 "$PROJECT/tests/make_pcaps.py" "$WORK/pcaps" >/dev/null
for cap in kafka-produce-fetch-metadata.pcap kafka-error-response.pcap \
    negative-controls.pcap; do
    cmp "$WORK/pcaps/$cap" "$PROJECT/tests/pcaps/$cap" \
        || fail "tests/pcaps/$cap is not what tests/make_pcaps.py generates"
done
echo "PASS: committed captures are byte-for-byte what make_pcaps.py generates"

uv run --project "$REPO_ROOT" mmt-plugin -C "$PROJECT" build --sdk "$MMT_BASE" >/dev/null \
    || fail "mmt-plugin build"
PLUGIN="$PROJECT/build/mmtp_kafka_example.so"
[ -f "$PLUGIN" ] || fail "$PLUGIN missing after build"

if ! command -v tshark >/dev/null 2>&1; then
    echo "SKIP: tshark is not on PATH, the differential comparisons did not run"
    exit 0
fi

python3 "$PCAP_EVAL" --sdk "$MMT_BASE" --plugin "$PLUGIN" \
    --label kafka_example --parent tcp:dport=29092 \
    --capture "$PROJECT/tests/pcaps/kafka-produce-fetch-metadata.pcap" --out "$WORK/eval-kafka" \
    --decode-as tcp.port==29092,kafka \
    --field api_key=kafka.api_key \
    --field api_version=kafka.api_version \
    --field correlation_id=kafka.correlation_id \
    --field client_id=kafka.client_id \
    --field frame_length=kafka.len \
    --synthetic >/dev/null || fail "Produce/Fetch/Metadata capture evaluation (see $WORK/eval-kafka when retained for debugging)"
echo "PASS: Produce/Fetch/Metadata capture agrees with tshark"

python3 "$PCAP_EVAL" --sdk "$MMT_BASE" --plugin "$PLUGIN" \
    --label kafka_example --parent tcp:dport=29092 \
    --capture "$PROJECT/tests/pcaps/kafka-error-response.pcap" --out "$WORK/eval-error" \
    --decode-as tcp.port==29092,kafka \
    --field api_key=kafka.api_key \
    --field correlation_id=kafka.correlation_id \
    --field error_code=kafka.error \
    --synthetic >/dev/null || fail "error-response capture evaluation"
echo "PASS: error-response capture agrees with tshark"

python3 "$PCAP_EVAL" --sdk "$MMT_BASE" --plugin "$PLUGIN" \
    --label kafka_example --parent tcp:dport=29092 \
    --capture "$PROJECT/tests/pcaps/negative-controls.pcap" --out "$WORK/eval-negative" \
    --expect-filter 'kafka' --scope-filter 'tcp.port == 29092' \
    --decode-as tcp.port==29092,kafka \
    --synthetic >/dev/null || fail "negative-control evaluation"
echo "PASS: no HTTP, SSH, TLS, Modbus, MQTT or Kafka-shaped packet is classified as Kafka"
