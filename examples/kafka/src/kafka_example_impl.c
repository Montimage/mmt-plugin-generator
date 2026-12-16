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
 * Supported non-flexible ranges (flexible versions, whose headers v2 carry
 * tagged fields, are out of scope): Produce api_key 0 versions 0-8, Fetch
 * api_key 1 versions 0-11, Metadata api_key 3 versions 0-8 and ApiVersions
 * api_key 18 versions 0-2. Classification needs a complete first request
 * frame: the length prefix in range, a supported api key and version, a
 * plausible nullable client id and the api-specific body shape (Produce's
 * acks and a bounded topic count, Fetch's fixed header and topic count,
 * Metadata's topic count, ApiVersions' empty body). Port 9092 is not
 * trusted: wire content alone decides, on any TCP port, before mmt-dpi's
 * dissectors (weight 4, as the other stream examples).
 *
 * A response is interpreted only through correlation: its api key, name,
 * version and error code come from the pending request its correlation id
 * matches — an unmatched response reports no request context and no error
 * code. Produce and Fetch responses report the first partition's error
 * code, Metadata its first topic's, ApiVersions the response's own.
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
#define KF_MAX_TOPICS 512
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
};

static const struct kf_api KF_APIS[] = {
    {0, "Produce", 8},
    {1, "Fetch", 11},
    {3, "Metadata", 8},
    {18, "ApiVersions", 2},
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

/* A request header's client id: an int16 length (-1 null), then the bytes,
   printable ASCII. Returns the header's length in bytes, or 0 when the
   header is not a plausible Kafka one: api_key below 128, api_version below
   64 and a client id that fits the message. This is the lenient stream
   check; claiming additionally requires a supported api and body shape. */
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

/* The request body's offset of the topics array for api keys 0 (Produce),
   1 (Fetch) and 3 (Metadata), or -1: not that api, or too few bytes to
   reach it. */
static long kf_topics_offset(uint16_t api_key, uint16_t api_version, const uint8_t *p, unsigned n)
{
    long base;

    switch (api_key) {
    case 0: /* ProduceRequest: acks:int16, timeout_ms:int32, [topics] */
        if (api_version <= 2) {
            return n >= 10 ? 6 : -1;
        }
        /* v3+: transactional_id, a nullable string, first */
        if (n < 2) {
            return -1;
        }
        {
            int16_t tid = (int16_t)kf_be16(p);
            if (tid < -1 || tid > 255) {
                return -1;
            }
            base = 2 + (tid < 0 ? 0 : tid);
        }
        return n >= (unsigned)(base + 10) ? base + 6 : -1;
    case 1: /* FetchRequest: the fixed header grows with the version */
        if (api_version <= 2) {
            return 12;
        }
        if (api_version <= 3) {
            return 16;
        }
        if (api_version <= 6) {
            return 17;
        }
        return 25; /* v7-11: +session_id, session_epoch */
    case 3: /* MetadataRequest: [topics] is its first field (v0-8) */
        return 0;
    default:
        return -1;
    }
}

/* The bytes one partition entry occupies after its topic in a Fetch or
   Produce request: fixed for Fetch, read from the record set size for
   Produce (index:int32, size:int32, then the bytes). */
static long kf_partition_skip(uint16_t api_key, uint16_t api_version, const uint8_t *p, unsigned n)
{
    switch (api_key) {
    case 0: {
        int32_t size;
        if (n < 8) {
            return -1;
        }
        size = (int32_t)kf_be32(p + 4);
        return size < 0 ? -1 : 8 + (long)size;
    }
    case 1:
        if (api_version <= 4) {
            return 16;
        }
        if (api_version <= 8) {
            return 24; /* v5+: log_start_offset */
        }
        return 28; /* v9+: current_leader_epoch */
    default:
        return -1;
    }
}

/* The request's declared topic count and its first KF_TOPICS_KEPT names,
   comma-separated. A name is copied only when it is completely within the
   contiguous bytes; a topics array cut short inside a name still reports
   the names proven before it. A null array (Metadata's "all topics") or an
   unreadable count reports neither. */
static void kf_request_topics(struct kf_view *v, uint16_t api_key, uint16_t api_version,
                              const uint8_t *p, unsigned n)
{
    long off = kf_topics_offset(api_key, api_version, p, n);
    uint32_t count;
    unsigned pos, kept = 0, used = 0;
    uint32_t i;

    if (off < 0 || (unsigned)off + 4 > n) {
        return;
    }
    pos = (unsigned)off;
    if ((int32_t)kf_be32(p + pos) < 0) {
        return; /* a null array: every topic (Metadata v1+); count not reported */
    }
    count = kf_be32(p + pos);
    pos += 4;
    if (count > KF_MAX_TOPICS) {
        return;
    }
    v->topic_count = (uint16_t)count;
    v->has_topic_count = true;
    v->topics[0] = '\0';
    for (i = 0; i < count && kept < KF_TOPICS_KEPT; i++) {
        int16_t len;
        uint32_t parts, j;

        if (pos + 2 > n) {
            break;
        }
        len = (int16_t)kf_be16(p + pos);
        if (len < 0) { /* a null entry (Metadata v1+ allows none here, tolerate) */
            pos += 2;
            continue;
        }
        if (pos + 2 + (unsigned)len > n) {
            break; /* the name is not provably complete */
        }
        if (len > 0) {
            unsigned want = used == 0 ? 0 : 1;
            if (used + want + (unsigned)len <= KF_TEXT) {
                if (used != 0) {
                    v->topics[used++] = ',';
                }
                memcpy(v->topics + used, p + pos + 2, (unsigned)len);
                used += (unsigned)len;
                v->topics[used] = '\0';
            } else {
                v->topics[KF_TEXT] = '\0'; /* no room for the whole name: truncate */
                v->has_topics = v->topics[0] != '\0';
                return;
            }
            kept++;
        }
        pos += 2 + (unsigned)len;
        if (api_key == 3 || kept >= KF_TOPICS_KEPT) {
            continue; /* Metadata lists names only; others stop after the kept names */
        }
        if (pos + 4 > n) {
            break;
        }
        parts = kf_be32(p + pos);
        pos += 4;
        if (parts > KF_MAX_TOPICS) {
            break;
        }
        for (j = 0; j < parts; j++) {
            long skip = kf_partition_skip(api_key, api_version, p + pos, n - pos);
            if (skip < 0 || (unsigned)skip > n - pos) {
                /* a partition entry cut short: keep the names proven */
                v->has_topics = v->topics[0] != '\0';
                return;
            }
            pos += (unsigned)skip;
        }
    }
    v->has_topics = v->topics[0] != '\0';
}

/* The response's first error code, at its api-specific position. Returns
   false when no layout is known for the key or the bytes do not reach it. */
static bool kf_response_error(uint16_t api_key, uint16_t api_version, const uint8_t *p, unsigned n,
                              uint16_t *code)
{
    unsigned pos = 0, i;
    uint32_t count;

    switch (api_key) {
    case 0: /* ProduceResponse: [responses]: topic, [partition_responses] */
    case 1: /* FetchResponse v0-6: [throttle], [responses]: topic, [partitions] */
        if (api_key == 1 && api_version >= 7) {
            /* v7+: throttle_time_ms, then the session-level error_code */
            if (n < 6) {
                return false;
            }
            *code = kf_be16(p + 4);
            return true;
        }
        pos = (api_key == 1 && api_version >= 1) ? 4 : 0; /* v1+: throttle_time_ms */
        if (pos + 4 > n) {
            return false;
        }
        count = kf_be32(p + pos);
        pos += 4;
        if (count == 0 || count > KF_MAX_TOPICS || pos + 2 > n) {
            return false;
        }
        {
            int16_t name = (int16_t)kf_be16(p + pos);
            pos += 2;
            if (name < 0 || pos + (unsigned)name + 8 > n) {
                return false;
            }
            pos += (unsigned)name;
            count = kf_be32(p + pos); /* the partitions */
            pos += 4;
            if (count == 0 || pos + 6 > n) {
                return false;
            }
            *code = kf_be16(p + pos + 4); /* partition, then error_code */
        }
        return true;
    case 3: { /* MetadataResponse: [v3+ throttle_time_ms], [brokers], [v2+ cluster_id],
                 [v1+ controller_id], [topics] */
        pos = api_version >= 3 ? 4 : 0; /* v3+: throttle_time_ms */
        if (pos + 4 > n) {
            return false;
        }
        count = kf_be32(p + pos);
        pos += 4;
        if (count > KF_MAX_TOPICS) {
            return false;
        }
        for (i = 0; i < count; i++) {
            int16_t host;
            if (pos + 6 > n) {
                return false;
            }
            pos += 4; /* node_id */
            host = (int16_t)kf_be16(p + pos);
            pos += 2;
            if (host < 0 || pos + (unsigned)host + 4 > n) {
                return false;
            }
            pos += (unsigned)host + 4; /* host, port */
            if (api_version >= 1) { /* rack, a nullable string */
                int16_t rack;
                if (pos + 2 > n) {
                    return false;
                }
                rack = (int16_t)kf_be16(p + pos);
                pos += 2;
                if (rack < -1 || (rack > 0 && (unsigned)rack > n - pos)) {
                    return false;
                }
                pos += rack < 0 ? 0 : (unsigned)rack;
            }
        }
        if (api_version >= 2) { /* cluster_id, a nullable string */
            int16_t cluster;
            if (pos + 2 > n) {
                return false;
            }
            cluster = (int16_t)kf_be16(p + pos);
            pos += 2;
            if (cluster < -1 || (cluster > 0 && (unsigned)cluster > n - pos)) {
                return false;
            }
            pos += cluster < 0 ? 0 : (unsigned)cluster;
        }
        if (api_version >= 1) { /* controller_id */
            if (pos + 4 > n) {
                return false;
            }
            pos += 4;
        }
        if (pos + 6 > n || kf_be32(p + pos) == 0 || kf_be32(p + pos) > KF_MAX_TOPICS) {
            return false;
        }
        *code = kf_be16(p + pos + 4); /* the first topic's error_code */
        return true;
    }
    case 18: /* ApiVersionsResponse: error_code first */
        if (n < 2) {
            return false;
        }
        *code = kf_be16(p);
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
    if (!v->has_topics && present > header
        && (api_key == 0 || api_key == 1 || api_key == 3)) {
        kf_request_topics(v, api_key, api_version, p + header, present - header);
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
    if (!v->has_error_code && present > 4
        && kf_response_error(api_key, api_version, p + 4, present - 4, &v->error_code)) {
        v->has_error_code = true;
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

/* The classification evidence: a complete first frame, a supported api key
   and version, a plausible client id and the api's body shape. ``p`` is the
   segment's payload, ``n`` its captured bytes. */
static bool kf_request_frame_valid(const uint8_t *p, unsigned n)
{
    uint32_t length;
    uint16_t api_key, api_version;
    int32_t correlation_id;
    int16_t client_len;
    const uint8_t *body;
    unsigned blen;
    const struct kf_api *api;
    unsigned header;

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
    body = p + 4 + header;
    blen = length - header;
    switch (api_key) {
    case 0: { /* ProduceRequest */
        long off = kf_topics_offset(api_key, api_version, body, blen);
        uint16_t acks;
        if (off < 0 || (unsigned)off < 6 || blen < (unsigned)(off + 4)) {
            return false;
        }
        acks = kf_be16(body + (unsigned)off - 6);
        return (acks == 0 || acks == 1 || acks == 0xffff)
               && kf_be32(body + off) >= 1 && kf_be32(body + off) <= KF_MAX_TOPICS;
    }
    case 1: { /* FetchRequest */
        long off = kf_topics_offset(api_key, api_version, body, blen);
        return off >= 0 && blen >= (unsigned)(off + 4)
               && kf_be32(body + off) >= 1 && kf_be32(body + off) <= KF_MAX_TOPICS;
    }
    case 3: /* MetadataRequest: the topics array, or -1 for all */
        return blen >= 4 && (kf_be32(body) <= KF_MAX_TOPICS || kf_be32(body) == 0xffffffffu);
    case 18: /* ApiVersionsRequest v0-2 has an empty body */
        return blen == 0;
    default:
        return false;
    }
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
