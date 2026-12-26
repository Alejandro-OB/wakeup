# wakeup

Encendido, apagado y supervisión remotos de un PC mediante un bot de Telegram y una ESP32, con acceso posterior por SSH y escritorio remoto. No requiere abrir puertos en el router.

## Contenido

- [Arquitectura](#arquitectura)
- [Requisitos](#requisitos)
- [Instalación](#instalación)
  - [1. Preparar el PC](#1-preparar-el-pc)
  - [2. Configurar el bot y la ESP32](#2-configurar-el-bot-y-la-esp32)
  - [3. Configurar el acceso remoto](#3-configurar-el-acceso-remoto)
  - [4. Configurar el equipo cliente](#4-configurar-el-equipo-cliente)
- [Actualización por WiFi](#actualización-por-wifi)
- [Uso](#uso)
- [Seguridad](#seguridad)
- [Solución de problemas](#solución-de-problemas)
- [Limitaciones](#limitaciones)
- [Estructura del proyecto](#estructura-del-proyecto)
- [Licencia](#licencia)

## Arquitectura

```mermaid
flowchart LR
    C[Equipo cliente] -- "/encender" --> T[Telegram]
    subgraph Red local
        E[ESP32] -- Wake-on-LAN --> P[PC]
    end
    E -- "apagar, reiniciar, info" --> P
    E -- "consulta por HTTPS" --> T
    E -. "señal periódica" .-> H[Healthchecks.io]
    C -- "SSH y RDP por Tailscale" --> P
```

1. La ESP32 permanece encendida en la red local y consulta el bot de Telegram.
2. Al recibir `/encender`, envía un paquete Wake-on-LAN al PC.
3. Comprueba por ping que el PC responde y notifica el resultado.
4. Para apagar, reiniciar o consultar el PC, envía una orden firmada a un servicio local.
5. Con el PC encendido, el acceso se realiza por SSH o RDP a través de Tailscale.

## Requisitos

**Hardware**

- PC conectado al router por cable, con una tarjeta de red y una placa base compatibles con Wake-on-LAN.
- ESP32 clásica con 4 MB de memoria flash.
- Cable USB de datos y un cargador independiente para la ESP32.
- Red WiFi de 2,4 GHz en la misma red local que el PC.

**Software**

- Linux con systemd, NetworkManager y `ethtool`.
- Python 3.9 o posterior.
- Cuenta de Telegram.
- Opcional: cuenta gratuita de [Healthchecks.io](https://healthchecks.io) para recibir un aviso si la ESP32 se desconecta.
- Para el acceso remoto: OpenSSH, Tailscale y GNOME con GDM.

Probado en Fedora 45 Workstation con una placa MSI B550M PRO-VDH WIFI, una tarjeta Realtek RTL8111 y una ESP32-D0WD-V3.

## Instalación

Los comandos se ejecutan desde la raíz del repositorio.

### 1. Preparar el PC

1. Active Wake-on-LAN. El script detecta la interfaz de la ruta por defecto; también puede indicarse como argumento.

   ```bash
   sudo bash pc/activar-wol.sh
   ```

   La salida debe terminar en `Wake-on: g`.

2. Revise la BIOS. Los nombres varían según el fabricante; en placas MSI son:

   | Opción | Valor |
   |---|---|
   | `Resume By PCI-E Device` | Activado |
   | `ErP Ready` | Desactivado |
   | `Restore after AC Power Loss` | Encendido (recomendado) |

3. Reserve en el router una IP fija para el PC. La ESP32 la utiliza para comprobar su estado.

### 2. Configurar el bot y la ESP32

1. Cree un bot en Telegram con [@BotFather](https://t.me/BotFather) mediante `/newbot` y conserve el token.

2. Instale PlatformIO en un entorno virtual:

   ```bash
   python3 -m venv .venv
   .venv/bin/pip install platformio
   ```

3. Ejecute el asistente en el PC que se va a encender:

   ```bash
   python3 firmware/configurar.py
   ```

   El asistente solicita los datos del PC, el WiFi, el token y, de forma opcional, la dirección de un *check* de Healthchecks.io. Para este último se recomienda un periodo y un margen de 5 minutos. Después muestra un código de seis dígitos que debe enviarse al bot para vincular la única cuenta autorizada. El resultado se guarda en `firmware/include/config.h`, excluido de git. Si el archivo ya existe, el asistente permite añadir solo los datos que falten.

4. Instale en el PC el servicio que atiende las órdenes de apagado, reinicio e información:

   ```bash
   sudo bash pc/instalar-agente.sh
   ```

   Utiliza el puerto TCP 19765 y solo acepta conexiones de la red local. Debe reinstalarse si cambia la configuración generada.

5. Conecte la ESP32 por USB y cargue el firmware:

   ```bash
   .venv/bin/pio run -d firmware -t upload
   ```

   El usuario necesita acceso al puerto serie; en Fedora, mediante el grupo `dialout`.

6. Traslade la ESP32 a su cargador, preferiblemente cerca del router, y compruebe que el bot envía `🔌 ESP32 conectada y lista`.

7. Apague el PC y verifique que `/encender` lo inicia.

### 3. Configurar el acceso remoto

1. Desactive la suspensión automática. Ejecute el script sin `sudo`; solicitará la contraseña cuando la necesite.

   ```bash
   bash pc/evitar-suspension.sh
   ```

2. Active el servidor SSH:

   ```bash
   sudo systemctl enable --now sshd
   ```

3. Conecte el PC a Tailscale. Si el equipo no utiliza Tailscale, basta con la instalación estándar y `sudo tailscale up`.

   Si ya está conectado a otra red de Tailscale, por ejemplo una corporativa, el siguiente script crea un segundo servicio independiente que no modifica el existente:

   ```bash
   sudo bash pc/tailscale-personal.sh
   ```

   Abra el enlace que muestra e inicie sesión con la cuenta deseada. El servicio se administra con `tailscale-personal`, por ejemplo:

   ```bash
   tailscale-personal status
   tailscale-personal ip -4
   ```

4. Active el escritorio remoto en **Configuración → Sistema → Escritorio remoto → Inicio de sesión remoto** y defina credenciales distintas de las del sistema. También pueden establecerse desde la terminal:

   ```bash
   sudo grdctl --system rdp set-credentials
   sudo systemctl restart gnome-remote-desktop.service
   ```

### 4. Configurar el equipo cliente

Las instrucciones siguientes corresponden a Fedora. En los ejemplos, sustituya `<usuario>` por el usuario del PC e `<ip-tailscale>` por su dirección en Tailscale.

1. Instale las herramientas y conecte el equipo a la misma red de Tailscale:

   ```bash
   sudo dnf install tailscale remmina remmina-plugins-rdp
   sudo systemctl enable --now tailscaled
   sudo tailscale up
   ```

2. Cree una llave SSH y autorícela en el PC:

   ```bash
   ssh-keygen -t ed25519
   ssh-copy-id <usuario>@<ip-tailscale>
   ```

3. Cree en Remmina una conexión RDP a `<ip-tailscale>`, puerto `3389`, con las credenciales del escritorio remoto.

En Android pueden utilizarse Tailscale, Termux para SSH y un cliente RDP.

## Actualización por WiFi

Tras la primera carga por USB, el firmware puede actualizarse desde cualquier equipo de la misma red que tenga el repositorio y su `config.h`, incluido el propio PC a través de SSH:

```bash
bash firmware/actualizar.sh
```

La versión nueva se da por válida cuando consigue comunicarse con Telegram. Si se bloquea al arrancar o no lo consigue en 5 minutos, la ESP32 vuelve a la versión anterior. Espere el mensaje de confirmación del bot antes de apagar el PC.

## Uso

El bot muestra botones para las órdenes habituales.

| Orden | Resultado |
|---|---|
| `/encender` | Enciende el PC y avisa cuando responde |
| `/apagar`, `/reiniciar` | Solicita confirmación, válida durante 1 minuto |
| `/estado` | Estado del PC y de la ESP32 |
| `/info` | Temperatura, memoria, disco y contenedores del PC |
| `/esp32` | Señal WiFi, memoria, último reinicio y versión de la ESP32 |
| `/programar 7:30 lun-vie` | Programa un encendido; sin argumentos, muestra los existentes y permite borrarlos |

El bot avisa también cuando el PC se enciende o se apaga, cuando el WiFi de la ESP32 es débil y cuando la placa se reinicia.

| Acceso remoto | Procedimiento |
|---|---|
| Abrir una terminal | `ssh <usuario>@<ip-tailscale>` |
| Ver el escritorio | Conectar por RDP a `<ip-tailscale>:3389` |

- `/apagar` y `/reiniciar` cierran las aplicaciones sin guardar los cambios.
- Los horarios utilizan la zona del PC en el que se ejecutó el asistente. Admiten hasta 10 entradas y se conservan sin alimentación.
- `/estado` puede tardar unos 16 segundos en reflejar un apagado.
- Si el PC no responde en 3 minutos tras `/encender`, el bot envía un aviso.
- El escritorio remoto solicita primero sus propias credenciales y después las del sistema.
- GNOME no admite dos sesiones gráficas simultáneas del mismo usuario. Cierre la sesión local antes de conectarse por RDP.

## Seguridad

- El bot solo atiende a la cuenta vinculada, en chat privado, y descarta mensajes con más de 2 minutos de antigüedad.
- El servicio del PC solo admite tres órdenes fijas. Cada una se firma con HMAC-SHA256 sobre un reto de un solo uso, por lo que no puede reutilizarse. No existe ejecución de comandos arbitrarios.
- La actualización por WiFi exige contraseña, pero el firmware, que contiene las claves, viaja sin cifrado propio por la red local. Utilice una red de confianza.
- La ESP32 valida el certificado TLS de Telegram y solo inicia conexiones salientes hacia internet.
- `firmware/include/config.h` contiene la clave del WiFi y el token del bot. No debe publicarse. Ambos datos quedan también almacenados sin cifrar en la ESP32.
- Si el token se filtra, revóquelo con `/revoke` en @BotFather, ejecute de nuevo el asistente y vuelva a cargar el firmware.
- El servicio `tailscaled-personal` reenvía las conexiones a `127.0.0.1`. Los equipos de esa red pueden alcanzar también servicios limitados al propio PC, por lo que solo deben añadirse dispositivos de confianza o restringirse el acceso con las reglas de Tailscale.
- Se recomienda desactivar el acceso SSH por contraseña después de comprobar que la llave funciona.

## Solución de problemas

Para consultar los mensajes de la ESP32:

```bash
.venv/bin/pio device monitor -d firmware
```

| Síntoma | Causa probable y solución |
|---|---|
| `Esperando el WiFi` | Credenciales incorrectas o red de 5 GHz |
| `Esperando la hora` durante más de un minuto | Sin acceso a internet o NTP bloqueado |
| `código 401` | Token incorrecto o revocado |
| `código 409` | Otro programa está consultando el mismo bot |
| Código negativo con error de certificado | Telegram cambió de autoridad certificadora; actualizar `firmware/include/ca.h` |
| La ESP32 no conecta al WiFi mientras está unida al PC por USB | Probarla con un cargador independiente |
| `El servicio del PC no responde` | Revisar `systemctl status wakeup-agente` y el puerto 19765 |
| El PC no enciende | Revisar la BIOS y que la ESP32 no esté en una red de invitados |
| El PC enciende, pero figura como apagado | La IP del PC cambió o el firewall bloquea el ping |
| El teléfono pierde internet al activar Tailscale | Desactivar *Use Tailscale DNS* en la aplicación |
| RDP rechaza todas las conexiones | Comprobar las credenciales con `sudo grdctl --system status` |
| El escritorio remoto indica que ya existe una sesión | Cerrar la sesión local o terminarla por SSH, como se indica a continuación |

Para terminar una sesión gráfica por SSH, identifique la que tiene asignado `seat0`. Se perderán los cambios no guardados.

```bash
loginctl list-sessions
loginctl terminate-session <id>
```

## Limitaciones

- El encendido depende de la conexión a internet de la red local y de la disponibilidad de Telegram.
- Wake-on-LAN puede dejar de funcionar tras un corte eléctrico hasta el siguiente arranque. La opción `Restore after AC Power Loss` mitiga este problema.
- Wake-on-LAN no permite reiniciar un PC bloqueado.
- Si el disco está cifrado con LUKS, el arranque se detiene hasta introducir la clave localmente.

## Estructura del proyecto

```
firmware/
├── configurar.py             Asistente de configuración
├── actualizar.sh             Actualización por WiFi
├── platformio.ini            Configuración de compilación
├── include/
│   ├── ca.h                  Certificados raíz de Telegram y Healthchecks.io
│   ├── config.example.h      Plantilla de configuración
│   └── horarios.h            Interpretación de los encendidos programados
└── src/main.cpp              Firmware de la ESP32
pc/
├── activar-wol.sh            Activa Wake-on-LAN
├── evitar-suspension.sh      Desactiva la suspensión automática
├── instalar-agente.sh        Instala el servicio de órdenes
├── tailscale-personal.sh     Crea un segundo servicio de Tailscale
└── wakeup_agente.py          Servicio de apagado, reinicio e información
```

## Licencia

Distribuido bajo la licencia [MIT](LICENSE).
