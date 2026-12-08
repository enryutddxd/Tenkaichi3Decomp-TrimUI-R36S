# Tenkaichi3Decomp para R36S, TrimUI Smart Pro y Android: estado para continuar el trabajo

Port nativo de **Dragon Ball Z: Budokai Tenkaichi 3** (no es un emulador). Viene del port de PS Vita de arielxflores
(Tenkaichi3Decomp-Vita), que a su vez viene de Tenkaichi3Decomp (z3xox y colaboradores) y de BT3-Decompiled. Lo
mantiene **EnryuTG** (con ayuda de Claude, de Anthropic). El usuario necesita su propio disco USA (SLUS-21678).

Escrito en diciembre de 2026 para que otra persona o IA siga desde aquí.

## Ramas

| Rama | Qué tiene | Estado |
|---|---|---|
| `main` | v1.0 publicada (tag `v1.0`) de R36S (32 y 64 bits) y TrimUI Smart Pro, más arreglos del modo historia | Estable, publicada |
| `online` | `main` + **Dragon Net Battle** (juego en línea), "prueba 24" | En pruebas, **pausado** por el usuario |
| `android` | `online` + el **port de Android** (TV, TV box, celulares), "Android 1.0" | 32 bits funciona en un aparato real; 64 bits sin probar |

## Reglas del proyecto (pedidas por el usuario)

- Responder al usuario **en español**.
- Commits con autor **EnryuTG y correo vacío**, sin líneas de coautoría:
  `git -c user.name=EnryuTG -c user.email= commit ...`
- Los README dicen "EnryuTG (con ayuda de Claude, de Anthropic)".
- Créditos siempre: arielxflores, z3xox y colaboradores, BT3-Decompiled, Spike / Bandai Namco, Rinnegatamante
  (vitaGL), SDL, Khronos, PortMaster. En cualquier trabajo de Tag Team, además: **Pyrosea98, The Mufti,
  LetsPlayBt3 y RidJuampa**.
- **No mencionar otros ports de terceros de BT3 para la R36S** en código, README, commits ni releases.
- No pasar los límites térmicos de las consolas. En la R36S no bajar la resolución de 640×480.
- La versión personal del usuario es privada (no es la "1.1"). Su correo es privado: no ponerlo en ningún lado.
- Licencia: AGPL-3.0 (`LICENSE`); el aviso MIT del código anterior en `LICENSE-MIT`.

## Cómo se trabaja

No hay acceso a las consolas desde el entorno de desarrollo. Cada cambio es: compilar → mandar al usuario un zip o
APK ("Prueba N") → el usuario prueba → manda fotos y los archivos `log.txt`, `err.txt`, `launcher.txt`, `crash.txt`,
`prof.txt`, `net.txt` (online), `start.txt` (Android). Los programas escriben esos archivos junto al ejecutable.
`crash.txt` trae registros y direcciones: se simbolizan con el binario sin strip de esa misma compilación.

## Plataformas y compilación

Todo se compila desde `port/r36s/build.py` (Linux x86-64; ver `port/r36s/README.md` para las dependencias:
`pip install ziglang libclang`, binutils/GCC de ARM, zip).

| `BT3_PLATFORM` | Consola | Resultado |
|---|---|---|
| `r36s` (por defecto) | R36S, ArkOS / dArkOS, 32 bits armhf | `port/build/r36s/Tenkaichi3Decomp-R36S.zip` |
| `r36s64` | R36S, sistema de 64 bits | zip `ports/bt3_64` |
| `tsp` | TrimUI Smart Pro, aarch64 | `Tenkaichi3Decomp-TrimUI.zip` (`Roms/PORTS` + `Data/ports/bt3`) |
| `android32` / `android64` | Android | con `python3 port/android/build.py` (ver `port/android/README.md`) |

Las versiones de 64 bits mantienen los **punteros del juego de 4 bytes** (`port/tools/ptr32.py`, `irfix.py`), así que
todo lo que el juego apunta debe estar debajo de 4 GB (programa, heap, pilas). Ver `port/trimui/README.md`.

Documentos útiles: `port/r36s/README.md` (estructura de la capa Linux/SDL2/GLES), `port/trimui/README.md`,
`port/android/README.md`, `port/r36s/server/README.md` (servidor del online), `docs/` (el decomp),
`port/r36s/HANDOFF.md` (historia de la optimización de la R36S, v1–v16).

## Dragon Net Battle (rama `online`) — pausado

Hecho (prueba 24):
- Lockstep por UDP (puerto 47321), STUN, UPnP (SSDP + AddPortMapping), y si no hay conexión directa, el relevo
  **TURN de Cloudflare** (cliente TURN propio en C: `port/r36s/shim/r36s_net.c`).
- Tablero de salas y **ranking en un Cloudflare Worker + D1** (`port/r36s/server/worker.js`, `schema.sql`).
  Las llaves del TURN van como variables del Worker (`TURN_KEY_ID`, `TURN_KEY_API_TOKEN`), **nunca en el repo**.
  El Worker del usuario: `https://dnb-rooms.josluirodrir.workers.dev` (`DNB_SERVER_DEFAULT` en `r36s_net.c`).
- Partida rápida (empareja a dos que buscan), salas privadas con código, búsqueda por código.
- Menú START en la pelea (Abandonar / Continuar, sin pausar). Abandonar cuenta derrota para quien sale y victoria por
  abandono para el rival **solo durante la pelea**; en la selección no cuenta nada.
- Estadísticas: Battles, Wins (al llegar una barra de vida a 0), Forfeit wins, Losses.
- Ranking en línea: nombres únicos, top 50 por victorias menos derrotas (las victorias por abandono no cuentan),
  búsqueda por nombre con START.
- Ping en la pelea (debajo de las barras de vida) y en la placa del jugador del lobby; "Local Wi-Fi".

Pendiente:
- Que el usuario pruebe la prueba 24 (ranking, nombres únicos).
- Confirmar el relevo TURN desde otra red (datos móviles contra Wi-Fi).
- Control OTG como jugador 2 en el Duel local.
- Contador opcional de jugadores en línea en la ventana de Dragon Net Battle.
- Posición final del HUD del ping (el usuario puede pedir moverlo).
- En Android, el tablero usa `curl` por `popen`, que Android no tiene: hace falta un cliente HTTPS por JNI.

## Android (rama `android`)

Ver `port/android/README.md`. Resumen:
- `NativeActivity` sin Java, minSdk 26, targetSdk 29. Una APK con armeabi-v7a y arm64-v8a, más una de solo 32 bits.
- **32 bits: funciona** en una HAKO Pro (Android 11, Mali-G31): disco desde USB, mando, sonido, peleas.
- **64 bits: compilado pero nunca probado en un aparato.** Usa un cargador que pone `libbt3.so` en 0x80000000 y un
  allocator propio debajo de 4 GB (`app/lowmem.c`).
- Los archivos de Android de esta rama se **reconstruyeron** del registro de la sesión de trabajo porque su
  workspace se perdió. Los fuentes de Android compilan limpios para las dos ABIs (`clang -fsyntax-only` contra el
  sysroot del NDK r27). `tools/apktool.py` se reescribió y se verificó con `apksigtool verify`. **La próxima compilación
  completa hay que probarla en el aparato antes de publicarla.** La app de diagnóstico (`diag/`) no se recuperó.
- Pendiente: probar 64 bits, online (HTTPS por JNI), controles táctiles, segundo jugador.

## Ideas y planes del usuario

1. **Launcher para Android**: una sola app con los logos de los ports. Los ports se instalan como APK separadas sin
   ícono de launcher (sin la categoría LAUNCHER / LEANBACK_LAUNCHER) y el launcher los abre con un intent explícito
   (declarar `<queries>` en Android 11+). Desde el launcher también se desinstalan
   (`ACTION_DELETE` / `REQUEST_DELETE_PACKAGES`) y se instalan desde una USB o descargados de GitHub Releases
   (`PackageInstaller` + `REQUEST_INSTALL_PACKAGES`; Android siempre pide confirmación al usuario). Instalar sin
   código Java propio es lo difícil (el resultado llega por un `PendingIntent`).
2. **Versión Tag Team** (juego aparte, otra rama y otro paquete) con las funciones de Pyrosea98/BT3-TagTeam-Native
   (decomp nativo): más luchadores a la vez, batallas por equipos, todos contra todos. El 1 contra 1 en línea podría
   cruzarse entre las dos versiones si la simulación 1v1 es idéntica y usan los mismos datos del disco.
3. **RAM sin frecuencia máxima fija**: hoy los lanzadores de R36S y TrimUI ponen todos los
   `/sys/class/devfreq/*/governor` en `performance` (incluida `dmc`, la RAM). Idea: dejar `dmc` con su governor y
   una opción `ramfull=1` en `bt3.txt` para volver a lo de ahora; hay que medir fps y temperatura.

## Datos de las consolas

- **R36S**: RK3326, 4× Cortex-A35 a 1.5 GHz, Mali-G31, 640×480, 1 GB. ArkOS / dArkOS (kernel de 64 bits, programas
  de 32 o 64 bits). `clock_gettime` es una llamada al sistema en 32 bits (sin vDSO): hilo de reloj propio.
- **TrimUI Smart Pro**: Allwinner A133 Plus, 4× Cortex-A53 hasta 2.0 GHz (se usa a 1608 MHz, ~70 °C), PowerVR
  GE8300 (GLES 3.2), 1 GB, 1280×720, kernel 4.9, glibc 2.33, SDL 2.30.8 del sistema (driver `mali`).
- **Android**: OpenGL ES 3.0 mínimo; se probó en Mali-G31.
