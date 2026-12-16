/*
 * src/postgresql_example_impl.c: the hooks of the postgresql_example plugin
 * (issue #192).
 *
 * PostgreSQL's frontend/backend protocol is a stream. A client starts with
 * an untyped length-prefixed startup packet, optionally after an SSLRequest;
 * after it, every message is a type byte, a big-endian length that includes
 * itself but not the type byte, and a body. A message may span TCP segments
 * and several may share one, so a session keeps, per direction, the bytes of
 * the message being received (its first 16384 bytes) and the next TCP
 * sequence number: a retransmitted segment reports nothing, a segment after
 * a gap drops the message begun before it.
 *
 * A segment reports the first complete message that ends in it and counts
 * the complete messages that end in it. CopyData is different: its payload
 * bytes are counted as they arrive, so a long COPY stream split over
 * segments still has a useful byte count. The copy_total_bytes attribute is
 * the session total; copy_bytes is this segment's contribution.
 *
 * A capture may truncate a segment: the IP length says how many payload
 * bytes were on the wire, but fewer are captured. The missing bytes are
 * accounted by their positions, never parsed: inside the current message
 * they are dropped within it (the stream stays aligned; their CopyData
 * positions count as wire bytes, since the message type they belong to is
 * certain), anywhere else the direction is lost rather than parsed at a
 * wrong offset. A message incomplete that way is parsed only up to its
 * contiguous captured prefix, as it already is past the buffer cap. What a
 * body-derived string attribute reports must be provably complete within
 * those contiguous bytes: a CommandComplete tag and its row count only with
 * the tag's NUL terminator, a query keyword only with the byte that ends it
 * — a prefix cut short inside either is reported as nothing, never as a
 * shorter value.
 *
 * Privacy: a simple query's text is read only far enough to classify its
 * leading SQL keyword. For CREATE, ALTER and DROP an object keyword from a
 * fixed list (ROLE, TABLE, ...) is added, so CREATE ROLE can be told from
 * CREATE TABLE. The remainder of the query, its identifiers, literals and
 * parameters are never copied into an attribute.
 *
 * Classification (postgresql_example_hook_register_parents, weight 4, before
 * mmt-dpi 1.10.x/1.11.x's built-in postgres classifier at weight 40): a
 * valid SSLRequest, GSSENCRequest or startup packet, or a typed-message
 * stream with structural or repeated-message evidence, claims its session on
 * any TCP port. The built-in protocol remains
 * registered; this example has its own third-party label and id.
 *
 * Without a session (mmt-plugin test's packets behind Ethernet), the
 * layer's bytes are parsed alone as the start of a stream.
 */
#include <stdbool.h>
#include <ctype.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "data_defs.h"
#include "mmt_core.h" /* set_session_timeout_delay */
#include "plugin_defs.h"
#include "tcpip/mmt_tcpip.h"

#include "postgresql_example_mmt_plugin.h"

#define PG_BUF 16384            /* the bytes of a message kept */
#define PG_TEXT 63              /* MMT_STRING_DATA's usable bytes */
#define PG_SESSION_TIMEOUT 600
#define PG_MAX_STARTUP 10000    /* PostgreSQL's small-message limit */
#define PG_MAX_MESSAGE 0x3fffffffu
#define PG_EPHEMERAL_PORT 49152

#define PG_CLIENT 0
#define PG_SERVER 1

#define PG_AUTH_NONE 0
#define PG_AUTH_SASL_REQUESTED 1
#define PG_AUTH_SASL_CONTINUE 2
#define PG_AUTH_GSSAPI_DATA 3

struct pg_view {
    bool scanned, dir_known, is_client;
    bool has_message;
    char message_type[PG_TEXT + 1];
    uint32_t message_length;
    uint16_t message_count;
    bool has_startup_user, has_startup_database;
    char startup_user[PG_TEXT + 1], startup_database[PG_TEXT + 1];
    int8_t ssl_request; /* -1 unknown, 0 cleartext startup, 1 SSLRequest seen */
    bool has_auth_type, has_auth_method, has_auth_result;
    uint32_t auth_type;
    char auth_method[PG_TEXT + 1], auth_result[PG_TEXT + 1];
    bool has_sqlstate;
    char sqlstate[6], sqlstate_class[3];
    bool has_query_keyword;
    char query_keyword[PG_TEXT + 1];
    bool copyout_response;
    uint32_t copy_bytes;
    uint64_t copy_total_bytes;
    bool has_command_tag, has_command_rows;
    char command_tag[PG_TEXT + 1];
    uint64_t command_rows;
};

struct pg_direction {
    bool seq_known, lost, bad;
    uint32_t next_seq;
    bool untyped;
    uint8_t head[8];     /* the startup length/version or typed message header being received */
    unsigned head_len;
    uint64_t total, got; /* the message's whole length, and the bytes received (0, 0: none yet) */
    uint64_t hole;       /* the message position of the first byte a truncated capture never
                            carried (PG_NO_HOLE: none); bytes past it are not contiguous, so
                            only the positions move and the contiguous prefix alone is parsed */
    uint8_t type;
    uint8_t *msg;        /* its first PG_BUF bytes */
};

#define PG_NO_HOLE UINT64_MAX

struct pg_session {
    bool stamped;
    uint64_t packet_id;
    struct pg_view view;
    uint8_t client_dir; /* the client's packet direction (get_session_last_packet_direction) */
    int8_t ssl_state;   /* -1 unknown, 0 no SSLRequest, 1 SSLRequest seen */
    bool ssl_pending;   /* the backend's one-byte SSL response is next */
    bool gss_pending;   /* the backend's one-byte GSSAPI encryption response is next */
    bool tls;           /* the backend answered S or G: the rest is opaque (TLS or GSSAPI) */
    unsigned auth_state;
    bool auth_done;
    /* The startup/authentication phase, in which an ErrorResponse is the
     * authentication's failure: from the startup packet on (never for a
     * session joined midstream, unless one of its authentication requests
     * is seen) until AuthenticationOk, the failure itself or the first
     * ReadyForQuery. Out of it, only an authentication-specific SQLSTATE
     * (class 28) still reports the result. */
    bool auth_phase;
    bool has_auth_mechanism;
    char auth_mechanism[PG_TEXT + 1];
    uint64_t copy_total;
    struct pg_direction dir[2];
};

static uint16_t pg_be16(const uint8_t *p)
{
    return (uint16_t)((p[0] << 8) | p[1]);
}

static uint32_t pg_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static void pg_copy_text(char *out, size_t size, const uint8_t *p, size_t n)
{
    size_t k = n < size - 1 ? n : size - 1;

    memcpy(out, p, k);
    out[k] = '\0';
}

/* --- PostgreSQL message shapes --- */

static bool pg_type_valid(uint8_t type)
{
    switch (type) {
    case 'Q': case 'P': case 'B': case 'E': case 'D': case 'C': case 'H': case 'S':
    case 'F': case 'X': case 'p': case 'd': case 'c': case 'f':
    case 'R': case 'K': case 'T': case 'I': case 'N': case 'Z': case 'A': case 'V':
    case 'G': case 'W': case '1': case '2': case '3': case 'n': case 's': case 't': case 'v':
        return true;
    default:
        return false;
    }
}

static bool pg_length_valid(uint32_t length)
{
    return length >= 4 && length <= PG_MAX_MESSAGE;
}

static bool pg_describe_shape(const uint8_t *body, unsigned n);
static bool pg_datarow_shape(const uint8_t *body, unsigned n);

/* Execute's body is the portal name as a NUL-terminated string and then the
 * four-byte row limit. The name's terminator is therefore exactly five bytes
 * before the body end; the row limit's bytes may be anything. */
static bool pg_execute_shape(const uint8_t *body, unsigned n)
{
    unsigned i;

    if (n < 5) {
        return false;
    }
    for (i = 0; i < n - 5; i++) {
        if (body[i] == 0) {
            return false;
        }
    }
    return body[n - 5] == 0;
}

/* ErrorResponse and NoticeResponse: one or more entries of a nonzero field
 * code and a NUL-terminated string, then one final terminator NUL exactly at
 * the body end. */
static bool pg_error_shape(const uint8_t *body, unsigned n)
{
    unsigned pos = 0, end;
    bool fields = false;

    while (pos < n) {
        if (body[pos] == 0) {
            return fields && pos == n - 1;
        }
        fields = true;
        pos++;
        end = pos;
        while (end < n && body[end] != 0) {
            end++;
        }
        if (end >= n) {
            return false;
        }
        pos = end + 1;
    }
    return false;
}

/* CopyInResponse, CopyOutResponse and CopyBothResponse: format byte 0 or 1,
 * an int16 column count, then exactly two format bytes per column. */
static bool pg_copy_response_shape(const uint8_t *body, unsigned n)
{
    int count;

    if (n < 3 || body[0] > 1) {
        return false;
    }
    count = (int16_t)pg_be16(body + 1);
    return count >= 0 && n == 3 + (unsigned)count * 2;
}

/* ParameterStatus: a nonempty name and a value, both NUL-terminated, with
 * the value's terminator exactly at the body end. */
static bool pg_parameter_status_shape(const uint8_t *body, unsigned n)
{
    unsigned name_end = 0, value_end;

    if (n < 3) {
        return false;
    }
    while (name_end < n && body[name_end] != 0) {
        name_end++;
    }
    if (name_end == 0 || name_end >= n) {
        return false;
    }
    value_end = name_end + 1;
    while (value_end < n && body[value_end] != 0) {
        value_end++;
    }
    return value_end == n - 1;
}

/* Describe and Close have the same shape: 'S' or 'P', then the statement or
 * portal name as a NUL-terminated string ending exactly at the body end. */
static bool pg_named_shape(const uint8_t *body, unsigned n)
{
    unsigned i;

    if (n < 2 || (body[0] != 'S' && body[0] != 'P') || body[n - 1] != 0) {
        return false;
    }
    for (i = 1; i + 1 < n; i++) {
        if (body[i] == 0) {
            return false;
        }
    }
    return true;
}

/* RowDescription: a positive int16 field count and exactly that many fields,
 * each a NUL-terminated name followed by its eighteen fixed bytes. */
static bool pg_row_description_shape(const uint8_t *body, unsigned n)
{
    unsigned pos = 2, end;
    int count, i;

    if (n < 2) {
        return false;
    }
    count = (int16_t)pg_be16(body);
    if (count <= 0) {
        return false;
    }
    for (i = 0; i < count; i++) {
        end = pos;
        while (end < n && body[end] != 0) {
            end++;
        }
        if (end >= n) {
            return false;
        }
        pos = end + 1;
        if (n - pos < 18 || pg_be16(body + pos + 16) > 1) {
            return false;
        }
        pos += 18;
    }
    return pos == n;
}

/* AuthenticationSASL's mechanism list: one or more nonempty NUL-terminated
 * mechanism names, then one final terminator NUL exactly at the end. */
static bool pg_sasl_mechanisms_shape(const uint8_t *body, unsigned n)
{
    unsigned pos = 0, end;
    bool any = false;

    while (pos < n) {
        if (body[pos] == 0) {
            return any && pos == n - 1;
        }
        end = pos;
        while (end < n && body[end] != 0) {
            end++;
        }
        if (end >= n || end == pos) {
            return false;
        }
        any = true;
        pos = end + 1;
    }
    return false;
}

/* An authentication request whose code is known and whose fixed part or
 * SASL mechanism list is well formed. */
static bool pg_auth_request_shape(const uint8_t *body, unsigned n)
{
    uint32_t code;

    if (n < 4) {
        return false;
    }
    code = pg_be32(body);
    switch (code) {
    case 0: case 2: case 3: case 7: case 9:
        return n == 4;
    case 5:
        return n == 8;
    case 8: case 11: case 12:
        return n >= 4;
    case 10:
        return pg_sasl_mechanisms_shape(body + 4, n - 4);
    default:
        return false;
    }
}

/* A simple query is one NUL-terminated string. Its first byte is enough of
 * the SQL grammar to keep arbitrary binary strings out. */
static bool pg_query_shape(const uint8_t *body, unsigned n)
{
    unsigned i;

    if (n < 2 || body[n - 1] != 0 || !(isalpha(body[0]) || body[0] == '/' || isspace(body[0]))) {
        return false;
    }
    for (i = 0; i + 1 < n; i++) {
        if (body[i] == 0) {
            return false;
        }
    }
    return true;
}

/* The length constraints a type has in both directions. They are consistency
 * evidence only, never enough evidence for a one-message stream by itself. */
static bool pg_shape_consistent(uint8_t type, uint32_t length)
{
    switch (type) {
    case '1': case '2': case '3': case 'I': case 'c': case 'n': case 's': case 'X':
        return length == 4;
    case 'K':
        return length == 12;
    case 'Z':
        return length == 5;
    default:
        return true;
    }
}

/* A structurally strong shape used by recognition. Fixed length alone is not
 * structure: CopyData, CopyDone, EmptyQueryResponse, the completion messages,
 * BackendKeyData, Flush and Sync are never strong evidence by themselves. */
static bool pg_shape_strong(uint8_t type, const uint8_t *p, uint32_t length)
{
    unsigned body;

    if (!pg_length_valid(length)) {
        return false;
    }
    body = (unsigned)(length - 4);
    switch (type) {
    case 'R':
        return pg_auth_request_shape(p, body);
    case 'Q':
        return pg_query_shape(p, body);
    case 'T':
        return pg_row_description_shape(p, body);
    case 'E':
        return pg_execute_shape(p, body) || pg_error_shape(p, body);
    case 'N':
        return pg_error_shape(p, body);
    case 'G':
    case 'H':
    case 'W':
        return pg_copy_response_shape(p, body);
    case 'Z':
        return length == 5 && (p[0] == 'I' || p[0] == 'T' || p[0] == 'E');
    case 'D':
        return pg_describe_shape(p, body) || pg_datarow_shape(p, body);
    case 'S':
        return pg_parameter_status_shape(p, body);
    default:
        return false;
    }
}

/* The bytes after one or more complete messages may be the truncated head of
 * the next typed message, never trailing noise. With fewer than five bytes
 * only the type byte and the length's too-high bits can be checked. */
static bool pg_partial_header_valid(const uint8_t *p, unsigned n)
{
    if (n == 0) {
        return true;
    }
    if (!pg_type_valid(p[0])) {
        return false;
    }
    if (n >= 2 && p[1] > 0x3f) {
        return false; /* PG_MAX_MESSAGE is 0x3fffffff */
    }
    return n < 5 || pg_length_valid(pg_be32(p + 1));
}

/* A typed stream may claim only on structure or repetition: at least one
 * complete structurally strong message, or at least two complete consistent
 * typed messages. One trailing partial message is tolerated because TCP
 * segmentation can cut it anywhere. */
static bool pg_recognize_typed(const uint8_t *p, unsigned n)
{
    unsigned pos = 0, complete = 0;
    bool strong = false;

    while (pos + 5 <= n) {
        uint8_t type = p[pos];
        uint32_t length = pg_be32(p + pos + 1);
        uint64_t total = (uint64_t)length + 1;

        if (!pg_type_valid(type) || !pg_length_valid(length)) {
            break;
        }
        if (!pg_shape_consistent(type, length)) {
            return false;
        }
        if (total > n - pos) {
            break; /* a trailing partial message */
        }
        if (pg_shape_strong(type, p + pos + 5, length)) {
            strong = true;
        }
        complete++;
        pos += (unsigned)total;
    }
    if (complete == 0 || (!strong && complete < 2)) {
        return false;
    }
    return pg_partial_header_valid(p + pos, n - pos);
}

static bool pg_ssl_request_at(const uint8_t *p, unsigned n)
{
    return n >= 8 && pg_be32(p) == 8 && pg_be32(p + 4) == 80877103u;
}

static bool pg_gss_request_at(const uint8_t *p, unsigned n)
{
    return n >= 8 && pg_be32(p) == 8 && pg_be32(p + 4) == 80877104u;
}

/* The untyped startup packet: length, protocol 3.x, then NUL-terminated
 * name/value pairs and one final NUL. A user parameter is required. */
static bool pg_startup_valid(const uint8_t *p, unsigned n, unsigned *used)
{
    uint32_t length, major;
    unsigned pos;
    bool user = false;

    if (n < 9) {
        return false;
    }
    length = pg_be32(p);
    if (length < 9 || length > PG_MAX_STARTUP || length > n) {
        return false;
    }
    major = pg_be32(p + 4) >> 16;
    if (major != 3) {
        return false;
    }
    pos = 8;
    while (pos < length) {
        unsigned name_end, value_end;

        if (p[pos] == 0) {
            if (pos == length - 1 && user) {
                *used = length;
                return true;
            }
            return false;
        }
        name_end = pos;
        while (name_end < length && p[name_end] != 0) {
            name_end++;
        }
        if (name_end >= length || name_end == pos) {
            return false;
        }
        value_end = name_end + 1;
        while (value_end < length && p[value_end] != 0) {
            value_end++;
        }
        if (value_end >= length) {
            return false;
        }
        if (name_end - pos == 4 && memcmp(p + pos, "user", 4) == 0) {
            user = true;
        }
        pos = value_end + 1;
    }
    return false;
}

/* --- SQL keywords and command tags --- */

static void pg_skip_sql_space(const uint8_t *p, unsigned n, unsigned *pos)
{
    for (;;) {
        while (*pos < n && isspace(p[*pos])) {
            (*pos)++;
        }
        if (*pos + 1 < n && p[*pos] == '-' && p[*pos + 1] == '-') {
            *pos += 2;
            while (*pos < n && p[*pos] != '\n') {
                (*pos)++;
            }
            continue;
        }
        if (*pos + 1 < n && p[*pos] == '/' && p[*pos + 1] == '*') {
            unsigned depth = 1;
            *pos += 2;
            while (*pos < n && depth != 0 && depth < 16) {
                if (*pos + 1 < n && p[*pos] == '/' && p[*pos + 1] == '*') {
                    depth++;
                    *pos += 2;
                } else if (*pos + 1 < n && p[*pos] == '*' && p[*pos + 1] == '/') {
                    depth--;
                    *pos += 2;
                } else {
                    (*pos)++;
                }
            }
            continue;
        }
        return;
    }
}

static unsigned pg_sql_token(const uint8_t *p, unsigned n, unsigned pos, char *out, size_t size)
{
    unsigned len = 0;

    while (pos < n && (isalpha(p[pos]) || p[pos] == '_')) {
        if (len + 1 < size) {
            out[len++] = (char)toupper(p[pos]);
        }
        pos++;
    }
    out[len] = '\0';
    return pos;
}

static bool pg_object_keyword(const char *word)
{
    static const char *const objects[] = {
        "ROLE", "USER", "DATABASE", "TABLE", "INDEX", "SEQUENCE", "VIEW", "FUNCTION",
        "SCHEMA", "TRIGGER", "TYPE", "DOMAIN", "EXTENSION"
    };
    size_t i;

    for (i = 0; i < sizeof(objects) / sizeof(objects[0]); i++) {
        if (strcmp(word, objects[i]) == 0) {
            return true;
        }
    }
    return false;
}

/* Only the keyword is copied. The second token is appended only when it is
 * one of the fixed object keywords, never an identifier. A token is
 * reported only when the byte that ends it is within the contiguous bytes
 * (whitespace, the terminating NUL or another non-token byte): without it
 * the capture or the PG_BUF cap may have cut the keyword short, so the
 * token is not proven — the scan reaching the end of the contiguous bytes
 * is not a delimiter. A proven first keyword is still reported when the
 * object keyword after it is not proven. */
static void pg_query_keyword(const uint8_t *p, unsigned n, char *out, size_t size)
{
    unsigned pos = 0, end;
    char first[32], second[32];

    out[0] = '\0';
    pg_skip_sql_space(p, n, &pos);
    pos = pg_sql_token(p, n, pos, first, sizeof(first));
    if (first[0] == '\0' || pos == n) {
        return;
    }
    pg_copy_text(out, size, (const uint8_t *)first, strlen(first));
    if (strcmp(first, "CREATE") != 0 && strcmp(first, "ALTER") != 0 && strcmp(first, "DROP") != 0) {
        return;
    }
    pg_skip_sql_space(p, n, &pos);
    end = pg_sql_token(p, n, pos, second, sizeof(second));
    if (end < n && pg_object_keyword(second) && strlen(first) + 1 + strlen(second) < size) {
        strcat(out, " ");
        strcat(out, second);
    }
}

/* A CommandComplete tag is one NUL-terminated string. It is reported only
 * when its NUL terminator is within the contiguous bytes: without it the
 * capture or the PG_BUF cap may have cut the tag short — the row count's
 * digits are the tag's end, so a tag without its terminator proves neither
 * itself nor its row count. */
static void pg_command_tag(const uint8_t *p, unsigned n, struct pg_view *v)
{
    unsigned len = 0, end, start;
    uint64_t rows = 0;
    bool digit = false;

    while (len < n && p[len] != 0) {
        len++;
    }
    if (len == 0 || len == n) {
        return;
    }
    pg_copy_text(v->command_tag, sizeof(v->command_tag), p, len);
    v->has_command_tag = true;
    end = len;
    while (end > 0 && isdigit(p[end - 1])) {
        end--;
    }
    if (end < len && end > 0 && isspace(p[end - 1])) {
        start = end;
        while (start < len) {
            uint64_t digit_value = (uint64_t)(p[start] - '0');
            if (rows > (UINT64_MAX - digit_value) / 10) {
                rows = UINT64_MAX;
            } else {
                rows = rows * 10 + digit_value;
            }
            digit = true;
            start++;
        }
    }
    if (digit) {
        v->command_rows = rows;
        v->has_command_rows = true;
    }
}

/* --- message reporting --- */

static void pg_note_message(struct pg_view *v, const char *name, uint32_t length, bool has_length)
{
    if (!v->has_message) {
        v->has_message = true;
        pg_copy_text(v->message_type, sizeof(v->message_type), (const uint8_t *)name, strlen(name));
        v->message_length = has_length ? length : 0;
    }
    if (v->message_count < UINT16_MAX) {
        v->message_count++;
    }
}

static const char *pg_frontend_type_name(uint8_t type, unsigned auth_state)
{
    switch (type) {
    case 'p':
        if (auth_state == PG_AUTH_SASL_REQUESTED) {
            return "SASL initial response";
        }
        if (auth_state == PG_AUTH_SASL_CONTINUE) {
            return "SASL response";
        }
        if (auth_state == PG_AUTH_GSSAPI_DATA) {
            return "GSSAPI response";
        }
        return "Password message";
    case 'Q': return "Simple query";
    case 'P': return "Parse";
    case 'B': return "Bind";
    case 'E': return "Execute";
    case 'D': return "Describe";
    case 'C': return "Close";
    case 'H': return "Flush";
    case 'S': return "Sync";
    case 'F': return "Function call";
    case 'd': return "CopyData";
    case 'c': return "CopyDone";
    case 'f': return "CopyFail";
    case 'X': return "Terminate";
    default: return "Frontend message";
    }
}

static const char *pg_backend_type_name(uint8_t type)
{
    switch (type) {
    case 'R': return "Authentication request";
    case 'K': return "Backend key data";
    case 'S': return "Parameter status";
    case '1': return "Parse complete";
    case '2': return "Bind complete";
    case '3': return "Close complete";
    case 'C': return "Command complete";
    case 'T': return "Row description";
    case 'D': return "Data row";
    case 'I': return "Empty query response";
    case 'E': return "Error response";
    case 'N': return "Notice response";
    case 'Z': return "Ready for query";
    case 'A': return "Notification response";
    case 'V': return "Negotiate protocol version";
    case 'G': return "CopyIn response";
    case 'H': return "CopyOut response";
    case 'W': return "CopyBoth response";
    case 'd': return "CopyData";
    case 'c': return "CopyDone";
    case 'n': return "No data";
    case 's': return "Portal suspended";
    case 't': return "Parameter description";
    case 'v': return "Function call response";
    default: return "Backend message";
    }
}

static const char *pg_auth_method_name(uint32_t code)
{
    switch (code) {
    case 2: return "kerberos-v5";
    case 3: return "cleartext";
    case 5: return "md5";
    case 7: return "gssapi";
    case 8: return "gssapi-continuation";
    case 9: return "sspi";
    case 10: return "sasl";
    case 11: return "sasl-continuation";
    case 12: return "sasl-complete";
    default: return NULL;
    }
}

/* Authentication request: the numeric code is always reported; SASL's first
 * mechanism refines the method when it is SCRAM-SHA-256. */
static void pg_auth_message(struct pg_session *s, const uint8_t *body, unsigned n, struct pg_view *v)
{
    uint32_t code;
    const char *method;
    unsigned pos;

    if (n < 4) {
        return;
    }
    bool first = !v->has_auth_type;

    code = pg_be32(body);
    if (first) {
        v->auth_type = code;
        v->has_auth_type = true;
    }
    method = pg_auth_method_name(code);
    if ((code == 11 || code == 12) && s->has_auth_mechanism) {
        method = s->auth_mechanism;
    }
    if (first && method != NULL) {
        pg_copy_text(v->auth_method, sizeof(v->auth_method), (const uint8_t *)method, strlen(method));
        v->has_auth_method = true;
    }
    if (code == 10 && n > 4) {
        pos = 4;
        while (pos < n) {
            unsigned end = pos;
            while (end < n && body[end] != 0) {
                end++;
            }
            if (end >= n) {
                break;
            }
            if (end == pos) {
                break;
            }
            if (end - pos == 13 && memcmp(body + pos, "SCRAM-SHA-256", 13) == 0) {
                pg_copy_text(s->auth_mechanism, sizeof(s->auth_mechanism), (const uint8_t *)"scram-sha-256", 13);
                s->has_auth_mechanism = true;
                if (first) {
                    pg_copy_text(v->auth_method, sizeof(v->auth_method), (const uint8_t *)"scram-sha-256", 13);
                    v->has_auth_method = true;
                }
                break;
            }
            pos = end + 1;
        }
        s->auth_state = PG_AUTH_SASL_REQUESTED;
    } else if (code == 11) {
        s->auth_state = PG_AUTH_SASL_CONTINUE;
    } else if (code == 7 || code == 8) {
        s->auth_state = PG_AUTH_GSSAPI_DATA;
    }
    /* An authentication request is authentication-specific evidence: it is
     * sent only in the startup phase, so even a session joined midstream is
     * in authentication while one is unanswered. AuthenticationSASLFinal
     * (code 12) ends the SASL exchange, not the authentication: the server
     * next sends AuthenticationOk or ErrorResponse, so only code 0 is the
     * successful result. */
    if (code != 0 && !s->auth_done) {
        s->auth_phase = true;
    }
    if (code == 0) {
        if (!v->has_auth_result) {
            pg_copy_text(v->auth_result, sizeof(v->auth_result), (const uint8_t *)"AuthenticationOk", 16);
            v->has_auth_result = true;
        }
        s->auth_done = true;
        s->auth_phase = false;
        s->auth_state = PG_AUTH_NONE;
    }
}

/* ErrorResponse fields are one-byte field codes followed by NUL-terminated
 * strings; SQLSTATE is field C. */
static void pg_error_message(struct pg_session *s, const uint8_t *body, unsigned n, struct pg_view *v)
{
    unsigned pos = 0;

    while (pos < n && body[pos] != 0) {
        uint8_t field = body[pos++];
        unsigned end = pos;
        while (end < n && body[end] != 0) {
            end++;
        }
        if (end >= n) {
            return;
        }
        if (field == 'C' && end - pos == 5) {
            if (!v->has_sqlstate) {
                memcpy(v->sqlstate, body + pos, 5);
                v->sqlstate[5] = '\0';
                memcpy(v->sqlstate_class, body + pos, 2);
                v->sqlstate_class[2] = '\0';
                v->has_sqlstate = true;
            }
            /* An ErrorResponse is the authentication's failure only with
             * evidence of authentication: the session is in the startup
             * phase, or the SQLSTATE is authentication-specific (class 28,
             * invalid authorization specification — PostgreSQL's password,
             * pg_hba and SASL failures, which ordinary queries do not
             * raise). An ordinary query's error in a session joined
             * midstream is never an authentication result. */
            if (!s->auth_done && (s->auth_phase || (body[pos] == '2' && body[pos + 1] == '8'))) {
                if (!v->has_auth_result) {
                    pg_copy_text(v->auth_result, sizeof(v->auth_result), (const uint8_t *)"ErrorResponse", 13);
                    v->has_auth_result = true;
                }
                s->auth_done = true;
                s->auth_phase = false;
            }
            return;
        }
        pos = end + 1;
    }
}

/* One complete typed message. ``avail`` is how many of its bytes, from its
 * start, are contiguously present in ``p``: the capture may have truncated
 * the rest away (and PG_BUF caps what is kept of a long one), so the body
 * is read only as far as it is really there. */
static void pg_typed_message(struct pg_session *s, unsigned role, const uint8_t *p, uint64_t total, unsigned avail,
                             struct pg_view *v)
{
    uint32_t length = pg_be32(p + 1);
    unsigned body_len;
    const uint8_t *body;
    const char *name;
    uint8_t type = p[0];

    if (avail < 5 || length + 1 != total) {
        return;
    }
    body_len = length >= 4 ? length - 4 : 0;
    if (body_len > avail - 5) {
        body_len = avail - 5;
    }
    body = p + 5;
    name = role == PG_CLIENT ? pg_frontend_type_name(type, s->auth_state) : pg_backend_type_name(type);
    pg_note_message(v, name, length, true);
    if (role == PG_SERVER && type == 'R') {
        pg_auth_message(s, body, body_len, v);
    } else if (role == PG_SERVER && type == 'E') {
        pg_error_message(s, body, body_len, v);
    } else if (role == PG_SERVER && type == 'Z') {
        s->auth_phase = false; /* the startup phase ends at the first ReadyForQuery */
    } else if (role == PG_CLIENT && type == 'Q' && body_len > 0) {
        if (!v->has_query_keyword) {
            pg_query_keyword(body, body_len, v->query_keyword, sizeof(v->query_keyword));
            v->has_query_keyword = v->query_keyword[0] != '\0';
        }
    } else if (role == PG_SERVER && type == 'H') {
        v->copyout_response = true;
    } else if (role == PG_SERVER && type == 'C' && body_len > 0) {
        if (!v->has_command_tag) {
            pg_command_tag(body, body_len, v);
        }
    }
}

/* Startup parameters are name/value C strings after the protocol version. */
static void pg_startup_parameters(const uint8_t *p, uint32_t length, struct pg_view *v)
{
    unsigned pos = 8;

    while (pos < length && p[pos] != 0) {
        unsigned name_end = pos, value_end;
        while (name_end < length && p[name_end] != 0) {
            name_end++;
        }
        if (name_end >= length) {
            return;
        }
        value_end = name_end + 1;
        while (value_end < length && p[value_end] != 0) {
            value_end++;
        }
        if (value_end >= length) {
            return;
        }
        if (name_end - pos == 4 && memcmp(p + pos, "user", 4) == 0) {
            pg_copy_text(v->startup_user, sizeof(v->startup_user), p + name_end + 1, value_end - name_end - 1);
            v->has_startup_user = true;
        } else if (name_end - pos == 8 && memcmp(p + pos, "database", 8) == 0) {
            pg_copy_text(v->startup_database, sizeof(v->startup_database), p + name_end + 1, value_end - name_end - 1);
            v->has_startup_database = true;
        }
        pos = value_end + 1;
    }
}

static void pg_untyped_message(struct pg_session *s, struct pg_direction *d, const uint8_t *p, uint64_t total,
                               struct pg_view *v)
{
    uint32_t length = pg_be32(p), code;
    unsigned used;

    if (total != length || total > PG_BUF) {
        return;
    }
    code = pg_be32(p + 4);
    if (length == 8 && code == 80877103u) {
        pg_note_message(v, "SSL request", length, true);
        s->ssl_state = 1;
        s->ssl_pending = true;
        return;
    }
    if (length == 8 && code == 80877104u) {
        pg_note_message(v, "GSSAPI encryption request", length, true);
        s->gss_pending = true;
        return;
    }
    if (pg_startup_valid(p, (unsigned)total, &used) && used == total) {
        pg_note_message(v, "Startup message", length, true);
        pg_startup_parameters(p, length, v);
        if (s->ssl_state < 0) {
            s->ssl_state = 0;
        }
        d->untyped = false;
    }
}

/* Consume bytes of one direction. */
static void pg_bytes(struct pg_session *s, struct pg_direction *d, unsigned role, const uint8_t *p, unsigned n,
                     struct pg_view *v)
{
    unsigned i = 0;

    if (d->bad || s->tls) {
        return;
    }
    if (role == PG_SERVER && s->ssl_pending && i < n) {
        uint8_t answer = p[i++];

        pg_note_message(v, "SSL response", 0, false);
        s->ssl_pending = false;
        if (answer == 'S') {
            s->tls = true;
            return;
        }
        if (answer != 'N') {
            d->bad = true;
            return;
        }
    }
    if (role == PG_SERVER && s->gss_pending && i < n) {
        uint8_t answer = p[i++];

        pg_note_message(v, "GSSAPI encryption response", 0, false);
        s->gss_pending = false;
        if (answer == 'G') {
            s->tls = true; /* GSSAPI-encrypted from here on: opaque, like TLS */
            return;
        }
        if (answer != 'N') {
            d->bad = true;
            return;
        }
    }
    while (i < n && !d->bad) {
        unsigned k;

        if (d->untyped) {
            /* The 8-byte head is its own state: got stays 0 until it is
             * complete, so a segment boundary anywhere in it (even after the
             * length is read at the fourth byte, when total is already set)
             * resumes here instead of being taken for body bytes. */
            if (d->got == 0) {
                while (i < n && d->head_len < 8) {
                    d->head[d->head_len++] = p[i++];
                    if (d->head_len == 4) {
                        uint32_t length = pg_be32(d->head);
                        if (length < 8 || length > PG_MAX_STARTUP) {
                            d->bad = true;
                            break;
                        }
                        d->total = length;
                    }
                }
                if (d->bad) {
                    break;
                }
                if (d->head_len < 8) {
                    continue;
                }
                memcpy(d->msg, d->head, 8);
                d->got = 8;
                d->head_len = 0;
            }
            if (d->got < d->total) {
                k = n - i;
                if (k > d->total - d->got) {
                    k = (unsigned)(d->total - d->got);
                }
                if (d->got < PG_BUF) {
                    unsigned room = (unsigned)(PG_BUF - d->got);
                    memcpy(d->msg + d->got, p + i, k < room ? k : room);
                }
                d->got += k;
                i += k;
            }
            if (d->total != 0 && d->got == d->total) {
                pg_untyped_message(s, d, d->msg, d->total, v);
                d->total = d->got = 0;
            }
            continue;
        }

        if (d->total == 0) {
            while (i < n && d->head_len < 5) {
                d->head[d->head_len++] = p[i++];
            }
            if (d->head_len < 5) {
                continue;
            }
            d->type = d->head[0];
            {
                uint32_t length = pg_be32(d->head + 1);
                if (!pg_type_valid(d->type) || !pg_length_valid(length)) {
                    d->bad = true;
                    break;
                }
                d->total = (uint64_t)length + 1;
                d->got = 5;
                memcpy(d->msg, d->head, 5);
                d->head_len = 0;
            }
        }
        if (d->total == 0 || d->bad) {
            continue;
        }
        k = n - i;
        if (k > d->total - d->got) {
            k = (unsigned)(d->total - d->got);
        }
        if (k != 0 && d->type == 'd') {
            v->copy_bytes += k;
            s->copy_total += k;
        }
        /* Bytes past a hole are not contiguous with the message's start, so
         * they are not worth keeping: the message's contiguous prefix alone
         * is parsed when it completes. */
        if (d->got < PG_BUF && d->hole == PG_NO_HOLE) {
            unsigned room = (unsigned)(PG_BUF - d->got);
            memcpy(d->msg + d->got, p + i, k < room ? k : room);
        }
        d->got += k;
        i += k;
        if (d->got == d->total) {
            uint64_t contiguous = d->hole == PG_NO_HOLE ? d->got : d->hole;
            unsigned avail = contiguous < PG_BUF ? (unsigned)contiguous : PG_BUF;
            pg_typed_message(s, role, d->msg, d->total, avail, v);
            d->total = d->got = 0;
            d->hole = PG_NO_HOLE;
        }
    }
}

/* Wire bytes of a segment the capture truncated away, right after its
 * captured prefix: the segment's sequence numbers say exactly where they
 * were, only their content is missing. Bytes missing inside the current
 * message are dropped within it, so the stream stays aligned: the message's
 * contiguous prefix is still parsed when it completes, as for the PG_BUF
 * cap, and CopyData positions count as the wire bytes they are. Anything
 * else loses the direction: a header, the untyped startup phase (whose
 * framing depends on the missing content itself) or the bytes past a
 * message's end give no evidence of where the next message starts, and
 * parsing there would corrupt attributes. */
static void pg_drop(struct pg_session *s, struct pg_direction *d, unsigned role, uint64_t missing, struct pg_view *v)
{
    if (missing == 0 || d->bad || s->tls) {
        return;
    }
    while (missing > 0 && !d->bad) {
        uint64_t room, k;

        if ((role == PG_SERVER && (s->ssl_pending || s->gss_pending)) || d->untyped || d->total == 0) {
            d->bad = true;
            break;
        }
        room = d->total - d->got;
        k = missing < room ? missing : room;
        if (d->hole == PG_NO_HOLE) {
            d->hole = d->got;
        }
        if (k != 0 && d->type == 'd') {
            v->copy_bytes += (uint32_t)k;
            s->copy_total += k;
        }
        d->got += k;
        missing -= k;
        if (d->got == d->total) {
            uint64_t contiguous = d->hole == PG_NO_HOLE ? d->got : d->hole;
            unsigned avail = contiguous < PG_BUF ? (unsigned)contiguous : PG_BUF;
            pg_typed_message(s, role, d->msg, d->total, avail, v);
            d->total = d->got = 0;
            d->hole = PG_NO_HOLE;
        }
        /* Bytes missing past the message's end fall in the next header: the
         * loop's guard loses the direction before they are accounted. */
    }
}

/* --- TCP segments (as in examples/ldap and examples/modbus) --- */

struct pg_segment {
    unsigned base;
    const uint8_t *p;
    unsigned n, total;
    uint32_t seq;
    uint16_t sport, dport;
};

static bool pg_segment_at(const ipacket_t *ipacket, unsigned tcp_index, struct pg_segment *seg)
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
            unsigned length = pg_be16(ipacket->data + ip + 2);
            if (length > 0) {
                end = ip + length;
            }
        } else if (ip_proto == PROTO_IPV6 && ip < caplen && caplen - ip >= 6) {
            end = ip + 40 + pg_be16(ipacket->data + ip + 4);
        }
    }
    seg->base = tcp + header;
    seg->p = ipacket->data + seg->base;
    seg->total = end > seg->base ? end - seg->base : 0;
    seg->n = seg->total < caplen - seg->base ? seg->total : caplen - seg->base;
    seg->seq = pg_be32(ipacket->data + tcp + 4);
    seg->sport = pg_be16(ipacket->data + tcp);
    seg->dport = pg_be16(ipacket->data + tcp + 2);
    return true;
}

static void pg_init_direction(struct pg_direction *d, bool untyped)
{
    memset(d, 0, sizeof(*d));
    d->untyped = untyped;
    d->hole = PG_NO_HOLE;
}

static void pg_init_session(struct pg_session *s, bool midstream, uint8_t client_dir)
{
    memset(s, 0, sizeof(*s));
    s->ssl_state = -1;
    s->client_dir = client_dir;
    s->auth_phase = !midstream; /* a session followed from its startup is in authentication until told */
    pg_init_direction(&s->dir[PG_CLIENT], !midstream);
    pg_init_direction(&s->dir[PG_SERVER], false);
}

static bool pg_alloc_direction(struct pg_direction *d)
{
    if (d->msg == NULL) {
        d->msg = malloc(PG_BUF);
    }
    return d->msg != NULL;
}

static void pg_session_packet(const ipacket_t *ipacket, unsigned tcp_index, struct pg_session *s)
{
    struct pg_segment seg;
    struct pg_view *v = &s->view;
    struct pg_direction *d;
    unsigned role, skip = 0, dir = 0;
    int32_t diff;

    if (s->stamped && s->packet_id == ipacket->packet_id) {
        return;
    }
    s->stamped = true;
    s->packet_id = ipacket->packet_id;
    memset(v, 0, sizeof(*v));
    v->ssl_request = -1;
    if (!pg_segment_at(ipacket, tcp_index, &seg) || seg.total == 0) {
        return;
    }
    if (ipacket->session != NULL) {
        dir = get_session_last_packet_direction(ipacket->session) & 1;
    }
    role = dir == s->client_dir ? PG_CLIENT : PG_SERVER;
    d = &s->dir[role];
    v->dir_known = true;
    v->is_client = role == PG_CLIENT;
    if (!pg_alloc_direction(d)) {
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
            d->total = d->got = 0; /* lost bytes: drop the message begun before them */
            d->hole = PG_NO_HOLE;
            d->head_len = 0;
            d->lost = true;
        }
    }
    d->seq_known = true;
    d->next_seq = seg.seq + seg.total;
    v->scanned = true;
    if (skip < seg.n) {
        pg_bytes(s, d, role, seg.p + skip, seg.n - skip, v);
    }
    /* The wire bytes of this segment the capture cut away (seg.total counts
     * them, seg.n does not) are accounted too, or the reassembly would go
     * on parsing the bytes that follow them at the wrong message offset. */
    {
        unsigned hole_start = skip > seg.n ? skip : seg.n;
        if (hole_start < seg.total) {
            pg_drop(s, d, role, seg.total - hole_start, v);
        }
    }
    v->ssl_request = s->ssl_state;
    v->copy_total_bytes = s->copy_total;
}

/* --- the classification --- */

static bool pg_owned(const ipacket_t *ipacket, unsigned previous_index)
{
    return ipacket->session != NULL && (unsigned)ipacket->proto_hierarchy->len > previous_index + 1
           && ipacket->proto_hierarchy->proto_path[previous_index + 1] == PROTO_POSTGRESQL_EXAMPLE;
}

static void pg_free(struct pg_session *s)
{
    if (s != NULL) {
        free(s->dir[0].msg);
        free(s->dir[1].msg);
        free(s);
    }
}

/* A CommandComplete tag is a printable C string whose first word is an SQL
 * command. A frontend Close message has the same type letter C, but its body
 * starts with 'S' or 'P' and a statement or portal name; the known-command
 * test keeps SELECT, SET and SHOW (which also start with S) on the backend
 * side. */
static bool pg_command_complete_shape(const uint8_t *body, unsigned n)
{
    static const char *const commands[] = {
        "ALTER", "ANALYZE", "BEGIN", "CALL", "CHECKPOINT", "CLOSE", "CLUSTER", "COMMENT",
        "COMMIT", "COPY", "CREATE", "DEALLOCATE", "DECLARE", "DELETE", "DISCARD", "DO",
        "DROP", "EXECUTE", "EXPLAIN", "FETCH", "GRANT", "IMPORT", "INSERT", "LISTEN",
        "LOAD", "LOCK", "LOGIN", "MERGE", "MOVE", "NOTIFY", "PREPARE", "REASSIGN",
        "REFRESH", "REINDEX", "RELEASE", "RESET", "REVOKE", "ROLLBACK", "SAVEPOINT",
        "SECURITY", "SELECT", "SET", "SHOW", "START", "TRUNCATE", "UNLISTEN", "UPDATE",
        "VACUUM"
    };
    char word[16];
    unsigned i, len = 0;

    if (n < 2 || body[n - 1] != 0 || !isupper(body[0])) {
        return false;
    }
    for (i = 0; i + 1 < n && isupper(body[i]) && len + 1 < sizeof(word); i++) {
        word[len++] = (char)body[i];
    }
    word[len] = '\0';
    if (len == 0 || (i + 1 < n && body[i] != ' ' && body[i] != 0)) {
        return false;
    }
    for (i = 0; i < sizeof(commands) / sizeof(commands[0]); i++) {
        if (strcmp(word, commands[i]) == 0) {
            return true;
        }
    }
    return false;
}

/* A frontend Describe's body is 'S' or 'P' and the statement or portal name
 * as a NUL-terminated string that ends exactly at the body end: an earlier
 * NUL would end the name before the body does, leaving trailing bytes. */
static bool pg_describe_shape(const uint8_t *body, unsigned n)
{
    return pg_named_shape(body, n);
}

/* A backend DataRow's body is an int16 field count and exactly that many
 * int32 length/value pairs: -1 is a NULL, a nonnegative length consumes
 * exactly that many bytes, and the consumed bytes end exactly at the body
 * end. A negative count or a reserved negative length other than -1 is not
 * a DataRow. */
static bool pg_datarow_shape(const uint8_t *body, unsigned n)
{
    unsigned pos = 2;
    int count, i;

    if (n < 2) {
        return false;
    }
    count = (int16_t)pg_be16(body);
    if (count < 0) {
        return false;
    }
    for (i = 0; i < count; i++) {
        uint32_t len;

        if (pos + 4 > n) {
            return false;
        }
        len = pg_be32(body + pos);
        pos += 4;
        if (len == 0xffffffffu) {
            continue; /* a NULL: no bytes */
        }
        if ((int32_t)len < 0 || len > n - pos) {
            return false;
        }
        pos += len;
    }
    return pos == n;
}

/* Which side the first typed message comes from: 1 frontend, 0 backend, -1
 * unknown. Overlapping type letters are resolved by their fixed shapes where
 * possible. */
static int pg_first_typed_side(const uint8_t *p, unsigned n)
{
    uint8_t type;
    uint32_t length, body;

    if (n < 5 || !pg_type_valid(p[0])) {
        return -1;
    }
    type = p[0];
    length = pg_be32(p + 1);
    body = length >= 4 ? length - 4 : 0;
    switch (type) {
    case 'Q': case 'P': case 'B': case 'F': case 'X': case 'p':
        return 1;
    case 'R': case 'K': case 'T': case 'I': case 'N': case 'Z': case 'A': case 'V':
    case 'G': case 'W': case '1': case '2': case '3': case 'n': case 's': case 't': case 'v':
        return 0;
    case 'H':
        /* Flush has no body; a longer H is backend CopyOutResponse only when
         * its exact format/count shape holds. */
        if (length == 4) {
            return 1;
        }
        if (body <= n - 5 && pg_copy_response_shape(p + 5, body)) {
            return 0;
        }
        return -1;
    case 'S':
        /* Sync has no body; a longer S is backend ParameterStatus only when
         * its exact name/value shape holds. */
        if (length == 4) {
            return 1;
        }
        if (body <= n - 5 && pg_parameter_status_shape(p + 5, body)) {
            return 0;
        }
        return -1;
    case 'E':
        /* Execute (frontend) and ErrorResponse (backend) share E. Length 4
         * is invalid for both, and only exactly one provable shape decides. */
        if (body <= n - 5) {
            bool execute = pg_execute_shape(p + 5, body);
            bool error = pg_error_shape(p + 5, body);

            if (execute != error) {
                return execute ? 1 : 0;
            }
        }
        return -1;
    case 'D':
        /* Describe (frontend) and DataRow (backend) share the type letter.
         * Only an exact shape decides: a length alone proves nothing, a
         * named portal or statement makes a Describe as long as a DataRow.
         * When the body is incomplete or neither shape is provable, the side
         * is unknown and the port and session-direction fallbacks decide. */
        if (body <= n - 5) {
            bool describe = pg_describe_shape(p + 5, body);
            bool datarow = pg_datarow_shape(p + 5, body);

            if (describe != datarow) {
                return describe ? 1 : 0;
            }
        }
        return -1;
    case 'C':
        if (body <= n - 5) {
            /* A known CommandComplete tag stays backend even when its first
             * byte is S (SET, SHOW, SELECT); otherwise only an exact Close
             * shape proves the frontend side. Neither shape proves nothing. */
            if (pg_command_complete_shape(p + 5, body)) {
                return 0;
            }
            if (pg_named_shape(p + 5, body)) {
                return 1;
            }
        }
        return -1;
    default:
        return -1;
    }
}

static int pg_port_side(uint16_t sport, uint16_t dport)
{
    if (dport == 5432 && sport != 5432) {
        return 1;
    }
    if (sport == 5432 && dport != 5432) {
        return 0;
    }
    if ((sport >= PG_EPHEMERAL_PORT) != (dport >= PG_EPHEMERAL_PORT)) {
        return dport >= PG_EPHEMERAL_PORT ? 0 : 1;
    }
    return -1;
}

/* Claims the layer above TCP for the packet's session and parses the packet into its state. */
static mmt_classify_verdict_t pg_claim(ipacket_t *ipacket, unsigned previous_index, const struct pg_segment *seg,
                                       bool midstream, int current_side)
{
    struct pg_session *s;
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
    next.proto_id = PROTO_POSTGRESQL_EXAMPLE;
    next.offset = (uint16_t)(seg->base - (unsigned)tcp_offset);
    next.status = Classified;
    if (!set_classified_proto(ipacket, previous_index + 1, next)) {
        return MMT_CLASSIFY_SKIP;
    }
    if (ipacket->session != NULL) {
        set_session_timeout_delay(ipacket->session, PG_SESSION_TIMEOUT);
        s = calloc(1, sizeof(*s));
        if (s != NULL) {
            dir = get_session_last_packet_direction(ipacket->session) & 1;
            if (current_side == 0) {
                dir ^= 1; /* the server sent this packet: the client is the other direction */
            }
            pg_init_session(s, midstream, (uint8_t)dir);
            set_proto_session_data(ipacket->session, s, previous_index + 1);
            pg_session_packet(ipacket, previous_index, s);
        }
    }
    return MMT_CLASSIFY_MATCHED;
}

/* A packet of a session this plugin owns: parsed (once), and still the plugin's. */
static mmt_classify_verdict_t pg_own(ipacket_t *ipacket, unsigned previous_index)
{
    struct pg_session *s = get_proto_session_data_from_packet(ipacket, previous_index + 1);

    if (s != NULL) {
        pg_session_packet(ipacket, previous_index, s);
    }
    return MMT_CLASSIFY_MATCHED;
}

/*
 * After TCP: PostgreSQL on any port only when its wire content is
 * conservative enough: SSLRequest, GSSENCRequest, a valid startup packet, or
 * typed messages with structural or repeated-message evidence.
 */
static mmt_classify_verdict_t classify_after_tcp(ipacket_t *ipacket, unsigned previous_index)
{
    struct pg_segment seg;
    unsigned used = 0;
    int side = -1;
    bool startup = false;

    if (pg_owned(ipacket, previous_index)) {
        return pg_own(ipacket, previous_index);
    }
    if (!pg_segment_at(ipacket, previous_index, &seg) || seg.n == 0) {
        return MMT_CLASSIFY_SKIP;
    }
    if (pg_ssl_request_at(seg.p, seg.n) || pg_gss_request_at(seg.p, seg.n)
        || pg_startup_valid(seg.p, seg.n, &used)) {
        side = 1;
        startup = true;
    } else if (pg_recognize_typed(seg.p, seg.n)) {
        side = pg_first_typed_side(seg.p, seg.n);
        if (side < 0) {
            side = pg_port_side(seg.sport, seg.dport);
        }
        if (side < 0 && ipacket->session != NULL) {
            unsigned dir = get_session_last_packet_direction(ipacket->session) & 1;
            side = dir == (get_session_setup_direction(ipacket->session) & 1) ? 1 : 0;
        }
        if (side < 0) {
            side = 1;
        }
    } else {
        return MMT_CLASSIFY_SKIP;
    }
    return pg_claim(ipacket, previous_index, &seg, !startup, side);
}

/* --- the session data hooks --- */

/* Creates the session data of a new session (session_context = "true"). */
void postgresql_example_hook_session_data_init(ipacket_t *ipacket, unsigned index)
{
    struct pg_session *s;

    /* mmt-dpi calls this again on a reclassification or an update: keep the
       state the classification created. */
    if (ipacket->session == NULL || get_proto_session_data_from_packet(ipacket, index) != NULL) {
        return;
    }
    set_session_timeout_delay(ipacket->session, PG_SESSION_TIMEOUT);
    s = calloc(1, sizeof(*s));
    if (s != NULL) {
        /* Reaching here means the classification never parsed this session's
           start: it is joined midstream, so no startup phase is assumed. */
        pg_init_session(s, true, 0);
        set_proto_session_data(ipacket->session, s, index);
    }
}

/* Frees the session data of a session. */
void postgresql_example_hook_session_data_cleanup(mmt_session_t *session, unsigned index)
{
    pg_free(get_proto_session_data(session, index));
    set_proto_session_data(session, NULL, index);
}

static bool pg_tcp_below(const ipacket_t *packet, mmt_proto_index_t proto_index, unsigned *tcp_index)
{
    if (proto_index == 0 || packet->proto_hierarchy->proto_path[proto_index - 1] != PROTO_TCP) {
        return false;
    }
    *tcp_index = proto_index - 1;
    return true;
}

/* Updates the session data from a packet. */
int postgresql_example_hook_session_data_analysis(ipacket_t *ipacket, unsigned index)
{
    struct pg_session *s = get_proto_session_data_from_packet(ipacket, index);
    unsigned tcp_index;

    if (s != NULL && pg_tcp_below(ipacket, index, &tcp_index)) {
        pg_session_packet(ipacket, tcp_index, s);
    }
    return 0; /* MMT_CONTINUE: go on with the packet */
}

/* --- packet bytes without a session --- */

/* The first typed message's side, or the startup side, for a packet parsed
 * alone: PG_CLIENT, PG_SERVER, or -1 when the type is directionally ambiguous
 * (CopyData, CopyDone). */
static int pg_alone_side(const uint8_t *p, unsigned n)
{
    unsigned used;
    int side;

    if (pg_ssl_request_at(p, n) || pg_gss_request_at(p, n) || pg_startup_valid(p, n, &used)) {
        return PG_CLIENT;
    }
    side = pg_first_typed_side(p, n);
    if (side == 0) {
        return PG_SERVER;
    }
    if (side == 1) {
        return PG_CLIENT;
    }
    return -1;
}

/* Parse bytes as a fresh stream. A trailing partial typed message is not
 * reported as complete, but CopyData bytes already count. */
static void pg_parse_alone(const uint8_t *p, unsigned n, struct pg_view *view)
{
    struct pg_session s;
    struct pg_direction *d;
    int side = pg_alone_side(p, n);
    unsigned role = side == PG_SERVER ? PG_SERVER : PG_CLIENT;
    unsigned used;
    bool midstream = !(pg_ssl_request_at(p, n) || pg_gss_request_at(p, n) || pg_startup_valid(p, n, &used));

    pg_init_session(&s, midstream, 0);
    d = &s.dir[role];
    if (!pg_alloc_direction(d)) {
        memset(view, 0, sizeof(*view));
        view->ssl_request = -1;
        return;
    }
    memset(view, 0, sizeof(*view));
    view->ssl_request = -1;
    view->scanned = true;
    view->dir_known = side >= 0;
    view->is_client = role == PG_CLIENT;
    pg_bytes(&s, d, role, p, n, view);
    view->ssl_request = s.ssl_state;
    view->copy_total_bytes = s.copy_total;
    free(d->msg);
}

/* --- the extraction hooks --- */

static const struct pg_view pg_none = { .ssl_request = -1 };

static _Thread_local struct {
    bool valid;
    const ipacket_t *packet;
    const uint8_t *data;
    uint64_t packet_id;
    unsigned index, caplen;
    struct pg_view view;
} pg_alone;

static const struct pg_view *pg_view_of(const ipacket_t *packet, mmt_proto_index_t proto_index)
{
    unsigned caplen = packet->p_hdr->caplen, tcp_index;
    int offset;

    if (packet->session != NULL && pg_tcp_below(packet, proto_index, &tcp_index)) {
        struct pg_session *s = get_proto_session_data_from_packet(packet, proto_index);
        if (s != NULL) {
            pg_session_packet(packet, tcp_index, s);
            return &s->view;
        }
    }
    if (pg_alone.valid && pg_alone.packet == packet && pg_alone.data == packet->data
        && pg_alone.packet_id == packet->packet_id && pg_alone.index == proto_index
        && pg_alone.caplen == caplen) {
        return &pg_alone.view;
    }
    offset = get_packet_offset_at_index(packet, proto_index);
    if (offset < 0 || (unsigned)offset >= caplen) {
        return &pg_none;
    }
    pg_parse_alone(packet->data + offset, caplen - (unsigned)offset, &pg_alone.view);
    pg_alone.packet = packet;
    pg_alone.data = packet->data;
    pg_alone.packet_id = packet->packet_id;
    pg_alone.index = proto_index;
    pg_alone.caplen = caplen;
    pg_alone.valid = true;
    return &pg_alone.view;
}

static int pg_u8(attribute_t *extracted_data, unsigned value)
{
    *(uint8_t *)extracted_data->data = (uint8_t)value;
    return 1;
}

static int pg_u16(attribute_t *extracted_data, unsigned value)
{
    uint16_t v = (uint16_t)value;
    memcpy(extracted_data->data, &v, sizeof(v));
    return 1;
}

static int pg_u32(attribute_t *extracted_data, uint32_t value)
{
    memcpy(extracted_data->data, &value, sizeof(value));
    return 1;
}

static int pg_u64(attribute_t *extracted_data, uint64_t value)
{
    memcpy(extracted_data->data, &value, sizeof(value));
    return 1;
}

static int pg_string_out(attribute_t *extracted_data, bool present, const char *text)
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

#define PG_VIEW const struct pg_view *v = pg_view_of(packet, proto_index)

int postgresql_example_hook_extract_is_client(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                              attribute_t *extracted_data)
{
    PG_VIEW;
    return v->dir_known ? pg_u8(extracted_data, v->is_client ? 1 : 0) : 0;
}

int postgresql_example_hook_extract_message_type(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                                 attribute_t *extracted_data)
{
    PG_VIEW;
    return pg_string_out(extracted_data, v->has_message, v->message_type);
}

int postgresql_example_hook_extract_message_length(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                                   attribute_t *extracted_data)
{
    PG_VIEW;
    if (!v->has_message || strcmp(v->message_type, "SSL response") == 0
        || strcmp(v->message_type, "GSSAPI encryption response") == 0) {
        return 0;
    }
    return pg_u32(extracted_data, v->message_length);
}

int postgresql_example_hook_extract_message_count(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                                  attribute_t *extracted_data)
{
    PG_VIEW;
    return v->scanned ? pg_u16(extracted_data, v->message_count) : 0;
}

int postgresql_example_hook_extract_startup_user(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                                 attribute_t *extracted_data)
{
    PG_VIEW;
    return pg_string_out(extracted_data, v->has_startup_user, v->startup_user);
}

int postgresql_example_hook_extract_startup_database(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                                     attribute_t *extracted_data)
{
    PG_VIEW;
    return pg_string_out(extracted_data, v->has_startup_database, v->startup_database);
}

int postgresql_example_hook_extract_ssl_request(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                                attribute_t *extracted_data)
{
    PG_VIEW;
    return v->ssl_request >= 0 ? pg_u8(extracted_data, (unsigned)v->ssl_request) : 0;
}

int postgresql_example_hook_extract_auth_type(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                              attribute_t *extracted_data)
{
    PG_VIEW;
    return v->has_auth_type ? pg_u32(extracted_data, v->auth_type) : 0;
}

int postgresql_example_hook_extract_auth_method(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                                attribute_t *extracted_data)
{
    PG_VIEW;
    return pg_string_out(extracted_data, v->has_auth_method, v->auth_method);
}

int postgresql_example_hook_extract_auth_result(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                                attribute_t *extracted_data)
{
    PG_VIEW;
    return pg_string_out(extracted_data, v->has_auth_result, v->auth_result);
}

int postgresql_example_hook_extract_sqlstate(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                             attribute_t *extracted_data)
{
    PG_VIEW;
    return pg_string_out(extracted_data, v->has_sqlstate, v->sqlstate);
}

int postgresql_example_hook_extract_sqlstate_class(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                                   attribute_t *extracted_data)
{
    PG_VIEW;
    return pg_string_out(extracted_data, v->has_sqlstate, v->sqlstate_class);
}

int postgresql_example_hook_extract_query_keyword(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                                  attribute_t *extracted_data)
{
    PG_VIEW;
    return pg_string_out(extracted_data, v->has_query_keyword, v->query_keyword);
}

int postgresql_example_hook_extract_copyout_response(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                                     attribute_t *extracted_data)
{
    PG_VIEW;
    return v->copyout_response ? pg_u8(extracted_data, 1) : 0;
}

int postgresql_example_hook_extract_copy_bytes(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                               attribute_t *extracted_data)
{
    PG_VIEW;
    return v->copy_bytes != 0 ? pg_u32(extracted_data, v->copy_bytes) : 0;
}

int postgresql_example_hook_extract_copy_total_bytes(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                                     attribute_t *extracted_data)
{
    PG_VIEW;
    return v->copy_total_bytes != 0 ? pg_u64(extracted_data, v->copy_total_bytes) : 0;
}

int postgresql_example_hook_extract_command_tag(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                                attribute_t *extracted_data)
{
    PG_VIEW;
    return pg_string_out(extracted_data, v->has_command_tag, v->command_tag);
}

int postgresql_example_hook_extract_command_rows(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                                 attribute_t *extracted_data)
{
    PG_VIEW;
    return v->has_command_rows ? pg_u64(extracted_data, v->command_rows) : 0;
}

/* Attaches the protocol to TCP by content (classify_after_tcp); returns 1, or 0 to fail the load. */
int postgresql_example_hook_register_parents(protocol_t *protocol_struct)
{
    (void)protocol_struct;
    /* Weight 4: before mmt-dpi's own PostgreSQL classifier (weight 40). */
    return register_classification_function_with_parent_protocol(PROTO_TCP, classify_after_tcp, 4) ? 1 : 0;
}
