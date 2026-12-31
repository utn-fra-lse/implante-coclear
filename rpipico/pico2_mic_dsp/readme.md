# `pico2_mic_dsp` — Adquisición, DSP/FFT y Transmisión PIO (RP2350 / Pico 2)

Firmware multicore para **Raspberry Pi Pico 2 (RP2350)** encargado de adquirir audio a **16 kHz** (desde micrófono ADC o desde PC vía USB CDC), calcular el espectro por bloques de 256 muestras (`FFT_SIZE = 512`, 50% overlap, 62.5 bloques/s), extraer energía en **8 bandas logarítmicas** y transmitir las tramas codificadas por **PIO** hacia `pico_w_estimulador`.

## 1. Arquitectura

- **Core 1 (`core1_fft`)**: normalización → IIR HPF (2 etapas) + IIR LPF (1 etapa) → ventana deslizante 512 → Hanning → CMSIS-DSP `arm_rfft_fast_f32` → magnitudes → `dsp_compute_estimulos()` (8 bandas, 187 Hz–8 kHz).
- **Core 0 (`core0_communication`)**: recepción USB (comandos `fs` en modo MIC o stream PCM en modo USB Audio), transmisión USB FFT (en modo MIC) y scheduler PIO TX que envía **1 electrodo cada 2 ms** (`8 × 2 ms = 16 ms`) con **estimulación bifásica alternada** (`+mag` / `-mag` por bloque en `int10` signado `[-511, +511]`).

## 2. Flags de compilación clave

| Flag | Ubicación | Valores |
|---|---|---|
| `INPUT_MODE` | `pico2_mic_dsp.c` | `MODE_MIC_ADC` (`0`): ADC + DMA + DSP + PIO + USB FFT<br>`MODE_PIO_DUMMY` (`1`): secuencia incremental `E0..E7` (`+64..+511` / `-64..-511`, 1 s/paso, log texto USB)<br>`MODE_USB_AUDIO` (`2`, default): audio PCM `int16` a 16 kHz desde PC (`usb_audio_streamer.py`) + DSP + PIO |
| `PIO_TX_DIRECT_PWM` | `pio_tx/include/pio_tx.h` | `1` (default): envolvente PWM directa (`3.0 / 4.5 / 6.0 µs`) para prueba por cable GPIO → GPIO<br>`0`: ráfagas de portadora 2 MHz para enlace RF/bobinas + demodulador de envolvente |
| `MOCK_USB_DATA` | `pico2_mic_dsp.c` | `0` normal / `1` patrón sintético en paquete USB FFT |

## 3. Pinout

| Señal | GPIO | Función |
|---|---|---|
| Entrada micrófono (ADC0) | `26` | Señal analógica (MAX9814, offset 1.25 V) |
| Salida trama PIO (`TX_GPIO`) | `2` | Conectar a `GPIO 2` de `pico_w_estimulador` (+ GND común) o etapa RF TX |
| Debug latencia (`OSC_GPIO_PIN`) | `5` | Toggle en cada bloque FFT procesado |
| LED integrado | `PICO_DEFAULT_LED_PIN` | Heartbeat (toggle c/ 1 s en dummy, c/ ~0.5 s al recibir USB audio) |

## 4. Protocolos

### Trama PIO (16 bits MSB-first, 125 kbps, período de bit = 8 µs)
Cada trama va precedida por un pulso de sincronismo (`CYCLES_NO_BIT`, ~4.5 µs). Bit `0` = ~3.0 µs, Bit `1` = ~6.0 µs.

```text
Bit 15     Bits 14..11        Bits 10..1                      Bit 0
[ 1 ]      [ Electrodo 0..7 ] [ Amplitud int10 C2 (-511..+511) ] [ Paridad par (bits 15..1) ]
```

### USB CDC
- **RX (`MODE_USB_AUDIO`, PC → Pico 2)**: `[0xAA, 0x55]` + `256 × int16_t` little-endian = **514 B** cada 16 ms (**32.1 KB/s**).
- **TX (`MODE_MIC_ADC`, Pico 2 → PC)**: `fft_usb_packet_t` de **2072 B** (`sync[2]`, `num_bins`, `sample_rate`, `real[256]`, `imag[256]`, `band_energies[8]`, ~**129.5 KB/s** a 16 kHz). Acepta comando texto por serial (ej. `set fs 16000`) para cambiar preset (`8/16/32/64 kHz`).

## 5. Build y flasheo

Requiere **Pico SDK 2.1.1**, toolchain `arm-none-eabi-gcc` (14.2) y `cmake` + `ninja` (o extensión oficial de VS Code para Raspberry Pi Pico).

```bash
cd rpipico/pico2_mic_dsp
cmake -B build -G Ninja
cmake --build build -j
```

Para compilar cambiando el modo sin editar el código fuente:
```bash
cmake -B build -G Ninja -DCMAKE_C_FLAGS="-DINPUT_MODE=0 -DPIO_TX_DIRECT_PWM=0"
cmake --build build -j
```

Salida generada: `build/pico2_mic_dsp.uf2` (copiar a la Pico 2 en modo BOOTSEL).
