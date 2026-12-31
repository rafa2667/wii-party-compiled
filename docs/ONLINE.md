# Online: documentación técnica

**[Español](ONLINE.md)** · **[English](ONLINE.en.md)** · [Volver a la portada](../README.md)

Cómo funciona el juego en red de Wii Party Compiled, para quien quiera entenderlo, probarlo o cambiarlo. Corresponde a la versión 1.1 (2612-W24, protocolo de red 8).

La base del juego en red (partida sincronizada, cifrado y salas) viene de [Wii Party Recomp](https://github.com/arelkair/wiiparty-recomp), de Arel Kair y sus colaboradores. Esta versión añade todos los hilos en red, el retraso automático, el control de envío para conexiones lentas, el Wii Remote real, el fin de partida con aviso y la página Online actual.

## En un minuto

- **Todos los PC ejecutan el mismo juego a la vez** (*lockstep*). Por la red solo viajan los mandos, no la imagen ni el estado del juego.
- **Conexión directa entre jugadores**, por UDP e IPv4. No hay servidor central ni cuentas.
- **Por internet hace falta una VPN**: el programa no atraviesa routers por sí mismo. El lanzador ayuda a instalar Radmin VPN.
- **Todo va cifrado** con una clave que viaja en la invitación.
- **Cada 120 fotogramas se compara la memoria** de los juegos. Si no coincide, la partida se detiene.

```mermaid
sequenceDiagram
    participant A as Anfitrión
    participant B as Invitado
    A->>A: Crear sala (clave aleatoria e invitación)
    A-->>B: Invitación, por un chat
    B->>A: TCP: unirse (versión y puerto)
    A->>B: TCP: lista de jugadores y ajustes
    Note over A,B: El anfitrión pulsa Empezar partida
    A->>B: TCP: Prepare / Acknowledge / Start
    Note over A,B: Cada lanzador abre su juego
    A->>B: UDP: HELLO (claves, versión y disco)
    B->>A: UDP: HELLO
    loop Cada fotograma
        A->>B: UDP: INPUT (mandos)
        B->>A: UDP: INPUT (mandos)
    end
    A->>B: UDP: GOODBYE al cerrar
```

## Dónde está cada cosa

Rutas dentro de `codigo-fuente/`.

| Archivo | Qué hace |
| :--- | :--- |
| `engine/src/net/netplay.cpp` | Protocolo UDP, retraso automático, comprobación de sincronización y fin de partida |
| `engine/src/net/crypto.cpp` | Claves, cifrado y protección contra paquetes repetidos |
| `engine/src/net/invite.cpp` | Código de invitación `WPI1-…` |
| `engine/src/input/frame_input.cpp` | Mandos fijados por fotograma y empaquetados en 15 bytes |
| `engine/src/core/interrupts.cpp`, `vclock.cpp` | Reloj virtual y ritmo de los fotogramas |
| `engine/src/gpu/gx.cpp`, `engine/src/audio/dsp.cpp` | Gráficos y sonido en otros hilos, con resultados en momentos fijos |
| `launcher/src/lan_lobby.cpp` | Salas (TCP) |
| `launcher/src/app_lan.cpp` | Página Online y arranque de la partida |
| `launcher/src/vpn.cpp` | Estado e instalación de Radmin VPN |

## Por qué los juegos no se separan

Cada juego debe llegar al mismo resultado con los mismos mandos. Para eso, en red:

- **El tiempo es virtual.** El juego no lee el reloj del PC, así que un equipo más lento no cambia lo que pasa.
- **Cada entrada pertenece a un fotograma fijo.** Si falta la de otro jugador, el juego la espera.
- **Los hilos entregan en momentos fijos.** Los gráficos y el sonido se calculan en paralelo, pero el juego ve el resultado siempre en el mismo instante virtual.
- **Se parte de cero.** Cada sesión usa una carpeta vacía: sin Miis, partidas ni ajustes locales. Idioma y 50/60 Hz salen de la sala.
- **El Wii Remote real se convierte en entradas normales.** El juego nunca habla con él directamente.

Si cambias el motor, evita que algo que el juego pueda leer dependa del reloj real, del orden entre hilos, de números aleatorios del sistema o de los ajustes de cada PC.

## La sala

- Usa TCP y, por defecto, el puerto **41271**. La partida usa después el mismo número en UDP. Dura 30 minutos como máximo.
- Admite de 2 a 4 jugadores y exige la misma versión del lanzador en todos.
- Mensajes: `Join`, `Roster`, `Prepare`, `Acknowledge`, `Start` y los rechazos (`Full`, `Duplicate`, `Mismatch`, `Closed`).

La invitación son 45 bytes en Base32: tipo, IPv4, puerto, idioma, 60 Hz, clave de 32 bytes y 4 de comprobación. **Quien la tiene puede entrar**, y contiene la dirección del anfitrión. El mensaje que copia el lanzador puede llevar también el nombre y la contraseña de la red de Radmin.

## Protocolo UDP

Todos los números van en *little-endian*. Cabecera de 8 bytes: `WPNP`, versión (8), tipo, jugador y número de jugadores. Ningún paquete pasa de 512 bytes.

| Tipo | Contenido |
| :--- | :--- |
| 1 `HELLO` | Clave pública (32), nonce (16), huella de la compilación (8), indicadores, retraso, idioma, 60 Hz, panorámico, huella del disco (8) y MAC (16). 93 bytes en total |
| 2 `INPUT` | Último fotograma recibido (4), primer fotograma enviado (4), cantidad (1), hasta 24 entradas de 15 bytes, hasta 2 huellas de memoria (fotograma y 8 bytes) y la posición propia para igualar el ritmo |
| 3 `GOODBYE` | Este jugador cierra el juego. Se envía 6 veces |

`INPUT` y `GOODBYE` van cifrados: contador (8), datos y MAC (16).

**Cifrado** ([Monocypher](https://monocypher.org/)): intercambio X25519 con claves nuevas en cada partida, derivación con BLAKE2b usando la clave de la sala, y XChaCha20-Poly1305 en cada paquete. Una ventana de 64 paquetes descarta los repetidos.

## Retraso de los mandos

Una entrada se envía varios fotogramas antes de usarse, para que llegue a tiempo. Más margen aguanta mejor los cortes, pero se nota más.

- Empieza en el valor de la sala (4 fotogramas) y se mueve solo entre **2 y 12** (33-200 ms).
- Sube al momento si una respuesta tarda. Baja tras 3 segundos tranquilos, un fotograma cada 0,1 s.
- Cada PC elige el suyo. No afecta a la sincronización, porque cada entrada ya tiene su fotograma.
- El PC que va por delante alarga sus fotogramas hasta un 1 % para igualarse.
- Lo que no tiene respuesta se reenvía cada 4-50 ms, según lo que tarde la conexión. Así no se satura una VPN o una red móvil.

## Probar en un solo PC

Con el juego instalado, abre dos ventanas de PowerShell en su carpeta (`%LOCALAPPDATA%\WiiPartyCompiled` si no elegiste otra). En la primera:

```powershell
$env:WP_DETERMINISTIC = '1'
$env:WP_NET_ADDRS     = '127.0.0.1:41371,127.0.0.1:41372'
$env:WP_NET_SECRET    = '0123456789abcdef' * 4   # solo para pruebas
$env:WP_NET_BIND_LOCAL = '1'
$env:WP_LOG_FILE      = 'logs/red-0.log'
$env:WP_NET_SLOT      = '0'
.\bin\wiiparty.exe
```

En la segunda, lo mismo con `WP_NET_SLOT = '1'` y `logs/red-1.log`. En los registros deben aparecer líneas `state hash agrees`.

| Variable | Para qué sirve |
| :--- | :--- |
| `WP_NET_ADDRS` | Direcciones `IPv4:puerto` de todos, en el mismo orden (de 2 a 4) |
| `WP_NET_SLOT` | Cuál de ellas es este PC, desde 0 |
| `WP_NET_SECRET` | Clave de la sala: 64 cifras hexadecimales |
| `WP_NET_BIND_LOCAL` | `1` escucha solo en la dirección propia de la lista |
| `WP_NET_LANGUAGE`, `WP_NET_PAL60` | Idioma (`en de fr es it nl`) y 60 Hz (`1` o `0`) |
| `WP_INPUT_DELAY`, `WP_NET_MAX_DELAY` | Retraso inicial y máximo, en fotogramas |
| `WP_NET_LATENCY_MS`, `WP_NET_JITTER_MS`, `WP_NET_LOSS` | Imitan retraso, variación y pérdida (%) |
| `WP_NET_KBPS` | Imita una conexión con ese límite |
| `WP_NET_BURST` | Imita cortes: `<cada s>,<duración s>,<ms>` |
| `WP_GPU_THREAD`, `WP_RENDER_THREAD`, `WP_ONLINE_DSP` | `0` quita ese hilo, para comparar |
| `WP_TEST_VPN` | Solo en el lanzador: imita `missing`, `off`, `network` o `ready` |

| Código de salida | Significado |
| :--- | :--- |
| 2 | No se pudo empezar: versión, disco, ajustes o conexión |
| 3 | Los juegos se separaron. También es el fin del tiempo en una prueba con límite |
| 4 | Un jugador no envió un fotograma en 30 s |
| 20 | Otro jugador cerró el juego |
| 21 | Se perdió la conexión: 10 s sin recibir nada |

Si cambias el formato de los paquetes o cuándo ocurre algo dentro del juego, sube `kVersion` en `netplay.cpp`.

## Qué está probado y qué no

| Probado | Sin probar todavía |
| :--- | :--- |
| Partidas reales entre dos PC en casa, a 60 fps salvo cargas | Partidas completas de 3 y 4 jugadores (la sala sí, con 4 lanzadores en un PC) |
| Dos PC por Radmin VPN, uno con datos móviles: 58-60 fps | Jugadores en ciudades o países distintos |
| Wii Remote real durante la partida | Más de un Wii Remote real por PC (en red se usa uno) |
| Cierres y caídas de cualquiera de los dos | Instalar Radmin VPN desde el lanzador en un PC que no lo tenga |

**Límites conocidos:** los cortes de más de 200 ms detienen la imagen un momento. No se puede volver a entrar en una partida empezada. No se usan los Miis de cada jugador.

## Ideas para colaborar

- Conexión por internet sin VPN (STUN o un servidor que presente a los jugadores).
- Un retraso que tolere picos sueltos sin subir.
- Los Miis de cada jugador.
- Pruebas con 3 y 4 jugadores.

Las medidas y decisiones de cada versión están en [MEJORAS-WINDOWS.txt](../MEJORAS-WINDOWS.txt), secciones 12 y 14 a 21. Si algo falla, abre una [incidencia](../../../issues) con el texto de **Opciones → Crear informe**. Revísalo antes de publicarlo y no pegues tu invitación.
