/*
 * src/tftp_example_impl.c: the hooks of the tftp_example plugin (issue #179).
 *
 * TFTP, RFC 1350 (options: RFC 2347). Every packet starts with a 2-byte
 * opcode:
 *
 *   1 RRQ, 2 WRQ   filename NUL mode NUL [option NUL value NUL]...
 *   3 DATA         block (2), 0-512 data bytes
 *   4 ACK          block (2)
 *   5 ERROR        error code (2), message NUL
 *   6 OACK         [option NUL value NUL]... (RFC 2347)
 *
 * Every attribute is read from the packet alone (no session state): the
 * layer's bytes end where the UDP length says (a short frame has Ethernet
 * padding after it) or where the capture ends.
 *
 * Classification (tftp_example_hook_register_parents, weight 4, before
 * mmt-dpi's own TFTP): a read or write request to UDP port 69, with a file
 * name and one of the three modes of RFC 1350, claims its UDP session. The
 * server answers from a port of its own (RFC 1350 section 4, the transfer
 * identifiers), so each request is recorded in a small table, per thread
 * (mmt-dpi runs a handler on one thread): a DATA, ACK, ERROR or OACK packet
 * between the requesting client's address and port and the server's address
 * claims the transfer's session too. An entry expires 120 s after the last
 * packet of its transfer; the table keeps 256 transfers, a new one replacing
 * the oldest of the 4 slots it may use.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "data_defs.h"
#include "plugin_defs.h"
#include "tcpip/mmt_tcpip.h"

#include "tftp_example_mmt_plugin.h"

#define TF_PORT 69
#define TF_SLOTS 256
#define TF_WAYS 4
#define TF_TTL 120

enum { TF_RRQ = 1, TF_WRQ = 2, TF_DATA = 3, TF_ACK = 4, TF_ERROR = 5, TF_OACK = 6 };

/* What one packet reports. */
struct tf_view {
    bool valid;      /* at least an opcode */
    uint16_t opcode;
    bool request;    /* RRQ or WRQ with a NUL-terminated file name */
    const uint8_t *name;
    unsigned name_len;
    bool has_ext;
    char ext[64];
    bool has_mode;
    char mode[64];
    bool has_options;
    uint8_t options;
    bool has_block;
    uint16_t block;
    bool has_data;
    uint16_t data_len;
    bool has_error;
    uint16_t error_code;
    bool has_msg;
    const uint8_t *msg;
    unsigned msg_len;
};

static uint16_t tf_be16(const uint8_t *p)
{
    return (uint16_t)((p[0] << 8) | p[1]);
}

static char tf_lower(uint8_t c)
{
    return (char)(c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c);
}

/* The length of the NUL-terminated string at p[0..n), or -1 without a NUL. */
static long tf_strlen(const uint8_t *p, unsigned n)
{
    const uint8_t *z = memchr(p, 0, n);
    return z == NULL ? -1 : (long)(z - p);
}

/* Copies a string lower-cased, at most 63 bytes, NUL-terminated. */
static void tf_copy_lower(char out[64], const uint8_t *p, unsigned n)
{
    unsigned i;

    if (n > 63) {
        n = 63;
    }
    for (i = 0; i < n; i++) {
        out[i] = tf_lower(p[i]);
    }
    out[n] = '\0';
}

static bool tf_mode_known(const char *mode)
{
    return strcmp(mode, "netascii") == 0 || strcmp(mode, "octet") == 0 || strcmp(mode, "mail") == 0;
}

/* Counts the option name/value pairs of p[0..n) (RFC 2347); stops at a pair without its NULs. */
static uint8_t tf_options(const uint8_t *p, unsigned n)
{
    unsigned pos = 0, count = 0;
    long a, b;

    while (pos < n && count < 255) {
        a = tf_strlen(p + pos, n - pos);
        if (a <= 0) {
            break;
        }
        b = tf_strlen(p + pos + (unsigned)a + 1, n - pos - (unsigned)a - 1);
        if (b < 0) {
            break;
        }
        pos += (unsigned)a + 1 + (unsigned)b + 1;
        count++;
        if (pos > n) {
            break;
        }
    }
    return (uint8_t)count;
}

static void tf_parse(const uint8_t *p, unsigned n, struct tf_view *v)
{
    long name, mode;
    unsigned i, dot;

    memset(v, 0, sizeof(*v));
    if (n < 2) {
        return;
    }
    v->valid = true;
    v->opcode = tf_be16(p);
    switch (v->opcode) {
    case TF_RRQ:
    case TF_WRQ:
        name = tf_strlen(p + 2, n - 2);
        if (name < 0) {
            return;
        }
        v->request = true;
        v->name = p + 2;
        v->name_len = (unsigned)name;
        for (dot = 0, i = 0; i < v->name_len; i++) {
            if (v->name[i] == '.') {
                dot = i + 1;
            } else if (v->name[i] == '/' || v->name[i] == '\\') {
                dot = 0; /* a dot in a directory name is no suffix */
            }
        }
        if (dot > 0 && dot < v->name_len) {
            v->has_ext = true;
            tf_copy_lower(v->ext, v->name + dot, v->name_len - dot);
        }
        i = 2 + (unsigned)name + 1;
        if (i > n) {
            return;
        }
        mode = tf_strlen(p + i, n - i);
        if (mode < 0) {
            return;
        }
        v->has_mode = true;
        tf_copy_lower(v->mode, p + i, (unsigned)mode);
        i += (unsigned)mode + 1;
        v->has_options = true;
        v->options = i < n ? tf_options(p + i, n - i) : 0;
        break;
    case TF_DATA:
    case TF_ACK:
        if (n >= 4) {
            v->has_block = true;
            v->block = tf_be16(p + 2);
            if (v->opcode == TF_DATA) {
                v->has_data = true;
                v->data_len = (uint16_t)(n - 4 > 0xffff ? 0xffff : n - 4);
            }
        }
        break;
    case TF_ERROR:
        if (n >= 4) {
            v->has_error = true;
            v->error_code = tf_be16(p + 2);
            name = tf_strlen(p + 4, n - 4);
            if (name >= 0) {
                v->has_msg = true;
                v->msg = p + 4;
                v->msg_len = (unsigned)name;
            }
        }
        break;
    case TF_OACK:
        v->has_options = true;
        v->options = tf_options(p + 2, n - 2);
        break;
    default:
        v->valid = false; /* not TFTP */
        break;
    }
}

/* A request a server can act on: a file name and one of RFC 1350's modes. */
static bool tf_is_request(const uint8_t *p, unsigned n)
{
    struct tf_view v;

    tf_parse(p, n, &v);
    return v.request && v.name_len > 0 && v.has_mode && tf_mode_known(v.mode);
}

/* --- the layer's bytes --- */

/* The UDP payload of the packet whose UDP header is at udp: its start and length. */
static bool tf_udp_payload(const ipacket_t *ipacket, unsigned udp, unsigned *start, unsigned *len)
{
    unsigned caplen = ipacket->p_hdr->caplen, ulen;

    if (udp > caplen || caplen - udp < 8) {
        return false;
    }
    ulen = tf_be16(ipacket->data + udp + 4);
    *start = udp + 8;
    *len = caplen - *start;
    if (ulen >= 8 && ulen - 8 < *len) {
        *len = ulen - 8;
    }
    return true;
}

/* The bytes of the layer at proto_index. */
static bool tf_layer(const ipacket_t *packet, unsigned proto_index, const uint8_t **p, unsigned *n)
{
    unsigned caplen = packet->p_hdr->caplen, start, len;
    int offset = get_packet_offset_at_index(packet, proto_index);

    if (offset < 0 || (unsigned)offset > caplen) {
        return false;
    }
    if (proto_index > 0 && packet->proto_hierarchy->proto_path[proto_index - 1] == PROTO_UDP) {
        int udp = get_packet_offset_at_index(packet, proto_index - 1);
        if (udp >= 0 && tf_udp_payload(packet, (unsigned)udp, &start, &len) && start == (unsigned)offset) {
            *p = packet->data + start;
            *n = len;
            return true;
        }
    }
    *p = packet->data + offset;
    *n = caplen - (unsigned)offset;
    return true;
}

/* The view of a packet, parsed once per packet and layer (per thread). */
static const struct tf_view *tf_view_of(const ipacket_t *packet, mmt_proto_index_t proto_index)
{
    static _Thread_local struct {
        bool valid;
        const ipacket_t *packet;
        const uint8_t *data;
        uint64_t packet_id;
        unsigned index;
        struct tf_view view;
    } last;
    static const struct tf_view none;
    const uint8_t *p;
    unsigned n;

    if (last.valid && last.packet == packet && last.data == packet->data && last.packet_id == packet->packet_id
        && last.index == proto_index) {
        return &last.view;
    }
    if (!tf_layer(packet, proto_index, &p, &n)) {
        return &none;
    }
    tf_parse(p, n, &last.view);
    last.packet = packet;
    last.data = packet->data;
    last.packet_id = packet->packet_id;
    last.index = proto_index;
    last.valid = true;
    return &last.view;
}

/* --- the classification --- */

struct tf_endpoint {
    uint8_t addr[16];
    uint16_t port;
};

struct tf_transfer {
    bool used;
    uint8_t family;
    struct tf_endpoint client;
    uint8_t server[16];
    long last;
};

static _Thread_local struct tf_transfer tf_table[TF_SLOTS];

/* The source and destination addresses of the IP layer before UDP; the family is 4 or 6, 0 when unknown. */
static uint8_t tf_addresses(const ipacket_t *ipacket, unsigned udp_index, uint8_t src[16], uint8_t dst[16])
{
    unsigned caplen = ipacket->p_hdr->caplen, ip;
    int offset;
    uint32_t proto;

    memset(src, 0, 16);
    memset(dst, 0, 16);
    if (udp_index == 0) {
        return 0;
    }
    offset = get_packet_offset_at_index(ipacket, udp_index - 1);
    proto = ipacket->proto_hierarchy->proto_path[udp_index - 1];
    if (offset < 0) {
        return 0;
    }
    ip = (unsigned)offset;
    if (proto == PROTO_IP && ip <= caplen && caplen - ip >= 20) {
        memcpy(src, ipacket->data + ip + 12, 4);
        memcpy(dst, ipacket->data + ip + 16, 4);
        return 4;
    }
    if (proto == PROTO_IPV6 && ip <= caplen && caplen - ip >= 40) {
        memcpy(src, ipacket->data + ip + 8, 16);
        memcpy(dst, ipacket->data + ip + 24, 16);
        return 6;
    }
    return 0;
}

static unsigned tf_hash(const uint8_t addr[16], uint16_t port)
{
    uint32_t h = 2166136261u;
    unsigned i;

    for (i = 0; i < 16; i++) {
        h = (h ^ addr[i]) * 16777619u;
    }
    h = (h ^ (port & 0xff)) * 16777619u;
    h = (h ^ (port >> 8)) * 16777619u;
    return h % TF_SLOTS;
}

static void tf_record(uint8_t family, const uint8_t client[16], uint16_t port, const uint8_t server[16], long now)
{
    unsigned h = tf_hash(client, port), w, oldest = h;
    struct tf_transfer *t;

    for (w = 0; w < TF_WAYS; w++) {
        t = &tf_table[(h + w) % TF_SLOTS];
        if (!t->used || now - t->last >= TF_TTL
            || (t->family == family && t->client.port == port && memcmp(t->client.addr, client, 16) == 0)) {
            oldest = (h + w) % TF_SLOTS;
            break;
        }
        if (t->last < tf_table[oldest].last) {
            oldest = (h + w) % TF_SLOTS;
        }
    }
    t = &tf_table[oldest];
    t->used = true;
    t->family = family;
    memcpy(t->client.addr, client, 16);
    t->client.port = port;
    memcpy(t->server, server, 16);
    t->last = now;
}

/* Whether (client, port) requested a transfer from server in the last TF_TTL seconds; refreshes it. */
static bool tf_lookup(uint8_t family, const uint8_t client[16], uint16_t port, const uint8_t server[16], long now)
{
    unsigned h = tf_hash(client, port), w;
    struct tf_transfer *t;

    for (w = 0; w < TF_WAYS; w++) {
        t = &tf_table[(h + w) % TF_SLOTS];
        if (t->used && t->family == family && t->client.port == port && now - t->last < TF_TTL
            && memcmp(t->client.addr, client, 16) == 0 && memcmp(t->server, server, 16) == 0) {
            t->last = now;
            return true;
        }
    }
    return false;
}

static mmt_classify_verdict_t classify_after_udp(ipacket_t *ipacket, unsigned previous_index)
{
    unsigned start, len;
    int udp = get_packet_offset_at_index(ipacket, previous_index);
    uint16_t sport, dport, opcode;
    uint8_t src[16], dst[16], family;
    long now = (long)ipacket->p_hdr->ts.tv_sec;
    classified_proto_t next;
    bool claim = false;

    if (udp < 0 || !tf_udp_payload(ipacket, (unsigned)udp, &start, &len) || len < 4) {
        return MMT_CLASSIFY_SKIP;
    }
    sport = tf_be16(ipacket->data + udp);
    dport = tf_be16(ipacket->data + udp + 2);
    opcode = tf_be16(ipacket->data + start);
    family = tf_addresses(ipacket, previous_index, src, dst);
    if (dport == TF_PORT && (opcode == TF_RRQ || opcode == TF_WRQ)) {
        if (tf_is_request(ipacket->data + start, len)) {
            claim = true;
            if (family != 0) {
                tf_record(family, src, sport, dst, now);
            }
        }
    } else if (family != 0 && opcode >= TF_DATA && opcode <= TF_OACK) {
        /* Server to client, or client to the server's transfer port. */
        claim = tf_lookup(family, dst, dport, src, now) || tf_lookup(family, src, sport, dst, now);
    }
    if (!claim) {
        return MMT_CLASSIFY_SKIP;
    }
    memset(&next, 0, sizeof(next));
    next.proto_id = PROTO_TFTP_EXAMPLE;
    next.offset = 8;
    next.status = Classified;
    if (!set_classified_proto(ipacket, previous_index + 1, next)) {
        return MMT_CLASSIFY_SKIP;
    }
    return MMT_CLASSIFY_MATCHED;
}

/* --- the extraction hooks --- */

static int tf_u16_out(attribute_t *extracted_data, bool present, uint16_t value)
{
    if (!present) {
        return 0;
    }
    *(uint16_t *)extracted_data->data = value;
    return 1;
}

static int tf_string_out(attribute_t *extracted_data, bool present, const void *data, size_t len)
{
    mmt_binary_data_t *out = extracted_data->data;

    if (!present) {
        return 0;
    }
    /* As the generated code fills MMT_STRING_DATA: at most sizeof(data) - 1 bytes, then a NUL. */
    if (len > sizeof(out->data) - 1) {
        len = sizeof(out->data) - 1;
    }
    memcpy(out->data, data, len);
    out->data[len] = '\0';
    out->len = (uint32_t)len;
    return 1;
}

int tftp_example_hook_extract_opcode(const ipacket_t *packet, mmt_proto_index_t proto_index, attribute_t *extracted_data)
{
    const struct tf_view *v = tf_view_of(packet, proto_index);

    return tf_u16_out(extracted_data, v->valid, v->opcode);
}

int tftp_example_hook_extract_filename(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                       attribute_t *extracted_data)
{
    const struct tf_view *v = tf_view_of(packet, proto_index);
    mmt_binary_var_data_t *out = extracted_data->data;
    size_t n;

    if (!v->request) {
        return 0;
    }
    n = v->name_len < sizeof(out->data) ? v->name_len : sizeof(out->data);
    memcpy(out->data, v->name, n);
    out->len = (uint32_t)n;
    return 1;
}

int tftp_example_hook_extract_extension(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                        attribute_t *extracted_data)
{
    const struct tf_view *v = tf_view_of(packet, proto_index);

    return tf_string_out(extracted_data, v->has_ext, v->ext, strlen(v->ext));
}

int tftp_example_hook_extract_mode(const ipacket_t *packet, mmt_proto_index_t proto_index, attribute_t *extracted_data)
{
    const struct tf_view *v = tf_view_of(packet, proto_index);

    return tf_string_out(extracted_data, v->has_mode, v->mode, strlen(v->mode));
}

int tftp_example_hook_extract_option_count(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                           attribute_t *extracted_data)
{
    const struct tf_view *v = tf_view_of(packet, proto_index);

    if (!v->has_options) {
        return 0;
    }
    *(uint8_t *)extracted_data->data = v->options;
    return 1;
}

int tftp_example_hook_extract_block(const ipacket_t *packet, mmt_proto_index_t proto_index, attribute_t *extracted_data)
{
    const struct tf_view *v = tf_view_of(packet, proto_index);

    return tf_u16_out(extracted_data, v->has_block, v->block);
}

int tftp_example_hook_extract_data_len(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                       attribute_t *extracted_data)
{
    const struct tf_view *v = tf_view_of(packet, proto_index);

    return tf_u16_out(extracted_data, v->has_data, v->data_len);
}

int tftp_example_hook_extract_error_code(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                         attribute_t *extracted_data)
{
    const struct tf_view *v = tf_view_of(packet, proto_index);

    return tf_u16_out(extracted_data, v->has_error, v->error_code);
}

int tftp_example_hook_extract_error_msg(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                        attribute_t *extracted_data)
{
    const struct tf_view *v = tf_view_of(packet, proto_index);

    return tf_string_out(extracted_data, v->has_msg, v->msg, v->msg_len);
}

int tftp_example_hook_extract_is_request(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                         attribute_t *extracted_data)
{
    const struct tf_view *v = tf_view_of(packet, proto_index);

    if (!v->valid) {
        return 0;
    }
    *(uint8_t *)extracted_data->data = v->request ? 1 : 0;
    return 1;
}

/* Attaches the protocol to UDP (classify_after_udp); returns 1, or 0 to fail the load. */
int tftp_example_hook_register_parents(protocol_t *protocol_struct)
{
    (void)protocol_struct;
    /* Weight 4: before mmt-dpi's own TFTP, which would take port 69. */
    return register_classification_function_with_parent_protocol(PROTO_UDP, classify_after_udp, 4) ? 1 : 0;
}
