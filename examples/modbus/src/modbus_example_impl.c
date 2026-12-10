/*
 * src/modbus_example_impl.c: the hooks of the modbus_example plugin (issue #183).
 *
 * Modbus/TCP, on TCP port 502: a 7-byte MBAP header (transaction identifier,
 * protocol identifier, length, unit identifier; Modbus Messaging on TCP/IP
 * Implementation Guide V1.0b section 3.1), then the PDU (the function code and
 * its data; MODBUS Application Protocol Specification V1.1b3). The length
 * counts the bytes after it, the unit identifier included, so one ADU is
 * 6 + length bytes. A packet whose captured bytes do not hold the whole first
 * ADU, whose protocol identifier is not 0, or whose length is under 2 reports
 * nothing. When a segment carries several ADUs, the first one is reported.
 *
 * The direction decides the PDU fields: read responses (function codes 1 to
 * 4) do not repeat their start address and quantity, while write responses of
 * function codes 5, 6, 15 and 16 echo them. With TCP below the layer the
 * direction is the port (destination 502: request; source 502: response). In
 * the harness's direct packet tests there is no TCP header: an exception is a
 * response, a write-multiple ADU of length 6 is the response, and a read ADU
 * whose length is not 6 is the response (a length-6 read response is read as
 * a request, the ambiguous case; the fields it would report are absent
 * either way only when its byte count layout cannot be a request). Function
 * codes 5 and 6 report the same fields in both directions, so their echo
 * needs no distinction.
 *
 * mmt-dpi has no TCP reassembly for a plugin: an ADU split over segments is
 * not reported. The lab and public traces this example was written from put
 * each ADU in one segment.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "data_defs.h"
#include "plugin_defs.h"
#include "tcpip/mmt_tcpip.h"

#include "modbus_example_mmt_plugin.h"

#define MBAP_LEN 7
#define MBAP_LEN_FIELD_MAX 253  /* the largest Modbus serial PDU, 253, less the function code */
#define MB_WRITE_VALUES_MAX 255 /* one byte count */

#define MB_FC_READ_COILS 1
#define MB_FC_READ_DISCRETE_INPUTS 2
#define MB_FC_READ_HOLDING_REGISTERS 3
#define MB_FC_READ_INPUT_REGISTERS 4
#define MB_FC_WRITE_SINGLE_COIL 5
#define MB_FC_WRITE_SINGLE_REGISTER 6
#define MB_FC_WRITE_MULTIPLE_COILS 15
#define MB_FC_WRITE_MULTIPLE_REGISTERS 16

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

static uint16_t mb_be16(const uint8_t *p)
{
    return (uint16_t)(((unsigned)p[0] << 8) | p[1]);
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
    uint16_t sport = mb_be16(packet->data + offset);
    uint16_t dport = mb_be16(packet->data + offset + 2);
    if (dport == 502 && sport != 502) {
        return 0;
    }
    if (sport == 502 && dport != 502) {
        return 1;
    }
    return -1;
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
    unsigned caplen = packet->p_hdr->caplen, start, n;
    int offset;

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

/* The generated code attaches the protocol under tcp:port=502. */
int modbus_example_hook_register_parents(protocol_t *protocol_struct)
{
    (void)protocol_struct;
    return 1;
}
