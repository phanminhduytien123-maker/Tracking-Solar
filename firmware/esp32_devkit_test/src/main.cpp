// =========================================================================
// FIRMWARE TEST TOÀN DIỆN ESP32-S3 N16R8:
// ĐỘNG CƠ BƯỚC NEMA 23 + DRIVER DM556 + ENCODER 3806 + CTHT HOME
// + ĐỒNG HỒ THỜI GIAN THỰC RTC DS3231 + 4 CẢM BIẾN QUANG TEMT6000 (ADC1)
//
// Phân bổ chân chuẩn 100% cho ESP32-S3 N16R8 (Tránh hoàn toàn GPIO 26-37):
//   - Trục 1 (Azimuth - Xoay Ngang)  : PUL=10, DIR=11, HOME=18, ENC A=6, ENC
//   B=7
//   - Trục 2 (Elevation - Độ Ngửa)   : PUL=12, DIR=13, HOME=21, ENC A=16, ENC
//   B=17
//   - I2C Bus (DS3231 + INA226)      : SDA=8, SCL=9, SQW/INT=47 (Có timeout
//   chống treo)
//   - Cảm biến quang TEMT6000 (ADC1) : TOP=1, BOT=2, LFT=3, RGT=4
// =========================================================================

#include "bench_wizard.h"
#include "calibration_store.h"
#include "config.h"
#include "offline_queue.h"
#include "param_registry.h"
#include "solar_ephemeris.h"
#include "solar_geometry.h"
#include "solar_config.h"
#include <Arduino.h>
#include <ArduinoOTA.h>
#include <HTTPClient.h>
#include <HTTPUpdate.h>
#include <WiFiClientSecure.h>
#include <esp_heap_caps.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <esp_system.h>
#include <float.h>

#define CURRENT_FIRMWARE_VERSION "2.3.26"
#define MANUAL_SERIAL_TEST_MODE 0
#define MANUAL_SERIAL_KEEP_WIFI 0

#include <FastAccelStepper.h>
#include <Firebase_ESP_Client.h>
#include <INA226.h>
#include <Preferences.h>
#include <WiFi.h>
#include <Wire.h>
#include <addons/RTDBHelper.h>
#include <addons/TokenHelper.h>
#include <driver/gpio.h>
#include <driver/pcnt.h>
#include <esp_sleep.h>
#include <esp_task_wdt.h>

// Giám sát sức khỏe truyền thông & Dual-Core Cross Watchdog
volatile unsigned long lastCore0HeartbeatMs = 0;
volatile unsigned long lastSuccessfulFbPushMs = 0;
RTC_NOINIT_ATTR uint32_t rtcWdtMagic;
RTC_NOINIT_ATTR uint16_t rtcWdtStage;
RTC_NOINIT_ATTR uint32_t rtcWdtUptimeS;
RTC_NOINIT_ATTR uint16_t rtcWdtTelStage;
RTC_NOINIT_ATTR uint8_t rtcWdtIsrHit;
RTC_NOINIT_ATTR char rtcWdtTask0[16];
RTC_NOINIT_ATTR char rtcWdtTask1[16];
RTC_NOINIT_ATTR int rtcMaintDoneDay;
RTC_NOINIT_ATTR uint32_t rtcPosMagic;
RTC_NOINIT_ATTR int32_t rtcSavedEnc1;
RTC_NOINIT_ATTR int32_t rtcSavedEnc2;
RTC_NOINIT_ATTR uint8_t rtcSavedHomed;
RTC_NOINIT_ATTR uint8_t rtcSavedSleeping;
static uint16_t bootPrevWdtStage = 0xFFFF;
static uint32_t bootPrevWdtUptimeS = 0;
static uint16_t bootPrevWdtTelStage = 0xFFFF;
static char bootPrevWdtTask0[16] = "NONE";
static char bootPrevWdtTask1[16] = "NONE";
volatile bool otaInProgress = false;

extern "C" void IRAM_ATTR esp_task_wdt_isr_user_handler(void) {
  TaskHandle_t t0 = xTaskGetCurrentTaskHandleForCPU(0);
  TaskHandle_t t1 = xTaskGetCurrentTaskHandleForCPU(1);
  const char *n0 = t0 ? pcTaskGetName(t0) : "NULL";
  const char *n1 = t1 ? pcTaskGetName(t1) : "NULL";
  for (int i = 0; i < 15; i++) {
    rtcWdtTask0[i] = n0[i];
    if (n0[i] == '\0') break;
  }
  rtcWdtTask0[15] = '\0';
  for (int i = 0; i < 15; i++) {
    rtcWdtTask1[i] = n1[i];
    if (n1[i] == '\0') break;
  }
  rtcWdtTask1[15] = '\0';
  rtcWdtIsrHit = 1;
}

Preferences prefs;

// FastAccelStepper Hardware Pulse Generator
FastAccelStepperEngine engine = FastAccelStepperEngine();
FastAccelStepper *stepper1 = NULL;
FastAccelStepper *stepper2 = NULL;

// FreeRTOS Core 0 Task & Thread Safety
TaskHandle_t telemetryTaskHandle = NULL;
SemaphoreHandle_t i2cMutex = NULL;
volatile bool telemetryDirty = false;

// Trạng thái Dừng Khẩn Cấp / Phủ Bạt bão từ xa qua Web Dashboard
volatile bool isEmergencyCoverActive = false;
volatile bool remoteEmergencyTrigger = false;
volatile bool remoteUnlockTrigger = false;
volatile bool remoteHomeTrigger = false;
volatile bool remoteParkTrigger = false;
volatile bool remoteJogTrigger = false;
volatile int remoteJogAxis = 1;
volatile float remoteJogDeltaDeg = 0.0f;
volatile bool remoteManualOverride = false;
volatile bool remoteTestDirTrigger = false;
volatile int remoteTestDirAxis = 1;
volatile int remoteTestDirDir = 1;
volatile bool remoteResetFaultTrigger = false;
volatile bool remotePsoTrigger = false;
volatile bool remoteSleepTrigger = false;
volatile bool remoteWakeTrigger = false;
volatile bool remoteTestSleepTrigger = false;
volatile bool remoteTestWakeTrigger = false;
volatile bool remoteResumeRealTrigger = false;
volatile bool remoteDisableSleepTrigger = false;
volatile bool remoteEnableSleepTrigger = false;
enum TimelapsePhase : uint8_t {
  TL_IDLE = 0,
  TL_PSO_INIT = 1,
  TL_TRACKING_DAY = 2,
  TL_GOING_SLEEP = 3
};
volatile bool remoteTimelapseStartTrigger = false;
volatile bool remoteTimelapseStopTrigger = false;
volatile int remoteTimelapseYear = 2026;
volatile int remoteTimelapseMonth = 12;
volatile int remoteTimelapseDay = 7;
volatile int remoteTimelapseStepMin = 15;
bool timelapseActive = false;
TimelapsePhase timelapsePhase = TL_IDLE;
int tlYear = 2026;
int tlMonth = 12;
int tlDay = 7;
int tlCurMin = 360;
int tlStartMin = 360;
int tlEndMin = 1080;
int tlStepMin = 15;
bool tlWaypointDispatched = false;
unsigned long tlArriveMs = 0;
bool isTestSleepMode = false;
bool disableNightSleep = false;        // Cờ vô hiệu hóa chế độ ngủ đêm (Giữ bước vị trí chiều)
uint32_t relayIntervalSec = 60;        // Chu kỳ đóng ngắt Relay đo Voc/Isc (mặc định 60s)
float lastAfternoonPhi = 199.8f;      // Góc phương vị cuối buổi chiều lưu trong NVS
float lastAfternoonEps = 10.0f;        // Góc ngửa cuối buổi chiều lưu trong NVS
volatile bool m1MovingAwayFromHome = false;
volatile bool m2MovingAwayFromHome = false;

void executeTestSleepNow();
void executeTestWakeNow();
void executeResumeRealState();
void moveToAfternoonHoldPosition();
String lastHandledCmdId = "";
uint64_t lastHandledEmergencyTs = 0;

void loadLastHandledCmdId() {
  Preferences p;
  if (p.begin("cmd_store", true)) {
    lastHandledCmdId = p.getString("last_cmd_id", "");
    lastHandledEmergencyTs = p.getULong64("last_emg_ts", 0);
    p.end();
    Serial.printf(">> [NVS CMD STORE] Da khoi phuc lastHandledCmdId: '%s' | emgTs: %llu\n",
                  lastHandledCmdId.c_str(), (unsigned long long)lastHandledEmergencyTs);
  }
}

void saveLastHandledCmdId(const String &cmdId, uint64_t emgTs = 0) {
  lastHandledCmdId = cmdId;
  Preferences p;
  if (p.begin("cmd_store", false)) {
    p.putString("last_cmd_id", lastHandledCmdId);
    if (emgTs > 0) {
      lastHandledEmergencyTs = emgTs;
      p.putULong64("last_emg_ts", lastHandledEmergencyTs);
    }
    p.end();
  }
}
void parkPanels();

bool readDS3231(int &y, int &m, int &d, int &hh, int &mm, int &ss, float &tC);
OpticalData getLatestOpticalData();
void requestTelemetryPrint() { telemetryDirty = true; }

// Khai báo trước hàm điều khiển vị trí góc & Homing cả 2 trục
bool stepPositionControl(int axis, float targetDeg, uint32_t speedHz = 0);
bool homeAxisToSwitch(int axis);
bool runDualHomingToSwitches();
void runDualAutoHoming();
void runPsoOptimization();
void enterNightSleepUntil4AM();
void wakeUpAtDawn();
bool computeSolarTrackingTargets(float &targetAz, float &targetEl, float &azSun,
                                 float &elSun, float &zenithSun, float &ws,
                                 bool &isDaylight);
void checkRemoteFirebaseCommands();
void executeCloudFOTA(const String &fotaUrl, const String &targetVersion = "");
void checkSystemOtaTrigger();

// Firebase Objects (Dung chung 1 socket TLS fbdo co Khoa fbdoMutex de giam 24KB DRAM & chong tranh chap WiFi/TLS)
FirebaseData fbdo;
FirebaseAuth auth;
FirebaseConfig fbConfig;
SemaphoreHandle_t fbdoMutex = NULL;

inline void enforceFbdoShortTimeouts() {
  if (fbdo.tcpClient.client()) {
    fbdo.tcpClient.client()->setHandshakeTimeout(8); // 8s thay vi 60s mac dinh
    fbdo.tcpClient.client()->setTimeout(5);          // 5s thay vi 4000s do don vi ms/s
  }
}

bool safeUpdateNodeFbdo(const char *path, FirebaseJson *json,
                        uint32_t timeoutMs = 1500) {
  if (!fbdoMutex) {
    enforceFbdoShortTimeouts();
    return Firebase.RTDB.updateNode(&fbdo, path, json);
  }
  if (xSemaphoreTake(fbdoMutex, pdMS_TO_TICKS(timeoutMs)) != pdTRUE) {
    return false;
  }
  enforceFbdoShortTimeouts();
  bool ok = Firebase.RTDB.updateNode(&fbdo, path, json);
  xSemaphoreGive(fbdoMutex);
  return ok;
}

bool safeGetJsonStrFbdo(const char *path, String &outStr,
                         uint32_t timeoutMs = 3000) {
  if (!fbdoMutex) {
    enforceFbdoShortTimeouts();
    if (!Firebase.RTDB.getJSON(&fbdo, path)) return false;
    outStr = fbdo.jsonString();
    return true;
  }
  if (xSemaphoreTake(fbdoMutex, pdMS_TO_TICKS(timeoutMs)) != pdTRUE) {
    return false;
  }
  enforceFbdoShortTimeouts();
  bool ok = Firebase.RTDB.getJSON(&fbdo, path);
  if (ok) {
    outStr = fbdo.jsonString();
  }
  xSemaphoreGive(fbdoMutex);
  return ok;
}

bool safeSetJsonFbdo(const char *path, FirebaseJson *json,
                     uint32_t timeoutMs = 3000) {
  if (!fbdoMutex) {
    enforceFbdoShortTimeouts();
    return Firebase.RTDB.setJSON(&fbdo, path, json);
  }
  if (xSemaphoreTake(fbdoMutex, pdMS_TO_TICKS(timeoutMs)) != pdTRUE) {
    return false;
  }
  enforceFbdoShortTimeouts();
  bool ok = Firebase.RTDB.setJSON(&fbdo, path, json);
  xSemaphoreGive(fbdoMutex);
  return ok;
}

bool safeSetBoolFbdo(const char *path, bool val, uint32_t timeoutMs = 3000) {
  if (!fbdoMutex) {
    enforceFbdoShortTimeouts();
    return Firebase.RTDB.setBool(&fbdo, path, val);
  }
  if (xSemaphoreTake(fbdoMutex, pdMS_TO_TICKS(timeoutMs)) != pdTRUE) {
    return false;
  }
  enforceFbdoShortTimeouts();
  bool ok = Firebase.RTDB.setBool(&fbdo, path, val);
  xSemaphoreGive(fbdoMutex);
  return ok;
}

bool safeSetIntFbdo(const char *path, int val, uint32_t timeoutMs = 3000) {
  if (!fbdoMutex) {
    enforceFbdoShortTimeouts();
    return Firebase.RTDB.setInt(&fbdo, path, val);
  }
  if (xSemaphoreTake(fbdoMutex, pdMS_TO_TICKS(timeoutMs)) != pdTRUE) {
    return false;
  }
  enforceFbdoShortTimeouts();
  bool ok = Firebase.RTDB.setInt(&fbdo, path, val);
  xSemaphoreGive(fbdoMutex);
  return ok;
}

// Cảm biến đo công suất INA226 cho cả 2 tấm pin (Chung bus I2C SDA: GPIO 8, SCL: GPIO 9)
// Tấm xoay Tracker: 0x41 (A0 hàn VCC) | Tấm cố định: 0x40 (Mặc định A0/A1 để hở)
INA226 inaTracker(0x41, &Wire);
INA226 inaStatic(0x40, &Wire);
bool inaTrackerFound = false;
bool inaStaticFound = false;
uint8_t inaTrackerAddr = 0;
uint8_t inaStaticAddr = 0;
String i2cScanSummary = "UNSCANNED";
int i2cScanCount = 0;
int i2cErr68 = -1;
int i2cErr40 = -1;
int i2cErr41 = -1;
int i2cSdaLevelBoot = -1;
int i2cSclLevelBoot = -1;
bool rtcHardwareFound = false;
String rtcSource = "NONE";
double energyWhTracker = 0.0;
double energyWhStatic = 0.0;
float voltTrkLive = 0.0f, currTrkLive = 0.0f, pwrTrkLive = 0.0f;
float voltStaLive = 0.0f, currStaLive = 0.0f, pwrStaLive = 0.0f;
float globalShuntTrk = SHUNT_RESISTOR_OHM;
float globalShuntSta = SHUNT_RESISTOR_OHM;
unsigned long lastEnergyCalcTime = 0;
unsigned long lastEnergySaveTime = 0;
int lastRtcDay = -1;
unsigned long lastFirebasePushTime = 0;

// Thống kê 1 phút phục vụ bản ghi MinuteRecord & Hàng đợi Offline LittleFS (Mục
// 2 & Mục 9)
static double lastMinuteWhTracker = 0.0;
static double lastMinuteWhStatic = 0.0;
static float minVTrkSum = 0.0f, minITrkSum = 0.0f, minPTrkSum = 0.0f,
             minPTrkPeak = 0.0f;
static float minVStaSum = 0.0f, minIStaSum = 0.0f, minPStaSum = 0.0f,
             minPStaPeak = 0.0f;
static int minSamplesCount = 0;
static unsigned long lastMinuteRecordTime = 0;

// -------------------------------------------------------------------------
// 1. CẤU HÌNH CHÂN NGOẠI VI CHO ESP32-S3 N16R8
// -------------------------------------------------------------------------
// Trục 1: Azimuth (Góc quay phương vị)
#define M1_PUL_PIN 10 // PUL+ Driver DM556 #1 (J1 Pin 16)
#define M1_DIR_PIN 11 // DIR+ Driver DM556 #1 (J1 Pin 17)
#define M1_ENA_PIN 15 // ENA+ Driver DM556 #1 (J1 Pin 8: LOW=Enable, HIGH=Disable ngắt dòng giữ)
#define M1_HOME_SW_PIN                                                         \
  18 // Công tắc hành trình Home 1 (NO vào GPIO 18, COM vào GND - J1 Pin 11)
#define M1_ENC_A_PIN                                                           \
  6 // Pha A Encoder #1 (Dây Trắng - J1 Pin 6) -> MỚI ĐỔI (Tránh lỗi chân 14)
#define M1_ENC_B_PIN                                                           \
  7 // Pha B Encoder #1 (Dây Xanh Lá - J1 Pin 7) -> MỚI ĐỔI (Tránh lỗi chân 15)

// Trục 2: Elevation (Độ ngửa / Nâng hạ)
#define M2_PUL_PIN 12 // PUL+ Driver DM556 #2 (J1 Pin 18)
#define M2_DIR_PIN 13 // DIR+ Driver DM556 #2 (J1 Pin 19)
#define M2_ENA_PIN 14 // ENA+ Driver DM556 #2 (J1 Pin 20: LOW=Enable, HIGH=Disable ngắt dòng giữ)
#define M2_HOME_SW_PIN                                                         \
  21 // Công tắc hành trình Home 2 (NO vào GPIO 21, COM vào GND - J3 Pin 18)
#define M2_ENC_A_PIN 16 // Pha A Encoder #2 (Dây Trắng - J1 Pin 9)
#define M2_ENC_B_PIN 17 // Pha B Encoder #2 (Dây Xanh Lá - J1 Pin 10)

// I2C Bus & RTC DS3231
#define I2C_SDA_PIN 8
#define I2C_SCL_PIN 9
#define DS3231_I2C_ADDR 0x68
#define DS3231_SQW_PIN                                                         \
  47 // Chân ngắt báo thức Alarm 1 (J3 Pin 17 - Hàng bên phải, ngay trên CTHT 2)

// 4 Cảm biến quang TEMT6000 (Chân ADC1 hoàn toàn độc lập với WiFi)
#define PIN_TEMT_TOP 1 // ADC1_CH0
#define PIN_TEMT_BOT 2 // ADC1_CH1
#define PIN_TEMT_LFT 3 // ADC1_CH2
#define PIN_TEMT_RGT 4 // ADC1_CH3

#define HOME_ACTIVE_LEVEL LOW // Chân kéo INPUT_PULLUP: Chạm Home = LOW

// -------------------------------------------------------------------------
// RELAY F (KÊNH 6 TRÊN BỘ RELAY 6 KÊNH) ĐIỀU KHIỂN NGUỒN ESP32 #2 (NODE VOC/ISC)
// -------------------------------------------------------------------------
#define PIN_RELAY_ESP2_PWR 5 // GPIO 5 - Kích Relay F (Module Active LOW, dùng tiếp điểm COM-NC)
bool esp2AutoCutoffEnabled = true; // Mặc định: BẬT tự động ngắt đêm 18:01, bật sáng 04:01
bool esp2PowerOn = true;          // Trạng thái nguồn thực tế: true = CẤP NGUỒN (HIGH), false = NGẮT (LOW)
void applyEsp2Power(bool powerOn);
void updateEsp2PowerBySchedule(bool forceLog = false);

// Chiều quay cơ khí:
#define DIR_TOWARD_HOME LOW // Chiều tiến vào công tắc Home
#define DIR_AWAY_HOME HIGH  // Chiều lùi ra xa công tắc Home

// -------------------------------------------------------------------------
// 2. THAM SỐ CƠ KHÍ & ENCODER & TỐC ĐỘ (600 PPR, HỘP SỐ 3:1)
// -------------------------------------------------------------------------
const float ENCODER_PPR = 600.0f;                // 600 xung/vòng
const float COUNTS_PER_REV = 4.0f * ENCODER_PPR; // 2400 counts / vòng ngắt 4X

// Tỷ số truyền cơ khí động cơ : tải = 3 : 1
const float GEAR_RATIO = 3.0f;

// Driver DM556 thiết lập SW3=ON, SW8=ON -> 25600 xung/vòng động cơ (dòng
// đỉnh 3.2A, SW4=OFF half-current)
const float PULSES_PER_REV_MOTOR = 25600.0f;

// Số xung phát từ driver trên 1 độ quay của tấm pin (Tấm quay 360° = Động cơ
// quay 3 vòng = 76800 xung)
const float PULSES_PER_DEG_PANEL =
    (PULSES_PER_REV_MOTOR * GEAR_RATIO) / 360.0f; // 213.333 xung / độ tấm

// Tham số vị trí lắp đặt Encoder (ĐÍNH CHÍNH QUAN TRỌNG: Mặc định UNKNOWN cho
// tới khi chạy Bench B2)
enum EncoderLocation {
  ENCODER_LOC_UNKNOWN = 0, // Chưa xác nhận bằng Bench B2 (Tạm tính theo
                           // ENCODER_ON_LOAD: 0.15°/count)
  ENCODER_ON_LOAD = 1, // ĐÃ CHỐT: Encoder 1:1 trên trục tải (trục tấm): 2400
                       // count/vòng tấm = 0.15°/count, 32 xung/count
  ENCODER_ON_MOTOR = 2 // ĐÃ CHỐT: Encoder trên trục động cơ (trước hộp số 3:1):
                       // 2400 count/vòng motor = 0.05°/count tấm
};

EncoderLocation encoderLocation =
    ENCODER_LOC_UNKNOWN; // Cần Bench B2 để chốt giá trị

// Độ phân giải góc tấm tính theo vị trí Encoder (Đọc động từ ParamRegistry)
inline float getDegPerCount() {
  int encLoc = ParamRegistry.getInt("ENCODER_ON_LOAD", (int)encoderLocation);
  float ppr = ParamRegistry.get("ENCODER_PPR_AZ", 600.0f);
  float gearRatio = ParamRegistry.get("GEAR_RATIO_AZ", 3.0f);
  float cpr = 4.0f * ppr;
  if (encLoc == ENCODER_ON_MOTOR) {
    return (360.0f / cpr) / gearRatio; // 0.05°/count nếu gắn trục motor
  }
  // Mặc định hoặc ENCODER_ON_LOAD: Gắn trên trục tấm pin (tải): 360° / 2400 =
  // 0.15°/count
  return 360.0f / cpr; // 0.15°/count (KHÔNG chia tỉ số truyền!)
}

// Số xung phát tương ứng 1 count encoder (Đọc động từ ParamRegistry)
inline float getPulsesPerCount() {
  int encLoc = ParamRegistry.getInt("ENCODER_ON_LOAD", (int)encoderLocation);
  float ppr = ParamRegistry.get("ENCODER_PPR_AZ", 600.0f);
  float pulsesPerRev = ParamRegistry.get("E_PULSES_PER_REV_AZ", 25600.0f);
  float gearRatio = ParamRegistry.get("GEAR_RATIO_AZ", 3.0f);
  float cpr = 4.0f * ppr;
  if (encLoc == ENCODER_ON_MOTOR) {
    return pulsesPerRev / cpr; // 25600 / 2400 = 10.667 xung/count
  }
  return (pulsesPerRev * gearRatio) / cpr; // 76800 / 2400 = 32.0 xung/count
}

// =========================================================================
// ĐỘNG HỌC VÍT ME BƯỚC 8MM TRỤC 2 (Tỉ số 1:3, DM556 = 25600 xung/vòng, Encoder 600 PPR 4X đồng trục vít me)
// =========================================================================
// Quy ước tiltSignedDeg: +55.0° = nghiêng 55° về phía sáng (tại CTHT 2, Cnt = 0)
//                         0.0° = nằm ngang phẳng (Zenith, Cnt = 40629)
//                        -15.0° = nghiêng 15° về phía chiều (Cuối hành trình an toàn, Cnt = 57620)
static const float EL_DM556_PULSES_PER_REV = 25600.0f; // ON 1, 3, 8 trên DM556 Trục 2: 2.7A Peak, 25600 xung/vòng -> 32.0 xung/count
static const float EL_GEAR_RATIO = 3.0f;
static const float EL_ENCODER_CPR = 2400.0f;
static const int32_t EL_SCREW_MAX_COUNTS = 57620;
static const int32_t EL_SCREW_ZENITH_COUNTS = 40629;
static const int32_t EL_SCREW_COUNTS[5] = { 0, 18690, 40629, 49125, 57620 };
static const float   EL_SCREW_TILTS[5]  = { 55.0f, 27.5f, 0.0f, -7.5f, -15.0f };
static const float    EL_MIN_SAFE_TILT_DEG     = -14.5f;
static const float    EL_MAX_SAFE_TILT_DEG     =  54.5f;
static const uint32_t EL_TRACK_BASE_SPEED_HZ   = 32000;
static const uint32_t EL_TRACK_MIN_SPEED_HZ    = 22000;
static const uint32_t EL_TRACK_MAX_SPEED_HZ    = 36000;
static const uint32_t EL_TRACK_ACCEL_HZ_S      = 40000;
static const uint32_t EL_HOME_FAST_SPEED_HZ      = 28000;
static const uint32_t EL_HOME_SOFT_APPROACH_HZ   = 10000;
static const uint32_t EL_HOME_RETRACT_SPEED_HZ   = 32000;
static const uint32_t EL_HOME_MED_SPEED_HZ     = 8000;
static const uint32_t EL_HOME_CREEP_SPEED_HZ   = 2400;
static const uint32_t EL_HOME_ACCEL_HZ_S       = 40000;
static const uint32_t EL_STALL_RETRY_SPEED_HZ  = 22000;
static const uint32_t EL_JOG_SPEED_HZ          = 28000;

inline float getPulsesPerCountEl() {
  return (EL_DM556_PULSES_PER_REV * EL_GEAR_RATIO) / EL_ENCODER_CPR; // 76800 / 2400 = 32.0 xung/count
}

inline float count2ToTiltSignedDeg(int32_t rawCnt) {
  float c = (float)abs(rawCnt);
  if (c <= (float)EL_SCREW_COUNTS[0]) return EL_SCREW_TILTS[0];
  if (c >= (float)EL_SCREW_COUNTS[4]) return EL_SCREW_TILTS[4];
  for (int i = 0; i < 4; i++) {
    float c0 = (float)EL_SCREW_COUNTS[i];
    float c1 = (float)EL_SCREW_COUNTS[i + 1];
    if (c <= c1) {
      float t = (c - c0) / (c1 - c0);
      return EL_SCREW_TILTS[i] + t * (EL_SCREW_TILTS[i + 1] - EL_SCREW_TILTS[i]);
    }
  }
  return 0.0f;
}

inline int32_t tiltSignedDegToCount2(float tiltDeg) {
  if (tiltDeg >= EL_SCREW_TILTS[0]) return EL_SCREW_COUNTS[0];
  if (tiltDeg <= EL_SCREW_TILTS[4]) return EL_SCREW_COUNTS[4];
  for (int i = 0; i < 4; i++) {
    float a0 = EL_SCREW_TILTS[i];
    float a1 = EL_SCREW_TILTS[i + 1];
    if (tiltDeg >= a1) {
      float t = (tiltDeg - a0) / (a1 - a0);
      return (int32_t)lroundf((float)EL_SCREW_COUNTS[i] + t * (float)(EL_SCREW_COUNTS[i + 1] - EL_SCREW_COUNTS[i]));
    }
  }
  return EL_SCREW_ZENITH_COUNTS;
}

const float DEG_PER_COUNT = 360.0f / COUNTS_PER_REV; // 0.15° / count danh định

// Forward declarations
bool isHome1Triggered();
bool isHome2Triggered();
int32_t getEncoderCount2();
float getAngleDeg1();
float getAngleDeg2();
float getAxis2TiltSignedDeg();
float getElevationEpsilon();
float getCompassAzimuth();
inline float getAzMaxSoftLimitDeg();
inline float getElMinSoftLimitDeg();
inline float getElMaxSoftLimitDeg();

// Hằng số hình học lắp đặt & La bàn địa lý (Đọc động từ ParamRegistry,
// UNVERIFIED)
inline float getGHomeAzDeg() { return ParamRegistry.get("G_AZ_HOME", 180.0f); }
inline float getHOffsetAzDeg() {
  return ParamRegistry.get("H_AZ_OFFSET", 0.0f);
}
inline float getJHomeElDeg() { return ParamRegistry.get("J_EL_HOME", 90.0f); }

// Góc ngửa epsilon khi giàn pin nằm ngang hướng thẳng thiên đỉnh (Zenith)
// Bằng góc mặc định trục 2 mà người dùng đã cài (hoặc đọc động từ ParamRegistry
// J_EL_ZENITH)
extern float defaultDeg2;
inline float getElevationZenith() {
  float zenParam = ParamRegistry.get("J_EL_ZENITH", 0.0f);
  if (zenParam >= 15.0f && zenParam <= 75.0f) {
    return zenParam;
  }
  float defAway = fabs(defaultDeg2);
  if (defAway >= 15.0f && defAway <= 75.0f) {
    return getJHomeElDeg() - defAway;
  }
  return 50.0f; // Mặc định ở giữa hành trình [10°, 90°]
}
#ifdef CFG_G_AZ_HOME_SW_DEG
#undef CFG_G_AZ_HOME_SW_DEG
#endif
#define CFG_G_AZ_HOME_SW_DEG (getGHomeAzDeg())

#ifdef CFG_H_AZ_OFFSET_DEG
#undef CFG_H_AZ_OFFSET_DEG
#endif
#define CFG_H_AZ_OFFSET_DEG (getHOffsetAzDeg())

#ifdef CFG_J_EL_HOME_SW_DEG
#undef CFG_J_EL_HOME_SW_DEG
#endif
#define CFG_J_EL_HOME_SW_DEG (getJHomeElDeg())

// Giới hạn mềm an toàn bảo vệ cơ học (Đọc động từ ParamRegistry, UNVERIFIED)
inline float getAzMaxSoftLimitDeg() {
  return ParamRegistry.get("SOFT_MAX_AZ", 200.0f);
}
inline float getElMinSoftLimitDeg() {
  return ParamRegistry.get("L_EL_MIN_SOFT", 30.0f);
}
inline float getElMaxSoftLimitDeg() {
  return ParamRegistry.get("SOFT_MAX_EL", 90.0f);
} // ε tại switch = 90°

#ifdef CFG_I_AZ_MAX_SOFT_LIMIT_DEG
#undef CFG_I_AZ_MAX_SOFT_LIMIT_DEG
#endif
#define CFG_I_AZ_MAX_SOFT_LIMIT_DEG (getAzMaxSoftLimitDeg())

#ifdef CFG_L_EL_MIN_SOFT_LIMIT_DEG
#undef CFG_L_EL_MIN_SOFT_LIMIT_DEG
#endif
#define CFG_L_EL_MIN_SOFT_LIMIT_DEG (getElMinSoftLimitDeg())

#ifdef CFG_J_EL_MAX_SOFT_LIMIT_DEG
#undef CFG_J_EL_MAX_SOFT_LIMIT_DEG
#endif
#define CFG_J_EL_MAX_SOFT_LIMIT_DEG (getElMaxSoftLimitDeg())

// Kiểm tra giới hạn mềm & công tắc trong tầng điều khiển (A8)
inline bool checkMotionAllowed(int axis, int dir) {
  if (axis == 1) {
    if (dir < 0)
      return !isHome1Triggered(); // Hướng về Home
    if (dir > 0)
      return (getAngleDeg1() < getAzMaxSoftLimitDeg()); // Hướng ra xa Home
  } else if (axis == 2) {
#if MANUAL_SERIAL_TEST_MODE
    if (dir < 0)
      return !isHome2Triggered();
    return true;
#else
    if (dir < 0)
      return !isHome2Triggered(); // Chạy về CTHT 2 (+60° sáng)
    if (dir > 0)
      return (abs(getEncoderCount2()) < EL_SCREW_MAX_COUNTS); // Chạy ra xa tới giới hạn vít me (-30° chiều)
#endif
  }
  return true;
}

// Spinlock bảo vệ truy cập atomic cho bộ đếm Encoder (A2)
static portMUX_TYPE encMux = portMUX_INITIALIZER_UNLOCKED;

volatile int32_t encoderCount1 = 0;
volatile int32_t hwEncoderCount1 = 0;
volatile int32_t encoderCount2 = 0;
volatile uint32_t rawEdges1A =
    0; // Đếm cạnh xung riêng biệt Pha A Trục 1 (GPIO 6)
volatile uint32_t rawEdges1B =
    0; // Đếm cạnh xung riêng biệt Pha B Trục 1 (GPIO 7)
volatile uint32_t rawEdges2A =
    0; // Đếm cạnh xung riêng biệt Pha A Trục 2 (GPIO 16)
volatile uint32_t rawEdges2B =
    0; // Đếm cạnh xung riêng biệt Pha B Trục 2 (GPIO 17)
bool rawEncStream =
    false; // Cờ bật/tắt in mức logic & so sánh song song mỗi 200ms
bool rawEdgesAttached = false; // Cờ quản lý gắn ngắt cạnh rawEdges (A11)

// Bộ đếm phần mềm 4X (Lookup Table 16 phần tử - phương pháp cũ đã chạy chuẩn)
DRAM_ATTR static const int8_t ENC_STATES[16] = {0,  -1, 1, 0, 1, 0, 0,  -1,
                                                -1, 0,  0, 1, 0, 1, -1, 0};
volatile int32_t swEncoderCount1 = 0;
volatile int32_t swEncoderCount2 = 0;
volatile uint8_t swOldState1 = 0;
volatile uint8_t swOldState2 = 0;

bool invertEncoderDir1 = false;
bool invertEncoderDir2 = false;

void IRAM_ATTR isrEnc1A() {
  rawEdges1A++;
  uint8_t s = (digitalRead(M1_ENC_A_PIN) << 1) | digitalRead(M1_ENC_B_PIN);
  swOldState1 = ((swOldState1 << 2) | s) & 0x0F;
  int8_t diff = ENC_STATES[swOldState1];
  if (invertEncoderDir1)
    diff = -diff;
  swEncoderCount1 += diff;
}

void IRAM_ATTR isrEnc1B() {
  rawEdges1B++;
  uint8_t s = (digitalRead(M1_ENC_A_PIN) << 1) | digitalRead(M1_ENC_B_PIN);
  swOldState1 = ((swOldState1 << 2) | s) & 0x0F;
  int8_t diff = ENC_STATES[swOldState1];
  if (invertEncoderDir1)
    diff = -diff;
  swEncoderCount1 += diff;
}

void IRAM_ATTR isrEnc2A() {
  rawEdges2A++;
  uint8_t s = (digitalRead(M2_ENC_A_PIN) << 1) | digitalRead(M2_ENC_B_PIN);
  swOldState2 = ((swOldState2 << 2) | s) & 0x0F;
  int8_t diff = ENC_STATES[swOldState2];
  if (invertEncoderDir2)
    diff = -diff;
  swEncoderCount2 += diff;
}

void IRAM_ATTR isrEnc2B() {
  rawEdges2B++;
  uint8_t s = (digitalRead(M2_ENC_A_PIN) << 1) | digitalRead(M2_ENC_B_PIN);
  swOldState2 = ((swOldState2 << 2) | s) & 0x0F;
  int8_t diff = ENC_STATES[swOldState2];
  if (invertEncoderDir2)
    diff = -diff;
  swEncoderCount2 += diff;
}

bool liveEncoderMonitor =
    false; // Chế độ Live Monitor hiển thị từng cạnh xung ngay lập tức (phím V)

// Quản lý ngắt đếm cạnh thô rawEdges (A11: Chỉ bật khi Bench/debug, tiết kiệm
// CPU)
void enableRawEdgeInterrupts() {
  if (!rawEdgesAttached) {
    attachInterrupt(digitalPinToInterrupt(M1_ENC_A_PIN), isrEnc1A, CHANGE);
    attachInterrupt(digitalPinToInterrupt(M1_ENC_B_PIN), isrEnc1B, CHANGE);
    attachInterrupt(digitalPinToInterrupt(M2_ENC_A_PIN), isrEnc2A, CHANGE);
    attachInterrupt(digitalPinToInterrupt(M2_ENC_B_PIN), isrEnc2B, CHANGE);
    rawEdgesAttached = true;
  }
}

void disableRawEdgeInterrupts() {
  if (rawEdgesAttached) {
    detachInterrupt(digitalPinToInterrupt(M1_ENC_A_PIN));
    detachInterrupt(digitalPinToInterrupt(M1_ENC_B_PIN));
    detachInterrupt(digitalPinToInterrupt(M2_ENC_A_PIN));
    detachInterrupt(digitalPinToInterrupt(M2_ENC_B_PIN));
    rawEdgesAttached = false;
  }
}

// Biến đo độ lặp lại Homing (A9: repeatability metric)
int32_t lastHomeTouchCount1 = 0;
int32_t lastHomeTouchCount2 = 0;

// Trạng thái kiểm chuẩn Homing khi khởi động (A3: Boot -> UNCALIBRATED ->
// Homing)
bool homedAz = false;
bool homedEl = false;
bool systemHomed = false;
bool homingFault = false;
bool stallFaultM1 = false;
uint8_t m1StallRetryCount = 0;
bool m1StallRetryPending = false;
unsigned long m1StallRetryAtMs = 0;
float m1LastTargetAzDeg = 0.0f;
static const uint32_t AZ_STALL_RETRY_SPEED_HZ = 1000;
bool stallFaultM2 = false;
uint8_t m2StallRetryCount = 0;
bool m2StallRetryPending = false;
unsigned long m2StallRetryAtMs = 0;
float m2LastTargetTiltDeg = 0.0f;

// Do sai so vi tri Homing lan cham 1 (Yeu cau 5)
float homeErrorDeg1 = 0.0f;
float homeErrorDeg2 = 0.0f;
uint32_t homeGlitchCount1 = 0;
uint32_t homeGlitchCount2 = 0;

// Theo doi so lan Homing va ly do trong ngay (Yeu cau 2)
uint32_t dailyHomingCount = 0;
char lastHomingReason[24] = "boot";
int lastHomingDay = -1;

void recordHomingEvent(const char* reason) {
  int curY = 0, curM = 0, curD = 0, curH = 0, curMin = 0, curS = 0;
  float curT = 0.0f;
  if (readDS3231(curY, curM, curD, curH, curMin, curS, curT)) {
    if (lastHomingDay != curD) {
      lastHomingDay = curD;
      dailyHomingCount = 0;
    }
  }
  dailyHomingCount++;
  if (reason) {
    strncpy(lastHomingReason, reason, sizeof(lastHomingReason) - 1);
    lastHomingReason[sizeof(lastHomingReason) - 1] = '\0';
  }
  Serial.printf(">> [HOMING EVENT] Ly do: %s | So lan homing trong ngay: %lu\n",
                lastHomingReason, (unsigned long)dailyHomingCount);
}

// Tốc độ (Hz = steps/s) và Gia tốc (steps/s^2) phần cứng FastAccelStepper (Mặc
// định êm ái, an toàn, mô-men xoắn cao)
uint32_t manualSpeedHz =
    1000; // Tốc độ chạy tay Trục 1 (Hz) - mô-men xoắn cao, chạy đầm, êm
uint32_t autoSpeedHz = 1000; // Tốc độ bám / Homing tự động Trục 1 (Hz)
uint32_t stepperAccel = 1500; // Gia tốc Trục 1 (steps/s^2) - tạo dốc êm ái, không giật cục
int stepsPerPress =
    400; // Số bước mỗi lần bấm phím A/D (400 bước vừa phải như code 1 motor cũ)
uint32_t manualSpeedHz1 = 1000, manualSpeedHz2 = EL_HOME_FAST_SPEED_HZ;
uint32_t stepperAccel1 = 1500, stepperAccel2 = EL_HOME_ACCEL_HZ_S;
int stepsPerPress1 = 400, stepsPerPress2 = 25600;

// Thông số Homing 2 giai đoạn (Two-Stage Precision Homing: Fast -> Retract ->
// Creep)
const uint32_t HOME_FAST_SPEED_HZ =
    900; // Giai đoạn 1: Tiếp cận chắc chắn, mô-men cao (Hz)
const uint32_t HOME_CREEP_SPEED_HZ =
    200; // Giai đoạn 3: Rà chậm tiếp xúc chính xác (Hz, sai số <= 1 bước)
const int32_t HOME_RETRACT_STEPS =
    300; // Giai đoạn 2: Lùi nhả switch (~1.5 vòng vi bước)

// Cấu hình khung giờ ngủ đêm và thức dậy (22:00 tối đến 04:00 sáng)
const int NIGHT_SLEEP_START_HOUR =
    18; // 18:00 (6:00 PM) - Cài đặt ngủ lúc 18h tối (6h tối)
const int NIGHT_SLEEP_END_HOUR = 4; // 04:00 (4:00 AM)

// -------------------------------------------------------------------------
// 3. VỊ TRÍ MẶC ĐỊNH M1 VÀ M2 (LƯU VĨNH VIỄN TRONG FLASH NVS)
// -------------------------------------------------------------------------
const int32_t INIT_DEFAULT_COUNTS_1 = 600;
const float INIT_DEFAULT_DEG_1 =
    90.0f; // 600 counts * 0.15° = 90.0° góc giàn pin (khi Encoder ở tải)

const int32_t INIT_DEFAULT_COUNTS_2 = -389;
const float INIT_DEFAULT_DEG_2 =
    -58.35f; // -389 counts * 0.15° = -58.35° góc giàn pin (khi Encoder ở tải)

int32_t defaultCount1 = INIT_DEFAULT_COUNTS_1;
float defaultDeg1 = INIT_DEFAULT_DEG_1;
bool hasDefault1 = true;

int32_t defaultCount2 = INIT_DEFAULT_COUNTS_2;
float defaultDeg2 = INIT_DEFAULT_DEG_2;
bool hasDefault2 = true;

enum MotorState {
  STATE_IDLE = 0,
  STATE_MANUAL_TOWARD_HOME,
  STATE_MANUAL_AWAY_HOME,
  STATE_AUTO_HOMING,
  STATE_AUTO_SEEK_DEFAULT
};

MotorState stateM1 = STATE_IDLE;
MotorState stateM2 = STATE_IDLE;
int activeAxis = 1;
// Chế độ nguồn bám mặt trời (TrackSource)
enum TrackSourceMode {
  TRACK_SRC_OFF = 0,
  TRACK_SRC_EPHEMERIS =
      1,                // Chỉ thiên văn NOAA Feedforward thuần (EPHEMERIS_ONLY)
  TRACK_SRC_SENSOR = 2, // Chỉ cảm biến quang TEMT6000 (SENSOR_ONLY)
  TRACK_SRC_HYBRID =
      3 // Hợp nhất Hybrid: NOAA Feedforward + TEMT6000 Optical Feedback
};
TrackSourceMode currentTrackSource = TRACK_SRC_OFF;

// Máy trạng thái hữu hạn FSM vận hành hệ thống (Mục 6)
enum SystemFsmState {
  FSM_STATE_IDLE = 0,
  FSM_STATE_HOMING = 1,
  FSM_STATE_SEEK_DEF = 2,
  FSM_STATE_TRACKING = 3,
  FSM_STATE_MOVING = 4,
  FSM_STATE_PARK = 5,
  FSM_STATE_PREP_SLEEP = 6,
  FSM_STATE_LIGHT_SLEEP = 7,
  FSM_STATE_DAWN_POLL = 8,
  FSM_STATE_FAULT = 9
};
SystemFsmState systemFsmState = FSM_STATE_IDLE;

// Trạng thái chu kỳ điều chỉnh và giữ bước 15 phút (Hybrid Tracking Hold)
enum TrackCyclePhase {
  TRACK_CYCLE_ADJUSTING = 0, // Đang tính toán và quay đón góc mục tiêu
  TRACK_CYCLE_HOLD = 1 // Đã cân bằng ổn định -> đứng im giữ bước trong 15 phút
};
TrackCyclePhase trackCyclePhase = TRACK_CYCLE_ADJUSTING;
unsigned long trackHoldStartTimeMs = 0;
float holdTargetAzDeg = 0.0f;
float holdTargetElTiltDeg = 0.0f;
unsigned long holdDriftDetectStartMs = 0;
int32_t holdHwEnc1Baseline = 0;
bool holdHwEnc1Valid = false;
int32_t lastAzWindCounts = 0;
float lastAzWindDeg = 0.0f;
bool isMaxAzimuthReached = false;

// Lưu mục tiêu bám thời gian thực để gửi Telemetry lên Dashboard
float liveSunAzimuth = 180.0f;
float liveSunElevation = 0.0f;
float liveTargetPhi = 0.0f;
float liveTargetEpsilon = 90.0f;

// Trạng thái Bám quang tự động (Optical Tracking) & Lọc tín hiệu
bool autoOpticalTracking = false;
unsigned long lastOpticalTrackTime = 0;
const float OPTICAL_NORM_DEADBAND =
    0.05f; // Vùng chết chuẩn hóa: sai số <= 5% (0.05) coi như đã cân bằng hoàn
           // hảo
const float OPTICAL_FINE_THRESHOLD =
    0.15f; // Ngưỡng gần đều: sai số > 15% chạy liên tục cả 2 động cơ, 5%..15%
           // nhích vi chỉnh
const int OPTICAL_NIGHT_THRESHOLD =
    50; // Ngưỡng trời tối (dưới 50 ADC counts -> dừng quay tiết kiệm điện)
const float EMA_ALPHA =
    0.25f; // Hệ số lọc số mũ EMA (0.25: mượt mà, triệt tiêu 100% rung 1-count)

// Biến lưu trạng thái trước đó để kiểm tra thay đổi
int32_t prevCount1 = -999999, prevCount2 = -999999;
bool prevHome1 = false, prevHome2 = false;
MotorState prevState1 = (MotorState)-1, prevState2 = (MotorState)-1;
int prevActiveAxis = -1;
unsigned long lastPrintTime = 0;

// -------------------------------------------------------------------------
// 4. BỘ ĐẾM XUNG PHẦN CỨNG PCNT (ESP32-S3 SILICON 4X QUADRATURE DECODER)
// -------------------------------------------------------------------------
// Thay thế ngắt GPIO ISR mềm: Đếm 100% bằng phần cứng silicon PCNT trên
// ESP32-S3. Tích hợp Hardware Glitch Filter (200 chu kỳ APB = 2.5us) triệt tiêu
// hoàn toàn nhiễu DM556!
static int16_t lastPcntVal1 = 0;
static int16_t lastPcntVal2 = 0;

void initPcntEncoder(pcnt_unit_t unit, int pinA, int pinB) {
  pcnt_config_t pcnt_config_a = {
      .pulse_gpio_num = pinA,
      .ctrl_gpio_num = pinB,
      .lctrl_mode = PCNT_MODE_REVERSE,
      .hctrl_mode = PCNT_MODE_KEEP,
      .pos_mode = PCNT_COUNT_DEC,
      .neg_mode = PCNT_COUNT_INC,
      .counter_h_lim = 32000,
      .counter_l_lim = -32000,
      .unit = unit,
      .channel = PCNT_CHANNEL_0,
  };
  pcnt_unit_config(&pcnt_config_a);

  pcnt_config_t pcnt_config_b = {
      .pulse_gpio_num = pinB,
      .ctrl_gpio_num = pinA,
      .lctrl_mode = PCNT_MODE_REVERSE,
      .hctrl_mode = PCNT_MODE_KEEP,
      .pos_mode = PCNT_COUNT_INC,
      .neg_mode = PCNT_COUNT_DEC,
      .counter_h_lim = 32000,
      .counter_l_lim = -32000,
      .unit = unit,
      .channel = PCNT_CHANNEL_1,
  };
  pcnt_unit_config(&pcnt_config_b);

  // Bộ lọc phần cứng Glitch Filter (80 chu kỳ clock APB 80MHz = 1000 ns = 1.0
  // micro-giây) Nhỏ hơn 1/10 độ rộng xung nhỏ nhất của Encoder ở tốc độ tối đa
  pcnt_set_filter_value(unit, 80);
  pcnt_filter_enable(unit);

  pcnt_counter_pause(unit);
  pcnt_counter_clear(unit);
  pcnt_counter_resume(unit);
}

// -------------------------------------------------------------------------
// ĐỘC QUYỀN CẬP NHẬT ENCODER TẠI CORE 1 (A2)
// Chỉ 1 nơi duy nhất được quyền gọi pcnt_get_counter_value(...) và cập nhật
// count. Chu kỳ gọi: trong loop() (Core 1) >= 500 Hz (thời gian chu kỳ <= 2ms).
// -------------------------------------------------------------------------
void updateHardwareEncoders() {
  int16_t hw1 = 0;
  int16_t hw2 = 0;
  pcnt_get_counter_value(PCNT_UNIT_0, &hw1);
  pcnt_get_counter_value(PCNT_UNIT_1, &hw2);

  // Trục 1: tạm chạy Open-Loop từ vi bước FastAccelStepper, đọc song song Encoder 1 vào hwEncoderCount1 để chẩn đoán
  int32_t calcCount1 = 0;
  if (stepper1) {
    calcCount1 = (int32_t)(stepper1->getCurrentPosition() / 32);
  }

  portENTER_CRITICAL(&encMux);
  encoderCount1 = calcCount1;
  int16_t diff1 = hw1 - lastPcntVal1;
  lastPcntVal1 = hw1;
  if (invertEncoderDir1)
    diff1 = -diff1;
  hwEncoderCount1 += diff1;

  int16_t diff2 = hw2 - lastPcntVal2;
  lastPcntVal2 = hw2;
  if (invertEncoderDir2)
    diff2 = -diff2;
  encoderCount2 += diff2;
  portEXIT_CRITICAL(&encMux);

  // Chống tràn bộ đếm phần cứng 16-bit PCNT_UNIT_0 (+/- 32000) cho Encoder 1 đo song song
  if (abs(hw1) >= 10000) {
    pcnt_counter_pause(PCNT_UNIT_0);
    int16_t hw1_final = 0;
    pcnt_get_counter_value(PCNT_UNIT_0, &hw1_final);
    pcnt_counter_clear(PCNT_UNIT_0);
    pcnt_counter_resume(PCNT_UNIT_0);
    int16_t extra1 = hw1_final - hw1;
    if (invertEncoderDir1)
      extra1 = -extra1;
    portENTER_CRITICAL(&encMux);
    hwEncoderCount1 += extra1;
    lastPcntVal1 = 0;
    portEXIT_CRITICAL(&encMux);
  }

  // Chống tràn bộ đếm phần cứng 16-bit PCNT_UNIT_1 (+/- 32000) khi quay vít me nhiều vòng
  if (abs(hw2) >= 10000) {
    pcnt_counter_pause(PCNT_UNIT_1);
    int16_t hw2_final = 0;
    pcnt_get_counter_value(PCNT_UNIT_1, &hw2_final);
    pcnt_counter_clear(PCNT_UNIT_1);
    pcnt_counter_resume(PCNT_UNIT_1);
    int16_t extra2 = hw2_final - hw2;
    if (invertEncoderDir2)
      extra2 = -extra2;
    portENTER_CRITICAL(&encMux);
    encoderCount2 += extra2;
    lastPcntVal2 = 0;
    portEXIT_CRITICAL(&encMux);
  }
}

// Đọc atomic bản sao chốt của Encoder từ bất kỳ Core / Task nào (A2, O(1) an toàn tuyệt đối)
int32_t getEncoderCount1() {
  portENTER_CRITICAL(&encMux);
  int32_t val = encoderCount1;
  portEXIT_CRITICAL(&encMux);
  return val;
}

int32_t getHwEncoderCount1() {
  portENTER_CRITICAL(&encMux);
  int32_t val = hwEncoderCount1;
  portEXIT_CRITICAL(&encMux);
  return val;
}

int32_t getEncoderCount2() {
  portENTER_CRITICAL(&encMux);
  int32_t val = encoderCount2;
  portEXIT_CRITICAL(&encMux);
  return val;
}

void resetEncoder1(int32_t val = 0) {
  pcnt_counter_pause(PCNT_UNIT_0);
  pcnt_counter_clear(PCNT_UNIT_0);
  portENTER_CRITICAL(&encMux);
  lastPcntVal1 = 0;
  encoderCount1 = val;
  hwEncoderCount1 = val;
  swEncoderCount1 = val;
  swOldState1 = (digitalRead(M1_ENC_A_PIN) << 1) | digitalRead(M1_ENC_B_PIN);
  portEXIT_CRITICAL(&encMux);
  pcnt_counter_resume(PCNT_UNIT_0);
}

void resetEncoder2(int32_t val = 0) {
  pcnt_counter_pause(PCNT_UNIT_1);
  pcnt_counter_clear(PCNT_UNIT_1);
  portENTER_CRITICAL(&encMux);
  lastPcntVal2 = 0;
  encoderCount2 = val;
  swEncoderCount2 = val;
  swOldState2 = (digitalRead(M2_ENC_A_PIN) << 1) | digitalRead(M2_ENC_B_PIN);
  portEXIT_CRITICAL(&encMux);
  pcnt_counter_resume(PCNT_UNIT_1);
}

// Hàm trả về góc thực tế của GIÀN PIN (Đọc theo tham số encoderLocation, KHÔNG
// chia 3 nếu ở tải!)
float getAngleDeg1() { return (float)getEncoderCount1() * getDegPerCount(); }
float getAngleDeg2() { return (float)getEncoderCount2() * getDegPerCount(); }

// Hàm trả về góc trên TRỤC ĐỘNG CƠ phục vụ chẩn đoán
float getMotorAngleDeg1() {
  if (encoderLocation == ENCODER_ON_LOAD)
    return (float)getEncoderCount1() * getDegPerCount() * GEAR_RATIO;
  return (float)getEncoderCount1() * DEG_PER_COUNT;
}
float getMotorAngleDeg2() {
  if (encoderLocation == ENCODER_ON_LOAD)
    return (float)getEncoderCount2() * getDegPerCount() * GEAR_RATIO;
  return (float)getEncoderCount2() * DEG_PER_COUNT;
}

// Góc La bàn địa lý Azimuth (tính từ Bắc = 0° theo chiều KĐH: Bắc 0°, Đông 90°,
// Nam 180°, Tây 270°) Switch Home 1 đặt tại Chính Nam (180.0°). Quay ra xa Home
// theo chiều ngược KĐH về phía Đông (90.0°).
// - Sáng (Sun Az <= 180°): Mặt trước pin đón nắng Đông -> Nam: Heading = 180.0°
// - phi.
// - Chiều (Sun Az > 180°): Trục 1 quay Đông Bắc, Trục 2 ngửa sau đón Tây:
// Heading = 360.0° - phi.
float getCompassAzimuth() {
  float phi = getAngleDeg1();
  float az = (liveSunAzimuth > 180.0f)
                 ? (360.0f - phi)
                 : (CFG_G_AZ_HOME_SW_DEG + CFG_H_AZ_OFFSET_DEG - phi);
  while (az < 0.0f)
    az += 360.0f;
  while (az >= 360.0f)
    az -= 360.0f;
  return az;
}

// Góc nghiêng có dấu của tấm pin Trục 2 theo vít me bước 8:
//   +60.0° = nghiêng 60° về phía sáng (CTHT 2, Cnt = 0)
//     0.0° = nằm ngang phẳng (Zenith, Cnt = 44349)
//   -30.0° = nghiêng 30° về phía chiều (Giới hạn cuối, Cnt = 66174)
float getAxis2TiltSignedDeg() {
  return count2ToTiltSignedDeg(getEncoderCount2());
}

// Góc nâng thực tế của giàn pin (Elevation/Epsilon: 0° = dựng đứng, 90° = nằm ngang Zenith)
float getElevationEpsilon() {
  return 90.0f - fabs(getAxis2TiltSignedDeg());
}

// -------------------------------------------------------------------------
// 5. BỘ LỌC DEBOUNCE CHỐNG DỘI TIẾP ĐIỂM & CHỐNG NHIỄU XUNG BĂM DM556
// -------------------------------------------------------------------------
static portMUX_TYPE homeMux = portMUX_INITIALIZER_UNLOCKED;
volatile uint32_t home2FallEdges = 0;

void IRAM_ATTR isrHome2Falling() {
  home2FallEdges++;
}

bool isHome1Triggered() {
  // Bộ lọc xung băm EMI công nghiệp: Đọc 30 mẫu liên tiếp cách nhau 500us (15ms)
  // Xung nhiễu DM556 hoặc tiếp điểm rung ngắn < 15ms bị loại bỏ 100%
  if (digitalRead(M1_HOME_SW_PIN) != HOME_ACTIVE_LEVEL)
    return false;
  for (int i = 0; i < 30; i++) {
    esp_rom_delay_us(500);
    if (digitalRead(M1_HOME_SW_PIN) != HOME_ACTIVE_LEVEL)
      return false;
  }
  return true;
}

int readHome2LowCount(int samples = 16, int stepUs = 100) {
  int lowCount = 0;
  for (int i = 0; i < samples; i++) {
    if (digitalRead(M2_HOME_SW_PIN) == HOME_ACTIVE_LEVEL)
      lowCount++;
    if (i + 1 < samples)
      esp_rom_delay_us(stepUs);
  }
  return lowCount;
}

bool isHome2Triggered() {
  // CTHT 2 (Trục 2 Vít me): Kiểm tra nhanh 3 mẫu (cách 30us) tránh trả sai ngay ở mẫu đầu tiên nếu dính gai EMI HIGH,
  // sau đó lọc đa số 16 mẫu x 100us (>= 11/16 mẫu LOW ~ 1.5ms) chịu được rung tiếp điểm & gai nhiễu DM556.
  int quickLow = 0;
  for (int i = 0; i < 3; i++) {
    if (digitalRead(M2_HOME_SW_PIN) == HOME_ACTIVE_LEVEL)
      quickLow++;
    if (i < 2)
      esp_rom_delay_us(30);
  }
  if (quickLow == 0)
    return false;
  return (readHome2LowCount(16, 100) >= 11);
}

// Đọc trực tiếp không trễ (phục vụ ngắt khẩn cấp hoặc rà chính xác)
bool isHome1Raw() { return (digitalRead(M1_HOME_SW_PIN) == HOME_ACTIVE_LEVEL); }
bool isHome2Raw() { return (digitalRead(M2_HOME_SW_PIN) == HOME_ACTIVE_LEVEL); }

// -------------------------------------------------------------------------
// 5. GIAO TIẾP I2C & ĐỌC ĐỒNG HỒ RTC DS3231 (TỰ ĐỘNG KHÔNG CẦN LIB NGOÀI)
// -------------------------------------------------------------------------
uint8_t decToBcd(uint8_t val) { return ((val / 10 * 16) + (val % 10)); }
uint8_t bcdToDec(uint8_t val) { return ((val / 16 * 10) + (val % 16)); }

bool readDS3231(int &year, int &month, int &day, int &hour, int &minute,
                int &second, float &tempC) {
  auto tryNtpFallback = [&]() -> bool {
    rtcHardwareFound = false;
    time_t utcNow = time(nullptr);
    if (utcNow >= 1700000000L) {
      time_t vnNow = utcNow + 7L * 3600L;
      struct tm vnTm;
      gmtime_r(&vnNow, &vnTm);
      year = vnTm.tm_year + 1900;
      month = vnTm.tm_mon + 1;
      day = vnTm.tm_mday;
      hour = vnTm.tm_hour;
      minute = vnTm.tm_min;
      second = vnTm.tm_sec;
      tempC = 0.0f;
      rtcSource = "NTP_FALLBACK";
      return true;
    }
    rtcSource = "NONE";
    return false;
  };

  if (i2cMutex && xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(50)) != pdTRUE) {
    return tryNtpFallback();
  }

  Wire.beginTransmission(DS3231_I2C_ADDR);
  Wire.write(0x00); // Bắt đầu đọc từ thanh ghi giây 0x00
  if (Wire.endTransmission() != 0) {
    if (i2cMutex)
      xSemaphoreGive(i2cMutex);
    return tryNtpFallback();
  }

  Wire.requestFrom((uint8_t)DS3231_I2C_ADDR, (uint8_t)7);
  if (Wire.available() < 7) {
    if (i2cMutex)
      xSemaphoreGive(i2cMutex);
    return tryNtpFallback();
  }

  second = bcdToDec(Wire.read() & 0x7F);
  minute = bcdToDec(Wire.read());
  hour = bcdToDec(Wire.read() & 0x3F);
  Wire.read(); // Bỏ qua day of week
  day = bcdToDec(Wire.read());
  month = bcdToDec(Wire.read() & 0x1F);
  year = 2000 + bcdToDec(Wire.read());

  // Đọc cảm biến nhiệt độ tích hợp trong chip DS3231 (Thanh ghi 0x11, 0x12)
  Wire.beginTransmission(DS3231_I2C_ADDR);
  Wire.write(0x11);
  if (Wire.endTransmission() == 0) {
    Wire.requestFrom((uint8_t)DS3231_I2C_ADDR, (uint8_t)2);
    if (Wire.available() >= 2) {
      int8_t msb = Wire.read();
      uint8_t lsb = Wire.read();
      tempC = (float)msb + ((lsb >> 6) * 0.25f);
    }
  }
  rtcHardwareFound = true;
  rtcSource = "DS3231";
  if (i2cMutex)
    xSemaphoreGive(i2cMutex);
  return true;
}

bool writeDS3231(int year, int month, int day, int hour, int minute,
                 int second) {
  if (i2cMutex && xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(100)) != pdTRUE)
    return false;

  Wire.beginTransmission(DS3231_I2C_ADDR);
  Wire.write(0x00); // Thanh ghi giay 0x00
  Wire.write(decToBcd(second));
  Wire.write(decToBcd(minute));
  Wire.write(decToBcd(hour));
  Wire.write(decToBcd(1)); // Thu trong tuan
  Wire.write(decToBcd(day));
  Wire.write(decToBcd(month));
  Wire.write(decToBcd(year >= 2000 ? year - 2000 : year));
  byte err = Wire.endTransmission();

  if (i2cMutex)
    xSemaphoreGive(i2cMutex);
  return (err == 0);
}

// Hàm chuyển đổi thời gian thực RTC DS3231 sang Unix Timestamp UTC+7 (A5)
uint32_t getRtcEpochUTC7() {
  int y, m, d, hh, mm, ss;
  float tC;
  if (!readDS3231(y, m, d, hh, mm, ss, tC)) {
    return 0;
  }
  struct tm t;
  memset(&t, 0, sizeof(t));
  t.tm_year = y - 1900;
  t.tm_mon = m - 1;
  t.tm_mday = d;
  t.tm_hour = hh;
  t.tm_min = mm;
  t.tm_sec = ss;
  t.tm_isdst = 0;
  time_t epoch = mktime(&t);
  // DS3231 lưu theo giờ địa phương Việt Nam (UTC+7).
  // Để Unix Epoch khớp chuẩn quốc tế (UTC) với Firebase Server Timestamp và Web
  // Dashboard, cần trừ đi 7 giờ (7 * 3600 = 25200 giây).
  if (epoch > 25200) {
    epoch -= (7 * 3600);
  }
  return (uint32_t)epoch;
}

bool ntpConfiguredEsp1 = false;
bool ntpRtcSyncedOnce = false;
unsigned long lastNtpSyncAttemptMs = 0;

bool syncDs3231FromNtp(bool waitShort = false) {
  if (WiFi.status() != WL_CONNECTED) return false;
  if (!ntpConfiguredEsp1) {
    // Giu TZ=UTC+0 de mktime() trong getRtcEpochUTC7() khong bi tru 7h hai lan
    configTime(0, 0, "pool.ntp.org", "time.nist.gov", "time.google.com");
    ntpConfiguredEsp1 = true;
  }
  if (waitShort && time(nullptr) < 1700000000L) {
    unsigned long waitStart = millis();
    while (time(nullptr) < 1700000000L && (millis() - waitStart < 2500UL)) {
      esp_task_wdt_reset();
      delay(50);
    }
  }
  time_t utcNow = time(nullptr);
  if (utcNow < 1700000000L) return false;

  time_t vnNow = utcNow + 7L * 3600L;
  struct tm vnTm;
  gmtime_r(&vnNow, &vnTm);

  int y = 0, m = 0, d = 0, hh = 0, mm = 0, ss = 0;
  float tC = 0.0f;
  bool readOk = readDS3231(y, m, d, hh, mm, ss, tC);
  uint32_t rtcEpoch = (readOk && rtcHardwareFound) ? getRtcEpochUTC7() : 0;

  if (rtcHardwareFound && (y < 2025 || labs((long)utcNow - (long)rtcEpoch) > 5L)) {
    if (writeDS3231(vnTm.tm_year + 1900, vnTm.tm_mon + 1, vnTm.tm_mday,
                    vnTm.tm_hour, vnTm.tm_min, vnTm.tm_sec)) {
      Serial.printf(">> [NTP->DS3231 OK] Da dong bo gio VN (UTC+7): %02d:%02d:%02d %02d/%02d/%04d\n",
                    vnTm.tm_hour, vnTm.tm_min, vnTm.tm_sec,
                    vnTm.tm_mday, vnTm.tm_mon + 1, vnTm.tm_year + 1900);
    }
  }
  ntpRtcSyncedOnce = true;
  lastNtpSyncAttemptMs = millis();
  return true;
}

// =========================================================================
// QUẢN LÝ BÁO THỨC RTC DS3231 ALARM 1 & NGỦ ĐÊM BẰNG LIGHT SLEEP (MỤC 7)
// =========================================================================

// Cài đặt báo thức Alarm 1 trên DS3231 khớp chính xác giờ, phút, giây
bool setDS3231Alarm1(int hour, int minute, int second) {
  if (i2cMutex && xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(100)) != pdTRUE)
    return false;

  // 1. Ghi thanh ghi Alarm 1 (0x07 .. 0x0A)
  Wire.beginTransmission(DS3231_I2C_ADDR);
  Wire.write(0x07);
  Wire.write(decToBcd(second) & 0x7F); // A1M1 = 0: khớp giây
  Wire.write(decToBcd(minute) & 0x7F); // A1M2 = 0: khớp phút
  Wire.write(decToBcd(hour) & 0x7F);   // A1M3 = 0: khớp giờ
  Wire.write(0x80); // A1M4 = 1: lặp lại hàng ngày khi khớp giờ:phút:giây
  byte err = Wire.endTransmission();
  if (err != 0) {
    if (i2cMutex)
      xSemaphoreGive(i2cMutex);
    return false;
  }

  // 2. Bật A1IE (bit 0) và INTCN (bit 2) trong thanh ghi Control 0x0E
  Wire.beginTransmission(DS3231_I2C_ADDR);
  Wire.write(0x0E);
  Wire.endTransmission();
  Wire.requestFrom((uint8_t)DS3231_I2C_ADDR, (uint8_t)1);
  uint8_t ctrl = Wire.available() ? Wire.read() : 0;
  ctrl |= 0x05; // Bật bit 0 (A1IE) và bit 2 (INTCN)

  Wire.beginTransmission(DS3231_I2C_ADDR);
  Wire.write(0x0E);
  Wire.write(ctrl);
  Wire.endTransmission();

  // 3. Xóa cờ A1F (bit 0) trong thanh ghi Status 0x0F
  Wire.beginTransmission(DS3231_I2C_ADDR);
  Wire.write(0x0F);
  Wire.endTransmission();
  Wire.requestFrom((uint8_t)DS3231_I2C_ADDR, (uint8_t)1);
  uint8_t stat = Wire.available() ? Wire.read() : 0;
  stat &= ~0x01; // Xóa cờ A1F

  Wire.beginTransmission(DS3231_I2C_ADDR);
  Wire.write(0x0F);
  Wire.write(stat);
  Wire.endTransmission();

  if (i2cMutex)
    xSemaphoreGive(i2cMutex);
  return true;
}

// Xóa cờ báo thức A1F trên thanh ghi 0x0F DS3231 (Bắt buộc sau khi thức dậy để
// chân SQW nhả về HIGH)
bool clearDS3231Alarm1Flag() {
  if (i2cMutex && xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(100)) != pdTRUE)
    return false;

  Wire.beginTransmission(DS3231_I2C_ADDR);
  Wire.write(0x0F);
  Wire.endTransmission();
  Wire.requestFrom((uint8_t)DS3231_I2C_ADDR, (uint8_t)1);
  uint8_t stat = Wire.available() ? Wire.read() : 0;
  stat &= ~0x01; // Xóa cờ A1F

  Wire.beginTransmission(DS3231_I2C_ADDR);
  Wire.write(0x0F);
  Wire.write(stat);
  byte err = Wire.endTransmission();

  if (i2cMutex)
    xSemaphoreGive(i2cMutex);
  return (err == 0);
}

// Kiểm tra cờ dừng dao động OSF (Oscillator Stop Flag - Bit 7 thanh ghi 0x0F)
bool checkDS3231OSF() {
  if (i2cMutex && xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(50)) != pdTRUE)
    return false;

  Wire.beginTransmission(DS3231_I2C_ADDR);
  Wire.write(0x0F);
  Wire.endTransmission();
  Wire.requestFrom((uint8_t)DS3231_I2C_ADDR, (uint8_t)1);
  uint8_t stat = Wire.available() ? Wire.read() : 0;
  if (i2cMutex)
    xSemaphoreGive(i2cMutex);

  return (stat & 0x80) != 0; // True nếu OSF = 1 (mất nguồn pin RTC)
}

// Hàm kích hoạt chế độ ngủ đêm bằng Light Sleep (Mục 7)
void enterNightLightSleep(uint32_t sleepMinutes = 2) {
  Serial.printf("\n>> [PREP_SLEEP] Chuan bi vao Light Sleep (%u phut)...\n",
                (unsigned int)sleepMinutes);

  // 1. Dừng động cơ, đảm bảo RMT rảnh
  if (stepper1)
    stepper1->stopMove();
  if (stepper2)
    stepper2->stopMove();
  delay(100);

  // 2. Lấy giờ hiện tại từ RTC và hẹn báo thức Alarm 1 sau sleepMinutes phút
  int curY, curM, curD, curH, curMin, curS;
  float curTemp;
  if (readDS3231(curY, curM, curD, curH, curMin, curS, curTemp)) {
    int targetMin = (curMin + sleepMinutes) % 60;
    int targetH = (curH + ((curMin + sleepMinutes) / 60)) % 24;
    setDS3231Alarm1(targetH, targetMin, curS);
    Serial.printf(">> [ALARM 1 SET] Hen gio RTC: %02d:%02d:%02d (Hien tai: "
                  "%02d:%02d:%02d)\n",
                  targetH, targetMin, curS, curH, curMin, curS);
  } else {
    Serial.println(">> [CANH BAO] Khong doc duoc RTC! Su dung Timer du phong.");
  }

  // 3. Đẩy 1 lần thông báo trạng thái ngủ lên Firebase
  if (WiFi.status() == WL_CONNECTED && Firebase.ready()) {
    FirebaseJson sleepJson;
    sleepJson.set("state", "NGU_DEM");
    sleepJson.set("status", "SLEEPING");
    sleepJson.set("online", true);
    sleepJson.set("source", "device");
    safeUpdateNodeFbdo("/solar/tracking", &sleepJson);
  }

  // 4. Tắt WiFi để giảm thiểu dòng điện
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  delay(100);

  // 5. Cấu hình ngắt đánh thức Light Sleep bằng GPIO 47 mức LOW (từ chân SQW
  // open-drain)
  gpio_wakeup_enable((gpio_num_t)DS3231_SQW_PIN, GPIO_INTR_LOW_LEVEL);
  esp_sleep_enable_gpio_wakeup();

  // Timer dự phòng bảo vệ an toàn
  esp_sleep_enable_timer_wakeup((uint64_t)(sleepMinutes * 60 + 15) *
                                1000000ULL);

  Serial.printf(">> [LIGHT SLEEP START] ESP32-S3 bat dau ngu! Hen gap lai sau "
                "%u phut...\n\n",
                (unsigned int)sleepMinutes);
  Serial.flush();

  // 6. BẮT ĐẦU LIGHT SLEEP (RAM VÀ TRẠNG THÁI CPU NGUYÊN VẸN 100%)
  esp_light_sleep_start();

  // ================== THỨC DẬY TẠI ĐÂY ==================
  esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
  Serial.println(
      "\n>> =======================================================");
  Serial.println(">> [WAKEUP] ESP32-S3 DA THUC DAY TU LIGHT SLEEP!");
  if (cause == ESP_SLEEP_WAKEUP_GPIO) {
    Serial.printf(">> [WAKEUP CAUSE] Chinh xac boi ngat GPIO %d (DS3231 Alarm "
                  "1 SQW LOW)!\n",
                  DS3231_SQW_PIN);
  } else if (cause == ESP_SLEEP_WAKEUP_TIMER) {
    Serial.println(">> [WAKEUP CAUSE] Boi Timer du phong!");
  } else {
    Serial.printf(">> [WAKEUP CAUSE] Nguyen nhan khac: %d\n", (int)cause);
  }

  // 7. XÓA CỜ BÁO THỨC A1F TRÊN DS3231 (BẮT BUỘC ĐỂ CHÂN SQW QUAY LẠI MỨC HIGH)
  clearDS3231Alarm1Flag();
  Serial.println(">> [RTC] Da xoa co bao thuc A1F tren DS3231. Chan SQW da tro "
                 "ve muc HIGH.");

  // Đọc lại giờ thực tế khi thức dậy
  if (readDS3231(curY, curM, curD, curH, curMin, curS, curTemp)) {
    Serial.printf(">> [RTC GIO THUC] Thoi gian thuc hien tai: %02d:%02d:%02d\n",
                  curH, curMin, curS);
  }
  Serial.println(
      ">> =======================================================\n");

  // 8. Bật lại WiFi và tiếp tục hoạt động
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
}

// Quy trình ngủ đêm chính thức: Homing 2 trục -> Trục 1 giữ Home, Trục 2 về Góc
// Max -> Ngủ tới 04:00 AM -> Homing lại -> Đón bình minh Quy trình ngủ đêm
// chính thức: Homing 2 trục -> Trục 1 giữ Home, Trục 2 về Góc Max an toàn ->
// Giữ WiFi trực tuyến -> Đến 04:00 thức dậy
void enterNightSleepUntil4AM() {
  if (systemFsmState == FSM_STATE_LIGHT_SLEEP ||
      systemFsmState == FSM_STATE_PREP_SLEEP) {
    return; // Đã ở trạng thái ngủ đêm rồi
  }

  Serial.println("\n=======================================================");
  Serial.println(
      ">> [NIGHT STANDBY 18:00] BAT DAU QUY TRINH NGU DEM TOI 04:00 SANG!");
  Serial.println("   1. Auto Homing 2 truc ve switch (chot goc 0.0°)");
  Serial.println("   2. Truc 1 giu moc Home (0.0°), Truc 2 quay ve goc MAX "
                 "(tua co cau an toan)");
  Serial.println(
      "   3. Driver DM556 tu ngat xung -> Chuyen Half-Current giu buoc 50%");
  Serial.println(
      "   4. WIFI VA FIREBASE DUY TRI 100% SUOT DEM DE GIAM SAT LIEN TUC!");
  Serial.println("   5. 04:00 sang: Thuc day lien mach, khong phai reconnect "
                 "WiFi, khong chong cheo!");
  Serial.println("=======================================================");

  systemFsmState = FSM_STATE_PREP_SLEEP;

  // 1. Tự động về Home cả 2 trục để chốt mốc tuyệt đối 0.0° (Bỏ qua nếu vừa Homing xong lúc khởi động!)
  bool homeOk = (systemHomed && homedAz && homedEl && !homingFault);
  if (homeOk && abs(getEncoderCount1()) <= 30 && abs(getEncoderCount2()) <= 1000) {
    Serial.println("   [1/4] He thong vua Homing xong va dang o moc Home -> Bo qua Homing lap lan 2!");
  } else {
    Serial.println("   [1/4] Dang chay Homing ca 2 truc ve switch...");
    homeOk = runDualHomingToSwitches();
  }
  if (!homeOk) {
    Serial.println(">> [NIGHT SLEEP WARN] Homing 2 truc that bai! Giu nguyen co FAULT va tam dung qua dem toi 04:00 (khong chay tiep Zenith).");
    if (WiFi.status() == WL_CONNECTED && Firebase.ready()) {
      FirebaseJson sleepFaultJson;
      sleepFaultJson.set("state", "FAULT");
      sleepFaultJson.set("status", "SLEEP");
      sleepFaultJson.set("wake_at", "04:00");
      sleepFaultJson.set("isSleeping", true);
      sleepFaultJson.set("displayState", "NGỦ ĐÔNG (LỖI HOMING!)");
      sleepFaultJson.set("source", "device");
      safeUpdateNodeFbdo("/solar/tracking", &sleepFaultJson);
    }
    systemFsmState = FSM_STATE_LIGHT_SLEEP;
    return;
  }

  // 2. Trục 1 giữ nguyên Home (0.0°). Trục 2 đưa về tư thế nằm ngang Zenith (0.0° tilt, Cnt=44349) an toàn khi ngủ
  Serial.println("   [2/4] Truc 1 giu moc Home (0.0°). Truc 2 dua ve nam ngang Zenith (0.0° tilt)...");
  stepPositionControl(2, 0.0f, EL_TRACK_BASE_SPEED_HZ);

  // Chờ Trục 2 chạy đến vị trí Zenith và dừng hẳn (tối đa 80 giây, có giám sát kẹt Encoder thời gian thực)
  unsigned long startWait = millis();
  unsigned long lastZenStallCheckMs = millis();
  int32_t lastZenSteps = stepper2 ? stepper2->getCurrentPosition() : 0;
  int32_t lastZenEnc = getEncoderCount2();
  while ((stepper2 && stepper2->isRunning()) &&
         (millis() - startWait < 80000)) {
    vTaskDelay(pdMS_TO_TICKS(50));
    esp_task_wdt_reset();
    updateHardwareEncoders();
    if (millis() - lastZenStallCheckMs >= 500) {
      int32_t curSteps = stepper2->getCurrentPosition();
      int32_t curEnc = getEncoderCount2();
      if (abs(curSteps - lastZenSteps) >= (int32_t)(400.0f * getPulsesPerCountEl()) && abs(curEnc - lastZenEnc) < 15) {
        stepper2->forceStop();
        stallFaultM2 = true;
        Serial.printf("\n>> [STALL GUARD ZENITH] Phat hien ket Truc 2 khi ve Zenith (Steps: %ld, dEnc: %ld) -> DUNG KHAN CAP!\n",
                      (long)abs(curSteps - lastZenSteps), (long)abs(curEnc - lastZenEnc));
        break;
      }
      lastZenStallCheckMs = millis();
      lastZenSteps = curSteps;
      lastZenEnc = curEnc;
    }
  }
  if (stepper1)
    stepper1->stopMove();
  if (stepper2)
    stepper2->stopMove();
  Serial.printf("   -> Gian pin da chot vi tri ngu an toan: Truc 1 = %+.2f°, "
                "Truc 2 = %+.2f°!\n",
                getAngleDeg1(), getElevationEpsilon());

  // 3. Đẩy thông báo trạng thái ngủ đêm lên Firebase (Web hiển thị SLEEP,
  // wake_at: 04:00)
  if (WiFi.status() == WL_CONNECTED && Firebase.ready()) {
    FirebaseJson sleepJson;
    sleepJson.set("state", "SLEEP");
    sleepJson.set("status", "SLEEPING");
    sleepJson.set("wake_at", "04:00");
    sleepJson.set("isSleeping", true);
    sleepJson.set("displayState", "Nghi dem an toan (Cho binh minh 04:00)");
    sleepJson.set("source", "device");
    safeUpdateNodeFbdo("/solar/tracking", &sleepJson);
    Serial.println(
        "   [3/4] Da cap nhat trang thai SLEEP (wake_at: 04:00) len Firebase.");
  }

  // 4. Chuyển sang trạng thái ngủ đêm chờ (FSM_STATE_LIGHT_SLEEP) nhưng GIỮ
  // NGUYÊN WIFI!
  systemFsmState = FSM_STATE_LIGHT_SLEEP;
  Serial.println("   [4/4] He thong da vao che do NIGHT STANDBY! WiFi duy tri "
                 "on dinh. Hen gap lai luc 04:00 sang!\n");
}

// Quy trình thức dậy lúc 04:00 sáng: WiFi đã có sẵn -> Homing -> Quay đón bình
// minh -> Bật Hybrid tracking
void wakeUpAtDawn() {
  if (systemFsmState != FSM_STATE_LIGHT_SLEEP &&
      systemFsmState != FSM_STATE_PREP_SLEEP) {
    return; // Không ở trạng thái ngủ thì không cần đánh thức
  }

  Serial.println(
      "\n>> =======================================================");
  Serial.println(">> [WAKEUP 04:00 AM] HE THONG THUC DAY DON BINH MINH TU CHE "
                 "DO CHO DEM!");
  Serial.println(">> WiFi va Firebase da san sang 100%, khong can ket noi lai "
                 "(Khong chong cheo task)!");
  Serial.println(
      ">> =======================================================\n");

  systemFsmState = FSM_STATE_HOMING;
  telemetryDirty = true;

  // 2. Kiem tra HOME_ON_WAKE (Yeu cau 4: bo homing va seek-default neu toa do HOME hop le)
  bool homeOnWake = (ParamRegistry.getInt("HOME_ON_WAKE", 0) == 1);
  bool needHoming = homeOnWake || !systemHomed || !homedAz || !homedEl;

  if (needHoming) {
    Serial.println(">> [DAWN HOMING] Tu dong Dual Auto Homing ca 2 truc sau khi thuc day...");
    recordHomingEvent("04:00");
    if (!runDualHomingToSwitches()) {
      Serial.println(">> [LOI DAWN] Homing thuc day that bai! Set FAULT.");
      systemFsmState = FSM_STATE_FAULT;
      return;
    }
  } else {
    Serial.println(">> [DAWN WAKE] He thong da o toa do HOME hop le (HOME_ON_WAKE=0) -> Bo qua Homing va Seek Default thua!");
  }

  // 3. Trục 1: Tính toán góc phương vị mặt trời mọc hôm nay theo NOAA và quay
  // đón sẵn
  float dawnAzTarget = defaultDeg1;
  float tAz = 0.0f, tEl = 0.0f, azS = 0.0f, elS = 0.0f, zenS = 0.0f, ws = 0.0f;
  bool isDay = false;
  if (computeSolarTrackingTargets(tAz, tEl, azS, elS, zenS, ws, isDay)) {
    dawnAzTarget = tAz;
    Serial.printf(">> [TRUC 1 DAWN] Tinh toan thien van NOAA: Muc tieu don "
                  "binh minh Az = %+.2f° (Sun Az=%+.1f°, El=%+.1f°)\n",
                  dawnAzTarget, azS, elS);
  } else {
    Serial.printf(
        ">> [TRUC 1 DAWN] Su dung goc mac dinh don binh minh Az = %+.2f°\n",
        dawnAzTarget);
  }

  stepPositionControl(1, dawnAzTarget, autoSpeedHz);
  unsigned long tWaitDawn = millis();
  while ((stepper1 && stepper1->isRunning()) &&
         (millis() - tWaitDawn < 45000)) {
    vTaskDelay(pdMS_TO_TICKS(50));
    esp_task_wdt_reset();
    updateHardwareEncoders();
  }
  if (stepper1)
    stepper1->stopMove();

  Serial.println(">> [DAWN READY] Gian pin da vao vi tri don binh minh san "
                 "sang cho ngay moi!");
  Serial.println(
      ">> =======================================================\n");

  // 4. Bật ngay chế độ tự động Hybrid Tracking ban ngày
  runPsoOptimization();
  currentTrackSource = TRACK_SRC_HYBRID;
  autoOpticalTracking = true;
  trackCyclePhase = TRACK_CYCLE_ADJUSTING;
  isMaxAzimuthReached = false;
  systemFsmState = FSM_STATE_TRACKING;
}

// -------------------------------------------------------------------------
// THỬ NGHIỆM 1: TEST NGỦ (HOME 2 TRỤC -> VÀO THẾ NGỦ AN TOÀN NGAY LẬP TỨC)
// Không ảnh hưởng tới giờ RTC và lịch trình tự động hàng ngày
// -------------------------------------------------------------------------
void executeTestSleepNow() {
  Serial.println("\n>> =======================================================");
  Serial.println(">> [TEST SLEEP] KICH HOAT CHU TRINH TEST NGU NGAY LAP TUC");
  Serial.println(">> (Khong anh huong toi gio giac RTC hay hen gio ban dem)");
  Serial.println(">> [BUOC 1/3] Homing ca 2 truc ve switch truoc khi vao the ngu...");
  Serial.println(">> =======================================================\n");

  isTestSleepMode = true;
  currentTrackSource = TRACK_SRC_OFF;
  autoOpticalTracking = false;
  systemFsmState = FSM_STATE_PREP_SLEEP;

  if (stepper1 && stepper1->isRunning()) stepper1->stopMove();
  if (stepper2 && stepper2->isRunning()) stepper2->stopMove();

  // 1. Luôn Home 2 trục trước khi thực hiện
  runDualHomingToSwitches();

  // 2. Trục 1 giữ 0.0° (Home). Trục 2 đưa về nằm ngang Zenith (0.0° tilt)
  Serial.println(">> [BUOC 2/3] Truc 1 giu moc Home (0.0°). Truc 2 dua ve nam ngang Zenith (0.0° tilt)...");
  stepPositionControl(2, 0.0f, EL_TRACK_BASE_SPEED_HZ);
  unsigned long startWait = millis();
  while ((stepper2 && stepper2->isRunning()) && (millis() - startWait < 80000)) {
    vTaskDelay(pdMS_TO_TICKS(50));
    esp_task_wdt_reset();
    updateHardwareEncoders();
  }
  if (stepper1) stepper1->stopMove();
  if (stepper2) stepper2->stopMove();

  systemFsmState = FSM_STATE_LIGHT_SLEEP;

  // 3. Đẩy Firebase báo trạng thái ngủ test
  if (WiFi.status() == WL_CONNECTED && Firebase.ready()) {
    FirebaseJson sleepJson;
    sleepJson.set("state", "DEEP_SLEEP");
    sleepJson.set("status", "SLEEPING");
    sleepJson.set("wake_at", "TEST_SLEEP");
    sleepJson.set("isSleeping", true);
    sleepJson.set("isTestSleep", true);
    sleepJson.set("displayState", "🌙 TEST NGỦ ĐÔNG (CHỜ WAKE/RESET)");
    sleepJson.set("source", "device");
    safeUpdateNodeFbdo("/solar/tracking", &sleepJson);
  }
  Serial.println(">> [BUOC 3/3] Gian pin da vao the ngu an toan! Giu nguyen khong bi anh huong boi gio RTC.\n");
}

// -------------------------------------------------------------------------
// THỬ NGHIỆM 2: TEST WAKE UP (CHỈ KHẢ DỤNG KHI ĐANG NGỦ -> HOME -> ĐÓN BÌNH MINH)
// -------------------------------------------------------------------------
void executeTestWakeNow() {
  bool isCurrentlySleeping = isTestSleepMode || (systemFsmState == FSM_STATE_LIGHT_SLEEP) || (systemFsmState == FSM_STATE_PREP_SLEEP);
  if (!isCurrentlySleeping) {
    Serial.println("\n>> [TEST WAKE BO QUA] He thong hien khong o trang thai ngu! Chi kha dung khi dang ngu.");
    return;
  }

  Serial.println("\n>> =======================================================");
  Serial.println(">> [TEST WAKE] KICH HOAT CHU TRINH TEST THUC DAY");
  Serial.println(">> [BUOC 1/3] Homing ca 2 truc ve switch truoc khi danh thuc...");
  Serial.println(">> =======================================================\n");

  systemFsmState = FSM_STATE_HOMING;

  // 1. Luôn Home 2 trục trước khi thực hiện
  runDualHomingToSwitches();

  // 2. Quay đón bình minh: Trục 2 ở 90.0° (Home), Trục 1 quay sang dawnAzTarget (78°)
  float dawnAzTarget = defaultDeg1;
  float tAz = 0.0f, tEl = 0.0f, azS = 0.0f, elS = 0.0f, zenS = 0.0f, ws = 0.0f;
  bool isDay = false;
  if (computeSolarTrackingTargets(tAz, tEl, azS, elS, zenS, ws, isDay)) {
    dawnAzTarget = tAz;
  }
  Serial.printf(">> [BUOC 2/3] Truc 2 giu 90.0°. Truc 1 quay don binh minh (%.1f°)...\n", dawnAzTarget);
  stepPositionControl(1, dawnAzTarget, autoSpeedHz);
  unsigned long startWait = millis();
  while ((stepper1 && stepper1->isRunning()) && (millis() - startWait < 45000)) {
    vTaskDelay(pdMS_TO_TICKS(50));
    esp_task_wdt_reset();
    updateHardwareEncoders();
  }
  if (stepper1) stepper1->stopMove();

  isTestSleepMode = false;
  currentTrackSource = TRACK_SRC_OFF;
  autoOpticalTracking = false;
  systemFsmState = FSM_STATE_DAWN_POLL;

  // 3. Đẩy Firebase báo trạng thái thức dậy
  if (WiFi.status() == WL_CONNECTED && Firebase.ready()) {
    FirebaseJson wakeJson;
    wakeJson.set("state", "DAWN_POLL");
    wakeJson.set("status", "WAKEUP_TEST");
    wakeJson.set("wake_at", "AWAKE");
    wakeJson.set("isSleeping", false);
    wakeJson.set("isTestSleep", false);
    wakeJson.set("displayState", "☀️ TEST THỨC DẬY (THẾ ĐÓN BÌNH MINH)");
    wakeJson.set("source", "device");
    safeUpdateNodeFbdo("/solar/tracking", &wakeJson);
  }
  Serial.println(">> [BUOC 3/3] Gian pin da o the don binh minh san sang!\n");
}

// -------------------------------------------------------------------------
// THỬ NGHIỆM 3: QUAY VỀ TRẠNG THÁI THẬT (RESET / RESUME REAL STATE)
// Home 2 trục -> Xóa mọi cờ test -> Bám mặt trời theo giờ thực tế RTC
// -------------------------------------------------------------------------
void executeResumeRealState() {
  Serial.println("\n>> =======================================================");
  Serial.println(">> [RESUME REAL] KHOI PHUC TRANG THAI THEO GIO THUC RTC");
  Serial.println(">> [BUOC 1/3] Homing ca 2 truc ve switch truoc khi van hanh...");
  Serial.println(">> =======================================================\n");

  isTestSleepMode = false;
  isMaxAzimuthReached = false;
  isEmergencyCoverActive = false;
  systemFsmState = FSM_STATE_HOMING;

  if (stepper1 && stepper1->isRunning()) stepper1->stopMove();
  if (stepper2 && stepper2->isRunning()) stepper2->stopMove();

  // 1. Luôn Home 2 trục trước khi thực hiện
  runDualHomingToSwitches();

  // 2. Đọc giờ thực RTC DS3231 & tính thiên văn NOAA
  int curY = 0, curM = 0, curD = 0, curH = 0, curMin = 0, curS = 0;
  float curTemp = 0.0f;
  readDS3231(curY, curM, curD, curH, curMin, curS, curTemp);
  bool isNight = (curH >= NIGHT_SLEEP_START_HOUR || curH < NIGHT_SLEEP_END_HOUR);

  float tAz = 0.0f, tEl = 0.0f, azS = 0.0f, elS = 0.0f, zenS = 0.0f, ws = 0.0f;
  bool isDay = false;
  bool hasSolar = computeSolarTrackingTargets(tAz, tEl, azS, elS, zenS, ws, isDay);

  Serial.printf(">> [BUOC 2/3] Gio RTC hien tai: %02d:%02d:%02d | Sun El=%+.1f° | Ban %s\n",
                curH, curMin, curS, elS, isNight ? "DEM" : "NGAY");

  if (!isNight && hasSolar && elS >= 0.0f) {
    // Ban ngày: Bật Hybrid tracking và quay thẳng vào vị trí mặt trời hiện tại
    runPsoOptimization();
    currentTrackSource = TRACK_SRC_HYBRID;
    autoOpticalTracking = true;
    trackCyclePhase = TRACK_CYCLE_ADJUSTING;
    systemFsmState = FSM_STATE_TRACKING;

    Serial.printf(">> [REAL TRACK] Tu dong quay bam vi tri mat troi: Az=%.1f°, Tilt=%.1f°...\n", tAz, tEl);
    stepPositionControl(1, tAz, autoSpeedHz);
    stepPositionControl(2, tEl, EL_TRACK_BASE_SPEED_HZ);

    if (WiFi.status() == WL_CONNECTED && Firebase.ready()) {
      FirebaseJson realJson;
      realJson.set("state", "TRACKING");
      realJson.set("status", "TRACKING_ACTIVE");
      realJson.set("displayState", "ĐANG ĐIỀU CHỈNH");
      realJson.set("wake_at", "AWAKE");
      realJson.set("isSleeping", false);
      realJson.set("isTestSleep", false);
      realJson.set("mode", "AUTO");
      realJson.set("source", "device");
      safeUpdateNodeFbdo("/solar/tracking", &realJson);
    }
  } else {
    // Ban đêm: Nếu đã vô hiệu hóa ngủ đêm thì về giữ bước vị trí cuối buổi chiều
    if (disableNightSleep) {
      moveToAfternoonHoldPosition();
    } else {
      enterNightSleepUntil4AM();
    }
  }
  Serial.println(">> [BUOC 3/3] He thong da hoan toan khoi phuc theo gio RTC thuc te 100%!\n");
}

// -------------------------------------------------------------------------
// DI CHUYỂN TẤM PIN VỀ TRẠNG THÁI GIỮ BƯỚC CUỐI BUỔI CHIỀU KHI TẮT NGỦ ĐÊM
// -------------------------------------------------------------------------
void moveToAfternoonHoldPosition() {
  Serial.println("\n>> =======================================================");
  Serial.println(">> [NO-SLEEP HOLD] VO HIEU HOA CHE DO NGU DEM -> DUA TAM PIN VE VI TRI GIU BUOC CUOI BUOI CHIEU!");
  Serial.println(">> =======================================================");

  isTestSleepMode = false;
  isEmergencyCoverActive = false;

  if (!systemHomed || !homedAz || !homedEl) {
    Serial.println("   [1/3] He thong chua Homed -> Dang chay Dual Homing 2 truc...");
    runDualHomingToSwitches();
  }

  float maxAzLimit = CFG_I_AZ_MAX_SOFT_LIMIT_DEG;
  float holdPhi = (lastAfternoonPhi >= 45.0f && lastAfternoonPhi <= maxAzLimit)
                      ? lastAfternoonPhi
                      : (maxAzLimit - 0.2f);
  float holdEps = (lastAfternoonEps >= EL_MIN_SAFE_TILT_DEG && lastAfternoonEps <= 0.0f)
                      ? lastAfternoonEps
                      : (EL_MIN_SAFE_TILT_DEG + 0.5f);

  Serial.printf("   [2/3] Dang dua gian pin ve vi tri giu buoc cuoi chieu: Phi = %+.2f°, Tilt = %+.2f°...\n",
                holdPhi, holdEps);

  systemFsmState = FSM_STATE_MOVING;
  isMaxAzimuthReached = false;
  stepPositionControl(1, holdPhi, autoSpeedHz);
  stepPositionControl(2, holdEps, EL_TRACK_BASE_SPEED_HZ);

  unsigned long startWait = millis();
  while (((stepper1 && stepper1->isRunning()) || (stepper2 && stepper2->isRunning())) &&
         (millis() - startWait < 80000)) {
    vTaskDelay(pdMS_TO_TICKS(50));
    esp_task_wdt_reset();
    updateHardwareEncoders();
  }
  if (stepper1) stepper1->stopMove();
  if (stepper2) stepper2->stopMove();

  currentTrackSource = TRACK_SRC_HYBRID;
  autoOpticalTracking = true;
  isMaxAzimuthReached = true;
  systemFsmState = FSM_STATE_TRACKING;

  Serial.printf("   [3/3] Da chot GIU BUOC vi tri chieu: Phi = %+.2f°, Epsilon = %+.2f° (Khong ngu dem)!\n",
                getAngleDeg1(), getElevationEpsilon());

  if (WiFi.status() == WL_CONNECTED && Firebase.ready()) {
    FirebaseJson holdJson;
    holdJson.set("state", "MAX_HOLD");
    holdJson.set("status", "TRACKING_ACTIVE");
    holdJson.set("wake_at", "AWAKE");
    holdJson.set("isSleeping", false);
    holdJson.set("isTestSleep", false);
    holdJson.set("sleepDisabled", true);
    holdJson.set("displayState", "GIỮ BƯỚC CHIỀU (TẮT NGỦ ĐÊM)");
    holdJson.set("source", "device");
    safeUpdateNodeFbdo("/solar/tracking", &holdJson);
  }
}

// -------------------------------------------------------------------------
// ĐIỀU KHIỂN ĐÓNG / NGẮT NGUỒN ESP32 #2 QUA RELAY F (KÊNH 6, ACTIVE LOW, TIẾP ĐIỂM NC)
// -------------------------------------------------------------------------
void applyEsp2Power(bool powerOn) {
  esp2PowerOn = powerOn;
  pinMode(PIN_RELAY_ESP2_PWR, OUTPUT);
  // Giải pháp 2: Tăng cường độ khóa Mass cực đại (40mA) cho GPIO 5 chống sụt áp / trôi áp
  gpio_set_drive_capability((gpio_num_t)PIN_RELAY_ESP2_PWR, GPIO_DRIVE_CAP_3);
  
  if (powerOn) {
    gpio_pulldown_dis((gpio_num_t)PIN_RELAY_ESP2_PWR);
    gpio_pullup_en((gpio_num_t)PIN_RELAY_ESP2_PWR);
    digitalWrite(PIN_RELAY_ESP2_PWR, HIGH);
    gpio_set_level((gpio_num_t)PIN_RELAY_ESP2_PWR, 1);
  } else {
    gpio_pullup_dis((gpio_num_t)PIN_RELAY_ESP2_PWR);
    gpio_pulldown_en((gpio_num_t)PIN_RELAY_ESP2_PWR); // Khóa kéo cứng xuống Mass chống nhả relay khi sụt dòng
    digitalWrite(PIN_RELAY_ESP2_PWR, LOW);
    gpio_set_level((gpio_num_t)PIN_RELAY_ESP2_PWR, 0);
  }
}

void updateEsp2PowerBySchedule(bool forceLog) {
  int curY = 0, curM = 0, curD = 0, curH = 12, curMin = 0, curS = 0;
  float curT = 25.0f;
  if (!readDS3231(curY, curM, curD, curH, curMin, curS, curT)) {
    return;
  }

  // Khung giờ ngắt nguồn ESP2: từ 18:01:00 tối đến 04:00:59 sáng
  bool isNightWindow = (curH == 18 && curMin >= 1) || (curH > 18) || (curH < 4) || (curH == 4 && curMin < 1);
  bool targetPower = true;

  if (esp2AutoCutoffEnabled && isNightWindow) {
    targetPower = false; // Ban đêm: Ngắt nguồn
  } else {
    targetPower = true;  // Ban ngày hoặc khi tắt tính năng tự ngắt: Luôn cấp nguồn
  }

  if (targetPower != esp2PowerOn || forceLog) {
    applyEsp2Power(targetPower);
    Serial.printf("\n>> [ESP2 POWER RELAY GPIO 5] %s nguon ESP32 #2 (%02d:%02d:%02d) | AutoCutoff: %s\n",
                  targetPower ? "CAP (ON)" : "NGAT (OFF)",
                  curH, curMin, curS,
                  esp2AutoCutoffEnabled ? "ENABLED" : "DISABLED");
    telemetryDirty = true;
  }
}

// Giám sát phát hiện kẹt động cơ (Stall Detection) & mất nguồn 24V (Mục 8)
void checkStallProtection() {
  static unsigned long m1MoveStartTime = 0;
  static int32_t m1StartEnc = 0;
  static int32_t m1StartStepPos = 0;
  static bool m1WasRunning = false;

  bool m1Running = (stepper1 && stepper1->isRunning());
  if (m1Running && !m1WasRunning) {
    m1MoveStartTime = millis();
    m1StartEnc = getEncoderCount1();
    m1StartStepPos = stepper1->getCurrentPosition();
    m1WasRunning = true;
  } else if (!m1Running && m1WasRunning) {
    m1WasRunning = false;
  } else if (m1Running && m1WasRunning) {
    // Tạm tắt stall check M1 để chạy Open-Loop Step Tracking chẩn đoán Encoder 1
  }

  static unsigned long m2MoveStartTime = 0;
  static int32_t m2StartEnc = 0;
  static int32_t m2StartStepPos = 0;
  static bool m2WasRunning = false;

#if !MANUAL_SERIAL_TEST_MODE
  if (m2StallRetryPending && (long)(millis() - m2StallRetryAtMs) >= 0) {
    m2StallRetryPending = false;
    if (stepper2 && homedEl && !isEmergencyCoverActive &&
        systemFsmState != FSM_STATE_FAULT &&
        systemFsmState != FSM_STATE_LIGHT_SLEEP &&
        systemFsmState != FSM_STATE_PREP_SLEEP &&
        stateM2 != STATE_AUTO_HOMING) {
      int32_t encStepPos = (int32_t)((float)abs(getEncoderCount2()) * getPulsesPerCountEl());
      stepper2->forceStopAndNewPosition(encStepPos);
      Serial.printf(">> [STALL M2 RETRY 1/1] Thu chay lai Truc 2 o toc do cham %lu Hz toi %+.1f°...\n",
                    (unsigned long)EL_STALL_RETRY_SPEED_HZ, m2LastTargetTiltDeg);
      stepPositionControl(2, m2LastTargetTiltDeg, EL_STALL_RETRY_SPEED_HZ);
    }
  }
#endif

  bool m2Running = (stepper2 && stepper2->isRunning());
  if (m2Running && !m2WasRunning) {
    m2MoveStartTime = millis();
    m2StartEnc = getEncoderCount2();
    m2StartStepPos = stepper2->getCurrentPosition();
    m2WasRunning = true;
  } else if (!m2Running && m2WasRunning) {
    m2WasRunning = false;
  } else if (m2Running && m2WasRunning) {
#if !MANUAL_SERIAL_TEST_MODE
    if (stateM2 != STATE_AUTO_HOMING) {
      float stallThreshCounts = ParamRegistry.get("STALL_THRESH_COUNTS", 5.0f);
      int32_t deltaEnc = abs(getEncoderCount2() - m2StartEnc);
      if (deltaEnc >= 20) {
        m2StallRetryCount = 0;
      }
      if (stallThreshCounts > 0.0f && (millis() - m2MoveStartTime > 2500)) {
        int32_t deltaSteps = abs(stepper2->getCurrentPosition() - m2StartStepPos);
        float pulsesPerCount = getPulsesPerCountEl(); // 2.0 xung/count trên vít me Trục 2
        int32_t minStepsToCheck = (int32_t)(stallThreshCounts * pulsesPerCount * 6);
        if (minStepsToCheck < 100) minStepsToCheck = 100;

        if (deltaSteps > minStepsToCheck && deltaEnc < 2) {
          stepper2->forceStop();
          int32_t encSyncPos = (int32_t)((float)abs(getEncoderCount2()) * pulsesPerCount);
          stepper2->forceStopAndNewPosition(encSyncPos);
          stateM2 = STATE_IDLE;
          m2WasRunning = false;

          if (m2StallRetryCount < 1) {
            m2StallRetryCount++;
            m2StallRetryPending = true;
            m2StallRetryAtMs = millis() + 1500;
            Serial.printf(
                "\n>> [STALL M2 CANH BAO] Phat hien truot/ket Truc 2 (Phat: %ld xung, Enc: %ld cnt). "
                "Tam dung 1.5s va thu lai 1 lan o toc do cham (%lu Hz)...\n",
                (long)deltaSteps, (long)deltaEnc, (unsigned long)EL_STALL_RETRY_SPEED_HZ);
          } else {
            stallFaultM2 = true;
            m2StallRetryPending = false;
            currentTrackSource = TRACK_SRC_OFF;
            autoOpticalTracking = false;
            systemFsmState = FSM_STATE_FAULT;
            telemetryDirty = true;
            Serial.printf(
                "\n>> [STALL / NO_MOTION M2] THU LAI THAT BAI -> KET TRUC 2 HOAC MAT NGUON "
                "24V! NGAT TRACKING & CHUYEN FAULT! (Phat: %ld xung, Encoder chi nhich: %ld count)\n",
                (long)deltaSteps, (long)deltaEnc);
          }
        }
      }
    }
#endif
  }
}

// Cập nhật công suất, tích phân năng lượng độc lập với WiFi/Firebase, và tạo
// bản ghi 1 phút (Mục 2, A4, A5, Mục 9)
void updateEnergyAndPower() {
  // 1. Đọc 2 cảm biến INA226 qua I2C Mutex (Yêu cầu 8: bỏ INA_SCALE_FACTOR)
  if (i2cMutex && xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
    // Tự động dò lại mỗi 10s nếu có cảm biến INA226 chưa gắn lúc khởi động hoặc mới gắn thêm
    static unsigned long lastInaRetryMs = 0;
    if ((!inaTrackerFound || !inaStaticFound) && (millis() - lastInaRetryMs >= 10000UL)) {
      lastInaRetryMs = millis();
      if (!inaTrackerFound) {
        const uint8_t trkAddrs[3] = {0x41, 0x45, 0x44};
        for (int k = 0; k < 3; k++) {
          Wire.beginTransmission(trkAddrs[k]);
          if (Wire.endTransmission() == 0) {
            inaTracker = INA226(trkAddrs[k], &Wire);
            inaTracker.begin();
            inaTracker.setMaxCurrentShunt((float)MAX_EXPECTED_CURRENT_A, globalShuntTrk > 0.001f ? globalShuntTrk : SHUNT_RESISTOR_OHM);
            inaTrackerFound = true;
            inaTrackerAddr = trkAddrs[k];
            i2cErr41 = (trkAddrs[k] == 0x41) ? 0 : i2cErr41;
            Serial.printf(">> [INA226 #1 AUTO-RECOVER] Phat hien INA226 Tracker tai 0x%02X!\n", trkAddrs[k]);
            break;
          }
        }
      }
      if (!inaStaticFound) {
        Wire.beginTransmission(0x40);
        if (Wire.endTransmission() == 0) {
          inaStatic = INA226(0x40, &Wire);
          inaStatic.begin();
          inaStatic.setMaxCurrentShunt((float)MAX_EXPECTED_CURRENT_A, globalShuntSta > 0.001f ? globalShuntSta : SHUNT_RESISTOR_OHM);
          inaStaticFound = true;
          inaStaticAddr = 0x40;
          i2cErr40 = 0;
          Serial.println(">> [INA226 #2 AUTO-RECOVER] Phat hien INA226 Static tai 0x40!");
        }
      }
    }

    if (inaTrackerFound) {
      voltTrkLive = inaTracker.getBusVoltage();
      // Đọc dòng trực tiếp từ Shunt Voltage vi sai (I = V_shunt / R_shunt)
      // Không bị phụ thuộc vào thanh ghi Calibration, không bao giờ bị khóa về 0!
      float vShuntTrk = inaTracker.getShuntVoltage(); // đơn vị Volt
      float cTrk = vShuntTrk / (globalShuntTrk > 0.001f ? globalShuntTrk : 0.100f);
      if (cTrk < 0.0f) cTrk = -cTrk; // Chống ngược cực IN+ / IN-
      if (cTrk < 0.0001f) {
        float libCurr = inaTracker.getCurrent();
        if (libCurr < 0.0f) libCurr = -libCurr;
        cTrk = libCurr;
      }
      currTrkLive = cTrk;
      pwrTrkLive = voltTrkLive * currTrkLive;
    }
    if (inaStaticFound) {
      voltStaLive = inaStatic.getBusVoltage();
      float vShuntSta = inaStatic.getShuntVoltage();
      float cSta = vShuntSta / (globalShuntSta > 0.001f ? globalShuntSta : 0.100f);
      if (cSta < 0.0f) cSta = -cSta;
      if (cSta < 0.0001f) {
        float libCurr = inaStatic.getCurrent();
        if (libCurr < 0.0f) libCurr = -libCurr;
        cSta = libCurr;
      }
      currStaLive = cSta;
      pwrStaLive = voltStaLive * currStaLive;
    }
    xSemaphoreGive(i2cMutex);
  }

  // Tích lũy mẫu thống kê cho cửa sổ 1 phút (Mục 9)
  minVTrkSum += voltTrkLive;
  minITrkSum += currTrkLive;
  minPTrkSum += pwrTrkLive;
  if (pwrTrkLive > minPTrkPeak)
    minPTrkPeak = pwrTrkLive;

  minVStaSum += voltStaLive;
  minIStaSum += currStaLive;
  minPStaSum += pwrStaLive;
  if (pwrStaLive > minPStaPeak)
    minPStaPeak = pwrStaLive;
  minSamplesCount++;

  // 2. Tích phân năng lượng Wh theo dt thực tế (A4)
  unsigned long nowMs = millis();
  if (lastEnergyCalcTime > 0) {
    double dtHours = (double)(nowMs - lastEnergyCalcTime) / 3600000.0;
    if (dtHours > 0.0 && dtHours < 0.1) {
      energyWhTracker += (pwrTrkLive * dtHours);
      energyWhStatic += (pwrStaLive * dtHours);
    }
  }
  lastEnergyCalcTime = nowMs;

  // 3. Reset năng lượng về 0.0 lúc sang ngày mới 00:00:00 (A4)
  int y = 0, m = 0, d = 0, hh = 0, mm = 0, ss = 0;
  float tC = 25.0f;
  readDS3231(y, m, d, hh, mm, ss, tC);
  if (lastRtcDay != -1 && d != lastRtcDay) {
    Serial.printf(">> [ENERGY] Sang ngay moi (%02d/%02d) -> Reset Wh ve 0.0!\n",
                  d, m);
    energyWhTracker = 0.0;
    energyWhStatic = 0.0;
    lastMinuteWhTracker = 0.0;
    lastMinuteWhStatic = 0.0;
    prefs.putFloat("wh_trk", 0.0f);
    prefs.putFloat("wh_sta", 0.0f);
    prefs.putInt("wh_day", d);
  }
  lastRtcDay = d;

  // 4. Định kỳ mỗi 60 giây: Đóng gói 1 bản ghi MinuteRecord (Mục 2 & Mục 9)
  if (lastMinuteRecordTime == 0)
    lastMinuteRecordTime = nowMs;
  if (nowMs - lastMinuteRecordTime >= 60000) {
    lastMinuteRecordTime = nowMs;

    MinuteRecord rec;
    rec.epoch_ts = getRtcEpochUTC7();
    if (rec.epoch_ts == 0)
      rec.epoch_ts = (uint32_t)(nowMs / 1000);

    rec.delta_wh_trk = (float)(energyWhTracker - lastMinuteWhTracker);
    rec.delta_wh_sta = (float)(energyWhStatic - lastMinuteWhStatic);
    lastMinuteWhTracker = energyWhTracker;
    lastMinuteWhStatic = energyWhStatic;

    int samples = (minSamplesCount > 0) ? minSamplesCount : 1;
    rec.v_avg_trk = minVTrkSum / samples;
    rec.i_avg_trk = minITrkSum / samples;
    rec.p_avg_trk = minPTrkSum / samples;
    rec.p_peak_trk = minPTrkPeak;

    rec.v_avg_sta = minVStaSum / samples;
    rec.i_avg_sta = minIStaSum / samples;
    rec.p_avg_sta = minPStaSum / samples;
    rec.p_peak_sta = minPStaPeak;

    rec.rtc_temp = tC;
    rec.fsm_state = (uint8_t)systemFsmState;
    rec.sys_mode = (currentTrackSource != TRACK_SRC_OFF) ? 1 : 0;
    rec.flags = (!systemHomed ? 0x04 : 0x00);

    // Kiểm tra kết nối mạng để quyết định đẩy thẳng lên Firebase hay lưu hàng
    // đợi LittleFS
    if (WiFi.status() == WL_CONNECTED && Firebase.ready()) {
      char histPath[64];
      snprintf(histPath, sizeof(histPath), "/solar/history/%lu",
               (unsigned long)rec.epoch_ts);
      FirebaseJson hJson;
      hJson.set("epoch_ts", (double)rec.epoch_ts);
      hJson.set("wh_trk", rec.delta_wh_trk);
      hJson.set("wh_sta", rec.delta_wh_sta);
      hJson.set("v_trk", rec.v_avg_trk);
      hJson.set("i_trk", rec.i_avg_trk);
      hJson.set("p_trk", rec.p_avg_trk);
      hJson.set("p_peak_trk", rec.p_peak_trk);
      hJson.set("v_sta", rec.v_avg_sta);
      hJson.set("i_sta", rec.i_avg_sta);
      hJson.set("p_sta", rec.p_avg_sta);
      hJson.set("p_peak_sta", rec.p_peak_sta);
      hJson.set("rtc_temp", rec.rtc_temp);
      hJson.set("fsm_state", (int)rec.fsm_state);
      hJson.set("sys_mode", (int)rec.sys_mode);
      hJson.set("flags", (int)rec.flags);
      hJson.set("source", "device");
      safeUpdateNodeFbdo(histPath, &hJson, 3000);
    } else {
      // MẤT MẠNG: Đẩy bản ghi vào hàng đợi Offline LittleFS (Mục 2 & Mục 9)
      OfflineQueue.pushRecord(rec);
      Serial.printf(">> [OFFLINE QUEUE] Mat ket noi -> Da luu ban ghi %lu vao "
                    "LittleFS (Cho day: %u ban ghi)\n",
                    (unsigned long)rec.epoch_ts,
                    (unsigned int)OfflineQueue.getPendingCount());
    }

    // Reset bộ đệm thống kê 1 phút
    minVTrkSum = 0.0f;
    minITrkSum = 0.0f;
    minPTrkSum = 0.0f;
    minPTrkPeak = 0.0f;
    minVStaSum = 0.0f;
    minIStaSum = 0.0f;
    minPStaSum = 0.0f;
    minPStaPeak = 0.0f;
    minSamplesCount = 0;
  }

  // 5. Lưu NVS định kỳ mỗi 60s CHỈ KHI giá trị thay đổi (>= 0.01 Wh hoặc qua ngày mới) để tránh ghi/xóa Flash ban đêm gây gián đoạn XIP
  static double lastSavedTrk = -1.0;
  static double lastSavedSta = -1.0;
  static int lastSavedDay = -1;
  if (nowMs - lastEnergySaveTime >= 60000) {
    lastEnergySaveTime = nowMs;
    if (fabs(energyWhTracker - lastSavedTrk) >= 0.01 ||
        fabs(energyWhStatic - lastSavedSta) >= 0.01 ||
        (lastRtcDay != -1 && lastRtcDay != lastSavedDay)) {
      prefs.putFloat("wh_trk", (float)energyWhTracker);
      prefs.putFloat("wh_sta", (float)energyWhStatic);
      if (lastRtcDay != -1) {
        prefs.putInt("wh_day", lastRtcDay);
        lastSavedDay = lastRtcDay;
      }
      lastSavedTrk = energyWhTracker;
      lastSavedSta = energyWhStatic;
    }
  }
}

void scanI2CBus() {
  if (i2cMutex && xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(500)) != pdTRUE) {
    Serial.println(">> [I2C SCANNER] Bus I2C dang ban boi tac vu khac!");
    return;
  }

  Serial.println(
      ">> [I2C SCANNER] Bat dau quet bus I2C (SDA: GPIO 8, SCL: GPIO 9)...");
  int nDevices = 0;
  int consecutiveTimeouts = 0;
  String foundList = "";
  for (byte address = 1; address < 127; ++address) {
    Wire.beginTransmission(address);
    byte error = Wire.endTransmission();
    if (address == 0x68) i2cErr68 = (int)error;
    if (address == 0x40) i2cErr40 = (int)error;
    if (address == 0x41) i2cErr41 = (int)error;
    if (error == 5) {
      consecutiveTimeouts++;
      if (consecutiveTimeouts >= 5) {
        Serial.println("   [!] Bus I2C bi treo timeout lien tiep (err=5) -> Thoat quet nhanh, chi kiem tra 0x40/0x41/0x68!");
        const byte keyAddrs[3] = {0x40, 0x41, 0x68};
        for (int k = 0; k < 3; k++) {
          Wire.beginTransmission(keyAddrs[k]);
          byte kErr = Wire.endTransmission();
          if (keyAddrs[k] == 0x40) i2cErr40 = (int)kErr;
          if (keyAddrs[k] == 0x41) i2cErr41 = (int)kErr;
          if (keyAddrs[k] == 0x68) i2cErr68 = (int)kErr;
        }
        break;
      }
    } else {
      consecutiveTimeouts = 0;
    }
    if (error == 0) {
      char hexBuf[8];
      snprintf(hexBuf, sizeof(hexBuf), "0x%02X", address);
      if (foundList.length() > 0) foundList += ",";
      foundList += hexBuf;
      Serial.printf("   [+] Tim thay thiet bi tai 0x%02X: ", address);
      if (address == 0x68)
        Serial.print("RTC DS3231 [CHIP CHINH]");
      else if (address == 0x57 || address == 0x50)
        Serial.print("EEPROM AT24C32 (tren module RTC)");
      else if (address == 0x41 || address == 0x45 || address == 0x44)
        Serial.print("INA226 #1 (Tam Xoay Tracker)");
      else if (address == 0x40)
        Serial.print("INA226 #2 (Tam Co Dinh Static - Mac dinh A0/A1 ho)");
      else
        Serial.print("Thiet bi I2C");
      Serial.println();
      nDevices++;
    }
    yield();
  }
  i2cScanCount = nDevices;
  i2cScanSummary = (nDevices > 0) ? foundList : "NONE";
  if (nDevices == 0) {
    Serial.println("   [!] Khong tim thay thiet bi I2C nao tren bus.");
    Serial.println("   -> Kiem tra: Day VCC 3.3V, GND, SDA (G8) va SCL (G9) co "
                   "tiep xuc tot khong.");
  } else {
    Serial.printf(">> Tong cong tim thay: %d thiet bi I2C hoat dong tot!\n",
                  nDevices);
  }
  Serial.println();
  if (i2cMutex)
    xSemaphoreGive(i2cMutex);
}

void printRTCStatus() {
  int y, m, d, hh, mm, ss;
  float tC = 0.0f;
  if (readDS3231(y, m, d, hh, mm, ss, tC)) {
    Serial.printf(">> [RTC DS3231 LIVE] Gio: %02d:%02d:%02d | Ngay: "
                  "%02d/%02d/%04d | Nhiet do: %.2f °C\n\n",
                  hh, mm, ss, d, m, y, tC);
  } else {
    Serial.println(
        ">> [RTC DS3231] Chua ket noi duoc DS3231 tai dia chi 0x68.\n");
  }
}

// -------------------------------------------------------------------------
// 6. ĐỌC 4 CẢM BIẾN QUANG TEMT6000 & THUẬT TOÁN BÁM SÁNG
// (Cấu trúc OpticalData đã được định nghĩa chuẩn trong config.h)

OpticalData latestOpticalData = {};
static portMUX_TYPE optMux = portMUX_INITIALIZER_UNLOCKED;

OpticalData getLatestOpticalData() {
  portENTER_CRITICAL(&optMux);
  OpticalData d = latestOpticalData;
  portEXIT_CRITICAL(&optMux);
  return d;
}

// Bộ nhớ đệm cho bộ lọc EMA (Exponential Moving Average)
static float emaTop = 0.0f;
static float emaBot = 0.0f;
static float emaLft = 0.0f;
static float emaRgt = 0.0f;
static bool emaInitialized = false;

// Bộ nhớ đệm cửa sổ 3 mẫu cho bộ lọc trung vị (Median Filter chống xung gai đột
// ngột)
static uint16_t medBufTop[3] = {0, 0, 0};
static uint16_t medBufBot[3] = {0, 0, 0};
static uint16_t medBufLft[3] = {0, 0, 0};
static uint16_t medBufRgt[3] = {0, 0, 0};
static uint8_t medIdx = 0;

inline uint16_t getMedian3(uint16_t a, uint16_t b, uint16_t c) {
  if ((a <= b && b <= c) || (c <= b && b <= a))
    return b;
  if ((b <= a && a <= c) || (c <= a && a <= b))
    return a;
  return c;
}

OpticalData readOpticalSensors() {
  // 1. Oversampling 64 mẫu trong đúng 20 ms (2 chu kỳ điện lưới 50Hz / chớp đèn
  // 100Hz)
  const int SAMPLES = 64;
  uint32_t sumTop = 0, sumBot = 0, sumLft = 0, sumRgt = 0;

  for (int i = 0; i < SAMPLES; i++) {
    sumTop += analogRead(PIN_TEMT_TOP);
    sumBot += analogRead(PIN_TEMT_BOT);
    sumLft += analogRead(PIN_TEMT_LFT);
    sumRgt += analogRead(PIN_TEMT_RGT);
    delayMicroseconds(
        260); // Đọc 4 kênh ADC (~50us) + delay (260us) = ~310us * 64 ≈ 20 ms
  }

  uint16_t avgSampleTop = sumTop / SAMPLES;
  uint16_t avgSampleBot = sumBot / SAMPLES;
  uint16_t avgSampleLft = sumLft / SAMPLES;
  uint16_t avgSampleRgt = sumRgt / SAMPLES;

  // 2. Bộ lọc trung vị (Median Filter 3 mẫu) triệt tiêu hoàn toàn xung gai đột
  // biến
  medBufTop[medIdx] = avgSampleTop;
  medBufBot[medIdx] = avgSampleBot;
  medBufLft[medIdx] = avgSampleLft;
  medBufRgt[medIdx] = avgSampleRgt;
  medIdx = (medIdx + 1) % 3;

  uint16_t medTop = getMedian3(medBufTop[0], medBufTop[1], medBufTop[2]);
  uint16_t medBot = getMedian3(medBufBot[0], medBufBot[1], medBufBot[2]);
  uint16_t medLft = getMedian3(medBufLft[0], medBufLft[1], medBufLft[2]);
  uint16_t medRgt = getMedian3(medBufRgt[0], medBufRgt[1], medBufRgt[2]);

  // 3. Bộ lọc số mũ EMA (Exponential Moving Average, alpha = 0.25) làm mượt
  // phẳng tín hiệu
  if (!emaInitialized) {
    emaTop = medTop;
    emaBot = medBot;
    emaLft = medLft;
    emaRgt = medRgt;
    emaInitialized = true;
  } else {
    emaTop = EMA_ALPHA * medTop + (1.0f - EMA_ALPHA) * emaTop;
    emaBot = EMA_ALPHA * medBot + (1.0f - EMA_ALPHA) * emaBot;
    emaLft = EMA_ALPHA * medLft + (1.0f - EMA_ALPHA) * emaLft;
    emaRgt = EMA_ALPHA * medRgt + (1.0f - EMA_ALPHA) * emaRgt;
  }

  OpticalData data;
  data.top = (int)(emaTop + 0.5f);
  data.bot = (int)(emaBot + 0.5f);
  data.lft = (int)(emaLft + 0.5f);
  data.rgt = (int)(emaRgt + 0.5f);
  data.diffAz = data.lft - data.rgt;
  data.diffEl = data.top - data.bot;
  data.avg = (data.top + data.bot + data.lft + data.rgt) / 4;

  // 4. Chuẩn hóa sai số quang học: (L - R)/(L + R) và (T - B)/(T + B)
  float sumAz = (float)(data.lft + data.rgt);
  float sumEl = (float)(data.top + data.bot);

  data.normDiffAz = (sumAz > 20.0f) ? ((float)data.diffAz / sumAz) : 0.0f;
  data.normDiffEl = (sumEl > 20.0f) ? ((float)data.diffEl / sumEl) : 0.0f;
  data.timestamp = getRtcEpochUTC7();
  if (data.timestamp == 0)
    data.timestamp = (uint32_t)(millis() / 1000);

  portENTER_CRITICAL(&optMux);
  latestOpticalData = data;
  portEXIT_CRITICAL(&optMux);
  return data;
}

void printOpticalSensors() {
  OpticalData opt = getLatestOpticalData();
  Serial.printf(">> [TEMT6000 FILTERED] TOP: %4d | BOT: %4d | LFT: %4d | RGT: "
                "%4d | AVG: %4d\n",
                opt.top, opt.bot, opt.lft, opt.rgt, opt.avg);
  Serial.printf("   [CHUAN HOA] dAZ_norm: %+6.3f (%+5.1f%%) | dEL_norm: %+6.3f "
                "(%+5.1f%%) | Vung chet: ±%.1f%% | Nguong nhich: ±%.1f%%\n",
                opt.normDiffAz, opt.normDiffAz * 100.0f, opt.normDiffEl,
                opt.normDiffEl * 100.0f, OPTICAL_NORM_DEADBAND * 100.0f,
                OPTICAL_FINE_THRESHOLD * 100.0f);
  Serial.printf(
      "   -> CHE DO BAM QUANG [O]: %s\n",
      autoOpticalTracking
          ? "DANG BAT (ON) - Chay lien tuc (>15%) & Nhich vi chinh (5%-15%)"
          : "DANG TAT (OFF) - Hay bam phim [O] tren ban phim de BAT!");
  if (opt.avg < OPTICAL_NIGHT_THRESHOLD) {
    Serial.printf("   [!] CHU Y: Do sang trung binh AVG=%d < %d (Nguong toi). "
                  "Can soi den sang hon de he thong bat dau quay!\n",
                  opt.avg, OPTICAL_NIGHT_THRESHOLD);
  } else if (fabs(opt.normDiffAz) <= OPTICAL_NORM_DEADBAND &&
             fabs(opt.normDiffEl) <= OPTICAL_NORM_DEADBAND) {
    Serial.printf("   [i] CAN BANG: Ca 2 truc deu nam trong vung chet (<= "
                  "%.1f%%) -> Gian pin dang can bang hoan hao.\n",
                  OPTICAL_NORM_DEADBAND * 100.0f);
  } else {
    Serial.printf("   [+] CO LECH SANG: dAZ=%+5.1f%%, dEL=%+5.1f%% -> ",
                  opt.normDiffAz * 100.0f, opt.normDiffEl * 100.0f);
    if (fabs(opt.normDiffAz) > OPTICAL_FINE_THRESHOLD ||
        fabs(opt.normDiffEl) > OPTICAL_FINE_THRESHOLD) {
      Serial.println("Chay LIEN TUC ca 2 dong co den khi gan deu!");
    } else {
      Serial.println("Gan deu -> Nhich vi chinh tung buoc nho!");
    }
  }
}

// -------------------------------------------------------------------------
// 6B. HÀM ĐIỀU KHIỂN VỊ TRÍ GÓC (POSITION CONTROLLER) & THIÊN VĂN HYBRID (MỤC
// 3, 4, 5, 6)
// -------------------------------------------------------------------------
inline float clampVal(float val, float minVal, float maxVal) {
  if (val < minVal)
    return minVal;
  if (val > maxVal)
    return maxVal;
  return val;
}

// -------------------------------------------------------------------------
// THUẬT TOÁN TỐI ƯU HÓA BẦY ĐÀN (PSO) ONLINE TRÊN RAM & BỘ SUY LUẬN MỜ
// FUZZY-PID
// -------------------------------------------------------------------------
struct PsoParams {
  float kp;
  float ki;
  float kd;
  float cost;
};

const int PSO_SWARM_SIZE = CFG_PSO_SWARM_SIZE;
const int PSO_MAX_ITER = CFG_PSO_MAX_ITERATIONS;
const float PSO_W_INERTIA = CFG_PSO_W_INERTIA;
const float PSO_C1_COG = CFG_PSO_C1_COGNITIVE;
const float PSO_C2_SOC = CFG_PSO_C2_SOCIAL;

PsoParams gBestAz = {3.05f, 0.104f, 1.13f, FLT_MAX};
PsoParams gBestEl = {3.51f, 0.114f, 1.36f, FLT_MAX};
uint32_t psoRunTimeMs = 0;
int psoCurrentIter = 0;
bool psoHasConverged = false;
bool psoTimedOut = false;

float evaluateFitness(float kp, float ki, float kd) {
  const float dt = CFG_PSO_SIM_DT_SEC;
  const float invDt = 1.0f / dt;
  const int steps = (int)(CFG_PSO_SIM_DURATION_SEC * invDt + 0.5f);
  const float tauM = 0.14f;
  const float invTauM = 1.0f / tauM;
  const float Ka = 3.6f;
  const float Dv = 1.8f;
  const float dF = 0.20f;
  const float uMax = 3.0f;

  float theta = 0.0f;
  float omega = 0.0f;
  float uAct = 0.0f;
  float integral = 0.0f;
  float prevE = 1.0f;

  float itae = 0.0f;
  float maxOs = 0.0f;
  float u2Int = 0.0f;
  float satPen = 0.0f;
  float settleT = CFG_PSO_SIM_DURATION_SEC;

  for (int k = 1; k <= steps; k++) {
    float t = (float)k * dt;
    float e = 1.0f - theta;
    float deriv = (e - prevE) * invDt;
    prevE = e;

    integral += e * dt;
    if (integral > 2.0f) {
      integral = 2.0f;
    } else if (integral < -2.0f) {
      integral = -2.0f;
    }

    float uRaw = kp * e + ki * integral + kd * deriv;
    float u = uRaw;
    if (uRaw > uMax) {
      satPen += (uRaw - uMax) * dt;
      u = uMax;
    } else if (uRaw < -uMax) {
      satPen += (-uMax - uRaw) * dt;
      u = -uMax;
    }

    u2Int += u * u * dt;
    uAct += (u - uAct) * invTauM * dt;
    float acc = Ka * uAct - Dv * omega - dF;
    omega += acc * dt;
    theta += omega * dt;

    float eNew = 1.0f - theta;
    if (!isfinite(eNew) || fabsf(eNew) > 10.0f) {
      return CFG_FITNESS_PENALTY_INSTABILITY;
    }

    itae += t * fabsf(eNew) * dt;
    if (eNew < 0.0f && (-eNew) > maxOs) {
      maxOs = -eNew;
    }
    if (fabsf(eNew) > 0.02f) {
      settleT = t;
    }
  }

  return CFG_FITNESS_W_ITAE * itae +
         CFG_FITNESS_W_OVERSHOOT * maxOs +
         CFG_FITNESS_W_SETTLING_TIME * settleT +
         CFG_FITNESS_W_CONTROL_EFFORT * u2Int +
         CFG_FITNESS_W_SATURATION * satPen;
}

void runPsoOptimization() {
  unsigned long startT = millis();
  Serial.println("\n>>> [PSO] Kich hoat toi uu hoa bay dan (PSO N=20, K=50, mo hinh bac 3)...");

  gBestAz.cost = FLT_MAX;
  psoTimedOut = false;

  uint32_t rng = esp_random() ^ (uint32_t)micros();
  if (rng == 0U) rng = 0xA5A51234U;
  auto nextRand01 = [&rng]() -> float {
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return (float)(rng & 0x00FFFFFFU) * (1.0f / 16777216.0f);
  };

  const float bMin[3] = {1.0f, 0.01f, 0.1f};
  const float bMax[3] = {6.0f, 0.50f, 3.0f};
  float vMax[3];
  for (int d = 0; d < 3; d++) {
    vMax[d] = 0.20f * (bMax[d] - bMin[d]);
  }

  float pPos[PSO_SWARM_SIZE][3];
  float pVel[PSO_SWARM_SIZE][3];
  float pBestPos[PSO_SWARM_SIZE][3];
  float pBestCost[PSO_SWARM_SIZE];

  for (int i = 0; i < PSO_SWARM_SIZE; i++) {
    for (int d = 0; d < 3; d++) {
      pPos[i][d] = bMin[d] + nextRand01() * (bMax[d] - bMin[d]);
      pVel[i][d] = (nextRand01() - 0.5f) * vMax[d];
      pBestPos[i][d] = pPos[i][d];
    }

    pBestCost[i] = evaluateFitness(pPos[i][0], pPos[i][1], pPos[i][2]);

    if (pBestCost[i] < gBestAz.cost) {
      gBestAz.cost = pBestCost[i];
      gBestAz.kp = pPos[i][0];
      gBestAz.ki = pPos[i][1];
      gBestAz.kd = pPos[i][2];
    }
  }

  int completedIter = 0;
  for (int iter = 0; iter < PSO_MAX_ITER; iter++) {
    if (millis() - startT >= (unsigned long)CFG_PSO_ONLINE_TIMEOUT_MS) {
      psoTimedOut = true;
      break;
    }
    for (int i = 0; i < PSO_SWARM_SIZE; i++) {
      const float gBestArr[3] = {gBestAz.kp, gBestAz.ki, gBestAz.kd};
      for (int d = 0; d < 3; d++) {
        float r1 = nextRand01();
        float r2 = nextRand01();
        float v = PSO_W_INERTIA * pVel[i][d] +
                  PSO_C1_COG * r1 * (pBestPos[i][d] - pPos[i][d]) +
                  PSO_C2_SOC * r2 * (gBestArr[d] - pPos[i][d]);
        if (v > vMax[d]) v = vMax[d];
        else if (v < -vMax[d]) v = -vMax[d];
        pVel[i][d] = v;

        float x = pPos[i][d] + v;
        if (x < bMin[d]) {
          x = bMin[d];
          pVel[i][d] *= -0.5f;
        } else if (x > bMax[d]) {
          x = bMax[d];
          pVel[i][d] *= -0.5f;
        }
        pPos[i][d] = x;
      }

      float currentCost = evaluateFitness(pPos[i][0], pPos[i][1], pPos[i][2]);
      if (currentCost < pBestCost[i]) {
        pBestCost[i] = currentCost;
        pBestPos[i][0] = pPos[i][0];
        pBestPos[i][1] = pPos[i][1];
        pBestPos[i][2] = pPos[i][2];
        if (currentCost < gBestAz.cost) {
          gBestAz.cost = currentCost;
          gBestAz.kp = pPos[i][0];
          gBestAz.ki = pPos[i][1];
          gBestAz.kd = pPos[i][2];
        }
      }
    }
    completedIter = iter + 1;
  }

  gBestEl.kp = gBestAz.kp * 1.15f;
  gBestEl.ki = gBestAz.ki * 1.10f;
  gBestEl.kd = gBestAz.kd * 1.20f;
  gBestEl.cost = gBestAz.cost * 1.05f;

  bool validConvergence = isfinite(gBestAz.cost) && (gBestAz.cost < 100.0f);
  if (validConvergence) {
    prefs.putFloat("pso_kp", gBestAz.kp);
    prefs.putFloat("pso_ki", gBestAz.ki);
    prefs.putFloat("pso_kd", gBestAz.kd);
    prefs.putFloat("pso_j", gBestAz.cost);
    prefs.putUInt("pso_ver", 2U);
  }

  psoRunTimeMs = (uint32_t)(millis() - startT);
  psoCurrentIter = completedIter;
  psoHasConverged = validConvergence;

  Serial.printf(">>> [PSO COMPLETE in %lu ms | N=%d, iter=%d/%d%s] Cost J = %.4f\n",
                (unsigned long)psoRunTimeMs, PSO_SWARM_SIZE, completedIter,
                PSO_MAX_ITER, psoTimedOut ? " TIMEOUT" : "", gBestAz.cost);
  Serial.printf("    Tham so toi uu Azimuth  : Kp=%.3f, Ki=%.3f, Kd=%.3f\n",
                gBestAz.kp, gBestAz.ki, gBestAz.kd);
  Serial.printf("    Tham so toi uu Elevation: Kp=%.3f, Ki=%.3f, Kd=%.3f\n\n",
                gBestEl.kp, gBestEl.ki, gBestEl.kd);
}

struct FuzzyOutput {
  float deltaKp;
  float deltaKi;
  float deltaKd;
  char activeRule[48];
};

FuzzyOutput computeFuzzyAdjustment(float eNorm, float deNorm) {
  FuzzyOutput out;
  if (!isfinite(eNorm)) eNorm = 0.0f;
  if (!isfinite(deNorm)) deNorm = 0.0f;
  eNorm = clampVal(eNorm, -1.0f, 1.0f);
  deNorm = clampVal(deNorm, -1.0f, 1.0f);

  enum FuzzySet : uint8_t {
    FZ_NB = 0, FZ_NM = 1, FZ_NS = 2, FZ_ZE = 3, FZ_PS = 4, FZ_PM = 5, FZ_PB = 6
  };
  static const char *const LBL[7] = {"NB", "NM", "NS", "ZE", "PS", "PM", "PB"};
  static const float CENTERS[7] = {
      -1.0f, -2.0f / 3.0f, -1.0f / 3.0f, 0.0f, 1.0f / 3.0f, 2.0f / 3.0f, 1.0f
  };
  static const float OUT_DKP[7] = {-0.85f, -0.55f, -0.30f, 0.00f, 0.35f, 0.60f, 0.85f};
  static const float OUT_DKI[7] = {-0.040f, -0.025f, -0.010f, 0.000f, 0.010f, 0.022f, 0.035f};
  static const float OUT_DKD[7] = {-0.30f, -0.20f, -0.10f, 0.00f, 0.15f, 0.25f, 0.30f};

  static const uint8_t RULE_KP[7][7] = {
      {FZ_PB, FZ_PB, FZ_PB, FZ_PM, FZ_PM, FZ_PS, FZ_PS},
      {FZ_PB, FZ_PM, FZ_PM, FZ_PM, FZ_PS, FZ_PS, FZ_ZE},
      {FZ_PM, FZ_PM, FZ_PS, FZ_PS, FZ_ZE, FZ_ZE, FZ_NS},
      {FZ_PS, FZ_PS, FZ_ZE, FZ_NS, FZ_ZE, FZ_PS, FZ_PS},
      {FZ_NS, FZ_ZE, FZ_ZE, FZ_PS, FZ_PS, FZ_PM, FZ_PM},
      {FZ_ZE, FZ_PS, FZ_PS, FZ_PM, FZ_PM, FZ_PM, FZ_PB},
      {FZ_PS, FZ_PS, FZ_PM, FZ_PM, FZ_PB, FZ_PB, FZ_PB}
  };
  static const uint8_t RULE_KI[7][7] = {
      {FZ_NB, FZ_NB, FZ_NB, FZ_NM, FZ_NM, FZ_NS, FZ_NS},
      {FZ_NB, FZ_NB, FZ_NM, FZ_NM, FZ_NS, FZ_NS, FZ_ZE},
      {FZ_NM, FZ_NM, FZ_NS, FZ_NS, FZ_ZE, FZ_ZE, FZ_PS},
      {FZ_NS, FZ_NS, FZ_ZE, FZ_PB, FZ_ZE, FZ_NS, FZ_NS},
      {FZ_PS, FZ_ZE, FZ_ZE, FZ_NS, FZ_NS, FZ_NM, FZ_NM},
      {FZ_ZE, FZ_NS, FZ_NS, FZ_NM, FZ_NM, FZ_NB, FZ_NB},
      {FZ_NS, FZ_NS, FZ_NM, FZ_NM, FZ_NB, FZ_NB, FZ_NB}
  };
  static const uint8_t RULE_KD[7][7] = {
      {FZ_PS, FZ_PS, FZ_ZE, FZ_ZE, FZ_ZE, FZ_NS, FZ_NS},
      {FZ_PS, FZ_PS, FZ_ZE, FZ_ZE, FZ_NS, FZ_NS, FZ_NS},
      {FZ_ZE, FZ_ZE, FZ_NS, FZ_NS, FZ_NS, FZ_NS, FZ_ZE},
      {FZ_NS, FZ_NS, FZ_NS, FZ_PB, FZ_NS, FZ_NS, FZ_NS},
      {FZ_ZE, FZ_NS, FZ_NS, FZ_NS, FZ_NS, FZ_ZE, FZ_ZE},
      {FZ_NS, FZ_NS, FZ_NS, FZ_ZE, FZ_ZE, FZ_PS, FZ_PS},
      {FZ_NS, FZ_NS, FZ_ZE, FZ_ZE, FZ_ZE, FZ_PS, FZ_PS}
  };

  float muE[7];
  float muDe[7];
  const float invH = 3.0f;
  for (int k = 0; k < 7; k++) {
    float dE = fabsf(eNorm - CENTERS[k]) * invH;
    muE[k] = (dE < 1.0f) ? (1.0f - dE) : 0.0f;
    float dDe = fabsf(deNorm - CENTERS[k]) * invH;
    muDe[k] = (dDe < 1.0f) ? (1.0f - dDe) : 0.0f;
  }

  float wSum = 0.0f;
  float sumKp = 0.0f;
  float sumKi = 0.0f;
  float sumKd = 0.0f;
  float bestW = -1.0f;
  int bestI = FZ_ZE;
  int bestJ = FZ_ZE;

  for (int i = 0; i < 7; i++) {
    if (muE[i] <= 0.0f) continue;
    for (int j = 0; j < 7; j++) {
      if (muDe[j] <= 0.0f) continue;
      float w = fminf(muE[i], muDe[j]);
      wSum += w;
      sumKp += w * OUT_DKP[RULE_KP[i][j]];
      sumKi += w * OUT_DKI[RULE_KI[i][j]];
      sumKd += w * OUT_DKD[RULE_KD[i][j]];
      if (w > bestW) {
        bestW = w;
        bestI = i;
        bestJ = j;
      }
    }
  }

  if (wSum > 1e-6f) {
    float invW = 1.0f / wSum;
    out.deltaKp = sumKp * invW;
    out.deltaKi = sumKi * invW;
    out.deltaKd = sumKd * invW;
  } else {
    out.deltaKp = -0.30f;
    out.deltaKi = 0.035f;
    out.deltaKd = 0.30f;
  }

  snprintf(out.activeRule, sizeof(out.activeRule), "R%02d: %s x %s -> %s/%s/%s",
           bestI * 7 + bestJ + 1, LBL[bestI], LBL[bestJ],
           LBL[RULE_KP[bestI][bestJ]], LBL[RULE_KI[bestI][bestJ]],
           LBL[RULE_KD[bestI][bestJ]]);
  return out;
}

// Vòng điều khiển vị trí góc đóng vòng qua Encoder (Mục 3)
// Nhận góc mục tiêu (độ), kiểm tra vùng chết backlash (mặc định ±0.45° ~ 3
// counts)
bool stepPositionControl(int axis, float targetDeg, uint32_t speedHz) {
  FastAccelStepper *s = (axis == 1) ? stepper1 : stepper2;
  if (!s)
    return false;

  float deadbandDeg = ParamRegistry.get("POS_PID_DEADBAND_DEG", 0.45f);
  float degPerCount = getDegPerCount();
  float pulsesPerCount = getPulsesPerCount();

  if (axis == 1) {
    // Trục 1: Azimuth (Phi). Home = 0.0°, Giới hạn mềm = CFG_I_AZ_MAX_SOFT_LIMIT_DEG
    if (!homedAz) {
      Serial.println(">> [CHAN AN TOAN] Truc 1 (Azimuth) chua duoc Homing! Tu choi dieu khien.");
      return false;
    }
    float maxLimit = CFG_I_AZ_MAX_SOFT_LIMIT_DEG;
    float safeMax = maxLimit - 0.2f;
    targetDeg = clampVal(targetDeg, 0.0f, safeMax);
    float curDeg = getAngleDeg1();
    float errDeg = targetDeg - curDeg;

    static float prevErrDeg1 = 0.0f;
    float dErr1 = errDeg - prevErrDeg1;
    prevErrDeg1 = errDeg;
    float eNorm1 = clampVal(errDeg / 6.0f, -1.0f, 1.0f);
    float deNorm1 = clampVal(dErr1 / 3.0f, -1.0f, 1.0f);
    FuzzyOutput fz1 = computeFuzzyAdjustment(eNorm1, deNorm1);
    float kpEff1 = fmaxf(1.0f, gBestAz.kp + fz1.deltaKp);
    if (speedHz == 0) {
      float baseSpd = ParamRegistry.get("POS_STEP_SPEED_HZ", 1000.0f);
      float kpBase1 = (gBestAz.kp > 1.0f) ? gBestAz.kp : 3.05f;
      speedHz =
          (uint32_t)constrain(baseSpd * (kpEff1 / kpBase1), 600.0f, 1200.0f);
    }

    if (fabs(errDeg) <= deadbandDeg ||
        (targetDeg >= safeMax - 0.3f && curDeg >= safeMax - deadbandDeg)) {
      if (s->isRunning())
        s->stopMove();
      return true; // Đã đạt vị trí cân bằng trong dải chết hoặc đã chạm góc max an toàn
    }

    if (errDeg > 0.0f) {
      // Cần tăng góc -> Quay ra xa Home (DIR_AWAY_HOME)
      m1MovingAwayFromHome = true;
      if (curDeg >= safeMax || !checkMotionAllowed(1, 1)) {
        if (s->isRunning())
          s->stopMove();
        return true;
      }
    } else {
      // Cần giảm góc -> Quay về phía Home (DIR_TOWARD_HOME)
      m1MovingAwayFromHome = false;
      if (isHome1Triggered() || curDeg <= 0.0f || !checkMotionAllowed(1, -1)) {
        if (s->isRunning())
          s->stopMove();
        return false;
      }
    }

    // Tạm chạy Open-Loop Step Tracking trên Trục 1 (bỏ resync từ Encoder 1)

    int32_t targetSteps = (int32_t)((targetDeg / degPerCount) * pulsesPerCount);
    int32_t maxSteps = (int32_t)((safeMax / degPerCount) * pulsesPerCount);
    if (targetSteps < 0) targetSteps = 0;
    if (targetSteps > maxSteps) targetSteps = maxSteps;

    m1LastTargetAzDeg = targetDeg;
    s->setSpeedInHz(speedHz);
    s->setAcceleration(stepperAccel);
    s->moveTo(targetSteps);
    return true;
  } else {
    // Trục 2: Vít me bước 8mm -> targetDeg là góc nghiêng có dấu [-30.0° chiều .. 0.0° Zenith .. +60.0° sáng tại CTHT 2]
    if (!homedEl) {
      Serial.println(">> [CHAN AN TOAN] Truc 2 (Elevation) chua duoc Homing! Tu choi dieu khien.");
      return false;
    }
    float minTilt = EL_MIN_SAFE_TILT_DEG; // Giới hạn an toàn phía chiều (-30° tại Cnt=66174)
    float maxTilt = EL_MAX_SAFE_TILT_DEG; // Giới hạn an toàn phía sáng (+60° tại CTHT 2, Cnt=0)
    targetDeg = clampVal(targetDeg, minTilt, maxTilt);
    float curTilt = getAxis2TiltSignedDeg();
    float errDeg = targetDeg - curTilt;

    static float prevErrDeg2 = 0.0f;
    float dErr2 = errDeg - prevErrDeg2;
    prevErrDeg2 = errDeg;
    float eNorm2 = clampVal(errDeg / 6.0f, -1.0f, 1.0f);
    float deNorm2 = clampVal(dErr2 / 3.0f, -1.0f, 1.0f);
    FuzzyOutput fz2 = computeFuzzyAdjustment(eNorm2, deNorm2);
    float kpEff2 = fmaxf(1.0f, gBestEl.kp + fz2.deltaKp);
    if (speedHz == 0) {
      float kpBase2 = (gBestEl.kp > 1.0f) ? gBestEl.kp : 3.51f;
      speedHz = (uint32_t)constrain(
          (float)EL_TRACK_BASE_SPEED_HZ * (kpEff2 / kpBase2),
          (float)EL_TRACK_MIN_SPEED_HZ,
          (float)EL_TRACK_MAX_SPEED_HZ);
    }

    if (fabs(errDeg) <= deadbandDeg ||
        (targetDeg <= minTilt + 0.3f && curTilt <= minTilt + deadbandDeg) ||
        (targetDeg >= maxTilt - 0.3f && curTilt >= maxTilt - deadbandDeg)) {
      if (s->isRunning())
        s->stopMove();
      return true;
    }

    if (errDeg > 0.0f) {
      // Cần tăng góc nghiêng về phía sáng (+60°) -> Quay về phía CTHT 2 (DIR_TOWARD_HOME, COUNT_DOWN)
      m2MovingAwayFromHome = false;
      if (isHome2Triggered() || curTilt >= maxTilt || !checkMotionAllowed(2, -1)) {
        if (s->isRunning())
          s->stopMove();
        return true;
      }
    } else {
      // Cần giảm góc nghiêng sang phía chiều (-30°) -> Quay ra xa CTHT 2 (DIR_AWAY_HOME, COUNT_UP)
      m2MovingAwayFromHome = true;
      if (curTilt <= minTilt || !checkMotionAllowed(2, 1)) {
        if (s->isRunning())
          s->stopMove();
        return true;
      }
    }

    float ppcEl = getPulsesPerCountEl(); // 2.0 xung/count
    if (!s->isRunning()) {
      int32_t encStepPos = (int32_t)((float)abs(getEncoderCount2()) * ppcEl);
      if (abs(s->getCurrentPosition() - encStepPos) > (int32_t)(5.0f * ppcEl)) {
        s->forceStopAndNewPosition(encStepPos);
      }
    }

    int32_t targetCnt = tiltSignedDegToCount2(targetDeg);
    int32_t targetSteps = (int32_t)((float)targetCnt * ppcEl);
    int32_t maxSteps = (int32_t)((float)EL_SCREW_MAX_COUNTS * ppcEl);
    if (targetSteps < 0) targetSteps = 0;
    if (targetSteps > maxSteps) targetSteps = maxSteps;

    m2LastTargetTiltDeg = targetDeg;
    s->setSpeedInHz(speedHz);
    s->setAcceleration(EL_TRACK_ACCEL_HZ_S);
    s->moveTo(targetSteps);
    return true;
  }
}

// Helper tính góc mục tiêu NOAA Feedforward theo thời gian chỉ định (dùng chung cho Tracking & Timelapse)
void computeNoaaAxisFeedforwardForTime(int y, int m, int d, int hh, int mm,
                                         int ss, float &phiFeedforward,
                                         float &elTiltRef, float &azSun,
                                         float &elSun, float &zenithSun,
                                         bool &isDaylight) {
  double lat = (double)ParamRegistry.get("PANEL_LATITUDE", 10.78816f);
  double lon = (double)ParamRegistry.get("PANEL_LONGITUDE", 106.66617f);
  double tz = (double)ParamRegistry.get("TIMEZONE_OFFSET", 7.0f);

  solar::SolarPosition pos =
      solar::SolarEphemeris::calculate(y, m, d, hh, mm, ss, tz, lat, lon);
  azSun = (float)pos.azimuth_deg;
  elSun = (float)pos.elevation_deg;
  zenithSun = (float)pos.zenith_deg;
  isDaylight = pos.is_daylight;

  solar::AxisTarget outAz, outEl;
  solar::SolarGeometry::computeAxisTargets(
      pos, outAz, outEl, CFG_G_AZ_HOME_SW_DEG, 50.0f);

  float baseAz = CFG_G_AZ_HOME_SW_DEG;
  float maxAzLimit = CFG_I_AZ_MAX_SOFT_LIMIT_DEG;
  float flipAz = (maxAzLimit >= 180.0f)
                     ? baseAz
                     : (baseAz + (180.0f - maxAzLimit) * 0.5f);

  phiFeedforward = outAz.final_ref_deg;
  if (azSun > baseAz && azSun <= flipAz) {
    phiFeedforward = 0.0f;
  }
  phiFeedforward = clampVal(phiFeedforward, 0.0f, maxAzLimit);

  float deltaZenith = 90.0f - elSun;
  if (deltaZenith < 0.0f) deltaZenith = 0.0f;
  float elTiltRaw = (azSun <= flipAz) ? (+deltaZenith) : (-deltaZenith);
  elTiltRef = clampVal(elTiltRaw, EL_MIN_SAFE_TILT_DEG, EL_MAX_SAFE_TILT_DEG);
}

// Tính toán góc mục tiêu từ thiên văn NOAA & Hợp nhất Hybrid (Mục 4 & 5)
bool computeSolarTrackingTargets(float &targetAz, float &targetEl, float &azSun,
                                 float &elSun, float &zenithSun, float &ws,
                                 bool &isDaylight) {
  int y = 0, m = 0, d = 0, hh = 0, mm = 0, ss = 0;
  float tC = 25.0f;
  if (!readDS3231(y, m, d, hh, mm, ss, tC)) {
    return false;
  }

  float phiFeedforward = 0.0f;
  float elTiltRef = 0.0f;
  computeNoaaAxisFeedforwardForTime(y, m, d, hh, mm, ss, phiFeedforward,
                                    elTiltRef, azSun, elSun, zenithSun,
                                    isDaylight);

  OpticalData opt = getLatestOpticalData();
  // Tính trọng số quang ws: mây mù/tối ngắt quang ws=0; trời nắng ws=1
  if (opt.avg < OPTICAL_NIGHT_THRESHOLD) {
    ws = 0.0f;
  } else if (opt.avg >= 500) {
    ws = 1.0f;
  } else {
    ws = (float)(opt.avg - OPTICAL_NIGHT_THRESHOLD) /
         (500.0f - OPTICAL_NIGHT_THRESHOLD);
  }

  if (currentTrackSource == TRACK_SRC_EPHEMERIS) {
    targetAz = phiFeedforward;
    targetEl = elTiltRef;
  } else if (currentTrackSource == TRACK_SRC_HYBRID) {
    float zSens = ParamRegistry.get("HYBRID_Z_SENSITIVITY", 15.0f);
    float z2Sat = ParamRegistry.get("HYBRID_Z2_SAT_DEG", 6.0f);
    float maxAzLimit = CFG_I_AZ_MAX_SOFT_LIMIT_DEG;

    float corrAz = clampVal(-ws * zSens * opt.normDiffAz, -z2Sat, z2Sat);
    float corrEl = clampVal(+ws * zSens * opt.normDiffEl, -z2Sat, z2Sat);

    targetAz = clampVal(phiFeedforward + corrAz, 0.0f, maxAzLimit);
    targetEl = clampVal(elTiltRef + corrEl, EL_MIN_SAFE_TILT_DEG, EL_MAX_SAFE_TILT_DEG);
  } else {
    targetAz = phiFeedforward;
    targetEl = elTiltRef;
  }

  liveSunAzimuth = azSun;
  liveSunElevation = elSun;
  liveTargetPhi = targetAz;
  liveTargetEpsilon = 90.0f - fabs(targetEl);

  return true;
}

// Đưa giàn pin về tư thế đỗ an toàn ban đêm / chống giông bão (Mục 6)
void parkPanels() {
  Serial.println("\n>> [PARK PANELS] Kich hoat che do do an toan ban dem / "
                 "chong gio bao...");
  systemFsmState = FSM_STATE_PARK;
  currentTrackSource = TRACK_SRC_OFF;
  autoOpticalTracking = false;

  Serial.println("   -> Dang dua Truc 2 ve nam ngang Zenith (0.0° tilt) va Azimuth ve "
                 "0.0° (Home)...");
  stepPositionControl(2, 0.0f, EL_TRACK_BASE_SPEED_HZ);
  stepPositionControl(1, 0.0f, 1500);

  telemetryDirty = true;
}

// -------------------------------------------------------------------------
// 7. IN TELEMETRY VÀ MENU
// -------------------------------------------------------------------------
const char *getStateStr(MotorState s) {
  switch (s) {
  case STATE_IDLE:
    return "DUNG";
  case STATE_MANUAL_TOWARD_HOME:
    return "CHAY-HOME";
  case STATE_MANUAL_AWAY_HOME:
    return "CHAY-XA";
  case STATE_AUTO_HOMING:
    return "AUTO-HOMING";
  case STATE_AUTO_SEEK_DEFAULT:
    return "SEEK-M(AUTO)";
  default:
    return "UNKNOWN";
  }
}

void printTelemetryIfChanged() {
  bool curHome1 = isHome1Triggered();
  bool curHome2 = isHome2Triggered();

  bool m1Running =
      (stateM1 != STATE_IDLE) || (stepper1 && stepper1->isRunning());
  bool m2Running =
      (stateM2 != STATE_IDLE) || (stepper2 && stepper2->isRunning());

  // Chỉ in khi:
  // - Trục đang chạy: theo dõi từng xung
  // - Trục đứng yên: chỉ cập nhật nếu lệch >= 2 counts (chống rung lắc 1-bit
  // nhấp nháy 0<->1 khi trục kia chạy)
  bool enc1Changed = m1Running ? (encoderCount1 != prevCount1)
                               : (abs(encoderCount1 - prevCount1) >= 2);
  bool enc2Changed = m2Running ? (encoderCount2 != prevCount2)
                               : (abs(encoderCount2 - prevCount2) >= 2);
  bool home1Changed = (curHome1 != prevHome1);
  bool home2Changed = (curHome2 != prevHome2);
  bool stateChanged = (stateM1 != prevState1) || (stateM2 != prevState2);
  bool axisChanged = (activeAxis != prevActiveAxis);

  bool isChanged = enc1Changed || enc2Changed || home1Changed || home2Changed ||
                   stateChanged || axisChanged;

  if (isChanged) {
    unsigned long minInterval = (m1Running || m2Running) ? 100 : 250;
    if (millis() - lastPrintTime >= minInterval) {
      lastPrintTime = millis();

      if (home1Changed) {
        Serial.println(
            curHome1
                ? "\n>> [CTHT 1 TRIGGERED] Cong tac 1 (GPIO 18) DANG CHAM "
                  "(LOW)!"
                : "\n>> [CTHT 1 RELEASED] Cong tac 1 (GPIO 18) DA NHA (HIGH)!");
      }
      if (home2Changed) {
        Serial.println(
            curHome2
                ? "\n>> [CTHT 2 TRIGGERED] Cong tac 2 (GPIO 21) DANG CHAM "
                  "(LOW)!"
                : "\n>> [CTHT 2 RELEASED] Cong tac 2 (GPIO 21) DA NHA (HIGH)!");
      }

      prevCount1 = encoderCount1;
      prevCount2 = encoderCount2;
      prevHome1 = curHome1;
      prevHome2 = curHome2;
      prevState1 = stateM1;
      prevState2 = stateM2;
      prevActiveAxis = activeAxis;

      float curPhi = getAngleDeg1();
      float compAz = getCompassAzimuth();
      float curEps = getElevationEpsilon();

      Serial.printf("[M1-AZ%s] Phi: %+6.2f° (La ban: %5.1f°) | Cnt: %6ld | "
                    "CTHT: %-4s | Def: %+.1f° | TT: %-11s\n",
                    (activeAxis == 1) ? "*" : " ", curPhi, compAz,
                    (long)encoderCount1, curHome1 ? "CHAM" : "HO",
                    hasDefault1 ? defaultDeg1 : 0.0f, getStateStr(stateM1));

      Serial.printf("[M2-EL%s] Epsilon: %5.1f° (Ngua: %+5.1f°) | Cnt: %6ld | "
                    "CTHT: %-4s | Def: %+.1f° | TT: %-11s\n",
                    (activeAxis == 2) ? "*" : " ", curEps, getAngleDeg2(),
                    (long)encoderCount2, curHome2 ? "CHAM" : "HO",
                    hasDefault2 ? defaultDeg2 : 0.0f, getStateStr(stateM2));
    }
  }
}

// -------------------------------------------------------------------------
// 8. ĐỒNG BỘ TELEMETRY LÊN FIREBASE REALTIME DATABASE (WEB DASHBOARD)
// -------------------------------------------------------------------------
void pushTelemetryToFirebase() {
  if (WiFi.status() != WL_CONNECTED)
    return;
  if (!Firebase.ready())
    return;

  OpticalData opt = getLatestOpticalData();

  float curPhi = getAngleDeg1();
  float curEpsilon = getElevationEpsilon();
  float compassAz = getCompassAzimuth();

  FirebaseJson trk;
  trk.set("phi", curPhi);
  trk.set("epsilon", curEpsilon);
  trk.set("azimuthAngle", compassAz);
  trk.set("elevationAngle", curEpsilon);
  trk.set("targetAzimuth", liveSunAzimuth);
  trk.set("targetElevation", liveSunElevation);
  trk.set("targetPhi", liveTargetPhi);
  trk.set("targetEpsilon", liveTargetEpsilon);
  trk.set("error_az_deg", liveTargetPhi - curPhi);
  trk.set("error_el_deg", liveTargetEpsilon - curEpsilon);
  int32_t hwEnc1Snap = 0;
  portENTER_CRITICAL(&encMux);
  hwEnc1Snap = hwEncoderCount1;
  portEXIT_CRITICAL(&encMux);

  trk.set("azEncoder", encoderCount1);
  trk.set("elEncoder", encoderCount2);
  trk.set("encoderPulses", encoderCount1);
  trk.set("enc1_hw_counts", (long)hwEnc1Snap);
  trk.set("enc1_a", digitalRead(M1_ENC_A_PIN));
  trk.set("enc1_b", digitalRead(M1_ENC_B_PIN));
  trk.set("enc2_a", digitalRead(M2_ENC_A_PIN));
  trk.set("enc2_b", digitalRead(M2_ENC_B_PIN));
  trk.set("uptime_s", (double)(millis() / 1000UL));
  trk.set("rst_reason", (int)esp_reset_reason());
  trk.set("prev_wdt_stage", (int)bootPrevWdtStage);
  trk.set("prev_wdt_uptime_s", (int)bootPrevWdtUptimeS);
  trk.set("prev_wdt_tel_stage", (int)bootPrevWdtTelStage);
  trk.set("prev_wdt_task0", bootPrevWdtTask0);
  trk.set("prev_wdt_task1", bootPrevWdtTask1);
  trk.set("free_heap", (int)ESP.getFreeHeap());
  trk.set("largest_heap_block", (int)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
  trk.set("wifi_rssi", (int)WiFi.RSSI());

  trk.set("ldrTop", opt.top);
  trk.set("ldrBottom", opt.bot);
  trk.set("ldrLeft", opt.lft);
  trk.set("ldrRight", opt.rgt);
  trk.set("normDiffAz", opt.normDiffAz);
  trk.set("normDiffEl", opt.normDiffEl);
  trk.set("zenith_eps", 90.0f);
  trk.set("def_deg2", defaultDeg2);

  bool h1 = isHome1Triggered();
  bool h2 = isHome2Triggered();
  trk.set("limitHome", h1);
  trk.set("limitHome2", h2);
  trk.set("isHomed", systemHomed);
  trk.set("homedAz", homedAz);
  trk.set("homedEl", homedEl);
  trk.set("homingFault", homingFault);
  trk.set("stallFaultM1", stallFaultM1);
  trk.set("stallFaultM2", stallFaultM2);
  trk.set("home_glitch_az", (int)homeGlitchCount1);
  trk.set("home_glitch_el", (int)homeGlitchCount2);
  trk.set("daily_homing_count", (int)dailyHomingCount);
  trk.set("last_homing_reason", lastHomingReason);
  trk.set("home_error_deg_az", homeErrorDeg1);
  trk.set("home_error_deg_el", homeErrorDeg2);
  trk.set("az_feedback", "HYBRID_HOLD_RECOVERY");
  trk.set("el_feedback", "CLOSED_LOOP");

  // Thong so co hoc & Gioi han mem (Bao ve phan cung va hien thi chuan)
  trk.set("k_enc_deg_per_pulse", getDegPerCount());
  trk.set("deg_per_count_az", getDegPerCount());
  trk.set("deg_per_count_el", getDegPerCount());
  trk.set("soft_min_az", 0.0f);
  trk.set("soft_max_az", getAzMaxSoftLimitDeg());
  trk.set("soft_min_el", getElMinSoftLimitDeg());
  trk.set("soft_max_el", getElMaxSoftLimitDeg());
  int32_t stepErrCntAz = (trackCyclePhase == TRACK_CYCLE_HOLD && holdHwEnc1Valid) ? lastAzWindCounts : 0;
  float stepErrDegAz = (trackCyclePhase == TRACK_CYCLE_HOLD && holdHwEnc1Valid) ? lastAzWindDeg : 0.0f;
  int32_t stepErrCntEl = 0;
  float stepErrDegEl = 0.0f;
  if (homedEl && stepper2) {
    int32_t expectedCntEl = (int32_t)lroundf((float)stepper2->getCurrentPosition() / getPulsesPerCountEl());
    stepErrCntEl = abs(getEncoderCount2()) - expectedCntEl;
    stepErrDegEl = getAxis2TiltSignedDeg() - count2ToTiltSignedDeg(expectedCntEl);
  }
  bool flagStepLoss = (homedAz && fabs(stepErrDegAz) >= 2.0f) || (homedEl && fabs(stepErrDegEl) >= 2.0f);
  trk.set("step_error_counts", (int)stepErrCntAz);
  trk.set("step_error_deg", stepErrDegAz);
  trk.set("step_error_counts_az", (int)stepErrCntAz);
  trk.set("step_error_deg_az", stepErrDegAz);
  trk.set("step_error_counts_el", (int)stepErrCntEl);
  trk.set("step_error_deg_el", stepErrDegEl);
  trk.set("flag_step_loss", flagStepLoss);

  // Trạng thái vận hành thực tế (A6, Mục 8: Chỉ hiện MOVE khi Encoder xác nhận
  // có chuyển động)
  bool m1MotorRunning = (stepper1 && stepper1->isRunning());
  bool m2MotorRunning = (stepper2 && stepper2->isRunning());
  bool encActuallyMoved = (abs(encoderCount1 - prevCount1) > 0 ||
                           abs(encoderCount2 - prevCount2) > 0);
  bool isMoving = (m1MotorRunning || m2MotorRunning) && encActuallyMoved;
  trk.set("mode", (currentTrackSource != TRACK_SRC_OFF) ? "AUTO" : "MANUAL");

  const char *stStr = "IDLE";
  if (homingFault || stallFaultM1 || stallFaultM2 || systemFsmState == FSM_STATE_FAULT) {
    stStr = "FAULT";
  } else if (isEmergencyCoverActive) {
    stStr = "EMERGENCY_COVER";
  } else if (stateM1 == STATE_AUTO_HOMING || stateM2 == STATE_AUTO_HOMING) {
    stStr = "HOMING";
  } else if (stateM1 == STATE_AUTO_SEEK_DEFAULT ||
             stateM2 == STATE_AUTO_SEEK_DEFAULT) {
    stStr = "SEEK_DEFAULT";
  } else if (systemFsmState == FSM_STATE_PARK) {
    stStr = "PARK";
  } else if (systemFsmState == FSM_STATE_PREP_SLEEP ||
             systemFsmState == FSM_STATE_LIGHT_SLEEP) {
    stStr = "SLEEP";
  } else if (isMaxAzimuthReached) {
    stStr = "MAX_HOLD";
  } else if (trackCyclePhase == TRACK_CYCLE_HOLD) {
    stStr = "HOLD_15M";
  } else if (isMoving) {
    stStr = "MOVING";
  } else if (currentTrackSource != TRACK_SRC_OFF) {
    stStr = "TRACKING";
  }
  bool isDeviceSleeping = (systemFsmState == FSM_STATE_PREP_SLEEP ||
                           systemFsmState == FSM_STATE_LIGHT_SLEEP);
  trk.set("isSleeping", isDeviceSleeping);
  trk.set("isTestSleep", (bool)isTestSleepMode);
  trk.set("sleepDisabled", (bool)disableNightSleep);
  trk.set("relayIntervalSec", (int)relayIntervalSec);

  trk.set("state", stStr);
  trk.set("status", isEmergencyCoverActive
                        ? "EMERGENCY_STOP"
                        : (isDeviceSleeping
                               ? "SLEEP"
                               : (isMoving ? "MOVE"
                                           : ((currentTrackSource != TRACK_SRC_OFF)
                                                  ? "TRACKING_ACTIVE"
                                                  : "STABLE"))));
  trk.set("emergencyActive", (bool)isEmergencyCoverActive);

  if (isTestSleepMode) {
    trk.set("wake_at", "TEST_SLEEP");
    trk.set("displayState", "🌙 TEST NGỦ ĐÔNG (CHỜ WAKE/RESET)");
    trk.set("holdRemainSec", 0);
  } else if (isDeviceSleeping) {
    trk.set("wake_at", "04:00");
    if (homingFault || stallFaultM1 || stallFaultM2) {
      trk.set("displayState", "NGỦ ĐÔNG (LỖI HOMING/KẸT!)");
    } else {
      trk.set("displayState", "NGỦ ĐÔNG (04:00)");
    }
    trk.set("holdRemainSec", 0);
  } else {
    trk.set("wake_at", "AWAKE");
#if MANUAL_SERIAL_TEST_MODE
    trk.set("displayState", "CHẾ ĐỘ ĐO HÀNH TRÌNH (KHÔNG DÂY)");
    trk.set("holdRemainSec", 0);
#else
    if (stallFaultM1 && stallFaultM2) {
      trk.set("displayState", "LOI KET CA 2 TRUC (STALL)");
    } else if (stallFaultM1) {
      trk.set("displayState", "LOI KET TRUC 1 (STALL)");
    } else if (stallFaultM2) {
      trk.set("displayState", "LOI KET TRUC 2 (STALL)");
    } else if (homingFault) {
      trk.set("displayState", "LOI HOMING (CAN KIEM TRA)");
    } else if (systemFsmState == FSM_STATE_FAULT) {
      trk.set("displayState", "LOI HE THONG (FAULT)");
    } else if (isEmergencyCoverActive) {
      trk.set("displayState", "KHẨN CẤP (Góc Max phủ bạt)");
      trk.set("holdRemainSec", 0);
    } else if (isMaxAzimuthReached) {
      char maxBuf[48];
      if (disableNightSleep) {
        snprintf(maxBuf, sizeof(maxBuf), "GIỮ BƯỚC CHIỀU (TẮT NGỦ ĐÊM)");
      } else {
        snprintf(maxBuf, sizeof(maxBuf), "GÓC MAX (GIỮ ĐẾN %02dH)", NIGHT_SLEEP_START_HOUR);
      }
      trk.set("displayState", maxBuf);
      trk.set("holdRemainSec", 0);
    } else if (timelapseActive) {
      char tlDisp[64];
      if (timelapsePhase == TL_PSO_INIT) {
        snprintf(tlDisp, sizeof(tlDisp), "TIMELAPSE %02d/%02d: CHẠY PSO...", tlDay, tlMonth);
      } else if (timelapsePhase == TL_GOING_SLEEP) {
        snprintf(tlDisp, sizeof(tlDisp), "TIMELAPSE %02d/%02d: VỀ NGỦ ZENITH", tlDay, tlMonth);
      } else {
        snprintf(tlDisp, sizeof(tlDisp), "TIMELAPSE %02d/%02d (%02d:%02d)",
                 tlDay, tlMonth, tlCurMin / 60, tlCurMin % 60);
      }
      trk.set("displayState", tlDisp);
      trk.set("holdRemainSec", 0);
    } else if (trackCyclePhase == TRACK_CYCLE_HOLD) {
      unsigned long holdDuration =
          (unsigned long)ParamRegistry.get("TRACK_INTERVAL_MS", 900000.0f);
      if (holdDuration < 60000UL)
        holdDuration = 900000UL;
      unsigned long elapsedHold = millis() - trackHoldStartTimeMs;
      unsigned long remainSec = (holdDuration > elapsedHold)
                                    ? ((holdDuration - elapsedHold) / 1000UL)
                                    : 0;
      char holdBuf[32];
      snprintf(holdBuf, sizeof(holdBuf), "GIỮ BƯỚC (%02lu:%02lu)", remainSec / 60,
               remainSec % 60);
      trk.set("displayState", holdBuf);
      trk.set("holdRemainSec", (int)remainSec);
    } else if (trackCyclePhase == TRACK_CYCLE_ADJUSTING) {
      trk.set("displayState", "ĐANG ĐIỀU CHỈNH");
      trk.set("holdRemainSec", 0);
    } else {
      trk.set("displayState", stStr);
      trk.set("holdRemainSec", 0);
    }
#endif
  }

  // Telemetry chế độ mô phỏng Timelapse 1 ngày (chỉ dùng trong MANUAL, không ảnh hưởng AUTO)
  const char *tlPhaseStr =
      (timelapsePhase == TL_PSO_INIT)     ? "PSO_INIT"
      : (timelapsePhase == TL_TRACKING_DAY) ? "TRACKING"
      : (timelapsePhase == TL_GOING_SLEEP)  ? "SLEEPING"
                                            : "IDLE";
  trk.set("timelapseActive", timelapseActive);
  trk.set("timelapsePhase", tlPhaseStr);
  if (timelapseActive) {
    char tlDateBuf[16];
    char tlTimeBuf[12];
    snprintf(tlDateBuf, sizeof(tlDateBuf), "%02d/%02d/%04d", tlDay, tlMonth, tlYear);
    if (timelapsePhase == TL_GOING_SLEEP) {
      snprintf(tlTimeBuf, sizeof(tlTimeBuf), "%02d:%02d", tlEndMin / 60, tlEndMin % 60);
    } else {
      snprintf(tlTimeBuf, sizeof(tlTimeBuf), "%02d:%02d", tlCurMin / 60, tlCurMin % 60);
    }
    int totalSpanMin = (tlEndMin > tlStartMin) ? (tlEndMin - tlStartMin) : 1;
    int tlPct = 0;
    if (timelapsePhase == TL_GOING_SLEEP) {
      tlPct = 98;
    } else if (timelapsePhase == TL_TRACKING_DAY) {
      tlPct = clampVal(((tlCurMin - tlStartMin) * 95) / totalSpanMin, 5, 95);
    } else if (timelapsePhase == TL_PSO_INIT) {
      tlPct = 3;
    }
    trk.set("timelapseDate", tlDateBuf);
    trk.set("timelapseTime", tlTimeBuf);
    trk.set("timelapseProgress", tlPct);
  } else {
    trk.set("timelapseDate", "");
    trk.set("timelapseTime", "");
    trk.set("timelapseProgress", 0);
  }

  // Nguồn thuật toán bám (Mục 4 & 5): EPHEMERIS_ONLY, SENSOR_ONLY, HYBRID, NONE
  const char *algStr =
      (currentTrackSource == TRACK_SRC_EPHEMERIS) ? "EPHEMERIS_ONLY"
      : (currentTrackSource == TRACK_SRC_SENSOR)  ? "SENSOR_ONLY"
      : (currentTrackSource == TRACK_SRC_HYBRID)  ? "HYBRID"
                                                  : "NONE";
  const char *algoStateStr = psoHasConverged ? "CONVERGED" : "NONE";
  const char *psoSourceStr = psoHasConverged ? "ONLINE_RAM" : "NONE";
  trk.set("activeAlgorithm", algStr);
  trk.set("algo_state", algoStateStr);
  trk.set("firmware_version", CURRENT_FIRMWARE_VERSION);

  // Timestamp là Unix epoch UTC+7 từ RTC DS3231 (A5: bỏ millis())
  uint32_t epochNow = getRtcEpochUTC7();
  double nowMs = (epochNow > 0) ? ((double)epochNow * 1000.0)
                                : (double)(1730550000000.0 + millis());
  if (epochNow > 0) {
    trk.set("data_ts", (double)epochNow);
  }
  trk.set("lastUpdate", nowMs);
  trk.set("rtc_timestamp", nowMs);
  trk.set("server_time/.sv", "timestamp");
  trk.set("tz", "UTC+7");
  trk.set("online", true);
  trk.set("source", "device"); // Cờ bảo mật xác nhận dữ liệu từ thiết bị thật
  trk.set("esp2_auto_cutoff", (bool)esp2AutoCutoffEnabled);
  trk.set("esp2_power_on", (bool)esp2PowerOn);
  trk.set("esp2_relay_state", esp2PowerOn ? "ON" : "OFF");

  // Dữ liệu dòng, áp, công suất, năng lượng lấy từ bộ cập nhật độc lập (A4)
  trk.set("voltage", voltTrkLive);
  trk.set("current", currTrkLive);
  trk.set("power", pwrTrkLive);
  trk.set("dailyEnergyWh", (float)energyWhTracker);

  // Đọc RTC an toàn qua Mutex (tự động fallback sang WiFi NTP nếu DS3231 mất kết nối)
  int y, m, d, hh, mm, ss;
  float tC = 0.0f;
  if (readDS3231(y, m, d, hh, mm, ss, tC)) {
    char timeStr[32];
    snprintf(timeStr, sizeof(timeStr), "%02d:%02d:%02d %02d/%02d/%04d", hh, mm,
             ss, d, m, y);
    trk.set("rtcTime", timeStr);
    if (rtcHardwareFound) {
      trk.set("rtcTemp", tC);
    }
  }
  trk.set("rtc_source", rtcSource);
  trk.set("rtc_hw_found", rtcHardwareFound);
  trk.set("i2c_devices", i2cScanSummary);
  trk.set("i2c_count", i2cScanCount);
  trk.set("i2c_sda_boot", i2cSdaLevelBoot);
  trk.set("i2c_scl_boot", i2cSclLevelBoot);
  trk.set("i2c_err_68", i2cErr68);
  trk.set("i2c_err_40", i2cErr40);
  trk.set("i2c_err_41", i2cErr41);
  trk.set("ina1_found", inaTrackerFound);
  trk.set("ina1_addr", (int)inaTrackerAddr);
  trk.set("ina2_found", inaStaticFound);
  trk.set("ina2_addr", (int)inaStaticAddr);

  // 1. Du lieu Tam Co Dinh (A12: doc tu ParamRegistry)
  FirebaseJson sta;
  sta.set("voltage", voltStaLive);
  sta.set("current", currStaLive);
  sta.set("power", pwrStaLive);
  sta.set("dailyEnergyWh", (float)energyWhStatic);

  float fixedAz = ParamRegistry.get("FIXED_AZ_DEG", 180.0f);
  float fixedTilt = ParamRegistry.get("FIXED_TILT_DEG", 15.0f);
  float fixedElev = 90.0f - fixedTilt;
  sta.set("fixed_az_deg", fixedAz);
  sta.set("fixed_tilt_beta_deg", fixedTilt);
  sta.set("fixed_elevation_eps", fixedElev);

  if (epochNow > 0) {
    sta.set("data_ts", (double)epochNow);
  }
  sta.set("lastUpdate", nowMs);
  sta.set("rtc_timestamp", nowMs);
  sta.set("server_time/.sv", "timestamp");
  sta.set("tz", "UTC+7");
  sta.set("online", true);
  sta.set("source", "device");

  // 2. Du lieu thong so thich nghi Fuzzy-PID & PSO cho Dashboard hien thi
  FirebaseJson algoJson;
  algoJson.set("algo_state", algoStateStr);
  algoJson.set("name", "PSO_FUZZY_PID");
  algoJson.set("psoSource", psoSourceStr);
  algoJson.set("cost_j", psoHasConverged ? gBestAz.cost : 0.0f);
  algoJson.set("run_time_ms", psoRunTimeMs);
  algoJson.set("swarm_size", PSO_SWARM_SIZE);
  algoJson.set("iteration", psoCurrentIter);
  algoJson.set("max_iterations", PSO_MAX_ITER);
  algoJson.set("status", algoStateStr);
  algoJson.set("psoTimeout", psoTimedOut);

  static float prevOptNormAz = 0.0f;
  static float prevOptNormEl = 0.0f;
  float dOptAz = clampVal((opt.normDiffAz - prevOptNormAz) / 0.25f, -1.0f, 1.0f);
  float dOptEl = clampVal((opt.normDiffEl - prevOptNormEl) / 0.25f, -1.0f, 1.0f);
  prevOptNormAz = opt.normDiffAz;
  prevOptNormEl = opt.normDiffEl;
  FuzzyOutput fzAz = computeFuzzyAdjustment(opt.normDiffAz, dOptAz);
  FuzzyOutput fzEl = computeFuzzyAdjustment(opt.normDiffEl, dOptEl);

  algoJson.set("kp_az", gBestAz.kp + fzAz.deltaKp);
  algoJson.set("ki_az", gBestAz.ki + fzAz.deltaKi);
  algoJson.set("kd_az", gBestAz.kd + fzAz.deltaKd);
  algoJson.set("delta_kp_az", fzAz.deltaKp);
  algoJson.set("delta_ki_az", fzAz.deltaKi);
  algoJson.set("delta_kd_az", fzAz.deltaKd);
  algoJson.set("active_rule_az", fzAz.activeRule);

  algoJson.set("kp_el", gBestEl.kp + fzEl.deltaKp);
  algoJson.set("ki_el", gBestEl.ki + fzEl.deltaKi);
  algoJson.set("kd_el", gBestEl.kd + fzEl.deltaKd);
  algoJson.set("delta_kp_el", fzEl.deltaKp);
  algoJson.set("delta_ki_el", fzEl.deltaKi);
  algoJson.set("delta_kd_el", fzEl.deltaKd);
  algoJson.set("active_rule_el", fzEl.activeRule);

  // 3. Dong goi CA 3 VAO 1 BAN TIN ATOMIC DUY NHAT day len /solar
  // Giam 3 lan so lan ket noi HTTPS, chong nghen socket va dam bao dong bo hoan
  // hao!
  if (WiFi.status() != WL_CONNECTED || !Firebase.ready()) return;

  FirebaseJson root;
  root.set("tracking", trk);
  root.set("static", sta);
  root.set("algorithm", algoJson);
  if (!esp2PowerOn) {
    FirebaseJson vocOffline;
    vocOffline.set("online", false);
    root.set("voc_isc_node", vocOffline);
  }
  if (!safeUpdateNodeFbdo("/solar", &root, 3000)) {
    static unsigned long lastPushErrPrint = 0;
    if (millis() - lastPushErrPrint >= 5000) {
      lastPushErrPrint = millis();
      Serial.printf(">> [FIREBASE PUSH ERR] %s (HTTP code: %d)\n", fbdo.errorReason().c_str(), fbdo.httpCode());
    }
  } else {
    lastSuccessfulFbPushMs = millis();
  }

  // Thu hoi bo nho dynamic memory ngay lap tuc, chong phan manh Heap cho TLS
  root.clear();
  trk.clear();
  sta.clear();
  algoJson.clear();
}

// =========================================================================
// THỰC THI NÂNG CẤP FIRMWARE TỪ XA QUA CLOUD (FOTA 64KB ERASE/WRITE VERIFY)
// =========================================================================
static bool esp1EraseVerifyBlock64K(const esp_partition_t *part, size_t blkOff,
                                    uint8_t *checkBuf, uint32_t &retryCounter) {
  auto isBlockAllFf = [&]() -> bool {
    for (size_t s = 0; s < 0x10000UL; s += 4096UL) {
      if (esp_partition_read(part, blkOff + s, checkBuf, 4096UL) != ESP_OK) {
        return false;
      }
      for (size_t i = 0; i < 4096UL; i++) {
        if (checkBuf[i] != 0xFF) return false;
      }
    }
    return true;
  };

  for (int attempt = 1; attempt <= 8; attempt++) {
    lastCore0HeartbeatMs = millis();
    esp_err_t e = esp_partition_erase_range(part, blkOff, 0x10000UL);
    delay(30);
    if (e == ESP_OK && isBlockAllFf()) {
      return true;
    }
    if ((part->address + blkOff) < 0x020000UL) {
      for (size_t s = 0; s < 0x10000UL; s += 4096UL) {
        esp_partition_erase_range(part, blkOff + s, 4096UL);
      }
      delay(30);
      if (isBlockAllFf()) {
        return true;
      }
    }
    retryCounter++;
    Serial.printf(">> [FOTA ERASE RETRY] Block 0x%06X lan %d/8 (err=%s) -> cho 250ms...\n",
                  (unsigned)(part->address + blkOff), attempt, esp_err_to_name(e));
    delay(250);
  }
  return false;
}

static bool esp1WriteVerifyChunk(const esp_partition_t *part, size_t offset,
                                 const uint8_t *data, size_t len,
                                 uint8_t *verifyBuf, uint32_t &retryCounter) {
  for (int attempt = 1; attempt <= 5; attempt++) {
    lastCore0HeartbeatMs = millis();
    esp_err_t w = esp_partition_write(part, offset, data, len);
    esp_err_t r = (w == ESP_OK) ? esp_partition_read(part, offset, verifyBuf, len) : w;
    if (w == ESP_OK && r == ESP_OK && memcmp(data, verifyBuf, len) == 0) {
      return true;
    }
    if (w == ESP_OK && r == ESP_OK) {
      for (size_t i = 0; i < len; i++) {
        if (verifyBuf[i] != data[i] && ((verifyBuf[i] & data[i]) != data[i])) {
          Serial.printf(">> [FOTA WRITE FAIL] Bit 0->1 khong the ghi tai 0x%06X (flash=0x%02X, want=0x%02X)\n",
                        (unsigned)(part->address + offset + i), verifyBuf[i], data[i]);
          return false;
        }
      }
    }
    retryCounter++;
    Serial.printf(">> [FOTA WRITE RETRY] Offset 0x%06X (%u B) lan %d/5 (err=%s)\n",
                  (unsigned)(part->address + offset), (unsigned)len, attempt,
                  esp_err_to_name(r));
    delay(25);
  }
  return false;
}

void executeCloudFOTA(const String &fotaUrl, const String &targetVersion) {
  String trimmedUrl = fotaUrl;
  trimmedUrl.trim();
  if (trimmedUrl.length() <= 12 || (!trimmedUrl.startsWith("https://") && !trimmedUrl.startsWith("http://"))) {
    return;
  }

  otaInProgress = true;
  lastCore0HeartbeatMs = millis();

  Serial.println("\n=======================================================");
  Serial.printf(">> [ESP1 FOTA START] Nhan lenh cap nhat firmware tu xa!\n");
  Serial.printf(">> URL: %s\n", trimmedUrl.c_str());
  if (targetVersion.length() > 0) {
    Serial.printf(">> Phien ban dich: %s (Hien tai: %s)\n", targetVersion.c_str(), CURRENT_FIRMWARE_VERSION);
  }
  Serial.println("=======================================================");

  // 1. Khoa an toan dong co ngay lap tuc
  if (stepper1) stepper1->forceStopAndNewPosition(stepper1->getCurrentPosition());
  if (stepper2) stepper2->forceStopAndNewPosition(stepper2->getCurrentPosition());
  if (stepper1) stepper1->disableOutputs();
  if (stepper2) stepper2->disableOutputs();

  // 2. Cap nhat Firebase trang thai DOWNLOADING
  FirebaseJson otaStatus;
  otaStatus.set("trigger", false);
  otaStatus.set("status", "DOWNLOADING");
  otaStatus.set("progress", 0);
  otaStatus.set("target_version", targetVersion);
  otaStatus.set("current_version", CURRENT_FIRMWARE_VERSION);
  otaStatus.set("url", trimmedUrl);
  otaStatus.set("error", "");
  safeUpdateNodeFbdo("/solar/ota", &otaStatus, 3000);

  // 3. Giai phong BearSSL cache cua fbdo truoc khi tai
  if (fbdoMutex && xSemaphoreTake(fbdoMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
    fbdo.clear();
    xSemaphoreGive(fbdoMutex);
  }
  delay(50);

  const esp_partition_t *updatePart = esp_ota_get_next_update_partition(NULL);
  bool fotaOk = false;
  String failReason = "";
  size_t totalSize = 0;
  size_t bytesWritten = 0;
  uint32_t eraseRetries = 0;
  uint32_t writeRetries = 0;

  uint8_t *chunkBuf = (uint8_t *)malloc(4096UL);
  uint8_t *verifyBuf = (uint8_t *)malloc(4096UL);
  vTaskPrioritySet(NULL, 1);

  if (!updatePart) {
    failReason = "No next OTA partition found";
  } else if (!chunkBuf || !verifyBuf) {
    failReason = "Out of heap for 4KB OTA buffers";
  } else {
    bool isHttps = trimmedUrl.startsWith("https://");
    int contentLen = -1;
    int headCode = 0;

    // Pha 1: HTTP HEAD lay kich thuoc firmware
    {
      HTTPClient http;
      http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
      http.setConnectTimeout(25000);
      http.setTimeout(25000);
      http.useHTTP10(true);
      bool began = false;
      WiFiClientSecure secClient;
      WiFiClient plainClient;
      if (isHttps) {
        secClient.setInsecure();
        secClient.setTimeout(25);
        began = http.begin(secClient, trimmedUrl);
      } else {
        plainClient.setTimeout(25);
        began = http.begin(plainClient, trimmedUrl);
      }
      if (!began) {
        failReason = "HTTP HEAD begin failed";
      } else {
        headCode = http.sendRequest("HEAD");
        contentLen = http.getSize();
        http.end();
      }
    }

    if (failReason.length() == 0) {
      if (headCode != HTTP_CODE_OK || contentLen <= 4096 || (size_t)contentLen > updatePart->size) {
        char buf[96];
        snprintf(buf, sizeof(buf), "Invalid HEAD code=%d size=%d partMax=%u",
                 headCode, contentLen, (unsigned)updatePart->size);
        failReason = buf;
      } else {
        totalSize = (size_t)contentLen;
      }
    }

    // Pha 2: Pre-erase 64KB + verify 0xFF
    if (failReason.length() == 0) {
      size_t eraseSize = (totalSize + 0xFFFFUL) & ~0xFFFFUL;
      if (eraseSize > updatePart->size) {
        failReason = "Aligned erase size exceeds OTA partition";
      } else {
        Serial.printf(">> [ESP1 FOTA ERASE] Xoa %u KB (%s @ 0x%06X) theo block 64KB...\n",
                      (unsigned)(eraseSize / 1024UL), updatePart->label,
                      (unsigned)updatePart->address);
        for (size_t blkOff = 0; blkOff < eraseSize; blkOff += 0x10000UL) {
          if (!esp1EraseVerifyBlock64K(updatePart, blkOff, verifyBuf, eraseRetries)) {
            char buf[64];
            snprintf(buf, sizeof(buf), "64KB erase verify failed at 0x%06X",
                     (unsigned)(updatePart->address + blkOff));
            failReason = buf;
            break;
          }
        }
      }
    }

    // Pha 3: HTTP GET stream 4KB + write verify
    uint8_t first16[16];
    memset(first16, 0xFF, sizeof(first16));

    if (failReason.length() == 0) {
      HTTPClient http;
      http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
      http.setConnectTimeout(25000);
      http.setTimeout(25000);
      http.useHTTP10(true);
      bool began = false;
      WiFiClientSecure secClient;
      WiFiClient plainClient;
      if (isHttps) {
        secClient.setInsecure();
        secClient.setTimeout(25);
        began = http.begin(secClient, trimmedUrl);
      } else {
        plainClient.setTimeout(25);
        began = http.begin(plainClient, trimmedUrl);
      }

      if (!began) {
        failReason = "HTTP GET begin failed";
      } else {
        int getCode = http.GET();
        int getLen = http.getSize();
        if (getCode != HTTP_CODE_OK || (getLen >= 0 && (size_t)getLen != totalSize)) {
          char buf[80];
          snprintf(buf, sizeof(buf), "Invalid GET code=%d len=%d expected=%u",
                   getCode, getLen, (unsigned)totalSize);
          failReason = buf;
        } else {
          WiFiClient *stream = http.getStreamPtr();
          size_t bufFill = 0;
          unsigned long lastDataMs = millis();
          unsigned long lastProgressPrint = 0;

          while (bytesWritten + bufFill < totalSize) {
            lastCore0HeartbeatMs = millis();
            int avail = stream ? stream->available() : 0;
            if (avail > 0) {
              size_t toRead = (size_t)avail;
              size_t space = 4096UL - bufFill;
              size_t remainTotal = totalSize - (bytesWritten + bufFill);
              if (toRead > space) toRead = space;
              if (toRead > remainTotal) toRead = remainTotal;
              int got = stream->read(chunkBuf + bufFill, toRead);
              if (got > 0) {
                bufFill += (size_t)got;
                lastDataMs = millis();
              }
            } else {
              if (!http.connected()) {
                failReason = "HTTP stream closed early";
                break;
              }
              if (millis() - lastDataMs > 25000UL) {
                failReason = "HTTP stream stall timeout (>25s)";
                break;
              }
              delay(1);
            }

            if (bufFill == 4096UL || (bytesWritten + bufFill == totalSize)) {
              bool writeOk = false;
              if (bytesWritten == 0) {
                if (bufFill < 16 || chunkBuf[0] != 0xE9) {
                  failReason = "Invalid ESP32-S3 magic byte (expected 0xE9)";
                  break;
                }
                memcpy(first16, chunkBuf, 16);
                writeOk = esp1WriteVerifyChunk(updatePart, 16, chunkBuf + 16,
                                               bufFill - 16, verifyBuf, writeRetries);
              } else {
                writeOk = esp1WriteVerifyChunk(updatePart, bytesWritten, chunkBuf,
                                               bufFill, verifyBuf, writeRetries);
              }
              if (!writeOk) {
                char buf[80];
                snprintf(buf, sizeof(buf), "Write verify failed at offset 0x%06X",
                         (unsigned)bytesWritten);
                failReason = buf;
                break;
              }

              bytesWritten += bufFill;
              bufFill = 0;
              int pct = (int)((bytesWritten * 100UL) / totalSize);
              if (millis() - lastProgressPrint >= 1500UL || bytesWritten == totalSize) {
                lastProgressPrint = millis();
                Serial.printf(">> [ESP1 FOTA] Tai & xac minh: %d%% (%u / %u B | wr_retry=%lu)\n",
                              pct, (unsigned)bytesWritten, (unsigned)totalSize,
                              (unsigned long)writeRetries);
              }
            }
          }
        }
        http.end();
      }
    }

    if (failReason.length() == 0 && bytesWritten != totalSize) {
      char buf[80];
      snprintf(buf, sizeof(buf), "Incomplete download %u / %u bytes",
               (unsigned)bytesWritten, (unsigned)totalSize);
      failReason = buf;
    }

    // Pha 4: Ghi 16 byte header (0xE9) & kich hoat phan vung moi
    if (failReason.length() == 0) {
      if (!esp1WriteVerifyChunk(updatePart, 0, first16, 16, verifyBuf, writeRetries)) {
        failReason = "Failed to write/verify header bytes 0..15";
      } else {
        esp_err_t bootErr = esp_ota_set_boot_partition(updatePart);
        if (bootErr != ESP_OK) {
          failReason = "esp_ota_set_boot_partition failed: " + String(esp_err_to_name(bootErr));
        } else {
          fotaOk = true;
        }
      }
    }
  }

  if (chunkBuf) free(chunkBuf);
  if (verifyBuf) free(verifyBuf);

  if (fbdoMutex && xSemaphoreTake(fbdoMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
    fbdo.setBSSLBufferSize(8192, 4096);
    fbdo.setResponseSize(4096);
    xSemaphoreGive(fbdoMutex);
  }
  delay(200);

  FirebaseJson finalOta;
  finalOta.set("trigger", false);
  finalOta.set("url", trimmedUrl);
  finalOta.set("target_version", targetVersion);
  if (updatePart) {
    finalOta.set("target_partition", updatePart->label);
  }
  finalOta.set("bytes_written", (int)bytesWritten);
  finalOta.set("erase_retries", (int)eraseRetries);
  finalOta.set("write_retries", (int)writeRetries);

  if (fotaOk) {
    Serial.printf("\n>> [ESP1 FOTA SUCCESS] Ghi & xac minh 100%% (%u B, er_retry=%lu, wr_retry=%lu)!\n",
                  (unsigned)bytesWritten, (unsigned long)eraseRetries, (unsigned long)writeRetries);
    finalOta.set("status", "SUCCESS");
    finalOta.set("progress", 100);
    finalOta.set("current_version", targetVersion.length() > 0 ? targetVersion : CURRENT_FIRMWARE_VERSION);
    finalOta.set("error", "");
    safeUpdateNodeFbdo("/solar/ota", &finalOta, 3000);
    delay(1000);
    Serial.println(">> [ESP1 FOTA] Khoi dong lai ESP32 de chay firmware moi...");
    ESP.restart();
    return;
  } else {
    int failPct = (totalSize > 0) ? (int)((bytesWritten * 100UL) / totalSize) : 0;
    Serial.printf(">> [ESP1 FOTA ERROR] %s\n", failReason.c_str());
    finalOta.set("status", "FAILED");
    finalOta.set("progress", failPct);
    finalOta.set("current_version", CURRENT_FIRMWARE_VERSION);
    finalOta.set("error", failReason);
    safeUpdateNodeFbdo("/solar/ota", &finalOta, 3000);
    otaInProgress = false;
    vTaskPrioritySet(NULL, tskIDLE_PRIORITY);
    if (stepper1) stepper1->enableOutputs();
    if (stepper2) stepper2->enableOutputs();
  }
}

// Kiem tra co kich hoat OTA tu xa tai /solar/ota/trigger
void checkSystemOtaTrigger() {
  String otaJsonStr;
  if (safeGetJsonStrFbdo("/solar/ota", otaJsonStr)) {
    FirebaseJson json;
    json.setJsonData(otaJsonStr);
    FirebaseJsonData jsonData;
    bool trigger = false;
    json.get(jsonData, "trigger");
    if (jsonData.success) trigger = jsonData.boolValue;

    if (trigger) {
      String url = "";
      json.get(jsonData, "url");
      if (jsonData.success) url = jsonData.stringValue;

      String targetVer = "";
      json.get(jsonData, "target_version");
      if (jsonData.success) targetVer = jsonData.stringValue;

      if (url.length() > 0) {
        safeSetBoolFbdo("/solar/ota/trigger", false);
        executeCloudFOTA(url, targetVer);
      }
    }
  }
}

// Kiểm tra lệnh điều khiển từ xa từ Web Dashboard (/solar/control)
void checkRemoteFirebaseCommands() {
  String ctrlJsonStr;
  if (safeGetJsonStrFbdo("/solar/control", ctrlJsonStr)) {
    FirebaseJson json;
    json.setJsonData(ctrlJsonStr);
    FirebaseJsonData jsonData;

    // 1. Kiểm tra ID lệnh - Bắt buộc phải có ID (Yêu cầu 3: bỏ lệnh thiếu ID)
    String cmdId = "";
    if (json.get(jsonData, "id"))
      cmdId = jsonData.stringValue;

    if (cmdId.length() == 0) {
      return; // Bỏ qua lệnh không có ID
    }

    // 2. Kiểm tra cờ ack - Bỏ qua nếu lệnh đã ack xong (Yêu cầu 3)
    bool isAck = false;
    if (json.get(jsonData, "ack"))
      isAck = jsonData.boolValue;

    if (isAck) {
      return; // Lệnh đã được xác nhận hoàn tất trước đó
    }

    // 3. Kiểm tra ID đã xử lý (đối chiếu bộ nhớ NVS - Yêu cầu 3)
    if (cmdId == lastHandledCmdId) {
      return; // ID này đã từng được xử lý rồi, không lặp lại
    }

    // 4. Kiểm tra thời hạn sống của lệnh (TTL - Time to Live, Yêu cầu 3)
    uint64_t cmdTimestamp = 0;
    if (json.get(jsonData, "timestamp")) {
      cmdTimestamp = (uint64_t)jsonData.doubleValue;
    }

    uint32_t ttlMs = 120000; // Mặc định 120 giây (chống lệch giờ đồng hồ trình duyệt/RTC)
    if (json.get(jsonData, "ttl") && jsonData.intValue > 0) {
      ttlMs = (uint32_t)jsonData.intValue;
    }
    if (ttlMs < 120000) ttlMs = 120000;

    uint64_t nowEpochMs = (uint64_t)getRtcEpochUTC7() * 1000ULL;
    if (cmdTimestamp > 0 && nowEpochMs > 1700000000000ULL) {
      if (nowEpochMs > (cmdTimestamp + ttlMs)) {
        Serial.printf(">> [REMOTE CMD TIMEOUT] Lenh '%s' da het han TTL (%lu ms)! Tu choi thuc thi.\n",
                      cmdId.c_str(), (unsigned long)ttlMs);
        safeSetBoolFbdo("/solar/control/ack", true);
        saveLastHandledCmdId(cmdId, 0);
        return;
      }
    }

    bool shouldAck = false;
    uint64_t newEmgTs = 0;

    // 5. Kiểm tra cờ Dừng Khẩn Cấp (CHỈ kích hoạt khi field "emergency" thực sự tồn tại trong JSON)
    if (json.get(jsonData, "emergency")) {
      bool emgVal = jsonData.boolValue;
      if (cmdTimestamp > lastHandledEmergencyTs || lastHandledEmergencyTs == 0) {
        if (emgVal && !isEmergencyCoverActive) {
          remoteEmergencyTrigger = true;
          shouldAck = true;
          newEmgTs = cmdTimestamp;
        } else if (!emgVal && isEmergencyCoverActive) {
          remoteUnlockTrigger = true;
          shouldAck = true;
          newEmgTs = cmdTimestamp;
        }
      }
    }

    if (json.get(jsonData, "cmd")) {
      String cmd = jsonData.stringValue;

      // 1. DỪNG KHẨN CẤP / PHỦ BẠT & MỞ KHÓA
      if (cmd.equalsIgnoreCase("emergency_cover") ||
          cmd.equalsIgnoreCase("estop")) {
        bool st = true;
        if (json.get(jsonData, "state")) {
          st = jsonData.boolValue;
        }
        if (st && !isEmergencyCoverActive) {
          remoteTimelapseStopTrigger = true;
          remoteEmergencyTrigger = true;
          shouldAck = true;
        } else if (!st && isEmergencyCoverActive) {
          remoteUnlockTrigger = true;
          shouldAck = true;
        }
      }
      // 2. LỆNH HOME LẠI HỆ THỐNG
      else if (cmd.equalsIgnoreCase("re_home") ||
               cmd.equalsIgnoreCase("home")) {
        if (!isEmergencyCoverActive) {
          remoteTimelapseStopTrigger = true;
          remoteHomeTrigger = true;
          shouldAck = true;
          Serial.println(">> [REMOTE] Nhan lenh HOME lai toan bo he thong!");
        } else {
          Serial.println(
              ">> [REMOTE] Bo qua lenh Home vi he thong dang o the KHAN CAP!");
        }
      }
      // LỆNH NGỦ ĐÊM / THỨC DẬY TỪ XA
      else if (cmd.equalsIgnoreCase("sleep")) {
        if (!isEmergencyCoverActive) {
          remoteTimelapseStopTrigger = true;
          remoteManualOverride = false;
          remoteSleepTrigger = true;
          shouldAck = true;
          Serial.println(">> [REMOTE] Nhan lenh SLEEP dua he thong vao trang "
                         "thai ngu dem!");
        }
      } else if (cmd.equalsIgnoreCase("wake") ||
                 cmd.equalsIgnoreCase("wakeup")) {
        if (!isEmergencyCoverActive) {
          remoteTimelapseStopTrigger = true;
          remoteManualOverride = false;
          remoteWakeTrigger = true;
          shouldAck = true;
          Serial.println(
              ">> [REMOTE] Nhan lenh WAKE danh thuc he thong don binh minh!");
        }
      }
      // LỆNH TEST NGỦ (HOME -> VÀO THẾ NGỦ NGAY LẬP TỨC, KHÔNG ẢNH HƯỞNG GIỜ RTC)
      else if (cmd.equalsIgnoreCase("test_sleep")) {
        if (!isEmergencyCoverActive) {
          remoteTimelapseStopTrigger = true;
          remoteManualOverride = false;
          remoteTestSleepTrigger = true;
          shouldAck = true;
          Serial.println(">> [REMOTE] Nhan lenh TEST SLEEP (Home -> Ngu ngay)!");
        }
      }
      // LỆNH TEST WAKE UP (CHỈ KHẢ DỤNG KHI ĐANG NGỦ -> HOME -> ĐÓN BÌNH MINH)
      else if (cmd.equalsIgnoreCase("test_wake") || cmd.equalsIgnoreCase("test_wakeup")) {
        if (!isEmergencyCoverActive) {
          remoteTimelapseStopTrigger = true;
          remoteManualOverride = false;
          remoteTestWakeTrigger = true;
          shouldAck = true;
          Serial.println(">> [REMOTE] Nhan lenh TEST WAKE UP (Home -> Don binh minh)!");
        }
      }
      // LỆNH QUAY VỀ TRẠNG THÁI THẬT (RESET / RESUME REAL STATE)
      else if (cmd.equalsIgnoreCase("resume_real") || cmd.equalsIgnoreCase("reset_real")) {
        remoteTimelapseStopTrigger = true;
        remoteManualOverride = false;
        remoteResumeRealTrigger = true;
        shouldAck = true;
        Serial.println(">> [REMOTE] Nhan lenh RESUME REAL STATE (Home -> Bam theo gio RTC)!");
      }
      // 3. LỆNH ĐƯA VỀ VỊ TRÍ NGHỈ (PARK)
      else if (cmd.equalsIgnoreCase("park")) {
        if (!isEmergencyCoverActive) {
          remoteTimelapseStopTrigger = true;
          remoteManualOverride = false;
          remoteParkTrigger = true;
          shouldAck = true;
          Serial.println(
              ">> [REMOTE] Nhan lenh PARK dua gian pin ve the do an toan!");
        }
      }
      // 4. LỆNH CHUYỂN CHẾ ĐỘ VẬN HÀNH (AUTO / MANUAL / PARK)
      else if (cmd.equalsIgnoreCase("set_mode")) {
        json.get(jsonData, "mode");
        if (jsonData.success) {
          String m = jsonData.stringValue;
          if (m.equalsIgnoreCase("MANUAL")) {
            remoteTimelapseStopTrigger = true;
            remoteManualOverride = true;
            isTestSleepMode = false;
            currentTrackSource = TRACK_SRC_OFF;
            autoOpticalTracking = false;
            if (stepper1)
              stepper1->stopMove();
            if (stepper2)
              stepper2->stopMove();
            systemFsmState = FSM_STATE_IDLE;
            telemetryDirty = true;
            Serial.println(">> [REMOTE] Da chuyen sang che do THU CONG "
                           "(MANUAL). Cho phep Jog goc!");
            shouldAck = true;
          } else if (m.equalsIgnoreCase("AUTO")) {
            if (!isEmergencyCoverActive) {
              remoteTimelapseStopTrigger = true;
              remoteManualOverride = false;
              isTestSleepMode = false;
              currentTrackSource = TRACK_SRC_HYBRID;
              autoOpticalTracking = true;
              trackCyclePhase = TRACK_CYCLE_ADJUSTING;
              isMaxAzimuthReached = false;
              systemFsmState = FSM_STATE_TRACKING;
              telemetryDirty = true;
              Serial.println(
                  ">> [REMOTE] Da chuyen sang che do TU DONG (AUTO HYBRID).");
              shouldAck = true;
            }
          } else if (m.equalsIgnoreCase("PARK")) {
            remoteTimelapseStopTrigger = true;
            remoteManualOverride = false;
            remoteParkTrigger = true;
            shouldAck = true;
          }
        }
      }
      // 5. LỆNH ĐIỀU CHỈNH GÓC QUAY (JOG)
      else if (cmd.equalsIgnoreCase("jog")) {
        if (!isEmergencyCoverActive) {
          remoteTimelapseStopTrigger = true;
          remoteManualOverride = true;
          isTestSleepMode = false;
          currentTrackSource = TRACK_SRC_OFF;
          autoOpticalTracking = false;
          if (systemFsmState == FSM_STATE_LIGHT_SLEEP ||
              systemFsmState == FSM_STATE_PREP_SLEEP ||
              systemFsmState == FSM_STATE_TRACKING ||
              systemFsmState == FSM_STATE_PARK) {
            systemFsmState = FSM_STATE_IDLE;
          }

          int ax = 1;
          json.get(jsonData, "axis");
          if (jsonData.success) {
            String axStr = jsonData.stringValue;
            if (axStr.equalsIgnoreCase("elevation") || axStr == "2")
              ax = 2;
            else
              ax = 1;
          }

          float rawStep = 5.0f;
          json.get(jsonData, "step");
          if (jsonData.success)
            rawStep = (float)jsonData.doubleValue;
          float stepDeg = fabs(rawStep);
          if (stepDeg <= 0.01f)
            stepDeg = 5.0f;

          bool hasDir = json.get(jsonData, "direction");
          String dirStr = hasDir ? jsonData.stringValue : (rawStep < 0.0f ? "CCW" : "CW");

          float delta = (dirStr.equalsIgnoreCase("CCW") || dirStr == "-1" ||
                         dirStr.equalsIgnoreCase("DOWN") || dirStr.equalsIgnoreCase("LEFT"))
                            ? -stepDeg
                            : stepDeg;

          remoteJogAxis = ax;
          remoteJogDeltaDeg = delta;
          remoteJogTrigger = true;
          telemetryDirty = true;
          shouldAck = true;
          Serial.printf(">> [REMOTE] Nhan lenh JOG Truc %d buoc %+.1f do\n", ax,
                        delta);
        } else {
          Serial.println(
              ">> [REMOTE] Bo qua lenh Jog vi he thong dang o the KHAN CAP!");
        }
      }
      // 6. LỆNH TEST DIR (QUAY CHẬM)
      else if (cmd.equalsIgnoreCase("test_dir")) {
        if (!isEmergencyCoverActive) {
          remoteTimelapseStopTrigger = true;
          int ax = 1;
          json.get(jsonData, "axis");
          if (jsonData.success) {
            String axStr = jsonData.stringValue;
            if (axStr.equalsIgnoreCase("elevation") || axStr == "2")
              ax = 2;
            else
              ax = 1;
          }
          int d = 1;
          json.get(jsonData, "direction");
          if (jsonData.success)
            d = (jsonData.intValue < 0) ? -1 : 1;

          remoteTestDirAxis = ax;
          remoteTestDirDir = d;
          remoteTestDirTrigger = true;
          shouldAck = true;
          Serial.printf(">> [REMOTE] Nhan lenh Test DIR Truc %d, chieu %d\n",
                        ax, d);
        }
      }
      // 7. LỆNH RESET CỜ BÁO LỖI FAULT
      else if (cmd.equalsIgnoreCase("reset_fault")) {
        remoteResetFaultTrigger = true;
        shouldAck = true;
      }
      // 8. LỆNH KÍCH HOẠT TỐI ƯU HÓA PSO
      else if (cmd.equalsIgnoreCase("trigger_pso")) {
        remotePsoTrigger = true;
        shouldAck = true;
      }
      // 8A. LỆNH BẮT ĐẦU / HỦY MÔ PHỎNG TIMELAPSE 1 NGÀY LIÊN TỤC (CHỈ TRONG MANUAL)
      else if (cmd.equalsIgnoreCase("start_timelapse")) {
        if (isEmergencyCoverActive) {
          Serial.println(">> [TIMELAPSE] Tu choi: he thong dang khoa Khan cap!");
        } else if (currentTrackSource != TRACK_SRC_OFF) {
          Serial.println(">> [TIMELAPSE] Tu choi: chi duoc phep kich hoat o che do THU CONG (MANUAL)!");
        } else {
          int y = 2026, m = 12, d = 7, stepM = 15;
          if (json.get(jsonData, "year")) y = clampVal(jsonData.intValue, 2020, 2050);
          if (json.get(jsonData, "month")) m = clampVal(jsonData.intValue, 1, 12);
          if (json.get(jsonData, "day")) d = clampVal(jsonData.intValue, 1, 31);
          if (json.get(jsonData, "stepMin")) stepM = clampVal(jsonData.intValue, 5, 60);
          remoteTimelapseYear = y;
          remoteTimelapseMonth = m;
          remoteTimelapseDay = d;
          remoteTimelapseStepMin = stepM;
          remoteTimelapseStartTrigger = true;
          remoteTimelapseStopTrigger = false;
          Serial.printf(">> [REMOTE] Nhan lenh TIMELAPSE ngay %02d/%02d/%04d (buoc %d phut)\n",
                        d, m, y, stepM);
        }
        shouldAck = true;
      }
      else if (cmd.equalsIgnoreCase("stop_timelapse")) {
        remoteTimelapseStopTrigger = true;
        remoteTimelapseStartTrigger = false;
        shouldAck = true;
        Serial.println(">> [REMOTE] Nhan lenh HUY TIMELAPSE tuc thoi!");
      }
      // 8B. LỆNH BẬT/TẮT VÔ HIỆU HÓA CHẾ ĐỘ NGỦ ĐÊM (GIỮ BƯỚC VỊ TRÍ CHIỀU)
      else if (cmd.equalsIgnoreCase("set_sleep_disabled") || cmd.equalsIgnoreCase("toggle_sleep_disabled")) {
        bool dis = false;
        json.get(jsonData, "disabled");
        if (jsonData.success) {
          dis = jsonData.boolValue;
        } else {
          json.get(jsonData, "state");
          if (jsonData.success) dis = jsonData.boolValue;
        }
        disableNightSleep = dis;
        prefs.putBool("no_sleep", disableNightSleep);
        safeSetBoolFbdo("/solar/config/voc_isc/sleep_disabled", disableNightSleep);
        safeSetBoolFbdo("/solar/tracking/sleepDisabled", disableNightSleep);
        if (disableNightSleep) {
          remoteDisableSleepTrigger = true;
          remoteEnableSleepTrigger = false;
          Serial.println(">> [REMOTE] DA BAT VO HIEU HOA NGU DEM (He thong se giu buoc o vi tri cuoi buoi chieu)!");
        } else {
          remoteEnableSleepTrigger = true;
          remoteDisableSleepTrigger = false;
          Serial.println(">> [REMOTE] DA TAT VO HIEU HOA NGU DEM (He thong se ngu dem binh thuong luc 18:00)!");
        }
        shouldAck = true;
      }
      // 8C. LỆNH CÀI ĐẶT CHU KỲ ĐÓNG NGẮT RELAY ĐO VOC/ISC (MẶC ĐỊNH 10 GIÂY)
      else if (cmd.equalsIgnoreCase("set_relay_interval")) {
        int sec = 10;
        json.get(jsonData, "interval_sec");
        if (jsonData.success && jsonData.intValue > 0) {
          sec = jsonData.intValue;
        } else {
          json.get(jsonData, "value");
          if (jsonData.success && jsonData.intValue > 0) sec = jsonData.intValue;
        }
        if (sec < 3) sec = 3;
        if (sec > 3600) sec = 3600;
        relayIntervalSec = (uint32_t)sec;
        prefs.putUInt("rly_sec", relayIntervalSec);
        safeSetIntFbdo("/solar/config/voc_isc/relay_interval_sec", (int)relayIntervalSec);
        safeSetIntFbdo("/solar/tracking/relayIntervalSec", (int)relayIntervalSec);
        Serial.printf(">> [REMOTE] Da cap nhat chu ky nhay Relay do Voc/Isc = %lu giay (Luu NVS & dong bo ESP32 #2)!\n",
                      (unsigned long)relayIntervalSec);
        shouldAck = true;
      }
      // 8D. LỆNH CÀI ĐẶT TỰ ĐỘNG ĐÓNG/NGẮT NGUỒN ESP32 #2 BAN ĐÊM (RELAY GPIO 5)
      else if (cmd.equalsIgnoreCase("set_esp2_auto_cutoff") || cmd.equalsIgnoreCase("set_esp2_cutoff")) {
        bool enabled = true;
        json.get(jsonData, "enabled");
        if (jsonData.success) {
          enabled = jsonData.boolValue;
        } else {
          json.get(jsonData, "state");
          if (jsonData.success) enabled = jsonData.boolValue;
        }
        esp2AutoCutoffEnabled = enabled;
        prefs.putBool("esp2_cut", esp2AutoCutoffEnabled);
        safeSetBoolFbdo("/solar/config/esp2_power/auto_cutoff", esp2AutoCutoffEnabled);
        safeSetBoolFbdo("/solar/tracking/esp2_auto_cutoff", esp2AutoCutoffEnabled);
        updateEsp2PowerBySchedule(true);
        Serial.printf(">> [REMOTE] Da cap nhat tu dong ngat nguon ESP2 ban dem = %s (Luu NVS)!\n",
                      esp2AutoCutoffEnabled ? "BAT (Ngat luc 18h01, bat luc 04h01)" : "TAT (Chay 24/24)");
        shouldAck = true;
      }
      // 8E. LỆNH ĐIỀU CHỈNH / ĐẢO NĂNG LƯỢNG TÍCH LŨY (Wh) TỪ XA
      else if (cmd.equalsIgnoreCase("swap_energy")) {
        double tmp = energyWhTracker;
        energyWhTracker = energyWhStatic;
        energyWhStatic = tmp;
        prefs.putFloat("wh_trk", (float)energyWhTracker);
        prefs.putFloat("wh_sta", (float)energyWhStatic);
        Serial.printf(">> [REMOTE] Da dao energy: Tracker=%.2f Wh, Static=%.2f Wh\n", energyWhTracker, energyWhStatic);
        shouldAck = true;
      }
      else if (cmd.equalsIgnoreCase("set_energy")) {
        if (json.get(jsonData, "wh_trk")) energyWhTracker = jsonData.doubleValue;
        if (json.get(jsonData, "wh_sta")) energyWhStatic = jsonData.doubleValue;
        prefs.putFloat("wh_trk", (float)energyWhTracker);
        prefs.putFloat("wh_sta", (float)energyWhStatic);
        Serial.printf(">> [REMOTE] Da set energy: Tracker=%.2f Wh, Static=%.2f Wh\n", energyWhTracker, energyWhStatic);
        shouldAck = true;
      }
      // 9. LỆNH CẬP NHẬT FIRMWARE TỪ XA QUA CLOUD (FOTA)
      else if (cmd.equalsIgnoreCase("fota") || cmd.equalsIgnoreCase("fota_update") || cmd.equalsIgnoreCase("ota_cloud")) {
        String fotaUrl = "";
        json.get(jsonData, "url");
        if (jsonData.success) fotaUrl = jsonData.stringValue;
        String fotaVer = "";
        json.get(jsonData, "version");
        if (jsonData.success) fotaVer = jsonData.stringValue;
        if (fotaUrl.length() > 0) {
          saveLastHandledCmdId(cmdId, newEmgTs);
          safeSetBoolFbdo("/solar/control/ack", true);
          Serial.printf(">> [REMOTE FOTA] Nhan lenh FOTA tu xa voi URL: %s\n", fotaUrl.c_str());
          executeCloudFOTA(fotaUrl, fotaVer);
          return;
        }
      }
      else {
        Serial.printf(">> [REMOTE] Bo qua lenh khong thuoc Tracker (ESP32 #1): '%s'\n", cmd.c_str());
        shouldAck = true;
      }
    }

    // Xử lý xác nhận lệnh (ack) và lưu vào NVS (Yêu cầu 3)
    if (shouldAck && cmdId.length() > 0) {
      saveLastHandledCmdId(cmdId, newEmgTs);
      safeSetBoolFbdo("/solar/control/ack", true);
      Serial.printf(">> [REMOTE ACK] Da xu ly va ACK lenh '%s' thanh cong! Da luu vao NVS.\n", cmdId.c_str());
    }
  }
}

// Helper kết nối Wi-Fi luân phiên giữa mạng chính (WIFI_SSID) và mạng dự phòng 4G (WIFI_BACKUP_SSID)
static bool wifiUseBackup = false;
static const char* startWiFiNextAttempt(bool preferPrimary) {
  const char *backupSsid = WIFI_BACKUP_SSID;
  const char *backupPass = WIFI_BACKUP_PASSWORD;
  bool hasBackup = (backupSsid[0] != '\0');
  if (!hasBackup || preferPrimary) {
    wifiUseBackup = false;
  } else {
    wifiUseBackup = !wifiUseBackup;
  }
  const char *targetSsid = (hasBackup && wifiUseBackup) ? backupSsid : WIFI_SSID;
  const char *targetPass = (hasBackup && wifiUseBackup) ? backupPass : WIFI_PASSWORD;
  WiFi.begin(targetSsid, targetPass);
  WiFi.setTxPower(WIFI_POWER_13dBm);
  return targetSsid;
}

// -------------------------------------------------------------------------
// 9. FREE-RTOS TASK: CHẠY ĐỘC LẬP TRÊN CORE 0 (SERIAL TELEMETRY + FIREBASE +
// OFFLINE QUEUE)
// -------------------------------------------------------------------------
void telemetryTask(void *pvParameters) {
  unsigned long lastFbPushTime = 0;
  unsigned long lastTelPrintTime = 0;
  unsigned long lastEnergyUpdateTime = 0;
  unsigned long lastOptSampleTime = 0;
  unsigned long lastQueueDrainTime = 0;
  unsigned long lastWifiCheck = 0;
  unsigned long lastRemoteCheck = 0;

  for (;;) {
    unsigned long now = millis();

    // Cập nhật nhịp tim Core 0 liên tục cho Core 1 giám sát (Dual-Core Watchdog)
    lastCore0HeartbeatMs = now;

#if (!MANUAL_SERIAL_TEST_MODE || MANUAL_SERIAL_KEEP_WIFI)
    rtcWdtTelStage = 1;
    // 0. Tự động phục hồi kết nối WiFi ngầm thông minh (chống nghẽn Driver ESP-IDF)
    static unsigned long wifiDisconnectStartMs = 0;
    static unsigned long lastWifiAttemptMs = 0;
    if (WiFi.status() != WL_CONNECTED) {
      if (wifiDisconnectStartMs == 0) wifiDisconnectStartMs = now;

      // Nếu mất mạng liên tục quá 3 phút (180s) -> Tự động restart để làm sạch Wi-Fi Radio
      if (!otaInProgress && (now - wifiDisconnectStartMs > 180000UL)) {
        Serial.println("\n>> [WIFI FATAL] Mat ket noi WiFi qua 3 phut! Tu dong restart chip...");
        delay(500);
        ESP.restart();
      }

      // Thử kết nối lại với giãn cách an toàn 30 giây (không disconnect liên tục tránh tranh chấp autoReconnect)
      if (!otaInProgress && (now - lastWifiAttemptMs >= 30000)) {
        lastWifiAttemptMs = now;
        const char *triedSsid = startWiFiNextAttempt(false);
        Serial.printf(">> [WIFI RECONNECT] Dang thu ket noi lai WiFi (%s)...\n", triedSsid);
      }
    } else {
      wifiDisconnectStartMs = 0;
    }

    // Tự động khôi phục nếu Firebase mất kết nối quá 5 phút dù Wi-Fi vẫn báo connected
    if (WiFi.status() == WL_CONNECTED) {
      if (!otaInProgress && lastSuccessfulFbPushMs > 0 && (now - lastSuccessfulFbPushMs > 300000UL)) {
        Serial.println("\n>> [FIREBASE FATAL] 5 phut lien tuc khong day duoc Telemetry len Firebase! Tu dong restart chip...");
        delay(500);
        ESP.restart();
      }
    }

    // Giám sát phân mảnh bộ nhớ RAM Heap
    static unsigned long lastHeapCheckMs = 0;
    if (now - lastHeapCheckMs >= 30000) {
      lastHeapCheckMs = now;
      uint32_t largestBlock = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
      if (largestBlock < 12000 && largestBlock > 0) {
        Serial.printf("\n>> [HEAP CRITICAL] RAM phan manh nang (khoi lon nhat: %u bytes < 12KB)! Tu dong restart...\n", largestBlock);
        delay(500);
        ESP.restart();
      }
    }

    rtcWdtTelStage = 2;
    // Xử lý nạp firmware và can thiệp qua WiFi (ArduinoOTA)
    if (WiFi.status() == WL_CONNECTED) {
      ArduinoOTA.handle();
    }

    rtcWdtTelStage = 3;
    // Đọc lệnh từ xa (Emergency Cover / Unlock / Jog) qua Firebase RTDB
    // Khi đang ở chế độ Thủ công (MANUAL) giảm chu kỳ xuống 1.5s để bấm nút Jog mượt hơn
    unsigned long remotePollInterval = (remoteManualOverride || currentTrackSource == TRACK_SRC_OFF) ? 1500UL : 5000UL;
    unsigned long remoteFbStagger = (remoteManualOverride || currentTrackSource == TRACK_SRC_OFF) ? 500UL : 2000UL;
    if (!otaInProgress && now - lastRemoteCheck >= remotePollInterval && (now - lastFbPushTime >= remoteFbStagger)) {
      lastRemoteCheck = now;
      if (WiFi.status() == WL_CONNECTED && Firebase.ready()) {
        checkRemoteFirebaseCommands();
      }
    }

    rtcWdtTelStage = 4;
    // Tự động đồng bộ WiFi NTP dự phòng khi chưa có giờ hợp lệ
    if (!otaInProgress && WiFi.status() == WL_CONNECTED &&
        (!ntpRtcSyncedOnce || time(nullptr) < 1700000000L) &&
        (lastNtpSyncAttemptMs == 0 || (now - lastNtpSyncAttemptMs >= 15000UL))) {
      lastNtpSyncAttemptMs = now;
      syncDs3231FromNtp(false);
    }

    // Kiểm tra cờ kích hoạt FOTA từ xa qua nhánh /solar/ota mỗi 15s (phản hồi nhanh)
    static unsigned long lastFotaCheck = 0;
    if (!otaInProgress && now - lastFotaCheck >= 15000) {
      lastFotaCheck = now;
      if (WiFi.status() == WL_CONNECTED && Firebase.ready()) {
        checkSystemOtaTrigger();
      }
    }
#endif

    rtcWdtTelStage = 5;
    // 1. Cập nhật đo dòng, áp, công suất và tích phân năng lượng độc lập mỗi
    // 1000ms (A4)
    if (now - lastEnergyUpdateTime >= 1000) {
      lastEnergyUpdateTime = now;
      updateEnergyAndPower();
    }

    rtcWdtTelStage = 6;
    // 2. Lấy mẫu cảm biến quang TEMT6000 định kỳ non-blocking mỗi 100ms (A13)
    if (now - lastOptSampleTime >= 100) {
      lastOptSampleTime = now;
      readOpticalSensors();
    }

    // 3. In Telemetry qua Serial Monitor (Core 0 chịu trách nhiệm, không bao
    // giờ chặn Core 1)
    if (telemetryDirty || (now - lastTelPrintTime >= 100)) {
      telemetryDirty = false;
      lastTelPrintTime = now;
      printTelemetryIfChanged();
    }

#if (!MANUAL_SERIAL_TEST_MODE || MANUAL_SERIAL_KEEP_WIFI)
    rtcWdtTelStage = 7;
    // 4. Đẩy Telemetry lên Firebase RTDB mỗi 5.0s/lần (hoặc 2.0s khi đo không dây)
    // (Mục 9)
    unsigned long fbPushInterval = MANUAL_SERIAL_TEST_MODE ? 2000 : 5000;
    if (!otaInProgress && now - lastFbPushTime >= fbPushInterval) {
      lastFbPushTime = now;
      pushTelemetryToFirebase();
    }

    rtcWdtTelStage = 8;
    // 5. Xả hàng đợi LittleFS Offline khi đã Homing xong và có kết nối Firebase (Mục 2 & Mục 9)
    // Giãn cách 2.0s/bản tin và chỉ xả khi không trùng nhịp push Telemetry để giữ socket an toàn
    if (!otaInProgress && systemHomed && WiFi.status() == WL_CONNECTED && Firebase.ready() &&
        (now - lastQueueDrainTime >= 2000) &&
        (now - lastFbPushTime >= 1500)) {
      lastQueueDrainTime = now;
      if (OfflineQueue.getPendingCount() > 0) {
        MinuteRecord pendingRec;
        if (OfflineQueue.peekRecord(pendingRec)) {
          char histPath[64];
          snprintf(histPath, sizeof(histPath), "/solar/history/%lu",
                   (unsigned long)pendingRec.epoch_ts);
          FirebaseJson hJson;
          hJson.set("epoch_ts", (double)pendingRec.epoch_ts);
          hJson.set("wh_trk", pendingRec.delta_wh_trk);
          hJson.set("wh_sta", pendingRec.delta_wh_sta);
          hJson.set("v_trk", pendingRec.v_avg_trk);
          hJson.set("i_trk", pendingRec.i_avg_trk);
          hJson.set("p_trk", pendingRec.p_avg_trk);
          hJson.set("p_peak_trk", pendingRec.p_peak_trk);
          hJson.set("v_sta", pendingRec.v_avg_sta);
          hJson.set("i_sta", pendingRec.i_avg_sta);
          hJson.set("p_sta", pendingRec.p_avg_sta);
          hJson.set("p_peak_sta", pendingRec.p_peak_sta);
          hJson.set("rtc_temp", pendingRec.rtc_temp);
          hJson.set("fsm_state", (int)pendingRec.fsm_state);
          hJson.set("sys_mode", (int)pendingRec.sys_mode);
          hJson.set("flags", (int)pendingRec.flags);
          hJson.set("source", "device");
          hJson.set("backfill", true);
          if (safeUpdateNodeFbdo(histPath, &hJson, 3000)) {
            OfflineQueue.popRecord();
            Serial.printf(">> [OFFLINE QUEUE] Day bu thanh cong ban ghi %lu "
                          "len Firebase | Con lai trong Queue: %u\n",
                          (unsigned long)pendingRec.epoch_ts,
                          (unsigned int)OfflineQueue.getPendingCount());
          }
          hJson.clear();
        }
      }
    }
#endif

    rtcWdtTelStage = 9;
    vTaskDelay(pdMS_TO_TICKS(20)); // Nhường CPU 20ms cho Scheduler & WiFi / TCP-IP stack
  }
}

void printMenu() {
  Serial.println("=======================================================");
  Serial.println("  HE THONG TEST ESP32-S3: 2 TRUC NEMA 23 + RTC + OPTICAL");
  Serial.println("=======================================================");
  Serial.printf(" >> TRUC DANG CHON DIEU KHIEN: TRUC [%d] (%s)\n", activeAxis,
                (activeAxis == 1) ? "AZIMUTH - GOC QUAY"
                                  : "ELEVATION - DO NGUA");
  Serial.println("-------------------------------------------------------");
  Serial.println(" [1] : Chuyen sang dieu khien TRUC 1 (Azimuth - Xoay Ngang)");
  Serial.println(" [2] : Chuyen sang dieu khien TRUC 2 (Elevation - Do Ngua)");
  Serial.println("-------------------------------------------------------");
  Serial.println(" PHIM DIEU KHIEN CHUYEN DONG (CHO TRUC DANG CHON):");
  Serial.println("   [A] : Quay buoc ve huong HOME (Cham Home tu dung)");
  Serial.println("   [D] : Quay buoc ra xa HOME");
  Serial.println("   [Q] : Quay LIEN TUC ve huong HOME (Cham Home tu dung)");
  Serial.println("   [E] : Quay LIEN TUC ra xa HOME");
  Serial.println(
      "   [M] : GHI DE GOC HIEN TAI LAM MOC MAC DINH (Luu Flash NVS)");
  Serial.println(
      "   [G] : AUTO FAST HOMING CHO TRUC DANG CHON (Home -> Moc mac dinh)");
  Serial.println("   [0] : Reset truc tiep goc hien tai ve 0.0°");
  Serial.println("   [I] : Dao chieu dem Encoder (+/-)");
  Serial.println("-------------------------------------------------------");
  Serial.println(" PHIM NONG DUAL, CHAN DOAN & TIN HIEU:");
  Serial.println(
      "   [H]       : DUAL AUTO HOMING: CA 2 TRUC VE HOME ROI VE MAC DINH");
  Serial.println(
      "   [Z]       : TEST LIGHT SLEEP: NGU 2 PHUT ROI HEN GIO DS3231 WAKEUP");
  Serial.println("   [V]       : BAT / TAT LIVE ENCODER MONITOR (Hien thi tung "
                 "xung khi xoay tay)");
  Serial.println("   [T]       : DIAGNOSTIC (Kiem tra muc dien ap logic tat ca "
                 "cac chan & ngat)");
  Serial.println("   [K]       : BAT / TAT STREAM MUC LOGIC THO & DEM CANH PHA "
                 "A/B (200ms)");
  Serial.println(
      "   [O]       : BAT / TAT CHE DO TU DONG BAM HUONG ANH SANG (OPTICAL)");
  Serial.println(
      "   [L]       : DOC GIA TRI 4 CAM BIEN QUANG TEMT6000 (LIVE ADC)");
  Serial.println(
      "   [C]       : DOC DONG HO THOI GIAN THUC RTC DS3231 & QUET I2C");
  Serial.println(
      "   [+] / [-] : Tang / Giam so buoc moi lan bam A/D (+/- 100 buoc)");
  Serial.println("   [>] / [<] : Tang / Giam toc do chay tay ([.] / [,])");
  Serial.println("   []] / [[] : Tang / Giam toc do Auto Homing (Delay us)");
  Serial.println("   [Space]/[X]: DUNG KHAN CAP TOAN BO DONG CO");
  Serial.println("   [R]       : HIEN THI LAI MENU NAY");
  Serial.println("-------------------------------------------------------");
  Serial.println(
      " VAN HANH BAM MAT TROI & DIEU KHIEN GOC (MUC 3, 4, 5, 6, 7):");
  Serial.println("   noaa                   : Tinh & in goc mat troi thien van "
                 "NOAA + Thoi gian RTC");
  Serial.println("   track <mode>           : Chon nguon bam: 'noaa' | "
                 "'sensor' | 'hybrid' | 'off'");
  Serial.println("   step <truc> <delta_deg>: Nhay bac tuong doi (Vi du: step "
                 "1 5 hoac step 2 -10)");
  Serial.println("   goto <truc> <goc_deg>  : Quay den goc tuyet doi (Vi du: "
                 "goto 1 45.0)");
  Serial.println("   park                   : Dua gian pin ve the do an toan "
                 "(Az=0.0°, El=90.0°)");
  Serial.println("   sleep <phut>           : Ngu tiet kiem Light Sleep, danh "
                 "thuc boi RTC Alarm 1");
  Serial.println("-------------------------------------------------------");
  Serial.println(" LENH BENCHMARK & HIEU CHUAN (PARAM REGISTRY & FLASH NVS):");
  Serial.println(
      "   params                 : In toan bo bang 38 tham so he thong");
  Serial.println("   set <TEN> <GIATRI>     : Cap nhat thu cong tham so (Kiem "
                 "tra min/max)");
  Serial.println(
      "   rollback <TEN>         : Khoi phuc gia tri truoc do cua tham so");
  Serial.println(
      "   calib save             : Luu bang tham so vao Flash NVS (kem CRC32)");
  Serial.println(
      "   calib load             : Nap lai bang tham so tu Flash NVS");
  Serial.println(
      "   calib reset            : Xoa trang NVS, ve tham so mac dinh");
  Serial.println(
      "   calib export / export  : Xuat JSON cau hinh (Chuan Firebase)");
  Serial.println("-------------------------------------------------------");
  Serial.println(" QUY TRINH KIEM CHUAN BENCH WIZARD & KHOA AN TOAN (GATING):");
  Serial.println("   bench                  : Hien thi bang trang thai 16 buoc "
                 "kiem chuan B0-B15");
  Serial.println(
      "   bench all              : Chay toan bo quy trinh tu B0 den B15");
  Serial.println("   bench <N>              : Chay buoc kiem chuan cu the (Vi "
                 "du: bench 2)");
  Serial.println("   y / n                  : Dong y (Y) hoac Bo qua (N) cap "
                 "nhat tham so");
  Serial.println("   arm                    : Kich hoat van hanh (Yeu cau pass "
                 "cac buoc Critical)");
  Serial.println(
      "   disarm                 : Khoa an toan, dung toan bo dong co");
  Serial.println(
      "   mode op / mode bench   : Chuyen doi che do Van hanh / Kiem chuan");
  Serial.println("   status                 : Kiem tra dieu kien Gating & "
                 "trang thai he thong");
  Serial.println("=======================================================");
  Serial.printf(
      " M1 DANG LUU FLASH : %+.2f do (%ld counts) | GIOI HAN: 0.0° -> %+.1f°\n",
      defaultDeg1, (long)defaultCount1, CFG_I_AZ_MAX_SOFT_LIMIT_DEG);
  Serial.printf(" M2 DANG LUU FLASH : %+.2f do (%ld counts) | GIOI HAN: %+.1f° "
                "-> %+.1f°\n",
                defaultDeg2, (long)defaultCount2, CFG_L_EL_MIN_SOFT_LIMIT_DEG,
                CFG_J_EL_MAX_SOFT_LIMIT_DEG);
  Serial.printf(
      " VI TRI ENCODER    : %s\n",
      (encoderLocation == ENCODER_ON_LOAD)
          ? "O TAI / TRUC TAM (0.15°/count, 32 xung/count - KHONG CHIA 3)"
      : (encoderLocation == ENCODER_ON_MOTOR)
          ? "O TRUC MOTOR (0.05°/count, 10.67 xung/count - CO CHIA 3)"
          : "CHUA XAC NHAN (UNKNOWN - Tam tinh 0.15°/count, hay chay Bench "
            "B2!)");
  Serial.printf(" TOC DO AUTO [G, H]: %lu Hz | TOC DO TAY: %lu Hz | GIA TOC: "
                "%lu | BUOC: %d\n",
                (unsigned long)autoSpeedHz, (unsigned long)manualSpeedHz,
                (unsigned long)stepperAccel, stepsPerPress);
  Serial.println("=======================================================\n");
}

// -------------------------------------------------------------------------
// 8. HÀM PHÁT XUNG BƯỚC KHÔNG CHẶN QUA FASTACCELSTEPPER (CÓ RAMP GIA TỐC)
// -------------------------------------------------------------------------
bool moveMotorSteps(int axis, bool direction, int32_t steps,
                    uint32_t speedHz = 0) {
  FastAccelStepper *s = (axis == 1) ? stepper1 : stepper2;
  if (axis == 1) m1MovingAwayFromHome = (direction == DIR_AWAY_HOME);
  if (axis == 2) m2MovingAwayFromHome = (direction == DIR_AWAY_HOME);
  if (!s)
    return false;

  int dir = (direction == DIR_AWAY_HOME) ? 1 : -1;
  if (!checkMotionAllowed(axis, dir)) {
    Serial.printf(">> [KHOA TRUC %d] Chieu quay %s bi khoa boi gioi han mem "
                  "hoac cong tac Home!\n",
                  axis, (dir < 0) ? "ve Home" : "ra xa Home");
    return false;
  }

  if (speedHz == 0)
    speedHz = manualSpeedHz;
  s->setSpeedInHz(speedHz);
  s->setAcceleration((axis == 2) ? EL_TRACK_ACCEL_HZ_S : stepperAccel);

  int32_t delta = (direction == DIR_AWAY_HOME) ? steps : -steps;
  s->move(delta); // Non-blocking: phần cứng RMT/MCPWM tự phát xung, CPU không
                  // bị chặn!
  requestTelemetryPrint();
  return true;
}

// -------------------------------------------------------------------------
// 9. HÀM HOMING CHUẨN XÁC TỪNG TRỤC VỀ CÔNG TẮC HÀNH TRÌNH (2 TỐC ĐỘ + LÙI AN
// TOÀN A9)
// -------------------------------------------------------------------------
bool homeAxisToSwitch(int axis) {
  FastAccelStepper *s = (axis == 1) ? stepper1 : stepper2;
  if (!s)
    return false;

  const char *axisName =
      (axis == 1) ? "Truc 1 (Azimuth)" : "Truc 2 (Elevation)";
  const bool wasHomedBefore = (axis == 1) ? homedAz : homedEl;
  const int32_t startEncBefore = (axis == 1) ? getEncoderCount1() : getEncoderCount2();
  if (axis == 1) {
    stateM1 = STATE_AUTO_HOMING;
    homedAz = false;
  } else {
    stateM2 = STATE_AUTO_HOMING;
    homedEl = false;
  }
  systemHomed = (homedAz && homedEl);

  bool userCancelled = false;
  auto checkCancel = [&]() -> bool {
    esp_task_wdt_reset();
    updateHardwareEncoders();
    if (Serial.available() > 0) {
      char c = Serial.read();
      if (c == ' ' || c == 'x' || c == 'X') {
        userCancelled = true;
        s->stopMove();
        stateM1 = STATE_IDLE;
        stateM2 = STATE_IDLE;
        Serial.printf("\n>> [STOP] Da dung khan cap Homing %s!\n", axisName);
        requestTelemetryPrint();
        return true;
      }
    }
    return false;
  };

  auto isTriggered = [&]() -> bool {
    return (axis == 1) ? isHome1Triggered() : isHome2Triggered();
  };

  uint32_t &glitchGlobal = (axis == 1) ? homeGlitchCount1 : homeGlitchCount2;
  uint32_t localGlitches = 0;

  // Dừng động cơ hoàn toàn rồi chờ RMT dừng hẳn (!s->isRunning()) trước khi setCurrentPosition(0)
  // Riêng Trục 2 (Vít me): sau khi dừng luôn chốt chạm (không chạy ép tiếp vào công tắc nếu lẫy hơi đàn hồi)
  auto confirmStaticTouch = [&](uint32_t settleMs) -> bool {
    s->forceStop();
    uint32_t tSettle = millis();
    while ((millis() - tSettle < settleMs) || (s->isRunning() && (millis() - tSettle < settleMs + 200))) {
      if (checkCancel())
        return false;
      delay(5);
    }
    if (axis == 2 || isTriggered()) {
      return true;
    }
    localGlitches++;
    glitchGlobal++;
    Serial.printf(">> [HOMING GLITCH %s] Nhieu switch (nha khi motor dung, lan #%lu) -> Bo qua & tiep tuc chay ve Home!\n",
                  axisName, (unsigned long)glitchGlobal);
    return false;
  };

  uint32_t tStart = millis();
  uint32_t fastSpd = (axis == 1) ? HOME_FAST_SPEED_HZ : EL_HOME_FAST_SPEED_HZ;
  uint32_t homeAccel = (axis == 1) ? stepperAccel : EL_HOME_ACCEL_HZ_S;
  uint32_t retractSpd = (axis == 1) ? manualSpeedHz : EL_HOME_RETRACT_SPEED_HZ;
  uint32_t medSpd = (axis == 1) ? 500 : EL_HOME_MED_SPEED_HZ;
  uint32_t creepSpd = (axis == 1) ? 150 : EL_HOME_CREEP_SPEED_HZ;
  int32_t retractExtra1 = (axis == 1) ? 200 : (int32_t)(100.0f * getPulsesPerCountEl());
  int32_t retractExtra2 = (axis == 1) ? 100 : (int32_t)(50.0f * getPulsesPerCountEl());
  uint32_t timeoutTouch1 = (axis == 1) ? 45000 : 120000;
  // Giới hạn số bước tối đa cho phép khi Homing (Trục 1: 48,000 bước ~225°; Trục 2: 60,000 counts vít me)
  const int32_t maxHomeSteps = (axis == 1) ? 48000 : (int32_t)(60000.0f * getPulsesPerCountEl());

  // Kiểm tra chốt CTHT 2 khi motor tạm dừng 35ms (triệt tiêu EMI STEP/DM556) nếu ISR bắt được >= 4 cạnh xuống FALLING
  uint32_t lastSilentCheckMs = millis();
  auto checkHome2SilentBurst = [&](uint32_t resumeSpd, bool &didPauseCheck) -> bool {
    didPauseCheck = false;
    if (axis != 2 || home2FallEdges < 4 || (millis() - lastSilentCheckMs < 350)) {
      return false;
    }
    s->forceStop();
    uint32_t tPause = millis();
    while ((millis() - tPause < 35) || (s->isRunning() && (millis() - tPause < 120))) {
      if (checkCancel())
        return false;
      delay(5);
    }
    home2FallEdges = 0;
    lastSilentCheckMs = millis();
    if (isHome2Triggered()) {
      return true;
    }
    didPauseCheck = true;
    s->setSpeedInHz(resumeSpd);
    s->setAcceleration(homeAccel);
    s->runBackward();
    return false;
  };

  // BƯỚC 0: NẾU ĐANG CHẠM HOME TỪ TRƯỚC -> LÙI RA XA ĐỂ NHẢ SWITCH
  if (isTriggered()) {
    Serial.printf(">> [%s BUOC 0] Dang cham switch san -> Dang lui dong ra xa "
                  "de nha switch...\n",
                  axisName);
    s->setSpeedInHz(retractSpd);
    s->setAcceleration(homeAccel);
    s->runForward();
    uint32_t tRetract0 = millis();
    uint32_t tStall0 = millis();
    int32_t lastSteps0 = s->getCurrentPosition();
    int32_t lastEnc0 = getEncoderCount2();
    while (isTriggered()) {
      if (checkCancel())
        return false;
      if (!s->isRunning() && (millis() - tRetract0 > 100)) {
        s->setSpeedInHz(retractSpd);
        s->setAcceleration(homeAccel);
        s->runForward();
      }
      if (axis == 2 && (millis() - tRetract0 > 450) && (millis() - tStall0 >= 400)) {
        int32_t curSteps0 = s->getCurrentPosition();
        int32_t curEnc0 = getEncoderCount2();
        if (abs(curSteps0 - lastSteps0) >= (int32_t)(300.0f * getPulsesPerCountEl()) && abs(curEnc0 - lastEnc0) < 12) {
          s->forceStop();
          stallFaultM2 = true;
          stateM1 = STATE_IDLE;
          stateM2 = STATE_IDLE;
          Serial.printf("\n>> [STALL GUARD BUOC 0 %s] Phat hien ket co khi/mat nguon khi lui switch (dSteps=%ld, dEnc=%ld) -> DUNG KHAN CAP!\n",
                        axisName, (long)abs(curSteps0 - lastSteps0), (long)abs(curEnc0 - lastEnc0));
          requestTelemetryPrint();
          return false;
        }
        tStall0 = millis();
        lastSteps0 = curSteps0;
        lastEnc0 = curEnc0;
      }
      if (millis() - tRetract0 > 10000) {
        s->stopMove();
        stateM1 = STATE_IDLE;
        stateM2 = STATE_IDLE;
        Serial.printf("\n>> [LOI AN TOAN %s] Switch bi ket dinh (Stuck LOW)! "
                      "Timeout lui nha cong tac.\n",
                      axisName);
        requestTelemetryPrint();
        return false;
      }
      delay(2);
    }
    s->stopMove();
    delay(50);
    s->move(retractExtra1); // Lùi thêm an toàn
    while (s->isRunning()) {
      if (checkCancel())
        return false;
      delay(2);
    }
    delay(200);
  }

  // =========================================================================
  // QUY TRÌNH HOMING 3 LẦN CHẠM XÁC THỰC CÔNG NGHIỆP (TRIPLE-CONFIRMED HOMING)
  // Mỗi lần chạm cách nhau ít nhất >= 0.5s và bắt buộc có chuyển động lùi cơ
  // khí + BẢO VỆ KẸT ENCODER (<0.85s) & GIỚI HẠN BƯỚC CỨNG
  // =========================================================================

  // --- LẦN 1: TIẾP CẬN NHANH ---
  Serial.printf(
      ">> [%s HOMING 1/3] Dang chay nhanh tiep can Home (%lu Hz, Timeout: %lu s, MaxSteps: %ld)...\n",
      axisName, (unsigned long)fastSpd, (unsigned long)(timeoutTouch1 / 1000), (long)maxHomeSteps);
  int32_t touch1StartSteps = s->getCurrentPosition();
  uint32_t lastStallCheck1Ms = millis();
  int32_t lastStallSteps1 = touch1StartSteps;
  int32_t lastStallEnc1 = getEncoderCount2();
  bool softApproachActive = false;
  home2FallEdges = 0;
  lastSilentCheckMs = millis();
  s->setSpeedInHz(fastSpd);
  s->setAcceleration(homeAccel);
  s->runBackward();

  while (true) {
    if (checkCancel())
      return false;
    int32_t traveledSteps1 = abs(s->getCurrentPosition() - touch1StartSteps);
    if (traveledSteps1 > maxHomeSteps) {
      s->forceStop();
      stateM1 = STATE_IDLE;
      stateM2 = STATE_IDLE;
      Serial.printf(
          "\n>> [GIOI HAN BUOC HOMING %s] Da chay %ld buoc (> %ld buoc) ma chua cham CTHT -> DUNG KHAN CAP BAO VE CO KHI!\n",
          axisName, (long)traveledSteps1, (long)maxHomeSteps);
      requestTelemetryPrint();
      return false;
    }
    // Giảm tốc êm vùng cận CTHT 2 (dưới 4,500 counts cuối) khi đã biết tọa độ để giảm EMI & rung lẫy
    int32_t curEnc2Now = (axis == 2) ? getEncoderCount2() : 0;
    if (axis == 2 && wasHomedBefore && startEncBefore > 3000 && !softApproachActive && curEnc2Now <= 4500) {
      s->setSpeedInHz(EL_HOME_SOFT_APPROACH_HZ);
      s->applySpeedAcceleration();
      softApproachActive = true;
      Serial.printf(">> [SOFT APPROACH TRUC 2] Can CTHT 2 (Enc2=%ld) -> Ha toc ve %lu Hz!\n",
                    (long)curEnc2Now, (unsigned long)EL_HOME_SOFT_APPROACH_HZ);
    }
    // Khóa cứng chống bung trục 2 nếu đã biết tọa độ mà lùi quá mốc 0 quá -900 counts (~3mm) vẫn chưa thấy CTHT 2
    if (axis == 2 && wasHomedBefore && curEnc2Now <= -900) {
      s->forceStop();
      stateM1 = STATE_IDLE;
      stateM2 = STATE_IDLE;
      Serial.printf("\n>> [CHONG BUNG TRUC 2] Enc2=%ld (<= -900) qua moc 0 ma khong nhan CTHT 2 -> DUNG KHAN CAP!\n",
                    (long)curEnc2Now);
      requestTelemetryPrint();
      return false;
    }
    if (axis == 2 && (millis() - tStart > 500) && (millis() - lastStallCheck1Ms >= 400)) {
      int32_t curSteps1 = s->getCurrentPosition();
      int32_t curEnc1 = getEncoderCount2();
      int32_t dSteps1 = abs(curSteps1 - lastStallSteps1);
      int32_t dEnc1 = abs(curEnc1 - lastStallEnc1);
      if (dSteps1 >= (int32_t)(300.0f * getPulsesPerCountEl()) && dEnc1 < 15) {
        s->forceStop();
        stallFaultM2 = true;
        stateM1 = STATE_IDLE;
        stateM2 = STATE_IDLE;
        Serial.printf(
            "\n>> [STALL GUARD HOMING TRUC 2] Phat hien ket vit me / kich hanh trinh / mat nguon (Phat %ld xung, Encoder chi nhich %ld count trong 400ms) -> NGAT KHAN CAP TRONG <0.85s!\n",
            (long)dSteps1, (long)dEnc1);
        requestTelemetryPrint();
        return false;
      }
      lastStallCheck1Ms = millis();
      lastStallSteps1 = curSteps1;
      lastStallEnc1 = curEnc1;
    }
    if (millis() - tStart > timeoutTouch1) {
      s->stopMove();
      stateM1 = STATE_IDLE;
      stateM2 = STATE_IDLE;
      Serial.printf(
          "\n>> [CANH BAO AN TOAN %s] Timeout %lu s o lan cham 1! Da dung.\n",
          axisName, (unsigned long)(timeoutTouch1 / 1000));
      requestTelemetryPrint();
      return false;
    }
    bool pausedSilent1 = false;
    if (checkHome2SilentBurst(softApproachActive ? EL_HOME_SOFT_APPROACH_HZ : fastSpd, pausedSilent1)) {
      updateHardwareEncoders();
      break;
    }
    if (userCancelled)
      return false;
    if (pausedSilent1) {
      lastStallCheck1Ms = millis();
      lastStallSteps1 = s->getCurrentPosition();
      lastStallEnc1 = getEncoderCount2();
    }
    if (isTriggered()) {
      if (confirmStaticTouch(150)) {
        updateHardwareEncoders();
        break;
      }
      if (userCancelled)
        return false;
      if (localGlitches >= 8) {
        stateM1 = STATE_IDLE;
        stateM2 = STATE_IDLE;
        Serial.printf("\n>> [LOI WIRING %s] Vuot qua %lu lan nhieu switch -> Dung an toan!\n",
                      axisName, (unsigned long)localGlitches);
        requestTelemetryPrint();
        return false;
      }
      lastStallCheck1Ms = millis();
      lastStallSteps1 = s->getCurrentPosition();
      lastStallEnc1 = getEncoderCount2();
      s->setSpeedInHz(softApproachActive ? EL_HOME_SOFT_APPROACH_HZ : fastSpd);
      s->setAcceleration(homeAccel);
      s->runBackward();
    }
    delay(1);
  }

  // Ghi nhan home_error_deg: vi tri xung luc cham lan 1 so voi 0 (Yeu cau 5)
  int32_t touch1Enc = (axis == 1) ? getEncoderCount1() : getEncoderCount2();
  float errDeg1 = (float)touch1Enc * getDegPerCount();
  if (axis == 1) homeErrorDeg1 = errDeg1;
  else homeErrorDeg2 = errDeg1;

  s->setCurrentPosition(0);
  Serial.printf(
      ">> [%s HOMING 1/3 OK] Da cham switch lan 1! home_error_deg = %+.3f° (%ld counts)\n",
      axisName, errDeg1, (long)touch1Enc);
  delay(250); // Nghỉ 0.25s triệt tiêu quán tính

  // --- LÙI NHẢ SWITCH LẦN 1 (Bắt buộc lùi cơ khí kéo dài >= 0.5s chống nhiễu
  // liên tiếp) ---
  Serial.printf(">> [%s LUI NHA 1/2] Dang lui dong ra xa (bat buoc >= 0.5s nha "
                "switch + %ld buoc)...\n",
                axisName, (long)retractExtra1);
  uint32_t tRetract1 = millis();
  s->setSpeedInHz(retractSpd);
  s->setAcceleration(homeAccel);
  s->runForward();

  while (isTriggered()) {
    if (checkCancel())
      return false;
    if (!s->isRunning() && (millis() - tRetract1 > 100)) {
      s->setSpeedInHz(retractSpd);
      s->setAcceleration(homeAccel);
      s->runForward();
    }
    if (millis() - tRetract1 > 10000) {
      s->stopMove();
      stateM1 = STATE_IDLE;
      stateM2 = STATE_IDLE;
      Serial.printf("\n>> [LOI AN TOAN %s] Switch bi ket dinh! Timeout lui nha "
                    "cong tac.\n",
                    axisName);
      return false;
    }
    delay(2);
  }
  s->stopMove();
  delay(50);
  s->move(retractExtra1); // Lùi thêm an toàn
  while (s->isRunning()) {
    if (checkCancel())
      return false;
    delay(2);
  }

  // Đảm bảo khoảng cách thời gian giữa 2 lần chạm ít nhất 0.5 giây
  while (millis() - tRetract1 < 500) {
    if (checkCancel())
      return false;
    delay(10);
  }
  delay(200);

  // --- LẦN 2: TIẾP CẬN TỐC ĐỘ VỪA XÁC THỰC (Medium Verification) ---
  Serial.printf(
      ">> [%s HOMING 2/3] Dang tiep can lan 2 toc do vua (%lu Hz)...\n",
      axisName, (unsigned long)medSpd);
  uint32_t tApproach2 = millis();
  home2FallEdges = 0;
  lastSilentCheckMs = millis();
  s->setSpeedInHz(medSpd);
  s->setAcceleration(homeAccel);
  s->runBackward();

  while (true) {
    if (checkCancel())
      return false;
    if (millis() - tApproach2 > 15000) {
      s->stopMove();
      stateM1 = STATE_IDLE;
      stateM2 = STATE_IDLE;
      Serial.printf(
          "\n>> [CANH BAO AN TOAN %s] Timeout 15s o lan cham 2! Da dung.\n",
          axisName);
      return false;
    }
    bool pausedSilent2 = false;
    if (checkHome2SilentBurst(medSpd, pausedSilent2)) {
      updateHardwareEncoders();
      break;
    }
    if (userCancelled)
      return false;
    if (isTriggered()) {
      if (confirmStaticTouch(100)) {
        updateHardwareEncoders();
        break;
      }
      if (userCancelled)
        return false;
      if (localGlitches >= 8) {
        stateM1 = STATE_IDLE;
        stateM2 = STATE_IDLE;
        Serial.printf("\n>> [LOI WIRING %s] Vuot qua %lu lan nhieu switch o lan 2 -> Dung an toan!\n",
                      axisName, (unsigned long)localGlitches);
        return false;
      }
      s->setSpeedInHz(medSpd);
      s->setAcceleration(homeAccel);
      s->runBackward();
    }
    delay(1);
  }
  s->setCurrentPosition(0);
  Serial.printf(
      ">> [%s HOMING 2/3 OK] Da cham switch lan 2! Xac thuc thanh cong.\n",
      axisName);
  delay(250);

  // --- LÙI NHẢ SWITCH LẦN 2 (Bắt buộc lùi cơ khí kéo dài >= 0.5s) ---
  Serial.printf(">> [%s LUI NHA 2/2] Dang lui dong ra xa (bat buoc >= 0.5s nha "
                "switch + %ld buoc)...\n",
                axisName, (long)retractExtra2);
  uint32_t tRetract2 = millis();
  s->setSpeedInHz(retractSpd);
  s->setAcceleration(homeAccel);
  s->runForward();

  while (isTriggered()) {
    if (checkCancel())
      return false;
    if (!s->isRunning() && (millis() - tRetract2 > 100)) {
      s->setSpeedInHz(retractSpd);
      s->setAcceleration(homeAccel);
      s->runForward();
    }
    if (millis() - tRetract2 > 10000) {
      s->stopMove();
      stateM1 = STATE_IDLE;
      stateM2 = STATE_IDLE;
      Serial.printf(
          "\n>> [LOI AN TOAN %s] Switch bi ket dinh o lan lui 2! Da dung.\n",
          axisName);
      return false;
    }
    delay(2);
  }
  s->stopMove();
  delay(50);
  s->move(retractExtra2); // Lùi thêm an toàn
  while (s->isRunning()) {
    if (checkCancel())
      return false;
    delay(2);
  }

  // Đảm bảo khoảng cách thời gian giữa lần chạm 2 và 3 ít nhất 0.5 giây
  while (millis() - tRetract2 < 500) {
    if (checkCancel())
      return false;
    delay(10);
  }
  delay(200);

  // --- LẦN 3: RÀ SIÊU CHẬM CHỐT MỐC GỐC TUYỆT ĐỐI (Ultra-Precision Creep) ---
  Serial.printf(
      ">> [%s HOMING 3/3] Dang ra sieu cham chot goc tuyet doi (%lu Hz)...\n",
      axisName, (unsigned long)creepSpd);
  uint32_t tCreepStart = millis();
  home2FallEdges = 0;
  lastSilentCheckMs = millis();
  s->setSpeedInHz(creepSpd);
  s->setAcceleration(homeAccel);
  s->runBackward();

  while (true) {
    if (checkCancel())
      return false;
    if (millis() - tCreepStart > 20000) {
      s->stopMove();
      stateM1 = STATE_IDLE;
      stateM2 = STATE_IDLE;
      Serial.printf(
          "\n>> [CANH BAO AN TOAN %s] Timeout 20s o lan cham 3! Da dung.\n",
          axisName);
      return false;
    }
    bool pausedSilent3 = false;
    if (checkHome2SilentBurst(creepSpd, pausedSilent3)) {
      updateHardwareEncoders();
      break;
    }
    if (userCancelled)
      return false;
    if (isTriggered()) {
      if (confirmStaticTouch(100)) {
        updateHardwareEncoders();
        break;
      }
      if (userCancelled)
        return false;
      if (localGlitches >= 8) {
        stateM1 = STATE_IDLE;
        stateM2 = STATE_IDLE;
        Serial.printf("\n>> [LOI WIRING %s] Vuot qua %lu lan nhieu switch o lan 3 -> Dung an toan!\n",
                      axisName, (unsigned long)localGlitches);
        return false;
      }
      s->setSpeedInHz(creepSpd);
      s->setAcceleration(homeAccel);
      s->runBackward();
    }
    delay(1);
  }
  // Kiem chung lan cham 3 so voi lan cham 2 (Yeu cau 5)
  int32_t touch3StepPos = s->getCurrentPosition();
  s->setCurrentPosition(0);

  int32_t diffSteps23 = abs(touch3StepPos);
  float diffDeg23 = (float)diffSteps23 / ((axis == 2) ? getPulsesPerCountEl() : getPulsesPerCount()) * getDegPerCount();
  Serial.printf(">> [%s KIEM CHUNG 3 vs 2] Sai lech vi tri cham: %ld buoc (%+.3f°)\n",
                axisName, (long)diffSteps23, diffDeg23);

  // Nguong sai lech cho phep giua 2 lan cham tinh: ~0.14°
  int32_t maxDiff23 = (axis == 2) ? (int32_t)(15.0f * getPulsesPerCountEl()) : 30;
  if (diffSteps23 > maxDiff23) {
    Serial.printf(">> [CANH BAO HOMING] Sai lech giua lan 3 va 2 vuot nguong (%ld buoc > %ld buoc)!\n",
                  (long)diffSteps23, (long)maxDiff23);
  }

  // Đo độ lặp lại cơ học Homing (Repeatability Metric)
  int32_t touchCnt = (axis == 1) ? getEncoderCount1() : getEncoderCount2();
  int32_t prevTouch = (axis == 1) ? lastHomeTouchCount1 : lastHomeTouchCount2;
  int32_t diffRepeat = touchCnt - prevTouch;
  if (axis == 1)
    lastHomeTouchCount1 = touchCnt;
  else
    lastHomeTouchCount2 = touchCnt;
  Serial.printf(">> [DO LAP LAI CO HOC - REPEATABILITY] %s Touch Cnt: %ld "
                "(Delta: %+ld counts | %+.3f°)\n",
                axisName, (long)touchCnt, (long)diffRepeat,
                (float)diffRepeat * getDegPerCount());

  if (axis == 1)
    resetEncoder1(0);
  else
    resetEncoder2(0);

  // --- BƯỚC PULL-OFF AN TOÀN (LÙI RA XA ĐỂ NHẢ HOÀN TOÀN CÔNG TẮC HÀNH TRÌNH) ---
  // Đảm bảo kết thúc Homing thì switch hoàn toàn hở (untriggered), tránh tì đè liên tục và chống kẹt
  Serial.printf(">> [%s PULL-OFF] Dang lui chu dong de nha hoan toan cong tac...\n", axisName);
  s->setSpeedInHz(retractSpd);
  s->setAcceleration(homeAccel);
  s->runForward();
  uint32_t tPullOff = millis();
  while (isTriggered()) {
    if (checkCancel()) return false;
    if (!s->isRunning() && (millis() - tPullOff > 100)) {
      s->setSpeedInHz(retractSpd);
      s->setAcceleration(homeAccel);
      s->runForward();
    }
    if (millis() - tPullOff > 6000) {
      s->stopMove();
      break;
    }
    delay(2);
  }
  s->stopMove();
  delay(30);
  // Lùi thêm vùng đệm an toàn (150 bước M1 / 600 bước M2)
  s->move((axis == 1) ? 150 : 600);
  while (s->isRunning()) {
    if (checkCancel()) return false;
    updateHardwareEncoders();
    delay(2);
  }
  delay(100);

  // Tự động kiểm tra cực tính Encoder Trục 2 khi lùi ra khỏi CTHT 2 (luôn đảm bảo đếm DƯƠNG +)
  updateHardwareEncoders();
  if (axis == 2) {
    if (getEncoderCount2() < -5) {
      invertEncoderDir2 = !invertEncoderDir2;
      prefs.putBool("inv_enc2", invertEncoderDir2);
      Serial.println(">> [AUTO POLARITY] Da tu dong dao chieu dem Encoder 2 sang DUONG (+).");
    }
  }

  // Cập nhật tọa độ vị trí thực tế sau khi lùi nhả switch:
  int32_t pullSteps = s->getCurrentPosition();
  float pulsesPerCount = (axis == 1) ? getPulsesPerCount() : getPulsesPerCountEl();
  int32_t pullEncCounts = (int32_t)((float)pullSteps / pulsesPerCount);
  if (axis == 1)
    resetEncoder1(pullEncCounts);
  else
    resetEncoder2(pullEncCounts);

  Serial.printf(">> [HOMING HOAN TAT 100%%] %s DA XAC THUC DU 3 LAN CHAM & LUI NHA SWITCH -> MOC CHUAN TUYET DOI! (Vi tri: %ld buoc, %ld counts)\n",
                axisName, (long)pullSteps, (long)pullEncCounts);
  if (axis == 1) {
    homedAz = true;
    stallFaultM1 = false;
    m1StallRetryCount = 0;
    m1StallRetryPending = false;
  } else {
    homedEl = true;
    stallFaultM2 = false;
    m2StallRetryCount = 0;
    m2StallRetryPending = false;
  }
  systemHomed = (homedAz && homedEl);
  if (systemHomed) homingFault = false;
  stateM1 = STATE_IDLE;
  stateM2 = STATE_IDLE;
  requestTelemetryPrint();
  delay(150);
  return true;
}

// -------------------------------------------------------------------------
// 9B. SINGLE AUTO HOMING CHO 1 TRỤC [G]: TÌM GỐC 2 TỐC ĐỘ + VỀ DEFAULT
// -------------------------------------------------------------------------
void runSingleAutoHoming(int axis) {
  if (!homeAxisToSwitch(axis))
    return;

  FastAccelStepper *s = (axis == 1) ? stepper1 : stepper2;
  const char *axisName =
      (axis == 1) ? "Truc 1 (Azimuth)" : "Truc 2 (Elevation)";
  float targetDeg = (axis == 1) ? defaultDeg1 : defaultDeg2;
  int32_t targetCount = (axis == 1) ? defaultCount1 : defaultCount2;

  Serial.println(">> [BUOC 4] Dang quay ve vi tri mac dinh da luu (Target-Step "
                 "Control)...");
  if (axis == 1)
    stateM1 = STATE_AUTO_SEEK_DEFAULT;
  else
    stateM2 = STATE_AUTO_SEEK_DEFAULT;

  int32_t targetSteps = (int32_t)((float)targetCount * getPulsesPerCount());
  s->setSpeedInHz(autoSpeedHz);
  s->setAcceleration(stepperAccel);
  s->moveTo(targetSteps);

  uint32_t p2Start = millis();

  while (s->isRunning()) {
    esp_task_wdt_reset();
    updateHardwareEncoders();
    if (Serial.available() > 0) {
      char c = Serial.read();
      if (c == ' ' || c == 'x' || c == 'X') {
        s->stopMove();
        stateM1 = STATE_IDLE;
        stateM2 = STATE_IDLE;
        return;
      }
    }

    if (axis == 1 && getAngleDeg1() >= CFG_I_AZ_MAX_SOFT_LIMIT_DEG) {
      s->stopMove();
      Serial.printf(
          "\n>> [GIOI HAN MEM] Truc 1 da cham gioi han mem max %.1f°!\n",
          CFG_I_AZ_MAX_SOFT_LIMIT_DEG);
      break;
    }

    if (millis() - p2Start > 35000) {
      s->stopMove();
      stateM1 = STATE_IDLE;
      stateM2 = STATE_IDLE;
      Serial.println(
          "\n>> [CANH BAO AN TOAN] Timeout 35s Seek Default! Da dung.");
      requestTelemetryPrint();
      return;
    }
    delay(2);
  }
  Serial.printf(">> [%s VE DICH] Dat: %+.2f do gian pin (%ld counts)\n",
                axisName, (axis == 1) ? getAngleDeg1() : getAngleDeg2(),
                (long)((axis == 1) ? getEncoderCount1() : getEncoderCount2()));

  while (s->isRunning()) {
    esp_task_wdt_reset();
    updateHardwareEncoders();
    delay(2);
  }

  stateM1 = STATE_IDLE;
  stateM2 = STATE_IDLE;
  systemHomed = true;
  Serial.printf("\n>> [HOAN TAT] %s da hoan tat Homing 2 toc do va ve vi tri "
                "mac dinh!\n\n",
                axisName);
  requestTelemetryPrint();
}

// -------------------------------------------------------------------------
// 10. DUAL HOMING VỀ SWITCH: TUẦN TỰ AN TOÀN (EL TRƯỚC -> AZ SAU)
// -------------------------------------------------------------------------
bool runDualHomingToSwitches() {
  if (!stepper1 || !stepper2)
    return false;

  Serial.println("\n=======================================================");
  Serial.println(">> [DUAL AUTO HOMING CHUAN: ELEVATION TRUOC -> AZIMUTH SAU]");
  Serial.println(
      "   Giai doan 1: Truc 2 (Elevation) ngua len switch Home chot moc 90.0°");
  Serial.println("   Giai doan 2: Truc 1 (Azimuth) quay ngang ve switch Home "
                 "chot moc 0.0°");
  Serial.println("   (Tranh hoan toan sut ap inrush nguon 24V & triet tieu "
                 "nhiễu cheo switch)");
  Serial.println("=======================================================");

  // 1. Trục 2 (Elevation) Home trước để nâng giàn pin an toàn, chống cấn khung
  homingFault = false;
  stallFaultM1 = false;
  stallFaultM2 = false;
  homeGlitchCount1 = 0;
  homeGlitchCount2 = 0;
  m1StallRetryCount = 0;
  m1StallRetryPending = false;
  m2StallRetryCount = 0;
  m2StallRetryPending = false;
  Serial.println(">> [GIAI DOAN 1/2] BAT DAU HOMING TRUC 2 (ELEVATION)...");
  homedEl = homeAxisToSwitch(2);
  if (!homedEl) {
    homingFault = true;
    systemHomed = false;
    systemFsmState = FSM_STATE_FAULT;
    currentTrackSource = TRACK_SRC_OFF;
    autoOpticalTracking = false;
    Serial.println(">> [THAT BAI] Homing Truc 2 khong thanh cong! Set FAULT va khoa bam.");
    requestTelemetryPrint();
    return false;
  }

  delay(250); // Nghỉ 0.25s triệt tiêu quán tính cơ khí

  // 2. Trục 1 (Azimuth) Home sau khi Trục 2 đã an toàn (tự thử lại 1 lần nếu có nhiễu switch)
  Serial.println(">> [GIAI DOAN 2/2] BAT DAU HOMING TRUC 1 (AZIMUTH)...");
  homedAz = homeAxisToSwitch(1);
  if (!homedAz) {
    Serial.println(">> [RETRY HOMING AZ] Lan 1 that bai -> Nghi 500ms va thu lai Homing Truc 1...");
    uint32_t tRetryWait = millis();
    while (millis() - tRetryWait < 500) {
      esp_task_wdt_reset();
      delay(50);
    }
    homedAz = homeAxisToSwitch(1);
  }
  if (!homedAz) {
    homingFault = true;
    systemHomed = false;
    systemFsmState = FSM_STATE_FAULT;
    currentTrackSource = TRACK_SRC_OFF;
    autoOpticalTracking = false;
    Serial.println(">> [THAT BAI] Homing Truc 1 khong thanh cong sau 2 lan thu! Set FAULT va khoa bam.");
    requestTelemetryPrint();
    return false;
  }

  systemHomed = true;
  homingFault = false;
  stallFaultM1 = false;
  stallFaultM2 = false;
  Serial.println("\n>> [HOMING CHOT MOC HOAN TAT 100%] Ca 2 truc da chot "
                 "switch 0.0° tuyet doi!");
  requestTelemetryPrint();
  return true;
}

// -------------------------------------------------------------------------
// 10B. DUAL AUTO HOMING & SEEK DEFAULT (PHÍM H): TÌM GỐC 2 TỐC ĐỘ + VỀ DEFAULT
// -------------------------------------------------------------------------
void runDualAutoHoming() {
  if (!runDualHomingToSwitches())
    return;

  Serial.println(">> Nghi 0.25s triet tieu quan tinh truoc khi sang Pha 2...");
  delay(250);

  auto checkCancel = [&]() -> bool {
    esp_task_wdt_reset();
    updateHardwareEncoders();
    if (Serial.available() > 0) {
      char c = Serial.read();
      if (c == ' ' || c == 'x' || c == 'X') {
        stepper1->stopMove();
        stepper2->stopMove();
        stateM1 = STATE_IDLE;
        stateM2 = STATE_IDLE;
        Serial.println("\n>> [STOP] Da dung khan cap Seek Default!");
        requestTelemetryPrint();
        return true;
      }
    }
    return false;
  };

  // PHA 2: CHẠY ĐỒNG THỜI VỀ VỊ TRÍ MẶC ĐỊNH M1 VÀ M2 (TARGET-STEP MOTION AN
  // TOÀN TUYỆT ĐỐI)
  Serial.println(">> Pha 2: Ca 2 truc dang DONG THOI quay ve vi tri mac dinh "
                 "(Target-Step Control)...");
  stateM1 = STATE_AUTO_SEEK_DEFAULT;
  stateM2 = STATE_AUTO_SEEK_DEFAULT;

  int32_t targetSteps1 = (int32_t)((float)defaultCount1 * getPulsesPerCount());
  int32_t targetSteps2 = (int32_t)((float)defaultCount2 * getPulsesPerCount());

  stepper1->setSpeedInHz(autoSpeedHz);
  stepper1->setAcceleration(stepperAccel);
  stepper1->moveTo(targetSteps1);

  delay(50); // Giãn cách 50ms chống sụt áp nguồn inrush

  stepper2->setSpeedInHz(autoSpeedHz);
  stepper2->setAcceleration(stepperAccel);
  stepper2->moveTo(targetSteps2);

  uint32_t p2Start = millis();

  while (stepper1->isRunning() || stepper2->isRunning()) {
    if (checkCancel())
      return;
    esp_task_wdt_reset();
    updateHardwareEncoders();

    // Giám sát an toàn giới hạn mềm Trục 1 (chống xoắn cáp)
    if (stepper1->isRunning() &&
        getAngleDeg1() >= CFG_I_AZ_MAX_SOFT_LIMIT_DEG) {
      stepper1->stopMove();
      Serial.println(
          "\n>> [GIOI HAN MEM] Truc 1 da cham gioi han mem max 270°!");
    }

    if (millis() - p2Start > 35000) {
      stepper1->stopMove();
      stepper2->stopMove();
      stateM1 = STATE_IDLE;
      stateM2 = STATE_IDLE;
      Serial.println(
          "\n>> [CANH BAO AN TOAN] Timeout 35s Seek Default! Da dung.");
      requestTelemetryPrint();
      return;
    }
    delay(2);
  }
  Serial.printf(">> [M1 VE DICH] Truc 1 dat: %+.2f do (%ld counts)\n",
                getAngleDeg1(), (long)getEncoderCount1());
  Serial.printf(">> [M2 VE DICH] Truc 2 dat: %+.2f do (%ld counts)\n",
                getAngleDeg2(), (long)getEncoderCount2());

  while (stepper1->isRunning() || stepper2->isRunning()) {
    esp_task_wdt_reset();
    updateHardwareEncoders();
    delay(2);
  }

  stateM1 = STATE_IDLE;
  stateM2 = STATE_IDLE;
  systemHomed = true;
  Serial.println("\n=======================================================");
  Serial.println(">> [DUAL AUTO HOAN TAT 100%] CA 2 TRUC DA VE DUNG DICH!");
  Serial.printf("   Truc 1 (Azimuth)  : %+.2f do giang pin (%ld counts)\n",
                getAngleDeg1(), (long)getEncoderCount1());
  Serial.printf("   Truc 2 (Elevation): %+.2f do giang pin (%ld counts)\n",
                getAngleDeg2(), (long)getEncoderCount2());
  Serial.println("=======================================================");
  requestTelemetryPrint();
}

// -------------------------------------------------------------------------
// 10. SETUP
// -------------------------------------------------------------------------
void setup() {
  Serial.begin(115200);

  delay(300);
  Serial.println("\n\n=======================================================");
  Serial.println(">> BO MACH ESP32-S3 DUAL SOLAR TRACKER DA KHOI DONG!");
  esp_reset_reason_t rstReason = esp_reset_reason();
  Serial.printf(">> [RESET REASON] Code %d: ", (int)rstReason);
  switch (rstReason) {
  case ESP_RST_POWERON:
    Serial.println("POWER ON (Cap nguon moi)");
    break;
  case ESP_RST_SW:
    Serial.println("SOFTWARE RESET (Lenh phan mem)");
    break;
  case ESP_RST_PANIC:
    Serial.println("EXCEPTION / CRASH PANIC");
    break;
  case ESP_RST_INT_WDT:
    Serial.println("INTERRUPT WATCHDOG");
    break;
  case ESP_RST_TASK_WDT:
    Serial.println("TASK WATCHDOG TIMEOUT (Loop blocked)");
    break;
  case ESP_RST_WDT:
    Serial.println("OTHER WATCHDOG");
    break;
  case ESP_RST_DEEPSLEEP:
    Serial.println("DEEP SLEEP WAKE");
    break;
  case ESP_RST_BROWNOUT:
    Serial.println("BROWNOUT (Sut ap nguon 3.3V/5V/24V)!");
    break;
  default:
    Serial.println("UNKNOWN");
    break;
  }
  Serial.println("=======================================================");

  // 1. Khởi tạo FastAccelStepper Engine trên Core 1 (chống StepperTask priority 24 chiếm Core 0 của WiFi/IDLE0)
  engine.init(1);
  stepper1 = engine.stepperConnectToPin(M1_PUL_PIN, DRIVER_RMT);
  if (stepper1) {
    stepper1->setDirectionPin(M1_DIR_PIN);
    stepper1->setEnablePin(M1_ENA_PIN, true); // LOW=Enable, HIGH=Disable DM556 #1
    stepper1->setSpeedInHz(manualSpeedHz);
    stepper1->setAcceleration(stepperAccel);
    stepper1->setAutoEnable(true);
    stepper1->setDelayToEnable(20000); // Mo driver truoc 20ms
    stepper1->setDelayToDisable(1500); // Tu ngat dong giu sau 1.5s khi dung nghi 15p/ngu dem
    Serial.println(">> [STEPPER 1 OK] Da khoi tao FastAccelStepper M1 (Auto-ENA G15)!");
  } else {
    Serial.println(
        ">> [LOI] Khong the khoi tao Stepper 1 qua FastAccelStepper!");
  }

  stepper2 = engine.stepperConnectToPin(M2_PUL_PIN, DRIVER_RMT);
  if (stepper2) {
    stepper2->setDirectionPin(M2_DIR_PIN, false); // Đảo cực tính DIR cho động cơ 2 (sau khi đấu đúng PUL/DIR/ENA): runBackward() đi LÊN về CTHT 2, runForward() đi XUỐNG ra xa CTHT 2
    stepper2->setEnablePin(M2_ENA_PIN, true); // LOW=Enable, HIGH=Disable DM556 #2
    stepper2->setSpeedInHz(manualSpeedHz);
    stepper2->setAcceleration(stepperAccel);
    stepper2->setAutoEnable(true);
    stepper2->setDelayToEnable(20000); // Mo driver truoc 20ms
    stepper2->setDelayToDisable(1500); // Tu ngat dong giu sau 1.5s khi dung nghi 15p/ngu dem
    Serial.println(">> [STEPPER 2 OK] Da khoi tao FastAccelStepper M2 (Auto-ENA G14)!");
  } else {
    Serial.println(
        ">> [LOI] Khong the khoi tao Stepper 2 qua FastAccelStepper!");
  }

  // 2. Cấu hình Công tắc hành trình Home
  pinMode(M1_HOME_SW_PIN, INPUT_PULLUP);
  pinMode(M2_HOME_SW_PIN, INPUT_PULLUP);
  attachInterrupt(digitalPinToInterrupt(M2_HOME_SW_PIN), isrHome2Falling, FALLING);

  // 3. Cấu hình chân Encoder và khởi tạo bộ đếm phần cứng PCNT 4X với Glitch
  // Filter
  pinMode(M1_ENC_A_PIN, INPUT_PULLUP);
  pinMode(M1_ENC_B_PIN, INPUT_PULLUP);
  pinMode(M2_ENC_A_PIN, INPUT_PULLUP);
  pinMode(M2_ENC_B_PIN, INPUT_PULLUP);

  initPcntEncoder(PCNT_UNIT_0, M1_ENC_A_PIN, M1_ENC_B_PIN);
  initPcntEncoder(PCNT_UNIT_1, M2_ENC_A_PIN, M2_ENC_B_PIN);

  // A11: Không tự ý gắn ngắt mềm rawEdges lúc setup() để giải phóng CPU.
  // Ngắt chỉ được bật theo yêu cầu khi chạy Bench hoặc bật chế độ theo dõi xung
  // thô [K] / [V].
  disableRawEdgeInterrupts();

  Serial.println(">> [PCNT HARDWARE OK] Da khoi tao PCNT Unit 0 & Unit 1 "
                 "(Hardware 4X + Glitch Filter 1.0us)!");

  // 4. Khởi tạo Flash NVS (Preferences) & Nạp CalibrationStore
  prefs.begin("solar_pos", false);

  // Khởi tạo Bảng tham số trung tâm (ParamRegistry) & Nạp dữ liệu NVS Flash
  // (CalibrationStore)
  CalibrationStore.begin();
  if (!prefs.getBool("mig_v234b", false)) {
    float oldSoftMaxAz = ParamRegistry.get("SOFT_MAX_AZ", 200.0f);
    float oldSoftMinEl = ParamRegistry.get("L_EL_MIN_SOFT", 30.0f);
    float oldSoftMaxEl = ParamRegistry.get("SOFT_MAX_EL", 90.0f);
    ParamRegistry.set("SOFT_MAX_AZ", 200.0f, PARAM_SRC_MANUAL, "V234");
    ParamRegistry.set("L_EL_MIN_SOFT", 30.0f, PARAM_SRC_MANUAL, "V234");
    ParamRegistry.set("SOFT_MAX_EL", 90.0f, PARAM_SRC_MANUAL, "V234");
    CalibrationStore.save();
    prefs.putBool("mig_v234b", true);
    Serial.printf(">> [MIGRATION v2.3.4] AZ max: %.1f->200.0° | EL: [%.1f, %.1f]->[30.0, 90.0]° (Da luu NVS)\n",
                  oldSoftMaxAz, oldSoftMinEl, oldSoftMaxEl);
  }
  if (!prefs.getBool("mig_v2324", false)) {
    prefs.putBool("inv_enc1", true);
    ParamRegistry.set("ENC_INVERT_AZ", 1.0f, PARAM_SRC_MANUAL, "V2324");
    ParamRegistry.set("MANUAL_SPEED_AZ", 1000.0f, PARAM_SRC_MANUAL, "V2324");
    ParamRegistry.set("POS_STEP_SPEED_HZ", 1000.0f, PARAM_SRC_MANUAL, "V2324");
    ParamRegistry.set("U_MAX_ACCEL_AZ", 1500.0f, PARAM_SRC_MANUAL, "V2324");
    CalibrationStore.save();
    prefs.putBool("mig_v2324", true);
    Serial.println(">> [MIGRATION v2.3.24] ENC1_INV=TRUE | AZ speed=1000Hz, accel=1500Hz/s (Da luu NVS)");
  }
  loadLastHandledCmdId();

  // Khởi tạo Bench Wizard (16 bước B0-B15 & Operation Gating)
  BenchWizard.begin();

  // Đồng bộ vị trí Encoder & tốc độ từ ParamRegistry
  encoderLocation = (EncoderLocation)ParamRegistry.getInt(
      "ENCODER_ON_LOAD", (int)ENCODER_LOC_UNKNOWN);
  manualSpeedHz = (uint32_t)ParamRegistry.get("MANUAL_SPEED_AZ", 1000.0f);
  stepperAccel = (uint32_t)ParamRegistry.get("U_MAX_ACCEL_AZ", 1500.0f);
#if MANUAL_SERIAL_TEST_MODE
  manualSpeedHz1 = manualSpeedHz; // Trục 1 giữ nguyên tốc độ cũ (1200 Hz)
  stepperAccel1  = stepperAccel;  // Trục 1 giữ nguyên gia tốc cũ (7000)
  stepsPerPress1 = 400;           // Trục 1 giữ nguyên 400 bước
  manualSpeedHz2 = EL_HOME_FAST_SPEED_HZ; // Trục 2 đồng bộ theo 25600 xung/vòng
  stepperAccel2  = EL_HOME_ACCEL_HZ_S;
  stepsPerPress2 = 25600;
  // Mặc định lúc khởi động activeAxis = 1 -> áp dụng thông số Trục 1
  manualSpeedHz = manualSpeedHz1;
  stepperAccel  = stepperAccel1;
  stepsPerPress = stepsPerPress1;
  if (stepper1) {
    stepper1->setSpeedInHz(manualSpeedHz1);
    stepper1->setAcceleration(stepperAccel1);
  }
  if (stepper2) {
    stepper2->setSpeedInHz(manualSpeedHz2);
    stepper2->setAcceleration(stepperAccel2);
  }
#endif
  invertEncoderDir1 = prefs.getBool(
      "inv_enc1", (ParamRegistry.getInt("ENC_INVERT_AZ", 1) == 1));
  invertEncoderDir2 = prefs.getBool(
      "inv_enc2", (ParamRegistry.getInt("ENC_INVERT_EL", 0) == 1));
  if (!prefs.isKey("def_cnt1"))
    prefs.putInt("def_cnt1", INIT_DEFAULT_COUNTS_1);
  if (!prefs.isKey("def_cnt2"))
    prefs.putInt("def_cnt2", INIT_DEFAULT_COUNTS_2);

  defaultCount1 = prefs.getInt("def_cnt1", INIT_DEFAULT_COUNTS_1);
  defaultDeg1 = (float)defaultCount1 * getDegPerCount();
  prefs.putFloat("def_deg1", defaultDeg1);

  defaultCount2 = prefs.getInt("def_cnt2", INIT_DEFAULT_COUNTS_2);
  defaultDeg2 = (float)defaultCount2 * getDegPerCount();
  prefs.putFloat("def_deg2", defaultDeg2);

  // Khôi phục cấu hình Vô hiệu hóa ngủ đêm & Chu kỳ đóng ngắt Relay đo Voc/Isc
  disableNightSleep = prefs.getBool("no_sleep", false);
  relayIntervalSec = prefs.getUInt("rly_sec", 10);
  if (relayIntervalSec < 3 || relayIntervalSec > 3600) relayIntervalSec = 10;
  lastAfternoonPhi = prefs.getFloat("aft_phi", CFG_I_AZ_MAX_SOFT_LIMIT_DEG - 0.2f);
  lastAfternoonEps = prefs.getFloat("aft_eps", CFG_L_EL_MIN_SOFT_LIMIT_DEG + 0.2f);
  Serial.printf(">> [NVS CONFIG] disableNightSleep = %s | relayIntervalSec = %lu s | AfternoonHold = (%+.1f°, %+.1f°)\n",
                disableNightSleep ? "ON (Khong ngu dem)" : "OFF (Ngu 18h-04h)",
                (unsigned long)relayIntervalSec, lastAfternoonPhi, lastAfternoonEps);

  // Khởi tạo chân Relay nguồn ESP32 #2 (GPIO 5)
  pinMode(PIN_RELAY_ESP2_PWR, OUTPUT);
  esp2AutoCutoffEnabled = prefs.getBool("esp2_cut", true); // Mặc định: BẬT tự động ngắt đêm 18h01, bật sáng 04h01
  applyEsp2Power(true); // An toàn: Luôn đóng relay cấp nguồn khi khởi động
  Serial.printf(">> [ESP2 POWER INIT] GPIO %d = %s | AutoCutoff = %s\n",
                PIN_RELAY_ESP2_PWR,
                esp2PowerOn ? "HIGH (ON)" : "LOW (OFF)",
                esp2AutoCutoffEnabled ? "BAT (18h01-04h01)" : "TAT (24/24)");

  if (isHome1Triggered())
    resetEncoder1(0);
  if (isHome2Triggered())
    resetEncoder2(0);

  // Kiểm tra trạng thái Homing khi khởi động (A3)
  esp_sleep_wakeup_cause_t wakeupCause = esp_sleep_get_wakeup_cause();
  bool homeOnWake = (ParamRegistry.getInt("HOME_ON_WAKE", 0) == 1);
  if (wakeupCause == ESP_SLEEP_WAKEUP_GPIO && systemHomed && !homeOnWake) {
    Serial.println(
        ">> [BOOT] Thuc day tu Light Sleep: RAM nguyen ven, giu moc Home!");
  } else {
    systemHomed = false;
    Serial.println(">> [BOOT] Khoi dong moi (Power-on/Reset) -> Trang thai "
                   "UNCALIBRATED (Can Homing)!");
  }

  // 5. Cấu hình 4 mắt cảm biến quang TEMT6000
  pinMode(PIN_TEMT_TOP, INPUT);
  pinMode(PIN_TEMT_BOT, INPUT);
  pinMode(PIN_TEMT_LFT, INPUT);
  pinMode(PIN_TEMT_RGT, INPUT);
  analogReadResolution(12);

  // 6. Cấu hình I2C & RTC DS3231 (CÓ TIMEOUT 25ms CHỐNG TREO)
  Serial.println(">> Dang khoi tao bus I2C (SDA: GPIO 8, SCL: GPIO 9)...");
  if (!i2cMutex)
    i2cMutex = xSemaphoreCreateMutex();
  pinMode(I2C_SDA_PIN, INPUT);
  pinMode(I2C_SCL_PIN, INPUT);
  delay(5);
  i2cSdaLevelBoot = digitalRead(I2C_SDA_PIN);
  i2cSclLevelBoot = digitalRead(I2C_SCL_PIN);
  Wire.begin(I2C_SDA_PIN, I2C_SCL_PIN, 100000); // Chuẩn 100 kHz
  Wire.setTimeOut(25); // Timeout 25ms: Neu day long hoac cam nguoc thi bo qua,
                       // khong bi treo!
  pinMode(DS3231_SQW_PIN, INPUT_PULLUP);
  delay(50);

  // Khởi tạo hàng đợi Offline LittleFS (Mục 2 & Mục 9)
  OfflineQueue.begin();

  // Đọc thông số INA226 từ ParamRegistry (A7) - Điện trở Shunt chuẩn R100 = 0.100 Ohm
  float shuntTrk = ParamRegistry.get("INA_SHUNT_TRK", SHUNT_RESISTOR_OHM);
  float maxCurrTrk = ParamRegistry.get("INA_MAX_CURR_TRK", (float)MAX_EXPECTED_CURRENT_A);
  float shuntSta = ParamRegistry.get("INA_SHUNT_STA", SHUNT_RESISTOR_OHM);
  float maxCurrSta = ParamRegistry.get("INA_MAX_CURR_STA", (float)MAX_EXPECTED_CURRENT_A);

  // Vệ sinh giá trị cũ: Nếu NVS lưu shunt < 0.01 ohm (giá trị 0.002 ohm cũ phóng đại 50x) -> Ép về 0.100 ohm chuẩn
  if (shuntTrk < 0.01f) {
    shuntTrk = (float)SHUNT_RESISTOR_OHM;
    ParamRegistry.set("INA_SHUNT_TRK", shuntTrk);
  }
  if (shuntSta < 0.01f) {
    shuntSta = (float)SHUNT_RESISTOR_OHM;
    ParamRegistry.set("INA_SHUNT_STA", shuntSta);
  }
  if (maxCurrTrk * shuntTrk > 0.0819f || maxCurrTrk > 1.0f) {
    maxCurrTrk = (float)MAX_EXPECTED_CURRENT_A;
    ParamRegistry.set("INA_MAX_CURR_TRK", maxCurrTrk);
  }
  if (maxCurrSta * shuntSta > 0.0819f || maxCurrSta > 1.0f) {
    maxCurrSta = (float)MAX_EXPECTED_CURRENT_A;
    ParamRegistry.set("INA_MAX_CURR_STA", maxCurrSta);
  }
  globalShuntTrk = shuntTrk;
  globalShuntSta = shuntSta;

  ParamEntry *peTrk = ParamRegistry.getEntry("INA_SHUNT_TRK");
  if (peTrk && peTrk->status == PARAM_STATUS_UNVERIFIED) {
    Serial.println(">> [CANH BAO INA226] Tham so INA_SHUNT_TRK chua duoc kiem "
                   "chuan (UNVERIFIED)! Hay chay Bench B7/B8.");
  }

  // 7. Quét thiết bị I2C TRƯỚC khi khởi tạo INA226 để ổn định bus & lấy i2cErr40/41/68
  scanI2CBus();

  auto probeI2cAddr = [](uint8_t addr) -> bool {
    for (int t = 0; t < 3; t++) {
      Wire.beginTransmission(addr);
      if (Wire.endTransmission() == 0) return true;
      delay(15);
    }
    return false;
  };

  // Khởi tạo 2 cảm biến đo dòng/áp INA226 (Tách địa chỉ cứng, tuyệt đối không cướp 0x40 của Static!)
  // Tracker (#1): 0x41 (A0=VCC), 0x45 (A0+A1=VCC trên lô mạch mới), hoặc 0x44 (A0=SDA)
  // Static  (#2): 0x40 (mặc định A0/A1 để hở)
  uint8_t foundTrkAddr = 0;
  if (i2cErr41 == 0 || probeI2cAddr(0x41)) {
    foundTrkAddr = 0x41;
  } else if (probeI2cAddr(0x45)) {
    foundTrkAddr = 0x45;
  } else if (probeI2cAddr(0x44)) {
    foundTrkAddr = 0x44;
  }
  if (foundTrkAddr != 0) {
    inaTracker = INA226(foundTrkAddr, &Wire);
    inaTracker.begin();
    inaTracker.setMaxCurrentShunt(maxCurrTrk, shuntTrk);
    inaTrackerFound = true;
    inaTrackerAddr = foundTrkAddr;
    Serial.printf(">> [INA226 #1 OK] Da tim thay INA226 (0x%02X - Tam Xoay "
                  "Tracker)! Shunt: %.4f ohm, MaxCurr: %.1f A\n",
                  foundTrkAddr, shuntTrk, maxCurrTrk);
  } else {
    inaTrackerFound = false;
    inaTrackerAddr = 0;
    Serial.println(">> [INA226 #1 --] Chua tim thay INA226 Tracker (chi quet 0x41, 0x45, 0x44; giu nguyen 0x40 cho Static)");
  }

  if (i2cErr40 == 0 || probeI2cAddr(0x40)) {
    inaStatic = INA226(0x40, &Wire);
    inaStatic.begin();
    inaStatic.setMaxCurrentShunt(maxCurrSta, shuntSta);
    inaStaticFound = true;
    inaStaticAddr = 0x40;
    Serial.printf(">> [INA226 #2 OK] Da tim thay INA226 (0x40 - Tam Co Dinh "
                  "Static)! Shunt: %.4f ohm, MaxCurr: %.1f A\n",
                  shuntSta, maxCurrSta);
  } else {
    inaStaticFound = false;
    inaStaticAddr = 0;
    Serial.println(">> [INA226 #2 --] Chua tim thay INA226 Static tai dia chi mac dinh 0x40");
  }

  printRTCStatus();

  // Khôi phục năng lượng tích lũy trong ngày từ Flash NVS (A4)
  int yRtc, mRtc, dRtc, hhRtc, mmRtc, ssRtc;
  float tCRtc;
  int savedDay = prefs.getInt("wh_day", -1);
  if (readDS3231(yRtc, mRtc, dRtc, hhRtc, mmRtc, ssRtc, tCRtc)) {
    lastRtcDay = dRtc;
    if (savedDay == dRtc) {
      energyWhTracker = prefs.getFloat("wh_trk", 0.0f);
      energyWhStatic = prefs.getFloat("wh_sta", 0.0f);
      // Tu dong sua dao nguoc Tracker < Static do dia chi INA226 cu gay ra
      if (energyWhTracker < energyWhStatic && energyWhStatic > 5.0) {
        double tmp = energyWhTracker;
        energyWhTracker = energyWhStatic;
        energyWhStatic = tmp;
        prefs.putFloat("wh_trk", (float)energyWhTracker);
        prefs.putFloat("wh_sta", (float)energyWhStatic);
        Serial.printf(">> [ENERGY NVS CORRECTION] Da dao lai dung Tracker=%.2f Wh, Static=%.2f Wh\n",
                      energyWhTracker, energyWhStatic);
      }
      // Khôi phục nguyên vẹn năng lượng tích lũy trong ngày đã lưu trong NVS
      Serial.printf(">> [ENERGY NVS] Khoi phuc nang luong trong ngay: Tracker=%.2f Wh, Static=%.2f Wh\n",
                    energyWhTracker, energyWhStatic);
    } else {
      Serial.println(
          ">> [ENERGY NVS] Khoi dong ngay moi -> Reset nang luong 0.0 Wh");
      energyWhTracker = 0.0f;
      energyWhStatic = 0.0f;
      prefs.putFloat("wh_trk", 0.0f);
      prefs.putFloat("wh_sta", 0.0f);
      prefs.putInt("wh_day", dRtc);
    }
    // Cập nhật trạng thái đóng/ngắt nguồn ESP2 theo giờ RTC thực tế
    updateEsp2PowerBySchedule(true);
  }

#if (!MANUAL_SERIAL_TEST_MODE || MANUAL_SERIAL_KEEP_WIFI)
  // Nâng timeout Task WDT lên 30s sớm để IDLE0 trên Core 0 không bị ngắt 5s trong lúc khởi động/homing
  esp_task_wdt_init(30, true);

  // 8. Khởi tạo WiFi & Firebase Realtime Database
  Serial.printf(">> Dang ket noi WiFi toi SSID: %s ...\n", WIFI_SSID);
  Serial.flush();
  delay(150);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.setSleep(false); // Tat Modem-Sleep de giu ping & socket TLS on dinh 24/24 (chuan ESP2)
  delay(100);
  startWiFiNextAttempt(true);

  unsigned long startWifi = millis();
  while (WiFi.status() != WL_CONNECTED && (millis() - startWifi < 6000)) {
    delay(200);
    Serial.print(".");
  }
  const char *backupSsidBoot = WIFI_BACKUP_SSID;
  if (WiFi.status() != WL_CONNECTED && backupSsidBoot[0] != '\0') {
    const char *triedBackup = startWiFiNextAttempt(false);
    Serial.printf("\n>> [WIFI FALLBACK] Chuyen sang Wi-Fi du phong: %s ...\n", triedBackup);
    unsigned long startBackupWifi = millis();
    while (WiFi.status() != WL_CONNECTED && (millis() - startBackupWifi < 6000)) {
      delay(200);
      Serial.print(".");
    }
  }
  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("\n>> [WIFI OK] Da ket noi! IP: %s\n",
                  WiFi.localIP().toString().c_str());
    syncDs3231FromNtp(true);
  } else {
    Serial.println(
        "\n>> [WIFI WAIT] Dang tiep tuc ket noi ngam trong background...");
  }

  fbConfig.api_key = API_KEY;
  fbConfig.database_url = DATABASE_URL;
  fbConfig.signer.test_mode = true;
  fbConfig.timeout.socketConnection = 4000;
  fbConfig.timeout.serverResponse = 4000;
  Firebase.begin(&fbConfig, &auth);
  Firebase.reconnectWiFi(true);
  fbdo.setBSSLBufferSize(8192, 4096); // Nâng Tx buffer lên 4096 bytes để chứa trọn vẹn bản tin Atomic ~2.6KB (dùng chung 1 socket fbdo qua fbdoMutex)
  fbdo.setResponseSize(4096);
  Serial.println(
      ">> [FIREBASE OK] Da san sang day Telemetry len Web Dashboard!\n");
#else
  Serial.println(">> [MANUAL SERIAL TEST MODE] Tam tat WiFi/Firebase de giam dong USB & chong Reset WDT!");
#endif

  // Lưu chẩn đoán WDT của lần chạy trước TRƯỚC khi khởi tạo TelemetryTask (tránh TelemetryTask mới ghi đè rtcWdtTelStage!)
  bool hadValidRtcMagic = (rtcWdtMagic == 0xA55A5AA5UL);
  bool hadValidPosMagic = (rtcPosMagic == 0x504F5336UL);
  int32_t prevSavedEnc1 = hadValidPosMagic ? rtcSavedEnc1 : 0;
  int32_t prevSavedEnc2 = hadValidPosMagic ? rtcSavedEnc2 : 0;
  uint8_t prevSavedHomed = hadValidPosMagic ? rtcSavedHomed : 0;
  uint8_t prevSavedSleeping = hadValidPosMagic ? rtcSavedSleeping : 0;
  if (hadValidRtcMagic) {
    bootPrevWdtStage = rtcWdtStage;
    bootPrevWdtUptimeS = rtcWdtUptimeS;
    bootPrevWdtTelStage = rtcWdtTelStage;
    if (rtcWdtIsrHit == 1) {
      rtcWdtTask0[15] = '\0';
      rtcWdtTask1[15] = '\0';
      snprintf(bootPrevWdtTask0, sizeof(bootPrevWdtTask0), "%s", rtcWdtTask0);
      snprintf(bootPrevWdtTask1, sizeof(bootPrevWdtTask1), "%s", rtcWdtTask1);
    }
    Serial.printf(">> [WDT DIAGNOSTIC] Truoc reset: stage=%u | tel=%u | uptime=%lus | CPU0=%s | CPU1=%s\n",
                  (unsigned)bootPrevWdtStage, (unsigned)bootPrevWdtTelStage,
                  (unsigned long)bootPrevWdtUptimeS, bootPrevWdtTask0, bootPrevWdtTask1);
  } else {
    rtcMaintDoneDay = -1;
    prevSavedHomed = 0;
    prevSavedSleeping = 0;
  }
  rtcWdtMagic = 0xA55A5AA5UL;
  rtcWdtStage = 0;
  rtcWdtUptimeS = 0;
  rtcWdtTelStage = 0;
  rtcWdtIsrHit = 0;
  rtcWdtTask0[0] = '\0';
  rtcWdtTask1[0] = '\0';

  // 8. Khoi tao Background Task tren Core 1
  if (!i2cMutex)
    i2cMutex = xSemaphoreCreateMutex();
  if (!fbdoMutex)
    fbdoMutex = xSemaphoreCreateMutex();
  enforceFbdoShortTimeouts();
  xTaskCreatePinnedToCore(telemetryTask, "TelemetryTask",
                          16384, // 16 KB stack phong phu chong tran Stack khi BearSSL & JSON xu ly
                          NULL,
                          tskIDLE_PRIORITY, // Priority 0 trên Core 1: nhường 100% cho loopTask (Priority 1) và không làm đói IDLE0 trên Core 0!
                          &telemetryTaskHandle,
                          1 // Core 1 (APP_CPU) - tránh tranh chấp CPU với WiFi/lwIP/IDLE0 trên Core 0
  );
  Serial.println(
      ">> [FREE-RTOS CORE 1] TelemetryTask da khoi chay doc lap tren Core 1!");
  Serial.println(
      "   -> Tach hoan toan khoi Core 0 de tranh xung dot WiFi/IDLE0!\n");

#if (!MANUAL_SERIAL_TEST_MODE || MANUAL_SERIAL_KEEP_WIFI)
  // 9. Khởi tạo ArduinoOTA để nạp code và điều khiển từ xa qua WiFi
  ArduinoOTA.setHostname("esp32-solar-tracker");
  ArduinoOTA.setPassword("solar2026");
  ArduinoOTA.onStart([]() {
    otaInProgress = true;
    lastCore0HeartbeatMs = millis();
    String type =
        (ArduinoOTA.getCommand() == U_FLASH) ? "sketch" : "filesystem";
    Serial.println("\n>> [OTA] Bat dau nap firmware tu xa qua WiFi: " + type);
    if (stepper1)
      stepper1->stopMove();
    if (stepper2)
      stepper2->stopMove();
  });
  ArduinoOTA.onProgress([](unsigned int, unsigned int) {
    lastCore0HeartbeatMs = millis();
  });
  ArduinoOTA.onEnd([]() {
    Serial.println("\n>> [OTA] Nap firmware thanh cong! Dang khoi dong lai...");
  });
  ArduinoOTA.onError([](ota_error_t error) {
    otaInProgress = false;
    Serial.printf(">> [OTA LOI] Error [%u]\n", error);
  });
  ArduinoOTA.begin();
  esp_ota_mark_app_valid_cancel_rollback();
  Serial.println(">> [OTA OK] San sang nhan nap firmware qua WiFi (Port 3232, "
                 "Host: esp32-solar-tracker.local)!");
#endif

  // 9B. Chay toi uu hoa bay dan PSO mot lan luc khoi dong (doc lap phan cung dong co/encoder) & luu NVS
  runPsoOptimization();

  // 10. TỰ ĐỘNG DUAL HOMING VỀ CÔNG TẮC HÀNH TRÌNH KHI CẤP ĐIỆN (CÓ KHÓA CHỐNG TỰ HOME LẶP BAN ĐÊM)
#if MANUAL_SERIAL_TEST_MODE
  Serial.println("\n=======================================================");
  Serial.println(">> [MANUAL SERIAL TEST MODE] DA TAM VO HIEU HOA TU DONG!");
  Serial.println("   - Bo qua Dual Auto-Homing luc khoi dong");
  Serial.println("   - Bo qua Tu dong ngu dem (18:00-04:00) & Tu dong bam mat troi");
  Serial.println("   - Bo gioi han mem goc Truc 2 de test hanh trinh vit me tu do");
  Serial.println("   -> San sang nhan lenh ban phim qua Serial Monitor!");
  Serial.println("=======================================================");
  currentTrackSource = TRACK_SRC_OFF;
  autoOpticalTracking = false;
  isMaxAzimuthReached = false;
  systemFsmState = FSM_STATE_IDLE;
#else
  int curY = 0, curM = 0, curD = 0, curH = 0, curMin = 0, curS = 0;
  float curTemp = 0.0f;
  bool hasRtcBoot = readDS3231(curY, curM, curD, curH, curMin, curS, curTemp);
  bool isNightBoot = hasRtcBoot && (curH >= NIGHT_SLEEP_START_HOUR || curH < NIGHT_SLEEP_END_HOUR);

  // Nếu hệ thống bị सॉफ्ट/WDT reset giữa đêm khi ĐÃ HOMED & ĐANG NGỦ ĐÔNG -> Khôi phục tọa độ từ RTC RAM, TUYỆT ĐỐI KHÔNG TỰ QUAY MOTOR GIỮA ĐÊM!
  if (isNightBoot && !disableNightSleep && hadValidRtcMagic &&
      prevSavedHomed == 1 && prevSavedSleeping == 1 &&
      rstReason != ESP_RST_POWERON && rstReason != ESP_RST_EXT &&
      prevSavedEnc1 >= -50 && prevSavedEnc1 <= 4000 &&
      prevSavedEnc2 >= -500 && prevSavedEnc2 <= (EL_SCREW_MAX_COUNTS + 1000)) {
    resetEncoder1(prevSavedEnc1);
    resetEncoder2(prevSavedEnc2);
    if (stepper1) {
      int32_t s1Pos = (int32_t)((float)prevSavedEnc1 * getPulsesPerCount());
      stepper1->forceStopAndNewPosition(s1Pos);
    }
    if (stepper2) {
      int32_t s2Pos = (int32_t)((float)abs(prevSavedEnc2) * getPulsesPerCountEl());
      stepper2->forceStopAndNewPosition(s2Pos);
    }
    homedAz = true;
    homedEl = true;
    systemHomed = true;
    homingFault = false;
    stallFaultM1 = false;
    stallFaultM2 = false;
    currentTrackSource = TRACK_SRC_OFF;
    autoOpticalTracking = false;
    systemFsmState = FSM_STATE_LIGHT_SLEEP;
    Serial.printf("\n>> [NIGHT SAFE RECOVERY] Reset (%d) trong gio ngu dem -> Khoi phuc toa do RTC RAM (AzCnt=%ld, ElCnt=%ld) & tiep tuc NGU DONG AN TOAN (Khong quay motor giua dem)!\n",
                  (int)rstReason, (long)prevSavedEnc1, (long)prevSavedEnc2);
  } else if (isNightBoot && !disableNightSleep && hadValidRtcMagic &&
             prevSavedSleeping == 1 && prevSavedHomed == 0 &&
             rstReason == ESP_RST_SW &&
             prevSavedEnc1 >= -50 && prevSavedEnc1 <= 4000 &&
             prevSavedEnc2 >= -6000 && prevSavedEnc2 <= (EL_SCREW_MAX_COUNTS + 1000)) {
    resetEncoder1(prevSavedEnc1);
    resetEncoder2(prevSavedEnc2);
    if (stepper1) {
      int32_t s1Pos = (int32_t)((float)prevSavedEnc1 * getPulsesPerCount());
      stepper1->forceStopAndNewPosition(s1Pos);
    }
    if (stepper2) {
      int32_t s2Pos = (int32_t)((float)abs(prevSavedEnc2) * getPulsesPerCountEl());
      stepper2->forceStopAndNewPosition(s2Pos);
    }
    homedAz = true;
    homedEl = false;
    systemHomed = false;
    homingFault = true;
    stallFaultM1 = false;
    stallFaultM2 = false;
    currentTrackSource = TRACK_SRC_OFF;
    autoOpticalTracking = false;
    systemFsmState = FSM_STATE_LIGHT_SLEEP;
    Serial.printf("\n>> [NIGHT OTA FAULT GUARD] SW Reset (%d) trong gio ngu khi dang SLEEP/FAULT -> Giu nguyen toa do (AzCnt=%ld, ElCnt=%ld) & NGU DONG AN TOAN (Khong chay Homing ban dem)!\n",
                  (int)rstReason, (long)prevSavedEnc1, (long)prevSavedEnc2);
  } else {
    Serial.println("\n=======================================================");
    Serial.println(
        ">> [POWER ON] HE THONG DUOC CAP NGUON -> BAT DAU DUAL HOMING TO SWITCHES...");
    Serial.println("=======================================================");
    bool bootHomeOk = runDualHomingToSwitches();

    if (hasRtcBoot) {
      Serial.printf(
          "\n>> [BOOT RTC] Gio he thong: %02d:%02d:%02d ngay %02d/%02d/%04d\n",
          curH, curMin, curS, curD, curM, curY);
      if (curH >= NIGHT_SLEEP_START_HOUR || curH < NIGHT_SLEEP_END_HOUR) {
        if (!bootHomeOk) {
          Serial.println(">> [BOOT NIGHT FAULT] Homing luc khoi dong that bai -> KHOA AN TOAN O TRANG THAI NGU DONG (KHONG HOMING LAP LAN 2)!");
          currentTrackSource = TRACK_SRC_OFF;
          autoOpticalTracking = false;
          systemFsmState = FSM_STATE_LIGHT_SLEEP;
        } else if (disableNightSleep) {
          Serial.println(">> [BOOT NIGHT - NO SLEEP] Cap nguon ban dem nhung da BAT VO HIEU HOA NGU -> Dua ve giu buoc cuoi chieu!");
          moveToAfternoonHoldPosition();
        } else {
          Serial.printf(">> [BOOT NIGHT] Cap nguon trong gio ngu dem (%02d:00 - "
                        "%02d:00) -> Dua Truc 2 ve Zenith ngu dem (Khong Homing lap)!\n",
                        NIGHT_SLEEP_START_HOUR, NIGHT_SLEEP_END_HOUR);
          enterNightSleepUntil4AM();
        }
      } else if (bootHomeOk) {
        Serial.println(">> [BOOT DAY] Cap nguon ban ngay (04:00 - 18:00) -> Dung "
                       "thong so PSO da hoi tu va bat dau bam Hybrid!");
        currentTrackSource = TRACK_SRC_HYBRID;
        autoOpticalTracking = true;
        trackCyclePhase = TRACK_CYCLE_ADJUSTING;
        isMaxAzimuthReached = false;
        systemFsmState = FSM_STATE_TRACKING;
      }
    } else if (bootHomeOk) {
      Serial.println(">> [BOOT WARN] Khong doc duoc RTC! Dung thong so PSO da "
                     "hoi tu va bat dau bam Hybrid mac dinh...");
      currentTrackSource = TRACK_SRC_HYBRID;
      autoOpticalTracking = true;
      trackCyclePhase = TRACK_CYCLE_ADJUSTING;
      systemFsmState = FSM_STATE_TRACKING;
    }
  }
#endif

  // 11. Đăng ký Task Watchdog 30s bảo vệ Core 1 trước khi bắt đầu loop()
  // (Đặt ở cuối setup để quá trình khởi động/homing ban đầu không bị Watchdog ngắt oan)
  rtcPosMagic = 0x504F5336UL;
  rtcSavedEnc1 = getEncoderCount1();
  rtcSavedEnc2 = getEncoderCount2();
  rtcSavedHomed = (systemHomed && homedAz && homedEl && !homingFault) ? 1 : 0;
  rtcSavedSleeping = (systemFsmState == FSM_STATE_LIGHT_SLEEP || systemFsmState == FSM_STATE_PREP_SLEEP) ? 1 : 0;
  esp_task_wdt_init(30, true);
  esp_task_wdt_add(NULL);

  // 12. In Menu
  printMenu();
  requestTelemetryPrint();
  Serial.print("\n[CLI]> ");
}

// -------------------------------------------------------------------------
// 11. XỬ LÝ LỆNH CLI CHUỖI (PARAM REGISTRY & CALIBRATION STORE)
// -------------------------------------------------------------------------
void handleCliCommand(const String &cmdStr) {
  if (cmdStr.equalsIgnoreCase("stop")) {
    stateM1 = STATE_IDLE;
    stateM2 = STATE_IDLE;
    autoOpticalTracking = false;
    currentTrackSource = TRACK_SRC_OFF;
    isMaxAzimuthReached = false;
    if (stepper1)
      stepper1->stopMove();
    if (stepper2)
      stepper2->stopMove();
    BenchWizard.abort("Nguoi dung nhan E-Stop (stop)");
    Serial.println("\n>> [STOP] DA DUNG KHAN CAP TOAN BO HE THONG "
                   "(FastAccelStepper Decel)!");
    requestTelemetryPrint();
  } else if (cmdStr.equalsIgnoreCase("params")) {
    ParamRegistry.printTable();
  } else if (cmdStr.equalsIgnoreCase("bench")) {
    BenchWizard.printStatus();
  } else if (cmdStr.equalsIgnoreCase("bench all")) {
    enableRawEdgeInterrupts();
    BenchWizard.startAll();
  } else if (cmdStr.startsWith("bench ") || cmdStr.startsWith("BENCH ")) {
    String arg = cmdStr.substring(6);
    arg.trim();
    if (arg.equalsIgnoreCase("abort")) {
      BenchWizard.abort();
    } else {
      int stepId = arg.toInt();
      enableRawEdgeInterrupts();
      BenchWizard.startStep(stepId);
    }
  } else if (cmdStr.equalsIgnoreCase("y") || cmdStr.equalsIgnoreCase("yes")) {
    BenchWizard.confirm(true);
  } else if (cmdStr.equalsIgnoreCase("n") || cmdStr.equalsIgnoreCase("no")) {
    BenchWizard.confirm(false);
  } else if (cmdStr.equalsIgnoreCase("arm")) {
    BenchWizard.arm();
  } else if (cmdStr.equalsIgnoreCase("disarm")) {
    BenchWizard.disarm();
  } else if (cmdStr.equalsIgnoreCase("mode op") ||
             cmdStr.equalsIgnoreCase("mode operation")) {
    BenchWizard.setSystemMode(MODE_OPERATION);
  } else if (cmdStr.equalsIgnoreCase("mode bench")) {
    BenchWizard.setSystemMode(MODE_BENCH);
  } else if (cmdStr.equalsIgnoreCase("status")) {
    BenchWizard.printStatus();
  } else if (cmdStr.startsWith("set ") || cmdStr.startsWith("SET ")) {
    int firstSpace = cmdStr.indexOf(' ');
    int secondSpace = cmdStr.indexOf(' ', firstSpace + 1);
    if (secondSpace < 0) {
      Serial.println(">> Cu phap sai! Hay dung: set <TEN_THAM_SO> <GIATRI>");
    } else {
      String pName = cmdStr.substring(firstSpace + 1, secondSpace);
      pName.trim();
      String pValStr = cmdStr.substring(secondSpace + 1);
      pValStr.trim();
      float val = pValStr.toFloat();
      ParamEntry *pe = ParamRegistry.getEntry(pName.c_str());
      if (!pe) {
        Serial.printf(">> [PARAM] Loi: Khong tim thay tham so '%s'!\n",
                      pName.c_str());
      } else {
        float oldVal = pe->val;
        if (ParamRegistry.set(pName.c_str(), val, PARAM_SRC_MANUAL, "MANUAL")) {
          CalibrationStore.save();
          Serial.printf(
              ">> [PARAM OK] %s: %.4f -> %.4f (%s) [Da luu NVS Flash]\n",
              pName.c_str(), oldVal, val, pe->unit);
          if (pName.equalsIgnoreCase("MANUAL_SPEED_AZ") ||
              pName.equalsIgnoreCase("MANUAL_SPEED_EL")) {
            manualSpeedHz = (uint32_t)val;
          } else if (pName.equalsIgnoreCase("U_MAX_ACCEL_AZ") ||
                     pName.equalsIgnoreCase("U_MAX_ACCEL_EL")) {
            stepperAccel = (uint32_t)val;
          } else if (pName.equalsIgnoreCase("ENCODER_ON_LOAD")) {
            encoderLocation = (EncoderLocation)ParamRegistry.getInt(
                "ENCODER_ON_LOAD", (int)ENCODER_LOC_UNKNOWN);
          }
        }
      }
    }
  } else if (cmdStr.startsWith("rollback ") || cmdStr.startsWith("ROLLBACK ")) {
    int spaceIdx = cmdStr.indexOf(' ');
    String pName = cmdStr.substring(spaceIdx + 1);
    pName.trim();
    if (ParamRegistry.rollback(pName.c_str())) {
      CalibrationStore.save();
      Serial.printf(">> [PARAM OK] Da rollback '%s' ve %.4f va luu NVS!\n",
                    pName.c_str(), ParamRegistry.get(pName.c_str()));
      if (pName.equalsIgnoreCase("ENCODER_ON_LOAD")) {
        encoderLocation = (EncoderLocation)ParamRegistry.getInt(
            "ENCODER_ON_LOAD", (int)ENCODER_LOC_UNKNOWN);
      }
    }
  } else if (cmdStr.equalsIgnoreCase("calib save")) {
    CalibrationStore.save();
  } else if (cmdStr.equalsIgnoreCase("calib load")) {
    CalibrationStore.load();
    encoderLocation = (EncoderLocation)ParamRegistry.getInt(
        "ENCODER_ON_LOAD", (int)ENCODER_LOC_UNKNOWN);
    manualSpeedHz = (uint32_t)ParamRegistry.get("MANUAL_SPEED_AZ", 2000.0f);
    stepperAccel = (uint32_t)ParamRegistry.get("U_MAX_ACCEL_AZ", 5000.0f);
  } else if (cmdStr.equalsIgnoreCase("calib reset")) {
    CalibrationStore.resetToDefaults();
    encoderLocation = (EncoderLocation)ParamRegistry.getInt(
        "ENCODER_ON_LOAD", (int)ENCODER_LOC_UNKNOWN);
    manualSpeedHz = (uint32_t)ParamRegistry.get("MANUAL_SPEED_AZ", 2000.0f);
    stepperAccel = (uint32_t)ParamRegistry.get("U_MAX_ACCEL_AZ", 5000.0f);
  } else if (cmdStr.equalsIgnoreCase("calib export") ||
             cmdStr.equalsIgnoreCase("export")) {
    CalibrationStore.printJson();
  } else if (cmdStr.equalsIgnoreCase("raw") || cmdStr.equalsIgnoreCase("enc")) {
    rawEncStream = !rawEncStream;
    if (rawEncStream || liveEncoderMonitor)
      enableRawEdgeInterrupts();
    else
      disableRawEdgeInterrupts();
    Serial.printf(
        "\n>> [RAW ENCODER STREAM: %s] %s\n", rawEncStream ? "ON" : "OFF",
        rawEncStream ? "Dang in muc logic thô & so canh rieng Pha A/B moi "
                       "200ms... (Go 'raw' hoac bam [K] de tat)"
                     : "Da tat stream.");
  } else if (cmdStr.startsWith("time ") || cmdStr.startsWith("rtc set ") ||
             cmdStr.startsWith("rtc ")) {
    int hh = 0, mm = 0, ss = 0, d = 1, m = 11, y = 2026;
    String arg = cmdStr;
    if (arg.startsWith("time "))
      arg = arg.substring(5);
    else if (arg.startsWith("rtc set "))
      arg = arg.substring(8);
    else if (arg.startsWith("rtc "))
      arg = arg.substring(4);
    arg.trim();
    int parsed =
        sscanf(arg.c_str(), "%d:%d:%d %d/%d/%d", &hh, &mm, &ss, &d, &m, &y);
    if (parsed >= 3) {
      if (writeDS3231(y, m, d, hh, mm, ss)) {
        Serial.printf("\n>> [RTC DS3231 OK] Da cai dat gio thanh cong: "
                      "%02d:%02d:%02d ngay %02d/%02d/%04d!\n",
                      hh, mm, ss, d, m, y);
      } else {
        Serial.println("\n>> [LOI] Khong the ghi gio vao DS3231 qua I2C!");
      }
    } else {
      Serial.println("\n>> Cu phap: 'time HH:MM:SS DD/MM/YYYY' (Vi du: time "
                     "23:05:00 01/11/2026)");
    }
  } else if (cmdStr.equalsIgnoreCase("noaa")) {
    int y = 0, m = 0, d = 0, hh = 0, mm = 0, ss = 0;
    float tC = 25.0f;
    if (!readDS3231(y, m, d, hh, mm, ss, tC)) {
      Serial.println("\n>> [LOI] Khong the doc RTC DS3231 qua I2C de tinh vi "
                     "tri mat troi!");
    } else {
      double lat = (double)ParamRegistry.get("PANEL_LATITUDE", 10.78816f);
      double lon = (double)ParamRegistry.get("PANEL_LONGITUDE", 106.66617f);
      double tz = (double)ParamRegistry.get("TIMEZONE_OFFSET", 7.0f);

      solar::SolarPosition pos =
          solar::SolarEphemeris::calculate(y, m, d, hh, mm, ss, tz, lat, lon);
      solar::AxisTarget outAz, outEl;
      solar::SolarGeometry::computeAxisTargets(
          pos, outAz, outEl, CFG_G_AZ_HOME_SW_DEG, getElevationZenith());

      Serial.println(
          "\n=======================================================");
      Serial.println("  [NOAA SOLAR EPHEMERIS] THONG SO THIEN VAN MAT TROI");
      Serial.println("=======================================================");
      Serial.printf(" RTC DS3231       : %02d:%02d:%02d ngay %02d/%02d/%04d "
                    "(Nhiet do: %.2f°C)\n",
                    hh, mm, ss, d, m, y, tC);
      Serial.printf(" Toa do tram dat  : Vi do: %.5f° N | Kinh do: %.5f° E | "
                    "Mui gio: UTC%+0.1f\n",
                    lat, lon, tz);
      Serial.println("-------------------------------------------------------");
      Serial.printf(" Phuong vi (Azimuth): %7.2f° (0°=Bac, 90°=Dong, 180°=Nam, "
                    "270°=Tay)\n",
                    pos.azimuth_deg);
      Serial.printf(" Do cao (Elevation) : %+7.2f° (0°=Chan troi, 90°=Thien "
                    "dinh/Zenith)\n",
                    pos.elevation_deg);
      Serial.printf(" Thien dinh (Zenith): %7.2f°\n", pos.zenith_deg);
      Serial.printf(" Chieu sang         : %s\n",
                    pos.is_daylight ? "BAN NGAY (Co the bam)"
                                    : "BAN DEM / DUOI CHAN TROI");
      Serial.printf(
          " Nhat trieu         : Binh minh: %02d:%02d | Hoang hon: %02d:%02d\n",
          pos.sunrise_min / 60, pos.sunrise_min % 60, pos.sunset_min / 60,
          pos.sunset_min % 60);
      Serial.printf(
          " Cua so bam nang    : Bat dau: %02d:%02d | Ket thuc: %02d:%02d\n",
          pos.tracking_start_min / 60, pos.tracking_start_min % 60,
          pos.tracking_end_min / 60, pos.tracking_end_min % 60);
      Serial.println("-------------------------------------------------------");
      Serial.println(" GOC MUC TIEU CUA GIAN PIN THEO THIEN VAN FEEDFORWARD:");
      Serial.printf(
          "   - Truc 1 (Azimuth)  : phi_ff = %+.2f° (Kep mem: 0°..%.1f°)\n",
          outAz.final_ref_deg, CFG_I_AZ_MAX_SOFT_LIMIT_DEG);
      Serial.printf("   - Truc 2 (Elevation): eps_ff = %+.2f° (Kep an toan: "
                    "%.1f°..%.1f°)\n",
                    outEl.final_ref_deg, CFG_L_EL_MIN_SOFT_LIMIT_DEG,
                    CFG_J_EL_MAX_SOFT_LIMIT_DEG);
      Serial.println(" VI TRI THUC TE HIEN TAI TREN GIAN PIN (ENCODER):");
      float curPhi = getAngleDeg1();
      float curEps = getElevationEpsilon();
      Serial.printf(
          "   - Truc 1 (Azimuth)  : phi_act = %+.2f° -> Sai lech: %+.2f°\n",
          curPhi, outAz.final_ref_deg - curPhi);
      Serial.printf(
          "   - Truc 2 (Elevation): eps_act = %+.2f° -> Sai lech: %+.2f°\n",
          curEps, outEl.final_ref_deg - curEps);
      Serial.println(
          "=======================================================\n");
    }
  } else if (cmdStr.equalsIgnoreCase("track") || cmdStr.startsWith("track ") ||
             cmdStr.startsWith("TRACK ")) {
    String sub = "";
    if (cmdStr.indexOf(' ') > 0) {
      sub = cmdStr.substring(cmdStr.indexOf(' ') + 1);
      sub.trim();
    }
    if (sub.length() == 0 || sub.equalsIgnoreCase("status")) {
      Serial.println(
          "\n=======================================================");
      Serial.println("  [TRACKING STATUS] TRANG THAI BAM MAT TROI HE THONG");
      Serial.println("=======================================================");
      const char *mStr = (currentTrackSource == TRACK_SRC_EPHEMERIS)
                             ? "EPHEMERIS_ONLY (Thien van NOAA)"
                         : (currentTrackSource == TRACK_SRC_SENSOR)
                             ? "SENSOR_ONLY (Quang hoc TEMT6000)"
                         : (currentTrackSource == TRACK_SRC_HYBRID)
                             ? "HYBRID (Hop nhat NOAA + TEMT6000)"
                             : "OFF (Tat)";
      Serial.printf(" Che do bam hien tai : %s\n", mStr);
      Serial.printf(" FSM State           : %d\n", (int)systemFsmState);
      float tAz = 0.0f, tEl = 0.0f, azS = 0.0f, elS = 0.0f, zenS = 0.0f,
            ws = 0.0f;
      bool isDay = false;
      if (computeSolarTrackingTargets(tAz, tEl, azS, elS, zenS, ws, isDay)) {
        Serial.printf(" Mat troi (NOAA)     : Azimuth=%+.2f°, Elevation=%+.2f° "
                      "(Zenith=%+.2f°) [%s]\n",
                      azS, elS, zenS,
                      isDay ? "BAN NGAY" : "BAN DEM / CHAN TROI");
        Serial.printf(
            " Muc tieu dat cho pin: TargetAz=%+.2f°, TargetEl=%+.2f°\n", tAz,
            tEl);
        Serial.printf(" Vi tri thuc gian pin: Phi=%+.2f°, Epsilon=%+.2f°\n",
                      getAngleDeg1(), getElevationEpsilon());
        Serial.printf(" Trong so quang (ws) : %.2f (Do sang AVG: %d)\n", ws,
                      latestOpticalData.avg);
      } else {
        Serial.println(" [!] Khong doc duoc RTC DS3231!");
      }
      Serial.println(" Goi y cu phap thay doi:");
      Serial.println(
          "   track noaa    : Bam theo thien van NOAA thuan (EPHEMERIS_ONLY)");
      Serial.println(
          "   track sensor  : Bam theo 4 cam bien quang (SENSOR_ONLY)");
      Serial.println("   track hybrid  : Hop nhat NOAA Feedforward + Bu sai so "
                     "quang (HYBRID)");
      Serial.println("   track off     : Tat che do tu dong bam");
      Serial.println(
          "=======================================================\n");
    } else if (sub.equalsIgnoreCase("noaa") ||
               sub.equalsIgnoreCase("ephemeris")) {
      currentTrackSource = TRACK_SRC_EPHEMERIS;
      autoOpticalTracking = true;
      systemFsmState = FSM_STATE_TRACKING;
      Serial.println("\n>> [TRACK MODE] DA KICH HOAT CHE DO: EPHEMERIS_ONLY "
                     "(Thien van NOAA)!");
      Serial.println("   He thong tinh goc mat troi thoi gian thuc va dieu "
                     "khien dong co bam lien tuc.");
    } else if (sub.equalsIgnoreCase("sensor") || sub.equalsIgnoreCase("opt")) {
      currentTrackSource = TRACK_SRC_SENSOR;
      autoOpticalTracking = true;
      systemFsmState = FSM_STATE_TRACKING;
      Serial.println("\n>> [TRACK MODE] DA KICH HOAT CHE DO: SENSOR_ONLY (Cam "
                     "bien quang TEMT6000)!");
      Serial.println("   He thong bam ti le: lech nhieu (>15%) chay lien tuc "
                     "ca 2 truc, gan deu nhich vi chinh.");
    } else if (sub.equalsIgnoreCase("hybrid")) {
      currentTrackSource = TRACK_SRC_HYBRID;
      autoOpticalTracking = true;
      trackCyclePhase = TRACK_CYCLE_ADJUSTING;
      isMaxAzimuthReached = false;
      systemFsmState = FSM_STATE_TRACKING;
      Serial.println("\n>> [TRACK MODE] DA KICH HOAT CHE DO: HYBRID (NOAA "
                     "Feedforward + TEMT6000 Correction)!");
      Serial.println("   Chu ky: Dieu chinh on dinh -> Dung im giu buoc 15 "
                     "phut. Dat goc max giu buoc den 19:00.");
    } else if (sub.equalsIgnoreCase("off") || sub.equalsIgnoreCase("stop")) {
      currentTrackSource = TRACK_SRC_OFF;
      autoOpticalTracking = false;
      systemFsmState = FSM_STATE_IDLE;
      if (stepper1)
        stepper1->stopMove();
      if (stepper2)
        stepper2->stopMove();
      Serial.println("\n>> [TRACK MODE] DA TAT CHE DO TU DONG BAM -> He thong "
                     "chuyen ve IDLE.");
    } else {
      Serial.printf(">> Tuy chon track khong hop le: '%s'. Dung: track noaa | "
                    "sensor | hybrid | off\n",
                    sub.c_str());
    }
  } else if (cmdStr.startsWith("step ") || cmdStr.startsWith("STEP ")) {
    int firstSpace = cmdStr.indexOf(' ');
    int secondSpace = cmdStr.indexOf(' ', firstSpace + 1);
    if (secondSpace < 0) {
      Serial.println(">> Cu phap: step <truc (1|2)> <delta_deg> (Vi du: step 1 "
                     "5 hoac step 2 -10)");
    } else {
      int axis = cmdStr.substring(firstSpace + 1, secondSpace).toInt();
      String degStr = cmdStr.substring(secondSpace + 1);
      degStr.trim();
      float degVal = degStr.toFloat();

      if (axis != 1 && axis != 2) {
        Serial.println(">> Truc khong hop le! Chi co truc 1 (Azimuth) hoac "
                       "truc 2 (Elevation).");
      } else {
        float startDeg = (axis == 1) ? getAngleDeg1() : getElevationEpsilon();
        int32_t startCnt =
            (axis == 1) ? getEncoderCount1() : getEncoderCount2();
        float targetDeg = startDeg + degVal;
        Serial.printf("\n>> [STEP COMMAND] Truc %d: Goc ban dau: %+.2f° -> "
                      "Nhay bac: %+.2f° -> Muc tieu: %+.2f°\n",
                      axis, startDeg, degVal, targetDeg);

        bool success = stepPositionControl(axis, targetDeg);
        if (success) {
          Serial.println(
              "   -> Da phat lenh di chuyen. Dang doi dong co den vi tri...");
          unsigned long t0 = millis();
          FastAccelStepper *s = (axis == 1) ? stepper1 : stepper2;
          while (s && s->isRunning() && (millis() - t0 < 8000)) {
            esp_task_wdt_reset();
            delay(10);
            updateHardwareEncoders();
          }
          float endDeg = (axis == 1) ? getAngleDeg1() : getElevationEpsilon();
          int32_t endCnt =
              (axis == 1) ? getEncoderCount1() : getEncoderCount2();
          float achievedDelta = endDeg - startDeg;
          float errDeg = targetDeg - endDeg;
          int32_t cntDelta = endCnt - startCnt;

          Serial.println(
              ">> -------------------------------------------------------");
          Serial.printf(">> [KET QUA DO NGHIEM THU BUOC NHAY TRUC %d]:\n",
                        axis);
          Serial.printf("   - Goc ban dau : %+.2f° (%ld counts)\n", startDeg,
                        (long)startCnt);
          Serial.printf("   - Muc tieu    : %+.2f°\n", targetDeg);
          Serial.printf("   - Goc dat duoc: %+.2f° (%ld counts) -> Nhay thuc "
                        "te: %+.2f° (%+ld counts)\n",
                        endDeg, (long)endCnt, achievedDelta, (long)cntDelta);
          Serial.printf("   - Sai so con lai (Steady Error): %+.3f° (Vung "
                        "chet: ±%.2f°)\n",
                        errDeg,
                        ParamRegistry.get("POS_PID_DEADBAND_DEG", 0.45f));
          Serial.printf(
              "   - Danh gia    : %s\n",
              (fabs(errDeg) <= ParamRegistry.get("POS_PID_DEADBAND_DEG", 0.45f))
                  ? "DAT (PASS)"
                  : "CON LECH (FAIL / LIMIT HIT)");
          Serial.println(
              ">> -------------------------------------------------------");
        } else {
          Serial.println(">> [LOI] Khong the thuc hien buoc nhay vi vuong CTHT "
                         "hoac Gioi han mem!");
        }
      }
    }
  } else if (cmdStr.startsWith("goto ") || cmdStr.startsWith("GOTO ")) {
    int firstSpace = cmdStr.indexOf(' ');
    int secondSpace = cmdStr.indexOf(' ', firstSpace + 1);
    if (secondSpace < 0) {
      Serial.println(">> Cu phap: goto <truc (1|2)> <goc_dich_tuyet_doi> (Vi "
                     "du: goto 1 45.0)");
    } else {
      int axis = cmdStr.substring(firstSpace + 1, secondSpace).toInt();
      float targetDeg = cmdStr.substring(secondSpace + 1).toFloat();
      if (axis != 1 && axis != 2) {
        Serial.println(
            ">> Truc khong hop le! Chi co 1 (Azimuth) hoac 2 (Elevation).");
      } else {
        float startDeg = (axis == 1) ? getAngleDeg1() : getElevationEpsilon();
        Serial.printf("\n>> [GOTO COMMAND] Truc %d: Tu %+.2f° toi goc tuyet "
                      "doi: %+.2f°\n",
                      axis, startDeg, targetDeg);
        stepPositionControl(axis, targetDeg);
      }
    }
  } else if (cmdStr.equalsIgnoreCase("park")) {
    parkPanels();
  } else if (cmdStr.equalsIgnoreCase("sleep") || cmdStr.startsWith("sleep ") ||
             cmdStr.startsWith("SLEEP ")) {
    String arg = "";
    if (cmdStr.indexOf(' ') > 0) {
      arg = cmdStr.substring(cmdStr.indexOf(' ') + 1);
      arg.trim();
    }
    if (arg.equalsIgnoreCase("night")) {
      Serial.println(
          "\n>> [THU CONG] Kich hoat quy trinh ngu dem toi 04:00 sang...");
      enterNightSleepUntil4AM();
    } else {
      uint32_t mins = arg.toInt();
      if (mins == 0)
        mins = 2;
      Serial.printf("\n>> [THU CONG] Kich hoat Light Sleep %lu phut...\n",
                    (unsigned long)mins);
      systemFsmState = FSM_STATE_PREP_SLEEP;
      enterNightLightSleep(mins);
      systemFsmState = FSM_STATE_IDLE;
    }
  } else if (cmdStr.equalsIgnoreCase("wake") ||
             cmdStr.equalsIgnoreCase("wakeup")) {
    Serial.println(
        "\n>> [THU CONG] Kich hoat lenh danh thuc (Wakeup) don binh minh...");
    wakeUpAtDawn();
  } else if (cmdStr.equalsIgnoreCase("test_sleep")) {
    executeTestSleepNow();
  } else if (cmdStr.equalsIgnoreCase("test_wake")) {
    executeTestWakeNow();
  } else if (cmdStr.equalsIgnoreCase("resume_real") || cmdStr.equalsIgnoreCase("reset_real")) {
    executeResumeRealState();
  } else if (cmdStr.equalsIgnoreCase("help") ||
             cmdStr.equalsIgnoreCase("menu") || cmdStr.equalsIgnoreCase("?")) {
    printMenu();
  } else {
    Serial.printf(">> Lenh khong hop le: '%s'. Go 'params' de xem tham so hoac "
                  "'r' de xem menu.\n",
                  cmdStr.c_str());
  }
}

// -------------------------------------------------------------------------
// 12. LOOP CHÍNH
// -------------------------------------------------------------------------
void loop() {
  // 1. Reset Task Watchdog bảo vệ Core 1 (Mục 2) & Lưu tọa độ RTC RAM bảo vệ ngủ đêm
  rtcWdtStage = 1;
  rtcWdtUptimeS = (uint32_t)(millis() / 1000UL);
  rtcPosMagic = 0x504F5336UL;
  rtcSavedEnc1 = getEncoderCount1();
  rtcSavedEnc2 = getEncoderCount2();
  rtcSavedHomed = (systemHomed && homedAz && homedEl && !homingFault && !stallFaultM1 && !stallFaultM2) ? 1 : 0;
  rtcSavedSleeping = (systemFsmState == FSM_STATE_LIGHT_SLEEP || systemFsmState == FSM_STATE_PREP_SLEEP) ? 1 : 0;
  esp_task_wdt_reset();

  // 1B. Giám sát Cross-Core Watchdog: Nếu TelemetryTask bị đóng băng > 90 giây mà không cập nhật heartbeat
  if (!otaInProgress && lastCore0HeartbeatMs > 0 && (millis() - lastCore0HeartbeatMs > 90000UL)) {
    Serial.println("\n>> [FATAL WATCHDOG] Core 0 (TelemetryTask) bi dong bang > 90s! Dang thuc hien Reset phan cung...");
    delay(500);
    ESP.restart();
  }

  // 1C. Khởi động bảo dưỡng định kỳ ban đêm (02:30 sáng khi hệ thống đang ngủ đông) - lưu ngày vào RTC RAM chống reboot lặp trong cùng 1 phút
  static unsigned long lastMaintenanceCheckMs = 0;
  if (millis() - lastMaintenanceCheckMs >= 10000) {
    lastMaintenanceCheckMs = millis();
    int curY = 0, curM = 0, curD = 0, curH = 0, curMin = 0, curS = 0;
    float curT = 0.0f;
    if (readDS3231(curY, curM, curD, curH, curMin, curS, curT)) {
      if (curH == 2 && curMin == 30 && rtcMaintDoneDay != curD &&
          (systemFsmState == FSM_STATE_PREP_SLEEP || systemFsmState == FSM_STATE_LIGHT_SLEEP)) {
        rtcMaintDoneDay = curD;
        Serial.println("\n>> [NIGHTLY MAINTENANCE] Khoi dong bao duong 02:30 sang lam sach RAM va Socket...");
        delay(500);
        ESP.restart();
      }
    }
  }

  // 2. Giám sát phát hiện kẹt động cơ & mất nguồn 24V (Mục 8)
  checkStallProtection();

  // 3. Cập nhật trạng thái Bench Wizard theo thời gian thực (Non-blocking)
  BenchWizard.update();

  // 4. Cập nhật đếm xung phần cứng PCNT độc quyền tại Core 1 (A2, chu kỳ <=
  // 2ms, >= 500 Hz)
  updateHardwareEncoders();

  // A. XỬ LÝ LỆNH TỪ SERIAL MONITOR (NON-BLOCKING + DỪNG KHẨN CẤP <50ms)
  static String serialLineBuffer = "";
  static unsigned long lastSerialCharMs = 0;
  char cmd = 0;
  bool hasCmd = false;

  while (Serial.available() > 0) {
    char c = (char)Serial.read();

    // DỪNG KHẨN CẤP TỨC THÌ (<1ms):
    // - Phím ESC (ASCII 27) luôn dừng ngay lập tức ở mọi tình huống
    // - Phím Space hoặc X/x khi chưa bắt đầu gõ lệnh (buffer rỗng)
    if (c == 27 || (serialLineBuffer.length() == 0 &&
                    (c == ' ' || c == 'x' || c == 'X'))) {
      stateM1 = STATE_IDLE;
      stateM2 = STATE_IDLE;
      autoOpticalTracking = false;
      if (stepper1)
        stepper1->stopMove();
      if (stepper2)
        stepper2->stopMove();
      BenchWizard.abort("Nguoi dung nhan E-Stop (Space/X/ESC)");
      Serial.println("\n>> [STOP] DA DUNG KHAN CAP TOAN BO HE THONG "
                     "(FastAccelStepper Decel)!");
      Serial.println(">> (Goi y: Go 'menu' hoac '?' de xem huong dan, 'params' "
                     "de xem thong so, 'set ...' de cai dat)");
      Serial.print("\n[CLI]> ");
      requestTelemetryPrint();
      serialLineBuffer = "";
      return;
    }

    if (c == '\r' || c == '\n') {
      if (serialLineBuffer.length() > 0) {
        String line = serialLineBuffer;
        serialLineBuffer = "";
        line.trim();
        Serial.println(); // Xuong dong tren man hinh Terminal
        if (line.length() == 1) {
          cmd = line.charAt(0);
          hasCmd = true;
          break;
        } else if (line.length() > 1) {
          handleCliCommand(line);
          Serial.print("\n[CLI]> ");
        }
      } else {
        Serial.print("\n[CLI]> ");
      }
    } else if (c == '\b' || (uint8_t)c == 127) {
      if (serialLineBuffer.length() > 0) {
        serialLineBuffer.remove(serialLineBuffer.length() - 1);
        Serial.print("\b \b"); // Xoa ky tu tren man hinh Terminal
      }
    } else if (c >= 32 && c <= 126) {
      serialLineBuffer += c;
      Serial.print(c); // ECHO truc tiep de nguoi dung thay ky tu minh dang go!
    }
  }

  if (hasCmd) {

    if (cmd == ' ' || cmd == 'x' || cmd == 'X') {
      stateM1 = STATE_IDLE;
      stateM2 = STATE_IDLE;
      autoOpticalTracking = false;
      currentTrackSource = TRACK_SRC_OFF;
      isMaxAzimuthReached = false;
      if (stepper1)
        stepper1->stopMove();
      if (stepper2)
        stepper2->stopMove();
      Serial.println("\n>> [STOP] DA DUNG KHAN CAP TOAN BO HE THONG "
                     "(FastAccelStepper Decel)!");
      requestTelemetryPrint();
      return;
    }

    if (cmd == '1') {
      if (activeAxis == 2) {
        manualSpeedHz2 = manualSpeedHz;
        stepperAccel2 = stepperAccel;
        stepsPerPress2 = stepsPerPress;
      }
      activeAxis = 1;
      manualSpeedHz = manualSpeedHz1;
      stepperAccel = stepperAccel1;
      stepsPerPress = stepsPerPress1;
      Serial.printf("\n>> DANG CHON DIEU KHIEN: TRUC 1 (AZIMUTH) | Toc do: %lu Hz | Buoc: %d\n",
                    (unsigned long)manualSpeedHz, stepsPerPress);
      requestTelemetryPrint();
      return;
    }
    if (cmd == '2') {
      if (activeAxis == 1) {
        manualSpeedHz1 = manualSpeedHz;
        stepperAccel1 = stepperAccel;
        stepsPerPress1 = stepsPerPress;
      }
      activeAxis = 2;
      manualSpeedHz = manualSpeedHz2;
      stepperAccel = stepperAccel2;
      stepsPerPress = stepsPerPress2;
      Serial.printf("\n>> DANG CHON DIEU KHIEN: TRUC 2 (ELEVATION) | Toc do: %lu Hz | Buoc: %d\n",
                    (unsigned long)manualSpeedHz, stepsPerPress);
      requestTelemetryPrint();
      return;
    }

    switch (cmd) {
    case 'a':
    case 'A':
      currentTrackSource = TRACK_SRC_OFF;
      autoOpticalTracking = false;
      isMaxAzimuthReached = false;
      stateM1 = STATE_IDLE;
      stateM2 = STATE_IDLE;
      moveMotorSteps(activeAxis, DIR_TOWARD_HOME, stepsPerPress);
      break;

    case 'd':
    case 'D':
      currentTrackSource = TRACK_SRC_OFF;
      autoOpticalTracking = false;
      isMaxAzimuthReached = false;
      stateM1 = STATE_IDLE;
      stateM2 = STATE_IDLE;
      moveMotorSteps(activeAxis, DIR_AWAY_HOME, stepsPerPress);
      break;

    case 'q':
    case 'Q':
      currentTrackSource = TRACK_SRC_OFF;
      autoOpticalTracking = false;
      isMaxAzimuthReached = false;
      if (activeAxis == 1) {
        if (isHome1Triggered()) {
          Serial.println(
              ">> [TRUC 1] Dang cham Home, khong the chay tiep ve Home!");
        } else {
          stateM1 = STATE_MANUAL_TOWARD_HOME;
          m1MovingAwayFromHome = false;
          stepper1->setSpeedInHz(manualSpeedHz);
          stepper1->setAcceleration(stepperAccel);
          stepper1->runBackward(); // Non-blocking: tăng tốc êm ái
          Serial.println(
              ">> [TRUC 1] Chay lien tuc ve Home (FastAccelStepper)...");
        }
      } else {
        if (isHome2Triggered()) {
          Serial.println(
              ">> [TRUC 2] Dang cham Home, khong the chay tiep ve Home!");
        } else {
          stateM2 = STATE_MANUAL_TOWARD_HOME;
          m2MovingAwayFromHome = false;
          stepper2->setSpeedInHz(manualSpeedHz);
          stepper2->setAcceleration(stepperAccel);
          stepper2->runBackward(); // Non-blocking: tăng tốc êm ái
          Serial.println(
              ">> [TRUC 2] Chay lien tuc ve Home (FastAccelStepper)...");
        }
      }
      break;

    case 'e':
    case 'E':
      currentTrackSource = TRACK_SRC_OFF;
      autoOpticalTracking = false;
      isMaxAzimuthReached = false;
      if (activeAxis == 1) {
        if (getAngleDeg1() >= CFG_I_AZ_MAX_SOFT_LIMIT_DEG) {
          Serial.printf(">> [TRUC 1] Goc phi = %+.1f° da cham gioi han mem "
                        "%+.1f° (Chong xoan cap)! Khong chay.\n",
                        getAngleDeg1(), CFG_I_AZ_MAX_SOFT_LIMIT_DEG);
        } else {
          stateM1 = STATE_MANUAL_AWAY_HOME;
          m1MovingAwayFromHome = true;
          stepper1->setSpeedInHz(manualSpeedHz);
          stepper1->setAcceleration(stepperAccel);
          stepper1->runForward(); // Non-blocking: tăng tốc êm ái
          Serial.println(
              ">> [TRUC 1] Chay lien tuc ra xa Home (FastAccelStepper)...");
        }
      } else {
#if !MANUAL_SERIAL_TEST_MODE
        if (getElevationEpsilon() >= CFG_J_EL_MAX_SOFT_LIMIT_DEG) {
          Serial.printf(">> [TRUC 2] Goc ngua epsilon = %+.1f° da cham gioi "
                        "han ngua toi da %+.1f°! Khong ngua tiep.\n",
                        getElevationEpsilon(), CFG_J_EL_MAX_SOFT_LIMIT_DEG);
        } else if (getElevationEpsilon() <= CFG_L_EL_MIN_SOFT_LIMIT_DEG) {
          Serial.printf(
              ">> [TRUC 2] Goc ngua epsilon = %+.1f° da cham gioi han ha thap "
              "an toan %+.1f° (Chong can khung Z)! Khong ha.\n",
              getElevationEpsilon(), CFG_L_EL_MIN_SOFT_LIMIT_DEG);
        } else
#endif
        {
          stateM2 = STATE_MANUAL_AWAY_HOME;
          m2MovingAwayFromHome = true;
          stepper2->setSpeedInHz(manualSpeedHz);
          stepper2->setAcceleration(stepperAccel);
          stepper2->runForward(); // Non-blocking: tăng tốc êm ái
          Serial.println(
              ">> [TRUC 2] Chay lien tuc ra xa Home (FastAccelStepper)...");
        }
      }
      break;

    case 'm':
    case 'M':
      if (activeAxis == 1) {
        defaultCount1 = getEncoderCount1();
        defaultDeg1 = getAngleDeg1();
        prefs.putInt("def_cnt1", defaultCount1);
        prefs.putFloat("def_deg1", defaultDeg1);
        Serial.printf("\n>> [NVS] Da luu goc mac dinh M1: %+.2f do gian pin "
                      "(%ld counts)\n",
                      defaultDeg1, (long)defaultCount1);
      } else {
        defaultCount2 = getEncoderCount2();
        defaultDeg2 = getAngleDeg2();
        prefs.putInt("def_cnt2", defaultCount2);
        prefs.putFloat("def_deg2", defaultDeg2);
        Serial.printf("\n>> [NVS] Da luu goc mac dinh M2: %+.2f do gian pin "
                      "(%ld counts)\n",
                      defaultDeg2, (long)defaultCount2);
      }
      break;

    case '0':
      if (activeAxis == 1) {
        resetEncoder1(0);
        Serial.println(">> Set M1 = 0.0°");
      } else {
        resetEncoder2(0);
        Serial.println(">> Set M2 = 0.0°");
      }
      break;

    case 'i':
    case 'I':
      if (activeAxis == 1) {
        invertEncoderDir1 = !invertEncoderDir1;
        encoderCount1 = -encoderCount1;
        swEncoderCount1 = -swEncoderCount1;
        prefs.putBool("inv_enc1", invertEncoderDir1);
        ParamRegistry.set("ENC_INVERT_AZ", invertEncoderDir1 ? 1.0f : 0.0f,
                          PARAM_SRC_MANUAL, "MANUAL");
        CalibrationStore.save();
        Serial.printf(">> [ENC 1] Dao chieu dem: %s | Goc hien tai: %+.2f do "
                      "(%ld counts)\n",
                      invertEncoderDir1 ? "NGHICH (-)" : "THUAN (+)",
                      getAngleDeg1(), (long)encoderCount1);
      } else {
        invertEncoderDir2 = !invertEncoderDir2;
        encoderCount2 = -encoderCount2;
        swEncoderCount2 = -swEncoderCount2;
        prefs.putBool("inv_enc2", invertEncoderDir2);
        ParamRegistry.set("ENC_INVERT_EL", invertEncoderDir2 ? 1.0f : 0.0f,
                          PARAM_SRC_MANUAL, "MANUAL");
        CalibrationStore.save();
        Serial.printf(">> [ENC 2] Dao chieu dem: %s | Goc hien tai: %+.2f do "
                      "(%ld counts)\n",
                      invertEncoderDir2 ? "NGHICH (-)" : "THUAN (+)",
                      getAngleDeg2(), (long)encoderCount2);
      }
      break;

    // PHÍM G: SINGLE AUTO HOMING CHO TRỤC ĐANG CHỌN
    case 'g':
    case 'G':
      autoOpticalTracking = false;
      currentTrackSource = TRACK_SRC_OFF;
      isMaxAzimuthReached = false;
      runSingleAutoHoming(activeAxis);
      break;

    // PHÍM H: DUAL AUTO HOMING & VỀ MỐC MẶC ĐỊNH
    case 'h':
    case 'H':
      autoOpticalTracking = false;
      currentTrackSource = TRACK_SRC_OFF;
      isMaxAzimuthReached = false;
      runDualAutoHoming();
      break;

    // PHÍM V: BẬT / TẮT CHẾ ĐỘ LIVE ENCODER MONITOR
    case 'v':
    case 'V':
      liveEncoderMonitor = !liveEncoderMonitor;
      if (liveEncoderMonitor || rawEncStream)
        enableRawEdgeInterrupts();
      else
        disableRawEdgeInterrupts();
      if (liveEncoderMonitor) {
        Serial.println(
            "\n=======================================================");
        Serial.println(
            ">> [LIVE ENCODER MONITOR: ON] DA BAT THEO DOI ENCODER LIVE!");
        Serial.println("   Xoay truc encoder bang tay -> Moi canh ngat se in "
                       "ngay lap tuc!");
        Serial.println("   (Bam [V] lan nua de tat).");
        Serial.println(
            "=======================================================\n");
      } else {
        Serial.println(
            "\n>> [LIVE ENCODER MONITOR: OFF] Da tat theo doi live.\n");
      }
      break;

    // CHỈNH TỐC ĐỘ AUTO HOMING [ ] (Hz)
    case ']':
    case '}':
      autoSpeedHz += 200;
      Serial.printf(">> TANG TOC DO AUTO [G, H]: %lu Hz\n",
                    (unsigned long)autoSpeedHz);
      break;

    case '[':
    case '{':
      if (autoSpeedHz > 400)
        autoSpeedHz -= 200;
      Serial.printf(">> GIAM TOC DO AUTO [G, H]: %lu Hz\n",
                    (unsigned long)autoSpeedHz);
      break;

    // CHỈNH BƯỚC VÀ TỐC ĐỘ TAY
    case '+':
    case '=':
      stepsPerPress += 100;
      Serial.printf(">> TANG SO BUOC TAY: %d buoc/lan\n", stepsPerPress);
      break;

    case '-':
    case '_':
      if (stepsPerPress > 100)
        stepsPerPress -= 100;
      Serial.printf(">> GIAM SO BUOC TAY: %d buoc/lan\n", stepsPerPress);
      break;

    case '>':
    case '.':
      manualSpeedHz += 200;
      if (stepper1)
        stepper1->setSpeedInHz(manualSpeedHz);
      if (stepper2)
        stepper2->setSpeedInHz(manualSpeedHz);
      Serial.printf(">> TANG TOC DO TAY: %lu Hz\n",
                    (unsigned long)manualSpeedHz);
      break;

    case '<':
    case ',':
      if (manualSpeedHz > 400)
        manualSpeedHz -= 200;
      if (stepper1)
        stepper1->setSpeedInHz(manualSpeedHz);
      if (stepper2)
        stepper2->setSpeedInHz(manualSpeedHz);
      Serial.printf(">> GIAM TOC DO TAY: %lu Hz\n",
                    (unsigned long)manualSpeedHz);
      break;

    // PHÍM O: BẬT / TẮT CHẾ ĐỘ BÁM QUANG (OPTICAL TRACKING)
    case 'o':
    case 'O':
      autoOpticalTracking = !autoOpticalTracking;
      stateM1 = STATE_IDLE;
      stateM2 = STATE_IDLE;
      if (autoOpticalTracking) {
        currentTrackSource = TRACK_SRC_SENSOR;
        systemFsmState = FSM_STATE_TRACKING;
        Serial.println(
            "\n=======================================================");
        Serial.println(">> [OPTICAL MODE: ON] DA BAT CHE DO TU DONG BAM ANH "
                       "SANG (SENSOR_ONLY)!");
        Serial.println("   - Lech nhieu (>15%): Chay LIEN TUC ca 2 truc muot "
                       "ma khong giat");
        Serial.println(
            "   - Gan deu (5%-15%):  Nhich vi chinh tung buoc nho de can bang");
        Serial.println("   - Can bang (<=5%):   Dung yen giu vi tri.");
        Serial.println(
            "=======================================================\n");
      } else {
        currentTrackSource = TRACK_SRC_OFF;
        systemFsmState = FSM_STATE_IDLE;
        Serial.println(
            "\n>> [OPTICAL MODE: OFF] Da tat che do bam anh sang -> Ve Idle.");
        if (stepper1)
          stepper1->stopMove();
        if (stepper2)
          stepper2->stopMove();
      }
      break;

    // PHÍM Y: BẬT / TẮT CHẾ ĐỘ TRACK HYBRID (NOAA + TEMT, CHU KỲ 15 PHÚT)
    case 'y':
    case 'Y':
      if (currentTrackSource == TRACK_SRC_HYBRID) {
        currentTrackSource = TRACK_SRC_OFF;
        autoOpticalTracking = false;
        systemFsmState = FSM_STATE_IDLE;
        if (stepper1)
          stepper1->stopMove();
        if (stepper2)
          stepper2->stopMove();
        Serial.println(
            "\n>> [TRACK HYBRID: OFF] Da tat che do Hybrid -> Chuyen ve IDLE.");
      } else {
        currentTrackSource = TRACK_SRC_HYBRID;
        autoOpticalTracking = true;
        trackCyclePhase = TRACK_CYCLE_ADJUSTING;
        isMaxAzimuthReached = false;
        systemFsmState = FSM_STATE_TRACKING;
        Serial.println(
            "\n=======================================================");
        Serial.println(">> [TRACK HYBRID: ON] DA BAT CHE DO HOP NHAT HYBRID!");
        Serial.println(
            "   - Track theo thien van NOAA + Hieu chinh tinh bang TEMT6000.");
        Serial.println("   - Khi on dinh: Dung im giu buoc trong 15 phut roi "
                       "moi quay tiep.");
        Serial.println(
            "   - Khi cham goc max: Khoa goc dung im giu buoc den 19:00.");
        Serial.println(
            "   - 18:00 toi: Park ve 0°/90° va Light Sleep den 04:00 sang.");
        Serial.println(
            "=======================================================\n");
      }
      break;

    // PHÍM Z: TEST NHANH LIGHT SLEEP 2 PHÚT (MỤC 7)
    case 'z':
    case 'Z':
      Serial.println(
          "\n>> [PHIM NONG Z] Kich hoat nhanh che do Light Sleep 2 phut...");
      systemFsmState = FSM_STATE_PREP_SLEEP;
      enterNightLightSleep(2);
      systemFsmState = FSM_STATE_IDLE;
      break;

    // PHÍM L: ĐỌC 4 CẢM BIẾN QUANG TEMT6000 LIVE
    case 'l':
    case 'L':
      printOpticalSensors();
      break;

    // PHÍM C: ĐỌC ĐỒNG HỒ RTC DS3231 & QUÉT I2C
    case 'c':
    case 'C':
      scanI2CBus();
      printRTCStatus();
      break;

    // PHÍM T: KIỂM TRA MỨC ĐIỆN ÁP LOGIC TẤT CẢ CÁC CHÂN & ĐẾM NGẮT
    case 't':
    case 'T':
      Serial.println(
          "\n=======================================================");
      Serial.println("  [DIAGNOSTIC] KIEM TRA MUC DIEN AP LIVE TREN ESP32-S3");
      Serial.println("=======================================================");
      Serial.printf(" CTHT 1 (GPIO %2d): %s (Doc: %d)\n", M1_HOME_SW_PIN,
                    isHome1Triggered() ? "CHAM (LOW)" : "HO (HIGH)",
                    digitalRead(M1_HOME_SW_PIN));
      Serial.printf(" CTHT 2 (GPIO %2d): %s (Doc: %d)\n", M2_HOME_SW_PIN,
                    isHome2Triggered() ? "CHAM (LOW)" : "HO (HIGH)",
                    digitalRead(M2_HOME_SW_PIN));
      Serial.printf(" ENC 1 (PCNT Unit 0 - G%2d, G%2d): A=%d (edges: %6lu), "
                    "B=%d (edges: %6lu) | Cnt: %ld (%+.2f do giang pin)\n",
                    M1_ENC_A_PIN, M1_ENC_B_PIN, digitalRead(M1_ENC_A_PIN),
                    (unsigned long)rawEdges1A, digitalRead(M1_ENC_B_PIN),
                    (unsigned long)rawEdges1B, (long)getEncoderCount1(),
                    getAngleDeg1());
      Serial.printf(" ENC 2 (PCNT Unit 1 - G%2d, G%2d): A=%d (edges: %6lu), "
                    "B=%d (edges: %6lu) | Cnt: %ld (%+.2f do giang pin)\n",
                    M2_ENC_A_PIN, M2_ENC_B_PIN, digitalRead(M2_ENC_A_PIN),
                    (unsigned long)rawEdges2A, digitalRead(M2_ENC_B_PIN),
                    (unsigned long)rawEdges2B, (long)getEncoderCount2(),
                    getAngleDeg2());
      Serial.printf(
          " VI TRI ENCODER    : %s (He so: %.4f do/count | %.1f xung/count)\n",
          (encoderLocation == ENCODER_ON_LOAD)    ? "O TAI (TRUC TAM)"
          : (encoderLocation == ENCODER_ON_MOTOR) ? "O TRUC MOTOR"
                                                  : "CHUA XAC NHAN (UNKNOWN)",
          getDegPerCount(), getPulsesPerCount());
      Serial.printf(" DS3231 INT (GPIO %2d): %s\n", DS3231_SQW_PIN,
                    digitalRead(DS3231_SQW_PIN) ? "HIGH (Chua ngat)"
                                                : "LOW (Dang kich ngat)");
      printOpticalSensors();
      printRTCStatus();
      Serial.println(
          "=======================================================\n");
      break;

    // PHÍM K: BẬT / TẮT STREAM MỨC LOGIC THÔ & ĐẾM CẠNH (200ms)
    case 'k':
    case 'K':
      rawEncStream = !rawEncStream;
      if (liveEncoderMonitor || rawEncStream)
        enableRawEdgeInterrupts();
      else
        disableRawEdgeInterrupts();
      Serial.printf(
          "\n>> [RAW ENCODER STREAM: %s] %s\n", rawEncStream ? "ON" : "OFF",
          rawEncStream ? "Dang in muc logic tho & so canh rieng Pha A/B moi "
                         "200ms... (Bam 'k' hoac go 'raw' de tat)"
                       : "Da tat stream.");
      break;

    case 'r':
    case 'R':
    case '?':
      printMenu();
      break;

    default:
      break;
    }
    Serial.print("\n[CLI]> ");
  }

  // THEO DÕI LIVE ENCODER KHI BẬT CHẾ ĐỘ PHÍM V (PCNT HARDWARE COUNTS)
  static int32_t lastLiveCnt1 = 0, lastLiveCnt2 = 0;
  if (liveEncoderMonitor) {
    int32_t curC1 = getEncoderCount1();
    int32_t curC2 = getEncoderCount2();
    if (curC1 != lastLiveCnt1 || curC2 != lastLiveCnt2) {
      lastLiveCnt1 = curC1;
      lastLiveCnt2 = curC2;
      Serial.printf(">> [PCNT LIVE] M1(G%d,%d): %-5ld (%+5.1f°) | M2(G%d,%d): "
                    "%-5ld (%+5.1f°)\n",
                    M1_ENC_A_PIN, M1_ENC_B_PIN, (long)curC1, getAngleDeg1(),
                    M2_ENC_A_PIN, M2_ENC_B_PIN, (long)curC2, getAngleDeg2());
    }
  }

  // =========================================================================
  // XỬ LÝ LỆNH DỪNG KHẨN CẤP / PHỦ BẠT (REMOTE EMERGENCY COVER) TỪ WEB
  // DASHBOARD
  // =========================================================================
  if (remoteEmergencyTrigger) {
    remoteEmergencyTrigger = false;
    isEmergencyCoverActive = true;
    Serial.println("\n=======================================================");
    Serial.println(">> [REMOTE EMERGENCY] Nhan lenh DUNG KHAN CAP (PHU BAT) tu "
                   "Web Dashboard!");
    Serial.println("   -> Dang dung moi hoat dong bam...");
    Serial.println("   -> Chay Homing 2 truc ve switch de chot moc...");
    Serial.println(
        "   -> Truc 1 giu Home (0.0°), Truc 2 quay ve goc MAX (10.0°)...");
    Serial.println("=======================================================");

    autoOpticalTracking = false;
    currentTrackSource = TRACK_SRC_OFF;
    systemFsmState = FSM_STATE_PARK;

    // 1. Homing cả 2 trục về switch
    runDualHomingToSwitches();

    // 2. Trục 1 giữ Home (0.0°), Trục 2 đưa về nằm ngang Zenith (0.0° tilt) để phủ bạt an toàn
    stepPositionControl(2, 0.0f, EL_TRACK_BASE_SPEED_HZ);
    unsigned long tWaitEmg = millis();
    while ((stepper2 && stepper2->isRunning()) &&
           (millis() - tWaitEmg < 85000)) {
      vTaskDelay(pdMS_TO_TICKS(50));
      esp_task_wdt_reset();
      updateHardwareEncoders();
    }
    if (stepper1)
      stepper1->stopMove();
    if (stepper2)
      stepper2->stopMove();

    Serial.println(">> [EMERGENCY READY] Gian pin da ve goc MAX an toan de phu "
                   "bat. Dong co giu Half-Current.");
    requestTelemetryPrint();
  }

  // =========================================================================
  // XỬ LÝ LỆNH MỞ KHÓA HOẠT ĐỘNG (REMOTE UNLOCK) TỪ WEB DASHBOARD
  // =========================================================================
  if (remoteUnlockTrigger) {
    remoteUnlockTrigger = false;
    isEmergencyCoverActive = false;
    Serial.println("\n=======================================================");
    Serial.println(">> [REMOTE UNLOCK] Nhan lenh MO KHOA tu Web Dashboard!");
    Serial.println("   -> Homing lai ca 2 truc de chot moc sau khi go bat...");
    Serial.println("=======================================================");

    // 1. Homing lại cả 2 trục
    if (!runDualHomingToSwitches()) {
      Serial.println(">> [REMOTE UNLOCK LOI] Homing that bai! Khoa he thong o the FAULT.");
      systemFsmState = FSM_STATE_FAULT;
      currentTrackSource = TRACK_SRC_OFF;
      autoOpticalTracking = false;
      requestTelemetryPrint();
    } else {
    // 2. Đọc giờ RTC
    int y = 0, m = 0, d = 0, hh = 0, mm = 0, ss = 0;
    float tC = 0.0f;
    if (readDS3231(y, m, d, hh, mm, ss, tC) &&
        (hh >= NIGHT_SLEEP_START_HOUR || hh < NIGHT_SLEEP_END_HOUR)) {
      enterNightSleepUntil4AM();
    } else {
      float dawnAz = defaultDeg1;
      float tAz = 0.0f, tEl = 0.0f, azS = 0.0f, elS = 0.0f, zenS = 0.0f,
            ws = 0.0f;
      bool isDay = false;
      if (computeSolarTrackingTargets(tAz, tEl, azS, elS, zenS, ws, isDay)) {
        dawnAz = tAz;
      }
      stepPositionControl(1, dawnAz, autoSpeedHz);
      unsigned long tWaitUnl = millis();
      while ((stepper1 && stepper1->isRunning()) &&
             (millis() - tWaitUnl < 45000)) {
        vTaskDelay(pdMS_TO_TICKS(50));
        esp_task_wdt_reset();
        updateHardwareEncoders();
      }
      if (stepper1)
        stepper1->stopMove();

      currentTrackSource = TRACK_SRC_HYBRID;
      autoOpticalTracking = true;
      trackCyclePhase = TRACK_CYCLE_ADJUSTING;
      isMaxAzimuthReached = false;
      systemFsmState = FSM_STATE_TRACKING;
      Serial.println(">> [UNLOCK COMPLETE] Da mo khoa thanh cong! Tiep tuc bam "
                     "Hybrid tu dong.");
    }
    }
    requestTelemetryPrint();
  }

  // =========================================================================
  // XỬ LÝ CÁC LỆNH TỪ XA TỪ WEB DASHBOARD TRÊN CORE 1 (CHUYỂN ĐỘNG AN TOÀN)
  // =========================================================================
  if (remoteHomeTrigger) {
    remoteHomeTrigger = false;
    Serial.println(
        "\n>> [REMOTE HOMING] Dang thuc hien Homing ca 2 truc ve cong tac...");
    if (!runDualHomingToSwitches()) {
      Serial.println(">> [REMOTE HOMING LOI] Homing that bai! Khoa he thong o the FAULT.");
      systemFsmState = FSM_STATE_FAULT;
      currentTrackSource = TRACK_SRC_OFF;
      autoOpticalTracking = false;
    } else {
    Serial.println(">> [REMOTE HOMING] Hoan thanh Homing!");
#if !MANUAL_SERIAL_TEST_MODE
    int curY = 0, curM = 0, curD = 0, curH = 0, curMin = 0, curS = 0;
    float curT = 0.0f;
    readDS3231(curY, curM, curD, curH, curMin, curS, curT);
    if (curH >= NIGHT_SLEEP_END_HOUR && curH < NIGHT_SLEEP_START_HOUR) {
      currentTrackSource = TRACK_SRC_HYBRID;
      autoOpticalTracking = true;
      trackCyclePhase = TRACK_CYCLE_ADJUSTING;
      isMaxAzimuthReached = false;
      systemFsmState = FSM_STATE_TRACKING;
      Serial.println(">> [REMOTE HOMING] Ban ngay -> Tu dong tiep tuc bam nhat Hybrid!");
    }
#endif
    }
    requestTelemetryPrint();
  }

  if (remoteParkTrigger) {
    remoteParkTrigger = false;
    Serial.println(
        "\n>> [REMOTE PARK] Dang dua gian pin ve the do an toan (Park)...");
    parkPanels();
    requestTelemetryPrint();
  }

  if (remoteJogTrigger) {
    remoteJogTrigger = false;
    int ax = remoteJogAxis;
    float delta = remoteJogDeltaDeg;
    if (ax == 1) {
      if (homedAz) {
        float startDeg = getAngleDeg1();
        float targetDeg = clampVal(startDeg + delta, 0.0f, CFG_I_AZ_MAX_SOFT_LIMIT_DEG - 0.2f);
        Serial.printf("\n>> [REMOTE JOG AZ] Tu %+.2f° -> %+.2f° (Nhay %+.1f°)\n",
                      startDeg, targetDeg, delta);
        stepPositionControl(1, targetDeg, manualSpeedHz);
      } else if (stepper1) {
        bool awayFromHome = (delta > 0.0f);
        if (!awayFromHome && isHome1Triggered()) {
          stepper1->stopMove();
          Serial.println("\n>> [REMOTE JOG AZ CHAN] Dang cham CTHT 1, chan quay am!");
        } else {
          float pulsesPerDeg1 = getPulsesPerCount() / getDegPerCount();
          int32_t steps = (int32_t)lroundf(fabs(delta) * pulsesPerDeg1);
          if (steps > 4000) steps = 4000;
          m1MovingAwayFromHome = awayFromHome;
          stepper1->setSpeedInHz(manualSpeedHz);
          stepper1->setAcceleration(stepperAccel);
          stepper1->move(awayFromHome ? steps : -steps);
          Serial.printf("\n>> [REMOTE JOG AZ UNHOMED] Phat tuong doi %+ld buoc (%+.1f°)\n",
                        (long)(awayFromHome ? steps : -steps), delta);
        }
      }
    } else {
      if (homedEl) {
        float startTilt = getAxis2TiltSignedDeg();
        float targetTilt = clampVal(startTilt + delta, EL_MIN_SAFE_TILT_DEG, EL_MAX_SAFE_TILT_DEG);
        Serial.printf("\n>> [REMOTE JOG EL] Tilt tu %+.2f° -> %+.2f° (Nhay %+.1f°)\n",
                      startTilt, targetTilt, delta);
        stepPositionControl(2, targetTilt, EL_JOG_SPEED_HZ);
      } else if (stepper2) {
        // Quy uoc tiltSigned: +delta = nghieng sang phia sang (+60°, ve CTHT 2), -delta = nghieng chieu (-30°, ra xa CTHT 2)
        bool towardHome = (delta > 0.0f);
        if (towardHome && isHome2Triggered()) {
          stepper2->stopMove();
          Serial.println("\n>> [REMOTE JOG EL CHAN] Dang cham CTHT 2, chan quay ve Home!");
        } else {
          int32_t steps = (int32_t)lroundf(fabs(delta) * 735.0f * getPulsesPerCountEl());
          int32_t maxJogSteps = (int32_t)(7500.0f * getPulsesPerCountEl());
          if (steps > maxJogSteps) steps = maxJogSteps;
          m2MovingAwayFromHome = !towardHome;
          stepper2->setSpeedInHz(EL_JOG_SPEED_HZ);
          stepper2->setAcceleration(EL_TRACK_ACCEL_HZ_S);
          stepper2->move(towardHome ? -steps : steps);
          Serial.printf("\n>> [REMOTE JOG EL UNHOMED] Phat tuong doi %+ld buoc (%+.1f°)\n",
                        (long)(towardHome ? -steps : steps), delta);
        }
      }
    }
    requestTelemetryPrint();
  }

  if (remoteTestDirTrigger) {
    remoteTestDirTrigger = false;
    int ax = remoteTestDirAxis;
    int d = remoteTestDirDir;
    int32_t testSteps = (ax == 2) ? 3200 : 200;
    uint32_t testSpd  = (ax == 2) ? 4800 : 300;
    Serial.printf("\n>> [REMOTE TEST DIR] Truc %d, chieu %d (Phat %ld buoc toc "
                  "do %lu Hz)...\n",
                  ax, d, (long)testSteps, (unsigned long)testSpd);
    moveMotorSteps(ax, (d > 0) ? DIR_AWAY_HOME : DIR_TOWARD_HOME, testSteps, testSpd);
    requestTelemetryPrint();
  }

  if (remoteResetFaultTrigger) {
    remoteResetFaultTrigger = false;
    if (stepper1)
      stepper1->stopMove();
    if (stepper2)
      stepper2->stopMove();
    stateM1 = STATE_IDLE;
    stateM2 = STATE_IDLE;
    stallFaultM1 = false;
    stallFaultM2 = false;
    homingFault = false;
    m1StallRetryCount = 0;
    m1StallRetryPending = false;
    m2StallRetryCount = 0;
    m2StallRetryPending = false;
    if (systemFsmState == FSM_STATE_FAULT) {
      systemFsmState = FSM_STATE_IDLE;
    }
    Serial.println(
        "\n>> [REMOTE RESET FAULT] Da xoa toan bo co bao loi ket dong co!");
    requestTelemetryPrint();
  }

  if (remotePsoTrigger) {
    remotePsoTrigger = false;
    Serial.println("\n>> [REMOTE PSO] Chay toi uu hoa bay dan PSO...");
    runPsoOptimization();
    requestTelemetryPrint();
  }

  // XỬ LÝ LỆNH MÔ PHỎNG TIMELAPSE 1 NGÀY LIÊN TỤC (PSO + FUZZY-PID, CHỈ TRONG MANUAL)
  if (remoteTimelapseStopTrigger) {
    remoteTimelapseStopTrigger = false;
    remoteTimelapseStartTrigger = false;
    if (timelapseActive) {
      if (stepper1) stepper1->forceStop();
      if (stepper2) stepper2->forceStop();
      timelapseActive = false;
      timelapsePhase = TL_IDLE;
      tlWaypointDispatched = false;
      stateM1 = STATE_IDLE;
      stateM2 = STATE_IDLE;
      if (systemFsmState == FSM_STATE_TRACKING) systemFsmState = FSM_STATE_IDLE;
      telemetryDirty = true;
      requestTelemetryPrint();
      Serial.println("\n>> [TIMELAPSE ABORTED] Da huy mo phong Timelapse tuc thoi & dung 2 dong co!");
    }
  }

  if (remoteTimelapseStartTrigger) {
    remoteTimelapseStartTrigger = false;
    if (isEmergencyCoverActive || currentTrackSource != TRACK_SRC_OFF ||
        !homedAz || !homedEl || homingFault || stallFaultM1 || stallFaultM2) {
      Serial.printf("\n>> [TIMELAPSE BLOCKED] Khong du dieu kien (Emergency=%d, Src=%d, Homed=%d/%d, Fault=%d/%d/%d)\n",
                    isEmergencyCoverActive ? 1 : 0, (int)currentTrackSource,
                    homedAz ? 1 : 0, homedEl ? 1 : 0,
                    homingFault ? 1 : 0, stallFaultM1 ? 1 : 0, stallFaultM2 ? 1 : 0);
    } else {
      tlYear = remoteTimelapseYear;
      tlMonth = remoteTimelapseMonth;
      tlDay = remoteTimelapseDay;
      tlStepMin = remoteTimelapseStepMin;

      double lat = (double)ParamRegistry.get("PANEL_LATITUDE", 10.78816f);
      double lon = (double)ParamRegistry.get("PANEL_LONGITUDE", 106.66617f);
      double tz = (double)ParamRegistry.get("TIMEZONE_OFFSET", 7.0f);
      solar::SolarPosition noonPos =
          solar::SolarEphemeris::calculate(tlYear, tlMonth, tlDay, 12, 0, 0, tz, lat, lon);
      tlStartMin = clampVal((int)noonPos.tracking_start_min, 330, 480);
      tlEndMin = clampVal((int)noonPos.tracking_end_min, tlStartMin + 60, 1095);

      timelapseActive = true;
      timelapsePhase = TL_PSO_INIT;
      tlCurMin = tlStartMin;
      tlWaypointDispatched = false;
      tlArriveMs = 0;
      isTestSleepMode = false;
      isMaxAzimuthReached = false;
      if (systemFsmState == FSM_STATE_LIGHT_SLEEP ||
          systemFsmState == FSM_STATE_PREP_SLEEP ||
          systemFsmState == FSM_STATE_PARK) {
        systemFsmState = FSM_STATE_IDLE;
      }
      telemetryDirty = true;
      Serial.printf("\n>> [TIMELAPSE START] Ngay %02d/%02d/%04d | %02d:%02d -> %02d:%02d (buoc %dp) -> PSO + Fuzzy!\n",
                    tlDay, tlMonth, tlYear,
                    tlStartMin / 60, tlStartMin % 60,
                    tlEndMin / 60, tlEndMin % 60,
                    tlStepMin);
    }
  }

  if (timelapseActive) {
    if (isEmergencyCoverActive || currentTrackSource != TRACK_SRC_OFF ||
        stallFaultM1 || stallFaultM2 || homingFault || !homedAz || !homedEl) {
      if (stepper1) stepper1->forceStop();
      if (stepper2) stepper2->forceStop();
      timelapseActive = false;
      timelapsePhase = TL_IDLE;
      tlWaypointDispatched = false;
      stateM1 = STATE_IDLE;
      stateM2 = STATE_IDLE;
      telemetryDirty = true;
      Serial.println("\n>> [TIMELAPSE SAFETY STOP] Ngat mo phong do thay doi trang thai an toan!");
    } else if (timelapsePhase == TL_PSO_INIT) {
      systemFsmState = FSM_STATE_TRACKING;
      Serial.println(">> [TIMELAPSE 1/3] Dang chay PSO toi uu bo he so PID cho ngay mo phong...");
      runPsoOptimization();
      timelapsePhase = TL_TRACKING_DAY;
      tlWaypointDispatched = false;
      tlArriveMs = 0;
      telemetryDirty = true;
    } else if (timelapsePhase == TL_TRACKING_DAY) {
      systemFsmState = FSM_STATE_TRACKING;
      if (!tlWaypointDispatched) {
        float tAz = 0.0f, tEl = 0.0f, azS = 0.0f, elS = 0.0f, zenS = 0.0f;
        bool isDay = false;
        computeNoaaAxisFeedforwardForTime(
            tlYear, tlMonth, tlDay, tlCurMin / 60, tlCurMin % 60, 0,
            tAz, tEl, azS, elS, zenS, isDay);
        liveSunAzimuth = azS;
        liveSunElevation = elS;
        liveTargetPhi = tAz;
        liveTargetEpsilon = 90.0f - fabs(tEl);
        stepPositionControl(1, tAz, 0);
        stepPositionControl(2, tEl, 0);
        tlWaypointDispatched = true;
        tlArriveMs = 0;
        telemetryDirty = true;
      } else {
        bool m1Done = (!stepper1 || !stepper1->isRunning());
        bool m2Done = (!stepper2 || !stepper2->isRunning());
        if (m1Done && m2Done) {
          if (tlArriveMs == 0) {
            tlArriveMs = millis();
          } else if (millis() - tlArriveMs >= 120) {
            tlCurMin += tlStepMin;
            tlWaypointDispatched = false;
            tlArriveMs = 0;
            if (tlCurMin > tlEndMin) {
              timelapsePhase = TL_GOING_SLEEP;
              telemetryDirty = true;
              Serial.println(">> [TIMELAPSE 2/3 -> 3/3] Het ngay -> Dua ve tu the ngu an toan (Az=0°, Zenith=0°)!");
            }
          }
        }
      }
    } else if (timelapsePhase == TL_GOING_SLEEP) {
      systemFsmState = FSM_STATE_PREP_SLEEP;
      if (!tlWaypointDispatched) {
        liveTargetPhi = 0.0f;
        liveTargetEpsilon = 90.0f;
        stepPositionControl(1, 0.0f, 0);
        stepPositionControl(2, 0.0f, 0);
        tlWaypointDispatched = true;
        tlArriveMs = 0;
        telemetryDirty = true;
      } else {
        bool m1Done = (!stepper1 || !stepper1->isRunning());
        bool m2Done = (!stepper2 || !stepper2->isRunning());
        if (m1Done && m2Done) {
          if (tlArriveMs == 0) {
            tlArriveMs = millis();
          } else if (millis() - tlArriveMs >= 150) {
            timelapseActive = false;
            timelapsePhase = TL_IDLE;
            tlWaypointDispatched = false;
            stateM1 = STATE_IDLE;
            stateM2 = STATE_IDLE;
            systemFsmState = FSM_STATE_IDLE;
            telemetryDirty = true;
            requestTelemetryPrint();
            Serial.println("\n>> [TIMELAPSE COMPLETE] Da hoan tat mo phong 1 ngay & ve tu the ngu an toan!");
          }
        }
      }
    }
  }

  // XỬ LÝ LỆNH SLEEP / WAKE TỪ XA QUA FIREBASE
  if (remoteSleepTrigger) {
    remoteSleepTrigger = false;
    Serial.println(
        "\n>> [REMOTE SLEEP] Chuyen sang che do ngu dem giu WiFi...");
    enterNightSleepUntil4AM();
  }
  if (remoteWakeTrigger) {
    remoteWakeTrigger = false;
    Serial.println("\n>> [REMOTE WAKE] Danh thuc he thong don binh minh...");
    wakeUpAtDawn();
  }
  // XỬ LÝ LỆNH TEST SLEEP / TEST WAKE / RESUME REAL
  if (remoteTestSleepTrigger) {
    remoteTestSleepTrigger = false;
    executeTestSleepNow();
  }
  if (remoteTestWakeTrigger) {
    remoteTestWakeTrigger = false;
    executeTestWakeNow();
  }
  if (remoteResumeRealTrigger) {
    remoteResumeRealTrigger = false;
    executeResumeRealState();
  }
  // XỬ LÝ LỆNH BẬT/TẮT VÔ HIỆU HÓA CHẾ ĐỘ NGỦ ĐÊM TỪ WEB DASHBOARD
  if (remoteDisableSleepTrigger) {
    remoteDisableSleepTrigger = false;
    int curY = 0, curM = 0, curD = 0, curH = 12, curMin = 0, curS = 0;
    float curTemp = 25.0f;
    readDS3231(curY, curM, curD, curH, curMin, curS, curTemp);
    float tAz = 0.0f, tEl = 0.0f, azS = 0.0f, elS = 10.0f, zenS = 0.0f, ws = 0.0f;
    bool isDay = true;
    computeSolarTrackingTargets(tAz, tEl, azS, elS, zenS, ws, isDay);

    bool isCurrentlySleeping = isTestSleepMode ||
                               (systemFsmState == FSM_STATE_LIGHT_SLEEP) ||
                               (systemFsmState == FSM_STATE_PREP_SLEEP);
    bool isCurrentlyDark = (curH >= NIGHT_SLEEP_START_HOUR || curH < NIGHT_SLEEP_END_HOUR) ||
                           (!isDay || elS < 0.0f);

    if (isCurrentlySleeping || isCurrentlyDark) {
      // Nếu đang trời tối hoặc đang ngủ: về trạng thái giữ bước cuối cùng ở buổi chiều ngay lập tức
      moveToAfternoonHoldPosition();
    } else {
      // Nếu đang trời sáng: tiếp tục bám bình thường và khi tới 18h vẫn không ngủ
      isTestSleepMode = false;
      currentTrackSource = TRACK_SRC_HYBRID;
      autoOpticalTracking = true;
      systemFsmState = FSM_STATE_TRACKING;
      Serial.println(">> [NO-SLEEP ACTIVE] Troi dang sang -> Tiep tuc bam binh thuong, toi 18h se GIU BUOC KHONG NGU!");
    }
    requestTelemetryPrint();
  }
  if (remoteEnableSleepTrigger) {
    remoteEnableSleepTrigger = false;
    int curY = 0, curM = 0, curD = 0, curH = 12, curMin = 0, curS = 0;
    float curTemp = 25.0f;
    if (readDS3231(curY, curM, curD, curH, curMin, curS, curTemp)) {
      if (curH >= NIGHT_SLEEP_START_HOUR || curH < NIGHT_SLEEP_END_HOUR) {
        Serial.println(">> [SLEEP RE-ENABLED] Dang trong gio dem -> Kich hoat quy trinh ngu dem ngay!");
        enterNightSleepUntil4AM();
      }
    }
    requestTelemetryPrint();
  }

  // 0. TỰ ĐỘNG QUẢN LÝ NGỦ ĐÊM / THỨC DẬY (TỪ 18:00 TỐI ĐẾN 04:00 SÁNG) THEO
  // ĐỒNG HỒ RTC DS3231 (BỎ QUA KHI ĐANG Ở CHẾ ĐỘ TEST NGỦ HOẶC KHI ĐÃ BẬT VÔ HIỆU HÓA NGỦ)
#if !MANUAL_SERIAL_TEST_MODE
  static unsigned long lastNightCheckMs = 0;
  rtcWdtStage = 2;
  if (!otaInProgress && !isTestSleepMode && !isEmergencyCoverActive && (millis() - lastNightCheckMs >= 3000)) {
    lastNightCheckMs = millis();
    if (WiFi.status() == WL_CONNECTED) {
      if ((!ntpRtcSyncedOnce && (millis() - lastNtpSyncAttemptMs >= 15000UL)) ||
          (ntpRtcSyncedOnce && (millis() - lastNtpSyncAttemptMs >= 21600000UL))) {
        lastNtpSyncAttemptMs = millis();
        syncDs3231FromNtp(false);
      }
    }
    updateEsp2PowerBySchedule();
    if (!remoteManualOverride && !timelapseActive) {
      int curY = 0, curM = 0, curD = 0, curH = 0, curMin = 0, curS = 0;
      float curTemp = 0.0f;
      if (readDS3231(curY, curM, curD, curH, curMin, curS, curTemp)) {
        bool isNightWindow =
            (curH >= NIGHT_SLEEP_START_HOUR || curH < NIGHT_SLEEP_END_HOUR);

        if (isNightWindow) {
          // Trong khung giờ ngủ đêm (18:00 - 04:00)
          if (!disableNightSleep) {
            if (systemFsmState != FSM_STATE_LIGHT_SLEEP &&
                systemFsmState != FSM_STATE_PREP_SLEEP) {
              if (stateM1 == STATE_IDLE && stateM2 == STATE_IDLE &&
                  (millis() - lastSerialCharMs >= 15000)) {
                Serial.printf("\n>> [AUTO NIGHT] Da den gio ngu dem "
                              "(%02d:%02d:%02d). Kich hoat ngu dem giu WiFi!\n",
                              curH, curMin, curS);
                enterNightSleepUntil4AM();
              }
            }
          } else {
            // Khi đã bật Vô hiệu hóa ngủ đêm (disableNightSleep == true):
            // Tấm pin giữ nguyên vị trí cuối buổi chiều (isMaxAzimuthReached = true), tuyệt đối không ngủ!
            if (systemFsmState == FSM_STATE_LIGHT_SLEEP ||
                systemFsmState == FSM_STATE_PREP_SLEEP) {
              moveToAfternoonHoldPosition();
            } else {
              isMaxAzimuthReached = true;
              systemFsmState = FSM_STATE_TRACKING;
            }
          }
        } else {
          // Trong khung giờ ban ngày (04:00 - 19:00): Nếu hệ thống còn đang ở
          // trạng thái ngủ thì đánh thức
          if (systemFsmState == FSM_STATE_LIGHT_SLEEP ||
              systemFsmState == FSM_STATE_PREP_SLEEP) {
            Serial.printf(
                "\n>> [AUTO DAWN] Da den gio thuc day (%02d:%02d:%02d). Kich "
                "hoat danh thuc don binh minh!\n",
                curH, curMin, curS);
            wakeUpAtDawn();
          }
        }
      }
    }
  }
#endif

  // B. XỬ LÝ CÁC CHẾ ĐỘ TỰ ĐỘNG BÁM MẶT TRỜI (NOAA EPHEMERIS / SENSOR / HYBRID)
  static unsigned long lastOpticalLogTime = 0;
  static unsigned long lastSolarTrackTime = 0;
  static unsigned long lastSolarLogTime = 0;

  rtcWdtStage = 3;
  if (!isEmergencyCoverActive && systemFsmState != FSM_STATE_LIGHT_SLEEP &&
      (autoOpticalTracking || currentTrackSource != TRACK_SRC_OFF)) {
    if (currentTrackSource == TRACK_SRC_SENSOR ||
        currentTrackSource == TRACK_SRC_OFF) {
      if (millis() - lastOpticalTrackTime >= 100) { // Chu kỳ bám 100ms
        lastOpticalTrackTime = millis();
        OpticalData opt = getLatestOpticalData();

        if (opt.avg < OPTICAL_NIGHT_THRESHOLD) {
          // Quá tối, không quay lung tung
          if (millis() - lastOpticalLogTime >= 3000) {
            lastOpticalLogTime = millis();
            Serial.printf(">> [OPTICAL TRACKING] Troi toi (AVG=%d < %d) -> Tam "
                          "dung quay de tiet kiem nang luong.\n",
                          opt.avg, OPTICAL_NIGHT_THRESHOLD);
          }
          if (stepper1 && stepper1->isRunning())
            stepper1->stopMove();
          if (stepper2 && stepper2->isRunning())
            stepper2->stopMove();
        } else {
          // -----------------------------------------------------------------
          // 1. TRỤC AZIMUTH (M1): CHẠY LIÊN TỤC KHI LỆCH NHIỀU (>15%), NHÍCH
          // KHI GẦN ĐỀU (5%-15%), DỪNG KHI CÂN BẰNG (<=5%)
          // -----------------------------------------------------------------
          float absErrAz = fabs(opt.normDiffAz);
          if (absErrAz <= OPTICAL_NORM_DEADBAND) {
            // VÙNG CÂN BẰNG: Dừng êm
            if (stepper1 && stepper1->isRunning())
              stepper1->stopMove();
          } else if (absErrAz <= OPTICAL_FINE_THRESHOLD) {
            // VÙNG GẦN ĐỀU (5% .. 15%): NHÍCH TỪNG BƯỚC NHỎ ĐỂ HIỆU CHỈNH DẦN
            if (stepper1) {
              if (stepper1->isRunningContinuously()) {
                stepper1->stopMove(); // Nếu đang chạy liên tục thì hãm dừng
                                      // trước khi chuyển sang nhích
              } else if (!stepper1->isRunning()) {
                float ratioFineAz =
                    (absErrAz - OPTICAL_NORM_DEADBAND) /
                    (OPTICAL_FINE_THRESHOLD - OPTICAL_NORM_DEADBAND);
                uint32_t speedAz =
                    600 + (uint32_t)(ratioFineAz * 400); // 600 .. 1000 Hz
                int32_t stepsAz =
                    30 + (int32_t)(ratioFineAz *
                                   50); // 30 .. 80 bước (~0.14° .. 0.38°)

                stepper1->setSpeedInHz(speedAz);
                stepper1->setAcceleration(stepperAccel);

                if (opt.normDiffAz > 0) {
                  // Ánh sáng lệch trái -> Quay về phía Home (âm)
                  if (isHome1Triggered()) {
                    if (millis() - lastOpticalLogTime >= 2000) {
                      lastOpticalLogTime = millis();
                      Serial.println(">> [TRACKING M1] Anh sang huong ve Home "
                                     "nhung da CHAM CTHT 1 -> Khoa!");
                    }
                  } else {
                    stepper1->move(-stepsAz);
                  }
                } else {
                  // Ánh sáng lệch phải -> Quay ra xa Home (dương)
                  if (getAngleDeg1() >= CFG_I_AZ_MAX_SOFT_LIMIT_DEG) {
                    if (millis() - lastOpticalLogTime >= 2000) {
                      lastOpticalLogTime = millis();
                      Serial.printf(">> [TRACKING M1] Da CHAM GIOI HAN MEM Tay "
                                    "(%+.1f°) -> Khoa chieu quay ra xa!\n",
                                    CFG_I_AZ_MAX_SOFT_LIMIT_DEG);
                    }
                  } else {
                    stepper1->move(stepsAz);
                  }
                }
              }
            }
          } else {
            // VÙNG LỆCH HẲN 1 BÊN (> 15%): CHẠY LIÊN TỤC MƯỢT MÀ KHÔNG GIẬT
            if (stepper1) {
              float ratioContAz = (absErrAz - OPTICAL_FINE_THRESHOLD) /
                                  (1.0f - OPTICAL_FINE_THRESHOLD);
              if (ratioContAz > 1.0f)
                ratioContAz = 1.0f;
              uint32_t speedAz =
                  1200 + (uint32_t)(ratioContAz *
                                    3300); // 1200 .. 4500 Hz tỉ lệ theo độ lệch

              stepper1->setSpeedInHz(speedAz);
              stepper1->setAcceleration(stepperAccel);

              if (opt.normDiffAz > 0) {
                // Ánh sáng lệch trái -> Chạy liên tục về phía Home
                // (runBackward)
                if (isHome1Triggered()) {
                  if (stepper1->isRunning())
                    stepper1->stopMove();
                  if (millis() - lastOpticalLogTime >= 2000) {
                    lastOpticalLogTime = millis();
                    Serial.println(">> [TRACKING M1] Anh sang huong ve Home "
                                   "nhung da CHAM CTHT 1 -> Khoa!");
                  }
                } else {
                  if (stepper1->isRunning() &&
                      (stepper1->rampState() & RAMP_DIRECTION_COUNT_DOWN)) {
                    stepper1->applySpeedAcceleration(); // Cập nhật tốc độ mượt
                                                        // mà không khựng lại
                  } else {
                    stepper1->runBackward(); // Bắt đầu chạy liên tục êm ái
                  }
                }
              } else {
                // Ánh sáng lệch phải -> Chạy liên tục ra xa Home (runForward)
                if (getAngleDeg1() >= CFG_I_AZ_MAX_SOFT_LIMIT_DEG) {
                  if (stepper1->isRunning())
                    stepper1->stopMove();
                  if (millis() - lastOpticalLogTime >= 2000) {
                    lastOpticalLogTime = millis();
                    Serial.printf(">> [TRACKING M1] Da CHAM GIOI HAN MEM Tay "
                                  "(%+.1f°) -> Khoa chieu quay ra xa!\n",
                                  CFG_I_AZ_MAX_SOFT_LIMIT_DEG);
                  }
                } else {
                  if (stepper1->isRunning() &&
                      (stepper1->rampState() & RAMP_DIRECTION_COUNT_UP)) {
                    stepper1->applySpeedAcceleration(); // Cập nhật tốc độ mượt
                                                        // mà không khựng lại
                  } else {
                    stepper1->runForward(); // Bắt đầu chạy liên tục êm ái
                  }
                }
              }
            }
          }

          // -----------------------------------------------------------------
          // 2. TRỤC ELEVATION (M2): CHẠY LIÊN TỤC KHI LỆCH NHIỀU (>15%), NHÍCH
          // KHI GẦN ĐỀU (5%-15%), DỪNG KHI CÂN BẰNG (<=5%) - ĐỒNG THỜI
          // -----------------------------------------------------------------
          float absErrEl = fabs(opt.normDiffEl);
          if (absErrEl <= OPTICAL_NORM_DEADBAND) {
            // VÙNG CÂN BẰNG: Dừng êm
            if (stepper2 && stepper2->isRunning())
              stepper2->stopMove();
          } else if (absErrEl <= OPTICAL_FINE_THRESHOLD) {
            // VÙNG GẦN ĐỀU (5% .. 15%): NHÍCH TỪNG BƯỚC NHỎ ĐỂ HIỆU CHỈNH DẦN
            if (stepper2) {
              if (stepper2->isRunningContinuously()) {
                stepper2->stopMove(); // Nếu đang chạy liên tục thì hãm dừng
                                      // trước khi chuyển sang nhích
              } else if (!stepper2->isRunning()) {
                float ratioFineEl =
                    (absErrEl - OPTICAL_NORM_DEADBAND) /
                    (OPTICAL_FINE_THRESHOLD - OPTICAL_NORM_DEADBAND);
                uint32_t speedEl =
                    9600 + (uint32_t)(ratioFineEl * 6400); // 9.6 .. 16 kHz (25600 pulses/rev)
                int32_t stepsEl =
                    480 + (int32_t)(ratioFineEl *
                                   640); // 480 .. 1120 bước

                stepper2->setSpeedInHz(speedEl);
                stepper2->setAcceleration(EL_TRACK_ACCEL_HZ_S);

                if (opt.normDiffEl > 0) {
                  // Ánh sáng lệch trên (Top > Bot) -> Ngửa lên về phía Home
                  // (xung âm, tăng Epsilon)
                  if (isHome2Triggered() ||
                      getElevationEpsilon() >= CFG_J_EL_MAX_SOFT_LIMIT_DEG) {
                    if (millis() - lastOpticalLogTime >= 2000) {
                      lastOpticalLogTime = millis();
                      Serial.printf(">> [TRACKING M2] Da CHAM GIOI HAN MEM "
                                    "Ngua (%+.1f°) hoac CTHT 2 -> Khoa!\n",
                                    CFG_J_EL_MAX_SOFT_LIMIT_DEG);
                    }
                  } else {
                    stepper2->move(-stepsEl);
                  }
                } else {
                  // Ánh sáng lệch dưới (Bot > Top) -> Hạ thấp ra xa Home (xung
                  // dương, giảm Epsilon)
                  if (getElevationEpsilon() <= CFG_L_EL_MIN_SOFT_LIMIT_DEG) {
                    if (millis() - lastOpticalLogTime >= 2000) {
                      lastOpticalLogTime = millis();
                      Serial.printf(
                          ">> [TRACKING M2] Da CHAM GIOI HAN MEM Ha Thap "
                          "(%+.1f° - Chong can khung Z) -> Khoa!\n",
                          CFG_L_EL_MIN_SOFT_LIMIT_DEG);
                    }
                  } else {
                    stepper2->move(stepsEl);
                  }
                }
              }
            }
          } else {
            // VÙNG LỆCH HẲN 1 BÊN (> 15%): CHẠY LIÊN TỤC MƯỢT MÀ KHÔNG GIẬT
            if (stepper2) {
              float ratioContEl = (absErrEl - OPTICAL_FINE_THRESHOLD) /
                                  (1.0f - OPTICAL_FINE_THRESHOLD);
              if (ratioContEl > 1.0f)
                ratioContEl = 1.0f;
              uint32_t speedEl =
                  16000 + (uint32_t)(ratioContEl *
                                    32000); // 16 .. 48 kHz tỉ lệ theo độ lệch

              stepper2->setSpeedInHz(speedEl);
              stepper2->setAcceleration(EL_TRACK_ACCEL_HZ_S);

              if (opt.normDiffEl > 0) {
                // Ánh sáng lệch trên (Top > Bot) -> Chạy liên tục ngửa lên về
                // Home (runBackward, tăng Epsilon)
                if (isHome2Triggered() ||
                    getElevationEpsilon() >= CFG_J_EL_MAX_SOFT_LIMIT_DEG) {
                  if (stepper2->isRunning())
                    stepper2->stopMove();
                  if (millis() - lastOpticalLogTime >= 2000) {
                    lastOpticalLogTime = millis();
                    Serial.printf(">> [TRACKING M2] Da CHAM GIOI HAN MEM Ngua "
                                  "(%+.1f°) hoac CTHT 2 -> Khoa!\n",
                                  CFG_J_EL_MAX_SOFT_LIMIT_DEG);
                  }
                } else {
                  if (stepper2->isRunning() &&
                      (stepper2->rampState() & RAMP_DIRECTION_COUNT_DOWN)) {
                    stepper2->applySpeedAcceleration(); // Cập nhật tốc độ mượt
                                                        // mà không khựng lại
                  } else {
                    stepper2
                        ->runBackward(); // Bắt đầu chạy liên tục ngửa lên êm ái
                  }
                }
              } else {
                // Ánh sáng lệch dưới (Bot > Top) -> Chạy liên tục hạ thấp ra xa
                // Home (runForward, giảm Epsilon)
                if (getElevationEpsilon() <= CFG_L_EL_MIN_SOFT_LIMIT_DEG) {
                  if (stepper2->isRunning())
                    stepper2->stopMove();
                  if (millis() - lastOpticalLogTime >= 2000) {
                    lastOpticalLogTime = millis();
                    Serial.printf(
                        ">> [TRACKING M2] Da CHAM GIOI HAN MEM Ha Thap (%+.1f° "
                        "- Chong can khung Z) -> Khoa!\n",
                        CFG_L_EL_MIN_SOFT_LIMIT_DEG);
                  }
                } else {
                  if (stepper2->isRunning() &&
                      (stepper2->rampState() & RAMP_DIRECTION_COUNT_UP)) {
                    stepper2->applySpeedAcceleration(); // Cập nhật tốc độ mượt
                                                        // mà không khựng lại
                  } else {
                    stepper2
                        ->runForward(); // Bắt đầu chạy liên tục hạ thấp êm ái
                  }
                }
              }
            }
          }

          // In telemetry tracking định kỳ mỗi 800ms
          if (millis() - lastOpticalLogTime >= 800) {
            lastOpticalLogTime = millis();
            const char *m1Status =
                (absErrAz <= OPTICAL_NORM_DEADBAND)
                    ? "CAN BANG"
                    : (absErrAz <= OPTICAL_FINE_THRESHOLD ? "NHICH"
                                                          : "LIEN TUC");
            const char *m2Status =
                (absErrEl <= OPTICAL_NORM_DEADBAND)
                    ? "CAN BANG"
                    : (absErrEl <= OPTICAL_FINE_THRESHOLD ? "NHICH"
                                                          : "LIEN TUC");
            Serial.printf(">> [PROPORTIONAL TRACK] dAZ=%+5.1f%% [%s] | "
                          "dEL=%+5.1f%% [%s] | Goc: Az=%+.1f°, El=%+.1f°\n",
                          opt.normDiffAz * 100.0f, m1Status,
                          opt.normDiffEl * 100.0f, m2Status, getAngleDeg1(),
                          getElevationEpsilon());
          }
        }
      }
    } else if (currentTrackSource == TRACK_SRC_EPHEMERIS ||
               currentTrackSource == TRACK_SRC_HYBRID) {
      // -------------------------------------------------------------------------
      // BÁM MẶT TRỜI HYBRID (NOAA + TEMT6000): ĐIỀU CHỈNH ỔN ĐỊNH -> GIỮ BƯỚC
      // 15P -> ĐẠT MAX THÌ GIỮ ĐẾN 19:00
      // -------------------------------------------------------------------------
      float maxAzLimit = CFG_I_AZ_MAX_SOFT_LIMIT_DEG;
      float deadbandDeg = ParamRegistry.get("POS_PID_DEADBAND_DEG", 0.45f);
      float safeMaxAz = maxAzLimit - 0.2f;

      // 1. TRƯỜNG HỢP ĐÃ ĐẠT GÓC MAX (Buổi chiều sau khi quay hết hành trình
      // cho phép): Giữ nguyên vị trí đó, không quay nhấp nháy, đứng im giữ bước
      // đến 22:00
      if (isMaxAzimuthReached) {
        if (stepper1 && stepper1->isRunning())
          stepper1->stopMove();
        if (stepper2 && stepper2->isRunning())
          stepper2->stopMove();
        systemFsmState = FSM_STATE_TRACKING;

        static unsigned long lastMaxHoldLogMs = 0;
        if (millis() - lastMaxHoldLogMs >= 30000) {
          lastMaxHoldLogMs = millis();
          Serial.printf(
              ">> [MAX ANGLE HOLD] Gian pin dang GIU BUOC tai goc toi da "
              "(Phi=%+.1f° / Max=%+.1f°). Khoa goc dung im den 22:00 toi!\n",
              getAngleDeg1(), maxAzLimit);
        }
      }
      // 2. TRƯỜNG HỢP ĐANG TRONG THỜI GIAN GIỮ BƯỚC 15 PHÚT (HOLD 15 MIN):
      else if (trackCyclePhase == TRACK_CYCLE_HOLD) {
        if (stepper1 && stepper1->isRunning())
          stepper1->stopMove();
        if (stepper2 && stepper2->isRunning())
          stepper2->stopMove();
        systemFsmState = FSM_STATE_TRACKING;

        unsigned long holdDuration =
            (unsigned long)ParamRegistry.get("TRACK_INTERVAL_MS", 900000.0f);
        if (holdDuration < 60000UL)
          holdDuration =
              900000UL; // Bao ve: Luon giu buoc toi thieu 15 phut (900,000 ms)
        unsigned long elapsedHold = millis() - trackHoldStartTimeMs;

        // Giám sát gió / ngoại lực làm lệch góc trong khi ngắt dòng giữ ENA lúc nghỉ 15 phút:
        // - Trục 1: Đọc độ lệch tương đối của Encoder 1 (so với mốc lúc mới vào nghỉ 15p) để không bị ảnh hưởng khi đai chùn lúc chạy.
        // - Trục 2: Đọc góc nghiêng thực tế từ Encoder 2.
        static unsigned long lastWindCheckMs = 0;
        bool windRecoveryTriggered = false;
        auto applyAzWindComp = [&](int32_t windCnt, float windDeg) {
          if (homedAz && holdHwEnc1Valid && stepper1 && fabs(windDeg) >= 0.45f) {
            float ppcAz = getPulsesPerCount();
            float dpcAz = getDegPerCount();
            float safeMax = CFG_I_AZ_MAX_SOFT_LIMIT_DEG - 0.2f;
            int32_t maxSteps1 = (int32_t)((safeMax / dpcAz) * ppcAz);
            int32_t curSteps1 = stepper1->getCurrentPosition();
            int32_t newSteps1 = curSteps1 + (int32_t)lroundf((float)windCnt * ppcAz);
            if (newSteps1 < 0) newSteps1 = 0;
            if (newSteps1 > maxSteps1) newSteps1 = maxSteps1;
            stepper1->forceStopAndNewPosition(newSteps1);
            updateHardwareEncoders();
            Serial.printf(">> [ENC1 HOLD COMP] Cap nhat lech gio Truc 1: %+ld cnt (%+.2f°) -> Stepper1 %ld -> %ld buoc\n",
                          (long)windCnt, windDeg, (long)curSteps1, (long)newSteps1);
          }
        };

        if (millis() - lastWindCheckMs >= 250) {
          lastWindCheckMs = millis();
          float windRecoverDeg = ParamRegistry.get("WIND_DRIFT_RECOVER_DEG", 2.0f);
          int32_t azWindCounts = (homedAz && holdHwEnc1Valid) ? (getHwEncoderCount1() - holdHwEnc1Baseline) : 0;
          float azWindDeg = (float)azWindCounts * getDegPerCount();
          lastAzWindCounts = azWindCounts;
          lastAzWindDeg = azWindDeg;

          float driftAz = fabs(azWindDeg);
          float driftEl = homedEl ? fabs(getAxis2TiltSignedDeg() - holdTargetElTiltDeg) : 0.0f;
          if (windRecoverDeg > 0.0f && (driftAz >= windRecoverDeg || driftEl >= windRecoverDeg)) {
            if (holdDriftDetectStartMs == 0) {
              holdDriftDetectStartMs = millis();
            } else if (millis() - holdDriftDetectStartMs >= 1500UL) {
              holdDriftDetectStartMs = 0;
              applyAzWindComp(azWindCounts, azWindDeg);
              holdHwEnc1Valid = false;
              lastAzWindCounts = 0;
              lastAzWindDeg = 0.0f;
              trackCyclePhase = TRACK_CYCLE_ADJUSTING;
              windRecoveryTriggered = true;
              Serial.printf(
                  "\n>> [WIND / DISTURBANCE RECOVERY] Phat hien gio/ngoai luc lam lech goc trong luc nghi 15p "
                  "(dAz=%+.2f°, dEl=%+.2f° >= %.1f°) -> Tu dong phuc hoi ve vi tri chuan!\n",
                  azWindDeg,
                  homedEl ? (getAxis2TiltSignedDeg() - holdTargetElTiltDeg) : 0.0f,
                  windRecoverDeg);
              requestTelemetryPrint();
            }
          } else {
            holdDriftDetectStartMs = 0;
          }
        }

        if (!windRecoveryTriggered) {
          if (elapsedHold >= holdDuration) {
            // Hết 15 phút giữ bước -> Bù sai lệch (nếu có 0.45°..1.99° trên Trục 1) rồi kích hoạt chu kỳ điều chỉnh mới
            int32_t endWindCounts = (homedAz && holdHwEnc1Valid) ? (getHwEncoderCount1() - holdHwEnc1Baseline) : 0;
            float endWindDeg = (float)endWindCounts * getDegPerCount();
            applyAzWindComp(endWindCounts, endWindDeg);
            holdHwEnc1Valid = false;
            lastAzWindCounts = 0;
            lastAzWindDeg = 0.0f;
            holdDriftDetectStartMs = 0;
            trackCyclePhase = TRACK_CYCLE_ADJUSTING;
            Serial.println("\n>> [TRACK 15-MIN CYCLE] Da het 15 phut dung im! "
                           "Bat dau chu ky tinh toan NOAA + Fuzzy-PID (PSO cached) va "
                           "dieu chinh vi tri moi...");
            if (!psoHasConverged) {
              runPsoOptimization();
            }
          } else {
            static unsigned long lastHoldLogMs = 0;
            if (millis() - lastHoldLogMs >=
                15000) { // Mỗi 15 giây thông báo 1 lần
              lastHoldLogMs = millis();
              unsigned long remainSec = (holdDuration - elapsedHold) / 1000UL;
              Serial.printf(
                  ">> [HOLD 15-MIN] Dang giu buoc on dinh: Az=%+.1f°, El=%+.1f° "
                  "| Chu ky quay tiep theo sau: %02lu:%02lu\n",
                  getAngleDeg1(), getElevationEpsilon(), remainSec / 60,
                  remainSec % 60);
            }
          }
        }
      }
      // 3. TRƯỜNG HỢP ĐANG ĐIỀU CHỈNH VỊ TRÍ THEO NOAA + TEMT6000:
      else {
        static unsigned long lastSolarCalcTime = 0;
        if (millis() - lastSolarCalcTime >= 500) {
          lastSolarCalcTime = millis();

          float targetAz = 0.0f, targetEl = 0.0f;
          float azSun = 0.0f, elSun = 0.0f, zenSun = 0.0f, ws = 0.0f;
          bool isDaylight = false;

          if (computeSolarTrackingTargets(targetAz, targetEl, azSun, elSun,
                                          zenSun, ws, isDaylight)) {
            if (!isDaylight || elSun < 0.0f) {
              // Khi mặt trời dưới chân trời / ban đêm:
              int curY = 0, curM = 0, curD = 0, curH = 0, curMin = 0, curS = 0;
              float curT = 0.0f;
              readDS3231(curY, curM, curD, curH, curMin, curS, curT);

              if (curH >= 16) {
                // Chiều tối sau hoàng hôn (~17:30): GIỮ NGUYÊN VỊ TRÍ CUỐI NGÀY
                // ĐỨNG IM GIỮ BƯỚC ĐẾN GIỜ NGỦ ĐÊM!
                if (stepper1 && stepper1->isRunning())
                  stepper1->stopMove();
                if (stepper2 && stepper2->isRunning())
                  stepper2->stopMove();
                isMaxAzimuthReached = true;
                static unsigned long lastSunsetLogMs = 0;
                if (millis() - lastSunsetLogMs >= 30000) {
                  lastSunsetLogMs = millis();
                  Serial.printf("\n>> [SUNSET HOLD] Mat troi da lan (El=%+.1f° "
                                "< 0°). Gian pin DUNG IM GIU BUOC tai vi tri "
                                "chieu den %02d:00 toi!\n",
                                elSun, NIGHT_SLEEP_START_HOUR);
                }
              } else {
                // Buổi sáng sớm trước bình minh (04:00 - 05:45):
                // Tự đưa Trục 1 về góc phương vị Đông và gập Trục 2 về góc đón bình minh tối đa theo NOAA (targetEl)
                isMaxAzimuthReached = false;
                systemFsmState = FSM_STATE_DAWN_POLL;
                if (fabs(targetAz - getAngleDeg1()) > 0.5f) {
                  stepPositionControl(1, targetAz, autoSpeedHz);
                }
                if (fabs(targetEl - getAxis2TiltSignedDeg()) > 0.5f) {
                  stepPositionControl(2, targetEl, EL_TRACK_BASE_SPEED_HZ);
                }
                static unsigned long lastDawnLogMs = 0;
                if (millis() - lastDawnLogMs >= 30000) {
                  lastDawnLogMs = millis();
                  Serial.printf("\n>> [DAWN WAIT] Sang som truoc binh minh "
                                "(Gio: %02d:%02d, El=%+.1f°). Gian pin san sang "
                                "tai goc don nang NOAA (Az=%+.1f°, Eps=%.1f°)!\n",
                                curH, curMin, elSun, targetAz, 90.0f - fabs(targetEl));
                }
              }
            } else {
              // Ban ngày (elSun >= 0.0f): Xóa cờ max hold và tiến hành bám
              isMaxAzimuthReached = false;
              systemFsmState = FSM_STATE_TRACKING;

              // Kiểm tra giới hạn mềm cận trên Azimuth
              bool azHitMax = false;
              if (targetAz >= safeMaxAz) {
                targetAz = safeMaxAz;
                if (getAngleDeg1() >= safeMaxAz - deadbandDeg) {
                  azHitMax = true;
                }
              }

              // Phát lệnh điều khiển vị trí
              if (!m1StallRetryPending) {
                stepPositionControl(1, targetAz, (m1StallRetryCount > 0) ? AZ_STALL_RETRY_SPEED_HZ : 0);
              }
              if (!m2StallRetryPending) {
                stepPositionControl(2, targetEl, (m2StallRetryCount > 0) ? EL_STALL_RETRY_SPEED_HZ : 0);
              }

              // Nếu đã chạm góc max thì Trục 1 xem như đã hoàn thành
              if (azHitMax) {
                if (stepper1 && stepper1->isRunning())
                  stepper1->stopMove();
              }

              bool motorsStopped = (!stepper1 || !stepper1->isRunning()) &&
                                   (!stepper2 || !stepper2->isRunning());

              float curTilt2 = getAxis2TiltSignedDeg();
              bool elHitMin = (targetEl <= EL_MIN_SAFE_TILT_DEG + 0.3f) &&
                              (curTilt2 <= EL_MIN_SAFE_TILT_DEG + deadbandDeg);
              bool elHitMax = (targetEl >= EL_MAX_SAFE_TILT_DEG - 0.3f) &&
                              (curTilt2 >= EL_MAX_SAFE_TILT_DEG - deadbandDeg);

              bool m1Reached = (fabs(targetAz - getAngleDeg1()) <= deadbandDeg) || azHitMax;
              bool m2Reached = (fabs(targetEl - curTilt2) <= deadbandDeg) || elHitMin || elHitMax;

              // ĐÁNH GIÁ ĐIỀU KIỆN ỔN ĐỊNH CÂN BẰNG:
              if (m1Reached && m2Reached && motorsStopped && !m1StallRetryPending && !m2StallRetryPending) {
                if (azSun > 180.0f && getAngleDeg1() >= 45.0f) {
                  lastAfternoonPhi = getAngleDeg1();
                  lastAfternoonEps = getAxis2TiltSignedDeg();
                  prefs.putFloat("aft_phi", lastAfternoonPhi);
                  prefs.putFloat("aft_eps", lastAfternoonEps);
                }
                if (azHitMax && azSun > 180.0f && elSun < 15.0f) {
                  isMaxAzimuthReached = true;
                  Serial.printf("\n>> [MAX ANGLE REACHED] Gian pin da dat goc "
                                "toi da cho phep cuoi chieu (Phi=%+.1f° >= %+.1f°). DUNG "
                                "IM GIU BUOC DEN %02d:00!\n",
                                getAngleDeg1(), maxAzLimit, NIGHT_SLEEP_START_HOUR);
                } else {
                  trackCyclePhase = TRACK_CYCLE_HOLD;
                  trackHoldStartTimeMs = millis();
                  holdTargetAzDeg = clampVal(targetAz, 0.0f, safeMaxAz);
                  holdTargetElTiltDeg = clampVal(targetEl, EL_MIN_SAFE_TILT_DEG, EL_MAX_SAFE_TILT_DEG);
                  holdDriftDetectStartMs = 0;
                  holdHwEnc1Baseline = getHwEncoderCount1();
                  holdHwEnc1Valid = true;
                  lastAzWindCounts = 0;
                  lastAzWindDeg = 0.0f;
                  Serial.printf(
                      "\n>> [TRACK STEADY] Da can bang on dinh tai Az=%+.1f°, "
                      "El=%+.1f°! DUNG IM GIU BUOC trong 15 phut...\n",
                      getAngleDeg1(), getElevationEpsilon());
                }
              } else {
                if (millis() - lastSolarLogTime >= 1500) {
                  lastSolarLogTime = millis();
                  Serial.printf(
                      ">> [%s TRACK] Sun: Az=%+5.1f°, El=%+5.1f° | Tgt: "
                      "Az=%+5.1f°, Tilt=%+5.1f° | Act: Az=%+5.1f°, Tilt=%+5.1f° (Eps=%+5.1f°) | "
                      "Err: dAz=%+5.2f°, dTilt=%+5.2f° (ws=%.2f)\n",
                      (currentTrackSource == TRACK_SRC_HYBRID) ? "HYBRID"
                                                               : "EPHEMERIS",
                      azSun, elSun, targetAz, targetEl, getAngleDeg1(),
                      curTilt2, getElevationEpsilon(), targetAz - getAngleDeg1(),
                      targetEl - curTilt2, ws);
                }
              }
            }
          }
        }
      }
    }
  }

  // C. GIÁM SÁT AN TOÀN VÀ CÔNG TẮC HÀNH TRÌNH HOME & GIỚI HẠN MỀM CHO M1 & M2
  // (NON-BLOCKING)
  if (stepper1) {
    if (isHome1Triggered()) {
      if (stateM1 != STATE_AUTO_HOMING) {
        // Khóa liên động phần cứng: Chỉ phanh khẩn cấp nếu motor đang quay VỀ phía Home 1 (giảm phi về 0.0°)
        // Khi motor đang quay RA XA Home (tăng góc phi >= currentPos hoặc rampState COUNT_UP), TUYỆT ĐỐI KHÔNG PHANH!
        bool movingTowardHome1 = (stateM1 == STATE_MANUAL_TOWARD_HOME) ||
                                 (!m1MovingAwayFromHome && stateM1 != STATE_MANUAL_AWAY_HOME &&
                                  ((stepper1->rampState() & RAMP_DIRECTION_MASK) == RAMP_DIRECTION_COUNT_DOWN));
        if (stepper1->isRunning() && movingTowardHome1 && getAngleDeg1() <= 20.0f) {
          stepper1->forceStopAndNewPosition(0);
          resetEncoder1(0);
          stateM1 = STATE_IDLE;
          Serial.println("\n>> [HOME TRIGGER TRUC 1] Dang quay ve Home (<=20°) va cham CTHT 1 -> DUNG KHAN CAP & SET GOC 0.0°!");
        }
      }
    }
    // Giám sát giới hạn mềm cận trên trục 1 (phi >= CFG_I_AZ_MAX_SOFT_LIMIT_DEG)
    if (getAngleDeg1() >= CFG_I_AZ_MAX_SOFT_LIMIT_DEG) {
      if (stepper1->isRunning()) {
        stepper1->forceStop();
        stateM1 = STATE_IDLE;
        Serial.printf("\n>> [GIOI HAN MEM TRUC 1] Phi = %+.1f° >= %+.1f° -> DUNG KHAN CAP CHONG QUA GOC!\n",
                      getAngleDeg1(), CFG_I_AZ_MAX_SOFT_LIMIT_DEG);
      }
    }
    // Giám sát góc âm trục 1 (phi < -0.5°)
    if (getAngleDeg1() <= -0.5f) {
      if (stepper1->isRunning()) {
        stepper1->forceStopAndNewPosition(0);
        resetEncoder1(0);
        stateM1 = STATE_IDLE;
        Serial.printf("\n>> [GIOI HAN MEM AM TRUC 1] Phi = %+.1f° < 0° -> DUNG KHAN CAP & RESET 0.0°!\n",
                      getAngleDeg1());
      }
    }
    if (stateM1 != STATE_IDLE && stateM1 != STATE_AUTO_HOMING &&
        stateM1 != STATE_AUTO_SEEK_DEFAULT) {
      if (!stepper1->isRunning())
        stateM1 = STATE_IDLE;
    }
  }

  if (stepper2) {
    if (isHome2Triggered()) {
      if (stateM2 != STATE_AUTO_HOMING) {
        // Khóa liên động phần cứng: Chỉ phanh nếu motor đang ngửa VỀ phía Home 2 (tăng Epsilon về 90.0°)
        // Khi motor đang hạ RA XA Home (giảm Epsilon, targetPos <= currentPos), TUYỆT ĐỐI KHÔNG PHANH!
        bool movingTowardHome2 = (stateM2 == STATE_MANUAL_TOWARD_HOME) ||
                                 (!m2MovingAwayFromHome && stateM2 != STATE_MANUAL_AWAY_HOME &&
                                  ((stepper2->rampState() & RAMP_DIRECTION_MASK) == RAMP_DIRECTION_COUNT_DOWN));
        if (stepper2->isRunning() && movingTowardHome2) {
          stepper2->forceStopAndNewPosition(0);
          resetEncoder2(0);
          stateM2 = STATE_IDLE;
          Serial.println("\n>> [HOME TRIGGER TRUC 2] Dang ngua ve Home va cham CTHT 2 -> DUNG KHAN CAP & SET EPSILON = 90.0°!");
        }
      }
    }
#if !MANUAL_SERIAL_TEST_MODE
    // Giám sát giới hạn mềm cuối hành trình vít me Trục 2 (Cnt >= 66174 + 300 lề an toàn)
    if (abs(getEncoderCount2()) >= EL_SCREW_MAX_COUNTS + 300 && stateM2 != STATE_MANUAL_TOWARD_HOME) {
      if (stepper2->isRunning() && ((stepper2->rampState() & RAMP_DIRECTION_MASK) == RAMP_DIRECTION_COUNT_UP)) {
        stepper2->forceStop();
        stateM2 = STATE_IDLE;
        Serial.printf("\n>> [GIOI HAN MEM VIT ME TRUC 2] Cnt = %ld >= %ld -> DUNG KHAN CAP CHONG HET REN!\n",
                      (long)getEncoderCount2(), (long)(EL_SCREW_MAX_COUNTS + 300));
      }
    }
#endif
    if (stateM2 != STATE_IDLE && stateM2 != STATE_AUTO_HOMING &&
        stateM2 != STATE_AUTO_SEEK_DEFAULT) {
      if (!stepper2->isRunning())
        stateM2 = STATE_IDLE;
    }
  }

  // C. IN DINH KY 200ms MUC LOGIC THO & SO SANH SONG SONG PCNT (HW) VS LOOKUP
  // TABLE (SW)
  static unsigned long lastRawStreamMs = 0;
  if (rawEncStream && (millis() - lastRawStreamMs >= 200)) {
    lastRawStreamMs = millis();
    int32_t hwCnt1 = getEncoderCount1();
    int32_t hwCnt2 = getEncoderCount2();
    bool match1 = (hwCnt1 == swEncoderCount1);
    bool match2 = (hwCnt2 == swEncoderCount2);

    Serial.printf("[ENC1-AZ] A(G%2d): %d (eA:%5lu) | B(G%2d): %d (eB:%5lu) | "
                  "HW:%6ld | SW:%6ld | %s\n",
                  M1_ENC_A_PIN, digitalRead(M1_ENC_A_PIN),
                  (unsigned long)rawEdges1A, M1_ENC_B_PIN,
                  digitalRead(M1_ENC_B_PIN), (unsigned long)rawEdges1B,
                  (long)hwCnt1, (long)swEncoderCount1,
                  match1 ? "MATCH (OK)" : "MISMATCH (!)");
    Serial.printf("[ENC2-EL] A(G%2d): %d (eA:%5lu) | B(G%2d): %d (eB:%5lu) | "
                  "HW:%6ld | SW:%6ld | %s\n",
                  M2_ENC_A_PIN, digitalRead(M2_ENC_A_PIN),
                  (unsigned long)rawEdges2A, M2_ENC_B_PIN,
                  digitalRead(M2_ENC_B_PIN), (unsigned long)rawEdges2B,
                  (long)hwCnt2, (long)swEncoderCount2,
                  match2 ? "MATCH (OK)" : "MISMATCH (!)");
  }

  rtcWdtStage = 5;
  vTaskDelay(pdMS_TO_TICKS(2)); // Nhường CPU 2ms mỗi vòng để TelemetryTask (Priority 0 trên Core 1) luôn được lập lịch đều đặn
}
