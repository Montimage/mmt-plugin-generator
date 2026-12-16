#!/usr/bin/env bash
# Synthetic-capture check of examples/postgresql (issue #192).
#
# Usage: MMT_BASE=<private mmt-dpi prefix> bash examples/postgresql/tests/check_pcaps.sh
#
# Needs tshark on PATH, a C compiler and the libpcap headers (pcap_eval.py).
# The captures are regenerated in a temporary directory and compared with the
# committed ones before the three evaluations run.
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
PROJECT="$REPO_ROOT/examples/postgresql"
MMT_BASE="${MMT_BASE:-}"
PCAP_EVAL="$REPO_ROOT/skills/mmt-plugin-generator/scripts/pcap_eval.py"

fail() { echo "FAIL: $*"; exit 1; }
[ -n "$MMT_BASE" ] || fail "set MMT_BASE to a private mmt-dpi prefix"
[ -f "$MMT_BASE/dpi/include/mmt_core.h" ] || fail "$MMT_BASE is not an mmt-dpi prefix"
command -v tshark >/dev/null 2>&1 || fail "tshark is not on PATH"

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

python3 "$PROJECT/tests/make_pcaps.py" "$WORK/pcaps" >/dev/null
for cap in postgresql-md5-copy.pcap postgresql-scram-auth.pcap postgresql-truncated-copy.pcap \
    postgresql-holed-messages.pcap negative-controls.pcap; do
    cmp "$WORK/pcaps/$cap" "$PROJECT/tests/pcaps/$cap" \
        || fail "tests/pcaps/$cap is not what tests/make_pcaps.py generates"
done
echo "PASS: committed captures are byte-for-byte what make_pcaps.py generates"

uv run --project "$REPO_ROOT" mmt-plugin -C "$PROJECT" build --sdk "$MMT_BASE" >/dev/null \
    || fail "mmt-plugin build"
PLUGIN="$PROJECT/build/mmtp_postgresql_example.so"
[ -f "$PLUGIN" ] || fail "$PLUGIN missing after build"

python3 "$PCAP_EVAL" --sdk "$MMT_BASE" --plugin "$PLUGIN" \
    --label postgresql_example --parent tcp:dport=55432 \
    --capture "$PROJECT/tests/pcaps/postgresql-md5-copy.pcap" --out "$WORK/eval-md5" \
    --decode-as tcp.port==55432,pgsql \
    --field message_length=pgsql.length \
    --field auth_type=pgsql.authtype \
    --field startup_user=pgsql.parameter_value \
    --field command_tag=pgsql.tag \
    --field query_keyword=pgsql.query \
    --accept 'query_keyword=privacy by design: the plugin exposes only the leading SQL keyword, while tshark exposes the full query text' \
    --synthetic >/dev/null || fail "MD5/COPY capture evaluation (see $WORK/eval-md5 when retained for debugging)"
echo "PASS: MD5/COPY capture agrees with tshark"

python3 "$PCAP_EVAL" --sdk "$MMT_BASE" --plugin "$PLUGIN" \
    --label postgresql_example --parent tcp:dport=55432 \
    --capture "$PROJECT/tests/pcaps/postgresql-scram-auth.pcap" --out "$WORK/eval-scram" \
    --decode-as tcp.port==55432,pgsql \
    --field message_length=pgsql.length \
    --field auth_type=pgsql.authtype \
    --field startup_user=pgsql.parameter_value \
    --field sqlstate=pgsql.code \
    --synthetic >/dev/null || fail "SCRAM capture evaluation"
echo "PASS: SCRAM successful/failed-login capture agrees with tshark"

python3 "$PCAP_EVAL" --sdk "$MMT_BASE" --plugin "$PLUGIN" \
    --label postgresql_example --parent tcp:dport=55432 \
    --capture "$PROJECT/tests/pcaps/negative-controls.pcap" --out "$WORK/eval-negative" \
    --expect-filter 'pgsql' --scope-filter 'tcp.port == 55432' \
    --decode-as tcp.port==55432,pgsql \
    --synthetic >/dev/null || fail "negative-control evaluation"
echo "PASS: no HTTP, SSH, TLS, Modbus, MQTT or empty-CopyData-shaped packet is classified as PostgreSQL"
