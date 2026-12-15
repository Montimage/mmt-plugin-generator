/*
 * src/dcerpc_example_impl.c: the hooks of the dcerpc_example plugin (issue #180).
 *
 * DCE/RPC connection-oriented PDUs (C706 chapter 12, MS-RPCE section 2.2.2):
 * a 16-byte common header (rpc_vers 5, rpc_vers_minor, PTYPE, pfc_flags,
 * the data representation, frag_length, auth_length, call_id), then
 *
 *   bind (11), alter_context (14): max_xmit_frag, max_recv_frag,
 *       assoc_group_id, then the presentation context list: n_context_elem,
 *       and per element p_cont_id, n_transfer_syn, the abstract syntax (an
 *       interface UUID and its version), the transfer syntaxes;
 *   request (0): alloc_hint, p_cont_id, opnum, [object UUID];
 *   response (2), fault (3): alloc_hint, p_cont_id, ...
 *
 * and, when auth_length is not 0, a verifier whose 8-byte sec_trailer
 * (auth_type, auth_level, ...) starts auth_length + 8 bytes before the end
 * of the fragment. A sealed PDU (auth_level 6) hides its stub, not its
 * header: the context and the opnum stay readable.
 *
 * Transports. On port 445, SMB2 (MS-SMB2) in NetBIOS session messages (a
 * zero byte and a 3-byte length, RFC 1002 section 4.3.1 framing): a named
 * pipe is opened by CREATE (its name, then the FileId of the response,
 * matched by MessageId), and its PDUs ride in WRITE requests, READ
 * responses (the FileId of their request, by MessageId) and IOCTL
 * FSCTL_PIPE_TRANSCEIVE requests and responses. Elsewhere, PDUs directly
 * over TCP (ncacn_ip_tcp). Each pipe (FileId), and each TCP connection, is a
 * channel: the bind and alter_context PDUs record which interface each
 * presentation context names in it, and the requests which call_id carries
 * which opnum, so a request reports its interface and a response its opnum.
 * A session keeps 16 channels (the oldest replaced), 8 contexts and 16
 * calls each.
 *
 * Each direction is a stream of units (an SMB2 session message, or a PDU),
 * the first 1024 bytes of each kept: a unit is read once those bytes (or
 * all of it) have arrived; the next TCP sequence number drops
 * retransmissions, and after a gap the stream waits for a unit start. A
 * segment reports the first PDU read in it; pdu_count counts them. An
 * encrypted SMB2 message (transform header) reports smb2_encrypted.
 *
 * Without a session (mmt-plugin test's packets behind Ethernet), the
 * layer's bytes are read alone, as one channel: SMB2 when they start with
 * a session message holding an SMB2 header, else PDUs.
 *
 * Classification (dcerpc_example_hook_register_parents, weight 4, before
 * mmt-dpi's own DCE/RPC and SMB): a segment with a payload to or from port
 * 445 (SMB2), or to or from port 135, or whose payload starts with a bind
 * or alter_context PDU (any port: the endpoints the endpoint mapper hands
 * out), claims its session. So, with this plugin loaded, mmt-dpi's "smb"
 * no longer sees a port-445 session.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "data_defs.h"
#include "mmt_core.h" /* set_session_timeout_delay */
#include "plugin_defs.h"
#include "tcpip/mmt_tcpip.h"

#include "dcerpc_example_mmt_plugin.h"

#define DC_HEAD 1024
#define DC_CHANNELS 16
#define DC_CONTEXTS 8
#define DC_CALLS 16
#define DC_PENDING 16
#define DC_NAME 31
#define DC_SESSION_TIMEOUT 600
#define DC_FSCTL_PIPE_TRANSCEIVE 0x0011C017u

/* --- interfaces --- */

static const struct {
    const char *uuid, *name;
} dc_known[] = {
    {"338cd001-2244-31f1-aaaa-900038001003", "winreg"},   {"e3514235-4b06-11d1-ab04-00c04fc2dcd2", "drsuapi"},
    {"12345778-1234-abcd-ef00-0123456789ab", "lsarpc"},   {"12345778-1234-abcd-ef00-0123456789ac", "samr"},
    {"367abb81-9844-35f1-ad32-98f038001003", "svcctl"},   {"e1af8308-5d1f-11c9-91a4-08002b14a0fa", "epmapper"},
    {"12345678-1234-abcd-ef00-01234567cffb", "netlogon"}, {"4b324fc8-1670-01d3-1278-5a47bf6ee188", "srvsvc"},
    {"6bffd098-a112-3610-9833-46c3f87e345a", "wkssvc"},   {"86d35949-83c9-4044-b424-db363231fd0c", "tsch"},
    {"1ff70682-0a51-30e8-076d-740be8cee98b", "atsvc"},    {"12345678-1234-abcd-ef00-0123456789ab", "spoolss"},
    {"82273fdc-e32a-18c3-3f78-827929dc23ea", "eventlog"}, {"c681d488-d850-11d0-8c52-00c04fd90f7e", "efsrpc"},
    {"df1941c5-fe89-4e79-bf10-463657acf44d", "efsrpc"},   {"3919286a-b10c-11d0-9ba8-00c04fd92ef5", "dssetup"},
    {"4fc742e0-4a10-11cf-8273-00aa004ae673", "netdfs"},   {"99fcfec4-5260-101b-bbcb-00aa0021347a", "oxid"},
    {"000001a0-0000-0000-c000-000000000046", "isystemactivator"},
};

/* --- the state --- */

struct dc_context {
    bool used;
    uint16_t id;
    char uuid[37], version[12];
};

struct dc_call {
    bool used;
    uint32_t id;
    uint16_t opnum;
};

struct dc_channel {
    bool used;
    uint8_t fid[16];     /* all zero: the TCP connection */
    uint64_t last;       /* for replacement */
    char pipe[DC_NAME + 1];
    struct dc_context ctx[DC_CONTEXTS];
    unsigned next_ctx;
    struct dc_call call[DC_CALLS];
    unsigned next_call;
};

struct dc_view {
    bool scanned, smb2, encrypted, has_pdu, has_pipe, has_ctx, has_opnum, has_iface, has_name, has_auth;
    uint8_t ptype, flags, auth_type, auth_level;
    uint32_t call_id;
    uint16_t frag_length, context_id, opnum, pdus;
    char pipe[DC_NAME + 1], uuid[37], version[12], name[24];
};

struct dc_direction {
    bool seq_known, lost;
    uint32_t next_seq;
    uint8_t head[DC_HEAD];
    unsigned head_len;
    uint64_t unit_len, unit_got;
    bool parsed;
};

struct dc_pending {
    bool used;
    uint64_t message_id;
    bool create;         /* a CREATE (name), else a READ (FileId) */
    char name[DC_NAME + 1];
    uint8_t fid[16];
};

struct dc_session {
    bool stamped, smb2;
    uint64_t packet_id, tick;
    struct dc_view view;
    struct dc_direction dir[2];
    struct dc_channel channel[DC_CHANNELS];
    struct dc_pending pending[DC_PENDING];
    unsigned next_pending;
};

static uint16_t dc_le16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t dc_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t dc_le64(const uint8_t *p)
{
    return (uint64_t)dc_le32(p) | ((uint64_t)dc_le32(p + 4) << 32);
}

static uint16_t dc_be16(const uint8_t *p)
{
    return (uint16_t)((p[0] << 8) | p[1]);
}

static uint32_t dc_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

/* A 16-bit integer in the PDU's byte order (drep[0] 0x10: little-endian). */
static uint16_t dc_u16(const uint8_t *pdu, const uint8_t *p)
{
    return (pdu[4] & 0x10) ? dc_le16(p) : dc_be16(p);
}

static uint32_t dc_u32(const uint8_t *pdu, const uint8_t *p)
{
    return (pdu[4] & 0x10) ? dc_le32(p) : dc_be32(p);
}

/* A UUID as text (RFC 4122 section 3), its first three fields in the PDU's byte order. */
static void dc_uuid(const uint8_t *pdu, const uint8_t *u, char out[37])
{
    snprintf(out, 37, "%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x", (unsigned)dc_u32(pdu, u),
             (unsigned)dc_u16(pdu, u + 4), (unsigned)dc_u16(pdu, u + 6), u[8], u[9], u[10], u[11], u[12], u[13],
             u[14], u[15]);
}

static const char *dc_name_of(const char *uuid)
{
    size_t i;

    for (i = 0; i < sizeof(dc_known) / sizeof(dc_known[0]); i++) {
        if (strcmp(dc_known[i].uuid, uuid) == 0) {
            return dc_known[i].name;
        }
    }
    return NULL;
}

/* --- channels --- */

static struct dc_channel *dc_channel(struct dc_session *s, struct dc_channel *alone, const uint8_t fid[16])
{
    unsigned i, oldest = 0;
    struct dc_channel *c;

    if (s == NULL) {
        return alone;
    }
    for (i = 0; i < DC_CHANNELS; i++) {
        c = &s->channel[i];
        if (c->used && memcmp(c->fid, fid, 16) == 0) {
            c->last = ++s->tick;
            return c;
        }
        if (!c->used || c->last < s->channel[oldest].last) {
            oldest = i;
        }
        if (!c->used) {
            break;
        }
    }
    c = &s->channel[i < DC_CHANNELS ? i : oldest];
    memset(c, 0, sizeof(*c));
    c->used = true;
    memcpy(c->fid, fid, 16);
    c->last = ++s->tick;
    return c;
}

static void dc_bind_ctx(struct dc_channel *c, uint16_t id, const char *uuid, const char *version)
{
    unsigned i;
    struct dc_context *x = NULL;

    for (i = 0; i < DC_CONTEXTS; i++) {
        if (c->ctx[i].used && c->ctx[i].id == id) {
            x = &c->ctx[i];
            break;
        }
    }
    if (x == NULL) {
        x = &c->ctx[c->next_ctx];
        c->next_ctx = (c->next_ctx + 1) % DC_CONTEXTS;
    }
    x->used = true;
    x->id = id;
    strcpy(x->uuid, uuid);
    strcpy(x->version, version);
}

static const struct dc_context *dc_find_ctx(const struct dc_channel *c, uint16_t id)
{
    unsigned i;

    for (i = 0; i < DC_CONTEXTS; i++) {
        if (c->ctx[i].used && c->ctx[i].id == id) {
            return &c->ctx[i];
        }
    }
    return NULL;
}

static void dc_note_call(struct dc_channel *c, uint32_t id, uint16_t opnum)
{
    c->call[c->next_call].used = true;
    c->call[c->next_call].id = id;
    c->call[c->next_call].opnum = opnum;
    c->next_call = (c->next_call + 1) % DC_CALLS;
}

static bool dc_find_call(const struct dc_channel *c, uint32_t id, uint16_t *opnum)
{
    unsigned i;

    for (i = 0; i < DC_CALLS; i++) {
        if (c->call[i].used && c->call[i].id == id) {
            *opnum = c->call[i].opnum;
            return true;
        }
    }
    return false;
}

/* --- PDUs --- */

static void dc_set_iface(struct dc_view *v, const char *uuid, const char *version)
{
    const char *name = dc_name_of(uuid);

    v->has_iface = true;
    strcpy(v->uuid, uuid);
    strcpy(v->version, version);
    if (name != NULL) {
        v->has_name = true;
        strcpy(v->name, name);
    }
}

/* One PDU at p[0..n) (n may be less than its frag_length), on channel c. */
static void dc_pdu(const uint8_t *p, unsigned n, struct dc_channel *c, struct dc_view *v)
{
    uint8_t ptype;
    uint16_t frag, auth, cid, opnum;
    uint32_t call;
    bool first = !v->has_pdu;

    if (n < 16 || p[0] != 5 || p[1] > 1) {
        return;
    }
    if (v->pdus < 0xffff) {
        v->pdus++;
    }
    ptype = p[2];
    frag = dc_u16(p, p + 8);
    auth = dc_u16(p, p + 10);
    call = dc_u32(p, p + 12);
    if (first) {
        v->has_pdu = true;
        v->ptype = ptype;
        v->flags = p[3];
        v->call_id = call;
        v->frag_length = frag;
        if (c->pipe[0] != '\0') {
            v->has_pipe = true;
            strcpy(v->pipe, c->pipe);
        }
        if (auth > 0 && frag >= auth + 8 + 16 && (unsigned)(frag - auth - 8 + 2) <= n) {
            v->has_auth = true;
            v->auth_type = p[frag - auth - 8];
            v->auth_level = p[frag - auth - 8 + 1];
        }
    }
    if ((ptype == 11 || ptype == 14) && n >= 28) {
        /* bind, alter_context: the presentation context list */
        unsigned count = p[24], k, j = 28, end = frag < n ? frag : n;
        for (k = 0; k < count && j + 24 <= end; k++) {
            unsigned nts = p[j + 2];
            char uuid[37], version[12];
            dc_uuid(p, p + j + 4, uuid);
            snprintf(version, sizeof(version), "%u.%u", (unsigned)dc_u16(p, p + j + 20), (unsigned)dc_u16(p, p + j + 22));
            dc_bind_ctx(c, dc_u16(p, p + j), uuid, version);
            if (first && k == 0) {
                v->has_ctx = true;
                v->context_id = dc_u16(p, p + j);
                dc_set_iface(v, uuid, version);
            }
            j += 24 + 20 * nts;
        }
    } else if ((ptype == 0 || ptype == 2 || ptype == 3) && n >= 24) {
        const struct dc_context *x;
        cid = dc_u16(p, p + 20);
        x = dc_find_ctx(c, cid);
        if (ptype == 0) {
            opnum = dc_u16(p, p + 22);
            if (p[3] & 0x01) {
                dc_note_call(c, call, opnum);
            }
        }
        if (first) {
            v->has_ctx = true;
            v->context_id = cid;
            if (ptype == 0) {
                v->has_opnum = true;
                v->opnum = opnum;
            } else if (dc_find_call(c, call, &opnum)) {
                v->has_opnum = true;
                v->opnum = opnum;
            }
            if (x != NULL) {
                dc_set_iface(v, x->uuid, x->version);
            }
        }
    }
}

/* --- SMB2 --- */

static void dc_remember(struct dc_session *s, uint64_t mid, bool create, const char *name, const uint8_t *fid)
{
    struct dc_pending *x;

    if (s == NULL) {
        return;
    }
    x = &s->pending[s->next_pending];
    s->next_pending = (s->next_pending + 1) % DC_PENDING;
    memset(x, 0, sizeof(*x));
    x->used = true;
    x->message_id = mid;
    x->create = create;
    if (name != NULL) {
        strcpy(x->name, name);
    }
    if (fid != NULL) {
        memcpy(x->fid, fid, 16);
    }
}

static struct dc_pending *dc_recall(struct dc_session *s, uint64_t mid, bool create)
{
    unsigned i;

    if (s == NULL) {
        return NULL;
    }
    for (i = 0; i < DC_PENDING; i++) {
        if (s->pending[i].used && s->pending[i].message_id == mid && s->pending[i].create == create) {
            s->pending[i].used = false;
            return &s->pending[i];
        }
    }
    return NULL;
}

/* An SMB2 message at p[0..n) (after its session message header). */
static void dc_smb2(struct dc_session *s, struct dc_channel *alone, const uint8_t *p, unsigned n, struct dc_view *v)
{
    unsigned h = 0, guard;

    if (n >= 4 && p[0] == 0xfd && p[1] == 'S' && p[2] == 'M' && p[3] == 'B') {
        v->encrypted = true;
        return;
    }
    for (guard = 0; guard < 16 && h + 64 <= n; guard++) {
        const uint8_t *m = p + h;
        uint16_t cmd;
        uint32_t flags, status, next;
        uint64_t mid;
        bool server;
        unsigned avail = n - h;

        if (m[0] != 0xfe || m[1] != 'S' || m[2] != 'M' || m[3] != 'B' || dc_le16(m + 4) != 64) {
            return;
        }
        cmd = dc_le16(m + 12);
        flags = dc_le32(m + 16);
        status = dc_le32(m + 8);
        next = dc_le32(m + 20);
        mid = dc_le64(m + 24);
        server = (flags & 1) != 0;
        if (cmd == 5 && !server && avail >= 64 + 48) {
            /* CREATE request: the name (UTF-16LE) */
            unsigned off = dc_le16(m + 64 + 44), len = dc_le16(m + 64 + 46), i, k = 0;
            char name[DC_NAME + 1];
            for (i = 0; i + 1 < len && off + i + 1 < avail && k < DC_NAME; i += 2) {
                uint8_t ch = m[off + i];
                name[k++] = (char)(ch >= 'A' && ch <= 'Z' ? ch + 32 : ch);
            }
            name[k] = '\0';
            dc_remember(s, mid, true, name, NULL);
        } else if (cmd == 5 && server && status == 0 && avail >= 64 + 80) {
            struct dc_pending *x = dc_recall(s, mid, true);
            if (x != NULL) {
                struct dc_channel *c = dc_channel(s, alone, m + 64 + 64);
                strcpy(c->pipe, x->name);
            }
        } else if (cmd == 9 && !server && avail >= 64 + 32) {
            /* WRITE request */
            unsigned off = dc_le16(m + 64 + 2);
            uint32_t len = dc_le32(m + 64 + 4);
            if (off >= 64 && off < avail) {
                unsigned k = avail - off < len ? avail - off : (unsigned)len;
                dc_pdu(m + off, k, dc_channel(s, alone, m + 64 + 16), v);
            }
        } else if (cmd == 8 && !server && avail >= 64 + 32) {
            dc_remember(s, mid, false, NULL, m + 64 + 16); /* READ request: its FileId */
        } else if (cmd == 8 && server && (status == 0 || status == 0x80000005u) && avail >= 64 + 16) {
            /* READ response */
            struct dc_pending *x = dc_recall(s, mid, false);
            unsigned off = m[64 + 2];
            uint32_t len = dc_le32(m + 64 + 4);
            static const uint8_t zero[16];
            if (off >= 64 && off < avail) {
                unsigned k = avail - off < len ? avail - off : (unsigned)len;
                dc_pdu(m + off, k, dc_channel(s, alone, x != NULL ? x->fid : zero), v);
            }
        } else if (cmd == 11 && avail >= 64 + 40 && dc_le32(m + 64 + 4) == DC_FSCTL_PIPE_TRANSCEIVE
                   && (!server || status == 0 || status == 0x80000005u)) {
            /* IOCTL: the input of a request, the output of a response */
            uint32_t off = dc_le32(m + 64 + (server ? 32 : 24)), len = dc_le32(m + 64 + (server ? 36 : 28));
            if (off >= 64 && off < avail) {
                unsigned k = avail - off < len ? (unsigned)(avail - off) : (unsigned)len;
                dc_pdu(m + off, k, dc_channel(s, alone, m + 64 + 8), v);
            }
        }
        if (next == 0 || next < 64 || h + next >= n) {
            return;
        }
        h += next;
    }
}

/* --- the streams --- */

/* A unit's head is complete: read it. */
static void dc_unit(struct dc_session *s, struct dc_channel *alone, bool smb2, const uint8_t *p, unsigned n,
                    struct dc_view *v)
{
    static const uint8_t zero[16];

    if (smb2) {
        if (n > 4) {
            dc_smb2(s, alone, p + 4, n - 4, v);
        }
    } else {
        dc_pdu(p, n, dc_channel(s, alone, zero), v);
    }
}

static void dc_bytes(struct dc_session *s, struct dc_channel *alone, struct dc_direction *d, bool smb2,
                     const uint8_t *p, unsigned n, struct dc_view *v)
{
    unsigned i = 0, need = smb2 ? 4 : 10, k;

    while (i < n) {
        if (d->unit_len == 0) {
            if (d->head_len == 0) {
                bool start = smb2 ? p[i] == 0x00 : (p[i] == 5 && (i + 1 >= n || p[i + 1] <= 1));
                if (!start) {
                    d->lost = true; /* not a unit start: wait for one */
                    i++;
                    continue;
                }
            }
            d->head[d->head_len++] = p[i++];
            if (d->head_len < need) {
                continue;
            }
            if (smb2) {
                d->unit_len = 4 + (((uint64_t)d->head[1] << 16) | ((uint64_t)d->head[2] << 8) | d->head[3]);
            } else {
                d->unit_len = dc_u16(d->head, d->head + 8);
                if (d->unit_len < 16) {
                    d->head_len = 0;
                    d->lost = true;
                    continue;
                }
            }
            d->unit_got = d->head_len;
            d->parsed = false;
            d->lost = false;
        } else {
            k = n - i;
            if (k > d->unit_len - d->unit_got) {
                k = (unsigned)(d->unit_len - d->unit_got);
            }
            if (d->head_len < DC_HEAD) {
                unsigned room = DC_HEAD - d->head_len, c = k < room ? k : room;
                memcpy(d->head + d->head_len, p + i, c);
                d->head_len += c;
            }
            d->unit_got += k;
            i += k;
        }
        if (!d->parsed && (d->head_len == DC_HEAD || d->unit_got == d->unit_len)) {
            d->parsed = true;
            dc_unit(s, alone, smb2, d->head, d->head_len, v);
        }
        if (d->unit_got == d->unit_len) {
            d->unit_len = d->unit_got = 0;
            d->head_len = 0;
        }
    }
}

/* --- TCP segments --- */

struct dc_segment {
    unsigned base;
    const uint8_t *p;
    unsigned n, total;
    uint32_t seq;
    uint16_t sport, dport;
};

static bool dc_segment_at(const ipacket_t *ipacket, unsigned tcp_index, struct dc_segment *seg)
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
            unsigned length = dc_be16(ipacket->data + ip + 2);
            if (length > 0) {
                end = ip + length;
            }
        } else if (ip_proto == PROTO_IPV6 && ip < caplen && caplen - ip >= 6) {
            end = ip + 40 + dc_be16(ipacket->data + ip + 4);
        }
    }
    seg->base = tcp + header;
    seg->p = ipacket->data + seg->base;
    seg->total = end > seg->base ? end - seg->base : 0;
    seg->n = seg->total < caplen - seg->base ? seg->total : caplen - seg->base;
    seg->seq = dc_be32(ipacket->data + tcp + 4);
    seg->sport = dc_be16(ipacket->data + tcp);
    seg->dport = dc_be16(ipacket->data + tcp + 2);
    return true;
}

static void dc_session_packet(const ipacket_t *ipacket, unsigned tcp_index, struct dc_session *s)
{
    struct dc_segment seg;
    struct dc_view *v = &s->view;
    struct dc_direction *d;
    unsigned skip = 0;
    int32_t diff;

    if (s->stamped && s->packet_id == ipacket->packet_id) {
        return;
    }
    s->stamped = true;
    s->packet_id = ipacket->packet_id;
    memset(v, 0, sizeof(*v));
    if (!dc_segment_at(ipacket, tcp_index, &seg) || seg.total == 0) {
        return;
    }
    /* [1]: towards the lower port (the server's, 135, 445 or the endpoint's) */
    d = &s->dir[seg.dport < seg.sport ? 1 : 0];
    if (d->seq_known) {
        diff = (int32_t)(seg.seq - d->next_seq);
        if (diff < 0) {
            uint32_t old = (uint32_t)0 - (uint32_t)diff;
            if (old >= seg.total) {
                return; /* a retransmission */
            }
            skip = old;
        } else if (diff > 0) {
            d->unit_len = d->unit_got = 0; /* lost bytes: wait for a unit start */
            d->head_len = 0;
            d->lost = true;
        }
    }
    d->seq_known = true;
    d->next_seq = seg.seq + seg.total;
    v->scanned = true;
    v->smb2 = s->smb2;
    if (skip < seg.n) {
        dc_bytes(s, NULL, d, s->smb2, seg.p + skip, seg.n - skip, v);
    }
}

/* --- the classification --- */

static bool dc_owned(const ipacket_t *ipacket, unsigned previous_index)
{
    return ipacket->session != NULL && (unsigned)ipacket->proto_hierarchy->len > previous_index + 1
           && ipacket->proto_hierarchy->proto_path[previous_index + 1] == PROTO_DCERPC_EXAMPLE;
}

/* A bind or alter_context PDU header (C706 section 12.6.3.1). */
static bool dc_is_bind(const uint8_t *p, unsigned n)
{
    return n >= 28 && p[0] == 5 && p[1] <= 1 && (p[2] == 11 || p[2] == 14) && (p[4] & 0xe0) == 0
           && dc_u16(p, p + 8) >= 28;
}

static mmt_classify_verdict_t classify_after_tcp(ipacket_t *ipacket, unsigned previous_index)
{
    struct dc_segment seg;
    struct dc_session *s;
    classified_proto_t next;
    bool smb2;

    if (dc_owned(ipacket, previous_index)) {
        s = get_proto_session_data_from_packet(ipacket, previous_index + 1);
        if (s != NULL) {
            dc_session_packet(ipacket, previous_index, s);
        }
        return MMT_CLASSIFY_MATCHED;
    }
    if (!dc_segment_at(ipacket, previous_index, &seg) || seg.total == 0) {
        return MMT_CLASSIFY_SKIP;
    }
    smb2 = seg.sport == 445 || seg.dport == 445;
    if (!smb2 && seg.sport != 135 && seg.dport != 135 && !dc_is_bind(seg.p, seg.n)) {
        return MMT_CLASSIFY_SKIP;
    }
    if (ipacket->session != NULL && get_proto_session_data_from_packet(ipacket, previous_index + 1) != NULL) {
        return MMT_CLASSIFY_SKIP;
    }
    memset(&next, 0, sizeof(next));
    next.proto_id = PROTO_DCERPC_EXAMPLE;
    next.offset = seg.base - (unsigned)get_packet_offset_at_index(ipacket, previous_index);
    next.status = Classified;
    if (!set_classified_proto(ipacket, previous_index + 1, next)) {
        return MMT_CLASSIFY_SKIP;
    }
    if (ipacket->session != NULL) {
        set_session_timeout_delay(ipacket->session, DC_SESSION_TIMEOUT);
        s = calloc(1, sizeof(*s));
        if (s != NULL) {
            s->smb2 = smb2;
            set_proto_session_data(ipacket->session, s, previous_index + 1);
            dc_session_packet(ipacket, previous_index, s);
        }
    }
    return MMT_CLASSIFY_MATCHED;
}

/* --- the session data hooks --- */

void dcerpc_example_hook_session_data_init(ipacket_t *ipacket, unsigned index)
{
    struct dc_session *s;
    struct dc_segment seg;

    if (ipacket->session == NULL || get_proto_session_data_from_packet(ipacket, index) != NULL) {
        return;
    }
    set_session_timeout_delay(ipacket->session, DC_SESSION_TIMEOUT);
    s = calloc(1, sizeof(*s));
    if (s != NULL) {
        if (index > 0 && dc_segment_at(ipacket, index - 1, &seg)) {
            s->smb2 = seg.sport == 445 || seg.dport == 445;
        }
        set_proto_session_data(ipacket->session, s, index);
    }
}

void dcerpc_example_hook_session_data_cleanup(mmt_session_t *session, unsigned index)
{
    free(get_proto_session_data(session, index));
    set_proto_session_data(session, NULL, index);
}

int dcerpc_example_hook_session_data_analysis(ipacket_t *ipacket, unsigned index)
{
    struct dc_session *s = get_proto_session_data_from_packet(ipacket, index);

    if (s != NULL && index > 0 && ipacket->proto_hierarchy->proto_path[index - 1] == PROTO_TCP) {
        dc_session_packet(ipacket, index - 1, s);
    }
    return 0;
}

/* --- the extraction hooks --- */

static const struct dc_view dc_none;

static _Thread_local struct {
    bool valid;
    const ipacket_t *packet;
    const uint8_t *data;
    uint64_t packet_id;
    unsigned index, caplen;
    struct dc_view view;
} dc_alone;

static const struct dc_view *dc_view_of(const ipacket_t *packet, mmt_proto_index_t proto_index)
{
    const struct dc_session *s = get_proto_session_data_from_packet(packet, proto_index);
    unsigned caplen = packet->p_hdr->caplen, n;
    struct dc_direction *fresh;
    struct dc_channel *alone;
    const uint8_t *p;
    int offset;
    bool smb2;

    if (s != NULL) {
        return s->stamped && s->packet_id == packet->packet_id ? &s->view : &dc_none;
    }
    if (dc_alone.valid && dc_alone.packet == packet && dc_alone.data == packet->data
        && dc_alone.packet_id == packet->packet_id && dc_alone.index == proto_index && dc_alone.caplen == caplen) {
        return &dc_alone.view;
    }
    offset = get_packet_offset_at_index(packet, proto_index);
    if (offset < 0 || (unsigned)offset >= caplen) {
        return &dc_none;
    }
    fresh = calloc(1, sizeof(*fresh));
    alone = calloc(1, sizeof(*alone));
    if (fresh == NULL || alone == NULL) {
        free(fresh);
        free(alone);
        return &dc_none;
    }
    memset(&dc_alone, 0, sizeof(dc_alone));
    p = packet->data + offset;
    n = caplen - (unsigned)offset;
    smb2 = n >= 8 && p[0] == 0 && ((p[4] == 0xfe || p[4] == 0xfd) && p[5] == 'S' && p[6] == 'M' && p[7] == 'B');
    dc_alone.view.scanned = true;
    dc_alone.view.smb2 = smb2;
    dc_bytes(NULL, alone, fresh, smb2, p, n, &dc_alone.view);
    if (!fresh->parsed && fresh->unit_len != 0) {
        dc_unit(NULL, alone, smb2, fresh->head, fresh->head_len, &dc_alone.view); /* a unit cut at the end */
    }
    free(fresh);
    free(alone);
    dc_alone.packet = packet;
    dc_alone.data = packet->data;
    dc_alone.packet_id = packet->packet_id;
    dc_alone.index = proto_index;
    dc_alone.caplen = caplen;
    dc_alone.valid = true;
    return &dc_alone.view;
}

static int dc_string_out(attribute_t *extracted_data, bool present, const char *text)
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

#define DC_VIEW const struct dc_view *v = dc_view_of(packet, proto_index)
#define DC_U8(name, present, value)                                                                                   \
    int dcerpc_example_hook_extract_##name(const ipacket_t *packet, mmt_proto_index_t proto_index,                     \
                                           attribute_t *extracted_data)                                                \
    {                                                                                                                  \
        DC_VIEW;                                                                                                       \
        if (!(present)) {                                                                                              \
            return 0;                                                                                                  \
        }                                                                                                              \
        *(uint8_t *)extracted_data->data = (uint8_t)(value);                                                           \
        return 1;                                                                                                      \
    }
#define DC_U16(name, present, value)                                                                                  \
    int dcerpc_example_hook_extract_##name(const ipacket_t *packet, mmt_proto_index_t proto_index,                     \
                                           attribute_t *extracted_data)                                                \
    {                                                                                                                  \
        DC_VIEW;                                                                                                       \
        if (!(present)) {                                                                                              \
            return 0;                                                                                                  \
        }                                                                                                              \
        *(uint16_t *)extracted_data->data = (uint16_t)(value);                                                         \
        return 1;                                                                                                      \
    }
#define DC_STR(name, present, text)                                                                                   \
    int dcerpc_example_hook_extract_##name(const ipacket_t *packet, mmt_proto_index_t proto_index,                     \
                                           attribute_t *extracted_data)                                                \
    {                                                                                                                  \
        DC_VIEW;                                                                                                       \
        return dc_string_out(extracted_data, present, text);                                                           \
    }

DC_STR(transport, v->scanned && !v->encrypted, v->smb2 ? "smb2" : "tcp")
DC_STR(pipe, v->has_pipe, v->pipe)
DC_U8(ptype, v->has_pdu, v->ptype)
DC_U8(flags, v->has_pdu, v->flags)
DC_U8(first_frag, v->has_pdu, (v->flags & 0x01) ? 1 : 0)
DC_U16(frag_length, v->has_pdu, v->frag_length)
DC_U16(context_id, v->has_ctx, v->context_id)
DC_U16(opnum, v->has_opnum, v->opnum)
DC_STR(interface_uuid, v->has_iface, v->uuid)
DC_STR(interface_version, v->has_iface, v->version)
DC_STR(interface_name, v->has_name, v->name)
DC_U8(auth_type, v->has_auth, v->auth_type)
DC_U8(auth_level, v->has_auth, v->auth_level)
DC_U16(pdu_count, v->scanned && !v->encrypted, v->pdus)
DC_U8(smb2_encrypted, v->scanned && v->smb2, v->encrypted ? 1 : 0)

int dcerpc_example_hook_extract_call_id(const ipacket_t *packet, mmt_proto_index_t proto_index,
                                        attribute_t *extracted_data)
{
    DC_VIEW;
    if (!v->has_pdu) {
        return 0;
    }
    *(uint32_t *)extracted_data->data = v->call_id;
    return 1;
}

/* Attaches the protocol to TCP (classify_after_tcp); returns 1, or 0 to fail the load. */
int dcerpc_example_hook_register_parents(protocol_t *protocol_struct)
{
    (void)protocol_struct;
    /* Weight 4: before mmt-dpi's own DCE/RPC and SMB. */
    return register_classification_function_with_parent_protocol(PROTO_TCP, classify_after_tcp, 4) ? 1 : 0;
}
