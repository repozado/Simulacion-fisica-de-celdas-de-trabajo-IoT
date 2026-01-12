/* * PROYECTO: SIMULADOR DE CELDAS - CORRECCIÓN MATEMÁTICA
   - Meta Acumulada: SIEMPRE múltiplos de 30 (30, 60, 90...)
   - Prod. Global/Hora: Se reinicia cada 30s
*/

#include <WiFi.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>

// --- CONFIGURACIÓN WIFI ACTUALIZADA ---
const char* ssid = "ddd";       // Red WiFi
const char* password = "12345678"; // Contraseña

// --- CONFIGURACIÓN MQTT ---
const char* hivemq_server = "broker.hivemq.com";
const int hivemq_port = 1883;
const char* hivemq_client_id = "ESP32_Fact_Final_FixMath";

const char* tb_server = "mqtt.thingsboard.cloud";
const int tb_port = 1883;
const char* tb_token = "FN2njYMnhyWjiLNo8JLk";
const char* tb_client_id = "ESP32_Fact_Final_FixMath";

// --- HARDWARE ---
const int CELLS = 3;
const int btnPins[CELLS] = {32, 33, 23};
const int trigPins[CELLS] = {16, 18, 21};
const int echoPins[CELLS] = {17, 19, 22};
// CUIDADO: Los pines 2, 12 y 15 pueden bloquear la subida si tienen LEDs conectados
const int rgbR[CELLS] = {25, 14, 4};
const int rgbG[CELLS] = {26, 12, 2};
const int rgbB[CELLS] = {27, 13, 15};

enum CellState { IDLE = 0, RUNNING = 1, PAUSED = 2, FAULT = 3 };
const char* cellStateStr[4] = {"IDLE", "RUNNING", "PAUSED", "FAULT"};
CellState cellState[CELLS];

// --- VARIABLES ---
int staffing[CELLS] = {1, 1, 1};
int meta_por_hora_total = 30; 
float tiempo_ciclo_cell[CELLS] = {2.0, 2.0, 2.0};

unsigned long prod_total_turno[CELLS] = {0, 0, 0}; 
unsigned long prod_actual_hora[CELLS] = {0, 0, 0}; 

unsigned long shift_prod_time_ms[CELLS] = {0, 0, 0};
unsigned long lastDetectionMs[CELLS] = {0, 0, 0};
bool was_detected[CELLS] = {false, false, false}; 

unsigned long lastTelemMs = 0;
const unsigned long TELEMETRY_INTERVAL = 1000; 

unsigned long lastShiftStartMs = 0;
int currentShiftNumber = 1;
const unsigned long SHIFT_DURATION_MS = 240000; 
const unsigned long VIRTUAL_HOUR_DURATION = 30000; 
int current_virtual_hour_index = 1; 

int lastButtonState[CELLS] = {HIGH, HIGH, HIGH};
unsigned long lastDebounceTime[CELLS] = {0, 0, 0};
const unsigned long debounceDelay = 50;

WiFiClient espClient1;
WiFiClient espClient2;
PubSubClient clientHiveMQ(espClient1);
PubSubClient clientThingsBoard(espClient2);
const bool isAnode = false; 

// ... Funciones auxiliares ...
void writeRGB(int i, int r, int g, int b) {
  int chR = (i * 3) + 0; int chG = (i * 3) + 1; int chB = (i * 3) + 2;
  #if defined(ESP_ARDUINO_VERSION_MAJOR) && ESP_ARDUINO_VERSION_MAJOR >= 3
    ledcWrite(rgbR[i], isAnode ? 255 - r : r); ledcWrite(rgbG[i], isAnode ? 255 - g : g); ledcWrite(rgbB[i], isAnode ? 255 - b : b);
  #else
    ledcWrite(chR, isAnode ? 255 - r : r); ledcWrite(chG, isAnode ? 255 - g : g); ledcWrite(chB, isAnode ? 255 - b : b);
  #endif
}

void updateColor(int i) {
  switch (cellState[i]) {
    case IDLE:    writeRGB(i, 0, 0, 255);     break; 
    case RUNNING: writeRGB(i, 0, 255, 0);     break; 
    case PAUSED:  writeRGB(i, 255, 255, 0);   break; 
    case FAULT:   writeRGB(i, 255, 0, 0);     break; 
  }
}

float readDist(int trig, int echo) {
  digitalWrite(trig, LOW); delayMicroseconds(2);
  digitalWrite(trig, HIGH); delayMicroseconds(10);
  digitalWrite(trig, LOW);
  long dur = pulseIn(echo, HIGH, 30000);
  if (dur == 0) return 999.0;
  return (dur / 2.0) * 0.0343;
}

// --- LÓGICA DE TELEMETRÍA ---
void buildTelemetryJson(StaticJsonDocument<2048>& doc) {
  unsigned long now = millis();
  unsigned long elapsed = now - lastShiftStartMs;
  
  // Calcular Hora Virtual Entera (1, 2, 3... 8)
  int calculated_hour = (elapsed / VIRTUAL_HOUR_DURATION) + 1;
  if (calculated_hour > 8) calculated_hour = 8;

  // Reset de contadores parciales al cambiar de hora
  if (calculated_hour > current_virtual_hour_index) {
    for(int i=0; i<CELLS; i++) prod_actual_hora[i] = 0; 
    current_virtual_hour_index = calculated_hour;
  }

  // Horas para visualización (decimal)
  float virtual_hours_exact = (float)elapsed / (float)VIRTUAL_HOUR_DURATION;
  if(virtual_hours_exact > 8.0) virtual_hours_exact = 8.0;

  doc["current_shift"] = currentShiftNumber;
  doc["virtual_hour_int"] = current_virtual_hour_index;
  doc["virtual_hours_exact"] = virtual_hours_exact;

  int global_prod_hora_actual = 0;
  int global_real_acumulado = 0;
  int global_staffing = 0;

  for (int i = 0; i < CELLS; i++) {
    String p = "c" + String(i) + "_";
    
    doc[p + "id"] = i + 1;
    doc[p + "estado"] = cellStateStr[cellState[i]];
    doc[p + "staffing"] = staffing[i];
    doc[p + "unid_ok_turno"] = prod_total_turno[i];
    doc[p + "velocidad_hora"] = prod_actual_hora[i]; 

    float util_pct = 0;
    if (elapsed > 0) util_pct = (float)shift_prod_time_ms[i] / (float)elapsed * 100.0;
    doc[p + "utilizacion_pct"] = util_pct;

    float prog = 0;
    if (cellState[i] == RUNNING) {
      prog = (float)(now - lastDetectionMs[i]) / (tiempo_ciclo_cell[i] * 1000.0) * 100.0;
      if (prog > 100) prog = 100; if (prog < 0) prog = 0;
    }
    doc[p + "progreso_pieza"] = prog;

    global_prod_hora_actual += prod_actual_hora[i];
    global_real_acumulado += prod_total_turno[i];
    global_staffing += staffing[i];
  }

  // KPI Meta Acumulada
  int meta_acc = current_virtual_hour_index * meta_por_hora_total;

  doc["kpi_meta_hora"] = meta_por_hora_total;     
  doc["kpi_prod_hora"] = global_prod_hora_actual;
  doc["kpi_meta_acc"] = meta_acc;                 
  doc["kpi_real_acc"] = global_real_acumulado;    
  doc["kpi_staffing"] = global_staffing;
  
  float cumplimiento = 0;
  if (meta_acc > 0) {
    cumplimiento = ((float)global_real_acumulado / (float)meta_acc) * 100.0;
  }
  doc["kpi_cumplimiento"] = cumplimiento;
}

void sendTelemetry() {
  StaticJsonDocument<2048> doc;
  buildTelemetryJson(doc);
  char buf[2048];
  serializeJson(doc, buf);
  if (clientHiveMQ.connected()) clientHiveMQ.publish("v1/devices/me/telemetry", buf);
  if (clientThingsBoard.connected()) clientThingsBoard.publish("v1/devices/me/telemetry", buf);
}

void reconnect(PubSubClient &client, const char* id, const char* user, const char* pass) {
  if (!client.connected()) {
    if (client.connect(id, user, pass)) client.subscribe("v1/devices/me/rpc/request/+");
  }
}

void setup() {
  Serial.begin(115200);
  
  // Configuración de pines
  for (int i = 0; i < CELLS; i++) {
    pinMode(btnPins[i], INPUT_PULLUP);
    pinMode(trigPins[i], OUTPUT); pinMode(echoPins[i], INPUT);
    
    // Configuración LEDC
    int chR = i*3, chG = i*3+1, chB = i*3+2;
    #if defined(ESP_ARDUINO_VERSION_MAJOR) && ESP_ARDUINO_VERSION_MAJOR >= 3
      ledcAttachChannel(rgbR[i], 5000, 8, chR); ledcAttachChannel(rgbG[i], 5000, 8, chG); ledcAttachChannel(rgbB[i], 5000, 8, chB);
    #else
      ledcSetup(chR, 5000, 8); ledcSetup(chG, 5000, 8); ledcSetup(chB, 5000, 8);
      ledcAttachPin(rgbR[i], chR); ledcAttachPin(rgbG[i], chG); ledcAttachPin(rgbB[i], chB);
    #endif
    cellState[i] = IDLE; updateColor(i); lastDetectionMs[i] = millis();
  }
  
  // Conexión WiFi con las nuevas credenciales
  Serial.print("Conectando a WiFi: ");
  Serial.println(ssid);
  WiFi.begin(ssid, password);
  
  // Esperar conexión
  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
    Serial.print(".");
  }
  Serial.println("\nWiFi conectado!");
  Serial.print("IP: "); Serial.println(WiFi.localIP());

  clientHiveMQ.setServer(hivemq_server, hivemq_port); clientHiveMQ.setBufferSize(2048);
  clientThingsBoard.setServer(tb_server, tb_port); clientThingsBoard.setBufferSize(2048);
  lastShiftStartMs = millis();
}

void loop() {
  if (!clientHiveMQ.connected()) reconnect(clientHiveMQ, hivemq_client_id, NULL, NULL);
  if (!clientThingsBoard.connected()) reconnect(clientThingsBoard, tb_client_id, tb_token, NULL);
  clientHiveMQ.loop(); clientThingsBoard.loop();

  unsigned long now = millis();

  // RESET DE TURNO
  if (now - lastShiftStartMs >= SHIFT_DURATION_MS) {
    StaticJsonDocument<2048> doc; 
    doc["event"] = "shift_end";
    doc["shift_number"] = currentShiftNumber;
    buildTelemetryJson(doc); 
    char buf[2048]; serializeJson(doc, buf);
    clientHiveMQ.publish("v1/devices/me/telemetry", buf);
    clientThingsBoard.publish("v1/devices/me/telemetry", buf);
    
    for (int i = 0; i < CELLS; i++) { 
        prod_total_turno[i] = 0; prod_actual_hora[i] = 0; shift_prod_time_ms[i] = 0; 
    }
    currentShiftNumber++; current_virtual_hour_index = 1; lastShiftStartMs = now;
    Serial.println("=== RESET ===");
  }

  // BOTONES
  for (int i = 0; i < CELLS; i++) {
    int reading = digitalRead(btnPins[i]);
    if (reading != lastButtonState[i]) lastDebounceTime[i] = now;
    if ((now - lastDebounceTime[i]) > debounceDelay) {
      static int buttonState[CELLS] = {HIGH, HIGH, HIGH};
      if (reading != buttonState[i]) {
        buttonState[i] = reading;
        if (buttonState[i] == LOW) {
          if(cellState[i] == IDLE) cellState[i] = RUNNING;
          else if(cellState[i] == RUNNING) cellState[i] = PAUSED;
          else if(cellState[i] == PAUSED) cellState[i] = FAULT;
          else cellState[i] = IDLE;
          updateColor(i); sendTelemetry();
        }
      }
    }
    lastButtonState[i] = reading;
  }

  // SENSORES
  for (int i = 0; i < CELLS; i++) {
    if (cellState[i] == RUNNING) {
      float d = readDist(trigPins[i], echoPins[i]);
      bool sensed = (d < 5.0 && d > 0.1);
      if (sensed && !was_detected[i]) {
        if (now - lastDetectionMs[i] > (tiempo_ciclo_cell[i] * 1000)) {
          prod_total_turno[i]++; prod_actual_hora[i]++;
          shift_prod_time_ms[i] += (unsigned long)(tiempo_ciclo_cell[i] * 1000);
          lastDetectionMs[i] = now;
          sendTelemetry();
        }
      }
      was_detected[i] = sensed;
    }
  }

  if (now - lastTelemMs > TELEMETRY_INTERVAL) {
    sendTelemetry(); lastTelemMs = now;
  }
}