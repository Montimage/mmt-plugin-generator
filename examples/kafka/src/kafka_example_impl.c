/*
 * src/kafka_example_impl.c: the hooks of the kafka_example plugin (issue #193).
 *
 * Kafka's wire protocol is a stream of frames: a 4-byte big-endian length
 * prefix that does not count itself, then the message. A request header v0
 * or v1 is api_key:int16, api_version:int16, correlation_id:int32, then a
 * nullable client id (an int16 length, -1 for null). A response header v0 is
 * only the correlation id: a response carries no api_key and no version, so
 * it gains its request context from a pending-request table keyed by
 * correlation id. A frame may span TCP segments and several may share one,
 * so the session state keeps, per direction, the bytes of the frame being
 * received (its first KF_BUF bytes) and the next TCP sequence number: a
 * retransmitted segment reports nothing, and a segment after a gap
 * desynchronizes its direction: where the next frame starts is not
 * provable, so nothing past the hole is parsed.
 *
 * A segment reports the first complete frame that ends in it and counts the
 * complete frames that end in it.
 *
 * Supported api keys and versions, flexible (KIP-482) versions included:
 * Produce 0-11 (flexible 9+), Fetch 0-17 (12+), Metadata 0-12 (9+),
 * ApiVersions 0-4 (3+), OffsetCommit 0-9 (8+), OffsetFetch 0-9 (6+),
 * FindCoordinator 0-6 (3+), JoinGroup 0-9 (6+), Heartbeat 0-4 (4+),
 * LeaveGroup 0-5 (4+) and SyncGroup 0-5 (4+). Classification needs a
 * complete first request frame parsed exactly: the length prefix in
 * range, a supported api key and version, a plausible nullable client
 * id, a well-formed request-header tag buffer on flexible versions, the
 * api-specific body layout of exactly that version (compact lengths and
 * tagged buffers included) and no trailing bytes. Port 9092 is not
 * trusted: wire content alone decides, on any TCP port, before mmt-dpi's
 * dissectors (weight 4, as the other stream examples).
 *
 * A response is interpreted only through correlation: its api key, name,
 * version and error code come from the pending request its correlation id
 * matches — an unmatched response reports no request context and no error
 * code. A flexible response's header v1 tag buffer is skipped before the
 * body (an ApiVersions response keeps header v0, KIP-511); the first
 * error code in wire order is reported.
 *
 * Without a session (mmt-plugin test's packets behind Ethernet), the
 * layer's bytes are parsed alone as the start of a stream: a request-shaped
 * first frame is the client's, anything else a lone response — which
 * matches nothing, so no request context is reported for it.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "data_defs.h"
#include "mmt_core.h" /* set_session_timeout_delay */
#include "plugin_defs.h"
#include "tcpip/mmt_tcpip.h"

#include "kafka_example_mmt_plugin.h"

#define KF_BUF 16384            /* the bytes of a frame kept */
#define KF_TEXT 63              /* MMT_STRING_DATA's usable bytes */
#define KF_SESSION_TIMEOUT 600
#define KF_MAX_FRAME 0x6400000u /* 100 MiB, Kafka's default socket.request.max.bytes */
#define KF_MIN_REQUEST 10       /* api_key, api_version, correlation_id, client_id length */
#define KF_MAX_CLIENT_ID 128
#define KF_TOPICS_KEPT 3        /* the first N topic names exported */
#define KF_PENDING 64           /* the unanswered requests remembered */

#define KF_CLIENT 0
#define KF_SERVER 1

struct kf_view {
    bool scanned, dir_known, is_client;
    bool has_frame;
    char frame_type[16]; /* "request" or "response" */
    uint32_t frame_length;
    uint16_t frame_count;
    bool has_api_key, has_api_name, has_api_version;
    uint16_t api_key, api_version;
    char api_name[KF_TEXT + 1];
    bool has_correlation;
    int32_t correlation_id;
    bool has_client_id;
    char client_id[KF_TEXT + 1];
    bool has_topic_count, has_topics;
    uint16_t topic_count;
    char topics[KF_TEXT + 1];
    bool has_error_code;
    uint16_t error_code;
};

struct kf_direction {
    bool seq_known, bad;
    uint32_t next_seq;
    uint8_t head[4];     /* the length prefix being received */
    unsigned head_len;
    uint64_t total, got; /* the frame's whole length (prefix included), and the bytes received */
    uint8_t *msg;        /* its first KF_BUF bytes */
};

struct kf_pending {
    int32_t correlation_id;
    uint16_t api_key, api_version;
};

struct kf_session {
    bool stamped;
    uint64_t packet_id;
    struct kf_view view;
    uint8_t client_dir; /* the client's packet direction (get_session_last_packet_direction) */
    /* The requests without their response, oldest first. A response's api
       key and version exist only through a correlation-id match here. */
    struct kf_pending pending[KF_PENDING];
    unsigned pending_len;
    struct kf_direction dir[2];
};

static uint16_t kf_be16(const uint8_t *p)
{
    return (uint16_t)((p[0] << 8) | p[1]);
}

static uint32_t kf_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static void kf_copy_text(char *out, size_t size, const uint8_t *p, size_t n)
{
    size_t k = n < size - 1 ? n : size - 1;

    memcpy(out, p, k);
    out[k] = '\0';
}

/* --- supported api keys and versions --- */

struct kf_api {
    uint16_t key;
    const char *name;
    uint16_t max_version;
    uint16_t flex_min; /* the first flexible version (KIP-482 tagged buffers) */
};

static const struct kf_api KF_APIS[] = {
    {0, "Produce", 11, 9},
    {1, "Fetch", 17, 12},
    {3, "Metadata", 12, 9},
    {8, "OffsetCommit", 9, 8},
    {9, "OffsetFetch", 9, 6},
    {10, "FindCoordinator", 6, 3},
    {11, "JoinGroup", 9, 6},
    {12, "Heartbeat", 4, 4},
    {13, "LeaveGroup", 5, 4},
    {14, "SyncGroup", 5, 4},
    {18, "ApiVersions", 4, 3},
};

static const struct kf_api *kf_api(uint16_t key)
{
    size_t i;

    for (i = 0; i < sizeof(KF_APIS) / sizeof(KF_APIS[0]); i++) {
        if (KF_APIS[i].key == key) {
            return &KF_APIS[i];
        }
    }
    return NULL;
}

/* The first flexible version of an api key, or a version no request can
   carry: an unknown key is never flexible to this parser. */
static uint16_t kf_flex_min(uint16_t key)
{
    const struct kf_api *api = kf_api(key);

    return api != NULL ? api->flex_min : UINT16_MAX;
}

static bool kf_printable(const uint8_t *p, unsigned n)
{
    unsigned i;

    for (i = 0; i < n; i++) {
        if (p[i] < 0x20 || p[i] > 0x7e) {
            return false;
        }
    }
    return true;
}

/* --- the cursor and the wire primitives ---

   A cursor walks one message's bytes; every read is bounds-checked and a
   failure sticks (``fail``), so a truncated or malformed field stops the
   parse. ``flex`` selects the encoding: legacy int16/int32 lengths and
   counts, or KIP-482 compact ones (an unsigned varint of length plus one)
   with a tagged buffer at the end of every struct. */

struct kf_cur {
    const uint8_t *p;
    unsigned n, pos;
    bool flex, fail;
};

static void kf_cur_at(struct kf_cur *c, const uint8_t *p, unsigned n, bool flex)
{
    c->p = p;
    c->n = n;
    c->pos = 0;
    c->flex = flex;
    c->fail = false;
}

static bool kf_need(struct kf_cur *c, unsigned k)
{
    if (c->fail || k > c->n - c->pos) {
        c->fail = true;
        return false;
    }
    return true;
}

static bool kf_skip(struct kf_cur *c, unsigned k)
{
    if (!kf_need(c, k)) {
        return false;
    }
    c->pos += k;
    return true;
}

static uint16_t kf_rd16(struct kf_cur *c)
{
    uint16_t v = kf_be16(c->p + c->pos);

    c->pos += 2;
    return v;
}

static uint32_t kf_rd32(struct kf_cur *c)
{
    uint32_t v = kf_be32(c->p + c->pos);

    c->pos += 4;
    return v;
}

/* An unsigned varint (LEB128, KIP-482's compact lengths and counts): up to
   5 bytes, the value a 32-bit unsigned integer. */
static uint32_t kf_varint(struct kf_cur *c)
{
    uint32_t v = 0;
    unsigned shift = 0, i;

    for (i = 0; i < 5; i++) {
        uint8_t b;

        if (!kf_need(c, 1)) {
            return 0;
        }
        b = c->p[c->pos++];
        if (i == 4 && (b & 0xf0) != 0) { /* past 32 bits, or unterminated */
            c->fail = true;
            return 0;
        }
        v |= (uint32_t)(b & 0x7f) << shift;
        if ((b & 0x80) == 0) {
            return v;
        }
        shift += 7;
    }
    c->fail = true;
    return 0;
}

/* A tagged buffer (KIP-482), at the end of every flexible struct: a uvarint
   count, then count entries of uvarint tag, uvarint byte size and the
   bytes. Tagged schema fields are never inline; whatever they carry is
   skipped. A no-op on a non-flexible parse. */
static bool kf_tags(struct kf_cur *c)
{
    uint32_t count, i;

    if (!c->flex) {
        return !c->fail;
    }
    count = kf_varint(c);
    for (i = 0; i < count && !c->fail; i++) {
        uint32_t size;

        (void)kf_varint(c); /* the tag */
        size = kf_varint(c);
        if (size > (uint32_t)(c->n - c->pos)) {
            c->fail = true;
            break;
        }
        c->pos += size;
    }
    return !c->fail;
}

/* A string/bytes/records field: legacy int16 length (-1 null) or compact
   uvarint length-plus-one (0 null). A non-nullable field may not be null.
   The bytes themselves are not validated. ``s``/``len``/``is_null`` may be
   NULL when the content is not wanted. */
static bool kf_strn(struct kf_cur *c, bool nullable, const uint8_t **s, unsigned *len, bool *is_null)
{
    long n;

    if (s != NULL) {
        *s = NULL;
    }
    if (len != NULL) {
        *len = 0;
    }
    if (is_null != NULL) {
        *is_null = false;
    }
    if (!c->flex) {
        int16_t l;

        if (!kf_need(c, 2)) {
            return false;
        }
        l = (int16_t)kf_rd16(c);
        if (l < 0) {
            if (l == -1 && nullable) {
                if (is_null != NULL) {
                    *is_null = true;
                }
                return true;
            }
            c->fail = true;
            return false;
        }
        n = l;
    } else {
        uint32_t u = kf_varint(c);

        if (c->fail) {
            return false;
        }
        if (u == 0) {
            if (nullable) {
                if (is_null != NULL) {
                    *is_null = true;
                }
                return true;
            }
            c->fail = true;
            return false;
        }
        n = (long)u - 1;
    }
    if ((unsigned long)n > c->n - c->pos) {
        c->fail = true;
        return false;
    }
    if (s != NULL) {
        *s = c->p + c->pos;
    }
    if (len != NULL) {
        *len = (unsigned)n;
    }
    c->pos += (unsigned)n;
    return true;
}

/* A BYTES or RECORDS field: like a string but with a legacy int32 length
   (-1 null); compact encodings are the same uvarint length-plus-one. */
static bool kf_bytesn(struct kf_cur *c, bool nullable)
{
    long n;

    if (!c->flex) {
        int32_t l;

        if (!kf_need(c, 4)) {
            return false;
        }
        l = (int32_t)kf_rd32(c);
        if (l < 0) {
            if (l == -1 && nullable) {
                return true;
            }
            c->fail = true;
            return false;
        }
        n = l;
    } else {
        uint32_t u = kf_varint(c);

        if (c->fail) {
            return false;
        }
        if (u == 0) {
            if (nullable) {
                return true;
            }
            c->fail = true;
            return false;
        }
        n = (long)u - 1;
    }
    if ((unsigned long)n > c->n - c->pos) {
        c->fail = true;
        return false;
    }
    c->pos += (unsigned)n;
    return true;
}

/* An array's count: legacy int32 (-1 null) or compact uvarint count-plus-one
   (0 null). Returns the count, or -1 for a null array; the cursor's ``fail``
   marks a malformed or implausible count (every element needs at least one
   byte, so a count past the remaining bytes can never parse). */
static long kf_arr(struct kf_cur *c, bool nullable, bool *is_null)
{
    long count;

    *is_null = false;
    if (!c->flex) {
        int32_t l;

        if (!kf_need(c, 4)) {
            return -2;
        }
        l = (int32_t)kf_rd32(c);
        if (l < 0) {
            if (l == -1 && nullable) {
                *is_null = true;
                return -1;
            }
            c->fail = true;
            return -2;
        }
        count = l;
    } else {
        uint32_t u = kf_varint(c);

        if (c->fail) {
            return -2;
        }
        if (u == 0) {
            if (nullable) {
                *is_null = true;
                return -1;
            }
            c->fail = true;
            return -2;
        }
        count = (long)u - 1;
    }
    if ((uint64_t)count > c->n - c->pos) {
        c->fail = true;
        return -2;
    }
    return count;
}

/* A primitive []int32 array: the count, then four bytes per element, and
   never a per-element tagged buffer. */
static bool kf_arr_int32(struct kf_cur *c, bool nullable)
{
    bool nul;
    long count = kf_arr(c, nullable, &nul);

    if (nul) {
        return true;
    }
    if (count < 0 || (uint64_t)count * 4 > c->n - c->pos) {
        c->fail = true;
        return false;
    }
    c->pos += (unsigned)count * 4;
    return true;
}

/* --- the request bodies, one function per api key ---

   Each walks exactly the fields of its message schema and version (the
   version gates are the Apache Kafka message definitions), collecting the
   named topics it proves on the way. The cursor's ``fail`` marks a
   malformed, truncated or out-of-version field; strict classification
   additionally requires the cursor to end on the message's last byte. */

struct kf_topics {
    bool counted, nulled;
    uint32_t count;
    unsigned used, kept;
    char names[KF_TEXT + 1];
};

static void kf_topic(struct kf_topics *t, const uint8_t *s, unsigned len)
{
    unsigned want;

    if (s == NULL || len == 0 || t->kept >= KF_TOPICS_KEPT) {
        return;
    }
    want = t->used == 0 ? len : len + 1;
    if (t->used + want > KF_TEXT) {
        t->names[KF_TEXT] = '\0'; /* no room for the whole name: truncate */
        t->kept = KF_TOPICS_KEPT;
        return;
    }
    if (t->used != 0) {
        t->names[t->used++] = ',';
    }
    memcpy(t->names + t->used, s, len);
    t->used += len;
    t->names[t->used] = '\0';
    t->kept++;
}

/* A named-topics array's declared count, reported once and only when the
   attribute can represent it: a nonnegative count up to UINT16_MAX. */
static void kf_topic_count(struct kf_topics *t, long count)
{
    if (!t->counted && count >= 0 && count <= UINT16_MAX) {
        t->count = (uint32_t)count;
        t->counted = true;
    }
}

/* ProduceRequest (key 0): nullable transactional_id v3+, acks,
   timeout_ms, [topics]: name, [partitions]: index, nullable records. */
static bool kf_req_produce(struct kf_cur *c, uint16_t v, struct kf_topics *t)
{
    bool nul;
    long nt, np, i, j;
    int16_t acks;

    if (v >= 3 && !kf_strn(c, true, NULL, NULL, NULL)) {
        return false;
    }
    if (!kf_need(c, 2)) {
        return false;
    }
    acks = (int16_t)kf_rd16(c);
    if (acks != 0 && acks != 1 && acks != -1) {
        c->fail = true;
        return false;
    }
    if (!kf_skip(c, 4)) {
        return false;
    }
    nt = kf_arr(c, false, &nul);
    if (nt < 0 || c->fail) { /* the schema's TopicData array has no minimum length */
        c->fail = true;
        return false;
    }
    kf_topic_count(t, nt);
    for (i = 0; i < nt; i++) {
        const uint8_t *name;
        unsigned nl;

        if (!kf_strn(c, false, &name, &nl, NULL)) {
            return false;
        }
        kf_topic(t, name, nl);
        np = kf_arr(c, false, &nul);
        if (np < 0 || c->fail) {
            c->fail = true;
            return false;
        }
        for (j = 0; j < np; j++) {
            if (!kf_skip(c, 4)) {                      /* index */
                return false;
            }
            if (!kf_bytesn(c, true)) { /* records */
                return false;
            }
            if (!kf_tags(c)) {
                return false;
            }
        }
        if (!kf_tags(c)) {
            return false;
        }
    }
    return kf_tags(c);
}

/* FetchRequest (key 1): replica_id v0-14 (ClusterId/ReplicaState are
   tagged, never inline), max_wait_ms, min_bytes, max_bytes v3+,
   isolation_level v4+, session_id/session_epoch v7+, [topics]:
   name v0-12 or topic_id v13+, [partitions]; [forgotten_topics_data]
   v7+; rack_id v11+. */
static bool kf_req_fetch(struct kf_cur *c, uint16_t v, struct kf_topics *t)
{
    bool nul;
    long nt, np, i, j;

    if (v <= 14 && !kf_skip(c, 4)) { /* replica_id */
        return false;
    }
    if (!kf_skip(c, 8)) { /* max_wait_ms, min_bytes */
        return false;
    }
    if (v >= 3 && !kf_skip(c, 4)) { /* max_bytes */
        return false;
    }
    if (v >= 4 && !kf_skip(c, 1)) { /* isolation_level */
        return false;
    }
    if (v >= 7 && !kf_skip(c, 8)) { /* session_id, session_epoch */
        return false;
    }
    nt = kf_arr(c, false, &nul);
    if (nt < 0 || c->fail) { /* the schema's Topics array has no minimum length */
        c->fail = true;
        return false;
    }
    kf_topic_count(t, nt);
    for (i = 0; i < nt; i++) {
        if (v <= 12) {
            const uint8_t *name;
            unsigned nl;

            if (!kf_strn(c, false, &name, &nl, NULL)) {
                return false;
            }
            kf_topic(t, name, nl);
        } else if (!kf_skip(c, 16)) { /* topic_id */
            return false;
        }
        np = kf_arr(c, false, &nul);
        if (np < 0 || c->fail) {
            c->fail = true;
            return false;
        }
        for (j = 0; j < np; j++) {
            if (!kf_skip(c, 4)) {                  /* partition */
                return false;
            }
            if (v >= 9 && !kf_skip(c, 4)) {        /* current_leader_epoch */
                return false;
            }
            if (!kf_skip(c, 8)) {                  /* fetch_offset */
                return false;
            }
            if (v >= 12 && !kf_skip(c, 4)) {       /* last_fetched_epoch */
                return false;
            }
            if (v >= 5 && !kf_skip(c, 8)) {        /* log_start_offset */
                return false;
            }
            if (!kf_skip(c, 4)) {                  /* partition_max_bytes */
                return false;
            }
            if (!kf_tags(c)) { /* ReplicaDirectoryId is tagged (v17+) */
                return false;
            }
        }
        if (!kf_tags(c)) {
            return false;
        }
    }
    if (v >= 7) {
        long nf = kf_arr(c, false, &nul);

        if (nf < 0 || c->fail) {
            c->fail = true;
            return false;
        }
        for (i = 0; i < nf; i++) {
            if (v <= 12) {
                if (!kf_strn(c, false, NULL, NULL, NULL)) { /* topic */
                    return false;
                }
            } else if (!kf_skip(c, 16)) { /* topic_id */
                return false;
            }
            if (!kf_arr_int32(c, false)) { /* partitions */
                return false;
            }
            if (!kf_tags(c)) {
                return false;
            }
        }
    }
    if (v >= 11 && !kf_strn(c, false, NULL, NULL, NULL)) { /* rack_id */
        return false;
    }
    return kf_tags(c);
}

/* MetadataRequest (key 3): nullable [topics] v1+ (topic_id v10+, nullable
   name v10+), allow_auto_topic_creation v4+,
   include_cluster_authorized_operations v8-10,
   include_topic_authorized_operations v8+. */
static bool kf_req_metadata(struct kf_cur *c, uint16_t v, struct kf_topics *t)
{
    bool nul = false;
    long nt = kf_arr(c, v >= 1, &nul);
    long i;

    if (c->fail) {
        return false;
    }
    if (nul) {
        t->nulled = true;
    } else {
        kf_topic_count(t, nt);
        for (i = 0; i < nt; i++) {
            const uint8_t *name;
            unsigned nl;
            bool nn;

            if (v >= 10 && !kf_skip(c, 16)) { /* topic_id */
                return false;
            }
            if (!kf_strn(c, v >= 10, &name, &nl, &nn)) {
                return false;
            }
            if (!nn) {
                kf_topic(t, name, nl);
            }
            if (!kf_tags(c)) {
                return false;
            }
        }
    }
    if (v >= 4 && !kf_skip(c, 1)) { /* allow_auto_topic_creation */
        return false;
    }
    if (v >= 8 && v <= 10 && !kf_skip(c, 1)) { /* include_cluster_authorized_operations */
        return false;
    }
    if (v >= 8 && !kf_skip(c, 1)) { /* include_topic_authorized_operations */
        return false;
    }
    return kf_tags(c);
}

/* ApiVersionsRequest (key 18): v3+ client_software_name and
   client_software_version. */
static bool kf_req_apiversions(struct kf_cur *c, uint16_t v, struct kf_topics *t)
{
    (void)t;
    if (v >= 3) {
        if (!kf_strn(c, false, NULL, NULL, NULL)) { /* client_software_name */
            return false;
        }
        if (!kf_strn(c, false, NULL, NULL, NULL)) { /* client_software_version */
            return false;
        }
    }
    return kf_tags(c);
}

/* OffsetCommitRequest (key 8): group_id, generation_id_or_member_epoch and
   member_id v1+, nullable group_instance_id v7+, retention_time_ms v2-4,
   [topics]: name, [partitions]: partition_index, committed_offset,
   committed_leader_epoch v6+, commit_timestamp v1, nullable
   committed_metadata. */
static bool kf_req_offset_commit(struct kf_cur *c, uint16_t v, struct kf_topics *t)
{
    bool nul;
    long nt, np, i, j;

    if (!kf_strn(c, false, NULL, NULL, NULL)) { /* group_id */
        return false;
    }
    if (v >= 1) {
        if (!kf_skip(c, 4)) { /* generation_id_or_member_epoch */
            return false;
        }
        if (!kf_strn(c, false, NULL, NULL, NULL)) { /* member_id */
            return false;
        }
    }
    if (v >= 7 && !kf_strn(c, true, NULL, NULL, NULL)) { /* group_instance_id */
        return false;
    }
    if (v >= 2 && v <= 4 && !kf_skip(c, 8)) { /* retention_time_ms */
        return false;
    }
    nt = kf_arr(c, false, &nul);
    if (nt < 0 || c->fail) {
        c->fail = true;
        return false;
    }
    kf_topic_count(t, nt);
    for (i = 0; i < nt; i++) {
        const uint8_t *name;
        unsigned nl;

        if (!kf_strn(c, false, &name, &nl, NULL)) {
            return false;
        }
        kf_topic(t, name, nl);
        np = kf_arr(c, false, &nul);
        if (np < 0 || c->fail) {
            c->fail = true;
            return false;
        }
        for (j = 0; j < np; j++) {
            if (!kf_skip(c, 12)) { /* partition_index, committed_offset */
                return false;
            }
            if (v >= 6 && !kf_skip(c, 4)) { /* committed_leader_epoch */
                return false;
            }
            if (v == 1 && !kf_skip(c, 8)) { /* commit_timestamp */
                return false;
            }
            if (!kf_strn(c, true, NULL, NULL, NULL)) { /* committed_metadata */
                return false;
            }
            if (!kf_tags(c)) {
                return false;
            }
        }
        if (!kf_tags(c)) {
            return false;
        }
    }
    return kf_tags(c);
}

/* One OffsetFetch topics entry: name, [partition_indexes]. */
static bool kf_req_offset_fetch_topic(struct kf_cur *c, struct kf_topics *t)
{
    const uint8_t *name;
    unsigned nl;

    if (!kf_strn(c, false, &name, &nl, NULL)) {
        return false;
    }
    kf_topic(t, name, nl);
    if (!kf_arr_int32(c, false)) { /* partition_indexes */
        return false;
    }
    return kf_tags(c);
}

/* OffsetFetchRequest (key 9): v0-7 group_id, nullable [topics] v2-7;
   v8-9 [groups]: group_id, nullable member_id and member_epoch v9+,
   nullable [topics]; require_stable v7+. */
static bool kf_req_offset_fetch(struct kf_cur *c, uint16_t v, struct kf_topics *t)
{
    bool nul;
    long nt, i;

    if (v <= 7) {
        if (!kf_strn(c, false, NULL, NULL, NULL)) { /* group_id */
            return false;
        }
        nt = kf_arr(c, v >= 2, &nul);
        if (c->fail) {
            return false;
        }
        if (nul) {
            t->nulled = true;
        } else {
            kf_topic_count(t, nt);
            for (i = 0; i < nt; i++) {
                if (!kf_req_offset_fetch_topic(c, t)) {
                    return false;
                }
            }
        }
    } else {
        long ng = kf_arr(c, false, &nul);
        long g;

        if (ng < 0 || c->fail) {
            c->fail = true;
            return false;
        }
        for (g = 0; g < ng; g++) {
            if (!kf_strn(c, false, NULL, NULL, NULL)) { /* group_id */
                return false;
            }
            if (v >= 9) {
                if (!kf_strn(c, true, NULL, NULL, NULL)) { /* member_id */
                    return false;
                }
                if (!kf_skip(c, 4)) { /* member_epoch */
                    return false;
                }
            }
            nt = kf_arr(c, true, &nul); /* topics */
            if (c->fail) {
                return false;
            }
            if (!nul) {
                kf_topic_count(t, nt);
                for (i = 0; i < nt; i++) {
                    if (!kf_req_offset_fetch_topic(c, t)) {
                        return false;
                    }
                }
            }
            if (!kf_tags(c)) {
                return false;
            }
        }
    }
    if (v >= 7 && !kf_skip(c, 1)) { /* require_stable */
        return false;
    }
    return kf_tags(c);
}

/* FindCoordinatorRequest (key 10): v0-3 key; key_type v1+ (inline before
   coordinator_keys on v4-6 too); v4-6 [coordinator_keys]. */
static bool kf_req_find_coordinator(struct kf_cur *c, uint16_t v, struct kf_topics *t)
{
    bool nul;

    (void)t;
    if (v <= 3) {
        if (!kf_strn(c, false, NULL, NULL, NULL)) { /* key */
            return false;
        }
        if (v >= 1 && !kf_skip(c, 1)) { /* key_type */
            return false;
        }
    } else {
        long nk;
        long i;

        if (!kf_skip(c, 1)) { /* key_type */
            return false;
        }
        nk = kf_arr(c, false, &nul);
        if (nk < 0 || c->fail) {
            c->fail = true;
            return false;
        }
        for (i = 0; i < nk; i++) {
            if (!kf_strn(c, false, NULL, NULL, NULL)) { /* a coordinator key */
                return false;
            }
        }
    }
    return kf_tags(c);
}

/* JoinGroupRequest (key 11): group_id, session_timeout_ms,
   rebalance_timeout_ms v1+, member_id, nullable group_instance_id v5+,
   protocol_type, [protocols]: name, metadata; nullable reason v8+. */
static bool kf_req_join_group(struct kf_cur *c, uint16_t v, struct kf_topics *t)
{
    bool nul;
    long np, i;

    (void)t;
    if (!kf_strn(c, false, NULL, NULL, NULL)) { /* group_id */
        return false;
    }
    if (!kf_skip(c, 4)) { /* session_timeout_ms */
        return false;
    }
    if (v >= 1 && !kf_skip(c, 4)) { /* rebalance_timeout_ms */
        return false;
    }
    if (!kf_strn(c, false, NULL, NULL, NULL)) { /* member_id */
        return false;
    }
    if (v >= 5 && !kf_strn(c, true, NULL, NULL, NULL)) { /* group_instance_id */
        return false;
    }
    if (!kf_strn(c, false, NULL, NULL, NULL)) { /* protocol_type */
        return false;
    }
    np = kf_arr(c, false, &nul);
    if (np < 0 || c->fail) {
        c->fail = true;
        return false;
    }
    for (i = 0; i < np; i++) {
        if (!kf_strn(c, false, NULL, NULL, NULL)) { /* protocol name */
            return false;
        }
        if (!kf_bytesn(c, false)) { /* protocol metadata */
            return false;
        }
        if (!kf_tags(c)) {
            return false;
        }
    }
    if (v >= 8 && !kf_strn(c, true, NULL, NULL, NULL)) { /* reason */
        return false;
    }
    return kf_tags(c);
}

/* HeartbeatRequest (key 12): group_id, generation_id, member_id,
   nullable group_instance_id v3+. */
static bool kf_req_heartbeat(struct kf_cur *c, uint16_t v, struct kf_topics *t)
{
    (void)t;
    if (!kf_strn(c, false, NULL, NULL, NULL)) { /* group_id */
        return false;
    }
    if (!kf_skip(c, 4)) { /* generation_id */
        return false;
    }
    if (!kf_strn(c, false, NULL, NULL, NULL)) { /* member_id */
        return false;
    }
    if (v >= 3 && !kf_strn(c, true, NULL, NULL, NULL)) { /* group_instance_id */
        return false;
    }
    return kf_tags(c);
}

/* LeaveGroupRequest (key 13): group_id; member_id v0-2, or [members]
   v3+: member_id, nullable group_instance_id, nullable reason v5+. */
static bool kf_req_leave_group(struct kf_cur *c, uint16_t v, struct kf_topics *t)
{
    bool nul;

    (void)t;
    if (!kf_strn(c, false, NULL, NULL, NULL)) { /* group_id */
        return false;
    }
    if (v <= 2) {
        if (!kf_strn(c, false, NULL, NULL, NULL)) { /* member_id */
            return false;
        }
    } else {
        long nm = kf_arr(c, false, &nul);
        long i;

        if (nm < 0 || c->fail) {
            c->fail = true;
            return false;
        }
        for (i = 0; i < nm; i++) {
            if (!kf_strn(c, false, NULL, NULL, NULL)) { /* member_id */
                return false;
            }
            if (!kf_strn(c, true, NULL, NULL, NULL)) { /* group_instance_id */
                return false;
            }
            if (v >= 5 && !kf_strn(c, true, NULL, NULL, NULL)) { /* reason */
                return false;
            }
            if (!kf_tags(c)) {
                return false;
            }
        }
    }
    return kf_tags(c);
}

/* SyncGroupRequest (key 14): group_id, generation_id, member_id,
   nullable group_instance_id v3+, nullable protocol_type/protocol_name
   v5+, [assignments]: member_id, assignment. */
static bool kf_req_sync_group(struct kf_cur *c, uint16_t v, struct kf_topics *t)
{
    bool nul;
    long na, i;

    (void)t;
    if (!kf_strn(c, false, NULL, NULL, NULL)) { /* group_id */
        return false;
    }
    if (!kf_skip(c, 4)) { /* generation_id */
        return false;
    }
    if (!kf_strn(c, false, NULL, NULL, NULL)) { /* member_id */
        return false;
    }
    if (v >= 3 && !kf_strn(c, true, NULL, NULL, NULL)) { /* group_instance_id */
        return false;
    }
    if (v >= 5) {
        if (!kf_strn(c, true, NULL, NULL, NULL)) { /* protocol_type */
            return false;
        }
        if (!kf_strn(c, true, NULL, NULL, NULL)) { /* protocol_name */
            return false;
        }
    }
    na = kf_arr(c, false, &nul);
    if (na < 0 || c->fail) {
        c->fail = true;
        return false;
    }
    for (i = 0; i < na; i++) {
        if (!kf_strn(c, false, NULL, NULL, NULL)) { /* member_id */
            return false;
        }
        if (!kf_bytesn(c, false)) { /* assignment */
            return false;
        }
        if (!kf_tags(c)) {
            return false;
        }
    }
    return kf_tags(c);
}

/* The request body of api key ``key`` at version ``v``, exactly. ``t``
   collects the named topics; the cursor's ``fail`` marks the parse's. */
static bool kf_body(struct kf_cur *c, uint16_t key, uint16_t v, struct kf_topics *t)
{
    switch (key) {
    case 0:
        return kf_req_produce(c, v, t);
    case 1:
        return kf_req_fetch(c, v, t);
    case 3:
        return kf_req_metadata(c, v, t);
    case 8:
        return kf_req_offset_commit(c, v, t);
    case 9:
        return kf_req_offset_fetch(c, v, t);
    case 10:
        return kf_req_find_coordinator(c, v, t);
    case 11:
        return kf_req_join_group(c, v, t);
    case 12:
        return kf_req_heartbeat(c, v, t);
    case 13:
        return kf_req_leave_group(c, v, t);
    case 14:
        return kf_req_sync_group(c, v, t);
    case 18:
        return kf_req_apiversions(c, v, t);
    default:
        return false;
    }
}

/* --- the request header --- */

/* A request header's fixed part: api_key below 128, api_version below 64,
   correlation id, then the legacy nullable client id (an int16 length, -1
   for null — never compact, even on header v2), printable ASCII and at
   most KF_MAX_CLIENT_ID bytes. Returns the fixed part's length in bytes,
   or 0 when the header is not a plausible Kafka one. This is the lenient
   stream check; claiming additionally requires the header v2 tag buffer,
   the api-specific body parsed exactly and no trailing byte. */
static unsigned kf_request_header(const uint8_t *p, unsigned n, uint16_t *api_key, uint16_t *api_version,
                                  int32_t *correlation_id, int16_t *client_len)
{
    int16_t len;

    if (n < KF_MIN_REQUEST) {
        return 0;
    }
    if (kf_be16(p) > 127 || kf_be16(p + 2) > 63) {
        return 0;
    }
    len = (int16_t)kf_be16(p + 8);
    if (len < -1 || len > KF_MAX_CLIENT_ID || (unsigned)(10 + (len < 0 ? 0 : len)) > n) {
        return 0;
    }
    if (!kf_printable(p + 10, (unsigned)(len < 0 ? 0 : len))) {
        return 0;
    }
    *api_key = kf_be16(p);
    *api_version = kf_be16(p + 2);
    *correlation_id = (int32_t)kf_be32(p + 4);
    *client_len = len;
    return 10 + (len < 0 ? 0 : (unsigned)len);
}

/* The first partition error of a responses/topics shape whose topic entry
   is name then partitions, and whose partition entry starts partition_index
   then error_code (Produce, OffsetCommit and Fetch v0-6 responses). The
   first topic's empty partitions array does not end the search: its tagged
   buffer is skipped and the next topic is tried. Returns false when no
   partition error is present or the bytes do not reach the first one. */
static bool kf_partition_error_in_topics(struct kf_cur *c, uint16_t *code)
{
    bool nul;
    long nt = kf_arr(c, false, &nul);
    long i;

    if (nt < 0 || c->fail) {
        return false;
    }
    for (i = 0; i < nt; i++) {
        long np;

        if (!kf_strn(c, false, NULL, NULL, NULL)) { /* the topic's name */
            return false;
        }
        np = kf_arr(c, false, &nul);
        if (np < 0 || c->fail) {
            return false;
        }
        if (np >= 1) {
            if (!kf_skip(c, 4) || !kf_need(c, 2)) { /* partition_index */
                return false;
            }
            *code = kf_rd16(c);
            return true;
        }
        if (!kf_tags(c)) { /* the empty topic's tagged buffer */
            return false;
        }
    }
    return false;
}

/* The first partition error of an OffsetFetch topics array: 1 found, 0 the
   array has none, -1 the bytes do not reach one. Every topic is walked, its
   flexible tagged buffer included, because the first partition error may be
   in a later topic when an earlier topic's partitions array is empty. */
static int kf_offset_fetch_topics_error(struct kf_cur *c, uint16_t api_version, bool nullable,
                                        uint16_t *code)
{
    bool nul;
    long nt = kf_arr(c, nullable, &nul);
    long i;

    if (c->fail) {
        return -1;
    }
    if (nul) {
        return 0;
    }
    for (i = 0; i < nt; i++) {
        long np;

        if (!kf_strn(c, false, NULL, NULL, NULL)) { /* name */
            return -1;
        }
        np = kf_arr(c, false, &nul);
        if (np < 0 || c->fail) {
            return -1;
        }
        if (np >= 1) {
            /* partition_index, committed_offset, [v5+ leader_epoch],
               nullable metadata, then error_code */
            if (!kf_skip(c, 12)) {
                return -1;
            }
            if (api_version >= 5 && !kf_skip(c, 4)) {
                return -1;
            }
            if (!kf_strn(c, true, NULL, NULL, NULL) || !kf_need(c, 2)) {
                return -1;
            }
            *code = kf_rd16(c);
            return 1;
        }
        if (!kf_tags(c)) { /* the empty topic's tagged buffer */
            return -1;
        }
    }
    return 0;
}

/* The response's first error code, at its api-specific position — the
   first error in wire order. Returns false when the bytes do not reach
   it. ``flex`` is the response body's encoding (the api's flexible range);
   the response header's own tag buffer is skipped by the caller. */
static bool kf_response_error(uint16_t api_key, uint16_t api_version, const uint8_t *p, unsigned n,
                              uint16_t *code)
{
    struct kf_cur c;
    bool nul;
    long count;

    kf_cur_at(&c, p, n, api_version >= kf_flex_min(api_key));
    switch (api_key) {
    case 0:  /* ProduceResponse: [responses]: name, [partition_responses] */
    case 8:  /* OffsetCommitResponse: [v3+ throttle], [topics] */
    case 1:  /* FetchResponse v0-6: [v1+ throttle], [responses] */
        if (api_key == 1 && api_version >= 7) {
            /* v7+: throttle_time_ms, then the session-level error_code */
            if (!kf_skip(&c, 4) || !kf_need(&c, 2)) {
                return false;
            }
            *code = kf_rd16(&c);
            return true;
        }
        if (api_key == 1 && api_version >= 1 && !kf_skip(&c, 4)) {
            return false; /* v1-6: throttle_time_ms first */
        }
        if (api_key == 8 && api_version >= 3 && !kf_skip(&c, 4)) {
            return false; /* v3+: throttle_time_ms first */
        }
        return kf_partition_error_in_topics(&c, code);
    case 3: { /* MetadataResponse: [v3+ throttle], [brokers], [v2+
                 cluster_id], [v1+ controller_id], [topics] */
        long nb, i;

        if (api_version >= 3 && !kf_skip(&c, 4)) { /* throttle_time_ms */
            return false;
        }
        nb = kf_arr(&c, false, &nul);
        if (nb < 0 || c.fail) {
            return false;
        }
        for (i = 0; i < nb; i++) {
            if (!kf_skip(&c, 4)) { /* node_id */
                return false;
            }
            if (!kf_strn(&c, false, NULL, NULL, NULL)) { /* host */
                return false;
            }
            if (!kf_skip(&c, 4)) { /* port */
                return false;
            }
            if (api_version >= 1 && !kf_strn(&c, true, NULL, NULL, NULL)) { /* rack */
                return false;
            }
            if (!kf_tags(&c)) {
                return false;
            }
        }
        if (api_version >= 2 && !kf_strn(&c, true, NULL, NULL, NULL)) { /* cluster_id */
            return false;
        }
        if (api_version >= 1 && !kf_skip(&c, 4)) { /* controller_id */
            return false;
        }
        count = kf_arr(&c, false, &nul);
        if (count < 1 || c.fail || !kf_need(&c, 2)) {
            return false;
        }
        *code = kf_rd16(&c); /* the first topic's error_code */
        return true;
    }
    case 9: { /* OffsetFetchResponse: [v3+ throttle]; v0-7 [topics] then
                 [v2-7 error_code]; v8+ [groups]: group_id, [topics],
                 error_code */
        if (api_version >= 3 && !kf_skip(&c, 4)) { /* throttle_time_ms */
            return false;
        }
        if (api_version <= 7) {
            int found = kf_offset_fetch_topics_error(&c, api_version, false, code);

            if (found != 0) {
                return found == 1;
            }
            /* The top-level error follows every topic, so it is the first
               error only when no topic carried a partition. */
            if (api_version >= 2 && kf_need(&c, 2)) {
                *code = kf_rd16(&c);
                return true;
            }
            return false;
        }
        count = kf_arr(&c, false, &nul); /* [groups] */
        if (count < 1 || c.fail) {
            return false;
        }
        if (!kf_strn(&c, false, NULL, NULL, NULL)) { /* group_id */
            return false;
        }
        {
            /* Leniency only: a null topics array is read as no topics, so
               the group error that follows can still be reached. The
               response schema declares the array non-nullable; this only
               keeps best-effort extraction going on off-schema bytes. */
            int found = kf_offset_fetch_topics_error(&c, api_version, true, code);

            if (found != 0) {
                return found == 1;
            }
        }
        /* The group error follows its topics in the wire order: use it only
           when no earlier partition of that group carried one. */
        if (!kf_need(&c, 2)) {
            return false;
        }
        *code = kf_rd16(&c);
        return true;
    }
    case 10: /* FindCoordinatorResponse: v0 error; v1-3 throttle, error;
                v4+ throttle, [coordinators]: key, node, host, port, error */
        if (api_version >= 1 && !kf_skip(&c, 4)) {
            return false;
        }
        if (api_version <= 3) {
            if (!kf_need(&c, 2)) {
                return false;
            }
            *code = kf_rd16(&c);
            return true;
        }
        count = kf_arr(&c, false, &nul);
        if (count < 1 || c.fail) {
            return false;
        }
        if (!kf_strn(&c, false, NULL, NULL, NULL)) { /* key */
            return false;
        }
        if (!kf_skip(&c, 4)) { /* node_id */
            return false;
        }
        if (!kf_strn(&c, false, NULL, NULL, NULL)) { /* host */
            return false;
        }
        if (!kf_skip(&c, 4) || !kf_need(&c, 2)) { /* port */
            return false;
        }
        *code = kf_rd16(&c);
        return true;
    case 11: /* JoinGroupResponse: [v2+ throttle], error_code */
        if (api_version >= 2 && !kf_skip(&c, 4)) {
            return false;
        }
        if (!kf_need(&c, 2)) {
            return false;
        }
        *code = kf_rd16(&c);
        return true;
    case 12: /* HeartbeatResponse, LeaveGroupResponse, SyncGroupResponse: */
    case 13:
    case 14: /* [v1+ throttle], error_code (LeaveGroup's own error precedes
                its members array; SyncGroup's its assignment) */
        if (api_version >= 1 && !kf_skip(&c, 4)) {
            return false;
        }
        if (!kf_need(&c, 2)) {
            return false;
        }
        *code = kf_rd16(&c);
        return true;
    case 18: /* ApiVersionsResponse: error_code first */
        if (!kf_need(&c, 2)) {
            return false;
        }
        *code = kf_rd16(&c);
        return true;
    default:
        return false;
    }
}


/* --- the pending-request table --- */

static void kf_pending_push(struct kf_session *s, int32_t correlation_id, uint16_t api_key,
                            uint16_t api_version)
{
    struct kf_pending *e;

    if (s->pending_len == KF_PENDING) {
        memmove(s->pending, s->pending + 1, (KF_PENDING - 1) * sizeof(s->pending[0]));
        s->pending_len--;
    }
    e = &s->pending[s->pending_len++];
    e->correlation_id = correlation_id;
    e->api_key = api_key;
    e->api_version = api_version;
}

/* The pending request a response's correlation id matches, taken out:
   responses and requests correlate one to one, so a used match is spent. */
static bool kf_pending_take(struct kf_session *s, int32_t correlation_id, uint16_t *api_key,
                            uint16_t *api_version)
{
    unsigned i;

    for (i = 0; i < s->pending_len; i++) {
        if (s->pending[i].correlation_id == correlation_id) {
            *api_key = s->pending[i].api_key;
            *api_version = s->pending[i].api_version;
            memmove(s->pending + i, s->pending + i + 1, (s->pending_len - i - 1) * sizeof(s->pending[0]));
            s->pending_len--;
            return true;
        }
    }
    return false;
}

/* --- frame reporting --- */

static void kf_note_frame(struct kf_view *v, const char *type, uint32_t length)
{
    if (!v->has_frame) {
        v->has_frame = true;
        kf_copy_text(v->frame_type, sizeof(v->frame_type), (const uint8_t *)type, strlen(type));
        v->frame_length = length;
    }
    if (v->frame_count < UINT16_MAX) {
        v->frame_count++;
    }
}

static void kf_note_api(struct kf_view *v, uint16_t api_key, uint16_t api_version)
{
    const struct kf_api *api = kf_api(api_key);

    v->api_key = api_key;
    v->has_api_key = true;
    v->api_version = api_version;
    v->has_api_version = true;
    if (api != NULL) {
        kf_copy_text(v->api_name, sizeof(v->api_name), (const uint8_t *)api->name, strlen(api->name));
        v->has_api_name = true;
    }
}

/* One complete client-direction frame. ``p`` is its content (api_key
   onward), ``declared`` the length field and ``avail`` how many of its
   bytes are contiguously present: the body is read only as far as it is
   really there. A request that fails the header check desynchronizes the
   direction (``bad``), because a claimed session carries only Kafka. */
static void kf_request(struct kf_session *s, struct kf_direction *d, const uint8_t *p, uint32_t declared,
                       unsigned avail, struct kf_view *v)
{
    uint16_t api_key, api_version;
    int32_t correlation_id;
    int16_t client_len;
    unsigned header = kf_request_header(p, avail < declared ? avail : declared, &api_key, &api_version,
                                        &correlation_id, &client_len);
    unsigned present;

    if (header == 0) {
        d->bad = true;
        return;
    }
    kf_note_frame(v, "request", declared);
    if (!v->has_api_key) {
        kf_note_api(v, api_key, api_version);
    }
    if (!v->has_correlation) {
        v->correlation_id = correlation_id;
        v->has_correlation = true;
    }
    present = avail < declared ? avail : declared;
    if (client_len >= 0 && header <= present && !v->has_client_id) {
        kf_copy_text(v->client_id, sizeof(v->client_id), p + 10, (unsigned)client_len);
        v->has_client_id = true;
    }
    kf_pending_push(s, correlation_id, api_key, api_version);
    if (!v->has_topics && present > header && kf_api(api_key) != NULL) {
        /* Best-effort topics: the exact body parser reports the declared
           count and the names it proves before the contiguous bytes or the
           message end; a malformed rest just reports less. */
        struct kf_cur c;
        struct kf_topics t;
        unsigned body = header;

        memset(&t, 0, sizeof(t));
        if (api_version >= kf_flex_min(api_key)) {
            /* header v2: the tag buffer after the client id */
            kf_cur_at(&c, p + header, present - header, true);
            if (kf_tags(&c)) {
                body = header + c.pos;
            }
        }
        kf_cur_at(&c, p + body, present - body, api_version >= kf_flex_min(api_key));
        (void)kf_body(&c, api_key, api_version, &t);
        if (t.counted && !v->has_topic_count) {
            v->topic_count = (uint16_t)t.count;
            v->has_topic_count = true;
        }
        if (!t.nulled && t.used > 0) {
            memcpy(v->topics, t.names, t.used + 1);
            v->has_topics = true;
        }
    }
}

/* One complete broker-direction frame. A response carries no api_key: its
   request context exists only through the correlation-id match — an
   unmatched response reports its correlation id and nothing more. */
static void kf_response(struct kf_session *s, const uint8_t *p, uint32_t declared, unsigned avail,
                        struct kf_view *v)
{
    uint16_t api_key, api_version;
    unsigned present = avail < declared ? avail : declared;

    if (present < 4 || declared < 4) {
        return;
    }
    kf_note_frame(v, "response", declared);
    if (!v->has_correlation) {
        v->correlation_id = (int32_t)kf_be32(p);
        v->has_correlation = true;
    }
    if (!kf_pending_take(s, (int32_t)kf_be32(p), &api_key, &api_version)) {
        return;
    }
    if (!v->has_api_key) {
        kf_note_api(v, api_key, api_version);
    }
    if (!v->has_error_code && present > 4) {
        const uint8_t *body = p + 4;
        unsigned blen = present - 4;

        /* A flexible response's header v1 ends with a tag buffer; an
           ApiVersions response keeps header v0 even when flexible
           (KIP-511). */
        if (api_key != 18 && api_version >= kf_flex_min(api_key)) {
            struct kf_cur h;

            kf_cur_at(&h, body, blen, true);
            if (!kf_tags(&h)) {
                return; /* where the body starts is not provable */
            }
            body += h.pos;
            blen -= h.pos;
        }
        if (kf_response_error(api_key, api_version, body, blen, &v->error_code)) {
            v->has_error_code = true;
        }
    }
}

/* Consume bytes of one direction's stream of length-prefixed frames. */
static void kf_bytes(struct kf_session *s, struct kf_direction *d, unsigned role, const uint8_t *p,
                     unsigned n, struct kf_view *v)
{
    unsigned i = 0;

    while (i < n && !d->bad) {
        unsigned k;

        if (d->total == 0) {
            while (i < n && d->head_len < 4) {
                d->head[d->head_len++] = p[i++];
            }
            if (d->head_len < 4) {
                continue;
            }
            {
                uint32_t length = kf_be32(d->head);
                unsigned minimum = role == KF_CLIENT ? KF_MIN_REQUEST : 4;
                if (length < minimum || length > KF_MAX_FRAME) {
                    d->bad = true;
                    break;
                }
                d->total = (uint64_t)length + 4;
                d->got = 4;
                memcpy(d->msg, d->head, 4);
                d->head_len = 0;
            }
        }
        k = n - i;
        if (k > d->total - d->got) {
            k = (unsigned)(d->total - d->got);
        }
        if (d->got < KF_BUF) {
            unsigned room = (unsigned)(KF_BUF - d->got);
            memcpy(d->msg + d->got, p + i, k < room ? k : room);
        }
        d->got += k;
        i += k;
        if (d->got == d->total) {
            unsigned avail = d->got < KF_BUF ? (unsigned)d->got : KF_BUF;
            if (role == KF_CLIENT) {
                kf_request(s, d, d->msg + 4, (uint32_t)(d->total - 4), avail - 4, v);
            } else {
                kf_response(s, d->msg + 4, (uint32_t)(d->total - 4), avail - 4, v);
            }
            d->total = d->got = 0;
        }
    }
}

/* --- TCP segments (as in examples/postgresql) --- */

struct kf_segment {
    unsigned base;
    const uint8_t *p;
    unsigned n, total;
    uint32_t seq;
    uint16_t sport, dport;
};

static bool kf_segment_at(const ipacket_t *ipacket, unsigned tcp_index, struct kf_segment *seg)
{
    unsigned caplen = ipacket->p_hdr->caplen, tcp, header, end = caplen;
    int offset = get_packet_offset_at_index(ipacket, tcp_index);

    if (offset < 0) {
        return false;
    }
    tcp = (unsigned)offset;
    if (tcp > caplen || caplen - tcp < 20) {
        return false;
    }
    header = (unsigned)(ipacket->data[tcp + 12] >> 4) * 4;
    if (header < 20 || caplen - tcp < header) {
        return false;
    }
    if (tcp_index > 0) {
        int ip_offset = get_packet_offset_at_index(ipacket, tcp_index - 1);
        uint32_t ip_proto = ipacket->proto_hierarchy->proto_path[tcp_index - 1];
        unsigned ip = ip_offset < 0 ? caplen : (unsigned)ip_offset;

        if (ip_proto == PROTO_IP && ip < caplen && caplen - ip >= 4) {
            unsigned length = kf_be16(ipacket->data + ip + 2);
            if (length > 0) {
                end = ip + length;
            }
        } else if (ip_proto == PROTO_IPV6 && ip < caplen && caplen - ip >= 6) {
            end = ip + 40 + kf_be16(ipacket->data + ip + 4);
        }
    }
    seg->base = tcp + header;
    seg->p = ipacket->data + seg->base;
    seg->total = end > seg->base ? end - seg->base : 0;
    seg->n = seg->total < caplen - seg->base ? seg->total : caplen - seg->base;
    seg->seq = kf_be32(ipacket->data + tcp + 4);
    seg->sport = kf_be16(ipacket->data + tcp);
    seg->dport = kf_be16(ipacket->data + tcp + 2);
    return true;
}

static void kf_init_direction(struct kf_direction *d)
{
    memset(d, 0, sizeof(*d));
}

static void kf_init_session(struct kf_session *s, uint8_t client_dir)
{
    memset(s, 0, sizeof(*s));
    s->client_dir = client_dir;
    kf_init_direction(&s->dir[KF_CLIENT]);
    kf_init_direction(&s->dir[KF_SERVER]);
}

static bool kf_alloc_direction(struct kf_direction *d)
{
    if (d->msg == NULL) {
        d->msg = malloc(KF_BUF);
    }
    return d->msg != NULL;
}

static void kf_session_packet(const ipacket_t *ipacket, unsigned tcp_index, struct kf_session *s)
{
    struct kf_segment seg;
    struct kf_view *v = &s->view;
    struct kf_direction *d;
    unsigned role, skip = 0, dir = 0;
    int32_t diff;

    if (s->stamped && s->packet_id == ipacket->packet_id) {
        return;
    }
    s->stamped = true;
    s->packet_id = ipacket->packet_id;
    memset(v, 0, sizeof(*v));
    if (!kf_segment_at(ipacket, tcp_index, &seg) || seg.total == 0) {
        return;
    }
    if (ipacket->session != NULL) {
        dir = get_session_last_packet_direction(ipacket->session) & 1;
    }
    role = dir == s->client_dir ? KF_CLIENT : KF_SERVER;
    d = &s->dir[role];
    v->dir_known = true;
    v->is_client = role == KF_CLIENT;
    if (!kf_alloc_direction(d)) {
        return;
    }
    if (d->seq_known) {
        diff = (int32_t)(seg.seq - d->next_seq);
        if (diff < 0) {
            uint32_t old = (uint32_t)0 - (uint32_t)diff;
            if (old >= seg.total) {
                return; /* a retransmission */
            }
            skip = old;
        } else if (diff > 0) {
            /* Lost bytes: where the next frame starts is not provable, so
             * the direction is desynchronized and nothing past the hole is
             * parsed — the same rule as a capture-truncated segment below. */
            d->bad = true;
        }
    }
    d->seq_known = true;
    d->next_seq = seg.seq + seg.total;
    v->scanned = true;
    if (skip < seg.n) {
        kf_bytes(s, d, role, seg.p + skip, seg.n - skip, v);
    }
    /* The wire bytes of this segment the capture cut away (seg.total counts
     * them, seg.n does not) desynchronize the direction: where the next
     * frame starts is not provable, so nothing past the hole is parsed. */
    if (seg.n < seg.total) {
        d->bad = true;
    }
}

/* --- the classification --- */

static bool kf_owned(const ipacket_t *ipacket, unsigned previous_index)
{
    return ipacket->session != NULL && (unsigned)ipacket->proto_hierarchy->len > previous_index + 1
           && ipacket->proto_hierarchy->proto_path[previous_index + 1] == PROTO_KAFKA_EXAMPLE;
}

static void kf_free(struct kf_session *s)
{
    if (s != NULL) {
        free(s->dir[0].msg);
        free(s->dir[1].msg);
        free(s);
    }
}

/* The classification evidence: a complete first frame parsed exactly as
   its api key's and version's request schema — a supported api key and
   version, a plausible client id, the header v2 tag buffer on a flexible
   version, the version's own field layout (compact lengths and tagged
   buffers included) and no trailing byte. ``p`` is the segment's payload,
   ``n`` its captured bytes. */
static bool kf_request_frame_valid(const uint8_t *p, unsigned n)
{
    uint32_t length;
    uint16_t api_key, api_version;
    int32_t correlation_id;
    int16_t client_len;
    const struct kf_api *api;
    unsigned header;
    struct kf_cur c;
    struct kf_topics t;

    if (n < 4) {
        return false;
    }
    length = kf_be32(p);
    if (length < KF_MIN_REQUEST || length > KF_MAX_FRAME || (uint64_t)length + 4 > n) {
        return false; /* the first frame must be complete in the segment */
    }
    header = kf_request_header(p + 4, length, &api_key, &api_version, &correlation_id, &client_len);
    if (header == 0) {
        return false;
    }
    api = kf_api(api_key);
    if (api == NULL || api_version > api->max_version) {
        return false;
    }
    /* Exactly the message's bytes, from the header's fixed part's end. */
    kf_cur_at(&c, p + 4 + header, length - header, api_version >= api->flex_min);
    if (!kf_tags(&c)) { /* the request header v2's tag buffer */
        return false;
    }
    memset(&t, 0, sizeof(t));
    if (!kf_body(&c, api_key, api_version, &t) || c.fail) {
        return false;
    }
    return c.pos == c.n; /* no trailing byte */
}

/* Claims the layer above TCP for the packet's session and parses the packet into its state. */
static mmt_classify_verdict_t kf_claim(ipacket_t *ipacket, unsigned previous_index,
                                       const struct kf_segment *seg)
{
    struct kf_session *s;
    classified_proto_t next;
    int tcp_offset = get_packet_offset_at_index(ipacket, previous_index);
    unsigned dir = 0;

    if (tcp_offset < 0) {
        return MMT_CLASSIFY_SKIP;
    }
    if (ipacket->session != NULL && get_proto_session_data_from_packet(ipacket, previous_index + 1) != NULL) {
        return MMT_CLASSIFY_SKIP;
    }
    memset(&next, 0, sizeof(next));
    next.proto_id = PROTO_KAFKA_EXAMPLE;
    next.offset = (uint16_t)(seg->base - (unsigned)tcp_offset);
    next.status = Classified;
    if (!set_classified_proto(ipacket, previous_index + 1, next)) {
        return MMT_CLASSIFY_SKIP;
    }
    if (ipacket->session != NULL) {
        set_session_timeout_delay(ipacket->session, KF_SESSION_TIMEOUT);
        s = calloc(1, sizeof(*s));
        if (s != NULL) {
            dir = get_session_last_packet_direction(ipacket->session) & 1;
            /* The claiming packet is a request: its sender is the client. */
            kf_init_session(s, (uint8_t)dir);
            set_proto_session_data(ipacket->session, s, previous_index + 1);
            kf_session_packet(ipacket, previous_index, s);
        }
    }
    return MMT_CLASSIFY_MATCHED;
}

/* A packet of a session this plugin owns: parsed (once), and still the plugin's. */
static mmt_classify_verdict_t kf_own(ipacket_t *ipacket, unsigned previous_index)
{
    struct kf_session *s = get_proto_session_data_from_packet(ipacket, previous_index + 1);

    if (s != NULL) {
        kf_session_packet(ipacket, previous_index, s);
    }
    return MMT_CLASSIFY_MATCHED;
}

/*
 * After TCP: Kafka on any port only on request-shaped wire evidence — a
 * complete first frame with a supported api key and version, a plausible
 * client id and the api's body shape. A response or a bare length prefix
   alone is not enough to claim a session.
 */
static mmt_classify_verdict_t classify_after_tcp(ipacket_t *ipacket, unsigned previous_index)
{
    struct kf_segment seg;

    if (kf_owned(ipacket, previous_index)) {
        return kf_own(ipacket, previous_index);
    }
    if (!kf_segment_at(ipacket, previous_index, &seg) || seg.n == 0) {
        return MMT_CLASSIFY_SKIP;
    }
    if (!kf_request_frame_valid(seg.p, seg.n)) {
        return MMT_CLASSIFY_SKIP;
    }
    return kf_claim(ipacket, previous_index, &seg);
}

/* --- the session data hooks --- */

/* Creates the session data of a new session (session_context = "true"). */
void kafka_example_hook_session_data_init(ipacket_t *ipacket, unsigned index)
{
    struct kf_session *s;

    /* mmt-dpi calls this again on a reclassification or an update: keep the
       state the classification created. */
    if (ipacket->session == NULL || get_proto_session_data_from_packet(ipacket, index) != NULL) {
        return;
    }
    set_session_timeout_delay(ipacket->session, KF_SESSION_TIMEOUT);
    s = calloc(1, sizeof(*s));
    if (s != NULL) {
        kf_init_session(s, 0);
        set_proto_session_data(ipacket->session, s, index);
    }
}

/* Frees the session data of a session. */
void kafka_example_hook_session_data_cleanup(mmt_session_t *session, unsigned index)
{
    kf_free(get_proto_session_data(session, index));
    set_proto_session_data(session, NULL, index);
}

static bool kf_tcp_below(const ipacket_t *packet, mmt_proto_index_t proto_index, unsigned *tcp_index)
{
    if (proto_index == 0 || packet->proto_hierarchy->proto_path[proto_index - 1] != PROTO_TCP) {
        return false;
    }
    *tcp_index = proto_index - 1;
    return true;
}

/* Updates the session data from a packet. */
int kafka_example_hook_session_data_analysis(ipacket_t *ipacket, unsigned index)
{
    struct kf_session *s = get_proto_session_data_from_packet(ipacket, index);
    unsigned tcp_index;

    if (s != NULL && kf_tcp_below(ipacket, index, &tcp_index)) {
        kf_session_packet(ipacket, tcp_index, s);
    }
    return 0; /* MMT_CONTINUE: go on with the packet */
}

/* --- packet bytes without a session --- */

/* Parse bytes as a fresh stream. A request-shaped first frame is the
   client's; anything else a lone response's, which matches no pending
   request, so no request context is reported for it. A trailing partial
   frame is not reported as complete. */
static void kf_parse_alone(const uint8_t *p, unsigned n, struct kf_view *view)
{
    struct kf_session s;
    struct kf_direction *d;
    uint32_t length = n >= 4 ? kf_be32(p) : 0;
    unsigned role = kf_request_frame_valid(p, n) ? KF_CLIENT : KF_SERVER;

    kf_init_session(&s, 0);
    d = &s.dir[role];
    if (!kf_alloc_direction(d)) {
        memset(view, 0, sizeof(*view));
        return;
    }
    memset(view, 0, sizeof(*view));
    view->scanned = true;
    view->dir_known = role == KF_CLIENT || (n >= 4 && (uint64_t)length + 4 <= n);
    view->is_client = role == KF_CLIENT;
    kf_bytes(&s, d, role, p, n, view);
    free(d->msg);
}

/* --- the extraction hooks --- */

static const struct kf_view kf_none;

static _Thread_local struct {
    bool valid;
    const ipacket_t *packet;
    const uint8_t *data;
    uint64_t packet_id;
    unsigned index, caplen;
    struct kf_view view;
} kf_alone;

static const struct kf_view *kf_view_of(const ipacket_t *packet, mmt_proto_index_t proto_index)
{
    unsigned caplen = packet->p_hdr->caplen, tcp_index;
    int offset;

    if (packet->session != NULL && kf_tcp_below(packet, proto_index, &tcp_index)) {
        struct kf_session *s = get_proto_session_data_from_packet(packet, proto_index);
        if (s != NULL) {
            kf_session_packet(packet, tcp_index, s);
            return &s->view;
        }
    }
    if (kf_alone.valid && kf_alone.packet == packet && kf_alone.data == packet->data
        && kf_alone.packet_id == packet->packet_id && kf_alone.index == proto_index
        && kf_alone.caplen == caplen) {
        return &kf_alone.view;
    }
    offset = get_packet_offset_at_index(packet, proto_index);
    if (offset < 0 || (unsigned)offset >= caplen) {
        return &kf_none;
    }
    kf_parse_alone(packet->data + offset, caplen - (unsigned)offset, &kf_alone.view);
    kf_alone.packet = packet;
    kf_alone.data = packet->data;
    kf_alone.packet_id = packet->packet_id;
    kf_alone.index = proto_index;
    kf_alone.caplen = caplen;
    kf_alone.valid = true;
    return &kf_alone.view;
}

static int kf_u8(attribute_t *extracted_data, unsigned value)
{
    *(uint8_t *)extracted_data->data = (uint8_t)value;
    return 1;
}

static int kf_u16(attribute_t *extracted_data, unsigned value)
{
    uint16_t v = (uint16_t)value;
    memcpy(extracted_data->data, &v, sizeof(v));
    return 1;
}

static int kf_u32(attribute_t *extracted_data, uint32_t value)
{
    memcpy(extracted_data->data, &value, sizeof(value));
    return 1;
}

static int kf_string_out(attribute_t *extracted_data, bool present, const char *text)
{
    mmt_binary_data_t *out = extracted_data->data;
    size_t n;

    if (!present || text[0] == '\0') {
        return 0;
    }
    n = strlen(text);
    if (n > sizeof(out->data) - 1) {
        n = sizeof(out->data) - 1;
    }
    memcpy(out->data, text, n);
    out->data[n] = '\0';
    out->len = (uint32_t)n;
    return 1;
}

#define KF_VIEW const struct kf_view *v = kf_view_of(packet, proto_index)

int kafka_example_hook_extract_is_client(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                         attribute_t *extracted_data)
{
    KF_VIEW;
    return v->dir_known ? kf_u8(extracted_data, v->is_client ? 1 : 0) : 0;
}

int kafka_example_hook_extract_frame_type(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                          attribute_t *extracted_data)
{
    KF_VIEW;
    return kf_string_out(extracted_data, v->has_frame, v->frame_type);
}

int kafka_example_hook_extract_frame_length(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                            attribute_t *extracted_data)
{
    KF_VIEW;
    return v->has_frame ? kf_u32(extracted_data, v->frame_length) : 0;
}

int kafka_example_hook_extract_frame_count(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                           attribute_t *extracted_data)
{
    KF_VIEW;
    return v->scanned ? kf_u16(extracted_data, v->frame_count) : 0;
}

int kafka_example_hook_extract_api_key(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                       attribute_t *extracted_data)
{
    KF_VIEW;
    return v->has_api_key ? kf_u16(extracted_data, v->api_key) : 0;
}

int kafka_example_hook_extract_api_name(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                        attribute_t *extracted_data)
{
    KF_VIEW;
    return kf_string_out(extracted_data, v->has_api_name, v->api_name);
}

int kafka_example_hook_extract_api_version(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                           attribute_t *extracted_data)
{
    KF_VIEW;
    return v->has_api_version ? kf_u16(extracted_data, v->api_version) : 0;
}

int kafka_example_hook_extract_correlation_id(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                              attribute_t *extracted_data)
{
    KF_VIEW;
    return v->has_correlation ? kf_u32(extracted_data, (uint32_t)v->correlation_id) : 0;
}

int kafka_example_hook_extract_client_id(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                         attribute_t *extracted_data)
{
    KF_VIEW;
    return kf_string_out(extracted_data, v->has_client_id, v->client_id);
}

int kafka_example_hook_extract_topic_count(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                           attribute_t *extracted_data)
{
    KF_VIEW;
    return v->has_topic_count ? kf_u16(extracted_data, v->topic_count) : 0;
}

int kafka_example_hook_extract_topics(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                      attribute_t *extracted_data)
{
    KF_VIEW;
    return kf_string_out(extracted_data, v->has_topics, v->topics);
}

int kafka_example_hook_extract_error_code(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                          attribute_t *extracted_data)
{
    KF_VIEW;
    return v->has_error_code ? kf_u16(extracted_data, v->error_code) : 0;
}

/* Attaches the protocol to TCP by content (classify_after_tcp); returns 1, or 0 to fail the load. */
int kafka_example_hook_register_parents(protocol_t *protocol_struct)
{
    (void)protocol_struct;
    /* Weight 4: before mmt-dpi's built-in dissectors, as the other stream
       examples (postgresql runs at 4). */
    return register_classification_function_with_parent_protocol(PROTO_TCP, classify_after_tcp, 4) ? 1 : 0;
}
