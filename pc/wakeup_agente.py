#!/usr/bin/env python3
"""Servicio del PC que atiende a la ESP32: solo acepta "info", "apagar" y "reiniciar".

Protocolo TCP, una orden por conexión:
  servidor -> reto aleatorio
  cliente  -> "<orden> <HMAC-SHA256(clave, reto:orden) en hexadecimal>"
  servidor -> "ok" o "error", y texto en las líneas siguientes
El reto cambia en cada conexión, así que una orden capturada no se puede reutilizar.
"""
import hashlib
import hmac
import http.client
import json
import secrets
import shutil
import socket
import socketserver
import subprocess
import sys
from pathlib import Path

PUERTO = 19765
CLAVE = Path("/etc/wakeup/clave")
DOCKER = "/run/docker.sock"
ENERGIA = {"apagar": "poweroff", "reiniciar": "reboot"}


def temperatura():
    for nombre in Path("/sys/class/hwmon").glob("*/name"):
        try:
            if nombre.read_text().strip() in ("k10temp", "coretemp", "zenpower"):
                return int((nombre.parent / "temp1_input").read_text()) / 1000
        except (OSError, ValueError):
            continue
    return None


def contenedores():
    """Número de contenedores activos, o None si no hay Docker."""
    conexion = http.client.HTTPConnection("localhost", timeout=3)
    try:
        conexion.sock = socket.socket(socket.AF_UNIX)
        conexion.sock.settimeout(3)
        conexion.sock.connect(DOCKER)
        conexion.request("GET", "/containers/json")
        respuesta = conexion.getresponse()
        return len(json.load(respuesta)) if respuesta.status == 200 else None
    except (OSError, ValueError, http.client.HTTPException):
        return None
    finally:
        conexion.close()


def duracion(segundos):
    minutos = int(segundos) // 60
    dias, horas, minutos = minutos // 1440, minutos // 60 % 24, minutos % 60
    return (f"{dias} d " if dias else "") + (f"{horas} h " if dias or horas else "") + f"{minutos} min"


def info():
    memoria = {}
    for linea in Path("/proc/meminfo").read_text().splitlines():
        nombre, valor = linea.split(":")
        memoria[nombre] = int(valor.split()[0]) / 1024**2  # GiB
    total = memoria["MemTotal"]
    disco = shutil.disk_usage("/")
    lineas = []
    if (grados := temperatura()) is not None:
        lineas.append(f"🌡️ Procesador: {grados:.0f} °C")
    lineas += [
        f"⚙️ Carga: {Path('/proc/loadavg').read_text().split()[0]}",
        f"🧠 Memoria: {total - memoria['MemAvailable']:.1f} de {total:.1f} GB",
        f"💾 Disco: {disco.free / 1024**3:.0f} GB libres de {disco.total / 1024**3:.0f} GB",
        f"⏱️ Encendido hace {duracion(float(Path('/proc/uptime').read_text().split()[0]))}",
    ]
    if (activos := contenedores()) is not None:
        lineas.append(f"🐳 Contenedores activos: {activos}")
    return "\n".join(lineas)


def energia(orden):
    """Respeta los bloqueos de systemd, por ejemplo una actualización en curso."""
    try:
        r = subprocess.run(["systemctl", "--no-ask-password", ENERGIA[orden]],
                           capture_output=True, text=True, timeout=15)
    except subprocess.TimeoutExpired:
        return "error\nsystemd no respondió a tiempo"
    return "ok" if r.returncode == 0 else f"error\n{r.stderr.strip()[:300]}"


def firma(clave, reto, orden):
    return hmac.new(clave, f"{reto}:{orden}".encode(), hashlib.sha256).hexdigest()


class Peticion(socketserver.StreamRequestHandler):
    timeout = 5

    def handle(self):
        try:
            self.atender()
        except OSError:  # cliente desconectado o demasiado lento
            pass

    def atender(self):
        reto = secrets.token_hex(16)
        self.wfile.write(f"{reto}\n".encode())
        orden, _, recibida = self.rfile.readline(200).decode("ascii", "replace").strip().partition(" ")
        esperada = firma(self.server.clave, reto, orden)
        if not hmac.compare_digest(esperada.encode(), recibida.encode()):
            print(f"Firma incorrecta desde {self.client_address[0]}", flush=True)
            return
        print(f"Orden {orden!r} desde {self.client_address[0]}", flush=True)
        if orden == "info":
            respuesta = "ok\n" + info()
        elif orden in ENERGIA:
            respuesta = energia(orden)
        else:
            respuesta = "error\norden desconocida"
        self.wfile.write(respuesta.encode())


class Servidor(socketserver.ThreadingTCPServer):
    allow_reuse_address = True
    daemon_threads = True

    def __init__(self, direccion, clave):
        self.clave = clave
        super().__init__(direccion, Peticion)


if __name__ == "__main__":
    clave = CLAVE.read_text().strip().encode()
    if len(clave) < 32:
        sys.exit(f"{CLAVE} no contiene una clave válida.")
    Servidor(("0.0.0.0", PUERTO), clave).serve_forever()
