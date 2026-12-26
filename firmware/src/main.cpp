// Bot de Telegram que enciende el PC con Wake-on-LAN, y lo apaga, reinicia y consulta
// mediante el servicio pc/wakeup_agente.py. Solo obedece a TG_USUARIO en chat privado.

#include <Arduino.h>
#include <ArduinoJson.h>
#include <ArduinoOTA.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <WiFiUdp.h>
#include <esp_ota_ops.h>
#include <esp_timer.h>
#include <mbedtls/md.h>
#include <ping/ping_sock.h>
#include <time.h>

#include "ca.h"
#include "config.h"
#include "horarios.h"

#if !defined(PC_CLAVE) || !defined(OTA_CLAVE) || !defined(HC_URL) || !defined(ZONA_HORARIA)
#error "Faltan datos en config.h. Ejecuta: python3 firmware/configurar.py"
#endif

static const char VERSION[] = "2.0.3";
static const char EQUIPO[] = "wakeup-esp32";          // nombre en la red: wakeup-esp32.local
static const uint16_t PC_PUERTO = 19765;               // pc/wakeup_agente.py

static const uint32_t PING_CADA_MS = 5000;
static const uint32_t PC_OFF_TRAS_MS = 16000;         // unos 3 pings perdidos
static const uint32_t PC_AVISO_OFF_MS = 45000;        // margen para no avisar de cortes breves
static const uint32_t CAMBIO_MAX_MS = 3 * 60 * 1000;  // encender, apagar o reiniciar
static const uint32_t CONFIRMAR_MS = 60 * 1000;
static const uint32_t SENAL_CADA_MS = 3 * 60 * 1000;  // a Healthchecks.io
static const uint32_t SENAL_REINTENTO_MS = 60 * 1000;
static const uint32_t OTA_VALIDAR_MS = 5 * 60 * 1000; // versión nueva sin Telegram: volver atrás
static const int RSSI_DEBIL = -80;
static const int RSSI_BUENA = -74;
static const uint32_t RSSI_DEBIL_MS = 10 * 60 * 1000;
static const int MAX_HORARIOS = 10;
static const uint32_t WIFI_REINTENTO_MS = 30 * 1000;
static const uint32_t REINICIO_MS = 10 * 60 * 1000;   // sin Telegram tanto tiempo: reiniciar
static const time_t ORDEN_CADUCA_S = 120;             // ignorar órdenes acumuladas sin conexión
static const time_t HORA_VALIDA = 1750000000;         // antes de esto, NTP aún no respondió

static WiFiClientSecure tls;
static WiFiUDP udp;

static volatile uint32_t ultimoPing = 0;
static volatile bool huboPing = false;

static int64_t siguienteUpdate = 0;
static volatile uint32_t ultimoContacto = 0;
static volatile uint32_t wifiDesde = 0;
static volatile bool actualizando = false;
static volatile bool porValidar = false;  // versión recién cargada por WiFi, aún sin confirmar
static bool saludado = false;

// Motivo de un reinicio provocado por el propio firmware; se guarda en la memoria NVS.
enum Motivo : uint8_t { NINGUNO, ACTUALIZACION, SIN_TELEGRAM };
static Preferences memoria;
static Motivo motivo = NINGUNO;

enum EstadoPc { DESCONOCIDO, ENCENDIDO, APAGADO };
static EstadoPc estadoPc = DESCONOCIDO;

// Cambio pedido por el usuario que aún no se ha cumplido.
enum Espera { NADA, ENCENDER, APAGAR, REINICIAR };
static Espera espera = NADA;
static uint32_t inicioEspera = 0;

// Apagado o reinicio pendiente de confirmar con el botón.
static Espera porConfirmar = NADA;
static uint32_t inicioConfirmar = 0;
static uint32_t codigoConfirmar = 0;
static uint32_t codigoUsado = 0;  // para ignorar pulsaciones repetidas del mismo botón

static Horario horarios[MAX_HORARIOS];
static int numHorarios = 0;

static int8_t senalOk = -1;  // última señal a Healthchecks.io: -1 ninguna, 0 falló, 1 bien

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

// Los pings pueden perderse por el WiFi: antes de darlo por apagado, probar el servicio del PC.
static bool pcVivo() {
  if (pcEncendido()) return true;
  WiFiClient c;
  if (!c.connect(PC_IP, PC_PUERTO, 2000)) return false;
  alResponderPing(nullptr, nullptr);
  return true;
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

// Envía una orden firmada al servicio del PC. Devuelve true si la aceptó; el texto queda en detalle.
static bool ordenarPc(const char *orden, String &detalle) {
  WiFiClient c;
  if (!c.connect(PC_IP, PC_PUERTO, 3000)) {
    detalle = "El servicio del PC no responde.";
    return false;
  }
  c.setTimeout(20);  // segundos
  String reto = c.readStringUntil('\n');
  if (reto.length() != 32) {
    detalle = "Respuesta inesperada del PC.";
    return false;
  }
  String mensaje = reto + ":" + orden;
  uint8_t mac[32];
  mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256),
                  (const uint8_t *)PC_CLAVE, strlen(PC_CLAVE),
                  (const uint8_t *)mensaje.c_str(), mensaje.length(), mac);
  char hex[65];
  for (int i = 0; i < 32; i++) snprintf(hex + i * 2, 3, "%02x", mac[i]);
  c.printf("%s %s\n", orden, hex);

  String estado = c.readStringUntil('\n');
  detalle = "";
  uint32_t inicio = millis();
  while ((c.connected() || c.available()) && detalle.length() < 1500 && millis() - inicio < 5000) {
    if (c.available()) detalle += (char)c.read();
    else delay(5);
  }
  if (estado == "ok") return true;
  if (!detalle.length()) detalle = estado.length() ? estado : String("El PC rechazó la orden.");
  return false;
}

// ---------- Telegram ----------

// No registrar nunca la URL: contiene el token.
static int llamarUnaVez(const char *metodo, const JsonDocument &cuerpo, String &respuesta) {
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

// getUpdates ya se repite en loop(); lo demás se perdería si falla la conexión.
static int llamar(const char *metodo, const JsonDocument &cuerpo, String &respuesta) {
  int intentos = strcmp(metodo, "getUpdates") ? 3 : 1;
  while (true) {
    int codigo = llamarUnaVez(metodo, cuerpo, respuesta);
    if ((codigo > 0 && codigo < 500) || --intentos == 0) return codigo;
    tls.stop();  // empezar con una conexión nueva
    delay(500);
  }
}

static void ponerTeclado(JsonDocument &doc) {
  static const char *const FILAS[][3] = {{"⚡ Encender", "🔴 Apagar", "🔄 Reiniciar"},
                                         {"📊 Estado", "ℹ️ Info", nullptr},
                                         {"📡 ESP32", "⏰ Horarios", nullptr}};
  JsonObject teclado = doc["reply_markup"].to<JsonObject>();
  teclado["resize_keyboard"] = true;
  teclado["is_persistent"] = true;
  JsonArray filas = teclado["keyboard"].to<JsonArray>();
  for (auto &fila : FILAS) {
    JsonArray f = filas.add<JsonArray>();
    for (const char *texto : fila)
      if (texto) f.add<JsonObject>()["text"] = texto;
  }
}

static bool responder(const String &texto) {
  JsonDocument doc;
  doc["chat_id"] = (int64_t)TG_USUARIO;
  doc["text"] = texto;
  ponerTeclado(doc);
  String r;
  return llamar("sendMessage", doc, r) == 200;
}

static void agregarBoton(JsonArray filas, const String &texto, const String &datos) {
  JsonObject b = filas.add<JsonArray>().add<JsonObject>();
  b["text"] = texto;
  b["callback_data"] = datos;
}

// ---------- Estado de la ESP32 ----------

static String duracion(uint32_t minutos) {
  String r;
  if (minutos >= 1440) r += String(minutos / 1440) + " d ";
  if (minutos >= 60) r += String(minutos / 60 % 24) + " h ";
  return r + String(minutos % 60) + " min";
}

static const char *calidadWifi(int rssi) {
  if (rssi >= -60) return "excelente";
  if (rssi >= -70) return "buena";
  if (rssi > RSSI_DEBIL) return "regular";
  return "débil";
}

static bool reinicioAnomalo() {
  switch (esp_reset_reason()) {
    case ESP_RST_PANIC:
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT:
    case ESP_RST_BROWNOUT:
      return true;
    default:
      return false;
  }
}

static const char *causaReinicio() {
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON: return "se conectó a la corriente";
    case ESP_RST_BROWNOUT: return "bajada de tensión; revisa el cargador";
    case ESP_RST_PANIC: return "error del programa";
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT: return "el programa se bloqueó";
    default: break;
  }
  if (motivo == ACTUALIZACION) return "actualización";
  if (motivo == SIN_TELEGRAM) return "estuvo 10 minutos sin conexión";
  return "reinicio normal";
}

static bool esp32Sana() {
  return WiFi.RSSI() > RSSI_DEBIL && ESP.getMinFreeHeap() > 20000 && !(HC_URL[0] && senalOk == 0);
}

static String saludEsp32() {
  int rssi = WiFi.RSSI();
  String t = esp32Sana() ? "📡 ESP32 conectada y sana" : "⚠️ ESP32 conectada, con avisos";
  t += "\n📶 WiFi: " + String(calidadWifi(rssi)) + " (" + rssi + " dBm)";
  t += "\n🌐 IP: " + WiFi.localIP().toString();
  t += "\n⏱️ Encendida hace " + duracion(esp_timer_get_time() / 60000000LL);
  t += "\n🧠 Memoria libre: " + String(ESP.getFreeHeap() / 1024) + " KB (mínimo " +
       ESP.getMinFreeHeap() / 1024 + " KB)";
  t += "\n🌡️ Chip: " + String(temperatureRead(), 0) + " °C aprox.";
  t += "\n🔁 Último inicio: " + String(causaReinicio());
  t += "\n🛰️ Vigilancia externa: ";
  t += !HC_URL[0] ? "sin configurar" : senalOk < 0 ? "pendiente" : senalOk ? "funciona" : "falló la última señal";
  return t + "\n🏷️ Versión " + VERSION;
}

// ---------- Horarios ----------

static bool guardarHorarios() {
  if (!numHorarios) return !memoria.isKey("horarios") || memoria.remove("horarios");
  size_t n = numHorarios * sizeof(Horario);
  return memoria.putBytes("horarios", horarios, n) == n;
}

static void cargarHorarios() {
  if (!memoria.isKey("horarios")) return;
  numHorarios = memoria.getBytes("horarios", horarios, sizeof(horarios)) / sizeof(Horario);
}

static void mostrarHorarios() {
  static const char AYUDA[] = "Para añadir uno:\n/programar 7:30 lun-vie\n/programar 9:00 sab,dom\n/programar 6:45";
  if (!numHorarios) {
    responder(String("⏰ No hay encendidos programados.\n\n") + AYUDA);
    return;
  }
  JsonDocument doc;
  doc["chat_id"] = (int64_t)TG_USUARIO;
  doc["text"] = String("⏰ Encendidos programados. Toca uno para borrarlo.\n\n") + AYUDA;
  JsonArray filas = doc["reply_markup"]["inline_keyboard"].to<JsonArray>();
  for (int i = 0; i < numHorarios; i++) {
    const Horario &h = horarios[i];
    // Los datos identifican el horario, no su posición: un botón viejo no borra otro.
    agregarBoton(filas, String("🗑️ ") + describirHorario(h).c_str(),
                 String("borrar:") + h.hora + ":" + h.minuto + ":" + h.dias);
  }
  String r;
  llamar("sendMessage", doc, r);
}

static void programar(const char *texto) {
  while (*texto == ' ') texto++;
  if (!*texto) {
    mostrarHorarios();
    return;
  }
  Horario h;
  if (!interpretarHorario(texto, h)) {
    responder("No entendí el horario. Usa la hora en formato de 24 horas, por ejemplo:\n/programar 7:30 lun-vie");
    return;
  }
  for (int i = 0; i < numHorarios; i++) {
    if (!memcmp(&horarios[i], &h, sizeof(h))) {
      responder("Ese horario ya existe.");
      return;
    }
  }
  if (numHorarios == MAX_HORARIOS) {
    responder("Ya hay 10 horarios. Borra alguno con /programar.");
    return;
  }
  horarios[numHorarios++] = h;
  if (guardarHorarios()) {
    responder(String("✅ Encenderé el PC a las ") + describirHorario(h).c_str() + ".");
  } else {
    numHorarios--;
    responder("❌ No pude guardar el horario.");
  }
}

static bool borrarHorario(const char *datos) {
  int hora, minuto, dias;
  if (sscanf(datos, "%d:%d:%d", &hora, &minuto, &dias) != 3) return false;
  for (int i = 0; i < numHorarios; i++) {
    if (horarios[i].hora != hora || horarios[i].minuto != minuto || horarios[i].dias != dias) continue;
    memmove(&horarios[i], &horarios[i + 1], (numHorarios - i - 1) * sizeof(Horario));
    numHorarios--;
    return guardarHorarios();
  }
  return false;
}

// ---------- Órdenes ----------

static void esperar(Espera que) {
  espera = que;
  inicioEspera = millis();
}

static void encender() {
  bool yaEstaba = pcEncendido();
  if (!enviarWol()) {
    responder("❌ No pude enviar la orden por la red.");
  } else if (yaEstaba) {
    responder("✅ El PC ya responde. Envié la orden de todos modos.");
  } else {
    esperar(ENCENDER);
    responder("⏳ Orden enviada. Te aviso cuando el PC responda.");
  }
}

static void pedirConfirmacion(Espera que) {
  if (!pcVivo()) {
    responder("🔴 El PC ya está apagado o sin red.");
    return;
  }
  porConfirmar = que;
  inicioConfirmar = millis();
  codigoConfirmar = esp_random();
  bool apagar = que == APAGAR;

  JsonDocument doc;
  doc["chat_id"] = (int64_t)TG_USUARIO;
  doc["text"] = String(apagar ? "¿Apagar" : "¿Reiniciar") +
                " el PC?\n⚠️ Se perderá lo que no esté guardado. El botón caduca en 1 minuto.";
  JsonArray filas = doc["reply_markup"]["inline_keyboard"].to<JsonArray>();
  agregarBoton(filas, apagar ? "🔴 Sí, apagar" : "🔄 Sí, reiniciar", String("si:") + codigoConfirmar);
  agregarBoton(filas, "Cancelar", "no");
  String r;
  llamar("sendMessage", doc, r);
}

static void atender(const char *texto) {
  String t = texto;
  auto es = [&](const char *orden, const char *boton) { return t == orden || t == boton; };

  if (es("/encender", "⚡ Encender")) {
    encender();
  } else if (es("/apagar", "🔴 Apagar")) {
    pedirConfirmacion(APAGAR);
  } else if (es("/reiniciar", "🔄 Reiniciar")) {
    pedirConfirmacion(REINICIAR);
  } else if (es("/estado", "📊 Estado")) {
    String r = pcVivo() ? "🟢 PC encendido" : "🔴 PC apagado o sin red";
    r += esp32Sana() ? "\n📡 ESP32 conectada y sana" : "\n⚠️ ESP32 con avisos: consulta /esp32";
    responder(r);
  } else if (es("/info", "ℹ️ Info")) {
    String detalle;
    if (!pcVivo()) responder("🔴 El PC está apagado o sin red.");
    else if (ordenarPc("info", detalle)) responder("🖥️ PC\n" + detalle);
    else responder("❌ " + detalle);
  } else if (es("/esp32", "📡 ESP32")) {
    responder(saludEsp32());
  } else if (es("/programar", "⏰ Horarios")) {
    mostrarHorarios();
  } else if (t.startsWith("/programar ")) {
    programar(texto + strlen("/programar "));
  } else {
    responder("Usa los botones o estas órdenes:\n/encender\n/apagar\n/reiniciar\n/estado\n/info\n/esp32\n/programar");
  }
}

static void atenderBoton(JsonObject boton) {
  const char *datos = boton["data"] | "";
  String r, resultado;

  JsonDocument recibido;  // antes de actuar, para que el botón responda al momento
  recibido["callback_query_id"] = boton["id"];
  recibido["text"] = "Recibido";
  llamar("answerCallbackQuery", recibido, r);

  if (codigoUsado && String("si:") + codigoUsado == datos) return;
  if (!strncmp(datos, "borrar:", 7)) {
    resultado = borrarHorario(datos + 7) ? "🗑️ Horario borrado." : "Ese horario ya no existe.";
  } else if (!strcmp(datos, "no")) {
    porConfirmar = NADA;
    resultado = "Cancelado.";
  } else if (porConfirmar == NADA || millis() - inicioConfirmar > CONFIRMAR_MS ||
             String("si:") + codigoConfirmar != datos) {
    resultado = "Ese botón ya caducó. Vuelve a pedirlo.";
  } else {
    Espera que = porConfirmar;
    porConfirmar = NADA;
    codigoUsado = codigoConfirmar;
    String detalle;
    if (ordenarPc(que == APAGAR ? "apagar" : "reiniciar", detalle)) {
      esperar(que);
      resultado = que == APAGAR ? "⏳ Apagando. Te aviso cuando termine."
                                : "⏳ Reiniciando. Te aviso cuando vuelva.";
    } else {
      resultado = "❌ " + detalle;
    }
  }

  JsonDocument edicion;  // sustituye el mensaje y retira sus botones
  edicion["chat_id"] = (int64_t)TG_USUARIO;
  edicion["message_id"] = boton["message"]["message_id"];
  edicion["text"] = resultado;
  int codigo = llamar("editMessageText", edicion, r);
  if (codigo != 200 && codigo != 400) responder(resultado);  // 400: ya mostraba ese texto
}

static bool consultar() {
  JsonDocument pedido;
  pedido["offset"] = siguienteUpdate;
  pedido["limit"] = 1;
  pedido["timeout"] = !saludado || porValidar ? 0 : espera != NADA ? 2 : 25;
  pedido["allowed_updates"].add("message");
  pedido["allowed_updates"].add("callback_query");

  String r;
  if (llamar("getUpdates", pedido, r) != 200) return false;

  JsonDocument doc;
  if (deserializeJson(doc, r)) {
    Serial.println("Respuesta de Telegram ilegible");
    return false;
  }
  for (JsonObject u : doc["result"].as<JsonArray>()) {
    siguienteUpdate = u["update_id"].as<int64_t>() + 1;
    JsonObject boton = u["callback_query"];
    JsonObject m = u["message"];
    if (!boton.isNull()) {
      int64_t de = boton["from"]["id"] | (int64_t)0;
      int64_t chat = boton["message"]["chat"]["id"] | (int64_t)0;
      if (de == (int64_t)TG_USUARIO && chat == de) atenderBoton(boton);
      continue;
    }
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

// ---------- Vigilancia ----------

// Detecta cambios del PC, avisa y da por cumplida la orden pendiente.
static void vigilarPc() {
  EstadoPc nuevo = estadoPc;
  if (pcEncendido()) {
    nuevo = ENCENDIDO;
  } else {
    // Sin WiFi tampoco hay respuesta: contar solo desde que volvió la conexión.
    uint32_t ping = ultimoPing, wifi = wifiDesde;
    uint32_t ahora = millis();  // después de leerlos: los cambian otras tareas
    uint32_t sinRespuesta = min(ahora - ping, ahora - wifi);
    bool esperado = espera == APAGAR || espera == REINICIAR;
    if (sinRespuesta > (esperado ? PC_OFF_TRAS_MS : PC_AVISO_OFF_MS))
      nuevo = pcVivo() ? ENCENDIDO : APAGADO;
  }

  if (nuevo != estadoPc) {
    const char *aviso = nullptr;
    if (nuevo == ENCENDIDO) {
      if (espera == ENCENDER) aviso = "🟢 El PC ya está encendido.";
      else if (espera == REINICIAR) aviso = "🟢 El PC se reinició y ya está encendido.";
      else if (estadoPc == APAGADO) aviso = "🟢 El PC se encendió.";
    } else {
      if (espera == APAGAR) aviso = "🔴 El PC se apagó.";
      else if (espera != REINICIAR && estadoPc == ENCENDIDO) aviso = "🔴 El PC se apagó o perdió la red.";
    }
    if (aviso && !responder(aviso)) return;  // se reintenta en la próxima vuelta
    bool cumplida = nuevo == ENCENDIDO ? (espera == ENCENDER || espera == REINICIAR) : espera == APAGAR;
    if (cumplida) espera = NADA;
    estadoPc = nuevo;
  } else if (espera == ENCENDER && pcEncendido()) {
    // Se apagó y volvió antes de registrarse el cambio.
    if (responder("🟢 El PC ya está encendido.")) espera = NADA;
  }

  if (espera != NADA && millis() - inicioEspera > CAMBIO_MAX_MS) {
    const char *aviso = espera == ENCENDER  ? "⚠️ El PC no respondió en 3 minutos."
                        : espera == APAGAR  ? "⚠️ El PC sigue encendido después de 3 minutos."
                        : estadoPc == APAGADO ? "⚠️ El PC se apagó, pero no ha vuelto en 3 minutos."
                                              : "⚠️ El PC no se ha reiniciado en 3 minutos.";
    if (responder(aviso)) espera = NADA;
  }
}

static void vigilarHorarios() {
  static time_t revisado = 0;  // último minuto comprobado
  time_t minuto = time(nullptr) / 60;
  if (!revisado) revisado = minuto - 1;
  if (minuto - revisado > 10) revisado = minuto - 10;  // recuperar solo retrasos breves
  bool toca = false;
  while (revisado < minuto) {
    time_t t = ++revisado * 60;
    struct tm l;
    localtime_r(&t, &l);
    for (int i = 0; i < numHorarios; i++) toca |= tocaAhora(horarios[i], l.tm_hour, l.tm_min, l.tm_wday);
  }
  if (!toca || pcEncendido()) return;
  bool enviado = enviarWol();
  if (enviado) esperar(ENCENDER);
  responder(enviado ? "⏰ Encendido programado: orden enviada." : "❌ Falló el encendido programado.");
}

static void caducarConfirmacion() {
  if (porConfirmar != NADA && millis() - inicioConfirmar > CONFIRMAR_MS) porConfirmar = NADA;
}

static void vigilarWifi() {
  static uint32_t debilDesde = 0;
  static bool avisado = false;
  int rssi = WiFi.RSSI();
  if (rssi == 0) return;  // sin lectura
  if (rssi >= RSSI_BUENA) {
    debilDesde = 0;
    avisado = false;
  } else if (rssi <= RSSI_DEBIL) {
    if (!debilDesde) debilDesde = millis();
    if (!avisado && millis() - debilDesde > RSSI_DEBIL_MS)
      avisado = responder("⚠️ La ESP32 lleva 10 minutos con WiFi débil (" + String(rssi) +
                          " dBm). Acércala al router.");
  } else if (!avisado) {
    debilDesde = 0;
  }
}

// Solo se llama cuando Telegram funciona, así que la señal equivale a "el bot está operativo".
static void enviarSenal() {
  static uint32_t ultima = 0;
  if (!HC_URL[0]) return;
  if (espera != NADA || porConfirmar != NADA) return;  // no retrasar una orden en curso
  if (senalOk >= 0 && millis() - ultima < (senalOk ? SENAL_CADA_MS : SENAL_REINTENTO_MS)) return;
  ultima = millis();
  WiFiClientSecure cliente;
  cliente.setCACert(CA_SALUD);
  cliente.setHandshakeTimeout(15);
  HTTPClient http;
  http.setConnectTimeout(10000);
  http.setTimeout(10000);
  int codigo = http.begin(cliente, HC_URL) ? http.GET() : -1;
  http.end();
  senalOk = codigo == 200;
  if (!senalOk) Serial.printf("Healthchecks: código %d\n", codigo);
}

// ---------- Actualización por WiFi ----------

// Arduino daría por buena la versión nueva al arrancar; se confirma tras hablar con Telegram.
extern "C" bool verifyRollbackLater() { return true; }

static void reiniciarPor(Motivo m) {
  memoria.putUChar("motivo", m);
  ESP.restart();
}

// Tarea aparte: atiende las actualizaciones aunque loop() esté esperando a Telegram,
// y reinicia si loop() se queda sin conexión o bloqueado.
static void tareaMantenimiento(void *) {
  bool iniciada = false;
  while (true) {
    if (!iniciada && WiFi.status() == WL_CONNECTED) {
      ArduinoOTA.begin();
      iniciada = true;
    }
    if (iniciada) ArduinoOTA.handle();
    if (porValidar && millis() > OTA_VALIDAR_MS) esp_ota_mark_app_invalid_rollback_and_reboot();
    uint32_t contacto = ultimoContacto;
    if (millis() - contacto > REINICIO_MS) reiniciarPor(SIN_TELEGRAM);
    delay(100);
  }
}

static void prepararActualizacion() {
  esp_ota_img_states_t estado;
  porValidar = esp_ota_get_state_partition(esp_ota_get_running_partition(), &estado) == ESP_OK &&
               estado == ESP_OTA_IMG_PENDING_VERIFY;
  ArduinoOTA.setHostname(EQUIPO);
  ArduinoOTA.setPassword(OTA_CLAVE);
  ArduinoOTA.onStart([] { actualizando = true; });
  ArduinoOTA.onError([](ota_error_t) { actualizando = false; });
  ArduinoOTA.onEnd([] { memoria.putUChar("motivo", ACTUALIZACION); });
  xTaskCreate(tareaMantenimiento, "mantenimiento", 8192, nullptr, 1, nullptr);
}

static bool saludar(bool validada) {
  String t;
  if (validada) t = String("✅ ESP32 actualizada a la versión ") + VERSION + ".";
  else if (motivo == ACTUALIZACION) t = String("⚠️ La actualización falló. Sigo con la versión ") + VERSION + ".";
  else if (reinicioAnomalo()) t = String("⚠️ La ESP32 se reinició: ") + causaReinicio() + ".";
  else t = String("🔌 ESP32 conectada y lista (") + causaReinicio() + ").";
  return responder(t);
}

// ---------- Principal ----------

void setup() {
  Serial.begin(115200);
  Serial.printf("\nwakeup %s\n", VERSION);
  memoria.begin("wakeup");
  motivo = (Motivo)memoria.getUChar("motivo", NINGUNO);
  cargarHorarios();

  WiFi.onEvent([](WiFiEvent_t, WiFiEventInfo_t) { wifiDesde = millis(); },
               ARDUINO_EVENT_WIFI_STA_GOT_IP);
  WiFi.onEvent([](WiFiEvent_t, WiFiEventInfo_t i) {
    uint8_t razon = i.wifi_sta_disconnected.reason;
    Serial.printf("WiFi desconectado: %u %s\n", razon, WiFi.disconnectReasonName((wifi_err_reason_t)razon));
  }, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
  WiFi.setHostname(EQUIPO);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.setSleep(false);  // con cargador no hace falta ahorrar, y mejora la conexión
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  configTzTime(ZONA_HORARIA, "pool.ntp.org", "time.google.com");
  tls.setCACert(CA_CERTS);
  tls.setHandshakeTimeout(15);
  prepararActualizacion();
}

void loop() {
  static bool pingIniciado = false;
  static bool validada = false;

  if (actualizando) {
    delay(100);
    return;
  }
  if (WiFi.status() != WL_CONNECTED || time(nullptr) < HORA_VALIDA) {
    static uint32_t aviso = 0;
    if (millis() - aviso > 5000) {
      aviso = millis();
      Serial.printf("Esperando %s\n", WiFi.status() == WL_CONNECTED ? "la hora" : "el WiFi");
    }
    // La reconexión automática se rinde con algunos errores: insistir desde aquí.
    static uint32_t intento = 0;
    if (WiFi.status() == WL_CONNECTED) {
      intento = millis();
    } else if (millis() - intento > WIFI_REINTENTO_MS) {
      intento = millis();
      WiFi.disconnect();
      WiFi.begin(WIFI_SSID, WIFI_PASS);
    }
    delay(200);
    return;
  }
  if (!pingIniciado) {
    pingIniciado = true;
    Serial.printf("WiFi conectado, IP %s\n", WiFi.localIP().toString().c_str());
    iniciarPing();
  }

  caducarConfirmacion();
  vigilarHorarios();
  if (consultar()) {
    ultimoContacto = millis();
    if (porValidar && esp_ota_mark_app_valid_cancel_rollback() == ESP_OK) {
      porValidar = false;
      validada = true;
    }
    if (!saludado && saludar(validada)) {
      saludado = true;
      memoria.putUChar("motivo", NINGUNO);
    }
    enviarSenal();
  } else {
    delay(5000);
  }
  vigilarPc();
  vigilarWifi();
}
