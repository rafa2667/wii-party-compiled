# Wii Party Compiled

**Wii Party PC port for Windows (static recompilation), with an easy installer.**
**Port de Wii Party para PC con Windows (recompilación estática), con un instalador sencillo.**

**[Español](#español)** · **[English](#english)** · **[Descargar / Download](../../releases/latest)**

![Wii Party Compiled](imagenes/lanzador.png)

## Español

Wii Party convertido en un programa de Windows, con su propio lanzador. No es un emulador: el código del juego se traduce y se compila en tu PC, a partir de **tu propia copia** del juego.

> **El juego no está incluido.** Aquí no hay ninguna ISO ni archivos del juego, y el programa tampoco los descarga.

### Qué necesitas

- Windows 10 u 11 de 64 bits.
- Tu copia de Wii Party en `.iso`. Probado con la versión europea (SUPP01).
- Unos 8 GB libres en el disco. Mejor con 8 GB de memoria o más.
- Internet durante la instalación.

### Instalar

1. Entra en **[Releases](../../releases/latest)** y descarga `Wii.Party.Compiled.zip`.
2. Haz clic derecho en el ZIP y elige **Extraer todo**.
3. Abre `Wii Party Compiled.exe`.
   Si Windows muestra un aviso azul, pulsa **Más información** y **Ejecutar de todas formas**. Sale porque el programa no tiene firma digital.
4. En **Disco**, pulsa **Elegir** y busca tu `.iso`.
5. Pulsa **Instalar** y espera. Tarda unos 40 minutos con 8 núcleos; en un portátil modesto puede pasar de una hora. Solo se hace una vez. No apagues ni suspendas el PC.
6. Pulsa **Jugar**.

### Controles

Se juega con teclado y ratón, con mandos de PC o con Wii Remotes reales. Las teclas se ven y se cambian en **Controles**, dentro del lanzador.

| Wii Remote | Teclado y ratón |
| :--- | :--- |
| Apuntar | Ratón |
| A / B | Clic izquierdo / clic derecho |
| Cruceta | Flechas o W A S D |
| 1 / 2 | 1 / 2 |
| + / − / HOME | + / − / H |
| Agitar | Clic central o Mayús izquierda |

- **Esc**: opciones y **Cerrar juego**.
- **F11**: pantalla completa.

#### Usar un Wii Remote real

1. El PC necesita Bluetooth.
2. En el lanzador, entra en **Controles** y busca **Emparejar un Wii Remote**.
3. Pulsa el botón rojo del mando (bajo la tapa de las pilas) y después **Emparejar**.
4. Solo hace falta la primera vez. Después basta con pulsar cualquier botón del mando y darle a **Jugar**.

No hace falta barra de sensores: se apunta con el ratón. La vibración está desactivada; se activa en **Esc → Controles**.

### Jugar online

De 2 a 4 jugadores, cada uno en su PC, con la misma versión del programa y del disco. En **Online**, elige **En casa** (mismo router) o **Por internet**.

1. Uno pulsa **Crear sala**. La invitación se copia sola: pégala en un chat con los demás.
2. Los demás copian el mensaje entero y pulsan **Pegar invitación**.
3. Cuando estéis todos, el que creó la sala pulsa **Empezar partida**.

Para jugar por internet se usa [Radmin VPN](https://www.radmin-vpn.com/), un programa gratuito de Famatech. El lanzador puede instalarlo y te guía la primera vez. Los mandos responden con algo más de retraso que en casa. No publiques la invitación: quien la tenga puede entrar.

### Si algo falla

- **La instalación se para:** abre el programa y pulsa **Instalar** otra vez. Aprovecha lo que ya esté hecho.
- **El antivirus lo bloquea:** añade la carpeta de instalación a sus exclusiones. No desactives el antivirus.
- **Va lento:** en Opciones, pon la **Resolución interna** en Nativa.
- **Otro problema:** en Opciones, **Crear informe** guarda un archivo con los detalles.

Mods todavía no funciona. Es un apartado preparado para más adelante.

### Para programadores

- `codigo-fuente/`: el motor, el traductor y el lanzador. Los cambios respecto al original están en `codigo-fuente/CAMBIOS.txt`.
- `MEJORAS-WINDOWS.txt`: qué se optimizó y cuánto se ganó. Nombra scripts de prueba que no se incluyen aquí.
- `compilar.ps1`: compila el lanzador. Espera las herramientas en `herramientas/`: MinGW-w64 (GCC 15.2) en `mingw/MinGW`, CMake 4.4.3 en `cmake/cmake-4.4.3-windows-x86_64`, Ninja en `ninja` y Python en `python`. Antes hay que crear la carpeta `para-compartir`.

### Créditos y licencia

- Versión modificada de [Wii Party Recomp](https://github.com/arelkair/wiiparty-recomp), de **Arel Kair** y sus colaboradores.
- Lanzador y versión de Windows: **Rafa_sbwr**.
- Licencia [GPL-3.0-or-later](LICENSE). Los componentes de terceros están en `codigo-fuente/THIRD_PARTY_NOTICES.md`.

Proyecto independiente, sin relación con Nintendo. Wii Party y sus personajes pertenecen a sus dueños.

---

## English

Wii Party turned into a Windows program, with its own launcher. It is not an emulator: the game's code is translated and compiled on your PC, from **your own copy** of the game.

> **The game is not included.** There is no ISO and there are no game files here, and the program does not download them.

### What you need

- 64-bit Windows 10 or 11.
- Your own copy of Wii Party as an `.iso`. Tested with the European version (SUPP01).
- About 8 GB of free disk space. 8 GB of memory or more is recommended.
- Internet access during the installation.

### Install

1. Go to **[Releases](../../releases/latest)** and download `Wii.Party.Compiled.zip`.
2. Right-click the ZIP and choose **Extract All**.
3. Open `Wii Party Compiled.exe`.
   If Windows shows a blue warning, click **More info** and then **Run anyway**. It appears because the program has no digital signature.
4. Under **Disc**, click **Choose** and pick your `.iso`.
5. Click **Install** and wait. It takes about 40 minutes with 8 cores, and can take over an hour on a modest laptop. You only do it once. Do not turn off the PC or let it sleep.
6. Click **Play**.

### Controls

Play with keyboard and mouse, PC gamepads or real Wii Remotes. You can see and change the keys under **Controls** in the launcher.

| Wii Remote | Keyboard and mouse |
| :--- | :--- |
| Point | Mouse |
| A / B | Left click / right click |
| D-pad | Arrow keys or W A S D |
| 1 / 2 | 1 / 2 |
| + / − / HOME | + / − / H |
| Shake | Middle click or left Shift |

- **Esc**: options and **Quit game**.
- **F11**: full screen.

#### Using a real Wii Remote

1. Your PC needs Bluetooth.
2. In the launcher, open **Controls** and find **Pair a Wii Remote**.
3. Press the red button on the remote (under the battery cover), then click **Pair**.
4. You only need to do this once. After that, press any button on the remote and click **Play**.

No sensor bar is needed: you point with the mouse. Vibration is off by default; turn it on in **Esc → Controls**.

### Playing online

2 to 4 players, each on their own PC, with the same version of the program and of the disc. Under **Online**, choose **At home** (same router) or **Over the internet**.

1. One player clicks **Create room**. The invitation is copied automatically: paste it in a chat with the others.
2. The others copy the whole message and click **Paste invitation**.
3. When everyone is in, the player who created the room clicks **Start match**.

Playing over the internet uses [Radmin VPN](https://www.radmin-vpn.com/), a free program by Famatech. The launcher can install it and guides you the first time. Controls respond a little later than at home. Do not post the invitation publicly: anyone who has it can join.

### If something goes wrong

- **The installation stops:** open the program and click **Install** again. It reuses what is already done.
- **Your antivirus blocks it:** add the installation folder to its exclusions. Do not turn the antivirus off.
- **It runs slowly:** lower **Internal resolution** in Options.
- **Anything else:** in Options, **Create report** saves a file with the details.

Mods does not work yet. It is a placeholder for later.

### For developers

- `codigo-fuente/`: the engine, the recompiler and the launcher. Changes from the original are listed in `codigo-fuente/CAMBIOS.txt` (in Spanish).
- `MEJORAS-WINDOWS.txt`: what was optimised and how much it gained (in Spanish).
- `compilar.ps1`: builds the launcher. The tools it needs are listed in the Spanish section above.

### Credits and licence

- Modified version of [Wii Party Recomp](https://github.com/arelkair/wiiparty-recomp), by **Arel Kair** and contributors.
- Launcher and Windows version: **Rafa_sbwr**.
- Licensed under [GPL-3.0-or-later](LICENSE). Third-party components are listed in `codigo-fuente/THIRD_PARTY_NOTICES.md`.

Independent project, not affiliated with Nintendo. Wii Party and its characters belong to their owners.
