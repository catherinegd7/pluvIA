#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <WiFiClientSecure.h>
#include <ESP8266HTTPClient.h>
#include <DHT.h>
#include <Servo.h>
#include <time.h>

#include "secretos.h" // WIFI_SSID, WIFI_PASSWORD, SUPABASE_BASE_URL, SUPABASE_KEY

// ==========================================
// 1. PINES (NodeMCU ESP8266)
// ==========================================
constexpr uint8_t PIN_LED          = 16; // D0 (GPIO16) - LED indicador
constexpr uint8_t PIN_SERVO_ARRIBA = 4;  // D2 (GPIO4)  - Trampilla
constexpr uint8_t PIN_SERVO_ABAJO  = 0;  // D3 (GPIO0)  - Empujador  (ver nota en setup)
constexpr uint8_t PIN_LUZ          = A0; // A0          - LDR
constexpr uint8_t PIN_DHT          = 14; // D5 (GPIO14) - DHT11
constexpr uint8_t PIN_TRIG         = 12; // D6 (GPIO12) - HC-SR04 trigger
constexpr uint8_t PIN_ECHO         = 13; // D7 (GPIO13) - HC-SR04 echo

// ==========================================
// 2. PARÁMETROS (COLADERA 1)
// ==========================================
// Maqueta chica: vacía el sensor marca ~3.2 cm y con basura ~2 cm
constexpr float UMBRAL_OBSTRUCCION_CM = 2.6f;

constexpr int ANGULO_ARRIBA_INICIAL = 38;
constexpr int ANGULO_ARRIBA_ACTIVO  = 0;
constexpr int ANGULO_ABAJO_INICIAL  = 0;
constexpr int ANGULO_ABAJO_ACTIVO   = 150;
// Cuánto se queda el servo de abajo en cada posición. Menos = más rápido (no bajar de ~200 o no alcanza a llegar)
constexpr unsigned long TIEMPO_EMPUJE_MS = 450; // 150° de recorrido necesita un poco más de tiempo

// El LDR se calibra solo: el 0 % y el 100 % son la lectura más oscura y más clara que ha visto desde que prendió.
// Necesita al menos LDR_RANGO_MINIMO puntos de diferencia; si no, la lectura se marca como inválida.
constexpr int LDR_RANGO_MINIMO    = 3;
constexpr int UMBRAL_LUZ_NOCTURNA = 40; // %

// Después de limpiar, no vuelve a limpiar hasta que la distancia suba arriba de UMBRAL + MARGEN_REARME_CM
// (o sea, que la rejilla de verdad quedó libre). Si sigue tapada, reintenta cada REINTENTO_LIMPIEZA_MS.
constexpr float MARGEN_REARME_CM = 0.5f;
constexpr unsigned long REINTENTO_LIMPIEZA_MS = 120000; // 2 min

// ==========================================
// 3. IDs EN SUPABASE (revisados en la base)
// ==========================================
const int ID_SENSOR_ULT   = 1; // SEN-ULT-01
const int ID_SENSOR_DHT   = 2; // SEN-DHT-01
const int ID_SENSOR_LDR   = 4; // SEN-LDR-01
const int ID_ACTUADOR_SRV = 1; // ACT-SERVO-01
const int ID_ACTUADOR_LED = 2; // ACT-LED-01

const int ID_VAR_DISTANCIA   = 1; // Distancia Basura
const int ID_VAR_TEMPERATURA = 2; // Temperatura
const int ID_VAR_HUMEDAD     = 3; // Humedad
const int ID_VAR_LUZ         = 5; // Intensidad Luz   (antes estaba en 4 = Presencia Peatón)

constexpr unsigned long TIMEOUT_ECHO_US    = 30000;
constexpr unsigned long INTERVALO_ENVIO_MS = 8000;
constexpr unsigned long TIMEOUT_WIFI_MS    = 20000;

HTTPClient http;
WiFiClientSecure wClient;
// No sabemos con certeza si el sensor es DHT11 o DHT22: el código prueba ambos y se queda con el que da valores lógicos.
DHT dht11(PIN_DHT, DHT11);
DHT dht22(PIN_DHT, DHT22);
DHT* dht = &dht22;
bool dhtElegido = false;
Servo servoArriba;
Servo servoAbajo;

unsigned long ultimoEnvio = 0;
unsigned long ultimaLimpieza = 0;
bool limpiezaRearmada = true; // true = la próxima obstrucción sí dispara limpieza
bool ledEncendidoEnWeb = false;
int ldrMinVisto = 1023;
int ldrMaxVisto = 0;

// ==========================================
// 4. WI-FI Y HORA
// ==========================================
bool conectarWiFi() {
  if (WiFi.status() == WL_CONNECTED) return true;
  Serial.printf("Conectando a WiFi \"%s\"", WIFI_SSID);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  const unsigned long inicio = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - inicio < TIMEOUT_WIFI_MS) {
    delay(500);
    Serial.print(".");
  }
  if (WiFi.status() == WL_CONNECTED) {
    Serial.println("\nWiFi conectado. IP: " + WiFi.localIP().toString());
    return true;
  }
  Serial.println("\nNo se pudo conectar. Se reintenta en el siguiente ciclo.");
  return false;
}

// Fecha/hora UTC en formato ISO para Supabase ("" si todavía no hay hora de internet)
String fechaUTC() {
  time_t ahora = time(nullptr);
  if (ahora < 1700000000) return "";
  char buf[25];
  strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%S", gmtime(&ahora));
  return String(buf);
}

// ==========================================
// 5. FUNCIONES REST PARA SUPABASE
// ==========================================
// Hace la petición y, si se pide, devuelve el id de la fila creada (o -1).
int peticion(const char* metodo, const String& ruta, const String& json, const char* campoId = nullptr) {
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("   [SUPABASE] Sin WiFi, no se envía");
    return -1;
  }
  http.begin(wClient, String(SUPABASE_BASE_URL) + ruta);
  http.setTimeout(8000);
  http.addHeader("Content-Type", "application/json");
  http.addHeader("apikey", SUPABASE_KEY);
  http.addHeader("Authorization", String("Bearer ") + SUPABASE_KEY);
  http.addHeader("Prefer", campoId ? "return=representation" : "return=minimal");

  const int code = http.sendRequest(metodo, json);
  int id = -1;
  if (code > 0) {
    if (campoId) {
      const String resp = http.getString();
      const String clave = String("\"") + campoId + "\":";
      const int i = resp.indexOf(clave);
      if (i >= 0) id = resp.substring(i + clave.length()).toInt();
    }
    Serial.printf("   [SUPABASE] %s %s -> HTTP %d\n", metodo, ruta.c_str(), code);
  } else {
    Serial.printf("   [SUPABASE] %s %s -> Error: %s\n", metodo, ruta.c_str(), http.errorToString(code).c_str());
  }
  http.end();
  if (code < 200 || code >= 300) return -1;
  return campoId ? id : 0;
}

// Devuelve el id_medicion creado (o -1)
int insertarMedicion(float valor, const char* calidad, int idSensor, int idTipoVar) {
  const String json = "{\"valor\":" + String(valor, 1) +
                      ",\"calidad_dato\":\"" + calidad + "\"" +
                      ",\"id_sensor\":" + idSensor +
                      ",\"id_tipo_variable\":" + idTipoVar + "}";
  return peticion("POST", "/Medicion?select=id_medicion", json, "id_medicion");
}

void cambiarActuador(int idActuador, const char* estado) {
  peticion("PATCH", "/Actuador?id_actuador=eq." + String(idActuador), String("{\"estado_actual\":\"") + estado + "\"}");
}

void registrarLimpieza(float distanciaCm, int idMedicion, const String& inicio, const String& fin) {
  // 1. Alerta crítica, ligada a la lectura que la disparó
  String alerta = "{\"tipo_alerta\":\"obstruccion_critica\",\"nivel_prioridad\":\"alta\",\"estado_alerta\":\"resuelta\""
                  ",\"descripcion\":\"Obstrucción crítica: " + String(distanciaCm, 1) + " cm <= umbral de " + String(UMBRAL_OBSTRUCCION_CM, 1) + " cm.\"";
  if (idMedicion > 0) alerta += ",\"id_medicion\":" + String(idMedicion);
  if (inicio.length()) alerta += ",\"fecha_hora\":\"" + inicio + "\"";
  alerta += "}";
  const int idAlerta = peticion("POST", "/Alerta?select=id_alerta", alerta, "id_alerta");

  // 2. Acción de limpieza, ligada a la alerta y con su duración
  String accion = "{\"resultado\":\"exitosa\",\"id_actuador\":" + String(ID_ACTUADOR_SRV);
  if (idAlerta > 0) accion += ",\"id_alerta\":" + String(idAlerta);
  if (inicio.length()) accion += ",\"fecha_inicio\":\"" + inicio + "\"";
  if (fin.length()) accion += ",\"fecha_fin\":\"" + fin + "\"";
  accion += "}";
  peticion("POST", "/AccionLimpieza", accion);
}

// ==========================================
// 6. LIMPIEZA
// ==========================================
void ejecutarLimpieza(float distanciaCm, int idMedicion) {
  Serial.println("   [ACTUADORES] Obstrucción crítica -> iniciando limpieza");
  cambiarActuador(ID_ACTUADOR_SRV, "Activo"); // la página muestra "Rastrillo en movimiento"
  const String inicio = fechaUTC();

  // 1. Servo de arriba: abre la trampilla y la vuelve a cerrar
  servoArriba.write(ANGULO_ARRIBA_ACTIVO);
  delay(1000);
  servoArriba.write(ANGULO_ARRIBA_INICIAL);
  delay(500); // espera a que termine de cerrar antes de mover el de abajo

  // 2. Servo de abajo: empujón rápido y regreso
  servoAbajo.write(ANGULO_ABAJO_ACTIVO);
  delay(TIEMPO_EMPUJE_MS);
  servoAbajo.write(ANGULO_ABAJO_INICIAL);
  delay(TIEMPO_EMPUJE_MS);

  const String fin = fechaUTC();
  Serial.println("   [ACTUADORES] Limpieza terminada");
  cambiarActuador(ID_ACTUADOR_SRV, "Inactivo");
  registrarLimpieza(distanciaCm, idMedicion, inicio, fin);
  ultimaLimpieza = millis();
  limpiezaRearmada = false;
}

// ==========================================
// 7. DHT: ELEGIR MODELO
// ==========================================
bool valoresLogicos(float t, float h) {
  return !isnan(t) && !isnan(h) && t >= 5 && t <= 45 && h >= 10 && h <= 100;
}

// Prueba DHT22 y DHT11 y se queda con el que da temperatura y humedad lógicas
void elegirDHT() {
  DHT* opciones[] = {&dht22, &dht11};
  const char* nombres[] = {"DHT22", "DHT11"};
  for (int i = 0; i < 2; i++) {
    delay(2100); // el DHT necesita ~2 s entre lecturas
    const float t = opciones[i]->readTemperature(false, true);
    const float h = opciones[i]->readHumidity();
    Serial.printf(" * Probando %s: %.1f C, %.1f %%\n", nombres[i], t, h);
    if (valoresLogicos(t, h)) {
      dht = opciones[i];
      dhtElegido = true;
      Serial.printf(" * Sensor de temperatura detectado como %s\n", nombres[i]);
      return;
    }
  }
  Serial.println(" * No se pudo identificar el DHT (revisar cables). Se reintenta luego.");
}

// ==========================================
// 8. SETUP Y LOOP
// ==========================================
void setup() {
  Serial.begin(115200);
  delay(500);

  pinMode(PIN_LED, OUTPUT);
  digitalWrite(PIN_LED, LOW);
  pinMode(PIN_TRIG, OUTPUT);
  digitalWrite(PIN_TRIG, LOW);
  pinMode(PIN_ECHO, INPUT);

  // Nota: D3 (GPIO0) debe estar en ALTO al arrancar. Si la placa no arranca con el servo
  // conectado ahí, muevan ese servo a D1 (GPIO5) y cambien PIN_SERVO_ABAJO a 5.
  servoArriba.attach(PIN_SERVO_ARRIBA, 500, 2500);
  servoAbajo.attach(PIN_SERVO_ABAJO, 500, 2500);
  servoArriba.write(ANGULO_ARRIBA_INICIAL);
  servoAbajo.write(ANGULO_ABAJO_INICIAL);

  dht11.begin();
  dht22.begin();
  elegirDHT();

  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.persistent(false);
  conectarWiFi();

  wClient.setInsecure();
  configTime(0, 0, "pool.ntp.org", "time.google.com"); // hora UTC para fecha_inicio/fecha_fin
}

void procesarCiclo() {
  // 1. Lecturas
  const int luzRaw = analogRead(PIN_LUZ);
  ldrMinVisto = min(ldrMinVisto, luzRaw);
  ldrMaxVisto = max(ldrMaxVisto, luzRaw);
  const bool ldrOk = ldrMaxVisto - ldrMinVisto >= LDR_RANGO_MINIMO; // ya vio luz y oscuridad
  const float luz = ldrOk ? constrain(map(luzRaw, ldrMinVisto, ldrMaxVisto, 0, 100), 0, 100) : 0;
  if (!dhtElegido) elegirDHT();
  const float humedad = dht->readHumidity();
  const float temperatura = dht->readTemperature();
  const unsigned long eco = medirEco();
  const float distanciaCm = (eco == 0) ? -1.0f : (eco * 0.0343f / 2.0f);

  Serial.println("\n------------------------------------------");
  Serial.printf(" * Luz (LDR)    : %.0f %% (ADC crudo %d, visto %d-%d)%s\n", luz, luzRaw, ldrMinVisto, ldrMaxVisto,
                ldrOk ? "" : "  <- tapen el LDR y luego pónganle luz para calibrarlo");
  if (isnan(temperatura) || isnan(humedad)) Serial.println(" * DHT11        : sin lectura");
  else Serial.printf(" * Temperatura  : %.1f C | Humedad: %.1f %%\n", temperatura, humedad);
  if (distanciaCm < 0) Serial.println(" * Distancia    : sin eco");
  else Serial.printf(" * Distancia    : %.1f cm (umbral %.1f)\n", distanciaCm, UMBRAL_OBSTRUCCION_CM);

  // 2. Envío (si se perdió el WiFi, se intenta reconectar antes)
  conectarWiFi();
  int idMedDistancia = -1;
  // Basura muy pegada al sensor (menos de 2 cm) también se guarda: es justo la lectura que dispara la alerta
  if (distanciaCm > 0.5f && distanciaCm <= 400.0f) {
    idMedDistancia = insertarMedicion(distanciaCm, "valida", ID_SENSOR_ULT, ID_VAR_DISTANCIA);
  }
  if (!isnan(temperatura) && !isnan(humedad)) {
    // Valores ilógicos se guardan como inválidos (la página los excluye de los indicadores)
    const bool dhtOk = valoresLogicos(temperatura, humedad);
    if (!dhtOk) dhtElegido = false; // vuelve a probar el modelo en el siguiente ciclo
    insertarMedicion(temperatura, dhtOk ? "valida" : "fuera_de_rango", ID_SENSOR_DHT, ID_VAR_TEMPERATURA);
    insertarMedicion(humedad, dhtOk ? "valida" : "fuera_de_rango", ID_SENSOR_DHT, ID_VAR_HUMEDAD);
  }
  insertarMedicion(luz, ldrOk ? "valida" : "fuera_de_rango", ID_SENSOR_LDR, ID_VAR_LUZ);

  // 3. Actuadores
  const bool critica = distanciaCm > 0 && distanciaCm <= UMBRAL_OBSTRUCCION_CM;
  const bool ledEncendido = critica || (ldrOk && luz < UMBRAL_LUZ_NOCTURNA);
  digitalWrite(PIN_LED, ledEncendido ? HIGH : LOW);
  if (ledEncendido != ledEncendidoEnWeb) { // solo avisa a la página cuando cambia
    cambiarActuador(ID_ACTUADOR_LED, ledEncendido ? "Encendido" : "Apagado");
    ledEncendidoEnWeb = ledEncendido;
  }

  if (distanciaCm > UMBRAL_OBSTRUCCION_CM + MARGEN_REARME_CM) limpiezaRearmada = true; // la rejilla quedó libre

  if (critica && (limpiezaRearmada || millis() - ultimaLimpieza >= REINTENTO_LIMPIEZA_MS)) {
    ejecutarLimpieza(distanciaCm, idMedDistancia);
  } else {
    servoArriba.write(ANGULO_ARRIBA_INICIAL);
    servoAbajo.write(ANGULO_ABAJO_INICIAL);
  }
}

unsigned long medirEco() {
  digitalWrite(PIN_TRIG, LOW);
  delayMicroseconds(2);
  digitalWrite(PIN_TRIG, HIGH);
  delayMicroseconds(10);
  digitalWrite(PIN_TRIG, LOW);
  return pulseIn(PIN_ECHO, HIGH, TIMEOUT_ECHO_US);
}

void loop() {
  if (millis() - ultimoEnvio >= INTERVALO_ENVIO_MS) {
    ultimoEnvio = millis();
    procesarCiclo();
  }
}
