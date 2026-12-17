#!/usr/bin/env bash
# Synthetic and recorded-capture check of examples/kafka (issues #193, #201).
#
# Usage: MMT_BASE=<private mmt-dpi prefix> bash examples/kafka/tests/check_pcaps.sh
#
# Needs a C compiler, the libpcap headers (pcap_eval.py) and tshark on
# PATH: the differential comparisons are the check, so the script fails
# when tshark is absent rather than skipping them (as
# examples/postgresql's check does). The synthetic captures are regenerated
# in a temporary directory and compared with the committed ones before the
# evaluations run; the recorded capture is checked against its manifest,
# then only its supported-api frames are field-compared with tshark.
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
PROJECT="$REPO_ROOT/examples/kafka"
MMT_BASE="${MMT_BASE:-}"
PCAP_EVAL="$REPO_ROOT/skills/mmt-plugin-generator/scripts/pcap_eval.py"
SUPPORTED_KEYS="0,1,3,8,9,10,11,12,13,14,18"

fail() { echo "FAIL: $*"; exit 1; }
[ -n "$MMT_BASE" ] || fail "set MMT_BASE to a private mmt-dpi prefix"
[ -f "$MMT_BASE/dpi/include/mmt_core.h" ] || fail "$MMT_BASE is not an mmt-dpi prefix"

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

python3 "$PROJECT/tests/make_pcaps.py" "$WORK/pcaps" >/dev/null
for cap in kafka-produce-fetch-metadata.pcap kafka-consumer-group.pcap \
    kafka-error-response.pcap negative-controls.pcap; do
    cmp "$WORK/pcaps/$cap" "$PROJECT/tests/pcaps/$cap" \
        || fail "tests/pcaps/$cap is not what tests/make_pcaps.py generates"
done
echo "PASS: committed captures are byte-for-byte what make_pcaps.py generates"

uv run --project "$REPO_ROOT" mmt-plugin -C "$PROJECT" build --sdk "$MMT_BASE" >/dev/null \
    || fail "mmt-plugin build"
PLUGIN="$PROJECT/build/mmtp_kafka_example.so"
[ -f "$PLUGIN" ] || fail "$PLUGIN missing after build"

if ! command -v tshark >/dev/null 2>&1; then
    fail "tshark is not on PATH: the differential comparisons are the check"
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
    --capture "$PROJECT/tests/pcaps/kafka-consumer-group.pcap" --out "$WORK/eval-group" \
    --decode-as tcp.port==29092,kafka \
    --field api_key=kafka.api_key \
    --field api_version=kafka.api_version \
    --field correlation_id=kafka.correlation_id \
    --field client_id=kafka.client_id \
    --field frame_length=kafka.len \
    --synthetic >/dev/null || fail "consumer-group capture evaluation (see $WORK/eval-group when retained for debugging)"
echo "PASS: flexible consumer-group capture agrees with tshark"

python3 "$PROJECT/tests/check_tshark_fields.py" \
    "$PROJECT/tests/pcaps/kafka-produce-fetch-metadata.pcap" "$WORK/eval-kafka" \
    || fail "Produce/Fetch/Metadata field-by-field check"
python3 "$PROJECT/tests/check_tshark_fields.py" \
    "$PROJECT/tests/pcaps/kafka-error-response.pcap" "$WORK/eval-error" \
    || fail "error-response field-by-field check"
python3 "$PROJECT/tests/check_tshark_fields.py" \
    "$PROJECT/tests/pcaps/kafka-consumer-group.pcap" "$WORK/eval-group" \
    --tolerate api_key=15 --tolerate error_code=15 \
    || fail "consumer-group field-by-field check"
echo "PASS: no malformed Kafka frame; compared request and response fields match tshark"

python3 "$PCAP_EVAL" --sdk "$MMT_BASE" --plugin "$PLUGIN" \
    --label kafka_example --parent tcp:dport=29092 \
    --capture "$PROJECT/tests/pcaps/negative-controls.pcap" --out "$WORK/eval-negative" \
    --expect-filter 'kafka && tcp.port == 29092' --scope-filter 'tcp.port == 29092' \
    --decode-as tcp.port==29092,kafka \
    --synthetic >/dev/null || fail "negative-control evaluation"
echo "PASS: no HTTP, SSH, TLS, Modbus, MQTT or Kafka-shaped packet is classified as Kafka"

# The recorded lab capture: hash/provenance validation, the required api
# keys and error 3 per tshark, then the plugin's classification and common
# header fields against tshark. Error codes are not compared in this generic
# pass: responses of the unsupported ListOffsets, InitProducerId and
# OffsetForLeaderEpoch APIs have no plugin layout. The field-by-field check
# below filters those APIs out dynamically and compares every in-scope
# response error code exactly.
python3 "$PROJECT/tests/validate_recorded.py" "$PROJECT/tests/recorded" \
    || fail "recorded-capture manifest and content validation"
python3 "$PCAP_EVAL" --sdk "$MMT_BASE" --plugin "$PLUGIN" \
    --label kafka_example --parent tcp:dport=9092 \
    --capture "$PROJECT/tests/recorded/kafka-lab.pcap" --out "$WORK/eval-recorded" \
    --decode-as tcp.port==9092,kafka \
    --field api_key=kafka.api_key \
    --field api_version=kafka.api_version \
    --field correlation_id=kafka.correlation_id \
    --field client_id=kafka.client_id \
    --field frame_length=kafka.len \
    >/dev/null || fail "recorded-capture evaluation (see $WORK/eval-recorded when retained for debugging)"
python3 "$PROJECT/tests/check_tshark_fields.py" \
    "$PROJECT/tests/recorded/kafka-lab.pcap" "$WORK/eval-recorded" \
    --port 9092 --supported-keys "$SUPPORTED_KEYS" \
    || fail "recorded-capture field-by-field check"
echo "PASS: the recorded lab capture agrees with tshark on the supported APIs"
