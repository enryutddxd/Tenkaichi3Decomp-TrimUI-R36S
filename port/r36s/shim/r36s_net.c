/*
 * Online play (Dragon Net Battle, the main menu's item the game left out): two handhelds, R36S or TrimUI in any mix,
 * each computing the same fight from the same input. Only the controllers' packets travel.
 *
 * Meeting (r36s_lobby.c draws the screens, these do the talking), on the same network: UDP port 47321.
 *   a room      the one who makes it is the host (player 1). A public room says so by broadcast every second; a
 *               private one only answers a search for its code. Its code: 5 letters / digits.
 *   searching   FIND by broadcast (with a code, or none: every public room); the rooms that answer are pinged three
 *               times; the quick search joins the one with the lowest ping, the code search the one with the code.
 *   joining     JOIN to the room, ACCEPT back (the host's name, picture shape and input delay); then a session.
 * In the session, between fights (Net_Pad in the menus): a beat every second; a LEAVE or 30 s of silence ends it.
 * The character select (src/menu/menu_c_e.c): each one's pick goes to the other (Net_PickSet / Net_ExchangePicks /
 *   Net_PickGet), with the host's stage, music, rules and a seed for the random numbers; both set up the same battle.
 * The fight (Net_Pad from port/src/headless.c Port_PadHook, every pad read): lockstep. The local packet read now
 *   is the input of the read `delay` reads ahead; it is sent with the last 31 (twice) and the game goes on only with
 *   the other's packet of this read. Pad 0 is the host's, pad 1 the guest's, on both handhelds; each player's own
 *   button assignment (Options > Controller) is applied before sending, both games read them as Normal. Every 30
 *   reads a hash of the fight (headless.c Port_SyncHash) goes along: a difference is written to net.txt.
 * net.txt: the meeting, then every ~10 seconds of a fight the reads, the waits for the other and the round trip.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <netdb.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define NET_PORT 47321
#define NET_VER 5
#define WIN 32          /* the inputs carried by each packet */
#define RING 256        /* the inputs kept, by read number */
#define HRING 64        /* the hashes kept, by read number / 30 */
#define HEVERY 30
_Static_assert(17 * 4 <= 72, "a pick fits a message");

extern int gVitaWide;
extern unsigned Port_SyncHash(void);
extern int Port_KeyGet(int player, int i);         /* src/menu/menu_a.c: the battle's button assignment */
extern void Vita_SetWide(int wide);                /* port/vita/vita_vgl.c */

enum { T_INPUT = 2, T_ROOM = 3, T_FIND, T_PING, T_PONG, T_JOIN, T_ACCEPT, T_FULL, T_PICK, T_LEAVE, T_BEAT, T_MENUPAD, T_CHOICE, T_FORFEIT };

/* the fight's packets */
typedef struct __attribute__((packed)) Pkt {
    char magic[4];
    uint8_t type, ver, seg, count;
    uint32_t first;        /* the read number of in[0] */
    uint32_t ts, echo;     /* for the round trip */
    uint32_t hframe, hash; /* the latest hash (hframe = read + 1, 0: none) */
    uint8_t battle, pad[3]; /* (pad[0..1]: the sender's round trip, ms) */
    uint8_t in[WIN][6];
} Pkt;

/* everything else */
typedef struct __attribute__((packed)) Msg {
    char magic[4];
    uint8_t type, ver, a, b;
    uint32_t nonce;        /* the sender's */
    uint32_t t;
    char code[6];
    char name[16];
    uint8_t data[72];
    char fighter[32];      /* (a pick: the fighter's name, for the replays) */
} Msg;

/* a pick (Net_PickSet fields) */
enum { PK_CHARA, PK_COSTUME, PK_ITEM0, PK_STAGE = PK_ITEM0 + 8, PK_BGM, PK_TIME, PK_ANNOUNCER, PK_UNK10, PK_SEED_LO, PK_SEED_HI, PK_N };

static int sSock = -1, sPort = NET_PORT;
static int sNoDirect; /* (BT3_NET_NODIRECT=<port>, for tests: nothing heard straight from that port) */
static FILE *sLog;
static uint32_t sNonce;
static char sMyName[17] = "PLAYER";

/* the room this handheld holds or searches */
static int sHosting, sPublic;
static char sCode[6];
static int sSearching;
static char sSearchCode[6];
static uint64_t sLastAnn, sLastFind;
typedef struct Room {
    struct sockaddr_in addr, addr2; /* (online: its public address as STUN told it, and its own on its network) */
    struct sockaddr_in raddr;       /* (online: its address on the relay, TURN) */
    int direct, relayed;            /* (online: answered straight / through the relay) */
    uint32_t nonce;
    char code[6], name[17];
    int pub, pings, pongs, best;   /* best: the lowest round trip seen, us */
    int online, maxPings;
    uint64_t lastPing;
} Room;
#define MAXROOMS 16
static Room sRooms[MAXROOMS];
static int sRoomN;
static int sJoining = -1, sJoinResult;
static uint64_t sJoinT0, sJoinLast;

/* online (r36s_net.c's internet part, below) */
static int sInet, sNetOnline;  /* (the lobby's network is online; the session is over the internet) */
static void inet_close(void);
static void inet_host_start(int pub);
static void inet_search_start(const char *code);
static void inet_poll(uint64_t t);

/* the session */
static int sSession, sLost, sHost, sDelay = 3, sPeerWide;
static struct sockaddr_in sPeer;
static uint32_t sPeerNonce;
static char sPeerName[17];
static char sPeerCharaName[32];
static char sMyCharaName[32];
static int sSolo;                      /* (the battle's last moments after the result menu: each on its own) */
static int sPeerChoice, sPeerChoiceSeg = -1;
static uint64_t sPeerSeen, sLastBeat;
static int sPeerPing;
/* the picks */
static int sBattleNo;
static int32_t sMyPick[PK_N], sPeerPick[PK_N];
static int sPickSent, sHavePeerPick, sPeerHasMine;
static int sKeyLocal[8], sWideSaved = -1, sCharSel;
/* the character select's buttons, each player's sent to the other as he presses them (his cursor moves on both
   screens): the last 8 frames in every packet, the other's queued and taken one a frame */
static uint8_t sMenuHist[8][6];
static uint32_t sMenuSeq, sRemLastSeq;
static uint8_t sRemQ[16][6], sRemHeld[6] = {0xFF, 0xFF, 0x80, 0x80, 0x80, 0x80}, sMenuLocal[6] = {0xFF, 0xFF, 0x80, 0x80, 0x80, 0x80};
static int sRemQn, sRemDone, sLocalDone;

/* the fight's lockstep */
static int sActive, sDead;
static int sSeg = -1, sInFight, sPeerSeg = -1;
static uint32_t sF;                    /* reads of this fight so far */
static uint8_t sLocal[RING][6], sRemote[RING][6];
static uint32_t sRemoteHave;           /* remote inputs known: [0, sRemoteHave) */
static uint32_t sLocalHave;            /* local inputs known: [0, sLocalHave) */
static uint8_t sCur[2][6];             /* this read's pads 0 and 1 */
static uint32_t sMyH[HRING][2], sRemH[HRING][2], sChecked[HRING];
static uint32_t sLastEcho, sRtt;
static int sRttMs = -1, sPeerRttMs = -1; /* (smoothed: the players' pings, shown in the fight) */
static char sSessCode[6]; /* (the session's room code, for the ranking's battle keys) */
static uint32_t sHostNonce;
const char *Net_StatFavorite(int online, int *times);
static int sQuitOpen; /* (this player's menu during an online battle: quit_menu) */
static int sOvShown; /* (something is over the game's picture: overlay_tick) */
void R36_Overlay(const uint32_t *px, int n, const float *items); /* (r36s_gl.c) */
static int sEndReason; /* (why the session ended: 0 the other left or went silent, 1 this player forfeited the fight, 2 the other
                          did, 3 this player left before the fight, 4 the other did) */
/* statistics */
static uint32_t sStatReads, sStatWaits, sStatPktIn, sStatPktOut, sStatDesync;
static uint64_t sStatWaitUs, sStatMaxWaitUs, sStatT0;

static uint64_t now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}

static void lg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void lg(const char *fmt, ...) {
    va_list ap;
    if (sLog == NULL) {
        sLog = fopen("net.txt", "a");
        if (sLog == NULL) {
            return;
        }
    }
    va_start(ap, fmt);
    vfprintf(sLog, fmt, ap);
    va_end(ap);
    fflush(sLog);
}

static void neutral(uint8_t *d) {
    d[0] = d[1] = 0xFF;
    d[2] = d[3] = d[4] = d[5] = 0x80;
}

static int env_int(const char *name, int def) {
    const char *v = getenv(name);
    return v != NULL && *v != '\0' ? atoi(v) : def;
}

/* ---- the socket ---- */
int Net_Open(void) {
    struct sockaddr_in a;
    int one = 1;
    if (sSock >= 0) {
        return 1;
    }
    /* the Wi-Fi's power saving holds packets back for up to a tenth of a second: off while this runs */
    {
        int a = system("iw dev wlan0 set power_save off >/dev/null 2>&1"), b = -1;
        if (a != 0) {
            b = system("iwconfig wlan0 power off >/dev/null 2>&1");
        }
        lg("net: Wi-Fi power saving off: iw %s, iwconfig %s\n", a == 0 ? "done" : "failed", a == 0 ? "-" : b == 0 ? "done" : "failed");
    }
    { /* the R36S's Wi-Fi is a USB stick (Realtek): its driver's own power saving and the USB port's autosuspend off
         too (each written where it exists; the port runs as root) */
        static const char *kMods[] = {"8188fu", "8188eu", "8192eu", "8821cu", "88x2bu", "rtl8188fu", "rtl8188eu"};
        static const char *kPar[] = {"rtw_power_mgnt", "rtw_ips_mode", "rtw_lps_level"};
        char path[160];
        unsigned i, j, done = 0, usb = 0;
        FILE *fp;
        for (i = 0; i < sizeof(kMods) / sizeof(kMods[0]); i++) {
            for (j = 0; j < sizeof(kPar) / sizeof(kPar[0]); j++) {
                snprintf(path, sizeof(path), "/sys/module/%s/parameters/%s", kMods[i], kPar[j]);
                fp = fopen(path, "w");
                if (fp != NULL) {
                    done += fputs("0", fp) >= 0;
                    fclose(fp);
                }
            }
        }
        for (i = 0; i < 16; i++) {
            for (j = 0; j < 4; j++) { /* /sys/bus/usb/devices/<bus>-<port>/power/control */
                snprintf(path, sizeof(path), "/sys/bus/usb/devices/%u-%u/power/control", i, j);
                fp = fopen(path, "w");
                if (fp != NULL) {
                    usb += fputs("on", fp) >= 0;
                    fclose(fp);
                }
            }
        }
        lg("net: Realtek driver power settings written: %u, USB ports kept awake: %u (user %d)\n", done, usb, (int)getuid());
        { /* (what the Wi-Fi is, to find its settings: the driver's name, and its module's parameters) */
            char link[160], cmd[200];
            ssize_t n = readlink("/sys/class/net/wlan0/device/driver", link, sizeof(link) - 1);
            link[n > 0 ? n : 0] = 0;
            lg("net: wlan0 driver: %s\n", n > 0 ? strrchr(link, '/') + 1 : "(none)");
            snprintf(cmd, sizeof(cmd), "ls /sys/module/%s/parameters 2>&1 | tr '\\n' ' ' >> net.txt; echo >> net.txt",
                     n > 0 ? strrchr(link, '/') + 1 : "none");
            if (system(cmd) != 0) {
            }
            if (system("(iw dev wlan0 get power_save; iwconfig wlan0 | grep -i power; ls -d /sys/bus/usb/devices/*/power/control) >> net.txt 2>&1") != 0) {
            }
        }
    }
    sSock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sSock < 0) {
        lg("net: no socket (%s)\n", strerror(errno));
        return 0;
    }
    setsockopt(sSock, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one));
    setsockopt(sSock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    fcntl(sSock, F_SETFL, fcntl(sSock, F_GETFL) | O_NONBLOCK);
    sPort = env_int("BT3_NET_PORT", NET_PORT); /* (two on one machine, for testing: other ports) */
    sNoDirect = env_int("BT3_NET_NODIRECT", 0);
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)sPort);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(sSock, (struct sockaddr *)&a, sizeof(a)) != 0) {
        lg("net: port %d not free (%s)\n", sPort, strerror(errno));
        close(sSock);
        sSock = -1;
        return 0;
    }
    if (sNonce == 0) {
        uint64_t t = now_us();
        srand((unsigned)(t ^ (uint64_t)getpid() * 2654435761u));
        sNonce = ((uint32_t)rand() << 16) ^ (uint32_t)rand() ^ (uint32_t)t;
        if (sNonce == 0) {
            sNonce = 1;
        }
    }
    return 1;
}

/* this handheld's addresses, for the screens ("" when no network) */
void Net_Addresses(char *out, int n) {
    struct ifaddrs *ifs, *i;
    out[0] = '\0';
    if (getifaddrs(&ifs) != 0) {
        return;
    }
    for (i = ifs; i != NULL; i = i->ifa_next) {
        if (i->ifa_addr != NULL && i->ifa_addr->sa_family == AF_INET && !(i->ifa_flags & IFF_LOOPBACK)) {
            size_t l = strlen(out);
            snprintf(out + l, (size_t)n - l, "%s%s", l ? ", " : "", inet_ntoa(((struct sockaddr_in *)i->ifa_addr)->sin_addr));
        }
    }
    freeifaddrs(ifs);
}

/* ---- the relay: Cloudflare's TURN server (RFC 5766), for two handhelds that cannot reach each other straight (both
   behind routers that give each destination its own port, as mobile data does). Only the room's handheld uses it: it
   gets an address on Cloudflare's server (the allocation, with a user name and password the board asks Cloudflare
   for: GET /turn), gives it to the board, and lets each handheld that wants to reach it send there (a permission for
   its address). Whatever reaches that address comes to the room inside TURN's messages, and its answers go back the
   same way. An address reached through TURN is marked in sin_zero[0] = 'R', so everything else here (the session's
   peer, the answers) works the same with it. A rival only sends to the room's TURN address, as to any other. ---- */
static struct sockaddr_in sTurnSrv;
static int sTurnState; /* T_* below */
enum { TS_NONE, TS_ASKING, TS_CREDS, TS_ALLOC, TS_ALLOC_AUTH, TS_READY, TS_DELETING, TS_FAILED };
static char sTurnUser[200], sTurnPass[200], sTurnRealm[128], sTurnNonce[200];
static uint8_t sTurnKey[16], sTurnTid[12];
static char sRelayMe[24];  /* (the room's address on the TURN server) */
static uint64_t sTurnSent, sTurnRefreshAt, sTurnRefreshSent, sTurnCredAt;
static int sTurnTries, sTurnLifetime = 600;
static int sTurnHeard, sTurnLastType, sTurnLastErr; /* (for the log: the server's messages) */
static struct sockaddr_in sTurnCand[8]; /* (the server's addresses and ports, tried in turn until one answers) */
static int sTurnCandN, sTurnCandAt;
static int is_turn_srv(const struct sockaddr_in *a) {
    int i;
    if (a->sin_addr.s_addr == sTurnSrv.sin_addr.s_addr && a->sin_port == sTurnSrv.sin_port) {
        return 1;
    }
    if (sTurnState == TS_ALLOC) {
        for (i = 0; i < sTurnCandN; i++) {
            if (a->sin_addr.s_addr == sTurnCand[i].sin_addr.s_addr && a->sin_port == sTurnCand[i].sin_port) {
                sTurnSrv = *a; /* (that one answered: kept) */
                return 1;
            }
        }
    }
    return 0;
}
typedef struct Perm {
    uint32_t ip;
    uint64_t okAt, sentAt, wantAt;
    uint8_t tid[12];
} Perm;
static Perm sPerm[8];
static int is_relayed(const struct sockaddr_in *a) { return a->sin_zero[0] == 'R'; }

/* MD5 and SHA-1 (TURN's key and its messages' signature), small */
static uint32_t rol(uint32_t x, int c) { return (x << c) | (x >> (32 - c)); }
static void md5(const uint8_t *msg, size_t len, uint8_t out[16]) {
    static const uint32_t K[64] = {
        0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501, 0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be,
        0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821, 0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
        0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a, 0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c,
        0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70, 0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
        0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1, 0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1,
        0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391};
    static const int R[64] = {7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20,
                              4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};
    uint32_t h[4] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476};
    uint8_t buf[512];
    size_t total = ((len + 8) / 64 + 1) * 64, off, i;
    uint64_t bits = (uint64_t)len * 8;
    if (total > sizeof(buf)) {
        memset(out, 0, 16);
        return;
    }
    memset(buf, 0, total);
    memcpy(buf, msg, len);
    buf[len] = 0x80;
    for (i = 0; i < 8; i++) {
        buf[total - 8 + i] = (uint8_t)(bits >> (8 * i));
    }
    for (off = 0; off < total; off += 64) {
        uint32_t w[16], a = h[0], b = h[1], c = h[2], d = h[3];
        for (i = 0; i < 16; i++) {
            w[i] = (uint32_t)buf[off + i * 4] | (uint32_t)buf[off + i * 4 + 1] << 8 | (uint32_t)buf[off + i * 4 + 2] << 16 | (uint32_t)buf[off + i * 4 + 3] << 24;
        }
        for (i = 0; i < 64; i++) {
            uint32_t f, g, tmp;
            if (i < 16) {
                f = (b & c) | (~b & d);
                g = (uint32_t)i;
            } else if (i < 32) {
                f = (d & b) | (~d & c);
                g = (uint32_t)(5 * i + 1) % 16;
            } else if (i < 48) {
                f = b ^ c ^ d;
                g = (uint32_t)(3 * i + 5) % 16;
            } else {
                f = c ^ (b | ~d);
                g = (uint32_t)(7 * i) % 16;
            }
            tmp = d;
            d = c;
            c = b;
            b = b + rol(a + f + K[i] + w[g], R[i]);
            a = tmp;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
    }
    for (i = 0; i < 16; i++) {
        out[i] = (uint8_t)(h[i / 4] >> (8 * (i % 4)));
    }
}
typedef struct Sha1 {
    uint32_t h[5];
    uint8_t blk[64];
    uint64_t len;
    int n;
} Sha1;
static void sha1_block(Sha1 *s) {
    uint32_t w[80], a = s->h[0], b = s->h[1], c = s->h[2], d = s->h[3], e = s->h[4];
    int i;
    for (i = 0; i < 16; i++) {
        w[i] = (uint32_t)s->blk[i * 4] << 24 | (uint32_t)s->blk[i * 4 + 1] << 16 | (uint32_t)s->blk[i * 4 + 2] << 8 | s->blk[i * 4 + 3];
    }
    for (i = 16; i < 80; i++) {
        w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    }
    for (i = 0; i < 80; i++) {
        uint32_t f, k, t;
        if (i < 20) {
            f = (b & c) | (~b & d);
            k = 0x5A827999;
        } else if (i < 40) {
            f = b ^ c ^ d;
            k = 0x6ED9EBA1;
        } else if (i < 60) {
            f = (b & c) | (b & d) | (c & d);
            k = 0x8F1BBCDC;
        } else {
            f = b ^ c ^ d;
            k = 0xCA62C1D6;
        }
        t = rol(a, 5) + f + e + k + w[i];
        e = d;
        d = c;
        c = rol(b, 30);
        b = a;
        a = t;
    }
    s->h[0] += a; s->h[1] += b; s->h[2] += c; s->h[3] += d; s->h[4] += e;
}
static void sha1_init(Sha1 *s) {
    static const uint32_t h0[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
    memcpy(s->h, h0, sizeof(h0));
    s->len = 0;
    s->n = 0;
}
static void sha1_add(Sha1 *s, const uint8_t *p, size_t n) {
    while (n--) {
        s->blk[s->n++] = *p++;
        s->len++;
        if (s->n == 64) {
            sha1_block(s);
            s->n = 0;
        }
    }
}
static void sha1_end(Sha1 *s, uint8_t out[20]) {
    uint64_t bits = s->len * 8;
    uint8_t one = 0x80, zero = 0, l[8];
    int i;
    sha1_add(s, &one, 1);
    while (s->n != 56) {
        sha1_add(s, &zero, 1);
    }
    for (i = 0; i < 8; i++) {
        l[i] = (uint8_t)(bits >> (56 - 8 * i));
    }
    sha1_add(s, l, 8);
    for (i = 0; i < 20; i++) {
        out[i] = (uint8_t)(s->h[i / 4] >> (24 - 8 * (i % 4)));
    }
}
static void hmac_sha1(const uint8_t *key, size_t kn, const uint8_t *msg, size_t n, uint8_t out[20]) {
    uint8_t k[64], pad[64], inner[20];
    Sha1 s;
    int i;
    memset(k, 0, sizeof(k));
    memcpy(k, key, kn > 64 ? 64 : kn);
    for (i = 0; i < 64; i++) {
        pad[i] = k[i] ^ 0x36;
    }
    sha1_init(&s);
    sha1_add(&s, pad, 64);
    sha1_add(&s, msg, n);
    sha1_end(&s, inner);
    for (i = 0; i < 64; i++) {
        pad[i] = k[i] ^ 0x5c;
    }
    sha1_init(&s);
    sha1_add(&s, pad, 64);
    sha1_add(&s, inner, 20);
    sha1_end(&s, out);
}
static uint32_t crc32(const uint8_t *p, size_t n) {
    uint32_t c = 0xFFFFFFFFu;
    while (n--) {
        int k;
        c ^= *p++;
        for (k = 0; k < 8; k++) {
            c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1)));
        }
    }
    return ~c;
}

/* TURN's messages */
typedef struct Stun {
    uint8_t b[1500];
    int n;
} Stun;
static void st_len(Stun *s) {
    s->b[2] = (uint8_t)((s->n - 20) >> 8);
    s->b[3] = (uint8_t)(s->n - 20);
}
static void st_begin(Stun *s, int type, uint8_t *tid) {
    int i;
    s->b[0] = (uint8_t)(type >> 8);
    s->b[1] = (uint8_t)type;
    s->b[4] = 0x21; s->b[5] = 0x12; s->b[6] = 0xA4; s->b[7] = 0x42;
    for (i = 0; i < 12; i++) {
        s->b[8 + i] = (uint8_t)rand();
    }
    if (tid != NULL) {
        memcpy(tid, s->b + 8, 12);
    }
    s->n = 20;
    st_len(s);
}
static void st_attr(Stun *s, int type, const void *d, int len) {
    if (s->n + 4 + len + 3 > (int)sizeof(s->b)) {
        return;
    }
    s->b[s->n] = (uint8_t)(type >> 8);
    s->b[s->n + 1] = (uint8_t)type;
    s->b[s->n + 2] = (uint8_t)(len >> 8);
    s->b[s->n + 3] = (uint8_t)len;
    memcpy(s->b + s->n + 4, d, (size_t)len);
    s->n += 4 + len;
    while (s->n & 3) {
        s->b[s->n++] = 0;
    }
    st_len(s);
}
static void st_xaddr(Stun *s, int type, const struct sockaddr_in *a) {
    uint8_t v[8];
    uint16_t port = ntohs(a->sin_port) ^ 0x2112;
    uint32_t ip = ntohl(a->sin_addr.s_addr) ^ 0x2112A442u;
    v[0] = 0; v[1] = 1;
    v[2] = (uint8_t)(port >> 8); v[3] = (uint8_t)port;
    v[4] = (uint8_t)(ip >> 24); v[5] = (uint8_t)(ip >> 16); v[6] = (uint8_t)(ip >> 8); v[7] = (uint8_t)ip;
    st_attr(s, type, v, 8);
}
static void st_fingerprint(Stun *s) { /* (the checksum, last: some servers want it on every message) */
    uint8_t fp[4];
    uint32_t c;
    s->n += 8;
    st_len(s);
    s->n -= 8;
    c = crc32(s->b, (size_t)s->n) ^ 0x5354554Eu;
    fp[0] = (uint8_t)(c >> 24); fp[1] = (uint8_t)(c >> 16); fp[2] = (uint8_t)(c >> 8); fp[3] = (uint8_t)c;
    st_attr(s, 0x8028, fp, 4);
}
static void st_auth(Stun *s) { /* (the user, realm and nonce; the signature; the checksum) */
    uint8_t mi[20], fp[4];
    uint32_t c;
    st_attr(s, 0x0006, sTurnUser, (int)strlen(sTurnUser));
    st_attr(s, 0x0014, sTurnRealm, (int)strlen(sTurnRealm));
    st_attr(s, 0x0015, sTurnNonce, (int)strlen(sTurnNonce));
    s->n += 24;
    st_len(s);
    s->n -= 24;
    hmac_sha1(sTurnKey, 16, s->b, (size_t)s->n, mi);
    st_attr(s, 0x0008, mi, 20);
    (void)fp;
    (void)c;
    st_fingerprint(s);
}
static void st_send(const Stun *s) {
    if (sSock >= 0) {
        sendto(sSock, s->b, (size_t)s->n, 0, (const struct sockaddr *)&sTurnSrv, sizeof(sTurnSrv));
    }
}
static const uint8_t *st_find(const uint8_t *p, int n, int type, int *len) {
    int at = 20, end = 20 + (p[2] << 8 | p[3]);
    if (end > n) {
        end = n;
    }
    while (at + 4 <= end) {
        int t = p[at] << 8 | p[at + 1], l = p[at + 2] << 8 | p[at + 3];
        if (at + 4 + l > end) {
            break;
        }
        if (t == type) {
            *len = l;
            return p + at + 4;
        }
        at += 4 + ((l + 3) & ~3);
    }
    return NULL;
}
static int st_get_xaddr(const uint8_t *p, int n, int type, struct sockaddr_in *a) {
    int l;
    const uint8_t *v = st_find(p, n, type, &l);
    if (v == NULL || l < 8 || v[1] != 1) {
        return 0;
    }
    memset(a, 0, sizeof(*a));
    a->sin_family = AF_INET;
    a->sin_port = htons((uint16_t)((v[2] << 8 | v[3]) ^ 0x2112));
    a->sin_addr.s_addr = htonl(((uint32_t)v[4] << 24 | (uint32_t)v[5] << 16 | (uint32_t)v[6] << 8 | v[7]) ^ 0x2112A442u);
    return 1;
}
static int st_error(const uint8_t *p, int n) {
    int l;
    const uint8_t *v = st_find(p, n, 0x0009, &l);
    return (v != NULL && l >= 4) ? (v[2] & 7) * 100 + v[3] : 0;
}
static void st_copy_str(const uint8_t *p, int n, int type, char *out, int max) {
    int l;
    const uint8_t *v = st_find(p, n, type, &l);
    if (v != NULL && l < max) {
        memcpy(out, v, (size_t)l);
        out[l] = 0;
    }
}

static void turn_key(void) {
    char k[600];
    snprintf(k, sizeof(k), "%s:%s:%s", sTurnUser, sTurnRealm, sTurnPass);
    md5((const uint8_t *)k, strlen(k), sTurnKey);
}
static void turn_alloc(int auth) {
    Stun s;
    static const uint8_t udp[4] = {17, 0, 0, 0};
    st_begin(&s, 0x0003, sTurnTid);
    st_attr(&s, 0x0019, udp, 4);
    if (auth) {
        st_auth(&s);
    } else {
        st_fingerprint(&s);
    }
    st_send(&s);
}
static void turn_refresh(int lifetime) {
    Stun s;
    uint8_t v[4] = {(uint8_t)(lifetime >> 24), (uint8_t)(lifetime >> 16), (uint8_t)(lifetime >> 8), (uint8_t)lifetime};
    st_begin(&s, 0x0004, sTurnTid);
    st_attr(&s, 0x000D, v, 4);
    if (sTurnRealm[0]) { /* (no realm yet: the server's refusal gives it, then again) */
        st_auth(&s);
    } else {
        st_fingerprint(&s);
    }
    st_send(&s);
}
static int sTurnDeletes;
static void turn_perm(Perm *p) {
    Stun s;
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(9);
    a.sin_addr.s_addr = p->ip;
    st_begin(&s, 0x0008, p->tid);
    st_xaddr(&s, 0x0012, &a);
    st_auth(&s);
    st_send(&s);
}
static void turn_set(int state) {
    if (state != TS_READY) {
        sRelayMe[0] = 0;
    }
    sTurnState = state;
    sTurnTries = 0;
    sTurnSent = 0;
}
/* a handheld that may send to the room's TURN address: let in (again every 2 minutes while wanted) */
static void turn_permit(uint32_t ip) {
    int i, free = -1, old = 0;
    uint64_t t = now_us();
    if (ip == 0) {
        return;
    }
    for (i = 0; i < 8; i++) {
        if (sPerm[i].ip == ip) {
            sPerm[i].wantAt = t;
            return;
        }
        if (sPerm[i].ip == 0 && free < 0) {
            free = i;
        }
        if (sPerm[i].wantAt < sPerm[old].wantAt) {
            old = i;
        }
    }
    i = free >= 0 ? free : old;
    memset(&sPerm[i], 0, sizeof(sPerm[i]));
    sPerm[i].ip = ip;
    sPerm[i].wantAt = t;
}
/* the allocation's turn: asked, kept (refreshed), the permissions */
static void turn_tick(uint64_t t) {
    int i;
    switch (sTurnState) {
    case TS_CREDS:
        turn_set(TS_ALLOC);
        turn_alloc(0);
        sTurnSent = t;
        sTurnTries = 1;
        break;
    case TS_ALLOC:
    case TS_ALLOC_AUTH:
    case TS_DELETING:
        if (t > sTurnSent && t - sTurnSent > 700000u) {
            if (sTurnTries >= (sTurnState == TS_ALLOC ? 12 : 7)) {
                lg("net: the relay (TURN) at %s:%u did not answer (state %d; %d messages from it, the last %04x error %d)\n",
                   inet_ntoa(sTurnSrv.sin_addr), ntohs(sTurnSrv.sin_port), sTurnState, sTurnHeard, sTurnLastType, sTurnLastErr);
                turn_set(TS_FAILED);
                break;
            }
            if (sTurnState == TS_ALLOC && sTurnHeard == 0 && sTurnCandN > 1) { /* (no answer: the next address) */
                sTurnCandAt = (sTurnCandAt + 1) % sTurnCandN;
                sTurnSrv = sTurnCand[sTurnCandAt];
            }
            if (sTurnState == TS_DELETING) {
                turn_refresh(0);
            } else {
                turn_alloc(sTurnState == TS_ALLOC_AUTH);
            }
            sTurnSent = t;
            sTurnTries++;
        }
        break;
    case TS_READY:
        if (t - sTurnRefreshAt > (uint64_t)sTurnLifetime * 1000000u) { /* (lapsed: a new one) */
            turn_set(TS_CREDS);
            break;
        }
        if (t - sTurnRefreshAt > (uint64_t)sTurnLifetime * 500000u && t - sTurnRefreshSent > 2000000u) {
            turn_refresh(600);
            sTurnRefreshSent = t;
        }
        for (i = 0; i < 8; i++) {
            Perm *p = &sPerm[i];
            if (p->ip != 0 && t - p->wantAt < 300000000u && t - p->okAt > 120000000u && t - p->sentAt > 1000000u) {
                turn_perm(p);
                p->sentAt = t;
            }
        }
        break;
    }
}
/* a message from the TURN server: 1 when it carried a packet from another handheld (then in p, n; its sender in from) */
static int turn_answer(uint8_t *p, ssize_t *pn, struct sockaddr_in *from) {
    int n = (int)*pn, type = p[0] << 8 | p[1], err = st_error(p, n), i;
    uint64_t t = now_us();
    sTurnHeard++;
    sTurnLastType = type;
    sTurnLastErr = err;
    if (getenv("BT3_NET_TURNLOG") != NULL) {
        lg("turn: %04x err %d state %d\n", type, err, sTurnState);
    }
    if (type == 0x0017) { /* Data indication */
        int l;
        const uint8_t *d = st_find(p, n, 0x0013, &l);
        struct sockaddr_in peer;
        if (d == NULL || !st_get_xaddr(p, n, 0x0012, &peer)) {
            return 0;
        }
        peer.sin_zero[0] = 'R';
        *from = peer;
        memmove(p, d, (size_t)l);
        *pn = l;
        return 1;
    }
    if ((type & 0x0110) == 0x0110) { /* (an error: a new nonce, when it says so) */
        st_copy_str(p, n, 0x0015, sTurnNonce, sizeof(sTurnNonce));
        if (err == 401) {
            st_copy_str(p, n, 0x0014, sTurnRealm, sizeof(sTurnRealm));
            turn_key();
        }
    }
    switch (type) {
    case 0x0103: /* Allocate: done */
        if (memcmp(p + 8, sTurnTid, 12) == 0) {
            struct sockaddr_in a;
            int l;
            const uint8_t *v = st_find(p, n, 0x000D, &l);
            if (v != NULL && l == 4) {
                sTurnLifetime = (int)((uint32_t)v[0] << 24 | (uint32_t)v[1] << 16 | (uint32_t)v[2] << 8 | v[3]);
                if (sTurnLifetime < 60) {
                    sTurnLifetime = 60;
                }
            }
            if (st_get_xaddr(p, n, 0x0016, &a)) {
                turn_set(TS_READY);
                snprintf(sRelayMe, sizeof(sRelayMe), "%s:%u", inet_ntoa(a.sin_addr), ntohs(a.sin_port));
                sTurnRefreshAt = t;
                for (i = 0; i < 8; i++) {
                    sPerm[i].okAt = 0;
                }
                lg("net: the room's address on the relay (TURN): %s (server %s:%u)\n", sRelayMe, inet_ntoa(sTurnSrv.sin_addr), ntohs(sTurnSrv.sin_port));
            }
        }
        break;
    case 0x0113: /* Allocate: refused */
        if (memcmp(p + 8, sTurnTid, 12) != 0) {
            break;
        }
        if (err == 401 && sTurnState == TS_ALLOC) {
            turn_set(TS_ALLOC_AUTH);
            turn_alloc(1);
            sTurnSent = t;
            sTurnTries = 1;
        } else if (err == 438) {
            turn_alloc(1);
            sTurnSent = t;
        } else if (err == 437 && sTurnDeletes++ < 3) { /* (one is already there for this port, from before: deleted first) */
            turn_set(TS_DELETING);
            turn_refresh(0);
            sTurnSent = t;
            sTurnTries = 1;
        } else {
            lg("net: the relay (TURN) refused (%d)\n", err);
            turn_set(TS_FAILED);
        }
        break;
    case 0x0104: /* Refresh: done */
        if (sTurnState == TS_DELETING) {
            turn_set(TS_ALLOC_AUTH); /* (a new one asked for after a moment, by turn_tick) */
            sTurnSent = t + 1000000u;
            sTurnTries = 0;
        } else {
            sTurnRefreshAt = t;
        }
        break;
    case 0x0114: /* Refresh: refused */
        if (err == 438 || (err == 401 && sTurnState == TS_DELETING && sTurnTries < 4)) {
            if (err == 401) {
                sTurnTries++;
            }
            if (sTurnState == TS_DELETING) {
                turn_refresh(0);
            } else {
                sTurnRefreshSent = 0;
            }
        } else if (sTurnState == TS_DELETING || err == 437) {
            turn_set(TS_ALLOC_AUTH);
            turn_alloc(1);
            sTurnSent = t;
            sTurnTries = 1;
        }
        break;
    case 0x0108: /* CreatePermission: done */
    case 0x0118:
        for (i = 0; i < 8; i++) {
            if (sPerm[i].ip != 0 && memcmp(p + 8, sPerm[i].tid, 12) == 0) {
                if (type == 0x0118 && err == 438) {
                    sPerm[i].sentAt = 0;
                } else {
                    if (type == 0x0118) {
                        struct in_addr ia;
                        ia.s_addr = sPerm[i].ip;
                        lg("net: the relay (TURN) would not let %s in (%d)\n", inet_ntoa(ia), err);
                    }
                    sPerm[i].okAt = t;
                }
            }
        }
        break;
    }
    return 0;
}
/* a packet to a handheld reached through TURN */
static void turn_send(const void *m, size_t n, const struct sockaddr_in *to) {
    Stun s;
    if (sTurnState != TS_READY || n > 1400) {
        return;
    }
    st_begin(&s, 0x0016, NULL);
    st_xaddr(&s, 0x0012, to);
    st_attr(&s, 0x0013, m, (int)n);
    st_send(&s);
    turn_permit(to->sin_addr.s_addr);
    turn_tick(now_us()); /* (kept while it is used) */
}

static void send_to(const void *m, size_t n, const struct sockaddr_in *to) {
    if (sSock < 0) {
        return;
    }
    if (is_relayed(to)) {
        turn_send(m, n, to);
        return;
    }
    sendto(sSock, m, n, 0, (const struct sockaddr *)to, sizeof(*to));
}

/* to every broadcast address of the handheld's networks, and 255.255.255.255 (BT3_NET_PEER: that address only) */
static void broadcast(const Msg *m) {
    struct ifaddrs *ifs, *i;
    struct sockaddr_in a;
    const char *peer = getenv("BT3_NET_PEER");
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)env_int("BT3_NET_PEERPORT", NET_PORT));
    if (peer != NULL && *peer != '\0') {
        inet_aton(peer, &a.sin_addr);
        send_to(m, sizeof(*m), &a);
        return;
    }
    a.sin_addr.s_addr = htonl(INADDR_BROADCAST);
    send_to(m, sizeof(*m), &a);
    if (getifaddrs(&ifs) == 0) {
        for (i = ifs; i != NULL; i = i->ifa_next) {
            if (i->ifa_addr != NULL && i->ifa_addr->sa_family == AF_INET && (i->ifa_flags & IFF_BROADCAST) && !(i->ifa_flags & IFF_LOOPBACK) &&
                i->ifa_broadaddr != NULL) {
                a.sin_addr = ((struct sockaddr_in *)i->ifa_broadaddr)->sin_addr;
                send_to(m, sizeof(*m), &a);
            }
        }
        freeifaddrs(ifs);
    }
}

static void msg_init(Msg *m, int type) {
    memset(m, 0, sizeof(*m));
    memcpy(m->magic, "BT3N", 4);
    m->type = (uint8_t)type;
    m->ver = NET_VER;
    m->nonce = sNonce;
    memcpy(m->name, sMyName, 16);
}

static void send_msg(int type, const struct sockaddr_in *to) {
    Msg m;
    msg_init(&m, type);
    send_to(&m, sizeof(m), to);
}

void Net_SetName(const char *name) {
    snprintf(sMyName, sizeof(sMyName), "%s", name);
}

static void room_msg(Msg *m) {
    msg_init(m, T_ROOM);
    memcpy(m->code, sCode, 6);
    m->a = (uint8_t)sPublic;
    m->b = (uint8_t)(gVitaWide != 0);
}

/* ---- the session's start (both ends) ---- */
static void session_start(const struct sockaddr_in *peer, uint32_t nonce, const char *name, int host, int peerWide, int delay) {
    sSession = 1;
    sLost = 0;
    sEndReason = 0;
    sQuitOpen = 0;
    sRttMs = sPeerRttMs = -1;
    sPeer = *peer;
    sPeerNonce = nonce;
    memcpy(sPeerName, name, 16);
    sPeerName[16] = '\0';
    sHost = host;
    sPeerWide = peerWide;
    sDelay = delay;
    sPeerSeen = now_us();
    sBattleNo = 0;
    sSessCode[0] = 0;
    if (sInet) { /* (the ranking's battle keys: the room's code and the host's id, the same on both) */
        memcpy(sSessCode, host ? sCode : (sJoining >= 0 ? sRooms[sJoining].code : ""), 5);
        sSessCode[5] = 0;
        sHostNonce = host ? sNonce : nonce;
    }
    if (sHosting && sInet) {
        inet_close();
    }
    sNetOnline = sInet;
    sHosting = sSearching = 0;
    sJoining = -1;
    lg("net: session with %s at %s%s; this handheld is player %d, input delay %d\n", sPeerName, inet_ntoa(peer->sin_addr),
       is_relayed(peer) ? " (through the relay)" : "", host ? 1 : 2, delay);
}

/* after a session, the main menu opens Dragon Net Battle again (src/menu/menu_a.c) */
static int sReturnLobby;
int Net_TakeReturnLobby(void) {
    int r = sReturnLobby;
    sReturnLobby = 0;
    return r;
}

/* the handheld's own Wi-Fi: up, with an address */
static int own_net_ok(void) {
    char a[96], st[16] = "";
    FILE *fp = fopen("/sys/class/net/wlan0/operstate", "r");
    if (fp != NULL) {
        if (fgets(st, sizeof(st), fp) == NULL) {
            st[0] = 0;
        }
        fclose(fp);
        if (strncmp(st, "down", 4) == 0) {
            return 0;
        }
    }
    Net_Addresses(a, sizeof(a));
    return a[0] != 0;
}

void Net_Leave(void) {
    if (sSession) {
        sReturnLobby = 1;
        int i;
        for (i = 0; i < 3; i++) {
            send_msg(T_LEAVE, &sPeer);
        }
        lg("net: the session ends\n");
    }
    sSession = 0;
    sLost = 0;
    sHosting = sSearching = 0;
    sJoining = -1;
    sActive = 0;
    sQuitOpen = 0;
    if (sOvShown) {
        R36_Overlay(NULL, 0, NULL);
        sOvShown = 0;
    }
}

/* game code: 0 no online session, 1 a session, 2 the session was lost (the other left or went silent) */
int Net_Menu(void) {
    return sSession ? (sLost ? 2 : 1) : 0;
}
const char *Net_PeerName(void) { return sPeerName; }
int Net_PeerPing(void) { return sPeerPing; }
int Net_IsHost(void) { return sHost; }

static void stat_forfeit(int won, char out);
static void rank_report(char out);
/* ---- the messages, in the lobby and between fights ---- */
static void handle_msg(const Msg *m, const struct sockaddr_in *from, size_t n) {
    if (n != sizeof(Msg) || m->nonce == sNonce) {
        return;
    }
    if (m->ver != NET_VER) {
        return;
    }
    if (sSession && m->nonce == sPeerNonce) {
        sPeerSeen = now_us();
    }
    switch (m->type) {
    case T_FIND:
        if (sHosting && ((m->code[0] == 0 && sPublic) || memcmp(m->code, sCode, 5) == 0)) {
            Msg r;
            room_msg(&r);
            send_to(&r, sizeof(r), from);
        }
        break;
    case T_ROOM:
        if (sSearching && (sSearchCode[0] == 0 ? m->a != 0 : memcmp(m->code, sSearchCode, 5) == 0)) {
            int i;
            for (i = 0; i < sRoomN; i++) {
                if (sRooms[i].nonce == m->nonce) {
                    break;
                }
            }
            if (i == sRoomN && sRoomN < MAXROOMS) {
                Room *r = &sRooms[sRoomN++];
                memset(r, 0, sizeof(*r));
                r->addr = *from;
                r->nonce = m->nonce;
                memcpy(r->code, m->code, 6);
                memcpy(r->name, m->name, 16);
                r->pub = m->a;
                r->best = -1;
            }
        }
        break;
    case T_PING: {
        Msg r;
        if (sHosting && sInet) {
            static uint32_t seen;
            if (seen != from->sin_addr.s_addr) {
                seen = from->sin_addr.s_addr;
                lg("net: a ping reached the room from %s:%u\n", inet_ntoa(from->sin_addr), ntohs(from->sin_port));
            }
        }
        msg_init(&r, T_PONG);
        r.t = m->t;
        send_to(&r, sizeof(r), from);
        break;
    }
    case T_PONG: {
        int i;
        for (i = 0; i < sRoomN; i++) {
            Room *r = &sRooms[i];
            /* (the room's first answer, from its address or its network's: that address, port included, is the one
               that works; a router that gives each destination its own port answers from another port than STUN saw.
               Or through the relay, from its address there: used until it answers straight, if it does) */
            int rm = r->online && r->raddr.sin_family == AF_INET && r->raddr.sin_addr.s_addr == from->sin_addr.s_addr &&
                     r->raddr.sin_port == from->sin_port;
            int dm = r->online && !rm && (r->addr.sin_addr.s_addr == from->sin_addr.s_addr || r->addr2.sin_addr.s_addr == from->sin_addr.s_addr);
            if ((dm || rm) && (r->nonce == 0 || r->nonce == m->nonce)) {
                if (dm && !r->direct) {
                    if (r->addr.sin_port != from->sin_port && r->addr.sin_addr.s_addr == from->sin_addr.s_addr) {
                        lg("net: room %s answers from port %u (the board said %u)\n", r->code, ntohs(from->sin_port), ntohs(r->addr.sin_port));
                    }
                    lg("net: room %s answers straight\n", r->code);
                    r->addr = *from;
                    r->direct = 1;
                    r->best = -1; /* (its round trip counted again, straight) */
                    r->pongs = 0;
                }
                if (rm && !r->relayed) {
                    lg("net: room %s answers through the relay\n", r->code);
                    r->relayed = 1;
                }
                r->nonce = m->nonce;
                memcpy(r->name, m->name, 16);
            }
            if (sRooms[i].nonce == m->nonce && m->t != 0 && (!r->online || !r->direct || !rm)) { /* (t 0: a room's unasked answer, no round trip) */
                int rtt = (int)((uint32_t)now_us() - m->t);
                sRooms[i].pongs++;
                if (sRooms[i].best < 0 || rtt < sRooms[i].best) {
                    sRooms[i].best = rtt;
                }
            }
        }
        break;
    }
    case T_JOIN:
        if (sHosting || (sSession && sHost && m->nonce == sPeerNonce)) {
            Msg r;
            if (!sSession) {
                /* the input delay from the ping the guest measured (reads of 33 ms): 2 up to 35 ms, 3 up to 75, 4 up
                   to 120, else 5 (BT3_NET_DELAY in bt3.txt: that one) */
                int ping = (int)m->t, d = ping <= 0 ? 3 : ping <= 35 ? 2 : ping <= 75 ? 3 : ping <= 120 ? 4 : 5;
                session_start(from, m->nonce, m->name, 1, m->b, env_int("BT3_NET_DELAY", d));
                sPeerPing = ping;
            }
            if (m->nonce == sPeerNonce) {
                int k;
                msg_init(&r, T_ACCEPT);
                r.a = (uint8_t)sDelay;
                r.b = (uint8_t)(gVitaWide != 0);
                for (k = 0; k < 3; k++) { /* (a few: over the internet one may be lost) */
                    send_to(&r, sizeof(r), from);
                }
            } else {
                msg_init(&r, T_FULL);
                send_to(&r, sizeof(r), from);
            }
        } else {
            Msg r;
            msg_init(&r, T_FULL);
            send_to(&r, sizeof(r), from);
        }
        break;
    case T_ACCEPT:
        if (sJoining >= 0 && sRooms[sJoining].nonce == 0 && sRooms[sJoining].online &&
            (sRooms[sJoining].addr.sin_addr.s_addr == from->sin_addr.s_addr || sRooms[sJoining].addr2.sin_addr.s_addr == from->sin_addr.s_addr ||
             (sRooms[sJoining].raddr.sin_addr.s_addr == from->sin_addr.s_addr && sRooms[sJoining].raddr.sin_port == from->sin_port))) {
            sRooms[sJoining].nonce = m->nonce; /* (no ping answered, the join did: the room's address from it) */
        }
        if (sJoining >= 0 && m->nonce == sRooms[sJoining].nonce && !sSession) {
            if (sRooms[sJoining].online && !sRooms[sJoining].direct && sRooms[sJoining].relayed) {
                lg("net: joined through the relay (Cloudflare TURN)\n");
            }
            sPeerPing = sRooms[sJoining].best >= 0 ? sRooms[sJoining].best / 1000 : -1;
            session_start(from, m->nonce, m->name, 0, m->b, m->a);
            sJoinResult = 1;
        }
        break;
    case T_FULL:
        if (sJoining >= 0 && m->nonce == sRooms[sJoining].nonce && !sSession) {
            sJoinResult = -1;
        }
        break;
    case T_PICK:
        if (sSession && m->nonce == sPeerNonce && m->a == (uint8_t)sBattleNo) {
            if (!sHavePeerPick) {
                memcpy(sPeerPick, m->data, sizeof(sPeerPick));
                sHavePeerPick = 1;
                memcpy(sPeerCharaName, m->fighter, 31);
                sPeerCharaName[31] = 0;
            }
            if (m->b) {
                sPeerHasMine = 1;
            }
            if (sPickSent && !m->b) { /* (it has not got mine yet) */
                Msg r;
                msg_init(&r, T_PICK);
                r.a = (uint8_t)sBattleNo;
                r.b = 1;
                memcpy(r.data, sMyPick, sizeof(sMyPick));
                memcpy(r.fighter, sMyCharaName, 32);
                send_to(&r, sizeof(r), &sPeer);
            }
        }
        break;
    case T_MENUPAD:
        if (sSession && sCharSel && m->nonce == sPeerNonce && m->b == (uint8_t)sBattleNo && m->t > sRemLastSeq) {
            uint32_t f;
            for (f = (m->t > 8 ? m->t - 7 : 1); f <= m->t; f++) {
                if (f > sRemLastSeq) {
                    if (sRemQn == 16) {
                        memmove(sRemQ[0], sRemQ[1], 15 * 6);
                        sRemQn--;
                    }
                    memcpy(sRemQ[sRemQn++], m->data + (8 - (m->t - f + 1)) * 6, 6);
                }
            }
            sRemLastSeq = m->t;
            sRemDone = m->a;
        }
        break;
    case T_CHOICE:
        if (sSession && m->nonce == sPeerNonce && m->a == (uint8_t)sBattleNo) {
            sPeerChoice = m->b;
            sPeerChoiceSeg = (int)m->t;
        }
        break;
    case T_LEAVE:
        if (sSession && m->nonce == sPeerNonce) {
            lg("net: %s left\n", sPeerName);
            sLost = 1;
        }
        break;
    case T_FORFEIT:
        if (sSession && m->nonce == sPeerNonce && !sLost) {
            lg("net: %s forfeits%s\n", sPeerName, m->b ? " the fight" : " before the fight (nothing counted)");
            if (m->b) { /* (counted only when it was during the fight) */
                stat_forfeit(1, 'D');
            }
            sEndReason = m->b ? 2 : 4;
            sLost = 1;
        }
        break;
    }
}

/* ---- online (over the internet): a room board (port/r36s/server/worker.js, a Cloudflare Worker; its address in
   dnb_server.txt, or the one built in), read and written with curl in the background; each handheld's public address
   from a STUN server (on the port the fight uses, so that the router keeps that way open); the two then send to each
   other's public and own-network addresses until one gets through (hole punching). ---- */
#define DNB_SERVER_DEFAULT "https://dnb-rooms.josluirodrir.workers.dev"
static char sServer[160];
static char sPublicAddr[24], sLocalAddr[24];
static int sStunTries;
static uint64_t sStunLast, sInetT0;
static struct sockaddr_in sStunTo[3];
static int sStunN;
static uint8_t sStunTid[12];
/* the board: one request at a time */
static FILE *sHttp;
static char sHttpBuf[4096];
static int sHttpLen, sHttpWhat;
enum { H_NONE, H_HOST, H_PROBES, H_ROOMS, H_PROBE, H_CLOSE, H_TURN, H_QROOMS, H_RANK };
static char sQuickRival[6]; /* (a quick match's room waiting: another one waiting, whose code comes first, Net_QuickRival) */
static uint64_t sQuickAt;
static int sInetHostState, sInetSearchState, sInetProbeAt;
static uint64_t sInetHostRefresh, sInetProbePoll;
static long sProbeSince;
static char sInetErr[64];
typedef struct Punch {
    struct sockaddr_in a, b;
    uint64_t until;
} Punch;
static Punch sPunch[8];
static int sPunchN;
static uint64_t sPunchLast;

static int addr_parse(const char *s, struct sockaddr_in *a) {
    char ip[32];
    int port;
    memset(a, 0, sizeof(*a));
    if (sscanf(s, "%31[0-9.]:%d", ip, &port) != 2 || inet_aton(ip, &a->sin_addr) == 0) {
        return 0;
    }
    a->sin_family = AF_INET;
    a->sin_port = htons((uint16_t)port);
    return 1;
}

/* 1 when a board is set (dnb_server.txt or built in) */
int Net_InetReady(void) {
    if (sServer[0] == 0) {
        FILE *fp = fopen("dnb_server.txt", "r");
        if (fp != NULL) {
            if (fgets(sServer, sizeof(sServer), fp) == NULL) {
                sServer[0] = 0;
            }
            fclose(fp);
            sServer[strcspn(sServer, "\r\n \t")] = 0;
        }
        if (sServer[0] == 0) {
            snprintf(sServer, sizeof(sServer), "%s", DNB_SERVER_DEFAULT);
        }
        while (sServer[0] && sServer[strlen(sServer) - 1] == '/') {
            sServer[strlen(sServer) - 1] = 0;
        }
    }
    return sServer[0] != 0;
}
void Net_SetOnline(int on) { sInet = on; }
const char *Net_InetError(void) { return sInetErr; }

static int http_busy(void) { return sHttp != NULL; }
static void http_start(int what, const char *path, const char *post) {
    char cmd[700];
    if (sHttp != NULL) {
        return;
    }
    if (post != NULL) {
        snprintf(cmd, sizeof(cmd), "curl -s -k -m 6 -d '%s' '%s%s' 2>/dev/null || wget -q -T 6 -O - --no-check-certificate --post-data='%s' '%s%s' 2>/dev/null",
                 post, sServer, path, post, sServer, path);
    } else {
        snprintf(cmd, sizeof(cmd), "curl -s -k -m 6 '%s%s' 2>/dev/null || wget -q -T 6 -O - --no-check-certificate '%s%s' 2>/dev/null", sServer, path, sServer,
                 path);
    }
    sHttp = popen(cmd, "r");
    if (sHttp != NULL) {
        fcntl(fileno(sHttp), F_SETFL, fcntl(fileno(sHttp), F_GETFL) | O_NONBLOCK);
    }
    sHttpLen = 0;
    sHttpWhat = what;
}
/* the answer when it is complete (its text in sHttpBuf), else H_NONE */
static int http_poll(void) {
    if (sHttp == NULL) {
        return H_NONE;
    }
    for (;;) {
        ssize_t n = read(fileno(sHttp), sHttpBuf + sHttpLen, sizeof(sHttpBuf) - 1 - (size_t)sHttpLen);
        if (n > 0) {
            sHttpLen += (int)n;
            if (sHttpLen >= (int)sizeof(sHttpBuf) - 1) {
                break;
            }
            continue;
        }
        if (n == 0) {
            break;
        }
        return H_NONE; /* (EAGAIN: not yet) */
    }
    pclose(sHttp);
    sHttp = NULL;
    sHttpBuf[sHttpLen] = 0;
    return sHttpWhat;
}

/* ---- STUN: this handheld's public address ---- */
static void stun_resolve(void) {
    /* (Cloudflare's first: the relay is Cloudflare's too, and a carrier may show another address to each) */
    static const char *kHost[3] = {"stun.cloudflare.com", "stun.l.google.com", "stun1.l.google.com"};
    static const char *kPort[3] = {"3478", "19302", "19302"};
    int i;
    sStunN = 0;
    for (i = 0; i < 3; i++) {
        struct addrinfo hints, *res = NULL;
        memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_DGRAM;
        if (getaddrinfo(kHost[i], kPort[i], &hints, &res) == 0 && res != NULL) {
            sStunTo[sStunN++] = *(struct sockaddr_in *)res->ai_addr;
            freeaddrinfo(res);
        }
    }
}
static void stun_send(void) {
    uint8_t q[20];
    int i;
    if (sStunN == 0) {
        stun_resolve();
        if (sStunN == 0) { /* (no name found: no internet, or no DNS; the own-network address alone) */
            snprintf(sInetErr, sizeof(sInetErr), "No internet (no STUN server)");
            lg("net: no STUN server could be found\n");
            sStunTries = 9;
            return;
        }
    }
    q[0] = 0x00; q[1] = 0x01; q[2] = 0; q[3] = 0;
    q[4] = 0x21; q[5] = 0x12; q[6] = 0xA4; q[7] = 0x42;
    for (i = 0; i < 12; i++) {
        sStunTid[i] = (uint8_t)rand();
        q[8 + i] = sStunTid[i];
    }
    send_to(q, sizeof(q), &sStunTo[sStunTries % sStunN]);
    sStunTries++;
}
/* a STUN answer (from receive): the XOR-MAPPED-ADDRESS (or MAPPED-ADDRESS) */
static uint8_t sPingTid[12];
static uint64_t sPingSent, sPingNext;
static int sPingMs = -1, sPingMiss;
static void stun_answer(const uint8_t *p, int n) {
    int at = 20, len;
    if (n >= 20 && sPingSent != 0 && memcmp(p + 8, sPingTid, 12) == 0) { /* (the menu's ping: Net_ServerPing) */
        int ms = (int)((now_us() - sPingSent) / 1000u);
        sPingMs = sPingMs < 0 ? ms : (sPingMs + ms * 3) / 4;
        sPingMiss = 0;
        sPingSent = 0;
        return;
    }
    if (n < 20 || p[0] != 0x01 || p[1] != 0x01 || memcmp(p + 8, sStunTid, 12) != 0) {
        return;
    }
    len = p[2] << 8 | p[3];
    while (at + 4 <= 20 + len && at + 4 <= n) {
        int type = p[at] << 8 | p[at + 1], alen = p[at + 2] << 8 | p[at + 3];
        if ((type == 0x0020 || type == 0x0001) && alen >= 8 && p[at + 5] == 0x01 && at + 12 <= n) {
            unsigned port = (unsigned)(p[at + 6] << 8 | p[at + 7]);
            uint8_t ip[4];
            int k;
            for (k = 0; k < 4; k++) {
                ip[k] = p[at + 8 + k];
            }
            if (type == 0x0020) {
                port ^= 0x2112;
                ip[0] ^= 0x21; ip[1] ^= 0x12; ip[2] ^= 0xA4; ip[3] ^= 0x42;
            }
            snprintf(sPublicAddr, sizeof(sPublicAddr), "%u.%u.%u.%u:%u", ip[0], ip[1], ip[2], ip[3], port);
            lg("net: this handheld on the internet: %s\n", sPublicAddr);
            return;
        }
        at += 4 + ((alen + 3) & ~3);
    }
}
/* this handheld's address on its own network: the one its way to the internet leaves from (a UDP socket "connected"
   to a public address: nothing sent; the handheld may have other networks, a phone's USB one say), else the first */
static void local_addr(void) {
    char a[96];
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in to, me;
    socklen_t ml = sizeof(me);
    a[0] = 0;
    memset(&to, 0, sizeof(to));
    to.sin_family = AF_INET;
    to.sin_port = htons(53);
    inet_aton("1.1.1.1", &to.sin_addr);
    if (fd >= 0 && connect(fd, (struct sockaddr *)&to, sizeof(to)) == 0 && getsockname(fd, (struct sockaddr *)&me, &ml) == 0 && me.sin_addr.s_addr != 0) {
        snprintf(a, sizeof(a), "%s", inet_ntoa(me.sin_addr));
    }
    if (fd >= 0) {
        close(fd);
    }
    if (a[0] == 0) {
        Net_Addresses(a, sizeof(a));
        a[strcspn(a, ",")] = 0;
    }
    snprintf(sLocalAddr, sizeof(sLocalAddr), "%s:%d", a, sPort);
}

/* ---- UPnP: the home router asked to forward the fight's port to this handheld (most home routers allow it), so that a
   rival behind a router that gives each destination its own port (a phone's mobile data) can reach it. In a thread of
   its own (the router found by SSDP, its description and the port mapping through curl). ---- */
static volatile int sUpnpState;   /* 0 not tried, 1 trying, 2 done (sUpnpPort > 0: mapped), 3 failed */
static volatile int sUpnpPort;
static uint64_t sUpnpAt;
static char sUpnpWhy[64];

static int run_capture(const char *cmd, char *out, int n) {
    FILE *fp = popen(cmd, "r");
    int len = 0;
    if (fp == NULL) {
        return -1;
    }
    while (len < n - 1) {
        size_t k = fread(out + len, 1, (size_t)(n - 1 - len), fp);
        if (k == 0) {
            break;
        }
        len += (int)k;
    }
    out[len] = 0;
    pclose(fp);
    return len;
}
static const char *find_tag(const char *s, const char *tag, char *out, int n) {
    char open[64], close[64];
    const char *a, *b;
    snprintf(open, sizeof(open), "<%s>", tag);
    snprintf(close, sizeof(close), "</%s>", tag);
    a = strstr(s, open);
    if (a == NULL) {
        return NULL;
    }
    a += strlen(open);
    b = strstr(a, close);
    if (b == NULL || b - a >= n) {
        return NULL;
    }
    memcpy(out, a, (size_t)(b - a));
    out[b - a] = 0;
    return b;
}
static void *upnp_thread(void *arg) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0), k;
    struct sockaddr_in to;
    char buf[2048], loc[256] = "", host[128] = "", xml[16384], ctl[256] = "", stype[96] = "", cmd[4096], body[1400], lan[32];
    const char *msg = "M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\nMAN: \"ssdp:discover\"\r\nMX: 2\r\nST: "
                      "urn:schemas-upnp-org:device:InternetGatewayDevice:1\r\n\r\n";
    (void)arg;
    if (fd < 0) {
        snprintf(sUpnpWhy, sizeof(sUpnpWhy), "no socket");
        sUpnpState = 3;
        return NULL;
    }
    memset(&to, 0, sizeof(to));
    to.sin_family = AF_INET;
    to.sin_port = htons(1900);
    inet_aton("239.255.255.250", &to.sin_addr);
    for (k = 0; k < 3 && loc[0] == 0; k++) { /* (the router's answer: its LOCATION) */
        struct pollfd p = {fd, POLLIN, 0};
        sendto(fd, msg, strlen(msg), 0, (struct sockaddr *)&to, sizeof(to));
        while (poll(&p, 1, 900) > 0) {
            ssize_t n = recv(fd, buf, sizeof(buf) - 1, 0);
            char *l;
            if (n <= 0) {
                break;
            }
            buf[n] = 0;
            for (l = buf; *l; l++) {
                if (strncasecmp(l, "LOCATION:", 9) == 0) {
                    sscanf(l + 9, " %255s", loc);
                    break;
                }
            }
            if (loc[0]) {
                break;
            }
        }
    }
    close(fd);
    if (loc[0] == 0) {
        snprintf(sUpnpWhy, sizeof(sUpnpWhy), "no router answered (UPnP off?)");
        sUpnpState = 3;
        return NULL;
    }
    sscanf(loc, "http://%127[^/]", host);
    snprintf(cmd, sizeof(cmd), "curl -s -m 4 --noproxy '*' '%s' 2>/dev/null || wget -q -T 4 -O - '%s' 2>/dev/null", loc, loc);
    run_capture(cmd, xml, sizeof(xml));
    { /* the WAN connection service and its control address */
        static const char *kTypes[2] = {"urn:schemas-upnp-org:service:WANIPConnection:1", "urn:schemas-upnp-org:service:WANPPPConnection:1"};
        int t;
        for (t = 0; t < 2 && ctl[0] == 0; t++) {
            const char *at = strstr(xml, kTypes[t]);
            if (at != NULL && find_tag(at, "controlURL", ctl, sizeof(ctl)) != NULL) {
                snprintf(stype, sizeof(stype), "%s", kTypes[t]);
            }
        }
    }
    if (ctl[0] == 0) {
        snprintf(sUpnpWhy, sizeof(sUpnpWhy), "the router has no port mapping service");
        sUpnpState = 3;
        return NULL;
    }
    snprintf(lan, sizeof(lan), "%s", sLocalAddr);
    lan[strcspn(lan, ":")] = 0;
    for (k = 0; k < 4; k++) { /* (the port, or the next ones if it is taken) */
        int ext = sPort + k;
        char out[2048];
        snprintf(body, sizeof(body),
                 "<?xml version=\"1.0\"?><s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">"
                 "<s:Body><u:AddPortMapping xmlns:u=\"%s\"><NewRemoteHost></NewRemoteHost><NewExternalPort>%d</NewExternalPort><NewProtocol>UDP</NewProtocol>"
                 "<NewInternalPort>%d</NewInternalPort><NewInternalClient>%s</NewInternalClient><NewEnabled>1</NewEnabled>"
                 "<NewPortMappingDescription>DragonNetBattle</NewPortMappingDescription><NewLeaseDuration>7200</NewLeaseDuration></u:AddPortMapping></s:Body></s:Envelope>",
                 stype, ext, sPort, lan);
        snprintf(cmd, sizeof(cmd),
                 "curl -s -m 4 --noproxy '*' -o /dev/null -w '%%{http_code}' -H 'Content-Type: text/xml; charset=\"utf-8\"' -H 'SOAPAction: \"%s#AddPortMapping\"' "
                 "-d '%s' 'http://%s%s%s' 2>/dev/null || (wget -q -T 4 -O /dev/null --header='Content-Type: text/xml; charset=\"utf-8\"' "
                 "--header='SOAPAction: \"%s#AddPortMapping\"' --post-data='%s' 'http://%s%s%s' 2>/dev/null && echo 200)",
                 stype, body, host, ctl[0] == '/' ? "" : "/", ctl, stype, body, host, ctl[0] == '/' ? "" : "/", ctl);
        run_capture(cmd, out, sizeof(out));
        if (strncmp(out, "200", 3) == 0) {
            sUpnpPort = ext;
            sUpnpState = 2;
            return NULL;
        }
        snprintf(sUpnpWhy, sizeof(sUpnpWhy), "the router said %.3s", out);
    }
    sUpnpState = 3;
    return NULL;
}
static void upnp_start(void) {
    pthread_t th;
    if (sUpnpState == 1 || (sUpnpState == 2 && now_us() - sUpnpAt < 1800000000ull)) {
        return;
    }
    sUpnpState = 1;
    sUpnpPort = 0;
    sUpnpAt = now_us();
    if (pthread_create(&th, NULL, upnp_thread, NULL) == 0) {
        pthread_detach(th);
    } else {
        sUpnpState = 3;
    }
}
/* the address given to the board: the public one with the router's forwarded port when UPnP got one, else STUN's */
static const char *adv_addr(void) {
    static char a[24];
    static int said;
    if (sUpnpState == 2 && sUpnpPort > 0 && sPublicAddr[0]) {
        char ip[24];
        snprintf(ip, sizeof(ip), "%s", sPublicAddr);
        ip[strcspn(ip, ":")] = 0;
        snprintf(a, sizeof(a), "%s:%d", ip, sUpnpPort);
        if (!said) {
            said = 1;
            lg("net: the home router forwards port %d to this handheld (UPnP): %s\n", sUpnpPort, a);
        }
        return a;
    }
    if (sUpnpState == 3 && said != 2) {
        said = 2;
        lg("net: no port forwarding by UPnP (%s)\n", sUpnpWhy);
    }
    return sPublicAddr;
}
/* the router's answer is waited for, at most 5 s from the start */
static int upnp_settled(uint64_t t) { return sUpnpState >= 2 || t - sInetT0 > 5000000u; }

static void inet_begin(void) {
    sPublicAddr[0] = 0;
    sStunTries = 0;
    sStunLast = 0;
    sInetErr[0] = 0;
    sInetT0 = now_us();
    local_addr();
    upnp_start();
    if (getenv("BT3_NET_PUBLIC") != NULL) { /* (for tests: the public address given) */
        snprintf(sPublicAddr, sizeof(sPublicAddr), "%s", getenv("BT3_NET_PUBLIC"));
    }
    if (sTurnState == TS_FAILED || sTurnState == TS_ASKING) {
        turn_set(TS_NONE); /* (asked again) */
    }
}
static void inet_host_start(int pub) {
    sCode[0] = 0;
    sQuickRival[0] = 0;
    sQuickAt = now_us();
    sHosting = 1;
    sPublic = pub;
    sInetHostState = 0;
    sProbeSince = 0;
    sPunchN = 0;
    inet_begin();
    lg("net: online room (%s) by %s: asking the board\n", pub ? "public" : "private", sMyName);
}
static void inet_search_start(const char *code) {
    sInetSearchState = 0;
    sInetProbeAt = 0;
    inet_begin();
}
static char sCloseCode[6];
static void inet_close(void) {
    if (sCode[0] == 0) {
        return;
    }
    /* (sent as soon as no other request is under way: never waited for here, a rival may be joining) */
    memcpy(sCloseCode, sCode, 6);
    sCode[0] = 0;
}
/* a quick match waiting in its room: another one waiting whose code comes first (its code given: that room is
   joined, this one closed), else 0 */
int Net_QuickRival(char *code) {
    if (sQuickRival[0] == 0 || !sHosting || sSession) {
        return 0;
    }
    memcpy(code, sQuickRival, 6);
    return 1;
}
/* the room's code, once the board has given it ("" before) */
const char *Net_HostCode(void) { return sCode; }

/* a board line's tab-separated fields (empty ones kept) */
static int split_tabs(const char *line, char f[][32], int max) {
    int n = 0;
    while (n < max) {
        int k = 0;
        while (*line && *line != '\t' && *line != '\n' && *line != '\r') {
            if (k < 31) {
                f[n][k++] = *line;
            }
            line++;
        }
        f[n++][k] = 0;
        if (*line != '\t') {
            break;
        }
        line++;
    }
    return n;
}
static void add_server_room(const char *line) {
    char f[5][32];
    Room *r;
    int i, n = split_tabs(line, f, 5);
    if (n < 3 || sRoomN >= MAXROOMS || f[0][0] == '#') {
        return;
    }
    for (i = 0; i < sRoomN; i++) {
        if (strcmp(sRooms[i].code, f[0]) == 0) {
            return;
        }
    }
    r = &sRooms[sRoomN];
    memset(r, 0, sizeof(*r));
    if (!addr_parse(f[2], &r->addr)) {
        if (n < 4 || !addr_parse(f[3], &r->addr)) {
            if (n < 5 || !addr_parse(f[4], &r->addr)) {
                return;
            }
        }
    } else if (n >= 4) {
        addr_parse(f[3], &r->addr2);
    }
    if (n >= 5) {
        addr_parse(f[4], &r->raddr);
    }
    snprintf(r->code, sizeof(r->code), "%s", f[0]);
    snprintf(r->name, sizeof(r->name), "%s", f[1]);
    r->pub = 1;
    r->best = -1;
    r->online = 1;
    r->maxPings = 25;
    sRoomN++;
}

/* the room's relay: the user name and password from the board (GET /turn: "user\tpassword[\tserver]"; asked again
   after 12 hours), then the allocation */
static void turn_poll(uint64_t t, int done) {
    if (sTurnState == TS_READY && t - sTurnCredAt > 12ull * 3600 * 1000000) {
        turn_set(TS_NONE);
    }
    if (sTurnState == TS_NONE && !http_busy()) {
        http_start(H_TURN, "/turn", NULL);
        turn_set(TS_ASKING);
    }
    if (done == H_TURN) {
        char f[3][32], srv[64] = "turn.cloudflare.com:3478", user[200] = "", pass[200] = "";
        int k = sscanf(sHttpBuf, "%199[^\t\n]\t%199[^\t\n]\t%63[^\t\n]", user, pass, srv);
        (void)f;
        if (k < 2) {
            lg("net: the board has no relay (TURN)\n");
            turn_set(TS_FAILED);
        } else {
            struct addrinfo hints, *res = NULL;
            char host[64], port[16] = "3478";
            snprintf(sTurnUser, sizeof(sTurnUser), "%s", user);
            snprintf(sTurnPass, sizeof(sTurnPass), "%s", pass);
            sTurnRealm[0] = sTurnNonce[0] = 0;
            sscanf(srv, "%63[^:]:%15s", host, port);
            memset(&hints, 0, sizeof(hints));
            hints.ai_family = AF_INET;
            hints.ai_socktype = SOCK_DGRAM;
            if (getaddrinfo(host, port, &hints, &res) == 0 && res != NULL) {
                struct addrinfo *r;
                int k;
                sTurnCandN = 0;
                sTurnCandAt = 0;
                for (r = res; r != NULL && sTurnCandN < 4; r = r->ai_next) { /* (each address, on its port and on 53) */
                    for (k = 0; k < sTurnCandN && ((struct sockaddr_in *)r->ai_addr)->sin_addr.s_addr != sTurnCand[k].sin_addr.s_addr; k++) {
                    }
                    if (k == sTurnCandN) {
                        sTurnCand[sTurnCandN++] = *(struct sockaddr_in *)r->ai_addr;
                    }
                }
                for (k = 0, r = NULL; k < 4 && sTurnCandN + k < 8 && k < sTurnCandN; k++) {
                    sTurnCand[sTurnCandN + k] = sTurnCand[k];
                    sTurnCand[sTurnCandN + k].sin_port = htons(53);
                }
                sTurnCandN += k;
                sTurnSrv = sTurnCand[0];
                freeaddrinfo(res);
                sTurnCredAt = t;
                sTurnDeletes = 0;
                turn_set(TS_CREDS);
            } else {
                lg("net: the relay %s could not be found\n", srv);
                turn_set(TS_FAILED);
            }
        }
    }
    turn_tick(t);
}
/* the room's relay ready, or not to be (at most 6 s from the start) */
static int turn_settled(uint64_t t) { return sTurnState == TS_READY || sTurnState == TS_FAILED || t - sInetT0 > 6000000u; }

static void rank_done(int done);
static void inet_poll(uint64_t t) {
    int done = http_poll();
    rank_done(done);
    char post[256];
    if (sCloseCode[0] && !http_busy()) {
        snprintf(post, sizeof(post), "code=%s", sCloseCode);
        http_start(H_CLOSE, "/close", post);
        sCloseCode[0] = 0;
    }
    if (sHosting) {
        turn_poll(t, done);
    }
    if (sHosting || sSearching) {
        if (sPublicAddr[0] == 0 && sStunTries < 9 && t - sStunLast > 400000u) {
            stun_send();
            sStunLast = t;
        }
    }
    /* the room: the board's code, again every 10 s; its probes every second, each one punched for 10 s */
    if (sHosting) {
        int stunDone = (sPublicAddr[0] != 0 || sStunTries >= 9) && upnp_settled(t) && turn_settled(t);
        if (done == H_HOST) {
            char code[8];
            if (sscanf(sHttpBuf, "OK %7s", code) == 1) {
                if (sCode[0] == 0) {
                    lg("net: the board gave the room the code %s (this handheld: %s, %s)\n", code, sPublicAddr[0] ? sPublicAddr : "no public address",
                       sLocalAddr);
                }
                snprintf(sCode, sizeof(sCode), "%s", code);
                sInetErr[0] = 0;
            } else {
                snprintf(sInetErr, sizeof(sInetErr), "The room board did not answer");
                lg("net: the board's answer: %.80s\n", sHttpBuf);
            }
            sInetHostRefresh = t;
        }
        if (done == H_PROBES) {
            char *l = sHttpBuf, *nl;
            for (; *l; l = nl + 1) {
                char f[4][32];
                long id;
                nl = strchr(l, '\n');
                if (nl == NULL) {
                    nl = l + strlen(l) - 1;
                }
                if (split_tabs(l, f, 4) >= 3 && sscanf(f[0], "%ld", &id) == 1) {
                    if (id > sProbeSince) {
                        sProbeSince = id;
                    }
                    if (sPunchN < 8) {
                        Punch *p = &sPunch[sPunchN++];
                        memset(p, 0, sizeof(*p));
                        addr_parse(f[2], &p->a);
                        addr_parse(f[3], &p->b);
                        p->until = t + 10000000u;
                        lg("net: %s wants to reach the room from %s / %s\n", f[1], f[2][0] ? f[2] : "(no public address)", f[3]);
                        turn_permit(p->a.sin_addr.s_addr); /* (and may, through the relay) */
                    }
                }
                if (*nl == 0) {
                    break;
                }
            }
        }
        if (done == H_QROOMS) { /* (the other quick matches waiting: the one whose code comes first is joined by the others) */
            char *l = sHttpBuf, *nl;
            for (; *l; l = nl + 1) {
                char f[2][32];
                nl = strchr(l, '\n');
                if (nl == NULL) {
                    nl = l + strlen(l) - 1;
                }
                if (split_tabs(l, f, 2) >= 1 && strlen(f[0]) == 5 && sCode[0] && strcmp(f[0], sCode) < 0 &&
                    (sQuickRival[0] == 0 || strcmp(f[0], sQuickRival) < 0)) {
                    snprintf(sQuickRival, sizeof(sQuickRival), "%s", f[0]);
                }
                if (*nl == 0) {
                    break;
                }
            }
            if (sQuickRival[0]) {
                lg("net: another quick match is waiting, room %s: joined\n", sQuickRival);
            }
        }
        if (!http_busy() && stunDone) {
            if (sCode[0] == 0 ? sInetHostState == 0 || t - sInetHostRefresh > 3000000u : t - sInetHostRefresh > 10000000u) {
                snprintf(post, sizeof(post), "code=%s&name=%s&pub=%d&addr=%s&laddr=%s&raddr=%s&ver=%d", sCode, sMyName, sPublic, adv_addr(), sLocalAddr, sRelayMe, NET_VER);
                http_start(H_HOST, "/host", post);
                sInetHostState = 1;
                sInetHostRefresh = t;
            } else if (sCode[0] != 0 && sPublic && sQuickRival[0] == 0 && t - sQuickAt > 4000000u) {
                char path[64];
                snprintf(path, sizeof(path), "/rooms?ver=%d", NET_VER);
                http_start(H_QROOMS, path, NULL);
                sQuickAt = t;
            } else if (sCode[0] != 0 && t - sInetProbePoll > 1000000u) {
                char path[64];
                snprintf(path, sizeof(path), "/probes?code=%s&since=%ld", sCode, sProbeSince);
                http_start(H_PROBES, path, NULL);
                sInetProbePoll = t;
            }
        }
        if (t - sPunchLast > 200000u) {
            int i;
            for (i = 0; i < sPunchN; i++) {
                if (t < sPunch[i].until) {
                    Msg m;
                    msg_init(&m, T_PONG); /* (an answer nobody asked for: it opens this side's router towards them) */
                    if (sPunch[i].a.sin_family == AF_INET) {
                        /* (the port STUN saw and the next ones: a router that gives each destination its own port
                           usually gives the next) */
                        struct sockaddr_in a = sPunch[i].a;
                        int k, base = ntohs(sPunch[i].a.sin_port);
                        for (k = -2; k <= 18; k++) {
                            if (base + k > 0 && base + k < 65536) {
                                a.sin_port = htons((uint16_t)(base + k));
                                send_to(&m, sizeof(m), &a);
                            }
                        }
                    }
                    if (sPunch[i].b.sin_family == AF_INET) {
                        send_to(&m, sizeof(m), &sPunch[i].b);
                    }
                }
            }
            sPunchLast = t;
        }
    }
    /* the search: the rooms from the board, then the handheld's address left with each, then the pings */
    if (sSearching) {
        int stunDone = (sPublicAddr[0] != 0 || sStunTries >= 9) && upnp_settled(t);
        if (done == H_ROOMS) {
            char *l = sHttpBuf, *nl;
            if (strncmp(sHttpBuf, "ERROR", 5) == 0 || sHttpLen == 0) {
                snprintf(sInetErr, sizeof(sInetErr), "The room board did not answer");
            }
            for (; *l; l = nl + 1) {
                nl = strchr(l, '\n');
                if (nl == NULL) {
                    nl = l + strlen(l) - 1;
                }
                if (*l != '\n') {
                    add_server_room(l);
                }
                if (*nl == 0) {
                    break;
                }
            }
            sInetSearchState = 2;
            lg("net: the board's rooms: %d\n", sRoomN);
        }
        if (!http_busy() && stunDone) {
            if (sInetSearchState == 0) {
                char path[64];
                if (sSearchCode[0]) {
                    snprintf(path, sizeof(path), "/room?code=%s&ver=%d", sSearchCode, NET_VER);
                } else {
                    snprintf(path, sizeof(path), "/rooms?ver=%d", NET_VER);
                }
                http_start(H_ROOMS, path, NULL);
                sInetSearchState = 1;
            } else if (sInetSearchState == 2 && sInetProbeAt < sRoomN) {
                snprintf(post, sizeof(post), "code=%s&name=%s&addr=%s&laddr=%s", sRooms[sInetProbeAt].code, sMyName, adv_addr(), sLocalAddr);
                http_start(H_PROBE, "/probe", post);
                sRooms[sInetProbeAt].lastPing = t + 800000u; /* (its pings a moment after: the room must hear of it first) */
                sInetProbeAt++;
            }
        }
    }
}
/* the search has asked the board (rooms known, or none) */
int Net_InetSearched(void) { return !sInet || sInetSearchState == 2; }

static void receive(void);
static void stats(int force);
static void stat_fight(int bits);
static void replay_end(void);
static void rec_finish(void);
static int sReplay, sReplayView;

/* ---- the online ranking (port/r36s/server/worker.js): this player's name kept on the board with a token only this
   handheld has (online_id.txt); each online fight's course told to the board: a beat at its start and every 20 s,
   then its end (W won: a life bar at 0, L lost, F left from the menu, X this handheld's connection dropped, D the
   rival gone). The board settles it from what both said. The messages queued, sent one at a time in the
   background (in the menus too, until they go) ---- */
static char sToken[40];
static const char *token(void) {
    if (sToken[0] == 0) {
        FILE *fp = fopen("online_id.txt", "r");
        if (fp != NULL) {
            if (fgets(sToken, sizeof(sToken), fp) == NULL) {
                sToken[0] = 0;
            }
            fclose(fp);
            sToken[strcspn(sToken, "\r\n \t")] = 0;
        }
        if (strlen(sToken) < 16) { /* (a new one: 32 hex digits from the system's random numbers) */
            unsigned char r[16];
            int i, ok = 0;
            fp = fopen("/dev/urandom", "rb");
            if (fp != NULL) {
                ok = fread(r, 1, 16, fp) == 16;
                fclose(fp);
            }
            for (i = 0; i < 16; i++) {
                if (!ok) {
                    r[i] = (uint8_t)(rand() ^ (int)(now_us() >> (i % 8)));
                }
                snprintf(sToken + i * 2, 3, "%02x", r[i]);
            }
            fp = fopen("online_id.txt", "w");
            if (fp != NULL) {
                fprintf(fp, "%s\n", sToken);
                fclose(fp);
            }
        }
    }
    return sToken;
}
/* the board asked and its answer waited for (the menus' own requests: a name, the ranking); -1 no answer */
static int board_call(const char *path, const char *post, char *out, int n) {
    char cmd[900];
    FILE *fp;
    int len = 0;
    if (!Net_InetReady()) {
        return -1;
    }
    if (post != NULL) {
        snprintf(cmd, sizeof(cmd), "curl -s -k -m 8 -d '%s' '%s%s' 2>/dev/null || wget -q -T 8 -O - --no-check-certificate --post-data='%s' '%s%s' 2>/dev/null",
                 post, sServer, path, post, sServer, path);
    } else {
        snprintf(cmd, sizeof(cmd), "curl -s -k -m 8 '%s%s' 2>/dev/null || wget -q -T 8 -O - --no-check-certificate '%s%s' 2>/dev/null", sServer, path,
                 sServer, path);
    }
    fp = popen(cmd, "r");
    if (fp == NULL) {
        return -1;
    }
    while (len < n - 1) {
        size_t k = fread(out + len, 1, (size_t)(n - 1 - len), fp);
        if (k == 0) {
            break;
        }
        len += (int)k;
    }
    out[len] = 0;
    pclose(fp);
    return len > 0 ? len : -1;
}
/* this player's name on the board: 1 his (taken now, or his already), 0 someone else's, -1 the board did not answer */
int Net_Register(const char *name) {
    char post[128], out[64];
    snprintf(post, sizeof(post), "name=%s&token=%s", name, token());
    if (board_call("/register", post, out, sizeof(out)) < 0) {
        lg("net: the board did not answer about the name %s\n", name);
        return -1;
    }
    lg("net: the name %s on the board: %.10s", name, out);
    return strncmp(out, "OK", 2) == 0 ? 1 : strncmp(out, "TAKEN", 5) == 0 ? 0 : -1;
}
/* the ranking (q: a name's part, or NULL for the 50 best) into out: lines "rank\tname\tfav\twins\tlosses\tfwins" */
int Net_Ranking(const char *q, char *out, int n) {
    char path[64];
    snprintf(path, sizeof(path), "/ranking%s%s", q != NULL && q[0] ? "?q=" : "", q != NULL ? q : "");
    return board_call(path, NULL, out, n);
}

typedef struct RankMsg {
    char path[10];
    char post[200];
} RankMsg;
static RankMsg sRq[12];
static int sRqN;
static uint64_t sRankBeat, sRankRetry;
static void rank_push(const char *path, const char *post) {
    if (sRqN == 12) { /* (full: the oldest beat dropped, else the oldest) */
        int i, k = 0;
        for (i = 0; i < sRqN; i++) {
            if (strcmp(sRq[i].path, "/beat") == 0) {
                k = i;
                break;
            }
        }
        memmove(&sRq[k], &sRq[k + 1], (size_t)(sRqN - k - 1) * sizeof(RankMsg));
        sRqN--;
    }
    snprintf(sRq[sRqN].path, sizeof(sRq[sRqN].path), "%s", path);
    snprintf(sRq[sRqN].post, sizeof(sRq[sRqN].post), "%s", post);
    sRqN++;
}
static void rank_key(char *out, int n) { snprintf(out, (size_t)n, "%s-%08x-%d-%d", sSessCode, sHostNonce, sBattleNo, sSeg); }
static void rank_beat(void) {
    char post[200], key[48];
    if (!sNetOnline || !sSessCode[0]) {
        return;
    }
    rank_key(key, sizeof(key));
    snprintf(post, sizeof(post), "key=%s&side=%d&name=%s&token=%s", key, sHost ? 0 : 1, sMyName, token());
    rank_push("/beat", post);
}
static void rank_report(char out) {
    char post[200], key[48], fav[40] = "";
    int times = 0, i, k = 0;
    const char *f;
    if (!sNetOnline || !sSessCode[0]) {
        return;
    }
    f = Net_StatFavorite(1, &times);
    for (i = 0; f != NULL && f[i] && k < 30; i++) { /* (its name, for the board: letters, digits, spaces as +) */
        char c = f[i];
        fav[k++] = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '(' || c == ')' || c == '-' || c == '.' ? c : '+';
    }
    fav[k] = 0;
    rank_key(key, sizeof(key));
    snprintf(post, sizeof(post), "key=%s&side=%d&name=%s&token=%s&out=%c&fav=%s", key, sHost ? 0 : 1, sMyName, token(), out, fav);
    rank_push("/report", post);
    lg("net: told the board: battle %s, %c\n", key, out);
}
/* the queue's turn: one message at a time, again 5 s later if the board did not take it */
static void rank_done(int done) {
    if (done == H_RANK && sRqN > 0) {
        if (strncmp(sHttpBuf, "OK", 2) == 0 || strncmp(sHttpBuf, "BAD", 3) == 0) {
            memmove(&sRq[0], &sRq[1], (size_t)(sRqN - 1) * sizeof(RankMsg));
            sRqN--;
        } else {
            sRankRetry = now_us() + 5000000u;
        }
    }
}
static void rank_tick(uint64_t t) {
    if (sHttp != NULL && sHttpWhat == H_RANK) {
        rank_done(http_poll());
    }
    if (sActive && sInFight && !sDead && sNetOnline && t - sRankBeat > 20000000u) {
        sRankBeat = t;
        rank_beat();
    }
    if (sRqN > 0 && !http_busy() && t >= sRankRetry && Net_InetReady()) {
        http_start(H_RANK, sRq[0].path, sRq[0].post);
    }
}

/* where a room is sent to: straight, unless only the relay has reached it */
static const struct sockaddr_in *room_to(const Room *r) {
    return (r->online && !r->direct && r->relayed) ? &r->raddr : &r->addr;
}
/* a room's round trip known well enough (online through the relay: a few more pings, for a straight answer) */
static int room_settled(const Room *r) {
    return r->pongs >= 3 && (!r->online || r->direct || r->pings >= 12);
}

/* the lobby's and the menus' turn: what came in, the room's announcement, the search's pings, the join's requests */
void Net_Poll(void) {
    uint64_t t;
    int i;
    if (sSock < 0) {
        return;
    }
    receive();
    t = now_us(); /* (after: what came in may be newer than a time taken before) */
    if (sInet) {
        inet_poll(t);
    }
    rank_tick(t);
    if (sHosting && sPublic && !sInet && t - sLastAnn > 1000000u) {
        Msg m;
        room_msg(&m);
        broadcast(&m);
        sLastAnn = t;
    }
    if (sSearching && !sInet && t - sLastFind > 500000u) {
        Msg m;
        msg_init(&m, T_FIND);
        memcpy(m.code, sSearchCode, 6);
        broadcast(&m);
        sLastFind = t;
    }
    for (i = 0; i < sRoomN; i++) {
        Room *r = &sRooms[i];
        if (sSearching && r->pings < (r->maxPings ? r->maxPings : 3) && !room_settled(r) && t - r->lastPing > (r->online ? 200000u : 150000u)) {
            Msg m;
            msg_init(&m, T_PING);
            m.t = (uint32_t)t;
            send_to(&m, sizeof(m), &r->addr);
            if (r->online && r->nonce == 0 && r->addr2.sin_family == AF_INET) { /* (not answered yet: its own network's address too) */
                send_to(&m, sizeof(m), &r->addr2);
            }
            if (r->online && !r->direct && r->raddr.sin_family == AF_INET) { /* (and its address on the relay) */
                send_to(&m, sizeof(m), &r->raddr);
            }
            r->pings++;
            r->lastPing = t;
        }
    }
    if (sJoining >= 0 && !sSession && sJoinResult == 0) {
        if (t - sJoinLast > 300000u) {
            Msg m;
            msg_init(&m, T_JOIN);
            m.b = (uint8_t)(gVitaWide != 0);
            m.t = (uint32_t)(sRooms[sJoining].best >= 0 ? sRooms[sJoining].best / 1000 : 0);
            send_to(&m, sizeof(m), room_to(&sRooms[sJoining]));
            if (sRooms[sJoining].online && sRooms[sJoining].nonce == 0 && sRooms[sJoining].addr2.sin_family == AF_INET) {
                send_to(&m, sizeof(m), &sRooms[sJoining].addr2);
            }
            sJoinLast = t;
        }
        if (t - sJoinT0 > (sRooms[sJoining].online ? 10000000u : 6000000u)) {
            sJoinResult = -2;
        }
    }
    if (sSession && !sActive) {
        if (t - sLastBeat > 1000000u) {
            send_msg(T_BEAT, &sPeer);
            sLastBeat = t;
        }
        if (!sLost && t - sPeerSeen > 30000000u) {
            lg("net: nothing from %s for 30 s\n", sPeerName);
            sLost = 1;
        }
    }
}

/* a room: code given back (5 letters / digits) */
void Net_Host(int pub, char *codeOut) {
    static const char kSet[] = "ABCDEFGHJKMNPQRSTUVWXYZ23456789";
    int i;
    Net_Open();
    if (sInet) { /* (online: the board gives the code, Net_HostCode) */
        inet_host_start(pub);
        codeOut[0] = 0;
        return;
    }
    for (i = 0; i < 5; i++) {
        sCode[i] = kSet[(uint32_t)rand() % (sizeof(kSet) - 1)];
    }
    sCode[5] = 0;
    memcpy(codeOut, sCode, 6);
    sHosting = 1;
    sPublic = pub;
    sLastAnn = 0;
    lg("net: room %s (%s) made by %s\n", sCode, pub ? "public" : "private", sMyName);
}
void Net_StopHosting(void) {
    if (sHosting && sInet) {
        inet_close();
    }
    sHosting = 0;
}

/* a search: code NULL for every public room */
void Net_Search(const char *code) {
    Net_Open();
    memset(sSearchCode, 0, sizeof(sSearchCode));
    if (code != NULL) {
        memcpy(sSearchCode, code, 5);
    }
    sRoomN = 0;
    sSearching = 1;
    sLastFind = 0;
    sJoining = -1;
    if (sInet) {
        inet_search_start(code);
    }
}
void Net_StopSearch(void) { sSearching = 0; sJoining = -1; }

/* the rooms found: count, and each one's name, code and ping (ms, -1 not yet; `done`: its pings are over) */
int Net_Rooms(void) { return sRoomN; }
const char *Net_RoomName(int i) { return sRooms[i].name; }
const char *Net_RoomCode(int i) { return sRooms[i].code; }
int Net_RoomPing(int i) { return sRooms[i].best >= 0 ? (sRooms[i].best + 999) / 1000 : -1; }
int Net_RoomDone(int i) {
    const Room *r = &sRooms[i];
    return (room_settled(r) || r->pings >= (r->maxPings ? r->maxPings : 3)) && now_us() - r->lastPing > 400000u;
}

void Net_Join(int i) {
    sJoining = i;
    sJoinResult = 0;
    sJoinT0 = now_us();
    sJoinLast = 0;
    lg("net: joining %s's room %s (ping %d ms)\n", sRooms[i].name, sRooms[i].code, Net_RoomPing(i));
}
/* 1 joined, 0 waiting, -1 the room is full, -2 no answer */
int Net_JoinResult(void) { return sJoinResult; }

/* ---- the picks: each field set, then exchanged ---- */
void Net_PickSet(int field, int value) {
    if (field >= 0 && field < PK_N) {
        sMyPick[field] = value;
    }
}
int Net_PickGet(int host, int field) {
    const int32_t *p = (host == sHost) ? sMyPick : sPeerPick;
    return field >= 0 && field < PK_N ? p[field] : 0;
}
/* starts the exchange (the host's seed drawn here) */
void Net_PickBegin(void) {
    if (sHost) {
        uint32_t seed = ((uint32_t)rand() << 16) ^ (uint32_t)rand() ^ (uint32_t)now_us();
        sMyPick[PK_SEED_LO] = (int32_t)(seed & 0xFFFF);
        sMyPick[PK_SEED_HI] = (int32_t)(seed >> 16);
    }
    sPickSent = 1;
    lg("net: my pick for battle %d: fighter %d costume %d\n", sBattleNo, sMyPick[PK_CHARA], sMyPick[PK_COSTUME]);
}
/* 1 both picks known on both, 0 waiting, -1 the other left */
int Net_PickPoll(void) {
    static uint64_t last;
    uint64_t t = now_us();
    Net_Poll();
    if (sLost || !sSession) {
        return -1;
    }
    if (t - last > 200000u) {
        Msg m;
        msg_init(&m, T_PICK);
        m.a = (uint8_t)sBattleNo;
        m.b = (uint8_t)sHavePeerPick;
        memcpy(m.data, sMyPick, sizeof(sMyPick));
        memcpy(m.fighter, sMyCharaName, 32);
        send_to(&m, sizeof(m), &sPeer);
        last = t;
    }
    if (sHavePeerPick && sPeerHasMine) {
        Msg m;
        int i;
        msg_init(&m, T_PICK); /* (a few more: the other may still be waiting for its "got it") */
        m.a = (uint8_t)sBattleNo;
        m.b = 1;
        memcpy(m.data, sMyPick, sizeof(sMyPick));
        memcpy(m.fighter, sMyCharaName, 32);
        for (i = 0; i < 3; i++) {
            send_to(&m, sizeof(m), &sPeer);
        }
        return 1;
    }
    return 0;
}
unsigned Net_Seed(void) {
    const int32_t *p = sHost ? sMyPick : sPeerPick;
    return (uint32_t)(p[PK_SEED_LO] & 0xFFFF) | (uint32_t)p[PK_SEED_HI] << 16;
}

/* ---- the battle ---- */
/* the picks exchanged and the battle set up (src/menu/menu_c_e.c): lockstep from its fight on, the same picture
   shape and button assignment on both */
void Net_BattleBegin(void) {
    int i;
    for (i = 0; i < 8; i++) { /* (this player's own assignment, before Net_Active makes the battle's Normal) */
        sKeyLocal[i] = Port_KeyGet(0, i);
    }
    sActive = 1;
    sDead = 0;
    sSolo = 0;
    sSeg = -1;
    sPeerSeg = -1;
    sInFight = 0;
    sPickSent = 0;
    sCharSel = 0;
    sPeerChoice = 0;
    sPeerChoiceSeg = -1;
    if (sPeerWide != (gVitaWide != 0)) { /* (the shape of the picture changes the fight: the same on both) */
        sWideSaved = gVitaWide;
        Vita_SetWide(0);
    }
    lg("net: battle %d with %s (picture %s; buttons %d %d %d %d %d %d %d %d)\n", sBattleNo, sPeerName, gVitaWide ? "16:9" : "4:3",
       sKeyLocal[0], sKeyLocal[1], sKeyLocal[2], sKeyLocal[3], sKeyLocal[4], sKeyLocal[5], sKeyLocal[6], sKeyLocal[7]);
}

/* the menus again (port/src/headless.c __wrap_Progress_Main): the battle's settings put back */
void Net_MenusEnter(void) {
    if (!sActive) {
        return;
    }
    stats(1);
    if (sReplay) {
        replay_end();
    } else if (sInFight && !sDead) { /* (the battle's last fight: it ended with the battle, no pad read after it in the fight) */
        extern int Port_BattleWinnerBits(void);
        sInFight = 0;
        lg("net: fight %d over after %u reads (end of the battle)\n", sSeg, sF);
        stat_fight(Port_BattleWinnerBits());
        rec_finish();
    }
    sInFight = 0;
    sActive = 0;
    sBattleNo++;
    if (sWideSaved >= 0) {
        Vita_SetWide(sWideSaved);
        sWideSaved = -1;
    }
    if (sDead) {
        sLost = 1;
    }
    sPeerSeen = now_us();
}

/* the character select of a session (src/menu/menu_c_e.c): the guest's player is pad 1 there (his side, 2P) */
void Net_CharSel(int on) {
    if (on && !sCharSel) {
        int i;
        sMenuSeq = sRemLastSeq = 0;
        sRemQn = sRemDone = sLocalDone = 0;
        neutral(sRemHeld);
        for (i = 0; i < 8; i++) {
            neutral(sMenuHist[i]);
        }
        sHavePeerPick = sPeerHasMine = 0;
    }
    sCharSel = on;
}
int Net_RoutePad1(void) { return sActive || (sSession && sCharSel); }
/* the local player's side is done (chosen), as the other's game should show it */
void Net_CharSelDone(int done) { sLocalDone = done; }
/* the other player's side is done on his screen / he has finished the whole select (his pick came) */
int Net_RemoteDone(void) { return sRemDone || sHavePeerPick; }
int Net_PeerFinished(void) { return sHavePeerPick; }

/* ---- this player's statistics (dnb_stats.txt): battles, wins and losses, online (internet) and on the same
   Wi-Fi apart, and how often each fighter was his ---- */
typedef struct StatChara {
    int id, n[2];
    char name[32];
} StatChara;
static int sStat[2][4], sStatLoaded, sStatCharaN; /* (battles, wins to the end, losses, wins by forfeit: the other left) */
static int sFightCounted, sWinStart; /* (this fight already in the statistics; the result's winner bits at its start) */
static StatChara sStatChara[200];

void Net_PickNameChar(int i, int c) {
    if (i >= 0 && i < (int)sizeof(sMyCharaName) - 1) {
        sMyCharaName[i] = (char)c;
        sMyCharaName[i + 1] = 0;
    }
}

static void stat_load(void) {
    FILE *fp;
    char l[128];
    if (sStatLoaded) {
        return;
    }
    sStatLoaded = 1;
    fp = fopen("dnb_stats.txt", "r");
    if (fp == NULL) {
        return;
    }
    while (fgets(l, sizeof(l), fp) != NULL) {
        int a, b, c, d = 0;
        char name[32];
        if (sscanf(l, "local %d %d %d %d", &a, &b, &c, &d) >= 3) {
            sStat[0][0] = a; sStat[0][1] = b; sStat[0][2] = c; sStat[0][3] = d;
        } else if (sscanf(l, "online %d %d %d %d", &a, &b, &c, &d) >= 3) {
            sStat[1][0] = a; sStat[1][1] = b; sStat[1][2] = c; sStat[1][3] = d;
        } else if (sscanf(l, "fighter %d %d %d %31[^\n]", &a, &b, &c, name) == 4 && sStatCharaN < 200) {
            sStatChara[sStatCharaN].id = a;
            sStatChara[sStatCharaN].n[0] = b;
            sStatChara[sStatCharaN].n[1] = c;
            snprintf(sStatChara[sStatCharaN].name, 32, "%s", name);
            sStatCharaN++;
        }
        (void)d;
    }
    fclose(fp);
}
static void stat_save(void) {
    FILE *fp = fopen("dnb_stats.txt", "w");
    int i;
    if (fp == NULL) {
        return;
    }
    fprintf(fp, "local %d %d %d %d\nonline %d %d %d %d\n", sStat[0][0], sStat[0][1], sStat[0][2], sStat[0][3], sStat[1][0], sStat[1][1], sStat[1][2],
            sStat[1][3]);
    for (i = 0; i < sStatCharaN; i++) {
        fprintf(fp, "fighter %d %d %d %s\n", sStatChara[i].id, sStatChara[i].n[0], sStatChara[i].n[1], sStatChara[i].name);
    }
    fclose(fp);
}
/* a fight of this session decided: winner bits 1 side 0, 2 side 1 (8: left, not counted) */
static void stat_fight(int bits) {
    extern int Port_BattleWinnerBits(void);
    int me = sHost ? 0 : 1, on = sNetOnline, i, id = sMyPick[0];
    if ((bits & 8) || !(bits & 3) || sFightCounted) {
        return;
    }
    sFightCounted = 1;
    rank_report((bits & (1 << me)) ? 'W' : 'L');
    stat_load();
    sStat[on][0]++;
    sStat[on][(bits & (1 << me)) ? 1 : 2]++;
    for (i = 0; i < sStatCharaN && sStatChara[i].id != id; i++) {
    }
    if (i == sStatCharaN && sStatCharaN < 200) {
        memset(&sStatChara[i], 0, sizeof(sStatChara[i]));
        sStatChara[i].id = id;
        sStatCharaN++;
    }
    if (i < 200) {
        sStatChara[i].n[on]++;
        if (sMyCharaName[0]) {
            snprintf(sStatChara[i].name, 32, "%s", sMyCharaName);
        }
    }
    stat_save();
    lg("net: fight decided, %s; this player's %s: %d battles, %d wins, %d losses\n", (bits & (1 << me)) ? "won" : "lost",
       on ? "online" : "same Wi-Fi", sStat[on][0], sStat[on][1], sStat[on][2]);
}
/* a fight not played to its end (a forfeit from the in-battle menu, or a player gone): a loss for the one who left,
   a win by forfeit for the other (apart from the wins to the end); nothing when the fight was already decided (a
   life bar at 0 before) */
static void stat_forfeit(int won, char out) {
    int on = sNetOnline, i, id = sMyPick[0];
    if (sFightCounted) {
        return;
    }
    sFightCounted = 1;
    rank_report(out);
    stat_load();
    sStat[on][0]++;
    sStat[on][won ? 3 : 2]++;
    if (sInFight) {
        for (i = 0; i < sStatCharaN && sStatChara[i].id != id; i++) {
        }
        if (i == sStatCharaN && sStatCharaN < 200) {
            memset(&sStatChara[i], 0, sizeof(sStatChara[i]));
            sStatChara[i].id = id;
            sStatCharaN++;
        }
        if (i < 200) {
            sStatChara[i].n[on]++;
            if (sMyCharaName[0]) {
                snprintf(sStatChara[i].name, 32, "%s", sMyCharaName);
            }
        }
    }
    stat_save();
    lg("net: not played to the end: %s; this player's %s: %d battles, %d wins, %d losses, %d wins by forfeit\n", won ? "a win by forfeit" : "a loss",
       on ? "online" : "local", sStat[on][0], sStat[on][1], sStat[on][2], sStat[on][3]);
}
int Net_Stat(int online, int what) {
    stat_load();
    return sStat[online != 0][what & 3];
}
const char *Net_StatFavorite(int online, int *times) {
    int i, best = -1;
    stat_load();
    for (i = 0; i < sStatCharaN; i++) {
        if (sStatChara[i].n[online != 0] > 0 && (best < 0 || sStatChara[i].n[online != 0] > sStatChara[best].n[online != 0])) {
            best = i;
        }
    }
    if (best < 0) {
        return NULL;
    }
    *times = sStatChara[best].n[online != 0];
    return sStatChara[best].name[0] ? sStatChara[best].name : "?";
}

int Net_Active(void) { return sActive; }
/* the fight's two views each on the whole screen (src/battle/btl_cam.c), and which one this handheld shows */
int Net_FullViews(void) { return sActive; }
/* the other handheld's next fight has started (src/battle/btl_seq.c): this one's intros end now */
int Net_SkipIntro(void) { return sActive && !sDead && sPeerSeg > sSeg; }
int Net_LocalSide(void) { return sReplay ? sReplayView : sActive ? (sHost ? 0 : 1) : -1; }
int gPortHideView = -1; /* while Battle_DrawSplit runs: the view not shown (src/battle/battle.c) */

/* this player's buttons as Normal's: the button that has the action his own assignment gives to the one pressed
   (Options > Controller: key[i] = the action of button i; buttons circle, cross, square, triangle, L1, L2, R1, R2) */
static void to_normal(uint8_t *d) {
    static const unsigned kBit[8] = {0x2000, 0x4000, 0x8000, 0x1000, 0x0400, 0x0100, 0x0800, 0x0200};
    static const int kNormal[8] = {2, 1, 0, 3, 5, 4, 6, 7}; /* (the handhelds' Normal: src/sys/save.c Save_PortDefaultKeys) */
    unsigned held = ~(d[0] | d[1] << 8) & 0xFFFF, out = held, i, j;
    for (i = 0; i < 8; i++) {
        out &= ~kBit[i];
    }
    for (i = 0; i < 8; i++) {
        if (held & kBit[i]) {
            for (j = 0; j < 8; j++) {
                if (kNormal[j] == sKeyLocal[i]) {
                    out |= kBit[j];
                }
            }
        }
    }
    d[0] = (uint8_t)(~out & 0xFF);
    d[1] = (uint8_t)(~(out >> 8) & 0xFF);
}

static void send_inputs(void) {
    Pkt p;
    uint32_t first, k;
    memset(&p, 0, sizeof(p));
    memcpy(p.magic, "BT3N", 4);
    p.type = T_INPUT;
    p.ver = NET_VER;
    p.seg = (uint8_t)sSeg;
    p.battle = (uint8_t)sBattleNo;
    first = sLocalHave > WIN ? sLocalHave - WIN : 0;
    p.first = first;
    p.count = (uint8_t)(sLocalHave - first);
    for (k = 0; k < p.count; k++) {
        memcpy(p.in[k], sLocal[(first + k) % RING], 6);
    }
    p.ts = (uint32_t)now_us();
    p.echo = sLastEcho;
    if (sRttMs >= 0) {
        int v = (sRttMs > 65000 ? 65000 : sRttMs) + 1;
        p.pad[0] = (uint8_t)v;
        p.pad[1] = (uint8_t)(v >> 8);
    }
    for (k = 0; k < HRING; k++) { /* the latest hash */
        if (sMyH[k][0] != 0 && sMyH[k][0] > p.hframe) {
            p.hframe = sMyH[k][0];
            p.hash = sMyH[k][1];
        }
    }
    send_to(&p, sizeof(p), &sPeer);
    /* (twice: a Wi-Fi packet lost now and then otherwise held the other up until the next one, a read later) */
    send_to(&p, sizeof(p), &sPeer);
    sStatPktOut++;
}

static void check_hash(uint32_t slot) {
    if (sMyH[slot][0] != 0 && sMyH[slot][0] == sRemH[slot][0] && sChecked[slot] != sMyH[slot][0]) {
        sChecked[slot] = sMyH[slot][0];
        if (sMyH[slot][1] != sRemH[slot][1]) {
            if (sStatDesync++ < 20) {
                lg("net: DESYNC at read %u: this %08x, the other %08x\n", sMyH[slot][0] - 1, sMyH[slot][1], sRemH[slot][1]);
            }
        }
        sRemH[slot][0] = 0;
    }
}

static void receive(void) {
    if (sSock < 0) {
        return;
    }
    for (;;) {
        union {
            Pkt p;
            Msg m;
        } u;
        Pkt *p = &u.p;
        struct sockaddr_in from;
        socklen_t fl = sizeof(from);
        uint8_t raw[1400];
        ssize_t n = recvfrom(sSock, raw, sizeof(raw), 0, (struct sockaddr *)&from, &fl);
        uint32_t k;
        if (n < 0) {
            return;
        }
        if (sTurnState >= TS_ALLOC && is_turn_srv(&from) && n >= 20 &&
            raw[4] == 0x21 && raw[5] == 0x12 && raw[6] == 0xA4 && raw[7] == 0x42 && !(raw[0] == 0x01 && raw[1] == 0x01)) { /* (TURN's) */
            if (!turn_answer(raw, &n, &from)) {
                continue;
            }
        } else if (sNoDirect && ntohs(from.sin_port) == sNoDirect) {
            continue;
        }
        if (n > (ssize_t)sizeof(u)) {
            continue;
        }
        memcpy(&u, raw, (size_t)n);
        if (n >= 20 && ((uint8_t *)&u)[0] == 0x01 && ((uint8_t *)&u)[1] == 0x01) {
            stun_answer((const uint8_t *)&u, (int)n);
            continue;
        }
        if (n < 8 || memcmp(p->magic, "BT3N", 4) != 0) {
            continue;
        }
        if (p->type != T_INPUT) {
            handle_msg(&u.m, &from, (size_t)n);
            continue;
        }
        if (n != (ssize_t)sizeof(Pkt) || !sSession || from.sin_addr.s_addr != sPeer.sin_addr.s_addr || from.sin_port != sPeer.sin_port) {
            continue;
        }
        sPeerSeen = now_us();
        if (p->battle != (uint8_t)sBattleNo || !sActive) {
            continue;
        }
        sStatPktIn++;
        if ((int)p->seg > sPeerSeg) {
            sPeerSeg = p->seg;
        }
        sLastEcho = p->ts;
        if (p->echo != 0) {
            sRtt = (uint32_t)now_us() - p->echo;
            if (sRtt < 5000000u) {
                int ms = (int)(sRtt / 1000u);
                sRttMs = sRttMs < 0 ? ms : (sRttMs * 7 + ms) / 8;
            }
        }
        if (p->pad[0] | p->pad[1]) {
            sPeerRttMs = (p->pad[0] | p->pad[1] << 8) - 1;
        }
        if (p->hframe != 0) {
            uint32_t slot = ((p->hframe - 1) / HEVERY) % HRING;
            if (p->seg == (uint8_t)sSeg) {
                sRemH[slot][0] = p->hframe;
                sRemH[slot][1] = p->hash;
                check_hash(slot);
            }
        }
        if (p->seg != (uint8_t)sSeg || p->count > WIN) {
            continue;
        }
        for (k = 0; k < p->count; k++) {
            uint32_t f = p->first + k;
            if (f == sRemoteHave && f < sF + RING - WIN) {
                memcpy(sRemote[f % RING], p->in[k], 6);
                sRemoteHave++;
            }
        }
    }
}

static void stats(int force) {
    uint64_t t = now_us();
    if (sStatT0 == 0) {
        sStatT0 = t;
        return;
    }
    if (!force && t - sStatT0 < 10000000u) {
        return;
    }
    if (sStatReads > 0) {
        lg("net: %u reads in %.1f s (%.1f a second), waited for the other %u times (%.1f ms in all, longest %.1f ms), packets %u out / %u in,"
           " round trip about %.1f ms, desyncs %u\n", sStatReads, (t - sStatT0) / 1e6, sStatReads / ((t - sStatT0) / 1e6), sStatWaits,
           sStatWaitUs / 1000.0, sStatMaxWaitUs / 1000.0, sStatPktOut, sStatPktIn, sRtt / 1000.0, sStatDesync);
    }
    sStatT0 = t;
    sStatReads = sStatWaits = sStatPktIn = sStatPktOut = 0;
    sStatWaitUs = sStatMaxWaitUs = 0;
}

/* ---- the fights' seeds: each fight starts from the battle's seed and its number, on both handhelds (and in a
   replay), whatever the menus and the intros did to the game's random numbers ---- */
static uint32_t seg_seed(uint32_t seed, int seg) { return seed ^ (uint32_t)(seg + 1) * 0x9E3779B9u; }
static void fight_seed(uint32_t s) {
    extern void Rand_Seed(unsigned seed);
    extern void Rand_SeedFloat(float seed);
    Rand_Seed(s);
    Rand_SeedFloat((float)(s & 0xFFFF) / 65536.0f);
}

/* ---- the replays: a fight's setup and both pads of each of its reads (replays/last.bin: the last fight; Save
   replay copies it to replays/replay1..3.bin, the oldest replaced) ---- */
typedef struct __attribute__((packed)) RepHead {
    char magic[4];           /* "BT3R" */
    uint32_t ver, saved;     /* (saved: the time, seconds since 1970) */
    char player[2][17];      /* side 0's and side 1's */
    char fighter[2][32];
    int32_t pick[2][PK_N];   /* side 0's (the host's) and side 1's picks */
    uint32_t seed, wide, reads, hashes;
} RepHead;
static RepHead sRec;
static uint8_t *sRecIn;      /* 12 bytes a read: pad 0, pad 1 */
static uint32_t *sRecHash;   /* every 30 reads */
static uint32_t sRecCap, sRecOn;

static void rec_start(uint32_t seed) {
    memset(&sRec, 0, sizeof(sRec));
    memcpy(sRec.magic, "BT3R", 4);
    sRec.ver = 1;
    snprintf(sRec.player[0], 17, "%s", sHost ? sMyName : sPeerName);
    snprintf(sRec.player[1], 17, "%s", sHost ? sPeerName : sMyName);
    snprintf(sRec.fighter[0], 32, "%s", sHost ? sMyCharaName : sPeerCharaName);
    snprintf(sRec.fighter[1], 32, "%s", sHost ? sPeerCharaName : sMyCharaName);
    memcpy(sRec.pick[0], sHost ? sMyPick : sPeerPick, sizeof(sMyPick));
    memcpy(sRec.pick[1], sHost ? sPeerPick : sMyPick, sizeof(sMyPick));
    sRec.seed = seed;
    sRec.wide = (uint32_t)(gVitaWide != 0);
    sRecOn = 1;
}
static void rec_read(const uint8_t *p0, const uint8_t *p1, uint32_t hash) {
    if (!sRecOn) {
        return;
    }
    if (sRec.reads >= sRecCap) {
        uint32_t cap = sRecCap ? sRecCap * 2 : 30 * 60 * 4;
        uint8_t *in = realloc(sRecIn, (size_t)cap * 12);
        uint32_t *h = realloc(sRecHash, (size_t)(cap / HEVERY + 1) * 4);
        if (in == NULL || h == NULL) {
            sRecOn = 0;
            return;
        }
        sRecIn = in;
        sRecHash = h;
        sRecCap = cap;
    }
    memcpy(sRecIn + sRec.reads * 12, p0, 6);
    memcpy(sRecIn + sRec.reads * 12 + 6, p1, 6);
    if (sRec.reads % HEVERY == 0) {
        sRecHash[sRec.reads / HEVERY] = hash;
        sRec.hashes = sRec.reads / HEVERY + 1;
    }
    sRec.reads++;
}
static int rep_write(const char *path, const RepHead *h, const uint8_t *in, const uint32_t *hash) {
    FILE *fp = fopen(path, "wb");
    int ok;
    if (fp == NULL) {
        return 0;
    }
    ok = fwrite(h, sizeof(*h), 1, fp) == 1 && fwrite(in, 12, h->reads, fp) == h->reads && fwrite(hash, 4, h->hashes, fp) == h->hashes;
    fclose(fp);
    return ok;
}
/* the fight over: written as the last one */
static void rec_finish(void) {
    if (!sRecOn) {
        return;
    }
    sRecOn = 0;
    if (sRec.reads < 30) {
        return;
    }
    sRec.saved = (uint32_t)time(NULL);
    if (system("mkdir -p replays") != 0) {
    }
    if (rep_write("replays/last.bin", &sRec, sRecIn, sRecHash)) {
        lg("net: the fight's replay (%u reads) in replays/last.bin\n", sRec.reads);
    }
}
/* Save replay: the last fight kept in the oldest of the three places. 1 done */
int Net_ReplaySave(void) {
    char path[32];
    FILE *fp;
    uint8_t buf[4096];
    size_t n;
    int i, slot = 0;
    uint32_t oldest = 0xFFFFFFFFu;
    for (i = 1; i <= 3; i++) {
        RepHead h;
        snprintf(path, sizeof(path), "replays/replay%d.bin", i);
        fp = fopen(path, "rb");
        if (fp == NULL || fread(&h, sizeof(h), 1, fp) != 1 || memcmp(h.magic, "BT3R", 4) != 0) {
            if (fp != NULL) {
                fclose(fp);
            }
            slot = i;
            oldest = 0;
            break;
        }
        fclose(fp);
        if (h.saved < oldest) {
            oldest = h.saved;
            slot = i;
        }
    }
    fp = fopen("replays/last.bin", "rb");
    if (fp == NULL || slot == 0) {
        if (fp != NULL) {
            fclose(fp);
        }
        return 0;
    }
    {
        FILE *out;
        snprintf(path, sizeof(path), "replays/replay%d.bin", slot);
        out = fopen(path, "wb");
        if (out == NULL) {
            fclose(fp);
            return 0;
        }
        while ((n = fread(buf, 1, sizeof(buf), fp)) > 0) {
            if (fwrite(buf, 1, n, out) != n) {
                break;
            }
        }
        fclose(out);
    }
    fclose(fp);
    lg("net: replay saved as %s\n", path);
    return 1;
}
/* the saved replays, for the list (newest first): count, and each one's time and names */
static RepHead sList[3];
static int sListSlot[3], sListN;
int Net_ReplayList(void) {
    int i, j;
    sListN = 0;
    for (i = 1; i <= 3; i++) {
        char path[32];
        FILE *fp;
        snprintf(path, sizeof(path), "replays/replay%d.bin", i);
        fp = fopen(path, "rb");
        if (fp != NULL) {
            if (fread(&sList[sListN], sizeof(RepHead), 1, fp) == 1 && memcmp(sList[sListN].magic, "BT3R", 4) == 0) {
                sListSlot[sListN++] = i;
            }
            fclose(fp);
        }
    }
    for (i = 0; i < sListN; i++) { /* (newest first) */
        for (j = i + 1; j < sListN; j++) {
            if (sList[j].saved > sList[i].saved) {
                RepHead t = sList[i];
                int ts = sListSlot[i];
                sList[i] = sList[j];
                sListSlot[i] = sListSlot[j];
                sList[j] = t;
                sListSlot[j] = ts;
            }
        }
    }
    return sListN;
}
void Net_ReplayInfo(int i, char *when, int wn, char *who, int whn, char *players, int pn) {
    time_t t = (time_t)sList[i].saved;
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(when, (size_t)wn, "%Y-%m-%d %H:%M", &tm);
    snprintf(who, (size_t)whn, "%s vs %s", sList[i].fighter[0][0] ? sList[i].fighter[0] : "?", sList[i].fighter[1][0] ? sList[i].fighter[1] : "?");
    snprintf(players, (size_t)pn, "%s vs %s", sList[i].player[0], sList[i].player[1]);
}

/* ---- playing a replay: its battle set up by the character select (src/menu/menu_c_e.c), its reads fed to both pads ---- */
static int sReplayPending, sReplayEnded;
static RepHead sPlay;
static uint8_t *sPlayIn;
static uint32_t *sPlayHash, sPlayDesync, sPlayHeld;
static char sPendingPath[32];

/* the replay to play next ("last" or 0..2 of the list) */
void Net_ReplayChoose(int i) {
    if (i < 0) {
        snprintf(sPendingPath, sizeof(sPendingPath), "replays/last.bin");
    } else {
        snprintf(sPendingPath, sizeof(sPendingPath), "replays/replay%d.bin", sListSlot[i]);
    }
    sReplayPending = 1;
}
int Net_TakeReplayStart(void) { return sReplayPending; }
/* the character select: a replay waits to be set up (its file read here; 0 when it cannot be) */
int Net_ReplayPending(void) {
    FILE *fp;
    if (!sReplayPending) {
        return 0;
    }
    sReplayPending = 0;
    fp = fopen(sPendingPath, "rb");
    if (fp == NULL) {
        return 0;
    }
    free(sPlayIn);
    free(sPlayHash);
    sPlayIn = NULL;
    sPlayHash = NULL;
    if (fread(&sPlay, sizeof(sPlay), 1, fp) == 1 && memcmp(sPlay.magic, "BT3R", 4) == 0 && sPlay.reads < 30 * 60 * 30) {
        sPlayIn = malloc((size_t)sPlay.reads * 12 + 12);
        sPlayHash = malloc((size_t)sPlay.hashes * 4 + 4);
        if (sPlayIn == NULL || sPlayHash == NULL || fread(sPlayIn, 12, sPlay.reads, fp) != sPlay.reads ||
            fread(sPlayHash, 4, sPlay.hashes, fp) != sPlay.hashes) {
            free(sPlayIn);
            sPlayIn = NULL;
        }
    }
    fclose(fp);
    if (sPlayIn == NULL) {
        lg("net: %s could not be read\n", sPendingPath);
        return 0;
    }
    lg("net: replay %s: %s (%s) against %s (%s), %u reads\n", sPendingPath, sPlay.player[0], sPlay.fighter[0], sPlay.player[1], sPlay.fighter[1],
       sPlay.reads);
    return 1;
}
/* the replay's setup: side's pick field (side 0 the host's) */
int Net_ReplayGet(int side, int field) { return field >= 0 && field < PK_N ? sPlay.pick[side & 1][field] : 0; }
/* its battle set up: playing from its fight on */
void Net_ReplayBegin(void) {
    sReplay = 1;
    sActive = 1;
    sReplayView = 0;
    sReplayEnded = 0;
    sInFight = 0;
    sF = 0;
    sPlayDesync = 0;
    sPlayHeld = ~0u;
    if (sPlay.wide != (uint32_t)(gVitaWide != 0)) {
        sWideSaved = gVitaWide;
        Vita_SetWide((int)sPlay.wide);
    }
}
static void replay_end(void) {
    lg("net: replay over: %u of %u reads, %u differences from the recording\n", sF, sPlay.reads, sPlayDesync);
    sReplay = 0;
    sActive = 0;
    sInFight = 0;
    sReturnLobby = 1;
}
/* the replay's reads: both pads from the file; this handheld's START pauses (continue / leave), L and R show the
   other player's view */
static int replay_pad(int socket, unsigned char *data, int fight) {
    extern int Net_ReplayPause(int over);
    extern void BattleResult_Set(int flags, int reason);
    unsigned held, pressed;
    if (socket != 0) {
        if (socket == 1) {
            memcpy(data, sCur[1], 6);
            memset(data + 6, 0, 12);
            return 1;
        }
        return 0;
    }
    held = ~(data[0] | data[1] << 8) & 0xFFFF;
    pressed = held & ~sPlayHeld;
    sPlayHeld = held;
    if (pressed & 0x0C00) { /* (L1 / R1: the other view) */
        sReplayView ^= 1;
    }
    if (!sReplayEnded && ((pressed & 0x0008) || (fight && sInFight && sF >= sPlay.reads + 90))) {
        int over = sF >= sPlay.reads;
        if (Net_ReplayPause(over) || over) { /* (left: the battle ends as from its pause menu) */
            sReplayEnded = 1;
            BattleResult_Set(0x08, 0x08);
        }
        sPlayHeld = ~0u;
    }
    if (!fight || sReplayEnded) {
        neutral(data);
        neutral(sCur[1]);
        if (!fight && sInFight) {
            sInFight = 0;
        }
        memset(data + 6, 0, 12);
        return 1;
    }
    if (!sInFight) {
        sInFight = 1;
        sF = 0;
        fight_seed(sPlay.seed);
    }
    if (sF < sPlay.reads) {
        if (sF % HEVERY == 0 && sF / HEVERY < sPlay.hashes) {
            uint32_t h = Port_SyncHash();
            if (h != sPlayHash[sF / HEVERY] && sPlayDesync++ < 5) {
                lg("net: replay differs from its recording at read %u\n", sF);
            }
        }
        memcpy(sCur[0], sPlayIn + sF * 12, 6);
        memcpy(sCur[1], sPlayIn + sF * 12 + 6, 6);
    } else {
        neutral(sCur[0]);
        neutral(sCur[1]);
    }
    sF++;
    memcpy(data, sCur[0], 6);
    memset(data + 6, 0, 12);
    return 1;
}

/* ---- the result menu's choices (r36s_lobby.c Net_ResultMenu): 1 fight again, 2 new fighters, 3 no rematch ---- */
int Net_IsReplay(void) { return sReplay; }
int Net_MySide(void) { return sHost ? 0 : 1; }
void Net_SendChoice(int c) {
    Msg m;
    int i;
    msg_init(&m, T_CHOICE);
    m.a = (uint8_t)sBattleNo;
    m.b = (uint8_t)c;
    m.t = (uint32_t)sSeg;
    for (i = 0; i < 2; i++) {
        send_to(&m, sizeof(m), &sPeer);
    }
}
/* the other's: 0 not yet, 1 / 2 a rematch, 3 none (left, or gone: 30 s without a word; both menus send a beat every
   second, as they need not say anything else for a while) */
int Net_PeerChoice(void) {
    static uint64_t lastBeat;
    uint64_t t;
    receive();
    t = now_us();
    if (t - lastBeat > 1000000u) {
        send_msg(T_BEAT, &sPeer);
        lastBeat = t;
    }
    rank_tick(t); /* (the fight's end told to the board meanwhile) */
    if (sLost || !sSession || (t > sPeerSeen && t - sPeerSeen > 30000000u)) {
        return 3;
    }
    return sPeerChoiceSeg == sSeg ? sPeerChoice : 0;
}
/* the result menu opens: the fight is over (counted, its replay written) */
void Net_FightOver(void) {
    sPeerSeen = now_us(); /* (the 30 s of the result menu from its start) */
    if (sInFight && !sDead) {
        extern int Port_BattleWinnerBits(void);
        sInFight = 0;
        lg("net: fight %d over after %u reads\n", sSeg, sF);
        stats(1);
        stat_fight(Port_BattleWinnerBits());
        rec_finish();
    }
    sInFight = 0;
}
/* the result menu closed: the battle's remaining moments (its fade out, the rematch's start) each on its own, the
   input not read there; the next fight in lockstep again */
void Net_ResultDone(void) {
    sSolo = 1;
    sPeerSeen = now_us();
}

/* ---- START during an online battle (from the character select to the fight's end): this player's own menu over the
   game, which goes on meanwhile (FORFEIT: a loss for this player, a win for the other; CONTINUE); and in the fight the
   players' names and pings under the life bars. Drawn by r36s_lobby.c Net_OverlayPaint onto the game's picture. ---- */
static int sQuitSel = 1;
static unsigned sQuitHeld = ~0u, sQuitMask;
static int sOvKey[5];
static uint64_t sOvAt;
extern void Net_OverlayPaint(int menu, int sel, int hud);
/* side 0: the host's player (1P), 1: the guest's */
int Net_HudPing(int side) { return side == (sHost ? 0 : 1) ? sRttMs : sPeerRttMs; }
const char *Net_HudName(int side) { return side == (sHost ? 0 : 1) ? sMyName : sPeerName; }
int Net_EndReason(void) { return sEndReason; }

static void forfeit(void) {
    Msg m;
    int i;
    msg_init(&m, T_FORFEIT);
    m.a = (uint8_t)sBattleNo;
    m.b = (uint8_t)(sActive && sInFight); /* (during the fight: a loss and a win; before it, nothing counted) */
    for (i = 0; i < 3; i++) {
        send_to(&m, sizeof(m), &sPeer);
    }
    lg("net: this player forfeits%s\n", m.b ? " the fight" : " before the fight (nothing counted)");
    if (m.b) {
        stat_forfeit(0, 'F');
    }
    sEndReason = m.b ? 1 : 3;
    sLost = 1;
}
/* this read's buttons through the menu: START opens and closes it, up / down choose, A takes the choice, B closes it;
   while it is open the player's buttons do nothing in the game, START never does; returns 1 while it is open */
static int quit_menu(uint8_t *data) {
    unsigned held = ~(data[0] | data[1] << 8) & 0xFFFF, pressed = held & ~sQuitHeld;
    sQuitHeld = held;
    if (!sQuitOpen) {
        if (pressed & 0x0008) {
            sQuitOpen = 1;
            sQuitSel = 1;
            neutral(data);
            return 1;
        }
        sQuitMask &= held; /* (the buttons that closed it: nothing in the game until let go) */
        data[0] |= (uint8_t)((sQuitMask | 0x0008) & 0xFF);
        data[1] |= (uint8_t)(sQuitMask >> 8);
        return 0;
    }
    if (pressed & 0x0050) { /* (up, down) */
        sQuitSel ^= 1;
    }
    if (pressed & 0x2008) { /* (B, START) */
        sQuitOpen = 0;
    } else if (pressed & 0x4000) { /* (A) */
        sQuitOpen = 0;
        if (sQuitSel == 0) {
            forfeit();
        }
    }
    if (!sQuitOpen) {
        sQuitMask = held;
    }
    neutral(data);
    return 1;
}
/* what is over the game's picture: drawn again when it changes (the pings at most twice a second) */
static void overlay_tick(void) {
    int hud = sSession && sActive && sInFight && !sDead && !sSolo && !sLost;
    int menu, key[5];
    uint64_t t = now_us();
    if (!(sSession && !sLost && (sCharSel || hud))) {
        sQuitOpen = 0;
    }
    menu = sQuitOpen;
    if (!menu && !hud) {
        if (sOvShown) {
            R36_Overlay(NULL, 0, NULL);
            sOvShown = 0;
        }
        return;
    }
    key[0] = menu;
    key[1] = sQuitSel;
    key[2] = hud;
    key[3] = hud ? sRttMs / 4 : 0;
    key[4] = hud ? sPeerRttMs / 4 : 0;
    if (sOvShown && memcmp(key, sOvKey, 3 * sizeof(int)) == 0 && ((key[3] == sOvKey[3] && key[4] == sOvKey[4]) || t - sOvAt < 500000u)) {
        return;
    }
    memcpy(sOvKey, key, sizeof(key));
    sOvAt = t;
    if (!sOvShown) {
        extern void R36_OverlayGeom(char *out, int n);
        char g[200];
        R36_OverlayGeom(g, sizeof(g));
        lg("net: over the game's picture: %s\n", g);
    }
    sOvShown = 1;
    Net_OverlayPaint(menu, sQuitSel, hud);
}

/* Port_PadHook: data is this read's packet (pad 0: the handheld's own controls; pad 1: nothing pressed). fight: the
   fight is under way. Returns 1 when the packet was replaced. */
int Net_Pad(int socket, unsigned char *data, int fight) {
    if (sReplay) {
        return replay_pad(socket, data, fight);
    }
    if (socket == 0 && (sSession || sOvShown)) {
        overlay_tick();
    }
    if (!sActive) {
        if (sSession && socket == 0) { /* (the menus between fights: the beats, a LEAVE) */
            Net_Poll();
        }
        if (sSession && sCharSel) { /* (the character select: the host's buttons pad 0, the guest's pad 1, on both) */
            if (socket == 0) {
                Msg m;
                int i;
                if (!sLost) {
                    quit_menu(data);
                } else {
                    neutral(data);
                }
                memcpy(sMenuLocal, data, 6);
                memmove(sMenuHist[0], sMenuHist[1], 7 * 6);
                memcpy(sMenuHist[7], data, 6);
                sMenuSeq++;
                msg_init(&m, T_MENUPAD);
                m.t = sMenuSeq;
                m.a = (uint8_t)sLocalDone;
                m.b = (uint8_t)sBattleNo;
                memcpy(m.data, sMenuHist, sizeof(sMenuHist));
                send_to(&m, sizeof(m), &sPeer);
                send_to(&m, sizeof(m), &sPeer);
                if (sRemQn > 3) { /* (behind: caught up by leaving out a frame that repeats the next, no press lost) */
                    int k;
                    for (k = 0; k + 1 < sRemQn; k++) {
                        if (memcmp(sRemQ[k], sRemQ[k + 1], 6) == 0) {
                            memmove(sRemQ[k], sRemQ[k + 1], (size_t)(sRemQn - k - 1) * 6);
                            sRemQn--;
                            break;
                        }
                    }
                }
                if (sRemQn > 0) {
                    memcpy(sRemHeld, sRemQ[0], 6);
                    memmove(sRemQ[0], sRemQ[1], (size_t)(sRemQn - 1) * 6);
                    sRemQn--;
                }
                if (!sHost) {
                    memcpy(data, sRemHeld, 6);
                }
                (void)i;
            } else if (socket == 1) {
                memcpy(data, sHost ? sRemHeld : sMenuLocal, 6);
            }
            memset(data + 6, 0, 12);
            return 1;
        }
        return 0;
    }
    if (socket != 0) { /* (read after pad 0 in the same frame: this read's) */
        if (socket == 1) {
            memcpy(data, sCur[1], 6);
            memset(data + 6, 0, 12);
            return 1;
        }
        return 0;
    }
    if (sSolo && !fight) { /* (the fight over: the next one, after a rematch, in lockstep) */
        sSolo = 0;
    }
    if (sDead || sSolo) {
        if (!sHost) { /* the other has gone (or the battle is over): this handheld's player alone, as its own side */
            memcpy(sCur[1], data, 6);
            to_normal(sCur[1]);
            neutral(data);
        } else {
            to_normal(data);
            neutral(sCur[1]);
        }
        memset(data + 6, 0, 12);
        return 1;
    }
    if (!fight) {
        if (sInFight) {
            extern int Port_BattleWinnerBits(void);
            sInFight = 0;
            lg("net: fight %d over after %u reads\n", sSeg, sF);
            stats(1);
            stat_fight(Port_BattleWinnerBits());
            rec_finish();
        }
        neutral(data);
        memset(data + 6, 0, 12);
        neutral(sCur[0]);
        neutral(sCur[1]);
        receive();
        return 1;
    }
    if (!sInFight) { /* a fight starts: the reads counted from here on both handhelds */
        uint32_t k;
        sInFight = 1;
        sSeg++;
        sF = 0;
        sRemoteHave = 0;
        sLocalHave = (uint32_t)sDelay;
        for (k = 0; k < (uint32_t)sDelay; k++) {
            neutral(sLocal[k]);
        }
        memset(sMyH, 0, sizeof(sMyH));
        memset(sRemH, 0, sizeof(sRemH));
        memset(sChecked, 0, sizeof(sChecked));
        sStatT0 = 0;
        lg("net: fight %d starts\n", sSeg);
        {
            extern int Port_BattleWinnerBits(void);
            sFightCounted = 0;
            sWinStart = Port_BattleWinnerBits();
            sRankBeat = 0; /* (the board told at once) */
        }
        fight_seed(seg_seed(Net_Seed(), sSeg));
        rec_start(seg_seed(Net_Seed(), sSeg));
    }
    rank_tick(now_us());
    quit_menu(data);
    if (sEndReason == 1 && !sDead) { /* (this player forfeited: the battle ends as from its pause menu) */
        extern void Net_EndScreen(int own);
        extern void BattleResult_Set(int flags, int reason);
        sDead = 1;
        Net_EndScreen(0);
        BattleResult_Set(0x08, 0x08);
        return Net_Pad(socket, data, fight);
    }
    /* this read's own input, for the read `delay` ahead */
    memcpy(sLocal[sLocalHave % RING], data, 6);
    to_normal(sLocal[sLocalHave % RING]);
    sLocal[sLocalHave % RING][0] |= 0x08; /* (no pausing an online fight: START left out, it opens this player's menu) */
    sLocalHave++;
    if (sF % HEVERY == 0) {
        uint32_t slot = (sF / HEVERY) % HRING;
        sMyH[slot][0] = sF + 1;
        sMyH[slot][1] = Port_SyncHash();
        check_hash(slot);
    }
    send_inputs();
    receive();
    if (sRemoteHave <= sF) { /* the other's input of this read: waited for, the packet sent again now and then */
        extern void Net_StallScreen(int seconds, int total);
        uint64_t t0 = now_us(), last = t0, shown = 0;
        sStatWaits++;
        while (sRemoteHave <= sF) {
            struct pollfd p = {sSock, POLLIN, 0};
            uint64_t t;
            poll(&p, 1, 4);
            receive();
            t = now_us();
            if (t - last > 15000u) {
                send_inputs();
                last = t;
            }
            /* (at the fight's start the other may still be loading it: some handhelds take 20 seconds more; a
               Wi-Fi that drops out for a while gets 20 seconds, a message on the screen after 2) */
            if (t - t0 > (sF == 0 ? 120000000u : 15000000u) || sLost) {
                if (sLost) {
                    lg("net: the other left at read %u\n", sF);
                } else {
                    lg("net: nothing from the other for %d s at read %u: online play stopped\n", sF == 0 ? 120 : 15, sF);
                }
                sDead = 1;
                break;
            }
            if (sF > 0 && t - t0 > 2000000u && t - shown > 500000u) {
                Net_StallScreen((int)((t - t0) / 1000000u), 15);
                shown = t;
            }
        }
        t0 = now_us() - t0;
        sStatWaitUs += t0;
        if (t0 > sStatMaxWaitUs) {
            sStatMaxWaitUs = t0;
        }
        if (sDead) {
            /* said on the screen (the other gone, or this handheld's own Wi-Fi), then the battle ends as from its
               pause menu's "main menu", and Dragon Net Battle opens again */
            extern void Net_EndScreen(int own);
            extern void BattleResult_Set(int flags, int reason);
            int own = !own_net_ok();
            lg("net: %s\n", own ? "this handheld's Wi-Fi is down" : "the other handheld is gone");
            if (sEndReason == 0) { /* (gone, not by its menu: a loss for this player when its own Wi-Fi is down, else a win by forfeit) */
                stat_forfeit(!own, own ? 'X' : 'D');
            }
            Net_EndScreen(own);
            BattleResult_Set(0x08, 0x08);
            return Net_Pad(socket, data, fight);
        }
    }
    {
        const uint8_t *mine = sLocal[sF % RING], *theirs = sRemote[sF % RING];
        memcpy(sCur[0], sHost ? mine : theirs, 6);
        memcpy(sCur[1], sHost ? theirs : mine, 6);
    }
    if (!sFightCounted && sF > 30) { /* (a life bar at 0, or the time up: the fight decided now, counted now, whatever happens after) */
        extern int Port_BattleWinnerBits(void);
        int bits = Port_BattleWinnerBits();
        if (bits != sWinStart && (bits & 3) && !(bits & 8)) {
            lg("net: fight %d decided at read %u\n", sSeg, sF);
            stat_fight(bits);
        }
    }
    rec_read(sCur[0], sCur[1], sF % HEVERY == 0 ? sMyH[(sF / HEVERY) % HRING][1] : 0);
    memcpy(data, sCur[0], 6);
    memset(data + 6, 0, 12);
    sF++;
    sStatReads++;
    stats(0);
    return 1;
}

/* ---- the Dragon Net Battle menu's ping: the round trip to Cloudflare's STUN server (the room board's network), once a
   second from the fight's socket; -1 none (no internet). Its name found once in a thread of its own (no wait in the
   menu) ---- */
static volatile int sPingResolved; /* 0 not yet, 1 under way, 2 found, 3 not found */
static struct sockaddr_in sPingTo;
static uint64_t sPingResolveAt;
static void *ping_resolve(void *arg) {
    struct addrinfo hints, *res = NULL;
    (void)arg;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    if (getaddrinfo("stun.cloudflare.com", "3478", &hints, &res) == 0 && res != NULL) {
        sPingTo = *(struct sockaddr_in *)res->ai_addr;
        freeaddrinfo(res);
        sPingResolved = 2;
    } else {
        sPingResolved = 3;
    }
    return NULL;
}
int Net_ServerPing(void) {
    uint64_t t = now_us();
    if (!Net_Open()) {
        return -1;
    }
    receive();
    if (sPingResolved == 0 || (sPingResolved == 3 && t - sPingResolveAt > 10000000u)) {
        pthread_t th;
        sPingResolved = 1;
        sPingResolveAt = t;
        if (pthread_create(&th, NULL, ping_resolve, NULL) == 0) {
            pthread_detach(th);
        } else {
            sPingResolved = 3;
        }
    }
    if (sPingResolved == 3) {
        sPingMs = -1;
    }
    if (sPingResolved == 2 && t >= sPingNext) {
        uint8_t q[20];
        int i;
        if (sPingSent != 0 && ++sPingMiss >= 3) { /* (three unanswered: no internet) */
            sPingMs = -1;
        }
        q[0] = 0x00; q[1] = 0x01; q[2] = 0; q[3] = 0;
        q[4] = 0x21; q[5] = 0x12; q[6] = 0xA4; q[7] = 0x42;
        for (i = 0; i < 12; i++) {
            sPingTid[i] = (uint8_t)rand();
            q[8 + i] = sPingTid[i];
        }
        send_to(q, sizeof(q), &sPingTo);
        sPingSent = t;
        sPingNext = t + 1000000u;
    }
    return sPingMs;
}
