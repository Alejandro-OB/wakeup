#!/usr/bin/env bash
# Evita que el PC se suspenda solo estando enchufado, en tu sesión y en la pantalla de inicio.
# Uso: bash evitar-suspension.sh   (sin sudo; lo pide al llegar a la pantalla de inicio)
set -euo pipefail
[[ $EUID -ne 0 ]] || { echo "Ejecútalo sin sudo." >&2; exit 1; }

gsettings set org.gnome.settings-daemon.plugins.power sleep-inactive-ac-type nothing

sudo install -d -m 755 /etc/dconf/db/gdm.d
sudo tee /etc/dconf/db/gdm.d/90-wakeup-sin-suspension >/dev/null <<'CONF'
[org/gnome/settings-daemon/plugins/power]
sleep-inactive-ac-type='nothing'
CONF
sudo dconf update
echo "Listo: suspensión automática desactivada."
