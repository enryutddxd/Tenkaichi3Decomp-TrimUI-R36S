/*
 * Android (TV boxes, TVs, phones): the game as the library of a NativeActivity (no Java code of its own).
 *
 * The R36S's layer (port/r36s/shim) runs on SDL2; on Android this file is the part of SDL2 it uses:
 *   - the window: EGL on the activity's ANativeWindow (OpenGL ES 3). The picture's buffers are 720 lines high at
 *     most (the TV's own scaler does the rest: a 4K screen is not drawn at 4K). When the app goes to the background
 *     its window is taken away: whoever puts pictures on the screen (Android_EglSwap) lets go of it and waits there
 *     for the next one, so the game stands still meanwhile, and goes on where it was;
 *   - the controller: every key and stick of every device (a gamepad, the TV's remote, a keyboard) as one SDL game
 *     controller: the remote's OK is the cross (A), its BACK the circle (B), MENU is START;
 *   - the sound: SDL2's queue (SDL_QueueAudio) on an AAudio stream.
 * And the start: the storage permission asked for, the game's folder chosen (/sdcard/BT3, the disc there or on a USB
 * drive's BT3 folder), the fonts of Dragon Net Battle copied out of the APK, then the game's main on a thread of its
 * own (16 MB of stack, as a Linux program's main).
 */
#include <android/asset_manager.h>
#include <android/input.h>
#include <android/keycodes.h>
#include <android/log.h>
#include <android/looper.h>
#include <android/native_activity.h>
#include <android/native_window.h>
#include <android/window.h>
#include <aaudio/AAudio.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <jni.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#define SDL_MAIN_HANDLED /* (else SDL_main.h makes main SDL_main on Android: the game's main never called) */
#include <SDL2/SDL.h>

/* (to Android's log, and to stderr: start.txt in the game's folder until the game's own err.txt takes over) */
#define LOG(...) (__android_log_print(ANDROID_LOG_INFO, "BT3", __VA_ARGS__), fprintf(stderr, "android: " __VA_ARGS__), fputc('\n', stderr), fflush(stderr))

static ANativeActivity *gAct;
static pthread_mutex_t gLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t gCond = PTHREAD_COND_INITIALIZER;
static ANativeWindow *gWin; /* the activity's window, NULL while it has none */
static int gWinGone;        /* the window is being taken away: its surface to be let go of */
static int gWinGen, gSurfGen; /* (each window a number: a surface left on an earlier one is made anew) */
static int gFocus;
static unsigned long long gFocusSince;
static char gHome[512], gDataPath[512];
static int gBootDone; /* (the game started) */
static volatile int sSwaps; /* (pictures put on the screen since) */

static unsigned long long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000ull + (unsigned long long)ts.tv_nsec / 1000000ull;
}

/* ================================================================ errors, hints, time */
static char sErr[256];
const char *SDL_GetError(void) { return sErr; }
void SDL_ClearError(void) { sErr[0] = 0; }
static void set_err(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(sErr, sizeof(sErr), fmt, ap);
    va_end(ap);
    LOG("%s", sErr);
}
int SDL_InitSubSystem(Uint32 flags) { LOG("SDL_InitSubSystem 0x%x", (unsigned)flags); return 0; }
SDL_bool SDL_SetHint(const char *name, const char *value) { (void)name; (void)value; return SDL_TRUE; }
void SDL_Delay(Uint32 ms) { usleep((useconds_t)ms * 1000u); }
int SDL_ShowCursor(int toggle) { (void)toggle; return 0; }
int SDL_strcasecmp(const char *a, const char *b) { return strcasecmp(a, b); }

/* ================================================================ the window: EGL */
static EGLDisplay gDpy = EGL_NO_DISPLAY;
static EGLConfig gCfg;
static EGLSurface gSurf = EGL_NO_SURFACE;
static EGLContext gCtx = EGL_NO_CONTEXT;
static EGLint gFormat;
static int gBufW, gBufH, gSwapInterval = 1;
static void *gGles;

static void wait_window(void) {
    pthread_mutex_lock(&gLock);
    while (gWin == NULL || gWinGone) {
        pthread_cond_wait(&gCond, &gLock);
    }
    if (gBufW == 0) { /* (the picture's buffers: the window's shape, 720 lines at most; bt3.txt cannot change it, BT3_SCREEN_H can) */
        int w = ANativeWindow_getWidth(gWin), h = ANativeWindow_getHeight(gWin), mh = 720;
        const char *e = getenv("BT3_SCREEN_H");
        if (e != NULL && atoi(e) >= 240) {
            mh = atoi(e);
        }
        if (w < h) { /* (a phone held upright at start: the landscape the activity asks for is coming) */
            int t = w;
            w = h;
            h = t;
        }
        if (h > mh) {
            w = (int)((long long)w * mh / h) & ~1;
            h = mh;
        }
        gBufW = w;
        gBufH = h;
        LOG("window %d x %d, pictures in buffers of %d x %d", ANativeWindow_getWidth(gWin), ANativeWindow_getHeight(gWin), gBufW, gBufH);
    }
    pthread_mutex_unlock(&gLock);
}
static int egl_up(void) {
    static const EGLint kCfg[] = {EGL_RENDERABLE_TYPE, 0x40 /* EGL_OPENGL_ES3_BIT */, EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RED_SIZE, 8,
                                  EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 0, EGL_DEPTH_SIZE, 0, EGL_STENCIL_SIZE, 0, EGL_NONE};
    EGLConfig cfgs[64];
    EGLint n = 0, i;
    if (gDpy != EGL_NO_DISPLAY) {
        return 1;
    }
    gDpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (gDpy == EGL_NO_DISPLAY || !eglInitialize(gDpy, NULL, NULL)) {
        set_err("EGL: no display (0x%x)", eglGetError());
        gDpy = EGL_NO_DISPLAY;
        return 0;
    }
    if (!eglChooseConfig(gDpy, kCfg, cfgs, 64, &n) || n == 0) {
        set_err("EGL: no configuration for OpenGL ES 3 (0x%x)", eglGetError());
        return 0;
    }
    gCfg = cfgs[0];
    for (i = 0; i < n; i++) { /* (exactly 8 bits a colour and no alpha, if there is one: else the first) */
        EGLint r, g, b, a;
        eglGetConfigAttrib(gDpy, cfgs[i], EGL_RED_SIZE, &r);
        eglGetConfigAttrib(gDpy, cfgs[i], EGL_GREEN_SIZE, &g);
        eglGetConfigAttrib(gDpy, cfgs[i], EGL_BLUE_SIZE, &b);
        eglGetConfigAttrib(gDpy, cfgs[i], EGL_ALPHA_SIZE, &a);
        if (r == 8 && g == 8 && b == 8 && a == 0) {
            gCfg = cfgs[i];
            break;
        }
    }
    eglGetConfigAttrib(gDpy, gCfg, EGL_NATIVE_VISUAL_ID, &gFormat);
    return 1;
}
/* (with gLock held) a surface on the window */
static int surf_make(void) {
    if (gSurf != EGL_NO_SURFACE) {
        return 1;
    }
    ANativeWindow_setBuffersGeometry(gWin, gBufW, gBufH, gFormat);
    gSurf = eglCreateWindowSurface(gDpy, gCfg, (EGLNativeWindowType)gWin, NULL);
    gSurfGen = gWinGen;
    if (gSurf == EGL_NO_SURFACE) {
        set_err("EGL: no surface on the window (0x%x)", eglGetError());
        return 0;
    }
    return 1;
}
/* Puts the picture on the screen, from whichever thread has the window's surface (the present thread of r36s_gl.c,
   which calls this in place of eglSwapBuffers). The window taken away: the surface let go of, and this thread waits
   for the next window, then makes the new surface current with its own context and goes on. */
unsigned Android_EglSwap(void *dpy, void *surf) {
    EGLContext c = eglGetCurrentContext();
    EGLSurface s;
    static int swaps;
    if (gBootDone) {
        sSwaps++;
    }
    if (swaps < 3 && gBootDone) {
        swaps++;
        LOG("picture %d put on the screen", swaps);
    }
    (void)dpy;
    (void)surf;
    pthread_mutex_lock(&gLock);
    if ((gWinGone || gSurfGen != gWinGen) && gSurf != EGL_NO_SURFACE) {
        eglMakeCurrent(gDpy, EGL_NO_SURFACE, EGL_NO_SURFACE, c);
        eglDestroySurface(gDpy, gSurf);
        gSurf = EGL_NO_SURFACE;
        pthread_cond_broadcast(&gCond);
        LOG("the window let go of (the app in the background)");
    }
    while (gWin == NULL || gWinGone) {
        pthread_cond_wait(&gCond, &gLock);
    }
    if (gSurf == EGL_NO_SURFACE && !surf_make()) {
        pthread_mutex_unlock(&gLock);
        return 0;
    }
    s = gSurf;
    if (eglGetCurrentSurface(EGL_DRAW) != s) {
        eglMakeCurrent(gDpy, s, s, c);
        eglSwapInterval(gDpy, gSwapInterval);
        LOG("the window's surface current on this thread");
    }
    pthread_mutex_unlock(&gLock);
    return eglSwapBuffers(gDpy, s);
}
/* (the game's thread, at each of its blanks: port/vita/vita_main.c Vita_VBlank) the app in the background: wait */
void Android_Foreground(void) {
    if (gWin != NULL && !gWinGone) {
        return;
    }
    {   /* (the GL context let go of while it waits: taken again at its next GL call, r36s_gl.c) */
        extern void R36_GlRelease(void);
        R36_GlRelease();
    }
    pthread_mutex_lock(&gLock);
    if (gWin == NULL || gWinGone) {
        LOG("the game paused (the app in the background)");
        while (gWin == NULL || gWinGone) {
            pthread_cond_wait(&gCond, &gLock);
        }
        LOG("the game goes on");
    }
    pthread_mutex_unlock(&gLock);
}
int SDL_GetCurrentDisplayMode(int display, SDL_DisplayMode *mode) {
    (void)display;
    wait_window();
    memset(mode, 0, sizeof(*mode));
    mode->format = SDL_PIXELFORMAT_RGB888;
    mode->w = gBufW;
    mode->h = gBufH;
    mode->refresh_rate = 60;
    return 0;
}
const char *SDL_GetCurrentVideoDriver(void) { return "android"; }
int SDL_GL_SetAttribute(SDL_GLattr attr, int value) { (void)attr; (void)value; return 0; }
SDL_Window *SDL_CreateWindow(const char *title, int x, int y, int w, int h, Uint32 flags) {
    static int one;
    (void)title; (void)x; (void)y; (void)w; (void)h; (void)flags;
    wait_window();
    if (!egl_up()) {
        return NULL;
    }
    pthread_mutex_lock(&gLock);
    if (!surf_make()) {
        pthread_mutex_unlock(&gLock);
        return NULL;
    }
    pthread_mutex_unlock(&gLock);
    LOG("the window: %d x %d", gBufW, gBufH);
    return (SDL_Window *)&one;
}
SDL_GLContext SDL_GL_CreateContext(SDL_Window *win) {
    static const EGLint kCtx[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    (void)win;
    gCtx = eglCreateContext(gDpy, gCfg, EGL_NO_CONTEXT, kCtx);
    if (gCtx == EGL_NO_CONTEXT) {
        set_err("EGL: no OpenGL ES 3 context (0x%x)", eglGetError());
        return NULL;
    }
    pthread_mutex_lock(&gLock);
    if (!eglMakeCurrent(gDpy, gSurf, gSurf, gCtx)) {
        set_err("EGL: context not made current (0x%x)", eglGetError());
    }
    pthread_mutex_unlock(&gLock);
    LOG("the GL context made");
    return (SDL_GLContext)gCtx;
}
int SDL_GL_MakeCurrent(SDL_Window *win, SDL_GLContext ctx) {
    int ok;
    (void)win;
    pthread_mutex_lock(&gLock);
    ok = ctx != NULL ? eglMakeCurrent(gDpy, gSurf, gSurf, (EGLContext)ctx) : eglMakeCurrent(gDpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    pthread_mutex_unlock(&gLock);
    if (!ok) {
        set_err("EGL: eglMakeCurrent 0x%x", eglGetError());
        return -1;
    }
    return 0;
}
void SDL_GL_SwapWindow(SDL_Window *win) {
    (void)win;
    Android_EglSwap(gDpy, gSurf);
}
int SDL_GL_SetSwapInterval(int interval) {
    gSwapInterval = interval;
    return eglSwapInterval(gDpy, interval) ? 0 : -1;
}
void SDL_GL_GetDrawableSize(SDL_Window *win, int *w, int *h) {
    (void)win;
    *w = gBufW;
    *h = gBufH;
}
void *SDL_GL_GetProcAddress(const char *proc) {
    void *p;
    if (gGles == NULL) {
        gGles = dlopen("libGLESv3.so", RTLD_NOW);
        if (gGles == NULL) {
            gGles = dlopen("libGLESv2.so", RTLD_NOW);
        }
    }
    p = gGles != NULL ? dlsym(gGles, proc) : NULL;
    return p != NULL ? p : (void *)eglGetProcAddress(proc);
}

/* ================================================================ the controller */
static volatile unsigned gKeys;  /* SDL_CONTROLLER_BUTTON_* bits, from keys */
static volatile unsigned gHat;   /* the d-pad's bits from a hat (AXIS_HAT_X/Y) */
static volatile Sint16 gAxes[SDL_CONTROLLER_AXIS_MAX];
static volatile Sint16 gKeyTrig[2]; /* L2 / R2 as keys */
static int key_button(int32_t k) {
    switch (k) {
    case AKEYCODE_BUTTON_A: case AKEYCODE_DPAD_CENTER: case AKEYCODE_ENTER: case AKEYCODE_NUMPAD_ENTER: case AKEYCODE_SPACE: return SDL_CONTROLLER_BUTTON_A;
    case AKEYCODE_BUTTON_B: case AKEYCODE_BACK: case AKEYCODE_ESCAPE: case AKEYCODE_DEL: return SDL_CONTROLLER_BUTTON_B;
    case AKEYCODE_BUTTON_X: case AKEYCODE_X: return SDL_CONTROLLER_BUTTON_X;
    case AKEYCODE_BUTTON_Y: case AKEYCODE_Y: return SDL_CONTROLLER_BUTTON_Y;
    case AKEYCODE_BUTTON_L1: case AKEYCODE_Q: case AKEYCODE_PAGE_UP: return SDL_CONTROLLER_BUTTON_LEFTSHOULDER;
    case AKEYCODE_BUTTON_R1: case AKEYCODE_E: case AKEYCODE_PAGE_DOWN: return SDL_CONTROLLER_BUTTON_RIGHTSHOULDER;
    case AKEYCODE_BUTTON_THUMBL: return SDL_CONTROLLER_BUTTON_LEFTSTICK;
    case AKEYCODE_BUTTON_THUMBR: return SDL_CONTROLLER_BUTTON_RIGHTSTICK;
    case AKEYCODE_BUTTON_START: case AKEYCODE_MENU: case AKEYCODE_MEDIA_PLAY_PAUSE: case AKEYCODE_MEDIA_PLAY: return SDL_CONTROLLER_BUTTON_START;
    case AKEYCODE_BUTTON_SELECT: case AKEYCODE_TAB: return SDL_CONTROLLER_BUTTON_BACK;
    case AKEYCODE_BUTTON_MODE: return SDL_CONTROLLER_BUTTON_GUIDE;
    case AKEYCODE_DPAD_UP: return SDL_CONTROLLER_BUTTON_DPAD_UP;
    case AKEYCODE_DPAD_DOWN: return SDL_CONTROLLER_BUTTON_DPAD_DOWN;
    case AKEYCODE_DPAD_LEFT: return SDL_CONTROLLER_BUTTON_DPAD_LEFT;
    case AKEYCODE_DPAD_RIGHT: return SDL_CONTROLLER_BUTTON_DPAD_RIGHT;
    case AKEYCODE_BUTTON_L2: return 100;
    case AKEYCODE_BUTTON_R2: return 101;
    default: return -1;
    }
}
static Sint16 ax16(float v) {
    int x = (int)(v * 32767.0f);
    return (Sint16)(x < -32768 ? -32768 : x > 32767 ? 32767 : x);
}
static int on_input(AInputEvent *ev) {
    int type = AInputEvent_getType(ev);
    if (type == AINPUT_EVENT_TYPE_KEY) {
        int32_t k = AKeyEvent_getKeyCode(ev), a = AKeyEvent_getAction(ev);
        int b = key_button(k);
        if (b < 0) {
            return 0; /* (volume, home, power...: the system's) */
        }
        if (a == AKEY_EVENT_ACTION_MULTIPLE) {
            return 1;
        }
        if (b >= 100) {
            gKeyTrig[b - 100] = a == AKEY_EVENT_ACTION_DOWN ? 32767 : 0;
        } else if (a == AKEY_EVENT_ACTION_DOWN) {
            __atomic_or_fetch(&gKeys, 1u << b, __ATOMIC_RELAXED);
        } else {
            __atomic_and_fetch(&gKeys, ~(1u << b), __ATOMIC_RELAXED);
        }
        return 1;
    }
    if (type == AINPUT_EVENT_TYPE_MOTION) {
        int32_t src = AInputEvent_getSource(ev);
        if ((src & AINPUT_SOURCE_CLASS_JOYSTICK) && AMotionEvent_getAction(ev) == AMOTION_EVENT_ACTION_MOVE) {
#define A(n) AMotionEvent_getAxisValue(ev, AMOTION_EVENT_AXIS_##n, 0)
            float hx = A(HAT_X), hy = A(HAT_Y), rx = A(Z), ry = A(RZ), lt = A(LTRIGGER), rt = A(RTRIGGER);
            unsigned h = 0;
            if (rx == 0.0f && ry == 0.0f) { /* (some pads give the right stick as RX / RY) */
                rx = A(RX);
                ry = A(RY);
            }
            if (A(BRAKE) > lt) { lt = A(BRAKE); }
            if (A(GAS) > rt) { rt = A(GAS); }
            gAxes[SDL_CONTROLLER_AXIS_LEFTX] = ax16(A(X));
            gAxes[SDL_CONTROLLER_AXIS_LEFTY] = ax16(A(Y));
            gAxes[SDL_CONTROLLER_AXIS_RIGHTX] = ax16(rx);
            gAxes[SDL_CONTROLLER_AXIS_RIGHTY] = ax16(ry);
            gAxes[SDL_CONTROLLER_AXIS_TRIGGERLEFT] = ax16(lt);
            gAxes[SDL_CONTROLLER_AXIS_TRIGGERRIGHT] = ax16(rt);
#undef A
            if (hx < -0.5f) { h |= 1u << SDL_CONTROLLER_BUTTON_DPAD_LEFT; }
            if (hx > 0.5f) { h |= 1u << SDL_CONTROLLER_BUTTON_DPAD_RIGHT; }
            if (hy < -0.5f) { h |= 1u << SDL_CONTROLLER_BUTTON_DPAD_UP; }
            if (hy > 0.5f) { h |= 1u << SDL_CONTROLLER_BUTTON_DPAD_DOWN; }
            gHat = h;
            return 1;
        }
    }
    return 0;
}
static int sOne;
int SDL_NumJoysticks(void) { return 1; }
SDL_bool SDL_IsGameController(int i) { return i == 0 ? SDL_TRUE : SDL_FALSE; }
SDL_GameController *SDL_GameControllerOpen(int i) { return i == 0 ? (SDL_GameController *)&sOne : NULL; }
void SDL_GameControllerClose(SDL_GameController *gc) { (void)gc; }
SDL_bool SDL_GameControllerGetAttached(SDL_GameController *gc) { (void)gc; return SDL_TRUE; }
const char *SDL_GameControllerName(SDL_GameController *gc) { (void)gc; return "Android (every controller, the remote, the keyboard)"; }
void SDL_GameControllerUpdate(void) {}
int SDL_GameControllerEventState(int s) { (void)s; return 0; }
Uint8 SDL_GameControllerGetButton(SDL_GameController *gc, SDL_GameControllerButton b) {
    (void)gc;
    return b >= 0 && b < 32 ? (Uint8)(((gKeys | gHat) >> b) & 1u) : 0;
}
Sint16 SDL_GameControllerGetAxis(SDL_GameController *gc, SDL_GameControllerAxis a) {
    (void)gc;
    if (a == SDL_CONTROLLER_AXIS_TRIGGERLEFT || a == SDL_CONTROLLER_AXIS_TRIGGERRIGHT) {
        Sint16 k = gKeyTrig[a - SDL_CONTROLLER_AXIS_TRIGGERLEFT], v = gAxes[a];
        return k > v ? k : v;
    }
    return a >= 0 && a < SDL_CONTROLLER_AXIS_MAX ? gAxes[a] : 0;
}
SDL_RWops *SDL_RWFromFile(const char *file, const char *mode) { (void)file; (void)mode; return NULL; }
int SDL_GameControllerAddMappingsFromRW(SDL_RWops *rw, int freerw) { (void)rw; (void)freerw; return 0; }
int SDL_JoystickEventState(int s) { (void)s; return 0; }
SDL_Joystick *SDL_JoystickOpen(int i) { (void)i; return NULL; }
void SDL_JoystickClose(SDL_Joystick *j) { (void)j; }
SDL_bool SDL_JoystickGetAttached(SDL_Joystick *j) { (void)j; return SDL_FALSE; }
const char *SDL_JoystickName(SDL_Joystick *j) { (void)j; return ""; }
int SDL_JoystickNumButtons(SDL_Joystick *j) { (void)j; return 0; }
int SDL_JoystickNumAxes(SDL_Joystick *j) { (void)j; return 0; }
int SDL_JoystickNumHats(SDL_Joystick *j) { (void)j; return 0; }
Uint8 SDL_JoystickGetButton(SDL_Joystick *j, int b) { (void)j; (void)b; return 0; }
Sint16 SDL_JoystickGetAxis(SDL_Joystick *j, int a) { (void)j; (void)a; return 0; }
Uint8 SDL_JoystickGetHat(SDL_Joystick *j, int h) { (void)j; (void)h; return 0; }

/* the activity's input queue, on a thread of its own (attached and detached there, the activity's thread waits) */
static int gInPipe[2];
static AInputQueue *gQueue, *gQueueNew;
static int gQueueCmd, gQueueAck; /* 1: attach gQueueNew, 2: detach gQueue */
static int in_queue_cb(int fd, int events, void *data) {
    AInputEvent *ev = NULL;
    (void)fd; (void)events; (void)data;
    while (gQueue != NULL && AInputQueue_getEvent(gQueue, &ev) >= 0) {
        if (AInputQueue_preDispatchEvent(gQueue, ev)) {
            continue;
        }
        AInputQueue_finishEvent(gQueue, ev, on_input(ev));
    }
    return 1;
}
static int in_cmd_cb(int fd, int events, void *data) {
    char c;
    (void)events; (void)data;
    if (read(fd, &c, 1) != 1) {
        return 1;
    }
    pthread_mutex_lock(&gLock);
    if (gQueueCmd == 2 && gQueue != NULL) {
        AInputQueue_detachLooper(gQueue);
        gQueue = NULL;
    } else if (gQueueCmd == 1) {
        if (gQueue != NULL) {
            AInputQueue_detachLooper(gQueue);
        }
        gQueue = gQueueNew;
        AInputQueue_attachLooper(gQueue, ALooper_forThread(), 2, in_queue_cb, NULL);
    }
    gQueueCmd = 0;
    gQueueAck++;
    pthread_cond_broadcast(&gCond);
    pthread_mutex_unlock(&gLock);
    return 1;
}
static void *input_thread(void *arg) {
    ALooper *l = ALooper_prepare(0);
    (void)arg;
    ALooper_addFd(l, gInPipe[0], 1, ALOOPER_EVENT_INPUT, in_cmd_cb, NULL);
    for (;;) {
        ALooper_pollOnce(-1, NULL, NULL, NULL);
    }
    return NULL;
}
static void queue_cmd(int cmd, AInputQueue *q) {
    int ack;
    char c = 1;
    pthread_mutex_lock(&gLock);
    gQueueCmd = cmd;
    gQueueNew = q;
    ack = gQueueAck;
    pthread_mutex_unlock(&gLock);
    if (write(gInPipe[1], &c, 1) != 1) {
        return;
    }
    pthread_mutex_lock(&gLock);
    while (gQueueAck == ack) {
        pthread_cond_wait(&gCond, &gLock);
    }
    pthread_mutex_unlock(&gLock);
}

/* ================================================================ sound: SDL2's queue on AAudio */
#define RING (1u << 18)
static unsigned char sRing[RING];
static volatile unsigned sRd, sWr; /* (bytes, free-running) */
static AAudioStream *sStream;
static int sRate = 48000, sChans = 2, sPlaying, sPausedBg;
static pthread_mutex_t sAuLock = PTHREAD_MUTEX_INITIALIZER;
static aaudio_data_callback_result_t au_data(AAudioStream *s, void *user, void *audio, int32_t frames) {
    unsigned want = (unsigned)frames * (unsigned)sChans * 2u, have = __atomic_load_n(&sWr, __ATOMIC_ACQUIRE) - sRd, n = want < have ? want : have, i;
    unsigned char *out = (unsigned char *)audio;
    (void)s; (void)user;
    for (i = 0; i < n; i++) {
        out[i] = sRing[(sRd + i) & (RING - 1)];
    }
    if (n < want) {
        memset(out + n, 0, want - n);
    }
    __atomic_store_n(&sRd, sRd + n, __ATOMIC_RELEASE);
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}
static void au_error(AAudioStream *s, void *user, aaudio_result_t err);
static int au_open(void) {
    AAudioStreamBuilder *b = NULL;
    aaudio_result_t r = AAudio_createStreamBuilder(&b);
    if (r != AAUDIO_OK) {
        set_err("AAudio: %s", AAudio_convertResultToText(r));
        return 0;
    }
    AAudioStreamBuilder_setDirection(b, AAUDIO_DIRECTION_OUTPUT);
    AAudioStreamBuilder_setSampleRate(b, sRate);
    AAudioStreamBuilder_setChannelCount(b, sChans);
    AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
    AAudioStreamBuilder_setSharingMode(b, AAUDIO_SHARING_MODE_SHARED);
    AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    AAudioStreamBuilder_setDataCallback(b, au_data, NULL);
    AAudioStreamBuilder_setErrorCallback(b, au_error, NULL);
    r = AAudioStreamBuilder_openStream(b, &sStream);
    AAudioStreamBuilder_delete(b);
    if (r != AAUDIO_OK) {
        set_err("AAudio: no stream: %s", AAudio_convertResultToText(r));
        sStream = NULL;
        return 0;
    }
    LOG("sound: AAudio, %d Hz, %d channels, bursts of %d frames", AAudioStream_getSampleRate(sStream), AAudioStream_getChannelCount(sStream),
        AAudioStream_getFramesPerBurst(sStream));
    return 1;
}
static void *au_reopen(void *arg) { /* (the device gone, an HDMI or Bluetooth change: the stream made again, off the callback's thread) */
    (void)arg;
    usleep(200000);
    pthread_mutex_lock(&sAuLock);
    if (sStream != NULL) {
        AAudioStream_close(sStream);
        sStream = NULL;
    }
    if (au_open() && sPlaying && !sPausedBg) {
        AAudioStream_requestStart(sStream);
    }
    pthread_mutex_unlock(&sAuLock);
    return NULL;
}
static void au_error(AAudioStream *s, void *user, aaudio_result_t err) {
    pthread_t t;
    (void)s; (void)user;
    LOG("sound: stream error %s: opened again", AAudio_convertResultToText(err));
    if (pthread_create(&t, NULL, au_reopen, NULL) == 0) {
        pthread_detach(t);
    }
}
static void au_bg(int bg) { /* (the activity paused / resumed) */
    pthread_mutex_lock(&sAuLock);
    sPausedBg = bg;
    if (sStream != NULL && sPlaying) {
        if (bg) {
            AAudioStream_requestPause(sStream);
        } else {
            AAudioStream_requestStart(sStream);
        }
    }
    pthread_mutex_unlock(&sAuLock);
}
SDL_AudioDeviceID SDL_OpenAudioDevice(const char *device, int iscapture, const SDL_AudioSpec *want, SDL_AudioSpec *have, int allowed) {
    int ok;
    (void)device; (void)iscapture; (void)allowed;
    pthread_mutex_lock(&sAuLock);
    sRate = want->freq;
    sChans = want->channels;
    sRd = sWr = 0;
    ok = sStream != NULL || au_open();
    pthread_mutex_unlock(&sAuLock);
    LOG("sound device: %s", ok ? "open" : sErr);
    if (!ok) {
        return 0;
    }
    if (have != NULL) {
        *have = *want;
    }
    return 1;
}
void SDL_PauseAudioDevice(SDL_AudioDeviceID dev, int pause_on) {
    (void)dev;
    pthread_mutex_lock(&sAuLock);
    sPlaying = !pause_on;
    if (sStream != NULL && !sPausedBg) {
        if (pause_on) {
            AAudioStream_requestPause(sStream);
        } else {
            AAudioStream_requestStart(sStream);
        }
    }
    pthread_mutex_unlock(&sAuLock);
}
void SDL_CloseAudioDevice(SDL_AudioDeviceID dev) {
    (void)dev;
    pthread_mutex_lock(&sAuLock);
    if (sStream != NULL) {
        AAudioStream_close(sStream);
        sStream = NULL;
    }
    sPlaying = 0;
    pthread_mutex_unlock(&sAuLock);
}
int SDL_QueueAudio(SDL_AudioDeviceID dev, const void *data, Uint32 len) {
    const unsigned char *p = (const unsigned char *)data;
    unsigned w = sWr, i;
    (void)dev;
    while (RING - (w - __atomic_load_n(&sRd, __ATOMIC_ACQUIRE)) < len) { /* (full: the device behind, or paused) */
        usleep(2000);
    }
    for (i = 0; i < len; i++) {
        sRing[(w + i) & (RING - 1)] = p[i];
    }
    __atomic_store_n(&sWr, w + len, __ATOMIC_RELEASE);
    return 0;
}
Uint32 SDL_GetQueuedAudioSize(SDL_AudioDeviceID dev) {
    (void)dev;
    return __atomic_load_n(&sWr, __ATOMIC_ACQUIRE) - __atomic_load_n(&sRd, __ATOMIC_ACQUIRE);
}
const char *SDL_GetCurrentAudioDriver(void) { return "aaudio"; }

/* ================================================================ thread-local variables (emulated: Android 8 has no ELF TLS) */
typedef struct { size_t size, align; union { uintptr_t index; void *address; } object; void *value; } EmuTlsControl;
typedef struct { uintptr_t n; void *p[]; } EmuTlsArray;
static pthread_key_t sEmuKey;
static pthread_once_t sEmuOnce = PTHREAD_ONCE_INIT;
static pthread_mutex_t sEmuLock = PTHREAD_MUTEX_INITIALIZER;
static uintptr_t sEmuCount;
static void emu_free(void *p) {
    EmuTlsArray *a = (EmuTlsArray *)p;
    uintptr_t i;
    for (i = 0; i < a->n; i++) {
        free(a->p[i]);
    }
    free(a);
}
static void emu_init(void) { pthread_key_create(&sEmuKey, emu_free); }
void *__emutls_get_address(EmuTlsControl *c) {
    uintptr_t idx = __atomic_load_n(&c->object.index, __ATOMIC_ACQUIRE);
    EmuTlsArray *a;
    void *p;
    if (idx == 0) {
        pthread_once(&sEmuOnce, emu_init);
        pthread_mutex_lock(&sEmuLock);
        idx = c->object.index;
        if (idx == 0) {
            idx = ++sEmuCount;
            __atomic_store_n(&c->object.index, idx, __ATOMIC_RELEASE);
        }
        pthread_mutex_unlock(&sEmuLock);
    }
    a = (EmuTlsArray *)pthread_getspecific(sEmuKey);
    if (a == NULL || a->n < idx) {
        uintptr_t n = a != NULL ? a->n : 0, m = idx + 16;
        EmuTlsArray *b = (EmuTlsArray *)realloc(a, sizeof(EmuTlsArray) + m * sizeof(void *));
        if (b == NULL) {
            abort();
        }
        memset(&b->p[n], 0, (m - n) * sizeof(void *));
        b->n = m;
        a = b;
        pthread_setspecific(sEmuKey, a);
    }
    p = a->p[idx - 1];
    if (p == NULL) {
        size_t al = c->align < sizeof(void *) ? sizeof(void *) : c->align;
        if (posix_memalign(&p, al, c->size ? c->size : 1) != 0) {
            abort();
        }
        if (c->value != NULL) {
            memcpy(p, c->value, c->size);
        } else {
            memset(p, 0, c->size);
        }
        a->p[idx - 1] = p;
    }
    return p;
}

/* ================================================================ Java calls (JNI): full screen, the storage permission */
static void jni_clear(JNIEnv *env) {
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
    }
}
static void immersive(JNIEnv *env) { /* (phones: no status or navigation bars; TVs have none) */
    jclass ac = (*env)->GetObjectClass(env, gAct->clazz);
    jmethodID gw = (*env)->GetMethodID(env, ac, "getWindow", "()Landroid/view/Window;");
    jobject w = gw ? (*env)->CallObjectMethod(env, gAct->clazz, gw) : NULL;
    jni_clear(env);
    if (w != NULL) {
        jclass wc = (*env)->GetObjectClass(env, w);
        jmethodID gd = (*env)->GetMethodID(env, wc, "getDecorView", "()Landroid/view/View;");
        jobject v = gd ? (*env)->CallObjectMethod(env, w, gd) : NULL;
        jni_clear(env);
        if (v != NULL) {
            jclass vc = (*env)->GetObjectClass(env, v);
            jmethodID su = (*env)->GetMethodID(env, vc, "setSystemUiVisibility", "(I)V");
            if (su) {
                (*env)->CallVoidMethod(env, v, su, 0x1000 | 0x400 | 0x200 | 0x100 | 0x4 | 0x2); /* immersive sticky, full screen, no navigation */
            }
            jni_clear(env);
        }
    }
}
static const char *kPerms[2] = {"android.permission.READ_EXTERNAL_STORAGE", "android.permission.WRITE_EXTERNAL_STORAGE"};
static int perm_granted(JNIEnv *env) {
    jclass ac = (*env)->GetObjectClass(env, gAct->clazz);
    jmethodID m = (*env)->GetMethodID(env, ac, "checkSelfPermission", "(Ljava/lang/String;)I");
    int ok = 0;
    if (m != NULL) {
        jstring s = (*env)->NewStringUTF(env, kPerms[1]);
        ok = (*env)->CallIntMethod(env, gAct->clazz, m, s) == 0;
        (*env)->DeleteLocalRef(env, s);
    }
    jni_clear(env);
    return ok;
}
static void perm_ask(JNIEnv *env) {
    jclass ac = (*env)->GetObjectClass(env, gAct->clazz);
    jmethodID m = (*env)->GetMethodID(env, ac, "requestPermissions", "([Ljava/lang/String;I)V");
    if (m != NULL) {
        jclass sc = (*env)->FindClass(env, "java/lang/String");
        jobjectArray a = (*env)->NewObjectArray(env, 2, sc, NULL);
        (*env)->SetObjectArrayElement(env, a, 0, (*env)->NewStringUTF(env, kPerms[0]));
        (*env)->SetObjectArrayElement(env, a, 1, (*env)->NewStringUTF(env, kPerms[1]));
        (*env)->CallVoidMethod(env, gAct->clazz, m, a, 1);
    }
    jni_clear(env);
}

/* ================================================================ the start */
static int file_ok(const char *dir, const char *name) {
    char p[600];
    snprintf(p, sizeof(p), "%s/%s", dir, name);
    return access(p, R_OK) == 0;
}
static int dir_writable(const char *dir) {
    char p[600];
    FILE *f;
    mkdir(dir, 0777);
    snprintf(p, sizeof(p), "%s/.write_test", dir);
    f = fopen(p, "w");
    if (f == NULL) {
        return 0;
    }
    fclose(f);
    unlink(p);
    return 1;
}
static void copy_asset(const char *name) {
    AAsset *a = AAssetManager_open(gAct->assetManager, name, AASSET_MODE_STREAMING);
    struct stat st;
    char buf[16384];
    FILE *f;
    int n;
    if (a == NULL) {
        return;
    }
    if (stat(name, &st) == 0 && st.st_size == AAsset_getLength(a)) {
        AAsset_close(a);
        return;
    }
    f = fopen(name, "wb");
    if (f != NULL) {
        while ((n = AAsset_read(a, buf, sizeof(buf))) > 0) {
            fwrite(buf, 1, (size_t)n, f);
        }
        fclose(f);
    }
    AAsset_close(a);
}
extern int main(int argc, char **argv); /* (build.py links main through vita_main.c's __wrap_main) */

/* ---- a hang at the start: where the start's thread is, into start.txt (test builds) ----
   No picture 12 s after the game's main: the thread is sent SIGURG, and its handler writes where it stands (pc, lr,
   the code addresses on its stack, as offsets in this library: port/build/android/<abi>/lib*.so) to start.txt. */
#include <signal.h>
#include <sys/syscall.h>
#include <ucontext.h>
static int sDumpFd = -1;
static pid_t sBootTid;
static void dump_put(const char *b, int n) {
    if (sDumpFd >= 0 && n > 0) {
        ssize_t w = write(sDumpFd, b, (size_t)n);
        (void)w;
    }
}
static void hang_sig(int sig, siginfo_t *si, void *ctx) {
    ucontext_t *uc = (ucontext_t *)ctx;
    Dl_info me;
    char b[2400];
    int n;
    unsigned long base = 0, lo, hi, *sp, pc, lr;
    (void)sig; (void)si;
    if (dladdr((void *)hang_sig, &me)) {
        base = (unsigned long)me.dli_fbase;
    }
#ifdef __arm__
    pc = uc->uc_mcontext.arm_pc; lr = uc->uc_mcontext.arm_lr; sp = (unsigned long *)uc->uc_mcontext.arm_sp;
#else
    pc = uc->uc_mcontext.pc; lr = uc->uc_mcontext.regs[30]; sp = (unsigned long *)uc->uc_mcontext.sp;
#endif
    lo = base;
    hi = base + 0x8000000ul;
    n = snprintf(b, sizeof(b), "HANG: the start's thread: pc %lx lr %lx (library at %lx: pc +%lx, lr +%lx); stack:", pc, lr, base, pc - base, lr - base);
    {
        int i, k = 0;
        for (i = 0; i < 2048 && k < 40 && n < (int)sizeof(b) - 20; i++) {
            unsigned long v = sp[i];
            if (v > lo && v < hi) {
                n += snprintf(b + n, sizeof(b) - (size_t)n, " +%lx", v - base);
                k++;
            }
        }
    }
    b[n++] = '\n';
    dump_put(b, n);
}
static void *hang_watch(void *arg) {
    int t;
    (void)arg;
    for (t = 1; t <= 40; t++) {
        sleep(1);
        if (sSwaps > 0) {
            return NULL;
        }
        if (t == 12 || t == 25 || t == 40) {
            char b[80];
            int n = snprintf(b, sizeof(b), "HANG: no picture %d s after the game's main\n", t);
            dump_put(b, n);
            syscall(__NR_tgkill, getpid(), sBootTid, SIGURG);
        }
    }
    return NULL;
}
static void hang_watch_start(void) {
    struct sigaction sa;
    pthread_t t;
    sDumpFd = dup(fileno(stderr)); /* (start.txt, before the game opens its own err.txt) */
    sBootTid = gettid();
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = hang_sig;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGURG, &sa, NULL);
    if (pthread_create(&t, NULL, hang_watch, NULL) == 0) {
        pthread_detach(t);
    }
}
/* ---- the start's screen (android_boot.c) ---- */
extern void AndroidBoot_Line(uint32_t col, const char *fmt, ...);
extern void AndroidBoot_Tail(const char *path, int lines, uint32_t col);
extern void AndroidBoot_Draw(int w, int h);
#define C_TITLE 0xFF40E0FFu
#define C_TEXT 0xFFFFFFFFu
#define C_OK 0xFF80FF80u
#define C_BAD 0xFF6060FFu
#define C_DIM 0xFFC0C0C0u
static EGLContext sBootCtx = EGL_NO_CONTEXT;
static void boot_note(uint32_t col, const char *fmt, ...) {
    char b[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    AndroidBoot_Line(col, "%s", b);
    LOG("%s", b);
}
static void boot_show(void) {
    static const EGLint kCtx[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    wait_window();
    if (!egl_up()) {
        return;
    }
    pthread_mutex_lock(&gLock);
    if (gSurf == EGL_NO_SURFACE && !surf_make()) {
        pthread_mutex_unlock(&gLock);
        return;
    }
    if (sBootCtx == EGL_NO_CONTEXT) {
        sBootCtx = eglCreateContext(gDpy, gCfg, EGL_NO_CONTEXT, kCtx);
    }
    if (sBootCtx != EGL_NO_CONTEXT && eglGetCurrentContext() != sBootCtx) {
        eglMakeCurrent(gDpy, gSurf, gSurf, sBootCtx);
    }
    pthread_mutex_unlock(&gLock);
    if (sBootCtx == EGL_NO_CONTEXT) {
        return;
    }
    AndroidBoot_Draw(gBufW, gBufH);
    Android_EglSwap(gDpy, gSurf);
}
static void boot_end(void) {
    if (sBootCtx != EGL_NO_CONTEXT) {
        eglMakeCurrent(gDpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        eglDestroyContext(gDpy, sBootCtx);
        sBootCtx = EGL_NO_CONTEXT;
    }
}
/* The drives (internal storage, USB drives, SD cards): /storage itself cannot be listed by an app on Android 11, so
   each drive's root is taken from the app's own folder on it (Context.getExternalFilesDirs: one per drive, made if
   need be): /storage/XXXX-XXXX/Android/data/<app>/files -> /storage/XXXX-XXXX. Both are looked in for the disc
   (the app's own folder on a drive can be read even where the drive's root cannot). */
static char sVolRoot[8][300], sVolApp[8][400];
static int sVols;
static void volumes(JNIEnv *env) {
    jclass ac = (*env)->GetObjectClass(env, gAct->clazz);
    jmethodID m = (*env)->GetMethodID(env, ac, "getExternalFilesDirs", "(Ljava/lang/String;)[Ljava/io/File;");
    jobjectArray a = m ? (jobjectArray)(*env)->CallObjectMethod(env, gAct->clazz, m, NULL) : NULL;
    jni_clear(env);
    if (a != NULL) {
        jsize i, n = (*env)->GetArrayLength(env, a);
        jclass fc = (*env)->FindClass(env, "java/io/File");
        jmethodID gp = fc ? (*env)->GetMethodID(env, fc, "getAbsolutePath", "()Ljava/lang/String;") : NULL;
        jni_clear(env);
        for (i = 0; i < n && sVols < 8 && gp != NULL; i++) {
            jobject f = (*env)->GetObjectArrayElement(env, a, i);
            jstring js;
            const char *c;
            char *cut;
            if (f == NULL) {
                continue;
            }
            js = (jstring)(*env)->CallObjectMethod(env, f, gp);
            jni_clear(env);
            if (js == NULL) {
                continue;
            }
            c = (*env)->GetStringUTFChars(env, js, NULL);
            snprintf(sVolApp[sVols], sizeof(sVolApp[0]), "%s", c);
            snprintf(sVolRoot[sVols], sizeof(sVolRoot[0]), "%s", c);
            cut = strstr(sVolRoot[sVols], "/Android/data/");
            if (cut != NULL) {
                *cut = 0;
            }
            (*env)->ReleaseStringUTFChars(env, js, c);
            mkdir(sVolApp[sVols], 0777);
            sVols++;
        }
    }
}
static void boot_note(uint32_t col, const char *fmt, ...);
static void list_dir(const char *dir) { /* (on the start's screen: what a folder holds) */
    DIR *u = opendir(dir);
    struct dirent *f;
    char list[300] = "";
    int n = 0;
    if (u == NULL) {
        boot_note(0xFFC0C0C0u, "  %s: cannot be read (%s)", dir, strerror(errno));
        return;
    }
    while ((f = readdir(u)) != NULL && n < 10) {
        if (f->d_name[0] != '.') {
            snprintf(list + strlen(list), sizeof(list) - strlen(list), "%s%s", n++ ? ", " : "", f->d_name);
        }
    }
    closedir(u);
    boot_note(0xFFC0C0C0u, "  %s: %s", dir, n ? list : "(empty)");
}
/* SLUS_216.78 in dir (any case): 1 */
static int has_slus(const char *dir) {
    DIR *d = opendir(dir);
    struct dirent *e;
    int ok = 0;
    while (d != NULL && (e = readdir(d)) != NULL) {
        if (strcasecmp(e->d_name, "SLUS_216.78") == 0) {
            ok = 1;
            break;
        }
    }
    if (d != NULL) {
        closedir(d);
    }
    return ok;
}
/* the folders looked in under a drive's top (or the game's folder) */
static const char *kSub[] = {"BT3/disc", "bt3/disc", "BT3", "bt3", "disc", "", "Download/BT3/disc", "Download/BT3", "Download"};
static int look_in(const char *root, char *disc, size_t size) {
    unsigned i;
    for (i = 0; i < sizeof(kSub) / sizeof(kSub[0]); i++) {
        char c[600];
        snprintf(c, sizeof(c), "%s%s%s", root, kSub[i][0] ? "/" : "", kSub[i]);
        if (has_slus(c)) {
            snprintf(disc, size, "%s", c);
            return 1;
        }
    }
    return 0;
}
/* 1: in the game's folder (disc/), 2: elsewhere (disc), 0: none. verbose: what each drive shows, on the screen */
static void boot_note(uint32_t col, const char *fmt, ...);
static int find_disc(char *disc, size_t size, int verbose) {
    static const char *kRoots[] = {"/storage", "/mnt/media_rw", "/mnt/usb", "/mnt/usbdisk"};
    char d[600];
    unsigned r;
    snprintf(d, sizeof(d), "%s/disc", gHome);
    if (has_slus(d)) {
        return 1;
    }
    if (look_in(gHome, disc, size) || look_in("/sdcard", disc, size)) {
        return 2;
    }
    {
        int v;
        for (v = 0; v < sVols; v++) {
            if (look_in(sVolApp[v], disc, size) || look_in(sVolRoot[v], disc, size)) {
                return 2;
            }
            if (verbose) {
                list_dir(sVolRoot[v]);
                list_dir(sVolApp[v]);
            }
        }
    }
    for (r = 0; r < sizeof(kRoots) / sizeof(kRoots[0]); r++) {
        DIR *sd = opendir(kRoots[r]);
        struct dirent *e;
        if (sd == NULL) {
            if (verbose && r < 2) {
                boot_note(0xFFC0C0C0u, "  %s: cannot be read (%s)", kRoots[r], strerror(errno));
            }
            continue;
        }
        while ((e = readdir(sd)) != NULL) {
            char c[600];
            if (e->d_name[0] == '.' || strcmp(e->d_name, "emulated") == 0 || strcmp(e->d_name, "self") == 0) {
                continue;
            }
            snprintf(c, sizeof(c), "%s/%s", kRoots[r], e->d_name);
            if (look_in(c, disc, size)) {
                closedir(sd);
                return 2;
            }
            if (verbose) { /* (what is at that drive's top) */
                DIR *u = opendir(c);
                struct dirent *f;
                char list[300] = "";
                int n = 0;
                while (u != NULL && (f = readdir(u)) != NULL && n < 10) {
                    if (f->d_name[0] != '.') {
                        snprintf(list + strlen(list), sizeof(list) - strlen(list), "%s%s", n++ ? ", " : "", f->d_name);
                    }
                }
                boot_note(0xFFC0C0C0u, "  %s: %s%s", c, u != NULL ? (n ? list : "(empty)") : "cannot be read: ", u != NULL ? "" : strerror(errno));
                if (u != NULL) {
                    closedir(u);
                }
            }
        }
        closedir(sd);
    }
    return 0;
}
static void *boot_thread(void *arg) {
    static char *argv[] = {"bt3", NULL};
    JNIEnv *env = NULL;
    char disc[600] = "", path[700];
    int perm = 1, where, k;
    unsigned long long t0;
    (void)arg;
    boot_note(C_TITLE, "Tenkaichi3Decomp for Android 1.0 (" __DATE__ " " __TIME__ ")");
    boot_note(C_DIM, "Android SDK %d, %s", gAct->sdkVersion, sizeof(void *) == 8 ? "64-bit (arm64-v8a)" : "32-bit (armeabi-v7a)");
    boot_show();
    if ((*gAct->vm)->AttachCurrentThread(gAct->vm, &env, NULL) == 0) {
        if (!perm_granted(env)) {
            t0 = now_ms();
            boot_note(C_TEXT, "Asking for the storage permission (accept it)...");
            boot_show();
            for (;;) { /* (until it is given, or the app has had the screen again for a second without it: refused) */
                usleep(100000);
                if (perm_granted(env)) {
                    break;
                }
                if ((gFocus && now_ms() - gFocusSince > 1000 && now_ms() - t0 > 1500) || now_ms() - t0 > 120000) {
                    perm = 0;
                    break;
                }
            }
        }
        (*gAct->vm)->DetachCurrentThread(gAct->vm);
    }
    if ((*gAct->vm)->AttachCurrentThread(gAct->vm, &env, NULL) == 0) {
        volumes(env);
        (*gAct->vm)->DetachCurrentThread(gAct->vm);
    }
    for (k = 0; k < sVols; k++) {
        boot_note(C_DIM, "Drive %d: %s", k + 1, sVolRoot[k]);
    }
    boot_note(perm ? C_OK : C_BAD, perm ? "Storage permission: given" : "Storage permission: REFUSED (Settings > Apps > DBZ Tenkaichi 3 > Permissions)");
    /* the game's folder: /sdcard/BT3 (else the app's own); the disc: its disc folder, or a USB drive's BT3/disc */
    snprintf(gHome, sizeof(gHome), "%s", "/sdcard/BT3");
    if (!dir_writable(gHome)) {
        boot_note(C_BAD, "/sdcard/BT3 cannot be written: %s", strerror(errno));
        snprintf(gHome, sizeof(gHome), "%s", gDataPath);
        mkdir(gHome, 0777);
    }
    {   /* start.txt: this start's steps (stderr); the last start's kept as start-last.txt, shown below */
        char last[700];
        snprintf(path, sizeof(path), "%s/start.txt", gHome);
        snprintf(last, sizeof(last), "%s/start-last.txt", gHome);
        unlink(last);
        rename(path, last);
        if (freopen(path, "w", stderr) != NULL) {
            setvbuf(stderr, NULL, _IOLBF, 0);
        }
    }
    boot_note(C_TEXT, "Game folder: %s", gHome);
    snprintf(path, sizeof(path), "%s/disc", gHome);
    mkdir(path, 0777);
    snprintf(path, sizeof(path), "%s/disc/PUT_YOUR_DISC_FILES_HERE.txt", gHome);
    if (access(path, F_OK) != 0) {
        FILE *f = fopen(path, "w");
        if (f != NULL) {
            fputs("Copy SLUS_216.78 and the BIN and DATA folders of your own USA disc (SLUS-21678) here.\n"
                  "Copia aqui SLUS_216.78 y las carpetas BIN y DATA de tu propio disco USA (SLUS-21678).\n", f);
            fclose(f);
        }
    }
    where = find_disc(disc, sizeof(disc), 0);
    if (where == 0) {
        boot_note(C_BAD, "The disc was not found. Copy SLUS_216.78, BIN and DATA of your USA disc to");
        boot_note(C_BAD, "  %s/disc/   or to BT3/disc/ on a USB drive.", gHome);
        boot_note(C_BAD, "No se encontro el disco: copia SLUS_216.78, BIN y DATA a esa carpeta o a BT3/disc/ en una USB.");
        boot_note(C_TEXT, "What the drives hold:");
        snprintf(path, sizeof(path), "%s/disc", gHome);
        {
            DIR *u = opendir(path);
            struct dirent *f;
            char list[300] = "";
            int n = 0;
            while (u != NULL && (f = readdir(u)) != NULL && n < 10) {
                if (f->d_name[0] != '.') {
                    snprintf(list + strlen(list), sizeof(list) - strlen(list), "%s%s", n++ ? ", " : "", f->d_name);
                }
            }
            if (u != NULL) {
                closedir(u);
            }
            boot_note(C_DIM, "  %s: %s", path, n ? list : "(empty)");
        }
        find_disc(disc, sizeof(disc), 1);
        boot_note(C_DIM, "(looking again every second)");
        while ((where = find_disc(disc, sizeof(disc), 0)) == 0) {
            boot_show();
            sleep(1);
        }
    }
    boot_note(C_OK, "Disc: %s", where == 1 ? "disc/ in the game folder" : disc);
    if (where == 2) { /* (bt3.txt next to the disc folder on the drive, BT3/bt3.txt: copied over the game folder's, it is edited there easily) */
        char src[700], *slash;
        FILE *in, *out;
        snprintf(src, sizeof(src), "%s", disc);
        slash = strrchr(src, '/');
        if (slash != NULL) {
            snprintf(slash, sizeof(src) - (size_t)(slash - src), "/bt3.txt");
        }
        in = fopen(src, "rb");
        if (in != NULL) {
            snprintf(path, sizeof(path), "%s/bt3.txt", gHome);
            out = fopen(path, "wb");
            if (out != NULL) {
                char buf[4096];
                size_t n;
                while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
                    fwrite(buf, 1, n, out);
                }
                fclose(out);
                boot_note(C_OK, "Settings: %s (copied to the game folder)", src);
            }
            fclose(in);
        }
    }
    {   /* the last run went wrong (a crash, or no picture after its start): what it wrote, for a photo; else straight on */
        char last[700], crash[700], txt[8192] = "";
        FILE *f;
        snprintf(last, sizeof(last), "%s/start-last.txt", gHome);
        snprintf(crash, sizeof(crash), "%s/crash.txt", gHome);
        f = fopen(last, "rb");
        if (f != NULL) {
            size_t n = fread(txt, 1, sizeof(txt) - 1, f);
            txt[n] = 0;
            fclose(f);
        }
        k = access(crash, R_OK) == 0 || (txt[0] && strstr(txt, "the game's main") != NULL && strstr(txt, "picture 1 put") == NULL);
        if (k) {
            boot_note(C_BAD, "The last run did not end well. A photo of this screen helps (A / OK: go on).");
            snprintf(path, sizeof(path), "%s/log.txt", gHome);
            if (access(path, R_OK) == 0) {
                boot_note(C_TITLE, "The end of the last run's log.txt:");
                AndroidBoot_Tail(path, 12, C_DIM);
            }
            boot_note(C_TITLE, "The end of the last start's steps (start.txt):");
            AndroidBoot_Tail(last, 10, C_DIM);
            snprintf(path, sizeof(path), "%s/err.txt", gHome);
            if (access(path, R_OK) == 0) {
                boot_note(C_TITLE, "The end of the last run's err.txt:");
                AndroidBoot_Tail(path, 6, C_DIM);
            }
            if (access(crash, R_OK) == 0) {
                boot_note(C_BAD, "crash.txt (the last crash):");
                AndroidBoot_Tail(crash, 8, C_BAD);
                snprintf(path, sizeof(path), "%s/crash-last.txt", gHome); /* (shown once) */
                unlink(path);
                rename(crash, path);
            }
        }
    }
    boot_note(C_TEXT, "Starting the game%s", k ? " in 20 s (A / OK: now)..." : "...");
    t0 = now_ms();
    {
        unsigned was = gKeys & 1u;
        while (k && now_ms() - t0 < 20000) { /* (a photo of it can be taken; A pressed (again): on at once) */
            unsigned a = gKeys & 1u;
            boot_show();
            if (a && !was) {
                break;
            }
            was = a;
            usleep(50000);
        }
    }
    boot_show();
    LOG("boot screen: done");
    boot_end();
    LOG("boot screen: context let go of");
    if (chdir(gHome) != 0) {
        LOG("cannot enter %s: %s", gHome, strerror(errno));
    }
    mkdir("fonts", 0777);
    copy_asset("fonts/Bangers-Regular.ttf");
    copy_asset("fonts/TitilliumWeb-Bold.ttf");
    copy_asset("fonts/TitilliumWeb-BoldItalic.ttf");
    LOG("fonts copied");
    if (where == 2) {
        setenv("BT3_DISC", disc, 1);
    }
    unlink("err.txt");
    gBootDone = 1;
    LOG("the game's main");
    hang_watch_start();
    exit(main(1, argv));
    return NULL;
}

static void onNativeWindowCreated(ANativeActivity *a, ANativeWindow *w) {
    (void)a;
    pthread_mutex_lock(&gLock);
    gWin = w;
    gWinGone = 0;
    gWinGen++;
    pthread_cond_broadcast(&gCond);
    pthread_mutex_unlock(&gLock);
}
static void onNativeWindowDestroyed(ANativeActivity *a, ANativeWindow *w) {
    struct timespec ts;
    (void)a;
    (void)w;
    pthread_mutex_lock(&gLock);
    gWinGone = 1;
    pthread_cond_broadcast(&gCond);
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += 1;
    while (gSurf != EGL_NO_SURFACE) { /* (the thread that shows the pictures lets go of it at its next picture) */
        if (pthread_cond_timedwait(&gCond, &gLock, &ts) != 0) {
            LOG("the window taken away while its surface was still held");
            break;
        }
    }
    gWin = NULL;
    pthread_mutex_unlock(&gLock);
}
static void onWindowFocusChanged(ANativeActivity *a, int focused) {
    gFocus = focused;
    gFocusSince = now_ms();
    if (focused) {
        immersive(a->env);
    }
}
static void onInputQueueCreated(ANativeActivity *a, AInputQueue *q) { (void)a; queue_cmd(1, q); }
static void onInputQueueDestroyed(ANativeActivity *a, AInputQueue *q) { (void)a; (void)q; queue_cmd(2, NULL); }
static void onPause(ANativeActivity *a) { (void)a; au_bg(1); }
static void onResume(ANativeActivity *a) { (void)a; au_bg(0); }
static void onDestroy(ANativeActivity *a) {
    (void)a;
    LOG("the activity ended: the game too");
    _exit(0);
}

__attribute__((visibility("default"))) void ANativeActivity_onCreate(ANativeActivity *a, void *saved, size_t savedSize) {
    static int started;
    (void)saved;
    (void)savedSize;
    gAct = a;
    a->callbacks->onNativeWindowCreated = onNativeWindowCreated;
    a->callbacks->onNativeWindowDestroyed = onNativeWindowDestroyed;
    a->callbacks->onWindowFocusChanged = onWindowFocusChanged;
    a->callbacks->onInputQueueCreated = onInputQueueCreated;
    a->callbacks->onInputQueueDestroyed = onInputQueueDestroyed;
    a->callbacks->onPause = onPause;
    a->callbacks->onResume = onResume;
    a->callbacks->onDestroy = onDestroy;
    ANativeActivity_setWindowFlags(a, AWINDOW_FLAG_KEEP_SCREEN_ON | AWINDOW_FLAG_FULLSCREEN, 0);
    immersive(a->env);
    if (started) {
        return;
    }
    started = 1;
    snprintf(gDataPath, sizeof(gDataPath), "%s", a->externalDataPath != NULL ? a->externalDataPath : a->internalDataPath);
    LOG("Tenkaichi3Decomp for Android: SDK %d, app folder %s", a->sdkVersion, gDataPath);
    if (!perm_granted(a->env)) {
        perm_ask(a->env);
    }
    {
        pthread_t t;
        pthread_attr_t at;
        if (pipe(gInPipe) == 0) {
            pthread_create(&t, NULL, input_thread, NULL);
            pthread_detach(t);
        }
        pthread_attr_init(&at);
        pthread_attr_setstacksize(&at, 16u << 20);
        pthread_create(&t, &at, boot_thread, NULL);
        pthread_attr_destroy(&at);
        pthread_detach(t);
    }
}
