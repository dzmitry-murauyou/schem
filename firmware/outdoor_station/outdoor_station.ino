/*
 * ============================================================================
 *  МЕТЕОСТАНЦИЯ ESP32 — УЛИЧНЫЙ БЛОК (BLE-МАЯК + DEEP SLEEP + DHT22)
 * ============================================================================
 *  Совместим с комнатным блоком: firmware/indoor_station/indoor_station.ino
 *  Совместим с Arduino ESP32 Core 2.x (2.0.17) и Core 3.x (3.0.x+)
 *  Сторонние библиотеки НЕ требуются (драйвер DHT22 встроен в скетч).
 *
 *  Подключение периферии к ESP32 DevKit V1 (30 pin):
 *    - Датчик DHT22 (AM2302):
 *        * VCC  -> 3V3 (НЕ на VIN!)
 *        * DATA -> GPIO4 + подтягивающий резистор 4,7 кОм на 3V3
 *                  (если DHT22 на готовой 3-пиновой платке, резистор обычно уже есть)
 *        * GND  -> GND
 *    - Кнопка синхронизации SB5 (принудительная отправка пакета, без подключения к GND):
 *        * Один контакт -> GPIO33 (вход пробуждения EXT0 с внутренней подтяжкой INPUT_PULLUP)
 *        * Второй контакт -> GPIO32 (виртуальная земля: OUTPUT LOW + rtc_gpio_hold_en в Deep Sleep)
 *        (допустим также внешний подтягивающий резистор 10 кОм с GPIO33 на 3V3)
 *    - Индикация передачи пакета:
 *        * Встроенный синий светодиод на плате ESP32 DevKit V1 (GPIO2, активный HIGH)
 *          мигает серией вспышек во время активного окна BLE-вещания.
 *    - Питание:
 *        * 3 x AAA (4,5 В) -> "+" на VIN, "-" на GND (при прошивке по USB батарейки отключать!)
 *        * Li-Ion 1x18650 напрямую на 3V3 НЕ ПОДКЛЮЧАТЬ (4,2 В спалит ESP32!).
 *          Для 18650 нужен либо 2x18650 на VIN, либо 1x18650 через стабилизатор 3,3 В
 *          с малым падением (HT7333 / MCP1700-3302) / повышайку 5 В на VIN.
 *
 *  В Arduino IDE выберите:
 *    - Board: "ESP32 Dev Module" (или "DOIT ESP32 DEVKIT V1")
 *    - Partition Scheme: "Default 4MB with spiffs" (или "Minimal SPIFFS" / "Huge APP")
 *    - Serial Monitor: 115200 baud
 * ============================================================================
 */

#include <Arduino.h>
#include <BLEDevice.h>
#include <esp_gap_ble_api.h>
#include <esp_sleep.h>
#include <esp_bt.h>
#include <driver/rtc_io.h>
#include <math.h>
#include <string.h>

// ============================================================================
//  1. НАСТРОЙКИ ПИТАНИЯ, ИНТЕРВАЛА И ПИНОВ
// ============================================================================
static const uint8_t  PIN_DHT_DATA       = 4;    // GPIO4  (DHT22 DATA + 4,7 кОм к 3V3)
static const uint8_t  PIN_BOARD_LED      = 2;    // GPIO2  (встроенный синий светодиод платы, активный HIGH)
static const uint8_t  PIN_SYNC_BTN       = 33;   // GPIO33 (SB5 вход: EXT0 + pull-up, RTC_GPIO)
static const uint8_t  PIN_SYNC_GND       = 32;   // GPIO32 (SB5 виртуальный GND: LOW + rtc_gpio_hold_en во сне)

static const uint32_t SLEEP_INTERVAL_S   = 60;   // период отправки данных в секундах (по проекту 60 с)
static const uint32_t BLE_ADV_WINDOW_MS  = 1800; // длительность BLE-вещания за 1 цикл, мс

// ============================================================================
//  2. СОХРАНЯЕМЫЕ В RTC-ПАМЯТИ ДАННЫЕ (НЕ СТИРАЮТСЯ В DEEP SLEEP)
// ============================================================================
RTC_DATA_ATTR static uint8_t  rtcSeq       = 0;
RTC_DATA_ATTR static uint32_t rtcBootCount = 0;

static portMUX_TYPE dhtMux = portMUX_INITIALIZER_UNLOCKED;
static volatile bool advRawDone = false;
static volatile int  advRawStatus = -1;
static volatile bool advStartDone = false;
static volatile int  advStartStatus = -1;

static void onOutdoorGapEvent(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t* param) {
  if (event == ESP_GAP_BLE_ADV_DATA_RAW_SET_COMPLETE_EVT && param != nullptr) {
    advRawStatus = (int)param->adv_data_raw_cmpl.status;
    advRawDone = true;
  } else if (event == ESP_GAP_BLE_ADV_START_COMPLETE_EVT && param != nullptr) {
    advStartStatus = (int)param->adv_start_cmpl.status;
    advStartDone = true;
  }
}

// ============================================================================
//  3. ВСПОМОГАТЕЛЬНЫЕ ФУНКЦИИ: CRC-8
// ============================================================================
static uint8_t calcCrc8(const uint8_t* data, size_t len) {
  uint8_t crc = 0xFF;
  for (size_t i = 0; i < len; ++i) {
    crc ^= data[i];
    for (uint8_t b = 0; b < 8; ++b) {
      crc = (crc & 0x80) ? (uint8_t)((crc << 1) ^ 0x31) : (uint8_t)(crc << 1);
    }
  }
  return crc;
}

// ============================================================================
//  4. ВСТРОЕННЫЙ ДРАЙВЕР ДАТЧИКА DHT22 (AM2302)
// ============================================================================
static bool dhtWaitLevel(uint8_t pin, int level, uint32_t timeoutUs, uint32_t* elapsedUs) {
  uint32_t start = micros();
  while (digitalRead(pin) != level) {
    if ((uint32_t)(micros() - start) > timeoutUs) {
      return false;
    }
  }
  if (elapsedUs != nullptr) {
    *elapsedUs = (uint32_t)(micros() - start);
  }
  return true;
}

static bool readDht22Once(uint8_t pin, float& outTempC, float& outHumPct) {
  uint8_t data[5] = {0, 0, 0, 0, 0};

  // Убедимся, что линия в покое (подтяжка к 3,3 В)
  pinMode(pin, INPUT_PULLUP);
  delayMicroseconds(50);
  if (digitalRead(pin) == LOW) {
    Serial.println(F("[DHT22] Line is LOW at idle (check wiring / 4.7k pullup to 3V3)!"));
    return false;
  }

  // Стартовый импульс: LOW >= 1 мс (делаем 2 мс для надёжности)
  pinMode(pin, OUTPUT);
  digitalWrite(pin, LOW);
  delay(2);

  // Отпускаем линию до входа в критическую секцию (без вызова pinMode внутри critical)
  pinMode(pin, INPUT_PULLUP);
  portENTER_CRITICAL(&dhtMux);

  uint8_t failStage = 0;
  uint8_t failBit   = 0;
  bool ok = true;

  // Если датчик ещё не опустил линию после старта — ждём перехода в LOW (до 120 мкс).
  // Если к моменту входа в critical датчик уже держит ответный LOW — сразу ждём HIGH (~80 мкс).
  if (digitalRead(pin) == HIGH) {
    if (!dhtWaitLevel(pin, LOW, 120, nullptr)) {
      ok = false;
      failStage = 1;
    }
  }
  if (ok && !dhtWaitLevel(pin, HIGH, 150, nullptr)) {
    ok = false;
    failStage = 2;
  }
  if (ok && !dhtWaitLevel(pin, LOW, 150, nullptr)) {
    ok = false;
    failStage = 3;
  }

  if (ok) {
    for (uint8_t i = 0; i < 40; ++i) {
      uint32_t tLow = 0, tHigh = 0;
      if (!dhtWaitLevel(pin, HIGH, 120, &tLow) ||
          !dhtWaitLevel(pin, LOW,  150, &tHigh)) {
        ok = false;
        failStage = 4;
        failBit = i;
        break;
      }
      (void)tLow;
      // У DHT22: логический '0' ~ 26..28 мкс HIGH, логическая '1' ~ 70 мкс HIGH
      data[i / 8] <<= 1;
      if (tHigh > 45UL) {
        data[i / 8] |= 1;
      }
    }
  }

  portEXIT_CRITICAL(&dhtMux);

  if (!ok) {
    Serial.printf("[DHT22] Timeout stage=%u bit=%u\n", (unsigned)failStage, (unsigned)failBit);
    return false;
  }

  uint8_t csum = (uint8_t)(data[0] + data[1] + data[2] + data[3]);
  if (csum != data[4]) {
    Serial.printf("[DHT22] CRC mismatch: calc=0x%02X got=0x%02X\n", csum, data[4]);
    return false;
  }

  uint16_t rawH = (uint16_t)(((uint16_t)data[0] << 8) | data[1]);
  uint16_t rawT = (uint16_t)((((uint16_t)(data[2] & 0x7F)) << 8) | data[3]);

  float hum  = (float)rawH * 0.1f;
  float temp = (float)rawT * 0.1f;
  if (data[2] & 0x80) {
    temp = -temp;
  }

  if (hum < 0.0f || hum > 100.0f || temp < -45.0f || temp > 85.0f) {
    Serial.printf("[DHT22] Out of range: T=%.1f H=%.1f\n", (double)temp, (double)hum);
    return false;
  }

  outTempC  = temp;
  outHumPct = hum;
  return true;
}

static bool readDht22WithRetry(uint8_t pin, bool coldBoot, float& outTempC, float& outHumPct) {
  // После подачи питания DHT22 требуется ~1 с на стабилизацию
  delay(coldBoot ? 1100UL : 250UL);

  for (uint8_t attempt = 1; attempt <= 3; ++attempt) {
    if (readDht22Once(pin, outTempC, outHumPct)) {
      return true;
    }
    Serial.printf("[DHT22] Attempt %u/3 failed\n", (unsigned)attempt);
    if (attempt < 3) {
      delay(2100UL);  // паспортный период опроса DHT22 >= 2 c
    }
  }
  return false;
}

// ============================================================================
//  5. ФОРМИРОВАНИЕ И ОТПРАВКА BLE-ПАКЕТА
// ============================================================================
static void broadcastWeatherPacket(bool sensorOk, float tempC, float humPct, bool manualSync, uint8_t seq) {
  // Формат 12 байт: [FF FF 'W' 'S' 0x01 seq t_lo t_hi h_lo h_hi flags crc8]
  // Запасной 13-й байт 0x00 гарантирует безопасное чтение в String(..., len)
  uint8_t pkt[13] = {0};
  pkt[0] = 0xFF;
  pkt[1] = 0xFF;
  pkt[2] = 'W';
  pkt[3] = 'S';
  pkt[4] = 0x01;
  pkt[5] = seq;

  int16_t  tRaw  = INT16_MIN;
  uint16_t hRaw  = 0xFFFF;
  uint8_t  flags = 0;

  if (sensorOk) {
    long tScaled = lroundf(tempC * 100.0f);
    long hScaled = lroundf(humPct * 10.0f);
    if (tScaled < -32767L) tScaled = -32767L;
    if (tScaled >  32767L) tScaled =  32767L;
    if (hScaled <      0L) hScaled =      0L;
    if (hScaled >   1000L) hScaled =   1000L;
    tRaw = (int16_t)tScaled;
    hRaw = (uint16_t)hScaled;
  } else {
    flags |= 0x01;  // ошибка датчика
  }

  if (manualSync) {
    flags |= 0x02;  // внеочередной пакет по кнопке SB5
  }

  pkt[6]  = (uint8_t)(tRaw & 0xFF);
  pkt[7]  = (uint8_t)((tRaw >> 8) & 0xFF);
  pkt[8]  = (uint8_t)(hRaw & 0xFF);
  pkt[9]  = (uint8_t)((hRaw >> 8) & 0xFF);
  pkt[10] = flags;
  pkt[11] = calcCrc8(&pkt[2], 9);

  Serial.printf("[BLE] Init & advertise seq=%u ok=%d T=%.2f H=%.1f flags=0x%02X crc=0x%02X\n",
                (unsigned)seq, (int)sensorOk,
                sensorOk ? (double)tempC : 0.0,
                sensorOk ? (double)humPct : 0.0,
                (unsigned)flags, (unsigned)pkt[11]);
  Serial.printf("[BLE] pkt: %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X\n",
                pkt[0], pkt[1], pkt[2], pkt[3], pkt[4], pkt[5],
                pkt[6], pkt[7], pkt[8], pkt[9], pkt[10], pkt[11]);

  // Сырой 28-байтный ADV-пакет (без зависимости от String / std::string):
  // [02 01 06] [0D FF <12 байт pkt>] [0A 09 "METEO-OUT"]
  uint8_t rawAdv[28] = {
    0x02, 0x01, 0x06,
    0x0D, 0xFF,
    pkt[0], pkt[1], pkt[2], pkt[3], pkt[4], pkt[5],
    pkt[6], pkt[7], pkt[8], pkt[9], pkt[10], pkt[11],
    0x0A, 0x09,
    'M', 'E', 'T', 'E', 'O', '-', 'O', 'U', 'T'
  };

  BLEDevice::init("METEO-OUT");
  BLEDevice::setCustomGapHandler(onOutdoorGapEvent);
  BLEDevice::setPower(ESP_PWR_LVL_P9, ESP_BLE_PWR_TYPE_DEFAULT);  // максимальная дальность (+9 дБм)
  BLEDevice::setPower(ESP_PWR_LVL_P9, ESP_BLE_PWR_TYPE_ADV);
  delay(60);

  advRawDone = false;
  advRawStatus = -1;
  esp_err_t eCfg = esp_ble_gap_config_adv_data_raw(rawAdv, sizeof(rawAdv));
  uint32_t tWait = millis();
  while (!advRawDone && (millis() - tWait) < 500UL) {
    delay(5);
  }
  if (eCfg != ESP_OK || !advRawDone || advRawStatus != 0) {
    delay(60);
    advRawDone = false;
    advRawStatus = -1;
    eCfg = esp_ble_gap_config_adv_data_raw(rawAdv, sizeof(rawAdv));
    tWait = millis();
    while (!advRawDone && (millis() - tWait) < 500UL) {
      delay(5);
    }
  }

  esp_ble_adv_params_t advParams;
  memset(&advParams, 0, sizeof(advParams));
  advParams.adv_int_min       = 0x0020;  // 20 мс
  advParams.adv_int_max       = 0x0030;  // 30 мс
  advParams.adv_type          = ADV_TYPE_IND;
  advParams.own_addr_type     = BLE_ADDR_TYPE_PUBLIC;
  advParams.peer_addr_type    = BLE_ADDR_TYPE_PUBLIC;
  advParams.channel_map       = ADV_CHNL_ALL;
  advParams.adv_filter_policy = ADV_FILTER_ALLOW_SCAN_ANY_CON_ANY;

  advStartDone = false;
  advStartStatus = -1;
  esp_err_t eStart = esp_ble_gap_start_advertising(&advParams);
  tWait = millis();
  while (!advStartDone && (millis() - tWait) < 500UL) {
    delay(5);
  }
  if (eStart != ESP_OK || !advStartDone || advStartStatus != 0) {
    delay(60);
    advStartDone = false;
    advStartStatus = -1;
    eStart = esp_ble_gap_start_advertising(&advParams);
    tWait = millis();
    while (!advStartDone && (millis() - tWait) < 500UL) {
      delay(5);
    }
  }
  Serial.printf("[BLE] raw_cfg=%d(cb=%d) start=%d(cb=%d) window=%lums\n",
                (int)eCfg, advRawStatus, (int)eStart, advStartStatus,
                (unsigned long)BLE_ADV_WINDOW_MS);

  // Мигаем вторым (синим) встроенным светодиодом ESP32 (GPIO2) во время отправки пакета
  pinMode(PIN_BOARD_LED, OUTPUT);
  const uint32_t halfPeriodMs = 150UL;
  uint32_t advStartMs = millis();
  bool ledOn = true;
  digitalWrite(PIN_BOARD_LED, HIGH);
  while ((uint32_t)(millis() - advStartMs) < BLE_ADV_WINDOW_MS) {
    uint32_t remMs = BLE_ADV_WINDOW_MS - (uint32_t)(millis() - advStartMs);
    uint32_t stepMs = (remMs < halfPeriodMs) ? remMs : halfPeriodMs;
    if (stepMs > 0) delay(stepMs);
    ledOn = !ledOn;
    digitalWrite(PIN_BOARD_LED, ledOn ? HIGH : LOW);
  }
  digitalWrite(PIN_BOARD_LED, LOW);

  esp_ble_gap_stop_advertising();
  delay(50);
  BLEDevice::setCustomGapHandler(nullptr);
  BLEDevice::deinit(false);
}

// ============================================================================
//  6. ПЕРЕХОД В ГЛУБОКИЙ СОН (DEEP SLEEP)
// ============================================================================
static void goToDeepSleep() {
  // Если кнопку SB5 всё ещё держат нажатой — дождёмся отпускания (до 3 с),
  // чтобы после засыпания EXT0 не разбудил плату мгновенно повторно.
  uint32_t waitStart = millis();
  while (digitalRead(PIN_SYNC_BTN) == LOW && (millis() - waitStart) < 3000UL) {
    delay(20);
  }
  delay(20);

  // Отключаем вывод датчика и синий светодиод (strapping GPIO2) перед сном
  digitalWrite(PIN_BOARD_LED, LOW);
  pinMode(PIN_BOARD_LED, INPUT);
  pinMode(PIN_DHT_DATA, INPUT);

  // Удерживаем виртуальную землю кнопки SB5 (GPIO32 = LOW) в течение Deep Sleep
  rtc_gpio_hold_dis(GPIO_NUM_32);
  rtc_gpio_init(GPIO_NUM_32);
  rtc_gpio_set_direction(GPIO_NUM_32, RTC_GPIO_MODE_OUTPUT_ONLY);
  rtc_gpio_pullup_dis(GPIO_NUM_32);
  rtc_gpio_pulldown_dis(GPIO_NUM_32);
  rtc_gpio_set_level(GPIO_NUM_32, 0);
  rtc_gpio_hold_en(GPIO_NUM_32);

  // Настраиваем пробуждение по таймеру и по нажатию SB5 (LOW на GPIO33)
  rtc_gpio_init(GPIO_NUM_33);
  rtc_gpio_set_direction(GPIO_NUM_33, RTC_GPIO_MODE_INPUT_ONLY);
  rtc_gpio_pullup_en(GPIO_NUM_33);
  rtc_gpio_pulldown_dis(GPIO_NUM_33);
  esp_sleep_pd_config(ESP_PD_DOMAIN_RTC_PERIPH, ESP_PD_OPTION_ON);
  esp_sleep_enable_timer_wakeup((uint64_t)SLEEP_INTERVAL_S * 1000000ULL);
  esp_sleep_enable_ext0_wakeup(GPIO_NUM_33, 0);

  Serial.printf("[SLEEP] Deep sleep for %lu s (SB5=GPIO33/GPIO32 wakeup enabled)...\n",
                (unsigned long)SLEEP_INTERVAL_S);
  Serial.flush();
  esp_deep_sleep_start();
}

// ============================================================================
//  7. SETUP / LOOP (В DEEP SLEEP ВЕСЬ ЦИКЛ ВЫПОЛНЯЕТСЯ В SETUP)
// ============================================================================
void setup() {
  Serial.begin(115200);
  delay(80);

  // Возвращаем виртуальный GND (GPIO32) и вход кнопки SB5 (GPIO33) из RTC-режима
  rtc_gpio_hold_dis(GPIO_NUM_32);
  rtc_gpio_deinit(GPIO_NUM_32);
  pinMode(PIN_SYNC_GND, OUTPUT);
  digitalWrite(PIN_SYNC_GND, LOW);

  rtc_gpio_deinit(GPIO_NUM_33);
  pinMode(PIN_SYNC_BTN, INPUT_PULLUP);
  delayMicroseconds(50);

  esp_sleep_wakeup_cause_t wakeCause = esp_sleep_get_wakeup_cause();
  bool manualSync = (wakeCause == ESP_SLEEP_WAKEUP_EXT0) || (digitalRead(PIN_SYNC_BTN) == LOW);
  bool coldBoot   = (wakeCause == ESP_SLEEP_WAKEUP_UNDEFINED);

  rtcBootCount++;
  rtcSeq++;

  Serial.printf("\n[METEO-OUT] Boot #%lu seq=%u wake=%d manual=%d\n",
                (unsigned long)rtcBootCount, (unsigned)rtcSeq,
                (int)wakeCause, (int)manualSync);

  float tempC = NAN, humPct = NAN;
  bool ok = readDht22WithRetry(PIN_DHT_DATA, coldBoot, tempC, humPct);
  if (ok) {
    Serial.printf("[DHT22] OK: T=%.1f C, H=%.1f %%\n", (double)tempC, (double)humPct);
  } else {
    Serial.println(F("[DHT22] ERROR: no response or bad checksum!"));
  }

  broadcastWeatherPacket(ok, tempC, humPct, manualSync, rtcSeq);
  goToDeepSleep();
}

void loop() {
  // Сюда выполнение не доходит, т.к. setup() переводит ESP32 в Deep Sleep
}
