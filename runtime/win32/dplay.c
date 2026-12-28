/* DirectPlay 4A (IDirectPlay4A) and DirectPlayLobby 2A (IDirectPlayLobby2A) over
 * native TCP + UDP LAN discovery / Direct-IP Internet transport.
 *
 * Single-port design (default TCP/UDP port 47624, configurable via mp_port):
 *   - LAN auto-discovery: UDP broadcast on all interfaces + loopback (or 127.0.0.1:47621..47629
 *     in --lan-test N mode for multi-instance local testing).
 *   - Direct-IP Internet play: TCP/IP address entered via DPAID_INet ("host" or "host:port")
 *     probes via both UDP unicast and TCP WMSG_ENUM_REQ so forwarding a single TCP port
 *     (or using Tailscale/ZeroTier/LAN VPN) is sufficient.
 *   - Session transport: star topology over non-blocking TCP_NODELAY framed sockets with
 *     cooperative thread_wait() + instant hEvent signaling via dplay_poll(). */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "host.h"
#include "patchlist.h"
#include "rt.h"

/* ---- DirectPlay HRESULTs ---- */
#define DP_OK                     0x00000000u
#define DPERR_ALREADYINITIALIZED  0x88770005u
#define DPERR_ACCESSDENIED        0x8877000au
#define DPERR_BUFFERTOOSMALL      0x8877001eu
#define DPERR_CANTCREATEPLAYER    0x8877003cu
#define DPERR_CANTCREATESESSION   0x88770046u
#define DPERR_GENERIC             0x80004005u
#define DPERR_INVALIDFLAGS        0x88770078u
#define DPERR_INVALIDOBJECT       0x88770082u
#define DPERR_INVALIDPARAM        0x80070057u
#define DPERR_INVALIDPASSWORD     0x8877008cu
#define DPERR_INVALIDPLAYER       0x88770096u
#define DPERR_NOCONNECTION        0x887700afu
#define DPERR_NOMESSAGES          0x887700beu
#define DPERR_NOSESSIONS          0x887700dcu
#define DPERR_PLAYERLOST          0x887700fau
#define DPERR_SESSIONLOST         0x88770136u
#define DPERR_TIMEOUT             0x8877014au
#define DPERR_UNINITIALIZED       0x8877015eu
#define DPERR_UNSUPPORTED         0x80004001u
#define DPERR_NOTLOBBIED          0x8877042eu
#define E_NOINTERFACE             0x80004002u

/* ---- DirectPlay flags & constants ---- */
#define DPOPEN_JOIN                    0x00000001u
#define DPOPEN_CREATE                  0x00000002u

#define DPENUMSESSIONS_AVAILABLE       0x00000002u
#define DPENUMSESSIONS_ASYNC           0x00000010u
#define DPENUMSESSIONS_STOPASYNC       0x00000020u
#define DPESC_TIMEDOUT                 0x00000001u

#define DPSESSION_NEWPLAYERSDISABLED   0x00000002u
#define DPSESSION_MIGRATEHOST          0x00000004u
#define DPSESSION_JOINDISABLED         0x00000008u
#define DPSESSION_PASSWORDREQUIRED     0x00000040u
/* DirectPlay 7 bit the game itself tests. The constant above does not match it. */
#define DPSESSION_PASSWORDREQUIRED_DX  0x00000400u

#define DPRECEIVE_ALL                  0x00000001u
#define DPRECEIVE_TOPLAYER             0x00000002u
#define DPRECEIVE_FROMPLAYER           0x00000004u
#define DPRECEIVE_PEEK                 0x00000008u

#define DPSET_LOCAL                    0x00000002u

#define DPENUMPLAYERS_LOCAL            0x00000008u
#define DPENUMPLAYERS_REMOTE           0x00000010u

#define DPPLAYERTYPE_PLAYER            1u
#define DPID_SYSMSG                    0u
#define DPID_ALLPLAYERS                0u

#define DPSYS_CREATEPLAYERORGROUP      0x0003u
#define DPSYS_DESTROYPLAYERORGROUP     0x0005u
#define DPSYS_SESSIONLOST              0x0031u
#define DPSYS_HOST                     0x0101u
#define DPSYS_SETPLAYERORGROUPDATA     0x0102u
#define DPSYS_SETSESSIONDESC           0x0104u

#define DPCAPS_ISHOST                  0x00000002u
#define DPCAPS_GUARANTEEDOPTIMIZED     0x00000004u
#define DPCAPS_GUARANTEEDSUPPORTED     0x00000008u
#define DPCAPS_ASYNCSUPPORTED          0x00000200u

/* ---- DirectPlay GUIDs ---- */
static const uint8_t IID_IUnknown_g[16] = {
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46,
};
static const uint8_t IID_IDirectPlay2A_g[16] = {
    0x80, 0x05, 0x46, 0x9d, 0x22, 0xa8, 0xcf, 0x11,
    0x96, 0x0c, 0x00, 0x80, 0xc7, 0x53, 0x4e, 0x82,
};
static const uint8_t IID_IDirectPlay3A_g[16] = {
    0x41, 0xfe, 0x3e, 0x13, 0xdc, 0x32, 0xd0, 0x11,
    0x9c, 0xfb, 0x00, 0xa0, 0xc9, 0x0a, 0x43, 0xcb,
};
static const uint8_t IID_IDirectPlay4A_g[16] = {
    0x31, 0xc5, 0xb1, 0x0a, 0x45, 0x47, 0xd1, 0x11,
    0xa7, 0xa1, 0x00, 0x00, 0xf8, 0x03, 0xab, 0xfc,
};
static const uint8_t IID_IDirectPlayLobby2A_g[16] = {
    0x80, 0xaf, 0xb4, 0x1b, 0x03, 0xa3, 0xd0, 0x11,
    0x9c, 0x4f, 0x00, 0xa0, 0xc9, 0x05, 0x42, 0x5e,
};
static const uint8_t IID_IDirectPlayLobby3A_g[16] = {
    0x91, 0x24, 0xb7, 0x2d, 0x2c, 0x65, 0xd1, 0x11,
    0xa7, 0xa8, 0x00, 0x00, 0xf8, 0x03, 0xab, 0xfc,
};
static const uint8_t DPSPGUID_TCPIP_g[16] = {
    0xe0, 0x5e, 0xe9, 0x36, 0x77, 0x85, 0xcf, 0x11,
    0x96, 0x0c, 0x00, 0x80, 0xc7, 0x53, 0x4e, 0x82,
};
static const uint8_t DPAID_TotalSize_g[16] = {
    0x60, 0xf5, 0x18, 0x13, 0x2c, 0x91, 0xd0, 0x11,
    0x9d, 0xaa, 0x00, 0xa0, 0xc9, 0x0a, 0x43, 0xcb,
};
static const uint8_t DPAID_ServiceProvider_g[16] = {
    0xc0, 0x16, 0xd9, 0x07, 0xaf, 0xe0, 0xcf, 0x11,
    0x9c, 0x4e, 0x00, 0xa0, 0xc9, 0x05, 0x42, 0x5e,
};
static const uint8_t DPAID_INet_g[16] = {
    0xa0, 0x4d, 0xa5, 0xc4, 0xaf, 0xe0, 0xcf, 0x11,
    0x9c, 0x4e, 0x00, 0xa0, 0xc9, 0x05, 0x42, 0x5e,
};
static const uint8_t DPAID_INetPort_g[16] = {
    0x41, 0x45, 0x52, 0xe4, 0xa5, 0x8e, 0xd1, 0x11,
    0x8a, 0x96, 0x00, 0x60, 0x97, 0xb0, 0x14, 0x11,
};

/* ---- Wire protocol ---- */
#define DP_WIRE_MAGIC      0x53334450u /* "S3DP" */
#define DP_WIRE_VERSION    1u
#define DP_WIRE_MAX_LEN    (256u * 1024u)
#define DP_DEFAULT_PORT    47624u
#define DP_LAN_TEST_BASE   47620u

enum {
    WMSG_ENUM_REQ          = 1,
    WMSG_ENUM_RSP          = 2,
    WMSG_JOIN_REQ          = 3,
    WMSG_JOIN_RSP          = 4,
    WMSG_CREATE_PLAYER_REQ = 5,
    WMSG_CREATE_PLAYER_RSP = 6,
    WMSG_DESTROY_PLAYER    = 7,
    WMSG_PLAYER_ADD        = 8,
    WMSG_PLAYER_DEL        = 9,
    WMSG_PLAYER_DATA       = 10,
    WMSG_SESSION_DESC      = 11,
    WMSG_APP_MSG           = 12,
    WMSG_SESSION_CLOSED    = 13,
};

#define DP_DISC_REQ 0x4451u /* "DQ" */
#define DP_DISC_RSP 0x4452u /* "DR" */

#define DP_MAX_INST        8
#define DP_MAX_LOBBIES     8
#define DP_MAX_PEERS       32
#define DP_MAX_PLAYERS     64
#define DP_MAX_DISCOVERED  32
#define DP_NAME_MAX        128
#define DP_PASS_MAX        64
#define DP_SD_RING_SLOTS   16
#define DP_SD_SLOT_SIZE    512u

static inline uint16_t dp_htons(uint16_t v) { return (uint16_t)((v << 8) | (v >> 8)); }
static inline uint16_t dp_ntohs(uint16_t v) { return dp_htons(v); }

static inline uint16_t rd_u16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}
static inline uint32_t rd_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline void wr_u16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)(v >> 8);
}
static inline void wr_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)(v >> 24);
}

static bool guid_is_zero(const uint8_t g[16])
{
    for (int i = 0; i < 16; i++)
        if (g[i])
            return false;
    return true;
}

static void guid_generate(uint8_t out[16])
{
    static uint64_t seq = 1;
    uint64_t t = host_time_us() ^ (seq++ * 0x9e3779b97f4a7c15ULL);
    uint64_t u = (t * 0xbf58476d1ce4e5b9ULL) ^ (seq * 0x94d049bb133111ebULL);
    memcpy(out, &t, 8);
    memcpy(out + 8, &u, 8);
    out[7] = (uint8_t)((out[7] & 0x0fu) | 0x40u);
    out[8] = (uint8_t)((out[8] & 0x3fu) | 0x80u);
}

static uint16_t configured_port(void)
{
    if (opt.lan_test >= 1 && opt.lan_test <= 9)
        return (uint16_t)(DP_LAN_TEST_BASE + opt.lan_test);
    int p = settings_get(SET_MP_PORT, (int)DP_DEFAULT_PORT);
    if (p < 1024 || p > 65535)
        p = (int)DP_DEFAULT_PORT;
    return (uint16_t)p;
}

static uint16_t default_target_port(void)
{
    int p = settings_get(SET_MP_PORT, (int)DP_DEFAULT_PORT);
    if (p < 1024 || p > 65535)
        p = (int)DP_DEFAULT_PORT;
    return (uint16_t)p;
}

/* ---- Session, Player, Message, Peer structures ---- */
typedef struct {
    uint32_t flags;
    uint8_t guid_instance[16];
    uint8_t guid_app[16];
    uint32_t max_players;
    uint32_t current_players;
    uint32_t reserved1, reserved2;
    uint32_t user[4];
    char name[DP_NAME_MAX];
    char password[DP_PASS_MAX];
} DPSessInfo;

typedef struct {
    bool used;
    DPSessInfo info;
    uint32_t host_addr;  /* network byte order */
    uint16_t host_port;  /* host byte order */
    uint64_t last_seen_us;
} DPDiscovered;

typedef struct {
    bool used;
    bool local;
    uint32_t id;
    int peer_idx;        /* -1 if local or on host */
    uint32_t hEvent;     /* guest event handle for local player */
    char short_name[DP_NAME_MAX];
    char long_name[DP_NAME_MAX];
    uint8_t *remote_data;
    uint32_t remote_data_len;
    uint8_t *local_data;
    uint32_t local_data_len;
} DPPlayer;

typedef struct DPMsg {
    struct DPMsg *next;
    bool is_sys;
    uint32_t from;
    uint32_t to;
    /* App message payload */
    uint8_t *payload;
    uint32_t payload_len;
    /* System message fields */
    uint32_t sys_type;
    uint32_t sys_dpid;
    uint32_t sys_cur_players;
    char sys_short[DP_NAME_MAX];
    char sys_long[DP_NAME_MAX];
    uint8_t *sys_data;
    uint32_t sys_data_len;
    DPSessInfo sys_desc;
} DPMsg;

typedef struct {
    bool active;
    bool joined;
    bool close_after_tx;
    HostSock sock;
    uint32_t addr;
    uint16_t port;
    uint8_t *rx_buf;
    size_t rx_len, rx_cap;
    uint8_t *tx_buf;
    size_t tx_len, tx_cap;
} DPPeer;

typedef struct {
    bool used;
    uint32_t refs;
    uint32_t com_obj;
    bool conn_inited;
    /* Direct-IP target parsed from InitializeConnection */
    bool has_target;
    char target_host[256];
    uint32_t target_addr;  /* network order, 0 if unresolved yet */
    uint16_t target_port;  /* host order */
    /* Open session state */
    bool open;
    bool is_host;
    bool session_lost;
    DPSessInfo session;
    uint32_t next_dpid;
    /* Host sockets */
    HostSock listen_sock;
    HostSock disc_host_sock;
    uint16_t host_port;    /* host byte order */
    DPPeer peers[DP_MAX_PEERS];
    /* Client socket (to host) */
    DPPeer host_peer;
    bool join_pending, join_done;
    uint32_t join_status;
    uint32_t next_req_id;
    bool cp_pending, cp_done;
    uint32_t cp_req_id, cp_status, cp_assigned_id;
    uint32_t cp_hevent;
    char cp_short[DP_NAME_MAX];
    char cp_long[DP_NAME_MAX];
    uint8_t *cp_data;
    uint32_t cp_data_len;
    uint32_t tx_app_msgs, rx_app_msgs;
    /* Discovery client state */
    HostSock disc_cli_sock;
    HostSock tcp_probe_sock;
    bool tcp_probe_connecting;
    bool tcp_probe_sent;
    bool tcp_probe_done;
    uint8_t tcp_probe_app[16];
    uint8_t *tcp_probe_rx;
    size_t tcp_probe_rx_len, tcp_probe_rx_cap;
    uint64_t last_probe_us;
    DPDiscovered discovered[DP_MAX_DISCOVERED];
    /* Players & receive queue */
    DPPlayer players[DP_MAX_PLAYERS];
    DPMsg *rx_head, *rx_tail;
    uint32_t rx_count;
} DPInst;

typedef struct {
    bool used;
    uint32_t refs;
    uint32_t com_obj;
} DPLobbyInst;

static DPInst dp_insts[DP_MAX_INST];
static DPLobbyInst dpl_insts[DP_MAX_LOBBIES];
static DPDiscovered global_discovered[DP_MAX_DISCOVERED];
static int dp_active_count;
static bool dp_net_ready;
static uint32_t dp_sd_ring;       /* persistent guest scratch ring for DPSESSIONDESC2 callbacks */
static uint32_t dp_sd_ring_idx;

static void ensure_net_ready(void)
{
    if (!dp_net_ready) {
        host_net_init();
        dp_net_ready = true;
    }
}

/* ---- Dynamic byte buffer helper for wire serialization ---- */
typedef struct {
    uint8_t *data;
    size_t len, cap;
} Buf;

static void buf_reserve(Buf *b, size_t add)
{
    if (b->len + add <= b->cap)
        return;
    size_t ncap = b->cap ? b->cap * 2 : 256;
    while (ncap < b->len + add)
        ncap *= 2;
    uint8_t *nd = realloc(b->data, ncap);
    if (!nd)
        fatal("dplay: out of memory");
    b->data = nd;
    b->cap = ncap;
}

static void buf_bytes(Buf *b, const void *p, size_t n)
{
    if (!n)
        return;
    buf_reserve(b, n);
    memcpy(b->data + b->len, p, n);
    b->len += n;
}

static void buf_u16(Buf *b, uint16_t v)
{
    uint8_t t[2];
    wr_u16(t, v);
    buf_bytes(b, t, 2);
}

static void buf_u32(Buf *b, uint32_t v)
{
    uint8_t t[4];
    wr_u32(t, v);
    buf_bytes(b, t, 4);
}

static void buf_str(Buf *b, const char *s, size_t max_len)
{
    size_t n = s ? strlen(s) : 0;
    if (n >= max_len)
        n = max_len - 1;
    buf_u16(b, (uint16_t)n);
    if (n)
        buf_bytes(b, s, n);
}

static bool rd_take(const uint8_t **p, size_t *rem, void *out, size_t n)
{
    if (*rem < n)
        return false;
    if (out && n)
        memcpy(out, *p, n);
    *p += n;
    *rem -= n;
    return true;
}

static bool rd_take_u16(const uint8_t **p, size_t *rem, uint16_t *out)
{
    uint8_t t[2];
    if (!rd_take(p, rem, t, 2))
        return false;
    *out = rd_u16(t);
    return true;
}

static bool rd_take_u32(const uint8_t **p, size_t *rem, uint32_t *out)
{
    uint8_t t[4];
    if (!rd_take(p, rem, t, 4))
        return false;
    *out = rd_u32(t);
    return true;
}

static bool rd_take_str(const uint8_t **p, size_t *rem, char *out, size_t cap)
{
    uint16_t n = 0;
    if (!rd_take_u16(p, rem, &n) || *rem < n)
        return false;
    size_t copy = n < cap - 1 ? n : cap - 1;
    if (copy)
        memcpy(out, *p, copy);
    out[copy] = 0;
    *p += n;
    *rem -= n;
    return true;
}

static void ser_sess(Buf *b, const DPSessInfo *s)
{
    buf_u32(b, s->flags);
    buf_bytes(b, s->guid_instance, 16);
    buf_bytes(b, s->guid_app, 16);
    buf_u32(b, s->max_players);
    buf_u32(b, s->current_players);
    buf_u32(b, s->reserved1);
    buf_u32(b, s->reserved2);
    for (int i = 0; i < 4; i++)
        buf_u32(b, s->user[i]);
    buf_str(b, s->name, DP_NAME_MAX);
    buf_str(b, s->password, DP_PASS_MAX);
}

/* Discovery is unauthenticated. Advertise that a password is required, never the password. */
static void ser_sess_public(Buf *b, const DPSessInfo *s)
{
    DPSessInfo pub = *s;
    if (pub.password[0]) {
        pub.password[0] = 0;
        pub.flags |= DPSESSION_PASSWORDREQUIRED_DX;
    }
    ser_sess(b, &pub);
}

static void sess_strip_password(DPSessInfo *s)
{
    if (!s->password[0])
        return;
    s->password[0] = 0;
    s->flags |= DPSESSION_PASSWORDREQUIRED_DX;
}

static bool deser_sess(const uint8_t **p, size_t *rem, DPSessInfo *s)
{
    memset(s, 0, sizeof *s);
    if (!rd_take_u32(p, rem, &s->flags)) return false;
    if (!rd_take(p, rem, s->guid_instance, 16)) return false;
    if (!rd_take(p, rem, s->guid_app, 16)) return false;
    if (!rd_take_u32(p, rem, &s->max_players)) return false;
    if (!rd_take_u32(p, rem, &s->current_players)) return false;
    if (!rd_take_u32(p, rem, &s->reserved1)) return false;
    if (!rd_take_u32(p, rem, &s->reserved2)) return false;
    for (int i = 0; i < 4; i++)
        if (!rd_take_u32(p, rem, &s->user[i])) return false;
    if (!rd_take_str(p, rem, s->name, sizeof s->name)) return false;
    if (!rd_take_str(p, rem, s->password, sizeof s->password)) return false;
    return true;
}

static void ser_player(Buf *b, const DPPlayer *pl)
{
    buf_u32(b, pl->id);
    buf_str(b, pl->short_name, DP_NAME_MAX);
    buf_str(b, pl->long_name, DP_NAME_MAX);
    buf_u32(b, pl->remote_data_len);
    if (pl->remote_data_len && pl->remote_data)
        buf_bytes(b, pl->remote_data, pl->remote_data_len);
}

/* ---- Guest DPSESSIONDESC2 read/write ---- */
static void read_guest_sess(uint32_t addr, DPSessInfo *s)
{
    memset(s, 0, sizeof *s);
    if (!addr)
        return;
    s->flags = RD(addr + 0x04);
    memcpy(s->guid_instance, MEM_PTR(addr + 0x08), 16);
    memcpy(s->guid_app, MEM_PTR(addr + 0x18), 16);
    s->max_players = RD(addr + 0x28);
    s->current_players = RD(addr + 0x2c);
    uint32_t p_name = RD(addr + 0x30);
    uint32_t p_pass = RD(addr + 0x34);
    s->reserved1 = RD(addr + 0x38);
    s->reserved2 = RD(addr + 0x3c);
    for (int i = 0; i < 4; i++)
        s->user[i] = RD(addr + 0x40 + 4 * (uint32_t)i);
    if (p_name)
        snprintf(s->name, sizeof s->name, "%s", gstr(p_name));
    if (p_pass)
        snprintf(s->password, sizeof s->password, "%s", gstr(p_pass));
}

/* Writes DPSESSIONDESC2 (80 bytes) + strings packed right after it. Returns total bytes needed. */
static uint32_t pack_guest_sess(uint32_t dst, uint32_t dst_cap, const DPSessInfo *s)
{
    uint32_t name_len = (uint32_t)strlen(s->name) + 1u;
    uint32_t pass_len = s->password[0] ? (uint32_t)strlen(s->password) + 1u : 0u;
    uint32_t total = 80u + name_len + pass_len;
    if (!dst || dst_cap < total)
        return total;
    memset(MEM_PTR(dst), 0, 80);
    WD(dst + 0x00, 80u);
    WD(dst + 0x04, s->flags);
    memcpy(MEM_PTR(dst + 0x08), s->guid_instance, 16);
    memcpy(MEM_PTR(dst + 0x18), s->guid_app, 16);
    WD(dst + 0x28, s->max_players);
    WD(dst + 0x2c, s->current_players);
    uint32_t off = dst + 80u;
    WD(dst + 0x30, off);
    memcpy(MEM_PTR(off), s->name, name_len);
    off += name_len;
    if (pass_len) {
        WD(dst + 0x34, off);
        memcpy(MEM_PTR(off), s->password, pass_len);
    } else {
        WD(dst + 0x34, 0);
    }
    WD(dst + 0x38, s->reserved1);
    WD(dst + 0x3c, s->reserved2);
    for (int i = 0; i < 4; i++)
        WD(dst + 0x40 + 4 * (uint32_t)i, s->user[i]);
    return total;
}

/* ---- Peer TCP framing helpers ---- */
static void peer_init(DPPeer *p)
{
    memset(p, 0, sizeof *p);
    p->sock = HOST_SOCK_NONE;
}

static void peer_close(DPPeer *p)
{
    if (p->sock != HOST_SOCK_NONE)
        host_sock_close(p->sock);
    free(p->rx_buf);
    free(p->tx_buf);
    memset(p, 0, sizeof *p);
    p->sock = HOST_SOCK_NONE;
}

static bool peer_flush(DPPeer *p)
{
    if (!p->active || p->sock == HOST_SOCK_NONE)
        return false;
    while (p->tx_len > 0) {
        int r = host_sock_send(p->sock, p->tx_buf, (int)p->tx_len);
        if (r > 0) {
            if ((size_t)r < p->tx_len)
                memmove(p->tx_buf, p->tx_buf + r, p->tx_len - (size_t)r);
            p->tx_len -= (size_t)r;
        } else {
            int err = host_net_error();
            if (err == 10035) /* WSAEWOULDBLOCK */
                return true;
            return false;
        }
    }
    return true;
}

static bool peer_send_frame(DPPeer *p, uint16_t type, const void *payload, uint32_t len)
{
    if (!p->active || p->sock == HOST_SOCK_NONE || len > DP_WIRE_MAX_LEN)
        return false;
    size_t need = 12u + (size_t)len;
    if (p->tx_len + need > p->tx_cap) {
        size_t ncap = p->tx_cap ? p->tx_cap * 2 : 4096;
        while (ncap < p->tx_len + need)
            ncap *= 2;
        uint8_t *nb = realloc(p->tx_buf, ncap);
        if (!nb)
            fatal("dplay: out of memory");
        p->tx_buf = nb;
        p->tx_cap = ncap;
    }
    uint8_t *h = p->tx_buf + p->tx_len;
    wr_u32(h + 0, DP_WIRE_MAGIC);
    wr_u16(h + 4, type);
    wr_u16(h + 6, 0);
    wr_u32(h + 8, len);
    if (len && payload)
        memcpy(h + 12, payload, len);
    p->tx_len += need;
    return peer_flush(p);
}

/* Reads available TCP bytes into rx_buf. Returns false on EOF or fatal socket error. */
static bool peer_recv_some(DPPeer *p)
{
    if (!p->active || p->sock == HOST_SOCK_NONE)
        return false;
    uint8_t tmp[4096];
    for (;;) {
        int r = host_sock_recv(p->sock, tmp, (int)sizeof tmp, false);
        if (r > 0) {
            if (p->rx_len + (size_t)r > DP_WIRE_MAX_LEN + 65536u)
                return false;
            if (p->rx_len + (size_t)r > p->rx_cap) {
                size_t ncap = p->rx_cap ? p->rx_cap * 2 : 4096;
                while (ncap < p->rx_len + (size_t)r)
                    ncap *= 2;
                uint8_t *nb = realloc(p->rx_buf, ncap);
                if (!nb)
                    fatal("dplay: out of memory");
                p->rx_buf = nb;
                p->rx_cap = ncap;
            }
            memcpy(p->rx_buf + p->rx_len, tmp, (size_t)r);
            p->rx_len += (size_t)r;
        } else if (r == 0) {
            return false; /* EOF */
        } else {
            int err = host_net_error();
            if (err == 10035) /* WSAEWOULDBLOCK */
                return true;
            return false;
        }
    }
}

/* ---- Message queue & player management ---- */
static void msg_free(DPMsg *m)
{
    if (!m)
        return;
    free(m->payload);
    free(m->sys_data);
    free(m);
}

static void dp_signal_events(DPInst *dp, uint32_t to_id)
{
    for (int i = 0; i < DP_MAX_PLAYERS; i++) {
        DPPlayer *pl = &dp->players[i];
        if (!pl->used || !pl->local || !pl->hEvent)
            continue;
        if (to_id == DPID_ALLPLAYERS || pl->id == to_id)
            win_set_event(pl->hEvent);
    }
}

static void dp_enqueue(DPInst *dp, DPMsg *m)
{
    m->next = NULL;
    if (dp->rx_tail)
        dp->rx_tail->next = m;
    else
        dp->rx_head = m;
    dp->rx_tail = m;
    dp->rx_count++;
    dp_signal_events(dp, m->to);
}

static void dp_enqueue_app(DPInst *dp, uint32_t from, uint32_t to, const uint8_t *data, uint32_t len)
{
    DPMsg *m = calloc(1, sizeof *m);
    if (!m)
        fatal("dplay: out of memory");
    m->is_sys = false;
    m->from = from;
    m->to = to;
    if (len) {
        m->payload = malloc(len);
        if (!m->payload)
            fatal("dplay: out of memory");
        memcpy(m->payload, data, len);
        m->payload_len = len;
    }
    dp_enqueue(dp, m);
}

static void dp_enqueue_sys_create_player(DPInst *dp, uint32_t to, const DPPlayer *pl)
{
    DPMsg *m = calloc(1, sizeof *m);
    if (!m)
        fatal("dplay: out of memory");
    m->is_sys = true;
    m->from = DPID_SYSMSG;
    m->to = to;
    m->sys_type = DPSYS_CREATEPLAYERORGROUP;
    m->sys_dpid = pl->id;
    m->sys_cur_players = dp->session.current_players;
    snprintf(m->sys_short, sizeof m->sys_short, "%s", pl->short_name);
    snprintf(m->sys_long, sizeof m->sys_long, "%s", pl->long_name);
    if (pl->remote_data_len && pl->remote_data) {
        m->sys_data = malloc(pl->remote_data_len);
        if (!m->sys_data)
            fatal("dplay: out of memory");
        memcpy(m->sys_data, pl->remote_data, pl->remote_data_len);
        m->sys_data_len = pl->remote_data_len;
    }
    dp_enqueue(dp, m);
}

static void dp_enqueue_sys_destroy_player(DPInst *dp, uint32_t to, const DPPlayer *pl)
{
    DPMsg *m = calloc(1, sizeof *m);
    if (!m)
        fatal("dplay: out of memory");
    m->is_sys = true;
    m->from = DPID_SYSMSG;
    m->to = to;
    m->sys_type = DPSYS_DESTROYPLAYERORGROUP;
    m->sys_dpid = pl->id;
    snprintf(m->sys_short, sizeof m->sys_short, "%s", pl->short_name);
    snprintf(m->sys_long, sizeof m->sys_long, "%s", pl->long_name);
    if (pl->remote_data_len && pl->remote_data) {
        m->sys_data = malloc(pl->remote_data_len);
        if (!m->sys_data)
            fatal("dplay: out of memory");
        memcpy(m->sys_data, pl->remote_data, pl->remote_data_len);
        m->sys_data_len = pl->remote_data_len;
    }
    dp_enqueue(dp, m);
}

static void dp_enqueue_sys_player_data(DPInst *dp, uint32_t to, uint32_t dpid, const uint8_t *data, uint32_t len)
{
    DPMsg *m = calloc(1, sizeof *m);
    if (!m)
        fatal("dplay: out of memory");
    m->is_sys = true;
    m->from = DPID_SYSMSG;
    m->to = to;
    m->sys_type = DPSYS_SETPLAYERORGROUPDATA;
    m->sys_dpid = dpid;
    if (len && data) {
        m->sys_data = malloc(len);
        if (!m->sys_data)
            fatal("dplay: out of memory");
        memcpy(m->sys_data, data, len);
        m->sys_data_len = len;
    }
    dp_enqueue(dp, m);
}

static void dp_enqueue_sys_session_desc(DPInst *dp, uint32_t to, const DPSessInfo *desc)
{
    DPMsg *m = calloc(1, sizeof *m);
    if (!m)
        fatal("dplay: out of memory");
    m->is_sys = true;
    m->from = DPID_SYSMSG;
    m->to = to;
    m->sys_type = DPSYS_SETSESSIONDESC;
    m->sys_desc = *desc;
    dp_enqueue(dp, m);
}

static void dp_enqueue_sys_simple(DPInst *dp, uint32_t to, uint32_t sys_type)
{
    DPMsg *m = calloc(1, sizeof *m);
    if (!m)
        fatal("dplay: out of memory");
    m->is_sys = true;
    m->from = DPID_SYSMSG;
    m->to = to;
    m->sys_type = sys_type;
    dp_enqueue(dp, m);
}

static DPPlayer *dp_find_player(DPInst *dp, uint32_t id)
{
    for (int i = 0; i < DP_MAX_PLAYERS; i++)
        if (dp->players[i].used && dp->players[i].id == id)
            return &dp->players[i];
    return NULL;
}

static DPPlayer *dp_alloc_player(DPInst *dp)
{
    for (int i = 0; i < DP_MAX_PLAYERS; i++)
        if (!dp->players[i].used) {
            memset(&dp->players[i], 0, sizeof dp->players[i]);
            dp->players[i].used = true;
            dp->players[i].peer_idx = -1;
            return &dp->players[i];
        }
    return NULL;
}

static void dp_free_player(DPPlayer *pl)
{
    free(pl->remote_data);
    free(pl->local_data);
    memset(pl, 0, sizeof *pl);
    pl->peer_idx = -1;
}

static void dp_recount_players(DPInst *dp)
{
    uint32_t n = 0;
    for (int i = 0; i < DP_MAX_PLAYERS; i++)
        if (dp->players[i].used)
            n++;
    dp->session.current_players = n;
}

static void dp_notify_local_players_create(DPInst *dp, const DPPlayer *added, uint32_t skip_id)
{
    for (int i = 0; i < DP_MAX_PLAYERS; i++) {
        DPPlayer *lp = &dp->players[i];
        if (lp->used && lp->local && lp->id != skip_id)
            dp_enqueue_sys_create_player(dp, lp->id, added);
    }
}

static void dp_notify_local_players_destroy(DPInst *dp, const DPPlayer *removed, uint32_t skip_id)
{
    for (int i = 0; i < DP_MAX_PLAYERS; i++) {
        DPPlayer *lp = &dp->players[i];
        if (lp->used && lp->local && lp->id != skip_id)
            dp_enqueue_sys_destroy_player(dp, lp->id, removed);
    }
}

static void dp_notify_local_players_data(DPInst *dp, uint32_t dpid, const uint8_t *data, uint32_t len, uint32_t skip_id)
{
    for (int i = 0; i < DP_MAX_PLAYERS; i++) {
        DPPlayer *lp = &dp->players[i];
        if (lp->used && lp->local && lp->id != skip_id)
            dp_enqueue_sys_player_data(dp, lp->id, dpid, data, len);
    }
}

static void dp_notify_local_players_sdesc(DPInst *dp, const DPSessInfo *desc)
{
    for (int i = 0; i < DP_MAX_PLAYERS; i++) {
        DPPlayer *lp = &dp->players[i];
        if (lp->used && lp->local)
            dp_enqueue_sys_session_desc(dp, lp->id, desc);
    }
}

static void dp_notify_local_players_simple(DPInst *dp, uint32_t sys_type)
{
    for (int i = 0; i < DP_MAX_PLAYERS; i++) {
        DPPlayer *lp = &dp->players[i];
        if (lp->used && lp->local)
            dp_enqueue_sys_simple(dp, lp->id, sys_type);
    }
}

/* ---- Discovery record table ---- */
static void record_discovered_in(DPDiscovered *table, const DPSessInfo *info,
                                 uint32_t host_addr, uint16_t host_port, uint64_t now, bool log_new)
{
    int free_slot = -1;
    for (int i = 0; i < DP_MAX_DISCOVERED; i++) {
        if (table[i].used) {
            if (!memcmp(table[i].info.guid_instance, info->guid_instance, 16)) {
                table[i].info = *info;
                table[i].host_addr = host_addr;
                table[i].host_port = host_port;
                table[i].last_seen_us = now;
                return;
            }
        } else if (free_slot < 0) {
            free_slot = i;
        }
    }
    if (free_slot < 0)
        free_slot = 0;
    DPDiscovered *d = &table[free_slot];
    d->used = true;
    d->info = *info;
    d->host_addr = host_addr;
    d->host_port = host_port;
    d->last_seen_us = now;
    if (log_new)
        rt_log("dplay: discovered session '%s' (%u/%u players)",
               info->name, info->current_players, info->max_players);
    DEBUG("dplay: session '%s' at %u.%u.%u.%u:%u",
          info->name, host_addr & 0xffu, (host_addr >> 8) & 0xffu,
          (host_addr >> 16) & 0xffu, (host_addr >> 24) & 0xffu, host_port);
}

static void dp_record_discovered(DPInst *dp, const DPSessInfo *info, uint32_t host_addr, uint16_t host_port)
{
    uint64_t now = host_time_us();
    record_discovered_in(dp->discovered, info, host_addr, host_port, now, true);
    record_discovered_in(global_discovered, info, host_addr, host_port, now, false);
}

static DPDiscovered *dp_find_discovered(DPInst *dp, const uint8_t guid_inst[16])
{
    for (int i = 0; i < DP_MAX_DISCOVERED; i++) {
        if (dp->discovered[i].used && !memcmp(dp->discovered[i].info.guid_instance, guid_inst, 16))
            return &dp->discovered[i];
    }
    uint64_t now = host_time_us();
    for (int i = 0; i < DP_MAX_DISCOVERED; i++) {
        if (global_discovered[i].used &&
            now - global_discovered[i].last_seen_us < 60000000ULL &&
            !memcmp(global_discovered[i].info.guid_instance, guid_inst, 16))
            return &global_discovered[i];
    }
    return NULL;
}

/* ---- Host broadcast helpers ---- */
static void host_broadcast_frame(DPInst *dp, int skip_peer, uint16_t type, const void *payload, uint32_t len)
{
    for (int i = 0; i < DP_MAX_PEERS; i++) {
        if (i == skip_peer)
            continue;
        DPPeer *p = &dp->peers[i];
        if (p->active && p->joined)
            peer_send_frame(p, type, payload, len);
    }
}

static void host_drop_peer(DPInst *dp, int idx)
{
    DPPeer *p = &dp->peers[idx];
    bool was_joined = p->joined;
    peer_close(p);
    if (!was_joined)
        return;
    for (int i = 0; i < DP_MAX_PLAYERS; i++) {
        DPPlayer *pl = &dp->players[i];
        if (!pl->used || pl->peer_idx != idx)
            continue;
        uint32_t dead_id = pl->id;
        rt_log("dplay: peer %d disconnected, removing player %u ('%s')", idx, dead_id, pl->short_name);
        DPPlayer copy = *pl;
        copy.remote_data = NULL;
        copy.local_data = NULL;
        if (pl->remote_data_len && pl->remote_data) {
            copy.remote_data = malloc(pl->remote_data_len);
            if (copy.remote_data)
                memcpy(copy.remote_data, pl->remote_data, pl->remote_data_len);
        }
        dp_free_player(pl);
        dp_recount_players(dp);
        dp_notify_local_players_destroy(dp, &copy, 0);
        free(copy.remote_data);
        uint8_t del_pkt[4];
        wr_u32(del_pkt, dead_id);
        host_broadcast_frame(dp, idx, WMSG_PLAYER_DEL, del_pkt, 4);
    }
}

/* ---- Host incoming TCP frame dispatch ---- */
static void host_handle_frame(DPInst *dp, int peer_idx, uint16_t type, const uint8_t *body, size_t len)
{
    DPPeer *p = &dp->peers[peer_idx];
    const uint8_t *cur = body;
    size_t rem = len;

    switch (type) {
    case WMSG_ENUM_REQ: {
        uint8_t want_app[16] = {0};
        if (rem >= 16)
            rd_take(&cur, &rem, want_app, 16);
        if (dp->open && dp->is_host &&
            (guid_is_zero(want_app) || !memcmp(want_app, dp->session.guid_app, 16))) {
            Buf b = {0};
            buf_u16(&b, dp->host_port);
            ser_sess_public(&b, &dp->session);
            peer_send_frame(p, WMSG_ENUM_RSP, b.data, (uint32_t)b.len);
            free(b.data);
        }
        p->close_after_tx = true;
        break;
    }
    case WMSG_JOIN_REQ: {
        uint8_t want_inst[16], want_app[16];
        char pass[DP_PASS_MAX] = "";
        if (!rd_take(&cur, &rem, want_inst, 16) ||
            !rd_take(&cur, &rem, want_app, 16) ||
            !rd_take_str(&cur, &rem, pass, sizeof pass)) {
            host_drop_peer(dp, peer_idx);
            return;
        }
        uint32_t status = DP_OK;
        if (!dp->open || !dp->is_host)
            status = DPERR_NOSESSIONS;
        else if (!guid_is_zero(want_inst) && memcmp(want_inst, dp->session.guid_instance, 16) != 0)
            status = DPERR_NOSESSIONS;
        else if (!guid_is_zero(want_app) && memcmp(want_app, dp->session.guid_app, 16) != 0)
            status = DPERR_NOSESSIONS;
        else if (dp->session.flags & (DPSESSION_JOINDISABLED | DPSESSION_NEWPLAYERSDISABLED))
            status = DPERR_ACCESSDENIED;
        else if (dp->session.max_players > 0 && dp->session.current_players >= dp->session.max_players)
            status = DPERR_CANTCREATEPLAYER;
        else if (dp->session.password[0] && strcmp(dp->session.password, pass) != 0)
            status = DPERR_INVALIDPASSWORD;

        Buf b = {0};
        buf_u32(&b, status);
        if (status == DP_OK) {
            p->joined = true;
            ser_sess_public(&b, &dp->session);
            uint32_t count = 0;
            for (int i = 0; i < DP_MAX_PLAYERS; i++)
                if (dp->players[i].used)
                    count++;
            buf_u32(&b, count);
            for (int i = 0; i < DP_MAX_PLAYERS; i++)
                if (dp->players[i].used)
                    ser_player(&b, &dp->players[i]);
            DEBUG("dplay: accepted client peer %d from %u.%u.%u.%u",
                   peer_idx, p->addr & 0xffu, (p->addr >> 8) & 0xffu,
                   (p->addr >> 16) & 0xffu, (p->addr >> 24) & 0xffu);
        } else {
            p->close_after_tx = true;
        }
        peer_send_frame(p, WMSG_JOIN_RSP, b.data, (uint32_t)b.len);
        free(b.data);
        break;
    }
    case WMSG_CREATE_PLAYER_REQ: {
        uint32_t req_id = 0, dlen = 0;
        char sname[DP_NAME_MAX] = "", lname[DP_NAME_MAX] = "";
        if (!p->joined || !rd_take_u32(&cur, &rem, &req_id) ||
            !rd_take_str(&cur, &rem, sname, sizeof sname) ||
            !rd_take_str(&cur, &rem, lname, sizeof lname) ||
            !rd_take_u32(&cur, &rem, &dlen) || rem < dlen) {
            return;
        }
        DPPlayer *pl = dp_alloc_player(dp);
        uint32_t status = DP_OK;
        uint32_t assigned = 0;
        if (!pl) {
            status = DPERR_CANTCREATEPLAYER;
        } else if (dp->session.max_players > 0 && dp->session.current_players >= dp->session.max_players) {
            dp_free_player(pl);
            status = DPERR_CANTCREATEPLAYER;
        } else {
            assigned = dp->next_dpid++;
            pl->id = assigned;
            pl->local = false;
            pl->peer_idx = peer_idx;
            snprintf(pl->short_name, sizeof pl->short_name, "%s", sname);
            snprintf(pl->long_name, sizeof pl->long_name, "%s", lname);
            if (dlen) {
                pl->remote_data = malloc(dlen);
                if (!pl->remote_data)
                    fatal("dplay: out of memory");
                memcpy(pl->remote_data, cur, dlen);
                pl->remote_data_len = dlen;
            }
            dp_recount_players(dp);
            rt_log("dplay: remote player %u ('%s') created on peer %d (total=%u)",
                   assigned, pl->short_name, peer_idx, dp->session.current_players);
            /* Notify host's own local players */
            dp_notify_local_players_create(dp, pl, 0);
            /* Broadcast to all OTHER joined peers */
            Buf ab = {0};
            buf_u32(&ab, dp->session.current_players);
            ser_player(&ab, pl);
            host_broadcast_frame(dp, peer_idx, WMSG_PLAYER_ADD, ab.data, (uint32_t)ab.len);
            free(ab.data);
        }
        uint8_t rsp[12];
        wr_u32(rsp + 0, req_id);
        wr_u32(rsp + 4, status);
        wr_u32(rsp + 8, assigned);
        peer_send_frame(p, WMSG_CREATE_PLAYER_RSP, rsp, 12);
        break;
    }
    case WMSG_DESTROY_PLAYER: {
        uint32_t dpid = 0;
        if (!p->joined || !rd_take_u32(&cur, &rem, &dpid))
            return;
        DPPlayer *pl = dp_find_player(dp, dpid);
        if (!pl || pl->peer_idx != peer_idx)
            return;
        DPPlayer copy = *pl;
        copy.remote_data = NULL;
        copy.local_data = NULL;
        if (pl->remote_data_len && pl->remote_data) {
            copy.remote_data = malloc(pl->remote_data_len);
            if (copy.remote_data)
                memcpy(copy.remote_data, pl->remote_data, pl->remote_data_len);
        }
        dp_free_player(pl);
        dp_recount_players(dp);
        dp_notify_local_players_destroy(dp, &copy, 0);
        free(copy.remote_data);
        uint8_t pkt[4];
        wr_u32(pkt, dpid);
        host_broadcast_frame(dp, peer_idx, WMSG_PLAYER_DEL, pkt, 4);
        break;
    }
    case WMSG_PLAYER_DATA: {
        uint32_t dpid = 0, dlen = 0;
        if (!p->joined || !rd_take_u32(&cur, &rem, &dpid) ||
            !rd_take_u32(&cur, &rem, &dlen) || rem < dlen)
            return;
        DPPlayer *pl = dp_find_player(dp, dpid);
        if (!pl)
            return;
        free(pl->remote_data);
        pl->remote_data = NULL;
        pl->remote_data_len = 0;
        if (dlen) {
            pl->remote_data = malloc(dlen);
            if (!pl->remote_data)
                fatal("dplay: out of memory");
            memcpy(pl->remote_data, cur, dlen);
            pl->remote_data_len = dlen;
        }
        dp_notify_local_players_data(dp, dpid, cur, dlen, 0);
        host_broadcast_frame(dp, peer_idx, WMSG_PLAYER_DATA, body, (uint32_t)len);
        break;
    }
    case WMSG_APP_MSG: {
        uint32_t from_id = 0, to_id = 0, dp_flags = 0, plen = 0;
        if (!p->joined || !rd_take_u32(&cur, &rem, &from_id) ||
            !rd_take_u32(&cur, &rem, &to_id) || !rd_take_u32(&cur, &rem, &dp_flags) ||
            !rd_take_u32(&cur, &rem, &plen) || rem < plen)
            return;
        if (to_id == DPID_ALLPLAYERS) {
            for (int i = 0; i < DP_MAX_PLAYERS; i++) {
                DPPlayer *lp = &dp->players[i];
                if (lp->used && lp->local)
                    dp_enqueue_app(dp, from_id, lp->id, cur, plen);
            }
            host_broadcast_frame(dp, peer_idx, WMSG_APP_MSG, body, (uint32_t)len);
        } else {
            DPPlayer *dst = dp_find_player(dp, to_id);
            if (!dst)
                return;
            if (dst->local)
                dp_enqueue_app(dp, from_id, dst->id, cur, plen);
            else if (dst->peer_idx >= 0 && dst->peer_idx < DP_MAX_PEERS && dp->peers[dst->peer_idx].joined)
                peer_send_frame(&dp->peers[dst->peer_idx], WMSG_APP_MSG, body, (uint32_t)len);
        }
        break;
    }
    default:
        break;
    }
}

/* ---- Client incoming TCP frame dispatch ---- */
static void client_handle_frame(DPInst *dp, uint16_t type, const uint8_t *body, size_t len)
{
    const uint8_t *cur = body;
    size_t rem = len;

    switch (type) {
    case WMSG_JOIN_RSP: {
        uint32_t status = DPERR_GENERIC;
        if (!rd_take_u32(&cur, &rem, &status)) {
            dp->join_status = DPERR_GENERIC;
            dp->join_done = true;
            return;
        }
        dp->join_status = status;
        if (status == DP_OK) {
            DPSessInfo si;
            uint32_t nplayers = 0;
            if (!deser_sess(&cur, &rem, &si) || !rd_take_u32(&cur, &rem, &nplayers)) {
                dp->join_status = DPERR_GENERIC;
                dp->join_done = true;
                return;
            }
            sess_strip_password(&si);
            dp->session = si;
            for (uint32_t i = 0; i < nplayers; i++) {
                uint32_t pid = 0, dlen = 0;
                char sname[DP_NAME_MAX] = "", lname[DP_NAME_MAX] = "";
                if (!rd_take_u32(&cur, &rem, &pid) ||
                    !rd_take_str(&cur, &rem, sname, sizeof sname) ||
                    !rd_take_str(&cur, &rem, lname, sizeof lname) ||
                    !rd_take_u32(&cur, &rem, &dlen) || rem < dlen)
                    break;
                DPPlayer *pl = dp_alloc_player(dp);
                if (pl) {
                    pl->id = pid;
                    pl->local = false;
                    snprintf(pl->short_name, sizeof pl->short_name, "%s", sname);
                    snprintf(pl->long_name, sizeof pl->long_name, "%s", lname);
                    if (dlen) {
                        pl->remote_data = malloc(dlen);
                        if (!pl->remote_data)
                            fatal("dplay: out of memory");
                        memcpy(pl->remote_data, cur, dlen);
                        pl->remote_data_len = dlen;
                    }
                }
                cur += dlen;
                rem -= dlen;
            }
            dp_recount_players(dp);
        }
        dp->join_done = true;
        break;
    }
    case WMSG_CREATE_PLAYER_RSP: {
        uint32_t req_id = 0, status = DPERR_GENERIC, assigned = 0;
        if (rd_take_u32(&cur, &rem, &req_id) &&
            rd_take_u32(&cur, &rem, &status) &&
            rd_take_u32(&cur, &rem, &assigned)) {
            if (dp->cp_pending && req_id == dp->cp_req_id) {
                dp->cp_status = status;
                dp->cp_assigned_id = assigned;
                /* Register the local player IMMEDIATELY so any WMSG_APP_MSG
                 * arriving in the same TCP segment right behind this response
                 * is delivered instead of dropped! */
                if (status == DP_OK && !dp_find_player(dp, assigned)) {
                    DPPlayer *pl = dp_alloc_player(dp);
                    if (pl) {
                        pl->id = assigned;
                        pl->local = true;
                        pl->peer_idx = -1;
                        pl->hEvent = dp->cp_hevent;
                        snprintf(pl->short_name, sizeof pl->short_name, "%s", dp->cp_short);
                        snprintf(pl->long_name, sizeof pl->long_name, "%s", dp->cp_long);
                        if (dp->cp_data && dp->cp_data_len) {
                            pl->remote_data = malloc(dp->cp_data_len);
                            if (!pl->remote_data)
                                fatal("dplay: out of memory");
                            memcpy(pl->remote_data, dp->cp_data, dp->cp_data_len);
                            pl->remote_data_len = dp->cp_data_len;
                        }
                        dp_recount_players(dp);
                    } else {
                        dp->cp_status = DPERR_CANTCREATEPLAYER;
                    }
                }
                dp->cp_done = true;
            }
        }
        break;
    }
    case WMSG_PLAYER_ADD: {
        uint32_t cur_players = 0, pid = 0, dlen = 0;
        char sname[DP_NAME_MAX] = "", lname[DP_NAME_MAX] = "";
        if (!rd_take_u32(&cur, &rem, &cur_players) ||
            !rd_take_u32(&cur, &rem, &pid) ||
            !rd_take_str(&cur, &rem, sname, sizeof sname) ||
            !rd_take_str(&cur, &rem, lname, sizeof lname) ||
            !rd_take_u32(&cur, &rem, &dlen) || rem < dlen)
            return;
        DPPlayer *pl = dp_find_player(dp, pid);
        if (!pl)
            pl = dp_alloc_player(dp);
        if (!pl)
            return;
        pl->id = pid;
        pl->local = false;
        snprintf(pl->short_name, sizeof pl->short_name, "%s", sname);
        snprintf(pl->long_name, sizeof pl->long_name, "%s", lname);
        free(pl->remote_data);
        pl->remote_data = NULL;
        pl->remote_data_len = 0;
        if (dlen) {
            pl->remote_data = malloc(dlen);
            if (!pl->remote_data)
                fatal("dplay: out of memory");
            memcpy(pl->remote_data, cur, dlen);
            pl->remote_data_len = dlen;
        }
        dp_recount_players(dp);
        dp_notify_local_players_create(dp, pl, 0);
        break;
    }
    case WMSG_PLAYER_DEL: {
        uint32_t pid = 0;
        if (!rd_take_u32(&cur, &rem, &pid))
            return;
        DPPlayer *pl = dp_find_player(dp, pid);
        if (!pl)
            return;
        DPPlayer copy = *pl;
        copy.remote_data = NULL;
        copy.local_data = NULL;
        if (pl->remote_data_len && pl->remote_data) {
            copy.remote_data = malloc(pl->remote_data_len);
            if (copy.remote_data)
                memcpy(copy.remote_data, pl->remote_data, pl->remote_data_len);
        }
        dp_free_player(pl);
        dp_recount_players(dp);
        dp_notify_local_players_destroy(dp, &copy, 0);
        free(copy.remote_data);
        break;
    }
    case WMSG_PLAYER_DATA: {
        uint32_t pid = 0, dlen = 0;
        if (!rd_take_u32(&cur, &rem, &pid) ||
            !rd_take_u32(&cur, &rem, &dlen) || rem < dlen)
            return;
        DPPlayer *pl = dp_find_player(dp, pid);
        if (!pl)
            return;
        free(pl->remote_data);
        pl->remote_data = NULL;
        pl->remote_data_len = 0;
        if (dlen) {
            pl->remote_data = malloc(dlen);
            if (!pl->remote_data)
                fatal("dplay: out of memory");
            memcpy(pl->remote_data, cur, dlen);
            pl->remote_data_len = dlen;
        }
        dp_notify_local_players_data(dp, pid, cur, dlen, 0);
        break;
    }
    case WMSG_SESSION_DESC: {
        DPSessInfo si;
        if (!deser_sess(&cur, &rem, &si))
            return;
        sess_strip_password(&si);
        uint32_t cur_pl = dp->session.current_players;
        dp->session = si;
        dp->session.current_players = cur_pl;
        dp_notify_local_players_sdesc(dp, &dp->session);
        break;
    }
    case WMSG_APP_MSG: {
        uint32_t from_id = 0, to_id = 0, dp_flags = 0, plen = 0;
        if (!rd_take_u32(&cur, &rem, &from_id) ||
            !rd_take_u32(&cur, &rem, &to_id) ||
            !rd_take_u32(&cur, &rem, &dp_flags) ||
            !rd_take_u32(&cur, &rem, &plen) || rem < plen)
            return;
        if (to_id == DPID_ALLPLAYERS) {
            for (int i = 0; i < DP_MAX_PLAYERS; i++) {
                DPPlayer *lp = &dp->players[i];
                if (lp->used && lp->local && lp->id != from_id)
                    dp_enqueue_app(dp, from_id, lp->id, cur, plen);
            }
        } else {
            DPPlayer *lp = dp_find_player(dp, to_id);
            if (lp && lp->local)
                dp_enqueue_app(dp, from_id, lp->id, cur, plen);
        }
        break;
    }
    case WMSG_SESSION_CLOSED: {
        dp->session_lost = true;
        dp_notify_local_players_simple(dp, DPSYS_SESSIONLOST);
        peer_close(&dp->host_peer);
        break;
    }
    default:
        break;
    }
}

/* Drains complete frames from peer->rx_buf. Returns false if framing is corrupt. */
static bool peer_process_frames(DPInst *dp, DPPeer *p, int host_peer_idx)
{
    while (p->rx_len >= 12u) {
        uint32_t magic = rd_u32(p->rx_buf + 0);
        uint16_t type = rd_u16(p->rx_buf + 4);
        uint32_t len = rd_u32(p->rx_buf + 8);
        if (magic != DP_WIRE_MAGIC || len > DP_WIRE_MAX_LEN)
            return false;
        if (p->rx_len < 12u + (size_t)len)
            break;
        /* Copy frame out in case handler mutates rx_buf or closes peer */
        uint8_t *frame = NULL;
        if (len) {
            frame = malloc(len);
            if (!frame)
                fatal("dplay: out of memory");
            memcpy(frame, p->rx_buf + 12, len);
        }
        size_t consumed = 12u + (size_t)len;
        if (consumed < p->rx_len)
            memmove(p->rx_buf, p->rx_buf + consumed, p->rx_len - consumed);
        p->rx_len -= consumed;

        if (host_peer_idx >= 0)
            host_handle_frame(dp, host_peer_idx, type, frame, len);
        else
            client_handle_frame(dp, type, frame, len);
        free(frame);
        if (!p->active)
            return true;
    }
    return true;
}

/* ---- UDP Discovery Responder & Client Probe ---- */
static void dp_poll_tcp_probe(DPInst *dp)
{
    if (dp->tcp_probe_sock == HOST_SOCK_NONE)
        return;
    if (dp->tcp_probe_connecting) {
        int st = host_sock_poll(dp->tcp_probe_sock);
        if (st & HOST_SOCK_FAILED) {
            host_sock_close(dp->tcp_probe_sock);
            dp->tcp_probe_sock = HOST_SOCK_NONE;
            dp->tcp_probe_connecting = false;
            dp->tcp_probe_done = true;
            return;
        }
        if (st & HOST_SOCK_WRITE) {
            if (host_sock_error(dp->tcp_probe_sock) != 0) {
                host_sock_close(dp->tcp_probe_sock);
                dp->tcp_probe_sock = HOST_SOCK_NONE;
                dp->tcp_probe_connecting = false;
                dp->tcp_probe_done = true;
                return;
            }
            dp->tcp_probe_connecting = false;
            uint8_t req[12 + 16];
            wr_u32(req + 0, DP_WIRE_MAGIC);
            wr_u16(req + 4, WMSG_ENUM_REQ);
            wr_u16(req + 6, 0);
            wr_u32(req + 8, 16);
            memcpy(req + 12, dp->tcp_probe_app, 16);
            host_sock_send(dp->tcp_probe_sock, req, (int)sizeof req);
            dp->tcp_probe_sent = true;
        }
        return;
    }
    uint8_t tmp[2048];
    for (;;) {
        int r = host_sock_recv(dp->tcp_probe_sock, tmp, (int)sizeof tmp, false);
        if (r > 0) {
            if (dp->tcp_probe_rx_len + (size_t)r > dp->tcp_probe_rx_cap) {
                size_t ncap = dp->tcp_probe_rx_cap ? dp->tcp_probe_rx_cap * 2 : 2048;
                while (ncap < dp->tcp_probe_rx_len + (size_t)r)
                    ncap *= 2;
                uint8_t *nb = realloc(dp->tcp_probe_rx, ncap);
                if (!nb)
                    fatal("dplay: out of memory");
                dp->tcp_probe_rx = nb;
                dp->tcp_probe_rx_cap = ncap;
            }
            memcpy(dp->tcp_probe_rx + dp->tcp_probe_rx_len, tmp, (size_t)r);
            dp->tcp_probe_rx_len += (size_t)r;
        } else if (r == 0) {
            host_sock_close(dp->tcp_probe_sock);
            dp->tcp_probe_sock = HOST_SOCK_NONE;
            dp->tcp_probe_done = true;
            break;
        } else {
            if (host_net_error() != 10035) {
                host_sock_close(dp->tcp_probe_sock);
                dp->tcp_probe_sock = HOST_SOCK_NONE;
                dp->tcp_probe_done = true;
            }
            break;
        }
    }
    if (dp->tcp_probe_rx_len >= 12u) {
        uint32_t magic = rd_u32(dp->tcp_probe_rx + 0);
        uint16_t type = rd_u16(dp->tcp_probe_rx + 4);
        uint32_t len = rd_u32(dp->tcp_probe_rx + 8);
        if (magic == DP_WIRE_MAGIC && type == WMSG_ENUM_RSP && len <= DP_WIRE_MAX_LEN &&
            dp->tcp_probe_rx_len >= 12u + (size_t)len) {
            const uint8_t *cur = dp->tcp_probe_rx + 12;
            size_t rem = len;
            uint16_t hport = 0;
            DPSessInfo si;
            if (rd_take_u16(&cur, &rem, &hport) && deser_sess(&cur, &rem, &si)) {
                /* Use target_port if Direct-IP used a NAT-mapped port */
                uint16_t use_port = dp->target_port ? dp->target_port : hport;
                sess_strip_password(&si);
                dp_record_discovered(dp, &si, dp->target_addr, use_port);
            }
            if (dp->tcp_probe_sock != HOST_SOCK_NONE) {
                host_sock_close(dp->tcp_probe_sock);
                dp->tcp_probe_sock = HOST_SOCK_NONE;
            }
            dp->tcp_probe_rx_len = 0;
            dp->tcp_probe_done = true;
        }
    }
}

static void dp_poll_instance(DPInst *dp)
{
    /* 1. Host: respond to UDP discovery probes */
    if (dp->open && dp->is_host && dp->disc_host_sock != HOST_SOCK_NONE) {
        uint8_t pkt[2048];
        for (;;) {
            uint32_t from_addr = 0;
            uint16_t from_port = 0;
            int n = host_sock_recvfrom(dp->disc_host_sock, pkt, (int)sizeof pkt, &from_addr, &from_port);
            if (n < 0)
                break;
            DEBUG("dplay: host recv UDP %d bytes from %u.%u.%u.%u:%u", n,
                  from_addr & 0xffu, (from_addr >> 8) & 0xffu, (from_addr >> 16) & 0xffu, (from_addr >> 24) & 0xffu,
                  dp_ntohs(from_port));
            if (n < 8 || rd_u32(pkt) != DP_WIRE_MAGIC || rd_u16(pkt + 4) != DP_DISC_REQ)
                continue;
            uint8_t want_app[16] = {0};
            if (n >= 24)
                memcpy(want_app, pkt + 8, 16);
            if (!guid_is_zero(want_app) && memcmp(want_app, dp->session.guid_app, 16) != 0) {
                DEBUG("dplay: host ignoring discovery (app GUID mismatch)");
                continue;
            }
            Buf b = {0};
            buf_u32(&b, DP_WIRE_MAGIC);
            buf_u16(&b, DP_DISC_RSP);
            buf_u16(&b, DP_WIRE_VERSION);
            buf_u16(&b, dp->host_port);
            ser_sess_public(&b, &dp->session);
            int sr = host_sock_sendto(dp->disc_host_sock, b.data, (int)b.len, from_addr, from_port);
            DEBUG("dplay: host sent UDP disc rsp %zu bytes (rc=%d, err=%d)", b.len, sr, sr < 0 ? host_net_error() : 0);
            free(b.data);
        }
    }

    /* 2. Host: accept incoming TCP connections & pump peers */
    if (dp->open && dp->is_host && dp->listen_sock != HOST_SOCK_NONE) {
        for (;;) {
            uint32_t caddr = 0;
            uint16_t cport = 0;
            HostSock cs = host_sock_accept(dp->listen_sock, &caddr, &cport);
            if (cs == HOST_SOCK_NONE)
                break;
            host_sock_option(cs, 6, 1, 1); /* TCP_NODELAY */
            int slot = -1;
            for (int i = 0; i < DP_MAX_PEERS; i++)
                if (!dp->peers[i].active) {
                    slot = i;
                    break;
                }
            if (slot < 0) {
                host_sock_close(cs);
                continue;
            }
            DPPeer *p = &dp->peers[slot];
            peer_init(p);
            p->active = true;
            p->sock = cs;
            p->addr = caddr;
            p->port = dp_ntohs(cport);
        }
        for (int i = 0; i < DP_MAX_PEERS; i++) {
            DPPeer *p = &dp->peers[i];
            if (!p->active)
                continue;
            if (!peer_flush(p)) {
                host_drop_peer(dp, i);
                continue;
            }
            if (p->close_after_tx && p->tx_len == 0) {
                host_drop_peer(dp, i);
                continue;
            }
            if (!peer_recv_some(p) || !peer_process_frames(dp, p, i)) {
                host_drop_peer(dp, i);
                continue;
            }
            if (p->active)
                peer_flush(p);
        }
    }

    /* 3. Client: pump host TCP connection */
    if (dp->host_peer.active && !dp->is_host) {
        if (!peer_flush(&dp->host_peer) ||
            !peer_recv_some(&dp->host_peer) ||
            !peer_process_frames(dp, &dp->host_peer, -1)) {
            peer_close(&dp->host_peer);
            if (dp->join_pending && !dp->join_done) {
                dp->join_status = DPERR_NOCONNECTION;
                dp->join_done = true;
            }
            if (dp->cp_pending && !dp->cp_done) {
                dp->cp_status = DPERR_SESSIONLOST;
                dp->cp_done = true;
            }
            if (dp->open && !dp->session_lost) {
                dp->session_lost = true;
                rt_log("dplay: connection to host lost");
                dp_notify_local_players_simple(dp, DPSYS_SESSIONLOST);
            }
        } else if (dp->host_peer.active) {
            peer_flush(&dp->host_peer);
        }
    }

    /* 4. Discovery client: read UDP responses */
    if (dp->disc_cli_sock != HOST_SOCK_NONE) {
        uint8_t pkt[2048];
        for (;;) {
            uint32_t from_addr = 0;
            uint16_t from_port = 0;
            int n = host_sock_recvfrom(dp->disc_cli_sock, pkt, (int)sizeof pkt, &from_addr, &from_port);
            if (n < 0)
                break;
            if (n < 10 || rd_u32(pkt) != DP_WIRE_MAGIC || rd_u16(pkt + 4) != DP_DISC_RSP)
                continue;
            const uint8_t *cur = pkt + 8;
            size_t rem = (size_t)(n - 8);
            uint16_t hport = 0;
            DPSessInfo si;
            if (rd_take_u16(&cur, &rem, &hport) && deser_sess(&cur, &rem, &si)) {
                sess_strip_password(&si);
                dp_record_discovered(dp, &si, from_addr, hport);
            }
        }
    }

    /* 5. Discovery client: pump Direct-IP TCP probe */
    dp_poll_tcp_probe(dp);

    /* 6. Ensure local player event stays signaled whenever queued messages await Receive */
    if (dp->rx_head)
        dp_signal_events(dp, dp->rx_head->to);
}

void dplay_poll(void)
{
    if (!dp_active_count)
        return;
    for (int i = 0; i < DP_MAX_INST; i++)
        if (dp_insts[i].used)
            dp_poll_instance(&dp_insts[i]);
}

bool dplay_in_session(void)
{
    if (!dp_active_count)
        return false;
    for (int i = 0; i < DP_MAX_INST; i++)
        if (dp_insts[i].used && dp_insts[i].open && !dp_insts[i].session_lost)
            return true;
    return false;
}

static void dp_stop_tcp_probe(DPInst *dp)
{
    if (dp->tcp_probe_sock != HOST_SOCK_NONE) {
        host_sock_close(dp->tcp_probe_sock);
        dp->tcp_probe_sock = HOST_SOCK_NONE;
    }
    dp->tcp_probe_connecting = false;
    dp->tcp_probe_sent = false;
    dp->tcp_probe_done = false;
    dp->tcp_probe_rx_len = 0;
}

static void dp_send_discovery_probes(DPInst *dp, const uint8_t app_guid[16])
{
    ensure_net_ready();
    if (dp->disc_cli_sock == HOST_SOCK_NONE) {
        dp->disc_cli_sock = host_sock_open(false);
        if (dp->disc_cli_sock != HOST_SOCK_NONE) {
            uint32_t baddr = (opt.lan_test >= 1 && opt.lan_test <= 9) ? 0x0100007fu : 0u;
            if (!host_sock_bind(dp->disc_cli_sock, baddr, 0, false))
                DEBUG("dplay: disc_cli bind failed err=%d", host_net_error());
            if (!opt.lan_test)
                host_sock_broadcast(dp->disc_cli_sock, true);
        }
    }
    uint8_t req[24];
    wr_u32(req + 0, DP_WIRE_MAGIC);
    wr_u16(req + 4, DP_DISC_REQ);
    wr_u16(req + 6, DP_WIRE_VERSION);
    memcpy(req + 8, app_guid, 16);

    if (dp->has_target) {
        if (!dp->target_addr && dp->target_host[0])
            host_net_resolve(dp->target_host, &dp->target_addr);
        if (dp->target_addr) {
            uint16_t tport = dp->target_port ? dp->target_port : default_target_port();
            if (dp->disc_cli_sock != HOST_SOCK_NONE)
                host_sock_sendto(dp->disc_cli_sock, req, (int)sizeof req, dp->target_addr, dp_htons(tport));
            /* Also launch a single-port TCP probe (works even when only TCP is forwarded) */
            if (dp->tcp_probe_sock == HOST_SOCK_NONE) {
                HostSock ts = host_sock_open(true);
                if (ts != HOST_SOCK_NONE) {
                    host_sock_option(ts, 6, 1, 1);
                    memcpy(dp->tcp_probe_app, app_guid, 16);
                    dp->tcp_probe_rx_len = 0;
                    dp->tcp_probe_sent = false;
                    dp->tcp_probe_done = false;
                    if (host_sock_connect(ts, dp->target_addr, dp_htons(tport))) {
                        dp->tcp_probe_sock = ts;
                        dp->tcp_probe_connecting = false;
                        uint8_t treq[12 + 16];
                        wr_u32(treq + 0, DP_WIRE_MAGIC);
                        wr_u16(treq + 4, WMSG_ENUM_REQ);
                        wr_u16(treq + 6, 0);
                        wr_u32(treq + 8, 16);
                        memcpy(treq + 12, app_guid, 16);
                        host_sock_send(ts, treq, (int)sizeof treq);
                        dp->tcp_probe_sent = true;
                    } else if (host_net_error() == 10035) {
                        dp->tcp_probe_sock = ts;
                        dp->tcp_probe_connecting = true;
                    } else {
                        host_sock_close(ts);
                        dp->tcp_probe_done = true;
                    }
                }
            }
        }
    } else if (dp->disc_cli_sock != HOST_SOCK_NONE) {
        uint32_t loopback = 0x0100007fu; /* 127.0.0.1 in network byte order */
        if (opt.lan_test >= 1 && opt.lan_test <= 9) {
            for (int n = 1; n <= 9; n++) {
                int sr = host_sock_sendto(dp->disc_cli_sock, req, (int)sizeof req,
                                          loopback, dp_htons((uint16_t)(DP_LAN_TEST_BASE + n)));
                if (sr < 0)
                    DEBUG("dplay: lan-test sendto :%u failed err=%d", DP_LAN_TEST_BASE + n, host_net_error());
            }
            DEBUG("dplay: sent lan-test UDP probes to 127.0.0.1:%u..%u", DP_LAN_TEST_BASE + 1, DP_LAN_TEST_BASE + 9);
        } else {
            uint16_t nport = dp_htons(default_target_port());
            /* Global broadcast */
            host_sock_sendto(dp->disc_cli_sock, req, (int)sizeof req, 0xffffffffu, nport);
            /* Per-interface subnet broadcasts */
            HostIface ifs[32];
            int nif = host_net_ifaces(ifs, 32);
            for (int i = 0; i < nif; i++) {
                uint32_t bcast = ifs[i].mask != 0xffffffffu ? (ifs[i].addr | ~ifs[i].mask) : 0xffffffffu;
                host_sock_sendto(dp->disc_cli_sock, req, (int)sizeof req, bcast, nport);
            }
            /* Loopback so two instances on the same Mac discover each other on LAN */
            host_sock_sendto(dp->disc_cli_sock, req, (int)sizeof req, loopback, nport);
        }
    }
    dp->last_probe_us = host_time_us();
}

static void dp_close_session(DPInst *dp)
{
    if (dp->open && dp->is_host) {
        host_broadcast_frame(dp, -1, WMSG_SESSION_CLOSED, NULL, 0);
        for (int i = 0; i < DP_MAX_PEERS; i++)
            if (dp->peers[i].active) {
                peer_flush(&dp->peers[i]);
                peer_close(&dp->peers[i]);
            }
    } else if (dp->host_peer.active) {
        peer_flush(&dp->host_peer);
        peer_close(&dp->host_peer);
    }
    if (dp->listen_sock != HOST_SOCK_NONE) {
        host_sock_close(dp->listen_sock);
        dp->listen_sock = HOST_SOCK_NONE;
    }
    if (dp->disc_host_sock != HOST_SOCK_NONE) {
        host_sock_close(dp->disc_host_sock);
        dp->disc_host_sock = HOST_SOCK_NONE;
    }
    for (int i = 0; i < DP_MAX_PLAYERS; i++)
        if (dp->players[i].used)
            dp_free_player(&dp->players[i]);
    while (dp->rx_head) {
        DPMsg *m = dp->rx_head;
        dp->rx_head = m->next;
        msg_free(m);
    }
    dp->rx_tail = NULL;
    dp->rx_count = 0;
    dp->open = false;
    dp->is_host = false;
    dp->session_lost = false;
    dp->join_pending = dp->join_done = false;
    dp->cp_pending = dp->cp_done = false;
    free(dp->cp_data);
    dp->cp_data = NULL;
    dp->cp_data_len = 0;
    if (dp->tx_app_msgs || dp->rx_app_msgs) {
        rt_log("dplay: session stats tx=%u rx=%u app messages", dp->tx_app_msgs, dp->rx_app_msgs);
        dp->tx_app_msgs = dp->rx_app_msgs = 0;
    }
}

static void dp_destroy(DPInst *dp)
{
    dp_close_session(dp);
    dp_stop_tcp_probe(dp);
    if (dp->disc_cli_sock != HOST_SOCK_NONE) {
        host_sock_close(dp->disc_cli_sock);
        dp->disc_cli_sock = HOST_SOCK_NONE;
    }
    free(dp->tcp_probe_rx);
    if (dp->com_obj)
        com_free(dp->com_obj);
    memset(dp, 0, sizeof *dp);
    dp->listen_sock = dp->disc_host_sock = dp->disc_cli_sock = dp->tcp_probe_sock = HOST_SOCK_NONE;
    dp->host_peer.sock = HOST_SOCK_NONE;
    dp_active_count--;
}

static DPInst *dp_of(uint32_t obj)
{
    uint32_t idx = COM_INDEX(obj);
    if (idx >= DP_MAX_INST || !dp_insts[idx].used)
        fatal("dplay: invalid IDirectPlay4A object 0x%08x", obj);
    return &dp_insts[idx];
}

static DPLobbyInst *dpl_of(uint32_t obj)
{
    uint32_t idx = COM_INDEX(obj);
    if (idx >= DP_MAX_LOBBIES || !dpl_insts[idx].used)
        fatal("dplay: invalid IDirectPlayLobby2A object 0x%08x", obj);
    return &dpl_insts[idx];
}

/* ---- Compound address helpers ---- */
static void parse_inet_target(DPInst *dp, const char *str)
{
    dp->has_target = false;
    dp->target_host[0] = 0;
    dp->target_addr = 0;
    dp->target_port = 0;
    if (!str)
        return;
    while (*str && isspace((unsigned char)*str))
        str++;
    if (!*str)
        return;
    char buf[256];
    snprintf(buf, sizeof buf, "%s", str);
    size_t n = strlen(buf);
    while (n > 0 && isspace((unsigned char)buf[n - 1]))
        buf[--n] = 0;
    if (!buf[0])
        return;
    char *colon = strrchr(buf, ':');
    if (colon) {
        *colon = 0;
        unsigned long p = strtoul(colon + 1, NULL, 10);
        if (p >= 1 && p <= 65535)
            dp->target_port = (uint16_t)p;
    }
    if (!buf[0])
        return;
    snprintf(dp->target_host, sizeof dp->target_host, "%s", buf);
    dp->has_target = true;
    if (!dp->target_port)
        dp->target_port = default_target_port();
    if (host_net_resolve(dp->target_host, &dp->target_addr)) {
        rt_log("dplay: Direct-IP target '%s' resolved", dp->target_host);
        DEBUG("dplay: Direct-IP target '%s' -> %u.%u.%u.%u:%u",
              dp->target_host, dp->target_addr & 0xffu, (dp->target_addr >> 8) & 0xffu,
              (dp->target_addr >> 16) & 0xffu, (dp->target_addr >> 24) & 0xffu, dp->target_port);
    } else {
        rt_log("dplay: Direct-IP target '%s' could not be resolved yet", dp->target_host);
    }
}

static void parse_compound_address(DPInst *dp, uint32_t addr)
{
    dp->has_target = false;
    dp->target_host[0] = 0;
    dp->target_addr = 0;
    dp->target_port = 0;
    if (!addr)
        return;
    const uint8_t *p = MEM_PTR(addr);
    /* Scan chunks: each chunk is GUID(16) + DWORD size(4) + data[size].
     * First chunk is usually DPAID_TotalSize telling total byte length. */
    uint32_t total = 0;
    if (!memcmp(p, DPAID_TotalSize_g, 16) && rd_u32(p + 16) == 4u)
        total = rd_u32(p + 20);
    if (total < 20u || total > 4096u)
        total = 4096u;
    uint32_t off = 0;
    uint16_t explicit_port = 0;
    while (off + 20u <= total) {
        const uint8_t *g = p + off;
        uint32_t sz = rd_u32(p + off + 16);
        if (sz > total - (off + 20u))
            break;
        const uint8_t *data = p + off + 20;
        if (!memcmp(g, DPAID_TotalSize_g, 16)) {
            /* handled */
        } else if (!memcmp(g, DPAID_ServiceProvider_g, 16)) {
            /* TCP/IP SP */
        } else if (!memcmp(g, DPAID_INet_g, 16)) {
            char tmp[256];
            size_t copy = sz < sizeof tmp - 1 ? sz : sizeof tmp - 1;
            memcpy(tmp, data, copy);
            tmp[copy] = 0;
            parse_inet_target(dp, tmp);
        } else if (!memcmp(g, DPAID_INetPort_g, 16) && sz >= 2) {
            explicit_port = rd_u16(data);
        } else {
            /* Unknown chunk stops scan if TotalSize wasn't present */
            if (total == 4096u)
                break;
        }
        off += 20u + sz;
    }
    if (explicit_port && dp->has_target)
        dp->target_port = explicit_port;
}

/* ---- Cooperative wait helpers ---- */
typedef struct {
    DPInst *dp;
    HostSock sock;
    int kind; /* 0 = connect, 1 = join_done, 2 = cp_done, 3 = enum_wait */
} DPWaitCtx;

static bool dp_wait_ready(void *vctx)
{
    DPWaitCtx *w = vctx;
    dplay_poll();
    switch (w->kind) {
    case 0: {
        int st = host_sock_poll(w->sock);
        return (st & (HOST_SOCK_WRITE | HOST_SOCK_FAILED)) != 0;
    }
    case 1:
        return w->dp->join_done;
    case 2:
        return w->dp->cp_done;
    case 3:
        if (w->dp->has_target && w->dp->tcp_probe_done)
            return true;
        return false;
    default:
        return true;
    }
}

/* ---- IDirectPlay4A methods ---- */
static void dp_QueryInterface(void)
{
    uint32_t obj = ARG(0), iid = ARG(1), ppv = ARG(2);
    DPInst *dp = dp_of(obj);
    if (!ppv) {
        RET_STD(3, DPERR_INVALIDPARAM);
        return;
    }
    if (guid_is(iid, IID_IUnknown_g) || guid_is(iid, IID_IDirectPlay4A_g) ||
        guid_is(iid, IID_IDirectPlay3A_g) || guid_is(iid, IID_IDirectPlay2A_g)) {
        dp->refs++;
        WD(ppv, obj);
        RET_STD(3, DP_OK);
        return;
    }
    WD(ppv, 0);
    RET_STD(3, E_NOINTERFACE);
}

static void dp_AddRef(void)
{
    DPInst *dp = dp_of(ARG(0));
    RET_STD(1, ++dp->refs);
}

static void dp_Release(void)
{
    DPInst *dp = dp_of(ARG(0));
    uint32_t r = --dp->refs;
    if (!r)
        dp_destroy(dp);
    RET_STD(1, r);
}

static void dp_Close(void)
{
    DPInst *dp = dp_of(ARG(0));
    rt_log("dplay: Close()");
    dp_close_session(dp);
    RET_STD(1, DP_OK);
}

static void dp_CreatePlayer(void)
{
    /* (this, lpidPlayer, lpPlayerName, hEvent, lpData, dwDataSize, dwFlags) */
    DPInst *dp = dp_of(ARG(0));
    uint32_t lpid = ARG(1), lpname = ARG(2), hevent = ARG(3), lpdata = ARG(4), dsize = ARG(5);
    dplay_poll();
    if (!dp->open || dp->session_lost) {
        RET_STD(7, DPERR_NOCONNECTION);
        return;
    }
    char sname[DP_NAME_MAX] = "", lname[DP_NAME_MAX] = "";
    if (lpname) {
        uint32_t ps = RD(lpname + 8);
        uint32_t pl = RD(lpname + 12);
        if (ps) snprintf(sname, sizeof sname, "%s", gstr(ps));
        if (pl) snprintf(lname, sizeof lname, "%s", gstr(pl));
    }
    if (!sname[0] && lname[0])
        snprintf(sname, sizeof sname, "%s", lname);
    if (!lname[0] && sname[0])
        snprintf(lname, sizeof lname, "%s", sname);

    if (dp->is_host) {
        DPPlayer *pl = dp_alloc_player(dp);
        if (!pl) {
            RET_STD(7, DPERR_CANTCREATEPLAYER);
            return;
        }
        pl->id = dp->next_dpid++;
        pl->local = true;
        pl->peer_idx = -1;
        pl->hEvent = hevent;
        snprintf(pl->short_name, sizeof pl->short_name, "%s", sname);
        snprintf(pl->long_name, sizeof pl->long_name, "%s", lname);
        if (lpdata && dsize) {
            pl->remote_data = malloc(dsize);
            if (!pl->remote_data)
                fatal("dplay: out of memory");
            memcpy(pl->remote_data, MEM_PTR(lpdata), dsize);
            pl->remote_data_len = dsize;
        }
        dp_recount_players(dp);
        rt_log("dplay: host CreatePlayer id=%u ('%s', hEvent=0x%x)", pl->id, pl->short_name, hevent);
        dp_notify_local_players_create(dp, pl, pl->id);
        Buf ab = {0};
        buf_u32(&ab, dp->session.current_players);
        ser_player(&ab, pl);
        host_broadcast_frame(dp, -1, WMSG_PLAYER_ADD, ab.data, (uint32_t)ab.len);
        free(ab.data);
        if (lpid)
            WD(lpid, pl->id);
        RET_STD(7, DP_OK);
        return;
    }

    /* Client: ask host for a DPID */
    uint32_t req_id = ++dp->next_req_id;
    dp->cp_pending = true;
    dp->cp_done = false;
    dp->cp_req_id = req_id;
    dp->cp_status = DPERR_TIMEOUT;
    dp->cp_assigned_id = 0;
    dp->cp_hevent = hevent;
    snprintf(dp->cp_short, sizeof dp->cp_short, "%s", sname);
    snprintf(dp->cp_long, sizeof dp->cp_long, "%s", lname);
    free(dp->cp_data);
    dp->cp_data = NULL;
    dp->cp_data_len = 0;
    if (lpdata && dsize) {
        dp->cp_data = malloc(dsize);
        if (!dp->cp_data)
            fatal("dplay: out of memory");
        memcpy(dp->cp_data, MEM_PTR(lpdata), dsize);
        dp->cp_data_len = dsize;
    }

    Buf b = {0};
    buf_u32(&b, req_id);
    buf_str(&b, sname, DP_NAME_MAX);
    buf_str(&b, lname, DP_NAME_MAX);
    buf_u32(&b, lpdata ? dsize : 0u);
    if (lpdata && dsize)
        buf_bytes(&b, MEM_PTR(lpdata), dsize);
    bool sent = peer_send_frame(&dp->host_peer, WMSG_CREATE_PLAYER_REQ, b.data, (uint32_t)b.len);
    free(b.data);
    if (!sent) {
        dp->cp_pending = false;
        free(dp->cp_data);
        dp->cp_data = NULL;
        dp->cp_data_len = 0;
        RET_STD(7, DPERR_SESSIONLOST);
        return;
    }
    DPWaitCtx w = {dp, HOST_SOCK_NONE, 2};
    thread_wait(host_time_us() + 10000000ULL, dp_wait_ready, &w);
    dp->cp_pending = false;
    free(dp->cp_data);
    dp->cp_data = NULL;
    dp->cp_data_len = 0;
    if (!dp->cp_done || dp->cp_status != DP_OK) {
        RET_STD(7, dp->cp_done ? dp->cp_status : DPERR_TIMEOUT);
        return;
    }
    DPPlayer *pl = dp_find_player(dp, dp->cp_assigned_id);
    if (!pl) {
        RET_STD(7, DPERR_CANTCREATEPLAYER);
        return;
    }
    rt_log("dplay: client CreatePlayer id=%u ('%s', hEvent=0x%x)", pl->id, pl->short_name, hevent);
    if (lpid)
        WD(lpid, pl->id);
    if (dp->rx_head)
        dp_signal_events(dp, pl->id);
    RET_STD(7, DP_OK);
}

static void dp_DestroyPlayer(void)
{
    DPInst *dp = dp_of(ARG(0));
    uint32_t dpid = ARG(1);
    dplay_poll();
    DPPlayer *pl = dp_find_player(dp, dpid);
    if (!pl) {
        RET_STD(2, DPERR_INVALIDPLAYER);
        return;
    }
    rt_log("dplay: DestroyPlayer id=%u ('%s')", dpid, pl->short_name);
    if (dp->is_host) {
        DPPlayer copy = *pl;
        copy.remote_data = NULL;
        copy.local_data = NULL;
        dp_free_player(pl);
        dp_recount_players(dp);
        dp_notify_local_players_destroy(dp, &copy, dpid);
        uint8_t pkt[4];
        wr_u32(pkt, dpid);
        host_broadcast_frame(dp, -1, WMSG_PLAYER_DEL, pkt, 4);
    } else {
        dp_free_player(pl);
        dp_recount_players(dp);
        if (dp->host_peer.active) {
            uint8_t pkt[4];
            wr_u32(pkt, dpid);
            peer_send_frame(&dp->host_peer, WMSG_DESTROY_PLAYER, pkt, 4);
        }
    }
    RET_STD(2, DP_OK);
}

static void dp_EnumPlayers(void)
{
    /* (this, lpguidInstance, lpEnumPlayersCallback2, lpContext, dwFlags) */
    DPInst *dp = dp_of(ARG(0));
    uint32_t cb = ARG(2), ctx = ARG(3), flags = ARG(4);
    dplay_poll();
    if (!cb) {
        RET_STD(5, DPERR_INVALIDPARAM);
        return;
    }
    uint32_t scratch = guest_alloc(512);
    for (int i = 0; i < DP_MAX_PLAYERS; i++) {
        DPPlayer *pl = &dp->players[i];
        if (!pl->used)
            continue;
        if ((flags & DPENUMPLAYERS_LOCAL) && !pl->local)
            continue;
        if ((flags & DPENUMPLAYERS_REMOTE) && pl->local)
            continue;
        uint32_t p_short = scratch + 16u;
        uint32_t p_long = scratch + 16u + DP_NAME_MAX;
        gstrcpy(p_short, pl->short_name);
        gstrcpy(p_long, pl->long_name);
        WD(scratch + 0, 16u);
        WD(scratch + 4, 0u);
        WD(scratch + 8, p_short);
        WD(scratch + 12, p_long);
        uint32_t pflags = pl->local ? DPENUMPLAYERS_LOCAL : DPENUMPLAYERS_REMOTE;
        /* stdcall: (dpId, dwPlayerType, lpName, dwFlags, lpContext) */
        PUSH32(ctx);
        PUSH32(pflags);
        PUSH32(scratch);
        PUSH32(DPPLAYERTYPE_PLAYER);
        PUSH32(pl->id);
        if (!guest_call(cb)) {
            guest_free(scratch);
            return;
        }
        if (!EAX)
            break;
    }
    guest_free(scratch);
    RET_STD(5, DP_OK);
}

static void dp_EnumSessions(void)
{
    /* (this, lpsd, dwTimeout, lpEnumSessionsCallback2, lpContext, dwFlags) */
    DPInst *dp = dp_of(ARG(0));
    uint32_t lpsd = ARG(1), timeout = ARG(2), cb = ARG(3), ctx = ARG(4), flags = ARG(5);
    if (flags & DPENUMSESSIONS_STOPASYNC) {
        dp_stop_tcp_probe(dp);
        RET_STD(6, DP_OK);
        return;
    }
    if (!cb) {
        RET_STD(6, DPERR_INVALIDPARAM);
        return;
    }
    uint8_t want_app[16] = {0};
    if (lpsd)
        memcpy(want_app, MEM_PTR(lpsd + 0x18), 16);
    DEBUG("dplay: EnumSessions(flags=0x%x, timeout=%u, has_target=%d)", flags, timeout, dp->has_target);

    bool async = (flags & DPENUMSESSIONS_ASYNC) != 0;
    uint64_t now = host_time_us();

    if (async) {
        for (int i = 0; i < DP_MAX_DISCOVERED; i++)
            if (dp->discovered[i].used && now - dp->discovered[i].last_seen_us > 5000000ULL)
                dp->discovered[i].used = false;
        if (now - dp->last_probe_us >= 350000ULL)
            dp_send_discovery_probes(dp, want_app);
        dplay_poll();
    } else {
        /* Expire stale entries older than 6 seconds */
        for (int i = 0; i < DP_MAX_DISCOVERED; i++)
            if (dp->discovered[i].used && now - dp->discovered[i].last_seen_us > 6000000ULL)
                dp->discovered[i].used = false;
        dp_stop_tcp_probe(dp);
        dp_send_discovery_probes(dp, want_app);
        uint64_t wait_us = timeout ? (uint64_t)timeout * 1000ULL : (dp->has_target ? 1200000ULL : 450000ULL);
        if (wait_us > 2500000ULL)
            wait_us = 2500000ULL;
        uint64_t end = host_time_us() + wait_us;
        bool resent = false;
        DPWaitCtx w = {dp, HOST_SOCK_NONE, 3};
        while (host_time_us() < end) {
            uint64_t t = host_time_us();
            if (!resent && t - dp->last_probe_us >= 150000ULL) {
                resent = true;
                dp_send_discovery_probes(dp, want_app);
            }
            if (dp_wait_ready(&w))
                break;
            uint64_t step = t + 20000ULL;
            thread_wait(step < end ? step : end, dp_wait_ready, &w);
        }
        dplay_poll();
    }

    if (!dp_sd_ring)
        dp_sd_ring = guest_alloc(DP_SD_RING_SLOTS * DP_SD_SLOT_SIZE);
    uint32_t tout_ptr = guest_alloc(4);
    WD(tout_ptr, timeout ? timeout : 500u);

    bool stopped = false;
    for (int i = 0; i < DP_MAX_DISCOVERED; i++) {
        DPDiscovered *d = &dp->discovered[i];
        if (!d->used)
            continue;
        if (!guid_is_zero(want_app) && memcmp(want_app, d->info.guid_app, 16) != 0)
            continue;
        if (flags & DPENUMSESSIONS_AVAILABLE) {
            if (d->info.flags & (DPSESSION_JOINDISABLED | DPSESSION_NEWPLAYERSDISABLED))
                continue;
            if (d->info.max_players > 0 && d->info.current_players >= d->info.max_players)
                continue;
        }
        uint32_t sd_addr = dp_sd_ring + (dp_sd_ring_idx++ % DP_SD_RING_SLOTS) * DP_SD_SLOT_SIZE;
        pack_guest_sess(sd_addr, DP_SD_SLOT_SIZE, &d->info);
        /* stdcall: (lpThisSD, lpdwTimeOut, dwFlags, lpContext) */
        PUSH32(ctx);
        PUSH32(0u);
        PUSH32(tout_ptr);
        PUSH32(sd_addr);
        if (!guest_call(cb)) {
            guest_free(tout_ptr);
            return;
        }
        if (!EAX) {
            stopped = true;
            break;
        }
    }

    if (!async && !stopped) {
        PUSH32(ctx);
        PUSH32(DPESC_TIMEDOUT);
        PUSH32(tout_ptr);
        PUSH32(0u);
        if (!guest_call(cb)) {
            guest_free(tout_ptr);
            return;
        }
    }
    guest_free(tout_ptr);
    RET_STD(6, DP_OK);
}

static void dp_GetCaps(void)
{
    /* (this, lpDPCaps, dwFlags) */
    DPInst *dp = dp_of(ARG(0));
    uint32_t caps = ARG(1);
    if (!caps || RD(caps) < 40u) {
        RET_STD(3, DPERR_INVALIDPARAM);
        return;
    }
    uint32_t fl = DPCAPS_GUARANTEEDSUPPORTED | DPCAPS_GUARANTEEDOPTIMIZED | DPCAPS_ASYNCSUPPORTED;
    if (dp->open && dp->is_host)
        fl |= DPCAPS_ISHOST;
    WD(caps + 0x00, 40u);
    WD(caps + 0x04, fl);
    WD(caps + 0x08, 65536u);   /* dwMaxBufferSize */
    WD(caps + 0x0c, 0u);       /* dwMaxQueueSize */
    WD(caps + 0x10, DP_MAX_PLAYERS);
    WD(caps + 0x14, 1000000u); /* dwHundredBaud (100 Mbps) */
    WD(caps + 0x18, 10u);      /* dwLatency (ms) */
    WD(caps + 0x1c, DP_MAX_PLAYERS);
    WD(caps + 0x20, 20u);      /* dwHeaderLength */
    WD(caps + 0x24, 5000u);    /* dwTimeout */
    RET_STD(3, DP_OK);
}

static void dp_GetMessageCount(void)
{
    /* (this, idPlayer, lpdwCount) */
    DPInst *dp = dp_of(ARG(0));
    uint32_t pid = ARG(1), out = ARG(2);
    dplay_poll();
    if (!out) {
        RET_STD(3, DPERR_INVALIDPARAM);
        return;
    }
    uint32_t n = 0;
    for (DPMsg *m = dp->rx_head; m; m = m->next)
        if (pid == 0 || m->to == pid || m->to == DPID_ALLPLAYERS)
            n++;
    WD(out, n);
    RET_STD(3, DP_OK);
}

static void dp_GetPlayerData(void)
{
    /* (this, idPlayer, lpData, lpdwDataSize, dwFlags) */
    DPInst *dp = dp_of(ARG(0));
    uint32_t pid = ARG(1), dst = ARG(2), psz = ARG(3), flags = ARG(4);
    dplay_poll();
    if (!psz) {
        RET_STD(5, DPERR_INVALIDPARAM);
        return;
    }
    DPPlayer *pl = dp_find_player(dp, pid);
    if (!pl) {
        RET_STD(5, DPERR_INVALIDPLAYER);
        return;
    }
    bool local = (flags & DPSET_LOCAL) != 0;
    const uint8_t *src = local ? pl->local_data : pl->remote_data;
    uint32_t slen = local ? pl->local_data_len : pl->remote_data_len;
    uint32_t avail = RD(psz);
    WD(psz, slen);
    if (slen > 0 && (!dst || avail < slen)) {
        RET_STD(5, DPERR_BUFFERTOOSMALL);
        return;
    }
    if (slen > 0 && src)
        memcpy(MEM_PTR(dst), src, slen);
    RET_STD(5, DP_OK);
}

static void dp_GetSessionDesc(void)
{
    /* (this, lpData, lpdwDataSize) */
    DPInst *dp = dp_of(ARG(0));
    uint32_t dst = ARG(1), psz = ARG(2);
    dplay_poll();
    if (!dp->open) {
        RET_STD(3, DPERR_NOCONNECTION);
        return;
    }
    if (!psz) {
        RET_STD(3, DPERR_INVALIDPARAM);
        return;
    }
    uint32_t avail = RD(psz);
    uint32_t need = pack_guest_sess(dst, avail, &dp->session);
    WD(psz, need);
    if (!dst || avail < need) {
        RET_STD(3, DPERR_BUFFERTOOSMALL);
        return;
    }
    RET_STD(3, DP_OK);
}

static void dp_Open(void)
{
    /* (this, lpsd, dwFlags) */
    DPInst *dp = dp_of(ARG(0));
    uint32_t lpsd = ARG(1), flags = ARG(2);
    ensure_net_ready();
    if (!lpsd) {
        RET_STD(3, DPERR_INVALIDPARAM);
        return;
    }
    if (dp->open)
        dp_close_session(dp);

    DPSessInfo req;
    read_guest_sess(lpsd, &req);

    if (flags & DPOPEN_CREATE) {
        if (guid_is_zero(req.guid_instance)) {
            guid_generate(req.guid_instance);
            memcpy(MEM_PTR(lpsd + 0x08), req.guid_instance, 16);
        }
        uint16_t port = configured_port();
        uint32_t bind_addr = (opt.lan_test >= 1 && opt.lan_test <= 9) ? 0x0100007fu : 0u;

        HostSock ls = host_sock_open(true);
        if (ls == HOST_SOCK_NONE) {
            RET_STD(3, DPERR_CANTCREATESESSION);
            return;
        }
        if (!host_sock_bind(ls, bind_addr, dp_htons(port), true) || !host_sock_listen(ls, 16)) {
            rt_log("dplay: failed to bind TCP port %u (err=%d)", port, host_net_error());
            host_sock_close(ls);
            RET_STD(3, DPERR_CANTCREATESESSION);
            return;
        }
        HostSock ds = host_sock_open(false);
        if (ds != HOST_SOCK_NONE) {
            if (!host_sock_bind(ds, bind_addr, dp_htons(port), true)) {
                rt_log("dplay: warning: UDP discovery bind on port %u failed (err=%d)", port, host_net_error());
                host_sock_close(ds);
                ds = HOST_SOCK_NONE;
            }
        }
        dp->listen_sock = ls;
        dp->disc_host_sock = ds;
        dp->host_port = port;
        dp->session = req;
        dp->session.current_players = 0;
        dp->next_dpid = 1;
        dp->open = true;
        dp->is_host = true;
        dp->session_lost = false;
        rt_log("dplay: hosting session '%s' on %s:%u (max=%u)",
               dp->session.name, bind_addr ? "127.0.0.1" : "0.0.0.0", port, dp->session.max_players);
        RET_STD(3, DP_OK);
        return;
    }

    if (flags & DPOPEN_JOIN) {
        uint32_t host_addr = 0;
        uint16_t host_port = 0;
        DPDiscovered *disc = dp_find_discovered(dp, req.guid_instance);
        if (disc) {
            host_addr = disc->host_addr;
            host_port = disc->host_port;
        } else if (dp->has_target) {
            if (!dp->target_addr && dp->target_host[0])
                host_net_resolve(dp->target_host, &dp->target_addr);
            host_addr = dp->target_addr;
            host_port = dp->target_port ? dp->target_port : default_target_port();
        }
        if (!host_addr || !host_port) {
            rt_log("dplay: Open(JOIN) failed: session not discovered and no Direct-IP target");
            RET_STD(3, DPERR_NOSESSIONS);
            return;
        }
        HostSock cs = host_sock_open(true);
        if (cs == HOST_SOCK_NONE) {
            RET_STD(3, DPERR_NOCONNECTION);
            return;
        }
        host_sock_option(cs, 6, 1, 1); /* TCP_NODELAY */
        rt_log("dplay: joining session");
        DEBUG("dplay: joining session at %u.%u.%u.%u:%u",
              host_addr & 0xffu, (host_addr >> 8) & 0xffu,
              (host_addr >> 16) & 0xffu, (host_addr >> 24) & 0xffu, host_port);
        if (!host_sock_connect(cs, host_addr, dp_htons(host_port))) {
            if (host_net_error() != 10035) {
                host_sock_close(cs);
                RET_STD(3, DPERR_NOCONNECTION);
                return;
            }
            DPWaitCtx cw = {dp, cs, 0};
            if (!thread_wait(host_time_us() + 10000000ULL, dp_wait_ready, &cw) || host_sock_error(cs) != 0) {
                rt_log("dplay: TCP connect timed out or refused (err=%d)", host_sock_error(cs));
                host_sock_close(cs);
                RET_STD(3, DPERR_NOCONNECTION);
                return;
            }
        }
        peer_init(&dp->host_peer);
        dp->host_peer.active = true;
        dp->host_peer.joined = true;
        dp->host_peer.sock = cs;
        dp->host_peer.addr = host_addr;
        dp->host_peer.port = host_port;

        dp->join_pending = true;
        dp->join_done = false;
        dp->join_status = DPERR_TIMEOUT;

        Buf b = {0};
        buf_bytes(&b, req.guid_instance, 16);
        buf_bytes(&b, req.guid_app, 16);
        buf_str(&b, req.password, DP_PASS_MAX);
        bool sent = peer_send_frame(&dp->host_peer, WMSG_JOIN_REQ, b.data, (uint32_t)b.len);
        free(b.data);
        if (!sent) {
            dp->join_pending = false;
            peer_close(&dp->host_peer);
            RET_STD(3, DPERR_NOCONNECTION);
            return;
        }
        DPWaitCtx jw = {dp, HOST_SOCK_NONE, 1};
        thread_wait(host_time_us() + 10000000ULL, dp_wait_ready, &jw);
        dp->join_pending = false;
        if (!dp->join_done || dp->join_status != DP_OK) {
            uint32_t err = dp->join_done ? dp->join_status : DPERR_TIMEOUT;
            rt_log("dplay: join rejected/failed (0x%08x)", err);
            dp_close_session(dp);
            RET_STD(3, err);
            return;
        }
        dp->open = true;
        dp->is_host = false;
        dp->session_lost = false;
        /* Update caller's DPSESSIONDESC2 with live instance GUID & player count */
        memcpy(MEM_PTR(lpsd + 0x08), dp->session.guid_instance, 16);
        WD(lpsd + 0x2c, dp->session.current_players);
        rt_log("dplay: joined session '%s' (%u existing players)", dp->session.name, dp->session.current_players);
        RET_STD(3, DP_OK);
        return;
    }

    RET_STD(3, DPERR_INVALIDFLAGS);
}

/* Computes exact guest size of a system message and optionally writes it into dst_va. */
static uint32_t serialize_sys_msg(const DPMsg *m, uint32_t dst_va, uint32_t cap)
{
    switch (m->sys_type) {
    case DPSYS_CREATEPLAYERORGROUP: {
        uint32_t sl = (uint32_t)strlen(m->sys_short) + 1u;
        uint32_t ll = (uint32_t)strlen(m->sys_long) + 1u;
        uint32_t need = 0x30u + sl + ll + m->sys_data_len;
        if (!dst_va || cap < need)
            return need;
        memset(MEM_PTR(dst_va), 0, 0x30);
        uint32_t p_short = dst_va + 0x30u;
        uint32_t p_long = p_short + sl;
        uint32_t p_data = p_long + ll;
        WD(dst_va + 0x00, DPSYS_CREATEPLAYERORGROUP);
        WD(dst_va + 0x04, DPPLAYERTYPE_PLAYER);
        WD(dst_va + 0x08, m->sys_dpid);
        WD(dst_va + 0x0c, m->sys_cur_players);
        WD(dst_va + 0x10, m->sys_data_len ? p_data : 0u);
        WD(dst_va + 0x14, m->sys_data_len);
        /* DPNAME at +0x18 */
        WD(dst_va + 0x18, 16u);
        WD(dst_va + 0x1c, 0u);
        WD(dst_va + 0x20, p_short);
        WD(dst_va + 0x24, p_long);
        WD(dst_va + 0x28, 0u);
        WD(dst_va + 0x2c, 0u);
        memcpy(MEM_PTR(p_short), m->sys_short, sl);
        memcpy(MEM_PTR(p_long), m->sys_long, ll);
        if (m->sys_data_len && m->sys_data)
            memcpy(MEM_PTR(p_data), m->sys_data, m->sys_data_len);
        return need;
    }
    case DPSYS_DESTROYPLAYERORGROUP: {
        uint32_t sl = (uint32_t)strlen(m->sys_short) + 1u;
        uint32_t ll = (uint32_t)strlen(m->sys_long) + 1u;
        uint32_t need = 0x34u + sl + ll + m->sys_data_len;
        if (!dst_va || cap < need)
            return need;
        memset(MEM_PTR(dst_va), 0, 0x34);
        uint32_t p_short = dst_va + 0x34u;
        uint32_t p_long = p_short + sl;
        uint32_t p_data = p_long + ll;
        WD(dst_va + 0x00, DPSYS_DESTROYPLAYERORGROUP);
        WD(dst_va + 0x04, DPPLAYERTYPE_PLAYER);
        WD(dst_va + 0x08, m->sys_dpid);
        WD(dst_va + 0x0c, 0u);
        WD(dst_va + 0x10, 0u);
        WD(dst_va + 0x14, m->sys_data_len ? p_data : 0u);
        WD(dst_va + 0x18, m->sys_data_len);
        /* DPNAME at +0x1c */
        WD(dst_va + 0x1c, 16u);
        WD(dst_va + 0x20, 0u);
        WD(dst_va + 0x24, p_short);
        WD(dst_va + 0x28, p_long);
        WD(dst_va + 0x2c, 0u);
        WD(dst_va + 0x30, 0u);
        memcpy(MEM_PTR(p_short), m->sys_short, sl);
        memcpy(MEM_PTR(p_long), m->sys_long, ll);
        if (m->sys_data_len && m->sys_data)
            memcpy(MEM_PTR(p_data), m->sys_data, m->sys_data_len);
        return need;
    }
    case DPSYS_SETPLAYERORGROUPDATA: {
        uint32_t need = 0x14u + m->sys_data_len;
        if (!dst_va || cap < need)
            return need;
        uint32_t p_data = dst_va + 0x14u;
        WD(dst_va + 0x00, DPSYS_SETPLAYERORGROUPDATA);
        WD(dst_va + 0x04, DPPLAYERTYPE_PLAYER);
        WD(dst_va + 0x08, m->sys_dpid);
        WD(dst_va + 0x0c, m->sys_data_len ? p_data : 0u);
        WD(dst_va + 0x10, m->sys_data_len);
        if (m->sys_data_len && m->sys_data)
            memcpy(MEM_PTR(p_data), m->sys_data, m->sys_data_len);
        return need;
    }
    case DPSYS_SETSESSIONDESC: {
        uint32_t need = 4u + pack_guest_sess(0, 0, &m->sys_desc);
        if (!dst_va || cap < need)
            return need;
        WD(dst_va + 0x00, DPSYS_SETSESSIONDESC);
        pack_guest_sess(dst_va + 4u, cap - 4u, &m->sys_desc);
        return need;
    }
    default: /* DPSYS_SESSIONLOST, DPSYS_HOST */
        if (dst_va && cap >= 4u)
            WD(dst_va + 0x00, m->sys_type);
        return 4u;
    }
}

static void dp_Receive(void)
{
    /* (this, lpidFrom, lpidTo, dwFlags, lpData, lpdwDataSize) */
    DPInst *dp = dp_of(ARG(0));
    uint32_t pfrom = ARG(1), pto = ARG(2), flags = ARG(3), lpdata = ARG(4), psz = ARG(5);
    dplay_poll();
    if (!psz) {
        RET_STD(6, DPERR_INVALIDPARAM);
        return;
    }
    uint32_t want_from = pfrom ? RD(pfrom) : 0;
    uint32_t want_to = pto ? RD(pto) : 0;

    DPMsg *prev = NULL, *m = dp->rx_head;
    while (m) {
        bool ok = true;
        if ((flags & DPRECEIVE_TOPLAYER) && m->to != want_to && m->to != DPID_ALLPLAYERS)
            ok = false;
        if ((flags & DPRECEIVE_FROMPLAYER) && m->from != want_from)
            ok = false;
        if (ok)
            break;
        prev = m;
        m = m->next;
    }
    if (!m) {
        RET_STD(6, DPERR_NOMESSAGES);
        return;
    }

    uint32_t avail = RD(psz);
    uint32_t need = m->is_sys ? serialize_sys_msg(m, 0, 0) : m->payload_len;
    WD(psz, need);
    if (need > 0 && (!lpdata || avail < need)) {
        RET_STD(6, DPERR_BUFFERTOOSMALL);
        return;
    }
    if (m->is_sys)
        serialize_sys_msg(m, lpdata, avail);
    else {
        if (need > 0 && m->payload)
            memcpy(MEM_PTR(lpdata), m->payload, need);
        dp->rx_app_msgs++;
    }

    if (pfrom)
        WD(pfrom, m->from);
    if (pto)
        WD(pto, m->to);

    if (!(flags & DPRECEIVE_PEEK)) {
        if (prev)
            prev->next = m->next;
        else
            dp->rx_head = m->next;
        if (dp->rx_tail == m)
            dp->rx_tail = prev;
        dp->rx_count--;
        msg_free(m);
        /* Keep local player event signaled if more messages remain queued */
        if (dp->rx_head)
            dp_signal_events(dp, dp->rx_head->to);
    }
    RET_STD(6, DP_OK);
}

static void dp_Send(void)
{
    /* (this, idFrom, idTo, dwFlags, lpData, dwDataSize) */
    DPInst *dp = dp_of(ARG(0));
    uint32_t id_from = ARG(1), id_to = ARG(2), flags = ARG(3), lpdata = ARG(4), dsize = ARG(5);
    dplay_poll();
    if (!dp->open || dp->session_lost) {
        RET_STD(6, DPERR_SESSIONLOST);
        return;
    }
    if (dsize > DP_WIRE_MAX_LEN - 32u) {
        RET_STD(6, DPERR_INVALIDPARAM);
        return;
    }
    const uint8_t *payload = (lpdata && dsize) ? MEM_PTR(lpdata) : NULL;
    dp->tx_app_msgs++;

    if (id_to == DPID_ALLPLAYERS) {
        for (int i = 0; i < DP_MAX_PLAYERS; i++) {
            DPPlayer *lp = &dp->players[i];
            if (lp->used && lp->local && lp->id != id_from)
                dp_enqueue_app(dp, id_from, lp->id, payload, dsize);
        }
        Buf b = {0};
        buf_u32(&b, id_from);
        buf_u32(&b, DPID_ALLPLAYERS);
        buf_u32(&b, flags);
        buf_u32(&b, dsize);
        if (dsize && payload)
            buf_bytes(&b, payload, dsize);
        if (dp->is_host)
            host_broadcast_frame(dp, -1, WMSG_APP_MSG, b.data, (uint32_t)b.len);
        else if (dp->host_peer.active)
            peer_send_frame(&dp->host_peer, WMSG_APP_MSG, b.data, (uint32_t)b.len);
        free(b.data);
        RET_STD(6, DP_OK);
        return;
    }

    DPPlayer *dst = dp_find_player(dp, id_to);
    if (!dst) {
        RET_STD(6, DPERR_PLAYERLOST);
        return;
    }
    if (dst->local) {
        dp_enqueue_app(dp, id_from, dst->id, payload, dsize);
        RET_STD(6, DP_OK);
        return;
    }
    Buf b = {0};
    buf_u32(&b, id_from);
    buf_u32(&b, id_to);
    buf_u32(&b, flags);
    buf_u32(&b, dsize);
    if (dsize && payload)
        buf_bytes(&b, payload, dsize);
    bool ok = false;
    if (dp->is_host) {
        if (dst->peer_idx >= 0 && dst->peer_idx < DP_MAX_PEERS && dp->peers[dst->peer_idx].joined)
            ok = peer_send_frame(&dp->peers[dst->peer_idx], WMSG_APP_MSG, b.data, (uint32_t)b.len);
    } else if (dp->host_peer.active) {
        ok = peer_send_frame(&dp->host_peer, WMSG_APP_MSG, b.data, (uint32_t)b.len);
    }
    free(b.data);
    RET_STD(6, ok ? DP_OK : DPERR_PLAYERLOST);
}

static void dp_SetPlayerData(void)
{
    /* (this, idPlayer, lpData, dwDataSize, dwFlags) */
    DPInst *dp = dp_of(ARG(0));
    uint32_t pid = ARG(1), lpdata = ARG(2), dsize = ARG(3), flags = ARG(4);
    dplay_poll();
    DPPlayer *pl = dp_find_player(dp, pid);
    if (!pl) {
        RET_STD(5, DPERR_INVALIDPLAYER);
        return;
    }
    const uint8_t *src = (lpdata && dsize) ? MEM_PTR(lpdata) : NULL;
    if (flags & DPSET_LOCAL) {
        free(pl->local_data);
        pl->local_data = NULL;
        pl->local_data_len = 0;
        if (dsize && src) {
            pl->local_data = malloc(dsize);
            if (!pl->local_data)
                fatal("dplay: out of memory");
            memcpy(pl->local_data, src, dsize);
            pl->local_data_len = dsize;
        }
        RET_STD(5, DP_OK);
        return;
    }
    free(pl->remote_data);
    pl->remote_data = NULL;
    pl->remote_data_len = 0;
    if (dsize && src) {
        pl->remote_data = malloc(dsize);
        if (!pl->remote_data)
            fatal("dplay: out of memory");
        memcpy(pl->remote_data, src, dsize);
        pl->remote_data_len = dsize;
    }
    dp_notify_local_players_data(dp, pid, src, dsize, pid);
    Buf b = {0};
    buf_u32(&b, pid);
    buf_u32(&b, dsize);
    if (dsize && src)
        buf_bytes(&b, src, dsize);
    if (dp->is_host)
        host_broadcast_frame(dp, -1, WMSG_PLAYER_DATA, b.data, (uint32_t)b.len);
    else if (dp->host_peer.active)
        peer_send_frame(&dp->host_peer, WMSG_PLAYER_DATA, b.data, (uint32_t)b.len);
    free(b.data);
    RET_STD(5, DP_OK);
}

static void dp_SetSessionDesc(void)
{
    /* (this, lpSessionDesc, dwFlags) */
    DPInst *dp = dp_of(ARG(0));
    uint32_t lpsd = ARG(1);
    dplay_poll();
    if (!dp->open || !dp->is_host) {
        RET_STD(3, DPERR_ACCESSDENIED);
        return;
    }
    if (!lpsd) {
        RET_STD(3, DPERR_INVALIDPARAM);
        return;
    }
    DPSessInfo upd;
    read_guest_sess(lpsd, &upd);
    /* Preserve instance GUID, app GUID, and current player count if omitted */
    if (guid_is_zero(upd.guid_instance))
        memcpy(upd.guid_instance, dp->session.guid_instance, 16);
    if (guid_is_zero(upd.guid_app))
        memcpy(upd.guid_app, dp->session.guid_app, 16);
    upd.current_players = dp->session.current_players;
    dp->session = upd;
    Buf b = {0};
    ser_sess_public(&b, &dp->session);
    host_broadcast_frame(dp, -1, WMSG_SESSION_DESC, b.data, (uint32_t)b.len);
    free(b.data);
    RET_STD(3, DP_OK);
}

static void dp_EnumConnections(void)
{
    /* (this, lpguidApplication, lpEnumCallback, lpContext, dwFlags) */
    (void)dp_of(ARG(0));
    uint32_t cb = ARG(2), ctx = ARG(3);
    if (!cb) {
        RET_STD(5, DPERR_INVALIDPARAM);
        return;
    }
    /* Build compound address: TotalSize + ServiceProvider(TCPIP) + INet("") */
    uint8_t blob[24 + 36 + 21];
    uint32_t total = sizeof blob;
    uint32_t off = 0;
    memcpy(blob + off, DPAID_TotalSize_g, 16); wr_u32(blob + off + 16, 4); wr_u32(blob + off + 20, total); off += 24;
    memcpy(blob + off, DPAID_ServiceProvider_g, 16); wr_u32(blob + off + 16, 16); memcpy(blob + off + 20, DPSPGUID_TCPIP_g, 16); off += 36;
    memcpy(blob + off, DPAID_INet_g, 16); wr_u32(blob + off + 16, 1); blob[off + 20] = 0; off += 21;

    uint32_t scratch = guest_alloc(512);
    uint32_t p_guid = scratch + 0;
    uint32_t p_conn = scratch + 16;
    uint32_t p_dpname = scratch + 128;
    uint32_t p_str = scratch + 144;
    memcpy(MEM_PTR(p_guid), DPSPGUID_TCPIP_g, 16);
    memcpy(MEM_PTR(p_conn), blob, off);
    gstrcpy(p_str, "Internet TCP/IP Connection For DirectPlay");
    WD(p_dpname + 0, 16u);
    WD(p_dpname + 4, 0u);
    WD(p_dpname + 8, p_str);
    WD(p_dpname + 12, p_str);

    /* stdcall: (lpguidSP, lpConnection, dwConnectionSize, lpName, dwFlags, lpContext) */
    PUSH32(ctx);
    PUSH32(0u);
    PUSH32(p_dpname);
    PUSH32(off);
    PUSH32(p_conn);
    PUSH32(p_guid);
    if (!guest_call(cb)) {
        guest_free(scratch);
        return;
    }
    guest_free(scratch);
    RET_STD(5, DP_OK);
}

static void dp_InitializeConnection(void)
{
    /* (this, lpConnection, dwFlags) */
    DPInst *dp = dp_of(ARG(0));
    uint32_t conn = ARG(1);
    ensure_net_ready();
    if (dp->open)
        dp_close_session(dp);
    parse_compound_address(dp, conn);
    dp->conn_inited = true;
    rt_log("dplay: InitializeConnection(%s)", dp->has_target ? dp->target_host : "LAN broadcast");
    RET_STD(3, DP_OK);
}

static void dp_GetPlayerName(void)
{
    /* (this, idPlayer, lpData, lpdwDataSize) */
    DPInst *dp = dp_of(ARG(0));
    uint32_t pid = ARG(1), dst = ARG(2), psz = ARG(3);
    if (!psz) {
        RET_STD(4, DPERR_INVALIDPARAM);
        return;
    }
    DPPlayer *pl = dp_find_player(dp, pid);
    if (!pl) {
        RET_STD(4, DPERR_INVALIDPLAYER);
        return;
    }
    uint32_t sl = (uint32_t)strlen(pl->short_name) + 1u;
    uint32_t ll = (uint32_t)strlen(pl->long_name) + 1u;
    uint32_t need = 16u + sl + ll;
    uint32_t avail = RD(psz);
    WD(psz, need);
    if (!dst || avail < need) {
        RET_STD(4, DPERR_BUFFERTOOSMALL);
        return;
    }
    uint32_t p_short = dst + 16u, p_long = p_short + sl;
    WD(dst + 0, 16u);
    WD(dst + 4, 0u);
    WD(dst + 8, p_short);
    WD(dst + 12, p_long);
    memcpy(MEM_PTR(p_short), pl->short_name, sl);
    memcpy(MEM_PTR(p_long), pl->long_name, ll);
    RET_STD(4, DP_OK);
}

static void dp_GetPlayerCaps(void)
{
    /* (this, idPlayer, lpPlayerCaps, dwFlags) */
    DPInst *dp = dp_of(ARG(0));
    uint32_t caps = ARG(2);
    if (!caps || RD(caps) < 40u) {
        RET_STD(4, DPERR_INVALIDPARAM);
        return;
    }
    uint32_t fl = DPCAPS_GUARANTEEDSUPPORTED | DPCAPS_GUARANTEEDOPTIMIZED | DPCAPS_ASYNCSUPPORTED;
    if (dp->open && dp->is_host)
        fl |= DPCAPS_ISHOST;
    WD(caps + 0x00, 40u);
    WD(caps + 0x04, fl);
    WD(caps + 0x08, 65536u);
    WD(caps + 0x0c, 0u);
    WD(caps + 0x10, DP_MAX_PLAYERS);
    WD(caps + 0x14, 1000000u);
    WD(caps + 0x18, 10u);
    WD(caps + 0x1c, DP_MAX_PLAYERS);
    WD(caps + 0x20, 20u);
    WD(caps + 0x24, 5000u);
    RET_STD(4, DP_OK);
}

static void dp_stub2(void) { RET_STD(2, DPERR_UNSUPPORTED); }
static void dp_stub3(void) { RET_STD(3, DPERR_UNSUPPORTED); }
static void dp_stub4(void) { RET_STD(4, DPERR_UNSUPPORTED); }
static void dp_stub5(void) { RET_STD(5, DPERR_UNSUPPORTED); }
static void dp_stub6(void) { RET_STD(6, DPERR_UNSUPPORTED); }
static void dp_stub7(void) { RET_STD(7, DPERR_UNSUPPORTED); }
static void dp_stub10(void) { RET_STD(10, DPERR_UNSUPPORTED); }

static const char *const dp4_methods[] = {
    "QueryInterface", "AddRef", "Release",
    "AddPlayerToGroup", "Close", "CreateGroup", "CreatePlayer",
    "DeletePlayerFromGroup", "DestroyGroup", "DestroyPlayer",
    "EnumGroupPlayers", "EnumGroups", "EnumPlayers", "EnumSessions",
    "GetCaps", "GetGroupData", "GetGroupName", "GetMessageCount",
    "GetPlayerAddress", "GetPlayerCaps", "GetPlayerData", "GetPlayerName",
    "GetSessionDesc", "Initialize", "Open", "Receive", "Send",
    "SetGroupData", "SetGroupName", "SetPlayerData", "SetPlayerName",
    "SetSessionDesc",
    "AddGroupToGroup", "CreateGroupInGroup", "DeleteGroupFromGroup",
    "EnumConnections", "EnumGroupsInGroup", "GetGroupConnectionSettings",
    "InitializeConnection", "SecureOpen", "SendChatMessage",
    "SetGroupConnectionSettings", "StartSession",
    "GetGroupFlags", "GetGroupParent", "GetPlayerAccount", "GetPlayerFlags",
    "GetGroupOwner", "SetGroupOwner", "SendEx", "GetMessageQueue",
    "CancelMessage", "CancelPriority",
    NULL,
};

uint32_t dplay_create_dp4(uint32_t iid)
{
    if (iid && !guid_is(iid, IID_IUnknown_g) && !guid_is(iid, IID_IDirectPlay4A_g) &&
        !guid_is(iid, IID_IDirectPlay3A_g) && !guid_is(iid, IID_IDirectPlay2A_g))
        return 0;
    ensure_net_ready();
    int slot = -1;
    for (int i = 0; i < DP_MAX_INST; i++)
        if (!dp_insts[i].used) {
            slot = i;
            break;
        }
    if (slot < 0)
        fatal("dplay: too many IDirectPlay4A instances");
    DPInst *dp = &dp_insts[slot];
    memset(dp, 0, sizeof *dp);
    dp->used = true;
    dp->refs = 1;
    dp->listen_sock = dp->disc_host_sock = dp->disc_cli_sock = dp->tcp_probe_sock = HOST_SOCK_NONE;
    dp->host_peer.sock = HOST_SOCK_NONE;
    for (int i = 0; i < DP_MAX_PEERS; i++)
        dp->peers[i].sock = HOST_SOCK_NONE;
    uint32_t vt = com_vtable("dplayx", "IDirectPlay4A", dp4_methods);
    dp->com_obj = com_new(vt, (uint32_t)slot);
    dp_active_count++;
    rt_log("dplay: created IDirectPlay4A instance %d (obj=0x%08x)", slot, dp->com_obj);
    return dp->com_obj;
}

/* ---- IDirectPlayLobby2A methods ---- */
static void dpl_QueryInterface(void)
{
    uint32_t obj = ARG(0), iid = ARG(1), ppv = ARG(2);
    DPLobbyInst *l = dpl_of(obj);
    if (!ppv) {
        RET_STD(3, DPERR_INVALIDPARAM);
        return;
    }
    if (guid_is(iid, IID_IUnknown_g) || guid_is(iid, IID_IDirectPlayLobby2A_g) ||
        guid_is(iid, IID_IDirectPlayLobby3A_g)) {
        l->refs++;
        WD(ppv, obj);
        RET_STD(3, DP_OK);
        return;
    }
    WD(ppv, 0);
    RET_STD(3, E_NOINTERFACE);
}

static void dpl_AddRef(void)
{
    DPLobbyInst *l = dpl_of(ARG(0));
    RET_STD(1, ++l->refs);
}

static void dpl_Release(void)
{
    DPLobbyInst *l = dpl_of(ARG(0));
    uint32_t r = --l->refs;
    if (!r) {
        if (l->com_obj)
            com_free(l->com_obj);
        memset(l, 0, sizeof *l);
    }
    RET_STD(1, r);
}

static void dpl_Connect(void)
{
    /* (this, dwFlags, lplpDP, pUnk) */
    (void)dpl_of(ARG(0));
    uint32_t lplp = ARG(2);
    if (!lplp) {
        RET_STD(4, DPERR_INVALIDPARAM);
        return;
    }
    uint32_t dp = dplay_create_dp4(0);
    WD(lplp, dp);
    RET_STD(4, dp ? DP_OK : DPERR_GENERIC);
}

static void dpl_GetConnectionSettings(void)
{
    /* (this, dwAppID, lpData, lpdwDataSize) */
    (void)dpl_of(ARG(0));
    RET_STD(4, DPERR_NOTLOBBIED);
}

static void dpl_SetConnectionSettings(void)
{
    /* (this, dwFlags, dwAppID, lpData) */
    (void)dpl_of(ARG(0));
    RET_STD(4, DP_OK);
}

static void dpl_CreateCompoundAddress(void)
{
    /* (this, lpElements, dwElementCount, lpAddress, lpdwAddressSize) */
    (void)dpl_of(ARG(0));
    uint32_t elems = ARG(1), count = ARG(2), dst = ARG(3), psz = ARG(4);
    if (!elems || !psz || count > 32u) {
        RET_STD(5, DPERR_INVALIDPARAM);
        return;
    }
    /* Compute total: DPAID_TotalSize chunk (24 bytes) + each element chunk (20 + dwDataSize) */
    uint32_t total = 24u;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t e = elems + 24u * i;
        uint32_t sz = RD(e + 16);
        if (sz > 1024u) {
            RET_STD(5, DPERR_INVALIDPARAM);
            return;
        }
        total += 20u + sz;
    }
    uint32_t avail = RD(psz);
    WD(psz, total);
    if (!dst || avail < total) {
        RET_STD(5, DPERR_BUFFERTOOSMALL);
        return;
    }
    uint8_t *out = MEM_PTR(dst);
    uint32_t off = 0;
    memcpy(out + off, DPAID_TotalSize_g, 16);
    wr_u32(out + off + 16, 4u);
    wr_u32(out + off + 20, total);
    off += 24u;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t e = elems + 24u * i;
        uint32_t sz = RD(e + 16);
        uint32_t lp = RD(e + 20);
        memcpy(out + off, MEM_PTR(e), 16);
        wr_u32(out + off + 16, sz);
        if (sz && lp)
            memcpy(out + off + 20, MEM_PTR(lp), sz);
        else if (sz)
            memset(out + off + 20, 0, sz);
        off += 20u + sz;
    }
    RET_STD(5, DP_OK);
}

static const char *const dpl2_methods[] = {
    "QueryInterface", "AddRef", "Release",
    "Connect", "CreateAddress", "EnumAddress", "EnumAddressTypes",
    "EnumLocalApplications", "GetConnectionSettings", "ReceiveLobbyMessage",
    "RunApplication", "SendLobbyMessage", "SetConnectionSettings",
    "SetLobbyMessageEvent", "CreateCompoundAddress",
    NULL,
};

uint32_t dplay_create_lobby2(uint32_t iid)
{
    if (iid && !guid_is(iid, IID_IUnknown_g) &&
        !guid_is(iid, IID_IDirectPlayLobby2A_g) && !guid_is(iid, IID_IDirectPlayLobby3A_g))
        return 0;
    ensure_net_ready();
    int slot = -1;
    for (int i = 0; i < DP_MAX_LOBBIES; i++)
        if (!dpl_insts[i].used) {
            slot = i;
            break;
        }
    if (slot < 0)
        fatal("dplay: too many IDirectPlayLobby2A instances");
    DPLobbyInst *l = &dpl_insts[slot];
    memset(l, 0, sizeof *l);
    l->used = true;
    l->refs = 1;
    uint32_t vt = com_vtable("dplayx", "IDirectPlayLobby2A", dpl2_methods);
    l->com_obj = com_new(vt, (uint32_t)slot);
    rt_log("dplay: created IDirectPlayLobby2A instance %d (obj=0x%08x)", slot, l->com_obj);
    return l->com_obj;
}

const NativeExport dplay_exports[] = {
    {"dplayx", "IDirectPlay4A::QueryInterface", dp_QueryInterface},
    {"dplayx", "IDirectPlay4A::AddRef", dp_AddRef},
    {"dplayx", "IDirectPlay4A::Release", dp_Release},
    {"dplayx", "IDirectPlay4A::AddPlayerToGroup", dp_stub3},
    {"dplayx", "IDirectPlay4A::Close", dp_Close},
    {"dplayx", "IDirectPlay4A::CreateGroup", dp_stub6},
    {"dplayx", "IDirectPlay4A::CreatePlayer", dp_CreatePlayer},
    {"dplayx", "IDirectPlay4A::DeletePlayerFromGroup", dp_stub3},
    {"dplayx", "IDirectPlay4A::DestroyGroup", dp_stub2},
    {"dplayx", "IDirectPlay4A::DestroyPlayer", dp_DestroyPlayer},
    {"dplayx", "IDirectPlay4A::EnumGroupPlayers", dp_stub6},
    {"dplayx", "IDirectPlay4A::EnumGroups", dp_stub5},
    {"dplayx", "IDirectPlay4A::EnumPlayers", dp_EnumPlayers},
    {"dplayx", "IDirectPlay4A::EnumSessions", dp_EnumSessions},
    {"dplayx", "IDirectPlay4A::GetCaps", dp_GetCaps},
    {"dplayx", "IDirectPlay4A::GetGroupData", dp_stub5},
    {"dplayx", "IDirectPlay4A::GetGroupName", dp_stub4},
    {"dplayx", "IDirectPlay4A::GetMessageCount", dp_GetMessageCount},
    {"dplayx", "IDirectPlay4A::GetPlayerAddress", dp_stub4},
    {"dplayx", "IDirectPlay4A::GetPlayerCaps", dp_GetPlayerCaps},
    {"dplayx", "IDirectPlay4A::GetPlayerData", dp_GetPlayerData},
    {"dplayx", "IDirectPlay4A::GetPlayerName", dp_GetPlayerName},
    {"dplayx", "IDirectPlay4A::GetSessionDesc", dp_GetSessionDesc},
    {"dplayx", "IDirectPlay4A::Initialize", dp_stub2},
    {"dplayx", "IDirectPlay4A::Open", dp_Open},
    {"dplayx", "IDirectPlay4A::Receive", dp_Receive},
    {"dplayx", "IDirectPlay4A::Send", dp_Send},
    {"dplayx", "IDirectPlay4A::SetGroupData", dp_stub5},
    {"dplayx", "IDirectPlay4A::SetGroupName", dp_stub4},
    {"dplayx", "IDirectPlay4A::SetPlayerData", dp_SetPlayerData},
    {"dplayx", "IDirectPlay4A::SetPlayerName", dp_stub4},
    {"dplayx", "IDirectPlay4A::SetSessionDesc", dp_SetSessionDesc},
    {"dplayx", "IDirectPlay4A::AddGroupToGroup", dp_stub3},
    {"dplayx", "IDirectPlay4A::CreateGroupInGroup", dp_stub7},
    {"dplayx", "IDirectPlay4A::DeleteGroupFromGroup", dp_stub3},
    {"dplayx", "IDirectPlay4A::EnumConnections", dp_EnumConnections},
    {"dplayx", "IDirectPlay4A::EnumGroupsInGroup", dp_stub6},
    {"dplayx", "IDirectPlay4A::GetGroupConnectionSettings", dp_stub5},
    {"dplayx", "IDirectPlay4A::InitializeConnection", dp_InitializeConnection},
    {"dplayx", "IDirectPlay4A::SecureOpen", dp_stub5},
    {"dplayx", "IDirectPlay4A::SendChatMessage", dp_stub5},
    {"dplayx", "IDirectPlay4A::SetGroupConnectionSettings", dp_stub5},
    {"dplayx", "IDirectPlay4A::StartSession", dp_stub3},
    {"dplayx", "IDirectPlay4A::GetGroupFlags", dp_stub3},
    {"dplayx", "IDirectPlay4A::GetGroupParent", dp_stub3},
    {"dplayx", "IDirectPlay4A::GetPlayerAccount", dp_stub5},
    {"dplayx", "IDirectPlay4A::GetPlayerFlags", dp_stub3},
    {"dplayx", "IDirectPlay4A::GetGroupOwner", dp_stub3},
    {"dplayx", "IDirectPlay4A::SetGroupOwner", dp_stub3},
    {"dplayx", "IDirectPlay4A::SendEx", dp_stub10},
    {"dplayx", "IDirectPlay4A::GetMessageQueue", dp_stub6},
    {"dplayx", "IDirectPlay4A::CancelMessage", dp_stub3},
    {"dplayx", "IDirectPlay4A::CancelPriority", dp_stub4},

    {"dplayx", "IDirectPlayLobby2A::QueryInterface", dpl_QueryInterface},
    {"dplayx", "IDirectPlayLobby2A::AddRef", dpl_AddRef},
    {"dplayx", "IDirectPlayLobby2A::Release", dpl_Release},
    {"dplayx", "IDirectPlayLobby2A::Connect", dpl_Connect},
    {"dplayx", "IDirectPlayLobby2A::CreateAddress", dp_stub6},
    {"dplayx", "IDirectPlayLobby2A::EnumAddress", dp_stub5},
    {"dplayx", "IDirectPlayLobby2A::EnumAddressTypes", dp_stub5},
    {"dplayx", "IDirectPlayLobby2A::EnumLocalApplications", dp_stub4},
    {"dplayx", "IDirectPlayLobby2A::GetConnectionSettings", dpl_GetConnectionSettings},
    {"dplayx", "IDirectPlayLobby2A::ReceiveLobbyMessage", dp_stub7},
    {"dplayx", "IDirectPlayLobby2A::RunApplication", dp_stub5},
    {"dplayx", "IDirectPlayLobby2A::SendLobbyMessage", dp_stub5},
    {"dplayx", "IDirectPlayLobby2A::SetConnectionSettings", dpl_SetConnectionSettings},
    {"dplayx", "IDirectPlayLobby2A::SetLobbyMessageEvent", dp_stub4},
    {"dplayx", "IDirectPlayLobby2A::CreateCompoundAddress", dpl_CreateCompoundAddress},
    {NULL, NULL, NULL},
};
