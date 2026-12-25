#!/usr/bin/env python3
"""Pide los datos y genera include/config.h. Las claves no salen de este equipo,
salvo el token, que se envía a Telegram para comprobarlo."""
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
    if DESTINO.exists() and input(f"{DESTINO} ya existe. ¿Reemplazarlo? [s/N] ").lower() != "s":
        sys.exit("Sin cambios.")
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
    api(token, "setMyCommands", commands=[
        {"command": "encender", "description": "Encender el PC"},
        {"command": "estado", "description": "Ver si el PC está encendido"}])

    contenido = f"""// Generado por configurar.py. Contiene claves: no compartir.
#pragma once
#define WIFI_SSID {cadena_c(ssid)}
#define WIFI_PASS {cadena_c(clave)}
#define TG_TOKEN {cadena_c(token)}
#define TG_USUARIO {usuario}LL
#define PC_MAC {pc_mac}
#define PC_IP "{pc_ip}"
"""
    DESTINO.unlink(missing_ok=True)
    fd = os.open(DESTINO, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    with os.fdopen(fd, "w", encoding="utf-8") as f:
        f.write(contenido)
    print(f"Cuenta vinculada. Configuración guardada en {DESTINO}")


if __name__ == "__main__":
    try:
        main()
    except (KeyboardInterrupt, EOFError):
        sys.exit("\nCancelado, sin cambios.")
