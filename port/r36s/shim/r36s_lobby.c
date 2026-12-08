/*
 * Dragon Net Battle's screens (the main menu's item 4, src/menu/menu_a.c), drawn by r36s_ui.c into a 640 x 480 picture
 * put on the screen as the text screen is, while the game waits in its main menu.
 *   the name      the first time (online_name.txt keeps it): letters, digits, up to 12
 *   the menu      two columns: Ranking online, Statistics, Change name | the network (Local Wi-Fi / Internet) above
 *                 Create public room, Create private room, Quick search (the room with the lowest ping), Search by code
 *   Statistics    this player's: online (internet) and on the same Wi-Fi apart; battles, wins, losses, the fighter
 *                 used most (r36s_net.c Net_Stat*)
 * Net_Lobby returns 1 when a rival was found (the session is open: r36s_net.c), 0 when the player went back.
 * Net_WaitPicks: the screen while the two picks are exchanged after the character select.
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include "psp2_shim.h"
#include "r36s_ui.h"

extern void R36_TextPresent(const uint32_t *px, int w, int h);
extern int Net_Open(void);
extern void Net_Addresses(char *out, int n);
extern void Net_SetName(const char *name);
extern void Net_Poll(void);
extern void Net_Host(int pub, char *codeOut);
extern void Net_StopHosting(void);
extern void Net_Search(const char *code);
extern void Net_StopSearch(void);
extern int Net_Rooms(void);
extern const char *Net_RoomName(int i);
extern const char *Net_RoomCode(int i);
extern int Net_RoomPing(int i);
extern int Net_RoomDone(int i);
extern void Net_Join(int i);
extern int Net_JoinResult(void);
extern int Net_Menu(void);
extern void Net_Leave(void);
extern const char *Net_PeerName(void);
extern int Net_PeerPing(void);
extern int Net_IsHost(void);
extern int Net_PickPoll(void);
extern int Net_Stat(int online, int what);          /* r36s_net.c: 0 battles, 1 wins, 2 losses */
extern const char *Net_StatFavorite(int online, int *times);
extern int Net_ReplayList(void);
extern void Net_ReplayInfo(int i, char *when, int wn, char *who, int whn, char *players, int pn);
extern void Net_ReplayChoose(int i);
extern int Net_ReplaySave(void);
extern int Net_IsReplay(void);
extern int Net_MySide(void);
extern void Net_SendChoice(int c);
extern int Net_PeerChoice(void);
extern void Net_FightOver(void);
extern void Net_ResultDone(void);
extern int Port_BattleWinnerBits(void);
extern int Net_InetReady(void);
extern void Net_SetOnline(int on);
extern const char *Net_InetError(void);
extern const char *Net_HostCode(void);
extern int Net_InetSearched(void);

static void wait_release(void);
static uint64_t ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}

static void show(void) { R36_TextPresent(gUiPx, UI_W, UI_H); }
static void frame_wait(void) { usleep(33000); }

/* ---- the buttons: newly pressed, with repeat for the d-pad and the stick ---- */
static unsigned sHeld, sRepT;
static unsigned buttons(void) {
    SceCtrlData p;
    unsigned b, pressed, now = (unsigned)ms();
    const unsigned dirs = SCE_CTRL_UP | SCE_CTRL_DOWN | SCE_CTRL_LEFT | SCE_CTRL_RIGHT;
    memset(&p, 0, sizeof(p));
    sceCtrlPeekBufferPositive(0, &p, 1);
    b = p.buttons;
    if (p.ly < 0x30) { b |= SCE_CTRL_UP; }
    if (p.ly > 0xD0) { b |= SCE_CTRL_DOWN; }
    if (p.lx < 0x30) { b |= SCE_CTRL_LEFT; }
    if (p.lx > 0xD0) { b |= SCE_CTRL_RIGHT; }
    pressed = b & ~sHeld;
    if (pressed & dirs) {
        sRepT = now + 320;
    } else if ((b & dirs) && (int)(now - sRepT) >= 0) {
        pressed |= b & dirs;
        sRepT = now + 80;
    }
    sHeld = b;
    return pressed;
}
#define OK SCE_CTRL_CROSS     /* (the R36S's A) */
#define BACK SCE_CTRL_CIRCLE  /* (B) */

static const char *dots(void) {
    static const char *k[4] = {"", ".", "..", "..."};
    return k[(ms() / 400) % 4];
}

/* ---- a message until A or B: 1 for A ---- */
static int message2(const char *title, const char *l1, const char *l2, char k1, const char *w1, char k2, const char *w2) {
    for (;;) {
        unsigned b = buttons();
        if (b & OK) { return 1; }
        if ((b & BACK) && k2) { return 0; }
        if ((b & BACK) && !k2) { return 1; }
        Ui_Screen(title);
        Ui_Panel(60, 150, UI_W - 120, 150);
        Ui_Text(UI_FONT_BOLD, 28, UI_W / 2, 178, l1, UI_CENTER, UI_WHITE, UI_RGB(220, 230, 245), UI_RGB(0, 10, 30), 2, 1);
        if (l2 != NULL) {
            Ui_Text(UI_FONT_BOLD, 22, UI_W / 2, 228, l2, UI_CENTER, UI_GREY, UI_GREY, 0, 0, 1);
        }
        Ui_Buttons(k1, w1, k2, w2, 0, NULL);
        Net_Poll();
        show();
        frame_wait();
    }
}
static int message(const char *title, const char *l1, const char *l2, const char *foot) {
    return message2(title, l1, l2, 'A', foot != NULL ? foot : "OK", 0, NULL);
}

/* ---- a keyboard: the text edited in place; 1 confirmed, 0 cancelled ---- */
static int keyboard(const char *title, const char *set, int cols, char *buf, int maxLen, int exact) {
    int n = (int)strlen(set), rows = (n + cols - 1) / cols, cur = 0;
    const int kw = 42, kh = 38;
    for (;;) {
        unsigned b = buttons();
        int len = (int)strlen(buf), i, total = rows * cols + 2; /* the keys, then DELETE and OK */
        if (b & SCE_CTRL_RIGHT) { cur = (cur + 1) % total; }
        if (b & SCE_CTRL_LEFT) { cur = (cur + total - 1) % total; }
        if (b & SCE_CTRL_DOWN) {
            cur = cur < rows * cols ? (cur + cols < rows * cols ? cur + cols : rows * cols + (cur % cols < cols / 2 ? 0 : 1)) : cur % 2 * (cols / 2);
        }
        if (b & SCE_CTRL_UP) {
            cur = cur < cols ? rows * cols + (cur < cols / 2 ? 0 : 1) : cur < rows * cols ? cur - cols : (rows - 1) * cols + (cur - rows * cols) * (cols / 2);
        }
        if (b & SCE_CTRL_TRIANGLE) { if (len > 0) { buf[len - 1] = 0; } }
        if (b & SCE_CTRL_START) { cur = rows * cols + 1; b |= OK; }
        if (b & BACK) {
            if (len > 0) { buf[len - 1] = 0; } else { return 0; }
        }
        if (b & OK) {
            if (cur < n) {
                if (len < maxLen) { buf[len] = set[cur]; buf[len + 1] = 0; }
                if ((int)strlen(buf) == maxLen) { cur = rows * cols + 1; }
            } else if (cur == rows * cols) {
                if (len > 0) { buf[len - 1] = 0; }
            } else if (cur == rows * cols + 1) {
                if ((exact && len == maxLen) || (!exact && len > 0)) {
                    return 1;
                }
            }
        }
        Ui_Screen(title);
        Ui_Panel(110, 106, UI_W - 220, 52);
        {
            char shown[40];
            snprintf(shown, sizeof(shown), "%s%s", buf, (ms() / 400) % 2 && (int)strlen(buf) < maxLen ? "_" : " ");
            Ui_Text(UI_FONT_TITLE, 40, UI_W / 2, 110, shown, UI_CENTER, UI_RGB(255, 236, 140), UI_RGB(230, 160, 30), UI_RGB(60, 25, 0), 2, 1);
        }
        for (i = 0; i < rows * cols; i++) {
            int cx = (UI_W - cols * kw) / 2 + (i % cols) * kw, cy = 170 + (i / cols) * kh;
            char k[2] = {i < n ? set[i] : ' ', 0};
            if (i == cur) {
                Ui_Plate(cx + 2, cy + 2, kw - 4, kh - 4, 4, UI_RGB(255, 184, 48), UI_RGB(222, 128, 12), UI_RGB(255, 226, 140), 2, 256);
                Ui_Text(UI_FONT_BOLD, 22, cx + kw / 2 + 2, cy + 4, k, UI_CENTER, UI_RGB(30, 18, 0), UI_RGB(30, 18, 0), 0, 0, 0);
            } else {
                Ui_Plate(cx + 2, cy + 2, kw - 4, kh - 4, 4, UI_RGB(22, 62, 104), UI_RGB(12, 36, 70), UI_RGB(40, 150, 200), 1, 230);
                Ui_Text(UI_FONT_BOLD, 22, cx + kw / 2 + 2, cy + 4, k, UI_CENTER, UI_WHITE, UI_WHITE, 0, 0, 0);
            }
        }
        {
            int y = 170 + rows * kh + 6;
            Ui_Item(UI_W / 2 - 200, y, 180, 36, "Delete", cur == rows * cols, 20);
            Ui_Item(UI_W / 2 + 20, y, 180, 36, "OK", cur == rows * cols + 1, 20);
        }
        Ui_Buttons('A', "type", 'B', "delete / back", 'S', "done");
        show();
        frame_wait();
    }
}

static char sName[16];
static int sLocalRoom; /* (the room is on the same Wi-Fi: its screen says "Room") */

static void load_name(void) {
    FILE *fp = fopen("online_name.txt", "r");
    sName[0] = 0;
    if (fp != NULL) {
        if (fgets(sName, sizeof(sName), fp) == NULL) {
            sName[0] = 0;
        }
        fclose(fp);
        sName[strcspn(sName, "\r\n")] = 0;
        sName[12] = 0;
    }
}
/* the name on the room board: each name one player's (r36s_net.c Net_Register); the last name the board took is kept
   in online_reg.txt, so that it is asked again only after a change */
extern int Net_Register(const char *name);
extern int Net_InetReady(void);
static void reg_save(const char *name) {
    FILE *fp = fopen("online_reg.txt", "w");
    if (fp != NULL) {
        fprintf(fp, "%s\n", name);
        fclose(fp);
    }
}
static int reg_is(const char *name) {
    char l[32] = "";
    FILE *fp = fopen("online_reg.txt", "r");
    if (fp != NULL) {
        if (fgets(l, sizeof(l), fp) == NULL) {
            l[0] = 0;
        }
        fclose(fp);
    }
    l[strcspn(l, "\r\n")] = 0;
    return l[0] && strcmp(l, name) == 0;
}
/* 1 the board took it (or did not answer: tried again next time), 0 another player's */
static int reg_try(const char *name) {
    int r;
    if (!Net_InetReady()) {
        return 1;
    }
    Ui_Screen("Online name");
    Ui_Panel(60, 170, UI_W - 120, 110);
    Ui_Text(UI_FONT_ITALIC, 28, UI_W / 2, 206, "Checking the name...", UI_CENTER, UI_WHITE, UI_WHITE, UI_RGB(0, 12, 34), 2, 1);
    show();
    r = Net_Register(name);
    if (r == 1) {
        reg_save(name);
    }
    return r != 0;
}
static int ask_name(void) {
    char b[16];
    snprintf(b, sizeof(b), "%s", sName);
    for (;;) {
        if (!keyboard("Your name", "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.", 10, b, 12, 0)) {
            return 0;
        }
        if (reg_try(b)) {
            break;
        }
        message("Your name", "That name is taken by another player.", "Choose another one.", NULL);
    }
    snprintf(sName, sizeof(sName), "%s", b);
    {
        FILE *fp = fopen("online_name.txt", "w");
        if (fp != NULL) {
            fprintf(fp, "%s\n", sName);
            fclose(fp);
        }
    }
    return 1;
}

static uint32_t ping_colour(int p) { return p < 60 ? UI_GREEN : p < 150 ? UI_YELLOW : UI_RED; }

/* the rival found: shown a moment */
static void matched(void) {
    uint64_t t0 = ms();
    while (ms() - t0 < 2200) {
        char l[64];
        Ui_Screen("Rival found!");
        Ui_Panel(60, 120, UI_W - 120, 290);
        Ui_Text(UI_FONT_TITLE, 52, UI_W / 2, 140, Net_PeerName(), UI_CENTER, UI_RGB(255, 236, 140), UI_RGB(230, 160, 30), UI_RGB(60, 25, 0), 3, 1);
        if (Net_PeerPing() >= 0) {
            snprintf(l, sizeof(l), "Ping %d ms", Net_PeerPing());
            Ui_Text(UI_FONT_BOLD, 24, UI_W / 2, 214, l, UI_CENTER, ping_colour(Net_PeerPing()), ping_colour(Net_PeerPing()), 0, 0, 1);
        }
        snprintf(l, sizeof(l), "You are player %d", Net_IsHost() ? 1 : 2);
        Ui_Text(UI_FONT_ITALIC, 28, UI_W / 2, 262, l, UI_CENTER, UI_WHITE, UI_WHITE, UI_RGB(0, 12, 34), 2, 1);
        Ui_Text(UI_FONT_BOLD, 22, UI_W / 2, 318, Net_IsHost() ? "You choose the stage" : "Your rival chooses the stage", UI_CENTER, UI_GREY, UI_GREY, 0, 0, 1);
        Ui_Text(UI_FONT_BOLD, 22, UI_W / 2, 350, "Choose your fighter next", UI_CENTER, UI_CYAN, UI_CYAN, 0, 0, 1);
        Net_Poll();
        show();
        frame_wait();
    }
}

/* waiting in one's own room: 1 a rival came, 0 cancelled */
static int host_room(int pub) {
    char code[8];
    Net_Host(pub, code);
    for (;;) {
        unsigned b = buttons();
        char l[64];
        Net_Poll();
        if (!sLocalRoom) { /* (online: the code once the board has given it) */
            snprintf(code, sizeof(code), "%s", Net_HostCode()[0] ? Net_HostCode() : dots());
        }
        if (Net_Menu() == 1) {
            matched();
            return 1;
        }
        if (b & BACK) {
            Net_StopHosting();
            return 0;
        }
        Ui_Screen(sLocalRoom ? "Room" : pub ? "Public room" : "Private room");
        Ui_Panel(60, 116, UI_W - 120, 300);
        Ui_Text(UI_FONT_BOLD, 22, UI_W / 2, 130, "Room code", UI_CENTER, UI_GREY, UI_GREY, 0, 0, 1);
        Ui_Text(UI_FONT_TITLE, 84, UI_W / 2, 156, code, UI_CENTER, UI_RGB(255, 236, 140), UI_RGB(230, 160, 30), UI_RGB(60, 25, 0), 4, 1);
        snprintf(l, sizeof(l), "Waiting for a rival%s", dots());
        Ui_Text(UI_FONT_ITALIC, 28, UI_W / 2 - Ui_TextW(UI_FONT_ITALIC, 28, "Waiting for a rival...") / 2, 268, l, UI_LEFT, UI_WHITE, UI_WHITE,
                UI_RGB(0, 12, 34), 2, 1);
        if (!sLocalRoom && Net_InetError()[0]) {
            Ui_Text(UI_FONT_BOLD, 22, UI_W / 2, 320, Net_InetError(), UI_CENTER, UI_RED, UI_RED, 0, 0, 1);
        } else {
            Ui_Text(UI_FONT_BOLD, 22, UI_W / 2, 320, sLocalRoom ? "Anyone on this network can join" : pub ? "Anyone online can join" : "Give this code to your rival",
                    UI_CENTER, UI_GREY, UI_GREY, 0, 0, 1);
        }
        Ui_Text(UI_FONT_BOLD, 20, UI_W / 2, 352, sLocalRoom ? "(Quick search)" : pub ? "(Quick search or Search by code)" : "(Search by code)", UI_CENTER, UI_CYAN, UI_CYAN, 0, 0, 1);
        Ui_Buttons('B', "cancel", 0, NULL, 0, NULL);
        show();
        frame_wait();
    }
}

/* the rooms found so far, with their pings */
static void draw_rooms(int y) {
    int i, n = Net_Rooms();
    for (i = 0; i < n && i < 5; i++) {
        int p = Net_RoomPing(i);
        char l[16];
        Ui_Plate(90, y + i * 44, UI_W - 180, 38, 8, UI_RGB(22, 62, 104), UI_RGB(12, 36, 70), UI_RGB(40, 150, 200), 1, 230);
        Ui_Text(UI_FONT_ITALIC, 22, 110, y + i * 44 + 5, Net_RoomName(i), UI_LEFT, UI_WHITE, UI_WHITE, UI_RGB(0, 12, 34), 2, 0);
        Ui_Text(UI_FONT_BOLD, 20, 380, y + i * 44 + 7, Net_RoomCode(i), UI_LEFT, UI_GREY, UI_GREY, 0, 0, 0);
        if (p >= 0) {
            snprintf(l, sizeof(l), "%d ms", p);
            Ui_Text(UI_FONT_BOLD, 20, UI_W - 110, y + i * 44 + 7, l, UI_RIGHT, ping_colour(p), ping_colour(p), 0, 0, 0);
        } else {
            Ui_Text(UI_FONT_BOLD, 20, UI_W - 110, y + i * 44 + 7, dots(), UI_RIGHT, UI_GREY, UI_GREY, 0, 0, 0);
        }
    }
}

/* joins room i, the screen kept up: 1 joined, 0 failed */
static int join(int i) {
    Net_Join(i);
    for (;;) {
        int r;
        char l[64];
        Net_Poll();
        r = Net_JoinResult();
        if (r == 1) {
            Net_StopSearch();
            matched();
            return 1;
        }
        if (r < 0) {
            return 0;
        }
        if (buttons() & BACK) {
            Net_StopSearch();
            return 0;
        }
        Ui_Screen("Joining");
        Ui_Panel(60, 150, UI_W - 120, 140);
        snprintf(l, sizeof(l), "Joining %s's room%s", Net_RoomName(i), dots());
        Ui_Text(UI_FONT_ITALIC, 28, UI_W / 2, 200, l, UI_CENTER, UI_WHITE, UI_WHITE, UI_RGB(0, 12, 34), 2, 1);
        Ui_Buttons('B', "cancel", 0, NULL, 0, NULL);
        show();
        frame_wait();
    }
}

/* the quick search: every public room pinged, the lowest ping joined. 1 joined, 0 back, 2 make a room instead
   (match: online's quick match, no question asked: 2 when none) */
static int quick(int match) {
    uint64_t t0 = ms(), asked = 0;
    int tried[16] = {0};
    Net_Search(NULL);
    for (;;) {
        int i, n, best = -1, alldone = 1;
        char l[64];
        Net_Poll();
        if (buttons() & BACK) {
            Net_StopSearch();
            return 0;
        }
        if (!Net_InetSearched()) { /* (online: the board not answered yet) */
            t0 = ms();
        } else if (asked == 0) {
            asked = 1;
        }
        n = Net_Rooms();
        for (i = 0; i < n; i++) {
            if (!Net_RoomDone(i)) {
                alldone = 0;
            }
            if (!tried[i] && Net_RoomPing(i) >= 0 && (best < 0 || Net_RoomPing(i) < Net_RoomPing(best))) {
                best = i;
            }
        }
        /* (two seconds of listening, the pings over; at most four seconds) */
        if (ms() - t0 > (sLocalRoom ? 4000u : 7000u) || (ms() - t0 > 2000 && n > 0 && alldone) || (match && asked && n == 0 && ms() - t0 > 1500)) {
            if (best >= 0) {
                tried[best] = 1;
                if (join(best)) {
                    return 1;
                }
                continue; /* (full: the next best) */
            }
            Net_StopSearch();
            if (!sLocalRoom && Net_InetError()[0]) {
                message(match ? "Quick match" : "Quick search", Net_InetError(), "Is this handheld on the internet?", NULL);
                return 0;
            }
            if (match) {
                return 2;
            }
            return message2("Quick search", n > 0 ? "No room answered." : "No open rooms were found.", "Make a public room and wait?", 'A', "make a room",
                            'B', "back") ? 2 : 0;
        }
        Ui_Screen(match ? "Quick match" : "Quick search");
        Ui_Panel(60, 112, UI_W - 120, 306);
        snprintf(l, sizeof(l), match ? "Looking for a rival%s" : "Looking for the lowest ping%s", dots());
        Ui_Text(UI_FONT_ITALIC, 24, UI_W / 2, 122, l, UI_CENTER, UI_WHITE, UI_WHITE, UI_RGB(0, 12, 34), 2, 1);
        draw_rooms(168);
        Ui_Buttons('B', "cancel", 0, NULL, 0, NULL);
        show();
        frame_wait();
    }
}

/* online's quick match: a rival also looking for one. The waiting ones are pinged and the lowest joined; none: this
   player waits in a room of his own (no code shown) that the next one joins; two waiting at once: the one whose
   code comes later joins the other (r36s_net.c Net_QuickRival). 1 matched, 0 back */
extern int Net_QuickRival(char *code);
static int join_code(const char *code) { /* (a waiting rival's room, quietly) */
    uint64_t t0 = ms();
    Net_Search(code);
    for (;;) {
        Net_Poll();
        if (!Net_InetSearched()) {
            t0 = ms();
        }
        if (buttons() & BACK) {
            Net_StopSearch();
            return 0;
        }
        if (Net_Rooms() > 0 && (Net_RoomPing(0) >= 0 || Net_RoomDone(0) || ms() - t0 > 6000u)) {
            if (join(0)) {
                return 1;
            }
            Net_StopSearch();
            return 2;
        }
        if (Net_Rooms() == 0 && ms() - t0 > 3000u) {
            Net_StopSearch();
            return 2;
        }
        Ui_Screen("Quick match");
        Ui_Panel(60, 150, UI_W - 120, 140);
        Ui_Text(UI_FONT_ITALIC, 28, UI_W / 2, 200, "Rival found! Connecting...", UI_CENTER, UI_WHITE, UI_WHITE, UI_RGB(0, 12, 34), 2, 1);
        Ui_Buttons('B', "cancel", 0, NULL, 0, NULL);
        show();
        frame_wait();
    }
}
static int quick_match(void) {
    for (;;) {
        uint64_t t0;
        int r = quick(1);
        char rival[8];
        if (r != 2) {
            return r;
        }
        Net_Host(1, rival);
        t0 = ms();
        for (;;) {
            unsigned b = buttons();
            char l[64];
            Net_Poll();
            if (Net_Menu() == 1) {
                matched();
                return 1;
            }
            if (b & BACK) {
                Net_StopHosting();
                return 0;
            }
            if (Net_QuickRival(rival)) {
                Net_StopHosting();
                r = join_code(rival);
                if (r == 1 || r == 0) {
                    return r;
                }
                break; /* (gone meanwhile: the search again) */
            }
            Ui_Screen("Quick match");
            Ui_Panel(60, 130, UI_W - 120, 230);
            snprintf(l, sizeof(l), "Looking for a rival%s", dots());
            Ui_Text(UI_FONT_ITALIC, 32, UI_W / 2 - Ui_TextW(UI_FONT_ITALIC, 32, "Looking for a rival...") / 2, 170, l, UI_LEFT, UI_WHITE, UI_WHITE,
                    UI_RGB(0, 12, 34), 2, 1);
            snprintf(l, sizeof(l), "%u s", (unsigned)((ms() - t0) / 1000u));
            Ui_Text(UI_FONT_TITLE, 48, UI_W / 2, 224, l, UI_CENTER, UI_RGB(255, 236, 140), UI_RGB(230, 160, 30), UI_RGB(60, 25, 0), 3, 1);
            if (Net_InetError()[0]) {
                Ui_Text(UI_FONT_BOLD, 22, UI_W / 2, 300, Net_InetError(), UI_CENTER, UI_RED, UI_RED, 0, 0, 1);
            } else {
                Ui_Text(UI_FONT_BOLD, 20, UI_W / 2, 300, "The next player who looks for a quick match plays you", UI_CENTER, UI_GREY, UI_GREY, 0, 0, 1);
            }
            Ui_Buttons('B', "cancel", 0, NULL, 0, NULL);
            show();
            frame_wait();
        }
    }
}

/* the search by code: 1 joined, 0 back */
static int by_code(void) {
    char code[8] = "";
    uint64_t t0;
    if (!keyboard("Room code", "ABCDEFGHJKMNPQRSTUVWXYZ23456789", 8, code, 5, 1)) {
        return 0;
    }
    Net_Search(code);
    t0 = ms();
    for (;;) {
        if (!Net_InetSearched()) {
            t0 = ms();
        }
        char l[64];
        Net_Poll();
        if (buttons() & BACK) {
            Net_StopSearch();
            return 0;
        }
        if (Net_Rooms() > 0 && (Net_RoomPing(0) >= 0 || Net_RoomDone(0) || ms() - t0 > (sLocalRoom ? 2500u : 6000u))) {
            if (join(0)) {
                return 1;
            }
            Net_StopSearch();
            message("Search by code", "That room is full or did not answer.", NULL, NULL);
            return 0;
        }
        if (Net_Rooms() == 0 && ms() - t0 > (sLocalRoom ? 8000u : 3000u)) {
            Net_StopSearch();
            message("Search by code", "No room with that code was found.", sLocalRoom ? "Local Wi-Fi network? Right code?" : "Right code? Is the room still open?", NULL);
            return 0;
        }
        Ui_Screen("Search by code");
        Ui_Panel(60, 140, UI_W - 120, 180);
        Ui_Text(UI_FONT_TITLE, 72, UI_W / 2, 150, code, UI_CENTER, UI_RGB(255, 236, 140), UI_RGB(230, 160, 30), UI_RGB(60, 25, 0), 3, 1);
        snprintf(l, sizeof(l), "Looking for the room%s", dots());
        Ui_Text(UI_FONT_ITALIC, 26, UI_W / 2, 250, l, UI_CENTER, UI_WHITE, UI_WHITE, UI_RGB(0, 12, 34), 2, 1);
        Ui_Buttons('B', "cancel", 0, NULL, 0, NULL);
        show();
        frame_wait();
    }
}

/* ---- Statistics: this player's, online and on the same Wi-Fi ---- */
static void stats_block(int x, int online) {
    char l[64];
    int times = 0, n = Net_Stat(online, 0), w = Net_Stat(online, 1), lo = Net_Stat(online, 2), fw = Net_Stat(online, 3), k;
    const char *fav = Net_StatFavorite(online, &times);
    static const char *kLabel[4] = {"Battles", "Wins", "Forfeit wins", "Losses"};
    const uint32_t kCol[4] = {UI_WHITE, UI_GREEN, UI_RGB(140, 220, 160), UI_RED};
    int v[4];
    v[0] = n;
    v[1] = w;
    v[2] = fw;
    v[3] = lo;
    Ui_Plate(x, 112, 270, 300, 10, UI_RGB(10, 30, 60), UI_RGB(6, 20, 44), online ? UI_ORANGE : UI_CYAN, 2, 235);
    Ui_Text(UI_FONT_ITALIC, 26, x + 140, 120, online ? "Online" : "Local Wi-Fi", UI_CENTER, online ? UI_RGB(255, 200, 90) : UI_CYAN,
            online ? UI_RGB(255, 160, 40) : UI_CYAN, UI_RGB(0, 12, 34), 2, 1);
    for (k = 0; k < 4; k++) { /* (wins to the end; forfeit wins: the rival left or his connection dropped) */
        int y = 160 + k * 33;
        snprintf(l, sizeof(l), "%d", v[k]);
        Ui_Text(UI_FONT_BOLD, 22, x + 24, y + 3, kLabel[k], UI_LEFT, UI_GREY, UI_GREY, 0, 0, 0);
        Ui_Text(UI_FONT_BOLD, 28, x + 250, y, l, UI_RIGHT, kCol[k], kCol[k], 0, 0, 1);
    }
    Ui_Text(UI_FONT_BOLD, 22, x + 24, 300, "Favorite fighter", UI_LEFT, UI_GREY, UI_GREY, 0, 0, 0);
    Ui_Text(UI_FONT_ITALIC, 26, x + 140, 328, fav != NULL ? fav : "-", UI_CENTER, UI_YELLOW, UI_YELLOW, UI_RGB(0, 12, 34), 2, 1);
    if (fav != NULL) {
        snprintf(l, sizeof(l), "%d battles", times);
        Ui_Text(UI_FONT_BOLD, 18, x + 140, 362, l, UI_CENTER, UI_GREY, UI_GREY, 0, 0, 0);
    }
}
static void statistics(void) {
    for (;;) {
        unsigned b = buttons();
        if (b & (BACK | OK)) {
            return;
        }
        char t[40];
        snprintf(t, sizeof(t), "Statistics: %s", sName);
        Ui_Screen(t);
        stats_block(36, 1);
        stats_block(334, 0);
        Ui_Buttons('B', "back", 0, NULL, 0, NULL);
        show();
        frame_wait();
    }
}

/* ---- Ranking online: the 50 best (wins minus losses; wins by forfeit not counted), or the players found by a part
   of their names (START); each: rank, name, favourite fighter, wins and losses ---- */
extern int Net_Ranking(const char *q, char *out, int n);
typedef struct RankRow {
    int rank, wins, losses;
    char name[16], fav[32];
} RankRow;
static int rank_fetch(const char *q, RankRow *rows, int max) {
    static char buf[8192];
    char *l, *nl;
    int n = 0;
    Ui_Screen("Ranking online");
    Ui_Panel(60, 170, UI_W - 120, 110);
    Ui_Text(UI_FONT_ITALIC, 28, UI_W / 2, 206, "Loading...", UI_CENTER, UI_WHITE, UI_WHITE, UI_RGB(0, 12, 34), 2, 1);
    show();
    if (Net_Ranking(q, buf, sizeof(buf)) < 0) {
        return -1;
    }
    for (l = buf; *l && n < max; l = nl + 1) {
        RankRow *r = &rows[n];
        nl = strchr(l, '\n');
        if (nl == NULL) {
            nl = l + strlen(l) - 1;
        }
        memset(r, 0, sizeof(*r));
        { /* (tab-separated, empty fields kept: a player with no favourite yet) */
            char f[6][32];
            int k = 0, c = 0;
            const char *x = l;
            memset(f, 0, sizeof(f));
            for (; *x && *x != '\n' && k < 6; x++) {
                if (*x == '\t') {
                    f[k++][c] = 0;
                    c = 0;
                } else if (c < 31) {
                    f[k][c++] = *x;
                }
            }
            if (k < 6) {
                f[k++][c] = 0;
            }
            if (k >= 5 && f[1][0]) {
                r->rank = atoi(f[0]);
                snprintf(r->name, sizeof(r->name), "%s", f[1]);
                snprintf(r->fav, sizeof(r->fav), "%s", f[2]);
                r->wins = atoi(f[3]);
                r->losses = atoi(f[4]);
                n++;
            }
        }
        if (*nl == 0) {
            break;
        }
    }
    return n;
}
static void ranking(void) {
    static RankRow rows[50];
    char q[16] = "";
    int n = rank_fetch(NULL, rows, 50), cur = 0, top = 0;
    for (;;) {
        unsigned b = buttons();
        int i;
        if (b & BACK) {
            if (q[0]) { /* (from a search: the 50 best again) */
                q[0] = 0;
                n = rank_fetch(NULL, rows, 50);
                cur = top = 0;
                continue;
            }
            return;
        }
        if (b & SCE_CTRL_DOWN) { cur = cur < n - 1 ? cur + 1 : cur; }
        if (b & SCE_CTRL_UP) { cur = cur > 0 ? cur - 1 : 0; }
        if (b & SCE_CTRL_START) {
            char t[16] = "";
            if (keyboard("Search a player", "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.", 10, t, 12, 0) && t[0]) {
                snprintf(q, sizeof(q), "%s", t);
                n = rank_fetch(q, rows, 50);
                cur = top = 0;
            }
            continue;
        }
        if (cur < top) { top = cur; }
        if (cur > top + 4) { top = cur - 4; }
        {
            char t[48];
            snprintf(t, sizeof(t), q[0] ? "Ranking: \"%s\"" : "Ranking online: top 50", q);
            Ui_Screen(t);
        }
        if (n < 0) {
            Ui_Panel(60, 150, UI_W - 120, 150);
            Ui_Text(UI_FONT_BOLD, 26, UI_W / 2, 180, "The ranking could not be read.", UI_CENTER, UI_WHITE, UI_WHITE, 0, 0, 1);
            Ui_Text(UI_FONT_BOLD, 20, UI_W / 2, 226, "Is this handheld on the internet?", UI_CENTER, UI_GREY, UI_GREY, 0, 0, 1);
        } else if (n == 0) {
            Ui_Panel(60, 150, UI_W - 120, 150);
            Ui_Text(UI_FONT_BOLD, 26, UI_W / 2, 180, q[0] ? "No player with that name." : "No battles yet.", UI_CENTER, UI_WHITE, UI_WHITE, 0, 0, 1);
            Ui_Text(UI_FONT_BOLD, 20, UI_W / 2, 226, "Only battles over the internet count.", UI_CENTER, UI_GREY, UI_GREY, 0, 0, 1);
        }
        for (i = top; i < n && i < top + 5; i++) {
            RankRow *r = &rows[i];
            int y = 112 + (i - top) * 62, mine = strcasecmp(r->name, sName) == 0;
            char l[48];
            uint32_t ink = i == cur ? UI_RGB(30, 18, 0) : UI_WHITE;
            if (i == cur) {
                Ui_Plate(30, y, UI_W - 60, 56, 10, UI_RGB(255, 184, 48), UI_RGB(222, 128, 12), UI_RGB(255, 226, 140), 2, 256);
            } else {
                Ui_Plate(30, y, UI_W - 60, 56, 10, UI_RGB(22, 62, 104), UI_RGB(12, 36, 70), mine ? UI_ORANGE : UI_RGB(40, 150, 200), 2, 235);
            }
            snprintf(l, sizeof(l), "#%d", r->rank);
            Ui_Text(UI_FONT_TITLE, 34, 96, y + 9, l, UI_RIGHT, i == cur ? ink : r->rank <= 3 ? UI_YELLOW : UI_CYAN, i == cur ? ink : r->rank <= 3 ? UI_ORANGE : UI_CYAN,
                    i == cur ? 0 : UI_RGB(0, 12, 34), i == cur ? 0 : 2, 0);
            Ui_Text(UI_FONT_ITALIC, 24, 112, y + 2, r->name, UI_LEFT, ink, ink, i == cur ? 0 : UI_RGB(0, 12, 34), i == cur ? 0 : 2, 0);
            Ui_Text(UI_FONT_BOLD, 18, UI_W - 52, y + 6, r->fav[0] ? r->fav : "-", UI_RIGHT, i == cur ? ink : UI_YELLOW, i == cur ? ink : UI_YELLOW, 0, 0, 0);
            snprintf(l, sizeof(l), "Wins %d", r->wins);
            Ui_Text(UI_FONT_BOLD, 18, 114, y + 31, l, UI_LEFT, i == cur ? ink : UI_GREEN, i == cur ? ink : UI_GREEN, 0, 0, 0);
            snprintf(l, sizeof(l), "Losses %d", r->losses);
            Ui_Text(UI_FONT_BOLD, 18, 214, y + 31, l, UI_LEFT, i == cur ? ink : UI_RED, i == cur ? ink : UI_RED, 0, 0, 0);
        }
        Ui_Buttons('S', "search", 'B', q[0] ? "top 50" : "back", 0, NULL);
        show();
        frame_wait();
    }
}

/* ---- View replay: the three saved (Save replay after a battle), newest first; 1 one chosen (Net_ReplayChoose) ---- */
static int replays(void) {
    int cur = 0, n = Net_ReplayList();
    for (;;) {
        unsigned b = buttons();
        int i;
        if (b & BACK) {
            return 0;
        }
        if (n > 0) {
            if (b & SCE_CTRL_DOWN) { cur = cur < n - 1 ? cur + 1 : cur; }
            if (b & SCE_CTRL_UP) { cur = cur > 0 ? cur - 1 : 0; }
            if (b & OK) {
                Net_ReplayChoose(cur);
                return 1;
            }
        }
        Ui_Screen("View replay");
        if (n == 0) {
            Ui_Panel(60, 150, UI_W - 120, 150);
            Ui_Text(UI_FONT_BOLD, 26, UI_W / 2, 180, "No replays saved yet.", UI_CENTER, UI_WHITE, UI_WHITE, 0, 0, 1);
            Ui_Text(UI_FONT_BOLD, 20, UI_W / 2, 226, "After an online battle: Save replay.", UI_CENTER, UI_GREY, UI_GREY, 0, 0, 1);
        }
        for (i = 0; i < n; i++) {
            char when[32], who[80], players[48];
            int y = 120 + i * 100;
            Net_ReplayInfo(i, when, sizeof(when), who, sizeof(who), players, sizeof(players));
            if (i == cur) {
                Ui_Plate(30, y, UI_W - 60, 88, 12, UI_RGB(255, 184, 48), UI_RGB(222, 128, 12), UI_RGB(255, 226, 140), 2, 256);
                Ui_Text(UI_FONT_ITALIC, 26, 56, y + 6, who, UI_LEFT, UI_RGB(30, 18, 0), UI_RGB(30, 18, 0), 0, 0, 0);
                Ui_Text(UI_FONT_BOLD, 20, 56, y + 44, players, UI_LEFT, UI_RGB(60, 36, 0), UI_RGB(60, 36, 0), 0, 0, 0);
                Ui_Text(UI_FONT_BOLD, 20, UI_W - 56, y + 44, when, UI_RIGHT, UI_RGB(60, 36, 0), UI_RGB(60, 36, 0), 0, 0, 0);
            } else {
                Ui_Plate(30, y, UI_W - 60, 88, 12, UI_RGB(22, 62, 104), UI_RGB(12, 36, 70), UI_RGB(40, 190, 230), 2, 240);
                Ui_Text(UI_FONT_ITALIC, 26, 56, y + 6, who, UI_LEFT, UI_WHITE, UI_WHITE, UI_RGB(0, 12, 34), 2, 0);
                Ui_Text(UI_FONT_BOLD, 20, 56, y + 44, players, UI_LEFT, UI_GREY, UI_GREY, 0, 0, 0);
                Ui_Text(UI_FONT_BOLD, 20, UI_W - 56, y + 44, when, UI_RIGHT, UI_CYAN, UI_CYAN, 0, 0, 0);
            }
        }
        if (n > 0) {
            Ui_Buttons('A', "watch", 'B', "back", 0, NULL);
        } else {
            Ui_Buttons('B', "back", 0, NULL, 0, NULL);
        }
        show();
        frame_wait();
    }
}

/* ---- the menu ---- */
enum { M_NET, M_PUBLIC, M_PRIVATE, M_QUICK, M_CODE, M_RANKING, M_STATS, M_NAME, M_ROOM, M_REPLAY };
static const char *kItemName[] = {"", "Create public room", "Create private room", "Quick search", "Search by code", "Ranking online",
                                  "Statistics", "Change name", "Create room", "View replay"};

/* the right column: online, the quick match, a private room and the search by code; on the same Wi-Fi a room
   (public) and the quick search */
static int right_items(int netMode, const int **out) {
    static const int kOnline[3] = {M_QUICK, M_PRIVATE, M_CODE}, kLocal[2] = {M_ROOM, M_QUICK};
    *out = netMode ? kOnline : kLocal;
    return netMode ? 3 : 2;
}

static void draw_menu(int cur, int netMode) {
    char addr[96];
    Ui_Screen("Online battle");
    /* the player's plate */
    Ui_Plate(20, 118, 250, 70, 14, UI_RGB(14, 44, 82), UI_RGB(8, 26, 54), UI_ORANGE, 3, 245);
    {
        char l[40];
        snprintf(l, sizeof(l), "Player: %s", sName);
        Ui_Text(UI_FONT_BOLD, 28, 44, 120, l, UI_LEFT, UI_YELLOW, UI_RGB(255, 196, 30), UI_RGB(0, 12, 34), 2, 1);
    }
    Net_Addresses(addr, sizeof(addr));
    Ui_Text(UI_FONT_BOLD, 18, 46, 156, addr[0] ? addr : "no network: Wi-Fi off?", UI_LEFT, addr[0] ? UI_GREY : UI_RED, addr[0] ? UI_GREY : UI_RED, 0, 0, 0);
    { /* the round trip to the internet (Cloudflare), live; the mast's colour with it */
        extern int Net_ServerPing(void);
        int ping = addr[0] ? Net_ServerPing() : -1;
        uint32_t c = !addr[0] ? UI_RED : ping < 0 ? UI_GREY : ping < 80 ? UI_GREEN : ping < 150 ? UI_YELLOW : UI_RED;
        char pl[16];
        if (ping >= 0) {
            snprintf(pl, sizeof(pl), "%d ms", ping > 999 ? 999 : ping);
        } else {
            snprintf(pl, sizeof(pl), addr[0] ? "-- ms" : "");
        }
        Ui_Text(UI_FONT_BOLD, 16, 226, 158, pl, UI_RIGHT, c, c, 0, 0, 0);
        Ui_Signal(242, 140, addr[0] ? (ping >= 0 ? c : UI_CYAN) : UI_RED);
    }
    /* the network: Online (over the internet) or Local Wi-Fi */
    {
        const char *t = netMode ? "Online" : "Local Wi-Fi";
        int w = Ui_TextW(UI_FONT_BOLD, 30, t), cx = 462;
        uint32_t c = cur == M_NET ? UI_RGB(255, 200, 80) : UI_CYAN;
        if (cur == M_NET) {
            Ui_Plate(cx - w / 2 - 64, 128, w + 128, 50, 10, UI_RGB(70, 46, 0), UI_RGB(44, 28, 0), UI_ORANGE, 2, 170);
        }
        Ui_Text(UI_FONT_TITLE, 40, cx - w / 2 - 20, 130, "<<", UI_RIGHT, c, c, UI_RGB(0, 12, 34), 2, 0);
        Ui_Text(UI_FONT_BOLD, 30, cx, 136, t, UI_CENTER, UI_WHITE, UI_WHITE, UI_RGB(0, 12, 34), 2, 1);
        Ui_Text(UI_FONT_TITLE, 40, cx + w / 2 + 20, 130, ">>", UI_LEFT, c, c, UI_RGB(0, 12, 34), 2, 0);
    }
    /* the two columns: the right one as the network has it */
    Ui_Item(20, 202, 250, 48, "Ranking online", cur == M_RANKING, 28);
    Ui_Item(20, 260, 250, 48, "Statistics", cur == M_STATS, 28);
    Ui_Item(20, 318, 250, 48, "View replay", cur == M_REPLAY, 28);
    Ui_Item(20, 376, 250, 48, "Change name", cur == M_NAME, 28);
    {
        const int *r;
        int n = right_items(netMode, &r), i;
        for (i = 0; i < n; i++) {
            Ui_Item(296, 202 + i * 58, 320, 48, r[i] == M_QUICK && netMode ? "Quick match" : kItemName[r[i]], cur == r[i], 28);
        }
    }
    Ui_Buttons('A', "choose", 'B', "back", 0, NULL);
}

/* the d-pad on the menu: the right column (with the network above it) and the left one */
static int move(int cur, unsigned b, int netMode) {
    static const int kLeft[4] = {M_RANKING, M_STATS, M_REPLAY, M_NAME};
    const int *kRight;
    int nr = right_items(netMode, &kRight), i;
    for (i = 0; i < 4; i++) {
        if (cur == kLeft[i]) {
            if (b & SCE_CTRL_UP) { return i > 0 ? kLeft[i - 1] : M_NET; }
            if (b & SCE_CTRL_DOWN) { return i < 3 ? kLeft[i + 1] : kLeft[i]; }
            if (b & SCE_CTRL_RIGHT) { return kRight[i < nr ? i : nr - 1]; }
            return cur;
        }
    }
    for (i = 0; i < nr; i++) {
        if (cur == kRight[i]) {
            if (b & SCE_CTRL_UP) { return i > 0 ? kRight[i - 1] : M_NET; }
            if (b & SCE_CTRL_DOWN) { return i < nr - 1 ? kRight[i + 1] : kRight[i]; }
            if (b & SCE_CTRL_LEFT) { return kLeft[i < 4 ? i : 3]; }
            return cur;
        }
    }
    if (cur != M_NET) { /* (an item the other network has: the first of this one's) */
        return kRight[0];
    }
    if (b & SCE_CTRL_DOWN) { return kRight[0]; }
    return cur;
}

static int lobby(void) {
    static int netMode = 1; /* 1 online (over the internet: the first shown), 0 the same Wi-Fi */
    static int cur = M_QUICK;
    sHeld = ~0u; /* (the A that chose the item is still held) */
    Ui_Init();
    if (Net_Menu() != 0) {
        Net_Leave();
    }
    if (!Net_Open()) {
        message("Dragon Net Battle", "The network could not be opened.", "See net.txt", NULL);
        return 0;
    }
    load_name();
    if (sName[0] == 0 && !ask_name()) {
        return 0;
    }
    if (!reg_is(sName) && !reg_try(sName)) { /* (named before the board knew names: someone has it) */
        message("Your name", "Your name is taken by another player.", "Choose another one for online play.", NULL);
        if (!ask_name()) {
            return 0;
        }
    }
    Net_SetName(sName);
    for (;;) {
        unsigned b = buttons();
        char addr[96];
        int r = 0;
        if (cur == M_NET && (b & (SCE_CTRL_LEFT | SCE_CTRL_RIGHT))) {
            netMode ^= 1;
        } else {
            cur = move(cur, b, netMode);
        }
        if (b & BACK) {
            return 0;
        }
        if (b & OK) {
            if (cur == M_NET) {
                netMode ^= 1;
            } else if (cur == M_NAME) {
                if (ask_name()) {
                    Net_SetName(sName);
                }
            } else if (cur == M_STATS) {
                statistics();
            } else if (cur == M_REPLAY) {
                if (replays()) {
                    return 2;
                }
            } else if (cur == M_RANKING) {
                if (Net_InetReady()) {
                    ranking();
                } else {
                    message("Ranking online", "No room board is set.", "Its address goes in dnb_server.txt", NULL);
                }
            } else if (netMode == 1 && !Net_InetReady()) {
                message("Online", "No room board is set.", "Its address goes in dnb_server.txt", NULL);
            } else {
                Net_SetOnline(netMode);
                sLocalRoom = !netMode;
                Net_Addresses(addr, sizeof(addr));
                if (addr[0] == 0) {
                    message("Local Wi-Fi", "No network: is the Wi-Fi on?", NULL, NULL);
                } else if (cur == M_ROOM || cur == M_PUBLIC || cur == M_PRIVATE) {
                    r = host_room(cur != M_PRIVATE);
                } else if (cur == M_QUICK && netMode) {
                    r = quick_match();
                } else if (cur == M_QUICK) {
                    r = quick(0);
                    if (r == 2) {
                        r = host_room(1);
                    }
                } else if (cur == M_CODE) {
                    r = by_code();
                }
                if (r == 1) {
                    return 1;
                }
            }
        }
        Net_Poll();
        if (cur != M_NET) { /* (the item kept valid for the network shown) */
            cur = move(cur, 0, netMode);
        }
        draw_menu(cur, netMode);
        show();
        frame_wait();
    }
}

/* ---- the end of an online fight: this player's own menu (the game's result menu in its place: src/battle/btl_seq.c).
   Fight again / New fighters ask the rival for a rematch (his answer turns Fight again green or red), View replay
   and Back to Dragon Net Battle turn it down, Save replay keeps the fight. Returns the game's result reason:
   0x8000 fight again, 0x10 new fighters (the character select), 0x08 leave (to the main menu, Dragon Net Battle
   again, or the replay). ---- */
int Net_ResultMenu(void) {
    static const char *kItems[5] = {"Fight again", "New fighters", "View replay", "Save replay", "Back to Dragon Net Battle"};
    int cur = 0, mine = 0, saved = 0, i, bits, me, reason = 0;
    uint64_t savedAt = 0;
    if (Net_IsReplay()) { /* (a replay over: back) */
        return 8;
    }
    Net_FightOver();
    bits = Port_BattleWinnerBits();
    me = Net_MySide();
    sHeld = ~0u;
    for (;;) {
        unsigned b = buttons();
        int peer = Net_PeerChoice();
        uint32_t tint = peer == 1 || peer == 2 ? UI_GREEN : peer == 3 ? UI_RED : 0;
        if (mine == 1 || mine == 2) { /* (asked for a rematch: the rival's answer) */
            if (peer == 1 || peer == 2) {
                reason = (mine == 2 || peer == 2) ? 0x10 : 0x8000;
                break;
            }
            if (peer == 3) {
                mine = 0; /* (turned down: choose again) */
            }
        }
        if (b & SCE_CTRL_DOWN) { cur = (cur + 1) % 5; }
        if (b & SCE_CTRL_UP) { cur = (cur + 4) % 5; }
        if ((b & OK) && mine == 0) {
            if (cur == 0 || cur == 1) {
                if (peer == 3) {
                    /* (the rival has gone: no rematch) */
                } else {
                    mine = cur + 1;
                    Net_SendChoice(mine);
                }
            } else if (cur == 3) {
                saved = Net_ReplaySave() ? 1 : 2;
                savedAt = ms();
            } else {
                Net_SendChoice(3);
                if (cur == 2) {
                    Net_ReplayChoose(-1);
                }
                reason = 8;
                break;
            }
        } else if ((b & BACK) && (mine == 1 || mine == 2)) { /* (the rematch asked for: taken back) */
            mine = 0;
            Net_SendChoice(3);
            reason = 8;
            break;
        }
        if (mine && (ms() / 300) % 4 == 0) {
            Net_SendChoice(mine); /* (again now and then: a lost packet) */
        }
        Ui_Screen(bits & 3 ? NULL : "Battle over");
        if (bits & 3) {
            int won = (bits & (1 << me)) != 0;
            Ui_Text(UI_FONT_TITLE, 52, UI_W / 2, 76, won ? "YOU WIN!" : "YOU LOSE", UI_CENTER, won ? UI_RGB(255, 236, 140) : UI_RGB(200, 220, 255),
                    won ? UI_RGB(230, 160, 30) : UI_RGB(110, 140, 200), UI_RGB(40, 20, 0), 3, 1);
        }
        for (i = 0; i < 5; i++) {
            int y = 148 + i * 50;
            if (i == 0 && tint != 0) {
                Ui_ItemTint(130, y, 380, 42, kItems[i], cur == i, 26, tint);
            } else {
                Ui_Item(130, y, 380, 42, kItems[i], cur == i, 26);
            }
        }
        {
            const char *st = peer == 1 ? "Your rival wants to fight again" : peer == 2 ? "Your rival wants new fighters" : peer == 3 ? "Your rival will not fight again"
                                                                                                                  : "Your rival is choosing...";
            if (mine == 1 || mine == 2) {
                st = peer == 0 ? "Waiting for your rival's answer..." : st;
            }
            if (saved && ms() - savedAt < 2500) {
                st = saved == 1 ? "Replay saved" : "The replay could not be saved";
            }
            Ui_Text(UI_FONT_BOLD, 22, UI_W / 2, 398, st, UI_CENTER, peer == 3 ? UI_RED : peer ? UI_GREEN : UI_GREY, peer == 3 ? UI_RED : peer ? UI_GREEN : UI_GREY,
                    0, 0, 1);
        }
        if (mine == 1 || mine == 2) {
            Ui_Buttons('B', "take back", 0, NULL, 0, NULL);
        } else {
            Ui_Buttons('A', "choose", 0, NULL, 0, NULL);
        }
        show();
        frame_wait();
    }
    Net_ResultDone();
    wait_release();
    return reason;
}

/* a replay: START (paused, or the end): A goes on, B leaves; 1 leave */
int Net_ReplayPause(int over) {
    sHeld = ~0u;
    for (;;) {
        unsigned b = buttons();
        if ((b & OK) && !over) {
            wait_release();
            return 0;
        }
        if ((b & BACK) || ((b & OK) && over)) {
            wait_release();
            return 1;
        }
        Ui_Screen("Replay");
        Ui_Panel(60, 150, UI_W - 120, 150);
        Ui_Text(UI_FONT_TITLE, 48, UI_W / 2, 164, over ? "END OF THE REPLAY" : "PAUSED", UI_CENTER, UI_RGB(255, 236, 140), UI_RGB(230, 160, 30),
                UI_RGB(60, 25, 0), 3, 1);
        Ui_Text(UI_FONT_BOLD, 20, UI_W / 2, 236, "L / R: the other player's view", UI_CENTER, UI_GREY, UI_GREY, 0, 0, 1);
        if (over) {
            Ui_Buttons('A', "back", 0, NULL, 0, NULL);
        } else {
            Ui_Buttons('A', "continue", 'B', "leave", 0, NULL);
        }
        show();
        frame_wait();
    }
}

/* after the character select: until both picks are known on both. 1 go on, 0 the other left (or B) */
static int wait_picks(void) {
    uint64_t t0 = ms();
    sHeld = ~0u;
    for (;;) {
        int r = Net_PickPoll();
        if (r == 1) {
            return 1;
        }
        if (r < 0) {
            message("Dragon Net Battle", "Your rival left.", NULL, NULL);
            return 0;
        }
        if (buttons() & BACK) {
            Net_Leave();
            return 0;
        }
        if (ms() - t0 > 150) { /* (a quick answer leaves the screen as it was) */
            char l[64];
            Ui_Screen("Online battle");
            Ui_Panel(60, 150, UI_W - 120, 140);
            snprintf(l, sizeof(l), "Waiting for %s to choose%s", Net_PeerName(), dots());
            Ui_Text(UI_FONT_ITALIC, 26, UI_W / 2, 200, l, UI_CENTER, UI_WHITE, UI_WHITE, UI_RGB(0, 12, 34), 2, 1);
            Ui_Buttons('B', "leave the room", 0, NULL, 0, NULL);
            show();
        }
        frame_wait();
    }
}

/* the buttons let go before the game reads them again (the B that left would be the main menu's "back") */
static void wait_release(void) {
    uint64_t t0 = ms();
    for (;;) {
        SceCtrlData p;
        memset(&p, 0, sizeof(p));
        sceCtrlPeekBufferPositive(0, &p, 1);
        if ((p.buttons & 0xFFFF) == 0 || ms() - t0 > 3000) {
            return;
        }
        Net_Poll();
        usleep(10000);
    }
}

/* the session was lost between fights (src/menu/menu_g_b.c): said, then Dragon Net Battle again */
extern int Net_EndReason(void);
void Net_LostMessage(void) {
    sHeld = ~0u;
    if (Net_EndReason() == 1) {
        message("Dragon Net Battle", "You forfeited the battle.", "A loss was added to your record.", NULL);
    } else if (Net_EndReason() == 2) {
        message("Dragon Net Battle", "Your rival forfeited. You win!", "A win was added to your record.", NULL);
    } else if (Net_EndReason() == 3) {
        message("Dragon Net Battle", "You left the battle.", "Before the fight: nothing was counted.", NULL);
    } else if (Net_EndReason() == 4) {
        message("Dragon Net Battle", "Your rival left the battle.", "Before the fight: nothing was counted.", NULL);
    } else {
        message("Dragon Net Battle", "Your rival left the room.", NULL, NULL);
    }
    wait_release();
}

/* ---- over the game's picture during an online battle (r36s_net.c overlay_tick): this player's menu (START), and in
   the fight both players' names and pings under the life bars, small and see-through. Pieces of a 640 x 480 picture,
   each put at its place on the game's picture whatever its shape (r36s_gl.c R36_Overlay) ---- */
extern void R36_Overlay(const uint32_t *px, int n, const float *items);
extern float R36_DisplayAspect(void);
extern int Net_HudPing(int side);
extern const char *Net_HudName(int side);
static uint32_t sOv[UI_W * UI_H];
/* (the pings: under the life bars, beside the charge bars; 1P's from the left, 2P's to the right edge, in 640 x 480) */
static const int kHudX[2] = {36, 626}, kHudY[2] = {80, 97};
void Net_OverlayPaint(int menu, int sel, int hud) {
    int inFight = hud; /* (the menu's forfeit counts only during the fight) */
    float items[8 * 8], a = R36_DisplayAspect(), k = 1.0f / (480.0f * a); /* (k: a picture's pixel as a fraction of the width) */
    int n = 0, s;
    if (a < 1.0f) {
        a = 4.0f / 3.0f;
        k = 1.0f / (480.0f * a);
    }
    Ui_Init();
    memset(sOv, 0, sizeof(sOv));
    Ui_Target(sOv);
    if (hud) {
        for (s = 0; s < 2; s++) {
            char l[48], pg[16];
            int ping = Net_HudPing(s), y0 = s * 30, w, nw, i, j;
            const char *nm = Net_HudName(s);
            uint32_t col = ping < 0 ? UI_GREY : ping < 80 ? UI_GREEN : ping < 150 ? UI_YELLOW : UI_RED;
            float *it = &items[n * 8];
            snprintf(l, sizeof(l), "%s", nm[0] ? nm : (s == 0 ? "1P" : "2P"));
            if (ping < 0) {
                snprintf(pg, sizeof(pg), "-- ms");
            } else {
                snprintf(pg, sizeof(pg), "%d ms", ping > 999 ? 999 : ping);
            }
            nw = Ui_TextW(UI_FONT_BOLD, 15, l);
            w = 24 + nw + 8 + Ui_TextW(UI_FONT_BOLD, 15, pg) + 18;
            if (w > 300) {
                w = 300;
            }
            Ui_Plate(0, y0, w - 8, 24, 8, UI_RGB(6, 16, 34), UI_RGB(6, 16, 34), 0, 0, 150);
            Ui_Circle(14, y0 + 12, 4, col, 256);
            Ui_Text(UI_FONT_BOLD, 15, 24, y0 + 2, l, UI_LEFT, UI_WHITE, UI_WHITE, UI_RGB(0, 0, 0), 1, 0);
            Ui_Text(UI_FONT_BOLD, 15, 24 + nw + 8, y0 + 2, pg, UI_LEFT, col, col, UI_RGB(0, 0, 0), 1, 0);
            for (j = y0; j < y0 + 24; j++) { /* (see-through) */
                for (i = 0; i < w; i++) {
                    uint32_t c = sOv[j * UI_W + i];
                    sOv[j * UI_W + i] = (c & 0x00FFFFFFu) | ((c >> 24) * 3 / 4) << 24;
                }
            }
            it[0] = 0.0f;
            it[1] = (float)y0;
            it[2] = (float)w;
            it[3] = 24.0f;
            if (s == 0) { /* (1P under the left bar, 2P under the right one) */
                it[4] = kHudX[0] * k;
                it[6] = it[4] + w * k;
            } else {
                it[6] = 1.0f - (640 - kHudX[1]) * k;
                it[4] = it[6] - w * k;
            }
            it[5] = kHudY[s] / 480.0f;
            it[7] = (kHudY[s] + 24) / 480.0f;
            n++;
        }
    }
    if (menu) {
        int x = 170, y = 140, w = 300, h = 200;
        float *it = &items[n * 8];
        Ui_Plate(x + 2, y, w - 16, h, 12, UI_RGB(8, 24, 50), UI_RGB(4, 14, 32), UI_RGB(40, 190, 230), 2, 205);
        Ui_Text(UI_FONT_TITLE, 30, x + w / 2, y + 12, "Online battle", UI_CENTER, UI_RGB(255, 236, 140), UI_RGB(230, 160, 30), UI_RGB(60, 25, 0), 2, 1);
        Ui_Item(x + 50, y + 60, w - 100, 40, "Forfeit", sel == 0, 22);
        Ui_Item(x + 50, y + 110, w - 100, 40, "Continue", sel == 1, 22);
        Ui_Text(UI_FONT_BOLD, 13, x + w / 2, y + 162, sel == 1 ? "The battle does not stop" : inFight ? "A loss for you, a win for your rival" : "Before the fight: nothing is counted", UI_CENTER,
                UI_GREY, UI_GREY, 0, 0, 0);
        it[0] = (float)x;
        it[1] = (float)y;
        it[2] = (float)w;
        it[3] = (float)h;
        it[4] = 0.5f + (x - UI_W / 2) * k;
        it[6] = 0.5f + (x + w - UI_W / 2) * k;
        it[5] = y / 480.0f;
        it[7] = (y + h) / 480.0f;
        n++;
    }
    Ui_Target(NULL);
    R36_Overlay(sOv, n, items);
}

int Net_Lobby(void) {
    int r = lobby();
    wait_release();
    return r;
}

int Net_WaitPicks(void) {
    int r = wait_picks();
    wait_release();
    return r;
}

/* during a fight, the other's input late for more than 2 seconds (r36s_net.c Net_Pad): said on the screen until it
   comes (the game's picture comes back with the next one drawn) */
void Net_StallScreen(int seconds, int total) {
    char l[64];
    Ui_Screen("Online battle");
    Ui_Panel(60, 150, UI_W - 120, 150);
    Ui_Text(UI_FONT_TITLE, 44, UI_W / 2, 166, "Connection unstable", UI_CENTER, UI_RGB(255, 236, 140), UI_RGB(230, 160, 30), UI_RGB(60, 25, 0), 3, 1);
    snprintf(l, sizeof(l), "Waiting for %s... %d s (of %d)", Net_PeerName(), seconds, total);
    Ui_Text(UI_FONT_BOLD, 24, UI_W / 2, 238, l, UI_CENTER, UI_WHITE, UI_WHITE, 0, 0, 1);
    show();
}

/* the online fight could not go on (r36s_net.c): the other gone, or this handheld's own Wi-Fi down; A goes back to
   Dragon Net Battle */
void Net_EndScreen(int own) {
    sHeld = ~0u;
    if (Net_EndReason() == 1) {
        message("Online battle", "You forfeited the battle.", "A loss was added to your record.", "back to Dragon Net Battle");
    } else if (Net_EndReason() == 2) {
        message("Online battle", "Your rival forfeited. You win!", "A win was added to your record.", "back to Dragon Net Battle");
    } else {
        message("Online battle", own ? "Connection error." : "Your rival disconnected.", own ? "Check your Wi-Fi." : "The battle has ended.",
                "back to Dragon Net Battle");
    }
    wait_release();
}
