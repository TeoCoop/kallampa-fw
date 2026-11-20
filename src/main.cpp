#include <Arduino.h>
#include <WiFi.h>
#include <WiFiManager.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <DHT.h>
#include <Wire.h>
#include <Adafruit_SHT31.h>
#include <Preferences.h>
#include <vector>
#include "mdns.h"
#include "esp_system.h"
#include <stdarg.h>
#include <time.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <ArduinoOTA.h>

#ifndef FW_VERSION
#define FW_VERSION "desconocida"
#endif

static const char *AP_PASS = "12345678";
static const int RESET_PIN = 0;  // Botón BOOT
static const int DHT_PIN = 4;           // DATA del DHT22
static const int SHT_SDA_PIN = 21;     // SDA del SHT30 (I2C)
static const int SHT_SCL_PIN = 22;     // SCL del SHT30 (I2C)
static const uint32_t SHT_I2C_HZ = 20000;  // I2C lento: aguanta mejor cables largos y pull-up débiles
static const int SENSOR_POWER_PIN = 5;   // VCC del sensor (DHT22 o SHT30): se alimenta desde un pin para poder reiniciarlo
static const int HUMIDIFIER_PIN = 26;  // CH1 del relé de estado sólido del humidificador
static const int EXTRACTOR_PIN = 27;  // CH1 del relé de estado sólido del extractor
static const int HEATER_PIN = 25;     // IN del módulo relé de la calefacción
static const int FLOAT_PIN = 32;      // Flotante del tanque a GND
// Con qué nivel prende cada salida (true = HIGH prende, false = LOW prende)
static const bool HUMIDIFIER_ACTIVE_HIGH = true;   // Relé de estado sólido (mismo modelo que el del extractor): prende con HIGH
static const bool EXTRACTOR_ACTIVE_HIGH = true;    // Relé de estado sólido: aunque dice "low level trigger", prende con HIGH
static const bool HEATER_ACTIVE_HIGH = false;      // Relé común, se activa con señal baja
static const int FLOAT_EMPTY_LEVEL = LOW;     // Este flotante cierra el circuito cuando el tanque está vacío
static const unsigned long EXTRACTOR_MAX_SEC = 86400;  // 24 h
static const unsigned long SENSOR_INTERVAL_MS = 2500;  // El DHT22 necesita al menos 2 s entre lecturas (el SHT30 usa lo mismo)
static const unsigned long FLOAT_DEBOUNCE_MS = 3000;  // El flotante tiene que quedarse quieto 3 s (el agua se mueve)
static const unsigned long NOTIFY_RETRY_MS = 60000;              // Si falla un aviso o un resumen, se reintenta al minuto
static const long LOCAL_UTC_OFFSET_SEC = -3L * 3600;             // Hora de Argentina (UTC−3, sin horario de verano)
static const long SUMMARY_LATE_MAX_SEC = 12L * 3600;             // Si estuvo apagado a la hora del resumen, lo manda hasta 12 h tarde
static const unsigned long STATS_SAVE_MS = 30UL * 60 * 1000;     // Cada cuánto se guardan los contadores del resumen
static const unsigned long SENSOR_GRACE_MS = 2UL * 60 * 1000;  // Si falla, se sigue con la última lectura hasta 2 min
static const uint8_t SENSOR_FAILS_BEFORE_RESET = 3;  // Lecturas fallidas seguidas antes de reiniciar el sensor
static const unsigned long SENSOR_POWER_OFF_MS = 1000;  // Tiempo sin alimentación al reiniciarlo
static const unsigned long SENSOR_WARMUP_MS = 2000;     // El DHT22 necesita unos segundos después de prender
static const unsigned long SENSOR_RESET_MIN_INTERVAL_MS = 30000;  // Como mucho un reinicio cada 30 s
static const unsigned long DISCOVERY_INTERVAL_MS = 30000;
static const uint32_t DISCOVERY_TIMEOUT_MS = 3000;
static const size_t MAX_PEERS = 20;
static const uint8_t PEER_MAX_MISSED = 3;  // Búsquedas seguidas sin respuesta antes de sacarlo de la lista
static const size_t LOG_SIZE = 100;       // Mensajes que se guardan en RAM para el panel
static const size_t LOG_TEXT_LEN = 96;
static const uint16_t HISTORY_INTERVAL_MAX_MIN = 60;
static const size_t HISTORY_QUEUE_MAX = 144;       // Máximo de muestras pendientes sin conexión (RAM)
static const uint16_t HISTORY_HTTP_TIMEOUT_MS = 4000;
static const unsigned long HISTORY_TLS_TIMEOUT_SEC = 8;
static const time_t TIME_VALID_AFTER = 1700000000;  // Antes de esto el reloj todavía no se sincronizó por NTP
static const size_t TEMP_SMOOTH_N = 6;               // Lecturas promediadas para el control (~15 s)
static const uint8_t HEAT_LEARN_CYCLES = 2;          // Ciclos prendido/apagado que se miden antes de regular
static const unsigned long HEAT_MIN_PULSE_MS = 10000;  // Pulso mínimo del relé (prendido o apagado)
static const uint8_t HEAT_LIMIT_HITS_RELEARN = 3;    // Salidas del rango que hacen volver a aprender...
static const unsigned long HEAT_LIMIT_HITS_WINDOW_MS = 3UL * 3600 * 1000;  // ...si pasan dentro de 3 h
static const unsigned long HUM_WINDOW_MS = 60000;     // Humedad inteligente: decide cuánto prender en cada minuto
static const unsigned long HUM_MIN_PULSE_MS = 4000;   // Pulso mínimo del humidificador (prendido o apagado)
static const float HUM_FORGET = 0.99f;                // Cuánto pesa lo viejo en cada ventana (~100 min de memoria)
static const float HUM_P_MAX = 1000;                  // Tope de incertidumbre: sin datos nuevos no se desaprende
static const float HUM_HORIZON = 3;                   // Ventanas en las que busca llegar al objetivo
static const float HUM_MIN_GAIN = 0.2f;               // % por ventana al 100 % por debajo del cual no se confía
static const uint8_t HUM_LEARN_WINDOWS = 3;           // Ventanas prendido y apagado que tiene que ver antes de regular
static const uint8_t HUM_LEARN_MIN_WINDOWS = 10;      // Ventanas aprendidas antes de regular
static const unsigned long HUM_SAVE_INTERVAL_MS = 6UL * 3600 * 1000;  // Cada cuánto guarda lo aprendido (cuida la flash)
static const uint8_t HUM_SUMMARY_WINDOWS = 30;        // Regulando, resumen en el registro cada 30 ventanas (en vez de cada pulso)

WebServer server(80);
DHT dht(DHT_PIN, DHT22);
Adafruit_SHT31 sht;
Preferences prefs;

String deviceId;    // Últimos 3 bytes de la MAC, ej. "a1b2c3"
String deviceName;  // Nombre editable, también es el hostname (<nombre>.local) y la red del portal

struct Peer {
  String name;
  IPAddress ip;
  uint8_t missed;
};
std::vector<Peer> peers;
mdns_search_once_t *discovery = nullptr;
unsigned long lastDiscoveryAt = 0;

float lastTemperature = NAN;
float lastHumidity = NAN;
bool lastReadOk = false;      // Hay una lectura válida de hace menos de SENSOR_GRACE_MS (la usan los controles)
bool hasValidRead = false;
unsigned long lastValidAt = 0;
unsigned long sensorFailingSince = 0;  // 0 = el sensor está leyendo bien
bool sensorGraceExpired = false;
unsigned long lastReadAt = 0;
enum SensorType : uint8_t { SENSOR_DHT22, SENSOR_SHT30 };
SensorType sensorType = SENSOR_DHT22;  // Se elige en Configuración → Equipo
bool shtFound = false;                 // El SHT30 respondió en el I2C
enum SensorPower { SENSOR_PWR_READY, SENSOR_PWR_OFF, SENSOR_PWR_WARMUP };
SensorPower sensorPower = SENSOR_PWR_READY;
unsigned long sensorPowerChangedAt = 0;
unsigned long sensorLastResetAt = 0;
bool sensorWasReset = false;
uint8_t sensorFailsInRow = 0;

bool humEnabled = true;
int humMin = 85;
int humMax = 95;
bool humidifierOn = false;
unsigned long humidifierOnSince = 0;
unsigned long humidifierOnMs = 0;  // Tiempo encendido acumulado desde la última muestra del historial

// Humedad inteligente (opcional): aprende en línea, por mínimos cuadrados recursivos, cuánto sube la
// humedad por ventana con el humidificador, cuánto se pierde y (si se elige) cuánto saca el extractor.
// Con eso decide qué parte de cada ventana va prendido. El mínimo y el máximo siguen siendo límites.
bool humSmart = false;
bool humSmartExt = false;  // Tener en cuenta el extractor en lo que aprende
enum HumParam { HP_ON_NOW, HP_ON_PREV, HP_LOSS, HP_EXT, HP_N };
float humTheta[HP_N];      // % por ventana: humidificador (esta y la anterior), pérdida y extractor
float humP[HP_N][HP_N];    // Incertidumbre de lo aprendido
bool humModelReady = false;
uint8_t humModelWins = 0, humOnWins = 0, humOffWins = 0;  // Ventanas aprendidas, prendido y apagado
unsigned long humLastSaveAt = 0;
float humPower = 0;        // % de la ventana actual que va prendido
unsigned long humWinOnTarget = 0;
// Para el resumen periódico mientras regula
uint8_t humSumWins = 0;
uint16_t humSumPulses = 0;
float humSumPower = 0;
// Ventana en curso
unsigned long humWinStart = 0;
unsigned long humWinOnMs = 0, humWinOnSince = 0;
float humWinSum = 0;
uint16_t humWinReads = 0, humWinExtReads = 0;
// Ventana anterior
bool humPrevValid = false;
float humPrevMean = 0, humPrevU = 0;

bool heatEnabled = false;
float tempMin = 20.0;
float tempMax = 24.0;
uint16_t heaterWatts = 150;  // Potencia del calefactor, solo para estimar el consumo en el panel
bool heaterOn = false;
unsigned long heaterOnSince = 0;
unsigned long heaterOnMs = 0;

// Temperatura suavizada para el control (promedio de las últimas lecturas válidas)
float tempRing[TEMP_SMOOTH_N];
size_t tempRingCount = 0;
size_t tempRingPos = 0;

// Calefacción adaptativa: primero aprende cómo responde la carpa (con histéresis entre mínima y
// máxima) y después regula con un PI que prende el relé una parte de cada ventana de tiempo
enum HeatMode { HEAT_LEARNING, HEAT_PI };
HeatMode heatMode = HEAT_LEARNING;
bool modelValid = false;
float modelDeadSec = 0;  // Retardo entre prender/apagar y que el sensor lo note
float modelGain = 0;     // °C/min que sube con el calefactor al 100 % (sin contar pérdidas)
float modelLoss = 0;     // °C/min que baja con el calefactor apagado

// Ciclo de aprendizaje en curso
enum LearnPhase { CYC_IDLE, CYC_ON, CYC_OFF };
LearnPhase cycPhase = CYC_IDLE;
unsigned long cycOnAt = 0, cycLowAt = 0, cycOffAt = 0, cycPeakAt = 0;
float cycLow = 0, cycOffTemp = 0, cycPeak = 0;
uint8_t learnCount = 0;
float learnDeadSum = 0, learnGainSum = 0, learnLossSum = 0;

// Regulación PI
float piIntegral = 0;  // % de potencia
float heatPower = 0;   // % de la ventana actual que va prendido
unsigned long windowStart = 0;
unsigned long windowOnMs = 0;
int heatLimit = 0;     // 1 = por encima de la máxima, -1 = por debajo de la mínima
uint8_t limitHits = 0;
unsigned long firstLimitHitAt = 0;

bool extEnabled = false;
unsigned long extOffSec = 900;
unsigned long extOnSec = 30;
bool extractorOn = false;
unsigned long extractorOnSince = 0;
unsigned long extractorOnMs = 0;
unsigned long phaseStartedAt = 0;
bool extHumEnabled = false;  // No prender el extractor con humedad baja
int extHumMin = 80;
bool extWaitingHum = false;  // Le toca prender pero la humedad no lo deja

// Flotante: control de nivel de agua
bool floatEnabled = false;
bool floatCutHum = true;   // Sin agua se apaga el humidificador
bool floatCutExt = false;  // Sin agua se pausa el extractor
bool waterEmpty = false;   // Estado ya filtrado por el antirrebote
bool floatRaw = false;     // Última lectura cruda (true = vacío)
unsigned long floatChangedAt = 0;

// Avisos por Discord del nivel de agua
enum NotifyKind : uint8_t { NOTIFY_NONE, NOTIFY_LOW, NOTIFY_RESTORED, NOTIFY_REMINDER };
String discordUrl;                    // Webhook del canal (vacío = sin avisos)
NotifyKind notifyPending = NOTIFY_NONE;
unsigned long notifyRetryAt = 0;
bool notifyRetrying = false;
unsigned long waterLowSince = 0;      // Desde cuándo está el nivel bajo
unsigned long waterLowLastMs = 0;     // Cuánto duró la última vez que estuvo bajo (para el aviso de restablecido)
unsigned long lastLowNoticeAt = 0;    // Último aviso de nivel bajo enviado (para el recordatorio)
bool lowNoticeSent = false;
String notifyLastError;
bool notifyWater = true;     // Avisar cuando el nivel baja
uint8_t reminderHours = 5;   // Recordatorio mientras siga bajo (0 = no repite)

// Resúmenes diario y semanal
bool weeklyEnabled = false;
uint8_t weeklyDay = 1;        // 0 = domingo … 6 = sábado
uint16_t weeklyMinute = 540;  // Minuto del día (hora de Argentina)
bool dailyEnabled = false;
uint16_t dailyMinute = 540;
uint32_t weeklyLast = 0;      // Epoch del último resumen enviado
uint32_t dailyLast = 0;
bool weeklyPending = false;
bool dailyPending = false;
bool summaryRetrying = false;
unsigned long summaryRetryAt = 0;
unsigned long lastSummaryCheckAt = 0;

// Contadores que sabe solo el equipo, uno por resumen (cada uno se pone en cero al mandar el suyo)
static const uint8_t STATS_VERSION = 1;
struct PeriodStats {
  uint8_t ver;
  uint8_t lastReset;      // Motivo del último arranque que no fue por software (0 = ninguno)
  uint16_t boots;
  uint16_t lowEvents;     // Veces que bajó el nivel de agua
  uint16_t sensorResets;
  uint32_t since;         // Epoch desde el que se cuenta (0 = la hora todavía no estaba sincronizada)
  uint32_t lowSec;        // Segundos con el nivel bajo
  uint32_t sensorDownSec; // Segundos sin lecturas del sensor
  uint32_t wifiDownSec;   // Segundos sin WiFi
};
PeriodStats weekStats;
PeriodStats dayStats;
unsigned long statsTickAt = 0;
unsigned long statsSavedAt = 0;

void statsSensorReset() {
  weekStats.sensorResets++;
  dayStats.sensorResets++;
}

// Historial en InfluxDB
bool histEnabled = false;
uint16_t historyIntervalMin = 5;  // Cada cuántos minutos se toma una muestra
String influxUrl;
String influxOrg;
String influxBucket;
String influxToken;
std::vector<String> historyQueue;  // Cada elemento es una muestra en line protocol (1 o 2 líneas)
unsigned long lastHistoryAt = 0;
time_t historyLastOk = 0;
String historyLastError;
bool timeSynced = false;

unsigned long extractorPhaseMs();

// ---- Registro: últimos mensajes en RAM (se pierden al reiniciar) ----
struct LogEntry {
  uint32_t seq;
  uint32_t ms;
  uint16_t repeat;
  char text[LOG_TEXT_LEN];
};
LogEntry logBuffer[LOG_SIZE];
uint32_t logSeq = 0;  // seq del último mensaje; el buffer guarda los últimos LOG_SIZE

// Escribe por serial y guarda en el registro. Si se repite el último mensaje, solo suma al contador.
void logMsg(const char *fmt, ...) {
  char text[LOG_TEXT_LEN];
  va_list args;
  va_start(args, fmt);
  vsnprintf(text, sizeof(text), fmt, args);
  va_end(args);
  Serial.println(text);

  if (logSeq > 0) {
    LogEntry &last = logBuffer[(logSeq - 1) % LOG_SIZE];
    if (strcmp(last.text, text) == 0) {
      if (last.repeat < UINT16_MAX) last.repeat++;
      last.ms = millis();
      return;
    }
  }
  LogEntry &entry = logBuffer[logSeq % LOG_SIZE];
  entry.seq = ++logSeq;
  entry.ms = millis();
  entry.repeat = 1;
  strncpy(entry.text, text, sizeof(entry.text));
}

const char *resetReasonText(esp_reset_reason_t reason = esp_reset_reason()) {
  switch (reason) {
    case ESP_RST_POWERON: return "encendido o corte de luz";
    case ESP_RST_SW: return "reinicio por software";
    case ESP_RST_PANIC: return "cuelgue (error del programa)";
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT: return "cuelgue (watchdog)";
    case ESP_RST_BROWNOUT: return "caída de tensión (brownout)";
    case ESP_RST_EXT: return "botón de reset";
    case ESP_RST_DEEPSLEEP: return "salida de deep sleep";
    default: return "desconocido";
  }
}

extern const char index_html[] asm("_binary_web_index_html_start");

void handleRoot() {
  // send_P lo manda desde la flash de a pedazos: copiarlo a un String (~80 KB) puede no entrar en RAM
  server.send_P(200, "text/html", index_html, strlen(index_html));
}

void handleStatus() {
  server.send(200, "application/json", "{\"status\":\"OK\"}");
}

void setRelay(int pin, bool activeHigh, bool on) {
  digitalWrite(pin, on == activeHigh ? HIGH : LOW);
}

void setHumidifier(bool on) {
  if (on == humidifierOn) return;
  humidifierOn = on;
  if (on) {
    humidifierOnSince = humWinOnSince = millis();
  } else {
    humidifierOnMs += millis() - humidifierOnSince;
    humWinOnMs += millis() - humWinOnSince;
  }
  setRelay(HUMIDIFIER_PIN, HUMIDIFIER_ACTIVE_HIGH, on);
  // Regulando prende de a pulsos cada minuto: se cuentan para el resumen en vez de llenar el registro
  if (humSmart && humModelReady) {
    if (on) humSumPulses++;
    return;
  }
  logMsg(on ? "Humidificador ENCENDIDO" : "Humidificador APAGADO");
}

bool humCutByWater() {
  return floatEnabled && waterEmpty && floatCutHum;
}

bool extCutByWater() {
  return floatEnabled && waterEmpty && floatCutExt;
}

// Sin lectura válida se toma como humedad baja
bool extBlockedByHum() {
  return extHumEnabled && (!lastReadOk || lastHumidity < extHumMin);
}

float humGain() {
  return humTheta[HP_ON_NOW] + humTheta[HP_ON_PREV];
}

bool humRegulating() {
  return humSmart && humModelReady;
}

const char *humModeName() {
  return !humSmart ? "\"hyst\"" : humModelReady ? "\"model\"" : "\"learning\"";
}

void resetHumModel() {
  for (int i = 0; i < HP_N; i++) {
    humTheta[i] = 0;
    for (int j = 0; j < HP_N; j++) humP[i][j] = i == j ? 100 : 0;
  }
  humModelReady = false;
  humModelWins = humOnWins = humOffWins = 0;
}

void saveHumModel() {
  prefs.putBytes("humModel", humTheta, sizeof(humTheta));
  humLastSaveAt = millis();
}

// Fracción de los próximos ms que el extractor va a estar prendido según su ciclo
float extractorOnAhead(unsigned long span) {
  if (!extEnabled || extCutByWater() || (!extractorOn && extBlockedByHum())) return 0;
  bool on = extractorOn;
  unsigned long elapsed = millis() - phaseStartedAt;
  unsigned long phase = extractorPhaseMs();
  unsigned long left = elapsed >= phase ? 0 : phase - elapsed;
  unsigned long t = 0, onMs = 0;
  while (t < span) {
    unsigned long d = min(left, span - t);
    if (on) onMs += d;
    t += d;
    on = !on;
    left = (on ? extOnSec : extOffSec) * 1000UL;
  }
  return (float)onMs / span;
}

// Mínimos cuadrados recursivos con olvido: cambio de humedad = humTheta · phi
void learnHumWindow(float dh, float u, float uPrev, float e) {
  int n = humSmartExt ? HP_N : HP_EXT;  // Sin extractor, ese parámetro queda quieto
  float phi[HP_N] = {u, uPrev, 1, e};
  float pphi[HP_N];
  float trace = 0, err = dh;
  for (int i = 0; i < n; i++) {
    pphi[i] = 0;
    for (int j = 0; j < n; j++) pphi[i] += humP[i][j] * phi[j];
    trace += humP[i][i];
    err -= humTheta[i] * phi[i];
  }
  float lam = trace < HUM_P_MAX ? HUM_FORGET : 1;
  float denom = lam;
  for (int i = 0; i < n; i++) denom += phi[i] * pphi[i];
  for (int i = 0; i < n; i++) {
    humTheta[i] += pphi[i] / denom * err;
    for (int j = 0; j < n; j++) humP[i][j] = (humP[i][j] - pphi[i] * pphi[j] / denom) / lam;
  }

  if (humModelWins < 255) humModelWins++;
  if (u >= 0.5f && humOnWins < 255) humOnWins++;
  if (u <= 0.05f && humOffWins < 255) humOffWins++;
  float gain = humGain();
  float perMin = 60000.0f / HUM_WINDOW_MS;
  // Aprendiendo: cada ventana los primeros minutos, después cada 10 diciendo qué falta
  if (!humModelReady && (humModelWins <= HUM_LEARN_MIN_WINDOWS || humModelWins % 10 == 0)) {
    const char *missing = humModelWins < HUM_LEARN_MIN_WINDOWS ? ""
                        : humOnWins < HUM_LEARN_WINDOWS ? ", falta verlo prendido"
                        : humOffWins < HUM_LEARN_WINDOWS ? ", falta verlo apagado"
                        : gain < HUM_MIN_GAIN ? ", no ve que suba" : "";
    logMsg("Hum. aprende %u/%u: prendido %.0f%%, %+.1f%%, sube %.1f pierde %.1f %%/min%s", humModelWins,
           HUM_LEARN_MIN_WINDOWS, u * 100, dh, gain * perMin, -humTheta[HP_LOSS] * perMin, missing);
  }
  if (!humModelReady && humModelWins >= HUM_LEARN_MIN_WINDOWS && humOnWins >= HUM_LEARN_WINDOWS &&
      humOffWins >= HUM_LEARN_WINDOWS && gain >= HUM_MIN_GAIN) {
    humModelReady = true;
    humSumWins = humSumPulses = 0;
    humSumPower = 0;
    saveHumModel();
    logMsg("Humedad: aprendió (sube %.2f %%/min, pierde %.2f %%/min), regula de a pulsos", gain, -humTheta[HP_LOSS]);
  } else if (humModelReady && gain < HUM_MIN_GAIN) {
    humModelReady = false;
    humModelWins = humOnWins = humOffWins = 0;
    logMsg("Humedad: lo aprendido dejó de cerrar, vuelve a aprender con mínimo y máximo");
  } else if (humModelReady && millis() - humLastSaveAt >= HUM_SAVE_INTERVAL_MS) {
    saveHumModel();
  }
}

// Con lo aprendido calcula qué parte de la próxima ventana va prendido para acercarse al objetivo
void decideHumWindow(float mean) {
  float setpoint = (humMin + humMax) / 2.0f;
  float drift = humTheta[HP_LOSS];
  if (humSmartExt) drift += humTheta[HP_EXT] * extractorOnAhead(HUM_WINDOW_MS);
  float u = ((setpoint - mean) / HUM_HORIZON - drift) / humGain();
  humPower = constrain(u, 0.0f, 1.0f) * 100;
  humWinOnTarget = humPower / 100 * HUM_WINDOW_MS;
  if (humWinOnTarget < HUM_MIN_PULSE_MS) humWinOnTarget = 0;
  else if (HUM_WINDOW_MS - humWinOnTarget < HUM_MIN_PULSE_MS) humWinOnTarget = HUM_WINDOW_MS;
}

// Regulando, cada tanto deja en el registro cómo viene en vez de cada pulso
void logHumSummary() {
  humSumWins++;
  humSumPower += humPower;
  if (humSumWins < HUM_SUMMARY_WINDOWS) return;
  float perMin = 60000.0f / HUM_WINDOW_MS;
  char ext[24] = "";
  if (humSmartExt) snprintf(ext, sizeof(ext), " ext %.1f", -humTheta[HP_EXT] * perMin);
  logMsg("Hum. regula: %.0f%% prom, %u pulsos/%u min, sube %.1f pierde %.1f%s %%/min",
         humSumPower / humSumWins, humSumPulses, humSumWins * HUM_WINDOW_MS / 60000,
         humGain() * perMin, -humTheta[HP_LOSS] * perMin, ext);
  humSumWins = humSumPulses = 0;
  humSumPower = 0;
}

// Cierra la ventana: aprende de lo que pasó y decide la siguiente
void closeHumWindow(unsigned long now) {
  if (humidifierOn) {
    humWinOnMs += now - humWinOnSince;
    humWinOnSince = now;
  }
  float u = constrain((float)humWinOnMs / (now - humWinStart), 0.0f, 1.0f);
  bool valid = humWinReads >= HUM_WINDOW_MS / SENSOR_INTERVAL_MS / 2;
  float mean = valid ? humWinSum / humWinReads : 0;
  float e = valid ? (float)humWinExtReads / humWinReads : 0;
  if (humSmart && humEnabled && valid && humPrevValid) learnHumWindow(mean - humPrevMean, u, humPrevU, e);
  humPrevValid = valid;
  humPrevMean = mean;
  humPrevU = u;
  humWinStart = now;
  humWinOnMs = 0;
  humWinSum = 0;
  humWinReads = humWinExtReads = 0;
  if (humRegulating() && valid) decideHumWindow(mean);
  else humWinOnTarget = 0;
  if (humRegulating() && humEnabled) logHumSummary();
}

void recordHumReading() {
  humWinSum += lastHumidity;
  humWinReads++;
  if (extractorOn) humWinExtReads++;
}

// Histéresis: enciende por debajo del mínimo, apaga al llegar al máximo.
// Con la humedad inteligente ya aprendida, dentro del rango prende una parte de cada ventana.
void updateHumidifier() {
  unsigned long now = millis();
  if (now - humWinStart >= HUM_WINDOW_MS) closeHumWindow(now);
  if (!humEnabled || !lastReadOk || humCutByWater()) {
    setHumidifier(false);
  } else if (lastHumidity < humMin) {
    setHumidifier(true);
  } else if (lastHumidity >= humMax) {
    setHumidifier(false);
  } else if (humRegulating()) {
    setHumidifier(now - humWinStart < humWinOnTarget);
  }
}

void setHeater(bool on) {
  if (on == heaterOn) return;
  heaterOn = on;
  if (on) heaterOnSince = millis();
  else heaterOnMs += millis() - heaterOnSince;
  setRelay(HEATER_PIN, HEATER_ACTIVE_HIGH, on);
  logMsg(on ? "Calefacción ENCENDIDA" : "Calefacción APAGADA");
}

float controlTemperature() {
  if (!tempRingCount) return lastTemperature;
  float sum = 0;
  for (size_t i = 0; i < tempRingCount; i++) sum += tempRing[i];
  return sum / tempRingCount;
}

int currentHeatLimit() {
  return lastTemperature >= tempMax ? 1 : lastTemperature < tempMin ? -1 : 0;
}

float heatSetpoint() {
  return (tempMin + tempMax) / 2;
}

// Ventana del PWM lento: más larga cuanto más lenta es la carpa, para no gastar el relé
unsigned long heatWindowMs() {
  return (unsigned long)constrain(modelDeadSec * 2, 240.0f, 600.0f) * 1000UL;
}

// Ajuste del PI por reglas SIMC, con la carpa vista como un proceso integrador con retardo:
// sube modelGain °C/min al 100 % y el sensor tarda modelDeadSec (+ media ventana) en notarlo
float heatKc() {  // % de potencia por °C de diferencia
  float deadMin = modelDeadSec / 60 + heatWindowMs() / 120000.0f;
  return 100 / (modelGain * 2 * deadMin);
}

float heatTiMin() {  // Tiempo integral en minutos
  return 8 * (modelDeadSec / 60 + heatWindowMs() / 120000.0f);
}

void startHeatPi() {
  heatMode = HEAT_PI;
  // Arranca con la potencia que compensa las pérdidas medidas, sin salto
  piIntegral = constrain(100 * modelLoss / modelGain, 0.0f, 100.0f);
  heatPower = piIntegral;
  heatLimit = currentHeatLimit();
  limitHits = 0;
  windowStart = millis() - heatWindowMs();  // Calcula la primera ventana ya
  logMsg("Calefacción: regulando a %.1f °C (Kc %.0f %%/°C, Ti %.0f min, ventana %lu s)",
         heatSetpoint(), heatKc(), heatTiMin(), heatWindowMs() / 1000);
}

void startHeatLearning() {
  heatMode = HEAT_LEARNING;
  cycPhase = CYC_IDLE;
  learnCount = 0;
  learnDeadSum = learnGainSum = learnLossSum = 0;
  logMsg("Calefacción: aprendiendo cómo responde la carpa (%u ciclos)", HEAT_LEARN_CYCLES);
}

// Cierra un ciclo prendido → apagado → prendido y guarda lo que midió
void finishLearningCycle(float t, unsigned long now) {
  cycPhase = CYC_IDLE;
  float onMin = (cycOffAt - cycLowAt) / 60000.0f;
  float rise = cycOffTemp - cycLow;
  float coolMin = (now - cycPeakAt) / 60000.0f;
  float fall = cycPeak - t;
  if (onMin < 1 || rise < 0.2f || coolMin < 3 || fall < 0.1f) {
    logMsg("Aprendizaje: ciclo descartado (subió %.1f °C en %.1f min, bajó %.1f °C en %.1f min)", rise, onMin, fall, coolMin);
    return;
  }
  float loss = fall / coolMin;
  float gain = rise / onMin + loss;
  // Retardo: lo que tarda en empezar a subir al prender y en dejar de subir al apagar
  float dead = constrain(((cycLowAt - cycOnAt) + (cycPeakAt - cycOffAt)) / 2000.0f, 20.0f, 900.0f);
  learnDeadSum += dead;
  learnGainSum += gain;
  learnLossSum += loss;
  learnCount++;
  logMsg("Aprendizaje %u/%u: retardo %.0f s, sube %.2f °C/min, baja %.2f °C/min, se pasó %.1f °C",
         learnCount, HEAT_LEARN_CYCLES, dead, gain - loss, loss, cycPeak - cycOffTemp);
  if (learnCount < HEAT_LEARN_CYCLES) return;

  modelDeadSec = learnDeadSum / learnCount;
  modelGain = learnGainSum / learnCount;
  modelLoss = learnLossSum / learnCount;
  modelValid = true;
  prefs.putFloat("hDead", modelDeadSec);
  prefs.putFloat("hGain", modelGain);
  prefs.putFloat("hLoss", modelLoss);
  startHeatPi();
}

// Mide los ciclos de la histéresis: mínimo después de prender, pico después de apagar
void trackLearningCycle(float t) {
  unsigned long now = millis();
  if (heaterOn) {
    if (cycPhase == CYC_OFF) finishLearningCycle(t, now);
    if (heatMode != HEAT_LEARNING) return;
    if (cycPhase != CYC_ON) {
      cycPhase = CYC_ON;
      cycOnAt = now;
      cycLow = t;
      cycLowAt = now;
    } else if (t <= cycLow) {  // Último momento en el mínimo = cuando empieza a subir
      cycLow = t;
      cycLowAt = now;
    }
  } else if (cycPhase == CYC_ON) {
    cycPhase = CYC_OFF;
    cycOffAt = now;
    cycOffTemp = t;
    cycPeak = t;
    cycPeakAt = now;
  } else if (cycPhase == CYC_OFF && t > cycPeak) {  // Primer momento en el pico = cuando deja de subir
    cycPeak = t;
    cycPeakAt = now;
  }
}

// Si se sale seguido del rango, lo aprendido ya no sirve (cambió la carpa o el calefactor)
void countLimitHit() {
  unsigned long now = millis();
  if (!limitHits || now - firstLimitHitAt > HEAT_LIMIT_HITS_WINDOW_MS) {
    limitHits = 0;
    firstLimitHitAt = now;
  }
  if (++limitHits >= HEAT_LIMIT_HITS_RELEARN) {
    logMsg("Calefacción: se salió del rango %u veces en %lu h, vuelve a aprender", limitHits, HEAT_LIMIT_HITS_WINDOW_MS / 3600000);
    startHeatLearning();
  }
}

void updateHeatPi(float t) {
  unsigned long now = millis();
  unsigned long window = heatWindowMs();

  // La mínima y la máxima siguen siendo límites: fuera del rango manda la histéresis
  int limit = currentHeatLimit();
  if (limit != heatLimit) {
    heatLimit = limit;
    if (limit) {
      logMsg("Calefacción: %s, %s", limit > 0 ? "llegó a la máxima" : "bajó de la mínima", limit > 0 ? "se apaga" : "se prende");
      countLimitHit();
      if (heatMode != HEAT_PI) {
        setHeater(limit < 0);
        return;
      }
    } else {
      windowStart = now - window;  // Al volver al rango recalcula ya
    }
  }
  if (limit) {
    heatPower = limit < 0 ? 100 : 0;
    setHeater(limit < 0);
    return;
  }

  if (now - windowStart >= window) {
    windowStart = now;
    float error = heatSetpoint() - t;
    float kc = heatKc();
    float integral = constrain(piIntegral + kc * error * (window / 60000.0f) / heatTiMin(), 0.0f, 100.0f);
    float out = kc * error + integral;
    // Anti-windup: el integral no sigue creciendo si la salida ya está saturada para ese lado
    if (!((out > 100 && error > 0) || (out < 0 && error < 0))) piIntegral = integral;
    heatPower = constrain(kc * error + piIntegral, 0.0f, 100.0f);
    windowOnMs = heatPower / 100 * window;
    if (windowOnMs < HEAT_MIN_PULSE_MS) windowOnMs = 0;
    else if (window - windowOnMs < HEAT_MIN_PULSE_MS) windowOnMs = window;
  }
  setHeater(now - windowStart < windowOnMs);
}

void updateHeater() {
  if (!heatEnabled || !lastReadOk) {
    setHeater(false);
    cycPhase = CYC_IDLE;
    return;
  }
  float t = controlTemperature();
  if (heatMode == HEAT_PI) {
    updateHeatPi(t);
    return;
  }
  // Aprendiendo: histéresis, enciende por debajo de la mínima y apaga al llegar a la máxima
  if (lastTemperature < tempMin) {
    setHeater(true);
  } else if (lastTemperature >= tempMax) {
    setHeater(false);
  }
  trackLearningCycle(t);
}

// Después de cambiar la configuración se decide desde cero
void restartHeater() {
  if (heatMode == HEAT_PI) {
    heatLimit = currentHeatLimit();
    windowStart = millis() - heatWindowMs();
    updateHeater();
  } else {
    cycPhase = CYC_IDLE;
    setHeater(heatEnabled && lastReadOk && lastTemperature < tempMin);
  }
}

const char *sensorName() {
  return sensorType == SENSOR_SHT30 ? "SHT30" : "DHT22";
}

const char *sensorKey() {
  return sensorType == SENSOR_SHT30 ? "sht30" : "dht22";
}

// El SHT30 viene en 0x44 (ADDR libre o a GND) o en 0x45 (ADDR a VCC)
void shtBegin() {
  // Antes de arrancar el I2C: con pull-down interno, una línea que igual lee alta tiene pull-up externo
  pinMode(SHT_SDA_PIN, INPUT_PULLDOWN);
  pinMode(SHT_SCL_PIN, INPUT_PULLDOWN);
  delayMicroseconds(200);
  bool sdaPulled = digitalRead(SHT_SDA_PIN) == HIGH;
  bool sclPulled = digitalRead(SHT_SCL_PIN) == HIGH;

  Wire.begin(SHT_SDA_PIN, SHT_SCL_PIN, SHT_I2C_HZ);  // Lento desde la detección, no solo para las lecturas
  shtFound = sht.begin(0x44) || sht.begin(0x45);
  Wire.setClock(SHT_I2C_HZ);  // Después de begin(), que puede volver a configurar el bus
  if (shtFound) return;

  logMsg("SHT30: no responde en el I2C (revisar SDA en GPIO%d y SCL en GPIO%d)", SHT_SDA_PIN, SHT_SCL_PIN);
  if (!sdaPulled || !sclPulled)
    logMsg("SHT30: sin pull-up en%s%s (falta la resistencia de 4,7k a VIN, o el sensor no tiene alimentación en GPIO%d)",
           sdaPulled ? "" : " SDA", sclPulled ? "" : " SCL", SENSOR_POWER_PIN);
  // Si contesta otra dirección, el cableado anda y el problema es el chip o la dirección
  char found[64] = "";
  for (uint8_t addr = 1; addr < 127; addr++) {
    Wire.beginTransmission(addr);
    if (Wire.endTransmission() == 0 && strlen(found) < sizeof(found) - 6)
      snprintf(found + strlen(found), sizeof(found) - strlen(found), " 0x%02X", addr);
  }
  logMsg("SHT30: dispositivos en el I2C:%s", found[0] ? found : " ninguno");
}

// Se cortan también las líneas de datos: si no, el sensor sigue alimentado a medias por el pull-up
void sensorPowerOff() {
  digitalWrite(SENSOR_POWER_PIN, LOW);
  if (sensorType == SENSOR_SHT30) {
    Wire.end();
    shtFound = false;
    for (int pin : {SHT_SDA_PIN, SHT_SCL_PIN}) {
      pinMode(pin, OUTPUT);
      digitalWrite(pin, LOW);
    }
  } else {
    pinMode(DHT_PIN, OUTPUT);
    digitalWrite(DHT_PIN, LOW);
  }
  sensorPower = SENSOR_PWR_OFF;
  sensorPowerChangedAt = millis();
}

void sensorPowerOn() {
  digitalWrite(SENSOR_POWER_PIN, HIGH);
  if (sensorType == SENSOR_SHT30) {
    // Se sueltan SDA y SCL (los levantan los pull-up del módulo); el I2C arranca al terminar el calentamiento
    pinMode(SHT_SDA_PIN, INPUT);
    pinMode(SHT_SCL_PIN, INPUT);
  } else {
    dht.begin();  // Vuelve a configurar el pin de datos
  }
  sensorPower = SENSOR_PWR_WARMUP;
  sensorPowerChangedAt = millis();
}

// Avanza el reinicio sin bloquear el loop (el panel, OTA y los relés siguen andando)
void updateSensorPower() {
  if (sensorPower == SENSOR_PWR_OFF && millis() - sensorPowerChangedAt >= SENSOR_POWER_OFF_MS) {
    sensorPowerOn();
  } else if (sensorPower == SENSOR_PWR_WARMUP && millis() - sensorPowerChangedAt >= SENSOR_WARMUP_MS) {
    sensorPower = SENSOR_PWR_READY;
    if (sensorType == SENSOR_SHT30) shtBegin();
    lastReadAt = millis() - SENSOR_INTERVAL_MS;  // Leer enseguida
  }
}

void readSensor() {
  float t = NAN, h = NAN;
  if (sensorType == SENSOR_SHT30) {
    // Si falla (CRC o sin respuesta) deja NaN; un segundo intento salva los errores sueltos del bus
    if (shtFound && !sht.readBoth(&t, &h)) sht.readBoth(&t, &h);
  } else {
    t = dht.readTemperature();
    h = dht.readHumidity();
  }
  // Además de NaN, se descartan valores imposibles: con el cableado mal (ej. sin pull-up)
  // el DHT22 puede devolver todo en cero y pasar el checksum
  bool valid = !isnan(t) && !isnan(h) && !(t == 0 && h == 0) &&
               h >= 0 && h <= 100 && t >= -40 && t <= 80;
  if (valid) {
    lastTemperature = t;
    lastHumidity = h;
    recordHumReading();
    tempRing[tempRingPos] = t;
    tempRingPos = (tempRingPos + 1) % TEMP_SMOOTH_N;
    if (tempRingCount < TEMP_SMOOTH_N) tempRingCount++;
    hasValidRead = true;
    lastValidAt = millis();
    if (sensorFailingSince) {
      logMsg("%s: volvió a leer después de %lu s sin lecturas", sensorName(), (millis() - sensorFailingSince) / 1000);
      sensorFailingSince = 0;
    }
    sensorGraceExpired = false;
    sensorFailsInRow = 0;
  } else {
    if (!sensorFailingSince) sensorFailingSince = millis();
    logMsg("Error leyendo el %s (t=%.1f h=%.1f)", sensorName(), t, h);
    if (sensorFailsInRow < 255) sensorFailsInRow++;
    if (sensorFailsInRow >= SENSOR_FAILS_BEFORE_RESET &&
        (!sensorWasReset || millis() - sensorLastResetAt >= SENSOR_RESET_MIN_INTERVAL_MS)) {
      logMsg("%s: %u lecturas fallidas seguidas, se reinicia el sensor", sensorName(), sensorFailsInRow);
      sensorFailsInRow = 0;
      statsSensorReset();
      sensorWasReset = true;
      sensorLastResetAt = millis();
      sensorPowerOff();
    }
  }

  // Una falla suelta no apaga nada: los controles siguen con la última lectura válida hasta 2 min
  lastReadOk = hasValidRead && millis() - lastValidAt < SENSOR_GRACE_MS;
  // Sin ninguna lectura desde el arranque lastReadOk ya es false: se avisa recién a los 2 min de fallas
  if (!lastReadOk && sensorFailingSince && !sensorGraceExpired &&
      (hasValidRead || millis() - sensorFailingSince >= SENSOR_GRACE_MS)) {
    sensorGraceExpired = true;
    logMsg("%s sin lecturas por %lu min: se apagan humidificador y calefacción", sensorName(), SENSOR_GRACE_MS / 60000);
  }
  updateHumidifier();
  updateHeater();
}

bool isValidName(const String &name) {
  if (name.length() < 1 || name.length() > 32) return false;
  if (name[0] == '-' || name[name.length() - 1] == '-') return false;
  for (size_t i = 0; i < name.length(); i++) {
    char c = name[i];
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) return false;
  }
  return true;
}

void startMdns() {
  if (!MDNS.begin(deviceName.c_str())) {
    logMsg("Error iniciando mDNS");
    return;
  }
  MDNS.addService("http", "tcp", 80);
  MDNS.addService("kallampa", "tcp", 80);
  MDNS.addServiceTxt("kallampa", "tcp", "name", deviceName);
  MDNS.enableArduino(3232, false);  // Destino para actualizar por WiFi (OTA)
  logMsg("Panel: http://%s.local", deviceName.c_str());
}

// Espera a que termine la búsqueda en curso (si la hay) y la libera
void cancelDiscovery() {
  if (!discovery) return;
  mdns_result_t *results = nullptr;
  mdns_query_async_get_results(discovery, DISCOVERY_TIMEOUT_MS, &results);
  if (results) mdns_query_results_free(results);
  mdns_query_async_delete(discovery);
  discovery = nullptr;
}

void mergeDiscoveryResults(mdns_result_t *results) {
  for (Peer &p : peers) p.missed++;

  for (mdns_result_t *r = results; r; r = r->next) {
    IPAddress ip;
    for (mdns_ip_addr_t *a = r->addr; a; a = a->next) {
      if (a->addr.type == ESP_IPADDR_TYPE_V4) {
        ip = IPAddress(a->addr.u_addr.ip4.addr);
        break;
      }
    }
    if (ip == IPAddress() || ip == WiFi.localIP()) continue;

    String name = r->hostname ? String(r->hostname) : ip.toString();
    for (size_t i = 0; i < r->txt_count; i++) {
      if (strcmp(r->txt[i].key, "name") == 0 && r->txt[i].value) name = r->txt[i].value;
    }

    bool found = false;
    for (Peer &p : peers) {
      if (p.ip == ip) {
        p.name = name;
        p.missed = 0;
        found = true;
        break;
      }
    }
    if (!found && peers.size() < MAX_PEERS) peers.push_back({name, ip, 0});
  }

  for (size_t i = peers.size(); i-- > 0;) {
    if (peers[i].missed >= PEER_MAX_MISSED) peers.erase(peers.begin() + i);
  }
}

// Busca otros controladores (_kallampa._tcp) en segundo plano, sin bloquear el loop
void updateDiscovery() {
  if (discovery) {
    mdns_result_t *results = nullptr;
    if (!mdns_query_async_get_results(discovery, 0, &results)) return;
    mergeDiscoveryResults(results);
    if (results) mdns_query_results_free(results);
    mdns_query_async_delete(discovery);
    discovery = nullptr;
    return;
  }
  if (lastDiscoveryAt != 0 && millis() - lastDiscoveryAt < DISCOVERY_INTERVAL_MS) return;
  lastDiscoveryAt = millis();
  discovery = mdns_query_async_new(NULL, "_kallampa", "_tcp", MDNS_TYPE_PTR, DISCOVERY_TIMEOUT_MS, MAX_PEERS, NULL);
}

String jsonString(const String &value) {
  String out = "\"";
  for (size_t i = 0; i < value.length(); i++) {
    char c = value[i];
    if (c == '"' || c == '\\') {
      out += '\\';
      out += c;
    } else if (c == '\n') {
      out += "\\n";
    } else if ((uint8_t)c < 0x20) {
      out += ' ';
    } else {
      out += c;
    }
  }
  return out + "\"";
}

String deviceJson() {
  return "{\"id\":" + jsonString(deviceId) +
         ",\"name\":" + jsonString(deviceName) +
         ",\"version\":" + jsonString(FW_VERSION) +
         ",\"sensor\":" + jsonString(sensorKey()) +
         ",\"ip\":" + jsonString(WiFi.localIP().toString()) + "}";
}

void handleLogs() {
  uint32_t since = server.hasArg("since") ? strtoul(server.arg("since").c_str(), nullptr, 10) : 0;
  uint32_t oldest = logSeq > LOG_SIZE ? logSeq - LOG_SIZE + 1 : 1;
  uint32_t from = max(since + 1, oldest);

  String json = "{\"now\":" + String(millis()) + ",\"last\":" + String(logSeq) + ",\"entries\":[";
  for (uint32_t seq = from; seq <= logSeq; seq++) {
    const LogEntry &e = logBuffer[(seq - 1) % LOG_SIZE];
    if (seq != from) json += ",";
    json += "{\"seq\":" + String(e.seq) + ",\"ms\":" + String(e.ms) +
            ",\"repeat\":" + String(e.repeat) + ",\"text\":" + jsonString(e.text) + "}";
  }
  json += "]}";
  server.send(200, "application/json", json);
}

void handleGetDevice() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.send(200, "application/json", deviceJson());
}

// Cambia de sensor sin reiniciar: lo apaga con los pines del anterior y lo prende con los del nuevo.
// Mientras tanto los controles siguen con la última lectura (la misma gracia que en un reinicio del sensor).
void setSensorType(SensorType type) {
  if (type == sensorType) return;
  sensorPowerOff();
  sensorType = type;
  prefs.putUChar("sensor", sensorType);
  sensorFailsInRow = 0;
  sensorWasReset = false;
  tempRingCount = 0;  // No mezclar lecturas de los dos sensores en el promedio
  tempRingPos = 0;
  logMsg("Sensor: %s", sensorName());
}

void handlePostDevice() {
  SensorType newSensor = sensorType;
  if (server.hasArg("sensor")) {
    String sensor = server.arg("sensor");
    if (sensor == "dht22") newSensor = SENSOR_DHT22;
    else if (sensor == "sht30") newSensor = SENSOR_SHT30;
    else {
      server.send(400, "application/json", "{\"error\":\"El sensor tiene que ser dht22 o sht30\"}");
      return;
    }
  }
  String name = server.hasArg("name") ? server.arg("name") : deviceName;
  name.trim();
  if (!isValidName(name)) {
    server.send(400, "application/json", "{\"error\":\"El nombre solo puede tener letras minúsculas, números y guiones (1 a 32, sin guion al principio ni al final)\"}");
    return;
  }
  setSensorType(newSensor);
  if (name != deviceName) {
    deviceName = name;
    prefs.putString("name", deviceName);
    logMsg("Nuevo nombre: %s", deviceName.c_str());
    cancelDiscovery();
    MDNS.end();
    startMdns();
    WiFi.setHostname(deviceName.c_str());
  }
  server.send(200, "application/json", deviceJson());
}

void handleGetDevices() {
  String json = "[{\"name\":" + jsonString(deviceName) +
                ",\"ip\":" + jsonString(WiFi.localIP().toString()) + ",\"self\":true}";
  for (const Peer &p : peers) {
    json += ",{\"name\":" + jsonString(p.name) +
            ",\"ip\":" + jsonString(p.ip.toString()) + ",\"self\":false}";
  }
  json += "]";
  server.send(200, "application/json", json);
}

void handleSensors() {
  String json = "{\"temperature\":";
  json += isnan(lastTemperature) ? "null" : String(lastTemperature, 1);
  json += ",\"humidity\":";
  json += isnan(lastHumidity) ? "null" : String(lastHumidity, 1);
  json += ",\"ok\":";
  json += lastReadOk ? "true" : "false";
  json += ",\"retrying\":";  // Falló la última lectura pero todavía se usa la anterior
  json += (lastReadOk && sensorFailingSince) ? "true" : "false";
  json += ",\"humidifier\":";
  json += humidifierOn ? "true" : "false";
  json += ",\"humMode\":";
  json += humModeName();
  json += ",\"humPower\":";  // % de cada ventana que va prendido (null si no está regulando)
  json += humEnabled && lastReadOk && humRegulating() ? String(humPower, 0) : "null";
  json += ",\"humLearnWindows\":";
  json += String(humModelWins);
  json += ",\"heater\":";
  json += heaterOn ? "true" : "false";
  json += ",\"heatMode\":";
  json += heatMode == HEAT_PI ? "\"pi\"" : "\"learning\"";
  json += ",\"heatPower\":";  // % de potencia del PI (null si no está regulando)
  json += heatEnabled && lastReadOk && heatMode == HEAT_PI ? String(heatPower, 0) : "null";
  json += ",\"heatLearnCycle\":";
  json += String(learnCount);
  json += ",\"extractor\":";
  json += extractorOn ? "true" : "false";
  json += ",\"extractorPaused\":";  // Pausado por falta de agua
  json += extEnabled && extCutByWater() ? "true" : "false";
  json += ",\"extractorWaitingHum\":";  // Esperando que suba la humedad para prender
  json += extEnabled && !extCutByWater() && extWaitingHum ? "true" : "false";
  json += ",\"water\":";
  json += !floatEnabled ? "null" : waterEmpty ? "\"empty\"" : "\"ok\"";
  if (extEnabled && !extCutByWater() && !extWaitingHum) {
    unsigned long elapsed = millis() - phaseStartedAt;
    unsigned long phase = extractorPhaseMs();
    unsigned long left = elapsed >= phase ? 0 : phase - elapsed;
    json += ",\"extractorRemaining\":" + String((left + 999) / 1000);
    json += ",\"extractorRemainingMs\":" + String(left);  // Para que el panel cambie justo con el relé
  } else {
    json += ",\"extractorRemaining\":null,\"extractorRemainingMs\":null";
  }
  json += "}";
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.send(200, "application/json", json);
}

String configJson() {
  float perMin = 60000.0f / HUM_WINDOW_MS;
  String json = "{\"enabled\":" + String(humEnabled ? "true" : "false") +
                ",\"humMin\":" + String(humMin) +
                ",\"humMax\":" + String(humMax) +
                ",\"smart\":" + String(humSmart ? "true" : "false") +
                ",\"smartExt\":" + String(humSmartExt ? "true" : "false") +
                ",\"mode\":" + humModeName() +
                ",\"learnWindows\":" + String(humModelWins) +
                ",\"learnMinWindows\":" + String(HUM_LEARN_MIN_WINDOWS) +
                ",\"windowSec\":" + String(HUM_WINDOW_MS / 1000) +
                ",\"model\":";
  if (humModelReady) {
    float gain = humGain();
    json += "{\"riseRate\":" + String(gain * perMin, 2) +
            ",\"lossRate\":" + String(-humTheta[HP_LOSS] * perMin, 2) +
            ",\"extRate\":" + (humSmartExt ? String(-humTheta[HP_EXT] * perMin, 2) : String("null")) +
            ",\"basePower\":" + String(constrain(-humTheta[HP_LOSS] / gain, 0.0f, 1.0f) * 100, 0) + "}";
  } else {
    json += "null";
  }
  return json + "}";
}

void handleGetConfig() {
  server.send(200, "application/json", configJson());
}

void handlePostConfig() {
  if (!server.hasArg("humMin") || !server.hasArg("humMax")) {
    server.send(400, "application/json", "{\"error\":\"Faltan humMin y humMax\"}");
    return;
  }
  int newMin = server.arg("humMin").toInt();
  int newMax = server.arg("humMax").toInt();
  if (newMin < 0 || newMax > 100 || newMin >= newMax) {
    server.send(400, "application/json", "{\"error\":\"El mínimo debe ser menor que el máximo (0 a 100)\"}");
    return;
  }
  if (server.hasArg("enabled")) {
    humEnabled = server.arg("enabled") == "1";
    prefs.putBool("humEn", humEnabled);
  }
  if (server.hasArg("smart")) {
    bool smart = server.arg("smart") == "1";
    if (smart != humSmart) humPrevValid = false;  // La ventana en curso no sirve para aprender
    if (smart && !humSmart) {
      logMsg(humModelReady ? "Humedad inteligente: usa lo aprendido y sigue ajustando"
                           : "Humedad inteligente: empieza a aprender (mín/máx mientras tanto)");
    }
    humSmart = smart;
    prefs.putBool("humSmart", humSmart);
  }
  if (server.hasArg("smartExt")) {
    humSmartExt = server.arg("smartExt") == "1";
    prefs.putBool("humSmartExt", humSmartExt);
  }
  humMin = newMin;
  humMax = newMax;
  prefs.putInt("humMin", humMin);
  prefs.putInt("humMax", humMax);
  logMsg("Humedad: activo=%d humMin=%d humMax=%d inteligente=%d extractor=%d",
         humEnabled, humMin, humMax, humSmart, humSmartExt);
  if (humRegulating()) {
    updateHumidifier();  // El objetivo nuevo se aplica en la próxima ventana
  } else {
    // Con la config nueva se decide desde cero: solo queda encendido si está por debajo del mínimo
    setHumidifier(humEnabled && lastReadOk && !humCutByWater() && lastHumidity < humMin);
  }
  server.send(200, "application/json", configJson());
}

// Olvida lo aprendido de la humedad y vuelve a medir
void handleHumLearn() {
  resetHumModel();
  prefs.remove("humModel");
  logMsg("Humedad: vuelve a aprender desde cero");
  updateHumidifier();
  server.send(200, "application/json", configJson());
}

String heaterJson() {
  String json = "{\"enabled\":" + String(heatEnabled ? "true" : "false") +
                ",\"tempMin\":" + String(tempMin, 1) +
                ",\"tempMax\":" + String(tempMax, 1) +
                ",\"watts\":" + String(heaterWatts) +
                ",\"mode\":" + String(heatMode == HEAT_PI ? "\"pi\"" : "\"learning\"") +
                ",\"learnCycle\":" + String(learnCount) +
                ",\"learnCycles\":" + String(HEAT_LEARN_CYCLES) +
                ",\"setpoint\":" + String(heatSetpoint(), 2) +
                ",\"model\":";
  if (modelValid) {
    json += "{\"deadSec\":" + String(modelDeadSec, 0) +
            ",\"riseRate\":" + String(modelGain - modelLoss, 3) +
            ",\"lossRate\":" + String(modelLoss, 3) +
            ",\"windowSec\":" + String(heatWindowMs() / 1000) +
            ",\"kc\":" + String(heatKc(), 1) +
            ",\"tiMin\":" + String(heatTiMin(), 1) + "}";
  } else {
    json += "null";
  }
  return json + "}";
}

void handleGetHeater() {
  server.send(200, "application/json", heaterJson());
}

void handlePostHeater() {
  if (!server.hasArg("enabled") || !server.hasArg("tempMin") || !server.hasArg("tempMax")) {
    server.send(400, "application/json", "{\"error\":\"Faltan enabled, tempMin y tempMax\"}");
    return;
  }
  float newMin = server.arg("tempMin").toFloat();
  float newMax = server.arg("tempMax").toFloat();
  if (newMin < 0 || newMax > 50 || newMin >= newMax) {
    server.send(400, "application/json", "{\"error\":\"La mínima debe ser menor que la máxima (0 a 50 °C)\"}");
    return;
  }
  long newWatts = server.hasArg("watts") ? server.arg("watts").toInt() : heaterWatts;
  if (newWatts < 1 || newWatts > 5000) {
    server.send(400, "application/json", "{\"error\":\"La potencia del calefactor tiene que ser de 1 a 5000 W\"}");
    return;
  }
  heatEnabled = server.arg("enabled") == "1";
  tempMin = newMin;
  tempMax = newMax;
  heaterWatts = newWatts;
  prefs.putUShort("heatW", heaterWatts);
  prefs.putBool("heatEn", heatEnabled);
  prefs.putFloat("tempMin", tempMin);
  prefs.putFloat("tempMax", tempMax);
  logMsg("Calefacción: activo=%d tempMin=%.1f tempMax=%.1f", heatEnabled, tempMin, tempMax);
  restartHeater();
  server.send(200, "application/json", heaterJson());
}

// Olvida lo aprendido de la carpa y vuelve a medir
void handleHeaterLearn() {
  startHeatLearning();
  restartHeater();
  server.send(200, "application/json", heaterJson());
}

void setExtractor(bool on) {
  if (on != extractorOn) {
    if (on) extractorOnSince = millis();
    else extractorOnMs += millis() - extractorOnSince;
  }
  extractorOn = on;
  extWaitingHum = false;
  phaseStartedAt = millis();
  setRelay(EXTRACTOR_PIN, EXTRACTOR_ACTIVE_HIGH, on);
  logMsg(on ? "Extractor ENCENDIDO" : "Extractor APAGADO");
}

// El ciclo arranca siempre con la fase encendida (salvo que esté en pausa por falta de agua).
// Con humedad baja arranca apagado pero con la fase vencida: prende apenas suba.
void restartExtractorCycle() {
  bool blocked = extEnabled && !extCutByWater() && extBlockedByHum();
  setExtractor(extEnabled && !extCutByWater() && !blocked);
  if (blocked) phaseStartedAt = millis() - extOffSec * 1000UL;
}

unsigned long extractorPhaseMs() {
  return (extractorOn ? extOnSec : extOffSec) * 1000UL;
}

void updateExtractor() {
  if (!extEnabled || extCutByWater()) return;
  if (millis() - phaseStartedAt < extractorPhaseMs()) return;
  // Si está prendido termina su fase; lo que no hace es volver a prender con humedad baja
  if (!extractorOn && extBlockedByHum()) {
    if (!extWaitingHum) {
      extWaitingHum = true;
      logMsg("Extractor en espera: humedad debajo de %d %%", extHumMin);
    }
    return;
  }
  setExtractor(!extractorOn);
}

String extractorJson() {
  return "{\"enabled\":" + String(extEnabled ? "true" : "false") +
         ",\"offSec\":" + String(extOffSec) +
         ",\"onSec\":" + String(extOnSec) +
         ",\"humEnabled\":" + String(extHumEnabled ? "true" : "false") +
         ",\"humMin\":" + String(extHumMin) + "}";
}

void handleGetExtractor() {
  server.send(200, "application/json", extractorJson());
}

void handlePostExtractor() {
  if (!server.hasArg("enabled") || !server.hasArg("offSec") || !server.hasArg("onSec")) {
    server.send(400, "application/json", "{\"error\":\"Faltan enabled, offSec y onSec\"}");
    return;
  }
  long newOff = server.arg("offSec").toInt();
  long newOn = server.arg("onSec").toInt();
  if (newOff < 1 || newOn < 1 || newOff > (long)EXTRACTOR_MAX_SEC || newOn > (long)EXTRACTOR_MAX_SEC) {
    server.send(400, "application/json", "{\"error\":\"Los tiempos deben estar entre 1 segundo y 24 horas\"}");
    return;
  }
  int newHumMin = server.hasArg("humMin") ? server.arg("humMin").toInt() : extHumMin;
  if (newHumMin < 0 || newHumMin > 100) {
    server.send(400, "application/json", "{\"error\":\"La humedad mínima debe estar entre 0 y 100\"}");
    return;
  }
  if (server.hasArg("humEnabled")) {
    extHumEnabled = server.arg("humEnabled") == "1";
    prefs.putBool("extHumEn", extHumEnabled);
  }
  extHumMin = newHumMin;
  prefs.putInt("extHumMin", extHumMin);
  extEnabled = server.arg("enabled") == "1";
  extOffSec = newOff;
  extOnSec = newOn;
  prefs.putBool("extEn", extEnabled);
  prefs.putULong("extOff", extOffSec);
  prefs.putULong("extOn", extOnSec);
  logMsg("Extractor: activo=%d apagado=%lus encendido=%lus humedad baja=%d (mín %d %%)",
         extEnabled, extOffSec, extOnSec, extHumEnabled, extHumMin);
  restartExtractorCycle();
  server.send(200, "application/json", extractorJson());
}

// ---- Flotante del tanque de agua ----

void saveStats();

// El nivel cambió (o se activó/desactivó el flotante): prepara el aviso que corresponde.
// countEvent = false al arrancar, para que un reinicio con el nivel bajo no cuente como otra bajada.
void waterLevelChanged(bool countEvent = true) {
  bool low = floatEnabled && waterEmpty;
  if (low) {
    waterLowSince = millis();
    lowNoticeSent = false;
    notifyPending = notifyWater ? NOTIFY_LOW : NOTIFY_NONE;
    if (countEvent) {
      weekStats.lowEvents++;
      dayStats.lowEvents++;
      saveStats();
    }
  } else if (notifyPending == NOTIFY_LOW) {
    notifyPending = NOTIFY_NONE;  // Nunca se llegó a avisar que bajó: no hay nada que contar
  } else if (lowNoticeSent) {
    waterLowLastMs = millis() - waterLowSince;
    notifyPending = floatEnabled ? NOTIFY_RESTORED : NOTIFY_NONE;
    lowNoticeSent = false;
  } else {
    notifyPending = NOTIFY_NONE;
  }
  notifyRetrying = false;
}

// Vuelve a decidir humidificador y extractor según el agua
void applyWaterCuts(bool extWasCut) {
  updateHumidifier();
  bool extCut = extCutByWater();
  if (extCut && !extWasCut && extractorOn) setExtractor(false);
  else if (!extCut && extWasCut && extEnabled) restartExtractorCycle();
}

void updateFloat() {
  bool raw = digitalRead(FLOAT_PIN) == FLOAT_EMPTY_LEVEL;
  if (raw != floatRaw) {
    floatRaw = raw;
    floatChangedAt = millis();
  }
  if (raw == waterEmpty || millis() - floatChangedAt < FLOAT_DEBOUNCE_MS) return;
  bool extWasCut = extCutByWater();
  waterEmpty = raw;
  if (floatEnabled) {
    logMsg(waterEmpty ? "Nivel de agua por debajo del recomendado" : "Nivel de agua restablecido");
    applyWaterCuts(extWasCut);
    waterLevelChanged();
  }
}

String floatJson() {
  return "{\"enabled\":" + String(floatEnabled ? "true" : "false") +
         ",\"cutHum\":" + String(floatCutHum ? "true" : "false") +
         ",\"cutExt\":" + String(floatCutExt ? "true" : "false") +
         ",\"water\":" + String(!floatEnabled ? "null" : waterEmpty ? "\"empty\"" : "\"ok\"") + "}";
}

void handleGetFloat() {
  server.send(200, "application/json", floatJson());
}

void handlePostFloat() {
  if (!server.hasArg("enabled") || !server.hasArg("cutHum") || !server.hasArg("cutExt")) {
    server.send(400, "application/json", "{\"error\":\"Faltan enabled, cutHum y cutExt\"}");
    return;
  }
  bool extWasCut = extCutByWater();
  bool wasEnabled = floatEnabled;
  floatEnabled = server.arg("enabled") == "1";
  floatCutHum = server.arg("cutHum") == "1";
  floatCutExt = server.arg("cutExt") == "1";
  prefs.putBool("floatEn", floatEnabled);
  prefs.putBool("floatHum", floatCutHum);
  prefs.putBool("floatExt", floatCutExt);
  logMsg("Flotante: activo=%d apaga humidificador=%d apaga extractor=%d (nivel %s)",
         floatEnabled, floatCutHum, floatCutExt, waterEmpty ? "bajo" : "ok");
  applyWaterCuts(extWasCut);
  if (wasEnabled != floatEnabled) waterLevelChanged();
  server.send(200, "application/json", floatJson());
}

// ---- Avisos por Discord ----

bool historyConfigured();
bool beginInflux(HTTPClient &http, WiFiClient &plain, WiFiClientSecure &secure, const String &path);
String influxError(HTTPClient &http, int code);
String fluxString(const String &value);
String urlEncode(const String &value);

bool isDiscordWebhook(const String &url) {
  return url.startsWith("https://discord.com/api/webhooks/") ||
         url.startsWith("https://discordapp.com/api/webhooks/") ||
         url.startsWith("https://ptb.discord.com/api/webhooks/") ||
         url.startsWith("https://canary.discord.com/api/webhooks/");
}

// Manda un mensaje al canal (payload JSON de webhook). Devuelve true si Discord lo aceptó;
// si no, deja el motivo en notifyLastError.
bool sendDiscord(const String &url, const String &payload) {
  if (WiFi.status() != WL_CONNECTED) {
    notifyLastError = "sin WiFi";
    return false;
  }
  WiFiClientSecure secure;
  HTTPClient http;
  secure.setInsecure();
  secure.setHandshakeTimeout(HISTORY_TLS_TIMEOUT_SEC);
  http.setConnectTimeout(HISTORY_HTTP_TIMEOUT_MS);
  http.setTimeout(HISTORY_HTTP_TIMEOUT_MS);
  if (!http.begin(secure, url)) {
    notifyLastError = "URL inválida";
    return false;
  }
  http.addHeader("Content-Type", "application/json");
  int code = http.POST(payload);
  if (code == 200 || code == 204) {
    http.end();
    notifyLastError = "";
    logMsg("Discord: mensaje enviado");
    return true;
  }
  notifyLastError = code > 0 ? "Discord respondió " + String(code) : HTTPClient::errorToString(code);
  if (code == 401 || code == 404) notifyLastError += " (¿webhook borrado o mal copiado?)";
  http.end();
  logMsg("Discord: %s", notifyLastError.c_str());
  return false;
}

String hoursText(unsigned long ms) {
  unsigned long h = ms / 3600000UL;
  if (h == 0) return "menos de 1 h";
  return String(h) + " h";
}

// ---- Mensajes con formato (embeds de Discord) ----
static const uint32_t COLOR_ALERT = 0xE67E22;    // Naranja: nivel bajo
static const uint32_t COLOR_REMIND = 0xF1C40F;   // Amarillo: recordatorio
static const uint32_t COLOR_OK = 0x2ECC71;       // Verde: todo bien / restablecido
static const uint32_t COLOR_INFO = 0x5B8DEF;     // Azul: prueba / resumen

String embedField(const String &name, const String &value, bool inlineField) {
  return "{\"name\":" + jsonString(name) + ",\"value\":" + jsonString(value) +
         ",\"inline\":" + (inlineField ? "true" : "false") + "}";
}

// Fecha y hora UTC en ISO 8601 para el pie del mensaje (Discord la muestra en la hora de cada uno)
String isoNow() {
  time_t now = time(nullptr);
  if (now < TIME_VALID_AFTER) return "";
  struct tm t;
  gmtime_r(&now, &t);
  char buf[24];
  strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &t);
  return buf;
}

// fields: lista ya armada con embedField() separados por coma (puede ir vacía)
String embedPayload(const String &title, const String &description, uint32_t color, const String &fields) {
  String ts = isoNow();
  String embed = "{\"title\":" + jsonString(title) +
                 ",\"description\":" + jsonString(description) +
                 ",\"color\":" + String(color);
  if (fields.length()) embed += ",\"fields\":[" + fields + "]";
  embed += ",\"footer\":{\"text\":" + jsonString("🍄 " + deviceName + " · v" + String(FW_VERSION)) + "}";
  if (ts.length()) embed += ",\"timestamp\":\"" + ts + "\"";
  embed += "}";
  return "{\"username\":" + jsonString(deviceName) + ",\"embeds\":[" + embed + "]}";
}

// Qué se apagó por el nivel bajo, para contarlo en el aviso
String waterCutsText() {
  String cuts;
  if (floatCutHum) cuts += "humidificador";
  if (floatCutExt) cuts += String(cuts.length() ? " y " : "") + "extractor";
  return cuts;
}

String notifyPayload(NotifyKind kind) {
  String cuts = waterCutsText();
  String cutsLine = cuts.length() ? "\n\n🔌 Apagado hasta que se restablezca: **" + cuts + "**" : "";
  switch (kind) {
    case NOTIFY_LOW:
      return embedPayload("⚠️ Nivel de agua bajo",
                          "El agua de **" + deviceName + "** llegó a un nivel por debajo del recomendado." + cutsLine +
                              "\n\n💧 Rellená el tanque del humidificador.",
                          COLOR_ALERT, "");
    case NOTIFY_REMINDER:
      return embedPayload("⏰ El agua sigue baja",
                          "Hace **" + hoursText(millis() - waterLowSince) + "** que el agua de **" + deviceName +
                              "** está por debajo del nivel recomendado." + cutsLine,
                          COLOR_REMIND, "");
    case NOTIFY_RESTORED:
      return embedPayload("✅ Nivel de agua restablecido",
                          "El agua de **" + deviceName + "** volvió al nivel recomendado." +
                              (cuts.length() ? "\n\n🔌 " + cuts + " de nuevo en control automático." : String("")) +
                              "\n\n⏱️ Estuvo bajo **" + hoursText(waterLowLastMs) + "**.",
                          COLOR_OK, "");
    default:
      return "";
  }
}

void updateNotify() {
  if (!discordUrl.length() || !notifyWater) {
    notifyPending = NOTIFY_NONE;
    return;
  }
  if (notifyPending == NOTIFY_NONE && floatEnabled && waterEmpty && lowNoticeSent && reminderHours &&
      millis() - lastLowNoticeAt >= reminderHours * 3600000UL) {
    notifyPending = NOTIFY_REMINDER;
  }
  if (notifyPending == NOTIFY_NONE) return;
  if (notifyRetrying && (long)(millis() - notifyRetryAt) < 0) return;

  NotifyKind kind = notifyPending;
  if (sendDiscord(discordUrl, notifyPayload(kind))) {
    notifyPending = NOTIFY_NONE;
    notifyRetrying = false;
    if (kind == NOTIFY_LOW || kind == NOTIFY_REMINDER) {
      lowNoticeSent = true;
      lastLowNoticeAt = millis();
    }
  } else {
    notifyRetrying = true;
    notifyRetryAt = millis() + NOTIFY_RETRY_MS;
  }
}

// ---- Contadores para los resúmenes ----

void resetStats(PeriodStats &st) {
  memset(&st, 0, sizeof(st));
  st.ver = STATS_VERSION;
  time_t now = time(nullptr);
  if (now >= TIME_VALID_AFTER) st.since = (uint32_t)now;
}

void loadStats(PeriodStats &st, const char *key) {
  if (prefs.isKey(key) && prefs.getBytesLength(key) == sizeof(st)) {
    prefs.getBytes(key, &st, sizeof(st));
    if (st.ver == STATS_VERSION) return;
  }
  resetStats(st);
}

void saveStats() {
  prefs.putBytes("wkStats", &weekStats, sizeof(weekStats));
  prefs.putBytes("dayStats", &dayStats, sizeof(dayStats));
  statsSavedAt = millis();
}

// Suma los segundos con nivel bajo, sin sensor y sin WiFi (una vez por segundo)
void updateStats() {
  unsigned long elapsed = millis() - statsTickAt;
  if (elapsed < 1000) return;
  uint32_t sec = elapsed / 1000;
  statsTickAt += sec * 1000;
  bool low = floatEnabled && waterEmpty;
  bool sensorDown = sensorFailingSince != 0;
  bool wifiDown = WiFi.status() != WL_CONNECTED;
  time_t now = time(nullptr);
  for (PeriodStats *st : {&weekStats, &dayStats}) {
    if (low) st->lowSec += sec;
    if (sensorDown) st->sensorDownSec += sec;
    if (wifiDown) st->wifiDownSec += sec;
    if (!st->since && now >= TIME_VALID_AFTER) st->since = (uint32_t)now;
  }
  if (millis() - statsSavedAt >= STATS_SAVE_MS) saveStats();
}

// ---- Resúmenes ----

// Número con una decimal y coma (como en el panel)
String dec1(float value) {
  String out = String(value, 1);
  out.replace(".", ",");
  return out;
}

String durationText(uint32_t sec) {
  if (sec < 3600) return String((sec + 59) / 60) + " min";
  if (sec < 86400UL * 2) return dec1(sec / 3600.0f) + " h";
  return dec1(sec / 86400.0f) + " d";
}

// "dd/mm" o "dd/mm hh:mm" en hora de Argentina
String localDate(uint32_t epoch, bool withTime) {
  time_t local = (time_t)epoch + LOCAL_UTC_OFFSET_SEC;
  struct tm t;
  gmtime_r(&local, &t);
  char buf[16];
  if (withTime) snprintf(buf, sizeof(buf), "%02d/%02d %02d:%02d", t.tm_mday, t.tm_mon + 1, t.tm_hour, t.tm_min);
  else snprintf(buf, sizeof(buf), "%02d/%02d", t.tm_mday, t.tm_mon + 1);
  return buf;
}

// Último momento programado (epoch UTC) que ya pasó, o 0 si la hora no está sincronizada
uint32_t lastScheduled(bool weekly) {
  time_t now = time(nullptr);
  if (now < TIME_VALID_AFTER) return 0;
  time_t local = now + LOCAL_UTC_OFFSET_SEC;
  time_t dayStart = local - local % 86400;
  time_t sched;
  if (weekly) {
    struct tm t;
    gmtime_r(&local, &t);
    int daysBack = (t.tm_wday - weeklyDay + 7) % 7;
    sched = dayStart - daysBack * 86400L + weeklyMinute * 60L;
    if (sched > local) sched -= 7 * 86400L;
  } else {
    sched = dayStart + dailyMinute * 60L;
    if (sched > local) sched -= 86400L;
  }
  return (uint32_t)(sched - LOCAL_UTC_OFFSET_SEC);
}

uint32_t nextScheduled(bool weekly) {
  uint32_t last = lastScheduled(weekly);
  return last ? last + (weekly ? 7 * 86400UL : 86400UL) : 0;
}

struct PeriodInflux {
  bool ok = false;
  String error;
  bool hasTemp = false, hasHum = false;
  float tMean = 0, tMin = 0, tMax = 0, hMean = 0, hMin = 0, hMax = 0;
  float humSec = -1, heatSec = -1, extSec = -1;
};

// Promedio, mínima y máxima de temperatura y humedad, y segundos prendido de cada aparato, en el período
void fetchPeriodInflux(bool weekly, PeriodInflux &out) {
  if (!historyConfigured()) {
    out.error = "sin historial";
    return;
  }
  String range = weekly ? "7d" : "24h";
  String query =
      "base = from(bucket: " + fluxString(influxBucket) + ")\n"
      "  |> range(start: -" + range + ")\n"
      "  |> filter(fn: (r) => r.id == " + fluxString(deviceId) + ")\n"
      "a = base\n"
      "  |> filter(fn: (r) => r._measurement == \"ambiente\" and (r._field == \"temperatura\" or r._field == \"humedad\"))\n"
      "  |> group(columns: [\"_field\"])\n"
      "s = base\n"
      "  |> filter(fn: (r) => r._measurement == \"actuadores\")\n"
      "  |> toFloat()\n"
      "  |> group(columns: [\"_field\"])\n"
      "  |> sum()\n"
      "  |> set(key: \"stat\", value: \"sum\")\n"
      "union(tables: [\n"
      "  a |> mean() |> set(key: \"stat\", value: \"mean\"),\n"
      "  a |> min() |> set(key: \"stat\", value: \"min\"),\n"
      "  a |> max() |> set(key: \"stat\", value: \"max\"),\n"
      "  s])\n"
      "  |> keep(columns: [\"_field\", \"stat\", \"_value\"])\n"
      "  |> group()\n";
  String body = "{\"query\":" + jsonString(query) + ",\"dialect\":{\"annotations\":[],\"header\":true}}";

  WiFiClient plain;
  WiFiClientSecure secure;
  HTTPClient http;
  if (!beginInflux(http, plain, secure, "/api/v2/query?org=" + urlEncode(influxOrg))) {
    out.error = "URL de InfluxDB inválida";
    return;
  }
  http.addHeader("Content-Type", "application/json");
  http.addHeader("Accept", "application/csv");
  int code = http.POST(body);
  if (code != 200) {
    out.error = influxError(http, code);
    http.end();
    return;
  }
  String csv = http.getString();
  http.end();

  // CSV: la primera línea es el encabezado; las columnas pueden venir en cualquier orden
  int fieldCol = -1, statCol = -1, valueCol = -1;
  int pos = 0;
  bool header = true;
  while (pos < (int)csv.length()) {
    int end = csv.indexOf('\n', pos);
    if (end < 0) end = csv.length();
    String line = csv.substring(pos, end);
    pos = end + 1;
    line.trim();
    if (!line.length()) continue;
    String cols[8];
    int n = 0, start = 0;
    while (n < 8) {
      int comma = line.indexOf(',', start);
      cols[n++] = comma < 0 ? line.substring(start) : line.substring(start, comma);
      if (comma < 0) break;
      start = comma + 1;
    }
    if (header) {
      for (int i = 0; i < n; i++) {
        if (cols[i] == "_field") fieldCol = i;
        else if (cols[i] == "stat") statCol = i;
        else if (cols[i] == "_value") valueCol = i;
      }
      header = false;
      if (fieldCol < 0 || statCol < 0 || valueCol < 0) {
        out.error = "respuesta inesperada de InfluxDB";
        return;
      }
      continue;
    }
    if (fieldCol >= n || statCol >= n || valueCol >= n) continue;
    const String &field = cols[fieldCol];
    const String &stat = cols[statCol];
    float value = cols[valueCol].toFloat();
    if (field == "temperatura" || field == "humedad") {
      bool temp = field == "temperatura";
      float &mean = temp ? out.tMean : out.hMean;
      float &mn = temp ? out.tMin : out.hMin;
      float &mx = temp ? out.tMax : out.hMax;
      if (stat == "mean") mean = value;
      else if (stat == "min") mn = value;
      else if (stat == "max") mx = value;
      (temp ? out.hasTemp : out.hasHum) = true;
    } else if (stat == "sum") {
      if (field == "humidificador_seg") out.humSec = value;
      else if (field == "calefaccion_seg") out.heatSec = value;
      else if (field == "extractor_seg") out.extSec = value;
    }
  }
  out.ok = true;
}

String plural(uint32_t n, const char *one, const char *many) {
  return String(n) + " " + (n == 1 ? one : many);
}

// "lun 17/11" o "lun 17/11 09:00" en hora de Argentina
String localDay(uint32_t epoch, bool withTime) {
  static const char *DAYS[] = {"dom", "lun", "mar", "mié", "jue", "vie", "sáb"};
  time_t local = (time_t)epoch + LOCAL_UTC_OFFSET_SEC;
  struct tm t;
  gmtime_r(&local, &t);
  return String(DAYS[t.tm_wday]) + " " + localDate(epoch, withTime);
}

String buildSummary(bool weekly) {
  const PeriodStats &st = weekly ? weekStats : dayStats;
  time_t now = time(nullptr);
  String title = String(weekly ? "📊 Resumen semanal" : "🗓️ Resumen del día") + " · " + deviceName;
  String desc;
  if (now >= TIME_VALID_AFTER) {
    uint32_t from = st.since ? st.since : (uint32_t)now - (weekly ? 7 * 86400UL : 86400UL);
    desc = "Del **" + localDay(from, !weekly) + "** al **" + localDay((uint32_t)now, !weekly) + "**";
  }

  // Si algo anduvo mal, el color lo muestra de un vistazo
  bool issues = st.lowEvents || st.lowSec || st.sensorDownSec >= 600 || st.wifiDownSec >= 1800 ||
                (st.lastReset && st.lastReset != ESP_RST_POWERON);
  bool lowNow = floatEnabled && waterEmpty;

  String fields;
  auto add = [&](const String &f) { fields += String(fields.length() ? "," : "") + f; };

  PeriodInflux inf;
  fetchPeriodInflux(weekly, inf);
  if (inf.ok && (inf.hasTemp || inf.hasHum)) {
    if (inf.hasTemp)
      add(embedField("🌡️ Temperatura", "**" + dec1(inf.tMean) + " °C** promedio\n▾ " + dec1(inf.tMin) + "  ·  ▴ " + dec1(inf.tMax), true));
    if (inf.hasHum)
      add(embedField("💧 Humedad", "**" + dec1(inf.hMean) + " %** promedio\n▾ " + dec1(inf.hMin) + "  ·  ▴ " + dec1(inf.hMax), true));
  } else if (inf.ok) {
    add(embedField("🌡️ Ambiente", "_Sin lecturas en el historial_", true));
  }

  String water;
  if (!floatEnabled) water = "_Flotante desactivado_";
  else if (!st.lowEvents && !st.lowSec) water = "✅ **Siempre OK**";
  else water = "⚠️ Bajó **" + plural(st.lowEvents, "vez", "veces") + "**\n" + durationText(st.lowSec) + " por debajo";
  if (lowNow) water += "\n🔴 **Ahora está bajo**";
  add(embedField("🚰 Nivel de agua", water, true));

  if (inf.ok) {
    if (inf.humSec >= 0) add(embedField("💨 Humidificador", "**" + durationText((uint32_t)inf.humSec) + "** prendido", true));
    if (inf.heatSec >= 0) add(embedField("🔥 Calefacción", "**" + durationText((uint32_t)inf.heatSec) + "** prendida", true));
    if (inf.extSec >= 0) add(embedField("🌀 Extractor", "**" + durationText((uint32_t)inf.extSec) + "** prendido", true));
  } else if (inf.error == "sin historial") {
    add(embedField("📈 Historial", "_Activá el historial (InfluxDB) para ver temperatura, humedad y horas prendido._", false));
  } else {
    add(embedField("📈 Historial", "_No se pudieron leer los datos de InfluxDB: " + inf.error + "_", false));
  }

  String device = "🔄 " + plural(st.boots, "arranque", "arranques");
  if (st.lastReset) device += String(" · último por ") + resetReasonText((esp_reset_reason_t)st.lastReset);
  device += "\n📡 Sin WiFi: **" + (st.wifiDownSec ? durationText(st.wifiDownSec) : String("nunca")) + "**";
  device += "\n🔬 Sensor: " + plural(st.sensorResets, "reinicio", "reinicios") + " · " +
            (st.sensorDownSec ? durationText(st.sensorDownSec) + " sin lecturas" : String("siempre leyó"));
  device += "\n⏳ Encendido hace " + durationText(millis() / 1000);
  add(embedField("🖥️ Equipo", device, false));

  return embedPayload(title, desc, lowNow ? COLOR_ALERT : issues ? COLOR_REMIND : COLOR_OK, fields);
}

// Arma y manda un resumen. reset = true en los programados (pone en cero sus contadores).
bool sendSummary(bool weekly, bool reset) {
  if (!discordUrl.length()) {
    notifyLastError = "falta el webhook de Discord";
    return false;
  }
  if (!sendDiscord(discordUrl, buildSummary(weekly))) return false;
  logMsg("Resumen %s enviado", weekly ? "semanal" : "diario");
  if (reset) {
    uint32_t now = (uint32_t)time(nullptr);
    if (weekly) {
      weeklyLast = now;
      prefs.putULong("sumLast", weeklyLast);
      resetStats(weekStats);
    } else {
      dailyLast = now;
      prefs.putULong("dayLast", dailyLast);
      resetStats(dayStats);
    }
    saveStats();
  }
  return true;
}

// ¿Toca mandar este resumen? (ya pasó la hora, no hace más de 12 h y todavía no se mandó)
bool summaryDue(bool weekly) {
  if (!(weekly ? weeklyEnabled : dailyEnabled) || !discordUrl.length()) return false;
  uint32_t sched = lastScheduled(weekly);
  if (!sched) return false;
  uint32_t now = (uint32_t)time(nullptr);
  return now - sched <= (uint32_t)SUMMARY_LATE_MAX_SEC && (weekly ? weeklyLast : dailyLast) < sched;
}

void updateSummaries() {
  if (millis() - lastSummaryCheckAt >= 30000) {
    lastSummaryCheckAt = millis();
    if (!weeklyPending && summaryDue(true)) weeklyPending = true;
    if (!dailyPending && summaryDue(false)) dailyPending = true;
  }
  if (!weeklyEnabled) weeklyPending = false;
  if (!dailyEnabled) dailyPending = false;
  if (!weeklyPending && !dailyPending) return;
  if (summaryRetrying && (long)(millis() - summaryRetryAt) < 0) return;

  bool weekly = weeklyPending;  // Si coinciden, primero el semanal
  if (sendSummary(weekly, true)) {
    (weekly ? weeklyPending : dailyPending) = false;
    summaryRetrying = false;
  } else {
    summaryRetrying = true;
    summaryRetryAt = millis() + NOTIFY_RETRY_MS;
  }
}

// ---- Configuración de notificaciones ----

String hhmm(uint16_t minute) {
  char buf[6];
  snprintf(buf, sizeof(buf), "%02u:%02u", minute / 60, minute % 60);
  return buf;
}

// "HH:MM" → minuto del día, o -1 si no es válido
int parseHhmm(const String &value) {
  int colon = value.indexOf(':');
  if (colon < 1) return -1;
  long h = value.substring(0, colon).toInt();
  long m = value.substring(colon + 1).toInt();
  if (h < 0 || h > 23 || m < 0 || m > 59) return -1;
  return h * 60 + m;
}

String epochOrNull(uint32_t value) {
  return value ? String(value) : String("null");
}

String notifyJson() {
  return "{\"discordSet\":" + String(discordUrl.length() ? "true" : "false") +
         ",\"lastError\":" + jsonString(notifyLastError) +
         ",\"water\":" + String(notifyWater ? "true" : "false") +
         ",\"reminderH\":" + String(reminderHours) +
         ",\"history\":" + String(historyConfigured() ? "true" : "false") +
         ",\"weekly\":{\"enabled\":" + String(weeklyEnabled ? "true" : "false") +
         ",\"day\":" + String(weeklyDay) +
         ",\"time\":" + jsonString(hhmm(weeklyMinute)) +
         ",\"last\":" + epochOrNull(weeklyLast) +
         ",\"next\":" + epochOrNull(weeklyEnabled ? nextScheduled(true) : 0) + "}" +
         ",\"daily\":{\"enabled\":" + String(dailyEnabled ? "true" : "false") +
         ",\"time\":" + jsonString(hhmm(dailyMinute)) +
         ",\"last\":" + epochOrNull(dailyLast) +
         ",\"next\":" + epochOrNull(dailyEnabled ? nextScheduled(false) : 0) + "}}";
}

void handleGetNotify() {
  server.send(200, "application/json", notifyJson());
}

void sendNotifyError(const char *message) {
  server.send(400, "application/json", "{\"error\":" + jsonString(message) + "}");
}

// Todos los campos son opcionales: lo que no viene queda como estaba
void handlePostNotify() {
  String url = server.arg("discordUrl");
  url.trim();
  if (url.length() && !isDiscordWebhook(url)) {
    sendNotifyError("Tiene que ser un webhook de Discord (https://discord.com/api/webhooks/...)");
    return;
  }
  long remH = server.hasArg("reminderH") ? server.arg("reminderH").toInt() : reminderHours;
  if (remH < 0 || remH > 24) {
    sendNotifyError("El recordatorio tiene que ser de 0 a 24 horas");
    return;
  }
  long wDay = server.hasArg("weeklyDay") ? server.arg("weeklyDay").toInt() : weeklyDay;
  if (wDay < 0 || wDay > 6) {
    sendNotifyError("Día del resumen semanal inválido");
    return;
  }
  int wMin = server.hasArg("weeklyTime") ? parseHhmm(server.arg("weeklyTime")) : weeklyMinute;
  int dMin = server.hasArg("dailyTime") ? parseHhmm(server.arg("dailyTime")) : dailyMinute;
  if (wMin < 0 || dMin < 0) {
    sendNotifyError("La hora tiene que ser HH:MM");
    return;
  }
  bool water = server.hasArg("water") ? server.arg("water") == "1" : notifyWater;
  bool weekly = server.hasArg("weekly") ? server.arg("weekly") == "1" : weeklyEnabled;
  bool daily = server.hasArg("daily") ? server.arg("daily") == "1" : dailyEnabled;

  bool hadUrl = discordUrl.length();
  if (url.length()) discordUrl = url;
  else if (server.arg("clearDiscord") == "1") discordUrl = "";
  prefs.putString("discordUrl", discordUrl);

  bool waterTurnedOn = water && !notifyWater;
  notifyWater = water;
  reminderHours = remH;
  prefs.putBool("ntfWater", notifyWater);
  prefs.putUChar("ntfRemH", reminderHours);

  // Al activar un resumen o cambiarle la hora, el primero sale en el próximo horario (no uno atrasado)
  // y sus contadores arrancan de cero
  uint32_t now = time(nullptr) >= TIME_VALID_AFTER ? (uint32_t)time(nullptr) : 0;
  if (weekly && (!weeklyEnabled || wDay != weeklyDay || wMin != weeklyMinute)) {
    weeklyLast = now;
    prefs.putULong("sumLast", weeklyLast);
    if (!weeklyEnabled) resetStats(weekStats);
  }
  if (daily && (!dailyEnabled || dMin != dailyMinute)) {
    dailyLast = now;
    prefs.putULong("dayLast", dailyLast);
    if (!dailyEnabled) resetStats(dayStats);
  }
  weeklyEnabled = weekly;
  weeklyDay = wDay;
  weeklyMinute = wMin;
  dailyEnabled = daily;
  dailyMinute = dMin;
  prefs.putBool("sumEn", weeklyEnabled);
  prefs.putUChar("sumDay", weeklyDay);
  prefs.putUShort("sumMin", weeklyMinute);
  prefs.putBool("dayEn", dailyEnabled);
  prefs.putUShort("dayMin", dailyMinute);
  saveStats();

  notifyLastError = "";
  notifyRetrying = false;
  summaryRetrying = false;
  // Si recién se configura el canal o el aviso y el nivel ya está bajo, avisa ahora
  if ((waterTurnedOn || (!hadUrl && discordUrl.length())) && notifyWater && floatEnabled && waterEmpty && !lowNoticeSent) {
    notifyPending = NOTIFY_LOW;
  }
  logMsg("Notificaciones: canal=%s nivel=%d cada %u h · semanal=%d %s · diario=%d %s",
         discordUrl.length() ? "sí" : "no", notifyWater, reminderHours,
         weeklyEnabled, hhmm(weeklyMinute).c_str(), dailyEnabled, hhmm(dailyMinute).c_str());
  server.send(200, "application/json", notifyJson());
}

// Prueba con el webhook del formulario (sin guardarlo) o, si viene vacío, con el guardado
void handleNotifyTest() {
  String url = server.arg("discordUrl");
  url.trim();
  if (!url.length()) url = discordUrl;
  if (!url.length()) {
    sendNotifyError("Pegá el webhook del canal de Discord");
    return;
  }
  if (!isDiscordWebhook(url)) {
    sendNotifyError("Tiene que ser un webhook de Discord (https://discord.com/api/webhooks/...)");
    return;
  }
  String payload = embedPayload("🔔 Prueba de aviso",
                                "Listo: las notificaciones de **" + deviceName + "** van a llegar a este canal.",
                                COLOR_INFO, "");
  if (sendDiscord(url, payload)) {
    server.send(200, "application/json", notifyJson());
  } else {
    server.send(502, "application/json", "{\"error\":" + jsonString(notifyLastError) + "}");
  }
}

// Manda el resumen ahora, de prueba (no pone en cero los contadores)
void handleNotifySummary() {
  bool weekly = server.arg("kind") != "day";
  if (!discordUrl.length()) {
    sendNotifyError("Guardá primero el webhook de Discord");
    return;
  }
  if (sendSummary(weekly, false)) {
    server.send(200, "application/json", notifyJson());
  } else {
    server.send(502, "application/json", "{\"error\":" + jsonString(notifyLastError) + "}");
  }
}

// ---- Historial en InfluxDB ----

String urlEncode(const String &value) {
  String out;
  char hex[4];
  for (size_t i = 0; i < value.length(); i++) {
    char c = value[i];
    if (isalnum((unsigned char)c) || c == '-' || c == '_' || c == '.' || c == '~') {
      out += c;
    } else {
      snprintf(hex, sizeof(hex), "%%%02X", (uint8_t)c);
      out += hex;
    }
  }
  return out;
}

bool historyConfigured() {
  return histEnabled && influxUrl.length() && influxOrg.length() && influxBucket.length() && influxToken.length();
}

// Devuelve los segundos encendido desde la última llamada y reinicia el acumulado
unsigned long takeOnSeconds(bool on, unsigned long &since, unsigned long &accumulated) {
  if (on) {
    accumulated += millis() - since;
    since = millis();
  }
  unsigned long seconds = (accumulated + 500) / 1000;
  accumulated = 0;
  return seconds;
}

// Toma una muestra (temperatura, humedad y tiempo encendido) y la agrega a la cola de pendientes
void takeHistorySample() {
  unsigned long humSec = takeOnSeconds(humidifierOn, humidifierOnSince, humidifierOnMs);
  unsigned long heatSec = takeOnSeconds(heaterOn, heaterOnSince, heaterOnMs);
  unsigned long extSec = takeOnSeconds(extractorOn, extractorOnSince, extractorOnMs);
  if (!historyConfigured()) return;

  time_t now = time(nullptr);
  if (now < TIME_VALID_AFTER) {
    logMsg("Historial: muestra descartada, la hora todavía no está sincronizada");
    return;
  }

  String tags = "device=" + deviceName + ",id=" + deviceId;
  String sample;
  if (lastReadOk) {
    sample += "ambiente," + tags + " temperatura=" + String(lastTemperature, 1) +
              ",humedad=" + String(lastHumidity, 1) + " " + String((uint32_t)now) + "\n";
  }
  sample += "actuadores," + tags + " humidificador_seg=" + String(humSec) + "i" +
            ",calefaccion_seg=" + String(heatSec) + "i" +
            ",extractor_seg=" + String(extSec) + "i " + String((uint32_t)now);

  // Hasta ~12 h de pendientes, con un tope de muestras para no llenar la RAM
  size_t maxQueue = min((size_t)(720 / historyIntervalMin), HISTORY_QUEUE_MAX);
  while (historyQueue.size() >= maxQueue) historyQueue.erase(historyQueue.begin());
  historyQueue.push_back(sample);
}

// Prepara un pedido a InfluxDB (http o https) con el token. path empieza con "/api/v2/..."
bool beginInflux(HTTPClient &http, WiFiClient &plain, WiFiClientSecure &secure, const String &path) {
  String base = influxUrl;
  while (base.endsWith("/")) base.remove(base.length() - 1);
  http.setConnectTimeout(HISTORY_HTTP_TIMEOUT_MS);
  http.setTimeout(HISTORY_HTTP_TIMEOUT_MS);
  bool started;
  if (base.startsWith("https://")) {
    // Cifrado sin verificar el certificado del servidor (no hace falta cargar certificados)
    secure.setInsecure();
    secure.setHandshakeTimeout(HISTORY_TLS_TIMEOUT_SEC);
    started = http.begin(secure, base + path);
  } else {
    started = http.begin(plain, base + path);
  }
  if (started) http.addHeader("Authorization", "Token " + influxToken);
  return started;
}

// Texto corto del error de InfluxDB, que responde {"code":"...","message":"..."}
String influxError(HTTPClient &http, int code) {
  String detail = code > 0 ? http.getString() : HTTPClient::errorToString(code);
  int msgAt = detail.indexOf("\"message\":\"");
  if (msgAt >= 0) {
    int start = msgAt + 11;
    int end = detail.indexOf('"', start);
    detail = detail.substring(start, end > start ? end : detail.length());
  }
  if (detail.length() > 160) detail = detail.substring(0, 160);
  return code > 0 ? "error " + String(code) + ": " + detail : detail;
}

// Estado general del equipo. Se arma al enviar (no va a la cola): el punto mismo es el latido,
// si no llega en 2 intervalos el equipo está desconectado
String statusLine(time_t now) {
  auto b = [](bool v) { return v ? "true" : "false"; };
  return "estado,device=" + deviceName + ",id=" + deviceId + ",sensor=" + sensorKey() +
            " online=1i,intervalo_min=" + String(historyIntervalMin) + "i" +
            ",uptime_s=" + String(millis() / 1000) + "i" +
            ",fw=\"" + FW_VERSION + "\",reset=\"" + resetReasonText() + "\"" +
            ",rssi=" + String(WiFi.RSSI()) + "i" +
            ",heap_libre=" + String(ESP.getFreeHeap()) + "i,heap_min=" + String(ESP.getMinFreeHeap()) + "i" +
            ",pendientes=" + String(historyQueue.size()) + "i" +
            ",sensor_ok=" + b(lastReadOk) +
            (floatEnabled ? String(",agua_vacia=") + b(waterEmpty) : String()) +
            ",hum_on=" + b(humidifierOn) + ",calef_on=" + b(heaterOn) + ",ext_on=" + b(extractorOn) +
            ",hum_min=" + String(humMin) + "i,hum_max=" + String(humMax) + "i" +
            ",temp_min=" + String(tempMin, 1) + ",temp_max=" + String(tempMax, 1) +
            ",calef_pot=" + String(heatPower, 1) + ",hum_pot=" + String(humPower, 1) +
            ",calef_aprendiendo=" + b(heatEnabled && !modelValid) +
            ",hum_aprendiendo=" + b(humSmart && !humModelReady) + " " + String((uint32_t)now);
}

// Envía todas las muestras pendientes en un solo POST. Devuelve true si quedó la cola vacía.
bool sendHistory() {
  if (historyQueue.empty()) return true;
  if (WiFi.status() != WL_CONNECTED) {
    historyLastError = "sin WiFi";
    return false;
  }

  String body;
  for (const String &sample : historyQueue) body += sample + "\n";
  time_t now = time(nullptr);
  if (now >= TIME_VALID_AFTER) body += statusLine(now) + "\n";

  WiFiClient plain;
  WiFiClientSecure secure;
  HTTPClient http;
  String path = "/api/v2/write?org=" + urlEncode(influxOrg) +
                "&bucket=" + urlEncode(influxBucket) + "&precision=s";
  if (!beginInflux(http, plain, secure, path)) {
    historyLastError = "URL inválida";
    logMsg("Historial: URL inválida");
    return false;
  }
  http.addHeader("Content-Type", "text/plain; charset=utf-8");

  int code = http.POST(body);
  size_t count = historyQueue.size();
  if (code == 204) {
    historyQueue.clear();
    historyLastOk = time(nullptr);
    historyLastError = "";
    logMsg("Historial: %u muestra(s) enviada(s)", (unsigned)count);
    http.end();
    return true;
  }

  historyLastError = influxError(http, code);
  http.end();
  logMsg("Historial: %s", historyLastError.c_str());

  // Datos mal formados o demasiado grandes nunca van a entrar: se descartan para no trabar la cola
  if (code == 400 || code == 413) historyQueue.clear();
  return false;
}

void updateHistory() {
  if (!timeSynced && time(nullptr) >= TIME_VALID_AFTER) {
    timeSynced = true;
    logMsg("Hora sincronizada por NTP");
  }
  if (millis() - lastHistoryAt < historyIntervalMin * 60000UL) return;
  lastHistoryAt = millis();
  takeHistorySample();
  if (historyConfigured()) sendHistory();
}

String historyJson() {
  return "{\"enabled\":" + String(histEnabled ? "true" : "false") +
         ",\"url\":" + jsonString(influxUrl) +
         ",\"org\":" + jsonString(influxOrg) +
         ",\"bucket\":" + jsonString(influxBucket) +
         ",\"tokenSet\":" + String(influxToken.length() ? "true" : "false") +
         ",\"intervalMin\":" + String(historyIntervalMin) +
         ",\"pending\":" + String(historyQueue.size()) +
         ",\"lastOk\":" + (historyLastOk ? String((uint32_t)historyLastOk) : String("null")) +
         ",\"lastError\":" + jsonString(historyLastError) + "}";
}

void handleGetHistoryConfig() {
  server.send(200, "application/json", historyJson());
}

void handlePostHistoryConfig() {
  bool enabled = server.arg("enabled") == "1";
  String url = server.arg("url");
  String org = server.arg("org");
  String bucket = server.arg("bucket");
  String token = server.arg("token");
  url.trim();
  org.trim();
  bucket.trim();
  token.trim();

  if (url.length() && !url.startsWith("http://") && !url.startsWith("https://")) {
    server.send(400, "application/json", "{\"error\":\"La URL tiene que empezar con http:// o https://\"}");
    return;
  }
  long interval = server.hasArg("interval") ? server.arg("interval").toInt() : historyIntervalMin;
  if (interval < 1 || interval > HISTORY_INTERVAL_MAX_MIN) {
    server.send(400, "application/json", "{\"error\":\"El intervalo tiene que ser de 1 a 60 minutos\"}");
    return;
  }
  if (enabled && (!url.length() || !org.length() || !bucket.length() || (!token.length() && !influxToken.length()))) {
    server.send(400, "application/json", "{\"error\":\"Para activarlo completá URL, organización, bucket y token\"}");
    return;
  }

  histEnabled = enabled;
  influxUrl = url;
  influxOrg = org;
  influxBucket = bucket;
  if (token.length()) influxToken = token;
  if (interval != historyIntervalMin) {
    historyIntervalMin = interval;
    lastHistoryAt = millis();  // El nuevo intervalo empieza a contar ahora
  }
  prefs.putUShort("histInt", historyIntervalMin);
  prefs.putBool("histEn", histEnabled);
  prefs.putString("influxUrl", influxUrl);
  prefs.putString("influxOrg", influxOrg);
  prefs.putString("influxBucket", influxBucket);
  prefs.putString("influxToken", influxToken);
  historyLastError = "";
  if (!histEnabled) historyQueue.clear();
  logMsg("Historial: activo=%d cada %u min url=%s bucket=%s", histEnabled, historyIntervalMin, influxUrl.c_str(), influxBucket.c_str());
  server.send(200, "application/json", historyJson());
}

// Reenvía al navegador, pedazo a pedazo, lo que llega de InfluxDB (sin guardarlo entero en RAM)
class ServerStream : public Stream {
 public:
  size_t write(uint8_t c) override { return write(&c, 1); }
  size_t write(const uint8_t *buffer, size_t size) override {
    server.sendContent((const char *)buffer, size);
    return size;
  }
  int available() override { return 0; }
  int read() override { return -1; }
  int peek() override { return -1; }
  void flush() override {}
};

String fluxString(const String &value) {
  String out = "\"";
  for (size_t i = 0; i < value.length(); i++) {
    if (value[i] == '"' || value[i] == '\\') out += '\\';
    out += value[i];
  }
  return out + "\"";
}

// Datos para los gráficos, en CSV: valor promedio y segundos prendido por ventana.
// kind=temp (por defecto): temperatura y calefacción; kind=hum: humedad, humidificador y extractor
void handleHistory() {
  if (!historyConfigured()) {
    server.send(409, "application/json", "{\"error\":\"Configurá el historial (InfluxDB) para ver gráficos\"}");
    return;
  }
  String range = server.arg("range");
  // Ventana "redonda" para que queden como mucho ~360 barras, nunca menor al intervalo de muestreo
  uint16_t stepMin;
  if (range == "1h" || range == "2h" || range == "6h") stepMin = 1;
  else if (range == "7d") stepMin = 30;
  else {
    range = "24h";
    stepMin = 5;
  }
  uint16_t windowMin = max(stepMin, historyIntervalMin);
  bool hum = server.arg("kind") == "hum";
  String valueField = hum ? "humedad" : "temperatura";
  String onFilter = hum ? "(r._field == \"humidificador_seg\" or r._field == \"extractor_seg\")"
                       : "r._field == \"calefaccion_seg\"";

  String every = String(windowMin) + "m";
  String query =
      "base = from(bucket: " + fluxString(influxBucket) + ")\n"
      "  |> range(start: -" + range + ")\n"
      "  |> filter(fn: (r) => r.id == " + fluxString(deviceId) + ")\n"
      "t = base\n"
      "  |> filter(fn: (r) => r._measurement == \"ambiente\" and r._field == \"" + valueField + "\")\n"
      "  |> aggregateWindow(every: " + every + ", fn: mean, createEmpty: false, timeSrc: \"_start\")\n"
      "h = base\n"
      "  |> filter(fn: (r) => r._measurement == \"actuadores\" and " + onFilter + ")\n"
      "  |> aggregateWindow(every: " + every + ", fn: sum, createEmpty: false, timeSrc: \"_start\")\n"
      // Los segundos son enteros y la temperatura no: sin esto el pivot choca por tipos distintos en _value
      "  |> toFloat()\n"
      "union(tables: [t, h])\n"
      "  |> keep(columns: [\"_time\", \"_field\", \"_value\"])\n"
      "  |> group()\n"
      "  |> pivot(rowKey: [\"_time\"], columnKey: [\"_field\"], valueColumn: \"_value\")\n"
      "  |> sort(columns: [\"_time\"])\n";
  String body = "{\"query\":" + jsonString(query) +
                ",\"dialect\":{\"annotations\":[],\"header\":true}}";

  WiFiClient plain;
  WiFiClientSecure secure;
  HTTPClient http;
  if (!beginInflux(http, plain, secure, "/api/v2/query?org=" + urlEncode(influxOrg))) {
    server.send(502, "application/json", "{\"error\":\"URL de InfluxDB inválida\"}");
    return;
  }
  http.addHeader("Content-Type", "application/json");
  http.addHeader("Accept", "application/csv");

  int code = http.POST(body);
  if (code != 200) {
    String error = influxError(http, code);
    http.end();
    if (code == 401 || code == 403) error += " (el token necesita permiso de lectura)";
    logMsg("Gráfico: %s", error.c_str());
    server.send(502, "application/json", "{\"error\":" + jsonString(error) + "}");
    return;
  }

  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.sendHeader("X-Window-Min", String(windowMin));
  server.send(200, "text/csv", "");
  ServerStream out;
  http.writeToStream(&out);
  server.sendContent("");
  http.end();
}

// Toma una muestra ya y la envía, para probar la configuración sin esperar 5 minutos
void handleHistoryTest() {
  if (!historyConfigured()) {
    server.send(400, "application/json", "{\"error\":\"Activá el historial y guardá la configuración primero\"}");
    return;
  }
  if (time(nullptr) < TIME_VALID_AFTER) {
    server.send(400, "application/json", "{\"error\":\"La hora todavía no está sincronizada (NTP); probá en unos segundos\"}");
    return;
  }
  lastHistoryAt = millis();
  takeHistorySample();
  if (sendHistory()) {
    server.send(200, "application/json", historyJson());
  } else {
    server.send(502, "application/json", "{\"error\":" + jsonString(historyLastError) + "}");
  }
}

// Actualización por WiFi desde la PC (./upload-ota.sh). Sin clave: la red es de confianza.
void startOta() {
  ArduinoOTA.setHostname(deviceName.c_str());
  ArduinoOTA.setMdnsEnabled(false);  // mDNS lo maneja startMdns()
  ArduinoOTA.onStart([]() {
    // Durante la actualización el loop no corre: se apagan todos los aparatos por seguridad
    setHumidifier(false);
    setHeater(false);
    setExtractor(false);
    logMsg("Actualización OTA iniciada");
  });
  ArduinoOTA.onEnd([]() {
    logMsg("Actualización OTA completa, reiniciando");
  });
  ArduinoOTA.onError([](ota_error_t error) {
    const char *reason = error == OTA_AUTH_ERROR ? "autenticación"
                       : error == OTA_BEGIN_ERROR ? "no hay espacio o partición inválida"
                       : error == OTA_CONNECT_ERROR ? "conexión"
                       : error == OTA_RECEIVE_ERROR ? "recepción"
                       : error == OTA_END_ERROR ? "verificación final"
                       : "desconocido";
    logMsg("Error en actualización OTA (%s); sigue la versión anterior", reason);
    restartExtractorCycle();
  });
  ArduinoOTA.begin();
}

void setup() {
  pinMode(SENSOR_POWER_PIN, OUTPUT);
  digitalWrite(SENSOR_POWER_PIN, HIGH);  // Prende el sensor primero así tiene tiempo de arrancar (sirve para los dos)
  pinMode(HUMIDIFIER_PIN, OUTPUT);
  setRelay(HUMIDIFIER_PIN, HUMIDIFIER_ACTIVE_HIGH, false);
  pinMode(EXTRACTOR_PIN, OUTPUT);
  setRelay(EXTRACTOR_PIN, EXTRACTOR_ACTIVE_HIGH, false);
  pinMode(HEATER_PIN, OUTPUT);
  setRelay(HEATER_PIN, HEATER_ACTIVE_HIGH, false);

  Serial.begin(115200);
  pinMode(RESET_PIN, INPUT_PULLUP);
  pinMode(FLOAT_PIN, INPUT_PULLUP);
  delay(5);  // Que se asiente el pull-up antes de leer
  floatRaw = waterEmpty = digitalRead(FLOAT_PIN) == FLOAT_EMPTY_LEVEL;
  floatChangedAt = millis();

  prefs.begin("config", false);

  uint8_t mac[6];
  WiFi.macAddress(mac);
  char id[7];
  snprintf(id, sizeof(id), "%02x%02x%02x", mac[3], mac[4], mac[5]);
  deviceId = id;
  deviceName = prefs.getString("name", "kallampa-" + deviceId);
  if (!isValidName(deviceName)) deviceName = "kallampa-" + deviceId;
  Serial.println();
  logMsg("Inicio (motivo: %s)", resetReasonText());
  logMsg("Dispositivo: %s (id %s) · versión %s", deviceName.c_str(), deviceId.c_str(), FW_VERSION);
  humEnabled = prefs.getBool("humEn", humEnabled);
  humMin = prefs.getInt("humMin", humMin);
  humMax = prefs.getInt("humMax", humMax);
  humSmart = prefs.getBool("humSmart", humSmart);
  humSmartExt = prefs.getBool("humSmartExt", humSmartExt);
  resetHumModel();
  // Lo aprendido sobrevive reinicios: arranca regulando y sigue ajustando desde ahí
  if (prefs.isKey("humModel") && prefs.getBytesLength("humModel") == sizeof(humTheta)) {
    prefs.getBytes("humModel", humTheta, sizeof(humTheta));
    for (int i = 0; i < HP_N; i++) humP[i][i] = 1;
    humModelReady = humGain() >= HUM_MIN_GAIN;
    if (humModelReady) logMsg("Humedad: modelo guardado (sube %.2f %%/min, pierde %.2f %%/min)", humGain(), -humTheta[HP_LOSS]);
  }
  heatEnabled = prefs.getBool("heatEn", heatEnabled);
  tempMin = prefs.getFloat("tempMin", tempMin);
  tempMax = prefs.getFloat("tempMax", tempMax);
  heaterWatts = prefs.getUShort("heatW", heaterWatts);
  // Lo aprendido de la carpa sobrevive reinicios; sin eso arranca aprendiendo
  if (prefs.isKey("hGain")) {
    modelDeadSec = prefs.getFloat("hDead", 0);
    modelGain = prefs.getFloat("hGain", 0);
    modelLoss = prefs.getFloat("hLoss", 0);
    modelValid = modelDeadSec > 0 && modelGain > 0 && modelLoss >= 0;
  }
  if (modelValid) {
    logMsg("Calefacción: modelo guardado (retardo %.0f s, sube %.2f °C/min, baja %.2f °C/min)",
           modelDeadSec, modelGain - modelLoss, modelLoss);
    startHeatPi();
  }
  extEnabled = prefs.getBool("extEn", extEnabled);
  extOffSec = prefs.getULong("extOff", extOffSec);
  extOnSec = prefs.getULong("extOn", extOnSec);
  extHumEnabled = prefs.getBool("extHumEn", extHumEnabled);
  extHumMin = prefs.getInt("extHumMin", extHumMin);
  floatEnabled = prefs.getBool("floatEn", floatEnabled);
  floatCutHum = prefs.getBool("floatHum", floatCutHum);
  floatCutExt = prefs.getBool("floatExt", floatCutExt);
  discordUrl = prefs.getString("discordUrl", "");
  notifyWater = prefs.getBool("ntfWater", notifyWater);
  reminderHours = prefs.getUChar("ntfRemH", reminderHours);
  if (reminderHours > 24) reminderHours = 5;
  weeklyEnabled = prefs.getBool("sumEn", weeklyEnabled);
  weeklyDay = prefs.getUChar("sumDay", weeklyDay) % 7;
  weeklyMinute = prefs.getUShort("sumMin", weeklyMinute);
  if (weeklyMinute >= 1440) weeklyMinute = 540;
  dailyEnabled = prefs.getBool("dayEn", dailyEnabled);
  dailyMinute = prefs.getUShort("dayMin", dailyMinute);
  if (dailyMinute >= 1440) dailyMinute = 540;
  weeklyLast = prefs.getULong("sumLast", 0);
  dailyLast = prefs.getULong("dayLast", 0);
  loadStats(weekStats, "wkStats");
  loadStats(dayStats, "dayStats");
  {
    esp_reset_reason_t reason = esp_reset_reason();
    for (PeriodStats *st : {&weekStats, &dayStats}) {
      st->boots++;
      if (reason != ESP_RST_SW) st->lastReset = (uint8_t)reason;
    }
    saveStats();
    statsTickAt = millis();
  }
  if (floatEnabled && waterEmpty) {
    logMsg("Nivel de agua por debajo del recomendado");
    waterLevelChanged(false);  // Avisa al arrancar: un corte de luz puede haber tapado el cambio
  }
  histEnabled = prefs.getBool("histEn", histEnabled);
  influxUrl = prefs.getString("influxUrl", "");
  influxOrg = prefs.getString("influxOrg", "");
  influxBucket = prefs.getString("influxBucket", "");
  influxToken = prefs.getString("influxToken", "");
  historyIntervalMin = prefs.getUShort("histInt", historyIntervalMin);
  if (historyIntervalMin < 1 || historyIntervalMin > HISTORY_INTERVAL_MAX_MIN) historyIntervalMin = 5;

  sensorType = prefs.getUChar("sensor", SENSOR_DHT22) == SENSOR_SHT30 ? SENSOR_SHT30 : SENSOR_DHT22;
  logMsg("Sensor: %s", sensorName());
  if (sensorType == SENSOR_SHT30) shtBegin();
  else dht.begin();

  WiFiManager wm;

  // Mantener BOOT presionado al arrancar borra las credenciales guardadas
  if (digitalRead(RESET_PIN) == LOW) {
    logMsg("Borrando credenciales WiFi...");
    wm.resetSettings();
  }

  // Tras un corte de luz el router puede tardar en volver: reintentar antes de abrir el portal
  wm.setConnectRetries(3);
  wm.setConnectTimeout(15);  // segundos por intento
  wm.setConfigPortalTimeout(180);
  WiFi.setHostname(deviceName.c_str());
  logMsg("Conectando a la WiFi guardada...");
  if (!wm.autoConnect(deviceName.c_str(), AP_PASS)) {
    logMsg("No se pudo conectar, reiniciando...");
    ESP.restart();
  }

  logMsg("Conectado a %s. IP: %s", WiFi.SSID().c_str(), WiFi.localIP().toString().c_str());
  configTime(0, 0, "pool.ntp.org", "time.google.com");  // UTC; el historial guarda epoch

  startMdns();
  startOta();

  server.on("/", handleRoot);
  server.on("/status", handleStatus);
  server.on("/sensors", handleSensors);
  server.on("/device", HTTP_GET, handleGetDevice);
  server.on("/device", HTTP_POST, handlePostDevice);
  server.on("/devices", HTTP_GET, handleGetDevices);
  server.on("/logs", HTTP_GET, handleLogs);
  server.on("/history-config", HTTP_GET, handleGetHistoryConfig);
  server.on("/history-config", HTTP_POST, handlePostHistoryConfig);
  server.on("/history-test", HTTP_POST, handleHistoryTest);
  server.on("/history", HTTP_GET, handleHistory);
  server.on("/config", HTTP_GET, handleGetConfig);
  server.on("/config", HTTP_POST, handlePostConfig);
  server.on("/hum-learn", HTTP_POST, handleHumLearn);
  server.on("/heater", HTTP_GET, handleGetHeater);
  server.on("/heater", HTTP_POST, handlePostHeater);
  server.on("/heater-learn", HTTP_POST, handleHeaterLearn);
  server.on("/extractor", HTTP_GET, handleGetExtractor);
  server.on("/extractor", HTTP_POST, handlePostExtractor);
  server.on("/float", HTTP_GET, handleGetFloat);
  server.on("/float", HTTP_POST, handlePostFloat);
  server.on("/notify", HTTP_GET, handleGetNotify);
  server.on("/notify", HTTP_POST, handlePostNotify);
  server.on("/notify/test", HTTP_POST, handleNotifyTest);
  server.on("/notify/summary", HTTP_POST, handleNotifySummary);
  server.begin();

  restartExtractorCycle();
}

void loop() {
  ArduinoOTA.handle();
  server.handleClient();

  updateSensorPower();
  if (sensorPower == SENSOR_PWR_READY && millis() - lastReadAt >= SENSOR_INTERVAL_MS) {
    lastReadAt = millis();
    readSensor();
  }

  updateFloat();
  updateNotify();
  updateStats();
  updateSummaries();
  updateExtractor();
  updateDiscovery();
  updateHistory();
}
