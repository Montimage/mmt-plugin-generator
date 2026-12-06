/*
 * src/snmp_example_impl.c: the hooks of the snmp_example plugin (issue #179).
 *
 * An SNMP message is BER (X.690): a SEQUENCE holding
 *
 *   v1/v2c (RFC 1157, RFC 1901):  version INTEGER, community OCTET STRING, PDU
 *   v3 (RFC 3412):                version INTEGER (3), msgGlobalData SEQUENCE,
 *                                 msgSecurityParameters OCTET STRING (the USM's
 *                                 SEQUENCE, RFC 3414 section 2.4), msgData: a
 *                                 ScopedPDU SEQUENCE (contextEngineID,
 *                                 contextName, PDU) or an encrypted OCTET STRING
 *
 * The PDU is a context-specific constructed tag, [0] to [8] (RFC 3416
 * section 3): request-id, error-status, error-index (GetBulk: non-repeaters,
 * max-repetitions), then the variable bindings, a SEQUENCE OF SEQUENCE
 * {name OBJECT IDENTIFIER, value}. The v1 Trap ([4], RFC 1157 section 4.1.6)
 * has enterprise, agent-addr, generic-trap, specific-trap and time-stamp
 * instead of the three integers.
 *
 * Every attribute comes from the packet alone (no session state). A length
 * that runs past the captured bytes keeps what precedes it: the variable
 * bindings count only those complete in the packet.
 *
 * Classification (snmp_example_hook_register_parents, weight 4, before
 * mmt-dpi's own SNMP): a UDP payload to or from port 161 or 162 that starts
 * an SNMP message (the SEQUENCE, a version 0, 1 or 3, then a community and a
 * PDU tag, or v3's header) claims its session.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "data_defs.h"
#include "plugin_defs.h"
#include "tcpip/mmt_tcpip.h"

#include "snmp_example_mmt_plugin.h"

#define SN_TEXT 63

struct sn_view {
    bool valid;      /* a version was read */
    uint8_t version;
    bool has_community, has_user, has_pdu, has_ids, has_errors, has_bulk, has_oid;
    char community[SN_TEXT + 1];
    unsigned community_len;
    char user[SN_TEXT + 1];
    unsigned user_len;
    uint8_t pdu_type;
    uint32_t request_id, error_status, error_index, non_repeaters, max_repetitions;
    uint16_t varbinds;
    char oid[SN_TEXT + 1];
};

/* One BER element: its tag, where its content starts and its length. */
struct sn_tlv {
    uint8_t tag;
    unsigned start, len;
    bool whole;      /* the content is all in the buffer */
};

/* Reads the element at *pos of p[0..end); advances *pos past its content. */
static bool sn_tlv(const uint8_t *p, unsigned end, unsigned *pos, struct sn_tlv *t)
{
    unsigned i = *pos, n, k;
    uint32_t len;

    if (i + 2 > end) {
        return false;
    }
    t->tag = p[i++];
    if ((t->tag & 0x1f) == 0x1f) {
        return false; /* no high tag numbers in SNMP */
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

/* An INTEGER of at most 4 content bytes (5 when the first is a sign 0), as 32 bits. */
static bool sn_int(const uint8_t *p, const struct sn_tlv *t, uint32_t *value)
{
    unsigned i, n = t->len;
    const uint8_t *q = p + t->start;
    uint32_t v;

    if (t->tag != 0x02 || !t->whole || n == 0 || n > 5 || (n == 5 && q[0] != 0)) {
        return false;
    }
    v = (q[0] & 0x80) ? 0xffffffffu : 0;
    for (i = 0; i < n; i++) {
        v = (v << 8) | q[i];
    }
    *value = v;
    return true;
}

static void sn_text(char out[SN_TEXT + 1], unsigned *out_len, const uint8_t *p, unsigned n)
{
    if (n > SN_TEXT) {
        n = SN_TEXT;
    }
    memcpy(out, p, n);
    out[n] = '\0';
    *out_len = n;
}

/* An OBJECT IDENTIFIER's content, dotted (X.690 section 8.19), at most 63 bytes; false on a bad encoding. */
static bool sn_oid(const uint8_t *p, unsigned n, char out[SN_TEXT + 1])
{
    unsigned i, used = 0;
    uint32_t v = 0;
    bool first = true, more = false;
    int w;

    out[0] = '\0';
    if (n == 0) {
        return false;
    }
    for (i = 0; i < n; i++) {
        if (v > 0x01ffffffu) {
            return false; /* past 32 bits */
        }
        v = (v << 7) | (p[i] & 0x7f);
        more = (p[i] & 0x80) != 0;
        if (more) {
            continue;
        }
        if (first) {
            unsigned a = v < 40 ? 0 : v < 80 ? 1 : 2;
            w = snprintf(out + used, SN_TEXT + 1 - used, "%u.%u", a, (unsigned)(v - 40 * a));
            first = false;
        } else {
            w = snprintf(out + used, SN_TEXT + 1 - used, ".%u", (unsigned)v);
        }
        if (w < 0 || (unsigned)w >= SN_TEXT + 1 - used) {
            out[used] = '\0'; /* longer than 63 bytes: the arcs that fit */
            return true;
        }
        used += (unsigned)w;
        v = 0;
    }
    return !more;
}

/* The variable bindings at [t.start, t.start + t.len): counts the complete ones, decodes the first name. */
static void sn_varbinds(const uint8_t *p, const struct sn_tlv *list, struct sn_view *v)
{
    unsigned pos = list->start, end = list->start + list->len, inner;
    struct sn_tlv vb, name;

    v->varbinds = 0;
    while (pos < end) {
        if (!sn_tlv(p, end, &pos, &vb) || vb.tag != 0x30 || !vb.whole) {
            break;
        }
        if (v->varbinds == 0) {
            inner = vb.start;
            if (sn_tlv(p, vb.start + vb.len, &inner, &name) && name.tag == 0x06 && name.whole) {
                v->has_oid = sn_oid(p + name.start, name.len, v->oid);
            }
        }
        if (v->varbinds < 0xffff) {
            v->varbinds++;
        }
    }
}

/* The PDU at t (a context tag [0]-[8]). */
static void sn_pdu(const uint8_t *p, const struct sn_tlv *t, struct sn_view *v)
{
    unsigned pos = t->start, end = t->start + t->len;
    struct sn_tlv a, b, c, list, skip;
    uint32_t x, y, z;
    int i;

    v->has_pdu = true;
    v->pdu_type = t->tag & 0x1f;
    if (v->pdu_type == 4) {
        /* v1 Trap: enterprise, agent-addr, generic-trap, specific-trap, time-stamp */
        for (i = 0; i < 5; i++) {
            if (!sn_tlv(p, end, &pos, &skip)) {
                return;
            }
        }
    } else {
        if (!sn_tlv(p, end, &pos, &a) || !sn_int(p, &a, &x)) {
            return;
        }
        v->has_ids = true;
        v->request_id = x;
        if (!sn_tlv(p, end, &pos, &b) || !sn_int(p, &b, &y) || !sn_tlv(p, end, &pos, &c) || !sn_int(p, &c, &z)) {
            return;
        }
        if (v->pdu_type == 5) {
            v->has_bulk = true;
            v->non_repeaters = y;
            v->max_repetitions = z;
        } else {
            v->has_errors = true;
            v->error_status = y;
            v->error_index = z;
        }
    }
    if (sn_tlv(p, end, &pos, &list) && list.tag == 0x30) {
        sn_varbinds(p, &list, v);
    }
}

static bool sn_is_pdu(uint8_t tag)
{
    return tag >= 0xa0 && tag <= 0xa8;
}

/* The USM's msgUserName (RFC 3414 section 2.4) in msgSecurityParameters. */
static void sn_usm(const uint8_t *p, const struct sn_tlv *params, struct sn_view *v)
{
    unsigned pos = params->start, end = params->start + params->len;
    struct sn_tlv seq, f;
    int i;

    if (!sn_tlv(p, end, &pos, &seq) || seq.tag != 0x30) {
        return;
    }
    pos = seq.start;
    end = seq.start + seq.len;
    for (i = 0; i < 4; i++) { /* engine id, boots, time, user name */
        if (!sn_tlv(p, end, &pos, &f)) {
            return;
        }
    }
    if (f.tag == 0x04 && f.whole) {
        v->has_user = true;
        sn_text(v->user, &v->user_len, p + f.start, f.len);
    }
}

static void sn_parse(const uint8_t *p, unsigned n, struct sn_view *v)
{
    unsigned pos = 0, end, inner;
    struct sn_tlv msg, ver, t, global, params, data, f;
    uint32_t version;

    memset(v, 0, sizeof(*v));
    if (!sn_tlv(p, n, &pos, &msg) || msg.tag != 0x30) {
        return;
    }
    pos = msg.start;
    end = msg.start + msg.len;
    if (!sn_tlv(p, end, &pos, &ver) || !sn_int(p, &ver, &version) || (version != 0 && version != 1 && version != 3)) {
        return;
    }
    v->valid = true;
    v->version = (uint8_t)version;
    if (version != 3) {
        if (!sn_tlv(p, end, &pos, &t) || t.tag != 0x04) {
            return;
        }
        v->has_community = true;
        sn_text(v->community, &v->community_len, p + t.start, t.len);
        if (sn_tlv(p, end, &pos, &t) && sn_is_pdu(t.tag)) {
            sn_pdu(p, &t, v);
        }
        return;
    }
    if (!sn_tlv(p, end, &pos, &global) || global.tag != 0x30 || !sn_tlv(p, end, &pos, &params) || params.tag != 0x04) {
        return;
    }
    sn_usm(p, &params, v);
    if (!sn_tlv(p, end, &pos, &data) || data.tag != 0x30) {
        return; /* an encrypted ScopedPDU (an OCTET STRING): no PDU to read */
    }
    inner = data.start;
    if (sn_tlv(p, data.start + data.len, &inner, &f) && f.tag == 0x04          /* contextEngineID */
        && sn_tlv(p, data.start + data.len, &inner, &f) && f.tag == 0x04       /* contextName */
        && sn_tlv(p, data.start + data.len, &inner, &t) && sn_is_pdu(t.tag)) {
        sn_pdu(p, &t, v);
    }
}

/* Whether p[0..n) starts an SNMP message (the classification's check). */
static bool sn_is_message(const uint8_t *p, unsigned n)
{
    struct sn_view v;

    sn_parse(p, n, &v);
    return v.valid && (v.has_pdu || v.version == 3);
}

/* --- the layer's bytes --- */

static uint16_t sn_be16(const uint8_t *p)
{
    return (uint16_t)((p[0] << 8) | p[1]);
}

static bool sn_udp_payload(const ipacket_t *ipacket, unsigned udp, unsigned *start, unsigned *len)
{
    unsigned caplen = ipacket->p_hdr->caplen, ulen;

    if (udp > caplen || caplen - udp < 8) {
        return false;
    }
    ulen = sn_be16(ipacket->data + udp + 4);
    *start = udp + 8;
    *len = caplen - *start;
    if (ulen >= 8 && ulen - 8 < *len) {
        *len = ulen - 8;
    }
    return true;
}

static bool sn_layer(const ipacket_t *packet, unsigned proto_index, const uint8_t **p, unsigned *n)
{
    unsigned caplen = packet->p_hdr->caplen, start, len;
    int offset = get_packet_offset_at_index(packet, proto_index);

    if (offset < 0 || (unsigned)offset > caplen) {
        return false;
    }
    if (proto_index > 0 && packet->proto_hierarchy->proto_path[proto_index - 1] == PROTO_UDP) {
        int udp = get_packet_offset_at_index(packet, proto_index - 1);
        if (udp >= 0 && sn_udp_payload(packet, (unsigned)udp, &start, &len) && start == (unsigned)offset) {
            *p = packet->data + start;
            *n = len;
            return true;
        }
    }
    *p = packet->data + offset;
    *n = caplen - (unsigned)offset;
    return true;
}

static const struct sn_view *sn_view_of(const ipacket_t *packet, mmt_proto_index_t proto_index)
{
    static _Thread_local struct {
        bool valid;
        const ipacket_t *packet;
        const uint8_t *data;
        uint64_t packet_id;
        unsigned index;
        struct sn_view view;
    } last;
    static const struct sn_view none;
    const uint8_t *p;
    unsigned n;

    if (last.valid && last.packet == packet && last.data == packet->data && last.packet_id == packet->packet_id
        && last.index == proto_index) {
        return &last.view;
    }
    if (!sn_layer(packet, proto_index, &p, &n)) {
        return &none;
    }
    sn_parse(p, n, &last.view);
    last.packet = packet;
    last.data = packet->data;
    last.packet_id = packet->packet_id;
    last.index = proto_index;
    last.valid = true;
    return &last.view;
}

/* --- the classification --- */

static mmt_classify_verdict_t classify_after_udp(ipacket_t *ipacket, unsigned previous_index)
{
    unsigned start, len;
    int udp = get_packet_offset_at_index(ipacket, previous_index);
    uint16_t sport, dport;
    classified_proto_t next;

    if (udp < 0 || !sn_udp_payload(ipacket, (unsigned)udp, &start, &len)) {
        return MMT_CLASSIFY_SKIP;
    }
    sport = sn_be16(ipacket->data + udp);
    dport = sn_be16(ipacket->data + udp + 2);
    if ((sport != 161 && sport != 162 && dport != 161 && dport != 162) || !sn_is_message(ipacket->data + start, len)) {
        return MMT_CLASSIFY_SKIP;
    }
    memset(&next, 0, sizeof(next));
    next.proto_id = PROTO_SNMP_EXAMPLE;
    next.offset = 8;
    next.status = Classified;
    if (!set_classified_proto(ipacket, previous_index + 1, next)) {
        return MMT_CLASSIFY_SKIP;
    }
    return MMT_CLASSIFY_MATCHED;
}

/* --- the extraction hooks --- */

static int sn_u32_out(attribute_t *extracted_data, bool present, uint32_t value)
{
    if (!present) {
        return 0;
    }
    *(uint32_t *)extracted_data->data = value;
    return 1;
}

static int sn_string_out(attribute_t *extracted_data, bool present, const char *text, size_t len)
{
    mmt_binary_data_t *out = extracted_data->data;

    if (!present) {
        return 0;
    }
    if (len > sizeof(out->data) - 1) {
        len = sizeof(out->data) - 1;
    }
    memcpy(out->data, text, len);
    out->data[len] = '\0';
    out->len = (uint32_t)len;
    return 1;
}

int snmp_example_hook_extract_version(const ipacket_t *packet, mmt_proto_index_t proto_index, attribute_t *extracted_data)
{
    const struct sn_view *v = sn_view_of(packet, proto_index);

    if (!v->valid) {
        return 0;
    }
    *(uint8_t *)extracted_data->data = v->version;
    return 1;
}

int snmp_example_hook_extract_community(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                        attribute_t *extracted_data)
{
    const struct sn_view *v = sn_view_of(packet, proto_index);

    return sn_string_out(extracted_data, v->has_community, v->community, v->community_len);
}

int snmp_example_hook_extract_user(const ipacket_t *packet, mmt_proto_index_t proto_index, attribute_t *extracted_data)
{
    const struct sn_view *v = sn_view_of(packet, proto_index);

    return sn_string_out(extracted_data, v->has_user, v->user, v->user_len);
}

int snmp_example_hook_extract_pdu_type(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                       attribute_t *extracted_data)
{
    const struct sn_view *v = sn_view_of(packet, proto_index);

    if (!v->has_pdu) {
        return 0;
    }
    *(uint8_t *)extracted_data->data = v->pdu_type;
    return 1;
}

int snmp_example_hook_extract_request_id(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                         attribute_t *extracted_data)
{
    const struct sn_view *v = sn_view_of(packet, proto_index);

    return sn_u32_out(extracted_data, v->has_ids, v->request_id);
}

int snmp_example_hook_extract_error_status(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                           attribute_t *extracted_data)
{
    const struct sn_view *v = sn_view_of(packet, proto_index);

    return sn_u32_out(extracted_data, v->has_errors, v->error_status);
}

int snmp_example_hook_extract_error_index(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                          attribute_t *extracted_data)
{
    const struct sn_view *v = sn_view_of(packet, proto_index);

    return sn_u32_out(extracted_data, v->has_errors, v->error_index);
}

int snmp_example_hook_extract_non_repeaters(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                            attribute_t *extracted_data)
{
    const struct sn_view *v = sn_view_of(packet, proto_index);

    return sn_u32_out(extracted_data, v->has_bulk, v->non_repeaters);
}

int snmp_example_hook_extract_max_repetitions(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                              attribute_t *extracted_data)
{
    const struct sn_view *v = sn_view_of(packet, proto_index);

    return sn_u32_out(extracted_data, v->has_bulk, v->max_repetitions);
}

int snmp_example_hook_extract_varbind_count(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                            attribute_t *extracted_data)
{
    const struct sn_view *v = sn_view_of(packet, proto_index);

    if (!v->has_pdu) {
        return 0;
    }
    *(uint16_t *)extracted_data->data = v->varbinds;
    return 1;
}

int snmp_example_hook_extract_oid(const ipacket_t *packet, mmt_proto_index_t proto_index, attribute_t *extracted_data)
{
    const struct sn_view *v = sn_view_of(packet, proto_index);

    return sn_string_out(extracted_data, v->has_oid, v->oid, strlen(v->oid));
}

/* Attaches the protocol to UDP (classify_after_udp); returns 1, or 0 to fail the load. */
int snmp_example_hook_register_parents(protocol_t *protocol_struct)
{
    (void)protocol_struct;
    /* Weight 4: before mmt-dpi's own SNMP, which would take ports 161 and 162. */
    return register_classification_function_with_parent_protocol(PROTO_UDP, classify_after_udp, 4) ? 1 : 0;
}
