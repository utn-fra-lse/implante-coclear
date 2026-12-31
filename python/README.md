# Herramientas Python — Implante Coclear

Suite de scripts en Python (`>= 3.12`) unificada sobre **PySide6**, **pyqtgraph**, **NumPy/SciPy**, **sounddevice** y **pyserial** para probar `pico2_mic_dsp` y `pico_w_estimulador`.

## 1. Entorno con `uv`

Prerrequisitos del sistema:
- [`uv`](https://docs.astral.sh/uv/getting-started/installation/) instalado.
- **Linux**: librería PortAudio (`sudo apt install libportaudio2`) y permisos en puertos seriales (`sudo usermod -aG dialout $USER`, reloguear).

Instalación y lanzamiento del lanzador gráfico:
```bash
cd python
uv sync
uv run python menu.py
```

## 2. Operación del lanzador (`menu.py`)

- **Navbar global**: detecta y filtra puertos USB-Serial/MCU (prioriza Raspberry Pi Pico `VID 0x2E8A`, descarta `ttyS*` y Bluetooth; checkbox `Todos` y edición manual disponibles), configura el **Baudrate** global y alterna la vista **Grid / Lista**.
- **Gestión de procesos**: cada tarjeta tiene botón `Lanzar` / `Detener` (envía `SIGINT` para que grabadores WAV cierren y guarden el archivo limpiamente) y vuelca stdout/stderr a la consola inferior colapsable.

## 3. Scripts principales (`scripts/`)

| Script | Uso | Ejemplo CLI (`uv run python ...`) |
|---|---|---|
| `usb_audio_streamer.py` | Envía audio PCM `int16` a **16 kHz** (`[0xAA, 0x55] + 512 B` c/ 16 ms) a `pico2_mic_dsp` (`MODE_USB_AUDIO`). Soporta `--wav` (resampleo automático + `--loop`), `--tone`, `--sweep` y `--mic` + `--play`. | `scripts/usb_audio_streamer.py /dev/ttyACM0 --sweep 200 7500 --duration 8 --play` |
| `cochlear_plotter.py` | Visualiza las 8 bandas del vocoder (PC vs firmware) y sintetiza ruido blanco modulado (`--play-audio`). | `scripts/cochlear_plotter.py /dev/ttyACM0 --play-audio --gain 2.0` |
| `fft_plotter.py` | Grafica parte real, imaginaria, magnitud e IFFT en tiempo real. | `scripts/fft_plotter.py /dev/ttyACM0 --cutoff 7000` |
| `fft_audio_player.py` | Reproductor IFFT de baja latencia sin GUI. | `scripts/fft_audio_player.py /dev/ttyACM0 --gain 1.5` |
| `fft_audio_recorder.py` | Graba la reconstrucción IFFT a `.wav` hasta `Ctrl+C`. | `scripts/fft_audio_recorder.py /dev/ttyACM0 --output out.wav` |
| `dual_audio_recorder.py` | Graba en simultáneo WAV reconstruido (IFFT) y WAV vocoder. | `scripts/dual_audio_recorder.py /dev/ttyACM0` |
| `estimulador_gui.py` | GUI para enviar tramas binarias de 16 bits por USB directo al estimulador (`SOURCE_USB`). | `scripts/estimulador_gui.py /dev/ttyACM0` |
| `pico_pc_comparator.py` | Compara captura simultánea Pico vs micrófono PC y exporta CSV. | `scripts/pico_pc_comparator.py /dev/ttyACM0 --duration 6 --save-csv comp.csv` |
| `pico_intelligibility_stoi.py` | Evalúa inteligibilidad y permite guardar WAV de referencia y Pico. | `scripts/pico_intelligibility_stoi.py /dev/ttyACM0 --duration 8` |
| `wav_to_mp3.py` | Convierte WAV a MP3 (requiere `ffmpeg` en el `PATH`). | `scripts/wav_to_mp3.py grabacion.wav --bitrate 192k` |

## 4. Compilación a ejecutable portable (`menu.py`)

`menu.py` incluye soporte nativo para modo empaquetado (`sys._MEIPASS` y dispatcher `--run-script`), por lo que puede compilarse en un único binario autocontenido con **PyInstaller** (ejecutar en el SO destino; el binario final se genera en `python/dist/`).

### Linux (genera `dist/implante_menu`)
```bash
cd python
uv run --with pyinstaller pyinstaller \
  --onefile --windowed --clean \
  --name implante_menu \
  --add-data "scripts:scripts" \
  --hidden-import pyqtgraph \
  --hidden-import scipy.io.wavfile \
  --hidden-import scipy.signal \
  --hidden-import sounddevice \
  --hidden-import serial \
  --hidden-import serial.tools.list_ports \
  menu.py
```

### Windows — PowerShell (genera `dist\implante_menu.exe`)
*(En Windows el separador de `--add-data` es `;` en lugar de `:`.)*
```powershell
cd python
uv run --with pyinstaller pyinstaller `
  --onefile --windowed --clean `
  --name implante_menu `
  --add-data "scripts;scripts" `
  --hidden-import pyqtgraph `
  --hidden-import scipy.io.wavfile `
  --hidden-import scipy.signal `
  --hidden-import sounddevice `
  --hidden-import serial `
  --hidden-import serial.tools.list_ports `
  menu.py
```

> **Nota**: En modo portable, los archivos de salida con rutas relativas (ej. `grabacion.wav`) se guardan en el mismo directorio donde reside el ejecutable.
