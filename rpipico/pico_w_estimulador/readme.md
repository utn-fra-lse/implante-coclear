# `pico_w_estimulador` — Receptor PIO, Estimulador y Monitor Web (RP2040 / Pico W)

Firmware para **Raspberry Pi Pico W (RP2040)** que recibe tramas de 16 bits (por **PIO**, **USB CDC** o **API REST**), valida bit de control y paridad, configura dos DACs I2C (`MCP4725`), selecciona el electrodo mediante shift register SPI y dispara pulsos en el medio puente PWM con deadtime. Incluye interfaz web embebida sobre lwIP HTTPd para prueba manual y monitoreo en vivo de la recepción PIO.

## 1. Arquitectura y captura PIO RX

- **PIO RX (`pwm_capture.pio` en `pio0`)**: corre a **12 MHz** (`1 tick = 1/6 µs`), con FIFOs unidos en recepción (`PIO_FIFO_JOIN_RX` = 8 palabras / 64 µs de margen).
- **ISR (`pio_irq_handler`)**: corre desde **SRAM** (`__not_in_flash_func`), con **prioridad máxima (`0`)** sobre Wi-Fi/HTTP/USB/PWM y comparaciones puras en enteros (sin `float`):
  - Bit `0` (~3.0 µs): `7..22` ticks (`1.17..3.67 µs`).
  - Sync `NO_BIT` (~4.5 µs): `23..30` ticks (`3.83..5.00 µs`) → reinicia índice de bit.
  - Bit `1` (~6.0 µs): `31..51` ticks (`5.17..8.50 µs`).
  - Timeout por inactividad (`> 100 µs`) y detección de `RXSTALL` reinician la trama e incrementan el contador de `Drops`.
- **Etapa de estimulación (`process_trama`)**:
  - Valida `bit 15 == 1` y paridad par total. Las tramas inválidas se registran para diagnóstico pero no accionan DACs/PWM ni actualizan `ultima_trama`.
  - Decodifica `int10` en complemento a 2: positivo → `DAC1`, negativo → `DAC2` (con clamp seguro a `4095`).
  - Selecciona el electrodo (`0b11 << (2 * n_estimulo)`) por SPI0 y dispara un ciclo PWM complementario (~1 ms) con apagado de DACs en `on_pwm_wrap()`. Re-dispara `ultima_trama` cada `500 µs` mientras no llegue una nueva trama.

## 2. Pinout

| Bloque | Señal | GPIO | Detalle |
|---|---|---|---|
| PIO RX | `PIN_TRAMA_IN` | `2` | Entrada PWM demodulada o cable directo desde `pico2_mic_dsp` (`GPIO 2`) + GND común |
| Shift register (SPI0) | `MOSI` / `SCK` | `3` / `6` | 16 bits, Modo 0, 500 kHz |
| Shift register (ctrl) | `STORAGE_CLK` / `CLEAR` / `OUT_EN` | `0` / `1` / `4` | Latch RCLK, clear activo bajo, OE activo bajo |
| Medio puente PWM | `PWM_UP` / `PWM_EN` / `PWM_DOWN` | `7` / `8` / `9` | 10 MHz clock, `PWM_WRAP = 5000` (phase-correct, ~1 ms), `deadtime = 200` ticks |
| DACs I2C0 | `SDA` / `SCL` | `12` / `13` | 400 kHz, `MCP4725` en `0x60` (positivo) y `0x61` (negativo) |
| Hardware PCB | `PIN_PUENTE_3v3` | `11` | Entrada Hi-Z sin pulls (puente físico de 3.3 V) |

## 3. Red Wi-Fi y API HTTP / Monitor Web

Configurar credenciales en `api_rest/api_rest.h` antes de compilar:
```c
#define WIFI_SSID     "TU_RED"
#define WIFI_PASSWORD "TU_PASSWORD"
```
Al iniciar (modo STA), imprime por USB serial la IP asignada y levanta el servidor HTTP en el puerto `80`:

| Endpoint | Método | Función |
|---|---|---|
| `/` (`/index.shtml`) | `GET` | Panel web: selector de fuente, control manual de 16 electrodos y monitor PIO en vivo |
| `/api/source` | `POST` | Cambia la fuente activa (`source=PIO` \| `USB` \| `REST`). Default al arrancar: `PIO` |
| `/api/estimulo` | `POST` | Inyecta una trama hex (`data=0x8080`) en `g_queue` |
| `/pio_status.shtml` | `GET` | Respuesta SSI JSON (`src`, `ok`, `err`, `p` pulsos, `d` drops, `seq`, buffer circular `f` de últimas 8 tramas) |

> **Nota**: La consola web hace polling a `/pio_status.shtml` cada 400 ms únicamente cuando la fuente activa es `PIO` (con botón `Pausar/Reanudar`).

## 4. Build y flasheo

Requiere **Pico SDK 2.3.1**, toolchain `arm-none-eabi-gcc` (15.2) y `cmake` + `ninja`. El contenido de `api_rest/content/` (`index.shtml`, `pio_status.shtml`, `404.html`) se empaqueta automáticamente en `pico_fsdata.inc` durante el build.

```bash
cd rpipico/pico_w_estimulador
cmake -B build -G Ninja
cmake --build build -j
```

Salida generada: `build/pico_w_estimulador.uf2` (copiar a la Pico W en modo BOOTSEL).
