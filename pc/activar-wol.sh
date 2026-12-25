#!/usr/bin/env bash
# Activa Wake-on-LAN de forma permanente en este PC. Uso: sudo bash activar-wol.sh [interfaz]
set -euo pipefail

[[ $EUID -eq 0 ]] || { echo "Ejecútalo con sudo." >&2; exit 1; }
IFACE="${1:-$(ip -4 route show default | awk '{for (i = 1; i < NF; i++) if ($i == "dev") {print $(i + 1); exit}}')}"
[[ -n "$IFACE" ]] || { echo "No detecto la interfaz; indícala como argumento." >&2; exit 1; }

INFO=$(LC_ALL=C ethtool "$IFACE")
SOPORTE=$(awk '/Supports Wake-on:/ {print $3}' <<<"$INFO")
[[ "$SOPORTE" == *g* ]] || { echo "$IFACE no admite Wake-on-LAN (Supports: ${SOPORTE:-nada})." >&2; exit 1; }

UUID=$(nmcli -g GENERAL.CON-UUID device show "$IFACE")
[[ -n "$UUID" ]] || { echo "$IFACE no tiene una conexión activa en NetworkManager." >&2; exit 1; }

nmcli connection modify "$UUID" 802-3-ethernet.wake-on-lan magic  # para los próximos arranques
ethtool -s "$IFACE" wol g                                         # para ahora, sin cortar la red

echo "Estado actual (debe ser 'g'):"
LC_ALL=C ethtool "$IFACE" | grep '^\s*Wake-on:'
