/*
 * ============================================================================
 *  ESP32 FreeRTOS Monitor
 *  MPU6050 (I2C) + GPS (UART) + Servo (PWM) + WiFi/MQTT status + Fault handling
 * ============================================================================
 *  Wokwi libraries.txt : TinyGPSPlus, PubSubClient      (Arduino core 3.x)
 *
 *  Wiring
 *    MPU6050 : SDA = GPIO21, SCL = GPIO22
 *    GPS     : GPS TX -> GPIO16 (RX2), GPS RX -> GPIO17 (TX2)
 *    Servo   : signal = GPIO25
 *
 *  Architecture (read top to bottom)
 *    1. Config           pins, limits, timeouts, log switches
 *    2. Types            fault bits, states, data records
 *    3. Shared status    ONE record, protected by a mutex
 *    4. IMU driver       MPU6050 registers
 *    5. Servo driver     50 Hz PWM
 *    6. Task 1  Sensor   prio 3, 100 Hz : IMU + GPS, sensor faults
 *    7. Task 2  Control  prio 2,  50 Hz : task supervision, tilt, state machine, servo
 *    8. Task 3  Comms    prio 1          : WiFi, MQTT status, serial logs
 *    9. setup() / loop()
 *
 *  FreeRTOS tools used : 3 tasks (priorities, core pinning), vTaskDelayUntil,
 *                        mutex (shared status), queue (fault events),
 *                        task watchdog, heartbeat supervision
 * ============================================================================
 */
#include <Arduino.h>
#include <Wire.h>
#include <WiFi.h>
#include <PubSubClient.h>
#include <TinyGPS++.h>
#include <esp_task_wdt.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>
#include <freertos/queue.h>

// ============================================================================
// 1. CONFIG
// ============================================================================

// ---- Pins ----
#define PIN_SDA     21
#define PIN_SCL     22
#define PIN_GPS_RX  16   // ESP32 RX2 <- GPS TX
#define PIN_GPS_TX  17   // ESP32 TX2 -> GPS RX
#define PIN_SERVO   25   // GPIO34 is input-only and cannot drive PWM

// ---- IMU ----
#define MPU_ADDR          0x68
#define ACCEL_LIMIT_G     3.9f    // sensor set to +-4 g, near saturation
#define GYRO_LIMIT_DPS    490.0f  // sensor set to +-500 dps
#define TILT_LIMIT_DEG    45.0f
#define IMU_FROZEN_CHECK  0       // 0 in Wokwi (simulated sensor has no noise), 1 on real hardware

// ---- GPS ----
#define GPS_TIMEOUT_MS    3000    // no bytes for this long -> GPS timeout fault
#define GPS_FIX_MAX_AGE   5000    // older fix counts as "no fix"

// ---- Servo ----
#define SWEEP_STEP_DEG        0.5f   // degrees per 20 ms control cycle
#define SERVO_HOLD_IN_SAFE    1      // 1 = servo stops in SAFE (visible fault response), 0 = keeps sweeping
#define SERVO_US_MIN          544.0f
#define SERVO_US_MAX          2400.0f

// ---- Supervision ----
#define INIT_SETTLE_MS         2000   // time in INIT before the first RUN
#define RECOVERY_MS            3000   // fault-free time needed to leave SAFE
#define HB_TIMEOUT_SENSOR_MS   300
#define HB_TIMEOUT_COMMS_MS    20000  // long: a network connect can block for seconds

// ---- WiFi / MQTT ----
#define WIFI_SSID     "Wokwi-GUEST"
#define WIFI_PASS     ""
#define WIFI_CHANNEL  6
#define MQTT_HOST     "broker.hivemq.com"   // public test broker (no account, anyone can read the topic)
#define MQTT_PORT     1883
#define MQTT_TOPIC    "robomanthan/lavitra-esp32/status"
#define REPORT_PERIOD_MS  100               // MQTT publish every 100 ms (10 per second)

// ---- Serial Monitor log switches (1 = print, 0 = silent) ----
#define LOG_IMU      1    // [IMU]   accel, gyro, roll, pitch
#define LOG_GPS      1    // [GPS]   fix, position, satellites, speed
#define LOG_SERVO    1    // [SERVO] angle
#define LOG_RTOS     1    // [RTOS]  per-task priority, core, loop rate, free stack
#define LOG_JSON     0    // [JSON]  the full status message sent over MQTT
#define LOG_PERIOD_MS 1000   // how often the lines above are printed
// [FAULT] lines are always printed, the moment the fault word changes.

// ============================================================================
// 2. TYPES, FAULTS AND STATES
// ============================================================================
namespace app {   // see note in section 9

// ---- Faults: one bit each ----
enum FaultBit : uint32_t {
  F_IMU_COMM    = 1u << 0,  // I2C failure or frozen data
  F_IMU_RANGE   = 1u << 1,  // sensor saturated / out of range
  F_GPS_TIMEOUT = 1u << 2,  // no NMEA bytes received
  F_GPS_NOFIX   = 1u << 3,  // NMEA arriving but no valid fix
  F_TILT        = 1u << 4,  // tilt above limit
  F_WIFI        = 1u << 5,  // WiFi link down
  F_TASK_STALL  = 1u << 6   // a task stopped running
};
// Critical faults send the system to SAFE; the others only cause DEGRADED.
static const uint32_t CRITICAL_MASK = F_IMU_COMM | F_IMU_RANGE | F_TILT | F_TASK_STALL;

// ---- System states ----
enum SysState : uint8_t { ST_INIT, ST_RUN, ST_DEGRADED, ST_SAFE };
inline const char* stateName(SysState s) {
  static const char* names[] = {"INIT", "RUN", "DEGRADED", "SAFE"};
  return names[s];
}

// ---- Tasks (index for heartbeat counters and log tables) ----
enum TaskId { T_SENSOR = 0, T_CONTROL, T_COMMS, T_COUNT };

// ---- Data records ----
struct ImuData   { float ax, ay, az, gx, gy, gz, tempC, roll, pitch; };
struct GpsData   { double lat, lng; float speedKmph; uint8_t sats; bool valid; };
struct ServoData { float angle; };

// The one record shared by all tasks (accessed only through section 3)
struct SystemStatus {
  ImuData   imu;
  GpsData   gps;
  ServoData servo;
  uint32_t  faults;          // active now
  uint32_t  faultHistory;    // every fault seen since boot
  SysState  state;
  uint32_t  heartbeat[T_COUNT];
  uint32_t  uptimeMs;
};

// Sent through the queue from Control (producer) to Comms (consumer, prints it)
struct FaultEvent { uint32_t timeMs, oldFaults, newFaults; SysState state; };

// ============================================================================
// 3. SHARED STATUS  (mutex-protected)
// ============================================================================
static SystemStatus      g_status;
static SemaphoreHandle_t g_mutex;
static QueueHandle_t     g_faultQueue;

// Run a short piece of code with the mutex held.
#define WITH_LOCK(code) do { xSemaphoreTake(g_mutex, portMAX_DELAY); code; xSemaphoreGive(g_mutex); } while (0)

void status_init() {
  g_mutex = xSemaphoreCreateMutex();
  g_faultQueue = xQueueCreate(8, sizeof(FaultEvent));
  memset(&g_status, 0, sizeof(g_status));
}

void status_setFault(uint32_t bit, bool active) {
  WITH_LOCK({
    if (active) { g_status.faults |= bit; g_status.faultHistory |= bit; }
    else        { g_status.faults &= ~bit; }
  });
}

void status_beat(TaskId id) {                 // "I am alive" + watchdog reset
  WITH_LOCK(g_status.heartbeat[id]++);
  if (id != T_COMMS) esp_task_wdt_reset();    // Comms is not on the task watchdog
}

SystemStatus status_snapshot() {              // safe copy to read from
  SystemStatus s;
  WITH_LOCK(s = g_status);
  s.uptimeMs = millis();
  return s;
}

void status_publishImu(const ImuData& d) { WITH_LOCK(g_status.imu = d); }
void status_publishGps(const GpsData& d) { WITH_LOCK(g_status.gps = d); }
void status_publishControl(SysState state, float servoAngle) {
  WITH_LOCK({ g_status.state = state; g_status.servo.angle = servoAngle; });
}

// ============================================================================
// 4. IMU DRIVER (MPU6050)
// ============================================================================
static bool mpuWrite(uint8_t reg, uint8_t val) {
  Wire.beginTransmission(MPU_ADDR);
  Wire.write(reg); Wire.write(val);
  return Wire.endTransmission() == 0;
}

bool imu_init() {
  return mpuWrite(0x6B, 0x00) &&   // wake up
         mpuWrite(0x1A, 0x03) &&   // low-pass filter ~44 Hz
         mpuWrite(0x1C, 0x08) &&   // accel +-4 g    (8192 LSB/g)
         mpuWrite(0x1B, 0x08);     // gyro +-500 dps (65.5 LSB/dps)
}

bool imu_readRaw(int16_t raw[7]) {            // order: ax ay az temp gx gy gz
  Wire.beginTransmission(MPU_ADDR);
  Wire.write(0x3B);
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom((uint8_t)MPU_ADDR, (uint8_t)14) != 14) return false;
  for (int i = 0; i < 7; i++) {
    uint8_t hi = Wire.read();
    uint8_t lo = Wire.read();
    raw[i] = (int16_t)((hi << 8) | lo);
  }
  return true;
}

ImuData imu_convert(const int16_t raw[7]) {   // raw -> g, deg/s, degrees, degC
  ImuData d;
  d.ax = raw[0] / 8192.0f; d.ay = raw[1] / 8192.0f; d.az = raw[2] / 8192.0f;
  d.tempC = raw[3] / 340.0f + 36.53f;
  d.gx = raw[4] / 65.5f;   d.gy = raw[5] / 65.5f;   d.gz = raw[6] / 65.5f;
  d.roll  = atan2f(d.ay, d.az) * 57.2958f;
  d.pitch = atan2f(-d.ax, sqrtf(d.ay * d.ay + d.az * d.az)) * 57.2958f;
  return d;
}

bool imu_outOfRange(const ImuData& d) {       // close to sensor saturation?
  return fabsf(d.ax) > ACCEL_LIMIT_G || fabsf(d.ay) > ACCEL_LIMIT_G || fabsf(d.az) > ACCEL_LIMIT_G ||
         fabsf(d.gx) > GYRO_LIMIT_DPS || fabsf(d.gy) > GYRO_LIMIT_DPS || fabsf(d.gz) > GYRO_LIMIT_DPS;
}

// ============================================================================
// 5. SERVO DRIVER (50 Hz PWM)
// ============================================================================
void servo_init() {
  ledcAttach(PIN_SERVO, 50, 14);              // 50 Hz, 14-bit resolution (Arduino core 3.x)
}

void servo_write(float degrees) {             // 0..180
  degrees = constrain(degrees, 0.0f, 180.0f);
  float pulseUs = SERVO_US_MIN + degrees * (SERVO_US_MAX - SERVO_US_MIN) / 180.0f;
  ledcWrite(PIN_SERVO, (uint32_t)(pulseUs * 16384.0f / 20000.0f));   // 20 ms period
}

// ============================================================================
// 6. TASK 1 : SENSOR  (prio 3, 100 Hz)
//    Reads IMU and GPS, raises: IMU_COMM, IMU_RANGE, GPS_TIMEOUT, GPS_NOFIX
// ============================================================================
static TinyGPSPlus gps;

// ---- GPS ----
struct GpsWatch { uint32_t lastChars = 0; uint32_t lastByteMs = 0; };

static void gpsReadBytes(GpsWatch& w) {
  while (Serial2.available()) gps.encode(Serial2.read());
  if (gps.charsProcessed() != w.lastChars) { w.lastChars = gps.charsProcessed(); w.lastByteMs = millis(); }
}

static void gpsPublish(const GpsWatch& w) {
  bool valid = gps.location.isValid() && gps.location.age() < GPS_FIX_MAX_AGE;
  GpsData d = status_snapshot().gps;          // keep the last good position if there is no fix
  d.valid = valid;
  if (valid) { d.lat = gps.location.lat(); d.lng = gps.location.lng(); d.speedKmph = gps.speed.kmph(); }
  d.sats = gps.satellites.isValid() ? gps.satellites.value() : 0;
  status_publishGps(d);
  status_setFault(F_GPS_TIMEOUT, millis() - w.lastByteMs > GPS_TIMEOUT_MS);
  status_setFault(F_GPS_NOFIX, !valid);
}

// ---- IMU ----
struct ImuWatch { int16_t prev[7] = {0}; uint16_t sameCount = 0; uint8_t failCount = 0; uint32_t lastReinit = 0; };

static void imuUpdate(ImuWatch& w) {
  int16_t raw[7];
  if (imu_readRaw(raw)) {
    w.failCount = 0;
    // frozen data: identical frame 100 times in a row means a dead sensor or stuck bus
    w.sameCount = (memcmp(raw, w.prev, sizeof(raw)) == 0) ? w.sameCount + 1 : 0;
    memcpy(w.prev, raw, sizeof(raw));
    status_setFault(F_IMU_COMM, IMU_FROZEN_CHECK && w.sameCount >= 100);

    ImuData d = imu_convert(raw);
    status_setFault(F_IMU_RANGE, imu_outOfRange(d));
    status_publishImu(d);
  } else if (++w.failCount >= 3) {
    status_setFault(F_IMU_COMM, true);
    if (millis() - w.lastReinit > 1000) {     // recovery: re-init the bus once a second
      w.lastReinit = millis();
      Wire.end(); Wire.begin(PIN_SDA, PIN_SCL, 400000);
      if (imu_init()) w.failCount = 0;
    }
  }
}

static void taskSensor(void*) {
  esp_task_wdt_add(NULL);
  TickType_t last = xTaskGetTickCount();
  GpsWatch gpsW; gpsW.lastByteMs = millis();
  ImuWatch imuW;
  uint8_t gpsDivider = 0;

  for (;;) {
    gpsReadBytes(gpsW);
    if (++gpsDivider >= 10) { gpsDivider = 0; gpsPublish(gpsW); }   // GPS published at 10 Hz
    imuUpdate(imuW);                                                // IMU at 100 Hz

    status_beat(T_SENSOR);
    vTaskDelayUntil(&last, pdMS_TO_TICKS(10));
  }
}

// ============================================================================
// 7. TASK 2 : CONTROL / SUPERVISOR  (prio 2, 50 Hz)
//    Raises TILT and TASK_STALL, runs the state machine, drives the servo
// ============================================================================

// ---- 7a. Is any task stalled? (heartbeat counters must keep changing) ----
struct HeartbeatWatch {
  uint32_t lastCount[T_COUNT] = {0};
  uint32_t lastChangeMs[T_COUNT];
  HeartbeatWatch() { for (int i = 0; i < T_COUNT; i++) lastChangeMs[i] = millis(); }
};

static bool anyTaskStalled(HeartbeatWatch& w, const SystemStatus& s, uint32_t now) {
  const uint32_t timeoutMs[T_COUNT] = {HB_TIMEOUT_SENSOR_MS, 0, HB_TIMEOUT_COMMS_MS};
  bool stalled = false;
  for (int i = 0; i < T_COUNT; i++) {
    if (i == T_CONTROL) continue;             // this task is covered by the hardware watchdog
    if (s.heartbeat[i] != w.lastCount[i]) { w.lastCount[i] = s.heartbeat[i]; w.lastChangeMs[i] = now; }
    else if (now - w.lastChangeMs[i] > timeoutMs[i]) stalled = true;
  }
  return stalled;
}

// ---- 7b. State machine ----
//   INIT -> RUN <-> DEGRADED -> SAFE -> RUN   (SAFE ends after RECOVERY_MS without critical faults)
struct StateMachine { SysState state = ST_INIT; uint32_t cleanSince = 0; };

static void updateState(StateMachine& sm, uint32_t faults, uint32_t now, uint32_t startMs) {
  bool critical = (faults & CRITICAL_MASK) != 0;
  switch (sm.state) {
    case ST_INIT:
      if (now - startMs > INIT_SETTLE_MS && !critical) sm.state = ST_RUN;
      break;
    case ST_RUN:
    case ST_DEGRADED:
      if (critical) { sm.state = ST_SAFE; sm.cleanSince = 0; }
      else sm.state = faults ? ST_DEGRADED : ST_RUN;
      break;
    case ST_SAFE:
      if (critical) sm.cleanSince = 0;
      else {
        if (!sm.cleanSince) sm.cleanSince = now;
        if (now - sm.cleanSince > RECOVERY_MS) sm.state = ST_RUN;
      }
      break;
  }
}

// ---- 7c. Servo sweep 0..180..0 ----
struct Sweep { float angle = 0; float dir = 1; };

static void sweepStep(Sweep& sw) {
  sw.angle += sw.dir * SWEEP_STEP_DEG;
  if (sw.angle >= 180) { sw.angle = 180; sw.dir = -1; }
  if (sw.angle <= 0)   { sw.angle = 0;   sw.dir =  1; }
  servo_write(sw.angle);
}

static void taskControl(void*) {
  esp_task_wdt_add(NULL);
  TickType_t last = xTaskGetTickCount();
  HeartbeatWatch hb;
  StateMachine   sm;
  Sweep          sweep;
  uint32_t startMs = millis(), prevFaults = 0;

  for (;;) {
    uint32_t now = millis();
    SystemStatus s = status_snapshot();

    // detect supervision-level faults
    status_setFault(F_TASK_STALL, anyTaskStalled(hb, s, now));
    float tilt = fmaxf(fabsf(s.imu.roll), fabsf(s.imu.pitch));
    status_setFault(F_TILT, tilt > TILT_LIMIT_DEG);

    // decide the new state from the fresh fault word
    s = status_snapshot();
    updateState(sm, s.faults, now, startMs);

    // actuator: stop the servo in SAFE (if enabled), otherwise keep sweeping
    if (!(SERVO_HOLD_IN_SAFE && sm.state == ST_SAFE)) sweepStep(sweep);

    // report every change of the fault word through the queue (non-blocking)
    if (s.faults != prevFaults) {
      FaultEvent ev = { now, prevFaults, s.faults, sm.state };
      xQueueSend(g_faultQueue, &ev, 0);
      prevFaults = s.faults;
    }

    status_publishControl(sm.state, sweep.angle);
    status_beat(T_CONTROL);
    vTaskDelayUntil(&last, pdMS_TO_TICKS(20));
  }
}

// ============================================================================
// 8. TASK 3 : COMMS  (prio 1)
//    WiFi + MQTT status, and ALL Serial output (one printer = no mixed lines)
// ============================================================================
static TaskHandle_t hSensor, hControl, hComms;   // used for the [RTOS] stack report

static void buildJson(char* out, size_t size, const SystemStatus& s) {
  snprintf(out, size,
    "{\"t\":%lu,\"state\":\"%s\",\"faults\":%lu,\"hist\":%lu,"
    "\"acc\":[%.2f,%.2f,%.2f],\"gyro\":[%.1f,%.1f,%.1f],\"roll\":%.1f,\"pitch\":%.1f,\"temp\":%.1f,"
    "\"gps\":{\"valid\":%d,\"lat\":%.6f,\"lng\":%.6f,\"sats\":%u,\"kmph\":%.1f},"
    "\"servo\":{\"angle\":%.0f},\"hb\":[%lu,%lu,%lu]}",
    (unsigned long)s.uptimeMs, stateName(s.state), (unsigned long)s.faults, (unsigned long)s.faultHistory,
    s.imu.ax, s.imu.ay, s.imu.az, s.imu.gx, s.imu.gy, s.imu.gz, s.imu.roll, s.imu.pitch, s.imu.tempC,
    s.gps.valid, s.gps.lat, s.gps.lng, s.gps.sats, s.gps.speedKmph, s.servo.angle,
    (unsigned long)s.heartbeat[T_SENSOR], (unsigned long)s.heartbeat[T_CONTROL], (unsigned long)s.heartbeat[T_COMMS]);
}

// ---- Serial logs ----
static void printFaultEvents() {                // drain the queue filled by taskControl
  FaultEvent e;
  while (xQueueReceive(g_faultQueue, &e, 0) == pdTRUE)
    Serial.printf("[FAULT] t=%lu ms  0x%02lX -> 0x%02lX  state=%s\n", (unsigned long)e.timeMs,
                  (unsigned long)e.oldFaults, (unsigned long)e.newFaults, stateName(e.state));
}

static void printLogs(const SystemStatus& s, const char* json) {
  static uint32_t lastMs = 0, lastHb[T_COUNT] = {0};
  uint32_t now = millis();
  if (lastMs == 0) { lastMs = now; return; }
  if (now - lastMs < LOG_PERIOD_MS) return;
  float dt = (now - lastMs) / 1000.0f;
  lastMs = now;

#if LOG_IMU
  Serial.printf("[IMU]   acc[g] %.2f %.2f %.2f | gyro[dps] %.1f %.1f %.1f | roll %.1f pitch %.1f | temp %.1f C\n",
                s.imu.ax, s.imu.ay, s.imu.az, s.imu.gx, s.imu.gy, s.imu.gz, s.imu.roll, s.imu.pitch, s.imu.tempC);
#endif
#if LOG_GPS
  Serial.printf("[GPS]   fix=%s sats=%u lat=%.6f lng=%.6f speed=%.1f km/h\n",
                s.gps.valid ? "YES" : "NO", s.gps.sats, s.gps.lat, s.gps.lng, s.gps.speedKmph);
#endif
#if LOG_SERVO
  Serial.printf("[SERVO] angle=%.0f deg  state=%s\n", s.servo.angle, stateName(s.state));
#endif
#if LOG_RTOS
  static const char*    names[T_COUNT] = {"Sensor ", "Control", "Comms  "};
  static const int      prio[T_COUNT]  = {3, 2, 1};
  static const int      core[T_COUNT]  = {1, 1, 0};
  TaskHandle_t          h[T_COUNT]     = {hSensor, hControl, hComms};
  for (int i = 0; i < T_COUNT; i++)
    Serial.printf("[RTOS]  %s prio=%d core=%d rate=%.1f Hz  stack_free=%u B\n", names[i], prio[i], core[i],
                  (s.heartbeat[i] - lastHb[i]) / dt, (unsigned)uxTaskGetStackHighWaterMark(h[i]));
#endif
  for (int i = 0; i < T_COUNT; i++) lastHb[i] = s.heartbeat[i];
#if LOG_JSON
  Serial.printf("[JSON]  %s\n", json);
#endif
}

static void taskComms(void*) {
  // Not on the task watchdog: a connect attempt can block for a few seconds.
  // Its health is still checked by the heartbeat supervision in taskControl.
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS, WIFI_CHANNEL);
  uint32_t lastWifiTry = millis(), lastMqttTry = 0;
  char json[512];

  WiFiClient net;
  PubSubClient mqtt(net);
  mqtt.setServer(MQTT_HOST, MQTT_PORT);
  mqtt.setBufferSize(512);                    // default 256 is too small for the JSON
  mqtt.setSocketTimeout(3);

  for (;;) {
    // 1. WiFi link supervision
    bool up = WiFi.status() == WL_CONNECTED;
    status_setFault(F_WIFI, !up);
    if (!up && millis() - lastWifiTry > 5000) {
      lastWifiTry = millis();
      WiFi.disconnect();
      WiFi.begin(WIFI_SSID, WIFI_PASS, WIFI_CHANNEL);
    }

    // 2. Build the report and print the logs
    SystemStatus s = status_snapshot();
    buildJson(json, sizeof(json), s);
    printFaultEvents();
    printLogs(s, json);

    // 3. MQTT: (re)connect if needed, then publish
    if (up && !mqtt.connected() && millis() - lastMqttTry > 3000) {
      lastMqttTry = millis();
      String id = "esp32-" + String((uint32_t)esp_random(), HEX);
      Serial.println(mqtt.connect(id.c_str()) ? "[MQTT]  connected" : "[MQTT]  connect failed");
    }
    if (up && mqtt.connected()) {
      if (!mqtt.publish(MQTT_TOPIC, json)) Serial.println("[MQTT]  publish failed");
      mqtt.loop();
    }

    status_beat(T_COMMS);
    vTaskDelay(pdMS_TO_TICKS(REPORT_PERIOD_MS));
  }
}

}  // namespace app
using namespace app;

// ============================================================================
// 9. SETUP / LOOP
//    Note: the code above sits in a namespace because the Arduino build adds
//    function prototypes at the top of a single-file sketch, before our own
//    types exist. Functions inside a namespace are skipped by that step.
// ============================================================================
void setup() {
  Serial.begin(115200);
  Serial.println("[BOOT]  ESP32 FreeRTOS monitor starting");
  status_init();

  Wire.begin(PIN_SDA, PIN_SCL, 400000);
  Serial2.begin(9600, SERIAL_8N1, PIN_GPS_RX, PIN_GPS_TX);
  servo_init();
  if (!imu_init()) {
    Serial.println("[BOOT]  MPU6050 init failed (SensorTask will retry)");
    status_setFault(F_IMU_COMM, true);
  }

  xTaskCreatePinnedToCore(taskSensor,  "Sensor",  4096,  NULL, 3, &hSensor,  1);
  xTaskCreatePinnedToCore(taskControl, "Control", 4096,  NULL, 2, &hControl, 1);
  xTaskCreatePinnedToCore(taskComms,   "Comms",   12288, NULL, 1, &hComms,   0);  // WiFi stack lives on core 0
  Serial.println("[BOOT]  tasks created: Sensor(p3) Control(p2) Comms(p1)");
}

void loop() { vTaskDelay(portMAX_DELAY); }   // everything runs in the tasks
