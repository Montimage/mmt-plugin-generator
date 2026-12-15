/*
 * src/smtp_example_impl.c: the hooks of the smtp_example plugin (issue #178).
 *
 * SMTP (RFC 5321) is lines ending in CRLF. The client sends commands, a verb
 * and its argument ("RCPT TO:<bob@example.org>"); the server answers each
 * with a reply, a 3-digit code then text, on several lines when the code is
 * followed by "-" on all of them but the last (section 4.2.1), the text
 * often starting with an enhanced status code (RFC 3463, "5.1.1"). Replies
 * come in the order of the commands, also when the client sends several
 * at once (PIPELINING, RFC 2920), so each reply is matched with the oldest
 * command still waiting for one (reply_to).
 *
 * After DATA and its 354 reply, the client sends the message (RFC 5322)
 * until a line holding only "."; after "BDAT <size>" (RFC 3030), <size>
 * bytes. In the message, each MIME part's headers (RFC 2045) are read: its
 * Content-Type and its file name (RFC 2183 Content-Disposition filename,
 * else the Content-Type name parameter). A part starts after a line that
 * starts with "--" (a boundary, RFC 2046 section 5.1.1), the message's
 * headers at its first line. After STARTTLS and its 220 reply (RFC 3207),
 * the bytes are TLS: nothing more is read.
 *
 * A session keeps, per direction, the bytes of a line not ended yet (at
 * most 1024, the rest of a longer line is dropped) and the next TCP
 * sequence number: a retransmitted segment reports nothing, one after a
 * gap drops the line begun before it. A segment reports what ends in it:
 * the first command (command, argument, mail_from, rcpt_to) and the first
 * reply (reply_code, enhanced_status, reply_text, reply_to), with the
 * counts of all of them; in message content, the MIME fields.
 *
 * Without a session (mmt-plugin test's packets behind Ethernet), the
 * layer's bytes are parsed alone: a first line with a reply code is a
 * reply, one with a command verb a command, any other line message
 * content, its headers from the first line; there is no reply_to.
 *
 * Classification (smtp_example_hook_register_parents, weight 4, before
 * mmt-dpi's own SMTP): a segment with a payload to or from port 25, 587 or
 * 2525 claims its session. Where the parse runs (as in ocip-plugin): the
 * classification function on the packets of a session this plugin owns
 * while TCP still classifies it, then the session data hooks; each packet
 * is parsed once (the state records the packet's id).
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

#include "smtp_example_mmt_plugin.h"

#define SM_LINE 1024     /* the bytes of a line kept */
#define SM_TEXT 63       /* the bytes of an MMT_STRING_DATA value */
#define SM_VERB 15
#define SM_PENDING 64    /* the commands waiting for a reply, at most */
#define SM_HEADER 512    /* the bytes of a MIME header kept, with its folded lines */
#define SM_SESSION_TIMEOUT 600

static bool sm_server_port(unsigned port)
{
    return port == 25 || port == 587 || port == 2525;
}

/* What one segment reports. */
struct sm_view {
    bool scanned;
    bool dir_known, is_client;
    bool has_command;
    char command[SM_VERB + 1];
    uint8_t argument[SM_LINE];
    unsigned argument_len;
    bool has_from, has_rcpt;
    char mail_from[SM_TEXT + 1], rcpt_to[SM_TEXT + 1];
    uint16_t command_count, rcpt_count;
    bool has_reply, has_enhanced, has_reply_to;
    uint16_t reply_code;
    char enhanced[SM_TEXT + 1], reply_text[SM_TEXT + 1], reply_to[SM_VERB + 1];
    uint16_t reply_count;
    bool in_data;
    bool has_type, type_is_files, has_filename;
    char content_type[SM_TEXT + 1], filename[SM_TEXT + 1];
    uint16_t attachments;
    bool tls;
};

/* One direction of a session. */
struct sm_direction {
    bool seq_known;
    uint32_t next_seq;
    uint8_t line[SM_LINE];
    unsigned line_len;
    bool line_cut;       /* the line had more than SM_LINE bytes */
    /* message content (the client's direction) */
    bool in_data;
    uint32_t bdat_left;
    bool in_headers;     /* in a part's (or the message's) headers */
    char header[SM_HEADER];
    unsigned header_len;
    char part_type[SM_TEXT + 1], part_name[SM_TEXT + 1];
    bool part_has_type, part_has_name;
    /* a reply continued on more lines (the server's direction) */
    bool reply_open;
};

struct sm_session {
    bool stamped;
    uint64_t packet_id;
    struct sm_view view;
    struct sm_direction dir[2]; /* [1]: the client's */
    char pending[SM_PENDING][SM_VERB + 1];
    unsigned pending_head, pending_count;
    bool greeted;        /* the greeting (the first reply) was seen */
    bool data_asked;     /* a DATA waits for its reply */
    bool tls_asked, tls;
};

static uint16_t sm_be16(const uint8_t *p)
{
    return (uint16_t)((p[0] << 8) | p[1]);
}

static uint32_t sm_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static char sm_upper(uint8_t c)
{
    return (char)(c >= 'a' && c <= 'z' ? c - ('a' - 'A') : c);
}

static char sm_lower(uint8_t c)
{
    return (char)(c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c);
}

static bool sm_is_digit(uint8_t c)
{
    return c >= '0' && c <= '9';
}

/* Case-insensitive prefix test. */
static bool sm_starts(const uint8_t *p, unsigned n, const char *lit)
{
    unsigned i, m = (unsigned)strlen(lit);

    if (n < m) {
        return false;
    }
    for (i = 0; i < m; i++) {
        if (sm_lower(p[i]) != sm_lower((uint8_t)lit[i])) {
            return false;
        }
    }
    return true;
}

static void sm_copy(char *out, size_t size, const uint8_t *p, unsigned n)
{
    if (n > size - 1) {
        n = (unsigned)(size - 1);
    }
    memcpy(out, p, n);
    out[n] = '\0';
}

/* The verbs of RFC 5321 and its extensions: a first line starting with one, then a space or its end, is a command. */
static const char *const sm_verbs[] = {"HELO", "EHLO", "MAIL", "RCPT", "DATA", "BDAT", "RSET", "VRFY", "EXPN",
                                       "HELP", "NOOP", "QUIT", "STARTTLS", "AUTH", "ETRN", "ATRN", "TURN",
                                       "SEND", "SOML", "SAML", "XCLIENT", "XFORWARD"};

/* The length of the verb at the start of a line (letters only), 0 when it is not one of sm_verbs. */
static unsigned sm_verb(const uint8_t *p, unsigned n)
{
    unsigned i, k;
    char verb[SM_VERB + 1];

    for (i = 0; i < n && i < SM_VERB && ((p[i] >= 'A' && p[i] <= 'Z') || (p[i] >= 'a' && p[i] <= 'z')); i++) {
        verb[i] = sm_upper(p[i]);
    }
    if (i == 0 || (i < n && p[i] != ' ')) {
        return 0;
    }
    verb[i] = '\0';
    for (k = 0; k < sizeof(sm_verbs) / sizeof(sm_verbs[0]); k++) {
        if (strcmp(verb, sm_verbs[k]) == 0) {
            return i;
        }
    }
    return 0;
}

/* A reply line: 3 digits, then a space, a hyphen or its end. */
static bool sm_is_reply(const uint8_t *p, unsigned n)
{
    return n >= 3 && p[0] >= '2' && p[0] <= '5' && sm_is_digit(p[1]) && sm_is_digit(p[2])
           && (n == 3 || p[3] == ' ' || p[3] == '-');
}

/* The address of a path: between < and >, else up to a space. */
static void sm_path(const uint8_t *p, unsigned n, char out[SM_TEXT + 1])
{
    unsigned i = 0, start, end;

    while (i < n && p[i] == ' ') {
        i++;
    }
    if (i < n && p[i] == '<') {
        start = ++i;
        while (i < n && p[i] != '>') {
            i++;
        }
        end = i;
    } else {
        start = i;
        while (i < n && p[i] != ' ') {
            i++;
        }
        end = i;
    }
    sm_copy(out, SM_TEXT + 1, p + start, end - start);
}

/* --- the commands waiting for a reply --- */

static void sm_push(struct sm_session *s, const char *verb)
{
    if (s == NULL || s->pending_count == SM_PENDING) {
        return;
    }
    strcpy(s->pending[(s->pending_head + s->pending_count) % SM_PENDING], verb);
    s->pending_count++;
}

static bool sm_pop(struct sm_session *s, char out[SM_VERB + 1])
{
    if (s == NULL || s->pending_count == 0) {
        return false;
    }
    strcpy(out, s->pending[s->pending_head]);
    s->pending_head = (s->pending_head + 1) % SM_PENDING;
    s->pending_count--;
    return true;
}

/* --- MIME headers in message content --- */

/* The value of parameter name (case-insensitive) in a header's parameters, unquoted. */
static bool sm_param(const char *h, unsigned n, const char *name, char out[SM_TEXT + 1])
{
    unsigned i, m = (unsigned)strlen(name), start;

    for (i = 0; i + m + 1 <= n; i++) {
        if ((i == 0 || h[i - 1] == ';' || h[i - 1] == ' ' || h[i - 1] == '\t')
            && sm_starts((const uint8_t *)h + i, n - i, name) && h[i + m] == '=') {
            i += m + 1;
            if (i < n && h[i] == '"') {
                start = ++i;
                while (i < n && h[i] != '"') {
                    i++;
                }
            } else {
                start = i;
                while (i < n && h[i] != ';' && h[i] != ' ' && h[i] != '\t') {
                    i++;
                }
            }
            sm_copy(out, SM_TEXT + 1, (const uint8_t *)h + start, i - start);
            return i > start;
        }
    }
    return false;
}

/* One complete header of the current part. */
static void sm_header(struct sm_direction *d, struct sm_view *v)
{
    const char *h = d->header;
    unsigned n = d->header_len, i, start;
    char name[SM_TEXT + 1];

    if (sm_starts((const uint8_t *)h, n, "content-type:")) {
        for (i = 13; i < n && (h[i] == ' ' || h[i] == '\t'); i++) {
        }
        start = i;
        while (i < n && h[i] != ';' && h[i] != ' ' && h[i] != '\t') {
            i++;
        }
        d->part_has_type = true;
        sm_copy(d->part_type, sizeof(d->part_type), (const uint8_t *)h + start, i - start);
        for (i = 0; d->part_type[i] != '\0'; i++) {
            d->part_type[i] = sm_lower((uint8_t)d->part_type[i]);
        }
        if (!v->has_type) {
            v->has_type = true;
            strcpy(v->content_type, d->part_type);
        }
        if (!d->part_has_name && sm_param(h + 13, n - 13, "name", name)) {
            d->part_has_name = true;
            strcpy(d->part_name, name);
        }
    } else if (sm_starts((const uint8_t *)h, n, "content-disposition:")) {
        if (sm_param(h + 20, n - 20, "filename", name)) {
            d->part_has_name = true; /* the Content-Disposition name wins (RFC 2183) */
            strcpy(d->part_name, name);
        }
    }
    d->header_len = 0;
}

/* The end of a part's headers. */
static void sm_part_done(struct sm_direction *d, struct sm_view *v)
{
    if (d->header_len > 0) {
        sm_header(d, v);
    }
    if (d->part_has_name) {
        if (v->attachments < 0xffff) {
            v->attachments++;
        }
        if (!v->has_filename) {
            v->has_filename = true;
            strcpy(v->filename, d->part_name);
            if (d->part_has_type) {
                v->has_type = true;
                v->type_is_files = true;
                strcpy(v->content_type, d->part_type);
            }
        }
    }
    d->in_headers = false;
    d->part_has_type = d->part_has_name = false;
}

static void sm_part_start(struct sm_direction *d)
{
    d->in_headers = true;
    d->header_len = 0;
    d->part_has_type = d->part_has_name = false;
}

/* One line of message content. */
static void sm_content_line(struct sm_direction *d, const uint8_t *p, unsigned n, struct sm_view *v)
{
    v->in_data = true;
    if (n >= 3 && p[0] == '-' && p[1] == '-' && p[2] != ' ') {
        if (d->in_headers) {
            sm_part_done(d, v);
        }
        sm_part_start(d); /* a boundary: the next part's headers follow */
        return;
    }
    if (!d->in_headers) {
        return;
    }
    if (n == 0) {
        sm_part_done(d, v);
        return;
    }
    if ((p[0] == ' ' || p[0] == '\t') && d->header_len > 0) {
        /* a folded line continues the header */
        unsigned room = SM_HEADER - d->header_len;
        unsigned k = n < room ? n : room;
        memcpy(d->header + d->header_len, p, k);
        d->header_len += k;
        return;
    }
    if (d->header_len > 0) {
        sm_header(d, v);
    }
    d->header_len = n < SM_HEADER ? n : SM_HEADER;
    memcpy(d->header, p, d->header_len);
}

/* --- lines --- */

static void sm_command_line(struct sm_session *s, const uint8_t *p, unsigned n, unsigned verb_len, struct sm_view *v)
{
    char verb[SM_VERB + 1];
    const uint8_t *arg = p + verb_len;
    unsigned arg_len = n - verb_len, i;

    for (i = 0; i < verb_len; i++) {
        verb[i] = sm_upper(p[i]);
    }
    verb[verb_len] = '\0';
    if (arg_len > 0) { /* the space after the verb */
        arg++;
        arg_len--;
    }
    if (v->command_count < 0xffff) {
        v->command_count++;
    }
    if (!v->has_command) {
        v->has_command = true;
        strcpy(v->command, verb);
        v->argument_len = arg_len < SM_LINE ? arg_len : SM_LINE;
        memcpy(v->argument, arg, v->argument_len);
    }
    if (strcmp(verb, "MAIL") == 0 && sm_starts(arg, arg_len, "from:") && !v->has_from) {
        v->has_from = true;
        sm_path(arg + 5, arg_len - 5, v->mail_from);
    } else if (strcmp(verb, "RCPT") == 0) {
        if (v->rcpt_count < 0xffff) {
            v->rcpt_count++;
        }
        if (sm_starts(arg, arg_len, "to:") && !v->has_rcpt) {
            v->has_rcpt = true;
            sm_path(arg + 3, arg_len - 3, v->rcpt_to);
        }
    }
    if (s == NULL) {
        return;
    }
    if (strcmp(verb, "BDAT") == 0) {
        unsigned long size = 0;
        for (i = 0; i < arg_len && sm_is_digit(arg[i]) && size < 0x7fffffffUL; i++) {
            size = size * 10 + (unsigned long)(arg[i] - '0');
        }
        s->dir[1].bdat_left = (uint32_t)size;
        if (size > 0) {
            sm_part_start(&s->dir[1]);
        }
    } else if (strcmp(verb, "DATA") == 0) {
        s->data_asked = true;
    } else if (strcmp(verb, "STARTTLS") == 0) {
        s->tls_asked = true;
    }
    sm_push(s, verb);
}

static void sm_reply_line(struct sm_session *s, struct sm_direction *d, const uint8_t *p, unsigned n,
                          struct sm_view *v)
{
    bool last = n == 3 || p[3] == ' ';
    bool first_line = !d->reply_open;
    uint16_t code = (uint16_t)((p[0] - '0') * 100 + (p[1] - '0') * 10 + (p[2] - '0'));
    char answered[SM_VERB + 1];
    bool matched = false;
    unsigned i, start;

    if (first_line && !v->has_reply) {
        v->has_reply = true;
        v->reply_code = code;
        i = n > 4 ? 4 : n;
        /* class.subject.detail (RFC 3463 section 2): the class is the code's first digit */
        start = i;
        if (i + 5 <= n && p[i] == p[0] && p[i + 1] == '.') {
            unsigned j = i + 2, digits = 0;
            while (j < n && sm_is_digit(p[j]) && digits < 3) {
                j++;
                digits++;
            }
            if (digits > 0 && j < n && p[j] == '.') {
                unsigned k = j + 1, more = 0;
                while (k < n && sm_is_digit(p[k]) && more < 3) {
                    k++;
                    more++;
                }
                if (more > 0 && (k == n || p[k] == ' ')) {
                    v->has_enhanced = true;
                    sm_copy(v->enhanced, sizeof(v->enhanced), p + i, k - i);
                    start = k < n ? k + 1 : k;
                }
            }
        }
        sm_copy(v->reply_text, sizeof(v->reply_text), p + start, n - start);
    }
    d->reply_open = !last;
    if (!last) {
        return;
    }
    if (v->reply_count < 0xffff) {
        v->reply_count++;
    }
    if (s == NULL) {
        return;
    }
    if (!s->greeted) {
        s->greeted = true; /* the greeting answers no command */
    } else {
        matched = sm_pop(s, answered);
    }
    if (matched && v->reply_count == 1 && !v->has_reply_to) {
        v->has_reply_to = true;
        strcpy(v->reply_to, answered);
    }
    if (matched && strcmp(answered, "DATA") == 0) {
        s->data_asked = false;
        if (code == 354) {
            s->dir[1].in_data = true;
            sm_part_start(&s->dir[1]);
        }
    } else if (matched && strcmp(answered, "STARTTLS") == 0) {
        s->tls_asked = false;
        if (code == 220) {
            s->tls = true;
        }
    }
}

/* One complete line (without its CRLF) of direction d. */
static void sm_line(struct sm_session *s, struct sm_direction *d, bool client, const uint8_t *p, unsigned n,
                    struct sm_view *v)
{
    unsigned verb;

    if (client && d->in_data) {
        if (n == 1 && p[0] == '.') {
            if (d->in_headers) {
                sm_part_done(d, v);
            }
            d->in_data = false; /* the end of the message (RFC 5321 section 4.1.1.4) */
            v->in_data = true;
            sm_push(s, "DATA"); /* DATA's final reply answers the end of the data */
            return;
        }
        if (n > 1 && p[0] == '.') { /* dot-stuffing (section 4.5.2) */
            p++;
            n--;
        }
        sm_content_line(d, p, n, v);
        return;
    }
    if (!client) {
        if (sm_is_reply(p, n)) {
            sm_reply_line(s, d, p, n, v);
        }
        return;
    }
    verb = sm_verb(p, n);
    if (verb > 0) {
        sm_command_line(s, p, n, verb, v);
    } else if (s == NULL) {
        /* parsed alone: a line that is no command is message content */
        d->in_data = true;
        sm_part_start(d);
        sm_content_line(d, p, n, v);
    }
}

/* The bytes p[0..n) of direction d, in order. */
static void sm_bytes(struct sm_session *s, struct sm_direction *d, bool client, const uint8_t *p, unsigned n,
                     struct sm_view *v)
{
    unsigned i = 0, start, k;

    while (i < n) {
        if (client && d->bdat_left > 0) {
            /* a BDAT chunk: its bytes are message content, by count */
            k = n - i < d->bdat_left ? n - i : d->bdat_left;
            v->in_data = true;
            start = i;
            for (; i < start + k; i++) {
                if (p[i] == '\n') {
                    unsigned len = d->line_len > 0 && d->line[d->line_len - 1] == '\r' ? d->line_len - 1 : d->line_len;
                    sm_content_line(d, d->line, len, v);
                    d->line_len = 0;
                } else if (d->line_len < SM_LINE) {
                    d->line[d->line_len++] = p[i];
                }
            }
            d->bdat_left -= k;
            if (d->bdat_left == 0) {
                if (d->line_len > 0) {
                    sm_content_line(d, d->line, d->line_len, v);
                    d->line_len = 0;
                }
                if (d->in_headers) {
                    sm_part_done(d, v);
                }
            }
            continue;
        }
        start = i;
        while (i < n && p[i] != '\n') {
            i++;
        }
        k = i - start;
        if (d->line_len + k > SM_LINE) {
            d->line_cut = true;
            k = SM_LINE - d->line_len;
        }
        memcpy(d->line + d->line_len, p + start, k);
        d->line_len += k;
        if (i < n) { /* a LF: the line ends */
            unsigned len = d->line_len;
            if (len > 0 && d->line[len - 1] == '\r') {
                len--;
            }
            sm_line(s, d, client, d->line, len, v);
            d->line_len = 0;
            d->line_cut = false;
            i++;
        }
    }
}

/* --- TCP segments --- */

struct sm_segment {
    unsigned base;      /* the payload's offset in the packet */
    const uint8_t *p;
    unsigned n, total;  /* captured and announced payload bytes */
    uint32_t seq;
    uint16_t sport, dport;
};

static bool sm_segment_at(const ipacket_t *ipacket, unsigned tcp_index, struct sm_segment *seg)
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
            unsigned length = sm_be16(ipacket->data + ip + 2);
            if (length > 0) {
                end = ip + length;
            }
        } else if (ip_proto == PROTO_IPV6 && ip < caplen && caplen - ip >= 6) {
            end = ip + 40 + sm_be16(ipacket->data + ip + 4);
        }
    }
    seg->base = tcp + header;
    seg->p = ipacket->data + seg->base;
    seg->total = end > seg->base ? end - seg->base : 0;
    seg->n = seg->total < caplen - seg->base ? seg->total : caplen - seg->base;
    seg->seq = sm_be32(ipacket->data + tcp + 4);
    seg->sport = sm_be16(ipacket->data + tcp);
    seg->dport = sm_be16(ipacket->data + tcp + 2);
    return true;
}

/* Parses a packet of a session (TCP at tcp_index) into the session's view. */
static void sm_session_packet(const ipacket_t *ipacket, unsigned tcp_index, struct sm_session *s)
{
    struct sm_segment seg;
    struct sm_view *v = &s->view;
    struct sm_direction *d;
    bool client;
    unsigned skip = 0;
    int32_t diff;

    if (s->stamped && s->packet_id == ipacket->packet_id) {
        return;
    }
    s->stamped = true;
    s->packet_id = ipacket->packet_id;
    memset(v, 0, sizeof(*v));
    if (!sm_segment_at(ipacket, tcp_index, &seg) || seg.total == 0) {
        return;
    }
    client = sm_server_port(seg.dport) || (!sm_server_port(seg.sport) && !sm_is_reply(seg.p, seg.n));
    d = &s->dir[client ? 1 : 0];
    v->dir_known = true;
    v->is_client = client;
    if (d->seq_known) {
        diff = (int32_t)(seg.seq - d->next_seq);
        if (diff < 0) {
            uint32_t old = (uint32_t)0 - (uint32_t)diff;
            if (old >= seg.total) {
                return; /* a retransmission: nothing new */
            }
            skip = old;
        } else if (diff > 0) {
            /* lost bytes: the line begun before them is dropped */
            d->line_len = 0;
            d->header_len = 0;
            d->reply_open = false;
        }
    }
    d->seq_known = true;
    d->next_seq = seg.seq + seg.total;
    v->scanned = true;
    if (s->tls) {
        v->tls = true;
        return;
    }
    if (skip < seg.n) {
        sm_bytes(s, d, client, seg.p + skip, seg.n - skip, v);
    }
}

/* --- the classification --- */

static bool sm_owned(const ipacket_t *ipacket, unsigned previous_index)
{
    return ipacket->session != NULL && (unsigned)ipacket->proto_hierarchy->len > previous_index + 1
           && ipacket->proto_hierarchy->proto_path[previous_index + 1] == PROTO_SMTP_EXAMPLE;
}

static mmt_classify_verdict_t classify_after_tcp(ipacket_t *ipacket, unsigned previous_index)
{
    struct sm_segment seg;
    struct sm_session *s;
    classified_proto_t next;

    if (sm_owned(ipacket, previous_index)) {
        s = get_proto_session_data_from_packet(ipacket, previous_index + 1);
        if (s != NULL) {
            sm_session_packet(ipacket, previous_index, s);
        }
        return MMT_CLASSIFY_MATCHED;
    }
    if (!sm_segment_at(ipacket, previous_index, &seg) || seg.total == 0
        || (!sm_server_port(seg.sport) && !sm_server_port(seg.dport))) {
        return MMT_CLASSIFY_SKIP;
    }
    if (ipacket->session != NULL && get_proto_session_data_from_packet(ipacket, previous_index + 1) != NULL) {
        return MMT_CLASSIFY_SKIP;
    }
    memset(&next, 0, sizeof(next));
    next.proto_id = PROTO_SMTP_EXAMPLE;
    next.offset = seg.base - (unsigned)get_packet_offset_at_index(ipacket, previous_index);
    next.status = Classified;
    if (!set_classified_proto(ipacket, previous_index + 1, next)) {
        return MMT_CLASSIFY_SKIP;
    }
    if (ipacket->session != NULL) {
        set_session_timeout_delay(ipacket->session, SM_SESSION_TIMEOUT);
        s = calloc(1, sizeof(*s));
        if (s != NULL) {
            set_proto_session_data(ipacket->session, s, previous_index + 1);
            sm_session_packet(ipacket, previous_index, s);
        }
    }
    return MMT_CLASSIFY_MATCHED;
}

/* --- the session data hooks --- */

void smtp_example_hook_session_data_init(ipacket_t *ipacket, unsigned index)
{
    struct sm_session *s;

    if (ipacket->session == NULL || get_proto_session_data_from_packet(ipacket, index) != NULL) {
        return;
    }
    set_session_timeout_delay(ipacket->session, SM_SESSION_TIMEOUT);
    s = calloc(1, sizeof(*s));
    if (s != NULL) {
        set_proto_session_data(ipacket->session, s, index);
    }
}

void smtp_example_hook_session_data_cleanup(mmt_session_t *session, unsigned index)
{
    free(get_proto_session_data(session, index));
    set_proto_session_data(session, NULL, index);
}

int smtp_example_hook_session_data_analysis(ipacket_t *ipacket, unsigned index)
{
    struct sm_session *s = get_proto_session_data_from_packet(ipacket, index);

    if (s != NULL && index > 0 && ipacket->proto_hierarchy->proto_path[index - 1] == PROTO_TCP) {
        sm_session_packet(ipacket, index - 1, s);
    }
    return 0;
}

/* --- the extraction hooks --- */

static const struct sm_view sm_none;

static _Thread_local struct {
    bool valid;
    const ipacket_t *packet;
    const uint8_t *data;
    uint64_t packet_id;
    unsigned index, caplen;
    struct sm_view view;
} sm_alone;

static const struct sm_view *sm_view_of(const ipacket_t *packet, mmt_proto_index_t proto_index)
{
    const struct sm_session *s = get_proto_session_data_from_packet(packet, proto_index);
    unsigned caplen = packet->p_hdr->caplen, n;
    struct sm_direction *fresh;
    const uint8_t *p;
    bool client;
    int offset;

    if (s != NULL) {
        return s->stamped && s->packet_id == packet->packet_id ? &s->view : &sm_none;
    }
    if (sm_alone.valid && sm_alone.packet == packet && sm_alone.data == packet->data
        && sm_alone.packet_id == packet->packet_id && sm_alone.index == proto_index && sm_alone.caplen == caplen) {
        return &sm_alone.view;
    }
    offset = get_packet_offset_at_index(packet, proto_index);
    if (offset < 0 || (unsigned)offset >= caplen) {
        return &sm_none;
    }
    fresh = calloc(1, sizeof(*fresh));
    if (fresh == NULL) {
        return &sm_none;
    }
    memset(&sm_alone, 0, sizeof(sm_alone));
    p = packet->data + offset;
    n = caplen - (unsigned)offset;
    client = !sm_is_reply(p, n);
    sm_alone.view.scanned = true;
    sm_alone.view.dir_known = true;
    sm_alone.view.is_client = client;
    sm_bytes(NULL, fresh, client, p, n, &sm_alone.view);
    if (client && fresh->in_data) {
        /* the end of the bytes ends the headers being read */
        if (fresh->line_len > 0) {
            sm_content_line(fresh, fresh->line, fresh->line_len, &sm_alone.view);
        }
        if (fresh->in_headers) {
            sm_part_done(fresh, &sm_alone.view);
        }
    }
    free(fresh);
    sm_alone.packet = packet;
    sm_alone.data = packet->data;
    sm_alone.packet_id = packet->packet_id;
    sm_alone.index = proto_index;
    sm_alone.caplen = caplen;
    sm_alone.valid = true;
    return &sm_alone.view;
}

static int sm_string_out(attribute_t *extracted_data, bool present, const char *text)
{
    mmt_binary_data_t *out = extracted_data->data;
    size_t n;

    if (!present) {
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

static int sm_u16_out(attribute_t *extracted_data, bool present, uint16_t value)
{
    if (!present) {
        return 0;
    }
    *(uint16_t *)extracted_data->data = value;
    return 1;
}

static int sm_u8_out(attribute_t *extracted_data, bool present, uint8_t value)
{
    if (!present) {
        return 0;
    }
    *(uint8_t *)extracted_data->data = value;
    return 1;
}

#define SM_VIEW const struct sm_view *v = sm_view_of(packet, proto_index)

int smtp_example_hook_extract_is_client(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                        attribute_t *extracted_data)
{
    SM_VIEW;
    return sm_u8_out(extracted_data, v->dir_known, v->is_client ? 1 : 0);
}

int smtp_example_hook_extract_command(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                      attribute_t *extracted_data)
{
    SM_VIEW;
    return sm_string_out(extracted_data, v->has_command, v->command);
}

int smtp_example_hook_extract_argument(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                       attribute_t *extracted_data)
{
    SM_VIEW;
    mmt_binary_var_data_t *out = extracted_data->data;
    size_t n;

    if (!v->has_command || v->argument_len == 0) {
        return 0;
    }
    n = v->argument_len < sizeof(out->data) ? v->argument_len : sizeof(out->data);
    memcpy(out->data, v->argument, n);
    out->len = (uint32_t)n;
    return 1;
}

int smtp_example_hook_extract_mail_from(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                        attribute_t *extracted_data)
{
    SM_VIEW;
    return sm_string_out(extracted_data, v->has_from, v->mail_from);
}

int smtp_example_hook_extract_rcpt_to(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                      attribute_t *extracted_data)
{
    SM_VIEW;
    return sm_string_out(extracted_data, v->has_rcpt, v->rcpt_to);
}

int smtp_example_hook_extract_command_count(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                            attribute_t *extracted_data)
{
    SM_VIEW;
    return sm_u16_out(extracted_data, v->has_command, v->command_count);
}

int smtp_example_hook_extract_rcpt_count(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                         attribute_t *extracted_data)
{
    SM_VIEW;
    return sm_u16_out(extracted_data, v->has_command, v->rcpt_count);
}

int smtp_example_hook_extract_reply_code(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                         attribute_t *extracted_data)
{
    SM_VIEW;
    return sm_u16_out(extracted_data, v->has_reply, v->reply_code);
}

int smtp_example_hook_extract_enhanced_status(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                              attribute_t *extracted_data)
{
    SM_VIEW;
    return sm_string_out(extracted_data, v->has_enhanced, v->enhanced);
}

int smtp_example_hook_extract_reply_text(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                         attribute_t *extracted_data)
{
    SM_VIEW;
    return sm_string_out(extracted_data, v->has_reply, v->reply_text);
}

int smtp_example_hook_extract_reply_to(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                       attribute_t *extracted_data)
{
    SM_VIEW;
    return sm_string_out(extracted_data, v->has_reply_to, v->reply_to);
}

int smtp_example_hook_extract_reply_count(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                          attribute_t *extracted_data)
{
    SM_VIEW;
    return sm_u16_out(extracted_data, v->reply_count > 0, v->reply_count);
}

int smtp_example_hook_extract_in_data(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                      attribute_t *extracted_data)
{
    SM_VIEW;
    return sm_u8_out(extracted_data, v->scanned && v->dir_known && v->is_client && !v->tls, v->in_data ? 1 : 0);
}

int smtp_example_hook_extract_content_type(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                           attribute_t *extracted_data)
{
    SM_VIEW;
    return sm_string_out(extracted_data, v->has_type, v->content_type);
}

int smtp_example_hook_extract_filename(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                       attribute_t *extracted_data)
{
    SM_VIEW;
    return sm_string_out(extracted_data, v->has_filename, v->filename);
}

int smtp_example_hook_extract_attachment_count(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                               attribute_t *extracted_data)
{
    SM_VIEW;
    return sm_u16_out(extracted_data, v->in_data, v->attachments);
}

int smtp_example_hook_extract_tls(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                  attribute_t *extracted_data)
{
    SM_VIEW;
    return sm_u8_out(extracted_data, v->scanned, v->tls ? 1 : 0);
}

/* Attaches the protocol to TCP, ports 25, 587 and 2525 (classify_after_tcp); returns 1, or 0 to fail the load. */
int smtp_example_hook_register_parents(protocol_t *protocol_struct)
{
    (void)protocol_struct;
    /* Weight 4: before mmt-dpi's own SMTP, which would take the session. */
    return register_classification_function_with_parent_protocol(PROTO_TCP, classify_after_tcp, 4) ? 1 : 0;
}
