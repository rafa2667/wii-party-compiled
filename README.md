# Wii Party Compiled

**Wii Party en tu PC con Windows, ahora con modo Online.**
**Wii Party on your Windows PC, now with online play.**

[![Descargar / Download](https://img.shields.io/badge/Descargar%20%2F%20Download-v1.1-E0157F?style=for-the-badge)](../../releases/latest)
[![Online](https://img.shields.io/badge/Online-disponible%20%2F%20available-1F6FD6?style=for-the-badge)](#-ya-puedes-jugar-online)
[![Windows](https://img.shields.io/badge/Windows-10%20%2F%2011%20x64-0078D4?style=for-the-badge)](#instalar)
[![Licencia / License](https://img.shields.io/badge/GPL--3.0--or--later-2EA44F?style=for-the-badge)](LICENSE)

**[Español](#español)** · **[English](#english)** · **[Documentación del Online](docs/ONLINE.md)** · **[Online documentation](docs/ONLINE.en.md)**

![Portada del lanzador, con los botones Jugar, Online y Mods](imagenes/lanzador.png)

---

## Español

Wii Party convertido en un programa de Windows, con su propio lanzador. No es un emulador: el código del juego se traduce y se compila en tu PC, a partir de **tu propia copia** del juego.

> **El juego no está incluido.** Aquí no hay ninguna ISO ni archivos del juego, y el programa tampoco los descarga.

### 🎉 ¡Ya puedes jugar Online!

Queda con tus amigos, cada uno en su PC, y jugad juntos a Wii Party. **Sin cuentas, sin suscripciones y sin configurar el router.**

![La página Online y una sala con dos jugadores lista para empezar](imagenes/online.png)

1. **Crea la sala.** La invitación se copia sola.
2. **Pégala en un chat.** Tus amigos copian el mensaje y pulsan **Pegar invitación**.
3. **Pulsa Empezar partida.** ¡A jugar!

- **En casa:** entre PC del mismo router.
- **Por internet:** con [Radmin VPN](https://www.radmin-vpn.com/), un programa gratuito de Famatech. El lanzador puede instalarlo y te guía la primera vez.
- **Con el mando que quieras:** teclado y ratón, mando de PC o un Wii Remote real en cada PC.
- **Pensado para conexiones de verdad:** se adapta solo a los cortes breves del wifi y a las redes lentas.
- **Conexión cifrada y directa:** las partidas no pasan por ningún servidor de este proyecto.

**Antes de empezar:**

- Todos necesitáis la misma versión del programa y del disco.
- La partida online empieza sin vuestros Miis ni guardados. Los vuestros no se tocan.
- Por internet, los mandos responden con algo más de retraso que en casa.
- No publiques la invitación: quien la tenga puede entrar.
- La sala admite 4 jugadores. Hasta ahora se han jugado partidas completas de 2. Si probáis con 3 o 4, [cuéntanos qué tal](../../issues).

¿Quieres saber cómo funciona por dentro? Está en la **[documentación técnica del Online](docs/ONLINE.md)**.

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
6. Pulsa **Jugar** u **Online**.

**¿Ya tenías la 1.0?** Descarga el ZIP nuevo, abre su `Wii Party Compiled.exe` y pulsa **Actualizar**.

Para quitarlo todo, usa `Desinstalar Wii Party Compiled.exe`, que viene en el ZIP.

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

### Si algo falla

- **La instalación se para:** abre el programa y pulsa **Instalar** otra vez. Aprovecha lo que ya esté hecho.
- **El antivirus lo bloquea:** añade la carpeta de instalación a sus exclusiones. No desactives el antivirus.
- **Va lento:** en Opciones, pon la **Resolución interna** en Nativa.
- **No se puede entrar en la sala:** si Windows pregunta por el cortafuegos, permite el acceso al lanzador y al juego. Por internet, comprobad que estáis en la misma red de Radmin VPN.
- **El Online va a tirones:** acércate al router o usa un cable de red, y cierra las descargas.
- **Otro problema:** en Opciones, **Crear informe** guarda un archivo con los detalles. Puedes contarlo en [Issues](../../issues).

El apartado Mods todavía no funciona. Está preparado para más adelante.

### Para desarrolladores

| Qué | Dónde |
| :--- | :--- |
| Cómo funciona el Online: protocolo, cifrado, sincronización y pruebas | [docs/ONLINE.md](docs/ONLINE.md) |
| Motor, traductor y lanzador | [codigo-fuente/](codigo-fuente) |
| Cambios respecto al proyecto original | [codigo-fuente/CAMBIOS.txt](codigo-fuente/CAMBIOS.txt) |
| Qué se optimizó y cuánto se ganó | [MEJORAS-WINDOWS.txt](MEJORAS-WINDOWS.txt) (nombra scripts de prueba que no se incluyen aquí) |

`compilar.ps1` compila el lanzador. Espera las herramientas en `herramientas/`: MinGW-w64 (GCC 15.2) en `mingw/MinGW`, CMake 4.4.3 en `cmake/cmake-4.4.3-windows-x86_64`, Ninja en `ninja` y Python en `python`. Antes hay que crear la carpeta `para-compartir`.

¿Quieres colaborar? En la documentación del Online hay una [lista de ideas](docs/ONLINE.md#ideas-para-colaborar). Nunca subas archivos del juego.

### Créditos y licencia

- Versión modificada de [Wii Party Recomp](https://github.com/arelkair/wiiparty-recomp), de **Arel Kair** y sus colaboradores, que también crearon la base del juego en red.
- Lanzador y versión de Windows: **Rafa_sbwr**.
- Licencia [GPL-3.0-or-later](LICENSE). Los componentes de terceros están en [THIRD_PARTY_NOTICES.md](codigo-fuente/THIRD_PARTY_NOTICES.md).

Proyecto independiente, sin relación con Nintendo ni con Famatech. Wii Party y sus personajes pertenecen a sus dueños.

---

## English

Wii Party turned into a Windows program, with its own launcher. It is not an emulator: the game's code is translated and compiled on your PC, from **your own copy** of the game.

> **The game is not included.** There is no ISO and there are no game files here, and the program does not download them.

### 🎉 Online play is here!

Get your friends together, each on their own PC, and play Wii Party with them. **No accounts, no subscriptions and no router setup.**

1. **Create the room.** The invitation is copied automatically.
2. **Paste it in a chat.** Your friends copy the message and click **Paste invitation**.
3. **Click Start match.** Let's play!

- **At home:** between PCs on the same router.
- **Over the internet:** with [Radmin VPN](https://www.radmin-vpn.com/), a free program by Famatech. The launcher can install it and guides you the first time.
- **With the controller you like:** keyboard and mouse, a PC gamepad or one real Wii Remote per PC.
- **Made for real connections:** it adapts by itself to short wifi drops and slow networks.
- **Encrypted and direct:** matches do not go through any server of this project.

**Before you start:**

- Everyone needs the same version of the program and of the disc.
- Online matches start without your Miis or saves. Yours are not touched.
- Over the internet, controls respond a little later than at home.
- Do not post the invitation publicly: anyone who has it can join.
- Rooms take 4 players. So far, full matches have been played with 2. If you try 3 or 4, [tell us how it goes](../../issues).

Want to know how it works inside? Read the **[online technical documentation](docs/ONLINE.en.md)**.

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
6. Click **Play** or **Online**.

**Already have 1.0?** Download the new ZIP, open its `Wii Party Compiled.exe` and click **Update**.

To remove everything, use `Desinstalar Wii Party Compiled.exe` (the uninstaller), included in the ZIP.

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

### If something goes wrong

- **The installation stops:** open the program and click **Install** again. It reuses what is already done.
- **Your antivirus blocks it:** add the installation folder to its exclusions. Do not turn the antivirus off.
- **It runs slowly:** lower **Internal resolution** in Options.
- **You cannot join the room:** if Windows asks about the firewall, allow access for the launcher and the game. Over the internet, check that you are all in the same Radmin VPN network.
- **Online play stutters:** move closer to the router or use a network cable, and stop any downloads.
- **Anything else:** in Options, **Create report** saves a file with the details. You can tell us in [Issues](../../issues).

The Mods section does not work yet. It is a placeholder for later.

### For developers

| What | Where |
| :--- | :--- |
| How online play works: protocol, encryption, sync and testing | [docs/ONLINE.en.md](docs/ONLINE.en.md) |
| Engine, recompiler and launcher | [codigo-fuente/](codigo-fuente) |
| Changes from the original project (in Spanish) | [codigo-fuente/CAMBIOS.txt](codigo-fuente/CAMBIOS.txt) |
| What was optimised and how much it gained (in Spanish) | [MEJORAS-WINDOWS.txt](MEJORAS-WINDOWS.txt) (it names test scripts that are not included here) |

`compilar.ps1` builds the launcher. It expects the tools in `herramientas/`: MinGW-w64 (GCC 15.2) in `mingw/MinGW`, CMake 4.4.3 in `cmake/cmake-4.4.3-windows-x86_64`, Ninja in `ninja` and Python in `python`. Create the `para-compartir` folder first.

Want to help? The online documentation has a [list of ideas](docs/ONLINE.en.md#ideas-for-contributing). Never upload game files.

### Credits and licence

- Modified version of [Wii Party Recomp](https://github.com/arelkair/wiiparty-recomp), by **Arel Kair** and contributors, who also created the foundation of network play.
- Launcher and Windows version: **Rafa_sbwr**.
- Licensed under [GPL-3.0-or-later](LICENSE). Third-party components are listed in [THIRD_PARTY_NOTICES.md](codigo-fuente/THIRD_PARTY_NOTICES.md).

Independent project, not affiliated with Nintendo or Famatech. Wii Party and its characters belong to their owners.
