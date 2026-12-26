#!/usr/bin/env bash
# Instala el servicio que permite a la ESP32 apagar, reiniciar y consultar este PC.
# Requiere haber ejecutado antes firmware/configurar.py. Uso: sudo bash pc/instalar-agente.sh
set -euo pipefail
[[ $EUID -eq 0 ]] || { echo "Ejecútalo con sudo." >&2; exit 1; }

DIR=$(cd "$(dirname "$0")" && pwd)
CONFIG="$DIR/../firmware/include/config.h"
CLAVE=$(sed -n 's/^#define PC_CLAVE "\([0-9a-f]\{64\}\)"$/\1/p' "$CONFIG")
[[ -n "$CLAVE" ]] || { echo "Falta PC_CLAVE. Ejecuta antes: python3 firmware/configurar.py" >&2; exit 1; }

IFACE=$(ip -4 route show default | awk '{for (i = 1; i < NF; i++) if ($i == "dev") {print $(i + 1); exit}}')
RED=$(ip -4 route show dev "$IFACE" scope link proto kernel | awk '{print $1; exit}')
[[ "$RED" == */* ]] || { echo "No detecto la red local." >&2; exit 1; }

install -d -m 700 /etc/wakeup
(umask 077; printf '%s\n' "$CLAVE" >/etc/wakeup/clave)
install -m 755 "$DIR/wakeup_agente.py" /usr/local/bin/wakeup-agente

cat >/etc/systemd/system/wakeup-agente.service <<UNIT
[Unit]
Description=Órdenes de la ESP32 (wakeup)
After=network.target

[Service]
ExecStart=/usr/bin/python3 -I /usr/local/bin/wakeup-agente
Restart=on-failure
RestartSec=5
# Solo la red local; tampoco entra lo que Tailscale reenvía a 127.0.0.1.
IPAddressDeny=any
IPAddressAllow=$RED
CapabilityBoundingSet=CAP_SYS_BOOT
NoNewPrivileges=yes
ProtectSystem=strict
ProtectHome=yes
PrivateTmp=yes
PrivateDevices=yes
ProtectKernelTunables=yes
ProtectKernelModules=yes
ProtectControlGroups=yes
RestrictAddressFamilies=AF_UNIX AF_INET
MemoryMax=100M
TasksMax=30

[Install]
WantedBy=multi-user.target
UNIT

systemctl daemon-reload
systemctl enable wakeup-agente.service
systemctl restart wakeup-agente.service
sleep 1
systemctl is-active --quiet wakeup-agente.service || { echo "No arrancó. Revisa: journalctl -u wakeup-agente" >&2; exit 1; }

# Fedora Workstation ya permite este puerto; otras zonas necesitan abrirlo.
if command -v firewall-cmd >/dev/null && firewall-cmd --state &>/dev/null; then
  ZONA=$(firewall-cmd --get-zone-of-interface="$IFACE" 2>/dev/null || firewall-cmd --get-default-zone)
  if ! firewall-cmd --zone="$ZONA" --query-port=19765/tcp &>/dev/null; then
    firewall-cmd --zone="$ZONA" --add-port=19765/tcp
    firewall-cmd --permanent --zone="$ZONA" --add-port=19765/tcp
  fi
fi
echo "Servicio activo. Solo acepta órdenes firmadas desde $RED."
