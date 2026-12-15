"""Graba una traza de SEGGER SystemView desde el ESP32 simulado en Wokwi.

Wokwi expone la UART del ESP32 por RFC2217 (rfc2217ServerPort en wokwi.toml):
  coordinador (wokwi/traza)       -> localhost:4000
  estacion 2  (wokwi/traza_e2)    -> localhost:4001
El firmware envia la traza por esa UART cuando recibe el byte 0x01 y la detiene con 0x02,
igual que en la prueba oficial de ESP-IDF (examples/system/sysview_tracing).

Con la placa FISICA se da el puerto COM de la placa como segundo argumento.

Uso:  python tools/capturar_systemview.py [segundos] [puerto] [nombre]
      python tools/capturar_systemview.py 10                                   (coordinador, 4000)
      python tools/capturar_systemview.py 10 rfc2217://localhost:4001 estacion2 (estacion 2)
      python tools/capturar_systemview.py 10 COM5                              (placa fisica en COM5)
"""
import os
import sys
import time
from datetime import datetime

import serial

PUERTO = sys.argv[2] if len(sys.argv) > 2 else "rfc2217://localhost:4000"
NOMBRE = sys.argv[3] if len(sys.argv) > 3 else "coordinador"
INICIO, PARADA = b"\x01", b"\x02"

segundos = float(sys.argv[1]) if len(sys.argv) > 1 else 5.0
os.makedirs("trazas", exist_ok=True)
archivo = os.path.join("trazas", datetime.now().strftime(f"traza_{NOMBRE}_%Y%m%d_%H%M%S.svdat"))

ser = serial.serial_for_url(PUERTO, baudrate=1000000, timeout=0.2, do_not_open=True)
# En la placa fisica DTR/RTS van a EN y GPIO0: bajarlos antes de abrir evita reiniciar el ESP32
ser.dtr = False
ser.rts = False
ser.open()
with ser:
    ser.reset_input_buffer()
    ser.write(INICIO)
    print(f"Grabando {segundos:.0f} s de traza desde {PUERTO} ...")
    datos = bytearray()
    fin = time.time() + segundos
    while time.time() < fin:
        datos += ser.read(65536)
    ser.write(PARADA)
    ultimo = time.time()
    while time.time() - ultimo < 1.0:      # vaciar lo que quede en el buffer del ESP32
        bloque = ser.read(65536)
        if bloque:
            datos += bloque
            ultimo = time.time()

with open(archivo, "wb") as f:
    f.write(datos)

ok = b"N=FreeRTOS Application" in datos
print(f"Guardado {archivo} ({len(datos)} bytes)")
print("Cabecera de SystemView encontrada." if ok else "ATENCION: no se encontro la cabecera de SystemView.")
