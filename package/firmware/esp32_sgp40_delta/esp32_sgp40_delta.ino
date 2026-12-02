// SmartShelf relative VOC delta (ticks), not selective ethanol or ppm.
// Wiring: SDA GPIO 8, SCL GPIO 9. Optional SHT4x shares the I2C bus.
// Output (unchanged, parsed by SmartShelf.py):
//   WARMUP:<raw>            BASELINE_PROGRESS:n/30      BASELINE:<b>
//   DELTA:<ticks> RAW:<sraw> BASE:<baseline>
// Send Z + newline to re-zero by hand (shelf empty); never required.
//
// Fixes vs. the previous version:
//  1. A failed SGP40 read no longer stops output until someone sends Z (the
//     Mini PC never sends Z, so scans were held as "needs_sensor" forever).
//     After FAIL_LIMIT consecutive failures it re-warms and re-baselines on
//     its own; a single glitch just skips that sample.
//  2. Warm-up restored (60 s). With 0 the baseline was taken while the raw
//     signal was still rising, so baseline - raw stayed negative -> DELTA
//     clamped to 0.0 on every scan.
//  3. The baseline now follows clean air UP (raw above baseline means the air
//     is cleaner than when it was zeroed). Fruit VOCs only push raw down, so
//     this never hides a real reading, and a baseline accidentally taken
//     with fruit on the shelf heals once the shelf is empty.
//  4. Humidity/temperature are clamped to the sensor's range instead of
//     discarding the sample (a closed shelf with fruit easily exceeds 90%
//     RH, which used to drop every sample). A failed SHT4x read reuses the
//     last good values.
//  5. Ready right away after a reset. Opening the serial port (or the app
//     reconnecting) can reset the ESP32, which used to restart the whole
//     60 s warm-up + 30 s baseline even though the SGP40 stayed warm. The
//     baseline is now kept in RTC memory, which survives a reset but not a
//     power-off: after any reset other than power-on it is reused after a
//     RESUME_SETTLE_MS settle. A real power-on still warms up fully.
//     "STATUS: reset reason ..." is printed at every start for diagnosis.
#include <Arduino.h>
#include <esp_system.h>
#include <Wire.h>
#include <Adafruit_SGP40.h>
#include <Adafruit_SHT4x.h>
#include <math.h>

constexpr uint32_t SAMPLE_MS = 1000;
#ifndef SMARTSHELF_WARMUP_MS
#define SMARTSHELF_WARMUP_MS 60000
#endif
constexpr uint32_t FULL_WARMUP_MS = SMARTSHELF_WARMUP_MS;
constexpr uint32_t RESUME_SETTLE_MS = 3000;  // after a reset with the sensor still warm
constexpr uint32_t BASELINE_MAGIC = 0x53475034;  // "SGP4"
uint32_t warmupMs = FULL_WARMUP_MS;

// Survives resets (USB/serial reset, software, watchdog), not power-off.
RTC_NOINIT_ATTR uint32_t savedMagic;
RTC_NOINIT_ATTR float savedBaseline;
constexpr uint16_t BASELINE_SAMPLES = 30;
constexpr uint8_t FAIL_LIMIT = 3;          // consecutive read failures before recovery
constexpr float BASELINE_RISE_ALPHA = 0.05f;  // how fast the baseline follows cleaner air

Adafruit_SGP40 sgp;
Adafruit_SHT4x sht;
bool compensationEnabled = false;
bool baselineReady = false;
uint32_t warmupStarted = 0;
uint32_t nextSample = 0;
uint32_t baselineSum = 0;
uint16_t baselineCount = 0;
uint8_t consecutiveFailures = 0;
uint32_t lastShtWarning = 0;
float baseline = 0;
float lastTemperature = 25;
float lastHumidity = 50;

void saveBaseline() {
  savedBaseline = baseline;
  savedMagic = BASELINE_MAGIC;
}

void resetBaseline() {
  baselineReady = false;
  baselineSum = 0;
  baselineCount = 0;
  savedMagic = 0;  // a new baseline is being measured
}

const char* resetReasonName(esp_reset_reason_t r) {
  switch (r) {
    case ESP_RST_POWERON: return "power-on";
    case ESP_RST_EXT: return "external pin";
    case ESP_RST_SW: return "software";
    case ESP_RST_PANIC: return "crash";
    case ESP_RST_INT_WDT: case ESP_RST_TASK_WDT: case ESP_RST_WDT: return "watchdog";
    case ESP_RST_DEEPSLEEP: return "deep sleep";
    case ESP_RST_BROWNOUT: return "brownout";
    case ESP_RST_SDIO: return "SDIO";
#ifdef ESP_RST_USB
    case ESP_RST_USB: return "USB (serial port opened)";
#endif
    default: return "other";
  }
}

void handleCommands() {
  // Bounded nonblocking line parser: a partial line cannot stall sampling.
  static char command[8];
  static uint8_t length = 0;
  static bool overflow = false;
  for (uint8_t budget = 0; budget < 32 && Serial.available(); ++budget) {
    char c = Serial.read();
    if (c == '\r' || c == '\n') {
      if (!overflow && length == 1 && (command[0] == 'Z' || command[0] == 'z')) {
        resetBaseline();
        Serial.println("REZERO: keep shelf empty; collecting baseline");
      }
      length = 0;
      overflow = false;
    } else if (c != ' ' && c != '\t') {
      if (length < sizeof(command)) command[length++] = c;
      else overflow = true;
    }
  }
}

void readCompensation(uint32_t now) {
  if (!compensationEnabled) return;
  sensors_event_t humidity, temperature;
  bool ok = sht.getEvent(&humidity, &temperature) &&
            isfinite(temperature.temperature) && isfinite(humidity.relative_humidity);
  if (ok) {
    // The SGP40 accepts -45..130 C and 0..100 %RH: clamp, don't discard.
    lastTemperature = constrain(temperature.temperature, -45.0f, 130.0f);
    lastHumidity = constrain(humidity.relative_humidity, 0.0f, 100.0f);
  } else if (now - lastShtWarning >= 10000) {
    lastShtWarning = now;
    Serial.println("WARNING: SHT4x read failed; using last temperature/humidity");
  }
}

void setup() {
  Serial.begin(115200);
  Wire.begin(8, 9);
  Wire.setClock(100000);
  Wire.setTimeOut(100);
  if (!sgp.begin(&Wire)) {
    while (true) {
      Serial.println("ERROR: SGP40 not found; check wiring and restart");
      delay(1000);
    }
  }
  compensationEnabled = sht.begin(&Wire);
  if (compensationEnabled) {
    sht.setPrecision(SHT4X_HIGH_PRECISION);
    sht.setHeater(SHT4X_NO_HEATER);
    Serial.println("STATUS: SHT4x compensation enabled");
  } else {
    Serial.println("WARNING: no SHT4x; uncompensated VOC readings (25 C / 50% RH defaults)");
  }
  const esp_reset_reason_t reason = esp_reset_reason();
  Serial.print("STATUS: reset reason ");
  Serial.println(resetReasonName(reason));
  const bool warmSensor = reason != ESP_RST_POWERON && reason != ESP_RST_BROWNOUT;
  if (warmSensor && savedMagic == BASELINE_MAGIC && isfinite(savedBaseline) &&
      savedBaseline > 1000 && savedBaseline < 65535) {
    // The SGP40 kept its power: reuse the baseline, skip the long warm-up.
    baseline = savedBaseline;
    baselineReady = true;
    warmupMs = RESUME_SETTLE_MS;
    Serial.print("STATUS: sensor still warm; reusing baseline ");
    Serial.println(baseline, 1);
  } else {
    warmupMs = FULL_WARMUP_MS;
    savedMagic = 0;
    Serial.println("STATUS: keep shelf empty for warm-up and baseline capture");
  }
  warmupStarted = millis();
  nextSample = warmupStarted;
}

void loop() {
  handleCommands();
  uint32_t now = millis();
  if (static_cast<int32_t>(now - nextSample) < 0) {
    delay(1);
    return;
  }
  nextSample += SAMPLE_MS;
  // Do not burst measurements to catch up after an unexpected long stall.
  if (static_cast<int32_t>(now - nextSample) >= 0) nextSample = now + SAMPLE_MS;

  readCompensation(now);
  // Keep measuring every second so the hotplate stays conditioned.
  uint16_t raw = sgp.measureRaw(lastTemperature, lastHumidity);
  if (raw == 0) {
    Serial.println("ERROR: SGP40 read failed; sample discarded");
    if (++consecutiveFailures >= FAIL_LIMIT) {
      // Automatic recovery: re-warm and re-baseline, no Z needed.
      consecutiveFailures = 0;
      resetBaseline();
      warmupMs = FULL_WARMUP_MS;
      warmupStarted = millis();
      Serial.println("STATUS: keep shelf empty; recovery warm-up and new baseline");
    }
    return;
  }
  consecutiveFailures = 0;

  if (static_cast<uint32_t>(now - warmupStarted) < warmupMs) {
    Serial.print("WARMUP:");
    Serial.println(raw);
    return;
  }
  if (!baselineReady) {
    baselineSum += raw;
    Serial.print("BASELINE_PROGRESS:");
    Serial.print(baselineCount + 1);
    Serial.print("/");
    Serial.println(BASELINE_SAMPLES);
    if (++baselineCount == BASELINE_SAMPLES) {
      baseline = static_cast<float>(baselineSum) / BASELINE_SAMPLES;
      baselineReady = true;
      saveBaseline();
      Serial.print("BASELINE:");
      Serial.println(baseline, 1);
    }
    return;
  }

  // Cleaner air than the baseline: follow it up (never down -- fruit VOCs
  // lower the raw signal, and that drop is what DELTA measures).
  if (raw > baseline) {
    baseline += BASELINE_RISE_ALPHA * (raw - baseline);
    saveBaseline();
  }

  float delta = baseline - raw;
  Serial.print("DELTA:");
  Serial.print(delta < 0 ? 0.0f : delta, 1);
  Serial.print(" RAW:");
  Serial.print(raw);
  Serial.print(" BASE:");
  Serial.println(baseline, 1);
}
