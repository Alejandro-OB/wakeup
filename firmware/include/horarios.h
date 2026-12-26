// Horarios de encendido: interpretar "7:30 lun-vie", mostrarlos y saber si tocan.
// Sin dependencias de Arduino, para poder probarlo en el PC.
#pragma once

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <string>

struct Horario {
  uint8_t hora;
  uint8_t minuto;
  uint8_t dias;  // bit 0 = domingo, como tm_wday
};

static const uint8_t TODOS_LOS_DIAS = 0x7F;
static const char *const DIAS[7] = {"domingo", "lunes", "martes", "miercoles",
                                    "jueves", "viernes", "sabado"};

// Minúsculas y sin tildes (á y é en UTF-8, las únicas de los días).
static std::string normalizar(const char *s) {
  std::string r;
  for (; *s; s++) {
    uint8_t c = *s, sig = s[1];
    if (c == 0xC3 && (sig == 0xA1 || sig == 0x81)) { r += 'a'; s++; }
    else if (c == 0xC3 && (sig == 0xA9 || sig == 0x89)) { r += 'e'; s++; }
    else r += (c >= 'A' && c <= 'Z') ? (char)(c + 32) : (char)c;
  }
  return r;
}

static int numeroDia(const std::string &d) {
  if (d.size() < 3) return -1;
  for (int i = 0; i < 7; i++)
    if (!strncmp(DIAS[i], d.c_str(), d.size())) return i;
  return -1;
}

// Admite "lun-vie", "lun,mie,vie", nombres completos y "todos". Devuelve 0 si no es válido.
static uint8_t interpretarDias(const std::string &t) {
  if (t.empty() || t == "todos" || t == "diario") return TODOS_LOS_DIAS;
  uint8_t dias = 0;
  size_t i = 0;
  while (true) {
    size_t fin = t.find(',', i);
    std::string parte = t.substr(i, fin == std::string::npos ? fin : fin - i);
    size_t guion = parte.find('-');
    int a = numeroDia(parte.substr(0, guion));
    int b = guion == std::string::npos ? a : numeroDia(parte.substr(guion + 1));
    if (a < 0 || b < 0) return 0;
    for (int d = a;; d = (d + 1) % 7) {
      dias |= 1 << d;
      if (d == b) break;
    }
    if (fin == std::string::npos) return dias;
    i = fin + 1;
  }
}

static bool interpretarHorario(const char *texto, Horario &h) {
  std::string t = normalizar(texto);
  int hora, minuto, leidos = 0;
  if (sscanf(t.c_str(), " %2d:%2d%n", &hora, &minuto, &leidos) != 2) return false;
  if (hora < 0 || hora > 23 || minuto < 0 || minuto > 59) return false;
  std::string dias = t.substr(leidos);
  if (!dias.empty() && dias[0] != ' ') return false;
  std::string limpio;
  for (char c : dias)
    if (c != ' ') limpio += c;
  h = {(uint8_t)hora, (uint8_t)minuto, interpretarDias(limpio)};
  return h.dias != 0;
}

static std::string describirHorario(const Horario &h) {
  char hora[8];
  snprintf(hora, sizeof(hora), "%d:%02d", h.hora, h.minuto);
  std::string r = hora;
  if (h.dias == TODOS_LOS_DIAS) return r + " todos los días";
  if (h.dias == 0x3E) return r + " de lunes a viernes";
  const char *sep = " ";
  for (int i = 1; i <= 7; i++) {  // empezar en lunes
    if (!(h.dias & (1 << (i % 7)))) continue;
    r += sep + std::string(DIAS[i % 7]).substr(0, 3);
    sep = ", ";
  }
  return r;
}

static bool tocaAhora(const Horario &h, int hora, int minuto, int diaSemana) {
  return h.hora == hora && h.minuto == minuto && (h.dias & (1 << diaSemana));
}
