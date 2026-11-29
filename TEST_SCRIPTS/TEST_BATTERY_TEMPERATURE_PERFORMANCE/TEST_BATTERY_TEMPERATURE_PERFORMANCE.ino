// TEST_BATTERY_TEMPERATURE_PERFORMANCE
// Standalone freezer/bench test: pulse heater, log current vs battery temperature.
// Reflash production toilet_kat_change firmware when this experiment is complete.
//
// Flash: Arduino CLI / IDE with custom partitions.csv (storage SPIFFS @ 0xDA0000).
// Export: scripts/run_battery_temp_performance_test.py download

#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLEUtils.h>
#include <BLE2902.h>
#include <SPIFFS.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "mbedtls/base64.h"
#include "battery_ntc_table.h"  // 10k + 20k profiles (SET:ntc_profile=)
#include "hw_board_version.h"

#define SERVICE_UUID "5636340f-afc7-47b1-b0a8-15bc9d7d29a5"
#define SERIAL_CHARACTERISTIC_UUID "c327b077-560f-46a1-8f35-b4ab0332fea1"

#define CSV_FILE "/batt_temp_perf.csv"
#define SPIFFS_PARTITION_LABEL "storage"
#define CSV_MAX_SIZE 204800UL
#define CSV_TRIM_TARGET 153600UL
#define CSV_CHUNK_SIZE 120  // raw bytes per GET_CSV chunk (base64 over BLE, fits typical MTU)
#define BLE_NOTIFY_PAYLOAD_MAX 180

const int heaterPin = 17;
const int heaterCurrentPin = 12;
const int batteryVoltagePin = 10;
const int batteryTempPin = 5;
const int thermistorPin = 14;

const int HEATER_PWM_FREQ = 200;
const int HEATER_PWM_RESOLUTION = 8;
const int HEATER_PWM_MAX = 255;

const float knownResistor = 10000.0f;
const float A = 2.7807099250E-03f;
const float B = 2.4294397063E-04f;
const float C = 1.0810891036E-06f;
float kBatteryTempFixedOhms = 10000.0f;
constexpr int kBatteryTempAdcSamples = 8;
// R_ntc always from GPIO5 with fixed divider formula (same for both packs). ntc_profile = lookup table only.
constexpr float kBattMvCalA = 0.000009091f;
constexpr float kBattMvCalB = -0.019148f;
constexpr float kBattMvCalC = 17.397361f;
const int ADC_AVG_SAMPLES = 32;
const int ADC_AVG_TRIM = 2;

const char* CSV_HEADER =
    "cycle_ms,batt_temp_c,heater_temp_baseline_c,heater_temp_peak_c,heater_temp_end_c,"
    "batt_v_idle,batt_v_min,pwm,I_max_a,I_mean_a,cooldown_ms,flags";

// Defaults (overridable via SET: before START)
int pulsePwm = 255;
unsigned long pulseMs = 300;
unsigned long sampleIntervalMs = 50;
float thermMaxRiseC = 2.0f;
unsigned long cooldownMaxMs = 200000UL;
unsigned long interCycleMs = 30000UL;
bool autoStart = true;
bool batteryNtcProfile20k = false;  // false = R25 10k (original pack)
unsigned long idleLogIntervalMs = 1000;
const unsigned long cooldownPollMs = 200;
const int cooldownStableReads = 3;

struct TestParams {
  int pwm;
  unsigned long pulseMs;
} testParams;

enum TestPhase {
  PHASE_STOPPED = 0,
  PHASE_INTER_CYCLE,
  PHASE_BASELINE,
  PHASE_PULSE,
  PHASE_COOLDOWN,
};

BLEServer* blueServer = nullptr;
BLECharacteristic* serialCharacteristic = nullptr;
bool bleConnected = false;
bool serialStreamingEnabled = false;
bool spiffsOk = false;
bool testRunning = false;
TestPhase testPhase = PHASE_STOPPED;
uint32_t cycleCount = 0;
unsigned long phaseStartMs = 0;
unsigned long interCycleStartMs = 0;

bool heaterPwmAttached = false;

float lastHeaterBaselineC = NAN;
float lastBattTempC = NAN;
float lastBattVIdle = NAN;
float lastHeaterPeakC = NAN;
float lastHeaterEndC = NAN;
float lastBattVMin = NAN;
float lastIMaxA = 0.0f;
float lastIMeanA = 0.0f;
unsigned long lastCooldownMs = 0;
String lastFlags;

struct CycleAccum {
  float iMax;
  float iSum;
  int iCount;
  float battVMin;
  float heaterPeak;
};

CycleAccum pulseAccum;
float pulseBaselineHeaterC = NAN;
unsigned long pulseLastSampleMs = 0;
int cooldownStableCount = 0;
unsigned long cooldownLastPollMs = 0;
unsigned long idleLogLastMs = 0;

struct BatteryTempSample {
  int adc;
  float gpioV;
  float resistanceOhms;
  float tempC;
  bool valid;
  bool usedLowerLeg;
  const char* error;
};

bool sampleBatteryTemperature(BatteryTempSample* out) {
  if (out == nullptr) {
    return false;
  }
  uint32_t adcSum = 0;
  uint32_t mvSum = 0;
  for (int i = 0; i < kBatteryTempAdcSamples; i++) {
    adcSum += (uint32_t)analogRead(batteryTempPin);
    mvSum += (uint32_t)analogReadMilliVolts(batteryTempPin);
  }
  int adc = (int)(adcSum / (uint32_t)kBatteryTempAdcSamples);
  float voltage = (float)mvSum / (float)kBatteryTempAdcSamples / 1000.0f;

  out->adc = adc;
  out->gpioV = voltage;
  out->resistanceOhms = 0.0f;
  out->tempC = NAN;
  out->valid = false;
  out->usedLowerLeg = false;
  out->error = "RANGE";

  if (voltage <= 0.02f) {
    out->error = "OPEN";
    return false;
  }
  if (voltage >= 3.28f) {
    out->error = "SHORT";
    return false;
  }

  // Same sense circuit for 10k and 20k packs (validated: 10k@1.69V, 20k@2.23V on this hardware).
  out->usedLowerLeg = true;
  out->resistanceOhms = kBatteryTempFixedOhms * voltage / (3.3f - voltage);

  float tempC = NAN;
  if (!batteryTempCFromKohmProfile(batteryNtcProfile20k, out->resistanceOhms / 1000.0f, &tempC)) {
    out->error = "TABLE";
    return false;
  }
  out->tempC = tempC;
  out->valid = true;
  out->error = nullptr;
  return true;
}

float readBatteryTempC() {
  BatteryTempSample sample;
  if (!sampleBatteryTemperature(&sample) || !sample.valid) {
    return NAN;
  }
  return sample.tempC;
}

static void appendTemp(char* buf, size_t bufLen, size_t* used, float tempC) {
  char chunk[24];
  if (isnan(tempC)) {
    snprintf(chunk, sizeof(chunk), "NA");
  } else {
    snprintf(chunk, sizeof(chunk), "%.2f", tempC);
  }
  if (*used < bufLen) {
    int n = snprintf(buf + *used, bufLen - *used, "%s", chunk);
    if (n > 0) {
      *used += (size_t)n;
    }
  }
}

static String base64EncodeBuffer(const uint8_t* data, size_t len) {
  size_t outLen = 0;
  int rc = mbedtls_base64_encode(nullptr, 0, &outLen, data, len);
  if (rc != MBEDTLS_ERR_BASE64_BUFFER_TOO_SMALL || outLen == 0) {
    return "";
  }
  char* out = new char[outLen + 1];
  if (!out) {
    return "";
  }
  rc = mbedtls_base64_encode(reinterpret_cast<unsigned char*>(out), outLen, &outLen, data, len);
  if (rc != 0) {
    delete[] out;
    return "";
  }
  out[outLen] = '\0';
  String encoded(out);
  delete[] out;
  return encoded;
}

void sendSerialToBLE(const String& message) {
  if (!bleConnected || !serialCharacteristic) {
    return;
  }
  const char* s = message.c_str();
  size_t len = message.length();
  for (size_t i = 0; i < len; i += BLE_NOTIFY_PAYLOAD_MAX) {
    size_t n = (len - i > BLE_NOTIFY_PAYLOAD_MAX) ? BLE_NOTIFY_PAYLOAD_MAX : (len - i);
    serialCharacteristic->setValue(reinterpret_cast<const uint8_t*>(s + i), n);
    serialCharacteristic->notify();
    if (i + n < len) {
      delay(3);
    }
  }
}

#define SerialBLE_println(x) \
  do { \
    Serial.println(x); \
    if (serialStreamingEnabled) sendSerialToBLE(String(x) + "\n"); \
  } while (0)

void emitLine(const char* line) {
  Serial.println(line);
  // Command replies (STATUS, GET_CSV, ACK) must reach BLE even when live stream is off.
  if (bleConnected) {
    sendSerialToBLE(String(line) + "\n");
  }
}

void logLive(const char* phase, float battTempC, float heaterTempC, float currentA, float battV,
             unsigned long timerMs, const char* timerLabel) {
  BatteryTempSample batt;
  sampleBatteryTemperature(&batt);
  float battROhms = batt.valid ? batt.resistanceOhms : NAN;
  const char* battErr = batt.valid ? "ok" : (batt.error ? batt.error : "RANGE");
  char line[360];
  char battBuf[16];
  char heatBuf[16];
  char rBuf[20];
  size_t u = 0;
  appendTemp(battBuf, sizeof(battBuf), &u, battTempC);
  u = 0;
  appendTemp(heatBuf, sizeof(heatBuf), &u, heaterTempC);
  if (isnan(battROhms)) {
    snprintf(rBuf, sizeof(rBuf), "NA");
  } else {
    snprintf(rBuf, sizeof(rBuf), "%.0f", battROhms);
  }
  snprintf(line, sizeof(line),
           "BATT_TEMP_PERF_LIVE,phase=%s,cycle=%lu,batt_temp_c=%s,batt_ntc_adc=%d,batt_r_ohm=%s,"
           "batt_ntc_leg=%s,batt_ntc_err=%s,batt_ntc_gpio_v=%.3f,heater_temp_c=%s,I_a=%.3f,"
           "batt_v=%.2f,%s=%lu",
           phase, (unsigned long)(cycleCount + 1), battBuf, batt.adc, rBuf,
           batt.usedLowerLeg ? "lower" : "upper", battErr, batt.gpioV, heatBuf, currentA, battV,
           timerLabel, (unsigned long)timerMs);
  SerialBLE_println(line);
}

void logPhaseEvent(const char* event) {
  char line[96];
  snprintf(line, sizeof(line), "BATT_TEMP_PERF_LOG,event=%s,cycle=%lu", event,
           (unsigned long)(cycleCount + 1));
  SerialBLE_println(line);
}

class ServerCallbacks : public BLEServerCallbacks {
  void onConnect(BLEServer* pServer) override {
    bleConnected = true;
    serialStreamingEnabled = true;
    sendSerialToBLE("BATT_TEMP_PERF: BLE connected\n");
    (void)pServer;
  }

  void onDisconnect(BLEServer* pServer) override {
    bleConnected = false;
    serialStreamingEnabled = false;
    delay(200);
    pServer->startAdvertising();
  }
};

static int cmpUint32(const void* a, const void* b) {
  uint32_t va = *(const uint32_t*)a;
  uint32_t vb = *(const uint32_t*)b;
  return (va > vb) - (va < vb);
}

static void readAdcAveraged(int pin, float* outAdc, float* outMvCal) {
  uint32_t adcSamples[ADC_AVG_SAMPLES];
  uint32_t mvSamples[ADC_AVG_SAMPLES];
  for (int i = 0; i < ADC_AVG_SAMPLES; i++) {
    adcSamples[i] = (uint32_t)analogRead(pin);
    mvSamples[i] = (uint32_t)analogReadMilliVolts(pin);
  }
  qsort(adcSamples, ADC_AVG_SAMPLES, sizeof(uint32_t), cmpUint32);
  qsort(mvSamples, ADC_AVG_SAMPLES, sizeof(uint32_t), cmpUint32);
  const int start = ADC_AVG_TRIM;
  const int end = ADC_AVG_SAMPLES - ADC_AVG_TRIM;
  uint32_t adcSum = 0;
  uint32_t mvSum = 0;
  for (int i = start; i < end; i++) {
    adcSum += adcSamples[i];
    mvSum += mvSamples[i];
  }
  const int count = end - start;
  *outAdc = (float)adcSum / (float)count;
  *outMvCal = (float)mvSum / (float)count;
}

static float batteryVoltageFromMvCal(float mvCal) {
  return (kBattMvCalA * mvCal * mvCal) + (kBattMvCalB * mvCal) + kBattMvCalC;
}

float readBatteryVoltage() {
  float adc = 0.0f;
  float mvCal = 0.0f;
  readAdcAveraged(batteryVoltagePin, &adc, &mvCal);
  (void)adc;
  return batteryVoltageFromMvCal(mvCal);
}

float readHeaterThermistorC() {
  int analogValue = analogRead(thermistorPin);
  float voltage = analogValue * (3.3f / 4095.0f);
  if (voltage <= 0.01f || voltage >= 3.29f) {
    return NAN;
  }
  float resistance = (voltage * knownResistor) / (3.3f - voltage);
  float logR = logf(resistance / 1000.0f);
  float tempKelvin = 1.0f / (A + B * logR + C * logR * logR * logR);
  return tempKelvin - 273.15f;
}

static float heaterCurrentFromAdc(int analogValue) {
  float voltage = analogValue * (3.3f / 4095.0f);
  return voltage / 2.0f;
}

float readHeaterCurrentA() {
  return heaterCurrentFromAdc(analogRead(heaterCurrentPin));
}

void initHeaterPwm() {
  if (!heaterPwmAttached) {
    ledcAttach(heaterPin, HEATER_PWM_FREQ, HEATER_PWM_RESOLUTION);
    ledcWrite(heaterPin, 0);
    heaterPwmAttached = true;
  }
}

void applyHeaterPwmDuty(int duty) {
  if (duty < 0) {
    duty = 0;
  }
  if (duty > HEATER_PWM_MAX) {
    duty = HEATER_PWM_MAX;
  }
  initHeaterPwm();
  ledcWrite(heaterPin, duty);
}

void heaterOff() {
  applyHeaterPwmDuty(0);
}

bool initDataStore() {
  bool mounted = SPIFFS.begin(true, "/spiffs", 10, SPIFFS_PARTITION_LABEL);
  if (!mounted) {
    mounted = SPIFFS.begin(true);
  }
  if (!mounted) {
    Serial.println("WARN: SPIFFS mount failed");
    return false;
  }
  File probe = SPIFFS.open(CSV_FILE, "a");
  if (!probe) {
    Serial.println("WARN: SPIFFS CSV not writable");
    return false;
  }
  if (probe.size() == 0) {
    probe.println(CSV_HEADER);
  }
  probe.close();
  Serial.printf("SPIFFS ok: total=%u used=%u\n",
                (unsigned)SPIFFS.totalBytes(), (unsigned)SPIFFS.usedBytes());
  return true;
}

bool trimCsvIfNeeded() {
  File f = SPIFFS.open(CSV_FILE, "r");
  if (!f) {
    return false;
  }
  size_t sz = f.size();
  f.close();
  if (sz <= CSV_MAX_SIZE) {
    return true;
  }
  f = SPIFFS.open(CSV_FILE, "r");
  if (!f) {
    return false;
  }
  size_t cut = sz - CSV_TRIM_TARGET;
  if (!f.seek(cut, SeekSet)) {
    f.close();
    return false;
  }
  while (f.available()) {
    int ch = f.read();
    if (ch == '\n') {
      break;
    }
  }
  String tail;
  while (f.available()) {
    tail += (char)f.read();
  }
  f.close();
  f = SPIFFS.open(CSV_FILE, "w");
  if (!f) {
    return false;
  }
  f.println(CSV_HEADER);
  f.print(tail);
  f.close();
  Serial.println("CSV log trimmed");
  return true;
}

bool appendCsvRow(unsigned long cycleMs, float battTempC, float heaterBaseC, float heaterPeakC,
                  float heaterEndC, float battVIdle, float battVMin, int pwm, float iMaxA,
                  float iMeanA, unsigned long cooldownMs, const char* flags) {
  if (!spiffsOk) {
    return false;
  }
  trimCsvIfNeeded();
  File f = SPIFFS.open(CSV_FILE, "a");
  if (!f) {
    return false;
  }
  char line[256];
  snprintf(line, sizeof(line),
           "%lu,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%d,%.3f,%.3f,%lu,%s",
           (unsigned long)cycleMs,
           battTempC, heaterBaseC, heaterPeakC, heaterEndC,
           battVIdle, battVMin, pwm, iMaxA, iMeanA,
           (unsigned long)cooldownMs, flags ? flags : "");
  f.println(line);
  f.close();

  const char* flagsText = (flags && flags[0]) ? flags : "none";
  snprintf(line, sizeof(line),
           "BATT_TEMP_PERF cycle_ms=%lu batt_temp_c=%.2f heater_baseline_c=%.2f heater_peak_c=%.2f "
           "heater_end_c=%.2f batt_v_idle=%.2f batt_v_min=%.2f pwm=%d I_max_a=%.3f I_mean_a=%.3f "
           "cooldown_ms=%lu flags=%s",
           (unsigned long)cycleMs,
           battTempC, heaterBaseC, heaterPeakC, heaterEndC,
           battVIdle, battVMin, pwm, iMaxA, iMeanA,
           (unsigned long)cooldownMs, flagsText);
  emitLine(line);
  return true;
}

String readCsvChunk(size_t offset) {
  if (!spiffsOk) {
    return "CSV_ERR:NOT_MOUNTED";
  }
  File f = SPIFFS.open(CSV_FILE, "r");
  if (!f) {
    return "CSV_END";
  }
  size_t total = f.size();
  if (offset >= total) {
    f.close();
    return "CSV_END";
  }
  f.seek(offset, SeekSet);
  size_t toRead = (total - offset > CSV_CHUNK_SIZE) ? CSV_CHUNK_SIZE : (total - offset);
  uint8_t buf[CSV_CHUNK_SIZE + 1];
  size_t n = f.read(buf, toRead);
  f.close();
  if (n == 0) {
    return "CSV_END";
  }
  String b64 = base64EncodeBuffer(buf, n);
  if (b64.length() == 0) {
    return "CSV_ERR:ENCODE";
  }
  return String("CSV_CHUNK:") + String((unsigned)offset) + ":" + String((unsigned)n) + ":" + b64;
}

bool clearCsvFile() {
  if (!spiffsOk) {
    return false;
  }
  SPIFFS.remove(CSV_FILE);
  File f = SPIFFS.open(CSV_FILE, "w");
  if (!f) {
    return false;
  }
  f.println(CSV_HEADER);
  f.close();
  return true;
}

void setupBLE() {
  BLEDevice::init("ESP32 Toilet");
  BLEDevice::setMTU(517);
  blueServer = BLEDevice::createServer();
  blueServer->setCallbacks(new ServerCallbacks());

  BLEService* service = blueServer->createService(SERVICE_UUID);
  serialCharacteristic = service->createCharacteristic(
      SERIAL_CHARACTERISTIC_UUID,
      BLECharacteristic::PROPERTY_READ | BLECharacteristic::PROPERTY_WRITE |
          BLECharacteristic::PROPERTY_NOTIFY);
  serialCharacteristic->addDescriptor(new BLE2902());
  serialCharacteristic->setValue("BATT_TEMP_PERF ready");
  service->start();

  BLEAdvertising* advertising = blueServer->getAdvertising();
  advertising->addServiceUUID(SERVICE_UUID);
  advertising->setScanResponse(true);
  BLEDevice::startAdvertising();
}

static bool parseBool01(const char* s, bool* out) {
  if (strcmp(s, "1") == 0 || strcasecmp(s, "true") == 0) {
    *out = true;
    return true;
  }
  if (strcmp(s, "0") == 0 || strcasecmp(s, "false") == 0) {
    *out = false;
    return true;
  }
  return false;
}

bool applySetParam(const char* key, const char* value) {
  if (strcmp(key, "pwm") == 0) {
    pulsePwm = atoi(value);
    return true;
  }
  if (strcmp(key, "pulse_ms") == 0) {
    pulseMs = (unsigned long)strtoul(value, nullptr, 10);
    return true;
  }
  if (strcmp(key, "sample_interval_ms") == 0) {
    sampleIntervalMs = (unsigned long)strtoul(value, nullptr, 10);
    return true;
  }
  if (strcmp(key, "therm_max_rise_c") == 0) {
    thermMaxRiseC = strtof(value, nullptr);
    return true;
  }
  if (strcmp(key, "cooldown_max_s") == 0) {
    cooldownMaxMs = (unsigned long)strtoul(value, nullptr, 10) * 1000UL;
    return true;
  }
  if (strcmp(key, "inter_cycle_ms") == 0) {
    interCycleMs = (unsigned long)strtoul(value, nullptr, 10);
    return true;
  }
  if (strcmp(key, "auto_start") == 0) {
    return parseBool01(value, &autoStart);
  }
  if (strcmp(key, "ntc_fixed_ohm") == 0) {
    kBatteryTempFixedOhms = strtof(value, nullptr);
    if (kBatteryTempFixedOhms < 1000.0f || kBatteryTempFixedOhms > 100000.0f) {
      kBatteryTempFixedOhms = 10000.0f;
      return false;
    }
    return true;
  }
  if (strcmp(key, "ntc_profile") == 0) {
    if (strcasecmp(value, "10k") == 0 || strcmp(value, "10") == 0) {
      batteryNtcProfile20k = false;
      return true;
    }
    if (strcasecmp(value, "20k") == 0 || strcmp(value, "20") == 0) {
      batteryNtcProfile20k = true;
      return true;
    }
    return false;
  }
  if (strcmp(key, "log_interval_ms") == 0) {
    idleLogIntervalMs = (unsigned long)strtoul(value, nullptr, 10);
    if (idleLogIntervalMs < 200) {
      idleLogIntervalMs = 200;
    }
    return true;
  }
  return false;
}

void handleCommand(char* line) {
  while (*line == ' ' || *line == '\t') {
    line++;
  }
  if (line[0] == '\0') {
    return;
  }

  if (strcmp(line, "START") == 0) {
    testRunning = true;
    testPhase = PHASE_BASELINE;
    phaseStartMs = millis();
    emitLine("BATT_TEMP_PERF_ACK:START");
    return;
  }
  if (strcmp(line, "STOP") == 0) {
    testRunning = false;
    testPhase = PHASE_STOPPED;
    heaterOff();
    emitLine("BATT_TEMP_PERF_ACK:STOP");
    return;
  }
  if (strcmp(line, "BATTERY_TEMP_DEBUG") == 0) {
    BatteryTempSample sample;
    sampleBatteryTemperature(&sample);
    float v = sample.gpioV;
    float rUpper = (v > 0.01f) ? (kBatteryTempFixedOhms * (3.3f - v) / v) : NAN;
    float rLower = (v < 3.29f) ? (kBatteryTempFixedOhms * v / (3.3f - v)) : NAN;
    char buf[320];
    char tbuf[16];
    size_t tu = 0;
    if (sample.valid) {
      appendTemp(tbuf, sizeof(tbuf), &tu, sample.tempC);
    } else {
      snprintf(tbuf, sizeof(tbuf), "NA");
    }
    snprintf(buf, sizeof(buf),
             "BATTERY_TEMP_DEBUG:adc=%d gpio_v=%.3f ntc_r_ohm=%.1f temp_c=%s valid=%d err=%s "
             "r_if_upper=%.0f r_if_lower=%.0f fixed_ohm=%.0f profile=%s (table only)",
             sample.adc, sample.gpioV, sample.resistanceOhms, tbuf, sample.valid ? 1 : 0,
             sample.error ? sample.error : "ok", rUpper, rLower, kBatteryTempFixedOhms,
             batteryNtcProfile20k ? "R25_20k" : "R25_10k");
    emitLine(buf);
    emitLine("  ntc_profile=10k|20k changes temp table only; batt_r_ohm is always from GPIO5 divider.");
    return;
  }
  if (strcmp(line, "STATUS") == 0) {
    char buf[200];
    const char* phaseName = "stopped";
    switch (testPhase) {
      case PHASE_INTER_CYCLE: phaseName = "inter_cycle"; break;
      case PHASE_BASELINE: phaseName = "baseline"; break;
      case PHASE_PULSE: phaseName = "pulse"; break;
      case PHASE_COOLDOWN: phaseName = "cooldown"; break;
      default: break;
    }
    size_t csvSize = 0;
    if (spiffsOk) {
      File f = SPIFFS.open(CSV_FILE, "r");
      if (f) {
        csvSize = f.size();
        f.close();
      }
    }
    snprintf(buf, sizeof(buf),
             "BATT_TEMP_PERF_STATUS:running=%d phase=%s cycles=%lu csv_bytes=%u pwm=%d pulse_ms=%lu "
             "ntc_profile=%s",
             testRunning ? 1 : 0, phaseName, (unsigned long)cycleCount, (unsigned)csvSize, pulsePwm,
             (unsigned long)pulseMs, batteryNtcProfile20k ? "R25_20k" : "R25_10k");
    emitLine(buf);
    return;
  }
  if (strcmp(line, "CLEAR_CSV") == 0) {
    if (testRunning) {
      emitLine("BATT_TEMP_PERF_ERR:RUNNING");
      return;
    }
    if (clearCsvFile()) {
      cycleCount = 0;
      emitLine("BATT_TEMP_PERF_ACK:CLEAR_CSV");
    } else {
      emitLine("BATT_TEMP_PERF_ERR:CLEAR_CSV");
    }
    return;
  }
  if (strncmp(line, "GET_CSV", 7) == 0) {
    size_t offset = 0;
    if (line[7] == ':' && line[8] != '\0') {
      offset = (size_t)strtoul(line + 8, nullptr, 10);
    }
    String chunk = readCsvChunk(offset);
    emitLine(chunk.c_str());
    return;
  }
  if (strncmp(line, "SET:", 4) == 0) {
    if (testRunning) {
      emitLine("BATT_TEMP_PERF_ERR:RUNNING");
      return;
    }
    char* rest = line + 4;
    char* pair = strtok(rest, ",");
    bool any = false;
  bool bad = false;
    while (pair) {
      char* eq = strchr(pair, '=');
      if (!eq) {
        bad = true;
        break;
      }
      *eq = '\0';
      const char* key = pair;
      const char* val = eq + 1;
      if (!applySetParam(key, val)) {
        bad = true;
        break;
      }
      any = true;
      pair = strtok(nullptr, ",");
    }
    if (bad || !any) {
      emitLine("BATT_TEMP_PERF_ERR:SET");
    } else {
      emitLine("BATT_TEMP_PERF_ACK:SET");
    }
    return;
  }
  if (strcmp(line, "START_SERIAL") == 0) {
    serialStreamingEnabled = true;
    emitLine("BATT_TEMP_PERF_ACK:STREAM_ON");
    return;
  }
  if (strcmp(line, "STOP_SERIAL") == 0) {
    serialStreamingEnabled = false;
    emitLine("BATT_TEMP_PERF_ACK:STREAM_OFF");
    return;
  }
  char unk[80];
  snprintf(unk, sizeof(unk), "BATT_TEMP_PERF_ERR:UNKNOWN:%.48s", line);
  emitLine(unk);
}

void pollUsbCommands() {
  static char line[96];
  static uint8_t len = 0;
  while (Serial.available() > 0) {
    char ch = (char)Serial.read();
    if (ch == '\r') {
      continue;
    }
    if (ch != '\n') {
      if (len < sizeof(line) - 1) {
        line[len++] = ch;
      }
      continue;
    }
    line[len] = '\0';
    len = 0;
    handleCommand(line);
  }
}

class SerialCallbacks : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic* pCharacteristic) override {
    String command = pCharacteristic->getValue().c_str();
    command.trim();
    while (command.length() > 0) {
      char c = command.charAt(command.length() - 1);
      if (c == '\r' || c == '\n' || c == ' ' || c == '\t') {
        command.remove(command.length() - 1);
      } else {
        break;
      }
    }
    if (command.length() == 0) {
      return;
    }
    char buf[96];
    if (command.length() >= sizeof(buf)) {
      emitLine("BATT_TEMP_PERF_ERR:TOO_LONG");
      return;
    }
    strncpy(buf, command.c_str(), sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = '\0';
    handleCommand(buf);
  }
};

void beginBaselinePhase() {
  testPhase = PHASE_BASELINE;
  phaseStartMs = millis();
  idleLogLastMs = 0;
  heaterOff();
  delay(100);
  logPhaseEvent("baseline_start");
}

void beginPulsePhase() {
  testParams.pwm = pulsePwm;
  testParams.pulseMs = pulseMs;
  pulseAccum.iMax = 0.0f;
  pulseAccum.iSum = 0.0f;
  pulseAccum.iCount = 0;
  pulseAccum.battVMin = 999.0f;
  pulseAccum.heaterPeak = pulseBaselineHeaterC;

  lastBattTempC = readBatteryTempC();
  lastBattVIdle = readBatteryVoltage();
  lastHeaterBaselineC = pulseBaselineHeaterC;

  testPhase = PHASE_PULSE;
  phaseStartMs = millis();
  pulseLastSampleMs = 0;
  applyHeaterPwmDuty(testParams.pwm);
  logPhaseEvent("pulse_start");
  logLive("pulse", lastBattTempC, pulseBaselineHeaterC, readHeaterCurrentA(), lastBattVIdle,
          testParams.pulseMs, "pulse_ms_left");
}

void finishPulsePhase() {
  heaterOff();
  lastHeaterEndC = readHeaterThermistorC();
  lastIMaxA = pulseAccum.iMax;
  lastIMeanA = pulseAccum.iCount > 0 ? pulseAccum.iSum / pulseAccum.iCount : 0.0f;
  lastBattVMin = pulseAccum.battVMin;
  lastHeaterPeakC = pulseAccum.heaterPeak;

  testPhase = PHASE_COOLDOWN;
  phaseStartMs = millis();
  cooldownStableCount = 0;
  cooldownLastPollMs = 0;
  idleLogLastMs = 0;
  lastFlags = "";
  char summary[160];
  snprintf(summary, sizeof(summary),
           "BATT_TEMP_PERF_LOG,event=pulse_end,I_max_a=%.3f,I_mean_a=%.3f,heater_peak_c=%.2f",
           lastIMaxA, lastIMeanA, lastHeaterPeakC);
  SerialBLE_println(summary);
  logPhaseEvent("cooldown_start");
}

void finishCycleAndLog(bool coolTimeout) {
  if (coolTimeout) {
    lastFlags = "cool_timeout";
  } else {
    lastFlags = "";
  }
  lastCooldownMs = millis() - phaseStartMs;

  appendCsvRow(millis(), lastBattTempC, lastHeaterBaselineC, lastHeaterPeakC, lastHeaterEndC,
               lastBattVIdle, lastBattVMin, testParams.pwm, lastIMaxA, lastIMeanA, lastCooldownMs,
               lastFlags.c_str());
  cycleCount++;

  testPhase = PHASE_INTER_CYCLE;
  interCycleStartMs = millis();
  idleLogLastMs = 0;
  char done[128];
  snprintf(done, sizeof(done),
           "BATT_TEMP_PERF_LOG,event=cycle_logged,cycles_total=%lu,next_test_in_ms=%lu", cycleCount,
           (unsigned long)interCycleMs);
  SerialBLE_println(done);
}

void serviceTestStateMachine() {
  if (!testRunning) {
    return;
  }

  unsigned long now = millis();

  switch (testPhase) {
    case PHASE_BASELINE: {
      if (idleLogLastMs == 0 || now - idleLogLastMs >= idleLogIntervalMs) {
        idleLogLastMs = now;
        float battT = readBatteryTempC();
        float heatT = readHeaterThermistorC();
        unsigned long settleLeft = (phaseStartMs + 250 > now) ? (phaseStartMs + 250 - now) : 0;
        logLive("baseline", battT, heatT, readHeaterCurrentA(), readBatteryVoltage(), settleLeft,
                "settle_ms_left");
      }
      if (now - phaseStartMs < 250) {
        return;
      }
      pulseBaselineHeaterC = readHeaterThermistorC();
      beginPulsePhase();
      break;
    }

    case PHASE_PULSE: {
      if (pulseLastSampleMs == 0) {
        pulseLastSampleMs = now;
      }
      if (now - pulseLastSampleMs >= sampleIntervalMs) {
        pulseLastSampleMs = now;
        float iA = readHeaterCurrentA();
        if (iA > pulseAccum.iMax) {
          pulseAccum.iMax = iA;
        }
        pulseAccum.iSum += iA;
        pulseAccum.iCount++;
        float v = readBatteryVoltage();
        if (v < pulseAccum.battVMin) {
          pulseAccum.battVMin = v;
        }
        float tHeater = readHeaterThermistorC();
        if (!isnan(tHeater) && tHeater > pulseAccum.heaterPeak) {
          pulseAccum.heaterPeak = tHeater;
        }
        float battT = readBatteryTempC();
        unsigned long pulseLeft = 0;
        if (phaseStartMs + testParams.pulseMs > now) {
          pulseLeft = phaseStartMs + testParams.pulseMs - now;
        }
        logLive("pulse", battT, tHeater, iA, v, pulseLeft, "pulse_ms_left");
      }
      if (now - phaseStartMs >= testParams.pulseMs) {
        pulseLastSampleMs = 0;
        finishPulsePhase();
      }
      break;
    }

    case PHASE_COOLDOWN: {
      if (now - phaseStartMs < 50) {
        return;
      }
      if (cooldownLastPollMs != 0 && now - cooldownLastPollMs < cooldownPollMs) {
        return;
      }
      cooldownLastPollMs = now;

      float t = readHeaterThermistorC();
      float limit = pulseBaselineHeaterC + thermMaxRiseC;
      if (!isnan(t) && t <= limit) {
        cooldownStableCount++;
      } else {
        cooldownStableCount = 0;
      }

      if (idleLogLastMs == 0 || now - idleLogLastMs >= idleLogIntervalMs) {
        idleLogLastMs = now;
        float battT = readBatteryTempC();
        float iA = readHeaterCurrentA();
        unsigned long coolElapsed = now - phaseStartMs;
        logLive("cooldown", battT, t, iA, readBatteryVoltage(), coolElapsed, "cooldown_ms");
      }

      bool timeout = (now - phaseStartMs) >= cooldownMaxMs;
      if (cooldownStableCount >= cooldownStableReads) {
        cooldownStableCount = 0;
        cooldownLastPollMs = 0;
        finishCycleAndLog(false);
      } else if (timeout) {
        cooldownStableCount = 0;
        cooldownLastPollMs = 0;
        finishCycleAndLog(true);
      }
      break;
    }

    case PHASE_INTER_CYCLE: {
      if (idleLogLastMs == 0 || now - idleLogLastMs >= idleLogIntervalMs) {
        idleLogLastMs = now;
        unsigned long nextIn = 0;
        if (interCycleStartMs + interCycleMs > now) {
          nextIn = interCycleStartMs + interCycleMs - now;
        }
        logLive("wait", readBatteryTempC(), readHeaterThermistorC(), readHeaterCurrentA(),
                readBatteryVoltage(), nextIn, "next_test_in_ms");
      }
      if (now - interCycleStartMs >= interCycleMs) {
        beginBaselinePhase();
      }
      break;
    }

    default:
      break;
  }
}

void setup() {
  const MainBoardPins& boardPins = mainBoardPins();
  if (boardPins.sharedMotorPwm) {
    startMainBoardWatchdog();
  }

  Serial.begin(115200);
  delay(300);
  if (boardPins.gpio4IsHeaterFault) {
    pinMode(boardPins.gpio4, INPUT);
    Serial.printf("Main board eFuse 0x%02X, %s, FLTB=%s\n",
                  readMainBoardEfuseByte(),
                  boardPins.versionName,
                  digitalRead(boardPins.gpio4) == LOW ? "LOW" : "HIGH");
  } else {
    pinMode(boardPins.gpio4, OUTPUT);
    digitalWrite(boardPins.gpio4, LOW);
    Serial.printf("Main board eFuse 0x%02X, %s\n",
                  readMainBoardEfuseByte(),
                  boardPins.versionName);
  }

  pinMode(heaterCurrentPin, INPUT);
  pinMode(batteryVoltagePin, INPUT);
  pinMode(batteryTempPin, INPUT);
  pinMode(thermistorPin, INPUT);
  pinMode(heaterPin, OUTPUT);
  heaterOff();

  spiffsOk = initDataStore();

  setupBLE();
  serialCharacteristic->setCallbacks(new SerialCallbacks());

  Serial.println();
  Serial.println("=== TEST_BATTERY_TEMPERATURE_PERFORMANCE ===");
  Serial.println("Reflash production firmware when done.");
  Serial.printf("Defaults: pwm=%d pulse_ms=%lu inter_cycle_ms=%lu auto_start=%d ntc_profile=%s\n",
                pulsePwm, (unsigned long)pulseMs, (unsigned long)interCycleMs, autoStart ? 1 : 0,
                batteryNtcProfile20k ? "R25_20k" : "R25_10k");
  Serial.println("Commands: START, STOP, STATUS, BATTERY_TEMP_DEBUG, SET:key=val, GET_CSV[:offset], "
                 "CLEAR_CSV");
  Serial.println("Battery NTC: R=10k*Vgpio/(3.3-Vgpio) always; SET:ntc_profile=10k|20k is lookup table only");
  Serial.println("Serial legend:");
  Serial.println("  BATT_TEMP_PERF_LIVE: ... batt_ntc_adc=GPIO5 mean raw 0-4095, batt_ntc_gpio_v, "
                 "batt_r_ohm, ...");
  Serial.println("  BATT_TEMP_PERF: one row per completed cycle (see field names on each line)");
  Serial.println("    cycle_ms=uptime_ms, batt_temp_c=pack NTC, heater_baseline/peak/end_c,");
  Serial.println("    batt_v_idle/min V, pwm 0-255, I_max/mean_a heater amps, cooldown_ms, flags");
  Serial.printf("  Live cadence: every %lums between pulses, every %lums while heater ON\n",
                (unsigned long)idleLogIntervalMs, (unsigned long)sampleIntervalMs);

  if (autoStart) {
    testRunning = true;
    testPhase = PHASE_BASELINE;
    phaseStartMs = millis();
    Serial.println("Auto-start: test running");
  }
}

void loop() {
  pollUsbCommands();
  serviceTestStateMachine();
  delay(5);
}
