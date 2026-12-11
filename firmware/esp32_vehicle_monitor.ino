#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <TinyGPS++.h>
#include <HardwareSerial.h>
#include <Preferences.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <time.h>
#include <sys/time.h>
#include "esp_sntp.h"

// Tipe data gedung (harus di atas supaya prototipe otomatis Arduino mengenalinya)
struct Bldg { uint8_t x, w, h; };

// ============================================================
// KONFIGURASI WIFI & FIREBASE
// ============================================================
const char* ssid     = "GALAXY A33 5G";
const char* password = "cicing77";
const char* FIREBASE_HOST = "https://vehicle-monitor-esp32-default-rtdb.asia-southeast1.firebasedatabase.app";

// ============================================================
// PIN CONFIGURATION (ESP32-C3)
// ============================================================
#define GPS_RX_PIN     20
#define GPS_TX_PIN     21
#define GPS_BAUD       9600

#define OLED_SDA_PIN   5
#define OLED_SCL_PIN   6
#define SCREEN_WIDTH   128
#define SCREEN_HEIGHT  64
#define OLED_ADDR      0x3C
#define OLED_RESET_PIN -1

#define GREEN_LED_PIN  3    // LED Hijau (Normal Status) - PWM Dimmed
#define ORANGE_LED_PIN 4    // LED Oren (Warning / Flash Test)

// PWM & Kecerahan LED Hijau (Fleksibel 0% - 100%, Default 35% ~90 PWM)
#define DEFAULT_LED_BRIGHTNESS_PERCENT 35
#define DEFAULT_LED_BRIGHTNESS_PWM     90
#define GREEN_LED_FREQ                 5000 // PWM frequency 5kHz (tidak flicker)
#define GREEN_LED_CHANNEL              0    // LEDC channel 0

volatile int ledBrightnessPercent = DEFAULT_LED_BRIGHTNESS_PERCENT;
volatile int ledBrightnessPwm     = DEFAULT_LED_BRIGHTNESS_PWM;

// ============================================================
// PARAMETER & KALIBRASI
// ============================================================
#define DEFAULT_SPEED_LIMIT      60.0
#define INITIAL_ODO_KM           97248.0
#define UTC_OFFSET_HOURS         7

#define OLED_UPDATE_INTERVAL_MS  60      // ~16 fps (animasi equalizer lebih halus)
#define LED_BLINK_INTERVAL_MS    175
#define MAINT_BLINK_INTERVAL_MS  500     // Kedip peringatan perawatan 0,5 detik kecerahan penuh (255)
#define SOFT_BLINK_INTERVAL_MS   500     // Kedip lampu oren saja saat soft reminder (OLED diam tanpa kedip)
#define SOFT_BOOT_DISPLAY_MS     10000UL // Durasi tampil soft reminder saat device baru hidup (10 detik)
#define WEB_SEND_INTERVAL_MS     1000
#define WEB_SYNC_INTERVAL_MS     1000    // 1 detik polling (respons flash test cepat)

#define ODO_SAVE_DISTANCE_KM     0.5
#define ODO_SAVE_INTERVAL_MS     60000UL

// ============================================================
// OBJEK GLOBAL
// ============================================================
TinyGPSPlus gps;
HardwareSerial gpsSerial(1);
Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, OLED_RESET_PIN);
Preferences preferences;
WiFiClientSecure firebaseClient;

// ============================================================
// STATE GLOBAL
// ============================================================
portMUX_TYPE dataMux = portMUX_INITIALIZER_UNLOCKED;

volatile double speedLimit      = DEFAULT_SPEED_LIMIT;
volatile double odoKm           = INITIAL_ODO_KM;
volatile double tripKm          = 0.0;
volatile double currentSpeed    = 0.0;
volatile bool   gpsFix          = false;
volatile bool   overSpeedActive = false;

// Maintenance Due Lockout State (sinkron Web <-> NVS <-> ESP32)
volatile bool   maintDueActive     = false;
volatile double maintNextOdo       = 0.0;
volatile bool   maintDirtyNvs      = false;
char            maintDueName[32]   = "";
char            maintNextName[32]  = "";
unsigned long   lastMaintBlinkMs   = 0;
bool            maintBlinkState    = false;

// Soft Time Warning (1 Bulan sebelum: saat baru hidup OLED tampil diam tanpa kedip, hanya LED oren berkedip)
volatile bool   maintSoftPersisted = false;
char            maintSoftName[32]  = "";
volatile bool   softBootActive     = false;
unsigned long   softBootEndMs      = 0;
unsigned long   lastSoftBlinkMs    = 0;
bool            softBlinkState     = false;

// 3 MODE OLED:
// 0: Mode Speedo HUD (Dashboard Speedometer)
// 1: Mode Jam (Fullscreen Digital Clock)
// 2: Mode Random (Looping Jam + Animasi Equalizer, Kota Malam, Highway)
volatile int    oledDisplayMode = 1;

// Sub-Mode untuk Mode Random:
// 0: Auto Loop semua (Jam -> Slide 1 -> Slide 2 -> Slide 3)
// 1: Kunci Slide 1 (Equalizer Retro)
// 2: Kunci Slide 2 (Kota Malam & Mobil)
// 3: Kunci Slide 3 (Highway 3D Drive)
volatile int    randomSubMode   = 0;

#define CLOCK_PHASE_MS      10000UL   // jam digital: 10 detik
#define ANIM_PHASE_MS       7000UL    // tiap animasi: 7 detik
#define SCREEN_PHASE_COUNT  4
volatile int           screenPhase        = 0;
volatile unsigned long screenPhaseStartMs = 0;

// Flash / Lamp Test: 3 detik terang solid + 5x heartbeat flash (3.5s) = 6.5s
volatile bool   flashTestActive    = false;
uint64_t        lastFlashTimestamp = 0; // Timestamp terakhir (64-bit untuk JavaScript Date.now())
unsigned long   flashTestStartMs   = 0;
unsigned long   flashTestEndMs     = 0;

// Hourly Chime (LED Oren kedip 3x saat menit :00)
bool   hourlyChimeActive     = false;
int    hourlyChimeBlinks      = 0;
unsigned long hourlyChimeMs   = 0;
int    lastChimeHour          = -1;

// State filter gerak & koordinat
bool   isMoving             = false;
int    glitchCount          = 0;
double lastLat              = 0.0;
double lastLng              = 0.0;
bool   hasLastPosition      = false;

double odoAtLastSave        = INITIAL_ODO_KM;
unsigned long lastOdoSaveMs = 0;

unsigned long lastOledUpdateMs  = 0;
unsigned long lastBlinkMs       = 0;
unsigned long lastValidSpeedMs  = 0;
bool blinkState = false;

int  wibDay = 1, wibMonth = 1, wibYear = 2026;
int  wibHour = 0, wibMinute = 0, wibSecond = 0;
bool dateTimeValid = false;
bool timeCorrectedSinceBoot = false;  // true setelah GPS/NTP koreksi jam pertama kali
unsigned long lastTimeSaveMs = 0;
#define TIME_SAVE_INTERVAL_MS 10000UL  // Simpan waktu ke NVS setiap 10 detik

const char* MONTH_NAMES[] = {
  "JAN","FEB","MAR","APR","MEI","JUN",
  "JUL","AGU","SEP","OKT","NOV","DES"
};

// ============================================================
// WIFI STATE
// ============================================================
enum WifiState { WIFI_IDLE, WIFI_CONNECTING, WIFI_CONNECTED };
volatile WifiState wifiState = WIFI_IDLE;
unsigned long wifiStart = 0;
unsigned long wifiRetry = 0;
unsigned long dotTimer  = 0;

void telemetryTask(void *pvParameters);

// ============================================================
// HELPER: LED Hijau & Oren via PWM (redup, anti-silau)
// ============================================================
inline void greenLedOn()   { ledcWrite(GREEN_LED_PIN, ledBrightnessPwm); }
inline void greenLedOff()  { ledcWrite(GREEN_LED_PIN, 0); }
inline void orangeLedOn()  { ledcWrite(ORANGE_LED_PIN, 255); }
inline void orangeLedOff() { ledcWrite(ORANGE_LED_PIN, 0); }

// ============================================================
// KONTROL KECERAHAN LAMPU (SUPER FLEKSIBEL: 0% - 100% / MIN - MAKS)
// ============================================================
void setLedBrightness(int percent, bool saveToNvs = false) {
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;

    portENTER_CRITICAL(&dataMux);
    ledBrightnessPercent = percent;
    if (percent == 0) {
        ledBrightnessPwm = 0;
    } else if (percent == 100) {
        ledBrightnessPwm = 255;
    } else {
        // Pemetaan linear presisi untuk PWM 8-bit (0-255)
        ledBrightnessPwm = (int)((percent * 255UL) / 100);
    }
    portEXIT_CRITICAL(&dataMux);

    // Langsung terapkan perubahan ke LED fisik jika kondisi sedang normal
    if (!flashTestActive && !overSpeedActive && !hourlyChimeActive && !maintDueActive && !softBootActive) {
        ledcWrite(GREEN_LED_PIN, ledBrightnessPwm);
    }

    if (saveToNvs) {
        preferences.putInt("ledBright", ledBrightnessPercent);
        Serial.printf("[LED] Brightness set: %d%% (PWM: %d)\n", ledBrightnessPercent, ledBrightnessPwm);
    }
}

// ============================================================
// NTP TIME SYNC (WIB GMT+7)
// ============================================================
void initTimezone() {
    setenv("TZ", "WIB-7", 1);
    tzset();
    Serial.println(F("[TIME] Timezone WIB (GMT+7) set"));
}

void startNtpSync() {
    if (esp_sntp_enabled()) return;  // Sudah jalan
    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "pool.ntp.org");
    esp_sntp_setservername(1, "time.google.com");
    esp_sntp_setservername(2, "id.pool.ntp.org");
    esp_sntp_init();
    Serial.println(F("[NTP] Sync started"));
}

int daysInMonth(int month, int year) {
    static const int table[] = {31,28,31,30,31,30,31,30,31,30,31,30,31};
    if (month == 2) {
        bool leap = (year % 4 == 0 && year % 100 != 0) || (year % 400 == 0);
        return leap ? 29 : 28;
    }
    return table[month - 1];
}

// ============================================================
// TIME PERSISTENCE (Simpan/Muat waktu ke NVS -> jam langsung jalan saat boot)
// ============================================================
time_t dateTimeToEpoch(int year, int month, int day, int hour, int minute, int second) {
    int y = year, m = month;
    if (m <= 2) { m += 12; y--; }
    long d = (365L * y) + (y / 4) - (y / 100) + (y / 400);
    d += (30L * m) + (3 * (m + 1) / 5) + day;
    d -= 719561L;
    return (time_t)(d * 86400L) + (hour * 3600L) + (minute * 60L) + second;
}

void saveTimeToNVS() {
    time_t now = time(nullptr);
    if (now > 1700000000) {
        preferences.putULong64("savedTime", (uint64_t)now);
        preferences.putULong("savedMillis", millis());
        lastTimeSaveMs = millis();
        Serial.printf("[TIME] Saved to NVS: %lld (millis=%lu)\n", (long long)now, millis());
    }
}

void loadTimeFromNVS() {
    uint64_t savedTime = preferences.getULong64("savedTime", 0);
    if (savedTime > 1700000000) {
        struct timeval tv;
        tv.tv_sec = (time_t)savedTime;
        tv.tv_usec = 0;
        settimeofday(&tv, nullptr);
        dateTimeValid = true;
        Serial.printf("[TIME] Restored from NVS: %llu -> jam langsung aktif!\n", savedTime);
        Serial.println(F("[TIME] Menunggu GPS/NTP untuk koreksi waktu akurat..."));
    } else {
        Serial.println(F("[TIME] No saved time in NVS (first boot)"));
    }
}

void updateDateTime() {
    // PRIORITAS 1: KOREKSI SYSTEM CLOCK DARI GPS
    if (gps.time.isValid() && gps.date.isValid() && gps.date.year() >= 2024
        && gps.time.isUpdated()) {

        time_t gpsEpoch = dateTimeToEpoch(
            gps.date.year(), gps.date.month(), gps.date.day(),
            gps.time.hour(), gps.time.minute(), gps.time.second()
        );

        time_t sysTime = time(nullptr);
        long timeDelta = (long)(gpsEpoch - sysTime);

        if (!timeCorrectedSinceBoot || (timeDelta > 2 || timeDelta < -2)) {
            struct timeval tv;
            tv.tv_sec = gpsEpoch;
            tv.tv_usec = 0;
            settimeofday(&tv, nullptr);
            timeCorrectedSinceBoot = true;
            Serial.printf("[TIME] GPS CORRECTED! delta=%lds (system clock updated)\n", timeDelta);
        }
    }

    // PRIORITAS 2: BACA SYSTEM CLOCK UNTUK TAMPILAN
    time_t now = time(nullptr);
    if (now > 1700000000) {
        struct tm timeinfo;
        localtime_r(&now, &timeinfo);
        wibYear   = timeinfo.tm_year + 1900;
        wibMonth  = timeinfo.tm_mon + 1;
        wibDay    = timeinfo.tm_mday;
        wibHour   = timeinfo.tm_hour;
        wibMinute = timeinfo.tm_min;
        wibSecond = timeinfo.tm_sec;
        dateTimeValid = true;

        if (millis() - lastTimeSaveMs >= TIME_SAVE_INTERVAL_MS) {
            saveTimeToNVS();
        }
    }
}

// ============================================================
// ODOMETER PERSISTENCE & KALIBRASI
// ============================================================
void loadOdo() {
    preferences.begin("speedo", false);
    double storedOdo = preferences.getDouble("odoKm", -1.0);
    if (storedOdo < 0.0 || storedOdo > 10000000.0 || isnan(storedOdo)) {
        odoKm = INITIAL_ODO_KM;
        preferences.putDouble("odoKm", odoKm);
        Serial.printf("[ODO] Initialized -> %.1f KM\n", odoKm);
    } else {
        odoKm = storedOdo;
        Serial.printf("[ODO] Loaded from NVS: %.1f KM\n", odoKm);
    }
    odoAtLastSave = odoKm;

    // Muat mode display tersimpan
    int savedMode = preferences.getInt("dispMode", 1);
    if (savedMode >= 0 && savedMode <= 2) {
        oledDisplayMode = savedMode;
        Serial.printf("[OLED] Restored Display Mode: %d\n", oledDisplayMode);
    }

    int savedRndSub = preferences.getInt("rndSub", 0);
    if (savedRndSub >= 0 && savedRndSub <= 3) {
        randomSubMode = savedRndSub;
        if (randomSubMode != 0) screenPhase = randomSubMode;
        Serial.printf("[OLED] Restored Random SubMode: %d\n", randomSubMode);
    }

    // Muat speed limit tersimpan
    double savedLimit = preferences.getDouble("spdLimit", DEFAULT_SPEED_LIMIT);
    if (savedLimit >= 20.0 && savedLimit <= 180.0) {
        speedLimit = savedLimit;
        Serial.printf("[SPEED] Restored Speed Limit: %.0f KM/H\n", speedLimit);
    }

    // Muat kecerahan lampu LED tersimpan (0 - 100%)
    int savedBright = preferences.getInt("ledBright", DEFAULT_LED_BRIGHTNESS_PERCENT);
    if (savedBright >= 0 && savedBright <= 100) {
        setLedBrightness(savedBright, false);
        Serial.printf("[LED] Restored Brightness: %d%% (PWM: %d)\n", ledBrightnessPercent, ledBrightnessPwm);
    }

    // Muat status peringatan perawatan tersimpan di NVS
    maintDueActive = preferences.getBool("maintDue", false);
    String savedDueComp = preferences.getString("maintComp", "");
    savedDueComp.toCharArray(maintDueName, sizeof(maintDueName));
    double savedNextOdo = preferences.getDouble("mNextOdo", 0.0);
    if (!isnan(savedNextOdo) && savedNextOdo >= 0.0) {
        maintNextOdo = savedNextOdo;
    }
    String savedNextName = preferences.getString("mNextName", "");
    savedNextName.toCharArray(maintNextName, sizeof(maintNextName));

    // Muat soft warning 1 bulan sebelum (aktif otomatis saat device baru hidup)
    maintSoftPersisted = preferences.getBool("maintSoft", false);
    String savedSoftComp = preferences.getString("maintSComp", "");
    savedSoftComp.toCharArray(maintSoftName, sizeof(maintSoftName));
    if (maintSoftPersisted && !maintDueActive) {
        softBootActive  = true;
        softBootEndMs   = millis() + SOFT_BOOT_DISPLAY_MS;
        lastSoftBlinkMs = millis();
        softBlinkState  = true;
    }

    Serial.printf("[MAINT] NVS Loaded: due=%d comp=%s soft=%d sComp=%s nextOdo=%.0f\n",
                  maintDueActive ? 1 : 0, maintDueName,
                  maintSoftPersisted ? 1 : 0, maintSoftName, maintNextOdo);
}

void saveOdo() {
    portENTER_CRITICAL(&dataMux);
    double curOdo = odoKm;
    portEXIT_CRITICAL(&dataMux);
    preferences.putDouble("odoKm", curOdo);
    odoAtLastSave = curOdo;
    lastOdoSaveMs = millis();
}

void maybeSaveOdo() {
    if ((odoKm - odoAtLastSave) >= ODO_SAVE_DISTANCE_KM || (millis() - lastOdoSaveMs) >= ODO_SAVE_INTERVAL_MS) {
        saveOdo();
    }
}

// ============================================================
// GPS CONFIG & SPEED FILTER (STANDALONE OFFLINE ENGINE)
// ============================================================
void configureGPS() {
    const uint8_t ubx2Hz[] = {
        0xB5, 0x62, 0x06, 0x08, 0x06, 0x00, 0xF4, 0x01, 0x01, 0x00, 0x01, 0x00, 0x0B, 0x77
    };
    const uint8_t ubxAutomotive[] = {
        0xB5, 0x62, 0x06, 0x24, 0x24, 0x00, 0xFF, 0xFF, 0x04, 0x03, 0x00, 0x00, 0x00, 0x00, 0x10, 0x27,
        0x00, 0x00, 0x05, 0x00, 0xFA, 0x00, 0xFA, 0x00, 0x64, 0x00, 0x2C, 0x01, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x16, 0xDC
    };
    gpsSerial.write(ubx2Hz, sizeof(ubx2Hz));
    delay(50);
    gpsSerial.write(ubxAutomotive, sizeof(ubxAutomotive));
    delay(50);
    Serial.println(F("[GPS] Automotive 2Hz OK"));
}

void readGPS() {
    while (gpsSerial.available() > 0) {
        gps.encode(gpsSerial.read());
    }
}

void updateSpeed() {
    if (gps.speed.isValid() && gps.speed.age() < 1500 && gps.satellites.value() >= 4) {
        double rawKmph = gps.speed.kmph();
        if (rawKmph > 180.0 || isnan(rawKmph)) return;

        if (rawKmph < 2.0) {
            currentSpeed = 0.0;
            isMoving = false;
            glitchCount = 0;
        } else {
            if (!isMoving && rawKmph > 18.0) {
                glitchCount++;
                if (glitchCount < 2) return;
            }
            glitchCount = 0;

            if (!isMoving) {
                currentSpeed = rawKmph;
                isMoving = true;
            } else {
                currentSpeed = (currentSpeed * 0.6) + (rawKmph * 0.4);
            }
        }
        lastValidSpeedMs = millis();
        gpsFix = true;
    } else if (millis() - lastValidSpeedMs < 1200 && isMoving && currentSpeed >= 3.0) {
        gpsFix = (gps.satellites.value() >= 4);
    } else {
        currentSpeed = 0.0;
        isMoving = false;
        glitchCount = 0;
        gpsFix = (gps.satellites.value() >= 4) || (gps.location.isValid() && gps.location.age() < 2500);
    }
}

void updateTripAndOdo() {
    if (!isMoving || !gpsFix || currentSpeed < 2.0) {
        if (gps.location.isValid()) {
            lastLat = gps.location.lat();
            lastLng = gps.location.lng();
            hasLastPosition = true;
        }
        return;
    }

    if (gps.location.isValid() && gps.location.isUpdated()) {
        double curLat = gps.location.lat();
        double curLng = gps.location.lng();

        if (!hasLastPosition) {
            lastLat = curLat;
            lastLng = curLng;
            hasLastPosition = true;
            return;
        }

        double distanceM = TinyGPSPlus::distanceBetween(lastLat, lastLng, curLat, curLng);
        if (distanceM >= 0.4 && distanceM <= 60.0) {
            double distanceKm = distanceM / 1000.0;
            portENTER_CRITICAL(&dataMux);
            tripKm += distanceKm;
            odoKm  += distanceKm;
            portEXIT_CRITICAL(&dataMux);
            lastLat = curLat;
            lastLng = curLng;
            maybeSaveOdo();
        }
    }
}

void updateWarning() {
    overSpeedActive = gpsFix && (currentSpeed > speedLimit);

    // Evaluasi jatuh tempo secara lokal juga jika ODO melampaui target servis tersimpan
    portENTER_CRITICAL(&dataMux);
    if (!maintDueActive && maintNextOdo > 0.5 && odoKm >= maintNextOdo) {
        maintDueActive = true;
        if (maintNextName[0] != '\0') {
            snprintf(maintDueName, sizeof(maintDueName), "%s", maintNextName);
        } else {
            snprintf(maintDueName, sizeof(maintDueName), "Servis Berkala");
        }
        maintDirtyNvs = true;
    }
    portEXIT_CRITICAL(&dataMux);
}

// ============================================================
// LED CONTROL (PWM Hijau + Digital Oren)
// Fitur: Tes Lampu (2 Lampu Terang 3 Detik + Kedip Heartbeat 5 Kali)
// ============================================================
void updateLED() {
    // PRIORITAS 1: Hourly Chime (LED Oren kedip 3x saat jam tepat :00)
    if (hourlyChimeActive) {
        if (hourlyChimeBlinks < 6) {
            if (millis() - hourlyChimeMs >= 200) {
                hourlyChimeMs = millis();
                bool ledOn = (hourlyChimeBlinks % 2 == 0);
                if (ledOn) { orangeLedOn(); greenLedOff(); }
                else { orangeLedOff(); greenLedOn(); }
                hourlyChimeBlinks++;
            }
        } else {
            hourlyChimeActive = false;
            hourlyChimeBlinks = 0;
            orangeLedOff();
            greenLedOn();
        }
        return;
    }

    // PRIORITAS 2: TES LAMPU (Kedua lampu hidup terang 3 detik + kedip fade santai detak jantung 5 kali)
    if (flashTestActive) {
        unsigned long now = millis();
        if (now < flashTestEndMs) {
            unsigned long elapsed = now - flashTestStartMs;
            if (elapsed < 3000) {
                // FASE 1: Kedua lampu HIDUP TERANG PENUH (3 detik solid)
                ledcWrite(GREEN_LED_PIN, 255);
                ledcWrite(ORANGE_LED_PIN, 255);
            } else {
                // FASE 2: Kedip seperti detak jantung lambat & fade santai (5 siklus x 1200ms = 6000ms)
                unsigned long hbElapsed = elapsed - 3000;
                unsigned long cycleMs   = hbElapsed % 1200;
                int b = 0;

                // Ritme Detak Jantung Smooth Fade (Lub-Dub Santai):
                // 0..220ms   : Lub - Fade in lembut naik (0 -> 255)
                // 220..380ms : Dip - Fade out lembut turun sejenak (255 -> 40)
                // 380..560ms : Dub - Fade in lembut naik kedua (40 -> 210)
                // 560..800ms : Diastole - Fade out lembut turun (210 -> 0)
                // 800..1200ms: Jeda relaksasi tenang (mati sejenak sebelum detak berikutnya)
                if (cycleMs < 220) {
                    b = (int)((cycleMs * 255UL) / 220);
                } else if (cycleMs < 380) {
                    b = 255 - (int)(((cycleMs - 220) * (255 - 40UL)) / 160);
                } else if (cycleMs < 560) {
                    b = 40 + (int)(((cycleMs - 380) * (210 - 40UL)) / 180);
                } else if (cycleMs < 800) {
                    b = 210 - (int)(((cycleMs - 560) * 210UL) / 240);
                } else {
                    b = 0;
                }

                ledcWrite(GREEN_LED_PIN, b);
                ledcWrite(ORANGE_LED_PIN, b);
            }
            return;
        } else {
            flashTestActive = false;
            greenLedOn();
            orangeLedOff();
            Serial.println(F("[LAMP TEST] Selesai! Kembali ke status normal."));
        }
    }

    // PRIORITAS 3: Warning Mode (Overspeed: Hijau Mati, Oren Kedip Cepat)
    if (overSpeedActive) {
        greenLedOff();
        if (millis() - lastBlinkMs >= LED_BLINK_INTERVAL_MS) {
            lastBlinkMs = millis();
            blinkState = !blinkState;
            if (blinkState) orangeLedOn(); else orangeLedOff();
        }
        return;
    }

    // PRIORITAS 4: Peringatan Perawatan Jatuh Tempo (Hijau Mati, LED Warning Kedip 0,5 Detik Kecerahan Maksimal)
    if (maintDueActive) {
        greenLedOff();
        if (millis() - lastMaintBlinkMs >= MAINT_BLINK_INTERVAL_MS) {
            lastMaintBlinkMs = millis();
            maintBlinkState = !maintBlinkState;
            if (maintBlinkState) orangeLedOn(); else orangeLedOff();
        }
        return;
    }

    // PRIORITAS 5: Soft Time Reminder saat Device Baru Hidup (Hanya LED Oren Berkedip, OLED Diam)
    if (softBootActive) {
        if ((long)(millis() - softBootEndMs) >= 0) {
            softBootActive = false;
            orangeLedOff();
            greenLedOn();
            Serial.println(F("[MAINT SOFT] Tampilan awal selesai -> kembali ke mode normal."));
        } else {
            greenLedOff();
            if (millis() - lastSoftBlinkMs >= SOFT_BLINK_INTERVAL_MS) {
                lastSoftBlinkMs = millis();
                softBlinkState = !softBlinkState;
                if (softBlinkState) orangeLedOn(); else orangeLedOff();
            }
            return;
        }
    }

    // STATUS NORMAL: LED Hijau Menyala Redup (Anti-Silau), LED Oren Mati
    greenLedOn();
    orangeLedOff();
}

// ============================================================
// HOURLY CHIME (LED Oren kedip 3x di menit :00)
// ============================================================
void checkHourlyChime() {
    if (!dateTimeValid || hourlyChimeActive || overSpeedActive || flashTestActive || maintDueActive || softBootActive) return;

    if (wibMinute == 0 && wibSecond <= 2 && wibHour != lastChimeHour) {
        lastChimeHour = wibHour;
        hourlyChimeActive = true;
        hourlyChimeBlinks = 0;
        hourlyChimeMs = millis();
        Serial.printf("[CHIME] %02d:00\n", wibHour);
    }
}

// ============================================================
// SIKLUS TAMPILAN MODE RANDOM (looping):
//   0 = Jam digital (10 dtk) | 1 = Equalizer retro (7 dtk)
//   2 = Kota malam + mobil samping (7 dtk) | 3 = Highway malam pandangan belakang (7 dtk)
// ============================================================
// (Definisi screenPhase & durasi dipindah ke blok state global di bagian atas)

// ============================================================
// RETRO EQUALIZER FULLSCREEN
// ============================================================
#define EQ_BARS         16
#define EQ_BAR_W        6
#define EQ_BAR_STEP     8      // 16 bar x 8px = 128px (6px bar + 2px celah)
#define EQ_BOTTOM       62     // baseline bar (y)
#define EQ_SEG_H        2      // tinggi 1 segmen
#define EQ_SEG_STEP     3      // segmen + celah 1px
#define EQ_MAX_SEGS     20
#define EQ_DITHER_FROM  12     // segmen ke-13 ke atas = dither (kesan gradasi)
#define EQ_PEAK_HOLD_MS 350
#define EQ_STEP_MS      55     // kecepatan animasi

uint8_t eqLevel[EQ_BARS]  = {0};
uint8_t eqTarget[EQ_BARS] = {0};
uint8_t eqPeak[EQ_BARS]   = {0};
unsigned long eqPeakMs[EQ_BARS] = {0};
unsigned long lastEqStepMs = 0;
unsigned long lastBeatMs   = 0;
unsigned long beatInterval = 500;

void updateEqualizerState() {
    unsigned long now = millis();
    if (now - lastEqStepMs < EQ_STEP_MS) return;
    lastEqStepMs = now;

    bool beat = false;
    if (now - lastBeatMs > beatInterval) {
        lastBeatMs = now;
        beatInterval = random(380, 700);
        beat = true;
    }

    for (int i = 0; i < EQ_BARS; i++) {
        if (beat) {
            int ceilSeg = EQ_MAX_SEGS - (i / 2);
            int lo = ceilSeg - 7; if (lo < 2) lo = 2;
            eqTarget[i] = random(lo, ceilSeg + 1);
        } else if (random(0, 100) < 35 || eqTarget[i] == eqLevel[i]) {
            eqTarget[i] = random(2, EQ_MAX_SEGS + 1);
        }

        if (eqTarget[i] > eqLevel[i]) {
            uint8_t diff = eqTarget[i] - eqLevel[i];
            eqLevel[i] += (diff >= 3) ? 3 : diff;
        } else if (eqTarget[i] < eqLevel[i]) {
            eqLevel[i]--;
        }

        if (eqLevel[i] >= eqPeak[i]) {
            eqPeak[i] = eqLevel[i];
            eqPeakMs[i] = now;
        } else if (now - eqPeakMs[i] > EQ_PEAK_HOLD_MS && eqPeak[i] > 0) {
            eqPeak[i]--;
        }
    }
}

void drawEqSegment(int x, int y, bool dithered) {
    if (!dithered) {
        display.fillRect(x, y, EQ_BAR_W, EQ_SEG_H, SSD1306_WHITE);
    } else {
        for (int dy = 0; dy < EQ_SEG_H; dy++)
            for (int dx = 0; dx < EQ_BAR_W; dx++)
                if (((dx + dy) & 1) == 0)
                    display.drawPixel(x + dx, y + dy, SSD1306_WHITE);
    }
}

void drawEqualizer() {
    updateEqualizerState();

    for (int i = 0; i < EQ_BARS; i++) {
        int x = i * EQ_BAR_STEP + 1;

        for (int sIdx = 0; sIdx < eqLevel[i]; sIdx++) {
            int y = EQ_BOTTOM - (sIdx * EQ_SEG_STEP) - (EQ_SEG_H - 1);
            drawEqSegment(x, y, sIdx >= EQ_DITHER_FROM);
        }

        if (eqPeak[i] > eqLevel[i]) {
            int y = EQ_BOTTOM - ((eqPeak[i] - 1) * EQ_SEG_STEP) - (EQ_SEG_H - 1);
            display.fillRect(x, y, EQ_BAR_W, EQ_SEG_H, SSD1306_WHITE);
        }
    }
}

// ============================================================
// NIGHT CITY SCENE: mobil diam di tempatnya, kota yang bergerak
// ============================================================
#define CITY_BASE   47
#define MOON_X      82
#define MOON_Y      13
#define MOON_R      8
#define CAR_X       38
#define SPD_FAR     10
#define SPD_NEAR    30
#define SPD_GROUND  75
#define CITY_PERIOD 128

const Bldg CITY_NEAR[] = {
    {0, 12, 26}, {16, 10, 34}, {30, 14, 20}, {48, 9, 38}, {60, 13, 24},
    {78, 11, 32}, {93, 8, 18}, {105, 14, 30}, {121, 7, 22}
};
const Bldg CITY_FAR[] = {
    {4, 10, 24}, {20, 12, 16}, {38, 9, 28}, {52, 13, 20},
    {70, 10, 26}, {86, 12, 18}, {100, 9, 30}, {114, 11, 22}
};
const int NEAR_COUNT = sizeof(CITY_NEAR) / sizeof(CITY_NEAR[0]);
const int FAR_COUNT  = sizeof(CITY_FAR)  / sizeof(CITY_FAR[0]);

const uint8_t STAR_X[] = {5, 14, 28, 46, 58, 66, 72, 97, 108, 118, 124, 38};
const uint8_t STAR_Y[] = {4, 11, 3, 8, 3, 12, 2, 4, 9, 3, 13, 6};
const int STAR_COUNT = sizeof(STAR_X) / sizeof(STAR_X[0]);

static inline uint32_t hash32(uint32_t a, uint32_t b, uint32_t c) {
    uint32_t h = (a * 73856093u) ^ (b * 19349663u) ^ (c * 83492791u);
    h ^= h >> 13;
    h *= 0x5bd1e995u;
    h ^= h >> 15;
    return h;
}

void drawCar(int x, int ground, unsigned long now, float wheelAng) {
    int bob = ((now / 130) % 9 == 0) ? 1 : 0;
    int top = ground - 8 - bob;

    for (int k = 0; k < 3; k++) {
        int len = 5 + (int)(((now / 70) + k * 3) % 9);
        display.drawFastHLine(x - 3 - len, top + k * 2, len, SSD1306_WHITE);
    }

    for (int k = 0; k < 16; k++) {
        for (int dy = -(k / 4); dy <= (k / 4); dy++) {
            if (((k + dy) & 1) == 0)
                display.drawPixel(x + 32 + k, top + 2 + dy, SSD1306_WHITE);
        }
    }

    display.fillRoundRect(x, top, 31, 6, 1, SSD1306_WHITE);
    display.fillRect(x + 10, top - 4, 12, 4, SSD1306_WHITE);
    display.fillTriangle(x + 6, top, x + 10, top, x + 10, top - 4, SSD1306_WHITE);
    display.fillTriangle(x + 22, top - 4, x + 22, top, x + 27, top, SSD1306_WHITE);

    display.fillRect(x + 11, top - 3, 4, 3, SSD1306_BLACK);
    display.fillRect(x + 16, top - 3, 5, 3, SSD1306_BLACK);

    display.fillRect(x + 29, top + 1, 2, 2, SSD1306_BLACK);
    display.drawPixel(x, top + 1, SSD1306_BLACK);

    int wheelX[2] = { x + 7, x + 23 };
    int cy = ground - 3;
    for (int w = 0; w < 2; w++) {
        int cx = wheelX[w];
        display.fillCircle(cx, cy, 4, SSD1306_BLACK);
        display.drawCircle(cx, cy, 3, SSD1306_WHITE);
        float c = cosf(wheelAng), sn = sinf(wheelAng);
        int sx = (int)(c * 2.4f + (c >= 0 ? 0.5f : -0.5f));
        int sy = (int)(sn * 2.4f + (sn >= 0 ? 0.5f : -0.5f));
        display.drawLine(cx - sx, cy - sy, cx + sx, cy + sy, SSD1306_WHITE);
    }
}

void drawBuildingLayer(const Bldg* arr, int count, int off, int layer, unsigned long now) {
    for (int b = 0; b < count; b++) {
        int bx = arr[b].x, bw = arr[b].w, bh = arr[b].h;
        int top = CITY_BASE - bh;
        int sx0 = (((bx - off) % CITY_PERIOD) + CITY_PERIOD) % CITY_PERIOD;

        for (int copy = 0; copy < 2; copy++) {
            int sx = sx0 - copy * CITY_PERIOD;
            if (sx >= SCREEN_WIDTH || sx + bw <= 0) continue;

            display.fillRect(sx, top, bw, bh + 1, SSD1306_BLACK);
            display.drawRect(sx, top, bw, bh + 1, SSD1306_WHITE);

            if (layer == 0) {
                for (int wy = 3; wy < bh - 2; wy += 4) {
                    for (int wx = 2; wx < bw - 2; wx += 3) {
                        uint32_t h = hash32(bx + wx, wy, b);
                        bool lit = ((h >> 3) & 3) != 0;
                        if ((h & 31) == 0) lit = (((now / 700) + h) & 1);
                        if (lit) display.fillRect(sx + wx, top + wy, 2, 1, SSD1306_WHITE);
                    }
                }
                if (bh >= 34) {
                    display.drawFastVLine(sx + bw / 2, top - 4, 4, SSD1306_WHITE);
                    if ((now / 500) & 1) display.drawPixel(sx + bw / 2, top - 5, SSD1306_WHITE);
                }
            } else {
                for (int wy = 4; wy < bh - 2; wy += 5) {
                    for (int wx = 3; wx < bw - 2; wx += 4) {
                        uint32_t h = hash32(bx + wx, wy, 99 + b);
                        if ((h >> 4) & 1) display.drawPixel(sx + wx, top + wy, SSD1306_WHITE);
                    }
                }
            }
        }
    }
}

void drawNightCityScene() {
    unsigned long now = millis();

    int farOff    = (int)(((uint64_t)now * SPD_FAR    / 1000ULL) % CITY_PERIOD);
    int nearOff   = (int)(((uint64_t)now * SPD_NEAR   / 1000ULL) % CITY_PERIOD);
    unsigned long groundOff = (unsigned long)((uint64_t)now * SPD_GROUND / 1000ULL);

    for (int i = 0; i < STAR_COUNT; i++) {
        if ((hash32(i, 7, now / 450) & 3) != 0)
            display.drawPixel(STAR_X[i], STAR_Y[i], SSD1306_WHITE);
    }

    for (int dy = -12; dy <= 12; dy++) {
        for (int dx = -12; dx <= 12; dx++) {
            int d2 = dx * dx + dy * dy;
            if (d2 >= 81 && d2 <= 121 && ((dx + dy) & 1) == 0)
                display.drawPixel(MOON_X + dx, MOON_Y + dy, SSD1306_WHITE);
        }
    }
    display.fillCircle(MOON_X, MOON_Y, MOON_R, SSD1306_WHITE);
    display.drawPixel(MOON_X - 3, MOON_Y - 2, SSD1306_BLACK);
    display.drawPixel(MOON_X - 2, MOON_Y - 2, SSD1306_BLACK);
    display.drawPixel(MOON_X + 2, MOON_Y + 2, SSD1306_BLACK);
    display.drawPixel(MOON_X + 3, MOON_Y + 2, SSD1306_BLACK);
    display.drawPixel(MOON_X + 3, MOON_Y + 3, SSD1306_BLACK);
    display.drawPixel(MOON_X + 1, MOON_Y - 4, SSD1306_BLACK);
    display.drawPixel(MOON_X - 2, MOON_Y + 4, SSD1306_BLACK);

    drawBuildingLayer(CITY_FAR,  FAR_COUNT,  farOff,  1, now);
    drawBuildingLayer(CITY_NEAR, NEAR_COUNT, nearOff, 0, now);

    int g16 = (int)(groundOff % 16);
    display.drawFastHLine(0, 49, SCREEN_WIDTH, SSD1306_WHITE);
    for (int px = 4 - g16; px < SCREEN_WIDTH; px += 16)
        display.drawFastVLine(px, 49, 7, SSD1306_WHITE);
    display.drawFastHLine(0, 56, SCREEN_WIDTH, SSD1306_WHITE);
    for (int dx = -g16; dx < SCREEN_WIDTH; dx += 16)
        display.drawFastHLine(dx, 60, 8, SSD1306_WHITE);

    float wheelAng = (float)groundOff / 3.0f;
    drawCar(CAR_X, 62, now, wheelAng);
}

// ============================================================
// HIGHWAY NIGHT DRIVE: pandangan dari belakang mobil di jalan layang
// ============================================================
#define HW_HORIZON_Y    31
#define HW_FY           50.0f
#define HW_FX           78.0f
#define HW_CX           64.0f
#define HW_SPEED        6.0f
#define HW_WALL_X       -5.5f
#define HW_WALL_H       1.3f
#define HW_LAMP_H       3.2f
#define HW_CAR_X        60
#define HW_CAR_GY       44
#define HW_SAMPLES      30
#define HW_CITY_SPEED   5

float hwBend = 140.0f;
float hwZ[HW_SAMPLES];
bool  hwInit = false;

const Bldg CITY_BG[] = {
    {0, 14, 16}, {12, 8, 22}, {20, 34, 31}, {54, 10, 20}, {62, 12, 26},
    {72, 9, 17}, {79, 13, 28}, {90, 10, 21}, {98, 14, 30}, {110, 8, 18}, {116, 12, 24}
};
const int BG_COUNT = sizeof(CITY_BG) / sizeof(CITY_BG[0]);

const uint8_t BOKEH_X[] = {40, 53, 68, 88, 107};
const uint8_t BOKEH_Y[] = {16, 18, 21, 14, 19};
const int BOKEH_COUNT = sizeof(BOKEH_X) / sizeof(BOKEH_X[0]);

static inline float hwShift(float z) { return hwBend * z / (z + 26.0f); }
static inline float hwX(float X, float z) { return HW_CX + X * HW_FX / z + hwShift(z); }
static inline float hwGroundY(float z) { return HW_HORIZON_Y + HW_FY / z; }

void hwRoadStrip(float X, float z0, float z1, float wUnits) {
    if (z1 < 2.0f) return;
    if (z0 < 2.0f) z0 = 2.0f;
    float x0 = hwX(X, z0), x1 = hwX(X, z1);
    float y0 = hwGroundY(z0), y1 = hwGroundY(z1);
    float w0 = wUnits * HW_FX / z0 * 0.5f;
    float w1 = wUnits * HW_FX / z1 * 0.5f;
    if (w0 < 0.5f) w0 = 0.5f;
    if (w1 < 0.5f) w1 = 0.5f;
    display.fillTriangle((int)(x0 - w0), (int)y0, (int)(x0 + w0), (int)y0, (int)(x1 - w1), (int)y1, SSD1306_WHITE);
    display.fillTriangle((int)(x0 + w0), (int)y0, (int)(x1 + w1), (int)y1, (int)(x1 - w1), (int)y1, SSD1306_WHITE);
}

void hwGlow(int cx, int cy, int r) {
    int R = 3 * r + 2;
    for (int dy = -R; dy <= R; dy++) {
        for (int dx = -R; dx <= R; dx++) {
            int d2 = dx * dx + dy * dy;
            bool on = false;
            if (d2 <= r * r + 1)                   on = true;
            else if (d2 <= (2 * r + 1) * (2 * r + 1)) on = (((dx + dy) & 1) == 0);
            else if (d2 <= R * R)                  on = (((dx & 1) == 0) && ((dy & 1) == 0));
            if (on) display.drawPixel(cx + dx, cy + dy, SSD1306_WHITE);
        }
    }
}

void hwDrawCity(int off, unsigned long now) {
    const int baseY = HW_HORIZON_Y;
    for (int b = 0; b < BG_COUNT; b++) {
        int bx = CITY_BG[b].x, bw = CITY_BG[b].w, bh = CITY_BG[b].h;
        int top = baseY - bh;
        int sx0 = (((bx - off) % 128) + 128) % 128;

        for (int copy = 0; copy < 2; copy++) {
            int sx = sx0 - copy * 128;
            if (sx >= SCREEN_WIDTH || sx + bw <= 0) continue;

            display.fillRect(sx, top, bw, bh + 1, SSD1306_BLACK);

            for (int yy = top; yy <= baseY; yy += 2) {
                display.drawPixel(sx, yy, SSD1306_WHITE);
                display.drawPixel(sx + bw - 1, yy, SSD1306_WHITE);
            }
            for (int xx = sx; xx < sx + bw; xx += 2)
                display.drawPixel(xx, top, SSD1306_WHITE);

            for (int wy = top + 2; wy < baseY - 1; wy += 3) {
                for (int wx = 2; wx < bw - 2; wx += 3) {
                    uint32_t h = hash32(bx + wx, wy, 5 + b);
                    bool lit = (h % 9) == 0;
                    if ((h % 23) == 1) lit = (((now / 600) + h) & 1);
                    if (lit) display.drawPixel(sx + wx, wy, SSD1306_WHITE);
                }
            }

            if (b == 2) {
                int bbx = sx + 8;
                for (int yy = 1; yy < 9; yy++)
                    for (int xx = 0; xx < 8; xx++)
                        if (((xx + yy) & 1) == 0) display.drawPixel(bbx + xx, yy, SSD1306_WHITE);
                display.drawRect(bbx, 1, 8, 8, SSD1306_WHITE);
                display.fillRect(bbx + 9, 1, 9, 8, SSD1306_BLACK);
                display.drawRect(bbx + 8, 1, 10, 8, SSD1306_WHITE);
                display.drawCircle(bbx + 13, 5, 2, SSD1306_WHITE);
                display.drawPixel(bbx + 13, 5, SSD1306_WHITE);
            }

            if (bh >= 28 && ((now / 700) & 1))
                display.drawPixel(sx + bw / 2, top - 1, SSD1306_WHITE);
        }
    }

    for (int i = 0; i < BOKEH_COUNT; i++) {
        int bxp = (((BOKEH_X[i] - off) % 128) + 128) % 128;
        int by = BOKEH_Y[i];
        int phase = (int)(((now / 350) + i * 2) % 4);
        display.drawPixel(bxp, by, SSD1306_WHITE);
        if (phase < 3) {
            display.drawPixel(bxp - 1, by, SSD1306_WHITE);
            display.drawPixel(bxp + 1, by, SSD1306_WHITE);
        }
        if (phase < 2) {
            display.drawPixel(bxp, by - 1, SSD1306_WHITE);
            display.drawPixel(bxp, by + 1, SSD1306_WHITE);
        }
    }
}

void hwDrawCar(unsigned long now, float t) {
    int cx = HW_CAR_X + (int)(sinf(t * 0.8f + 0.6f) * 1.6f);
    int gy = HW_CAR_GY + ((((now / 170) % 11) == 0) ? 1 : 0);
    bool braking = ((now % 4500UL) < 650UL);

    for (int x = cx - 13; x <= cx + 13; x += 2)
        display.drawPixel(x, gy + 1, SSD1306_WHITE);

    display.fillRect(cx - 14, gy - 12, 29, 13, SSD1306_BLACK);

    int pad = braking ? 3 : 2;
    int lx0 = cx - 12, lx1 = cx + 4;
    for (int side = 0; side < 2; side++) {
        int x0 = (side == 0) ? lx0 : lx1;
        for (int yy = gy - 7 - pad; yy <= gy - 5 + pad; yy++)
            for (int xx = x0 - pad; xx <= x0 + 8 + pad; xx++) {
                bool inside = (xx >= x0 && xx <= x0 + 8 && yy >= gy - 7 && yy <= gy - 5);
                if (!inside && (((xx + yy) & 1) == 0)) display.drawPixel(xx, yy, SSD1306_WHITE);
            }
    }

    display.drawFastHLine(cx - 7, gy - 12, 15, SSD1306_WHITE);
    display.drawLine(cx - 7, gy - 12, cx - 10, gy - 8, SSD1306_WHITE);
    display.drawLine(cx + 7, gy - 12, cx + 10, gy - 8, SSD1306_WHITE);
    for (int yy = gy - 11; yy <= gy - 9; yy++)
        for (int xx = cx - 8; xx <= cx + 8; xx++)
            if (((xx & 1) == 0) && ((yy & 1) == 0)) display.drawPixel(xx, yy, SSD1306_WHITE);
    display.fillRect(cx - 5, gy - 11, 3, 3, SSD1306_BLACK);
    display.fillRect(cx + 2, gy - 11, 3, 3, SSD1306_BLACK);

    display.drawRect(cx - 13, gy - 8, 27, 7, SSD1306_WHITE);

    display.fillRect(lx0, gy - 7, 9, 3, SSD1306_WHITE);
    display.fillRect(lx1, gy - 7, 9, 3, SSD1306_WHITE);
    display.drawPixel(lx0 + 4, gy - 6, SSD1306_BLACK);
    display.drawPixel(lx1 + 4, gy - 6, SSD1306_BLACK);

    display.fillRect(cx - 3, gy - 6, 7, 3, SSD1306_WHITE);
    display.drawPixel(cx - 2, gy - 5, SSD1306_BLACK);
    display.drawPixel(cx,     gy - 5, SSD1306_BLACK);
    display.drawPixel(cx + 2, gy - 5, SSD1306_BLACK);

    display.fillRect(cx - 12, gy - 2, 4, 2, SSD1306_WHITE);
    display.fillRect(cx + 9,  gy - 2, 4, 2, SSD1306_WHITE);
    display.drawPixel(cx - 11, gy - 1, SSD1306_BLACK);
    display.drawPixel(cx + 10, gy - 1, SSD1306_BLACK);
}

void drawHighwayScene() {
    unsigned long now = millis();
    float t = (now % 100000UL) / 1000.0f;
    float s = (now % 80000UL) * (HW_SPEED / 1000.0f);
    hwBend = 140.0f * (1.0f + 0.07f * sinf(t * 0.8f));

    if (!hwInit) {
        for (int i = 0; i < HW_SAMPLES; i++)
            hwZ[i] = 2.0f * powf(20.0f, (float)i / (float)(HW_SAMPLES - 1));
        hwInit = true;
    }
    float base4 = fmodf(s, 4.0f);
    float base8 = fmodf(s, 8.0f);

    int cityOff = (int)(((uint64_t)now * HW_CITY_SPEED / 1000ULL) % 128ULL);
    hwDrawCity(cityOff, now);

    int   wx[HW_SAMPLES], wTop[HW_SAMPLES], wBot[HW_SAMPLES];
    for (int i = 0; i < HW_SAMPLES; i++) {
        float z = hwZ[i];
        wx[i]   = (int)(hwX(HW_WALL_X, z) + 0.5f);
        wTop[i] = (int)(HW_HORIZON_Y - (HW_WALL_H - 1.0f) * HW_FY / z + 0.5f);
        wBot[i] = (int)(hwGroundY(z) + 0.5f);
    }
    for (int i = 0; i < HW_SAMPLES - 1; i++) {
        int x0 = wx[i], x1 = wx[i + 1];
        if (x1 <= x0 || x1 < 0 || x0 > SCREEN_WIDTH - 1) continue;
        for (int cx = x0; cx < x1; cx++) {
            if (cx < 0 || cx >= SCREEN_WIDTH) continue;
            float f = (float)(cx - x0) / (float)(x1 - x0);
            int top = (int)(wTop[i] + (wTop[i + 1] - wTop[i]) * f + 0.5f);
            int bot = (int)(wBot[i] + (wBot[i + 1] - wBot[i]) * f + 0.5f);
            if (bot < top) bot = top;
            display.drawFastVLine(cx, top, bot - top + 1, SSD1306_BLACK);
            for (int yy = top; yy <= bot; yy++)
                if (((cx + yy) & 3) == 0) display.drawPixel(cx, yy, SSD1306_WHITE);
            display.drawPixel(cx, top, SSD1306_WHITE);
            display.drawPixel(cx, bot, SSD1306_WHITE);
        }
    }

    for (int j = 1; j <= 11; j++) {
        float z = 4.0f * j - base4 + 2.0f;
        if (z < 5.0f || z > 40.0f) continue;
        int px  = (int)(hwX(HW_WALL_X, z) + 0.5f);
        int top = (int)(HW_HORIZON_Y - (HW_WALL_H - 1.0f) * HW_FY / z + 0.5f);
        int bot = (int)(hwGroundY(z) + 0.5f);
        if (px >= 0 && px < SCREEN_WIDTH)
            display.drawFastVLine(px, top, bot - top + 1, SSD1306_WHITE);
    }

    for (int k = 0; k < 5; k++) {
        float z = 8.0f * k + 4.0f - base8;
        if (z < 4.0f || z > 30.0f) continue;
        int bx = (int)(hwX(HW_WALL_X, z) + 0.5f);
        if (bx < -14 || bx > 140) continue;
        int by  = (int)(HW_HORIZON_Y - (HW_WALL_H - 1.0f) * HW_FY / z + 0.5f);
        int ty  = by - (int)(HW_LAMP_H * HW_FY / z + 0.5f);
        int arm = (int)(0.45f * HW_FX / z + 0.5f);
        if (arm < 1) arm = 1;
        int hx = bx + arm, hy = ty;
        int r  = 1 + (int)(10.0f / z);

        display.drawLine(bx, by, bx, ty + 2, SSD1306_WHITE);
        if (z < 9.0f) display.drawLine(bx + 1, by, bx + 1, ty + 2, SSD1306_WHITE);
        display.drawLine(bx, ty + 2, hx, hy, SSD1306_WHITE);
        hwGlow(hx, hy, r);
    }

    for (int i = 0; i < HW_SAMPLES - 1; i++) {
        hwRoadStrip(-2.2f,  hwZ[i], hwZ[i + 1], 0.10f);
        hwRoadStrip(-2.65f, hwZ[i], hwZ[i + 1], 0.10f);
    }
    for (int k = 0; k < 11; k++) {
        float za = 4.0f * k - base4 + 2.0f;
        float zb = za + 1.6f;
        if (zb < 2.0f) continue;
        if (za > 40.0f) break;
        hwRoadStrip(0.4f, za, zb, 0.13f);
    }

    hwDrawCar(now, t);
}

// ============================================================
// OLED DISPLAY (3 MODE: SPEEDO HUD, JAM DIGITAL, RANDOM LOOP)
// ============================================================
void printCentered(const char* text, int y, int textSize) {
    display.setTextSize(textSize);
    int16_t x1, y1; uint16_t w, h;
    display.getTextBounds(text, 0, 0, &x1, &y1, &w, &h);
    int x = (SCREEN_WIDTH - (int)w) / 2;
    if (x < 0) x = 0;
    display.setCursor(x, y);
    display.print(text);
}

void updateOLED() {
    if (millis() - lastOledUpdateMs < OLED_UPDATE_INTERVAL_MS) return;
    lastOledUpdateMs = millis();

    display.clearDisplay();

    // OVER-SPEED ALERT STROBE
    if (overSpeedActive) {
        display.invertDisplay(blinkState);
        printCentered("! OVERSPEED !", 2, 2);

        char spdBuf[8];
        int displaySpeed = (currentSpeed >= 2.0) ? (int)(currentSpeed + 0.5) : 0;
        snprintf(spdBuf, sizeof(spdBuf), "%d", displaySpeed);
        printCentered(spdBuf, 20, 3);

        char limBuf[20];
        snprintf(limBuf, sizeof(limBuf), "LIMIT: %d KM/H", (int)speedLimit);
        printCentered(limBuf, 48, 1);

        display.drawFastHLine(0, 60, SCREEN_WIDTH, SSD1306_WHITE);
        display.display();
        return;
    }

    display.invertDisplay(false);

    // MAINTENANCE DUE LOCKOUT (Terkunci hanya menampilkan peringatan komponen sampai "Sudah Diganti")
    bool isMaintDue = false;
    char compBuf[32];
    portENTER_CRITICAL(&dataMux);
    isMaintDue = maintDueActive;
    snprintf(compBuf, sizeof(compBuf), "%s", maintDueName[0] ? maintDueName : "Servis Berkala");
    portEXIT_CRITICAL(&dataMux);

    if (isMaintDue) {
        if (maintBlinkState) {
            display.fillRect(0, 0, SCREEN_WIDTH, 15, SSD1306_WHITE);
            display.setTextColor(SSD1306_BLACK);
            printCentered("! WAJIB SERVIS !", 4, 1);
            display.setTextColor(SSD1306_WHITE);
        } else {
            display.drawRect(0, 0, SCREEN_WIDTH, 15, SSD1306_WHITE);
            display.setTextColor(SSD1306_WHITE);
            printCentered("! WAJIB SERVIS !", 4, 1);
        }

        printCentered("SEGERA GANTI:", 18, 1);
        int compLen = strlen(compBuf);
        if (compLen <= 10) {
            printCentered(compBuf, 29, 2);
        } else {
            printCentered(compBuf, 32, 1);
        }

        display.drawFastHLine(0, 49, SCREEN_WIDTH, SSD1306_WHITE);
        printCentered("Klik 'Sudah Diganti'", 53, 1);
        display.display();
        return;
    }

    // SOFT TIME WARNING (1 bulan sebelum: tampil saat baru hidup TANPA BERKEDIP, hanya LED oren yang berkedip)
    bool isSoftBoot = false;
    char softCompBuf[32];
    portENTER_CRITICAL(&dataMux);
    isSoftBoot = softBootActive;
    snprintf(softCompBuf, sizeof(softCompBuf), "%s", maintSoftName[0] ? maintSoftName : "Servis Berkala");
    portEXIT_CRITICAL(&dataMux);

    if (isSoftBoot) {
        display.invertDisplay(false);
        display.setTextColor(SSD1306_WHITE);
        display.drawRect(0, 0, SCREEN_WIDTH, 15, SSD1306_WHITE);
        printCentered("PENGINGAT SERVIS", 4, 1);

        printCentered("Siapkan Ganti:", 19, 1);
        int softLen = strlen(softCompBuf);
        if (softLen <= 10) {
            printCentered(softCompBuf, 30, 2);
        } else {
            printCentered(softCompBuf, 33, 1);
        }

        display.drawFastHLine(0, 49, SCREEN_WIDTH, SSD1306_WHITE);
        printCentered("Jadwal < 1 Bulan", 53, 1);
        display.display();
        return;
    }

    char dateStr[14], timeStr[10];
    if (dateTimeValid) {
        snprintf(dateStr, sizeof(dateStr), "%d %s", wibDay, MONTH_NAMES[wibMonth - 1]);
        snprintf(timeStr, sizeof(timeStr), "%02d:%02d", wibHour, wibMinute);
    } else {
        snprintf(dateStr, sizeof(dateStr), "-- ---");
        snprintf(timeStr, sizeof(timeStr), "--:--");
    }

    // ========================================================
    // MODE 2: MODE RANDOM (Looping Jam + Animasi Equalizer/Kota/Highway)
    // ========================================================
    if (oledDisplayMode == 2) {
        if (randomSubMode == 0) {
            // Auto Loop Berputar
            unsigned long nowMs = millis();
            unsigned long phaseLen = (screenPhase == 0) ? CLOCK_PHASE_MS : ANIM_PHASE_MS;
            if (nowMs - screenPhaseStartMs >= phaseLen) {
                screenPhaseStartMs = nowMs;
                screenPhase = (screenPhase + 1) % SCREEN_PHASE_COUNT;
            }
        } else {
            // Kunci ke Slide Terpilih (1: Equalizer, 2: Kota Malam, 3: Highway)
            screenPhase = randomSubMode;
        }

        display.setTextColor(SSD1306_WHITE);

        if (screenPhase == 1) {
            drawEqualizer();
            display.display();
            return;
        }
        if (screenPhase == 2) {
            drawNightCityScene();
            display.display();
            return;
        }
        if (screenPhase == 3) {
            drawHighwayScene();
            display.display();
            return;
        }

        // screenPhase == 0: Jam Digital (di-render di blok bawah)
    }

    // ========================================================
    // MODE 1: JAM DIGITAL FULL LAYAR (Statis / Mode Jam)
    //         Atau Fase 0 saat Mode Random aktif
    // ========================================================
    if (oledDisplayMode == 1 || (oledDisplayMode == 2 && screenPhase == 0)) {
        display.setTextSize(1);
        display.setCursor(0, 0);
        if (dateTimeValid) {
            char fullDate[18];
            snprintf(fullDate, sizeof(fullDate), "%d %s %d", wibDay, MONTH_NAMES[wibMonth - 1], wibYear);
            display.print(fullDate);
        } else {
            display.print("JAM DIGITAL");
        }

        if (wifiState == WIFI_CONNECTED) {
            display.setCursor(SCREEN_WIDTH - 24, 0);
            display.print("WIB");
        } else {
            display.setCursor(SCREEN_WIDTH - 36, 0);
            display.print("NO NET");
        }
        display.drawFastHLine(0, 10, SCREEN_WIDTH, SSD1306_WHITE);

        printCentered(timeStr, 16, 4);

        display.drawFastHLine(0, 52, SCREEN_WIDTH, SSD1306_WHITE);
        display.setTextSize(1);
        char miniSpeed[12], miniOdo[14];
        int spd = (currentSpeed >= 2.0) ? (int)(currentSpeed + 0.5) : 0;
        snprintf(miniSpeed, sizeof(miniSpeed), "%d KM/H", spd);
        snprintf(miniOdo, sizeof(miniOdo), "ODO %ld", (long)(odoKm + 0.5));

        display.setCursor(0, 55);
        display.print(miniSpeed);

        int16_t x1, y1; uint16_t w, h;
        display.getTextBounds(miniOdo, 0, 0, &x1, &y1, &w, &h);
        display.setCursor(SCREEN_WIDTH - w, 55);
        display.print(miniOdo);

        display.display();
        return;
    }

    // ========================================================
    // MODE 0: DASHBOARD SPEEDOMETER HUD
    // ========================================================
    display.setTextSize(1);
    display.setCursor(0, 0);
    display.print(dateStr);

    if (flashTestActive) {
        display.setCursor(44, 0);
        display.print("[TEST]");
    } else if (wifiState == WIFI_CONNECTED) {
        display.setCursor(50, 0);
        display.print("LIVE");
    } else if (wifiState == WIFI_CONNECTING) {
        display.setCursor(44, 0);
        display.print("WIFI..");
    } else {
        display.setCursor(44, 0);
        display.print("NO NET");
    }

    int16_t x1, y1; uint16_t w, h;
    display.getTextBounds(timeStr, 0, 0, &x1, &y1, &w, &h);
    display.setCursor(SCREEN_WIDTH - w, 0);
    display.print(timeStr);

    display.drawFastHLine(0, 9, SCREEN_WIDTH, SSD1306_WHITE);

    char speedStr[6];
    if (gpsFix) {
        int displaySpeed = (currentSpeed >= 2.0) ? (int)(currentSpeed + 0.5) : 0;
        snprintf(speedStr, sizeof(speedStr), "%d", displaySpeed);
    } else {
        snprintf(speedStr, sizeof(speedStr), "--");
    }
    printCentered(speedStr, 13, 4);

    if (flashTestActive) {
        printCentered("[ FLASH TEST ]", 44, 1);
    } else if (gpsFix) {
        char satStr[20];
        snprintf(satStr, sizeof(satStr), "KM/H  SAT: %d", gps.satellites.value());
        printCentered(satStr, 44, 1);
    } else {
        printCentered("SEARCHING GPS...", 44, 1);
    }

    display.drawFastHLine(0, 53, SCREEN_WIDTH, SSD1306_WHITE);

    char odoStr[14], tripStr[14];
    snprintf(odoStr, sizeof(odoStr), "ODO %ld", (long)(odoKm + 0.5));
    if (tripKm < 10.0) {
        snprintf(tripStr, sizeof(tripStr), "TRIP %.2f", tripKm);
    } else {
        snprintf(tripStr, sizeof(tripStr), "TRIP %.1f", tripKm);
    }

    display.setCursor(0, 56);
    display.print(odoStr);

    display.getTextBounds(tripStr, 0, 0, &x1, &y1, &w, &h);
    display.setCursor(SCREEN_WIDTH - w, 56);
    display.print(tripStr);

    display.display();
}

// ============================================================
// FIREBASE TELEMETRY (OPTIMIZED - NO String CONCAT)
// ============================================================
void sendTelemetryToWeb() {
    if (wifiState != WIFI_CONNECTED) return;

    HTTPClient http;
    char url[128];
    snprintf(url, sizeof(url), "%s/vehicle/current.json", FIREBASE_HOST);

    http.begin(firebaseClient, url);
    http.setReuse(true);
    http.addHeader("Content-Type", "application/json");
    http.setTimeout(900);

    char timeBuf[12], dateBuf[14];
    if (dateTimeValid) {
        snprintf(dateBuf, sizeof(dateBuf), "%04d-%02d-%02d", wibYear, wibMonth, wibDay);
        snprintf(timeBuf, sizeof(timeBuf), "%02d:%02d:%02d", wibHour, wibMinute, wibSecond);
    } else {
        snprintf(dateBuf, sizeof(dateBuf), "--");
        snprintf(timeBuf, sizeof(timeBuf), "--:--:--");
    }

    portENTER_CRITICAL(&dataMux);
    double curSpd    = currentSpeed;
    double curOdo    = odoKm;
    double curTrip   = tripKm;
    double curLimit  = speedLimit;
    bool isOverSpeed = overSpeedActive;
    bool isMaintDue  = maintDueActive;
    bool isFlash     = flashTestActive;
    bool isFix       = gpsFix;
    int curDispMode  = oledDisplayMode;
    int curRndSub    = randomSubMode;
    portEXIT_CRITICAL(&dataMux);

    int sendSpeed = (curSpd >= 2.0) ? (int)(curSpd + 0.5) : 0;
    double sendRawSpeed = (curSpd >= 2.0) ? curSpd : 0.0;
    time_t nowEpoch = time(nullptr);
    long sendEpoch = (nowEpoch > 1700000000) ? (long)nowEpoch : 0L;

    char json[560];
    snprintf(json, sizeof(json),
        "{\"speed\":%d,\"rawSpeed\":%.1f,\"odo\":%ld,\"trip\":%.2f,"
        "\"speedLimit\":%d,\"displayMode\":%d,\"randomSubMode\":%d,\"ledBrightness\":%d,\"gps\":\"%s\",\"esp32\":\"Online\","
        "\"status\":\"%s\",\"maintDue\":%s,\"date\":\"%s\",\"time\":\"%s\","
        "\"lastUpdate\":\"%s\",\"lastEpoch\":%ld,\"lat\":%.6f,\"lng\":%.6f,\"satellites\":%d}",
        sendSpeed, sendRawSpeed, (long)(curOdo + 0.5), curTrip,
        (int)curLimit, curDispMode, curRndSub, ledBrightnessPercent, isFix ? "Connected" : "No Signal",
        (isOverSpeed || isFlash || isMaintDue) ? "Warning" : "Normal",
        isMaintDue ? "true" : "false",
        dateBuf, timeBuf, timeBuf, sendEpoch,
        gps.location.lat(), gps.location.lng(), gps.satellites.value()
    );

    http.PATCH(json);
    http.end();
}

// ============================================================
// FIREBASE COMMAND SYNC (OPTIMIZED)
// ============================================================
static bool parseActiveField(const String& payload, bool& outValue) {
    int idx = payload.indexOf("\"active\"");
    if (idx < 0) return false;
    int searchFrom = idx + 8;
    for (int i = searchFrom; i < (int)payload.length(); i++) {
        char c = payload.charAt(i);
        if (c == ':' || c == ' ' || c == '\t') continue;
        if (c == 't') { outValue = true; return true; }
        if (c == 'f') { outValue = false; return true; }
        break;
    }
    return false;
}

static uint64_t parseTimestamp(const String& payload) {
    int idx = payload.indexOf("\"timestamp\"");
    if (idx < 0) return 0;
    int colonIdx = payload.indexOf(':', idx + 11);
    if (colonIdx < 0) return 0;
    int numStart = colonIdx + 1;
    while (numStart < (int)payload.length() && (payload.charAt(numStart) == ' ' || payload.charAt(numStart) == '\t')) numStart++;
    return strtoull(payload.c_str() + numStart, NULL, 10);
}

static bool parseJsonBoolKey(const String& payload, const char* key, bool& outVal) {
    int idx = payload.indexOf(key);
    if (idx < 0) return false;
    int colon = payload.indexOf(':', idx + strlen(key));
    if (colon < 0) return false;
    for (int i = colon + 1; i < (int)payload.length(); i++) {
        char c = payload.charAt(i);
        if (c == ' ' || c == '\t') continue;
        if (c == 't') { outVal = true; return true; }
        if (c == 'f') { outVal = false; return true; }
        break;
    }
    return false;
}

static bool parseJsonStringKey(const String& payload, const char* key, char* outBuf, size_t maxLen) {
    int idx = payload.indexOf(key);
    if (idx < 0) return false;
    int colon = payload.indexOf(':', idx + strlen(key));
    if (colon < 0) return false;
    int q1 = payload.indexOf('"', colon + 1);
    if (q1 < 0) return false;
    int q2 = payload.indexOf('"', q1 + 1);
    if (q2 < 0) return false;
    String val = payload.substring(q1 + 1, q2);
    val.toCharArray(outBuf, maxLen);
    return true;
}

void syncCommandsFromWeb() {
    if (wifiState != WIFI_CONNECTED) return;

    HTTPClient http;
    char urlBuf[128];
    int httpCode;

    // 1. SYNC SETTINGS (displayMode, randomSubMode, speedLimit) dalam 1 KALI REQUEST
    snprintf(urlBuf, sizeof(urlBuf), "%s/settings.json", FIREBASE_HOST);
    http.begin(firebaseClient, urlBuf);
    http.setReuse(true);
    http.setTimeout(1000);
    httpCode = http.GET();
    if (httpCode == 200) {
        String payload = http.getString();

        // A. Display Mode (0: Speedo HUD, 1: Jam Digital Full, 2: Mode Random)
        int dmIdx = payload.indexOf("\"displayMode\":");
        if (dmIdx >= 0) {
            int modeVal = payload.substring(dmIdx + 14).toInt();
            if ((modeVal >= 0 && modeVal <= 2) && modeVal != oledDisplayMode) {
                portENTER_CRITICAL(&dataMux);
                oledDisplayMode = modeVal;
                screenPhase = (modeVal == 2 && randomSubMode != 0) ? randomSubMode : 0;
                screenPhaseStartMs = millis();
                portEXIT_CRITICAL(&dataMux);
                preferences.putInt("dispMode", modeVal);
                Serial.printf("[DISPLAY] Mode changed to: %d\n", modeVal);
            }
        }

        // B. Random Sub-Mode Animasi (0: Loop Semua, 1: Slide 1, 2: Slide 2, 3: Slide 3)
        int rsmIdx = payload.indexOf("\"randomSubMode\":");
        if (rsmIdx >= 0) {
            int subVal = payload.substring(rsmIdx + 16).toInt();
            if ((subVal >= 0 && subVal <= 3) && subVal != randomSubMode) {
                portENTER_CRITICAL(&dataMux);
                randomSubMode = subVal;
                if (randomSubMode != 0) {
                    screenPhase = randomSubMode;
                }
                portEXIT_CRITICAL(&dataMux);
                preferences.putInt("rndSub", subVal);
                Serial.printf("[ANIM] Random SubMode changed to: %d (Slide %d)\n", subVal, subVal);
            }
        }

        // C. Speed Limit
        int spdIdx = payload.indexOf("\"speedLimit\":");
        if (spdIdx >= 0) {
            int newLimit = payload.substring(spdIdx + 13).toInt();
            if (newLimit >= 20 && newLimit <= 180 && newLimit != (int)speedLimit) {
                portENTER_CRITICAL(&dataMux);
                speedLimit = (double)newLimit;
                portEXIT_CRITICAL(&dataMux);
                preferences.putDouble("spdLimit", speedLimit);
                Serial.printf("[SETTINGS] Speed Limit updated: %.0f KM/H\n", speedLimit);
            }
        }

        // D. Kecerahan Lampu LED (0 - 100% dari Slider Web)
        int lbIdx = payload.indexOf("\"ledBrightness\":");
        if (lbIdx >= 0) {
            int newBright = payload.substring(lbIdx + 16).toInt();
            if (newBright >= 0 && newBright <= 100 && newBright != ledBrightnessPercent) {
                setLedBrightness(newBright, true);
            }
        }

        // E. Status Peringatan Perawatan Komponen (Jatuh Tempo & "Sudah Diganti" dari Web)
        bool remoteMaintDue = false;
        bool hasMaintDue = parseJsonBoolKey(payload, "\"maintDue\"", remoteMaintDue);

        char remoteComp[32] = "";
        parseJsonStringKey(payload, "\"maintComp\"", remoteComp, sizeof(remoteComp));

        double remoteNextOdo = maintNextOdo;
        int mnoIdx = payload.indexOf("\"maintNextOdo\":");
        if (mnoIdx >= 0) {
            double parsedOdo = payload.substring(mnoIdx + 15).toDouble();
            if (!isnan(parsedOdo) && parsedOdo >= 0.0) remoteNextOdo = parsedOdo;
        }

        char remoteNextName[32] = "";
        bool hasNextName = parseJsonStringKey(payload, "\"maintNextName\"", remoteNextName, sizeof(remoteNextName));

        if (hasMaintDue || mnoIdx >= 0) {
            bool changed = false;
            portENTER_CRITICAL(&dataMux);
            if (fabs(remoteNextOdo - maintNextOdo) > 0.5) {
                maintNextOdo = remoteNextOdo;
                changed = true;
            }
            if (hasNextName && strcmp(remoteNextName, maintNextName) != 0) {
                snprintf(maintNextName, sizeof(maintNextName), "%s", remoteNextName);
                changed = true;
            }
            if (hasMaintDue) {
                bool finalDue = remoteMaintDue || (maintNextOdo > 0.5 && odoKm >= maintNextOdo);
                if (!remoteMaintDue && (maintNextOdo <= 0.5 || odoKm < maintNextOdo)) {
                    finalDue = false;
                }
                if (finalDue != maintDueActive) {
                    maintDueActive = finalDue;
                    changed = true;
                }
                if (finalDue) {
                    const char* targetComp = remoteComp[0] ? remoteComp : (maintNextName[0] ? maintNextName : "Servis Berkala");
                    if (strcmp(targetComp, maintDueName) != 0) {
                        snprintf(maintDueName, sizeof(maintDueName), "%s", targetComp);
                        changed = true;
                    }
                } else if (maintDueName[0] != '\0') {
                    maintDueName[0] = '\0';
                    changed = true;
                }
            }
            bool needFlush = changed || maintDirtyNvs;
            maintDirtyNvs = false;
            bool curDueCopy = maintDueActive;
            double curNextOdoCopy = maintNextOdo;
            char curDueNameCopy[32];
            char curNextNameCopy[32];
            snprintf(curDueNameCopy, sizeof(curDueNameCopy), "%s", maintDueName);
            snprintf(curNextNameCopy, sizeof(curNextNameCopy), "%s", maintNextName);
            portEXIT_CRITICAL(&dataMux);

            if (needFlush) {
                preferences.putBool("maintDue", curDueCopy);
                preferences.putString("maintComp", curDueNameCopy);
                preferences.putDouble("mNextOdo", curNextOdoCopy);
                preferences.putString("mNextName", curNextNameCopy);
                Serial.printf("[MAINT] Synced: due=%d comp=%s nextOdo=%.0f\n",
                              curDueCopy ? 1 : 0, curDueNameCopy, curNextOdoCopy);
            }
        }

        // F. Soft Time Warning (1 bulan sebelum jatuh tempo -> tampil diam di OLED saat device baru hidup)
        bool remoteMaintSoft = false;
        bool hasMaintSoft = parseJsonBoolKey(payload, "\"maintSoft\"", remoteMaintSoft);

        char remoteSoftComp[32] = "";
        bool hasSoftComp = parseJsonStringKey(payload, "\"maintSoftComp\"", remoteSoftComp, sizeof(remoteSoftComp));

        if (hasMaintSoft) {
            bool softChanged = false;
            bool triggerNow  = false;
            portENTER_CRITICAL(&dataMux);
            if (remoteMaintSoft != maintSoftPersisted) {
                maintSoftPersisted = remoteMaintSoft;
                softChanged = true;
                if (remoteMaintSoft && !maintDueActive) {
                    triggerNow = true;
                }
            }
            if (remoteMaintSoft) {
                const char* srcSoft = (hasSoftComp && remoteSoftComp[0]) ? remoteSoftComp : "Servis Berkala";
                if (strcmp(srcSoft, maintSoftName) != 0) {
                    snprintf(maintSoftName, sizeof(maintSoftName), "%s", srcSoft);
                    softChanged = true;
                    if (!maintDueActive) triggerNow = true;
                }
            } else {
                softBootActive = false;
                if (maintSoftName[0] != '\0') {
                    maintSoftName[0] = '\0';
                    softChanged = true;
                }
            }
            if (triggerNow) {
                softBootActive  = true;
                softBootEndMs   = millis() + SOFT_BOOT_DISPLAY_MS;
                lastSoftBlinkMs = millis();
                softBlinkState  = true;
            }
            bool softCopy = maintSoftPersisted;
            char softNameCopy[32];
            snprintf(softNameCopy, sizeof(softNameCopy), "%s", maintSoftName);
            portEXIT_CRITICAL(&dataMux);

            if (softChanged) {
                preferences.putBool("maintSoft", softCopy);
                preferences.putString("maintSComp", softNameCopy);
                Serial.printf("[MAINT SOFT] Synced: soft=%d comp=%s\n", softCopy ? 1 : 0, softNameCopy);
            }
        }
    }
    http.end();

    // 2. SYNC COMMANDS (flashTest, resetTrip, setOdo) dalam 1 KALI REQUEST
    snprintf(urlBuf, sizeof(urlBuf), "%s/commands.json", FIREBASE_HOST);
    http.begin(firebaseClient, urlBuf);
    http.setReuse(true);
    http.setTimeout(1000);
    httpCode = http.GET();
    if (httpCode == 200) {
        String payload = http.getString();

        // A. Flash Test (Kedua lampu terang 3 detik + kedip fade santai detak jantung 5 kali)
        int ftIdx = payload.indexOf("\"flashTest\"");
        if (ftIdx >= 0) {
            String ftPart = payload.substring(ftIdx);
            bool activeValue = false;
            bool parsed = parseActiveField(ftPart, activeValue);
            uint64_t ts = parseTimestamp(ftPart);

            if (parsed && activeValue && ts > 0 && ts != lastFlashTimestamp) {
                lastFlashTimestamp = ts;
                portENTER_CRITICAL(&dataMux);
                flashTestActive  = true;
                flashTestStartMs = millis();
                flashTestEndMs   = millis() + 9000; // 3000ms Terang Solid + 6000ms 5x Detak Jantung Fade Lembut
                portEXIT_CRITICAL(&dataMux);
                Serial.printf("[LAMP TEST] Triggered from Web! ts=%llu (3s Solid + 5x Soft Heartbeat Fade)\n", ts);
            }
        }

        // B. Reset Trip
        int rtIdx = payload.indexOf("\"resetTrip\"");
        if (rtIdx >= 0) {
            String rtPart = payload.substring(rtIdx);
            bool activeValue = false;
            if (parseActiveField(rtPart, activeValue) && activeValue) {
                portENTER_CRITICAL(&dataMux);
                tripKm = 0.0;
                portEXIT_CRITICAL(&dataMux);
                char clrUrl[128];
                snprintf(clrUrl, sizeof(clrUrl), "%s/commands/resetTrip.json", FIREBASE_HOST);
                HTTPClient clr;
                clr.begin(firebaseClient, clrUrl);
                clr.addHeader("Content-Type", "application/json");
                clr.PUT("{\"active\":false,\"timestamp\":0}");
                clr.end();
                Serial.println(F("[TRIP] Reset to 0.0 KM"));
            }
        }

        // C. Set/Calibrate ODO Mobil (Sesuai KM Mobil Asli)
        int soIdx = payload.indexOf("\"setOdo\"");
        if (soIdx >= 0) {
            String soPart = payload.substring(soIdx);
            bool activeValue = false;
            if (parseActiveField(soPart, activeValue) && activeValue) {
                int odoIdx = soPart.indexOf("\"odo\":");
                if (odoIdx >= 0) {
                    double newOdo = soPart.substring(odoIdx + 6).toDouble();
                    if (newOdo >= 0.0 && newOdo <= 10000000.0) {
                        portENTER_CRITICAL(&dataMux);
                        odoKm = newOdo;
                        portEXIT_CRITICAL(&dataMux);
                        saveOdo();
                        Serial.printf("[ODO] Successfully calibrated to: %.1f KM\n", newOdo);
                    }
                }
                char clrUrl[128];
                snprintf(clrUrl, sizeof(clrUrl), "%s/commands/setOdo.json", FIREBASE_HOST);
                HTTPClient clr;
                clr.begin(firebaseClient, clrUrl);
                clr.addHeader("Content-Type", "application/json");
                clr.PUT("{\"active\":false,\"timestamp\":0}");
                clr.end();
            }
        }
    }
    http.end();
}

// ============================================================
// FREERTOS BACKGROUND TELEMETRY TASK
// Menjalankan koneksi internet di latar belakang tanpa
// pernah memblokir pembacaan sensor GPS atau OLED!
// ============================================================
void telemetryTask(void *pvParameters) {
    unsigned long lastSend = 0;
    unsigned long lastSync = 0;

    for (;;) {
        switch (wifiState) {
            case WIFI_IDLE:
                if (millis() - wifiRetry > 2000) {
                    WiFi.disconnect(true);
                    vTaskDelay(pdMS_TO_TICKS(50));
                    WiFi.mode(WIFI_STA);
                    WiFi.setSleep(false);
                    WiFi.setAutoReconnect(true);
                    WiFi.persistent(true);
                    WiFi.setTxPower(WIFI_POWER_11dBm);
                    WiFi.begin(ssid, password);
                    wifiStart = millis();
                    dotTimer  = millis();
                    wifiState = WIFI_CONNECTING;
                }
                break;

            case WIFI_CONNECTING:
                if (WiFi.status() == WL_CONNECTED) {
                    Serial.println(F("[WIFI] Connected"));
                    wifiState = WIFI_CONNECTED;
                    startNtpSync();
                } else {
                    if (millis() - dotTimer > 500) { Serial.print("."); dotTimer = millis(); }
                    if (millis() - wifiStart > 10000) {
                        Serial.println(F("[WIFI] Timeout"));
                        WiFi.disconnect(true);
                        wifiState = WIFI_IDLE;
                        wifiRetry = millis();
                    }
                }
                break;

            case WIFI_CONNECTED:
                if (WiFi.status() != WL_CONNECTED) {
                    wifiState = WIFI_IDLE;
                    wifiRetry = millis();
                    if (esp_sntp_enabled()) {
                        esp_sntp_stop();
                        Serial.println(F("[NTP] Stopped (WiFi lost)"));
                    }
                } else {
                    unsigned long now = millis();
                    if (now - lastSend >= WEB_SEND_INTERVAL_MS) {
                        lastSend = now;
                        sendTelemetryToWeb();
                    }
                    if (now - lastSync >= WEB_SYNC_INTERVAL_MS) {
                        lastSync = now;
                        syncCommandsFromWeb();
                    }
                }
                break;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

// ============================================================
// WELCOME LIGHT ANIMATION (heartbeat, 5 detik)
// ============================================================
void playWelcomeLight() {
    Serial.println(F("[LED] Welcome Light Animation (5 detik)..."));

    greenLedOff();
    orangeLedOff();
    delay(200);

    unsigned long startMs = millis();
    const unsigned long DURATION_MS = 5000;
    const unsigned long HEARTBEAT_CYCLE = 850;

    int maxB = max(40, (int)ledBrightnessPwm);

    while (millis() - startMs < DURATION_MS) {
        unsigned long elapsed = millis() - startMs;
        unsigned long phase = elapsed % HEARTBEAT_CYCLE;
        int brightness = 0;

        if (phase < 100) {
            int lubPeak = (maxB * 60) / 100;
            brightness = (int)((long)lubPeak * phase / 100);
        } else if (phase < 150) {
            brightness = (maxB * 60) / 100;
        } else if (phase < 230) {
            int lubPeak = (maxB * 60) / 100;
            unsigned long downPhase = phase - 150;
            brightness = lubPeak - (int)((long)lubPeak * downPhase / 80);
        } else if (phase < 300) {
            brightness = 0;
        } else if (phase < 420) {
            unsigned long upPhase = phase - 300;
            brightness = (int)((long)maxB * upPhase / 120);
        } else if (phase < 500) {
            brightness = maxB;
        } else if (phase < 620) {
            unsigned long downPhase = phase - 500;
            brightness = maxB - (int)((long)maxB * downPhase / 120);
        } else {
            brightness = 0;
        }

        if (brightness < 0) brightness = 0;
        if (brightness > maxB) brightness = maxB;

        ledcWrite(GREEN_LED_PIN, brightness);

        if (brightness > (maxB / 4)) {
            orangeLedOn();
        } else {
            orangeLedOff();
        }

        delay(1);
    }

    greenLedOff();
    orangeLedOff();
    delay(200);

    greenLedOn();
    Serial.println(F("[LED] Welcome Light Done!"));
}

// ============================================================
// SETUP & MAIN LOOP
// ============================================================
void setup() {
    Serial.begin(115200);

    // LED Hijau & LED Oren: PWM dimmed anti-silau (8-bit resolution 0-255)
    ledcAttach(GREEN_LED_PIN, GREEN_LED_FREQ, 8);
    ledcAttach(ORANGE_LED_PIN, GREEN_LED_FREQ, 8);
    greenLedOff();
    orangeLedOff();

    playWelcomeLight();

    gpsSerial.setRxBufferSize(1024);
    gpsSerial.begin(GPS_BAUD, SERIAL_8N1, GPS_RX_PIN, GPS_TX_PIN);
    delay(100);
    configureGPS();

    Wire.begin(OLED_SDA_PIN, OLED_SCL_PIN);
    Wire.setClock(400000);   // I2C 400kHz: refresh OLED lebih cepat
    if (!display.begin(SSD1306_SWITCHCAPVCC, OLED_ADDR)) {
        Serial.println(F("[OLED] Init FAIL"));
    }
    display.clearDisplay();
    display.setTextColor(SSD1306_WHITE);
    display.display();

    randomSeed(esp_random());   // acak equalizer berbeda tiap boot

    loadOdo();

    // Set timezone WIB
    initTimezone();

    // Restore waktu dari NVS -> jam langsung jalan saat boot
    loadTimeFromNVS();

    firebaseClient.setInsecure();

    Serial.println(F("== ESP32-C3 Vehicle Monitor Ready =="));
    Serial.printf("[ODO] %.1f KM\n", odoKm);
    Serial.printf("[MODE] Display Mode: %d\n", oledDisplayMode);

    wifiRetry = millis() - 2000;
    wifiState = WIFI_IDLE;

    xTaskCreate(telemetryTask, "Telemetry", 8192, NULL, 1, NULL);
}

void loop() {
    readGPS();
    updateSpeed();
    updateTripAndOdo();
    updateDateTime();
    updateWarning();
    checkHourlyChime();
    updateLED();
    updateOLED();
    vTaskDelay(pdMS_TO_TICKS(10));
}
