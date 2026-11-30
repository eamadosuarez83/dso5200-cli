#!/usr/bin/env python3
"""Mide la frecuencia de la señal capturada por dso5200basic y estima la frecuencia de muestreo REAL.

Se conecta al stream TCP de dso5200basic (127.0.0.1:5200, formato en docs/PROTOCOL.md), lee
varios frames y en cada uno cuenta los cruces del nivel medio (con histéresis) para medir la
frecuencia usando el samplerate que DECLARA el núcleo. Si se da la frecuencia real de la señal
(--ref, p. ej. la del generador ESP32), calcula el muestreo real:

    f_medida = f_real * declarado / real   =>   real = declarado * f_real / f_medida

    python3 medir_frecuencia.py --ref 100000            # CH1, 5 frames
    python3 medir_frecuencia.py --ref 100000 --ch 2 --frames 10

Ver docs/muestreo/README.md.
"""
import argparse
import socket
import struct
import sys

HEADER = struct.Struct("<4sIQdB")      # magic, frame_number, timestamp_ns, samplerate, num_channels
CHANNEL = struct.Struct("<BfIIff")      # id, volts_per_div, num_samples, clipped, adc_min, adc_max


def recv_exact(sock, n):
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            sys.exit("El servidor cerró la conexión (¿está corriendo dso5200basic con 'start'?)")
        buf += chunk
    return bytes(buf)


def read_frame(sock):
    magic, number, _ts, samplerate, nch = HEADER.unpack(recv_exact(sock, HEADER.size))
    if magic != b"DSO6":
        sys.exit(f"Magic inesperado {magic!r}: el stream no es de dso5200basic o está desalineado")
    channels = {}
    for _ in range(nch):
        cid, vdiv, n, clipped, _mn, _mx = CHANNEL.unpack(recv_exact(sock, CHANNEL.size))
        samples = struct.unpack(f"<{n}f", recv_exact(sock, 4 * n))
        channels[cid + 1] = (samples, vdiv, clipped)
    return number, samplerate, channels


def measure(samples, samplerate):
    """Frecuencia por cruces ascendentes del nivel medio; None si no hay al menos 1 periodo completo."""
    lo, hi = min(samples), max(samples)
    span = hi - lo
    if span <= 0:
        return None, span
    mid = (lo + hi) / 2
    hyst = 0.1 * span
    rising = []
    armed = False
    for i, v in enumerate(samples):
        if v < mid - hyst:
            armed = True
        elif armed and v > mid + hyst:
            # Interpola el cruce exacto del nivel medio hacia atrás.
            j = i
            while j > 0 and samples[j - 1] > mid:
                j -= 1
            a, b = samples[j - 1], samples[j]
            frac = (mid - a) / (b - a) if j > 0 and b != a else 0.0
            rising.append(j - 1 + frac)
            armed = False
    if len(rising) < 2:
        return None, span
    periods = (rising[-1] - rising[0]) / (len(rising) - 1)
    return samplerate / periods, span


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--ref", type=float, help="frecuencia real de la señal en Hz (la del generador)")
    ap.add_argument("--ch", type=int, default=1, choices=(1, 2))
    ap.add_argument("--frames", type=int, default=5)
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=5200)
    args = ap.parse_args()

    sock = socket.create_connection((args.host, args.port), timeout=10)
    results = []
    for _ in range(args.frames):
        number, sr, channels = read_frame(sock)
        if args.ch not in channels:
            sys.exit(f"CH{args.ch} no viene en el frame (canales activos: {sorted(channels)})")
        samples, vdiv, clipped = channels[args.ch]
        f, span = measure(samples, sr)
        n = len(samples)
        line = (f"frame {number}: declarado {sr / 1e6:.4f} MS/s, {n} muestras "
                f"(ventana declarada {n / sr * 1e3:.4f} ms), Vpp {span:.3f} V, recortadas {clipped}")
        if f is None:
            print(line + " -> menos de 1 periodo completo o señal plana: no se puede medir")
            continue
        line += f", f medida {f:.2f} Hz"
        if args.ref:
            real_sr = sr * args.ref / f
            line += f", muestreo real ≈ {real_sr / 1e6:.4f} MS/s (factor {sr / real_sr:.4f})"
            results.append(real_sr)
        print(line)

    if results:
        mean = sum(results) / len(results)
        spread = (max(results) - min(results)) / mean * 100
        print(f"\nMuestreo real medio ≈ {mean / 1e6:.4f} MS/s en {len(results)} frames (dispersión {spread:.2f} %)")


if __name__ == "__main__":
    main()
