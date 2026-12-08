/*
 * Android: the start's own screen (test builds), before the game takes the window: what the start found (the storage
 * permission, the game's folder, the disc) and the end of the last run's log.txt and crash.txt, so that what went
 * wrong is seen on the TV itself, with no file manager. Shown for a few seconds (A / OK: on at once); without the
 * disc it stays, looking again every second (a USB drive put in meanwhile is found).
 * Drawn with the PSP SDK's 8 x 8 font into a 640 x 360 picture, on a context of its own, let go of before the game.
 */
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "r36s_font.h"

#define TW 640
#define TH 360
#define COLS (TW / 8)
#define ROWS 38

static uint32_t sPx[TW * TH];
static char sLines[ROWS][COLS + 1];
static uint32_t sCol[ROWS];
static int sN;

void AndroidBoot_Clear(void) { sN = 0; }
void AndroidBoot_Line(uint32_t col, const char *fmt, ...) {
    char b[1024], *p = b;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    do { /* (wrapped at the screen's width) */
        int n = (int)strcspn(p, "\n");
        if (n > COLS) {
            n = COLS;
        }
        if (sN == ROWS) {
            memmove(sLines[0], sLines[1], sizeof(sLines[0]) * (ROWS - 1));
            memmove(&sCol[0], &sCol[1], sizeof(sCol[0]) * (ROWS - 1));
            sN--;
        }
        memcpy(sLines[sN], p, (size_t)n);
        sLines[sN][n] = 0;
        sCol[sN++] = col;
        p += n;
        if (*p == '\n') {
            p++;
        }
    } while (*p);
}
/* the last lines of a file */
void AndroidBoot_Tail(const char *path, int lines, uint32_t col) {
    static char buf[16384];
    FILE *f = fopen(path, "rb");
    long size, from;
    size_t n;
    int k;
    char *p;
    if (f == NULL) {
        return;
    }
    fseek(f, 0, SEEK_END);
    size = ftell(f);
    from = size > (long)sizeof(buf) - 1 ? size - (long)sizeof(buf) + 1 : 0;
    fseek(f, from, SEEK_SET);
    n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = 0;
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) {
        buf[--n] = 0;
    }
    for (p = buf + n, k = 0; p > buf; p--) {
        if (p[-1] == '\n' && ++k == lines) {
            break;
        }
    }
    for (char *l = p; *l;) {
        char *e = strchr(l, '\n');
        if (e != NULL) {
            *e = 0;
        }
        if (strlen(l) > 0) {
            AndroidBoot_Line(col, "%s", l);
        }
        if (e == NULL) {
            break;
        }
        l = e + 1;
    }
}

static const char kVs[] = "#version 300 es\nin vec2 p; out vec2 t; void main(){ t = vec2(p.x*0.5+0.5, 0.5-p.y*0.5); gl_Position = vec4(p,0.,1.); }";
static const char kFs[] = "#version 300 es\nprecision mediump float; in vec2 t; uniform sampler2D s; out vec4 o; void main(){ o = texture(s,t); }";
static GLuint shader(GLenum kind, const char *src) {
    GLuint s = glCreateShader(kind);
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    return s;
}
/* (the start's thread, its context current on the window's surface) the lines on the screen */
void AndroidBoot_Draw(int w, int h) {
    static GLuint prog, tex;
    static const float q[8] = {-1, -1, 1, -1, -1, 1, 1, 1};
    int i, y;
    if (prog == 0) {
        prog = glCreateProgram();
        glAttachShader(prog, shader(GL_VERTEX_SHADER, kVs));
        glAttachShader(prog, shader(GL_FRAGMENT_SHADER, kFs));
        glBindAttribLocation(prog, 0, "p");
        glLinkProgram(prog);
        glGenTextures(1, &tex);
    }
    for (i = 0; i < TW * TH; i++) {
        sPx[i] = 0xFF301808u;
    }
    for (i = 0, y = 2; i < sN; i++, y += 9) {
        const char *s = sLines[i];
        int x = 4;
        for (; *s && x + 8 <= TW; s++, x += 8) {
            const unsigned char *g = &kR36Font[(unsigned char)*s * 8];
            int r, k;
            for (r = 0; r < 8; r++) {
                for (k = 0; k < 8; k++) {
                    if (g[r] & (0x80 >> k)) {
                        sPx[(y + r) * TW + x + k] = sCol[i];
                    }
                }
            }
        }
    }
    glViewport(0, 0, w, h);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glUseProgram(prog);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, TW, TH, 0, GL_RGBA, GL_UNSIGNED_BYTE, sPx);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, q);
    glEnableVertexAttribArray(0);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}
void AndroidBoot_Done(void) {
    /* (the GL objects go with the context) */
}
