// Lo normal es generar config.h con: python3 firmware/configurar.py
// config.h contiene claves y no va a git.
#pragma once

// WiFi de casa. La ESP32 clásica solo ve redes de 2,4 GHz.
#define WIFI_SSID "tu-red"
#define WIFI_PASS "tu-clave"

// Token de @BotFather e identificador numérico de la única cuenta autorizada.
#define TG_TOKEN "123456:token"
#define TG_USUARIO 0LL

// PC que se enciende: MAC de la tarjeta cableada e IP fija (reservada en el router).
#define PC_MAC {0x00, 0x11, 0x22, 0x33, 0x44, 0x55}
#define PC_IP "192.168.1.100"
