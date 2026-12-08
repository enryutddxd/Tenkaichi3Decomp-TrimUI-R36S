/*
 * Dragon Net Battle's look (r36s_lobby.c): a 640 x 480 picture drawn here and put on the screen as the text screen is
 * (r36s_gl.c R36_TextPresent). Navy grid background with cyan and orange frame, slanted plates, letters drawn from
 * two free fonts (fonts/: Bangers for the titles, Titillium Web for the rest, SIL Open Font License) by stb_truetype;
 * without the fonts, the 8 x 8 font of the text screen.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#include "stb_truetype.h"
#include "r36s_font.h"
#include "r36s_ui.h"

uint32_t gUiPx[UI_W * UI_H];
static uint32_t *sT = gUiPx; /* (where it draws: the screen's picture, or an overlay's, Ui_Target) */
void Ui_Target(uint32_t *px) { sT = px != NULL ? px : gUiPx; }
static uint32_t sBg[UI_W * UI_H];
static int sBgMade;

static stbtt_fontinfo sFont[3];
static unsigned char *sFontData[3];
static int sFontOk[3];

static unsigned char *load(const char *path) {
    FILE *fp = fopen(path, "rb");
    long n;
    unsigned char *b;
    if (fp == NULL) {
        return NULL;
    }
    fseek(fp, 0, SEEK_END);
    n = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    b = malloc((size_t)n);
    if (b != NULL && fread(b, 1, (size_t)n, fp) != (size_t)n) {
        free(b);
        b = NULL;
    }
    fclose(fp);
    return b;
}

void Ui_Init(void) {
    static const char *kFiles[3] = {"fonts/Bangers-Regular.ttf", "fonts/TitilliumWeb-Bold.ttf", "fonts/TitilliumWeb-BoldItalic.ttf"};
    static int done;
    int i;
    if (done) {
        return;
    }
    done = 1;
    for (i = 0; i < 3; i++) {
        sFontData[i] = load(kFiles[i]);
        sFontOk[i] = sFontData[i] != NULL && stbtt_InitFont(&sFont[i], sFontData[i], stbtt_GetFontOffsetForIndex(sFontData[i], 0));
    }
}

static inline uint32_t blend(uint32_t d, uint32_t c, int a) { /* a 0..256 */
    unsigned r = ((d & 0xFF) * (256 - a) + (c & 0xFF) * a) >> 8;
    unsigned g = (((d >> 8) & 0xFF) * (256 - a) + ((c >> 8) & 0xFF) * a) >> 8;
    unsigned b = (((d >> 16) & 0xFF) * (256 - a) + ((c >> 16) & 0xFF) * a) >> 8;
    return 0xFF000000u | b << 16 | g << 8 | r;
}
static uint32_t lerp(uint32_t a, uint32_t b, float t) {
    int k = (int)(t * 256.0f);
    if (k < 0) { k = 0; }
    if (k > 256) { k = 256; }
    return blend(a, b, k);
}
/* c over d with c's alpha a (0..256) and d's own (an overlay's picture: transparent where nothing is drawn) */
static inline uint32_t over(uint32_t d, uint32_t c, int a) {
    unsigned da = d >> 24, oa, r, g, b, wd;
    if (da == 255) {
        return blend(d, c, a);
    }
    oa = (unsigned)a * 255u / 256u + da * (256u - (unsigned)a) / 256u; /* 0..255 */
    if (oa == 0) {
        return 0;
    }
    wd = da * (256u - (unsigned)a) / 256u; /* (d's part, 0..255) */
    r = ((c & 0xFF) * (unsigned)a * 255u / 256u + (d & 0xFF) * wd) / oa;
    g = (((c >> 8) & 0xFF) * (unsigned)a * 255u / 256u + ((d >> 8) & 0xFF) * wd) / oa;
    b = (((c >> 16) & 0xFF) * (unsigned)a * 255u / 256u + ((d >> 16) & 0xFF) * wd) / oa;
    return oa << 24 | (b > 255 ? 255 : b) << 16 | (g > 255 ? 255 : g) << 8 | (r > 255 ? 255 : r);
}
static inline void put(int x, int y, uint32_t c, int a) {
    if ((unsigned)x < UI_W && (unsigned)y < UI_H && a > 0) {
        uint32_t *p = &sT[y * UI_W + x];
        *p = a >= 256 ? c : over(*p, c, a);
    }
}

void Ui_Fill(int x, int y, int w, int h, uint32_t c, int alpha) {
    int i, j;
    for (j = y; j < y + h; j++) {
        for (i = x; i < x + w; i++) {
            put(i, j, c, alpha);
        }
    }
}

/* a parallelogram: rows from y to y + h, the top shifted right by `skew` (the bottom not), anti-aliased sides;
   fill from `top` to `bottom` colour */
static void para(float x, float y, float w, float h, float skew, uint32_t top, uint32_t bottom, int alpha) {
    int j;
    for (j = (int)floorf(y); j < (int)ceilf(y + h); j++) {
        float cy = j + 0.5f, t = (cy - y) / h, off = skew * (1.0f - t);
        float l = x + off, r = x + w + off;
        float cover = 1.0f;
        int i;
        uint32_t c = lerp(top, bottom, t);
        if (cy < y) { cover = 1.0f - (y - j); }
        if (cy > y + h) { cover = (y + h) - j; }
        if (cover <= 0.0f) {
            continue;
        }
        for (i = (int)floorf(l); i < (int)ceilf(r); i++) {
            float a = 1.0f;
            if (i < l) { a = 1.0f - (l - i); }
            if (i + 1 > r) { a = r - i; }
            if (a > 0.0f) {
                put(i, j, c, (int)(a * cover * alpha));
            }
        }
    }
}

void Ui_Plate(int x, int y, int w, int h, int skew, uint32_t top, uint32_t bottom, uint32_t border, int bw, int alpha) {
    if (bw > 0) {
        para((float)x, (float)y, (float)w, (float)h, (float)skew, border, border, alpha);
        para(x + bw + 0.0f, y + bw + 0.0f, w - 2.0f * bw, h - 2.0f * bw, skew * (h - 2.0f * bw) / h, top, bottom, alpha);
    } else {
        para((float)x, (float)y, (float)w, (float)h, (float)skew, top, bottom, alpha);
    }
}

void Ui_Circle(int cx, int cy, int r, uint32_t c, int alpha) {
    int i, j;
    for (j = cy - r - 1; j <= cy + r + 1; j++) {
        for (i = cx - r - 1; i <= cx + r + 1; i++) {
            float d = sqrtf((float)((i - cx) * (i - cx) + (j - cy) * (j - cy))) - r;
            float a = d < -0.5f ? 1.0f : d > 0.5f ? 0.0f : 0.5f - d;
            put(i, j, c, (int)(a * alpha));
        }
    }
}

/* ---- letters ---- */
static float scale_of(int font, int px) { return stbtt_ScaleForPixelHeight(&sFont[font], (float)px); }

int Ui_TextW(int font, int px, const char *s) {
    float sc, x = 0;
    int i;
    if (!sFontOk[font]) {
        return (int)strlen(s) * 8 * (px / 12 > 1 ? px / 12 : 1);
    }
    sc = scale_of(font, px);
    for (i = 0; s[i]; i++) {
        int adv, lsb;
        stbtt_GetCodepointHMetrics(&sFont[font], (unsigned char)s[i], &adv, &lsb);
        x += adv * sc;
        if (s[i + 1]) {
            x += sc * stbtt_GetCodepointKernAdvance(&sFont[font], (unsigned char)s[i], (unsigned char)s[i + 1]);
        }
    }
    return (int)(x + 0.5f);
}

/* the string's coverage, 0..255, into a w x h map; x of each glyph from 0, the baseline at `base` */
static unsigned char *coverage(int font, int px, const char *s, int *w, int *h, int *base, int pad) {
    float sc = scale_of(font, px), x = (float)pad;
    int asc, desc, gap, i;
    unsigned char *m;
    stbtt_GetFontVMetrics(&sFont[font], &asc, &desc, &gap);
    *base = (int)(asc * sc + 0.5f) + pad;
    *w = Ui_TextW(font, px, s) + 2 * pad + 4;
    *h = (int)((asc - desc) * sc + 0.5f) + 2 * pad + 2;
    m = calloc((size_t)*w * (size_t)*h, 1);
    if (m == NULL) {
        return NULL;
    }
    for (i = 0; s[i]; i++) {
        int adv, lsb, x0, y0, x1, y1;
        int c = (unsigned char)s[i];
        stbtt_GetCodepointHMetrics(&sFont[font], c, &adv, &lsb);
        stbtt_GetCodepointBitmapBoxSubpixel(&sFont[font], c, sc, sc, x - floorf(x), 0, &x0, &y0, &x1, &y1);
        if (x1 > x0 && y1 > y0) {
            int gw = x1 - x0, gh = y1 - y0, ox = (int)floorf(x) + x0, oy = *base + y0, a, b;
            unsigned char *g = malloc((size_t)gw * (size_t)gh);
            if (g != NULL) {
                stbtt_MakeCodepointBitmapSubpixel(&sFont[font], g, gw, gh, gw, sc, sc, x - floorf(x), 0, c);
                for (b = 0; b < gh; b++) {
                    for (a = 0; a < gw; a++) {
                        int tx = ox + a, ty = oy + b;
                        if (tx >= 0 && tx < *w && ty >= 0 && ty < *h) {
                            unsigned v = m[ty * *w + tx] + g[b * gw + a];
                            m[ty * *w + tx] = (unsigned char)(v > 255 ? 255 : v);
                        }
                    }
                }
                free(g);
            }
        }
        x += adv * sc;
        if (s[i + 1]) {
            x += sc * stbtt_GetCodepointKernAdvance(&sFont[font], c, (unsigned char)s[i + 1]);
        }
    }
    return m;
}

/* text at (x, y) (its top), aligned (UI_LEFT / UI_CENTER: x the middle / UI_RIGHT: x the end); fill from `top` to
   `bottom` colour down the letters, an outline `ol` px wide (0: none), a shadow (2 px down-right) when `shadow` */
void Ui_Text(int font, int px, int x, int y, const char *s, int align, uint32_t top, uint32_t bottom, uint32_t olc, int ol, int shadow) {
    int w, h, base, pad = ol + 2, i, j;
    unsigned char *m, *o = NULL;
    if (!sFontOk[font]) { /* (the text screen's font, doubled) */
        int sz = px >= 24 ? 2 : 1, k, r, c;
        int tw = (int)strlen(s) * 8 * sz;
        int x0 = align == UI_CENTER ? x - tw / 2 : align == UI_RIGHT ? x - tw : x;
        for (k = 0; s[k]; k++) {
            const unsigned char *g = &kR36Font[(unsigned char)s[k] * 8];
            for (r = 0; r < 8; r++) {
                for (c = 0; c < 8; c++) {
                    if (g[r] & (0x80 >> c)) {
                        Ui_Fill(x0 + k * 8 * sz + c * sz, y + r * sz, sz, sz, top, 256);
                    }
                }
            }
        }
        return;
    }
    m = coverage(font, px, s, &w, &h, &base, pad);
    if (m == NULL) {
        return;
    }
    if (align == UI_CENTER) { x -= (w - 2 * pad) / 2; }
    if (align == UI_RIGHT) { x -= w - 2 * pad; }
    x -= pad;
    y -= pad;
    if (ol > 0) { /* the outline: the letters' coverage spread over a disc of ol px */
        o = calloc((size_t)w * (size_t)h, 1);
        if (o != NULL) {
            for (j = 0; j < h; j++) {
                for (i = 0; i < w; i++) {
                    int best = 0, a, b;
                    for (b = -ol; b <= ol && best < 255; b++) {
                        for (a = -ol; a <= ol; a++) {
                            if (a * a + b * b <= ol * ol + ol && i + a >= 0 && i + a < w && j + b >= 0 && j + b < h) {
                                int v = m[(j + b) * w + i + a];
                                if (v > best) { best = v; }
                            }
                        }
                    }
                    o[j * w + i] = (unsigned char)best;
                }
            }
        }
    }
    if (shadow) {
        unsigned char *src = o != NULL ? o : m;
        for (j = 0; j < h; j++) {
            for (i = 0; i < w; i++) {
                put(x + i + 2, y + j + 2, 0xFF000000u, src[j * w + i] * 160 / 255);
            }
        }
    }
    if (o != NULL) {
        for (j = 0; j < h; j++) {
            for (i = 0; i < w; i++) {
                put(x + i, y + j, olc, o[j * w + i] * 256 / 255);
            }
        }
    }
    for (j = 0; j < h; j++) {
        float t = (float)(j - pad) / (float)(h - 2 * pad);
        uint32_t c = lerp(top, bottom, t < 0 ? 0 : t > 1 ? 1 : t);
        for (i = 0; i < w; i++) {
            put(x + i, y + j, c, m[j * w + i] * 256 / 255);
        }
    }
    free(o);
    free(m);
}

/* ---- the screen's frame: navy grid, cyan corners, orange side bars, the title (kept, drawn once) ---- */
static void line(int x0, int y0, int x1, int y1, int t, uint32_t c, int alpha) {
    if (x0 == x1) {
        Ui_Fill(x0 - t / 2, y0 < y1 ? y0 : y1, t, abs(y1 - y0) + 1, c, alpha);
    } else {
        Ui_Fill(x0 < x1 ? x0 : x1, y0 - t / 2, abs(x1 - x0) + 1, t, c, alpha);
    }
}

static void make_bg(void) {
    int x, y;
    for (y = 0; y < UI_H; y++) {
        uint32_t c = lerp(UI_RGB(8, 20, 44), UI_RGB(12, 32, 66), (float)y / UI_H);
        for (x = 0; x < UI_W; x++) {
            sT[y * UI_W + x] = c;
        }
    }
    for (x = 0; x < UI_W; x += 32) { /* the grid */
        Ui_Fill(x, 0, 1, UI_H, UI_RGB(40, 110, 170), 40);
    }
    for (y = 0; y < UI_H; y += 32) {
        Ui_Fill(0, y, UI_W, 1, UI_RGB(40, 110, 170), 40);
    }
    /* cyan corner brackets, double */
    line(10, 10, 110, 10, 4, UI_CYAN, 256); line(10, 10, 10, 90, 4, UI_CYAN, 256);
    line(22, 22, 70, 22, 2, UI_CYAN, 180); line(22, 22, 22, 60, 2, UI_CYAN, 180);
    line(UI_W - 110, 10, UI_W - 10, 10, 4, UI_CYAN, 256); line(UI_W - 10, 10, UI_W - 10, 90, 4, UI_CYAN, 256);
    line(UI_W - 70, 22, UI_W - 22, 22, 2, UI_CYAN, 180); line(UI_W - 22, 22, UI_W - 22, 60, 2, UI_CYAN, 180);
    line(10, UI_H - 90, 10, UI_H - 50, 4, UI_CYAN, 256);
    line(UI_W - 10, UI_H - 90, UI_W - 10, UI_H - 50, 4, UI_CYAN, 256);
    /* orange bars on the sides */
    Ui_Plate(0, 120, 12, 70, 0, UI_ORANGE, UI_ORANGE, 0, 0, 220);
    Ui_Plate(UI_W - 12, 120, 12, 70, 0, UI_ORANGE, UI_ORANGE, 0, 0, 220);
    Ui_Plate(0, 250, 8, 50, 0, UI_ORANGE, UI_ORANGE, 0, 0, 160);
    Ui_Plate(UI_W - 8, 250, 8, 50, 0, UI_ORANGE, UI_ORANGE, 0, 0, 160);
    /* the bar under it all */
    Ui_Plate(18, UI_H - 48, UI_W - 36, 38, 0, UI_RGB(6, 16, 36), UI_RGB(10, 26, 54), UI_ORANGE, 2, 256);
    line(30, UI_H - 6, 200, UI_H - 6, 3, UI_CYAN, 220);
    line(UI_W - 200, UI_H - 6, UI_W - 30, UI_H - 6, 3, UI_CYAN, 220);
    /* the title */
    Ui_Text(UI_FONT_TITLE, 74, UI_W / 2, 4, "DRAGON NET BATTLE", UI_CENTER, UI_RGB(255, 236, 140), UI_RGB(214, 140, 20),
            UI_RGB(70, 30, 0), 3, 1);
    memcpy(sBg, gUiPx, sizeof(sBg));
    sBgMade = 1;
}

/* the frame with the title and, under it, `sub` */
void Ui_Screen(const char *sub) {
    Ui_Init();
    if (!sBgMade) {
        make_bg();
    } else {
        memcpy(gUiPx, sBg, sizeof(sBg));
    }
    if (sub != NULL) {
        Ui_Text(UI_FONT_BOLD, 32, UI_W / 2, 74, sub, UI_CENTER, UI_WHITE, UI_RGB(220, 230, 245), UI_RGB(0, 10, 30), 2, 1);
    }
}

/* a button of the bar under it all: its round icon (A green, B red, other grey) and what it does; returns the x after */
int Ui_Button(int x, char key, const char *what) {
    uint32_t c = key == 'A' ? UI_RGB(60, 170, 70) : key == 'B' ? UI_RGB(200, 50, 50) : UI_RGB(110, 120, 140);
    char k[2] = {key, 0};
    int y = UI_H - 29;
    Ui_Circle(x + 13, y, 13, UI_RGB(20, 20, 20), 256);
    Ui_Circle(x + 13, y, 12, c, 256);
    Ui_Text(UI_FONT_BOLD, 20, x + 13, y - 13, k, UI_CENTER, UI_WHITE, UI_WHITE, 0, 0, 0);
    Ui_Text(UI_FONT_BOLD, 26, x + 32, y - 17, what, UI_LEFT, UI_WHITE, UI_RGB(220, 225, 235), 0, 0, 1);
    return x + 32 + Ui_TextW(UI_FONT_BOLD, 26, what) + 28;
}
/* the bar's buttons, centred: pairs of key and words, ending with 0 */
void Ui_Buttons(char k1, const char *w1, char k2, const char *w2, char k3, const char *w3) {
    int total = 0, x;
    if (k1) { total += 32 + Ui_TextW(UI_FONT_BOLD, 26, w1) + 28; }
    if (k2) { total += 32 + Ui_TextW(UI_FONT_BOLD, 26, w2) + 28; }
    if (k3) { total += 32 + Ui_TextW(UI_FONT_BOLD, 26, w3) + 28; }
    x = (UI_W - total + 28) / 2;
    if (k1) { x = Ui_Button(x, k1, w1); }
    if (k2) { x = Ui_Button(x, k2, w2); }
    if (k3) { x = Ui_Button(x, k3, w3); }
}

/* a menu plate tinted green or red (the rival's answer): its border and letters in that colour */
void Ui_ItemTint(int x, int y, int w, int h, const char *text, int chosen, int size, uint32_t tint) {
    if (chosen) {
        Ui_Plate(x - 3, y - 3, w + 6, h + 6, 14, tint, tint, tint, 0, 90);
        Ui_Plate(x, y, w, h, 14, UI_RGB(255, 184, 48), UI_RGB(222, 128, 12), tint, 3, 256);
        Ui_Text(UI_FONT_ITALIC, size, x + 7 + w / 2, y + (h - size) / 2 - 1, text, UI_CENTER, UI_RGB(30, 18, 0), UI_RGB(30, 18, 0), 0, 0, 0);
    } else {
        Ui_Plate(x, y, w, h, 14, UI_RGB(22, 62, 104), UI_RGB(12, 36, 70), tint, 3, 240);
        Ui_Text(UI_FONT_ITALIC, size, x + 7 + w / 2, y + (h - size) / 2 - 1, text, UI_CENTER, tint, tint, UI_RGB(0, 12, 34), 2, 0);
    }
}

/* a menu plate: chosen (gold, dark letters) or not (navy, cyan border, white letters) */
void Ui_Item(int x, int y, int w, int h, const char *text, int chosen, int size) {
    if (chosen) {
        Ui_Plate(x - 3, y - 3, w + 6, h + 6, 14, UI_RGB(255, 200, 80), UI_RGB(255, 160, 40), UI_RGB(255, 220, 120), 0, 70);
        Ui_Plate(x, y, w, h, 14, UI_RGB(255, 184, 48), UI_RGB(222, 128, 12), UI_RGB(255, 226, 140), 2, 256);
        Ui_Text(UI_FONT_ITALIC, size, x + 7 + w / 2, y + (h - size) / 2 - 1, text, UI_CENTER, UI_RGB(30, 18, 0), UI_RGB(30, 18, 0), 0, 0, 0);
    } else {
        Ui_Plate(x, y, w, h, 14, UI_RGB(22, 62, 104), UI_RGB(12, 36, 70), UI_RGB(40, 190, 230), 2, 240);
        Ui_Text(UI_FONT_ITALIC, size, x + 7 + w / 2, y + (h - size) / 2 - 1, text, UI_CENTER, UI_WHITE, UI_RGB(215, 228, 245), UI_RGB(0, 12, 34), 2, 0);
    }
}

/* a panel for content: dark, cyan border */
void Ui_Panel(int x, int y, int w, int h) {
    Ui_Plate(x, y, w, h, 10, UI_RGB(10, 30, 60), UI_RGB(6, 20, 44), UI_RGB(40, 190, 230), 2, 235);
}

/* the signal icon: a mast and two waves on each side */
void Ui_Signal(int x, int y, uint32_t c) {
    int k, a;
    Ui_Fill(x - 1, y + 2, 3, 14, c, 256);
    Ui_Circle(x, y, 3, c, 256);
    for (k = 1; k <= 2; k++) {
        float r = 5.0f * k + 2.0f;
        for (a = -45; a <= 45; a++) {
            float t = a * 3.14159f / 180.0f;
            int dx = (int)(r * cosf(t) + 0.5f), dy = (int)(r * sinf(t) + 0.5f);
            put(x + dx, y + dy, c, 256);
            put(x + dx + 1, y + dy, c, 140);
            put(x - dx, y + dy, c, 256);
            put(x - dx - 1, y + dy, c, 140);
        }
    }
}
