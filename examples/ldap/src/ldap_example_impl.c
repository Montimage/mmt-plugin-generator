/*
 * src/ldap_example_impl.c: the hooks of the ldap_example plugin (issue #180).
 *
 * LDAP (RFC 4511) is a stream of BER LDAPMessages, each a SEQUENCE
 * { messageID INTEGER, protocolOp [APPLICATION n], controls [0] OPTIONAL }.
 * A message may span TCP segments and several may share one, so a session
 * keeps, per direction, the bytes of the message being received (its first
 * 16384 bytes: a longer one, a big searchResEntry, is read from those) and
 * the next TCP sequence number: a retransmitted segment reports nothing, a
 * segment after a gap drops the message begun before it and starts again at
 * the next byte that starts a message.
 *
 * A segment reports the first message that ends in it: messageID, the
 * protocolOp's number and its fields (RFC 4511 section 4.2 bind, 4.3
 * unbind, 4.5.1 search, 4.5.2 searchResEntry, 4.6 modify, 4.7 add, 4.8
 * delete, 4.9 modify DN, 4.10 compare, 4.1.9 LDAPResult of a response).
 * The search filter is written as an RFC 4515 string, its values escaped
 * (*, (, ), \ and control bytes as \xx), at most 1024 bytes.
 *
 * Cleartext only. A message starts with a SEQUENCE (0x30); a direction
 * whose message would start with another byte is SASL-wrapped (RFC 4513
 * section 5.2.1.3: after a SASL bind with a security layer, each buffer is
 * a 4-byte length and a signed or sealed token): from then on it reports
 * only sasl_wrapped. A StartTLS session (extended request
 * 1.3.6.1.4.1.1466.20037) turns to TLS records, which also start with
 * another byte: sasl_wrapped then means "not readable".
 *
 * Without a session (mmt-plugin test's packets behind Ethernet), the
 * layer's bytes are parsed alone as the start of a stream.
 *
 * Classification (ldap_example_hook_register_parents, weight 4, before
 * mmt-dpi's own LDAP): a segment with a payload to or from port 389 or 3268
 * claims its session. Where the parse runs: as in examples/smtp.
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

#include "ldap_example_mmt_plugin.h"

#define LD_BUF 16384         /* the bytes of a message kept */
#define LD_TEXT 63
#define LD_FILTER 1024
#define LD_DEPTH 16
#define LD_SESSION_TIMEOUT 600

static bool ld_server_port(unsigned port)
{
    return port == 389 || port == 3268;
}

struct ld_view {
    bool scanned, dir_known, is_client, wrapped;
    bool has_message;
    uint32_t message_id;
    uint8_t operation;
    bool has_base, has_scope, has_filter, has_object, has_bind, has_mech, has_result;
    char base_dn[LD_TEXT + 1], object_dn[LD_TEXT + 1], bind_type[8], mech[LD_TEXT + 1];
    uint8_t scope;
    char filter[LD_FILTER];
    unsigned filter_len;
    uint32_t result;
    uint16_t messages;
};

struct ld_direction {
    bool seq_known, wrapped, lost;
    uint32_t next_seq;
    uint8_t head[6];     /* the tag and length octets of the message being received */
    unsigned head_len;
    uint64_t total, got; /* its whole length, and the bytes received (0, 0: none yet) */
    uint8_t *msg;        /* its first LD_BUF bytes */
};

struct ld_session {
    bool stamped;
    uint64_t packet_id;
    struct ld_view view;
    struct ld_direction dir[2];
};

static uint16_t ld_be16(const uint8_t *p)
{
    return (uint16_t)((p[0] << 8) | p[1]);
}

static uint32_t ld_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

/* --- BER --- */

struct ld_tlv {
    uint8_t tag;
    unsigned start, len;
    bool whole;
};

static bool ld_tlv(const uint8_t *p, unsigned end, unsigned *pos, struct ld_tlv *t)
{
    unsigned i = *pos, n, k;
    uint32_t len;

    if (i + 2 > end) {
        return false;
    }
    t->tag = p[i++];
    if ((t->tag & 0x1f) == 0x1f) {
        return false;
    }
    n = p[i++];
    if (n < 0x80) {
        len = n;
    } else {
        k = n & 0x7f;
        if (k == 0 || k > 4 || i + k > end) {
            return false;
        }
        for (len = 0; k > 0; k--) {
            len = (len << 8) | p[i++];
        }
    }
    t->start = i;
    t->whole = len <= end - i;
    t->len = t->whole ? len : end - i;
    *pos = i + t->len;
    return true;
}

static bool ld_uint(const uint8_t *p, const struct ld_tlv *t, uint32_t *v)
{
    unsigned i;

    if (!t->whole || t->len == 0 || t->len > 5) {
        return false;
    }
    *v = 0;
    for (i = 0; i < t->len; i++) {
        *v = (*v << 8) | p[t->start + i];
    }
    return true;
}

static void ld_text(char *out, size_t size, const uint8_t *p, const struct ld_tlv *t)
{
    unsigned n = t->len < size - 1 ? t->len : (unsigned)(size - 1);

    memcpy(out, p + t->start, n);
    out[n] = '\0';
}

/* --- RFC 4515 filters --- */

struct ld_out {
    char *buf;
    unsigned len, cap;
};

static void ld_put(struct ld_out *o, const char *s, unsigned n)
{
    unsigned k = o->cap - o->len < n ? o->cap - o->len : n;

    memcpy(o->buf + o->len, s, k);
    o->len += k;
}

static void ld_puts(struct ld_out *o, const char *s)
{
    ld_put(o, s, (unsigned)strlen(s));
}

/* A value, escaped (RFC 4515 section 3). */
static void ld_value(struct ld_out *o, const uint8_t *p, unsigned n)
{
    static const char hexd[] = "0123456789abcdef";
    unsigned i;
    char e[3];

    for (i = 0; i < n; i++) {
        uint8_t c = p[i];
        if (c == '*' || c == '(' || c == ')' || c == '\\' || c < 0x20 || c == 0x7f) {
            e[0] = '\\';
            e[1] = hexd[c >> 4];
            e[2] = hexd[c & 15];
            ld_put(o, e, 3);
        } else {
            ld_put(o, (const char *)&p[i], 1);
        }
    }
}

static void ld_filter(const uint8_t *p, const struct ld_tlv *f, struct ld_out *o, int depth);

/* An AttributeValueAssertion's "attr" op "value". */
static void ld_ava(const uint8_t *p, const struct ld_tlv *f, struct ld_out *o, const char *op)
{
    unsigned pos = f->start, end = f->start + f->len;
    struct ld_tlv a, v;

    if (!ld_tlv(p, end, &pos, &a) || !ld_tlv(p, end, &pos, &v)) {
        return;
    }
    ld_puts(o, "(");
    ld_put(o, (const char *)p + a.start, a.len);
    ld_puts(o, op);
    ld_value(o, p + v.start, v.len);
    ld_puts(o, ")");
}

static void ld_filter(const uint8_t *p, const struct ld_tlv *f, struct ld_out *o, int depth)
{
    unsigned pos = f->start, end = f->start + f->len;
    struct ld_tlv c, a, list;
    bool final = false;

    if (depth > LD_DEPTH) {
        return;
    }
    switch (f->tag) {
    case 0xa0: /* and */
    case 0xa1: /* or */
    case 0xa2: /* not */
        ld_puts(o, f->tag == 0xa0 ? "(&" : f->tag == 0xa1 ? "(|" : "(!");
        while (pos < end && ld_tlv(p, end, &pos, &c)) {
            ld_filter(p, &c, o, depth + 1);
        }
        ld_puts(o, ")");
        break;
    case 0xa3:
        ld_ava(p, f, o, "=");
        break;
    case 0xa5:
        ld_ava(p, f, o, ">=");
        break;
    case 0xa6:
        ld_ava(p, f, o, "<=");
        break;
    case 0xa8:
        ld_ava(p, f, o, "~=");
        break;
    case 0x87: /* present */
        ld_puts(o, "(");
        ld_put(o, (const char *)p + f->start, f->len);
        ld_puts(o, "=*)");
        break;
    case 0xa4: /* substrings: type, SEQUENCE OF [0] initial, [1] any, [2] final */
        if (!ld_tlv(p, end, &pos, &a) || !ld_tlv(p, end, &pos, &list)) {
            return;
        }
        ld_puts(o, "(");
        ld_put(o, (const char *)p + a.start, a.len);
        ld_puts(o, "=");
        pos = list.start;
        while (pos < list.start + list.len && ld_tlv(p, list.start + list.len, &pos, &c)) {
            if (c.tag == 0x80) {
                ld_value(o, p + c.start, c.len);
            } else if (c.tag == 0x81) {
                ld_puts(o, "*");
                ld_value(o, p + c.start, c.len);
            } else if (c.tag == 0x82) {
                ld_puts(o, "*");
                ld_value(o, p + c.start, c.len);
                final = true;
            }
        }
        if (!final) {
            ld_puts(o, "*");
        }
        ld_puts(o, ")");
        break;
    case 0xa9: { /* extensibleMatch: [1] matchingRule, [2] type, [3] matchValue, [4] dnAttributes */
        struct ld_tlv rule = {0}, type = {0}, value = {0};
        bool dn = false, has_rule = false, has_type = false;
        while (pos < end && ld_tlv(p, end, &pos, &c)) {
            if (c.tag == 0x81) {
                rule = c;
                has_rule = true;
            } else if (c.tag == 0x82) {
                type = c;
                has_type = true;
            } else if (c.tag == 0x83) {
                value = c;
            } else if (c.tag == 0x84) {
                dn = c.len > 0 && p[c.start] != 0;
            }
        }
        ld_puts(o, "(");
        if (has_type) {
            ld_put(o, (const char *)p + type.start, type.len);
        }
        if (dn) {
            ld_puts(o, ":dn");
        }
        if (has_rule) {
            ld_puts(o, ":");
            ld_put(o, (const char *)p + rule.start, rule.len);
        }
        ld_puts(o, ":=");
        ld_value(o, p + value.start, value.len);
        ld_puts(o, ")");
        break;
    }
    default:
        break;
    }
}

/* --- one LDAPMessage --- */

static void ld_message(const uint8_t *p, unsigned n, struct ld_view *v)
{
    unsigned pos = 0, end, op_end;
    struct ld_tlv msg, id, op, t;
    uint32_t mid, x;
    bool first = !v->has_message;

    if (v->messages < 0xffff) {
        v->messages++;
    }
    if (!first) {
        /* a later message: only its LDAPResult, when the segment has none yet */
        if (!v->has_result && ld_tlv(p, n, &pos, &msg) && msg.tag == 0x30) {
            pos = msg.start;
            end = msg.start + msg.len;
            if (ld_tlv(p, end, &pos, &id) && id.tag == 0x02 && ld_tlv(p, end, &pos, &op)
                && (op.tag == 0x61 || op.tag == 0x65 || op.tag == 0x67 || op.tag == 0x69 || op.tag == 0x6b
                    || op.tag == 0x6d || op.tag == 0x6f || op.tag == 0x78)) {
                pos = op.start;
                if (ld_tlv(p, op.start + op.len, &pos, &t) && t.tag == 0x0a && ld_uint(p, &t, &x)) {
                    v->has_result = true;
                    v->result = x;
                }
            }
        }
        return;
    }
    if (!ld_tlv(p, n, &pos, &msg) || msg.tag != 0x30) {
        return;
    }
    pos = msg.start;
    end = msg.start + msg.len;
    if (!ld_tlv(p, end, &pos, &id) || id.tag != 0x02 || !ld_uint(p, &id, &mid) || !ld_tlv(p, end, &pos, &op)
        || (op.tag & 0xc0) != 0x40) {
        return;
    }
    v->has_message = true;
    v->message_id = mid;
    v->operation = op.tag & 0x1f;
    pos = op.start;
    op_end = op.start + op.len;
    switch (v->operation) {
    case 0: /* bindRequest: version, name, authentication */
        if (!ld_tlv(p, op_end, &pos, &t) || !ld_tlv(p, op_end, &pos, &t) || t.tag != 0x04) {
            return;
        }
        v->has_object = true;
        ld_text(v->object_dn, sizeof(v->object_dn), p, &t);
        if (!ld_tlv(p, op_end, &pos, &t)) {
            return;
        }
        if (t.tag == 0x80) {
            v->has_bind = true;
            strcpy(v->bind_type, "simple");
        } else if (t.tag == 0xa3) {
            struct ld_tlv m;
            unsigned in = t.start;
            v->has_bind = true;
            strcpy(v->bind_type, "sasl");
            if (ld_tlv(p, t.start + t.len, &in, &m) && m.tag == 0x04) {
                v->has_mech = true;
                ld_text(v->mech, sizeof(v->mech), p, &m);
            }
        }
        break;
    case 3: { /* searchRequest */
        struct ld_out o = {v->filter, 0, LD_FILTER};
        if (!ld_tlv(p, op_end, &pos, &t) || t.tag != 0x04) {
            return;
        }
        v->has_base = true;
        ld_text(v->base_dn, sizeof(v->base_dn), p, &t);
        if (!ld_tlv(p, op_end, &pos, &t) || t.tag != 0x0a || !ld_uint(p, &t, &x)) {
            return;
        }
        v->has_scope = true;
        v->scope = (uint8_t)x;
        /* derefAliases, sizeLimit, timeLimit, typesOnly, then the filter */
        if (!ld_tlv(p, op_end, &pos, &t) || !ld_tlv(p, op_end, &pos, &t) || !ld_tlv(p, op_end, &pos, &t)
            || !ld_tlv(p, op_end, &pos, &t) || !ld_tlv(p, op_end, &pos, &t)) {
            return;
        }
        ld_filter(p, &t, &o, 0);
        v->has_filter = o.len > 0;
        v->filter_len = o.len;
        break;
    }
    case 4:  /* searchResEntry: objectName */
    case 6:  /* modifyRequest: object */
    case 8:  /* addRequest: entry */
    case 12: /* modDNRequest: entry */
    case 14: /* compareRequest: entry */
        if (ld_tlv(p, op_end, &pos, &t) && t.tag == 0x04) {
            v->has_object = true;
            ld_text(v->object_dn, sizeof(v->object_dn), p, &t);
        }
        break;
    case 10: /* delRequest: the DN itself (primitive) */
        v->has_object = true;
        ld_text(v->object_dn, sizeof(v->object_dn), p, &op);
        break;
    case 1:
    case 5:
    case 7:
    case 9:
    case 11:
    case 13:
    case 15:
    case 24: /* responses: an LDAPResult, resultCode first */
        if (ld_tlv(p, op_end, &pos, &t) && t.tag == 0x0a && ld_uint(p, &t, &x)) {
            v->has_result = true;
            v->result = x;
        }
        break;
    default:
        break;
    }
}

/* The bytes p[0..n) of direction d, in order. */
static void ld_bytes(struct ld_direction *d, const uint8_t *p, unsigned n, struct ld_view *v)
{
    unsigned i = 0, k;

    while (i < n && !d->wrapped) {
        if (d->total == 0) {
            if (d->head_len == 0) {
                if (p[i] != 0x30) {
                    if (d->lost) {
                        i++; /* after a gap: look for the next message */
                        continue;
                    }
                    d->wrapped = true; /* not a message: SASL-wrapped or TLS */
                    break;
                }
                d->lost = false;
            }
            d->head[d->head_len++] = p[i++];
            if (d->head_len >= 2) {
                uint8_t l = d->head[1];
                unsigned need = l < 0x80 ? 2 : 2 + (l & 0x7f);
                if (l == 0x80 || need > 6) {
                    d->wrapped = !d->lost;
                    d->head_len = 0;
                    continue;
                }
                if (d->head_len == need) {
                    uint64_t len = 0;
                    unsigned j;
                    for (j = 2; j < need; j++) {
                        len = (len << 8) | d->head[j];
                    }
                    if (l < 0x80) {
                        len = l;
                    }
                    d->total = need + len;
                    d->got = need;
                    memcpy(d->msg, d->head, need);
                    d->head_len = 0;
                }
            }
            if (d->total == 0 || d->got < d->total) {
                continue;
            }
        } else {
            k = n - i;
            if (k > d->total - d->got) {
                k = (unsigned)(d->total - d->got);
            }
            if (d->got < LD_BUF) {
                unsigned room = (unsigned)(LD_BUF - d->got);
                memcpy(d->msg + d->got, p + i, k < room ? k : room);
            }
            d->got += k;
            i += k;
        }
        if (d->total != 0 && d->got == d->total) {
            ld_message(d->msg, d->total < LD_BUF ? (unsigned)d->total : LD_BUF, v);
            d->total = d->got = 0;
        }
    }
    v->wrapped = d->wrapped;
}

/* --- TCP segments (as in examples/smtp) --- */

struct ld_segment {
    unsigned base;
    const uint8_t *p;
    unsigned n, total;
    uint32_t seq;
    uint16_t sport, dport;
};

static bool ld_segment_at(const ipacket_t *ipacket, unsigned tcp_index, struct ld_segment *seg)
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
            unsigned length = ld_be16(ipacket->data + ip + 2);
            if (length > 0) {
                end = ip + length;
            }
        } else if (ip_proto == PROTO_IPV6 && ip < caplen && caplen - ip >= 6) {
            end = ip + 40 + ld_be16(ipacket->data + ip + 4);
        }
    }
    seg->base = tcp + header;
    seg->p = ipacket->data + seg->base;
    seg->total = end > seg->base ? end - seg->base : 0;
    seg->n = seg->total < caplen - seg->base ? seg->total : caplen - seg->base;
    seg->seq = ld_be32(ipacket->data + tcp + 4);
    seg->sport = ld_be16(ipacket->data + tcp);
    seg->dport = ld_be16(ipacket->data + tcp + 2);
    return true;
}

static void ld_session_packet(const ipacket_t *ipacket, unsigned tcp_index, struct ld_session *s)
{
    struct ld_segment seg;
    struct ld_view *v = &s->view;
    struct ld_direction *d;
    bool client;
    unsigned skip = 0;
    int32_t diff;

    if (s->stamped && s->packet_id == ipacket->packet_id) {
        return;
    }
    s->stamped = true;
    s->packet_id = ipacket->packet_id;
    memset(v, 0, sizeof(*v));
    if (!ld_segment_at(ipacket, tcp_index, &seg) || seg.total == 0) {
        return;
    }
    client = ld_server_port(seg.dport) || !ld_server_port(seg.sport);
    d = &s->dir[client ? 1 : 0];
    v->dir_known = true;
    v->is_client = client;
    if (d->msg == NULL) {
        d->msg = malloc(LD_BUF);
        if (d->msg == NULL) {
            return;
        }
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
            d->total = d->got = 0; /* lost bytes: drop the message begun before them */
            d->head_len = 0;
            d->lost = true;
        }
    }
    d->seq_known = true;
    d->next_seq = seg.seq + seg.total;
    v->scanned = true;
    if (skip < seg.n) {
        ld_bytes(d, seg.p + skip, seg.n - skip, v);
    } else {
        v->wrapped = d->wrapped;
    }
}

/* --- the classification --- */

static bool ld_owned(const ipacket_t *ipacket, unsigned previous_index)
{
    return ipacket->session != NULL && (unsigned)ipacket->proto_hierarchy->len > previous_index + 1
           && ipacket->proto_hierarchy->proto_path[previous_index + 1] == PROTO_LDAP_EXAMPLE;
}

static void ld_free(struct ld_session *s)
{
    if (s != NULL) {
        free(s->dir[0].msg);
        free(s->dir[1].msg);
        free(s);
    }
}

static mmt_classify_verdict_t classify_after_tcp(ipacket_t *ipacket, unsigned previous_index)
{
    struct ld_segment seg;
    struct ld_session *s;
    classified_proto_t next;

    if (ld_owned(ipacket, previous_index)) {
        s = get_proto_session_data_from_packet(ipacket, previous_index + 1);
        if (s != NULL) {
            ld_session_packet(ipacket, previous_index, s);
        }
        return MMT_CLASSIFY_MATCHED;
    }
    if (!ld_segment_at(ipacket, previous_index, &seg) || seg.total == 0
        || (!ld_server_port(seg.sport) && !ld_server_port(seg.dport))) {
        return MMT_CLASSIFY_SKIP;
    }
    if (ipacket->session != NULL && get_proto_session_data_from_packet(ipacket, previous_index + 1) != NULL) {
        return MMT_CLASSIFY_SKIP;
    }
    memset(&next, 0, sizeof(next));
    next.proto_id = PROTO_LDAP_EXAMPLE;
    next.offset = seg.base - (unsigned)get_packet_offset_at_index(ipacket, previous_index);
    next.status = Classified;
    if (!set_classified_proto(ipacket, previous_index + 1, next)) {
        return MMT_CLASSIFY_SKIP;
    }
    if (ipacket->session != NULL) {
        set_session_timeout_delay(ipacket->session, LD_SESSION_TIMEOUT);
        s = calloc(1, sizeof(*s));
        if (s != NULL) {
            set_proto_session_data(ipacket->session, s, previous_index + 1);
            ld_session_packet(ipacket, previous_index, s);
        }
    }
    return MMT_CLASSIFY_MATCHED;
}

/* --- the session data hooks --- */

void ldap_example_hook_session_data_init(ipacket_t *ipacket, unsigned index)
{
    struct ld_session *s;

    if (ipacket->session == NULL || get_proto_session_data_from_packet(ipacket, index) != NULL) {
        return;
    }
    set_session_timeout_delay(ipacket->session, LD_SESSION_TIMEOUT);
    s = calloc(1, sizeof(*s));
    if (s != NULL) {
        set_proto_session_data(ipacket->session, s, index);
    }
}

void ldap_example_hook_session_data_cleanup(mmt_session_t *session, unsigned index)
{
    ld_free(get_proto_session_data(session, index));
    set_proto_session_data(session, NULL, index);
}

int ldap_example_hook_session_data_analysis(ipacket_t *ipacket, unsigned index)
{
    struct ld_session *s = get_proto_session_data_from_packet(ipacket, index);

    if (s != NULL && index > 0 && ipacket->proto_hierarchy->proto_path[index - 1] == PROTO_TCP) {
        ld_session_packet(ipacket, index - 1, s);
    }
    return 0;
}

/* --- the extraction hooks --- */

static const struct ld_view ld_none;

static _Thread_local struct {
    bool valid;
    const ipacket_t *packet;
    const uint8_t *data;
    uint64_t packet_id;
    unsigned index, caplen;
    struct ld_view view;
} ld_alone;

static const struct ld_view *ld_view_of(const ipacket_t *packet, mmt_proto_index_t proto_index)
{
    const struct ld_session *s = get_proto_session_data_from_packet(packet, proto_index);
    unsigned caplen = packet->p_hdr->caplen;
    struct ld_direction fresh;
    int offset;

    if (s != NULL) {
        return s->stamped && s->packet_id == packet->packet_id ? &s->view : &ld_none;
    }
    if (ld_alone.valid && ld_alone.packet == packet && ld_alone.data == packet->data
        && ld_alone.packet_id == packet->packet_id && ld_alone.index == proto_index && ld_alone.caplen == caplen) {
        return &ld_alone.view;
    }
    offset = get_packet_offset_at_index(packet, proto_index);
    if (offset < 0 || (unsigned)offset >= caplen) {
        return &ld_none;
    }
    memset(&ld_alone, 0, sizeof(ld_alone));
    memset(&fresh, 0, sizeof(fresh));
    fresh.msg = malloc(LD_BUF);
    if (fresh.msg == NULL) {
        return &ld_none;
    }
    ld_alone.view.scanned = true;
    ld_bytes(&fresh, packet->data + offset, caplen - (unsigned)offset, &ld_alone.view);
    if (fresh.total != 0 && !ld_alone.view.has_message) {
        /* a message cut at the end of the bytes: read what there is */
        ld_message(fresh.msg, fresh.got < LD_BUF ? (unsigned)fresh.got : LD_BUF, &ld_alone.view);
        ld_alone.view.messages--;
    }
    if (ld_alone.view.has_message) {
        /* no ports: a request's operation is the client's (RFC 4511 section 4.2-4.14) */
        uint8_t op = ld_alone.view.operation;
        ld_alone.view.dir_known = true;
        ld_alone.view.is_client = op == 0 || op == 2 || op == 3 || op == 6 || op == 8 || op == 10 || op == 12
                                  || op == 14 || op == 16 || op == 23;
    }
    free(fresh.msg);
    ld_alone.packet = packet;
    ld_alone.data = packet->data;
    ld_alone.packet_id = packet->packet_id;
    ld_alone.index = proto_index;
    ld_alone.caplen = caplen;
    ld_alone.valid = true;
    return &ld_alone.view;
}

/* An empty DN (the root DSE, an anonymous or SASL bind name) is absent. */
static int ld_string_out(attribute_t *extracted_data, bool present, const char *text)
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

#define LD_VIEW const struct ld_view *v = ld_view_of(packet, proto_index)

int ldap_example_hook_extract_is_client(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                        attribute_t *extracted_data)
{
    LD_VIEW;
    if (!v->dir_known) {
        return 0;
    }
    *(uint8_t *)extracted_data->data = v->is_client ? 1 : 0;
    return 1;
}

int ldap_example_hook_extract_message_id(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                         attribute_t *extracted_data)
{
    LD_VIEW;
    if (!v->has_message) {
        return 0;
    }
    *(uint32_t *)extracted_data->data = v->message_id;
    return 1;
}

int ldap_example_hook_extract_operation(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                        attribute_t *extracted_data)
{
    LD_VIEW;
    if (!v->has_message) {
        return 0;
    }
    *(uint8_t *)extracted_data->data = v->operation;
    return 1;
}

int ldap_example_hook_extract_base_dn(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                      attribute_t *extracted_data)
{
    LD_VIEW;
    return ld_string_out(extracted_data, v->has_base, v->base_dn);
}

int ldap_example_hook_extract_scope(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                    attribute_t *extracted_data)
{
    LD_VIEW;
    if (!v->has_scope) {
        return 0;
    }
    *(uint8_t *)extracted_data->data = v->scope;
    return 1;
}

int ldap_example_hook_extract_filter(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                     attribute_t *extracted_data)
{
    LD_VIEW;
    mmt_binary_var_data_t *out = extracted_data->data;
    size_t n;

    if (!v->has_filter) {
        return 0;
    }
    n = v->filter_len < sizeof(out->data) ? v->filter_len : sizeof(out->data);
    memcpy(out->data, v->filter, n);
    out->len = (uint32_t)n;
    return 1;
}

int ldap_example_hook_extract_object_dn(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                        attribute_t *extracted_data)
{
    LD_VIEW;
    return ld_string_out(extracted_data, v->has_object, v->object_dn);
}

int ldap_example_hook_extract_bind_type(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                        attribute_t *extracted_data)
{
    LD_VIEW;
    return ld_string_out(extracted_data, v->has_bind, v->bind_type);
}

int ldap_example_hook_extract_sasl_mechanism(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                             attribute_t *extracted_data)
{
    LD_VIEW;
    return ld_string_out(extracted_data, v->has_mech, v->mech);
}

int ldap_example_hook_extract_result_code(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                          attribute_t *extracted_data)
{
    LD_VIEW;
    if (!v->has_result) {
        return 0;
    }
    *(uint32_t *)extracted_data->data = v->result;
    return 1;
}

int ldap_example_hook_extract_message_count(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                            attribute_t *extracted_data)
{
    LD_VIEW;
    if (!v->scanned || v->wrapped) {
        return 0;
    }
    *(uint16_t *)extracted_data->data = v->messages;
    return 1;
}

int ldap_example_hook_extract_sasl_wrapped(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                           attribute_t *extracted_data)
{
    LD_VIEW;
    if (!v->scanned) {
        return 0;
    }
    *(uint8_t *)extracted_data->data = v->wrapped ? 1 : 0;
    return 1;
}

/* Attaches the protocol to TCP, ports 389 and 3268 (classify_after_tcp); returns 1, or 0 to fail the load. */
int ldap_example_hook_register_parents(protocol_t *protocol_struct)
{
    (void)protocol_struct;
    /* Weight 4: before mmt-dpi's own LDAP. */
    return register_classification_function_with_parent_protocol(PROTO_TCP, classify_after_tcp, 4) ? 1 : 0;
}
