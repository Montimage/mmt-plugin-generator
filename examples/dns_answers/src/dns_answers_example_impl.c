/*
 * src/dns_answers_example_impl.c: the hooks of the dns_answers_example plugin (issue #181).
 *
 * An extension of mmt-dpi's own "dns": the attributes of plugin.yaml, read
 * from a DNS message (RFC 1035 section 4.1: a 12-byte header, the question
 * section, then the answer section's resource records: NAME, TYPE, CLASS,
 * TTL, RDLENGTH, RDATA, a NAME possibly compressed, section 4.1.4), are
 * registered twice: on this plugin's own protocol, which mmt-plugin test
 * attaches under Ethernet, and, by dns_answers_example_hook_register_parents,
 * on mmt-dpi's PROTO_DNS (get_protocol_struct_by_id, then
 * register_attribute_with_protocol), as dns.qname, dns.a_count, ...,
 * attribute ids 101 to 106, which mmt-dpi 1.10.3's dns (1 to 18, 4096 and
 * up) does not use. On real traffic, mmt-dpi's dissector classifies DNS and
 * calls these extraction functions with its own layer: the message starts at
 * that layer's offset, after a UDP header, or, over TCP, after the 2-byte
 * length (RFC 1035 section 4.2.2).
 *
 * Each value comes from the packet alone. The message ends where the UDP
 * length says or where the capture ends; a record cut there is not read.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "data_defs.h"
#include "mmt_core.h" /* POSITION_NOT_KNOWN, SCOPE_PACKET */
#include "plugin_defs.h"
#include "tcpip/mmt_tcpip.h"
#include "types_defs.h"

#include "dns_answers_example_mmt_plugin.h"

#define DA_ADDRS 256  /* the A addresses kept: 4 bytes each, an MMT_BINARY_VAR_DATA's 1024 */
#define DA_RECORDS 512

struct da_view {
    bool valid, has_qname, has_answer_ttl;
    char qname[64];
    uint16_t a_count;
    uint32_t a_ttl_min, a_ttl_max, answer_ttl_min;
    uint8_t addrs[DA_ADDRS * 4];
    unsigned n_addrs;
};

static uint16_t da_be16(const uint8_t *p)
{
    return (uint16_t)((p[0] << 8) | p[1]);
}

static uint32_t da_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

/* Skips the name at *o (labels, or a compression pointer, which ends it); false when it runs past n. */
static bool da_skip_name(const uint8_t *p, unsigned n, unsigned *o)
{
    unsigned i = *o, guard;

    for (guard = 0; guard < 128 && i < n; guard++) {
        uint8_t l = p[i];
        if (l == 0) {
            *o = i + 1;
            return true;
        }
        if ((l & 0xc0) == 0xc0) {
            if (i + 2 > n) {
                return false;
            }
            *o = i + 2;
            return true;
        }
        if ((l & 0xc0) != 0) {
            return false;
        }
        i += 1u + l;
    }
    return false;
}

/* The name at o as text (lower-cased, dotted, following compression pointers), at most 63 bytes. */
static bool da_name(const uint8_t *p, unsigned n, unsigned o, char out[64])
{
    unsigned used = 0, guard, k;

    out[0] = '\0';
    for (guard = 0; guard < 128 && o < n; guard++) {
        uint8_t l = p[o];
        if (l == 0) {
            return true;
        }
        if ((l & 0xc0) == 0xc0) {
            if (o + 2 > n) {
                return false;
            }
            o = ((unsigned)(l & 0x3f) << 8) | p[o + 1];
            continue;
        }
        if ((l & 0xc0) != 0 || o + 1u + l > n) {
            return false;
        }
        if (used > 0 && used < 63) {
            out[used++] = '.';
        }
        for (k = 0; k < l && used < 63; k++) {
            uint8_t c = p[o + 1 + k];
            out[used++] = (char)(c >= 'A' && c <= 'Z' ? c + 32 : c);
        }
        out[used] = '\0';
        o += 1u + l;
    }
    return false;
}

static void da_parse(const uint8_t *p, unsigned n, struct da_view *v)
{
    unsigned o = 12, qd, an, i;

    memset(v, 0, sizeof(*v));
    if (n < 12) {
        return;
    }
    v->valid = true;
    qd = da_be16(p + 4);
    an = da_be16(p + 6);
    for (i = 0; i < qd && i < DA_RECORDS; i++) {
        if (i == 0) {
            v->has_qname = da_name(p, n, o, v->qname) && v->qname[0] != '\0';
        }
        if (!da_skip_name(p, n, &o) || o + 4 > n) {
            return;
        }
        o += 4; /* QTYPE, QCLASS */
    }
    for (i = 0; i < an && i < DA_RECORDS; i++) {
        uint16_t type, cls, rdlength;
        uint32_t ttl;
        if (!da_skip_name(p, n, &o) || o + 10 > n) {
            return;
        }
        type = da_be16(p + o);
        cls = da_be16(p + o + 2);
        ttl = da_be32(p + o + 4);
        rdlength = da_be16(p + o + 8);
        o += 10;
        if (o + rdlength > n) {
            return; /* cut by the capture */
        }
        if (!v->has_answer_ttl || ttl < v->answer_ttl_min) {
            v->answer_ttl_min = ttl;
        }
        v->has_answer_ttl = true;
        if (type == 1 && cls == 1 && rdlength == 4) {
            if (v->a_count == 0 || ttl < v->a_ttl_min) {
                v->a_ttl_min = ttl;
            }
            if (v->a_count == 0 || ttl > v->a_ttl_max) {
                v->a_ttl_max = ttl;
            }
            v->a_count++;
            if (v->n_addrs < DA_ADDRS) {
                memcpy(v->addrs + 4 * v->n_addrs, p + o, 4);
                v->n_addrs++;
            }
        }
        o += rdlength;
    }
}

/* The DNS message of the layer at proto_index. */
static bool da_layer(const ipacket_t *packet, unsigned proto_index, const uint8_t **p, unsigned *n)
{
    unsigned caplen = packet->p_hdr->caplen, start;
    int offset = get_packet_offset_at_index(packet, proto_index);

    if (offset < 0 || (unsigned)offset > caplen) {
        return false;
    }
    start = (unsigned)offset;
    *n = caplen - start;
    if (proto_index > 0) {
        uint32_t below = packet->proto_hierarchy->proto_path[proto_index - 1];
        int at = get_packet_offset_at_index(packet, proto_index - 1);
        if (below == PROTO_UDP && at >= 0 && (unsigned)at + 8 <= caplen && (unsigned)at + 8 == start) {
            unsigned ulen = da_be16(packet->data + at + 4);
            if (ulen >= 8 && ulen - 8 < *n) {
                *n = ulen - 8;
            }
        } else if (below == PROTO_TCP) {
            if (*n < 2) {
                return false;
            }
            start += 2; /* the 2-byte message length (RFC 1035 section 4.2.2) */
            *n -= 2;
        }
    }
    *p = packet->data + start;
    return true;
}

static const struct da_view *da_view_of(const ipacket_t *packet, mmt_proto_index_t proto_index)
{
    static _Thread_local struct {
        bool valid;
        const ipacket_t *packet;
        const uint8_t *data;
        uint64_t packet_id;
        unsigned index;
        struct da_view view;
    } last;
    static const struct da_view none;
    const uint8_t *p;
    unsigned n;

    if (last.valid && last.packet == packet && last.data == packet->data && last.packet_id == packet->packet_id
        && last.index == proto_index) {
        return &last.view;
    }
    if (!da_layer(packet, proto_index, &p, &n)) {
        return &none;
    }
    da_parse(p, n, &last.view);
    last.packet = packet;
    last.data = packet->data;
    last.packet_id = packet->packet_id;
    last.index = proto_index;
    last.valid = true;
    return &last.view;
}

/* --- the extraction hooks (on both protocols) --- */

int dns_answers_example_hook_extract_qname(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                           attribute_t *extracted_data)
{
    const struct da_view *v = da_view_of(packet, proto_index);
    mmt_binary_data_t *out = extracted_data->data;
    size_t n;

    if (!v->has_qname) {
        return 0;
    }
    n = strlen(v->qname);
    memcpy(out->data, v->qname, n + 1);
    out->len = (uint32_t)n;
    return 1;
}

int dns_answers_example_hook_extract_a_count(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                             attribute_t *extracted_data)
{
    const struct da_view *v = da_view_of(packet, proto_index);

    if (!v->valid) {
        return 0;
    }
    *(uint16_t *)extracted_data->data = v->a_count;
    return 1;
}

int dns_answers_example_hook_extract_a_ttl_min(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                               attribute_t *extracted_data)
{
    const struct da_view *v = da_view_of(packet, proto_index);

    if (v->a_count == 0) {
        return 0;
    }
    *(uint32_t *)extracted_data->data = v->a_ttl_min;
    return 1;
}

int dns_answers_example_hook_extract_a_ttl_max(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                               attribute_t *extracted_data)
{
    const struct da_view *v = da_view_of(packet, proto_index);

    if (v->a_count == 0) {
        return 0;
    }
    *(uint32_t *)extracted_data->data = v->a_ttl_max;
    return 1;
}

int dns_answers_example_hook_extract_answer_ttl_min(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                                    attribute_t *extracted_data)
{
    const struct da_view *v = da_view_of(packet, proto_index);

    if (!v->has_answer_ttl) {
        return 0;
    }
    *(uint32_t *)extracted_data->data = v->answer_ttl_min;
    return 1;
}

int dns_answers_example_hook_extract_a_addresses(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                                 attribute_t *extracted_data)
{
    const struct da_view *v = da_view_of(packet, proto_index);
    mmt_binary_var_data_t *out = extracted_data->data;

    if (v->n_addrs == 0) {
        return 0;
    }
    memcpy(out->data, v->addrs, 4 * v->n_addrs);
    out->len = 4 * v->n_addrs;
    return 1;
}

/* --- the extension of mmt-dpi's dns --- */

static attribute_metadata_t da_on_dns[] = {
    {.id = 101, .alias = "qname", .data_type = MMT_STRING_DATA, .data_len = BINARY_64DATA_TYPE_LEN,
     .position_in_packet = POSITION_NOT_KNOWN, .scope = SCOPE_PACKET,
     .extraction_function = dns_answers_example_hook_extract_qname},
    {.id = 102, .alias = "a_count", .data_type = MMT_U16_DATA, .data_len = 2, .position_in_packet = POSITION_NOT_KNOWN,
     .scope = SCOPE_PACKET, .extraction_function = dns_answers_example_hook_extract_a_count},
    {.id = 103, .alias = "a_ttl_min", .data_type = MMT_U32_DATA, .data_len = 4,
     .position_in_packet = POSITION_NOT_KNOWN, .scope = SCOPE_PACKET,
     .extraction_function = dns_answers_example_hook_extract_a_ttl_min},
    {.id = 104, .alias = "a_ttl_max", .data_type = MMT_U32_DATA, .data_len = 4,
     .position_in_packet = POSITION_NOT_KNOWN, .scope = SCOPE_PACKET,
     .extraction_function = dns_answers_example_hook_extract_a_ttl_max},
    {.id = 105, .alias = "answer_ttl_min", .data_type = MMT_U32_DATA, .data_len = 4,
     .position_in_packet = POSITION_NOT_KNOWN, .scope = SCOPE_PACKET,
     .extraction_function = dns_answers_example_hook_extract_answer_ttl_min},
    {.id = 106, .alias = "a_addresses", .data_type = MMT_BINARY_VAR_DATA, .data_len = sizeof(mmt_binary_var_data_t),
     .position_in_packet = POSITION_NOT_KNOWN, .scope = SCOPE_PACKET,
     .extraction_function = dns_answers_example_hook_extract_a_addresses},
};

/*
 * No parent: nothing classifies the plugin's own protocol on real traffic.
 * Registers the attributes on mmt-dpi's dns instead (libmmt_tcpip.so loads
 * first: its file name sorts before mmtp_dns_answers_example.so); returns 1,
 * or 0 to fail the load (no dns, or an attribute id or name already taken).
 */
int dns_answers_example_hook_register_parents(protocol_t *protocol_struct)
{
    protocol_t *dns = get_protocol_struct_by_id(PROTO_DNS);
    size_t i;

    (void)protocol_struct;
    if (dns == NULL) {
        return 0;
    }
    for (i = 0; i < sizeof(da_on_dns) / sizeof(da_on_dns[0]); i++) {
        if (!register_attribute_with_protocol(dns, &da_on_dns[i])) {
            return 0;
        }
    }
    return 1;
}
