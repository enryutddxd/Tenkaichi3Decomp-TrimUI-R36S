/*
 * Android 64-bit (arm64-v8a): the C library's allocation functions for everything in the game's library, from a
 * region below 4 GB. The game keeps its pointers 4 bytes wide (port/tools/ptr32.py, as on the TrimUI), so every
 * block it can be handed must lie below 4 GB; Android's own allocator maps them far above. The library's symbols are
 * hidden, so these are the ones its own code calls; the system's libraries keep theirs. A block from the system's
 * allocator (strdup, getline...) freed or resized here goes back to it.
 *
 * A boundary-tag allocator (as dlmalloc, much simplified): every block has its size before it and, when free, at its
 * end too, so a freed block joins its free neighbours; free blocks in 128 lists by size (exact up to 1 KB, then four
 * lists per power of two), a bitmap of the lists that have any; what is left at the region's end ("top") is cut from
 * last. One lock. 16-byte alignment. (Tested on a PC with a random stress test: no corruption, the count of bytes in
 * use back to 0; about 60 ns a call.)
 */
#if defined(__aarch64__)
#include <android/log.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define LOG(...) __android_log_print(ANDROID_LOG_INFO, "BT3", __VA_ARGS__)

#define REGION_AT 0x90000000ull   /* (port/android/build.py: the library at 0x80000000, the threads' stacks from 0xC0000000) */
#define REGION_MAX 0x30000000ull  /* 768 MB of addresses (taken by the pages used) */
#define ALIGN 16u
#define HDR 16u                   /* prev size + size */
#define MINCHUNK 32u
#define INUSE 1u
#define PINUSE 2u
#define NBINS 128

typedef struct Chunk {
    size_t prev;   /* the size of the block before, when that one is free */
    size_t head;   /* this block's size | INUSE | PINUSE */
    struct Chunk *fd, *bk; /* (free blocks) */
} Chunk;

static pthread_mutex_t sLock = PTHREAD_MUTEX_INITIALIZER;
static uintptr_t sLo, sHi, sTop, sEnd; /* the region; sTop: the first byte not cut yet */
static Chunk sBins[NBINS];             /* list heads */
static uint64_t sMap[2];
static int sInit;
unsigned long long gLowMemUsed, gLowMemPeak;

#define CSIZE(c) ((c)->head & ~(size_t)7)
#define NEXT(c) ((Chunk *)((char *)(c) + CSIZE(c)))
#define MEM(c) ((void *)((char *)(c) + HDR))
#define CHUNK(p) ((Chunk *)((char *)(p) - HDR))

static void *(*sSysMalloc)(size_t);
static void (*sSysFree)(void *);
static void *(*sSysRealloc)(void *, size_t);
static size_t (*sSysUsable)(const void *);

static int bin_of(size_t s) {
    if (s < 1024) {
        return (int)(s >> 4); /* 32..1008: 2..63 */
    }
    {
        int lg = 63 - __builtin_clzll((unsigned long long)s); /* 10.. */
        int b = 64 + (lg - 10) * 4 + (int)((s >> (lg - 2)) & 3);
        return b < NBINS ? b : NBINS - 1;
    }
}
static void bin_add(Chunk *c) {
    int b = bin_of(CSIZE(c));
    Chunk *h = &sBins[b];
    c->fd = h->fd;
    c->bk = h;
    h->fd->bk = c;
    h->fd = c;
    sMap[b >> 6] |= 1ull << (b & 63);
}
static void bin_del(Chunk *c) {
    c->fd->bk = c->bk;
    c->bk->fd = c->fd;
    {
        int b = bin_of(CSIZE(c));
        if (sBins[b].fd == &sBins[b]) {
            sMap[b >> 6] &= ~(1ull << (b & 63));
        }
    }
}
static int find_gap(uintptr_t *at, size_t size) { /* (the hint not given: the largest gap below 4 GB in /proc/self/maps) */
    char buf[65536];
    int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC), n = 0, r;
    uintptr_t prevEnd = 0x40000000u, best = 0, bestSize = 0;
    char *l;
    if (fd < 0) {
        return 0;
    }
    while (n < (int)sizeof(buf) - 1 && (r = (int)read(fd, buf + n, sizeof(buf) - 1 - (size_t)n)) > 0) {
        n += r;
    }
    close(fd);
    buf[n] = 0;
    for (l = buf; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : NULL) {
        unsigned long long a = strtoull(l, NULL, 16), b = strtoull(strchr(l, '-') + 1, NULL, 16);
        uintptr_t lim = a < 0xC0000000ull ? (uintptr_t)a : 0xC0000000u;
        if (lim > prevEnd && lim - prevEnd > bestSize) {
            best = prevEnd;
            bestSize = lim - prevEnd;
        }
        if (b > prevEnd) {
            prevEnd = (uintptr_t)b;
        }
        if (a >= 0xC0000000ull) {
            break;
        }
    }
    if (prevEnd < 0xC0000000u && 0xC0000000u - prevEnd > bestSize) {
        best = prevEnd;
        bestSize = 0xC0000000u - prevEnd;
    }
    if (bestSize < (64u << 20)) {
        return 0;
    }
    *at = (best + 0xFFFFFu) & ~(uintptr_t)0xFFFFF;
    (void)size;
    return (int)((bestSize - (*at - best)) >> 20);
}
static void init(void) {
    size_t size = REGION_MAX;
    void *p;
    int i;
    *(void **)&sSysMalloc = dlsym(RTLD_DEFAULT, "malloc");
    *(void **)&sSysFree = dlsym(RTLD_DEFAULT, "free");
    *(void **)&sSysRealloc = dlsym(RTLD_DEFAULT, "realloc");
    *(void **)&sSysUsable = dlsym(RTLD_DEFAULT, "malloc_usable_size");
    for (i = 0; i < NBINS; i++) {
        sBins[i].fd = sBins[i].bk = &sBins[i];
    }
    p = mmap((void *)REGION_AT, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p != MAP_FAILED && (uintptr_t)p + size > 0x100000000ull) {
        munmap(p, size);
        p = MAP_FAILED;
    }
    if (p == MAP_FAILED) {
        uintptr_t at = 0;
        int mb = find_gap(&at, size);
        if (mb > 0) {
            size = (size_t)mb << 20;
            if (size > REGION_MAX) {
                size = REGION_MAX;
            }
            p = mmap((void *)at, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
        }
    }
    if (p == MAP_FAILED) {
        LOG("lowmem: no memory below 4 GB for the game");
        abort();
    }
    sLo = (uintptr_t)p;
    sHi = sLo + size;
    sTop = sLo;
    sEnd = sHi;
    sInit = 1;
    LOG("lowmem: %zu MB at %p for the game's blocks", size >> 20, p);
}
static inline int ours(const void *p) { return (uintptr_t)p >= sLo && (uintptr_t)p < sHi; }
static size_t req(size_t n) {
    size_t s = (n + HDR + ALIGN - 1) & ~(size_t)(ALIGN - 1);
    return s < MINCHUNK ? MINCHUNK : s;
}
/* (sLock held) splits c (in use, PINUSE as it was) to size s; the rest freed */
static void split(Chunk *c, size_t s) {
    size_t cs = CSIZE(c);
    if (cs - s >= MINCHUNK) {
        Chunk *r = (Chunk *)((char *)c + s), *n = NEXT(c);
        c->head = s | (c->head & PINUSE) | INUSE;
        if ((uintptr_t)n >= sTop) { /* (the last block: the rest back into the top) */
            sTop = (uintptr_t)r;
            ((Chunk *)sTop)->head = PINUSE;
            return;
        }
        r->head = (cs - s) | PINUSE;
        n->prev = cs - s;
        n->head &= ~(size_t)PINUSE;
        if (!(n->head & INUSE)) { /* (joined with a free block after it) */
            bin_del(n);
            r->head = (cs - s + CSIZE(n)) | PINUSE;
            NEXT(r)->prev = CSIZE(r);
        }
        bin_add(r);
    }
}
static Chunk *take(size_t s) {
    int b = bin_of(s), w;
    Chunk *c;
    /* this list: the first that fits (exact lists: all fit) */
    for (c = sBins[b].fd; c != &sBins[b]; c = c->fd) {
        if (CSIZE(c) >= s) {
            bin_del(c);
            goto got;
        }
    }
    /* a larger list with anything in it */
    for (w = (b + 1) >> 6; w < 2; w++) {
        uint64_t m = sMap[w] & (w == (b + 1) >> 6 ? ~0ull << ((b + 1) & 63) : ~0ull);
        if (m) {
            int nb = w * 64 + __builtin_ctzll(m);
            c = sBins[nb].fd;
            bin_del(c);
            goto got;
        }
    }
    /* the top */
    if (sEnd - sTop < s + MINCHUNK) {
        return NULL;
    }
    c = (Chunk *)sTop;
    c->head = s | INUSE | PINUSE; /* (the block before the top is always in use: a free one is joined to the top) */
    sTop += s;
    ((Chunk *)sTop)->head = PINUSE; /* (the top's own marker: the block before it in use) */
    gLowMemUsed += s;
    return c;
got:
    c->head |= INUSE;
    NEXT(c)->head |= PINUSE;
    split(c, s);
    gLowMemUsed += CSIZE(c);
    return c;
}
static void give(Chunk *c) {
    size_t s = CSIZE(c);
    Chunk *n = NEXT(c);
    gLowMemUsed -= s;
    if (!(c->head & PINUSE)) { /* (joined with the free block before) */
        Chunk *p = (Chunk *)((char *)c - c->prev);
        bin_del(p);
        s += CSIZE(p);
        c = p;
    }
    if ((uintptr_t)n >= sTop) { /* (the last block: back into the top) */
        sTop = (uintptr_t)c;
        ((Chunk *)sTop)->head = PINUSE; /* (the block before c is in use, else joined) */
        return;
    }
    if (!(n->head & INUSE)) {
        bin_del(n);
        s += CSIZE(n);
    }
    c->head = s | PINUSE;
    NEXT(c)->prev = s;
    NEXT(c)->head &= ~(size_t)PINUSE;
    bin_add(c);
}

void *malloc(size_t n) {
    Chunk *c;
    if (n >= REGION_MAX) {
        errno = ENOMEM;
        return NULL;
    }
    pthread_mutex_lock(&sLock);
    if (!sInit) {
        init();
    }
    c = take(req(n));
    if (gLowMemUsed > gLowMemPeak) {
        gLowMemPeak = gLowMemUsed;
    }
    pthread_mutex_unlock(&sLock);
    if (c == NULL) {
        LOG("lowmem: out of memory below 4 GB (%zu bytes asked, %llu MB used)", n, gLowMemUsed >> 20);
        errno = ENOMEM;
        return NULL;
    }
    return MEM(c);
}
void free(void *p) {
    if (p == NULL) {
        return;
    }
    if (!ours(p)) {
        if (sSysFree == NULL) {
            *(void **)&sSysFree = dlsym(RTLD_DEFAULT, "free");
        }
        sSysFree(p);
        return;
    }
    pthread_mutex_lock(&sLock);
    give(CHUNK(p));
    pthread_mutex_unlock(&sLock);
}
void *calloc(size_t a, size_t b) {
    size_t n;
    void *p;
    if (__builtin_mul_overflow(a, b, &n)) {
        errno = ENOMEM;
        return NULL;
    }
    p = malloc(n);
    if (p != NULL) {
        memset(p, 0, n);
    }
    return p;
}
size_t malloc_usable_size(const void *p) {
    if (p == NULL) {
        return 0;
    }
    if (!ours(p)) {
        if (sSysUsable == NULL) {
            *(void **)&sSysUsable = dlsym(RTLD_DEFAULT, "malloc_usable_size");
        }
        return sSysUsable(p);
    }
    return CSIZE(CHUNK(p)) - HDR;
}
void *realloc(void *p, size_t n) {
    void *q;
    size_t old;
    if (p == NULL) {
        return malloc(n);
    }
    if (n == 0) {
        free(p);
        return NULL;
    }
    if (!ours(p)) { /* (a block of the system's: moved here) */
        old = malloc_usable_size(p);
        q = malloc(n);
        if (q != NULL) {
            memcpy(q, p, old < n ? old : n);
            free(p);
        }
        return q;
    }
    {
        Chunk *c = CHUNK(p);
        size_t s = req(n);
        pthread_mutex_lock(&sLock);
        if (CSIZE(c) >= s) { /* (fits: the rest given back) */
            gLowMemUsed -= CSIZE(c);
            split(c, s);
            gLowMemUsed += CSIZE(c);
            pthread_mutex_unlock(&sLock);
            return p;
        }
        {
            Chunk *nx = NEXT(c);
            if ((uintptr_t)nx >= sTop) { /* (the last block: grown into the top) */
                if (sEnd - (uintptr_t)c >= s + MINCHUNK) {
                    gLowMemUsed += s - CSIZE(c);
                    c->head = s | (c->head & (PINUSE | INUSE));
                    sTop = (uintptr_t)c + s;
                    ((Chunk *)sTop)->head = PINUSE;
                    pthread_mutex_unlock(&sLock);
                    return p;
                }
            } else if (!(nx->head & INUSE) && CSIZE(c) + CSIZE(nx) >= s) { /* (the free block after it taken in) */
                bin_del(nx);
                gLowMemUsed -= CSIZE(c);
                c->head = (CSIZE(c) + CSIZE(nx)) | (c->head & (PINUSE | INUSE));
                NEXT(c)->head |= PINUSE;
                split(c, s);
                gLowMemUsed += CSIZE(c);
                pthread_mutex_unlock(&sLock);
                return p;
            }
        }
        pthread_mutex_unlock(&sLock);
        old = CSIZE(c) - HDR;
        q = malloc(n);
        if (q != NULL) {
            memcpy(q, p, old < n ? old : n);
            free(p);
        }
        return q;
    }
}
void *memalign(size_t a, size_t n) {
    char *p;
    Chunk *c, *d;
    size_t lead;
    if (a <= ALIGN) {
        return malloc(n);
    }
    if (a & (a - 1)) {
        errno = EINVAL;
        return NULL;
    }
    p = (char *)malloc(n + a + MINCHUNK);
    if (p == NULL || ((uintptr_t)p & (a - 1)) == 0) {
        return p;
    }
    pthread_mutex_lock(&sLock);
    c = CHUNK(p);
    lead = (size_t)((((uintptr_t)p + MINCHUNK + a - 1) & ~(uintptr_t)(a - 1)) - (uintptr_t)p);
    d = (Chunk *)((char *)c + lead);
    d->head = (CSIZE(c) - lead) | INUSE; /* (the block before d: c, freed below) */
    c->head = lead | (c->head & PINUSE) | INUSE;
    give(c); /* (joins c with whatever is free before it; marks d's PINUSE off and d->prev) */
    gLowMemUsed -= CSIZE(d);
    split(d, req(n));
    gLowMemUsed += CSIZE(d);
    pthread_mutex_unlock(&sLock);
    return MEM(d);
}
int posix_memalign(void **out, size_t a, size_t n) {
    void *p;
    if (a < sizeof(void *) || (a & (a - 1))) {
        return EINVAL;
    }
    p = memalign(a, n);
    if (p == NULL) {
        return ENOMEM;
    }
    *out = p;
    return 0;
}
void *aligned_alloc(size_t a, size_t n) { return memalign(a, n); }
void *valloc(size_t n) { return memalign(4096, n); }
void *pvalloc(size_t n) { return memalign(4096, (n + 4095) & ~(size_t)4095); }
char *strdup(const char *s) {
    size_t n = strlen(s) + 1;
    char *p = (char *)malloc(n);
    if (p != NULL) {
        memcpy(p, s, n);
    }
    return p;
}
char *strndup(const char *s, size_t m) {
    size_t n = strnlen(s, m);
    char *p = (char *)malloc(n + 1);
    if (p != NULL) {
        memcpy(p, s, n);
        p[n] = 0;
    }
    return p;
}
#endif
