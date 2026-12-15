"""
Tablero de la red de estaciones meteorologicas (corre en el PC, no en el ESP32).

  estaciones --LoRa--> gateway --MQTT--> broker del curso --MQTT--> este programa --HTTP--> navegador

Se suscribe a lab/<ID>/telemetria, guarda el historial de cada estacion y sirve
la misma pagina del gateway (src/web/index.html) con graficas en:

    http://localhost:8090

Uso:   python tablero/tablero.py            (Ctrl+C para salir)
Solo usa la biblioteca estandar de Python: no hay que instalar nada.
"""
import json
import os
import socket
import struct
import threading
import time
from collections import deque
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

BROKER = "204.168.182.121"
PUERTO_MQTT = 1883
ID_EQUIPO = "jhonbrandol"
PUERTO_WEB = 8090
NUM_ESTACIONES = 4
PUNTOS = 300                       # historial por estacion

TEMA_TELEMETRIA = f"lab/{ID_EQUIPO}/telemetria"
TEMA_ESTADO = f"lab/{ID_EQUIPO}/estado"
TEMA_CONFIG = f"lab/{ID_EQUIPO}/config"
PAGINA = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "src", "web", "index.html")


def ahora_ms():
    return int(time.time() * 1000)


# ===================== Estado compartido (hilo MQTT escribe, hilo HTTP lee) =====================
candado = threading.Lock()
config = {"periodo_ms": 10000, "umbral": 60}
estado_gateway = "sin datos"
estaciones = {
    i: {"visto": False, "via": "lora", "rssi": None, "seq": 0, "ult_ms": 0, "hist": deque(maxlen=PUNTOS)}
    for i in range(1, NUM_ESTACIONES + 1)
}


def registrar(dato):
    if dato.get("tipo") != "meteo":
        return
    e = estaciones.get(dato.get("est"))
    if e is None:
        return
    t = ahora_ms()
    with candado:
        e.update(visto=True, via=dato.get("via", "lora"), rssi=dato.get("rssi"),
                 seq=dato.get("seq", 0), ult_ms=t)
        # [t_ms, temp, hum, temp_suelo, luz, aire, lluvia_mm, anomalia, causa, puntaje]:
        # mismo formato que /api/datos del gateway
        e["hist"].append([t, dato.get("temp"), dato.get("hum"), dato.get("temp_suelo"),
                          dato.get("luz_lux"), dato.get("aire"), dato.get("lluvia_mm"),
                          1 if dato.get("anomalia") else 0, dato.get("ia_causa", -1),
                          dato.get("ia_puntaje")])


def instantanea():
    with candado:
        return {
            "ahora_ms": ahora_ms(),
            "periodo_ms": config["periodo_ms"],
            "umbral_aire": config["umbral"],
            "coordinador": f"ESP32 de la estación 1 ({estado_gateway} al broker)",
            "estaciones": [
                {"id": i, "gateway": i == 1, "visto": e["visto"], "via": e["via"], "rssi": e["rssi"],
                 "seq": e["seq"], "ult_ms": e["ult_ms"], "hist": list(e["hist"])}
                for i, e in estaciones.items()
            ],
        }


# ===================== Cliente MQTT 3.1.1 minimo =====================
def _largo(n):
    out = bytearray()
    while True:
        b, n = n % 128, n // 128
        out.append(b | (0x80 if n else 0))
        if not n:
            return bytes(out)


def _cadena(s):
    b = s.encode()
    return struct.pack(">H", len(b)) + b


def _leer_exacto(sock, n):
    datos = b""
    while len(datos) < n:
        trozo = sock.recv(n - len(datos))
        if not trozo:
            raise ConnectionError("el broker cerro la conexion")
        datos += trozo
    return datos


def _leer_paquete(sock):
    cab = _leer_exacto(sock, 1)[0]
    mult, largo = 1, 0
    while True:
        b = _leer_exacto(sock, 1)[0]
        largo += (b & 0x7F) * mult
        mult *= 128
        if not b & 0x80:
            break
    return cab, _leer_exacto(sock, largo)


def _al_llegar(tema, cuerpo):
    global estado_gateway
    texto = cuerpo.decode(errors="replace")
    if tema == TEMA_ESTADO:
        with candado:
            estado_gateway = texto
        print(f"[mqtt] gateway: {texto}")
    elif tema == TEMA_CONFIG:
        try:
            c = json.loads(texto)
            with candado:
                config["periodo_ms"] = int(c.get("periodo_ms", config["periodo_ms"]))
                config["umbral"] = int(c.get("umbral", config["umbral"]))
            print(f"[mqtt] config: {texto}")
        except (ValueError, TypeError):
            pass
    elif tema == TEMA_TELEMETRIA:
        try:
            dato = json.loads(texto)
        except ValueError:
            return
        if dato.get("tipo") == "meteo":
            print(f"[mqtt] estacion {dato.get('est')} ({dato.get('via')}) #{dato.get('seq')}")
        registrar(dato)


def hilo_mqtt():
    espera = 2
    while True:
        try:
            s = socket.create_connection((BROKER, PUERTO_MQTT), timeout=10)
            cid = "tablero_" + ID_EQUIPO + "_" + os.urandom(3).hex()   # unico: no expulsa a nadie
            var = _cadena("MQTT") + bytes([4, 0x02]) + struct.pack(">H", 60)
            pay = _cadena(cid)
            s.sendall(bytes([0x10]) + _largo(len(var) + len(pay)) + var + pay)
            cab, datos = _leer_paquete(s)
            if cab >> 4 != 2 or datos[1] != 0:
                raise ConnectionError(f"CONNACK rechazado: {datos!r}")
            subs = b"".join(_cadena(t) + bytes([0]) for t in (TEMA_TELEMETRIA, TEMA_ESTADO, TEMA_CONFIG))
            sub = struct.pack(">H", 1) + subs
            s.sendall(bytes([0x82]) + _largo(len(sub)) + sub)
            print(f"[mqtt] conectado a {BROKER}:{PUERTO_MQTT}, escuchando lab/{ID_EQUIPO}/...")
            espera = 2
            s.settimeout(1)
            ultimo_ping = time.time()
            while True:
                if time.time() - ultimo_ping > 30:              # keepalive de 60 s
                    s.sendall(bytes([0xC0, 0]))
                    ultimo_ping = time.time()
                try:
                    cab, datos = _leer_paquete(s)
                except socket.timeout:
                    continue
                if cab >> 4 == 3:                               # PUBLISH
                    n = struct.unpack(">H", datos[:2])[0]
                    tema = datos[2:2 + n].decode(errors="replace")
                    qos = (cab >> 1) & 3
                    _al_llegar(tema, datos[2 + n + (2 if qos else 0):])
        except (OSError, ConnectionError) as err:
            print(f"[mqtt] sin conexion ({err}); reintento en {espera} s")
            time.sleep(espera)
            espera = min(espera * 2, 30)


# ===================== Servidor web =====================
class Manejador(BaseHTTPRequestHandler):
    def _enviar(self, codigo, tipo, cuerpo):
        self.send_response(codigo)
        self.send_header("Content-Type", tipo)
        self.send_header("Cache-Control", "no-store")
        self.send_header("Content-Length", str(len(cuerpo)))
        self.end_headers()
        self.wfile.write(cuerpo)

    def do_GET(self):
        if self.path in ("/", "/index.html"):
            with open(PAGINA, "rb") as f:        # se relee: si edita la pagina, basta recargar
                self._enviar(200, "text/html; charset=utf-8", f.read())
        elif self.path.startswith("/api/datos"):
            self._enviar(200, "application/json", json.dumps(instantanea()).encode())
        else:
            self._enviar(404, "text/plain; charset=utf-8", b"no encontrado")

    def log_message(self, *args):                # sin una linea por cada consulta
        pass


if __name__ == "__main__":
    threading.Thread(target=hilo_mqtt, daemon=True).start()
    servidor = ThreadingHTTPServer(("127.0.0.1", PUERTO_WEB), Manejador)
    print(f"Tablero en http://localhost:{PUERTO_WEB}  (Ctrl+C para salir)")
    try:
        servidor.serve_forever()
    except KeyboardInterrupt:
        print("\nTablero detenido")
