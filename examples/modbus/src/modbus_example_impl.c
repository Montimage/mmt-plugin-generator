/*
 * src/modbus_example_impl.c: the hooks of the modbus_example plugin (issues #183 and #189).
 *
 * Modbus/TCP: a 7-byte MBAP header (transaction identifier, protocol
 * identifier, length, unit identifier; Modbus Messaging on TCP/IP
 * Implementation Guide V1.0b section 3.1), then the PDU (the function code and
 * its data; MODBUS Application Protocol Specification V1.1b3). The length
 * counts the bytes after it, the unit identifier included, so one ADU is
 * 6 + length bytes. A packet whose captured bytes do not hold the whole first
 * ADU, whose protocol identifier is not 0, or whose length is under 2 reports
 * nothing. When a segment carries several ADUs, the first one is reported.
 *
 * The classifier keeps the port-502 behavior the example had at #183: a TCP
 * segment with a payload is Modbus when its source or destination port is 502.
 * On every other port the payload itself has to say so: the first bytes are a
 * well-formed MBAP header with protocol identifier 0, a length of 2 to 254 and
 * a valid public function code. A complete ADU also passes the PDU shape
 * checks below; later ADUs in the segment are checked the same way. A valid
 * ADU trailing a complete ADU is accepted as TCP segmentation, but a split
 * first ADU is not enough to classify the session: the bytes in hand must
 * contain one complete, well-formed ADU before the session becomes Modbus.
 *
 * The direction decides the PDU fields: read responses (function codes 1 to
 * 4) do not repeat their start address and quantity, while write responses of
 * function codes 5, 6, 15 and 16 echo them. On port 502 the direction is the
 * port, as before. Elsewhere the session remembers which packet direction is
 * the request's: definite PDU shapes decide first (an exception, a
 * non-length-6 read response, a write-multiple request or response), then the
 * service/ephemeral port pair, then the session's setup direction. Later
 * definite evidence that contradicts the first inference flips it. In the
 * harness's direct packet tests there is no TCP session: an exception is a
 * response, a write-multiple ADU of length 6 is the response, and a read ADU
 * whose length is not 6 is the response (a length-6 read response is read as
 * a request, the ambiguous case). Function codes 5 and 6 report the same
 * fields in both directions, so their echo needs no distinction.
 *
 * mmt-dpi has no TCP reassembly for a plugin: an ADU split over segments is
 * not reported, and a split first ADU is not enough to classify the session.
 * The GSBP-CP traces of #189 put each ADU in one segment.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "data_defs.h"
#include "mmt_core.h"
#include "plugin_defs.h"
#include "tcpip/mmt_tcpip.h"

#include "modbus_example_mmt_plugin.h"

#define MBAP_LEN 7
#define MBAP_LEN_FIELD_MAX 254  /* the unit identifier and the largest Modbus PDU, 253 bytes */
#define MB_WRITE_VALUES_MAX 255 /* one byte count */
#define MB_SESSION_TIMEOUT 600  /* mmt-dpi's long session timeout, as for other persistent TCP protocols */
#define MB_EPHEMERAL_PORT 49152

#define MB_DIR_UNKNOWN (-1)
#define MB_DIR_REQUEST 0
#define MB_DIR_RESPONSE 1

#define MB_FC_READ_COILS 1
#define MB_FC_READ_DISCRETE_INPUTS 2
#define MB_FC_READ_HOLDING_REGISTERS 3
#define MB_FC_READ_INPUT_REGISTERS 4
#define MB_FC_WRITE_SINGLE_COIL 5
#define MB_FC_WRITE_SINGLE_REGISTER 6
#define MB_FC_WRITE_MULTIPLE_COILS 15
#define MB_FC_WRITE_MULTIPLE_REGISTERS 16

struct mb_header {
    uint16_t transaction_id;
    uint16_t protocol_id;
    uint16_t length;
    unsigned total;
    uint8_t unit_id;
    uint8_t function_code;
    uint8_t exception;
};

struct mb_view {
    bool valid;
    bool response;
    uint16_t transaction_id;
    uint16_t protocol_id;
    uint16_t length;
    uint8_t unit_id;
    uint8_t function_code;
    uint8_t exception;
    uint8_t exception_code;
    uint16_t start_address;
    uint16_t quantity;
    uint16_t write_value;
    uint8_t has_exception_code;
    uint8_t has_start_address;
    uint8_t has_quantity;
    uint8_t has_write_value;
    uint8_t write_values_len;
    uint8_t write_values[MB_WRITE_VALUES_MAX];
};

/* A TCP segment's payload. */
struct mb_segment {
    const uint8_t *p;
    unsigned base;  /* p's offset in the packet */
    unsigned n;     /* the captured bytes of the payload, without Ethernet padding */
    unsigned total; /* the payload's length (the IP length says) */
    uint32_t seq;
    uint16_t sport;
    uint16_t dport;
};

struct mb_session {
    uint8_t direction_known;
    uint8_t request_dir; /* the packet direction (0/1) of requests, when known */
    uint8_t stamped;
    uint64_t packet_id;
    struct mb_view view;
};

static uint16_t mb_be16(const uint8_t *p)
{
    return (uint16_t)(((unsigned)p[0] << 8) | p[1]);
}

static uint32_t mb_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

/* The public function codes of MODBUS Application Protocol Specification V1.1b3. */
static bool mb_function_valid(uint8_t function_code)
{
    switch (function_code) {
    case 1:
    case 2:
    case 3:
    case 4:
    case 5:
    case 6:
    case 7:
    case 8:
    case 11:
    case 12:
    case 15:
    case 16:
    case 17:
    case 20:
    case 21:
    case 22:
    case 23:
    case 24:
    case 43:
        return true;
    default:
        return false;
    }
}

/* The MBAP header at p, valid for Modbus/TCP. */
static bool mb_header_at(const uint8_t *p, unsigned n, struct mb_header *h)
{
    uint8_t raw_fc;

    if (n < 8) {
        return false;
    }
    h->transaction_id = mb_be16(p);
    h->protocol_id = mb_be16(p + 2);
    h->length = mb_be16(p + 4);
    h->total = 6u + h->length;
    h->unit_id = p[6];
    raw_fc = p[7];
    h->exception = (raw_fc & 0x80) != 0 ? 1 : 0;
    h->function_code = raw_fc & 0x7f;
    return h->protocol_id == 0 && h->length >= 2 && h->length <= MBAP_LEN_FIELD_MAX
           && mb_function_valid(h->function_code);
}

/* The length constraints the function's PDU always has, request or response. */
static bool mb_length_shape_valid(const struct mb_header *h)
{
    if (h->exception) {
        return h->length == 3; /* unit id, function, exception code */
    }
    if (h->function_code >= MB_FC_READ_COILS && h->function_code <= MB_FC_READ_INPUT_REGISTERS) {
        return h->length == 6 || h->length >= 4; /* a request, or byte count and data */
    }
    if (h->function_code == MB_FC_WRITE_SINGLE_COIL || h->function_code == MB_FC_WRITE_SINGLE_REGISTER) {
        return h->length == 6;
    }
    if (h->function_code == MB_FC_WRITE_MULTIPLE_COILS || h->function_code == MB_FC_WRITE_MULTIPLE_REGISTERS) {
        return h->length == 6 || h->length >= 8; /* a response, or a request with data */
    }
    return true;
}

/* The byte counts of a complete common PDU; the uncommon functions keep the MBAP checks only. */
static bool mb_pdu_plausible(const uint8_t *p, const struct mb_header *h)
{
    if (!mb_length_shape_valid(h)) {
        return false;
    }
    if (h->exception) {
        return true;
    }
    if (h->function_code >= MB_FC_READ_COILS && h->function_code <= MB_FC_READ_INPUT_REGISTERS) {
        return h->length == 6 || (unsigned)p[8] == (unsigned)h->length - 3;
    }
    if (h->function_code == MB_FC_WRITE_MULTIPLE_COILS || h->function_code == MB_FC_WRITE_MULTIPLE_REGISTERS) {
        return h->length == 6 || (unsigned)p[12] == (unsigned)h->length - 7;
    }
    return true;
}

/* The first bytes of another ADU when fewer than a header and function byte remain. */
static bool mb_partial_prefix_valid(const uint8_t *p, unsigned n)
{
    if (n > 2 && p[2] != 0) {
        return false;
    }
    if (n > 3 && p[3] != 0) {
        return false;
    }
    if (n > 5) {
        uint16_t length = mb_be16(p + 4);
        return length >= 2 && length <= MBAP_LEN_FIELD_MAX;
    }
    return true;
}

/* Whether one complete ADU at p is well-formed. */
static bool mb_complete_adu_valid(const uint8_t *p, unsigned n, unsigned *total)
{
    struct mb_header h;

    if (!mb_header_at(p, n, &h) || h.total > n || !mb_pdu_plausible(p, &h)) {
        return false;
    }
    *total = h.total;
    return true;
}

/*
 * Whether the payload is Modbus evidence on an arbitrary port: a valid first
 * ADU (a header and function code alone are not enough evidence), then every
 * later ADU valid too, with a partial final ADU accepted as TCP segmentation.
 */
static bool mb_recognize(const uint8_t *p, unsigned n)
{
    struct mb_header first;
    unsigned pos = 0, total;

    if (!mb_header_at(p, n, &first) || !mb_length_shape_valid(&first)) {
        return false;
    }
    if (first.total > n) {
        return false; /* a split first ADU is not yet evidence */
    }
    if (!mb_pdu_plausible(p, &first)) {
        return false;
    }
    pos = first.total;
    while (pos < n) {
        if (n - pos < 8) {
            return mb_partial_prefix_valid(p + pos, n - pos);
        }
        if (!mb_complete_adu_valid(p + pos, n - pos, &total)) {
            struct mb_header h;

            /* A complete ADU, then the start of another one split by TCP. */
            return mb_header_at(p + pos, n - pos, &h) && mb_length_shape_valid(&h) && h.total > n - pos;
        }
        pos += total;
    }
    return true;
}

/* The TCP payload of the packet, TCP at tcp_index; false when there is none to read. */
static bool mb_segment_at(const ipacket_t *ipacket, unsigned tcp_index, struct mb_segment *seg)
{
    unsigned caplen = ipacket->p_hdr->caplen;
    int offset = get_packet_offset_at_index(ipacket, tcp_index);
    unsigned tcp, header, end = caplen;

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
    /* The IP length, not the capture, says where the segment ends: a short
       frame has Ethernet padding after it. */
    if (tcp_index > 0) {
        int ip_offset = get_packet_offset_at_index(ipacket, tcp_index - 1);
        uint32_t ip_proto = ipacket->proto_hierarchy->proto_path[tcp_index - 1];
        unsigned ip = ip_offset < 0 ? caplen : (unsigned)ip_offset;

        if (ip_proto == PROTO_IP && ip < caplen && caplen - ip >= 4) {
            unsigned length = mb_be16(ipacket->data + ip + 2);
            if (length > 0) { /* 0: a capture of a segmentation offload */
                end = ip + length;
            }
        } else if (ip_proto == PROTO_IPV6 && ip < caplen && caplen - ip >= 6) {
            unsigned length = mb_be16(ipacket->data + ip + 4);
            if (length > 0) { /* 0: a capture of a segmentation offload */
                end = ip + 40 + length;
            }
        }
    }
    seg->base = tcp + header;
    seg->p = ipacket->data + seg->base;
    seg->total = end > seg->base ? end - seg->base : 0;
    seg->n = seg->total < caplen - seg->base ? seg->total : caplen - seg->base;
    seg->seq = mb_be32(ipacket->data + tcp + 4);
    seg->sport = mb_be16(ipacket->data + tcp);
    seg->dport = mb_be16(ipacket->data + tcp + 2);
    return true;
}

/* The direction from port 502; -1 when the port says nothing. */
static int mb_fixed_port_direction(uint16_t sport, uint16_t dport)
{
    if (dport == 502 && sport != 502) {
        return MB_DIR_REQUEST;
    }
    if (sport == 502 && dport != 502) {
        return MB_DIR_RESPONSE;
    }
    return MB_DIR_UNKNOWN;
}

/* The direction from one service port and one ephemeral port; -1 when both look alike. */
static int mb_ephemeral_port_direction(uint16_t sport, uint16_t dport)
{
    bool sport_ephemeral = sport >= MB_EPHEMERAL_PORT;
    bool dport_ephemeral = dport >= MB_EPHEMERAL_PORT;

    if (sport_ephemeral == dport_ephemeral) {
        return MB_DIR_UNKNOWN;
    }
    return dport_ephemeral ? MB_DIR_RESPONSE : MB_DIR_REQUEST;
}

/* The direction inferred from the ADU alone when it is definite; -1 when ambiguous. */
static int mb_shape_direction(const struct mb_header *h)
{
    if (!mb_length_shape_valid(h)) {
        return MB_DIR_UNKNOWN;
    }
    if (h->exception) {
        return MB_DIR_RESPONSE;
    }
    if (h->function_code >= MB_FC_READ_COILS && h->function_code <= MB_FC_READ_INPUT_REGISTERS) {
        return h->length == 6 ? MB_DIR_UNKNOWN : MB_DIR_RESPONSE;
    }
    if (h->function_code == MB_FC_WRITE_MULTIPLE_COILS || h->function_code == MB_FC_WRITE_MULTIPLE_REGISTERS) {
        return h->length == 6 ? MB_DIR_RESPONSE : MB_DIR_REQUEST;
    }
    return MB_DIR_UNKNOWN;
}

/* The direction from the session's first packet, weakest because a capture can join mid-stream. */
static int mb_setup_direction(const ipacket_t *packet, unsigned dir)
{
    if (packet->session == NULL) {
        return MB_DIR_UNKNOWN;
    }
    return dir == (get_session_setup_direction(packet->session) & 1) ? MB_DIR_REQUEST : MB_DIR_RESPONSE;
}

/* Definite direction evidence in this segment; malformed bytes cannot flip a session. */
static int mb_shape_direction_in_segment(const uint8_t *p, unsigned n, const struct mb_header *h)
{
    if (!mb_length_shape_valid(h) || (h->total <= n && !mb_pdu_plausible(p, h))) {
        return MB_DIR_UNKNOWN;
    }
    return mb_shape_direction(h);
}

/* How the first valid ADU of a session decides which packet direction is the request's. */
static int mb_choose_direction(const ipacket_t *packet, const struct mb_segment *seg, const struct mb_header *h,
                               unsigned dir)
{
    int direction = mb_fixed_port_direction(seg->sport, seg->dport);

    if (direction != MB_DIR_UNKNOWN) {
        return direction;
    }
    direction = mb_shape_direction(h);
    if (direction != MB_DIR_UNKNOWN) {
        return direction;
    }
    direction = mb_ephemeral_port_direction(seg->sport, seg->dport);
    if (direction != MB_DIR_UNKNOWN) {
        return direction;
    }
    return mb_setup_direction(packet, dir);
}

/* The response direction inferred from the ADU alone, for a packet without TCP. */
static bool mb_response_of_shape(uint8_t function_code, uint16_t length, bool exception)
{
    if (exception) {
        return true;
    }
    if (function_code >= MB_FC_READ_COILS && function_code <= MB_FC_READ_INPUT_REGISTERS) {
        return length != 6;
    }
    if (function_code == MB_FC_WRITE_MULTIPLE_COILS || function_code == MB_FC_WRITE_MULTIPLE_REGISTERS) {
        return length == 6;
    }
    return false;
}

static void mb_parse(const uint8_t *p, unsigned n, int direction, struct mb_view *v)
{
    uint16_t length, total;
    uint8_t raw_fc;
    bool exception;

    memset(v, 0, sizeof(*v));
    if (n < 8) {
        return;
    }
    v->transaction_id = mb_be16(p);
    v->protocol_id = mb_be16(p + 2);
    length = mb_be16(p + 4);
    v->length = length;
    v->unit_id = p[6];
    raw_fc = p[7];
    exception = (raw_fc & 0x80) != 0;
    v->function_code = raw_fc & 0x7f;
    v->exception = exception ? 1 : 0;
    if (v->protocol_id != 0 || length < 2 || length > MBAP_LEN_FIELD_MAX) {
        return;
    }
    total = (uint16_t)(6 + length);
    if (total > n) {
        return;
    }
    v->valid = true;
    v->response = direction >= 0 ? direction == 1
                                 : mb_response_of_shape(v->function_code, length, exception);

    if (exception) {
        if (total >= 9) {
            v->exception_code = p[8];
            v->has_exception_code = 1;
        }
        return;
    }

    if (v->function_code >= MB_FC_READ_COILS && v->function_code <= MB_FC_READ_INPUT_REGISTERS) {
        if (!v->response && total >= 12) {
            v->start_address = mb_be16(p + 8);
            v->quantity = mb_be16(p + 10);
            v->has_start_address = v->has_quantity = 1;
        }
    } else if (v->function_code == MB_FC_WRITE_SINGLE_COIL || v->function_code == MB_FC_WRITE_SINGLE_REGISTER) {
        if (total >= 12) {
            v->start_address = mb_be16(p + 8);
            v->write_value = mb_be16(p + 10);
            v->has_start_address = v->has_write_value = 1;
        }
    } else if (v->function_code == MB_FC_WRITE_MULTIPLE_COILS
               || v->function_code == MB_FC_WRITE_MULTIPLE_REGISTERS) {
        if (total >= 12) {
            unsigned count;
            v->start_address = mb_be16(p + 8);
            v->quantity = mb_be16(p + 10);
            v->has_start_address = v->has_quantity = 1;
            if (!v->response && total >= 13) {
                unsigned available = total - 13;
                count = p[12];
                if (count > available) {
                    count = available;
                }
                if (count > MB_WRITE_VALUES_MAX) {
                    count = MB_WRITE_VALUES_MAX;
                }
                memcpy(v->write_values, p + 13, count);
                v->write_values_len = (uint8_t)count;
            }
        }
    }
}

/* Parses a packet of a session this plugin owns, once per packet. */
static void mb_session_packet(const ipacket_t *ipacket, unsigned tcp_index, unsigned proto_index,
                              struct mb_session *s)
{
    struct mb_segment seg;
    struct mb_header h;
    bool have_header;
    unsigned dir = 0;
    int shape = MB_DIR_UNKNOWN;
    int direction = MB_DIR_UNKNOWN;
    int chosen;
    int fixed;

    (void)proto_index;
    if (s->stamped && s->packet_id == ipacket->packet_id) {
        return;
    }
    s->stamped = 1;
    s->packet_id = ipacket->packet_id;
    memset(&s->view, 0, sizeof(s->view));
    if (!mb_segment_at(ipacket, tcp_index, &seg) || seg.n == 0) {
        return;
    }
    have_header = mb_header_at(seg.p, seg.n, &h);
    if (ipacket->session != NULL) {
        dir = get_session_last_packet_direction(ipacket->session) & 1;
    }
    if (have_header) {
        shape = mb_shape_direction_in_segment(seg.p, seg.n, &h);
    }
    fixed = mb_fixed_port_direction(seg.sport, seg.dport);
    if (fixed != MB_DIR_UNKNOWN) {
        direction = fixed; /* port 502 decides every packet, exactly as before #189 */
    } else if (s->direction_known) {
        direction = dir == s->request_dir ? MB_DIR_REQUEST : MB_DIR_RESPONSE;
        if (shape != MB_DIR_UNKNOWN && shape != direction) {
            s->request_dir = shape == MB_DIR_REQUEST ? (uint8_t)dir : (uint8_t)(dir ^ 1);
            direction = shape;
        }
    } else if (have_header) {
        chosen = mb_choose_direction(ipacket, &seg, &h, dir);
        if (chosen != MB_DIR_UNKNOWN) {
            s->direction_known = 1;
            s->request_dir = chosen == MB_DIR_REQUEST ? (uint8_t)dir : (uint8_t)(dir ^ 1);
            direction = chosen;
        }
    }
    mb_parse(seg.p, seg.n, direction, &s->view);
}

static bool mb_tcp_below(const ipacket_t *packet, mmt_proto_index_t proto_index, unsigned *tcp_index)
{
    if (proto_index == 0 || packet->proto_hierarchy->proto_path[proto_index - 1] != PROTO_TCP) {
        return false;
    }
    *tcp_index = proto_index - 1;
    return true;
}

/* The direction from the TCP header below the Modbus layer; -1 when unknown. */
static int mb_direction(const ipacket_t *packet, mmt_proto_index_t proto_index)
{
    unsigned caplen = packet->p_hdr->caplen;
    int offset;

    if (proto_index == 0 || packet->proto_hierarchy->proto_path[proto_index - 1] != PROTO_TCP) {
        return -1;
    }
    offset = get_packet_offset_at_index(packet, proto_index - 1);
    if (offset < 0 || (unsigned)offset > caplen || caplen - (unsigned)offset < 4) {
        return -1;
    }
    return mb_fixed_port_direction(mb_be16(packet->data + offset), mb_be16(packet->data + offset + 2));
}

static const struct mb_view *mb_view_of(const ipacket_t *packet, mmt_proto_index_t proto_index)
{
    static _Thread_local struct {
        bool valid;
        const ipacket_t *packet;
        const uint8_t *data;
        uint64_t packet_id;
        unsigned index;
        unsigned caplen;
        struct mb_view view;
    } last;
    static const struct mb_view none;
    unsigned caplen = packet->p_hdr->caplen, start, n, tcp_index;
    int offset;

    if (packet->session != NULL && mb_tcp_below(packet, proto_index, &tcp_index)) {
        struct mb_session *s = get_proto_session_data_from_packet(packet, proto_index);
        if (s != NULL) {
            mb_session_packet(packet, tcp_index, proto_index, s);
            return &s->view;
        }
    }
    if (last.valid && last.packet == packet && last.data == packet->data && last.packet_id == packet->packet_id
        && last.index == proto_index && last.caplen == caplen) {
        return &last.view;
    }
    offset = get_packet_offset_at_index(packet, proto_index);
    if (offset < 0 || (unsigned)offset > caplen) {
        return &none;
    }
    start = (unsigned)offset;
    n = caplen - start;
    mb_parse(packet->data + start, n, mb_direction(packet, proto_index), &last.view);
    last.packet = packet;
    last.data = packet->data;
    last.packet_id = packet->packet_id;
    last.index = proto_index;
    last.caplen = caplen;
    last.valid = true;
    return &last.view;
}

/* --- the classification --- */

static bool mb_owned(const ipacket_t *ipacket, unsigned previous_index)
{
    return ipacket->session != NULL && (unsigned)ipacket->proto_hierarchy->len > previous_index + 1
           && ipacket->proto_hierarchy->proto_path[previous_index + 1] == PROTO_MODBUS_EXAMPLE;
}

/* Claims the layer above TCP for the packet's session and parses the packet into its state. */
static mmt_classify_verdict_t mb_claim(ipacket_t *ipacket, unsigned previous_index, const struct mb_segment *seg)
{
    struct mb_session *s;
    classified_proto_t next;
    int tcp_offset = get_packet_offset_at_index(ipacket, previous_index);

    if (tcp_offset < 0) {
        return MMT_CLASSIFY_SKIP;
    }
    /* The layer's session data is this plugin's state: never claim a layer
       that holds another protocol's. */
    if (ipacket->session != NULL && get_proto_session_data_from_packet(ipacket, previous_index + 1) != NULL) {
        return MMT_CLASSIFY_SKIP;
    }
    memset(&next, 0, sizeof(next));
    next.proto_id = PROTO_MODBUS_EXAMPLE;
    next.offset = (uint16_t)(seg->base - (unsigned)tcp_offset);
    next.status = Classified;
    if (!set_classified_proto(ipacket, previous_index + 1, next)) {
        return MMT_CLASSIFY_SKIP;
    }
    /* Without the state (no memory), each segment is parsed alone. */
    if (ipacket->session != NULL) {
        set_session_timeout_delay(ipacket->session, MB_SESSION_TIMEOUT);
        s = calloc(1, sizeof(*s));
        if (s != NULL) {
            set_proto_session_data(ipacket->session, s, previous_index + 1);
            mb_session_packet(ipacket, previous_index, previous_index + 1, s);
        }
    }
    return MMT_CLASSIFY_MATCHED;
}

/* A packet of a session this plugin owns: parsed (once), and still the plugin's. */
static mmt_classify_verdict_t mb_own(ipacket_t *ipacket, unsigned previous_index)
{
    struct mb_session *s = get_proto_session_data_from_packet(ipacket, previous_index + 1);

    if (s != NULL) {
        mb_session_packet(ipacket, previous_index, previous_index + 1, s);
    }
    return MMT_CLASSIFY_MATCHED;
}

/*
 * After TCP: port 502 keeps the example's port behavior; any other port is
 * Modbus only when its payload passes the MBAP recognition above.
 */
static mmt_classify_verdict_t classify_after_tcp(ipacket_t *ipacket, unsigned previous_index)
{
    struct mb_segment seg;

    if (mb_owned(ipacket, previous_index)) {
        return mb_own(ipacket, previous_index);
    }
    if (!mb_segment_at(ipacket, previous_index, &seg) || seg.n == 0) {
        return MMT_CLASSIFY_SKIP;
    }
    if (seg.sport != 502 && seg.dport != 502 && !mb_recognize(seg.p, seg.n)) {
        return MMT_CLASSIFY_SKIP;
    }
    return mb_claim(ipacket, previous_index, &seg);
}

/* --- the session data hooks --- */

/* Creates the session data of a new session (session_context = "true"). */
void modbus_example_hook_session_data_init(ipacket_t *ipacket, unsigned index)
{
    struct mb_session *s;

    /* mmt-dpi calls this again on a reclassification or an update: keep the
       state the classification created. */
    if (ipacket->session == NULL || get_proto_session_data_from_packet(ipacket, index) != NULL) {
        return;
    }
    set_session_timeout_delay(ipacket->session, MB_SESSION_TIMEOUT);
    s = calloc(1, sizeof(*s));
    if (s != NULL) {
        set_proto_session_data(ipacket->session, s, index);
    }
}

/* Frees the session data of a session. */
void modbus_example_hook_session_data_cleanup(mmt_session_t *session, unsigned index)
{
    struct mb_session *s = get_proto_session_data(session, index);

    free(s);
    set_proto_session_data(session, NULL, index);
}

/* Updates the session data from a packet. */
int modbus_example_hook_session_data_analysis(ipacket_t *ipacket, unsigned index)
{
    struct mb_session *s = get_proto_session_data_from_packet(ipacket, index);
    unsigned tcp_index;

    if (s != NULL && mb_tcp_below(ipacket, index, &tcp_index)) {
        mb_session_packet(ipacket, tcp_index, index, s);
    }
    return 0; /* MMT_CONTINUE: go on with the packet */
}

/* --- the extraction hooks --- */

static int mb_u8(attribute_t *extracted_data, unsigned value)
{
    *(uint8_t *)extracted_data->data = (uint8_t)value;
    return 1;
}

static int mb_u16(attribute_t *extracted_data, unsigned value)
{
    uint16_t v = (uint16_t)value;

    memcpy(extracted_data->data, &v, sizeof(v));
    return 1;
}

#define MB_EXTRACT_U8(name, field)                                                                         \
    int modbus_example_hook_extract_##name(const ipacket_t *packet, mmt_proto_index_t proto_index,        \
                                           attribute_t *extracted_data)                                    \
    {                                                                                                      \
        const struct mb_view *v = mb_view_of(packet, proto_index);                                         \
        return v->valid ? mb_u8(extracted_data, v->field) : 0;                                             \
    }

#define MB_EXTRACT_U16(name, field)                                                                        \
    int modbus_example_hook_extract_##name(const ipacket_t *packet, mmt_proto_index_t proto_index,        \
                                           attribute_t *extracted_data)                                    \
    {                                                                                                      \
        const struct mb_view *v = mb_view_of(packet, proto_index);                                         \
        return v->valid ? mb_u16(extracted_data, v->field) : 0;                                            \
    }

MB_EXTRACT_U16(transaction_id, transaction_id)
MB_EXTRACT_U16(protocol_id, protocol_id)
MB_EXTRACT_U16(length, length)
MB_EXTRACT_U8(unit_id, unit_id)
MB_EXTRACT_U8(function_code, function_code)
MB_EXTRACT_U8(exception, exception)

int modbus_example_hook_extract_exception_code(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                               attribute_t *extracted_data)
{
    const struct mb_view *v = mb_view_of(packet, proto_index);

    return v->valid && v->has_exception_code ? mb_u8(extracted_data, v->exception_code) : 0;
}

int modbus_example_hook_extract_start_address(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                              attribute_t *extracted_data)
{
    const struct mb_view *v = mb_view_of(packet, proto_index);

    return v->valid && v->has_start_address ? mb_u16(extracted_data, v->start_address) : 0;
}

int modbus_example_hook_extract_quantity(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                         attribute_t *extracted_data)
{
    const struct mb_view *v = mb_view_of(packet, proto_index);

    return v->valid && v->has_quantity ? mb_u16(extracted_data, v->quantity) : 0;
}

int modbus_example_hook_extract_write_value(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                            attribute_t *extracted_data)
{
    const struct mb_view *v = mb_view_of(packet, proto_index);

    return v->valid && v->has_write_value ? mb_u16(extracted_data, v->write_value) : 0;
}

int modbus_example_hook_extract_write_values(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                             attribute_t *extracted_data)
{
    const struct mb_view *v = mb_view_of(packet, proto_index);
    mmt_binary_var_data_t *out = extracted_data->data;

    if (!v->valid || v->write_values_len == 0) {
        return 0;
    }
    memcpy(out->data, v->write_values, v->write_values_len);
    out->len = v->write_values_len;
    return 1;
}

/* Attaches the protocol above TCP; the model has no generated classify. */
int modbus_example_hook_register_parents(protocol_t *protocol_struct)
{
    (void)protocol_struct;
    return register_classification_function_with_parent_protocol(PROTO_TCP, classify_after_tcp, 5) ? 1 : 0;
}
