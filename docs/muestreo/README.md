# Muestreo real de la tabla de bases de tiempo (resuelto)

> **Resuelto el 30-nov-2026** (ver §6, Resultados). La hipótesis de §1 estaba al revés: la
> entrada 0 no muestreaba más lento, sino **más rápido** (125 MS/s, el máximo del aparato). El
> registro `fast` es un selector, no parte del divisor. El resto del documento se conserva como
> registro de la investigación.

Estado al 30-nov-2026 (antes de la corrección): **fallo encontrado, sin corregir.** Con la base de tiempos más rápida de
`kSlowTimebaseTable` (entrada 0, que declara **33,33 MS/s**), todas las medidas de tiempo salen
~**3,75 veces más largas**: una cuadrada de 100 kHz se mide como 26,67 kHz. Con la entrada 3
(2,08 MS/s) las medidas son exactas. Este documento explica cómo usar el generador ESP32 como
referencia para medir el muestreo real de cada entrada, encontrar la causa y corregirla.

## 1. Lo que se observó (GUI `dso5200-openhantek` e853223, DSO-5200A, CH1 en DC, sonda ×1)

| Señal del ESP32 (real) | Base de tiempos GUI | Muestreo declarado | Medida de la GUI |
|---|---|---|---|
| 998,40 Hz, 25 % | 500 µs/div | 2,0833 MS/s (entrada 3) | **998,4 Hz** ✔ exacto |
| 10 000 Hz, 25 % | 500 µs/div | 2,0833 MS/s (entrada 3) | **10,00 kHz** ✔ |
| 10 000 Hz, 25 % | 20 µs/div | 33,333 MS/s (entrada 0) | 4,15 kHz ✘ (1 solo ciclo en pantalla); pulso alto de ~92 µs en vez de 25 µs (×3,7) |
| 100 000 Hz, 25 % | 20 µs/div | 33,333 MS/s (entrada 0) | **26,67 kHz** ✘ (×3,75) |
| 100 000 Hz, 25 % | 50 µs/div | 33,333 MS/s (entrada 0) | 26,67 kHz ✘, y la traza se corta hacia el 60 % de la pantalla |

- La tensión (0–3,4 V) y el duty (media 0,82 V = 25 %) se miden bien en todos los casos: el
  fallo es solo de **tiempo**.
- Lo de "se corta a 50 µs/div" encaja con el código: `doSetRecordTime(500 µs)` elige la
  entrada 0 (ventana declarada 307 µs, error logarítmico 0,488 frente a 0,493 de la entrada 1),
  así que la GUI dibuja 307 µs en una pantalla de 500 µs.
- Hipótesis: con la entrada 0 el aparato muestrea a ~**8,9 MS/s** (33,33 / 3,75), pero el núcleo
  declara 33,33 MS/s. Eso estira todas las medidas de tiempo por el mismo factor.
  **(Equivocada: ver §6. Muestrea a 125 MS/s = 33,33 × 3,75; cada muestra dura menos de lo que
  se cree, así que caben 3,75 veces más muestras por periodo y la frecuencia sale más baja.)**

## 2. Sospechosa: entrada 0 de `kSlowTimebaseTable` (`src/device/dso5200.cpp:85`)

Divisor = `2·(0x10000 − slow) + 4 − fast`, muestreo = 100 MHz / divisor, 10 240 muestras:

| Entrada | fast, slow | Divisor | Muestreo declarado | Ventana declarada | Verificado con señal rápida |
|---|---|---|---|---|---|
| **0** | **3, 0xFFFF** | 3 | **33,333 MS/s** | 0,307 ms | ✘ **falla (×3,75)** |
| 1 | 2, 0xFFFD | 8 | 12,5 MS/s | 0,819 ms | **sin probar** |
| 2 | 2, 0xFFF8 | 18 | 5,556 MS/s | 1,843 ms | **sin probar** |
| 3 | 2, 0xFFE9 | 48 | 2,0833 MS/s | 4,915 ms | ✔ (998,4 Hz exactos) |
| 4–11 | 2, … | 100…19998 | 1 MS/s … 5 kS/s | 10 ms … 2 s | con CAL 1 kHz (README) |

Por qué la entrada 0 es la sospechosa:

- Es la **única con `fast=3`**. El README cuenta que el aparato *no* respeta la fórmula con
  cualquier `fast` (con `fast=4` la captura salía mal y se arregló pasando a `fast=2`). Nadie ha
  comprobado que respete `fast=3`.
- La verificación de la tabla (README, "1, 2, 2, 2, 6, 12, 35… ciclos") se hizo con una señal de
  **1 kHz**. En 0,3 ms no cabe ni un ciclo de 1 kHz, así que esa prueba no podía detectar el
  fallo en las entradas 0–2. De hecho, "1 ciclo" en la entrada 0 encaja con una ventana real de
  ~1,15 ms (= 10 240 / 8,9 MS/s), no con 0,3 ms.
- Ojo también con el camino `fastRate` (un solo canal activo y ventana < 307 µs,
  `doSetRecordTime` línea ~410): tampoco tiene verificación con señal rápida.

## 3. La referencia: generador de señales ESP32

Proyecto: `~/proyectos/generador_esp32` (firmware ESP-IDF, manual en `docs/manual.md`). Su
frecuencia sale del cristal de 40 MHz del ESP32 (error de decenas de ppm), mucho más precisa que
lo que se quiere medir aquí. **Ya está validado contra este mismo osciloscopio**: la GUI midió
998,4 Hz con la entrada 3, que es exactamente lo que el ESP32 genera cuando se le pide 1 kHz
(ver la tabla siguiente).

### Conexión

| ESP32 DevKit V1 (30 pines) | DSO-5200A |
|---|---|
| **D18** (fila de abajo, entre D5 y D19): cuadrada | Punta CH1 |
| **GND** (fila de abajo, junto a 3V3) | Pinza de masa |

- Señal de 0 a 3,3 V. En el DSO: DC, 1 V/div, sonda y software en el mismo factor (×1/×1).
- **No usar el GND de la fila de arriba**: está pegado a VIN (5 V del USB). Un roce de la pinza
  cortocircuita la alimentación y el portátil corta el USB (pasó varias veces el 30-nov).
- La senoidal (D25, DAC) **no** sirve de referencia para esto: va de 10 Hz a 50 kHz y con
  pocos puntos por ciclo a alta frecuencia. Usar siempre la cuadrada.

### Frecuencias exactas que genera (cuadrada, LEDC a 80 MHz)

El LEDC divide 80 MHz con un divisor fraccional de 8 bits; no todas las frecuencias son exactas.
**Usar las exactas** como referencia:

| Se pide | Genera de verdad | Error |
|---|---|---|
| 1 000 Hz | 998,40 Hz | −0,160 % |
| 10 000 Hz | 10 000,00 Hz | exacta |
| 25 000 Hz | 25 000,00 Hz | exacta |
| 50 000 Hz | 50 000,00 Hz | exacta |
| 100 000 Hz | 100 000,00 Hz | exacta |
| 125 000 Hz | 125 000,00 Hz | exacta |
| 200 000 Hz | 200 000,00 Hz | exacta |
| 250 000 Hz | 250 000,00 Hz | exacta |
| 300 000 Hz | 299 625,47 Hz | −0,125 % |

(Fórmula: `generador_esp32/main/gen_logic.c`, `gen_square_resolution` + `gen_ledc_divisor`.)

### Control desde este equipo

```sh
python3 docs/muestreo/herramientas/generador_esp32.py "wave square" "freq 100000" "duty 50"
```

- El ESP32 aparece como `/dev/ttyUSB0` (CP2102); el DSO-5200 no usa ttyUSB, no se confunden.
- **Al abrir el puerto serie la placa se reinicia** y vuelve a su valor por defecto (cuadrada
  1 kHz al 50 %). Por eso hay que mandar siempre `wave` + `freq` + `duty` juntos. Al cerrar el
  puerto la placa sigue generando lo último que se le mandó.
- Comandos de su consola: `wave square|sine|none`, `freq <Hz>`, `duty <0-100>`, `amp <0-255>`,
  `start`, `stop`, `sweep <f1> <f2> [pasos] [ms]`, `status`.

## 4. Procedimiento para medir el muestreo real de cada entrada

Solo un programa puede usar el USB del DSO: **cerrar la GUI** antes de usar la CLI.

1. Generador a 100 kHz exactos, duty 50 %:
   ```sh
   python3 docs/muestreo/herramientas/generador_esp32.py "wave square" "freq 100000" "duty 50"
   ```
2. CLI del osciloscopio en una terminal (los dos canales activos, para no entrar en el camino
   `fastRate`):
   ```
   ./build/dso5200basic --debug      # --debug: traza applyTimebaseTableEntry(index=…) a stderr
   > channel both
   > coupling 1 dc
   > volts 1 1
   > trigger 1.5
   > timebase 80us         # se elige la ventana más corta que cubra lo pedido (ver §6.2)
   > start
   ```
   Confirmar en stderr que la entrada elegida es la esperada
   (`applyTimebaseTableEntry(index=…)`).
3. En otra terminal, medir:
   ```sh
   python3 docs/muestreo/herramientas/medir_frecuencia.py --ref 100000 --frames 10
   ```
   Da la frecuencia medida con el muestreo declarado y el **muestreo real estimado**
   (`declarado × f_real / f_medida`).
4. Repetir para las entradas 0, 1, 2 y 3 (la 3 es el control: debe dar factor 1,000).
5. **Descartar aliasing:** repetir cada entrada con otra frecuencia (por ejemplo 25 kHz). Si el
   muestreo real estimado coincide con las dos frecuencias, la medida es buena; si no, la señal
   está por encima de la mitad del muestreo real y hay que bajarla.
6. Probar también un solo canal (`channel 1`) con `timebase 100us` para el camino `fastRate`.

Herramienta comprobada contra `--simulate` (30-nov-2026): mide 3 kHz y 6 kHz con < 0,5 % de
error con solo 3–6 ciclos en la ventana; con señales reales de 100 kHz hay cientos de ciclos y
la precisión es mucho mejor.

## 5. Corrección y criterios de aceptación

Opciones, por orden de preferencia (decidir con las medidas del paso 4):

1. **Sustituir la entrada 0 por un par que el aparato respete con `fast=2`**, p. ej.
   `{2, 0xFFFF}` (divisor 4 → 25 MS/s, ventana 0,41 ms) y comprobarlo con el procedimiento.
2. **Capturar el par que usa el software oficial de Windows** en su base de tiempos más rápida
   (método en `docs/CAPTURA_USB_WINDOWS.txt`) y copiarlo, como se hizo con `fast=2`.
3. Si no hay par fiable, **declarar el muestreo real medido** para esa entrada o quitarla de la
   tabla (y documentar que la base de tiempos más rápida es la siguiente).

Se da por corregido cuando:

- Con 100 kHz y 25 kHz del ESP32, **todas** las entradas 0–3 (y el camino `fastRate` si se
  mantiene) dan un factor declarado/real entre 0,995 y 1,005.
- En la GUI recompilada, una cuadrada de 100 kHz se mide como ~100 kHz a 20 µs/div y la traza
  llena la pantalla a 50 µs/div.
- El README tiene una nota de verificación en hardware con fecha, como las demás correcciones
  (regla de `AGENTS.md`: no fiarse de afirmaciones sin esa nota).
- No se toca el `fast=2` de las entradas 1–11 sin medirlas antes (ver gotchas de `AGENTS.md`).

## 6. Resultados

Medido el 30-nov-2026 con la CLI y `medir_frecuencia.py`, ESP32 con cuadradas exactas de 25, 100
y 250 kHz al 50 %, CH1 en DC. Dispersión entre frames ≤ 0,01 % en todos los casos; el mismo
muestreo con las tres frecuencias, así que no hay aliasing.

### 6.1 Qué hace de verdad el registro `fast` (dos canales, prueba con `slow` variable)

| `fast` | `slow` probados | Muestreo real |
|---|---|---|
| 3 | 0xFFFF, 0xFFFE | **125 MS/s fijos** (ignora `slow`) |
| 1 | 0xFFFF, 0xFFFE, 0xFFF0 | **100 MS/s fijos** |
| 0 | 0xFFFF, 0xFFFE | **50 MS/s fijos** |
| 2 | 0xFFFF, 0xFFFE, 0xFFFD, 0xFFFC, 0xFFF8, 0xFFE9 | 100 MHz / (2·(0x10000−slow)+2): 25; 16,67; 12,5; 10; 5,556; 2,083 MS/s ✔ |

En el modo rápido de un canal (`channel 1`, `updateSamplerate(1, true)`, registro `fast=3`) el
aparato muestrea a **250 MS/s**; el núcleo declaraba 200 MS/s (factor 0,8).

### 6.2 Corrección (núcleo, `src/device/dso5200.cpp`)

- Cada entrada de `kSlowTimebaseTable` lleva su muestreo medido. El principio de la tabla es ahora
  125, 100, 50 y 25 MS/s (ventanas de 81,92; 102,4; 204,8 y 409,6 µs), seguido de las entradas
  `fast=2` de antes, que ya eran correctas.
- Con un canal, la entrada más rápida se sirve en el modo rápido a 250 MS/s (20 480 muestras,
  misma ventana de 81,92 µs). El modo rápido con otros divisores no se usa (sin verificar).
- Segundo commit: como con `fast=2` cualquier `slow` sigue la fórmula, se añadieron 16,67, 10, 5 y
  2 MS/s (`slow` 0xFFFE, 0xFFFC, 0xFFF7, 0xFFE8; ventanas de 0,61; 1,02; 2,05 y 5,12 ms).
  `doSetRecordTime` elige ahora la ventana más corta que cubre la pantalla pedida (1 % de
  tolerancia), en vez de la más cercana en escala logarítmica, que podía quedar más corta: a 50,
  100, 200 y 500 µs/div la traza llenaba solo el 82, 82, 92 y 98 % de la pantalla. Ahora cada
  base de tiempo 1-2-5 de la GUI recibe una ventana del 102 %.

### 6.3 Verificación después de la corrección (frecuencia medida por la CLI)

| `timebase` | Muestreo | 100 kHz | 25 kHz |
|---|---|---|---|
| 80us | 125 MS/s | 100 005 Hz | 25 001,5 Hz |
| 100us | 100 MS/s | 100 006 Hz | 25 001,6 Hz |
| 200us | 50 MS/s | 100 004 Hz | 25 001,4 Hz |
| 400us | 25 MS/s | 100 002 Hz | 25 000,6 Hz |
| 800us | 12,5 MS/s | 100 002 Hz | 25 001,3 Hz |
| 1800us | 5,556 MS/s | 100 011 Hz | 25 002,7 Hz |
| 5ms | 2,083 MS/s | 100 003 Hz | 25 001,6 Hz |
| 80us, un canal | 250 MS/s | 100 002 Hz | (250 kHz: 250 005 Hz) |

Las entradas nuevas del segundo commit (100 kHz; 10 kHz para las lentas): 600us → 16,667 MS/s,
100 009 Hz; 1ms → 10 MS/s, 100 009 Hz; 2ms → 5 MS/s, 100 009 Hz; 5ms → 2 MS/s, 100 000 Hz;
10ms → 1 MS/s, 10 001 Hz; 20ms → 0,5 MS/s, 10 001 Hz; 50ms → 0,2008 MS/s, 10 001 Hz.
En la GUI recompilada, 100 kHz se mide como 100,0 kHz a 20 y 50 µs/div y la traza llena la
pantalla (20 y 50 ciclos).

Todas dentro de ±0,011 % (el +0,005 % común es el cristal del ESP32). El flanco de disparo cae a
1–6 muestras (16–40 ns) del centro del registro en todas las velocidades nuevas, con uno y con dos
canales.
