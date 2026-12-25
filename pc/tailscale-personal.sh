#!/usr/bin/env bash
# Segundo Tailscale, con cuenta personal, independiente del servicio "tailscaled" del trabajo.
# En modo userspace no crea interfaz ni cambia rutas o DNS: reenvía lo que recibe a 127.0.0.1.
# Uso: sudo bash tailscale-personal.sh
set -euo pipefail
[[ $EUID -eq 0 ]] || { echo "Ejecútalo con sudo." >&2; exit 1; }

SOCKET=/run/tailscale-personal/tailscaled.sock

cat >/etc/systemd/system/tailscaled-personal.service <<UNIT
[Unit]
Description=Tailscale personal (userspace)
Wants=network-online.target
After=network-online.target NetworkManager.service

[Service]
ExecStart=/usr/sbin/tailscaled --tun=userspace-networking --statedir=/var/lib/tailscale-personal --socket=$SOCKET --port=0
StateDirectory=tailscale-personal
StateDirectoryMode=0700
RuntimeDirectory=tailscale-personal
Restart=on-failure
RestartSec=5
DynamicUser=yes

[Install]
WantedBy=multi-user.target
UNIT

cat >/usr/local/bin/tailscale-personal <<CMD
#!/bin/sh
exec /usr/bin/tailscale --socket=$SOCKET "\$@"
CMD
chmod 755 /usr/local/bin/tailscale-personal

systemctl daemon-reload
systemctl enable tailscaled-personal.service
systemctl restart tailscaled-personal.service
for _ in {1..20}; do [[ -S $SOCKET ]] && break; sleep 0.5; done
[[ -S $SOCKET ]] || { echo "No arrancó. Revisa: journalctl -u tailscaled-personal" >&2; exit 1; }

echo "Abre el enlace e inicia sesión con tu cuenta PERSONAL, no la del trabajo."
/usr/local/bin/tailscale-personal up --hostname=pc-casa --accept-dns=false --accept-routes=false
/usr/local/bin/tailscale-personal status
