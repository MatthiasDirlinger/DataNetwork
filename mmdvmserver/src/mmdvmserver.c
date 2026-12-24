/*
 * mmdvmserver.c - MMDVM/Homebrew DMR <-> datarouter bridge
 *
 * Hotspot side : UDP, MMDVM "Homebrew" protocol (DMRD frames, optional
 *                RPTL/RPTK/RPTC/RPTO login as used by DMR+ / HBLink)
 * Router side  : DRTR type 32 packets on a datarouter data interface
 *
 * Peers are learned: a station becomes a peer either by completing the login
 * exchange or simply by sending a DMRD frame (MMDVMHost does no handshake).
 */
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define DR_HEADER_LEN        56
#define DR_MAX_PAYLOAD       8192
#define DR_PROTOCOL_VERSION  2
#define DR_TYPE_DMR          32

#define DMRD_LENGTH          55
#define MAX_DATAGRAM         65536
#define MAX_PEERS            64
#define PEER_TIMEOUT         60
#define RECONNECT_SECONDS    10
#define LOGIN_TIMEOUT        15

static int hotspot_socket = -1;
static int router_socket = -1;
static int router_use_tcp = 1;
static int verbose_logging;
static int stats_interval;
static uint16_t hotspot_port = 62031;
static uint32_t echo_tg;
static char hotspot_password[64];
static struct sockaddr_in router_address;
static volatile sig_atomic_t keep_running = 1;
static uint64_t next_packet_id = 1;

static uint64_t random_start_id(void)
{
    uint64_t v = 0;
    FILE *f = fopen("/dev/urandom", "rb");
    if (f) {
        if (fread(&v, sizeof(v), 1, f) != 1)
            v = 0;
        fclose(f);
    }
    if (!v)   /* Fallback ohne /dev/urandom, ohne librt */
        v = ((uint64_t)time(NULL) << 32) ^ ((uint64_t)getpid() << 16) ^ 1u;
    return v ? v : 1;
}
static time_t last_heartbeat;
static time_t last_connect_attempt;
static time_t last_stats;
static time_t last_user_expire;

static void rebuild_talkgroups(void);

struct peer {
    int used;
    uint32_t id;        /* 24-Bit-Basis-ID: Routing, Ansagen, DMRD-Zielfeld */
    uint32_t login_id;  /* Login-ID des Hotspots (kann SSID * 100 + SSID enthalten) */
    struct sockaddr_in address;
    int logged_in;
    uint32_t salt;
    time_t last_heard;
    char callsign[16];
    uint64_t rx_frames;
    uint64_t tx_frames;
    uint32_t last_stream;
    uint32_t last_tx_stream;
};

static struct peer peers[MAX_PEERS];

/* --- web API state ------------------------------------------------------ */

#define MAX_USERS        128
#define USER_TTL         1800            /* seconds a user stays listed */
#define MAX_CALLSIGNS    600000

static int api_socket = -1;
static uint16_t api_port = 8032;   /* 8000 + DRTR type 32 (DMR), 0 = aus */
static char api_address[64] = "0.0.0.0";
static char api_token[64];
static char callsign_file[256];

struct user {
    int used;
    uint32_t id;
    uint32_t tg;
    int slot;
    time_t last;
    uint64_t frames;
};

static struct user users[MAX_USERS];

struct callsign_entry {
    uint32_t id;
    char callsign[16];
};

static struct callsign_entry *callsigns;
static int callsign_count;

/* --- event log (ring buffer, newest first when queried) ----------------- */

#define MAX_EVENTS 64

struct event {
    time_t when;
    uint32_t id;
    char kind[12];
    char detail[64];
};

static struct event events[MAX_EVENTS];
static int event_next;
static time_t start_time;
static char router_text_global[96];
static uint16_t router_port_global;

static void event_add(const char *kind, uint32_t id, const char *detail)
{
    /* A call produces one event, not one per burst: the stream id changes
     * between the CSBK and the voice bursts, so compare content and time. */
    time_t now = time(NULL);
    for (int i = 1; i <= MAX_EVENTS; i++) {
        struct event *e = &events[(event_next - i + MAX_EVENTS * 2) % MAX_EVENTS];
        if (!e->kind[0])
            break;
        if (now - e->when > 5)
            break;
        if (e->id == id && !strcmp(e->kind, kind) &&
            detail && !strcmp(e->detail, detail))
            return;
    }

    struct event *slot = &events[event_next];
    event_next = (event_next + 1) % MAX_EVENTS;
    slot->when = time(NULL);
    slot->id = id;
    snprintf(slot->kind, sizeof(slot->kind), "%s", kind);
    snprintf(slot->detail, sizeof(slot->detail), "%s", detail ? detail : "");
}

static int callsign_cmp(const void *a, const void *b)
{
    const struct callsign_entry *x = a, *y = b;
    if (x->id < y->id) return -1;
    if (x->id > y->id) return 1;
    return 0;
}

/* Rufzeichen aus einem Strom lesen.  Zwei Formate sind im Umlauf:
 *   "1023001;VE3THW;"        (D-Star-Datenbank)
 *   "1023001,irgendwas,VE3THW" (aeltere DMR-Liste)
 * Erkannt wird am ersten Trennzeichen; das Rufzeichen ist das letzte
 * nichtleere Feld. */
static void load_callsigns_stream(FILE *file, const char *source)
{
    callsigns = calloc(MAX_CALLSIGNS, sizeof(*callsigns));
    if (!callsigns)
        return;
    char line[512];
    while (fgets(line, sizeof(line), file) && callsign_count < MAX_CALLSIGNS) {
        char *sep = strpbrk(line, ";\t,");
        if (!sep)
            continue;
        unsigned long id = strtoul(line, NULL, 10);
        if (!id)
            continue;
        char delimiter = *sep;
        char *fields[8];
        int nfields = 0;
        fields[nfields++] = sep + 1;
        for (char *p = sep + 1; *p && nfields < 8; p++) {
            if (*p == delimiter || *p == '\r' || *p == '\n') {
                *p = 0;
                fields[nfields++] = p + 1;
            }
        }
        const char *call = NULL;
        for (int f = nfields - 1; f >= 0; f--) {
            if (fields[f] && fields[f][0]) { call = fields[f]; break; }
        }
        if (!call)
            continue;
        size_t len = strlen(call);
        if (len == 0 || len >= sizeof(callsigns[0].callsign))
            continue;
        callsigns[callsign_count].id = (uint32_t)id;
        memcpy(callsigns[callsign_count].callsign, call, len);
        callsigns[callsign_count].callsign[len] = 0;
        callsign_count++;
    }
    qsort(callsigns, (size_t)callsign_count, sizeof(*callsigns), callsign_cmp);
    fprintf(stderr, "mmdvmserver: %d Kennungen geladen (%s)\n",
            callsign_count, source);
}

static void load_callsigns(const char *path)
{
    FILE *file = fopen(path, "r");
    if (!file) {
        fprintf(stderr, "mmdvmserver: cannot read %s: %s\n", path,
                strerror(errno));
        return;
    }
    load_callsigns_stream(file, path);
    fclose(file);
}


static const char *callsign_lookup(uint32_t id)
{
    if (!callsigns || !callsign_count || !id)
        return NULL;
    struct callsign_entry key;
    key.id = id;
    struct callsign_entry *hit = bsearch(&key, callsigns, (size_t)callsign_count,
                                         sizeof(*callsigns), callsign_cmp);
    return hit ? hit->callsign : NULL;
}

/* Callsign when the lookup table knows the ID, otherwise the plain number. */
static const char *id_text(uint32_t id, char *buf, size_t len)
{
    const char *call = callsign_lookup(id);
    if (call)
        snprintf(buf, len, "%s", call);
    else
        snprintf(buf, len, "%u", id);
    return buf;
}

static void user_touch(uint32_t id, uint32_t tg, int slot)
{
    if (!id)
        return;
    time_t now = time(NULL);
    struct user *slot_entry = NULL;
    for (int i = 0; i < MAX_USERS; i++) {
        if (users[i].used && users[i].id == id) {
            slot_entry = &users[i];
            break;
        }
        if (!users[i].used && !slot_entry)
            slot_entry = &users[i];
    }
    if (!slot_entry) {
        /* table full: recycle the oldest entry */
        slot_entry = &users[0];
        for (int i = 1; i < MAX_USERS; i++)
            if (users[i].last < slot_entry->last)
                slot_entry = &users[i];
        memset(slot_entry, 0, sizeof(*slot_entry));
    }
    if (slot_entry->id != id)
        memset(slot_entry, 0, sizeof(*slot_entry));
    slot_entry->used = 1;
    slot_entry->id = id;
    slot_entry->tg = tg;
    slot_entry->slot = slot;
    slot_entry->last = now;
    slot_entry->frames++;
}

static void users_expire(void)
{
    time_t now = time(NULL);
    for (int i = 0; i < MAX_USERS; i++)
        if (users[i].used && now - users[i].last > USER_TTL)
            memset(&users[i], 0, sizeof(users[i]));
}

struct counters {
    uint64_t to_router;
    uint64_t to_peers;
    uint64_t dropped;
};

static struct counters totals;

/* Talkgroups from the RPTO options string (DMR+ style), announced to the
 * router as local destinations so it knows where these IDs live. */
#define MAX_TALKGROUPS 64
#define TALKGROUP_TTL   1800            /* seconds without traffic */
static uint32_t talkgroups[MAX_TALKGROUPS];
static time_t talkgroup_seen[MAX_TALKGROUPS];
static uint8_t talkgroup_static[MAX_TALKGROUPS];   /* from the hotspot options */
static int talkgroup_count;
static time_t last_announce;
static uint32_t announce_seq;

static void talkgroups_add_flag(uint32_t id, int fixed)
{
    if (!id)
        return;
    time_t now = time(NULL);
    for (int i = 0; i < talkgroup_count; i++)
        if (talkgroups[i] == id) {
            talkgroup_seen[i] = now;
            if (fixed)
                talkgroup_static[i] = 1;
            return;
        }
    if (talkgroup_count >= MAX_TALKGROUPS)
        return;
    talkgroups[talkgroup_count] = id;
    talkgroup_seen[talkgroup_count] = now;
    talkgroup_static[talkgroup_count] = fixed ? 1 : 0;
    talkgroup_count++;
}

static void talkgroups_add(uint32_t id)
{
    talkgroups_add_flag(id, 0);
}

/* Talkgroups per hotspot: the RPTO login tells us what each client
 * subscribes to.  Kept per peer so the API can show it and so the list
 * survives a restart. */
#define MAX_TG_SETS 256
#define MAX_SET_TGS  24

struct tg_set {
    int      used;
    uint32_t id;
    uint32_t tgs[MAX_SET_TGS];
    int      count;
    /* Gebuchte TGs getrennt nach Zeitschlitz - so bucht der Hotspot sie
     * (Options "TS1_1=1;TS1_2=232;TS2_1=2323"). */
    uint32_t ts1[MAX_SET_TGS];
    int      n_ts1;
    uint32_t ts2[MAX_SET_TGS];
    int      n_ts2;
    time_t   updated;
};

#define TG_STATE_FILE "/var/tmp/mmdvmserver.tgs"   /* Fallback */
static char tg_state_file[512] = TG_STATE_FILE;

static struct tg_set tg_sets[MAX_TG_SETS];
static uint32_t cfg_tgs[MAX_TALKGROUPS];
static int cfg_tg_count;

static struct tg_set *tg_set_for(uint32_t id, int create)
{
    for (int i = 0; i < MAX_TG_SETS; i++)
        if (tg_sets[i].used && tg_sets[i].id == id)
            return &tg_sets[i];
    if (!create)
        return NULL;
    for (int i = 0; i < MAX_TG_SETS; i++)
        if (!tg_sets[i].used) {
            memset(&tg_sets[i], 0, sizeof(tg_sets[i]));
            tg_sets[i].used = 1;
            tg_sets[i].id = id;
            return &tg_sets[i];
        }
    return NULL;
}

/* Nur TGs von Peers, die gerade eingeloggt sind, werden angekuendigt;
 * gespeicherte Sets nicht verbundener Hotspots zaehlen nicht mit. */
static int peer_login_connected(uint32_t login_id)
{
    for (int i = 0; i < MAX_PEERS; i++)
        if (peers[i].used && peers[i].logged_in && peers[i].login_id == login_id)
            return 1;
    return 0;
}

static void rebuild_talkgroups(void)
{
    talkgroup_count = 0;
    for (int i = 0; i < MAX_TG_SETS; i++) {
        if (!tg_sets[i].used)
            continue;
        /* Leere Sets (keine Buchung mehr) nicht persistieren: ein alter
         * Phantom-Eintrag (z. B. 1275077490 aus fehlgeparstem RPTCL) soll
         * nicht dauerhaft im File stehen bleiben. */
        if (!tg_sets[i].count && !tg_sets[i].n_ts1 && !tg_sets[i].n_ts2)
            continue;
        if (!peer_login_connected(tg_sets[i].id))
            continue;
        for (int k = 0; k < tg_sets[i].count; k++)
            talkgroups_add_flag(tg_sets[i].tgs[k], 1);
    }
    for (int i = 0; i < cfg_tg_count; i++)
        talkgroups_add_flag(cfg_tgs[i], 1);
    last_announce = 0;
}

/* Die flache Liste ist nur die Summe aus TS1 und TS2 - sie wird abgeleitet,
 * nicht gespeichert. */
static void tg_set_sync(struct tg_set *set)
{
    set->count = 0;
    for (int k = 0; k < set->n_ts1 && set->count < MAX_SET_TGS; k++)
        set->tgs[set->count++] = set->ts1[k];
    for (int k = 0; k < set->n_ts2 && set->count < MAX_SET_TGS; k++) {
        int dup = 0;
        for (int j = 0; j < set->count; j++)
            if (set->tgs[j] == set->ts2[k]) { dup = 1; break; }
        if (!dup)
            set->tgs[set->count++] = set->ts2[k];
    }
}

static void tgsets_save(void)
{
    FILE *f = fopen(tg_state_file, "w");
    if (!f)
        return;
    for (int i = 0; i < MAX_TG_SETS; i++) {
        if (!tg_sets[i].used)
            continue;
        /* Format: <id> ts1=a,b ts2=c,d all=x,y
         * Die Buchungen ueberleben damit einen Neustart des Servers. */
        fprintf(f, "%u", tg_sets[i].id);
        if (tg_sets[i].n_ts1) {
            fprintf(f, " ts1=");
            for (int k = 0; k < tg_sets[i].n_ts1; k++)
                fprintf(f, "%s%u", k ? "," : "", tg_sets[i].ts1[k]);
        }
        if (tg_sets[i].n_ts2) {
            fprintf(f, " ts2=");
            for (int k = 0; k < tg_sets[i].n_ts2; k++)
                fprintf(f, "%s%u", k ? "," : "", tg_sets[i].ts2[k]);
        }
        fprintf(f, "\n");
    }
    fclose(f);
}

static void tgsets_load(void)
{
    FILE *f = fopen(tg_state_file, "r");
    if (!f) {
        rebuild_talkgroups();
        return;
    }
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        char *save = NULL;
        uint32_t id = (uint32_t)strtoul(line, &save, 10);
        if (!id)
            continue;
        struct tg_set *set = tg_set_for(id, 1);
        if (!set)
            continue;
        set->count = 0;
        set->n_ts1 = 0;
        set->n_ts2 = 0;
        /* Neues Format mit ts1=/ts2=/all=, altes nur mit Zahlen. */
        for (char *t = strtok_r(NULL, " \t\r\n", &save); t;
             t = strtok_r(NULL, " \t\r\n", &save)) {
            uint32_t *list = set->tgs;
            int *count = &set->count;
            char *values = t;
            if (!strncmp(t, "ts1=", 4)) {
                list = set->ts1; count = &set->n_ts1; values = t + 4;
            } else if (!strncmp(t, "ts2=", 4)) {
                list = set->ts2; count = &set->n_ts2; values = t + 4;
            } else if (!strncmp(t, "all=", 4)) {
                continue;   /* altes Format: wird aus ts1+ts2 abgeleitet */
            }
            char *item = values;
            while (item && *item) {
                char *comma = strchr(item, ',');
                if (comma) *comma = 0;
                uint32_t tg = (uint32_t)strtoul(item, NULL, 10);
                if (tg && *count < MAX_SET_TGS)
                    list[(*count)++] = tg;
                item = comma ? comma + 1 : NULL;
            }
        }
        tg_set_sync(set);
        set->updated = time(NULL);
    }
    fclose(f);
    rebuild_talkgroups();
}

/* Drop talkgroups that have not been keyed for a while, so the router does
 * not keep routing to destinations nobody uses any more.  Returns the number
 * of removed entries. */
static int talkgroups_expire(void)
{
    time_t now = time(NULL);
    int removed = 0;
    for (int i = 0; i < talkgroup_count; ) {
        if (!talkgroup_static[i] && talkgroup_seen[i] &&
            now - talkgroup_seen[i] > TALKGROUP_TTL) {
            for (int k = i; k + 1 < talkgroup_count; k++) {
                talkgroups[k] = talkgroups[k + 1];
                talkgroup_seen[k] = talkgroup_seen[k + 1];
                talkgroup_static[k] = talkgroup_static[k + 1];
            }
            talkgroup_count--;
            removed++;
            continue;
        }
        i++;
    }
    return removed;
}

/* Options look like: TS1_1=1;TS1_2=9;TS1_3=232;TS2_1=2323 */
static int parse_options_list(const char *text, size_t length,
                              uint32_t *out, int max)
{
    char buffer[512];
    size_t n = length < sizeof(buffer) - 1 ? length : sizeof(buffer) - 1;
    memcpy(buffer, text, n);
    buffer[n] = 0;

    int count = 0;
    char *save = NULL;
    for (char *token = strtok_r(buffer, ",; ", &save); token;
         token = strtok_r(NULL, ",; ", &save)) {
        char *equals = strchr(token, '=');
        if (!equals)
            continue;
        uint32_t value = (uint32_t)strtoul(equals + 1, NULL, 10);
        if (value && count < max)
            out[count++] = value;
    }
    return count;
}

/* Options mit Zeitschlitz: "TS1_1=1;TS1_2=232;TS2_1=2323".  Die TGs
 * landen zusaetzlich in den Listen des jeweiligen Slots. */
static void parse_options_set(const char *text, size_t length,
                              struct tg_set *set)
{
    char buffer[512];
    size_t n = length < sizeof(buffer) - 1 ? length : sizeof(buffer) - 1;
    memcpy(buffer, text, n);
    buffer[n] = 0;

    /* Die Options stehen je nach Software im RPTO oder mitten im
     * Konfigblock des RPTC - deshalb ab dem ersten "TS" suchen. */
    char *start = strstr(buffer, "TS");
    if (!start)
        return;
    char *save = NULL;
    for (char *token = strtok_r(start, ",; ", &save); token;
         token = strtok_r(NULL, ",; ", &save)) {
        char *equals = strchr(token, '=');
        if (!equals)
            continue;
        uint32_t value = (uint32_t)strtoul(equals + 1, NULL, 10);
        if (!value)
            continue;
        if (!strncasecmp(token, "TS1_", 4)) {
            if (set->n_ts1 < MAX_SET_TGS)
                set->ts1[set->n_ts1++] = value;
        } else if (!strncasecmp(token, "TS2_", 4)) {
            if (set->n_ts2 < MAX_SET_TGS)
                set->ts2[set->n_ts2++] = value;
        }
    }
}

/* --tg / --options: talkgroups configured on the server itself. */
static void parse_options(const char *text, size_t length)
{
    cfg_tg_count = parse_options_list(text, length, cfg_tgs, MAX_TALKGROUPS);
    rebuild_talkgroups();
}

static void stop_handler(int signal_number)
{
    (void)signal_number;
    keep_running = 0;
}

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)(ts.tv_nsec / 1000000);
}

static uint32_t crc32_datarouter(const uint8_t *data, size_t length)
{
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < length; i++) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; bit++)
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)-(int32_t)(crc & 1u));
    }
    return ~crc;
}

/* ---------------------------------------------------------------- SHA-256 */

struct sha256_ctx {
    uint32_t state[8];
    uint64_t length;
    uint8_t buffer[64];
    size_t used;
};

static const uint32_t sha256_k[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
    0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
    0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
    0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

static uint32_t ror32(uint32_t value, int bits)
{
    return (value >> bits) | (value << (32 - bits));
}

static void sha256_block(struct sha256_ctx *ctx, const uint8_t *block)
{
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
        w[i] = ((uint32_t)block[i * 4] << 24) |
               ((uint32_t)block[i * 4 + 1] << 16) |
               ((uint32_t)block[i * 4 + 2] << 8) |
               (uint32_t)block[i * 4 + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ror32(w[i - 15], 7) ^ ror32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ror32(w[i - 2], 17) ^ ror32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = ctx->state[0], b = ctx->state[1], c = ctx->state[2];
    uint32_t d = ctx->state[3], e = ctx->state[4], f = ctx->state[5];
    uint32_t g = ctx->state[6], h = ctx->state[7];
    for (int i = 0; i < 64; i++) {
        uint32_t s1 = ror32(e, 6) ^ ror32(e, 11) ^ ror32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t temp1 = h + s1 + ch + sha256_k[i] + w[i];
        uint32_t s0 = ror32(a, 2) ^ ror32(a, 13) ^ ror32(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t temp2 = s0 + maj;
        h = g; g = f; f = e; e = d + temp1;
        d = c; c = b; b = a; a = temp1 + temp2;
    }
    ctx->state[0] += a; ctx->state[1] += b; ctx->state[2] += c;
    ctx->state[3] += d; ctx->state[4] += e; ctx->state[5] += f;
    ctx->state[6] += g; ctx->state[7] += h;
}

static void sha256_init(struct sha256_ctx *ctx)
{
    ctx->state[0] = 0x6a09e667u; ctx->state[1] = 0xbb67ae85u;
    ctx->state[2] = 0x3c6ef372u; ctx->state[3] = 0xa54ff53au;
    ctx->state[4] = 0x510e527fu; ctx->state[5] = 0x9b05688cu;
    ctx->state[6] = 0x1f83d9abu; ctx->state[7] = 0x5be0cd19u;
    ctx->length = 0;
    ctx->used = 0;
}

static void sha256_update(struct sha256_ctx *ctx, const uint8_t *data,
                          size_t length)
{
    ctx->length += length;
    while (length > 0) {
        size_t room = 64 - ctx->used;
        size_t take = length < room ? length : room;
        memcpy(ctx->buffer + ctx->used, data, take);
        ctx->used += take;
        data += take;
        length -= take;
        if (ctx->used == 64) {
            sha256_block(ctx, ctx->buffer);
            ctx->used = 0;
        }
    }
}

static void sha256_final(struct sha256_ctx *ctx, uint8_t out[32])
{
    uint64_t bits = ctx->length * 8ull;
    uint8_t pad = 0x80;
    sha256_update(ctx, &pad, 1);
    uint8_t zero = 0;
    while (ctx->used != 56)
        sha256_update(ctx, &zero, 1);
    uint8_t length_bytes[8];
    for (int i = 0; i < 8; i++)
        length_bytes[i] = (uint8_t)(bits >> (56 - i * 8));
    sha256_update(ctx, length_bytes, 8);
    for (int i = 0; i < 8; i++) {
        out[i * 4] = (uint8_t)(ctx->state[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(ctx->state[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(ctx->state[i] >> 8);
        out[i * 4 + 3] = (uint8_t)ctx->state[i];
    }
}

/* ------------------------------------------------------------- utilities */

static void write_be32(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)(value >> 24);
    p[1] = (uint8_t)(value >> 16);
    p[2] = (uint8_t)(value >> 8);
    p[3] = (uint8_t)value;
}

static void write_be64(uint8_t *p, uint64_t value)
{
    write_be32(p, (uint32_t)(value >> 32));
    write_be32(p + 4, (uint32_t)value);
}

static uint32_t read_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static int send_all_fd(int fd, const void *data, size_t length)
{
    const uint8_t *bytes = data;
    size_t offset = 0;
    while (offset < length) {
        ssize_t sent = send(fd, bytes + offset, length - offset, MSG_NOSIGNAL);
        if (sent < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (sent == 0)
            return -1;
        offset += (size_t)sent;
    }
    return 0;
}

static int receive_all_fd(int fd, void *data, size_t length)
{
    uint8_t *bytes = data;
    size_t offset = 0;
    while (offset < length) {
        ssize_t received = recv(fd, bytes + offset, length - offset, 0);
        if (received < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (received == 0)
            return -1;
        offset += (size_t)received;
    }
    return 0;
}

static int resolve_endpoint(const char *text, struct sockaddr_in *endpoint,
                            int default_port)
{
    char host[128];
    int port = default_port;
    const char *colon = strrchr(text, ':');
    if (colon) {
        size_t host_length = (size_t)(colon - text);
        if (host_length >= sizeof(host))
            return -1;
        memcpy(host, text, host_length);
        host[host_length] = '\0';
        port = atoi(colon + 1);
    } else {
        snprintf(host, sizeof(host), "%s", text);
    }
    if (port <= 0 || port > 65535)
        return -1;

    memset(endpoint, 0, sizeof(*endpoint));
    endpoint->sin_family = AF_INET;
    endpoint->sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &endpoint->sin_addr) == 1)
        return 0;

    struct addrinfo hints, *result = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    if (getaddrinfo(host, NULL, &hints, &result) != 0 || !result)
        return -1;
    endpoint->sin_addr = ((struct sockaddr_in *)result->ai_addr)->sin_addr;
    freeaddrinfo(result);
    return 0;
}

static int same_endpoint(const struct sockaddr_in *a, const struct sockaddr_in *b)
{
    return a->sin_addr.s_addr == b->sin_addr.s_addr &&
           a->sin_port == b->sin_port;
}

static void endpoint_text(const struct sockaddr_in *address, char *out,
                          size_t size)
{
    char host[46];
    inet_ntop(AF_INET, &address->sin_addr, host, sizeof(host));
    snprintf(out, size, "%s:%u", host, ntohs(address->sin_port));
}

/* ----------------------------------------------------------------- peers */

static struct peer *peer_find_address(const struct sockaddr_in *address)
{
    for (int i = 0; i < MAX_PEERS; i++)
        if (peers[i].used && same_endpoint(&peers[i].address, address))
            return &peers[i];
    return NULL;
}

/* Hotspots mit SSID senden beim Login die DMR-ID*100+SSID (BrandMeister-
 * Stil, z.B. 2323045-01 -> 232304501). Fuer Routing/Ankuendigungen zaehlt
 * nur die 24-Bit-Basis-ID; die Roh-ID bleibt nur fuer Login/Session. */
static uint32_t dmr_base_id(uint32_t id)
{
    if (id > 0xFFFFFFu) {
        uint32_t base = id / 100u;
        if (base && base <= 0xFFFFFFu)
            return base;
    }
    return id;
}

static struct peer *peer_create(uint32_t id, const struct sockaddr_in *address)
{
    uint32_t base = dmr_base_id(id);
    if (!base || base > 0xFFFFFFu)
        return NULL;      /* DMR subscriber IDs are 24 bit */
    /* Peers werden ueber ihre Adresse gefuehrt: zwei Hotspots mit derselben
     * DMR-ID duerfen sich nicht gegenseitig den Slot ueberschreiben. */
    struct peer *peer = peer_find_address(address);
    if (peer) {
        peer->id = base;
        peer->login_id = id;
        rebuild_talkgroups();
        return peer;
    }
    for (int i = 0; i < MAX_PEERS; i++) {
        if (peers[i].used)
            continue;
        memset(&peers[i], 0, sizeof(peers[i]));
        peers[i].used = 1;
        peers[i].id = base;
        peers[i].login_id = id;
        peers[i].address = *address;
        peers[i].last_heard = time(NULL);
        char text[64];
        endpoint_text(address, text, sizeof(text));
        if (id != base)
            fprintf(stderr, "mmdvmserver: peer %u registered from %s (Login-ID %u)\n",
                    base, text, id);
        else
            fprintf(stderr, "mmdvmserver: peer %u registered from %s\n", base, text);
        event_add("connect", base, text);
        rebuild_talkgroups();
        return &peers[i];
    }
    return NULL;
}

static void peers_expire(void)
{
    time_t now = time(NULL);
    for (int i = 0; i < MAX_PEERS; i++) {
        if (!peers[i].used)
            continue;
        if (now - peers[i].last_heard > PEER_TIMEOUT) {
            fprintf(stderr, "mmdvmserver: peer %u timed out\n", peers[i].id);
            event_add("timeout", peers[i].id, "");
            struct tg_set *set = tg_set_for(peers[i].login_id, 0);
            if (set)
                set->used = 0;
            memset(&peers[i], 0, sizeof(peers[i]));
            rebuild_talkgroups();
            tgsets_save();
        }
    }
}

static void send_to_peer(const struct peer *peer, const uint8_t *data,
                         size_t length)
{
    ssize_t sent = sendto(hotspot_socket, data, length, MSG_NOSIGNAL,
                          (const struct sockaddr *)&peer->address,
                          sizeof(peer->address));
    if (sent < 0) {
        if (verbose_logging)
            fprintf(stderr, "mmdvmserver: sendto peer %u failed: %s\n",
                    peer->id, strerror(errno));
        return;
    }
    ((struct peer *)peer)->tx_frames++;
    totals.to_peers++;
}

/* Spiegelung zwischen den Hotspots dieses Servers: ein Rahmen geht an jeden
 * Peer, der die Ziel-TG im passenden Zeitschlitz gebucht hat (oder der selbst
 * gerufen wird).  Der Absender bekommt nichts zurueck. */

/* Will dieser Hotspot einen Rahmen mit Ziel-TG dst im Zeitschlitz slot?
 * Einzelruf an seinen eigenen ID immer; sonst die gebuchten TGs des
 * Schlitzes.  Gar keine Buchung = keine Gruppenrufe, sonst gilt die
 * Buchung strikt je Schlitz. */
static int peer_wants_tg(uint32_t peer_id, int slot, uint32_t dst)
{
    if (dst && dst == peer_id)
        return 1;
    struct tg_set *set = tg_set_for(peer_id, 0);
    if (!set || (!set->n_ts1 && !set->n_ts2))
        return 0;                      /* nie etwas gebucht: nichts */
    uint32_t *list = (slot == 2) ? set->ts2 : set->ts1;
    int n = (slot == 2) ? set->n_ts2 : set->n_ts1;
    for (int k = 0; k < n; k++)
        if (list[k] == dst)
            return 1;
    return 0;
}

/* Presence-Broadcast der Java-Clients: DMRD-Datenrahmen mit Ziel 0,
 * Magic MMT1 und Typ 0x02 (Chat-Protokoll). Wird an alle Peers gespiegelt,
 * unabhaengig von TG-Buchungen. */
static int is_presence_broadcast(const uint8_t *frame, size_t length,
                                 int slot, uint32_t dst)
{
    (void) slot;
    return length == DMRD_LENGTH && dst == 0 && (frame[15] & 0x20u) &&
           (frame[15] & 0x0Fu) == 0x07u &&
           memcmp(frame + 20, "MMT1", 4) == 0 && frame[24] == 0x02u;
}

static void mirror_to_peers(const uint8_t *frame, size_t length,
                            const struct sockaddr_in *origin,
                            int slot, uint32_t dst)
{
    if (length != DMRD_LENGTH)
        return;
    uint8_t out[DMRD_LENGTH];
    memcpy(out, frame, length);
    int presence = is_presence_broadcast(frame, length, slot, dst);

    for (int i = 0; i < MAX_PEERS; i++) {
        if (!peers[i].used)
            continue;
        if (origin && peers[i].address.sin_addr.s_addr == origin->sin_addr.s_addr &&
            peers[i].address.sin_port == origin->sin_port)
            continue;

        if (!presence && !peer_wants_tg(peers[i].login_id, slot, dst))
            continue;

        out[11] = (uint8_t)(peers[i].id >> 24);
        out[12] = (uint8_t)(peers[i].id >> 16);
        out[13] = (uint8_t)(peers[i].id >> 8);
        out[14] = (uint8_t)peers[i].id;
        send_to_peer(&peers[i], out, sizeof(out));
    }
}

/* ---------------------------------------------------------------- router */

static int router_connect(void)
{
    last_connect_attempt = time(NULL);
    if (router_socket >= 0) {
        close(router_socket);
        router_socket = -1;
    }
    int socket_type = router_use_tcp ? SOCK_STREAM : SOCK_DGRAM;
    int fd = socket(AF_INET, socket_type, 0);
    if (fd < 0) {
        fprintf(stderr, "mmdvmserver: socket: %s\n", strerror(errno));
        return -1;
    }
    if (connect(fd, (struct sockaddr *)&router_address,
                sizeof(router_address)) != 0) {
        if (verbose_logging)
            fprintf(stderr, "mmdvmserver: connect router: %s\n", strerror(errno));
        close(fd);
        return -1;
    }
    router_socket = fd;
    fprintf(stderr, "mmdvmserver: datarouter uplink connected (%s)\n",
            router_use_tcp ? "tcp" : "udp");
    return 0;
}

static int send_router_raw(const uint8_t *packet, size_t length)
{
    if (router_socket < 0)
        return -1;
    if (router_use_tcp)
        return send_all_fd(router_socket, packet, length);
    ssize_t sent = send(router_socket, packet, length, 0);
    return (sent == (ssize_t)length) ? 0 : -1;
}

static void send_destination_announce(void)
{
    if (router_socket < 0)
        return;

    uint8_t payload[9 + 1 + 10 * 256];
    memset(payload, 0, sizeof(payload));

    /* Ziele: Talkgroups + eingeloggte Teilnehmer (Peers) + aktive User.
     * Die IDs machen die Hotspots direkt rueckrufbar. */
    uint64_t ids[255];
    int n = 0;
    for (int i = 0; i < talkgroup_count && n < 255; i++)
        ids[n++] = talkgroups[i];
    for (int i = 0; i < MAX_PEERS && n < 255; i++) {
        if (!peers[i].used || !peers[i].id)
            continue;
        int dup = 0;
        for (int k = 0; k < n; k++)
            if (ids[k] == peers[i].id) { dup = 1; break; }
        if (!dup)
            ids[n++] = peers[i].id;
    }
    for (int i = 0; i < MAX_USERS && n < 255; i++) {
        if (!users[i].used || !users[i].id)
            continue;
        int dup = 0;
        for (int k = 0; k < n; k++)
            if (ids[k] == users[i].id) { dup = 1; break; }
        if (!dup)
            ids[n++] = users[i].id;
    }
    if (!n)
        return;
    size_t offset = 9;
    payload[8] = 0;                       /* no type entries */
    payload[offset++] = (uint8_t)n;
    for (int i = 0; i < n; i++) {
        write_be64(payload + offset, ids[i]);
        payload[offset + 8] = DR_TYPE_DMR;
        payload[offset + 9] = 0;          /* metric */
        offset += 10;
    }

    write_be32(payload, 0x4d4d4456u);     /* origin "MMDV" */
    write_be32(payload + 4, ++announce_seq);

    struct dr_packet_stub {
        uint8_t type;
        uint8_t hops;
        uint8_t max_hops;
    };

    uint8_t packet[DR_HEADER_LEN + sizeof(payload)];
    memset(packet, 0, DR_HEADER_LEN);
    packet[0] = 'D'; packet[1] = 'R'; packet[2] = 'T'; packet[3] = 'R';
    packet[4] = DR_PROTOCOL_VERSION;
    packet[5] = 4;                        /* routing information */
    packet[8] = 32;
    write_be64(packet + 12, next_packet_id++);
    write_be64(packet + 20, now_ms());
    write_be32(packet + 28, 0x4d4d4456u);
    write_be32(packet + 48, (uint32_t)offset);
    write_be32(packet + 52, crc32_datarouter(packet, 52));
    memcpy(packet + DR_HEADER_LEN, payload, offset);

    if (send_router_raw(packet, DR_HEADER_LEN + offset) < 0) {
        if (router_use_tcp) {
            close(router_socket);
            router_socket = -1;
        }
        return;
    }
    if (verbose_logging)
        fprintf(stderr, "mmdvmserver: announced %d destinations (TGs + IDs)\n", n);
}

static void client_label(char *out, size_t size, const char *name,
                         const char *version)
{
    static const char months[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
    const char *d = __DATE__;          /* "Mmm dd yyyy" */
    int month = 1;
    for (int i = 0; i < 12; i++) {
        if (!strncmp(d, months + i * 3, 3)) {
            month = i + 1;
            break;
        }
    }
    snprintf(out, size, "%s %s %04d-%02d-%02d %s", name, version,
             atoi(d + 7), month, atoi(d + 4), __TIME__);
}

static void send_heartbeat(void)
{
    if (router_socket < 0)
        return;
    char info[64];
    client_label(info, sizeof(info), "mmdvmserver", "1.0");
    /* Typen fuer den Router: nur diese bekommt das Programm */
    int info_length = (int)strlen(info);
    { size_t l = strlen(info); snprintf(info + l, sizeof(info) - l, "|32"); }
    info_length = (int)strlen(info);
    uint8_t packet[DR_HEADER_LEN + 1 + sizeof(info)];
    memset(packet, 0, DR_HEADER_LEN);
    packet[0] = 'D'; packet[1] = 'R'; packet[2] = 'T'; packet[3] = 'R';
    packet[4] = DR_PROTOCOL_VERSION;
    packet[5] = 1;
    packet[8] = 32;
    write_be64(packet + 12, next_packet_id++);
    write_be64(packet + 20, now_ms());
    write_be32(packet + 28, 0x4d4d4456u);   /* origin "MMDV" */
    memcpy(packet + DR_HEADER_LEN, info, (size_t)info_length);
    write_be32(packet + 48, (uint32_t)info_length);
    write_be32(packet + 52, crc32_datarouter(packet, 52));
    if (send_router_raw(packet, DR_HEADER_LEN + (size_t)info_length) < 0
        && router_use_tcp) {
        close(router_socket);
        router_socket = -1;
    }
}

static void forward_raw_to_router(const uint8_t *frame, size_t length)
{
    if (length < 10 || length > DMRD_LENGTH) {
        totals.dropped++;
        return;
    }
    if (router_socket < 0)
        return;

    uint8_t packet[DR_HEADER_LEN + DMRD_LENGTH];
    memset(packet, 0, DR_HEADER_LEN);
    packet[0] = 'D'; packet[1] = 'R'; packet[2] = 'T'; packet[3] = 'R';
    packet[4] = DR_PROTOCOL_VERSION;
    packet[5] = DR_TYPE_DMR;
    packet[8] = 32;

    uint32_t source = ((uint32_t)frame[4] << 16) |
                      ((uint32_t)frame[5] << 8) | frame[6];
    write_be64(packet + 12, next_packet_id++);
    write_be64(packet + 20, now_ms());
    write_be32(packet + 28, 0x4d4d4456u);
    write_be64(packet + 32, source);
    write_be64(packet + 40, 0);
    write_be32(packet + 48, (uint32_t)length);
    write_be32(packet + 52, crc32_datarouter(packet, 52));
    memcpy(packet + DR_HEADER_LEN, frame, length);

    if (send_router_raw(packet, DR_HEADER_LEN + length) < 0) {
        if (router_use_tcp) {
            close(router_socket);
            router_socket = -1;
        }
        return;
    }
    totals.to_router++;
    if (verbose_logging)
        fprintf(stderr, "mmdvmserver: %.4s %zu bytes to router\n", frame,
                length);
}

static void forward_to_router(const uint8_t *frame, size_t length)
{
    if (length != DMRD_LENGTH) {
        totals.dropped++;
        return;
    }
    if (router_socket < 0)
        return;

    uint8_t packet[DR_HEADER_LEN + DMRD_LENGTH];
    memset(packet, 0, DR_HEADER_LEN);
    packet[0] = 'D'; packet[1] = 'R'; packet[2] = 'T'; packet[3] = 'R';
    packet[4] = DR_PROTOCOL_VERSION;
    packet[5] = DR_TYPE_DMR;
    packet[8] = 32;

    uint32_t source = ((uint32_t)frame[5] << 16) |
                      ((uint32_t)frame[6] << 8) | frame[7];
    uint32_t destination = ((uint32_t)frame[8] << 16) |
                           ((uint32_t)frame[9] << 8) | frame[10];

    write_be64(packet + 12, next_packet_id++);
    write_be64(packet + 20, now_ms());
    write_be32(packet + 28, 0x4d4d4456u);   /* origin "MMDV" */
    write_be64(packet + 32, source);
/* Ziel ist die DMR-TG bzw. Teilnehmer-ID: der Router stellt nur an
     * Standorte zu, die dieses Ziel angekuendigt haben. dst 0 waere
     * Rundruf an alle. */
    write_be64(packet + 40, destination);
    write_be32(packet + 48, (uint32_t)length);
    write_be32(packet + 52, crc32_datarouter(packet, 52));
    memcpy(packet + DR_HEADER_LEN, frame, length);

    if (send_router_raw(packet, DR_HEADER_LEN + length) < 0) {
        if (router_use_tcp) {
            close(router_socket);
            router_socket = -1;
        }
        return;
    }
    totals.to_router++;
    if (verbose_logging)
        fprintf(stderr, "mmdvmserver: DMRD %u -> %u to router\n",
                source, destination);
}

/* Sequenz-Beobachtung im Zulauf vom Router: Luecken und Doppel zaehlen,
 * damit man "Verlust im Netz" von "Verlust auf dem letzten Meter" trennen
 * kann.  Ein DMRD-Frame traegt seine Sequenz in Byte 4. */
#define SEQ_TRACK 64
/* MMDVM zaehlt Verlust am Rahmennummer-Feld N im DMRD-Frame: Byte 15, untere
 * vier Bit, 0..5 im Superframe.  Byte 4 ist dagegen nur die Sequenz des
 * Netzwerkpakets und sagt nichts ueber Verlust aus. */
struct seq_track { uint32_t stream; uint8_t last; uint8_t slot; int used; };
static struct seq_track seq_tab[SEQ_TRACK];
static uint64_t seq_gaps, seq_dups, seq_frames;

static void seq_observe(uint32_t stream, uint8_t field)
{
    if (!stream)
        return;
    seq_frames++;

    uint8_t slot = (field & 0x80) ? 2 : 1;
    int sync = (field & 0x30) != 0;          /* data or voice sync */
    uint8_t n = (uint8_t)(field & 0x0F);
    if (n > 5)                                /* kein Rahmennummer-Feld */
        return;

    for (int i = 0; i < SEQ_TRACK; i++) {
        struct seq_track *t = &seq_tab[i];
        if (!t->used || t->stream != stream || t->slot != slot)
            continue;
        if (sync || !t->used) {
            t->last = n;
            return;
        }
        int expect = (t->last + 1) % 6;
        if (n == expect) {
            t->last = n;
        } else if (n == t->last) {
            seq_dups++;
        } else {
            seq_gaps += (uint64_t)((n - t->last - 1 + 6) % 6);
            t->last = n;
        }
        return;
    }
    for (int i = 0; i < SEQ_TRACK; i++) {
        if (!seq_tab[i].used) {
            seq_tab[i].used = 1;
            seq_tab[i].stream = stream;
            seq_tab[i].slot = slot;
            seq_tab[i].last = n;
            return;
        }
    }
}

static void handle_router_packet(const uint8_t *packet, size_t length)
{
    if (length < DR_HEADER_LEN)
        return;
    if (read_be32(packet) != 0x44525452u ||
        packet[4] != DR_PROTOCOL_VERSION)
        return;
    if (packet[5] != DR_TYPE_DMR)
        return;
    uint32_t payload_length = read_be32(packet + 48);
    if (payload_length < 10 || payload_length > DMRD_LENGTH ||
        DR_HEADER_LEN + (size_t)payload_length != length)
        return;
    if (read_be32(packet + 52) != crc32_datarouter(packet, 52))
        return;

    const uint8_t *frame = packet + DR_HEADER_LEN;
    if (payload_length != DMRD_LENGTH) {
        /* talker alias (DMRA) and GPS (DMRG) are passed through unchanged */
        if (memcmp(frame, "DMRA", 4) == 0 || memcmp(frame, "DMRG", 4) == 0) {
            for (int i = 0; i < MAX_PEERS; i++)
                if (peers[i].used)
                    send_to_peer(&peers[i], frame, payload_length);
        }
        return;
    }
    if (memcmp(frame, "DMRD", 4) != 0)
        return;

    uint8_t out[DMRD_LENGTH];
    memcpy(out, frame, DMRD_LENGTH);

    uint32_t src = ((uint32_t)out[5] << 16) | ((uint32_t)out[6] << 8) | out[7];
    uint32_t dst = ((uint32_t)out[8] << 16) | ((uint32_t)out[9] << 8) | out[10];
    uint32_t stream = ((uint32_t)out[16] << 24) | ((uint32_t)out[17] << 16) |
                      ((uint32_t)out[18] << 8) | out[19];
    int slot = (out[15] & 0x80) ? 2 : 1;
    int presence = is_presence_broadcast(out, DMRD_LENGTH, slot, dst);

    seq_observe(stream, out[15]);

    for (int i = 0; i < MAX_PEERS; i++) {
        if (!peers[i].used)
            continue;
        /* Auch Rahmen aus dem Netz nur an Hotspots, die die TG gebucht
         * haben - sonst kommt z.B. TG 2627 bei Geraeten heraus, die sie
         * nie abonniert haben. Presence-Broadcast geht an alle. */
        if (!presence && !peer_wants_tg(peers[i].login_id, slot, dst))
            continue;

        out[11] = (uint8_t)(peers[i].id >> 24);
        out[12] = (uint8_t)(peers[i].id >> 16);
        out[13] = (uint8_t)(peers[i].id >> 8);
        out[14] = (uint8_t)peers[i].id;

        /* Calls that come from the network (echo, parrot, another master)
         * towards this hotspot belong in the event log as well. */
        if ((out[15] & 0x40u) && stream && dst &&
            stream != peers[i].last_tx_stream) {
            char detail[80];
            char sbuf[16], dbuf[16];
            int individual = (dst == peers[i].id);
            snprintf(detail, sizeof(detail), "NET %s %s %s TS%d",
                     id_text(src, sbuf, sizeof(sbuf)),
                     individual ? "->" : "TG",
                     id_text(dst, dbuf, sizeof(dbuf)), slot);
            /* id = caller, same meaning as in the hotspot-side event */
            event_add("call", src, detail);
            peers[i].last_tx_stream = stream;
        }

        send_to_peer(&peers[i], out, sizeof(out));
    }
}

/* --------------------------------------------------------------- hotspot */

static void send_login_ack(const struct sockaddr_in *address, uint32_t id,
                           int accept)
{
    uint8_t buffer[10];
    memcpy(buffer, "RPTACK", 6);
    buffer[6] = (uint8_t)(id >> 24);
    buffer[7] = (uint8_t)(id >> 16);
    buffer[8] = (uint8_t)(id >> 8);
    buffer[9] = (uint8_t)id;
    (void)accept;
    sendto(hotspot_socket, buffer, sizeof(buffer), MSG_NOSIGNAL,
           (const struct sockaddr *)address, sizeof(*address));
}

static void send_login_nak(const struct sockaddr_in *address, uint32_t id)
{
    uint8_t buffer[10];
    memcpy(buffer, "MSTNAK", 6);
    buffer[6] = (uint8_t)(id >> 24);
    buffer[7] = (uint8_t)(id >> 16);
    buffer[8] = (uint8_t)(id >> 8);
    buffer[9] = (uint8_t)id;
    sendto(hotspot_socket, buffer, sizeof(buffer), MSG_NOSIGNAL,
           (const struct sockaddr *)address, sizeof(*address));
}

/* --------------------------------------------------------------- echo */

#define MAX_ECHO_FRAMES 512

struct echo_capture {
    int used;
    uint32_t peer_id;
    uint32_t stream;
    int count;
    struct sockaddr_in address;
    uint8_t frames[MAX_ECHO_FRAMES][DMRD_LENGTH];
};

static struct echo_capture echo;

static void *echo_replay_thread(void *arg)
{
    struct echo_capture *cap = arg;
    struct peer *peer = peer_find_address(&cap->address);
    if (!peer) {
        memset(cap, 0, sizeof(*cap));
        return NULL;
    }
    uint32_t stream = (uint32_t)(now_ms() & 0xFFFFFFFFu) | 1u;
    uint8_t out[DMRD_LENGTH];
    for (int i = 0; i < cap->count; i++) {
        memcpy(out, cap->frames[i], DMRD_LENGTH);
        out[4] = (uint8_t)(i % 6);
        out[5] = (uint8_t)(echo_tg >> 16);
        out[6] = (uint8_t)(echo_tg >> 8);
        out[7] = (uint8_t)echo_tg;
        out[8] = (uint8_t)(cap->peer_id >> 16);
        out[9] = (uint8_t)(cap->peer_id >> 8);
        out[10] = (uint8_t)cap->peer_id;
        out[11] = (uint8_t)(peer->id >> 24);
        out[12] = (uint8_t)(peer->id >> 16);
        out[13] = (uint8_t)(peer->id >> 8);
        out[14] = (uint8_t)peer->id;
        /* keep slot + sync/data flags, force a unit call */
        out[15] = (uint8_t)((out[15] & 0x9Fu) | 0x40u);
        out[16] = (uint8_t)(stream >> 24);
        out[17] = (uint8_t)(stream >> 16);
        out[18] = (uint8_t)(stream >> 8);
        out[19] = (uint8_t)stream;
        send_to_peer(peer, out, DMRD_LENGTH);
        usleep(60000);
    }
    if (verbose_logging)
        fprintf(stderr, "mmdvmserver: echoed %d frames on TG %u\n",
                cap->count, echo_tg);
    memset(cap, 0, sizeof(*cap));
    return NULL;
}

/* Returns 1 when the frame belongs to the echo service. */
static int echo_handle(const uint8_t *frame, const struct sockaddr_in *address,
                       uint32_t source, uint32_t destination, uint32_t stream)
{
    if (!echo_tg || destination != echo_tg)
        return 0;

    if (!echo.used || echo.stream != stream || echo.peer_id != source ||
        !same_endpoint(&echo.address, address)) {
        memset(&echo, 0, sizeof(echo));
        echo.used = 1;
        echo.peer_id = source;
        echo.stream = stream;
        echo.address = *address;
    }
    if (echo.count < MAX_ECHO_FRAMES)
        memcpy(echo.frames[echo.count++], frame, DMRD_LENGTH);

    int terminator = ((frame[15] & 0x30) == 0x20) && ((frame[15] & 0x0F) == 2);
    if (terminator || echo.count >= MAX_ECHO_FRAMES) {
        struct echo_capture *job = malloc(sizeof(*job));
        if (job) {
            *job = echo;
            memset(&echo, 0, sizeof(echo));
            pthread_t thread;
            if (pthread_create(&thread, NULL, echo_replay_thread, job) == 0)
                pthread_detach(thread);
            else
                free(job);
        } else {
            memset(&echo, 0, sizeof(echo));
        }
    }
    return 1;
}

static void handle_hotspot_datagram(const uint8_t *data, size_t length,
                                    const struct sockaddr_in *address)
{
    if (length < 4)
        return;

    if (!memcmp(data, "RPTL", 4) && length >= 8) {
        uint32_t id = read_be32(data + 4);
        struct peer *peer = peer_create(id, address);
        if (!peer) {
            send_login_nak(address, id);
            return;
        }
        peer->logged_in = 0;
        peer->salt = (uint32_t)(now_ms() & 0xFFFFFFFFu) ^ (id * 2654435761u);
        /* DMR+ sends the challenge salt inside the RPTACK payload. */
        uint8_t salt_packet[10];
        memcpy(salt_packet, "RPTACK", 6);
        write_be32(salt_packet + 6, peer->salt);
        sendto(hotspot_socket, salt_packet, sizeof(salt_packet), MSG_NOSIGNAL,
               (const struct sockaddr *)address, sizeof(*address));
        if (verbose_logging)
            fprintf(stderr, "mmdvmserver: login request from %u\n", id);
        return;
    }

    if (!memcmp(data, "RPTK", 4) && length >= 40) {
        uint32_t id = read_be32(data + 4);
        struct peer *peer = peer_create(id, address);
        if (!peer) {
            send_login_nak(address, id);
            return;
        }
        int accepted = 1;
        if (hotspot_password[0]) {
            struct sha256_ctx ctx;
            uint8_t digest[32];
            uint8_t salt[4];
            write_be32(salt, peer->salt);
            sha256_init(&ctx);
            sha256_update(&ctx, salt, 4);
            sha256_update(&ctx, (const uint8_t *)hotspot_password,
                          strlen(hotspot_password));
            sha256_final(&ctx, digest);
            accepted = memcmp(digest, data + 8, 32) == 0;
        }
        if (!accepted) {
            fprintf(stderr, "mmdvmserver: peer %u failed authentication\n", id);
            send_login_nak(address, id);
            return;
        }
        peer->logged_in = 1;
        peer->last_heard = time(NULL);
        event_add("login", peer->id, peer->callsign);
        rebuild_talkgroups();
        send_login_ack(address, id, 1);
        return;
    }

    /* RPTCL = Abschied (Close) beim Trennen/Reconnect: "RPTCL" + 4 Byte ID.
     * Nicht als RPTC interpretieren (das ID-Feld waere um ein Byte
     * verschoben und ergaebe Phantom-IDs wie 12750774). */
    if (!memcmp(data, "RPTCL", 5) && length >= 9) {
        struct peer *peer = peer_find_address(address);
        if (peer) {
            event_add("disconnect", peer->id, "");
            struct tg_set *set = tg_set_for(peer->login_id, 0);
            if (set)
                set->used = 0;
            memset(peer, 0, sizeof(*peer));
            rebuild_talkgroups();
            tgsets_save();
        }
        return;
    }
    if (!memcmp(data, "DTCCL", 5))
        return;

    if (!memcmp(data, "RPTC", 4) || !memcmp(data, "RPTO", 4)) {
        uint32_t id = read_be32(data + 4);
        struct peer *peer = peer_create(id, address);
        if (peer) {
            peer->logged_in = 1;
            peer->last_heard = time(NULL);
            if (length > 8) {
                int before = talkgroup_count;
                uint32_t list[MAX_SET_TGS];
                int n = parse_options_list((const char *)data + 8,
                                           length - 8, list, MAX_SET_TGS);
                /* RPTC traegt die 302-Byte-Stationinfo und keine TG-Liste;
                 * nur eine nichtleere Optionsliste (RPTO) darf das Set
                 * aendern, sonst loescht jedes RPTC die Buchungen. */
                if (n > 0) {
                    struct tg_set *set = tg_set_for(peer->login_id, 1);
                    if (set) {
                        set->count = n;
                        memcpy(set->tgs, list, sizeof(uint32_t) * (size_t)n);
                        set->n_ts1 = 0;
                        set->n_ts2 = 0;
                        parse_options_set((const char *)data + 8, length - 8, set);
                        set->updated = time(NULL);
                    }
                    rebuild_talkgroups();
                    tgsets_save();
                    last_announce = 0;   /* announce again with the new IDs */
                }
                if (verbose_logging)
                    fprintf(stderr,
                            "mmdvmserver: options from %u: %.*s (%d new talkgroups)\n",
                            id, (int)(length - 8), (const char *)data + 8,
                            talkgroup_count - before);
                last_announce = 0;   /* announce again with the new IDs */
            }
            send_login_ack(address, id, 1);
        }
        return;
    }

    if (!memcmp(data, "RPTPING", 7)) {
        if (length >= 11) {
            uint32_t id = read_be32(data + 7);
            struct peer *peer = peer_find_address(address);
            if (!peer && id)
                peer = peer_create(id, address);
            if (peer) {
                peer->last_heard = time(NULL);
                peer->logged_in = 1;
                rebuild_talkgroups();
            }
        }
        uint8_t pong[10];
        memcpy(pong, "MSTPONG", 7);
        pong[7] = 0; pong[8] = 0; pong[9] = 0;
        sendto(hotspot_socket, pong, sizeof(pong), MSG_NOSIGNAL,
               (const struct sockaddr *)address, sizeof(*address));
        return;
    }

    if (!memcmp(data, "DMRP", 4))
        return;                       /* keep-alive ping from MMDVMHost */

    if (!memcmp(data, "DMRA", 4) || !memcmp(data, "DMRG", 4)) {
        forward_raw_to_router(data, length);
        return;
    }

    if (!memcmp(data, "DMRD", 4)) {
        if (length != DMRD_LENGTH)
            return;
        uint32_t id = ((uint32_t)data[11] << 24) | ((uint32_t)data[12] << 16) |
                      ((uint32_t)data[13] << 8) | data[14];
        uint32_t destination = ((uint32_t)data[8] << 16) |
                               ((uint32_t)data[9] << 8) | data[10];
        /* Peers entstehen nur beim Login (RPTL/RPTK/RPTC) oder Ping eines
         * bekannten Hotspots. Aus einzelnen DMRD-Frames keine neuen Peers
         * anlegen: das Feld Bytes 11..14 ist nicht bei jedem Client die
         * Hotspot-ID und erzeugte Phantom-Peers mit seltsamen IDs. */
        struct peer *peer = peer_find_address(address);
        (void)id;
        if (peer) {
            peer->last_heard = time(NULL);
            peer->rx_frames++;
        }
        /* Learn the destination so the router can be told where it lives.
         * Only group calls: an individual call's target is a subscriber, and
         * announcing it would make the router send those calls back here
         * (duplicate route next to the parrot that really answers). */
        if (destination && !(data[15] & 0x40)) {
            int before = talkgroup_count;
            talkgroups_add(destination);
            if (talkgroup_count != before)
                last_announce = 0;
        }
        uint32_t stream = ((uint32_t)data[16] << 24) |
                          ((uint32_t)data[17] << 16) |
                          ((uint32_t)data[18] << 8) | data[19];
        uint32_t source = ((uint32_t)data[5] << 16) | ((uint32_t)data[6] << 8) |
                          data[7];
        int slot = (data[15] & 0x80) ? 2 : 1;
        user_touch(source, destination, slot);

        /* Wer auf einer TG sendet, hat sie damit gebucht - das gehoert in
         * die Liste des Peers fuer genau diesen Zeitschlitz. */
        if (peer && destination) {
            struct tg_set *set = tg_set_for(peer->login_id, 1);
            if (set) {
                uint32_t *list = (slot == 2) ? set->ts2 : set->ts1;
                int *n = (slot == 2) ? &set->n_ts2 : &set->n_ts1;
                int known = 0;
                for (int k = 0; k < *n; k++)
                    if (list[k] == destination) { known = 1; break; }
                if (!known && *n < MAX_SET_TGS) {
                    list[(*n)++] = destination;
                    tg_set_sync(set);
                    set->updated = time(NULL);
                    rebuild_talkgroups();
                    tgsets_save();
                    last_announce = 0;
                }
            }
        }
        if (peer && stream && stream != peer->last_stream) {
            char detail[80];
            char sbuf[16], dbuf[16];
            int individual = (data[15] & 0x40) != 0;
            snprintf(detail, sizeof(detail), "RF %s %s %s TS%d",
                     id_text(source, sbuf, sizeof(sbuf)),
                     individual ? "->" : "TG",
                     id_text(destination, dbuf, sizeof(dbuf)), slot);
            event_add("call", source, detail);
            peer->last_stream = stream;
        }
        if (verbose_logging && source && source != id)
            fprintf(stderr, "mmdvmserver: user %u on TG %u (slot %d)\n",
                    source, destination, slot);
        if (echo_handle(data, address, id, destination, stream))
            return;
        /* Erst die anderen Hotspots hier bedienen, dann in den Router. */
        mirror_to_peers(data, length, address, slot, destination);
        forward_to_router(data, length);
        return;
    }

    if (verbose_logging)
        fprintf(stderr, "mmdvmserver: unknown packet (%.4s, %zu bytes)\n",
                data, length);
}

/* ------------------------------------------------------------------- API */

static void iso_time(time_t when, char *out, size_t cap)
{
    struct tm tm;
    gmtime_r(&when, &tm);
    strftime(out, cap, "%Y-%m-%dT%H:%M:%SZ", &tm);
}

static size_t json_escape(char *out, size_t cap, const char *text)
{
    size_t o = 0;
    for (const char *p = text; *p && o + 2 < cap; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '"' || c == '\\') {
            out[o++] = '\\';
            out[o++] = (char)c;
        } else if (c < 0x20) {
            o += (size_t)snprintf(out + o, cap - o, "\\u%04x", c);
        } else {
            out[o++] = (char)c;
        }
    }
    if (o < cap)
        out[o] = 0;
    return o;
}

static size_t api_status(char *out, size_t cap)
{
    char when[32];
    iso_time(time(NULL), when, sizeof(when));
    int peer_count = 0;
    for (int i = 0; i < MAX_PEERS; i++)
        if (peers[i].used)
            peer_count++;
    int user_count = 0;
    for (int i = 0; i < MAX_USERS; i++)
        if (users[i].used)
            user_count++;
    size_t o = (size_t)snprintf(out, cap,
        "{\"program\":\"mmdvmserver\",\"version\":\"1.0\","
        "\"build\":\"%s %s\",\"time\":\"%s\",\"uptime\":%ld,"
        "\"hotspot_port\":%u,\"router\":\"%s:%u\",\"transport\":\"%s\","
        "\"auth\":\"%s\",\"peers\":%d,\"users\":%d,"
        "\"to_router\":%llu,\"to_peers\":%llu,\"dropped\":%llu,"
        "\"seq_frames\":%llu,\"seq_gaps\":%llu,\"seq_dups\":%llu,"
        "\"talkgroups\":[",
        __DATE__, __TIME__, when, (long)(time(NULL) - start_time),
        hotspot_port, router_text_global, router_port_global,
        router_use_tcp ? "tcp" : "udp",
        hotspot_password[0] ? "password" : "open",
        peer_count, user_count,
        (unsigned long long)totals.to_router,
        (unsigned long long)totals.to_peers,
        (unsigned long long)totals.dropped,
        (unsigned long long)seq_frames,
        (unsigned long long)seq_gaps,
        (unsigned long long)seq_dups);

    for (int i = 0; i < talkgroup_count && o < cap; i++) {
        int n = snprintf(out + o, cap - o, "%s%u",
                         i ? "," : "", talkgroups[i]);
        if (n < 0 || (size_t)n >= cap - o)
            break;
        o += (size_t)n;
    }
    if (o < cap) {
        int n = snprintf(out + o, cap - o, "]}");
        if (n > 0)
            o += (size_t)n;
    }
    return o;
}

static size_t api_peers(char *out, size_t cap)
{
    size_t o = 0;
    o += (size_t)snprintf(out + o, cap - o, "{\"peers\":[");
    int first = 1;
    for (int i = 0; i < MAX_PEERS; i++) {
        if (!peers[i].used)
            continue;
        char address[64], when[32], call[64];
        inet_ntop(AF_INET, &peers[i].address.sin_addr, address, sizeof(address));
        iso_time(peers[i].last_heard, when, sizeof(when));
        const char *name = peers[i].callsign[0] ? peers[i].callsign
                                                : callsign_lookup(peers[i].id);
        json_escape(call, sizeof(call), name ? name : "");
        o += (size_t)snprintf(out + o, cap - o,
            "%s{\"id\":%u,\"login_id\":%u,\"callsign\":\"%s\",\"address\":\"%s:%u\","
            "\"logged_in\":%s,\"last_heard\":\"%s\","
            "\"rx_frames\":%llu,\"tx_frames\":%llu,\"talkgroups\":[",
            first ? "" : ",", peers[i].id, peers[i].login_id, call, address,
            ntohs(peers[i].address.sin_port),
            peers[i].logged_in ? "true" : "false", when,
            (unsigned long long)peers[i].rx_frames,
            (unsigned long long)peers[i].tx_frames);
        struct tg_set *set = tg_set_for(peers[i].login_id, 0);
        if (set) {
            for (int k = 0; k < set->count; k++)
                o += (size_t)snprintf(out + o, cap - o, "%s%u",
                                      k ? "," : "", set->tgs[k]);
        }
        o += (size_t)snprintf(out + o, cap - o, "],\"ts1\":[");
        if (set) {
            for (int k = 0; k < set->n_ts1; k++)
                o += (size_t)snprintf(out + o, cap - o, "%s%u",
                                      k ? "," : "", set->ts1[k]);
        }
        o += (size_t)snprintf(out + o, cap - o, "],\"ts2\":[");
        if (set) {
            for (int k = 0; k < set->n_ts2; k++)
                o += (size_t)snprintf(out + o, cap - o, "%s%u",
                                      k ? "," : "", set->ts2[k]);
        }
        o += (size_t)snprintf(out + o, cap - o, "]}");
        first = 0;
    }
    o += (size_t)snprintf(out + o, cap - o, "]}");
    return o;
}

static size_t api_users(char *out, size_t cap)
{
    size_t o = 0;
    o += (size_t)snprintf(out + o, cap - o, "{\"users\":[");
    int first = 1;
    time_t now = time(NULL);
    for (int i = 0; i < MAX_USERS; i++) {
        if (!users[i].used)
            continue;
        char when[32], call[64];
        iso_time(users[i].last, when, sizeof(when));
        const char *name = callsign_lookup(users[i].id);
        json_escape(call, sizeof(call), name ? name : "");
        o += (size_t)snprintf(out + o, cap - o,
            "%s{\"id\":%u,\"callsign\":\"%s\",\"tg\":%u,\"slot\":%d,"
            "\"last\":\"%s\",\"seconds_ago\":%ld,\"frames\":%llu,"
            "\"talking\":%s}",
            first ? "" : ",", users[i].id, call, users[i].tg, users[i].slot,
            when, (long)(now - users[i].last),
            (unsigned long long)users[i].frames,
            (now - users[i].last) <= 2 ? "true" : "false");
        first = 0;
    }
    o += (size_t)snprintf(out + o, cap - o, "]}");
    return o;
}

static size_t api_metrics(char *out, size_t cap)
{
    size_t o = 0;
    o += (size_t)snprintf(out + o, cap - o,
        "# HELP mmdvmserver_to_router DMRD frames forwarded to the datarouter\n"
        "# TYPE mmdvmserver_to_router counter\n"
        "mmdvmserver_to_router %llu\n"
        "# HELP mmdvmserver_to_peers DMRD frames sent back to hotspots\n"
        "# TYPE mmdvmserver_to_peers counter\n"
        "mmdvmserver_to_peers %llu\n"
        "# HELP mmdvmserver_dropped DMRD frames dropped\n"
        "# TYPE mmdvmserver_dropped counter\n"
        "mmdvmserver_dropped %llu\n",
        (unsigned long long)totals.to_router,
        (unsigned long long)totals.to_peers,
        (unsigned long long)totals.dropped);
    for (int i = 0; i < MAX_PEERS; i++) {
        if (!peers[i].used)
            continue;
        char address[64];
        inet_ntop(AF_INET, &peers[i].address.sin_addr, address, sizeof(address));
        o += (size_t)snprintf(out + o, cap - o,
            "mmdvmserver_peer_frames{id=\"%u\",address=\"%s:%u\"} %llu\n",
            peers[i].id, address, ntohs(peers[i].address.sin_port),
            (unsigned long long)peers[i].rx_frames);
    }
    return o;
}

static size_t api_events(char *out, size_t cap, int limit)
{
    size_t o = 0;
    o += (size_t)snprintf(out + o, cap - o, "{\"events\":[");
    int first = 1;
    if (limit > MAX_EVENTS)
        limit = MAX_EVENTS;
    for (int i = 1; i <= limit; i++) {
        int index = (event_next - i + MAX_EVENTS * 2) % MAX_EVENTS;
        struct event *e = &events[index];
        if (!e->when)
            continue;
        char when[32], detail[128];
        iso_time(e->when, when, sizeof(when));
        json_escape(detail, sizeof(detail), e->detail);
        o += (size_t)snprintf(out + o, cap - o,
            "%s{\"time\":\"%s\",\"kind\":\"%s\",\"id\":%u,\"detail\":\"%s\"}",
            first ? "" : ",", when, e->kind, e->id, detail);
        first = 0;
    }
    o += (size_t)snprintf(out + o, cap - o, "]}");
    return o;
}

static void api_reply(int fd, int status, const char *reason,
                      const char *type, const char *body, size_t length)
{
    char header[256];
    int n = snprintf(header, sizeof(header),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %zu\r\n"
        "Access-Control-Allow-Origin: *\r\n"
        "Connection: close\r\n\r\n",
        status, reason, type, length);
    if (send(fd, header, (size_t)n, MSG_NOSIGNAL) < 0)
        return;
    size_t sent = 0;
    while (sent < length) {
        ssize_t w = send(fd, body + sent, length - sent, MSG_NOSIGNAL);
        if (w <= 0)
            break;
        sent += (size_t)w;
    }
}

static void api_handle_client(void)
{
    struct sockaddr_in peer;
    socklen_t peer_len = sizeof(peer);
    int fd = accept(api_socket, (struct sockaddr *)&peer, &peer_len);
    if (fd < 0)
        return;

    struct pollfd wait = { fd, POLLIN, 0 };
    if (poll(&wait, 1, 1000) <= 0) {
        close(fd);
        return;
    }

    char request[1024];
    ssize_t got = recv(fd, request, sizeof(request) - 1, 0);
    if (got <= 0) {
        close(fd);
        return;
    }
    request[got] = 0;

    char path[256] = "";
    if (sscanf(request, "GET %255s", path) != 1) {
        api_reply(fd, 400, "Bad Request", "application/json",
                  "{\"error\":\"bad request\"}", 23);
        close(fd);
        return;
    }

    if (api_token[0]) {
        char needle[96];
        snprintf(needle, sizeof(needle), "token=%s", api_token);
        if (!strstr(path, needle)) {
            api_reply(fd, 403, "Forbidden", "application/json",
                      "{\"error\":\"forbidden\"}", 20);
            close(fd);
            return;
        }
    }

    static char body[32768];
    size_t length = 0;
    const char *type = "application/json";
    int status = 200;

    if (!strncmp(path, "/api/status", 11))
        length = api_status(body, sizeof(body));
    else if (!strncmp(path, "/api/peers", 10))
        length = api_peers(body, sizeof(body));
    else if (!strncmp(path, "/api/users", 10))
        length = api_users(body, sizeof(body));
    else if (!strncmp(path, "/api/events", 11)) {
        int limit = 20;
        const char *limit_arg = strstr(path, "limit=");
        if (limit_arg)
            limit = atoi(limit_arg + 6);
        if (limit <= 0 || limit > MAX_EVENTS)
            limit = 20;
        length = api_events(body, sizeof(body), limit);
    } else if (!strncmp(path, "/metrics", 8)) {
        type = "text/plain; version=0.0.4";
        length = api_metrics(body, sizeof(body));
    } else {
        status = 404;
        length = (size_t)snprintf(body, sizeof(body),
                                  "{\"error\":\"not found\"}");
    }

    api_reply(fd, status, status == 200 ? "OK" : "Not Found", type, body,
              length);
    close(fd);
}

static int api_open(uint16_t port, const char *address)
{
    api_socket = socket(AF_INET, SOCK_STREAM, 0);
    if (api_socket < 0)
        return -1;
    int on = 1;
    setsockopt(api_socket, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));

    struct sockaddr_in local;
    memset(&local, 0, sizeof(local));
    local.sin_family = AF_INET;
    local.sin_port = htons(port);
    if (inet_pton(AF_INET, address, &local.sin_addr) != 1)
        local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(api_socket, (struct sockaddr *)&local, sizeof(local)) < 0) {
        fprintf(stderr, "mmdvmserver: api bind %s:%u: %s\n", address, port,
                strerror(errno));
        close(api_socket);
        api_socket = -1;
        return -1;
    }
    if (listen(api_socket, 8) < 0) {
        close(api_socket);
        api_socket = -1;
        return -1;
    }
    int flags = fcntl(api_socket, F_GETFL, 0);
    fcntl(api_socket, F_SETFL, flags | O_NONBLOCK);
    fprintf(stderr, "mmdvmserver: api http://%s:%u/api/status\n", address, port);
    return 0;
}

/* ------------------------------------------------------------------ main */

static void print_stats(void)
{
    fprintf(stderr,
            "mmdvmserver: to_router=%llu to_peers=%llu dropped=%llu peers=%d\n",
            (unsigned long long)totals.to_router,
            (unsigned long long)totals.to_peers,
            (unsigned long long)totals.dropped, MAX_PEERS);
}

static void print_usage(const char *program_name)
{
    fprintf(stderr,
        "usage: %s [options]\n"
        "  --router <host:port>     datarouter data interface "
                                        "(default 127.0.0.1:4500)\n"
        "  --port <port>            hotspot UDP port (default 62031)\n"
        "  --password <text>        login password for RPTK authentication\n"
        "  --tg <list>              talkgroups served here (announced, no expiry)\n"
        "  --options <string>       hotspot options string (TS1_1=1;TS1_2=232; ...)\n"
        "  --echo <tgid>            echo/parrot service for this talkgroup\n"
        "                           (default 0 = off)\n"
        "                           (default: accept every login)\n"
        "  --udp / --tcp            transport to the datarouter (default tcp)\n"
        "  --verbose                log peer logins and frames\n"
        "  --stats <seconds>        print counters periodically\n"
        "  --state <file>           Talkgroup-Zustand (default: neben dem Programm)\n"
        "  --api <host:port>        HTTP JSON API (default 0.0.0.0:8032)\n"
        "  --api-token <text>       require ?token=<text> on every API call\n"
        "  --callsigns <file>       DMRIds.dat for name lookup\n"
        "  --help\n"
        "\nAliases: -router, -p\n", program_name);
}

int main(int argc, char **argv)
{
    /* Zustandsdatei standardmaessig neben dem Programm ablegen. */
    {
        const char *slash = strrchr(argv[0], '/');
        if (slash)
            snprintf(tg_state_file, sizeof(tg_state_file), "%.*s/mmdvmserver.tgs",
                     (int)(slash - argv[0]), argv[0]);
        else
            snprintf(tg_state_file, sizeof(tg_state_file), "mmdvmserver.tgs");
    }

    next_packet_id = random_start_id();   /* Zufallsstart gegen ID-Kollisionen */
    if (resolve_endpoint("127.0.0.1:4500", &router_address, 4500) != 0) {
        fprintf(stderr, "mmdvmserver: bad default router address\n");
        return 1;
    }

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
            print_usage(argv[0]);
            return 0;
        } else if (!strcmp(argv[i], "--verbose") || !strcmp(argv[i], "-v")) {
            verbose_logging = 1;
        } else if (!strcmp(argv[i], "--udp")) {
            router_use_tcp = 0;
        } else if (!strcmp(argv[i], "--tcp")) {
            router_use_tcp = 1;
        } else if ((!strcmp(argv[i], "--router") ||
                    !strcmp(argv[i], "-router")) && i + 1 < argc) {
            if (resolve_endpoint(argv[++i], &router_address, 4500) != 0) {
                fprintf(stderr, "mmdvmserver: invalid router address\n");
                return 1;
            }
        } else if ((!strcmp(argv[i], "--port") ||
                    !strcmp(argv[i], "-p")) && i + 1 < argc) {
            hotspot_port = (uint16_t)atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--tg") && i + 1 < argc) {
            /* Talkgroups served by this hotspot: announced to the router and
             * never expired, independent of the hotspot option string. */
            char *save = NULL;
            for (char *t = strtok_r(argv[++i], ",; ", &save); t;
                 t = strtok_r(NULL, ",; ", &save)) {
                uint32_t tg = (uint32_t)strtoul(t, NULL, 10);
                if (tg && cfg_tg_count < MAX_TALKGROUPS)
                    cfg_tgs[cfg_tg_count++] = tg;
            }
            rebuild_talkgroups();
        } else if (!strcmp(argv[i], "--options") && i + 1 < argc) {
            /* Same string as in the hotspot config:
             * "TS1_1=1;TS1_2=232;TS2_1=2323" */
            const char *opt = argv[++i];
            parse_options(opt, strlen(opt));
            last_announce = 0;
        } else if (!strcmp(argv[i], "--echo") && i + 1 < argc) {
            echo_tg = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (!strcmp(argv[i], "--password") && i + 1 < argc) {
            snprintf(hotspot_password, sizeof(hotspot_password), "%s",
                     argv[++i]);
        } else if (!strcmp(argv[i], "--state") && i + 1 < argc) {
            snprintf(tg_state_file, sizeof(tg_state_file), "%s", argv[++i]);
        } else if (!strcmp(argv[i], "--api") && i + 1 < argc) {
            char host[64] = "127.0.0.1";
            const char *text = argv[++i];
            const char *colon = strrchr(text, ':');
            if (colon) {
                size_t n = (size_t)(colon - text);
                if (n && n < sizeof(host)) {
                    memcpy(host, text, n);
                    host[n] = 0;
                }
                api_port = (uint16_t)atoi(colon + 1);
            } else {
                api_port = (uint16_t)atoi(text);
            }
            snprintf(api_address, sizeof(api_address), "%s", host);
        } else if (!strcmp(argv[i], "--api-token") && i + 1 < argc) {
            snprintf(api_token, sizeof(api_token), "%s", argv[++i]);
        } else if (!strcmp(argv[i], "--callsigns") && i + 1 < argc) {
            snprintf(callsign_file, sizeof(callsign_file), "%s", argv[++i]);

        } else if (!strcmp(argv[i], "--stats") && i + 1 < argc) {
            stats_interval = atoi(argv[++i]);
            if (stats_interval < 0)
                stats_interval = 0;
        } else {
            fprintf(stderr, "mmdvmserver: unknown option %s\n", argv[i]);
            print_usage(argv[0]);
            return 1;
        }
    }

    if (!hotspot_port) {
        fprintf(stderr, "mmdvmserver: invalid port\n");
        return 1;
    }

    tgsets_load();

    hotspot_socket = socket(AF_INET, SOCK_DGRAM, 0);
    if (hotspot_socket < 0) {
        fprintf(stderr, "mmdvmserver: socket: %s\n", strerror(errno));
        return 1;
    }
    int reuse = 1;
    setsockopt(hotspot_socket, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    struct sockaddr_in local;
    memset(&local, 0, sizeof(local));
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_ANY);
    local.sin_port = htons(hotspot_port);
    if (bind(hotspot_socket, (struct sockaddr *)&local, sizeof(local)) < 0) {
        fprintf(stderr, "mmdvmserver: bind port %u: %s\n", hotspot_port,
                strerror(errno));
        return 1;
    }

    signal(SIGPIPE, SIG_IGN);
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    action.sa_handler = stop_handler;
    sigaction(SIGTERM, &action, NULL);
    sigaction(SIGINT, &action, NULL);

    fprintf(stderr, "mmdvmserver 1.0 build %s %s, pid %ld\n",
            __DATE__, __TIME__, (long)getpid());
    char router_text[64];
    inet_ntop(AF_INET, &router_address.sin_addr, router_text,
              sizeof(router_text));
    fprintf(stderr,
            "mmdvmserver: hotspot port %u, router %s:%u (%s), auth %s\n",
            hotspot_port, router_text, ntohs(router_address.sin_port),
            router_use_tcp ? "tcp" : "udp",
            hotspot_password[0] ? "password" : "open");

    start_time = time(NULL);
    snprintf(router_text_global, sizeof(router_text_global), "%s", router_text);
    router_port_global = ntohs(router_address.sin_port);
    if (callsign_file[0])
        load_callsigns(callsign_file);

    if (api_port)
        api_open(api_port, api_address);

    next_packet_id = ((uint64_t)time(NULL) << 20) ^ ((uint64_t)getpid() << 8) ^ 1u;
    router_connect();
    last_heartbeat = 0;
    last_stats = time(NULL);

    while (keep_running) {
        struct pollfd descriptors[3];
        int count = 0;
        descriptors[count].fd = hotspot_socket;
        descriptors[count].events = POLLIN;
        descriptors[count].revents = 0;
        count++;
        if (router_socket >= 0) {
            descriptors[count].fd = router_socket;
            descriptors[count].events = POLLIN;
            descriptors[count].revents = 0;
            count++;
        }
        if (api_socket >= 0) {
            descriptors[count].fd = api_socket;
            descriptors[count].events = POLLIN;
            descriptors[count].revents = 0;
            count++;
        }

        int ready = poll(descriptors, (nfds_t)count, 500);
        if (ready < 0) {
            if (errno == EINTR)
                continue;
            break;
        }

        for (int i = 0; i < count; i++) {
            if (!(descriptors[i].revents & POLLIN))
                continue;
            if (descriptors[i].fd == api_socket) {
                api_handle_client();
                continue;
            }
            if (descriptors[i].fd == hotspot_socket) {
                uint8_t buffer[MAX_DATAGRAM];
                struct sockaddr_in sender;
                socklen_t sender_length = sizeof(sender);
                ssize_t received = recvfrom(hotspot_socket, buffer,
                                            sizeof(buffer), 0,
                                            (struct sockaddr *)&sender,
                                            &sender_length);
                if (received > 0)
                    handle_hotspot_datagram(buffer, (size_t)received, &sender);
            } else if (descriptors[i].fd == router_socket) {
                if (router_use_tcp) {
                    uint8_t header[DR_HEADER_LEN];
                    if (receive_all_fd(router_socket, header,
                                       sizeof(header)) != 0) {
                        fprintf(stderr,
                                "mmdvmserver: datarouter connection closed, "
                                "reconnecting\n");
                        close(router_socket);
                        router_socket = -1;
                        break;
                    }
                    uint32_t payload_length = read_be32(header + 48);
                    if (payload_length > DR_MAX_PAYLOAD) {
                        fprintf(stderr,
                                "mmdvmserver: bad datarouter packet, "
                                "reconnecting\n");
                        close(router_socket);
                        router_socket = -1;
                        break;
                    }
                    uint8_t packet[DR_HEADER_LEN + DR_MAX_PAYLOAD];
                    memcpy(packet, header, sizeof(header));
                    if (payload_length &&
                        receive_all_fd(router_socket, packet + DR_HEADER_LEN,
                                       payload_length) != 0) {
                        fprintf(stderr,
                                "mmdvmserver: datarouter connection lost, "
                                "reconnecting\n");
                        close(router_socket);
                        router_socket = -1;
                        break;
                    }
                    handle_router_packet(packet,
                                         DR_HEADER_LEN + payload_length);
                } else {
                    uint8_t packet[DR_HEADER_LEN + DR_MAX_PAYLOAD];
                    ssize_t received = recv(router_socket, packet,
                                            sizeof(packet), 0);
                    if (received > 0)
                        handle_router_packet(packet, (size_t)received);
                }
            }
        }

        time_t now = time(NULL);
        if (router_socket < 0 &&
            now - last_connect_attempt >= RECONNECT_SECONDS)
            router_connect();
        if (now - last_user_expire >= 30) {
            last_user_expire = now;
            users_expire();
        }

        if (now - last_heartbeat >= 10) {
            send_heartbeat();
            last_heartbeat = now;
        }
        if (talkgroups_expire() > 0) {
            if (verbose_logging)
                fprintf(stderr, "mmdvmserver: expired talkgroup(s)\n");
            last_announce = 0;          /* announce the smaller list */
        }
        if (now - last_announce >= 10) {
            send_destination_announce();
            last_announce = now;
        }
        peers_expire();
        if (stats_interval > 0 && now - last_stats >= stats_interval) {
            print_stats();
            last_stats = now;
        }
    }

    if (router_socket >= 0)
        close(router_socket);
    close(hotspot_socket);
    print_stats();
    fprintf(stderr, "mmdvmserver: stopped\n");
    return 0;
}
