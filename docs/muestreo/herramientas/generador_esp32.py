#!/usr/bin/env python3
"""Controla el generador de señales ESP32 (proyecto ~/proyectos/generador_esp32) por el puerto serie.

Envía comandos a su consola (los mismos que se escriben a mano en `idf.py monitor`) y muestra
la respuesta. Ver docs/muestreo/README.md.

    python3 generador_esp32.py "wave square" "freq 100000" "duty 50"
    python3 generador_esp32.py status
    python3 generador_esp32.py --port /dev/ttyUSB1 "freq 10000"

Ojo: al abrir el puerto la placa se reinicia (vuelve a cuadrada 1 kHz 50 %), así que hay que
mandar SIEMPRE la configuración completa (wave + freq + duty) en cada llamada. Al cerrar el
puerto la placa sigue generando con la última configuración.

Necesita pyserial (`sudo pacman -S python-pyserial`).
"""
import argparse
import glob
import sys
import time

try:
    import serial
except ImportError:
    sys.exit("Falta pyserial: sudo pacman -S python-pyserial")


def find_port():
    # El ESP32 DevKit usa un CP2102. El DSO-5200 no crea /dev/ttyUSB*, así que no hay confusión.
    by_id = sorted(glob.glob("/dev/serial/by-id/*CP2102*"))
    if by_id:
        return by_id[0]
    ports = sorted(glob.glob("/dev/ttyUSB*"))
    if not ports:
        sys.exit("No se encuentra el generador: no hay /dev/ttyUSB*. ¿Está conectado el ESP32?")
    return ports[0]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("comandos", nargs="+", help='comandos de la consola, p. ej. "freq 100000"')
    ap.add_argument("--port", help="puerto serie (por defecto, el primer CP2102 / ttyUSB)")
    ap.add_argument("--quiet", action="store_true", help="mostrar solo el último estado")
    args = ap.parse_args()

    port = args.port or find_port()
    p = serial.Serial()
    p.port, p.baudrate, p.timeout = port, 115200, 0.2
    p.dtr = False
    p.rts = False
    p.open()
    time.sleep(2.0)          # deja terminar el reinicio que provoca abrir el puerto
    p.read(65536)            # descarta el mensaje de arranque

    out = ""
    for cmd in args.comandos:
        for ch in cmd:       # letra a letra, como un humano (la consola lee carácter a carácter)
            p.write(ch.encode())
            time.sleep(0.01)
        p.write(b"\r")
        time.sleep(0.7)
        out += p.read(65536).decode("utf-8", "replace")
    p.close()

    if "desconocido" in out or "Aviso" in out:
        print(out)
        sys.exit(1)
    if args.quiet:
        last = out.rfind("------------------------------\n  onda")
        print(out[last:] if last >= 0 else out)
    else:
        print(out)


if __name__ == "__main__":
    main()
