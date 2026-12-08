/*
 * Android 64-bit (arm64-v8a): libmain.so, the NativeActivity's library, only puts the game's library (libbt3.so)
 * where it was linked to be: at 0x80000000, below 4 GB. The game keeps its pointers 4 bytes wide (as on the TrimUI),
 * so its code and data must lie there, and its tables hold their addresses as 4-byte numbers, worked out when it was
 * linked (port/android/build.py links it at a fixed address). The address range is reserved first, then the system's
 * loader is asked to load the library into it (android_dlopen_ext, ANDROID_DLEXT_RESERVED_ADDRESS); then the
 * activity is handed to the library's own ANativeActivity_onCreate (port/android/app/android_main.c).
 */
#include <android/dlext.h>
#include <android/log.h>
#include <android/native_activity.h>
#include <dlfcn.h>
#include <stdint.h>
#include <sys/mman.h>

#define LOG(...) __android_log_print(ANDROID_LOG_INFO, "BT3", __VA_ARGS__)
#define BASE 0x80000000ul /* (build.py: --image-base) */
#define SPAN 0x10000000ul /* 256 MB: the library and its zeroed data */
#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

__attribute__((visibility("default"))) void ANativeActivity_onCreate(ANativeActivity *a, void *saved, size_t size) {
    static void (*onCreate)(ANativeActivity *, void *, size_t);
    if (onCreate == NULL) {
        void *r = mmap((void *)BASE, SPAN, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0), *h;
        android_dlextinfo info = {0};
        if (r != (void *)BASE) {
            if (r != MAP_FAILED) {
                munmap(r, SPAN);
            }
            r = mmap((void *)BASE, SPAN, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
        }
        if (r != (void *)BASE) {
            LOG("loader: the addresses 0x%lx..0x%lx are taken: the game cannot be loaded", BASE, BASE + SPAN);
            ANativeActivity_finish(a);
            return;
        }
        info.flags = ANDROID_DLEXT_RESERVED_ADDRESS;
        info.reserved_addr = r;
        info.reserved_size = SPAN;
        h = android_dlopen_ext("libbt3.so", RTLD_NOW, &info);
        if (h == NULL) {
            LOG("loader: libbt3.so not loaded: %s", dlerror());
            ANativeActivity_finish(a);
            return;
        }
        *(void **)&onCreate = dlsym(h, "ANativeActivity_onCreate");
        if (onCreate == NULL) {
            LOG("loader: no ANativeActivity_onCreate in libbt3.so");
            ANativeActivity_finish(a);
            return;
        }
        LOG("loader: libbt3.so at 0x%lx", BASE);
    }
    onCreate(a, saved, size);
}
