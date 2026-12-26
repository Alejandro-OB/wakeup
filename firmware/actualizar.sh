#!/usr/bin/env bash
# Compila el firmware y lo envía a la ESP32 por WiFi, desde un equipo de su misma red.
# Uso: bash firmware/actualizar.sh [IP o nombre de la ESP32]
set -euo pipefail
cd "$(dirname "$0")"
DESTINO="${1:-wakeup-esp32.local}"
CLAVE=$(sed -n 's/^#define OTA_CLAVE "\([0-9a-f]*\)"$/\1/p' include/config.h)
[[ -n "$CLAVE" ]] || { echo "Falta OTA_CLAVE. Ejecuta antes: python3 configurar.py" >&2; exit 1; }
IP=$(getent ahostsv4 "$DESTINO" | awk '{print $1; exit}')
[[ -n "$IP" ]] || { echo "No encuentro $DESTINO. Indica la IP que muestra /esp32 en el bot." >&2; exit 1; }

VENV="$(cd .. && pwd)/.venv/bin"
"$VENV/pio" run
ESPOTA="${PLATFORMIO_CORE_DIR:-$HOME/.platformio}/packages/framework-arduinoespressif32/tools/espota.py"
for intento in 1 2 3 4; do
  ((intento < 4)) || { echo "No se pudo enviar. La ESP32 conserva la versión anterior." >&2; exit 1; }
  "$VENV/python" "$ESPOTA" -i "$IP" -a "$CLAVE" -r -f .pio/build/esp32dev/firmware.bin && break
  echo "Envío interrumpido; reintento." >&2
  sleep 5
done
echo "Enviado. Espera el mensaje de confirmación del bot antes de apagar este equipo."
