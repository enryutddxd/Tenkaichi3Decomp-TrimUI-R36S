# Android (TV boxes, TVs, phones)

The R36S port (`port/r36s`) as an Android app: one APK, a `NativeActivity` with no Java code of its own.

    python3 port/android/build.py              # both ABIs compiled and linked, then the APK
    -> port/build/android/Tenkaichi3Decomp-Android.apk        (armeabi-v7a and arm64-v8a)
    -> port/build/android/Tenkaichi3Decomp-Android-32bit.apk  (armeabi-v7a alone)

## State (December 2026)

- **armeabi-v7a: works** on a HAKO Pro (SDMC, Android 11, 32-bit only, Mali-G31, 2 GB): menus and fights, the disc
  read from a USB drive, gamepad, sound. Last fixes: `SDL_MAIN_HANDLED` (else the game's `main` becomes `SDL_main`)
  and no NEON outside `vita_vgl.c` (SIGBUS with Great Saiyaman / Videl, as once on the R36S).
- **arm64-v8a: built, never run on a device** (the loader, the fixed-address library and `lowmem.c` untested there).
- The files here were rebuilt from the work session's record after its workspace was lost (the code is what was
  built and tested; `tools/apktool.py` was written again and checked with `apksigtool verify`). The first build
  after this should be checked: compile, link, an APK, a run on the device.

## What it is made of

- **The game**: `port/r36s/build.py` with `BT3_PLATFORM=android32` / `android64`: clang 18 with the NDK's sysroot
  (API 26), symbols hidden (`-fvisibility=hidden`, the data tables' names `.hidden`); the TrimUI's settings
  (`PORT_TSP`: 16:9, 854×480, the work targets' effects and the glow off) plus `PORT_ANDROID`; the same `--wrap`
  list as the R36S.
  - **armeabi-v7a**: `-march=armv7-a -mfpu=vfpv3 -mfloat-abi=softfp -marm`, NEON only for `vita_vgl.c`'s
    intrinsics (clang gives NEON loads of 16-byte types an alignment the game's data does not always have);
    position-independent: `lib/armeabi-v7a/libmain.so`.
  - **arm64-v8a**: the game's pointers 4 bytes wide, as on the TrimUI (`ptr32.py`, `irfix.py`), so everything it
    points at lies below 4 GB. `libbt3.so` is linked as a program at 0x80000000 (its tables hold 4-byte addresses,
    resolved when it is linked) and marked a library (ET_EXEC → ET_DYN); `loader/loader.c` (`libmain.so`) reserves
    0x80000000..0x90000000 and has Android's loader put it there (`android_dlopen_ext`, a reserved address: nothing
    in it moves). `app/lowmem.c` gives the library's blocks from 0x90000000..0xC0000000 (else the largest gap
    below 3 GB), the threads' stacks come from 0xC0000000 up (`shim/r36s_psp2.c`, as on the TrimUI).
- **`app/android_main.c`**: the part of SDL2 the R36S's layer uses, on Android's own interfaces:
  - the window: EGL on the activity's window (OpenGL ES 3), buffers 720 lines high at most (the TV scales);
    when the app goes to the background the surface is let go of and the game waits at its next blank
    (`Vita_VBlank` → `Android_Foreground`), then goes on where it was;
  - the controller: every key and stick of every device as one SDL game controller (gamepad buttons, axes X/Y,
    Z/RZ or RX/RY, the hat, the triggers); the remote: OK = cross, BACK = circle, MENU = START;
  - the sound: SDL2's queue on AAudio (low latency, opened again if the output device changes);
  - thread-local variables (`__emutls_get_address`: Android 8 has no ELF TLS);
  - the start: the storage permission (JNI), the drives (`getExternalFilesDirs`: Android 11 does not let an app
    list `/storage`), the disc looked for in the game's folder and on every drive, `bt3.txt` copied from the
    drive's `BT3/`, the fonts out of the APK's assets, then the game's `main` on a thread of its own (16 MB stack).
  - test aids: `start.txt` (every step of the start; the last one kept as `start-last.txt`), a hang dump (no
    picture 12 s after `main`: the start thread's pc / lr / stack as offsets in the library, into `start.txt`).
- **`app/android_boot.c`**: the start's own screen (8×8 font): drives, disc, and, when the last run went wrong
  (a crash, or no picture), the end of its `log.txt`, `start.txt`, `err.txt` and `crash.txt` for 20 s (A: go on).
- **`app/AndroidManifest.xml`**: minSdk 26 (Android 8), targetSdk 29 (`/sdcard/BT3` with the storage permission,
  `requestLegacyExternalStorage`), OpenGL ES 3.0 required, a launcher icon (phones) and a banner (Android TV).

## Files on the device

    /sdcard/BT3/               log.txt, err.txt, start.txt, bt3.txt, saves/, crash.txt ...
    /sdcard/BT3/disc/          SLUS_216.78, BIN/, DATA/ of your own USA disc (SLUS-21678)
    <USB drive>/BT3/disc/      or there (read only); <USB drive>/BT3/bt3.txt copied over the game folder's at start

## The tools (no Android SDK, Gradle or Java needed)

`ANDROID_TOOLS` (default `/root/android`):

- `sysroot/`: the NDK r27's sysroot (headers, `crtbegin_so.o`, the system libraries' stubs by API level). Taken
  from the swift-android-sdk release 6.2 artifact bundle on GitHub (dl.google.com was not reachable);
- `rt/arm/libcompiler_rt.a`, `rt/arm64/libcompiler_rt.a`: compiler-rt, built with zig
  (`zig build-lib $ZIG_LIB/compiler_rt.zig -target arm-linux-androideabi -O ReleaseFast -fPIC -static`,
  `aarch64-linux-android` for the other);
- `aapt2` (the PyPI `aapt2` wheel) and `android.jar` (API 30, e.g. from Sable/android-platforms on GitHub) for the
  manifest and the resources;
- clang 18 and ld.lld from the system, the ARM binutils for the data tables, `pip install cryptography` (signing).

`tools/apktool.py` puts the APK together (native libraries stored, 16 KB-aligned) and signs it (APK Signature
Scheme v2); it makes a key in `signing/` the first time (`debug.key.pem` is not in the repository: an APK signed
with another key cannot update an installed one; uninstall first).

## Not yet

- Running the arm64-v8a build on a 64-bit-only device.
- Dragon Net Battle's board (matchmaking, ranking) goes through `curl` (popen), which Android does not have: an
  HTTPS client by JNI (`HttpURLConnection`) would do.
- Touch controls (phones need a gamepad); a second player's controller.
- The diagnostic app (`diag/`, a NativeActivity showing the device, its GPU and its keys) was lost with the
  workspace.

Credits as in the main README: arielxflores (the Vita port), z3xox and the contributors, BT3-Decompiled,
Spike / Bandai Namco (the game), Rinnegatamante (vitaGL), SDL, Khronos, PortMaster.
Android port: EnryuTG (con ayuda de Claude, de Anthropic).
