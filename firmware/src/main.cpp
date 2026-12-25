// Bot de Telegram que enciende el PC con Wake-on-LAN.
// Órdenes: /encender y /estado. Solo obedece a TG_USUARIO en chat privado.

#include <Arduino.h>
#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <WiFiUdp.h>
#include <ping/ping_sock.h>
#include <time.h>

#include "ca.h"
#include "config.h"

static const uint32_t PING_CADA_MS = 5000;
static const uint32_t PC_OFF_TRAS_MS = 16000;         // unos 3 pings perdidos
static const uint32_t ARRANQUE_MAX_MS = 3 * 60 * 1000;
static const uint32_t REINICIO_MS = 10 * 60 * 1000;   // sin Telegram tanto tiempo: reiniciar
static const time_t ORDEN_CADUCA_S = 120;             // ignorar órdenes acumuladas sin conexión
static const time_t HORA_VALIDA = 1750000000;         // antes de esto, NTP aún no respondió

static WiFiClientSecure tls;
static WiFiUDP udp;

static volatile uint32_t ultimoPing = 0;
static volatile bool huboPing = false;

static int64_t siguienteUpdate = 0;
static uint32_t ultimoContacto = 0;
static bool saludado = false;
static bool esperandoPc = false;
static uint32_t inicioEspera = 0;

// ---------- PC ----------

static bool enviarWol() {
  const uint8_t mac[6] = PC_MAC;
  uint8_t paquete[6 + 16 * 6];
  memset(paquete, 0xFF, 6);
  for (int i = 0; i < 16; i++) memcpy(paquete + 6 + i * 6, mac, 6);

  bool ok = false;
  for (int i = 0; i < 3; i++) {  // UDP no garantiza la entrega
    if (udp.beginPacket(WiFi.broadcastIP(), 9)) {
      udp.write(paquete, sizeof(paquete));
      ok |= udp.endPacket() == 1;
    }
    delay(100);
  }
  return ok;
}

static void alResponderPing(esp_ping_handle_t, void *) {
  ultimoPing = millis();
  huboPing = true;
}

static bool pcEncendido() {
  if (!huboPing) return false;
  uint32_t ultimo = ultimoPing;  // leer antes que millis(): lo cambia otra tarea
  if (millis() - ultimo < PC_OFF_TRAS_MS) return true;
  huboPing = false;
  return false;
}

static void iniciarPing() {
  esp_ping_config_t cfg = ESP_PING_DEFAULT_CONFIG();
  if (!ipaddr_aton(PC_IP, &cfg.target_addr)) {
    Serial.println("PC_IP no es una IP válida");
    return;
  }
  cfg.count = ESP_PING_COUNT_INFINITE;
  cfg.interval_ms = PING_CADA_MS;
  cfg.task_stack_size = 3072;

  esp_ping_callbacks_t cbs = {};
  cbs.on_ping_success = alResponderPing;
  esp_ping_handle_t sesion;
  if (esp_ping_new_session(&cfg, &cbs, &sesion) == ESP_OK) esp_ping_start(sesion);
}

// ---------- Telegram ----------

// No registrar nunca la URL: contiene el token.
static int llamar(const char *metodo, const JsonDocument &cuerpo, String &respuesta) {
  HTTPClient http;
  http.setConnectTimeout(15000);
  http.setTimeout(40000);  // mayor que la espera de getUpdates
  if (!http.begin(tls, String("https://api.telegram.org/bot" TG_TOKEN "/") + metodo)) return -1;
  http.addHeader("Content-Type", "application/json");
  String json;
  serializeJson(cuerpo, json);
  int codigo = http.POST(json);
  if (codigo > 0) respuesta = http.getString();
  http.end();
  if (codigo != 200) {
    char err[96] = "";
    if (codigo < 0) tls.lastError(err, sizeof(err));
    Serial.printf("Telegram %s: código %d %s\n", metodo, codigo, err);
  }
  return codigo;
}

static bool responder(const char *texto) {
  JsonDocument doc;
  doc["chat_id"] = (int64_t)TG_USUARIO;
  doc["text"] = texto;
  String r;
  return llamar("sendMessage", doc, r) == 200;
}

static void atender(const char *texto) {
  if (!strcmp(texto, "/encender")) {
    bool yaEstaba = pcEncendido();
    if (!enviarWol()) {
      responder("❌ No pude enviar la orden por la red.");
    } else if (yaEstaba) {
      responder("✅ El PC ya responde. Envié la orden de todos modos.");
    } else {
      esperandoPc = true;
      inicioEspera = millis();
      responder("⏳ Orden enviada. Te aviso cuando el PC responda.");
    }
  } else if (!strcmp(texto, "/estado")) {
    responder(pcEncendido() ? "🟢 PC encendido" : "🔴 PC apagado o sin red");
  } else {
    responder("Órdenes:\n/encender\n/estado");
  }
}

static bool consultar() {
  JsonDocument pedido;
  pedido["offset"] = siguienteUpdate;
  pedido["limit"] = 1;
  pedido["timeout"] = esperandoPc ? 2 : 25;
  pedido["allowed_updates"].add("message");

  String r;
  if (llamar("getUpdates", pedido, r) != 200) return false;

  JsonDocument doc;
  if (deserializeJson(doc, r)) {
    Serial.println("Respuesta de Telegram ilegible");
    return false;
  }
  for (JsonObject u : doc["result"].as<JsonArray>()) {
    siguienteUpdate = u["update_id"].as<int64_t>() + 1;
    JsonObject m = u["message"];
    int64_t de = m["from"]["id"] | (int64_t)0;
    int64_t chat = m["chat"]["id"] | (int64_t)0;
    if (de != (int64_t)TG_USUARIO || chat != de) {
      Serial.println("Mensaje ignorado: cuenta no autorizada");
      continue;
    }
    if (time(nullptr) - (time_t)(m["date"] | 0L) > ORDEN_CADUCA_S) {
      Serial.println("Mensaje ignorado: antiguo");
      continue;
    }
    atender(m["text"] | "");
  }
  return true;
}

static void vigilarArranque() {
  if (!esperandoPc) return;
  if (pcEncendido()) {
    if (responder("🟢 El PC ya está encendido.")) esperandoPc = false;
  } else if (millis() - inicioEspera > ARRANQUE_MAX_MS) {
    if (responder("⚠️ El PC no respondió en 3 minutos.")) esperandoPc = false;
  }
}

// ---------- Principal ----------

void setup() {
  Serial.begin(115200);
  Serial.println("\nwakeup");
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  configTime(0, 0, "pool.ntp.org", "time.google.com");
  tls.setCACert(CA_CERTS);
  tls.setHandshakeTimeout(15);
}

void loop() {
  static bool pingIniciado = false;

  if (millis() - ultimoContacto > REINICIO_MS) ESP.restart();

  if (WiFi.status() != WL_CONNECTED || time(nullptr) < HORA_VALIDA) {
    static uint32_t aviso = 0;
    if (millis() - aviso > 5000) {
      aviso = millis();
      Serial.printf("Esperando %s\n", WiFi.status() == WL_CONNECTED ? "la hora" : "el WiFi");
    }
    delay(200);
    return;
  }
  if (!pingIniciado) {
    pingIniciado = true;
    Serial.printf("WiFi conectado, IP %s\n", WiFi.localIP().toString().c_str());
    iniciarPing();
  }
  if (!saludado) saludado = responder("🔌 ESP32 conectada y lista.");

  if (consultar()) {
    ultimoContacto = millis();
  } else {
    delay(5000);
  }
  vigilarArranque();
}
