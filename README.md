# Wii Party Compiled

Wii Party convertido en un programa de Windows, con su propio lanzador. No es un emulador: el código del juego se traduce y se compila en tu PC, a partir de **tu propia copia** del juego.

![El lanzador](imagenes/lanzador.png)

> **El juego no está incluido.** Aquí no hay ninguna ISO ni archivos del juego, y el programa tampoco los descarga.

## Qué necesitas

- Windows 10 u 11 de 64 bits.
- Tu copia de Wii Party en `.iso`. Probado con la versión europea (SUPP01).
- Unos 8 GB libres en el disco. Mejor con 8 GB de memoria o más.
- Internet durante la instalación.

## Instalar

1. Entra en **[Releases](../../releases/latest)** y descarga `Wii.Party.Compiled.zip`.
2. Haz clic derecho en el ZIP y elige **Extraer todo**.
3. Abre `Wii Party Compiled.exe`.
   Si Windows muestra un aviso azul, pulsa **Más información** y **Ejecutar de todas formas**. Sale porque el programa no tiene firma digital.
4. En **Disco**, pulsa **Elegir** y busca tu `.iso`.
5. Pulsa **Instalar** y espera. Tarda unos 40 minutos con 8 núcleos; en un portátil modesto puede pasar de una hora. Solo se hace una vez. No apagues ni suspendas el PC.
6. Pulsa **Jugar**.

## Controles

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

### Usar un Wii Remote real

1. El PC necesita Bluetooth.
2. En el lanzador, entra en **Controles** y busca **Emparejar un Wii Remote**.
3. Pulsa el botón rojo del mando (bajo la tapa de las pilas) y después **Emparejar**.
4. Solo hace falta la primera vez. Después basta con pulsar cualquier botón del mando y darle a **Jugar**.

No hace falta barra de sensores: se apunta con el ratón. La vibración está desactivada; se activa en **Esc → Controles**.

## Si algo falla

- **La instalación se para:** abre el programa y pulsa **Instalar** otra vez. Aprovecha lo que ya esté hecho.
- **El antivirus lo bloquea:** añade la carpeta de instalación a sus exclusiones. No desactives el antivirus.
- **Va lento:** en Opciones, pon la **Resolución interna** en Nativa.
- **Otro problema:** en Opciones, **Crear informe** guarda un archivo con los detalles.

Online y Mods todavía no funcionan. Son apartados preparados para más adelante.

## Para programadores

- `codigo-fuente/`: el motor, el traductor y el lanzador. Los cambios respecto al original están en `codigo-fuente/CAMBIOS.txt`.
- `MEJORAS-WINDOWS.txt`: qué se optimizó y cuánto se ganó. Nombra scripts de prueba que no se incluyen aquí.
- `compilar.ps1`: compila el lanzador. Espera las herramientas en `herramientas/`: MinGW-w64 (GCC 15.2) en `mingw/MinGW`, CMake 4.4.3 en `cmake/cmake-4.4.3-windows-x86_64`, Ninja en `ninja` y Python en `python`. Antes hay que crear la carpeta `para-compartir`.

## Créditos y licencia

- Versión modificada de [Wii Party Recomp](https://github.com/arelkair/wiiparty-recomp), de **Arel Kair** y sus colaboradores.
- Lanzador y versión de Windows: **Rafa_sbwr**.
- Licencia [GPL-3.0-or-later](LICENSE). Los componentes de terceros están en `codigo-fuente/THIRD_PARTY_NOTICES.md`.

Proyecto independiente, sin relación con Nintendo. Wii Party y sus personajes pertenecen a sus dueños.