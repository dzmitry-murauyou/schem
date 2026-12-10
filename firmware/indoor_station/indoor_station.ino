/*
 * ============================================================================
 *  Двухблочная метеостанция на ESP32 — ПРОШИВКА КОМНАТНОГО (ВНУТРЕННЕГО) БЛОКА
 * ============================================================================
 *  Плата:      ESP32 DevKit V1 (30 pin, ESP32-WROOM-32)
 *  Среда:      Arduino IDE (поддержка ESP32 Arduino Core 2.x и 3.x)
 *  Внешние библиотеки НЕ требуются (все драйверы I2C/DS1302/LCD встроенные).
 *
 *  Подключение выводов (согласно таблице 4.1 пояснительной записки и netlist):
 *    - I2C (100 кГц): SDA = GPIO21, SCL = GPIO22
 *        * AHT20 (0x38) — температура и влажность в помещении
 *        * BMP280 (0x76 / 0x77) — атмосферное давление
 *        * LCD 2004 с PCF8574 (автопоиск 0x27 / 0x3F) — дисплей 20x4
 *    - Часы DS1302 (3-проводной интерфейс):
 *        * RST (CE) = GPIO16
 *        * DAT (IO) = GPIO17
 *        * CLK      = GPIO19
 *    - Кнопки управления (активный LOW, внутренняя подтяжка INPUT_PULLUP):
 *        * SB1 MENU = GPIO27
 *        * SB2 UP   = GPIO14
 *        * SB3 DOWN = GPIO13
 *        * SB4 BACK = GPIO23
 *    - Светодиоды (активный HIGH, с учётом фактической распайки на плате):
 *        * HL1 Красный (тревога / ошибка)      = GPIO25
 *        * HL2 Зелёный (статус / сердцебиение) = GPIO26
 *        * HL3 Синий   (приём BLE-пакета)      = GPIO33
 *    - Звук (пассивный пьезоизлучатель через 330 Ом на GND):
 *        * HA1 BUZZER = GPIO18
 *
 *  Формат BLE Advertising (Manufacturer Specific Data, 12 байт) от уличного блока:
 *    [0..1]  0xFF, 0xFF        — тестовый Company ID (little-endian 0xFFFF)
 *    [2..3]  'W', 'S' (0x57, 0x53) — сигнатура метеостанции
 *    [4]     0x01              — версия протокола
 *    [5]     seq (uint8_t)     — счётчик пакетов уличного блока
 *    [6..7]  temp_x100 (int16) — температура * 100 (например -1234 = -12.34 °C), INT16_MIN = ошибка
 *    [8..9]  hum_x10  (uint16) — влажность * 10 (например 654 = 65.4 %), 0xFFFF = ошибка
 *    [10]    flags (uint8_t)   — bit0: ошибка DHT22; bit1: внеочередной пакет по кнопке SB5
 *    [11]    crc8 (uint8_t)    — CRC-8 (полином 0x31, init 0xFF) по байтам [2..10]
 * ============================================================================
 */

#include <Arduino.h>
#include <esp_system.h>
#include <Wire.h>
#include <Preferences.h>
#include <BLEDevice.h>
#include <BLEUtils.h>
#include <BLEScan.h>
#include <BLEAdvertisedDevice.h>
#include <esp_gap_ble_api.h>
#include <esp_bt.h>
#include <math.h>
#include <string.h>

// ============================================================================
//  1. НАЗНАЧЕНИЕ ВЫВОДОВ (GPIO)
// ============================================================================
static const uint8_t PIN_I2C_SDA   = 21;
static const uint8_t PIN_I2C_SCL   = 22;

static const uint8_t PIN_RTC_RST   = 16;
static const uint8_t PIN_RTC_DAT   = 17;
static const uint8_t PIN_RTC_CLK   = 19;

static const uint8_t PIN_LED_RED   = 25;  // HL1 (на плате физически красный)
static const uint8_t PIN_LED_GREEN = 26;  // HL2 (на плате физически зелёный)
static const uint8_t PIN_LED_BLUE  = 33;  // HL3 (на плате физически синий)
static const uint8_t PIN_BUZZER    = 18;  // HA1

// Каналы аппаратного ШИМ (LEDC) для плавной регулировки яркости светодиодов (таймеры 2 и 3,
// не пересекаются с таймером 0/каналом 0, который по умолчанию использует tone() для зуммера)
static const uint32_t LED_PWM_FREQ_HZ = 5000UL;
static const uint8_t  LED_PWM_RES_BIT = 8;
static const uint8_t  LED_CH_RED      = 4;
static const uint8_t  LED_CH_GREEN    = 5;
static const uint8_t  LED_CH_BLUE     = 6;

static const uint8_t PIN_BTN_MENU  = 27;  // SB1
static const uint8_t PIN_BTN_UP    = 14;  // SB2
static const uint8_t PIN_BTN_DOWN  = 13;  // SB3
static const uint8_t PIN_BTN_BACK  = 23;  // SB4 (перенесено с GPIO32 на GPIO23)

// Тайминги и параметры
static const uint32_t BLE_TIMEOUT_MS         = 180000UL;  // 180 с (согласно табл. 3.2 записки)
static const uint32_t SENSOR_PERIOD_MS       = 2000UL;    // опрос AHT20/BMP280 каждые 2 с
static const uint32_t BLE_SCAN_TIME_S        = 10;        // окно неблокирующего BLE-скана (10 с с автоперезапуском)
static const uint32_t STATS_SAVE_INTERVAL_MS = 600000UL;  // запись min/max статистики в NVS не чаще раз в 10 мин
static const uint32_t PRESS_STEP_MS          = 300000UL;  // шаг истории барометра (5 мин)
static const uint8_t  PRESS_HIST_LEN         = 37;        // 36 * 5 мин = 3 часа истории давления
static const uint32_t CHART_STEP_MS          = 2700000UL; // шаг графика давления (45 мин)
static const uint8_t  CHART_LEN              = 16;        // 16 * 45 мин = 12 часов для графика LCD
static const uint32_t NIGHT_WAKE_MS          = 20000UL;   // пробуждение экрана в ночном режиме по кнопке (20 с)
static const uint32_t AUTO_PAGE_INTERVAL_MS  = 8000UL;    // интервал автоперелистывания страниц в режиме Auto-Page
static const uint32_t AUTO_PAGE_PAUSE_MS     = 30000UL;   // пауза автоперелистывания после ручного нажатия кнопки
static const uint8_t  ALARM_SNOOZE_MIN       = 5;         // длительность отсрочки будильника (Snooze), мин
static const uint32_t ALARM_MAX_RING_MS      = 180000UL;  // автоотключение будильника через 3 минуты
static const uint8_t  OUT_HIST_LEN           = 12;        // история уличной температуры для расчёта тренда °C/ч
static const uint32_t I2C_RECOVER_COOLDOWN_MS = 15000UL;  // пауза между автопопытками восстановления I2C-датчиков

// ============================================================================
//  2. ПОЛЬЗОВАТЕЛЬСКИЕ ТИПЫ И СТРУКТУРЫ (ОБЪЯВЛЕНЫ ДО ФУНКЦИЙ ДЛЯ ARDUINO IDE)
// ============================================================================
struct DateTime {
  uint8_t  sec;
  uint8_t  min;
  uint8_t  hour;
  uint8_t  day;
  uint8_t  month;
  uint16_t year;
};

struct Settings {
  bool    backlightOn;
  bool    keyBeep;
  bool    alarmEnabled;
  uint8_t alarmHour;
  uint8_t alarmMin;
  bool    alertsEnabled;
  int16_t inTempMinC;
  int16_t inTempMaxC;
  int16_t outTempMinC;
  int16_t outTempMaxC;
  uint8_t inHumMaxPct;
  bool    nightModeEnabled;
  uint8_t nightStartHour;
  uint8_t nightEndHour;
  int8_t  inTempOffHalfC;   // поправка T в помещении в шагах по 0.5 °C (-20..+20)
  int8_t  inHumOffsetPct;   // поправка влажности в помещении в % (-25..+25)
  int16_t altitudeM;        // высота над уровнем моря в м (0..3000)
  bool    hourChime;        // дневной мягкий сигнал начала часа
  bool    autoPage;         // автоперелистывание страниц главного экрана
  uint8_t ledBrightPct;     // программная яркость светодиодов HL1..HL3 в % (5..100)
};

struct Stats {
  float minInT, maxInT;
  float minInH, maxInH;
  float minPressMmHg, maxPressMmHg;
  float minOutT, maxOutT;
  float minOutH, maxOutH;
  bool  hasIn;
  bool  hasPress;
  bool  hasOut;
};

struct OutdoorData {
  bool     hasPacket;
  bool     sensorError;
  bool     manualSync;
  uint8_t  seq;
  float    tempC;
  float    humPct;
  int      rssi;
  uint32_t lastRxMs;
  bool     newEvent;
};

enum ScreenState : uint8_t {
  SCR_MAIN = 0,
  SCR_MENU,
  SCR_EDIT_TIME,
  SCR_EDIT_ALARM,
  SCR_EDIT_LIMITS,
  SCR_EDIT_NIGHT,
  SCR_CALIBRATION,
  SCR_VIEW_STATS,
  SCR_DIAGNOSTICS
};

enum ButtonId : uint8_t { BTN_NONE = 0, BTN_MENU, BTN_UP, BTN_DOWN, BTN_BACK };

struct ButtonTracker {
  uint8_t  pin;
  ButtonId id;
  bool     lastRaw;
  bool     stableState;
  uint32_t lastChangeMs;
  uint32_t pressedSinceMs;
  uint32_t lastRepeatMs;
  bool     allowRepeat;
};

struct ForecastInfo {
  bool        valid;
  bool        hasTrend;
  bool        preliminary;
  bool        stormWarn;
  uint16_t    elapsedMin;
  float       dp3hHpa;
  float       pSeaHpa;
  char        arrow;
  const char* code4;
  const char* desc;
};

struct VentInfo {
  bool        hasInDew;
  bool        hasOutData;
  bool        condenseRisk;
  bool        frostWarn;
  bool        iceRisk;
  float       dewInC;
  float       ahInGm3;
  float       ahOutGm3;
  float       ahDiffGm3;    // ahOut - ahIn
  const char* advice8;      // до 8 символов: OPEN OK / NO SHUT / DRY AIR / SHRT VNT / WAIT BLE
  const char* comfort;
};

struct OutTempSample {
  uint32_t ms;
  float    tempC;
};

// ============================================================================
//  2.1. ВСПОМОГАТЕЛЬНАЯ ФУНКЦИЯ CRC-8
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
//  3. ДРАЙВЕР ДИСПЛЕЯ LCD 2004 ЧЕРЕЗ I2C-АДАПТЕР PCF8574 (0x27 / 0x3F)
// ============================================================================
class Lcd2004I2C {
public:
  bool begin() {
    _addr = probeAddress();
    _present = (_addr != 0);
    if (!_present) return false;

    delay(50);
    writeExpander(_backlight ? BL_BIT : 0x00);
    delay(20);

    // Стандартная последовательность инициализации HD44780 в 4-битном режиме
    write4Bits(0x30);
    delayMicroseconds(4500);
    write4Bits(0x30);
    delayMicroseconds(150);
    write4Bits(0x30);
    delayMicroseconds(150);
    write4Bits(0x20);
    delayMicroseconds(150);

    command(0x28);  // 4-bit, 2+ lines, 5x8 font
    command(0x08);  // Display OFF
    clear();
    command(0x06);  // Entry mode: increment
    command(0x0C);  // Display ON, cursor OFF, blink OFF

    _sparkMode = false;
    loadCustomChars();
    return true;
  }

  bool isPresent() const { return _present; }
  uint8_t address() const { return _addr; }

  void setBacklight(bool on) {
    _backlight = on;
    if (_present) writeExpander(_backlight ? BL_BIT : 0x00);
  }
  bool getBacklight() const { return _backlight; }

  void clear() {
    for (uint8_t r = 0; r < 4; ++r) {
      memset(_cache[r], ' ', 20);
      _cache[r][20] = '\0';
    }
    if (!_present) return;
    command(0x01);
    delayMicroseconds(2000);
  }

  void printLine(uint8_t row, const char* text) {
    if (!_present || row >= 4) return;
    char buf[21];
    size_t len = strlen(text);
    for (uint8_t i = 0; i < 20; ++i) {
      buf[i] = (i < len && text[i] != '\0') ? text[i] : ' ';
    }
    buf[20] = '\0';

    if (memcmp(_cache[row], buf, 20) == 0) return;  // без перерисовки неизменной строки
    memcpy(_cache[row], buf, 21);

    static const uint8_t rowOffsets[4] = {0x00, 0x40, 0x14, 0x54};
    command((uint8_t)(0x80 | rowOffsets[row]));
    for (uint8_t i = 0; i < 20; ++i) {
      writeChar((uint8_t)buf[i]);
    }
  }

  void fillTestPattern() {
    if (!_present) return;
    for (uint8_t r = 0; r < 4; ++r) {
      char line[21];
      memset(line, '#', 20);
      line[20] = '\0';
      printLine(r, line);
    }
  }

private:
  static const uint8_t RS_BIT = 0x01;
  static const uint8_t EN_BIT = 0x04;
  static const uint8_t BL_BIT = 0x08;

  uint8_t _addr = 0;
  bool _present = false;
  bool _backlight = true;
  char _cache[4][21] = {{0}};

  uint8_t probeAddress() {
    const uint8_t candidates[2] = {0x27, 0x3F};
    for (uint8_t a : candidates) {
      Wire.beginTransmission(a);
      if (Wire.endTransmission() == 0) return a;
    }
    return 0;
  }

  void writeExpander(uint8_t data) {
    Wire.beginTransmission(_addr);
    Wire.write(data | (_backlight ? BL_BIT : 0x00));
    Wire.endTransmission();
  }

  void pulseEnable(uint8_t data) {
    writeExpander((uint8_t)(data | EN_BIT));
    delayMicroseconds(1);
    writeExpander((uint8_t)(data & ~EN_BIT));
    delayMicroseconds(40);
  }

  void write4Bits(uint8_t value) {
    writeExpander(value);
    pulseEnable(value);
  }

  void send(uint8_t value, uint8_t mode) {
    uint8_t highNib = (uint8_t)(value & 0xF0);
    uint8_t lowNib  = (uint8_t)((value << 4) & 0xF0);
    write4Bits((uint8_t)(highNib | mode));
    write4Bits((uint8_t)(lowNib | mode));
  }

  void command(uint8_t cmd) { send(cmd, 0x00); }
  void writeChar(uint8_t ch) { send(ch, RS_BIT); }

  void createChar(uint8_t slot, const uint8_t charmap[8]) {
    command((uint8_t)(0x40 | ((slot & 0x07) << 3)));
    for (uint8_t i = 0; i < 8; ++i) writeChar(charmap[i]);
  }

  void loadCustomChars() {
    // \x01: символ градуса °
    static const uint8_t degGlyph[8]  = {0x06, 0x09, 0x09, 0x06, 0x00, 0x00, 0x00, 0x00};
    // \x02: антенна BLE
    static const uint8_t bleGlyph[8]  = {0x04, 0x15, 0x0E, 0x04, 0x04, 0x04, 0x0E, 0x00};
    // \x03: колокольчик будильника
    static const uint8_t bellGlyph[8] = {0x04, 0x0E, 0x0E, 0x0E, 0x1F, 0x00, 0x04, 0x00};
    // \x04: стрелка курсора меню >
    static const uint8_t arrGlyph[8]  = {0x08, 0x0C, 0x0E, 0x0F, 0x0E, 0x0C, 0x08, 0x00};
    // \x05: тренд давления вверх-вправо (рост)
    static const uint8_t upTrGlyph[8] = {0x00, 0x0F, 0x03, 0x05, 0x09, 0x10, 0x00, 0x00};
    // \x06: тренд давления вниз-вправо (падение)
    static const uint8_t dnTrGlyph[8] = {0x00, 0x10, 0x09, 0x05, 0x03, 0x0F, 0x00, 0x00};
    // \x07: стабильное давление ->
    static const uint8_t stTrGlyph[8] = {0x00, 0x04, 0x02, 0x1F, 0x02, 0x04, 0x00, 0x00};

    createChar(1, degGlyph);
    createChar(2, bleGlyph);
    createChar(3, bellGlyph);
    createChar(4, arrGlyph);
    createChar(5, upTrGlyph);
    createChar(6, dnTrGlyph);
    createChar(7, stTrGlyph);
    command(0x80);
  }

  void loadSparkChars() {
    // Слоты \x01..\x07 — столбики высотой 1..7 пикселей (8-й уровень = встроенный \xFF)
    for (uint8_t h = 1; h <= 7; ++h) {
      uint8_t glyph[8] = {0};
      for (uint8_t r = (uint8_t)(8 - h); r < 8; ++r) {
        glyph[r] = 0x1F;
      }
      createChar(h, glyph);
    }
    command(0x80);
  }

public:
  void setSparkCharset(bool enable) {
    if (!_present || _sparkMode == enable) return;
    _sparkMode = enable;
    if (enable) loadSparkChars();
    else        loadCustomChars();
    memset(_cache, 0, sizeof(_cache));
  }

private:
  bool _sparkMode = false;
};

// ============================================================================
//  4. ДРАЙВЕР ДАТЧИКА AHT20 (I2C 0x38, НЕБЛОКИРУЮЩИЙ ОПРОС)
// ============================================================================
class Aht20Sensor {
public:
  static const uint8_t I2C_ADDR = 0x38;

  bool begin() {
    delay(40);
    Wire.beginTransmission(I2C_ADDR);
    if (Wire.endTransmission() != 0) {
      _present = false;
      return false;
    }
    _present = true;
    uint8_t st = readStatus();
    if ((st & 0x08) == 0) {
      Wire.beginTransmission(I2C_ADDR);
      Wire.write(0xBE);
      Wire.write(0x08);
      Wire.write(0x00);
      Wire.endTransmission();
      delay(10);
    }
    return true;
  }

  bool isPresent() const { return _present; }

  bool trigger() {
    if (!_present) return false;
    Wire.beginTransmission(I2C_ADDR);
    Wire.write(0xAC);
    Wire.write(0x33);
    Wire.write(0x00);
    if (Wire.endTransmission() != 0) {
      _valid = false;
      return false;
    }
    _measuring = true;
    _triggerMs = millis();
    return true;
  }

  // Возвращает true, когда новое измерение завершено (через >= 85 мс после trigger)
  bool poll(float& outTemp, float& outHum) {
    if (!_measuring) return false;
    if (millis() - _triggerMs < 85UL) return false;

    uint8_t d[7] = {0};
    uint8_t n = Wire.requestFrom((uint8_t)I2C_ADDR, (uint8_t)7);
    if (n < 7) {
      if (millis() - _triggerMs > 150UL) {
        _measuring = false;
        _valid = false;
      }
      return false;
    }
    for (uint8_t i = 0; i < 7; ++i) d[i] = Wire.read();

    if (d[0] & 0x80) {  // датчик ещё занят
      if (millis() - _triggerMs > 150UL) {
        _measuring = false;
        _valid = false;
      }
      return false;
    }
    _measuring = false;

    if (calcCrc8(d, 6) != d[6]) {
      _valid = false;
      return false;
    }

    uint32_t rawH = ((uint32_t)d[1] << 12) | ((uint32_t)d[2] << 4) | ((uint32_t)(d[3] >> 4));
    uint32_t rawT = (((uint32_t)(d[3] & 0x0F)) << 16) | ((uint32_t)d[4] << 8) | (uint32_t)d[5];

    float hum  = (float)rawH * 100.0f / 1048576.0f;
    float temp = (float)rawT * 200.0f / 1048576.0f - 50.0f;

    if (hum < 0.0f) hum = 0.0f;
    if (hum > 100.0f) hum = 100.0f;
    if (temp < -40.0f || temp > 85.0f) {
      _valid = false;
      return false;
    }

    _temp = temp;
    _hum  = hum;
    _valid = true;
    outTemp = _temp;
    outHum  = _hum;
    return true;
  }

  bool isMeasuring() const { return _measuring; }
  bool isValid() const { return _valid; }

private:
  bool _present = false;
  bool _measuring = false;
  bool _valid = false;
  uint32_t _triggerMs = 0;
  float _temp = NAN;
  float _hum  = NAN;

  uint8_t readStatus() {
    Wire.beginTransmission(I2C_ADDR);
    Wire.write(0x71);
    if (Wire.endTransmission() != 0) return 0;
    if (Wire.requestFrom((uint8_t)I2C_ADDR, (uint8_t)1) < 1) return 0;
    return Wire.read();
  }
};

// ============================================================================
//  5. ДРАЙВЕР БАРОМЕТРА BMP280 (I2C 0x76 ИЛИ 0x77)
// ============================================================================
class Bmp280Sensor {
public:
  bool begin() {
    const uint8_t addrs[2] = {0x76, 0x77};
    _addr = 0;
    _chipId = 0;
    _valid = false;
    for (uint8_t a : addrs) {
      uint8_t id = read8(a, 0xD0);
      if (id == 0x58 || id == 0x60) {  // 0x58 = BMP280, 0x60 = BME280
        _addr = a;
        _chipId = id;
        break;
      }
    }
    if (_addr == 0) {
      _present = false;
      return false;
    }
    _present = true;

    // Мягкий сброс и ожидание завершения копирования калибровки из NVM (status.im_update == 0)
    if (!write8(0xE0, 0xB6)) {
      return false;
    }
    delay(5);
    uint32_t rstWaitMs = millis();
    while ((read8(_addr, 0xF3) & 0x01) != 0 && (millis() - rstWaitMs) < 50UL) {
      delay(2);
    }
    delay(5);

    // Пословное чтение калибровки (0x88..0x9F) как в Adafruit_BMP280 + двойная сверка:
    // на ряде модулей 24-байтный burst read искажает часть коэффициентов, что сбивает давление.
    uint16_t w1[12] = {0};
    uint16_t w2[12] = {0};
    bool calOk = false;
    for (uint8_t attempt = 0; attempt < 5; ++attempt) {
      if (!readCalWords(w1)) {
        delay(5);
        continue;
      }
      delay(2);
      if (!readCalWords(w2)) {
        delay(5);
        continue;
      }
      bool same = true;
      for (uint8_t i = 0; i < 12; ++i) {
        if (w1[i] != w2[i]) {
          same = false;
          break;
        }
      }
      if (!same) {
        delay(5);
        continue;
      }
      bool sane = (w1[0] != 0 && w1[0] != 0xFFFFU &&
                   w1[3] != 0 && w1[3] != 0xFFFFU &&
                   (w1[1] != 0 || w1[2] != 0) &&
                   (w1[4] != 0 || w1[5] != 0));
      if (sane) {
        calOk = true;
        break;
      }
      delay(5);
    }
    if (!calOk) {
      return false;
    }

    _digT1 = (uint16_t)w1[0];
    _digT2 = (int16_t)w1[1];
    _digT3 = (int16_t)w1[2];
    _digP1 = (uint16_t)w1[3];
    _digP2 = (int16_t)w1[4];
    _digP3 = (int16_t)w1[5];
    _digP4 = (int16_t)w1[6];
    _digP5 = (int16_t)w1[7];
    _digP6 = (int16_t)w1[8];
    _digP7 = (int16_t)w1[9];
    _digP8 = (int16_t)w1[10];
    _digP9 = (int16_t)w1[11];

    // Согласно даташиту Bosch (разд. 4.3.5), регистр config (0xF5) надёжно записывается только в Sleep mode
    if (!applyConfig()) {
      return false;
    }

    // Дождаться окончания первого преобразования (osrs_t=x2, osrs_p=x16 -> до ~43 мс)
    delay(45);
    uint32_t measWaitMs = millis();
    while ((read8(_addr, 0xF3) & 0x08) != 0 && (millis() - measWaitMs) < 100UL) {
      delay(5);
    }
    return true;
  }

  bool isPresent() const { return _present; }
  uint8_t address() const { return _addr; }
  uint8_t chipId() const { return _chipId; }

  bool read(float& outTempC, float& outPressHpa, float& outPressMmHg) {
    if (!_present || _digT1 == 0 || _digP1 == 0) return false;
    uint8_t d[6] = {0};
    if (!readBytes(0xF7, d, 6)) {
      _valid = false;
      return false;
    }

    int32_t adcP = ((int32_t)d[0] << 12) | ((int32_t)d[1] << 4) | ((int32_t)d[2] >> 4);
    int32_t adcT = ((int32_t)d[3] << 12) | ((int32_t)d[4] << 4) | ((int32_t)d[5] >> 4);
    _lastAdcP = adcP;
    _lastAdcT = adcT;

    if (adcP == 0x80000 || adcT == 0x80000 ||
        adcP <= 0 || adcT <= 0 ||
        adcP >= 0xFFFFF || adcT >= 0xFFFFF) {
      // Если датчик сбросился в Sleep mode — переинициализируем рабочие регистры
      _ctrlMeas = read8(_addr, 0xF4);
      if ((_ctrlMeas & 0x03) == 0) {
        applyConfig();
      }
      _valid = false;
      return false;
    }

    // Расчёт температуры (Bosch compensation)
    int32_t var1 = ((((adcT >> 3) - ((int32_t)_digT1 << 1))) * ((int32_t)_digT2)) >> 11;
    int32_t var2 = (((((adcT >> 4) - ((int32_t)_digT1)) * ((adcT >> 4) - ((int32_t)_digT1))) >> 12) *
                    ((int32_t)_digT3)) >> 14;
    int32_t tFine = var1 + var2;
    float tempC = ((tFine * 5 + 128) >> 8) / 100.0f;

    // Расчёт давления (64-битная формула Bosch без левых сдвигов отрицательных чисел)
    int64_t pVar1 = ((int64_t)tFine) - 128000;
    int64_t pVar2 = pVar1 * pVar1 * (int64_t)_digP6;
    pVar2 = pVar2 + ((pVar1 * (int64_t)_digP5) * 131072LL);
    pVar2 = pVar2 + (((int64_t)_digP4) * 34359738368LL);
    pVar1 = ((pVar1 * pVar1 * (int64_t)_digP3) >> 8) + ((pVar1 * (int64_t)_digP2) * 4096LL);
    pVar1 = (((((int64_t)1) << 47) + pVar1) * ((int64_t)_digP1)) >> 33;
    if (pVar1 == 0) {
      _valid = false;
      return false;
    }

    int64_t p = 1048576 - adcP;
    p = (((p << 31) - pVar2) * 3125) / pVar1;
    pVar1 = (((int64_t)_digP9) * (p >> 13) * (p >> 13)) >> 25;
    pVar2 = (((int64_t)_digP8) * p) >> 19;
    p = ((p + pVar1 + pVar2) >> 8) + (((int64_t)_digP7) * 16LL);

    float pa = (float)p / 256.0f;
    float hpa = pa / 100.0f;
    float mmhg = pa * 0.00750062f;

    _lastTempC = tempC;
    _lastPressHpa = hpa;
    _lastPressMm = mmhg;

    if (tempC < -45.0f || tempC > 85.0f || hpa < 300.0f || hpa > 1100.0f) {
      _valid = false;
      return false;
    }

    _valid = true;
    outTempC = tempC;
    outPressHpa = hpa;
    outPressMmHg = mmhg;
    return true;
  }

  bool isValid() const { return _valid; }
  uint16_t digT1() const { return _digT1; }
  int16_t  digT2() const { return _digT2; }
  int16_t  digT3() const { return _digT3; }
  uint16_t digP1() const { return _digP1; }
  int16_t  digP2() const { return _digP2; }
  int16_t  digP3() const { return _digP3; }
  int16_t  digP4() const { return _digP4; }
  int16_t  digP5() const { return _digP5; }
  int16_t  digP6() const { return _digP6; }
  int16_t  digP7() const { return _digP7; }
  int16_t  digP8() const { return _digP8; }
  int16_t  digP9() const { return _digP9; }
  uint8_t  ctrlMeas()  const { return _ctrlMeas; }
  uint8_t  configReg() const { return _configReg; }
  int32_t  lastAdcP()  const { return _lastAdcP; }
  int32_t  lastAdcT()  const { return _lastAdcT; }
  float    lastTempC() const { return _lastTempC; }

private:
  uint8_t _addr = 0;
  uint8_t _chipId = 0;
  bool _present = false;
  bool _valid = false;

  uint16_t _digT1 = 0;
  int16_t  _digT2 = 0, _digT3 = 0;
  uint16_t _digP1 = 0;
  int16_t  _digP2 = 0, _digP3 = 0, _digP4 = 0, _digP5 = 0;
  int16_t  _digP6 = 0, _digP7 = 0, _digP8 = 0, _digP9 = 0;

  uint8_t _ctrlMeas = 0;
  uint8_t _configReg = 0;
  int32_t _lastAdcP = 0;
  int32_t _lastAdcT = 0;
  float   _lastTempC = NAN;
  float   _lastPressHpa = NAN;
  float   _lastPressMm = NAN;

  bool applyConfig() {
    // 1. Sleep mode; 2. t_sb=500ms(100), IIR=4(010), reserved=00 -> 0x88; 3. osrs_t=x2, osrs_p=x16, normal -> 0x57
    if (!write8(0xF4, 0x00)) return false;
    delay(2);
    if (!write8(0xF5, 0x88)) return false;
    if (!write8(0xF4, 0x57)) return false;
    delay(2);
    _configReg = read8(_addr, 0xF5);
    _ctrlMeas  = read8(_addr, 0xF4);
    return (_ctrlMeas & 0x03) == 0x03;
  }

  bool readCalWords(uint16_t words[12]) {
    for (uint8_t i = 0; i < 12; ++i) {
      if (!read16Le((uint8_t)(0x88 + i * 2), words[i])) return false;
    }
    return true;
  }

  bool readBytesAddr(uint8_t addr, uint8_t reg, uint8_t* buf, size_t len) {
    // Пробуем стандартный Repeated Start (sendStop=false), затем STOP+START для клонов
    for (uint8_t mode = 0; mode < 2; ++mode) {
      bool sendStop = (mode == 1);
      Wire.beginTransmission(addr);
      Wire.write(reg);
      if (Wire.endTransmission(sendStop) != 0) continue;
      size_t got = Wire.requestFrom((uint8_t)addr, (size_t)len, true);
      if (got >= len && Wire.available() >= (int)len) {
        for (size_t i = 0; i < len; ++i) buf[i] = (uint8_t)Wire.read();
        while (Wire.available() > 0) (void)Wire.read();
        return true;
      }
      while (Wire.available() > 0) (void)Wire.read();
    }
    return false;
  }

  uint8_t read8(uint8_t addr, uint8_t reg) {
    uint8_t v = 0;
    return readBytesAddr(addr, reg, &v, 1) ? v : 0;
  }

  bool read16Le(uint8_t reg, uint16_t& outVal) {
    uint8_t b[2] = {0, 0};
    if (!readBytes(_addr, reg, b, 2)) return false;
    outVal = (uint16_t)(b[0] | ((uint16_t)b[1] << 8));
    return true;
  }

  bool write8(uint8_t reg, uint8_t val) {
    Wire.beginTransmission(_addr);
    Wire.write(reg);
    Wire.write(val);
    return Wire.endTransmission() == 0;
  }

  bool readBytes(uint8_t reg, uint8_t* buf, size_t len) {
    return readBytesAddr(_addr, reg, buf, len);
  }

  bool readBytes(uint8_t addr, uint8_t reg, uint8_t* buf, size_t len) {
    return readBytesAddr(addr, reg, buf, len);
  }
};

// ============================================================================
//  6. ДРАЙВЕР ЧАСОВ РЕАЛЬНОГО ВРЕМЕНИ DS1302 (GPIO16=RST, GPIO17=DAT, GPIO19=CLK)
// ============================================================================
class Ds1302Rtc {
public:
  void begin(uint8_t pinRst, uint8_t pinDat, uint8_t pinClk) {
    _rst = pinRst;
    _dat = pinDat;
    _clk = pinClk;
    pinMode(_rst, OUTPUT);
    pinMode(_clk, OUTPUT);
    pinMode(_dat, INPUT);
    digitalWrite(_rst, LOW);
    digitalWrite(_clk, LOW);

    // Снять защиту от записи и гарантированно ОТКЛЮЧИТЬ trickle-заряд неперезаряжаемой CR2032
    writeReg(0x8E, 0x00);
    writeReg(0x90, 0x00);

    DateTime dt{};
    if (!readTime(dt) || dt.year < 2024 || dt.year > 2099 || dt.month < 1 || dt.month > 12 || dt.day < 1 || dt.day > 31) {
      DateTime defDt = {0, 0, 12, 11, 11, 2026};
      writeTime(defDt);
    }
  }

  bool readTime(DateTime& dt) {
    uint8_t raw[7] = {0};
    // Burst Read 7 байт
    digitalWrite(_rst, HIGH);
    delayMicroseconds(4);
    writeByte(0xBF, true);  // освобождаем DAT перед 8-м спадом CLK
    for (uint8_t i = 0; i < 7; ++i) {
      raw[i] = readByte();
    }
    digitalWrite(_rst, LOW);
    delayMicroseconds(4);

    _lastRaw0 = raw[0];
    _lastRaw1 = raw[1];
    if (raw[0] & 0x80) return false;  // флаг CH (Clock Halt) = часы остановлены

    dt.sec   = bcdToDec((uint8_t)(raw[0] & 0x7F));
    dt.min   = bcdToDec((uint8_t)(raw[1] & 0x7F));
    dt.hour  = bcdToDec((uint8_t)(raw[2] & 0x3F));
    dt.day   = bcdToDec((uint8_t)(raw[3] & 0x3F));
    dt.month = bcdToDec((uint8_t)(raw[4] & 0x1F));
    dt.year  = (uint16_t)(2000 + bcdToDec(raw[6]));

    if (dt.sec > 59 || dt.min > 59 || dt.hour > 23 || dt.day < 1 || dt.day > 31 || dt.month < 1 || dt.month > 12) {
      return false;
    }
    return true;
  }

  uint8_t lastRaw0() const { return _lastRaw0; }
  uint8_t lastRaw1() const { return _lastRaw1; }

  void writeTime(const DateTime& dt) {
    writeReg(0x8E, 0x00);  // WP OFF
    writeReg(0x90, 0x00);  // Trickle charger OFF (CR2032!)

    digitalWrite(_rst, HIGH);
    delayMicroseconds(4);
    writeByte(0xBE);  // Burst Write
    writeByte((uint8_t)(decToBcd(dt.sec) & 0x7F));  // CH = 0
    writeByte(decToBcd(dt.min));
    writeByte(decToBcd(dt.hour));
    writeByte(decToBcd(dt.day));
    writeByte(decToBcd(dt.month));
    writeByte(0x01);  // Day of week
    writeByte(decToBcd((uint8_t)(dt.year % 100)));
    writeByte(0x00);  // Write Protect OFF
    digitalWrite(_rst, LOW);
    delayMicroseconds(4);
  }

private:
  uint8_t _rst = 16, _dat = 17, _clk = 19;
  uint8_t _lastRaw0 = 0, _lastRaw1 = 0;

  static uint8_t bcdToDec(uint8_t v) { return (uint8_t)((v >> 4) * 10 + (v & 0x0F)); }
  static uint8_t decToBcd(uint8_t v) { return (uint8_t)(((v / 10) << 4) | (v % 10)); }

  void writeByte(uint8_t val, bool releaseAfter = false) {
    pinMode(_dat, OUTPUT);
    for (uint8_t i = 0; i < 8; ++i) {
      digitalWrite(_dat, (val & (1U << i)) ? HIGH : LOW);
      delayMicroseconds(2);
      digitalWrite(_clk, HIGH);
      delayMicroseconds(2);
      if (releaseAfter && i == 7) {
        pinMode(_dat, INPUT);
      }
      digitalWrite(_clk, LOW);
      delayMicroseconds(2);
    }
  }

  uint8_t readByte() {
    uint8_t val = 0;
    pinMode(_dat, INPUT);
    for (uint8_t i = 0; i < 8; ++i) {
      delayMicroseconds(1);
      if (digitalRead(_dat) == HIGH) val |= (uint8_t)(1U << i);
      digitalWrite(_clk, HIGH);
      delayMicroseconds(2);
      digitalWrite(_clk, LOW);
      delayMicroseconds(2);
    }
    return val;
  }

  void writeReg(uint8_t cmd, uint8_t data) {
    digitalWrite(_rst, HIGH);
    delayMicroseconds(4);
    writeByte(cmd);
    writeByte(data);
    digitalWrite(_rst, LOW);
    delayMicroseconds(4);
  }
};

// (Структуры Settings, Stats, OutdoorData и ScreenState объявлены в разделе 2)

// ============================================================================
//  8. ГЛОБАЛЬНЫЕ ОБЪЕКТЫ И СОСТОЯНИЕ СИСТЕМЫ
// ============================================================================
Lcd2004I2C   lcd;
Aht20Sensor  aht20;
Bmp280Sensor bmp280;
Ds1302Rtc    rtc;
Preferences  prefs;

Settings cfg{};
Stats    stats{};
OutdoorData bleOut{};
portMUX_TYPE bleMux = portMUX_INITIALIZER_UNLOCKED;

BLEScan* pBLEScan = nullptr;
volatile bool bleScanDone = true;

// Текущие комнатные измерения и время
DateTime nowDt = {0, 0, 12, 11, 11, 2026};
bool  rtcValid    = false;
float rawInTempC  = NAN;
float rawInHumPct = NAN;
float inTempC     = NAN;
float inHumPct    = NAN;
float inPressHpa  = NAN;
float inPressMm   = NAN;

// Состояние интерфейса
ScreenState screen = SCR_MAIN;
uint8_t mainPage   = 0;
uint8_t menuIdx    = 0;
uint8_t editField  = 0;
uint8_t statsPage  = 0;
uint8_t diagPage   = 0;
DateTime editDt{};

// Будильник и предупреждения
bool     alarmActive         = false;
bool     alarmMutedThisMin   = false;
bool     alarmSnoozed        = false;
uint8_t  snoozeTargetHour    = 0;
uint8_t  snoozeTargetMin     = 0;
uint32_t alarmStartedMs      = 0;
uint8_t  lastAlarmCheckMin   = 255;
uint8_t  alarmToneStep       = 0;
bool     buzzerToneActive    = false;
uint32_t keyBeepUntilMs      = 0;
uint8_t  lastChimeHour       = 255;
uint8_t  chimePhase          = 0;
uint32_t chimePhaseMs        = 0;

// Диагностика и индикация
bool     diagTestRunning     = false;
uint8_t  diagTestPhase       = 0;
uint32_t diagTestStartMs     = 0;
uint32_t blueLedPulseUntilMs = 0;
uint32_t ledPreviewUntilMs   = 0;
uint32_t lastSensorStartMs   = 0;
uint32_t lastStatsSaveMs     = 0;
bool     statsDirty          = false;
int      bootResetReason     = 0;
bool     btnStuckAtBoot[4]   = {false, false, false, false};
uint32_t lastDiagPrintMs     = 0;
bool     initialDiagPrinted  = false;
uint32_t bleRxCount          = 0;
uint32_t bleLostCount        = 0;
bool     bleSeqInit          = false;
uint8_t  blePrevSeq          = 0;
uint32_t bleAnyCount         = 0;
uint32_t bleGapResCount      = 0;
volatile int  bleGapParamStatus = -1;
volatile int  bleGapStartStatus = -1;
volatile bool bleGapStartSeen   = false;
uint32_t bleScanStartMs      = 0;
bool     bleDbgPending       = false;
uint8_t  bleDbgLen           = 0;
uint8_t  bleDbgReason        = 0;  // 0=ok, 1=noMfg, 2=len<12, 3=badHdr, 4=badCrc
int      bleDbgRssi          = 0;
uint8_t  bleDbgBytes[16]     = {0};
uint8_t  i2cSdaBoot          = 1;
uint8_t  i2cSclBoot          = 1;
uint8_t  i2cSdaPost          = 1;
uint8_t  i2cSclPost          = 1;
char     i2cScanList[40]     = "none";
uint8_t  ahtFailStreak       = 0;
uint8_t  bmpFailStreak       = 0;
uint32_t lastI2cRecoverMs    = 0;
uint32_t lastUserActionMs    = 0;
uint32_t lastAutoPageMs      = 0;

// Буфер барометрической истории (3 часа с шагом 5 минут) для прогноза погоды
float    pressSmoothHpa                  = NAN;
float    pressHist[PRESS_HIST_LEN]       = {0};
uint8_t  pressHistHead                   = 0;
uint8_t  pressHistCount                  = 0;
uint32_t pressLastStepMs                 = 0;
double   pressBinSum                     = 0.0;
uint16_t pressBinCnt                     = 0;

// Буфер графика давления за 12 часов (16 точек по 45 минут в мм рт. ст.)
float    chartHist[CHART_LEN]            = {0};
uint8_t  chartHead                       = 0;
uint8_t  chartCount                      = 0;
uint32_t chartLastStepMs                 = 0;
double   chartBinSumMm                   = 0.0;
uint16_t chartBinCnt                     = 0;

// Ночной режим и оповещение о шторме
uint32_t nightWakeUntilMs                = 0;
bool     prevInNightMode                 = false;
bool     stormBeepPlayed                 = false;

// Буфер истории уличной температуры (для тренда °C/ч)
OutTempSample outTempHist[OUT_HIST_LEN]  = {};
uint8_t       outHistHead                = 0;
uint8_t       outHistCount               = 0;

// ============================================================================
//  9. BLE-СКАНИРОВАНИЕ (РАСШИФРОВКА ПАКЕТА ОТ УЛИЧНОГО БЛОКА)
// ============================================================================
// Возвращает: 0=OK, 2=len<12, 3=badHdr, 4=badCrc
static uint8_t parseOutdoorPacket(const uint8_t* data, size_t len, int rssi) {
  // Ожидаемый формат: 12 байт [FF FF 'W' 'S' ver seq t_lo t_hi h_lo h_hi flags crc8]
  if (len < 12) return 2;
  if (data[0] != 0xFF || data[1] != 0xFF) return 3;
  if (data[2] != 'W' || data[3] != 'S' || data[4] != 0x01) return 3;
  if (calcCrc8(&data[2], 9) != data[11]) return 4;

  uint8_t seq = data[5];
  int16_t  tRaw = (int16_t)((uint16_t)data[6] | ((uint16_t)data[7] << 8));
  uint16_t hRaw = (uint16_t)data[8] | ((uint16_t)data[9] << 8);
  uint8_t  flags = data[10];

  bool sErr = (flags & 0x01) || (tRaw == INT16_MIN) || (hRaw == 0xFFFF);
  float tC = sErr ? NAN : ((float)tRaw / 100.0f);
  float hP = sErr ? NAN : ((float)hRaw / 10.0f);

  uint32_t nowMs = millis();
  portENTER_CRITICAL(&bleMux);
  bool sameCycle = bleOut.hasPacket && (bleOut.seq == seq) && ((nowMs - bleOut.lastRxMs) < 10000UL);
  if (!sameCycle) {
    if (!bleSeqInit) {
      bleSeqInit = true;
    } else {
      uint8_t diff = (uint8_t)(seq - blePrevSeq);
      if (diff > 1 && diff <= 20) {
        bleLostCount += (uint32_t)(diff - 1);
      }
    }
    blePrevSeq = seq;
  }
  bleOut.hasPacket   = true;
  bleOut.sensorError = sErr;
  bleOut.manualSync  = (flags & 0x02) != 0;
  bleOut.seq         = seq;
  if (!sErr) {
    bleOut.tempC  = tC;
    bleOut.humPct = hP;
  }
  bleOut.rssi     = rssi;
  bleOut.lastRxMs = nowMs;
  if (!sameCycle) bleOut.newEvent = true;
  portEXIT_CRITICAL(&bleMux);
  return 0;
}

class MeteoBleCallbacks : public BLEAdvertisedDeviceCallbacks {
  // Копирует байты в буфер вызывающей стороны (безопасно для rvalue String в Core 3.x и std::string в Core 2.x;
  // исключает висячий указатель и обнуление SSO-буфера в ~String())
  static size_t copyBleBytes(const std::string& s, uint8_t* out, size_t maxOut) {
    size_t n = s.length();
    if (n > maxOut) n = maxOut;
    if (n > 0) memcpy(out, s.data(), n);
    return n;
  }
  static size_t copyBleBytes(const String& s, uint8_t* out, size_t maxOut) {
    size_t n = s.length();
    if (n > maxOut) n = maxOut;
    if (n > 0) memcpy(out, s.c_str(), n);
    return n;
  }

  static void extractFromRawPayload(const uint8_t* pay, size_t payLen,
                                    uint8_t* mfgBuf, size_t& mfgLen,
                                    bool& isMeteoName) {
    if (pay == nullptr || payLen == 0) return;
    size_t pos = 0;
    while (pos < payLen) {
      uint8_t adLen = pay[pos];
      if (adLen == 0) break;
      if (pos + 1U + (size_t)adLen > payLen) break;
      uint8_t adType = pay[pos + 1U];
      const uint8_t* adData = &pay[pos + 2U];
      size_t adDataLen = (size_t)(adLen - 1U);

      if (adType == 0xFF && adDataLen > 0) {
        size_t n = (adDataLen > 31U) ? 31U : adDataLen;
        memcpy(mfgBuf, adData, n);
        mfgLen = n;
      } else if ((adType == 0x09 || adType == 0x08) && adDataLen > 0) {
        char nm[32];
        size_t n = (adDataLen > 31U) ? 31U : adDataLen;
        memcpy(nm, adData, n);
        nm[n] = '\0';
        if (strstr(nm, "METEO") != nullptr) {
          isMeteoName = true;
        }
      }
      pos += 1U + (size_t)adLen;
    }
  }

  void onResult(BLEAdvertisedDevice dev) override {
    portENTER_CRITICAL(&bleMux);
    bleAnyCount++;
    portEXIT_CRITICAL(&bleMux);

    uint8_t mfgBuf[32] = {0};
    size_t  mfgLen = 0;
    bool    isMeteoName = false;

    // 1. Основной путь: прямой LTV-разбор сырого рекламного буфера (без String/кучи/SSO)
    extractFromRawPayload(dev.getPayload(), dev.getPayloadLength(), mfgBuf, mfgLen, isMeteoName);

    // 2. Резервный путь: копирование из parsed-полей, если payload недоступен
    if (!isMeteoName && dev.haveName()) {
      uint8_t nmBuf[32] = {0};
      size_t nmLen = copyBleBytes(dev.getName(), nmBuf, 31);
      nmBuf[nmLen] = '\0';
      if (strstr(reinterpret_cast<const char*>(nmBuf), "METEO") != nullptr) {
        isMeteoName = true;
      }
    }
    if (mfgLen == 0 && dev.haveManufacturerData()) {
      mfgLen = copyBleBytes(dev.getManufacturerData(), mfgBuf, sizeof(mfgBuf));
    }

    int rssi = dev.getRSSI();
    uint8_t parseRes = 1;  // 1=noMfg
    if (mfgLen > 0) {
      parseRes = parseOutdoorPacket(mfgBuf, mfgLen, rssi);
    }

    if (isMeteoName || (mfgLen >= 2 && mfgBuf[0] == 0xFF && mfgBuf[1] == 0xFF)) {
      portENTER_CRITICAL(&bleMux);
      if (!bleDbgPending) {
        bleDbgPending = true;
        bleDbgLen     = (uint8_t)((mfgLen > 16U) ? 16U : mfgLen);
        bleDbgReason  = parseRes;
        bleDbgRssi    = rssi;
        for (uint8_t i = 0; i < bleDbgLen; ++i) bleDbgBytes[i] = mfgBuf[i];
      }
      portEXIT_CRITICAL(&bleMux);
    }
  }
};
static MeteoBleCallbacks bleAdvCallbacks;

static void onIndoorGapEvent(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t* param) {
  if (param == nullptr) return;
  if (event == ESP_GAP_BLE_SCAN_PARAM_SET_COMPLETE_EVT) {
    bleGapParamStatus = (int)param->scan_param_cmpl.status;
  } else if (event == ESP_GAP_BLE_SCAN_START_COMPLETE_EVT) {
    bleGapStartStatus = (int)param->scan_start_cmpl.status;
    bleGapStartSeen = true;
  } else if (event == ESP_GAP_BLE_SCAN_RESULT_EVT &&
             param->scan_rst.search_evt == ESP_GAP_SEARCH_INQ_RES_EVT) {
    portENTER_CRITICAL(&bleMux);
    bleGapResCount++;
    portEXIT_CRITICAL(&bleMux);
  }
}

static void onBleScanComplete(BLEScanResults /*results*/) {
  bleScanDone = true;
}

static bool startBleScanCycle() {
  if (pBLEScan == nullptr) return false;
  pBLEScan->clearResults();
  bleScanDone = false;
  bleGapStartSeen = false;
  bleScanStartMs = millis();
  return pBLEScan->start(BLE_SCAN_TIME_S, onBleScanComplete, false);
}

// ============================================================================
//  10. РАБОТА С ЭНЕРГОНЕЗАВИСИМОЙ ПАМЯТЬЮ (NVS / PREFERENCES)
// ============================================================================
static void resetStatsData() {
  stats.minInT = 999.0f;      stats.maxInT = -999.0f;
  stats.minInH = 999.0f;      stats.maxInH = -999.0f;
  stats.minPressMmHg = 9999;  stats.maxPressMmHg = 0;
  stats.minOutT = 999.0f;     stats.maxOutT = -999.0f;
  stats.minOutH = 999.0f;     stats.maxOutH = -999.0f;
  stats.hasIn = false;
  stats.hasPress = false;
  stats.hasOut = false;
}

static void saveSettings() {
  prefs.begin("meteo", false);
  prefs.putBool("bl",     cfg.backlightOn);
  prefs.putBool("beep",   cfg.keyBeep);
  prefs.putBool("al_on",  cfg.alarmEnabled);
  prefs.putUChar("al_h",  cfg.alarmHour);
  prefs.putUChar("al_m",  cfg.alarmMin);
  prefs.putBool("lim_on", cfg.alertsEnabled);
  prefs.putShort("inTmin",  cfg.inTempMinC);
  prefs.putShort("inTmax",  cfg.inTempMaxC);
  prefs.putShort("outTmin", cfg.outTempMinC);
  prefs.putShort("outTmax", cfg.outTempMaxC);
  prefs.putUChar("inHmax",  cfg.inHumMaxPct);
  prefs.putBool("n_on",     cfg.nightModeEnabled);
  prefs.putUChar("n_sh",    cfg.nightStartHour);
  prefs.putUChar("n_eh",    cfg.nightEndHour);
  prefs.putShort("t_off",   (int16_t)cfg.inTempOffHalfC);
  prefs.putShort("h_off",   (int16_t)cfg.inHumOffsetPct);
  prefs.putShort("alt_m",   cfg.altitudeM);
  prefs.putBool("chime",    cfg.hourChime);
  prefs.putBool("autopg",   cfg.autoPage);
  prefs.putUChar("led_pct", cfg.ledBrightPct);
  prefs.end();
}

static void saveStats() {
  prefs.begin("meteo", false);
  prefs.putBytes("stats", &stats, sizeof(stats));
  prefs.end();
  statsDirty = false;
  lastStatsSaveMs = millis();
}

static void loadNvs() {
  prefs.begin("meteo", true);
  cfg.backlightOn      = prefs.getBool("bl", true);
  cfg.keyBeep          = prefs.getBool("beep", true);
  cfg.alarmEnabled     = prefs.getBool("al_on", false);
  cfg.alarmHour        = prefs.getUChar("al_h", 7);
  cfg.alarmMin         = prefs.getUChar("al_m", 30);
  cfg.alertsEnabled    = prefs.getBool("lim_on", true);
  cfg.inTempMinC       = prefs.getShort("inTmin", 16);
  cfg.inTempMaxC       = prefs.getShort("inTmax", 28);
  cfg.outTempMinC      = prefs.getShort("outTmin", -25);
  cfg.outTempMaxC      = prefs.getShort("outTmax", 35);
  cfg.inHumMaxPct      = prefs.getUChar("inHmax", 70);
  cfg.nightModeEnabled = prefs.getBool("n_on", false);
  cfg.nightStartHour   = prefs.getUChar("n_sh", 23);
  cfg.nightEndHour     = prefs.getUChar("n_eh", 7);
  cfg.inTempOffHalfC   = (int8_t)constrain((int)prefs.getShort("t_off", 0), -20, 20);
  cfg.inHumOffsetPct   = (int8_t)constrain((int)prefs.getShort("h_off", 0), -25, 25);
  cfg.altitudeM        = (int16_t)constrain((int)prefs.getShort("alt_m", 0), 0, 3000);
  cfg.hourChime        = prefs.getBool("chime", false);
  cfg.autoPage         = prefs.getBool("autopg", false);
  cfg.ledBrightPct     = (uint8_t)constrain((int)prefs.getUChar("led_pct", 25), 5, 100);
  if (cfg.nightStartHour > 23) cfg.nightStartHour = 23;
  if (cfg.nightEndHour   > 23) cfg.nightEndHour   = 7;

  resetStatsData();
  if (prefs.getBytesLength("stats") == sizeof(stats)) {
    prefs.getBytes("stats", &stats, sizeof(stats));
  }
  prefs.end();
}

// ============================================================================
//  11. ОБРАБОТКА КНОПОК (С АНТИДРЕБЕЗГОМ И АВТОПОВТОРОМ ДЛЯ UP / DOWN)
// ============================================================================
// (ButtonId и ButtonTracker объявлены в разделе 2)

static ButtonTracker buttons[4] = {
  {PIN_BTN_MENU, BTN_MENU, HIGH, HIGH, 0, 0, 0, false},
  {PIN_BTN_UP,   BTN_UP,   HIGH, HIGH, 0, 0, 0, true},
  {PIN_BTN_DOWN, BTN_DOWN, HIGH, HIGH, 0, 0, 0, true},
  {PIN_BTN_BACK, BTN_BACK, HIGH, HIGH, 0, 0, 0, false}
};

static bool isNightTimeNow() {
  if (!cfg.nightModeEnabled || !rtcValid) return false;
  uint8_t h = nowDt.hour;
  if (cfg.nightStartHour == cfg.nightEndHour) return false;
  if (cfg.nightStartHour < cfg.nightEndHour) {
    return (h >= cfg.nightStartHour && h < cfg.nightEndHour);
  }
  return (h >= cfg.nightStartHour || h < cfg.nightEndHour);
}

static void stopBuzzerHard() {
  keyBeepUntilMs = 0;
  if (buzzerToneActive) {
    noTone(PIN_BUZZER);
    buzzerToneActive = false;
  }
  pinMode(PIN_BUZZER, OUTPUT);
  digitalWrite(PIN_BUZZER, LOW);
}

static void beepShort(uint16_t freq = 1050, uint16_t durMs = 12) {
  if (!cfg.keyBeep || alarmActive || diagTestRunning || isNightTimeNow()) return;
  if (buzzerToneActive) {
    stopBuzzerHard();
  }
  tone(PIN_BUZZER, freq, durMs);
  buzzerToneActive = true;
  keyBeepUntilMs = millis() + durMs + 15UL;
}

static const char* btnName(ButtonId id) {
  switch (id) {
    case BTN_MENU: return "MENU";
    case BTN_UP:   return "UP";
    case BTN_DOWN: return "DOWN";
    case BTN_BACK: return "BACK";
    default:       return "NONE";
  }
}

static ButtonId pollButtons() {
  uint32_t now = millis();
  static uint32_t lastRawLogMs[4] = {0, 0, 0, 0};
  for (uint8_t i = 0; i < 4; ++i) {
    ButtonTracker& b = buttons[i];
    bool raw = digitalRead(b.pin);
    if (raw != b.lastRaw) {
      b.lastRaw = raw;
      b.lastChangeMs = now;
      if (raw == LOW && (now - lastRawLogMs[i]) >= 200UL) {
        lastRawLogMs[i] = now;
        Serial.printf("[BTN] raw %s(GPIO%u)=0\n", btnName(b.id), (unsigned)b.pin);
      }
    }
    if ((now - b.lastChangeMs) >= 18UL && raw != b.stableState) {
      b.stableState = raw;
      Serial.printf("[BTN] %s(GPIO%u) -> %s\n",
                    btnName(b.id), (unsigned)b.pin,
                    (b.stableState == LOW) ? "PRESS(0)" : "RELEASE(1)");
      if (b.stableState == LOW) {
        b.pressedSinceMs = now;
        b.lastRepeatMs = now;
        return b.id;
      }
    }
    bool canRepeatHere = b.allowRepeat &&
                         (screen == SCR_EDIT_TIME || screen == SCR_EDIT_ALARM ||
                          screen == SCR_EDIT_LIMITS || screen == SCR_EDIT_NIGHT ||
                          screen == SCR_CALIBRATION);
    if (canRepeatHere && b.stableState == LOW) {
      if ((now - b.pressedSinceMs) >= 550UL && (now - b.lastRepeatMs) >= 160UL) {
        b.lastRepeatMs = now;
        return b.id;
      }
    }
  }
  return BTN_NONE;
}

// ============================================================================
//  12. ВСПОМОГАТЕЛЬНЫЕ ФУНКЦИИ СТАТУСА И СТАТИСТИКИ
// ============================================================================
static uint8_t daysInMonth(uint8_t m, uint16_t y) {
  static const uint8_t dm[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  if (m == 2 && ((y % 4 == 0 && y % 100 != 0) || (y % 400 == 0))) return 29;
  return dm[(m >= 1 && m <= 12) ? (m - 1) : 0];
}

static void updateIndoorStats() {
  if (!isnan(inTempC) && !isnan(inHumPct)) {
    if (!stats.hasIn || inTempC < stats.minInT) { stats.minInT = inTempC; statsDirty = true; }
    if (!stats.hasIn || inTempC > stats.maxInT) { stats.maxInT = inTempC; statsDirty = true; }
    if (!stats.hasIn || inHumPct < stats.minInH) { stats.minInH = inHumPct; statsDirty = true; }
    if (!stats.hasIn || inHumPct > stats.maxInH) { stats.maxInH = inHumPct; statsDirty = true; }
    stats.hasIn = true;
  }
  if (!isnan(inPressMm)) {
    if (!stats.hasPress || inPressMm < stats.minPressMmHg) { stats.minPressMmHg = inPressMm; statsDirty = true; }
    if (!stats.hasPress || inPressMm > stats.maxPressMmHg) { stats.maxPressMmHg = inPressMm; statsDirty = true; }
    stats.hasPress = true;
  }
}

static void applyCalibration() {
  if (!isnan(rawInTempC)) {
    inTempC = rawInTempC + (float)cfg.inTempOffHalfC * 0.5f;
  }
  if (!isnan(rawInHumPct)) {
    inHumPct = constrain(rawInHumPct + (float)cfg.inHumOffsetPct, 0.0f, 100.0f);
  }
}

static float calcSeaLevelPressureHpa(float pAbsHpa, int16_t altM) {
  if (isnan(pAbsHpa) || altM <= 0) return pAbsHpa;
  float ratio = 1.0f - ((float)altM / 44330.0f);
  if (ratio <= 0.1f) return pAbsHpa;
  return pAbsHpa / powf(ratio, 5.255f);
}

static void recordPressureSample(float pHpa, uint32_t now) {
  if (isnan(pHpa)) return;
  if (isnan(pressSmoothHpa)) {
    pressSmoothHpa = pHpa;
  } else {
    pressSmoothHpa = 0.75f * pressSmoothHpa + 0.25f * pHpa;
  }

  float pMm = pHpa * 0.750062f;

  if (pressHistCount == 0) {
    pressHist[0] = pressSmoothHpa;
    pressHistHead = 1;
    pressHistCount = 1;
    pressLastStepMs = now;
    pressBinSum = 0.0;
    pressBinCnt = 0;

    chartHist[0] = pressSmoothHpa * 0.750062f;
    chartHead = 1;
    chartCount = 1;
    chartLastStepMs = now;
    chartBinSumMm = 0.0;
    chartBinCnt = 0;
    return;
  }

  pressBinSum += (double)pHpa;
  pressBinCnt++;
  chartBinSumMm += (double)pMm;
  chartBinCnt++;

  if ((now - pressLastStepMs) >= PRESS_STEP_MS) {
    float avg = (pressBinCnt > 0) ? (float)(pressBinSum / (double)pressBinCnt) : pressSmoothHpa;
    pressHist[pressHistHead] = avg;
    pressHistHead = (uint8_t)((pressHistHead + 1) % PRESS_HIST_LEN);
    if (pressHistCount < PRESS_HIST_LEN) pressHistCount++;
    pressLastStepMs = now;
    pressBinSum = 0.0;
    pressBinCnt = 0;
  }

  if ((now - chartLastStepMs) >= CHART_STEP_MS) {
    float avgMm = (chartBinCnt > 0) ? (float)(chartBinSumMm / (double)chartBinCnt) : (pressSmoothHpa * 0.750062f);
    chartHist[chartHead] = avgMm;
    chartHead = (uint8_t)((chartHead + 1) % CHART_LEN);
    if (chartCount < CHART_LEN) chartCount++;
    chartLastStepMs = now;
    chartBinSumMm = 0.0;
    chartBinCnt = 0;
  }
}

static ForecastInfo computeForecast(uint32_t now) {
  ForecastInfo fc{};
  if (pressHistCount == 0 || isnan(pressSmoothHpa)) {
    fc.valid = false;
    fc.hasTrend = false;
    fc.preliminary = true;
    fc.stormWarn = false;
    fc.elapsedMin = 0;
    fc.dp3hHpa = 0.0f;
    fc.pSeaHpa = NAN;
    fc.arrow = ' ';
    fc.code4 = "----";
    fc.desc = "No BMP280!";
    return fc;
  }

  fc.valid = true;
  float pSea = calcSeaLevelPressureHpa(pressSmoothHpa, cfg.altitudeM);
  fc.pSeaHpa = pSea;

  uint32_t binMs = now - pressLastStepMs;
  if (binMs > PRESS_STEP_MS) binMs = PRESS_STEP_MS;
  float spanMin = (float)(pressHistCount - 1) * 5.0f + (float)binMs / 60000.0f;
  fc.elapsedMin = (spanMin >= 180.0f) ? 180 : (uint16_t)spanMin;

  if (spanMin < 15.0f) {
    fc.hasTrend = false;
    fc.preliminary = true;
    fc.stormWarn = false;
    fc.dp3hHpa = 0.0f;
    fc.arrow = '\x07';
    fc.code4 = "WAIT";
    fc.desc = "Collecting...";
    return fc;
  }

  uint8_t oldestIdx = (pressHistCount < PRESS_HIST_LEN) ? 0 : pressHistHead;
  float rawDelta = pressSmoothHpa - pressHist[oldestIdx];
  if (spanMin < 60.0f && fabsf(rawDelta) < 0.35f) {
    fc.dp3hHpa = 0.0f;
  } else {
    fc.dp3hHpa = constrain(rawDelta * (180.0f / spanMin), -15.0f, 15.0f);
  }
  fc.hasTrend = true;
  fc.preliminary = (spanMin < 170.0f);
  fc.stormWarn = (fc.dp3hHpa <= -5.0f) && (spanMin >= 45.0f || rawDelta <= -2.0f);

  // Комбинированный алгоритм Замбретти: учитываем deltaP/3h, приведённое давление P0 и сезон
  bool summer = (rtcValid && nowDt.month >= 4 && nowDt.month <= 9);
  float seasAdj = summer ? -1.5f : 1.5f;

  if (fc.dp3hHpa <= -5.0f) {
    fc.arrow = '\x06';
    fc.code4 = "STRM";
    fc.desc  = "Storm! FastDrop";
  } else if (fc.dp3hHpa <= -2.8f) {
    fc.arrow = '\x06';
    fc.code4 = "RAIN";
    fc.desc  = (pSea < 1004.0f + seasAdj) ? "Stormy / Rain" : "Rain / Bad Wx";
  } else if (fc.dp3hHpa <= -1.3f) {
    fc.arrow = '\x06';
    if (pSea >= 1022.0f + seasAdj) {
      fc.code4 = "CLDY";
      fc.desc  = "Cloudy / Dry";
    } else if (pSea >= 1007.0f + seasAdj) {
      fc.code4 = "CLDY";
      fc.desc  = "Cloudy/RainSoon";
    } else {
      fc.code4 = "RAIN";
      fc.desc  = "Showers / Rain";
    }
  } else if (fc.dp3hHpa >= 3.5f) {
    fc.arrow = '\x05';
    fc.code4 = "SUN ";
    fc.desc  = (pSea >= 1005.0f) ? "Clear / Sunny" : "Clearing / Wind";
  } else if (fc.dp3hHpa >= 1.3f) {
    fc.arrow = '\x05';
    if (pSea >= 1016.0f + seasAdj) {
      fc.code4 = "SUN ";
      fc.desc  = "Settled Fine";
    } else if (pSea >= 1002.0f + seasAdj) {
      fc.code4 = "FAIR";
      fc.desc  = "Improving/Fair";
    } else {
      fc.code4 = "FAIR";
      fc.desc  = "Clearing/Shwrs";
    }
  } else {
    fc.arrow = '\x07';
    if (pSea >= 1022.0f + seasAdj) {
      fc.code4 = "FINE";
      fc.desc  = "Settled Fine";
    } else if (pSea >= 1012.0f + seasAdj) {
      fc.code4 = "FAIR";
      fc.desc  = "Fair / Steady";
    } else if (pSea >= 1000.0f + seasAdj) {
      fc.code4 = "CHNG";
      fc.desc  = "Changeable";
    } else {
      fc.code4 = "CLDY";
      fc.desc  = "Unsettled / Wx";
    }
  }
  return fc;
}

static float calcDewPointC(float tempC, float humPct) {
  if (isnan(tempC) || isnan(humPct) || humPct < 1.0f) return NAN;
  float h = constrain(humPct, 1.0f, 100.0f);
  float gamma = logf(h / 100.0f) + (17.625f * tempC) / (243.04f + tempC);
  float denom = 17.625f - gamma;
  if (fabsf(denom) < 0.001f) return NAN;
  return (243.04f * gamma) / denom;
}

static float calcAbsHumidityGm3(float tempC, float humPct) {
  if (isnan(tempC) || isnan(humPct)) return NAN;
  float sat = 6.112f * expf((17.67f * tempC) / (tempC + 243.5f));
  return (sat * humPct * 2.1674f) / (273.15f + tempC);
}

static VentInfo computeVentInfo(const OutdoorData& od, bool bleTimeout) {
  VentInfo v{};
  v.dewInC    = calcDewPointC(inTempC, inHumPct);
  v.ahInGm3   = calcAbsHumidityGm3(inTempC, inHumPct);
  v.hasInDew  = !isnan(v.dewInC) && !isnan(v.ahInGm3);

  v.comfort = "OK";
  if (!isnan(inTempC) && !isnan(inHumPct)) {
    if (inTempC < 18.0f)       v.comfort = "COLD";
    else if (inTempC > 26.0f)  v.comfort = "HOT";
    else if (inHumPct < 30.0f) v.comfort = "DRY";
    else if (inHumPct > 65.0f) v.comfort = "WET";
    else                       v.comfort = "COMFORT";
  }

  v.hasOutData = od.hasPacket && !od.sensorError && !bleTimeout;
  if (!v.hasOutData) {
    v.advice8 = "WAIT BLE";
    return v;
  }

  v.ahOutGm3  = calcAbsHumidityGm3(od.tempC, od.humPct);
  float rawDiff = (v.hasInDew && !isnan(v.ahOutGm3)) ? (v.ahOutGm3 - v.ahInGm3) : 0.0f;
  v.ahDiffGm3 = constrain(rawDiff, -99.9f, 99.9f);

  // Заморозки и риск гололёда
  v.frostWarn = (od.tempC <= 2.5f && od.tempC >= -5.0f);
  v.iceRisk   = (od.tempC <= 1.0f && od.tempC >= -5.0f && od.humPct >= 75.0f);

  // Оценка температуры внутреннего стекла окна и риска конденсата
  if (v.hasInDew && !isnan(inTempC)) {
    float glassEstC = 0.72f * inTempC + 0.28f * od.tempC;
    v.condenseRisk = (glassEstC <= (v.dewInC + 0.8f)) || (inHumPct >= 72.0f);
  }

  // Совет по проветриванию
  if (!v.hasInDew || isnan(v.ahOutGm3)) {
    v.advice8 = "NO IN  ";
  } else if (od.tempC < -10.0f && inHumPct <= 55.0f) {
    v.advice8 = "SHRT VNT";
  } else if (v.ahDiffGm3 <= -0.8f && (inHumPct >= 42.0f || inTempC >= 22.0f)) {
    v.advice8 = "OPEN OK ";
  } else if (v.ahDiffGm3 >= 1.0f && inHumPct >= 52.0f) {
    v.advice8 = "NO SHUT ";
  } else if (inHumPct < 35.0f && v.ahDiffGm3 > 0.3f) {
    v.advice8 = "OPEN HUM";
  } else {
    v.advice8 = "NEUTRAL ";
  }
  return v;
}

static void recordOutdoorTempSample(float tempC, uint32_t now) {
  if (isnan(tempC)) return;
  if (outHistCount > 0) {
    uint8_t prevIdx = (uint8_t)((outHistHead + OUT_HIST_LEN - 1) % OUT_HIST_LEN);
    if ((now - outTempHist[prevIdx].ms) < 180000UL) {  // не чаще 1 точки в 3 мин
      return;
    }
  }
  outTempHist[outHistHead].ms = now;
  outTempHist[outHistHead].tempC = tempC;
  outHistHead = (uint8_t)((outHistHead + 1) % OUT_HIST_LEN);
  if (outHistCount < OUT_HIST_LEN) outHistCount++;
}

static char calcOutdoorTrendArrow(const OutdoorData& od, bool bleTimeout, uint32_t now) {
  if (!od.hasPacket || od.sensorError || bleTimeout || outHistCount == 0) {
    return ' ';
  }
  uint8_t oldestIdx = (outHistCount < OUT_HIST_LEN) ? 0 : outHistHead;
  uint32_t spanMs = now - outTempHist[oldestIdx].ms;
  if (spanMs < 900000UL) {  // стрелка появляется после накопления >= 15 минут истории
    return ' ';
  }
  float delta = od.tempC - outTempHist[oldestIdx].tempC;
  float rate  = delta / ((float)spanMs / 3600000.0f);
  if (delta >= 0.3f && rate >= 0.5f)  return '\x05';  // рост температуры ↗
  if (delta <= -0.3f && rate <= -0.5f) return '\x06'; // падение температуры ↘
  return '\x07';                                      // стабильно →
}

static void updateOutdoorStats(float outT, float outH) {
  if (isnan(outT) || isnan(outH)) return;
  if (!stats.hasOut || outT < stats.minOutT) { stats.minOutT = outT; statsDirty = true; }
  if (!stats.hasOut || outT > stats.maxOutT) { stats.maxOutT = outT; statsDirty = true; }
  if (!stats.hasOut || outH < stats.minOutH) { stats.minOutH = outH; statsDirty = true; }
  if (!stats.hasOut || outH > stats.maxOutH) { stats.maxOutH = outH; statsDirty = true; }
  stats.hasOut = true;
}

static void checkWarnings(const OutdoorData& od, bool& outSensorWarn, bool& outBleTimeout, bool& outLimitWarn) {
  outSensorWarn = !aht20.isPresent() || !aht20.isValid() || !bmp280.isPresent() || !bmp280.isValid() ||
                  (od.hasPacket && od.sensorError);
  outBleTimeout = !od.hasPacket ? (millis() > BLE_TIMEOUT_MS) : ((millis() - od.lastRxMs) > BLE_TIMEOUT_MS);

  outLimitWarn = false;
  if (cfg.alertsEnabled) {
    if (!isnan(inTempC) && (inTempC < cfg.inTempMinC || inTempC > cfg.inTempMaxC)) outLimitWarn = true;
    if (!isnan(inHumPct) && inHumPct > cfg.inHumMaxPct) outLimitWarn = true;
    if (od.hasPacket && !od.sensorError && !outBleTimeout) {
      if (od.tempC < cfg.outTempMinC || od.tempC > cfg.outTempMaxC) outLimitWarn = true;
    }
  }
}

// ============================================================================
//  13. УПРАВЛЕНИЕ СВЕТОДИОДАМИ HL1–HL3 (ШИМ LEDC) И ЗУММЕРОМ HA1
// ============================================================================
static uint8_t ledDutyFromPct(uint8_t pct) {
  uint8_t p = (uint8_t)constrain((int)pct, 0, 100);
  if (p == 0) return 0;
  // Квадратичная гамма-коррекция под восприятие человеческого глаза (5%..100% -> 3..255)
  uint16_t d = (uint16_t)(((uint32_t)p * (uint32_t)p * 255UL + 5000UL) / 10000UL);
  if (d < 3U) d = 3U;
  if (d > 255U) d = 255U;
  return (uint8_t)d;
}

static void ledPwmWrite(uint8_t pin, uint8_t ch, uint8_t duty) {
#if defined(ESP_ARDUINO_VERSION_MAJOR) && ESP_ARDUINO_VERSION_MAJOR >= 3
  (void)ch;
  ledcWrite(pin, duty);
#else
  (void)pin;
  ledcWrite(ch, duty);
#endif
}

static void setStatusLed(uint8_t pin, uint8_t ch, bool on, uint8_t maxPct = 100) {
  if (!on) {
    ledPwmWrite(pin, ch, 0);
    return;
  }
  uint8_t pct = (cfg.ledBrightPct < maxPct) ? cfg.ledBrightPct : maxPct;
  ledPwmWrite(pin, ch, ledDutyFromPct(pct));
}

static void allStatusLedsOff() {
  ledPwmWrite(PIN_LED_RED,   LED_CH_RED,   0);
  ledPwmWrite(PIN_LED_GREEN, LED_CH_GREEN, 0);
  ledPwmWrite(PIN_LED_BLUE,  LED_CH_BLUE,  0);
}

static void ledPwmInit() {
#if defined(ESP_ARDUINO_VERSION_MAJOR) && ESP_ARDUINO_VERSION_MAJOR >= 3
  ledcAttachChannel(PIN_LED_RED,   LED_PWM_FREQ_HZ, LED_PWM_RES_BIT, LED_CH_RED);
  ledcAttachChannel(PIN_LED_GREEN, LED_PWM_FREQ_HZ, LED_PWM_RES_BIT, LED_CH_GREEN);
  ledcAttachChannel(PIN_LED_BLUE,  LED_PWM_FREQ_HZ, LED_PWM_RES_BIT, LED_CH_BLUE);
#else
  ledcSetup(LED_CH_RED,   LED_PWM_FREQ_HZ, LED_PWM_RES_BIT);
  ledcSetup(LED_CH_GREEN, LED_PWM_FREQ_HZ, LED_PWM_RES_BIT);
  ledcSetup(LED_CH_BLUE,  LED_PWM_FREQ_HZ, LED_PWM_RES_BIT);
  ledcAttachPin(PIN_LED_RED,   LED_CH_RED);
  ledcAttachPin(PIN_LED_GREEN, LED_CH_GREEN);
  ledcAttachPin(PIN_LED_BLUE,  LED_CH_BLUE);
#endif
  allStatusLedsOff();
}

static void updateIndicatorsAndAlarm(const OutdoorData& od) {
  uint32_t now = millis();

  // Тестовая последовательность в меню "Диагностика"
  if (diagTestRunning) {
    uint32_t el = now - diagTestStartMs;
    if (el < 600UL) {
      if (diagTestPhase != 1) {
        diagTestPhase = 1;
        stopBuzzerHard();
        setStatusLed(PIN_LED_GREEN, LED_CH_GREEN, true);
        setStatusLed(PIN_LED_BLUE,  LED_CH_BLUE,  false);
        setStatusLed(PIN_LED_RED,   LED_CH_RED,   false);
        lcd.printLine(0, "== TEST MODE 1/4 ===");
        lcd.printLine(1, " LED: GREEN (GPIO26)");
        lcd.printLine(2, " Sound: 880 Hz      ");
        lcd.printLine(3, " [BACK] = Stop test ");
        tone(PIN_BUZZER, 880, 160);
        buzzerToneActive = true;
      }
    } else if (el < 1200UL) {
      if (diagTestPhase != 2) {
        diagTestPhase = 2;
        stopBuzzerHard();
        setStatusLed(PIN_LED_GREEN, LED_CH_GREEN, false);
        setStatusLed(PIN_LED_BLUE,  LED_CH_BLUE,  true);
        setStatusLed(PIN_LED_RED,   LED_CH_RED,   false);
        lcd.printLine(0, "== TEST MODE 2/4 ===");
        lcd.printLine(1, " LED: BLUE  (GPIO33)");
        lcd.printLine(2, " Sound: 1175 Hz     ");
        lcd.printLine(3, " [BACK] = Stop test ");
        tone(PIN_BUZZER, 1175, 160);
        buzzerToneActive = true;
      }
    } else if (el < 1800UL) {
      if (diagTestPhase != 3) {
        diagTestPhase = 3;
        stopBuzzerHard();
        setStatusLed(PIN_LED_GREEN, LED_CH_GREEN, false);
        setStatusLed(PIN_LED_BLUE,  LED_CH_BLUE,  false);
        setStatusLed(PIN_LED_RED,   LED_CH_RED,   true);
        lcd.printLine(0, "== TEST MODE 3/4 ===");
        lcd.printLine(1, " LED: RED   (GPIO25)");
        lcd.printLine(2, " Sound: 1480 Hz     ");
        lcd.printLine(3, " [BACK] = Stop test ");
        tone(PIN_BUZZER, 1480, 160);
        buzzerToneActive = true;
      }
    } else if (el < 2400UL) {
      if (diagTestPhase != 4) {
        diagTestPhase = 4;
        stopBuzzerHard();
        setStatusLed(PIN_LED_GREEN, LED_CH_GREEN, true);
        setStatusLed(PIN_LED_BLUE,  LED_CH_BLUE,  true);
        setStatusLed(PIN_LED_RED,   LED_CH_RED,   true);
        lcd.fillTestPattern();
      }
    } else {
      allStatusLedsOff();
      stopBuzzerHard();
      diagTestPhase = 0;
      diagTestRunning = false;
    }
    return;
  }

  // Проверка срабатывания будильника и отсрочки Snooze
  if (rtcValid && cfg.alarmEnabled) {
    if (nowDt.min != lastAlarmCheckMin) {
      lastAlarmCheckMin = nowDt.min;
      alarmMutedThisMin = false;
    }
    bool mainHit = (nowDt.hour == cfg.alarmHour && nowDt.min == cfg.alarmMin);
    bool snoozeHit = alarmSnoozed && (nowDt.hour == snoozeTargetHour && nowDt.min == snoozeTargetMin);
    if (!alarmActive && !alarmMutedThisMin && (mainHit || snoozeHit)) {
      alarmActive = true;
      alarmSnoozed = false;
      alarmStartedMs = now;
      alarmToneStep = 0;
      chimePhase = 0;
    }
  } else {
    alarmActive = false;
    alarmSnoozed = false;
    alarmToneStep = 0;
  }

  // Автоотключение будильника через 3 минуты
  if (alarmActive && (now - alarmStartedMs) >= ALARM_MAX_RING_MS) {
    alarmActive = false;
    alarmSnoozed = false;
    alarmToneStep = 0;
    alarmMutedThisMin = true;
    stopBuzzerHard();
  }

  // Звук будильника (нарастающий по времени ритм) + мигание красного светодиода
  if (alarmActive) {
    uint32_t ringEl = now - alarmStartedMs;
    uint32_t periodMs = (ringEl < 15000UL) ? 1800UL : ((ringEl < 35000UL) ? 1000UL : 650UL);
    uint32_t ph = ringEl % periodMs;
    setStatusLed(PIN_LED_RED, LED_CH_RED, (ph < 400UL), isNightTimeNow() ? 25 : 100);
    if (ringEl < 15000UL) {
      if (ph < 140UL) {
        if (alarmToneStep != 1) {
          alarmToneStep = 1;
          tone(PIN_BUZZER, 1047);
          buzzerToneActive = true;
        }
      } else {
        if (alarmToneStep != 0) {
          alarmToneStep = 0;
          stopBuzzerHard();
        }
      }
    } else {
      if (ph < 150UL) {
        if (alarmToneStep != 1) {
          alarmToneStep = 1;
          tone(PIN_BUZZER, 1047);
          buzzerToneActive = true;
        }
      } else if (ph < 230UL) {
        if (alarmToneStep != 0) {
          alarmToneStep = 0;
          stopBuzzerHard();
        }
      } else if (ph < 400UL) {
        if (alarmToneStep != 2) {
          alarmToneStep = 2;
          tone(PIN_BUZZER, (ringEl >= 35000UL) ? 1568 : 1319);
          buzzerToneActive = true;
        }
      } else {
        if (alarmToneStep != 0) {
          alarmToneStep = 0;
          stopBuzzerHard();
        }
      }
    }
  } else if (chimePhase != 0) {
    uint32_t cEl = now - chimePhaseMs;
    if (chimePhase == 1 && cEl >= 55UL) {
      chimePhase = 2;
      chimePhaseMs = now;
      stopBuzzerHard();
    } else if (chimePhase == 2 && cEl >= 45UL) {
      chimePhase = 3;
      chimePhaseMs = now;
      tone(PIN_BUZZER, 1760);
      buzzerToneActive = true;
    } else if (chimePhase == 3 && cEl >= 75UL) {
      chimePhase = 0;
      stopBuzzerHard();
    }
  } else if (keyBeepUntilMs != 0) {
    if ((int32_t)(now - keyBeepUntilMs) >= 0) {
      keyBeepUntilMs = 0;
      stopBuzzerHard();
    }
  } else {
    if (buzzerToneActive) {
      stopBuzzerHard();
    }
  }

  bool nightNow = isNightTimeNow();
  // Дневной мягкий часовой сигнал (Hour Chime): только вне ночного режима
  if (cfg.hourChime && rtcValid && !nightNow && !alarmActive && !diagTestRunning &&
      chimePhase == 0 && keyBeepUntilMs == 0) {
    if (nowDt.min == 0 && nowDt.sec <= 3 && lastChimeHour != nowDt.hour) {
      lastChimeHour = nowDt.hour;
      chimePhase = 1;
      chimePhaseMs = now;
      tone(PIN_BUZZER, 1319);
      buzzerToneActive = true;
    }
  }
  if (nightNow != prevInNightMode) {
    prevInNightMode = nightNow;
    nightWakeUntilMs = 0;
    lcd.setBacklight(nightNow ? false : cfg.backlightOn);
  }
  if (nightNow) {
    bool wake = alarmActive || (nightWakeUntilMs != 0 && (int32_t)(now - nightWakeUntilMs) < 0);
    if (lcd.getBacklight() != wake) {
      lcd.setBacklight(wake);
    }
  }

  bool previewOn = (ledPreviewUntilMs != 0) && ((int32_t)(ledPreviewUntilMs - now) > 0);
  if (!previewOn) ledPreviewUntilMs = 0;

  // Зелёный (GPIO26): короткая вспышка раз в 2 с как индикатор нормальной работы (отключается ночью)
  bool greenOn = previewOn || (!nightNow && ((now % 2000UL) < 80UL));
  setStatusLed(PIN_LED_GREEN, LED_CH_GREEN, greenOn);

  // Синий (GPIO33): импульс 250 мс при каждом новом BLE-пакете (отключается ночью)
  bool blueOn = previewOn || (!nightNow && (now < blueLedPulseUntilMs));
  setStatusLed(PIN_LED_BLUE, LED_CH_BLUE, blueOn);

  // Красный (GPIO25): ошибка датчиков / потеря BLE > 180 с / выход за пороги / шторм (если нет будильника)
  ForecastInfo fc = computeForecast(now);
  if (fc.stormWarn && !stormBeepPlayed) {
    stormBeepPlayed = true;
    if (!alarmActive && !nightNow && cfg.keyBeep && keyBeepUntilMs == 0) {
      tone(PIN_BUZZER, 1480, 120);
      buzzerToneActive = true;
      keyBeepUntilMs = now + 140UL;
    }
  } else if (!fc.stormWarn) {
    stormBeepPlayed = false;
  }

  if (!alarmActive) {
    bool sWarn = false, bWarn = false, lWarn = false;
    checkWarnings(od, sWarn, bWarn, lWarn);
    uint8_t nightCap = nightNow ? 25 : 100;
    if (sWarn || bWarn) {
      setStatusLed(PIN_LED_RED, LED_CH_RED, true, nightCap);
    } else if (lWarn || fc.stormWarn) {
      setStatusLed(PIN_LED_RED, LED_CH_RED, ((now / 500UL) % 2) == 0, nightCap);
    } else {
      setStatusLed(PIN_LED_RED, LED_CH_RED, false);
    }
  }
}

// ============================================================================
//  14. ОБРАБОТКА НАЖАТИЙ КНОПОК В ЭКРАНАХ И МЕНЮ
// ============================================================================
static void handleInput(ButtonId btn, const OutdoorData& od) {
  if (btn == BTN_NONE) return;
  uint8_t prevScr = (uint8_t)screen;
  lastUserActionMs = millis();

  // Если звучит будильник: SB4 (BACK) выключает сигнал полностью, любая другая кнопка — Snooze +5 мин
  if (alarmActive) {
    alarmActive = false;
    alarmToneStep = 0;
    alarmMutedThisMin = true;
    stopBuzzerHard();
    if (btn == BTN_BACK) {
      alarmSnoozed = false;
      Serial.printf("[BTN] ACT %s cleared alarm (scr=%u)\n", btnName(btn), (unsigned)prevScr);
    } else if (rtcValid) {
      uint16_t tot = (uint16_t)nowDt.hour * 60U + (uint16_t)nowDt.min + (uint16_t)ALARM_SNOOZE_MIN;
      tot %= 1440U;
      snoozeTargetHour = (uint8_t)(tot / 60U);
      snoozeTargetMin  = (uint8_t)(tot % 60U);
      alarmSnoozed = true;
      Serial.printf("[ALARM] Snoozed +%um until %02u:%02u by %s\n",
                    (unsigned)ALARM_SNOOZE_MIN, (unsigned)snoozeTargetHour,
                    (unsigned)snoozeTargetMin, btnName(btn));
    }
    if (isNightTimeNow()) {
      nightWakeUntilMs = millis() + NIGHT_WAKE_MS;
      lcd.setBacklight(true);
    }
    return;
  }

  if (!(screen == SCR_DIAGNOSTICS && btn == BTN_UP) &&
      !(screen == SCR_VIEW_STATS && btn == BTN_MENU)) {
    beepShort();
  }

  if (isNightTimeNow()) {
    nightWakeUntilMs = millis() + NIGHT_WAKE_MS;
    if (!lcd.getBacklight()) lcd.setBacklight(true);
  }

  switch (screen) {
    case SCR_MAIN:
      if (btn == BTN_MENU) {
        screen = SCR_MENU;
        menuIdx = 0;
      } else if (btn == BTN_UP) {
        if (!isNightTimeNow()) {
          cfg.backlightOn = !cfg.backlightOn;
          lcd.setBacklight(cfg.backlightOn);
          saveSettings();
        }
      } else if (btn == BTN_DOWN) {
        mainPage = (uint8_t)((mainPage + 1) % 4);
      }
      break;

    case SCR_MENU:
      if (btn == BTN_UP) {
        menuIdx = (menuIdx == 0) ? 10 : (uint8_t)(menuIdx - 1);
      } else if (btn == BTN_DOWN) {
        menuIdx = (uint8_t)((menuIdx + 1) % 11);
      } else if (btn == BTN_BACK) {
        screen = SCR_MAIN;
      } else if (btn == BTN_MENU) {
        editField = 0;
        if (menuIdx == 0) {
          editDt = nowDt;
          screen = SCR_EDIT_TIME;
        } else if (menuIdx == 1) {
          screen = SCR_EDIT_ALARM;
        } else if (menuIdx == 2) {
          screen = SCR_EDIT_LIMITS;
        } else if (menuIdx == 3) {
          screen = SCR_EDIT_NIGHT;
        } else if (menuIdx == 4) {
          screen = SCR_CALIBRATION;
        } else if (menuIdx == 5) {
          statsPage = 0;
          screen = SCR_VIEW_STATS;
        } else if (menuIdx == 6) {
          diagPage = 0;
          screen = SCR_DIAGNOSTICS;
        } else if (menuIdx == 7) {
          cfg.keyBeep = !cfg.keyBeep;
          saveSettings();
        } else if (menuIdx == 8) {
          cfg.hourChime = !cfg.hourChime;
          saveSettings();
        } else if (menuIdx == 9) {
          cfg.autoPage = !cfg.autoPage;
          lastAutoPageMs = millis();
          saveSettings();
        } else if (menuIdx == 10) {
          static const uint8_t kSteps[5] = {5, 15, 25, 50, 100};
          uint8_t nextPct = kSteps[0];
          for (uint8_t k = 0; k < 5; ++k) {
            if (cfg.ledBrightPct < kSteps[k]) {
              nextPct = kSteps[k];
              break;
            }
          }
          cfg.ledBrightPct = nextPct;
          saveSettings();
          ledPreviewUntilMs = millis() + 800UL;
        }
      }
      break;

    case SCR_EDIT_TIME:
      if (btn == BTN_BACK) {
        screen = SCR_MENU;
      } else if (btn == BTN_MENU) {
        if (editField < 4) {
          editField++;
        } else {
          editDt.sec = 0;
          rtc.writeTime(editDt);
          nowDt = editDt;
          rtcValid = true;
          screen = SCR_MENU;
        }
      } else if (btn == BTN_UP || btn == BTN_DOWN) {
        int dir = (btn == BTN_UP) ? 1 : -1;
        if (editField == 0)      editDt.hour  = (uint8_t)((editDt.hour + 24 + dir) % 24);
        else if (editField == 1) editDt.min   = (uint8_t)((editDt.min  + 60 + dir) % 60);
        else if (editField == 2) {
          uint8_t maxD = daysInMonth(editDt.month, editDt.year);
          editDt.day = (uint8_t)(((editDt.day - 1 + maxD + dir) % maxD) + 1);
        } else if (editField == 3) {
          editDt.month = (uint8_t)(((editDt.month - 1 + 12 + dir) % 12) + 1);
          uint8_t maxD = daysInMonth(editDt.month, editDt.year);
          if (editDt.day > maxD) editDt.day = maxD;
        } else if (editField == 4) {
          int ny = (int)editDt.year + dir;
          if (ny < 2024) ny = 2050;
          if (ny > 2050) ny = 2024;
          editDt.year = (uint16_t)ny;
        }
      }
      break;

    case SCR_EDIT_ALARM:
      if (btn == BTN_BACK) {
        saveSettings();
        screen = SCR_MENU;
      } else if (btn == BTN_MENU) {
        if (editField < 2) {
          editField++;
        } else {
          saveSettings();
          screen = SCR_MENU;
        }
      } else if (btn == BTN_UP || btn == BTN_DOWN) {
        int dir = (btn == BTN_UP) ? 1 : -1;
        if (editField == 0)      cfg.alarmEnabled = !cfg.alarmEnabled;
        else if (editField == 1) cfg.alarmHour = (uint8_t)((cfg.alarmHour + 24 + dir) % 24);
        else if (editField == 2) cfg.alarmMin  = (uint8_t)((cfg.alarmMin  + 60 + dir) % 60);
      }
      break;

    case SCR_EDIT_LIMITS:
      if (btn == BTN_BACK) {
        saveSettings();
        screen = SCR_MENU;
      } else if (btn == BTN_MENU) {
        if (editField < 5) {
          editField++;
        } else {
          saveSettings();
          screen = SCR_MENU;
        }
      } else if (btn == BTN_UP || btn == BTN_DOWN) {
        int dir = (btn == BTN_UP) ? 1 : -1;
        if (editField == 0)      cfg.alertsEnabled = !cfg.alertsEnabled;
        else if (editField == 1) cfg.inTempMinC  = (int16_t)constrain(cfg.inTempMinC  + dir, 0, cfg.inTempMaxC - 1);
        else if (editField == 2) cfg.inTempMaxC  = (int16_t)constrain(cfg.inTempMaxC  + dir, cfg.inTempMinC + 1, 50);
        else if (editField == 3) cfg.outTempMinC = (int16_t)constrain(cfg.outTempMinC + dir, -40, cfg.outTempMaxC - 1);
        else if (editField == 4) cfg.outTempMaxC = (int16_t)constrain(cfg.outTempMaxC + dir, cfg.outTempMinC + 1, 60);
        else if (editField == 5) cfg.inHumMaxPct = (uint8_t)constrain((int)cfg.inHumMaxPct + dir, 30, 95);
      }
      break;

    case SCR_EDIT_NIGHT:
      if (btn == BTN_BACK) {
        saveSettings();
        if (!isNightTimeNow()) lcd.setBacklight(cfg.backlightOn);
        screen = SCR_MENU;
      } else if (btn == BTN_MENU) {
        if (editField < 2) {
          editField++;
        } else {
          saveSettings();
          if (!isNightTimeNow()) lcd.setBacklight(cfg.backlightOn);
          screen = SCR_MENU;
        }
      } else if (btn == BTN_UP || btn == BTN_DOWN) {
        int dir = (btn == BTN_UP) ? 1 : -1;
        if (editField == 0)      cfg.nightModeEnabled = !cfg.nightModeEnabled;
        else if (editField == 1) cfg.nightStartHour   = (uint8_t)((cfg.nightStartHour + 24 + dir) % 24);
        else if (editField == 2) cfg.nightEndHour     = (uint8_t)((cfg.nightEndHour   + 24 + dir) % 24);
      }
      break;

    case SCR_CALIBRATION:
      if (btn == BTN_BACK) {
        saveSettings();
        screen = SCR_MENU;
      } else if (btn == BTN_MENU) {
        if (editField < 2) {
          editField++;
        } else {
          saveSettings();
          screen = SCR_MENU;
        }
      } else if (btn == BTN_UP || btn == BTN_DOWN) {
        int dir = (btn == BTN_UP) ? 1 : -1;
        if (editField == 0) {
          cfg.inTempOffHalfC = (int8_t)constrain((int)cfg.inTempOffHalfC + dir, -20, 20);
          applyCalibration();
        } else if (editField == 1) {
          cfg.inHumOffsetPct = (int8_t)constrain((int)cfg.inHumOffsetPct + dir, -25, 25);
          applyCalibration();
        } else if (editField == 2) {
          cfg.altitudeM = (int16_t)constrain((int)cfg.altitudeM + dir * 10, 0, 3000);
        }
      }
      break;

    case SCR_VIEW_STATS:
      if (btn == BTN_BACK) {
        screen = SCR_MENU;
      } else if (btn == BTN_UP || btn == BTN_DOWN) {
        statsPage = (uint8_t)((statsPage + 1) % 3);
      } else if (btn == BTN_MENU) {
        resetStatsData();
        saveStats();
        beepShort(1320, 30);
      }
      break;

    case SCR_DIAGNOSTICS:
      if (btn == BTN_BACK || btn == BTN_MENU) {
        if (diagTestRunning) {
          diagTestRunning = false;
          diagTestPhase = 0;
          stopBuzzerHard();
          allStatusLedsOff();
        }
        screen = SCR_MENU;
      } else if (btn == BTN_UP) {
        if (!diagTestRunning) {
          stopBuzzerHard();
          diagTestPhase = 0;
          diagTestRunning = true;
          diagTestStartMs = millis();
        }
      } else if (btn == BTN_DOWN) {
        (void)od;
        if (!diagTestRunning) {
          diagPage = (uint8_t)((diagPage + 1) % 3);
        }
      }
      break;
  }

  Serial.printf("[BTN] ACT %s scr=%u->%u menuIdx=%u\n",
                btnName(btn), (unsigned)prevScr, (unsigned)screen, (unsigned)menuIdx);
}

// ============================================================================
//  15. ОТРИСОВКА ЭКРАНОВ НА ДИСПЛЕЕ LCD 2004
// ============================================================================
static void fmtSignedTemp(char* out, size_t sz, float t) {
  if (isnan(t)) {
    snprintf(out, sz, " --.-");
  } else {
    snprintf(out, sz, "%+5.1f", (double)t);
  }
}

static void renderMainScreen(const OutdoorData& od) {
  char r0[21], r1[21], r2[21], r3[21];
  uint32_t now = millis();
  bool sWarn = false, bWarn = false, lWarn = false;
  checkWarnings(od, sWarn, bWarn, lWarn);
  ForecastInfo fc = computeForecast(now);
  VentInfo vi = computeVentInfo(od, bWarn);
  char outArrow = calcOutdoorTrendArrow(od, bWarn, now);
  bool nightNow = isNightTimeNow();

  // Строка 0: Время, дата и значок будильника / отсрочки (Z) / ночного режима / тревоги
  char icon = alarmActive ? '!' : (alarmSnoozed ? 'Z' : (cfg.alarmEnabled ? '\x03' : (nightNow ? 'N' : ' ')));
  if (rtcValid) {
    snprintf(r0, sizeof(r0), "%02u:%02u:%02u %02u.%02u.%02u  %c",
             nowDt.hour, nowDt.min, nowDt.sec,
             nowDt.day, nowDt.month, (unsigned)(nowDt.year % 100), icon);
  } else {
    snprintf(r0, sizeof(r0), "--:--:-- RTC ERR   %c", icon);
  }

  if (mainPage == 0) {
    // Строка 1: Внутренняя температура, влажность, давление (мм рт. ст.)
    char tInBuf[8];
    fmtSignedTemp(tInBuf, sizeof(tInBuf), inTempC);
    char hInBuf[5];
    if (isnan(inHumPct)) snprintf(hInBuf, sizeof(hInBuf), "--%%");
    else                 snprintf(hInBuf, sizeof(hInBuf), "%2.0f%%", (double)inHumPct);

    char pBuf[7];
    if (isnan(inPressMm)) snprintf(pBuf, sizeof(pBuf), " ---mm");
    else                  snprintf(pBuf, sizeof(pBuf), "%4.0fmm", (double)inPressMm);

    snprintf(r1, sizeof(r1), "IN:%s\x01" "C %s%s", tInBuf, hInBuf, pBuf);

    // Строка 2: Наружная температура (со стрелкой тренда возле показания), влажность и статус BLE
    char tOutBuf[8];
    fmtSignedTemp(tOutBuf, sizeof(tOutBuf), (od.hasPacket && !od.sensorError) ? od.tempC : NAN);
    char hOutBuf[5];
    if (!od.hasPacket || od.sensorError) snprintf(hOutBuf, sizeof(hOutBuf), "--%%");
    else                                 snprintf(hOutBuf, sizeof(hOutBuf), "%2.0f%%", (double)od.humPct);

    if (outArrow != ' ') {
      snprintf(r2, sizeof(r2), "OUT:%s\x01" "C%c %s\x02OK ", tOutBuf, outArrow, hOutBuf);
    } else {
      const char* bleTag = (!od.hasPacket) ? "WAIT" : (od.sensorError ? "ERR!" : (bWarn ? "OLD!" : " OK "));
      snprintf(r2, sizeof(r2), "OUT:%s\x01" "C %s\x02%s", tOutBuf, hOutBuf, bleTag);
    }

    // Строка 3: Аварии / чередующееся предупреждение шторма и заморозков / давление + прогноз + BLE
    bool showWeatherAlert = ((now / 3000UL) % 2) == 1 && (fc.stormWarn || vi.frostWarn);
    if (alarmActive) {
      snprintf(r3, sizeof(r3), "ALARM! [BK]Of [UP]5m");
    } else if (sWarn) {
      snprintf(r3, sizeof(r3), "WARN: SENSOR FAULT! ");
    } else if (bWarn) {
      snprintf(r3, sizeof(r3), "WARN: NO BLE >180s! ");
    } else if (lWarn) {
      snprintf(r3, sizeof(r3), "ALERT: LIMIT EXCEED!");
    } else if (showWeatherAlert) {
      if (fc.stormWarn) {
        snprintf(r3, sizeof(r3), "WARN: STORM ALERT!  ");
      } else if (vi.iceRisk) {
        snprintf(r3, sizeof(r3), "WARN: ICE/FROST RISK");
      } else {
        snprintf(r3, sizeof(r3), "WARN: FROST RISK!   ");
      }
    } else {
      char hpaStr[8];
      if (isnan(inPressHpa)) snprintf(hpaStr, sizeof(hpaStr), "----");
      else                   snprintf(hpaStr, sizeof(hpaStr), "%4.0f", (double)inPressHpa);

      if (od.hasPacket) {
        uint32_t ageS = (now - od.lastRxMs) / 1000UL;
        if (ageS > 999UL) ageS = 999UL;
        snprintf(r3, sizeof(r3), "P:%s%c%s BLE:%3lus",
                 hpaStr, fc.arrow, fc.code4, (unsigned long)ageS);
      } else {
        snprintf(r3, sizeof(r3), "P:%s%c%s BLE:wait",
                 hpaStr, fc.arrow, fc.code4);
      }
    }
  } else if (mainPage == 1) {
    // Страница 2 (кнопка DOWN): подробный барометрический прогноз (Замбретти + 3ч тренд + P0)
    snprintf(r1, sizeof(r1), "Fcst:%-15s", fc.desc);
    if (fc.hasTrend) {
      float dpMm = fc.dp3hHpa * 0.750062f;
      snprintf(r2, sizeof(r2), "%cdP:%+5.1fmm %+5.1fhPa",
               fc.preliminary ? '~' : ' ', (double)dpMm, (double)fc.dp3hHpa);
    } else if (fc.valid) {
      uint16_t rem = (fc.elapsedMin < 15) ? (uint16_t)(15 - fc.elapsedMin) : 1;
      snprintf(r2, sizeof(r2), "Wait %2um (%2um/15m)",
               (unsigned)rem, (unsigned)fc.elapsedMin);
    } else {
      snprintf(r2, sizeof(r2), "Sensor BMP280 fault ");
    }
    if (isnan(inPressMm)) {
      snprintf(r3, sizeof(r3), "Now: ---.-mm[DN]=Nxt");
    } else if (cfg.altitudeM > 0 && !isnan(fc.pSeaHpa)) {
      float pSeaMm = fc.pSeaHpa * 0.750062f;
      snprintf(r3, sizeof(r3), "P0:%5.1fmm  [DN]=Nxt", (double)pSeaMm);
    } else {
      snprintf(r3, sizeof(r3), "Now:%5.1fmm [DN]=Nxt", (double)inPressMm);
    }
  } else if (mainPage == 2) {
    // Страница 3 (кнопка DOWN): 2-строчный 16-уровневый график давления (до 12 часов)
    float pts[CHART_LEN] = {0};
    uint8_t nPts = 0;
    char spanStr[6] = " -- ";

    if (chartCount >= 3) {
      uint8_t savedTake = (chartCount <= (CHART_LEN - 1)) ? chartCount : (uint8_t)(CHART_LEN - 1);
      uint8_t startIdx = (chartCount < CHART_LEN)
                         ? (uint8_t)(chartCount - savedTake)
                         : (uint8_t)((chartHead + CHART_LEN - savedTake) % CHART_LEN);
      for (uint8_t i = 0; i < savedTake; ++i) {
        pts[nPts++] = chartHist[(uint8_t)((startIdx + i) % CHART_LEN)];
      }
      if (chartBinCnt > 0) {
        pts[nPts++] = (float)(chartBinSumMm / (double)chartBinCnt);
      } else if (!isnan(inPressMm)) {
        pts[nPts++] = inPressMm;
      }
      uint32_t totalMin = (uint32_t)(savedTake) * 45UL + (now - chartLastStepMs) / 60000UL;
      if (totalMin > 720UL) totalMin = 720UL;
      snprintf(spanStr, sizeof(spanStr), " %2luh", (unsigned long)((totalMin + 30UL) / 60UL));
    } else if (pressHistCount > 0) {
      uint8_t savedTake = (pressHistCount <= (CHART_LEN - 1)) ? pressHistCount : (uint8_t)(CHART_LEN - 1);
      uint8_t startIdx = (pressHistCount < PRESS_HIST_LEN)
                         ? (uint8_t)(pressHistCount - savedTake)
                         : (uint8_t)((pressHistHead + PRESS_HIST_LEN - savedTake) % PRESS_HIST_LEN);
      for (uint8_t i = 0; i < savedTake; ++i) {
        pts[nPts++] = pressHist[(uint8_t)((startIdx + i) % PRESS_HIST_LEN)] * 0.750062f;
      }
      if (!isnan(pressSmoothHpa)) {
        pts[nPts++] = pressSmoothHpa * 0.750062f;
      }
      uint32_t totalMin = (uint32_t)(savedTake - 1) * 5UL + (now - pressLastStepMs) / 60000UL;
      if (totalMin < 60UL) snprintf(spanStr, sizeof(spanStr), " %2lum", (unsigned long)totalMin);
      else                 snprintf(spanStr, sizeof(spanStr), " %2luh", (unsigned long)((totalMin + 30UL) / 60UL));
    }

    if (isnan(inPressMm)) {
      snprintf(r0, sizeof(r0), "P-CHART ---  ---.-mm");
    } else {
      snprintf(r0, sizeof(r0), "P-CHART%4s %5.1fmm", spanStr, (double)inPressMm);
    }

    char barTop[17], barBot[17];
    memset(barTop, ' ', 16);
    memset(barBot, ' ', 16);
    barTop[16] = '\0';
    barBot[16] = '\0';

    if (nPts == 0) {
      snprintf(r1, sizeof(r1), "---|   No BMP280    ");
      snprintf(r2, sizeof(r2), "---|                ");
      snprintf(r3, sizeof(r3), "dP: ---.-mm [DN]=Nxt");
    } else {
      float minV = pts[0], maxV = pts[0];
      for (uint8_t i = 1; i < nPts; ++i) {
        if (pts[i] < minV) minV = pts[i];
        if (pts[i] > maxV) maxV = pts[i];
      }
      if ((maxV - minV) < 2.5f) {
        float mid = 0.5f * (minV + maxV);
        minV = mid - 1.25f;
        maxV = mid + 1.25f;
      }
      float spanV = maxV - minV;
      uint8_t offset = (uint8_t)(CHART_LEN - nPts);
      for (uint8_t i = 0; i < nPts; ++i) {
        int lvl = (int)lroundf(((pts[i] - minV) / spanV) * 15.0f);
        if (lvl < 0) lvl = 0;
        if (lvl > 15) lvl = 15;
        uint8_t col = (uint8_t)(offset + i);
        if (lvl < 8) {
          barTop[col] = ' ';
          barBot[col] = (lvl == 7) ? '\xFF' : (char)(lvl + 1);
        } else {
          barTop[col] = (lvl == 15) ? '\xFF' : (char)(lvl - 7);
          barBot[col] = '\xFF';
        }
      }
      snprintf(r1, sizeof(r1), "%3.0f|%s", (double)maxV, barTop);
      snprintf(r2, sizeof(r2), "%3.0f|%s", (double)minV, barBot);
      float dpWin = (nPts >= 2) ? (pts[nPts - 1] - pts[0]) : 0.0f;
      snprintf(r3, sizeof(r3), "dP:%+5.1fmm  [DN]=Nxt", (double)dpWin);
    }
  } else {
    // Страница 4 (кнопка DOWN): точка росы, конденсат, совет по проветриванию, заморозки и BLE
    if (vi.hasInDew) {
      if (vi.condenseRisk) {
        snprintf(r1, sizeof(r1), "Td:%+5.1f\x01" "C CONDENSE!", (double)vi.dewInC);
      } else {
        snprintf(r1, sizeof(r1), "Td:%+5.1f\x01" "C %-9s", (double)vi.dewInC, vi.comfort);
      }
    } else {
      snprintf(r1, sizeof(r1), "Comfort: %-11s", vi.comfort);
    }

    if (vi.hasOutData) {
      if (vi.frostWarn && ((now / 3000UL) % 2) == 1) {
        snprintf(r2, sizeof(r2), "%s:%+5.1f\x01" "C  ",
                 vi.iceRisk ? "ICE RISK " : "FROST!Out", (double)od.tempC);
      } else {
        snprintf(r2, sizeof(r2), "Vent:%-8s %+5.1fg", vi.advice8, (double)vi.ahDiffGm3);
      }
    } else {
      snprintf(r2, sizeof(r2), "Vent: wait BLE data ");
    }

    if (od.hasPacket) {
      snprintf(r3, sizeof(r3), "BLE:%4ddBm [DN]=End", od.rssi);
    } else {
      snprintf(r3, sizeof(r3), "BLE:no sig [DN]=End ");
    }
  }

  lcd.printLine(0, r0);
  lcd.printLine(1, r1);
  lcd.printLine(2, r2);
  lcd.printLine(3, r3);
}

static void renderMenuScreen() {
  static const char* items[11] = {
    "Set Time & Date",
    "Alarm Settings",
    "Alert Limits",
    "Night Mode",
    "Calibration",
    "Statistics Min/Max",
    "Diagnostics",
    "Key Sound",
    "Hour Chime",
    "Auto-Page",
    "LED Bright"
  };

  lcd.printLine(0, "=== MAIN MENU ======");
  uint8_t top = (menuIdx >= 3) ? (uint8_t)(menuIdx - 2) : 0;
  if (top > 8) top = 8;
  for (uint8_t row = 1; row < 4; ++row) {
    uint8_t idx = (uint8_t)(top + row - 1);
    char line[21];
    if (idx < 11) {
      char mark = (idx == menuIdx) ? '\x04' : ' ';
      if (idx == 7) {
        snprintf(line, sizeof(line), "%c8.Key Sound: %s", mark, cfg.keyBeep ? "ON " : "OFF");
      } else if (idx == 8) {
        snprintf(line, sizeof(line), "%c9.Hour Chime:%s", mark, cfg.hourChime ? "ON " : "OFF");
      } else if (idx == 9) {
        snprintf(line, sizeof(line), "%c10.Auto-Page:%s", mark, cfg.autoPage ? "ON " : "OFF");
      } else if (idx == 10) {
        snprintf(line, sizeof(line), "%c11.LED Brt: %3u%%", mark, (unsigned)cfg.ledBrightPct);
      } else {
        snprintf(line, sizeof(line), "%c%u.%s", mark, idx + 1, items[idx]);
      }
    } else {
      line[0] = '\0';
    }
    lcd.printLine(row, line);
  }
}

static void renderEditTimeScreen() {
  static const char* fNames[5] = {"Hour", "Minute", "Day", "Month", "Year"};
  char r1[21], r2[21];
  snprintf(r1, sizeof(r1), "Time: %02u:%02u", editDt.hour, editDt.min);
  snprintf(r2, sizeof(r2), "Date: %02u.%02u.%04u", editDt.day, editDt.month, editDt.year);
  char r3[21];
  snprintf(r3, sizeof(r3), "Edit:%-6s [OK=Next]", fNames[editField]);
  lcd.printLine(0, "== SET TIME/DATE ===");
  lcd.printLine(1, r1);
  lcd.printLine(2, r2);
  lcd.printLine(3, r3);
}

static void renderEditAlarmScreen() {
  static const char* fNames[3] = {"Enable", "Hour", "Minute"};
  char r1[21], r2[21], r3[21];
  snprintf(r1, sizeof(r1), "Alarm: %s", cfg.alarmEnabled ? "ON " : "OFF");
  snprintf(r2, sizeof(r2), "Time : %02u:%02u", cfg.alarmHour, cfg.alarmMin);
  snprintf(r3, sizeof(r3), "Edit:%-6s [OK=Next]", fNames[editField]);
  lcd.printLine(0, "== ALARM SETTINGS ==");
  lcd.printLine(1, r1);
  lcd.printLine(2, r2);
  lcd.printLine(3, r3);
}

static void renderEditLimitsScreen() {
  char r1[21], r2[21], r3[21];
  if (editField <= 2) {
    snprintf(r1, sizeof(r1), "%cAlerts: %s", (editField == 0) ? '\x04' : ' ', cfg.alertsEnabled ? "ON" : "OFF");
    snprintf(r2, sizeof(r2), "%cInTmin:%+3d  %cMax:%+3d",
             (editField == 1) ? '\x04' : ' ', cfg.inTempMinC,
             (editField == 2) ? '\x04' : ' ', cfg.inTempMaxC);
  } else {
    snprintf(r1, sizeof(r1), "%cOutMin:%+3d  %cMax:%+3d",
             (editField == 3) ? '\x04' : ' ', cfg.outTempMinC,
             (editField == 4) ? '\x04' : ' ', cfg.outTempMaxC);
    snprintf(r2, sizeof(r2), "%cInHumMax: %2u%%", (editField == 5) ? '\x04' : ' ', cfg.inHumMaxPct);
  }
  snprintf(r3, sizeof(r3), "[UP/DN]Val [MN]=Next");
  lcd.printLine(0, "== ALERT LIMITS ====");
  lcd.printLine(1, r1);
  lcd.printLine(2, r2);
  lcd.printLine(3, r3);
}

static void renderEditNightScreen() {
  static const char* fNames[3] = {"Enabl", "Start", "End  "};
  char r1[21], r2[21], r3[21];
  snprintf(r1, sizeof(r1), "%cNight Mode: %s", (editField == 0) ? '\x04' : ' ',
           cfg.nightModeEnabled ? "ON " : "OFF");
  snprintf(r2, sizeof(r2), "%cFr %02u:00 %cTo %02u:00",
           (editField == 1) ? '\x04' : ' ', cfg.nightStartHour,
           (editField == 2) ? '\x04' : ' ', cfg.nightEndHour);
  snprintf(r3, sizeof(r3), "Edit:%-5s [OK=Next]", fNames[editField]);
  lcd.printLine(0, "=== NIGHT MODE =====");
  lcd.printLine(1, r1);
  lcd.printLine(2, r2);
  lcd.printLine(3, r3);
}

static void renderCalibrationScreen() {
  static const char* fNames[3] = {"T.Off", "H.Off", "Alt  "};
  char r1[21], r2[21], r3[21];
  float tOff = (float)cfg.inTempOffHalfC * 0.5f;
  snprintf(r1, sizeof(r1), "%cT:%+4.1f\x01" "C %cH:%+3d%%",
           (editField == 0) ? '\x04' : ' ', (double)tOff,
           (editField == 1) ? '\x04' : ' ', (int)cfg.inHumOffsetPct);
  float pSeaHpa = calcSeaLevelPressureHpa(inPressHpa, cfg.altitudeM);
  if (isnan(pSeaHpa)) {
    snprintf(r2, sizeof(r2), "%cAlt:%4dm P0: ---mm",
             (editField == 2) ? '\x04' : ' ', (int)cfg.altitudeM);
  } else {
    snprintf(r2, sizeof(r2), "%cAlt:%4dm P0:%4.0fmm",
             (editField == 2) ? '\x04' : ' ', (int)cfg.altitudeM, (double)(pSeaHpa * 0.750062f));
  }
  snprintf(r3, sizeof(r3), "Edit:%-5s [OK=Next]", fNames[editField]);
  lcd.printLine(0, "=== CALIBRATION ====");
  lcd.printLine(1, r1);
  lcd.printLine(2, r2);
  lcd.printLine(3, r3);
}

static void renderStatsScreen() {
  char r1[21], r2[21];
  if (statsPage == 0) {
    lcd.printLine(0, "== STATS: INDOOR ===");
    if (stats.hasIn) {
      snprintf(r1, sizeof(r1), "T:%+5.1f..%+5.1f\x01" "C", (double)stats.minInT, (double)stats.maxInT);
      snprintf(r2, sizeof(r2), "H:%4.0f ..%4.0f%%", (double)stats.minInH, (double)stats.maxInH);
    } else {
      snprintf(r1, sizeof(r1), "T: no data");
      snprintf(r2, sizeof(r2), "H: no data");
    }
  } else if (statsPage == 1) {
    lcd.printLine(0, "== STATS: OUTDOOR ==");
    if (stats.hasOut) {
      snprintf(r1, sizeof(r1), "T:%+5.1f..%+5.1f\x01" "C", (double)stats.minOutT, (double)stats.maxOutT);
      snprintf(r2, sizeof(r2), "H:%4.0f ..%4.0f%%", (double)stats.minOutH, (double)stats.maxOutH);
    } else {
      snprintf(r1, sizeof(r1), "T: no data");
      snprintf(r2, sizeof(r2), "H: no data");
    }
  } else {
    lcd.printLine(0, "== STATS: PRESS ====");
    if (stats.hasPress) {
      snprintf(r1, sizeof(r1), "Min: %5.1f mmHg", (double)stats.minPressMmHg);
      snprintf(r2, sizeof(r2), "Max: %5.1f mmHg", (double)stats.maxPressMmHg);
    } else {
      snprintf(r1, sizeof(r1), "P: no data");
      r2[0] = '\0';
    }
  }
  lcd.printLine(1, r1);
  lcd.printLine(2, r2);
  lcd.printLine(3, "[UP/DN]Pg  [MN]Reset");
}

static void renderDiagnosticsScreen(const OutdoorData& od) {
  if (diagTestRunning) return;
  char r1[21], r2[21], r3[21];
  if (diagPage == 0) {
    snprintf(r1, sizeof(r1), "AHT:%s BMP:0x%02X",
             aht20.isPresent() ? (aht20.isValid() ? "OK " : "ERR") : "NO ",
             bmp280.isPresent() ? bmp280.address() : 0);
    snprintf(r2, sizeof(r2), "LCD:0x%02X  RTC:%s",
             lcd.address(), rtcValid ? "OK " : "ERR");
    snprintf(r3, sizeof(r3), "[UP]Test   [DN]Page");
  } else if (diagPage == 1) {
    uint32_t anyCnt = 0;
    uint32_t lostCnt = 0;
    portENTER_CRITICAL(&bleMux);
    anyCnt = bleAnyCount;
    lostCnt = bleLostCount;
    portEXIT_CRITICAL(&bleMux);
    if (od.hasPacket) {
      uint32_t tot = bleRxCount + lostCnt;
      uint16_t prrPct = (tot > 0) ? (uint16_t)((bleRxCount * 100UL) / tot) : 100U;
      if (prrPct > 100U) prrPct = 100U;
      int rssiClip = constrain(od.rssi, -99, 0);
      snprintf(r1, sizeof(r1), "BLE:#%3u %3ddB %3u%%", (unsigned)od.seq, rssiClip, (unsigned)prrPct);
      snprintf(r2, sizeof(r2), "Rx:%lu Lost:%lu", (unsigned long)bleRxCount, (unsigned long)lostCnt);
    } else {
      uint32_t gapCnt = 0;
      portENTER_CRITICAL(&bleMux);
      gapCnt = bleGapResCount;
      portEXIT_CRITICAL(&bleMux);
      snprintf(r1, sizeof(r1), "BLE:wait Any:%lu", (unsigned long)anyCnt);
      snprintf(r2, sizeof(r2), "Gap:%lu st:%d/%d",
               (unsigned long)gapCnt, bleGapParamStatus, bleGapStartStatus);
    }
    snprintf(r3, sizeof(r3), "[DN]Page [BK]Back");
  } else {
    if (bmp280.isPresent()) {
      char tStr[8], pStr[6];
      if (isnan(bmp280.lastTempC())) snprintf(tStr, sizeof(tStr), " --.-");
      else snprintf(tStr, sizeof(tStr), "%+5.1f", (double)bmp280.lastTempC());
      if (isnan(inPressHpa)) snprintf(pStr, sizeof(pStr), "----");
      else snprintf(pStr, sizeof(pStr), "%4.0f", (double)inPressHpa);
      snprintf(r1, sizeof(r1), "B:%02X/%02X %sC %s",
               bmp280.address(), bmp280.chipId(), tStr, pStr);
      snprintf(r2, sizeof(r2), "P:%6ld P1:%5u",
               (long)bmp280.lastAdcP(), (unsigned)bmp280.digP1());
    } else {
      snprintf(r1, sizeof(r1), "BMP280: NOT FOUND   ");
      snprintf(r2, sizeof(r2), "Check 3V3 / SDA/SCL ");
    }
    snprintf(r3, sizeof(r3), "[DN]Page [BK]Back");
  }
  lcd.printLine(0, "== DIAGNOSTICS =====");
  lcd.printLine(1, r1);
  lcd.printLine(2, r2);
  lcd.printLine(3, r3);
}

static void i2cRecoverAndScan() {
  static bool wireInitialized = false;
  if (wireInitialized) {
#if defined(WIRE_HAS_END)
    Wire.end();
    delay(2);
#endif
  }
  pinMode(PIN_I2C_SDA, INPUT_PULLUP);
  pinMode(PIN_I2C_SCL, INPUT_PULLUP);
  delayMicroseconds(50);
  i2cSdaBoot = (uint8_t)digitalRead(PIN_I2C_SDA);
  i2cSclBoot = (uint8_t)digitalRead(PIN_I2C_SCL);

  // Если один из I2C-модулей завис и удерживает SDA в LOW, выдаём 9 тактов SCL + STOP
  if (i2cSdaBoot == LOW && i2cSclBoot == HIGH) {
    pinMode(PIN_I2C_SCL, OUTPUT);
    for (uint8_t i = 0; i < 9; ++i) {
      digitalWrite(PIN_I2C_SCL, LOW);
      delayMicroseconds(10);
      digitalWrite(PIN_I2C_SCL, HIGH);
      delayMicroseconds(10);
    }
    pinMode(PIN_I2C_SDA, OUTPUT);
    digitalWrite(PIN_I2C_SDA, LOW);
    delayMicroseconds(10);
    digitalWrite(PIN_I2C_SCL, HIGH);
    delayMicroseconds(10);
    digitalWrite(PIN_I2C_SDA, HIGH);
    delayMicroseconds(10);
    pinMode(PIN_I2C_SDA, INPUT_PULLUP);
    pinMode(PIN_I2C_SCL, INPUT_PULLUP);
    delayMicroseconds(50);
  }

  i2cSdaPost = (uint8_t)digitalRead(PIN_I2C_SDA);
  i2cSclPost = (uint8_t)digitalRead(PIN_I2C_SCL);

  Wire.begin(PIN_I2C_SDA, PIN_I2C_SCL);
  wireInitialized = true;
  Wire.setClock(100000);
  Wire.setTimeOut(50);

  if (i2cSdaPost == LOW || i2cSclPost == LOW) {
    snprintf(i2cScanList, sizeof(i2cScanList), "BUS_LOW");
    return;
  }

  size_t pos = 0;
  for (uint8_t addr = 0x08; addr <= 0x77; ++addr) {
    Wire.beginTransmission(addr);
    if (Wire.endTransmission() == 0) {
      if (pos + 5 < sizeof(i2cScanList)) {
        pos += (size_t)snprintf(i2cScanList + pos, sizeof(i2cScanList) - pos,
                                "%s%02X", (pos > 0) ? "," : "", addr);
      }
    }
  }
  if (pos == 0) {
    snprintf(i2cScanList, sizeof(i2cScanList), "none");
  }
}

static void printDiagReport(uint32_t now, const OutdoorData& od) {
  (void)od;
  Serial.printf("[DIAG] rst=%d I2C=%u,%u->%u,%u[%s] LCD=0x%02X(bl=%d) AHT=%d(ok=%d) BMP=0x%02X(ok=%d) RTC=%d(%02X,%02X) stuckBtn=%d%d%d%d\n",
                bootResetReason,
                (unsigned)i2cSdaBoot, (unsigned)i2cSclBoot,
                (unsigned)i2cSdaPost, (unsigned)i2cSclPost, i2cScanList,
                lcd.isPresent() ? lcd.address() : 0, (int)lcd.getBacklight(),
                (int)aht20.isPresent(), (int)aht20.isValid(),
                bmp280.isPresent() ? bmp280.address() : 0, (int)bmp280.isValid(),
                (int)rtcValid, (unsigned)rtc.lastRaw0(), (unsigned)rtc.lastRaw1(),
                (int)btnStuckAtBoot[0], (int)btnStuckAtBoot[1],
                (int)btnStuckAtBoot[2], (int)btnStuckAtBoot[3]);
  uint32_t anyCnt = 0;
  uint32_t gapCnt = 0;
  uint32_t lostCnt = 0;
  portENTER_CRITICAL(&bleMux);
  anyCnt = bleAnyCount;
  gapCnt = bleGapResCount;
  lostCnt = bleLostCount;
  portEXIT_CRITICAL(&bleMux);
  bool sWarn = false, bWarn = false, lWarn = false;
  checkWarnings(od, sWarn, bWarn, lWarn);
  ForecastInfo fc = computeForecast(now);
  VentInfo vi = computeVentInfo(od, bWarn);
  Serial.printf("[STAT] up=%lus scr=%u BTN=%d%d%d%d T=%.1f H=%.0f P=%.0fmm FCST=%s(%+.2fhPa,%um) Td=%.1f V=%s N=%d Chm=%d Auto=%d LED=%u%% BLE_rx=%lu(lost=%lu,any=%lu,gap=%lu,st=%d/%d) buzz=%d\n",
                (unsigned long)(now / 1000UL), (unsigned)screen,
                digitalRead(PIN_BTN_MENU), digitalRead(PIN_BTN_UP),
                digitalRead(PIN_BTN_DOWN), digitalRead(PIN_BTN_BACK),
                (double)inTempC, (double)inHumPct, (double)inPressMm,
                fc.code4, (double)fc.dp3hHpa, (unsigned)fc.elapsedMin,
                (double)vi.dewInC, vi.advice8, (int)isNightTimeNow(),
                (int)cfg.hourChime, (int)cfg.autoPage, (unsigned)cfg.ledBrightPct,
                (unsigned long)bleRxCount, (unsigned long)lostCnt, (unsigned long)anyCnt, (unsigned long)gapCnt,
                bleGapParamStatus, bleGapStartStatus,
                (int)(buzzerToneActive || alarmActive || diagTestRunning));
  Serial.printf("[BMP] ok=%d adcP=%ld adcT=%ld Tb=%.2fC P=%.2fhPa(%.1fmm) ctrl=0x%02X cfg=0x%02X\n",
                (int)bmp280.isValid(), (long)bmp280.lastAdcP(), (long)bmp280.lastAdcT(),
                (double)bmp280.lastTempC(), (double)inPressHpa, (double)inPressMm,
                (unsigned)bmp280.ctrlMeas(), (unsigned)bmp280.configReg());
}

// ============================================================================
//  16. SETUP И ОСНОВНОЙ ЦИКЛ LOOP
// ============================================================================
void setup() {
  Serial.begin(115200);
  delay(300);
  Serial.println();
  Serial.println(F("\n[METEO-IN] Starting Indoor Weather Station..."));

  ledPwmInit();
  pinMode(PIN_BUZZER, OUTPUT);
  digitalWrite(PIN_BUZZER, LOW);

  pinMode(PIN_BTN_MENU, INPUT_PULLUP);
  pinMode(PIN_BTN_UP,   INPUT_PULLUP);
  pinMode(PIN_BTN_DOWN, INPUT_PULLUP);
  pinMode(PIN_BTN_BACK, INPUT_PULLUP);
  delay(5);
  for (uint8_t i = 0; i < 4; ++i) {
    bool lvl = digitalRead(buttons[i].pin);
    buttons[i].lastRaw = lvl;
    buttons[i].stableState = lvl;
    btnStuckAtBoot[i] = (lvl == LOW);
    if (btnStuckAtBoot[i]) {
      Serial.printf("[BTN] WARNING: %s(GPIO%u) is LOW at boot (short to GND or held)!\n",
                    btnName(buttons[i].id), (unsigned)buttons[i].pin);
    }
  }

  bootResetReason = (int)esp_reset_reason();
  Serial.printf("[BOOT] Reset reason=%d\n", bootResetReason);
  Serial.printf("[BTN] Boot states: MNU=%d UP=%d DN=%d BCK=%d (1=OK,0=PRESSED/SHORT)\n",
                digitalRead(PIN_BTN_MENU), digitalRead(PIN_BTN_UP),
                digitalRead(PIN_BTN_DOWN), digitalRead(PIN_BTN_BACK));

  loadNvs();
  cfg.backlightOn = true;  // при включении подсветка всегда включена

  i2cRecoverAndScan();
  Serial.printf("[I2C] SDA,SCL=%u,%u->%u,%u scan=[%s]\n",
                (unsigned)i2cSdaBoot, (unsigned)i2cSclBoot,
                (unsigned)i2cSdaPost, (unsigned)i2cSclPost, i2cScanList);

  if (lcd.begin()) {
    lcd.setBacklight(true);
    lcd.printLine(0, " ESP32 METEOSTATION ");
    lcd.printLine(1, "   Indoor Module    ");
    lcd.printLine(2, " Init sensors...    ");
    lcd.printLine(3, "                    ");
    Serial.printf("[LCD] Found at 0x%02X\n", lcd.address());
  } else {
    Serial.println(F("[LCD] Not found at 0x27 or 0x3F!"));
  }

  bool okAht = aht20.begin();
  bool okBmp = bmp280.begin();
  rtc.begin(PIN_RTC_RST, PIN_RTC_DAT, PIN_RTC_CLK);
  rtcValid = rtc.readTime(nowDt);

  Serial.printf("[AHT20] %s\n", okAht ? "OK (0x38)" : "NOT FOUND");
  Serial.printf("[BMP280] %s (0x%02X, id=0x%02X)\n", okBmp ? "OK" : "NOT FOUND/ERR", bmp280.address(), bmp280.chipId());
  if (okBmp) {
    Serial.printf("[BMP-CAL] ctrl=0x%02X cfg=0x%02X T=[%u,%d,%d] P=[%u,%d,%d,%d,%d,%d,%d,%d,%d]\n",
                  (unsigned)bmp280.ctrlMeas(), (unsigned)bmp280.configReg(),
                  (unsigned)bmp280.digT1(), (int)bmp280.digT2(), (int)bmp280.digT3(),
                  (unsigned)bmp280.digP1(), (int)bmp280.digP2(), (int)bmp280.digP3(),
                  (int)bmp280.digP4(), (int)bmp280.digP5(), (int)bmp280.digP6(),
                  (int)bmp280.digP7(), (int)bmp280.digP8(), (int)bmp280.digP9());
  }
  Serial.printf("[DS1302] %s\n", rtcValid ? "OK" : "CLOCK HALTED/ERROR");

  // Первый опрос датчиков до запуска BLE
  aht20.trigger();
  delay(90);
  aht20.poll(rawInTempC, rawInHumPct);
  float bmpT = NAN;
  bmp280.read(bmpT, inPressHpa, inPressMm);
  if (isnan(rawInTempC) && !isnan(bmpT)) rawInTempC = bmpT;
  applyCalibration();
  recordPressureSample(inPressHpa, millis());
  updateIndoorStats();

  lcd.printLine(2, " Init BLE radio...  ");
  Serial.println(F("[BLE] Initializing..."));

  // Инициализация BLE-сканера (неблокирующие циклы по 10 с + прямой парсинг raw payload)
  BLEDevice::init("METEO-IN");
  BLEDevice::setCustomGapHandler(onIndoorGapEvent);
  pBLEScan = BLEDevice::getScan();
  pBLEScan->setAdvertisedDeviceCallbacks(&bleAdvCallbacks, true, false);
  pBLEScan->setActiveScan(false);
  pBLEScan->setInterval(80);
  pBLEScan->setWindow(72);
  delay(50);
  bool scanOk = startBleScanCycle();
  uint32_t bleWaitMs = millis();
  while (!bleGapStartSeen && (millis() - bleWaitMs) < 300UL) {
    delay(5);
  }
  if (bleGapStartSeen && bleGapStartStatus != 0) {
    delay(50);
    scanOk = startBleScanCycle();
  }
  Serial.printf("[BLE] Scan started: ok=%d paramSt=%d startSt=%d dur=%lus\n",
                (int)scanOk, bleGapParamStatus, bleGapStartStatus, (unsigned long)BLE_SCAN_TIME_S);

  // Повторная синхронизация LCD после пика потребления BLE-радиомодуля
  delay(100);
  if (lcd.begin()) {
    lcd.setBacklight(true);
  }

  digitalWrite(PIN_BUZZER, LOW);
  delay(200);
  lastStatsSaveMs = millis();
  lastDiagPrintMs = millis();
  initialDiagPrinted = false;
}

void loop() {
  uint32_t now = millis();

  // 1. Неблокирующий перезапуск окна BLE-сканирования (+ сторожевой таймер)
  if (pBLEScan != nullptr) {
    bool scanTimedOut = (!bleScanDone) && ((now - bleScanStartMs) >= (BLE_SCAN_TIME_S * 1000UL + 3500UL));
    if (bleScanDone || scanTimedOut) {
      if (scanTimedOut) {
        Serial.printf("[BLE] Scan watchdog restart (paramSt=%d startSt=%d)\n",
                      bleGapParamStatus, bleGapStartStatus);
        pBLEScan->stop();
        delay(20);
      }
      startBleScanCycle();
    }
  }

  // 2. Безопасное копирование последних уличных данных из BLE-потока
  OutdoorData od{};
  bool hasDbg = false;
  uint8_t dbgLen = 0;
  uint8_t dbgReason = 0;
  int dbgRssi = 0;
  uint8_t dbgBuf[16] = {0};
  portENTER_CRITICAL(&bleMux);
  bool gotNewBle = bleOut.newEvent;
  bleOut.newEvent = false;
  od = bleOut;
  if (bleDbgPending) {
    hasDbg = true;
    dbgLen = bleDbgLen;
    dbgReason = bleDbgReason;
    dbgRssi = bleDbgRssi;
    for (uint8_t i = 0; i < dbgLen; ++i) dbgBuf[i] = bleDbgBytes[i];
    bleDbgPending = false;
  }
  portEXIT_CRITICAL(&bleMux);

  static uint32_t lastBleRawLogMs = 0;
  if (hasDbg && (now - lastBleRawLogMs) >= 1000UL) {
    lastBleRawLogMs = now;
    char hexStr[50] = {0};
    size_t hpos = 0;
    for (uint8_t i = 0; i < dbgLen && hpos + 4 < sizeof(hexStr); ++i) {
      hpos += (size_t)snprintf(hexStr + hpos, sizeof(hexStr) - hpos,
                               "%s%02X", (i > 0) ? " " : "", dbgBuf[i]);
    }
    static const char* const reasonStr[5] = {"ok", "noMfg", "len<12", "badHdr", "badCrc"};
    const char* rStr = (dbgReason < 5) ? reasonStr[dbgReason] : "?";
    Serial.printf("[BLE-RAW] st=%s rssi=%d mfgLen=%u hex=[%s]\n",
                  rStr, dbgRssi, (unsigned)dbgLen, (dbgLen > 0) ? hexStr : "none");
  }

  if (gotNewBle) {
    bleRxCount++;
    blueLedPulseUntilMs = now + 250UL;
    if (!od.sensorError) {
      updateOutdoorStats(od.tempC, od.humPct);
      recordOutdoorTempSample(od.tempC, now);
    }
    Serial.printf("[BLE] seq=%u T=%.2fC H=%.1f%% RSSI=%d err=%d lost=%lu\n",
                  od.seq, od.tempC, od.humPct, od.rssi, (int)od.sensorError,
                  (unsigned long)bleLostCount);
  }

  // 3. Неблокирующий опрос AHT20, BMP280 и DS1302 (+ автовосстановление при сбоях I2C)
  if (aht20.isMeasuring()) {
    float t = NAN, h = NAN;
    if (aht20.poll(t, h)) {
      ahtFailStreak = 0;
      rawInTempC  = t;
      rawInHumPct = h;
      float bmpT = NAN;
      bool okB = bmp280.read(bmpT, inPressHpa, inPressMm);
      bmpFailStreak = okB ? 0 : (uint8_t)(bmpFailStreak < 250 ? bmpFailStreak + 1 : 250);
      if (isnan(rawInTempC) && !isnan(bmpT)) rawInTempC = bmpT;
      applyCalibration();
      recordPressureSample(inPressHpa, now);
      updateIndoorStats();
    } else if (!aht20.isMeasuring()) {
      if (ahtFailStreak < 250) ahtFailStreak++;
      float bmpT = NAN;
      bool okB = bmp280.read(bmpT, inPressHpa, inPressMm);
      bmpFailStreak = okB ? 0 : (uint8_t)(bmpFailStreak < 250 ? bmpFailStreak + 1 : 250);
      if (okB) {
        if (!isnan(bmpT) && isnan(rawInTempC)) rawInTempC = bmpT;
        applyCalibration();
        recordPressureSample(inPressHpa, now);
        updateIndoorStats();
      }
    }
  } else if ((now - lastSensorStartMs) >= SENSOR_PERIOD_MS) {
    lastSensorStartMs = now;
    if (!aht20.trigger()) {
      if (ahtFailStreak < 250) ahtFailStreak++;
      float bmpT = NAN;
      bool okB = bmp280.read(bmpT, inPressHpa, inPressMm);
      bmpFailStreak = okB ? 0 : (uint8_t)(bmpFailStreak < 250 ? bmpFailStreak + 1 : 250);
      if (!isnan(bmpT)) rawInTempC = bmpT;
      applyCalibration();
      recordPressureSample(inPressHpa, now);
      updateIndoorStats();
    }
  }

  if ((ahtFailStreak >= 5 || bmpFailStreak >= 5) &&
      (now - lastI2cRecoverMs) >= I2C_RECOVER_COOLDOWN_MS) {
    lastI2cRecoverMs = now;
    i2cRecoverAndScan();
    bool recAht = (ahtFailStreak >= 5) ? aht20.begin() : aht20.isPresent();
    bool recBmp = (bmpFailStreak >= 5) ? bmp280.begin() : bmp280.isPresent();
    if (!lcd.isPresent()) {
      if (lcd.begin()) lcd.setBacklight(!isNightTimeNow() && cfg.backlightOn);
    }
    ahtFailStreak = 0;
    bmpFailStreak = 0;
    Serial.printf("[I2C] Recovery scan=[%s] AHT=%d BMP=%d\n",
                  i2cScanList, (int)recAht, (int)recBmp);
  }

  static uint32_t lastRtcReadMs = 0;
  if ((now - lastRtcReadMs) >= 500UL) {
    lastRtcReadMs = now;
    rtcValid = rtc.readTime(nowDt);
  }

  // 4. Периодическое сохранение статистики в NVS
  if (statsDirty && (now - lastStatsSaveMs) >= STATS_SAVE_INTERVAL_MS) {
    saveStats();
  }

  // 5. Кнопки и индикаторы
  ButtonId btn = pollButtons();
  handleInput(btn, od);
  updateIndicatorsAndAlarm(od);

  // Автоперелистывание страниц главного экрана (если включено в меню и нет недавних нажатий)
  if (cfg.autoPage && screen == SCR_MAIN && !alarmActive &&
      (now - lastUserActionMs) >= AUTO_PAGE_PAUSE_MS &&
      (now - lastAutoPageMs) >= AUTO_PAGE_INTERVAL_MS) {
    lastAutoPageMs = now;
    mainPage = (uint8_t)((mainPage + 1) % 4);
  }

  // 6. Периодический отчёт диагностики в Serial (через 1.5 с после старта, далее раз в 5 с)
  if ((!initialDiagPrinted && (now - lastDiagPrintMs) >= 1500UL) ||
      (now - lastDiagPrintMs) >= 5000UL) {
    initialDiagPrinted = true;
    lastDiagPrintMs = now;
    printDiagReport(now, od);
  }

  // 7. Обновление дисплея (не чаще раз в 150 мс либо сразу после нажатия кнопки)
  static uint32_t lastUiMs = 0;
  if (btn != BTN_NONE || (now - lastUiMs) >= 150UL) {
    lastUiMs = now;
    if (!diagTestRunning) {
      lcd.setSparkCharset(screen == SCR_MAIN && mainPage == 2);
    }
    switch (screen) {
      case SCR_MAIN:        renderMainScreen(od); break;
      case SCR_MENU:        renderMenuScreen(); break;
      case SCR_EDIT_TIME:   renderEditTimeScreen(); break;
      case SCR_EDIT_ALARM:  renderEditAlarmScreen(); break;
      case SCR_EDIT_LIMITS: renderEditLimitsScreen(); break;
      case SCR_EDIT_NIGHT:  renderEditNightScreen(); break;
      case SCR_CALIBRATION: renderCalibrationScreen(); break;
      case SCR_VIEW_STATS:  renderStatsScreen(); break;
      case SCR_DIAGNOSTICS: renderDiagnosticsScreen(od); break;
    }
  }
}
