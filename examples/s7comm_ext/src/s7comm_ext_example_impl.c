/*
 * src/s7comm_ext_example_impl.c: the hooks of the s7comm_ext_example plugin (issue #184).
 *
 * An extension of mmt-dpi's own "s7comm": the attributes of plugin.yaml are
 * registered on this plugin's protocol, which mmt-plugin test attaches under
 * Ethernet, and, by s7comm_ext_example_hook_register_parents, on mmt-dpi's
 * PROTO_S7COMM as s7comm.function_code, s7comm.item_count, s7comm.area,
 * s7comm.db_number, s7comm.address, s7comm.function_group and
 * s7comm.subfunction (attribute ids 101 to 107, which mmt-dpi 1.11.0's
 * s7comm does not use: its own ids are 1 to 6, then 4096 and up).
 *
 * Every value comes from the packet alone, at the S7comm layer's offset. The
 * fixed header is protocol id (0x32), ROSCTR, reserved, PDU reference,
 * parameter length and data length. Ack and Ack_Data add their error bytes
 * after it, so their parameter starts at byte 12; the other ROSCTR values'
 * at byte 10. A field is absent when the parameter is cut by the capture or
 * when the message kind does not carry it. The item fields are the first
 * item's and only for a Job Read Var or Write Var item in the S7ANY syntax
 * (variable specification 0x12, length 10, syntax id 0x10), the layout whose
 * bytes are transport size, requested length, DB number, area and 3-byte bit
 * address.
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

#include "s7comm_ext_example_mmt_plugin.h"

#define S7_PROTO_ID 0x32
#define S7_ROSCTR_JOB 0x01
#define S7_ROSCTR_ACK 0x02
#define S7_ROSCTR_ACK_DATA 0x03
#define S7_ROSCTR_USERDATA 0x07
#define S7_FUNC_READ_VAR 0x04
#define S7_FUNC_WRITE_VAR 0x05
#define S7_FUNC_MODE_TRANSITION 0x01
#define S7_SYNTAX_S7ANY 0x10
#define S7_SYNTAX_PBC_ID 0x13

struct s7_view {
    bool has_function, has_item_count, has_item, has_userdata;
    uint8_t function_code, item_count, area, function_group, subfunction;
    uint16_t db_number;
    uint32_t address;
};

static uint16_t s7_be16(const uint8_t *p)
{
    return (uint16_t)((p[0] << 8) | p[1]);
}

static uint32_t s7_be24(const uint8_t *p)
{
    return ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2];
}

/* Parses the S7comm message at the layer. false means no parameter field. */
static bool s7_parse(const ipacket_t *packet, mmt_proto_index_t proto_index, struct s7_view *v)
{
    unsigned caplen = packet->p_hdr->caplen;
    int offset = get_packet_offset_at_index(packet, proto_index);
    const uint8_t *p;
    unsigned n, param_off;
    uint16_t param_len;
    uint8_t rosctr, function;
    const uint8_t *param, *item;

    memset(v, 0, sizeof(*v));
    if (offset < 0 || (unsigned)offset > caplen || caplen - (unsigned)offset < 10) {
        return false;
    }
    p = packet->data + offset;
    n = caplen - (unsigned)offset;
    if (p[0] != S7_PROTO_ID) {
        return false;
    }
    rosctr = p[1];
    param_len = s7_be16(p + 6);
    param_off = (rosctr == S7_ROSCTR_ACK || rosctr == S7_ROSCTR_ACK_DATA) ? 12 : 10;
    if (rosctr != S7_ROSCTR_JOB && rosctr != S7_ROSCTR_ACK
        && rosctr != S7_ROSCTR_ACK_DATA && rosctr != S7_ROSCTR_USERDATA) {
        return true;
    }
    if (param_len == 0 || param_off >= n) {
        return true; /* no parameter byte is inside the capture */
    }
    param = p + param_off;
    {
        unsigned avail = n - param_off;

        if (avail > param_len) {
            avail = param_len;
        }
        if (avail == 0) {
            return true;
        }
        v->function_code = param[0];
        v->has_function = true;
        function = param[0];

        if (rosctr == S7_ROSCTR_USERDATA) {
            if (avail >= 2) {
                v->item_count = param[1];
                v->has_item_count = true;
            }
            if (avail >= 7 && function != S7_FUNC_MODE_TRANSITION && param[4] != S7_SYNTAX_PBC_ID) {
                v->function_group = param[5] & 0x3f;
                v->subfunction = param[6];
                v->has_userdata = true;
            }
            return true;
        }

        if ((rosctr == S7_ROSCTR_JOB || rosctr == S7_ROSCTR_ACK_DATA)
            && (function == S7_FUNC_READ_VAR || function == S7_FUNC_WRITE_VAR)
            && avail >= 2) {
            v->item_count = param[1];
            v->has_item_count = true;
        }
        if (rosctr == S7_ROSCTR_JOB
            && (function == S7_FUNC_READ_VAR || function == S7_FUNC_WRITE_VAR)
            && avail >= 14 && param[1] > 0) {
            item = param + 2;
            if (item[0] == 0x12 && item[1] == 10 && item[2] == S7_SYNTAX_S7ANY) {
                v->db_number = s7_be16(item + 6);
                v->area = item[8];
                v->address = s7_be24(item + 9);
                v->has_item = true;
            }
        }
    }
    return true;
}

/* --- the extraction hooks (on both protocols) --- */

int s7comm_ext_example_hook_extract_function_code(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                                  attribute_t *extracted_data)
{
    struct s7_view v;

    if (!s7_parse(packet, proto_index, &v) || !v.has_function) {
        return 0;
    }
    *(uint8_t *)extracted_data->data = v.function_code;
    return 1;
}

int s7comm_ext_example_hook_extract_item_count(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                               attribute_t *extracted_data)
{
    struct s7_view v;

    if (!s7_parse(packet, proto_index, &v) || !v.has_item_count) {
        return 0;
    }
    *(uint8_t *)extracted_data->data = v.item_count;
    return 1;
}

int s7comm_ext_example_hook_extract_area(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                         attribute_t *extracted_data)
{
    struct s7_view v;

    if (!s7_parse(packet, proto_index, &v) || !v.has_item) {
        return 0;
    }
    *(uint8_t *)extracted_data->data = v.area;
    return 1;
}

int s7comm_ext_example_hook_extract_db_number(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                              attribute_t *extracted_data)
{
    struct s7_view v;

    if (!s7_parse(packet, proto_index, &v) || !v.has_item) {
        return 0;
    }
    *(uint16_t *)extracted_data->data = v.db_number;
    return 1;
}

int s7comm_ext_example_hook_extract_address(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                            attribute_t *extracted_data)
{
    struct s7_view v;

    if (!s7_parse(packet, proto_index, &v) || !v.has_item) {
        return 0;
    }
    *(uint32_t *)extracted_data->data = v.address;
    return 1;
}

int s7comm_ext_example_hook_extract_function_group(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                                   attribute_t *extracted_data)
{
    struct s7_view v;

    if (!s7_parse(packet, proto_index, &v) || !v.has_userdata) {
        return 0;
    }
    *(uint8_t *)extracted_data->data = v.function_group;
    return 1;
}

int s7comm_ext_example_hook_extract_subfunction(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                                attribute_t *extracted_data)
{
    struct s7_view v;

    if (!s7_parse(packet, proto_index, &v) || !v.has_userdata) {
        return 0;
    }
    *(uint8_t *)extracted_data->data = v.subfunction;
    return 1;
}

/* --- the extension of mmt-dpi's s7comm --- */

static attribute_metadata_t s7_on_s7comm[] = {
    {.id = 101, .alias = "function_code", .data_type = MMT_U8_DATA, .data_len = 1,
     .position_in_packet = POSITION_NOT_KNOWN, .scope = SCOPE_PACKET,
     .extraction_function = s7comm_ext_example_hook_extract_function_code},
    {.id = 102, .alias = "item_count", .data_type = MMT_U8_DATA, .data_len = 1,
     .position_in_packet = POSITION_NOT_KNOWN, .scope = SCOPE_PACKET,
     .extraction_function = s7comm_ext_example_hook_extract_item_count},
    {.id = 103, .alias = "area", .data_type = MMT_U8_DATA, .data_len = 1,
     .position_in_packet = POSITION_NOT_KNOWN, .scope = SCOPE_PACKET,
     .extraction_function = s7comm_ext_example_hook_extract_area},
    {.id = 104, .alias = "db_number", .data_type = MMT_U16_DATA, .data_len = 2,
     .position_in_packet = POSITION_NOT_KNOWN, .scope = SCOPE_PACKET,
     .extraction_function = s7comm_ext_example_hook_extract_db_number},
    {.id = 105, .alias = "address", .data_type = MMT_U32_DATA, .data_len = 4,
     .position_in_packet = POSITION_NOT_KNOWN, .scope = SCOPE_PACKET,
     .extraction_function = s7comm_ext_example_hook_extract_address},
    {.id = 106, .alias = "function_group", .data_type = MMT_U8_DATA, .data_len = 1,
     .position_in_packet = POSITION_NOT_KNOWN, .scope = SCOPE_PACKET,
     .extraction_function = s7comm_ext_example_hook_extract_function_group},
    {.id = 107, .alias = "subfunction", .data_type = MMT_U8_DATA, .data_len = 1,
     .position_in_packet = POSITION_NOT_KNOWN, .scope = SCOPE_PACKET,
     .extraction_function = s7comm_ext_example_hook_extract_subfunction},
};

/*
 * No parent: nothing classifies the plugin's own protocol on real traffic.
 * Registers the attributes on mmt-dpi's s7comm instead (libmmt_tcpip.so
 * loads first: its file name sorts before mmtp_s7comm_ext_example.so).
 *
 * mmt-dpi 1.11.0's TPKT checker claims its layer directly. TCP's
 * post-classification does not process such a layer unless the protocol opted
 * in with mmt_protocol_set_process_claimed_layer(), so without the flag the
 * existing COTP and S7comm checkers never run on the first (often only) S7
 * segments. The flag makes mmt-dpi process its own TPKT layer; the built-in
 * tpkt -> cotp -> s7comm classifiers and attributes are otherwise untouched.
 * The setting is process-wide, so TPKT's other child protocols are tried from
 * the first packet too; this plugin still registers no classifier.
 * Returns 1, or 0 to fail the load (no tpkt or s7comm, or an attribute id or
 * name already taken).
 */
int s7comm_ext_example_hook_register_parents(protocol_t *protocol_struct)
{
    protocol_t *tpkt = get_protocol_struct_by_id(PROTO_TPKT);
    protocol_t *s7comm = get_protocol_struct_by_id(PROTO_S7COMM);
    size_t i;

    (void)protocol_struct;
    if (tpkt == NULL || s7comm == NULL) {
        return 0;
    }
    if (!mmt_protocol_set_process_claimed_layer(tpkt, true)) {
        return 0;
    }
    for (i = 0; i < sizeof(s7_on_s7comm) / sizeof(s7_on_s7comm[0]); i++) {
        if (!register_attribute_with_protocol(s7comm, &s7_on_s7comm[i])) {
            return 0;
        }
    }
    return 1;
}
