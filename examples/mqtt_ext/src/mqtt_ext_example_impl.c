/*
 * src/mqtt_ext_example_impl.c: the hooks of the mqtt_ext_example plugin (issue #185).
 *
 * An extension of mmt-dpi's own "mqtt": the attributes of plugin.yaml are
 * registered on this plugin's protocol, which mmt-plugin test attaches under
 * Ethernet, and, by mqtt_ext_example_hook_register_parents, on mmt-dpi's
 * PROTO_MQTT as mqtt.packet_type, mqtt.flags, mqtt.remaining_length,
 * mqtt.protocol_level, mqtt.connect_flags, mqtt.keep_alive, mqtt.client_id,
 * mqtt.username_present, mqtt.return_code, mqtt.packet_id, mqtt.topic_filter,
 * mqtt.qos, mqtt.wildcard and mqtt.topic (attribute ids 101 to 114, which
 * mmt-dpi 1.11.0's mqtt does not use: it defines no attributes).
 *
 * Every value comes from the packet alone, at the MQTT layer's offset. MQTT
 * over TCP can start or continue in another segment; these hooks deliberately
 * do not reassemble TCP. They read the first control packet whose fixed header
 * starts at that offset and stop at the captured bytes. A field whose bytes
 * are outside the capture is absent. The fixed header is byte 0 (type and
 * flags) followed by the variable byte integer remaining length; its reserved
 * type/flag combinations and a CONNECT packet's protocol name are validated.
 * TCP port 8883 is MQTT over TLS, so no field is read there. MQTT 5.0
 * properties are skipped where the packet layout puts them. SUBSCRIBE
 * carries no version field and this parser keeps no session state, so its
 * first topic filter is read as MQTT 3.1.1 when that layout fits, otherwise
 * as MQTT 5.0 when its properties-plus-filter layout fits.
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

#include "mqtt_ext_example_mmt_plugin.h"

#define MQTT_TYPE_CONNECT 1
#define MQTT_TYPE_CONNACK 2
#define MQTT_TYPE_PUBLISH 3
#define MQTT_TYPE_PUBACK 4
#define MQTT_TYPE_PUBREC 5
#define MQTT_TYPE_PUBREL 6
#define MQTT_TYPE_PUBCOMP 7
#define MQTT_TYPE_SUBSCRIBE 8
#define MQTT_TYPE_SUBACK 9
#define MQTT_TYPE_UNSUBSCRIBE 10
#define MQTT_TYPE_UNSUBACK 11
#define MQTT_TYPE_PINGREQ 12
#define MQTT_TYPE_PINGRESP 13
#define MQTT_TYPE_DISCONNECT 14
#define MQTT_TYPE_AUTH 15
#define MQTT_CONNECT_FLAG_USERNAME 0x80
#define MQTT_TLS_PORT 8883

struct mqtt_text {
    const uint8_t *data;
    size_t len;
    bool present;
};

struct mqtt_view {
    uint8_t packet_type, flags, protocol_level, connect_flags;
    uint8_t username_present, return_code, qos, wildcard;
    uint16_t keep_alive, packet_id;
    uint32_t remaining_length;
    bool has_protocol_level, has_connect_flags, has_keep_alive, has_username_present;
    bool has_return_code, has_packet_id, has_qos, has_wildcard;
    struct mqtt_text client_id, topic_filter, topic;
};

static bool mqtt_range(size_t avail, size_t pos, size_t need)
{
    return pos <= avail && need <= avail - pos;
}

static uint16_t mqtt_be16(const uint8_t *p)
{
    return (uint16_t)((p[0] << 8) | p[1]);
}

/* Reads an MQTT variable byte integer, one to four bytes long. */
static bool mqtt_varint(const uint8_t *p, size_t avail, size_t *used, uint32_t *value)
{
    uint32_t multiplier = 1, result = 0;
    size_t i;

    for (i = 0; i < 4 && i < avail; i++) {
        result += (uint32_t)(p[i] & 0x7f) * multiplier;
        if ((p[i] & 0x80) == 0) {
            *used = i + 1;
            *value = result;
            return true;
        }
        multiplier *= 128;
    }
    return false;
}

static bool mqtt_skip_v5_properties(const uint8_t *p, size_t avail, size_t *pos)
{
    size_t used;
    uint32_t len;

    if (!mqtt_range(avail, *pos, 1)
        || !mqtt_varint(p + *pos, avail - *pos, &used, &len)) {
        return false;
    }
    *pos += used;
    if (!mqtt_range(avail, *pos, len)) {
        return false;
    }
    *pos += len;
    return true;
}

/* Reads a two-byte length and its bytes. pos ends after the value. */
static bool mqtt_text_at(const uint8_t *p, size_t avail, size_t *pos, struct mqtt_text *text)
{
    size_t start;
    uint16_t len;

    if (!mqtt_range(avail, *pos, 2)) {
        return false;
    }
    len = mqtt_be16(p + *pos);
    start = *pos + 2;
    if (!mqtt_range(avail, start, len)) {
        return false;
    }
    text->data = p + start;
    text->len = len;
    text->present = true;
    *pos = start + len;
    return true;
}

/* A topic filter followed by its options byte. pos is at its length bytes. */
static bool mqtt_filter_at(const uint8_t *p, size_t avail, size_t pos,
                           struct mqtt_text *filter, size_t *options_pos)
{
    size_t start;
    uint16_t len;

    if (!mqtt_range(avail, pos, 2)) {
        return false;
    }
    len = mqtt_be16(p + pos);
    if (len == 0) {
        return false;
    }
    start = pos + 2;
    if (!mqtt_range(avail, start, len)) {
        return false;
    }
    if (!mqtt_range(avail, start + len, 1)) {
        return false;
    }
    filter->data = p + start;
    filter->len = len;
    filter->present = true;
    *options_pos = start + len;
    return true;
}

static bool mqtt_filter_v5_at(const uint8_t *p, size_t avail, size_t pos,
                              struct mqtt_text *filter, size_t *options_pos)
{
    if (!mqtt_skip_v5_properties(p, avail, &pos)) {
        return false;
    }
    return mqtt_filter_at(p, avail, pos, filter, options_pos);
}

static bool mqtt_has_wildcard(const struct mqtt_text *filter)
{
    size_t i;

    for (i = 0; i < filter->len; i++) {
        if (filter->data[i] == '#' || filter->data[i] == '+') {
            return true;
        }
    }
    return false;
}

/* MQTT 3.1.1/5.0 section 2.2.2 fixes the flags of every control packet but
 * PUBLISH, whose QoS value 3 is reserved. */
static bool mqtt_fixed_header_valid(uint8_t packet_type, uint8_t flags)
{
    switch (packet_type) {
    case MQTT_TYPE_CONNECT:
    case MQTT_TYPE_CONNACK:
    case MQTT_TYPE_PUBACK:
    case MQTT_TYPE_PUBREC:
    case MQTT_TYPE_PUBCOMP:
    case MQTT_TYPE_SUBACK:
    case MQTT_TYPE_UNSUBACK:
    case MQTT_TYPE_PINGREQ:
    case MQTT_TYPE_PINGRESP:
    case MQTT_TYPE_DISCONNECT:
    case MQTT_TYPE_AUTH:
        return flags == 0;
    case MQTT_TYPE_PUBREL:
    case MQTT_TYPE_SUBSCRIBE:
    case MQTT_TYPE_UNSUBSCRIBE:
        return flags == 2;
    case MQTT_TYPE_PUBLISH:
        return ((flags >> 1) & 0x03) != 3;
    default:
        return false;
    }
}

static bool mqtt_protocol_name_valid(const uint8_t *name, uint16_t len, uint8_t level)
{
    if (level == 3) {
        return len == 6 && memcmp(name, "MQIsdp", 6) == 0;
    }
    if (level == 4 || level == 5) {
        return len == 4 && memcmp(name, "MQTT", 4) == 0;
    }
    return false;
}

/* Port 8883 is MQTT over TLS: its records are opaque to this parser. */
static bool mqtt_over_tls_port(const ipacket_t *packet, mmt_proto_index_t proto_index)
{
    size_t caplen = packet->p_hdr->caplen;
    int tcp_offset;
    uint16_t sport, dport;

    if (proto_index == 0 || packet->proto_hierarchy == NULL || packet->proto_hierarchy->len <= 0
        || proto_index >= (unsigned)packet->proto_hierarchy->len
        || packet->proto_hierarchy->proto_path[proto_index - 1] != PROTO_TCP) {
        return false;
    }
    tcp_offset = get_packet_offset_at_index(packet, proto_index - 1);
    if (tcp_offset < 0 || (size_t)tcp_offset > caplen || caplen - (size_t)tcp_offset < 4) {
        return false;
    }
    sport = mqtt_be16(packet->data + tcp_offset);
    dport = mqtt_be16(packet->data + tcp_offset + 2);
    return sport == MQTT_TLS_PORT || dport == MQTT_TLS_PORT;
}

/* The end of the packet's IP payload: Ethernet padding is not MQTT data. */
static size_t mqtt_capture_end(const ipacket_t *packet, mmt_proto_index_t proto_index)
{
    size_t caplen = packet->p_hdr->caplen, end = caplen;
    int ip_offset;
    uint32_t ip_proto;
    size_t ip;

    if (packet->proto_hierarchy == NULL || packet->proto_hierarchy->len <= 0
        || proto_index < 2 || proto_index >= (unsigned)packet->proto_hierarchy->len
        || packet->proto_hierarchy->proto_path[proto_index - 1] != PROTO_TCP) {
        return caplen;
    }
    ip_offset = get_packet_offset_at_index(packet, proto_index - 2);
    if (ip_offset < 0 || (size_t)ip_offset > caplen) {
        return caplen;
    }
    ip = (size_t)ip_offset;
    ip_proto = packet->proto_hierarchy->proto_path[proto_index - 2];
    if (ip_proto == PROTO_IP && caplen - ip >= 4) {
        unsigned length = mqtt_be16(packet->data + ip + 2);

        if (length > 0) { /* 0: a capture of a segmentation offload */
            end = ip + length;
        }
    } else if (ip_proto == PROTO_IPV6 && caplen - ip >= 6) {
        end = ip + 40 + mqtt_be16(packet->data + ip + 4);
    }
    return end < caplen ? end : caplen;
}

/* Parses the first MQTT control packet at the layer. false means TLS-opaque
 * traffic, an invalid fixed header, or a CONNECT protocol name that is not MQTT's. */
static bool mqtt_parse(const ipacket_t *packet, mmt_proto_index_t proto_index, struct mqtt_view *v)
{
    size_t end = mqtt_capture_end(packet, proto_index);
    int offset = get_packet_offset_at_index(packet, proto_index);
    const uint8_t *p, *q;
    size_t n, len_used, vh, avail;

    memset(v, 0, sizeof(*v));
    if (mqtt_over_tls_port(packet, proto_index)) {
        return false;
    }
    if (offset < 0 || (size_t)offset >= end || end - (size_t)offset < 2) {
        return false;
    }
    p = packet->data + offset;
    n = end - (size_t)offset;
    v->packet_type = (uint8_t)(p[0] >> 4);
    v->flags = (uint8_t)(p[0] & 0x0f);
    if (!mqtt_fixed_header_valid(v->packet_type, v->flags)) {
        return false;
    }
    if (!mqtt_varint(p + 1, n - 1, &len_used, &v->remaining_length)) {
        return false;
    }
    vh = 1 + len_used;
    avail = n - vh;
    if (avail > v->remaining_length) {
        avail = v->remaining_length;
    }
    q = p + vh;

    if (v->packet_type == MQTT_TYPE_CONNECT) {
        size_t pos;
        uint16_t proto_len;

        if (!mqtt_range(avail, 0, 2)) {
            return true;
        }
        proto_len = mqtt_be16(q);
        if (!mqtt_range(avail, 2, (size_t)proto_len + 4)) {
            return true;
        }
        pos = 2 + proto_len;
        if (!mqtt_protocol_name_valid(q + 2, proto_len, q[pos])) {
            return false;
        }
        v->protocol_level = q[pos];
        v->has_protocol_level = true;
        v->connect_flags = q[pos + 1];
        v->has_connect_flags = true;
        v->keep_alive = mqtt_be16(q + pos + 2);
        v->has_keep_alive = true;
        v->username_present = (v->connect_flags & MQTT_CONNECT_FLAG_USERNAME) != 0;
        v->has_username_present = true;
        pos += 4;
        if (v->protocol_level == 5 && !mqtt_skip_v5_properties(q, avail, &pos)) {
            return true;
        }
        if (!mqtt_text_at(q, avail, &pos, &v->client_id)) {
            v->client_id.present = false;
        }
        return true;
    }

    if (v->packet_type == MQTT_TYPE_CONNACK) {
        if (mqtt_range(avail, 0, 2)) {
            v->return_code = q[1];
            v->has_return_code = true;
        }
        return true;
    }

    if (v->packet_type == MQTT_TYPE_PUBLISH) {
        size_t pos = 0;
        uint8_t publish_qos = (uint8_t)((v->flags >> 1) & 0x03);

        if (mqtt_text_at(q, avail, &pos, &v->topic) && publish_qos != 0
            && mqtt_range(avail, pos, 2)) {
            v->packet_id = mqtt_be16(q + pos);
            v->has_packet_id = true;
        }
        return true;
    }

    if ((v->packet_type >= MQTT_TYPE_PUBACK && v->packet_type <= MQTT_TYPE_PUBCOMP)
        || v->packet_type == MQTT_TYPE_SUBACK || v->packet_type == MQTT_TYPE_UNSUBSCRIBE
        || v->packet_type == MQTT_TYPE_UNSUBACK) {
        if (mqtt_range(avail, 0, 2)) {
            v->packet_id = mqtt_be16(q);
            v->has_packet_id = true;
        }
        return true;
    }

    if (v->packet_type == MQTT_TYPE_SUBSCRIBE) {
        size_t pos = 2, v3_options = 0, v5_options = 0;
        struct mqtt_text v3_filter = {0}, v5_filter = {0};
        bool v3_ok = false, v5_ok = false;

        if (!mqtt_range(avail, 0, 2)) {
            return true;
        }
        v->packet_id = mqtt_be16(q);
        v->has_packet_id = true;
        if (!mqtt_range(avail, pos, 1)) {
            return true;
        }
        v3_ok = mqtt_filter_at(q, avail, pos, &v3_filter, &v3_options);
        v5_ok = mqtt_filter_v5_at(q, avail, pos, &v5_filter, &v5_options);
        if (v3_ok) {
            v->topic_filter = v3_filter;
            v->qos = (uint8_t)(q[v3_options] & 0x03);
        } else if (v5_ok) {
            v->topic_filter = v5_filter;
            v->qos = (uint8_t)(q[v5_options] & 0x03);
        } else {
            return true;
        }
        v->has_qos = true;
        v->wildcard = mqtt_has_wildcard(&v->topic_filter) ? 1 : 0;
        v->has_wildcard = true;
        return true;
    }

    return true;
}

static int mqtt_u8(attribute_t *extracted_data, uint8_t value)
{
    *(uint8_t *)extracted_data->data = value;
    return 1;
}

static int mqtt_u16(attribute_t *extracted_data, uint16_t value)
{
    memcpy(extracted_data->data, &value, sizeof(value));
    return 1;
}

static int mqtt_u32(attribute_t *extracted_data, uint32_t value)
{
    memcpy(extracted_data->data, &value, sizeof(value));
    return 1;
}

static int mqtt_text_out(attribute_t *extracted_data, const struct mqtt_text *text)
{
    mmt_binary_data_t *out = extracted_data->data;
    size_t n;

    if (!text->present) {
        return 0;
    }
    /* At most sizeof(data) - 1 bytes, then a NUL, as the generated code fills
       MMT_STRING_DATA. */
    n = text->len < sizeof(out->data) - 1 ? text->len : sizeof(out->data) - 1;
    memcpy(out->data, text->data, n);
    out->data[n] = '\0';
    out->len = (uint32_t)n;
    return 1;
}

int mqtt_ext_example_hook_extract_packet_type(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                              attribute_t *extracted_data)
{
    struct mqtt_view v;

    if (!mqtt_parse(packet, proto_index, &v)) {
        return 0;
    }
    return mqtt_u8(extracted_data, v.packet_type);
}

int mqtt_ext_example_hook_extract_flags(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                        attribute_t *extracted_data)
{
    struct mqtt_view v;

    if (!mqtt_parse(packet, proto_index, &v)) {
        return 0;
    }
    return mqtt_u8(extracted_data, v.flags);
}

int mqtt_ext_example_hook_extract_remaining_length(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                                   attribute_t *extracted_data)
{
    struct mqtt_view v;

    if (!mqtt_parse(packet, proto_index, &v)) {
        return 0;
    }
    return mqtt_u32(extracted_data, v.remaining_length);
}

#define MQTT_HOOK_U8(name, field)                                                                       \
    int mqtt_ext_example_hook_extract_##name(const ipacket_t *packet, mmt_proto_index_t proto_index,    \
                                             attribute_t *extracted_data)                               \
    {                                                                                                   \
        struct mqtt_view v;                                                                             \
        if (!mqtt_parse(packet, proto_index, &v) || !v.has_##field) {                                   \
            return 0;                                                                                   \
        }                                                                                               \
        return mqtt_u8(extracted_data, v.field);                                                        \
    }

MQTT_HOOK_U8(protocol_level, protocol_level)
MQTT_HOOK_U8(connect_flags, connect_flags)
MQTT_HOOK_U8(username_present, username_present)
MQTT_HOOK_U8(return_code, return_code)
MQTT_HOOK_U8(qos, qos)
MQTT_HOOK_U8(wildcard, wildcard)

#define MQTT_HOOK_U16(name, field)                                                                      \
    int mqtt_ext_example_hook_extract_##name(const ipacket_t *packet, mmt_proto_index_t proto_index,    \
                                             attribute_t *extracted_data)                               \
    {                                                                                                   \
        struct mqtt_view v;                                                                             \
        if (!mqtt_parse(packet, proto_index, &v) || !v.has_##field) {                                   \
            return 0;                                                                                   \
        }                                                                                               \
        return mqtt_u16(extracted_data, v.field);                                                       \
    }

MQTT_HOOK_U16(keep_alive, keep_alive)
MQTT_HOOK_U16(packet_id, packet_id)

#define MQTT_HOOK_TEXT(name, field)                                                                     \
    int mqtt_ext_example_hook_extract_##name(const ipacket_t *packet, mmt_proto_index_t proto_index,    \
                                             attribute_t *extracted_data)                               \
    {                                                                                                   \
        struct mqtt_view v;                                                                             \
        if (!mqtt_parse(packet, proto_index, &v)) {                                                     \
            return 0;                                                                                   \
        }                                                                                               \
        return mqtt_text_out(extracted_data, &v.field);                                                 \
    }

MQTT_HOOK_TEXT(client_id, client_id)
MQTT_HOOK_TEXT(topic_filter, topic_filter)
MQTT_HOOK_TEXT(topic, topic)

/* --- the extension of mmt-dpi's mqtt --- */

static attribute_metadata_t mqtt_on_mqtt[] = {
    {.id = 101, .alias = "packet_type", .data_type = MMT_U8_DATA, .data_len = 1,
     .position_in_packet = POSITION_NOT_KNOWN, .scope = SCOPE_PACKET,
     .extraction_function = mqtt_ext_example_hook_extract_packet_type},
    {.id = 102, .alias = "flags", .data_type = MMT_U8_DATA, .data_len = 1,
     .position_in_packet = POSITION_NOT_KNOWN, .scope = SCOPE_PACKET,
     .extraction_function = mqtt_ext_example_hook_extract_flags},
    {.id = 103, .alias = "remaining_length", .data_type = MMT_U32_DATA, .data_len = 4,
     .position_in_packet = POSITION_NOT_KNOWN, .scope = SCOPE_PACKET,
     .extraction_function = mqtt_ext_example_hook_extract_remaining_length},
    {.id = 104, .alias = "protocol_level", .data_type = MMT_U8_DATA, .data_len = 1,
     .position_in_packet = POSITION_NOT_KNOWN, .scope = SCOPE_PACKET,
     .extraction_function = mqtt_ext_example_hook_extract_protocol_level},
    {.id = 105, .alias = "connect_flags", .data_type = MMT_U8_DATA, .data_len = 1,
     .position_in_packet = POSITION_NOT_KNOWN, .scope = SCOPE_PACKET,
     .extraction_function = mqtt_ext_example_hook_extract_connect_flags},
    {.id = 106, .alias = "keep_alive", .data_type = MMT_U16_DATA, .data_len = 2,
     .position_in_packet = POSITION_NOT_KNOWN, .scope = SCOPE_PACKET,
     .extraction_function = mqtt_ext_example_hook_extract_keep_alive},
    {.id = 107, .alias = "client_id", .data_type = MMT_STRING_DATA, .data_len = BINARY_64DATA_TYPE_LEN,
     .position_in_packet = POSITION_NOT_KNOWN, .scope = SCOPE_PACKET,
     .extraction_function = mqtt_ext_example_hook_extract_client_id},
    {.id = 108, .alias = "username_present", .data_type = MMT_U8_DATA, .data_len = 1,
     .position_in_packet = POSITION_NOT_KNOWN, .scope = SCOPE_PACKET,
     .extraction_function = mqtt_ext_example_hook_extract_username_present},
    {.id = 109, .alias = "return_code", .data_type = MMT_U8_DATA, .data_len = 1,
     .position_in_packet = POSITION_NOT_KNOWN, .scope = SCOPE_PACKET,
     .extraction_function = mqtt_ext_example_hook_extract_return_code},
    {.id = 110, .alias = "packet_id", .data_type = MMT_U16_DATA, .data_len = 2,
     .position_in_packet = POSITION_NOT_KNOWN, .scope = SCOPE_PACKET,
     .extraction_function = mqtt_ext_example_hook_extract_packet_id},
    {.id = 111, .alias = "topic_filter", .data_type = MMT_STRING_DATA, .data_len = BINARY_64DATA_TYPE_LEN,
     .position_in_packet = POSITION_NOT_KNOWN, .scope = SCOPE_PACKET,
     .extraction_function = mqtt_ext_example_hook_extract_topic_filter},
    {.id = 112, .alias = "qos", .data_type = MMT_U8_DATA, .data_len = 1,
     .position_in_packet = POSITION_NOT_KNOWN, .scope = SCOPE_PACKET,
     .extraction_function = mqtt_ext_example_hook_extract_qos},
    {.id = 113, .alias = "wildcard", .data_type = MMT_U8_DATA, .data_len = 1,
     .position_in_packet = POSITION_NOT_KNOWN, .scope = SCOPE_PACKET,
     .extraction_function = mqtt_ext_example_hook_extract_wildcard},
    {.id = 114, .alias = "topic", .data_type = MMT_STRING_DATA, .data_len = BINARY_64DATA_TYPE_LEN,
     .position_in_packet = POSITION_NOT_KNOWN, .scope = SCOPE_PACKET,
     .extraction_function = mqtt_ext_example_hook_extract_topic},
};

/*
 * No parent: nothing classifies the plugin's own protocol on real traffic.
 * Registers the attributes on mmt-dpi's mqtt instead (libmmt_tcpip.so loads
 * first: its file name sorts before mmtp_mqtt_ext_example.so). It registers
 * no classifier, sets no processing flag and changes no existing attribute.
 * Returns 1, or 0 to fail the load (no mqtt, or an attribute id or name
 * already taken).
 */
int mqtt_ext_example_hook_register_parents(protocol_t *protocol_struct)
{
    protocol_t *mqtt = get_protocol_struct_by_id(PROTO_MQTT);
    size_t i;

    (void)protocol_struct;
    if (mqtt == NULL) {
        return 0;
    }
    for (i = 0; i < sizeof(mqtt_on_mqtt) / sizeof(mqtt_on_mqtt[0]); i++) {
        if (!register_attribute_with_protocol(mqtt, &mqtt_on_mqtt[i])) {
            return 0;
        }
    }
    return 1;
}
