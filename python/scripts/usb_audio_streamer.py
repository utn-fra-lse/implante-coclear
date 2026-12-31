"""
Transmite audio PCM int16 mono a 16 kHz por USB CDC hacia pico2_mic_dsp (MODE_USB_AUDIO).

Protocolo por bloque (cada 16.0 ms = 256 muestras a 16 kHz):
    [0xAA, 0x55] + 256 x int16 little-endian (514 bytes totales)

Fuentes soportadas:
    --wav RUTA            Archivo WAV (resampleo automático a 16 kHz, opción --loop)
    --tone HZ             Seno puro continuo a HZ (útil para validar cada banda E0..E7)
    --sweep F0 F1         Barrido logarítmico de F0 a F1 Hz en bucle (--duration SEG)
    --mic                 Micrófono de la PC en vivo a 16 kHz
"""

import argparse
import math
import queue
import sys
import time
import numpy as np
import serial
import sounddevice as sd
from scipy.io import wavfile
from scipy.signal import resample_poly

TARGET_FS = 16000
BLOCK_SIZE = 256
BLOCK_PERIOD_S = BLOCK_SIZE / TARGET_FS  # 0.016 s (62.5 bloques/s)
SYNC_HEADER = b"\xAA\x55"


def load_wav_mono_16k(path: str) -> np.ndarray:
    fs, data = wavfile.read(path)
    if data.dtype == np.uint8:
        samples = (data.astype(np.float32) - 128.0) / 128.0
    elif np.issubdtype(data.dtype, np.integer):
        samples = data.astype(np.float32) / float(np.iinfo(data.dtype).max + 1)
    else:
        samples = data.astype(np.float32)

    if samples.ndim > 1:
        samples = samples.mean(axis=1)

    if fs != TARGET_FS:
        g = math.gcd(TARGET_FS, fs)
        samples = resample_poly(samples, TARGET_FS // g, fs // g).astype(np.float32)
        print(f"WAV resampleado: {fs} Hz -> {TARGET_FS} Hz ({len(samples) / TARGET_FS:.2f} s)")
    else:
        print(f"WAV cargado: {TARGET_FS} Hz ({len(samples) / TARGET_FS:.2f} s)")
    return samples


def pack_block(samples_f32: np.ndarray, gain: float) -> tuple[bytes, np.ndarray, float]:
    scaled = np.clip(samples_f32 * gain, -1.0, 1.0).astype(np.float32)
    pcm16 = np.round(scaled * 32767.0).astype("<i2")
    rms = float(np.sqrt(np.mean(scaled * scaled)))
    return SYNC_HEADER + pcm16.tobytes(), scaled, rms


def iter_wav_blocks(samples: np.ndarray, loop: bool):
    n = len(samples)
    if n == 0:
        return
    pos = 0
    while True:
        end = pos + BLOCK_SIZE
        if end <= n:
            yield samples[pos:end]
            pos = end
            if pos == n:
                if loop:
                    pos = 0
                else:
                    return
        else:
            tail = samples[pos:]
            if loop:
                rem = BLOCK_SIZE - len(tail)
                yield np.concatenate((tail, samples[:rem]))
                pos = rem % n
            else:
                padded = np.zeros(BLOCK_SIZE, dtype=np.float32)
                padded[: len(tail)] = tail
                yield padded
                return


def iter_tone_blocks(freq_hz: float):
    phase = 0.0
    step = 2.0 * math.pi * freq_hz / TARGET_FS
    idx = np.arange(BLOCK_SIZE, dtype=np.float64)
    while True:
        angles = phase + idx * step
        phase = (phase + BLOCK_SIZE * step) % (2.0 * math.pi)
        yield (0.5 * np.sin(angles)).astype(np.float32)


def iter_sweep_blocks(f0: float, f1: float, duration_s: float):
    phase = 0.0
    total_samples = max(BLOCK_SIZE, int(round(duration_s * TARGET_FS)))
    ratio = f1 / f0
    sample_pos = 0
    while True:
        n = (sample_pos + np.arange(BLOCK_SIZE, dtype=np.float64)) % total_samples
        freqs = f0 * (ratio ** (n / total_samples))
        dphase = 2.0 * math.pi * freqs / TARGET_FS
        phases = phase + np.cumsum(dphase)
        phase = float(phases[-1] % (2.0 * math.pi))
        sample_pos = (sample_pos + BLOCK_SIZE) % total_samples
        yield (0.5 * np.sin(phases)).astype(np.float32)


def start_local_playback(play_queue: queue.Queue) -> sd.OutputStream:
    def cb(outdata, frames, _time, _status):
        try:
            outdata[:, 0] = play_queue.get_nowait()
        except queue.Empty:
            outdata.fill(0.0)

    stream = sd.OutputStream(
        samplerate=TARGET_FS,
        channels=1,
        blocksize=BLOCK_SIZE,
        dtype="float32",
        latency="low",
        callback=cb,
    )
    stream.start()
    return stream


def push_playback(play_queue: queue.Queue, block: np.ndarray) -> None:
    try:
        play_queue.put_nowait(block)
    except queue.Full:
        try:
            play_queue.get_nowait()
            play_queue.put_nowait(block)
        except queue.Empty:
            pass


def print_status(blocks: int, t0: float, rms: float) -> None:
    elapsed = max(time.perf_counter() - t0, 1e-6)
    eff_fs = (blocks * BLOCK_SIZE) / elapsed
    dbfs = 20.0 * math.log10(max(rms, 1e-6))
    sys.stdout.write(
        f"\rBloques: {blocks:6d} | Tasa efectiva: {eff_fs:7.1f} Hz | RMS: {dbfs:5.1f} dBFS   "
    )
    sys.stdout.flush()


def stream_from_generator(ser: serial.Serial, block_iter, gain: float, play: bool) -> None:
    play_queue = queue.Queue(maxsize=4) if play else None
    out_stream = start_local_playback(play_queue) if play else None

    t0 = time.perf_counter()
    next_t = t0
    blocks = 0
    try:
        for raw_block in block_iter:
            packet, scaled, rms = pack_block(raw_block, gain)
            ser.write(packet)
            if play_queue is not None:
                push_playback(play_queue, scaled)

            blocks += 1
            if (blocks % 31) == 0:
                print_status(blocks, t0, rms)

            next_t += BLOCK_PERIOD_S
            wait = next_t - time.perf_counter()
            if wait > 0.002:
                time.sleep(wait - 0.001)
            while time.perf_counter() < next_t:
                pass
    finally:
        if out_stream is not None:
            out_stream.stop()
            out_stream.close()


def stream_from_mic(ser: serial.Serial, gain: float, play: bool) -> None:
    mic_queue: queue.Queue[np.ndarray] = queue.Queue(maxsize=8)
    play_queue = queue.Queue(maxsize=4) if play else None
    out_stream = start_local_playback(play_queue) if play else None

    def in_cb(indata, _frames, _time, _status):
        try:
            mic_queue.put_nowait(indata[:, 0].copy())
        except queue.Full:
            pass

    in_stream = sd.InputStream(
        samplerate=TARGET_FS,
        channels=1,
        blocksize=BLOCK_SIZE,
        dtype="float32",
        latency="low",
        callback=in_cb,
    )
    in_stream.start()
    t0 = time.perf_counter()
    blocks = 0
    try:
        while True:
            raw_block = mic_queue.get()
            packet, scaled, rms = pack_block(raw_block, gain)
            ser.write(packet)
            if play_queue is not None:
                push_playback(play_queue, scaled)

            blocks += 1
            if (blocks % 31) == 0:
                print_status(blocks, t0, rms)
    finally:
        in_stream.stop()
        in_stream.close()
        if out_stream is not None:
            out_stream.stop()
            out_stream.close()


def build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(
        description="Envía audio a 16 kHz (256 muestras int16 / 16 ms) por USB a pico2_mic_dsp"
    )
    p.add_argument("port", help="Puerto serial de la Pico 2 (ej. /dev/ttyACM0 o COM3)")
    p.add_argument("--baudrate", type=int, default=115200, help="Baud rate USB CDC")
    p.add_argument("--gain", type=float, default=1.0, help="Ganancia multiplicadora (default: 1.0)")
    p.add_argument("--play", action="store_true", help="Reproducir el audio localmente en paralelo")
    p.add_argument("--loop", action="store_true", help="Repetir archivo WAV en bucle")
    p.add_argument("--duration", type=float, default=8.0, help="Duración del barrido en segundos (default: 8.0)")

    src = p.add_mutually_exclusive_group(required=True)
    src.add_argument("--wav", type=str, help="Archivo WAV a transmitir")
    src.add_argument("--tone", type=float, help="Frecuencia en Hz de un tono puro (ej. 1000)")
    src.add_argument("--sweep", type=float, nargs=2, metavar=("F0", "F1"), help="Barrido logarítmico F0..F1 Hz")
    src.add_argument("--mic", action="store_true", help="Capturar audio en vivo desde el micrófono de la PC")
    return p


def main() -> None:
    args = build_parser().parse_args()

    if args.wav:
        samples = load_wav_mono_16k(args.wav)
        block_iter = iter_wav_blocks(samples, args.loop)
        desc = f"WAV '{args.wav}' ({'loop' if args.loop else 'single'})"
    elif args.tone is not None:
        block_iter = iter_tone_blocks(args.tone)
        desc = f"Tono puro {args.tone:.1f} Hz"
    elif args.sweep is not None:
        f0, f1 = args.sweep
        if f0 <= 0 or f1 <= 0:
            raise SystemExit("Error: las frecuencias del barrido deben ser > 0 Hz.")
        block_iter = iter_sweep_blocks(f0, f1, args.duration)
        desc = f"Barrido log {f0:.0f} -> {f1:.0f} Hz ({args.duration:.1f} s)"
    else:
        block_iter = None
        desc = "Micrófono PC en vivo"

    ser = serial.Serial(args.port, args.baudrate, timeout=1)
    print(f"Conectado a {args.port} | Fuente: {desc} | 16 kHz (Ctrl+C para detener)")
    try:
        if args.mic:
            stream_from_mic(ser, args.gain, args.play)
        else:
            stream_from_generator(ser, block_iter, args.gain, args.play)
    except KeyboardInterrupt:
        print("\nTransmisión detenida.")
    finally:
        ser.close()


if __name__ == "__main__":
    main()
