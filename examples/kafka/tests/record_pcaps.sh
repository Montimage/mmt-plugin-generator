#!/usr/bin/env bash
# Record the Kafka lab capture of examples/kafka (issue #201): a real
# Apache Kafka 3.9.1 broker and console clients in containers, tcpdump in
# the pinned netshoot image, covering Produce, Fetch, Metadata,
# FindCoordinator, JoinGroup, SyncGroup, Heartbeat, OffsetCommit,
# OffsetFetch, LeaveGroup, ApiVersions and a Metadata error code 3
# (UNKNOWN_TOPIC_OR_PARTITION on a missing topic).
#
# Usage: bash examples/kafka/tests/record_pcaps.sh
#
# Needs docker. Everything it creates is named sa-k-* and removed on any
# exit. The capture lands in tests/recorded/ with its manifest.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
OUT_DIR="$HERE/recorded"
KAFKA_IMAGE="apache/kafka:3.9.1@sha256:4ceccc577f03f51f6af8dbfda55194d0d892f4fa7913ffbded567ce3895622ed"
NETSHOOT="nicolaka/netshoot@sha256:7c6d613e96cbd29bc74f2d1d35035eeb2ec5e7b1cfbbc3277bd697bc3db7b40a"
NET=sa-k-net
BROKER=sa-k-broker
CAPTURE=sa-k-cap
TVER=sa-k-ver
BOOTSTRAP="sa-k-broker:9092"

cleanup() {
    docker rm -f "$CAPTURE" "$BROKER" "$TVER" >/dev/null 2>&1 || true
    docker network rm "$NET" >/dev/null 2>&1 || true
}
trap cleanup EXIT

command -v docker >/dev/null 2>&1 || { echo "docker is not on PATH"; exit 1; }
mkdir -p "$OUT_DIR"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"; cleanup' EXIT

docker network create "$NET" >/dev/null
docker run -d --name "$BROKER" --network "$NET" \
    -e KAFKA_NODE_ID=1 -e KAFKA_PROCESS_ROLES=broker,controller \
    -e KAFKA_LISTENERS=PLAINTEXT://:9092,CONTROLLER://:9093 \
    -e KAFKA_ADVERTISED_LISTENERS="PLAINTEXT://$BOOTSTRAP" \
    -e KAFKA_LISTENER_SECURITY_PROTOCOL_MAP=CONTROLLER:PLAINTEXT,PLAINTEXT:PLAINTEXT \
    -e KAFKA_CONTROLLER_QUORUM_VOTERS="1@$BROKER:9093" \
    -e KAFKA_CONTROLLER_LISTENER_NAMES=CONTROLLER \
    -e KAFKA_OFFSETS_TOPIC_REPLICATION_FACTOR=1 \
    "$KAFKA_IMAGE" >/dev/null

# Wait for the broker to answer, then create the topic before the
# capture starts: topic administration traffic must not pollute the
# recording. Both waits are generous — a cold KRaft format and JVM start
# can take well over a minute — and failure is a hard error, not a race.
for _ in $(seq 1 90); do
    if docker exec "$BROKER" /opt/kafka/bin/kafka-broker-api-versions.sh \
        --bootstrap-server "$BOOTSTRAP" >/dev/null 2>&1; then
        break
    fi
    sleep 2
done
docker exec "$BROKER" /opt/kafka/bin/kafka-broker-api-versions.sh \
    --bootstrap-server "$BOOTSTRAP" >/dev/null 2>&1 \
    || { echo "broker did not come up"; docker logs "$BROKER" 2>&1 | tail -20; exit 1; }
for _ in $(seq 1 30); do
    if docker exec "$BROKER" /opt/kafka/bin/kafka-topics.sh \
        --bootstrap-server "$BOOTSTRAP" --create --topic lab-events \
        --partitions 1 --replication-factor 1 >"$WORK/create.log" 2>&1; then
        break
    fi
    sleep 2
done
# The create can succeed while the describe that follows still sees no
# topic (metadata propagation): verify with a retry, not a single shot.
# The describe output goes to a file first: piping it into grep -q under
# pipefail races grep's early exit against the tool's SIGPIPE death.
for _ in $(seq 1 30); do
    if docker exec "$BROKER" /opt/kafka/bin/kafka-topics.sh --bootstrap-server "$BOOTSTRAP" \
        --describe --topic lab-events >"$WORK/describe.log" 2>&1 \
        && grep -q "Topic: lab-events" "$WORK/describe.log"; then
        break
    fi
    sleep 2
done
grep -q "Topic: lab-events" "$WORK/describe.log" \
    || { cat "$WORK/describe.log" >&2; echo "topic lab-events was not created"; exit 1; }
docker exec "$BROKER" bash -c \
    'echo "auto.commit.interval.ms=1000" > /tmp/consumer.cfg'

# The clients run inside the broker's container (docker exec), so their
# traffic is loopback: capture on lo in the broker's network namespace.
docker run -d --name "$CAPTURE" --network "container:$BROKER" \
    -v "$WORK:/out" "$NETSHOOT" \
    tcpdump -i lo -n -w /out/kafka-lab.pcap tcp port 9092 >/dev/null

# tcpdump readiness: it reports its listening interface on stderr.
for _ in $(seq 1 30); do
    if docker logs "$CAPTURE" 2>&1 | grep -q 'listening on lo'; then
        break
    fi
    sleep 1
done

docker exec "$BROKER" bash -c \
    'for i in 1 2 3; do echo "msg-$i"; done | /opt/kafka/bin/kafka-console-producer.sh --bootstrap-server '"$BOOTSTRAP"' --topic lab-events' >/dev/null

# Give tcpdump a moment past each phase so no frame is still in flight
# when the next one starts; determinism here is what makes the committed
# capture verifiably the product of this script.
sleep 2

# A consumer group kept resident so its Heartbeat and OffsetCommit frames
# are captured; stopping it cleanly records LeaveGroup.
docker exec "$BROKER" bash -c \
    'timeout -s TERM 8 /opt/kafka/bin/kafka-console-consumer.sh --bootstrap-server '"$BOOTSTRAP"' --topic lab-events --group lab-group --consumer.config /tmp/consumer.cfg --from-beginning' \
    >/dev/null 2>&1 || true
sleep 2

# A consumer on a missing topic: the broker answers Metadata with
# UNKNOWN_TOPIC_OR_PARTITION (error code 3).
docker exec "$BROKER" bash -c \
    'timeout 7 /opt/kafka/bin/kafka-console-consumer.sh --bootstrap-server '"$BOOTSTRAP"' --topic missing-topic --group lab-ghost' \
    >/dev/null 2>&1 || true

sleep 4
docker stop "$CAPTURE" >/dev/null
[ -s "$WORK/kafka-lab.pcap" ] || { echo "the capture is empty"; exit 1; }
cp "$WORK/kafka-lab.pcap" "$OUT_DIR/kafka-lab.pcap"

# The recording tshark's version, from a named container of the same
# pinned netshoot image (check_pcaps.sh validates with exactly this one).
docker run -d --name "$TVER" --network none "$NETSHOOT" sleep 60 >/dev/null
TSHARK_VERSION="$(docker exec "$TVER" tshark --version | head -1)"
CAP_SHA256="$(sha256sum "$OUT_DIR/kafka-lab.pcap" | cut -d' ' -f1)"
cat > "$OUT_DIR/manifest.json" <<EOF
{
  "provenance": "recorded from a lab Apache Kafka broker and console clients in containers; see tests/record_pcaps.sh",
  "kafka_image": "$KAFKA_IMAGE",
  "netshoot_image": "$NETSHOOT",
  "tshark_version": "$TSHARK_VERSION",
  "captures": {
    "kafka-lab.pcap": {
      "sha256": "$CAP_SHA256",
      "covers": "ApiVersions, Metadata (incl. UNKNOWN_TOPIC_OR_PARTITION error 3), Produce, FindCoordinator, JoinGroup, SyncGroup, OffsetFetch, Fetch, OffsetCommit, Heartbeat, LeaveGroup exchanges of a console producer and a consumer group"
    }
  }
}
EOF
echo "recorded $OUT_DIR/kafka-lab.pcap"
