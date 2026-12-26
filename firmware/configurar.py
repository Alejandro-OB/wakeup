#!/usr/bin/env python3
"""Pide los datos y genera include/config.h. Si ya existe, puede completar solo lo que falte.
Las claves no salen de este equipo, salvo el token, que se envía a Telegram para comprobarlo."""
import getpass
import ipaddress
import json
import os
import re
import secrets
import subprocess
import sys
import time
import urllib.error
import urllib.request
from pathlib import Path

DESTINO = Path(__file__).resolve().parent / "include" / "config.h"


def api(token, metodo, **datos):
    req = urllib.request.Request(
        f"https://api.telegram.org/bot{token}/{metodo}",
        json.dumps(datos).encode(), {"Content-Type": "application/json"})
    try:
        with urllib.request.urlopen(req, timeout=40) as r:
            return json.load(r)["result"]
    except urllib.error.HTTPError as e:
        if e.code in (401, 404):
            sys.exit("Telegram no reconoce ese token.")
        sys.exit(f"Telegram respondió con el código {e.code} en {metodo}.")
    except OSError as e:
        sys.exit(f"No puedo conectar con Telegram: {e}")


ORDENES = {
    "encender": "Encender el PC",
    "apagar": "Apagar el PC",
    "reiniciar": "Reiniciar el PC",
    "estado": "Ver si el PC está encendido",
    "info": "Temperatura, memoria y disco del PC",
    "esp32": "Conexión y salud de la ESP32",
    "programar": "Encendidos programados",
}


def publicar_ordenes(token):
    api(token, "setMyCommands",
        commands=[{"command": c, "description": d} for c, d in ORDENES.items()])


def zona_horaria():
    """Regla POSIX de la zona del sistema, por ejemplo "<-05>5"."""
    try:
        datos = Path("/etc/localtime").read_bytes()
        regla = datos.rstrip(b"\n").rsplit(b"\n", 1)[1].decode("ascii")
        if datos.startswith(b"TZif") and regla.isprintable():
            return regla
    except (OSError, IndexError, UnicodeDecodeError):
        pass
    print("No detecto la zona horaria; los horarios usarán UTC.")
    return "UTC0"


def pedir_vigilancia():
    print("\nOpcional: aviso si la ESP32 se desconecta, con un check de https://healthchecks.io")
    while True:
        url = getpass.getpass("Dirección https://hc-ping.com/... (no se muestra; Intro para omitir): ").strip()
        if not url or re.fullmatch(r"https://hc-ping\.com/[\w/-]+", url, re.ASCII):
            return url
        print("Debe empezar por https://hc-ping.com/")


def adicionales(existente=""):
    """Líneas de configuración que no estén ya en el archivo existente."""
    valores = {
        "PC_CLAVE": lambda: secrets.token_hex(32),
        "OTA_CLAVE": lambda: secrets.token_hex(16),
        "ZONA_HORARIA": zona_horaria,
        "HC_URL": pedir_vigilancia,
    }
    return "".join(f"#define {n} {cadena_c(f())}\n" for n, f in valores.items()
                   if not re.search(rf"^#define {n}\b", existente, re.M))


def guardar(contenido):
    temporal = DESTINO.with_name("config.h.tmp")
    temporal.unlink(missing_ok=True)
    fd = os.open(temporal, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    with os.fdopen(fd, "w", encoding="utf-8") as f:
        f.write(contenido)
    temporal.replace(DESTINO)


def completar():
    actual = DESTINO.read_text(encoding="utf-8")
    token = re.search(r'^#define TG_TOKEN "([^"]+)"', actual, re.M)
    if not token:
        sys.exit("El archivo actual no contiene el token. Vuelve a ejecutar y elige reemplazarlo.")
    nuevas = adicionales(actual)
    publicar_ordenes(token[1])
    if nuevas:
        guardar(actual.rstrip("\n") + "\n" + nuevas)
    print("Configuración completa." if nuevas else "No faltaba ningún dato.")


def cadena_c(texto):
    return '"' + texto.replace("\\", "\\\\").replace('"', '\\"') + '"'


def detectar_pc():
    """MAC e IP de la interfaz con la ruta por defecto, o cadenas vacías."""
    try:
        rutas = json.loads(subprocess.run(["ip", "-j", "-4", "route", "show", "default"],
                                          capture_output=True, check=True).stdout)
        ruta = min(rutas, key=lambda r: r.get("metric", 0))
        mac = Path(f"/sys/class/net/{ruta['dev']}/address").read_text().strip()
        return mac, ruta.get("prefsrc", "")
    except (OSError, ValueError, KeyError, subprocess.CalledProcessError):
        return "", ""


def pedir(texto, defecto):
    return input(f"{texto} [{defecto}]: " if defecto else f"{texto}: ").strip() or defecto


def pedir_pc():
    mac, ip = detectar_pc()
    mac = pedir("MAC de la tarjeta de red cableada del PC", mac)
    if not re.fullmatch(r"[0-9A-Fa-f]{2}([:-][0-9A-Fa-f]{2}){5}", mac):
        sys.exit("La MAC debe tener el formato 00:11:22:33:44:55.")
    ip = pedir("IP local del PC", ip)
    try:
        ip = str(ipaddress.IPv4Address(ip))
    except ValueError:
        sys.exit("La IP no es válida.")
    return "{" + ", ".join(f"0x{b}" for b in re.split("[:-]", mac)) + "}", ip


def vincular(token):
    codigo = f"{secrets.randbelow(10**6):06d}"
    print(f"\nDesde TU cuenta, abre el bot en Telegram y envíale este código: {codigo}")
    offset, limite = 0, time.monotonic() + 300
    while time.monotonic() < limite:
        for u in api(token, "getUpdates", offset=offset, timeout=20, allowed_updates=["message"]):
            offset = u["update_id"] + 1
            m = u.get("message", {})
            if m.get("text", "").strip() == codigo and m["chat"]["type"] == "private":
                api(token, "getUpdates", offset=offset)  # marcarlo como leído
                return m["from"]["id"]
    sys.exit("No llegó el código en 5 minutos.")


def main():
    if DESTINO.exists():
        print(f"{DESTINO} ya existe.")
        if input("¿Reemplazarlo por completo? Con N solo se añade lo que falte. [s/N] ").strip().lower() != "s":
            completar()
            return
    pc_mac, pc_ip = pedir_pc()
    ssid = input("Nombre del WiFi (2,4 GHz): ")
    clave = getpass.getpass("Clave del WiFi (no se muestra): ")
    if not 1 <= len(ssid.encode()) <= 32:
        sys.exit("El nombre del WiFi debe tener entre 1 y 32 bytes.")
    if clave and not 8 <= len(clave.encode()) <= 63:
        sys.exit("La clave del WiFi debe tener entre 8 y 63 caracteres.")
    token = getpass.getpass("Token de @BotFather (no se muestra): ").strip()
    if not token.replace(":", "").replace("-", "").replace("_", "").isalnum() or not token.isascii():
        sys.exit("El token tiene un formato incorrecto.")
    print(f"Bot reconocido: @{api(token, 'getMe')['username']}")
    usuario = vincular(token)
    publicar_ordenes(token)

    contenido = f"""// Generado por configurar.py. Contiene claves: no compartir.
#pragma once
#define WIFI_SSID {cadena_c(ssid)}
#define WIFI_PASS {cadena_c(clave)}
#define TG_TOKEN {cadena_c(token)}
#define TG_USUARIO {usuario}LL
#define PC_MAC {pc_mac}
#define PC_IP "{pc_ip}"
""" + adicionales()
    guardar(contenido)
    print(f"Cuenta vinculada. Configuración guardada en {DESTINO}")


if __name__ == "__main__":
    try:
        main()
    except (KeyboardInterrupt, EOFError):
        sys.exit("\nCancelado, sin cambios.")
