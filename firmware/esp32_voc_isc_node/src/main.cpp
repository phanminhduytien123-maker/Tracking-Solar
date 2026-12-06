// =========================================================================
// FIRMWARE ESP32-S3 #2 (NODE ĐỘC LẬP ĐO VOC, ISC & ĐIỀU KHIỂN ĐÈN 12V BAN ĐÊM)
// =========================================================================
// Sơ đồ chân (Pinout) chuẩn cho ESP32-S3 N16R8 (#2):
//   - GPIO 4  (ADC1_CH3) : FZ0430 #1 -> Đo áp hở mạch Voc Tấm Xoay (Tracker)
//   - GPIO 5  (ADC1_CH4) : ACS712 #1 -> Đo dòng ngắn mạch Isc Tấm Xoay (qua cầu 10k/20k)
//   - GPIO 6  (ADC1_CH5) : FZ0430 #2 -> Đo áp hở mạch Voc Tấm Cố Định (Static)
//   - GPIO 7  (ADC1_CH6) : ACS712 #2 -> Đo dòng ngắn mạch Isc Tấm Cố Định (Static - qua cầu 10k/20k)
//   - GPIO 8  (ADC1_CH7) : FZ0430 #3 (nguyên bản 5:1) -> Đo điện áp ắc quy 12V trực tiếp
//   - GPIO 14 (kèm G40)  : Relay A + Relay C (Ngắt tải Sạc Tấm Xoay & Cố Định)
//   - GPIO 41 (kèm G39)  : Relay B + Relay D (Đóng ngắn mạch qua ACS712 #1 & #2)
//   - GPIO 42            : Relay E (Kênh 5 - Đèn 12V: Khi ngủ sẽ 15 phút BẬT / 15 phút TẮT luân phiên tới sáng)
// =========================================================================

#include <Arduino.h>
#include <ArduinoOTA.h>
#include <DallasTemperature.h>
#include <Firebase_ESP_Client.h>
#include <HTTPClient.h>
#include <OneWire.h>
#include <Preferences.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <addons/RTDBHelper.h>
#include <addons/TokenHelper.h>
#include <esp_err.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <esp_task_wdt.h>
#include <time.h>

#include "config.h"

#define VOC_ISC_FIRMWARE_VERSION "1.2.3"

// -------------------------------------------------------------------------
// 1. ĐỊNH NGHĨA CHÂN PHẦN CỨNG (PINOUT ESP32-S3 #2)
// -------------------------------------------------------------------------
#define PIN_ADC_VOC_TRK     6   // ADC1_CH5: FZ0430 #2 (Tấm Xoay)
#define PIN_ADC_ISC_TRK     7   // ADC1_CH6: ACS712 #2 (Tấm Xoay - qua cầu 10k/20k)
#define PIN_ADC_VOC_STA     4   // ADC1_CH3: FZ0430 #1 (Tấm Cố Định)
#define PIN_ADC_ISC_STA     5   // ADC1_CH4: ACS712 #1 (Tấm Cố Định - qua cầu 10k/20k)
#define PIN_ADC_BAT_VOLT    8   // ADC1_CH7 (J1-12): FZ0430 #3 nguyên bản 5:1 -> Đo điện áp ắc quy 12V

// Cảm biến nhiệt độ bề mặt 2 tấm pin DS18B20 (đúng PCB Board 2: trở kéo 4.7k lên +3.3V_ESP2)
#define PIN_TEMP_TRK        15  // J_TEMP_TRK1 (Pad 8 ESP2): DS18B20 #1 - Nhiệt độ Tấm Xoay (Tracker)
#define PIN_TEMP_STA        16  // J_TEMP_STA1 (Pad 9 ESP2): DS18B20 #2 - Nhiệt độ Tấm Cố Định (Static)

// Chân điều khiển Module Relay A, B, C, D (Đo Voc/Isc ban ngày)
#define PIN_RELAY_A_CUT     38  // Relay A (Ngắt tải Tấm Xoay) - Đổi từ GPIO 14 sang GPIO 38 để High-Z khi mất nguồn
#define PIN_RELAY_C_CUT     40  // Relay C (Ngắt tải Tấm Cố Định) - dự phòng nếu tách riêng
#define PIN_RELAY_B_ISC     41  // Relay B (Ngắn mạch đo Isc Tấm Xoay) - hoặc gộp B+D
#define PIN_RELAY_D_ISC     39  // Relay D (Ngắn mạch đo Isc Tấm Cố Định) - dự phòng nếu tách riêng

// Chân điều khiển Relay Kênh 5 (Relay E - Đèn 12V ban đêm: 15p BẬT / 15p TẮT khi ngủ)
#define PIN_RELAY_E_LAMP12V 42  // Ngay sát GPIO 41 trên hàng chân phải ESP32-S3

// Cấu hình mức kích Relay (Module Relay quang cách ly chuẩn kích mức THẤP - Active LOW)
#define RELAY_ACTIVE_LOW    true
#define RELAY_ON_LEVEL      (RELAY_ACTIVE_LOW ? LOW : HIGH)
#define RELAY_OFF_LEVEL     (RELAY_ACTIVE_LOW ? HIGH : LOW)

// Chu kỳ luân phiên BẬT / TẮT của Đèn 12V (Relay E) khi hệ thống ngủ:
// Mặc định: BẬT 15 phút (900s) / TẮT 15 phút (900s), người dùng tùy chỉnh tự do trên Web Dashboard
uint32_t lampOnSec = 15UL * 60UL;   // Thời gian BẬT (giây)
uint32_t lampOffSec = 15UL * 60UL;  // Thời gian TẮT (giây)
bool lampAutoPhase = true;          // true = Đang trong pha BẬT, false = Đang trong pha TẮT
uint64_t lastLampConfigApplyTs = 0; // Timestamp lần cuối bấm "OK" áp dụng chu kỳ mới trên Web

// -------------------------------------------------------------------------
// 2. HẰNG SỐ HIỆU CHUẨN CẢM BIẾN (CALIBRATION CONSTANTS)
// -------------------------------------------------------------------------
// FZ0430 đã mắc song song điện trở 6.2kΩ vào R2 (7.5kΩ):
// R2_mới = (7.5 * 6.2) / (7.5 + 6.2) = 3.394 kΩ -> Tỉ số chia = 3.394 / (30 + 3.394) = 0.10164
// Hệ số nhân ngược = 1 / 0.10164 = 9.8386
float calVocScaleTrk = 9.8386f;
float calVocScaleSta = 9.8386f;
float calBatScale    = 5.0000f; // FZ0430 #3 nguyên bản (30kΩ / 7.5kΩ -> tỉ lệ 5:1)

// ACS712ELC-05B (Độ nhạy chuẩn 185 mV/A tại ngõ ra 5V, đi qua cầu chia áp 10kΩ/20kΩ -> nhân 1.5)
float calAcsDividerGain = 1.500f;    // (10k + 20k) / 20k = 1.5
float calAcsSensMvPerA  = 185.0f;    // 185 mV/A cho bản 5A
float zeroAcsMvTrk      = 2500.0f;   // Điểm 0A tự động hiệu chuẩn trong pha hở mạch (Pha 1)
float zeroAcsMvSta      = 2500.0f;

// -------------------------------------------------------------------------
// 3. BIẾN TRẠNG THÁI HỆ THỐNG & FIREBASE
// -------------------------------------------------------------------------
Preferences prefs;
FirebaseData fbdo;
FirebaseData fbPoll;
FirebaseAuth auth;
FirebaseConfig fbConfig;

// Cấu hình chu kỳ nhảy Relay & trạng thái ngủ đồng bộ từ hệ thống chính
uint32_t relayIntervalSec = 60;      // Mặc định 60 giây / 1 chu kỳ nhảy relay A-B-C-D (đồng bộ lịch sử 1 phút)
bool remoteIsSleeping     = false;   // Trạng thái ngủ thực tế từ ESP32 #1
bool remoteSleepDisabled  = false;   // Cờ vô hiệu hóa ngủ đêm
bool remoteMotorsMoving   = false;   // Tránh đóng relay đúng lúc motor đang quay mạnh
bool forceSingleTest      = false;   // Cờ kích hoạt test 1 chu kỳ ngay lập tức
bool ntpConfigured        = false;   // Cờ đã gọi configTime() sau khi WiFi kết nối
unsigned long lastNtpRetryMs = 0;    // Mốc thời gian thử kích hoạt lại NTP khi chưa đồng bộ
volatile bool otaInProgress  = false;// Khóa toàn bộ relay & polling khi đang nạp OTA/FOTA
unsigned long lastFotaCheckMs = 0;   // Mốc thời gian kiểm tra /solar/ota_esp2 mỗi 15s
bool otaBootStatusReported   = false;// Đã báo phiên bản & phân vùng lên /solar/ota_esp2 sau khi khởi động

// Trạng thái Đèn 12V (Relay Kênh 5 - Relay E)
bool lamp12vState         = false;   // true = Đang BẬT đèn 12V, false = Đang TẮT đèn 12V
bool lampAutoDisabled     = false;   // true = Đã vô hiệu hóa tự động (cho phép bật/tắt tay)
bool lampManualState      = false;   // Trạng thái bật/tắt bằng tay khi lampAutoDisabled == true
uint64_t lastLampResetTs  = 0;       // Timestamp lần cuối bấm đổi chế độ đèn trên Web
bool wasSleepingForLamp   = false;   // Theo dõi sườn chuyển trạng thái bắt đầu ngủ
unsigned long lampPhaseStartMs = 0;  // Mốc thời gian bắt đầu pha 15 phút hiện tại
int lampCliOverride       = -1;      // -1: Theo cấu hình Web/Auto | 0: CLI ép TẮT | 1: CLI ép BẬT

// Kết quả đo mới nhất
float liveVocTrk  = 0.0f;
float liveIscTrk  = 0.0f;
float liveVocSta  = 0.0f;
float liveIscSta  = 0.0f;
float rawVocTrkMv = 0.0f;
float rawVocStaMv = 0.0f;
float rawIscTrkMv = 0.0f;
float rawIscStaMv = 0.0f;
uint32_t totalMeasureCycles = 0;

// Điện áp ắc quy 12V trực tiếp (FZ0430 #3 - GPIO 8)
float liveBatVolt = 0.0f;
float rawBatMv    = 0.0f;
int liveBatPct    = -1;
bool batSensorValid = false;
unsigned long lastBatPollMs = 0;

// Cảm biến nhiệt độ bề mặt 2 tấm pin DS18B20 (1-Wire độc lập, chỉ đọc & gửi ban ngày khi thức)
OneWire oneWireTrk(PIN_TEMP_TRK);
OneWire oneWireSta(PIN_TEMP_STA);
DallasTemperature dsTrk(&oneWireTrk);
DallasTemperature dsSta(&oneWireSta);

float liveTempTrk = 0.0f;
float liveTempSta = 0.0f;
bool tempTrkValid = false;
bool tempStaValid = false;
uint8_t tempTrkCount = 0;
uint8_t tempStaCount = 0;
uint8_t tempTrkFailStreak = 0;
uint8_t tempStaFailStreak = 0;
bool tempConvPending = false;
unsigned long tempConvStartMs = 0;
unsigned long lastTempPollMs = 0;
unsigned long lastTempScanMs = 0;

// Máy trạng thái hữu hạn (FSM) đóng ngắt Relay A-B-C-D không chặn (Non-blocking)
enum MeasureFsmState {
  MEAS_IDLE = 0,
  MEAS_PHASE1_WAIT_VOC_SETTLE,  // Đã bật Relay A+C (ngắt tải), chờ 250ms ổn định áp hở mạch
  MEAS_PHASE2_WAIT_ISC_SETTLE,  // Đã bật thêm Relay B+D (ngắn mạch qua ACS712), chờ 200ms đọc Isc
  MEAS_PHASE3_WAIT_ARC_RELEASE  // Đã nhả Relay B+D trước, chờ 50ms dập hồ quang rồi mới nhả Relay A+C
};

MeasureFsmState measState = MEAS_IDLE;
unsigned long measStateStartMs = 0;
unsigned long lastCycleFinishMs = 0;
unsigned long relayActiveStartMs = 0;
bool relaysCurrentlyActive = false;

// -------------------------------------------------------------------------
// 4. HÀM ĐIỀU KHIỂN RELAY A-B-C-D & RELAY E (ĐÈN 12V) AN TOÀN
// -------------------------------------------------------------------------
#define RELAY_TEST_MAX_HOLD_MS   15000UL
#define RELAY_TEST_SHORT_MS      200UL
#define RELAY_TEST_OVERCURRENT_A 4.50f
#define RELAY_TEST_LAMP_PULSE_MS 3000UL

bool isCutLoadActive = false;
bool relayAOn = false;
bool relayBOn = false;
bool relayCOn = false;
bool relayDOn = false;
bool autoMeasurePaused = false;

enum RelayTestState {
  RTEST_IDLE = 0,
  RTEST_HOLD_A,
  RTEST_HOLD_C,
  RTEST_SAFE_B_WAIT_A,
  RTEST_SAFE_B_PULSE,
  RTEST_SAFE_B_ARC,
  RTEST_SAFE_D_WAIT_C,
  RTEST_SAFE_D_PULSE,
  RTEST_SAFE_D_ARC,
  RTEST_PULSE_E
};

RelayTestState relayTestState = RTEST_IDLE;
unsigned long relayTestStartMs = 0;
unsigned long relayTestPhaseStartMs = 0;
unsigned long relayTestDurationMs = 10000UL;
unsigned long lastRelayTestPushMs = 0;
unsigned long lastFastRelayPollMs = 0;
uint64_t lastRelayTestTs = 0;
String relayTestActiveCmd = "idle";
String relayTestResult = "Sẵn sàng kiểm tra từng Relay an toàn.";
bool relayTestOk = true;
bool relayTestPulseEActive = false;
bool savedLampStateBeforePulse = false;
float rtestPeakIscA = 0.0f;
float rtestLastIscA = 0.0f;
float rtestZeroMv = 2500.0f;
float rtestVocV = 0.0f;

float readAdcMilliVoltsFiltered(uint8_t pin);
void pushRelayTestStatusToFirebase();

void setLamp12vRelay(bool on) {
  lamp12vState = on;
  digitalWrite(PIN_RELAY_E_LAMP12V, on ? RELAY_ON_LEVEL : RELAY_OFF_LEVEL);
}

void setRelayB(bool on) {
  if (on && !relayAOn) {
    Serial.println(">> [INTERLOCK BLOCK] Tu choi bat Relay B vi Relay A (Cat tai Xoay) chua bat!");
    return;
  }
  digitalWrite(PIN_RELAY_B_ISC, on ? RELAY_ON_LEVEL : RELAY_OFF_LEVEL);
  relayBOn = on;
}

void setRelayD(bool on) {
  if (on && !relayCOn) {
    Serial.println(">> [INTERLOCK BLOCK] Tu choi bat Relay D vi Relay C (Cat tai Co dinh) chua bat!");
    return;
  }
  digitalWrite(PIN_RELAY_D_ISC, on ? RELAY_ON_LEVEL : RELAY_OFF_LEVEL);
  relayDOn = on;
}

void setRelayA(bool on) {
  if (!on && relayBOn) {
    setRelayB(false);
  }
  digitalWrite(PIN_RELAY_A_CUT, on ? RELAY_ON_LEVEL : RELAY_OFF_LEVEL);
  relayAOn = on;
  isCutLoadActive = (relayAOn && relayCOn);
}

void setRelayC(bool on) {
  if (!on && relayDOn) {
    setRelayD(false);
  }
  digitalWrite(PIN_RELAY_C_CUT, on ? RELAY_ON_LEVEL : RELAY_OFF_LEVEL);
  relayCOn = on;
  isCutLoadActive = (relayAOn && relayCOn);
}

void forceAllRelaysOff() {
  // Luôn ngắt Relay ngắn mạch B+D trước
  digitalWrite(PIN_RELAY_B_ISC, RELAY_OFF_LEVEL);
  digitalWrite(PIN_RELAY_D_ISC, RELAY_OFF_LEVEL);
  relayBOn = false;
  relayDOn = false;
  // Ngắt Relay cắt tải A+C
  digitalWrite(PIN_RELAY_A_CUT, RELAY_OFF_LEVEL);
  digitalWrite(PIN_RELAY_C_CUT, RELAY_OFF_LEVEL);
  relayAOn = false;
  relayCOn = false;
  isCutLoadActive = false;
  relaysCurrentlyActive = false;
  measState = MEAS_IDLE;
  if (relayTestPulseEActive) {
    setLamp12vRelay(savedLampStateBeforePulse);
    relayTestPulseEActive = false;
  }
  relayTestState = RTEST_IDLE;
  relayTestActiveCmd = "idle";
}

void setRelayCutLoad(bool on) {
  if (!on) {
    // Trước khi đóng lại tải sạc (tắt A+C), bắt buộc B+D phải đang TẮT
    setRelayB(false);
    setRelayD(false);
  }
  setRelayA(on);
  setRelayC(on);
  isCutLoadActive = on;
  if (on && !relaysCurrentlyActive) {
    relaysCurrentlyActive = true;
    relayActiveStartMs = millis();
  } else if (!on) {
    relaysCurrentlyActive = false;
  }
}

void setRelayShortCircuit(bool on) {
  // KHÓA LIÊN ĐỘNG MỀM: Tuyệt đối không cho phép bật Relay B+D nếu Relay A+C chưa cắt tải!
  if (on && (!isCutLoadActive || !relayAOn || !relayCOn)) {
    Serial.println(">> [INTERLOCK BLOCK] Tu choi bat Relay B+D vi Relay A+C chua ngat tai!");
    return;
  }
  setRelayB(on);
  setRelayD(on);
}

float readInstantAcsCurrentA(uint8_t pin, float zeroMv, float &outSensorMv) {
  uint32_t sum = 0;
  for (int i = 0; i < 8; i++) {
    sum += (uint32_t)analogReadMilliVolts(pin);
  }
  float avgMv = (float)sum / 8.0f;
  outSensorMv = avgMv * calAcsDividerGain;
  return fabs(outSensorMv - zeroMv) / calAcsSensMvPerA;
}

void triggerOvercurrentSafetyTrip(const char *branchLabel, float peakA, float sensorMv) {
  // Ngắt ngay lập tức B & D trước, chờ dập hồ quang 50ms rồi nhả A & C
  digitalWrite(PIN_RELAY_B_ISC, RELAY_OFF_LEVEL);
  digitalWrite(PIN_RELAY_D_ISC, RELAY_OFF_LEVEL);
  relayBOn = false;
  relayDOn = false;
  delay(50);
  digitalWrite(PIN_RELAY_A_CUT, RELAY_OFF_LEVEL);
  digitalWrite(PIN_RELAY_C_CUT, RELAY_OFF_LEVEL);
  relayAOn = false;
  relayCOn = false;
  isCutLoadActive = false;
  relaysCurrentlyActive = false;
  measState = MEAS_IDLE;
  relayTestState = RTEST_IDLE;
  relayTestActiveCmd = "idle";

  autoMeasurePaused = true;
  prefs.putBool("auto_pause", true);

  relayTestOk = false;
  char msgBuf[220];
  snprintf(msgBuf, sizeof(msgBuf),
           "NGẮT KHẨN CẤP! Quá dòng %s (%.2fA, ADC=%.0fmV > 4.5A) — Nghi ngờ Relay cắt tải chưa nhả NC hoặc chập ngược ắc quy! Đã tự khóa đo tự động.",
           branchLabel, peakA, sensorMv);
  relayTestResult = String(msgBuf);
  Serial.printf(">> [OVERCURRENT TRIP] %s\n", msgBuf);

  if (WiFi.status() == WL_CONNECTED && Firebase.ready()) {
    Firebase.RTDB.setBool(&fbdo, "/solar/config/voc_isc/auto_measure_paused", true);
    pushRelayTestStatusToFirebase();
  }
}

// -------------------------------------------------------------------------
// 5. ĐỌC ADC CHÍNH XÁC CAO (OVERSAMPLING 64 MẪU + TRIMMED MEAN)
// -------------------------------------------------------------------------
float readAdcMilliVoltsFiltered(uint8_t pin) {
  const int N = 64;
  uint32_t sum = 0;
  uint16_t minV = 65535;
  uint16_t maxV = 0;
  for (int i = 0; i < N; i++) {
    uint16_t mv = (uint16_t)analogReadMilliVolts(pin);
    sum += mv;
    if (mv < minV) minV = mv;
    if (mv > maxV) maxV = mv;
    delayMicroseconds(120);
  }
  sum -= minV;
  sum -= maxV;
  return (float)sum / (float)(N - 2);
}

// -------------------------------------------------------------------------
// 5B. ĐO ĐIỆN ÁP & TÍNH % DUNG LƯỢNG ẮC QUY CHÌ 12V (FZ0430 #3 - GPIO 8)
// -------------------------------------------------------------------------
int computeLeadAcid12vSoc(float v) {
  if (v <= 10.80f) return 0;
  if (v >= 12.70f) return 100;
  struct SocPt {
    float v;
    float pct;
  };
  static const SocPt kSocLut[] = {
    {10.80f, 0.0f},
    {11.60f, 15.0f},
    {11.90f, 30.0f},
    {12.10f, 50.0f},
    {12.30f, 70.0f},
    {12.50f, 85.0f},
    {12.70f, 100.0f}
  };
  const int n = (int)(sizeof(kSocLut) / sizeof(kSocLut[0]));
  for (int i = 0; i < n - 1; i++) {
    if (v <= kSocLut[i + 1].v) {
      float t = (v - kSocLut[i].v) / (kSocLut[i + 1].v - kSocLut[i].v);
      return (int)roundf(kSocLut[i].pct + t * (kSocLut[i + 1].pct - kSocLut[i].pct));
    }
  }
  return 100;
}

void updateBatteryVoltage(bool forceNow = false) {
  unsigned long now = millis();
  if (!forceNow && lastBatPollMs > 0 && (now - lastBatPollMs < 5000UL)) {
    return;
  }
  lastBatPollMs = now;

  float mv = readAdcMilliVoltsFiltered(PIN_ADC_BAT_VOLT);
  rawBatMv = mv;
  float v = (mv / 1000.0f) * calBatScale;
  if (v >= 6.0f && v <= 18.0f) {
    liveBatVolt = batSensorValid ? (0.7f * liveBatVolt + 0.3f * v) : v;
    batSensorValid = true;
    liveBatPct = computeLeadAcid12vSoc(liveBatVolt);
  } else {
    batSensorValid = false;
    liveBatVolt = 0.0f;
    liveBatPct = -1;
  }
}

// -------------------------------------------------------------------------
// 6. KIỂM TRA TRẠNG THÁI NGỦ CỦA HỆ THỐNG & ĐIỀU KHIỂN ĐÈN 12V (RELAY E)
// -------------------------------------------------------------------------
void pushVocIscToFirebase(bool writeHistory = false);
void pushHeartbeatToFirebase();
void executeCloudFOTA(const String &fotaUrl, const String &targetVersion = "");
void checkEsp2CloudFotaTrigger();
void reportEsp2BootOtaReadiness();
unsigned long lastHeartbeatMs = 0;

// Hàm trả về true khi hệ thống đang trong trạng thái ngủ đêm
bool isSystemCurrentlySleeping() {
  if (remoteSleepDisabled) {
    return false; // Đã bật Vô hiệu hóa ngủ đêm -> Hệ thống không ngủ
  }
  // Kiểm tra khung giờ qua NTP: Ban ngày (từ 06:00 đến 17:59) thì TUYỆT ĐỐI KHÔNG NGỦ
  // Tự động giải phóng cờ kẹt ngủ sáng sớm nếu ESP1 bị trễ nhịp
  struct tm timeinfo;
  if (getLocalTime(&timeinfo, 50)) {
    int curH = timeinfo.tm_hour;
    if (curH >= 6 && curH < 18) {
      remoteIsSleeping = false; // Xóa cờ kẹt ngủ đêm
      return false;
    }
    if (curH >= 18 || curH < 5) {
      return true;
    }
  }
  if (remoteIsSleeping) {
    return true;  // ESP32 #1 báo đang ở trạng thái SLEEP / TEST_SLEEP
  }
  return false;
}

// Điều khiển Relay Kênh 5 (Relay E - Đèn 12V):
// - Nếu BẬT "Vô hiệu hóa tự động đèn" (lampAutoDisabled == true):
//   + Ngay khi vừa bật vô hiệu hóa: Đèn luôn về trạng thái TẮT (lampManualState = false).
//   + Khi đang vô hiệu hóa tự động: Cho phép bật/tắt đèn bằng tay (lampManualState).
// - Nếu TẮT "Vô hiệu hóa tự động đèn" (lampAutoDisabled == false -> về Tự động):
//   + Chu kỳ luân phiên 2 trạng thái: BẬT trong lampOnSec giây -> TẮT trong lampOffSec giây -> Lặp lại liên tục!
void updateNightLamp12vCycle() {
  if (relayTestPulseEActive) return;

  if (lampCliOverride == 1) {
    if (!lamp12vState) setLamp12vRelay(true);
    return;
  } else if (lampCliOverride == 0) {
    if (lamp12vState) setLamp12vRelay(false);
    return;
  }

  // CHẾ ĐỘ 1: ĐÃ VÔ HIỆU HÓA TỰ ĐỘNG ĐÈN -> ĐIỀU KHIỂN BẰNG TAY
  if (lampAutoDisabled) {
    wasSleepingForLamp = false;
    if (lamp12vState != lampManualState) {
      setLamp12vRelay(lampManualState);
      Serial.printf(">> [RELAY E - MANUAL] Dieu khien tay Den 12V: %s\n",
                    lampManualState ? "BAT (ON)" : "TAT (OFF)");
      pushVocIscToFirebase();
    }
    return;
  }

  // CHẾ ĐỘ 2: TỰ ĐỘNG THEO GIỜ NGỦ (LUÂN PHIÊN BẬT lampOnSec / TẮT lampOffSec)
  bool sleepingNow = isSystemCurrentlySleeping();
  unsigned long now = millis();

  // Chống chập chờn (Hysteresis debounce 5s khi chuyển từ Ngủ -> Thức để không ngắt ngang chu kỳ)
  static unsigned long awakeSinceMs = 0;

  if (sleepingNow) {
    awakeSinceMs = 0;
    if (!wasSleepingForLamp) {
      // Vừa mới bước vào giờ ngủ -> Bắt đầu Pha 1: BẬT ĐÈN trong lampOnSec giây
      wasSleepingForLamp = true;
      lampAutoPhase = true;
      lampPhaseStartMs = now;
      setLamp12vRelay(true);
      Serial.printf(">> [RELAY E - AUTO] He thong bat dau NGU DEM -> BAT DEN 12V trong %lu phut dau tien!\n",
                    (unsigned long)(lampOnSec / 60));
      pushVocIscToFirebase();
    } else {
      // Đang trong chu kỳ ngủ -> Kiểm tra thời gian hết hạn của Pha hiện tại
      unsigned long currentTargetMs = (lampAutoPhase ? lampOnSec : lampOffSec) * 1000UL;
      if (now - lampPhaseStartMs >= currentTargetMs) {
        lampPhaseStartMs = now;
        lampAutoPhase = !lampAutoPhase; // Đảo trạng thái: BẬT -> TẮT hoặc TẮT -> BẬT
        setLamp12vRelay(lampAutoPhase);
        Serial.printf(">> [RELAY E - AUTO] Chuyen sang %s DEN 12V trong %lu phut tiep theo!\n",
                      lampAutoPhase ? "BAT (ON)" : "TAT (OFF)",
                      (unsigned long)((lampAutoPhase ? lampOnSec : lampOffSec) / 60));
        pushVocIscToFirebase();
      }
    }
  } else {
    // Chỉ ngắt chu kỳ ngủ nếu hệ thống đã thức liên tục >= 5 giây (tránh rớt gói NTP/WiFi)
    if (awakeSinceMs == 0) awakeSinceMs = now;
    if (now - awakeSinceMs >= 5000) {
      if (wasSleepingForLamp || lamp12vState) {
        wasSleepingForLamp = false;
        lampAutoPhase = false;
        setLamp12vRelay(false);
        Serial.println(">> [RELAY E - AUTO] He thong THUC DAY -> TAT DEN 12V!");
        pushVocIscToFirebase();
      }
    }
  }
}

// Kiểm tra điều kiện cho phép nhảy 4 Relay đo Voc/Isc (A, B, C, D):
// Chỉ nhảy khi KHÔNG trong giờ ngủ!
bool isRelayAllowedToClick() {
  if (relayTestState != RTEST_IDLE || relayTestPulseEActive) return false;
  if (autoMeasurePaused && !forceSingleTest) return false;
  if (forceSingleTest) return true;

  // Quy tắc 1: Trong giờ ngủ -> TUYỆT ĐỐI KHÔNG nhảy Relay A-B-C-D
  if (isSystemCurrentlySleeping()) {
    return false;
  }

  // Quy tắc 2: Nếu động cơ bước đang quay -> Đợi dừng để tránh nhiễu
  if (remoteMotorsMoving) {
    return false;
  }

  return true;
}

// -------------------------------------------------------------------------
// 7. ĐỒNG BỘ TRẠNG THÁI NGỦ & CHU KỲ RELAY TỪ FIREBASE VÀ ĐẨY KẾT QUẢ ĐO
// -------------------------------------------------------------------------
void startRelayTestCommand(const String &cmd, uint32_t durationSec, uint64_t ts);

void parseVocIscRelayTestFromJson(FirebaseJson &json) {
  FirebaseJsonData d;

  json.get(d, "auto_measure_paused");
  if (d.success) {
    bool newPaused = d.boolValue;
    if (newPaused != autoMeasurePaused) {
      autoMeasurePaused = newPaused;
      prefs.putBool("auto_pause", autoMeasurePaused);
      Serial.printf(">> [SAFETY LOCK] Do tu dong Voc/Isc: %s\n",
                    autoMeasurePaused ? "DA KHOA (TAM DUNG)" : "CHO PHEP CHAY");
      if (autoMeasurePaused && measState != MEAS_IDLE) {
        forceAllRelaysOff();
      }
      if (autoMeasurePaused && relayTestState == RTEST_IDLE) {
        relayTestOk = true;
        relayTestResult = "Đã khóa đo tự động Voc/Isc. An toàn để test từng Relay.";
      }
      pushRelayTestStatusToFirebase();
    }
  }

  String testCmd = "";
  json.get(d, "relay_test/cmd");
  if (d.success) {
    testCmd = d.stringValue;
    testCmd.trim();
  }

  uint32_t testDur = 10;
  json.get(d, "relay_test/duration_sec");
  if (d.success && d.intValue >= 1 && d.intValue <= 30) {
    testDur = (uint32_t)d.intValue;
  }

  uint64_t testTs = 0;
  json.get(d, "relay_test/ts");
  if (d.success) {
    testTs = (uint64_t)d.doubleValue;
  }

  if (testTs > 0 && testTs != lastRelayTestTs && testCmd.length() > 0) {
    startRelayTestCommand(testCmd, testDur, testTs);
  }
}

void pollRelayTestFast() {
  if (otaInProgress || measState != MEAS_IDLE) return;
  if (WiFi.status() != WL_CONNECTED || !Firebase.ready()) return;

  // Khong poll mang trong luc dang thuc hien xung ngan mach 200ms de dam bao bao ve qua dong ~5ms
  if (relayTestState == RTEST_SAFE_B_WAIT_A || relayTestState == RTEST_SAFE_B_PULSE || relayTestState == RTEST_SAFE_B_ARC ||
      relayTestState == RTEST_SAFE_D_WAIT_C || relayTestState == RTEST_SAFE_D_PULSE || relayTestState == RTEST_SAFE_D_ARC) {
    return;
  }

  unsigned long pollIntervalMs = (relayTestState == RTEST_HOLD_A || relayTestState == RTEST_HOLD_C || relayTestState == RTEST_PULSE_E)
                                   ? 1000UL
                                   : 3000UL;
  unsigned long now = millis();
  if (lastFastRelayPollMs > 0 && (now - lastFastRelayPollMs < pollIntervalMs)) {
    return;
  }
  lastFastRelayPollMs = now;

  if (Firebase.RTDB.getJSON(&fbPoll, "/solar/config/voc_isc")) {
    FirebaseJson &json = fbPoll.jsonObject();
    parseVocIscRelayTestFromJson(json);
  }
}

void pollSystemStateAndConfig() {
  if (WiFi.status() != WL_CONNECTED || !Firebase.ready()) return;

  // 1. Đọc trạng thái hệ thống từ /solar/tracking
  if (Firebase.RTDB.getJSON(&fbPoll, "/solar/tracking")) {
    FirebaseJson &json = fbPoll.jsonObject();
    FirebaseJsonData d;

    json.get(d, "isSleeping");
    if (d.success) remoteIsSleeping = d.boolValue;

    json.get(d, "state");
    if (d.success) {
      String st = d.stringValue;
      if (st.equalsIgnoreCase("SLEEP") || st.equalsIgnoreCase("DEEP_SLEEP")) {
        remoteIsSleeping = true;
      } else if (st.equalsIgnoreCase("TRACKING") || st.equalsIgnoreCase("HOLD_15M") ||
                 st.equalsIgnoreCase("MAX_HOLD") || st.equalsIgnoreCase("DAWN_POLL") ||
                 st.equalsIgnoreCase("IDLE")) {
        remoteIsSleeping = false;
      }
      remoteMotorsMoving = st.equalsIgnoreCase("MOVING") || st.equalsIgnoreCase("HOMING");
    } else {
      // Nếu gói tin không có field state -> không coi là đang quay motor
      remoteMotorsMoving = false;
    }

    json.get(d, "sleepDisabled");
    if (d.success) {
      remoteSleepDisabled = d.boolValue;
      if (remoteSleepDisabled) remoteIsSleeping = false;
    }

    json.get(d, "relayIntervalSec");
    if (d.success && d.intValue >= 3 && d.intValue <= 3600) {
      uint32_t newInt = (uint32_t)d.intValue;
      if (newInt != relayIntervalSec) {
        relayIntervalSec = newInt;
        prefs.putUInt("rly_sec", relayIntervalSec);
        Serial.printf(">> [SYNC FIREBASE] Cap nhat chu ky nhay Relay = %lu giay\n",
                      (unsigned long)relayIntervalSec);
      }
    }
  }

  // 2. Đọc cấu hình riêng tại /solar/config/voc_isc (nếu người dùng vừa chỉnh trên Web)
  if (Firebase.RTDB.getJSON(&fbPoll, "/solar/config/voc_isc")) {
    FirebaseJson &json = fbPoll.jsonObject();
    FirebaseJsonData d;

    json.get(d, "relay_interval_sec");
    if (d.success && d.intValue >= 3 && d.intValue <= 3600) {
      uint32_t newInt = (uint32_t)d.intValue;
      if (newInt != relayIntervalSec) {
        relayIntervalSec = newInt;
        prefs.putUInt("rly_sec", relayIntervalSec);
        Serial.printf(">> [CONFIG VOC/ISC] Cap nhat chu ky nhay Relay = %lu giay\n",
                      (unsigned long)relayIntervalSec);
      }
    }

    json.get(d, "sleep_disabled");
    if (d.success) {
      remoteSleepDisabled = d.boolValue;
      if (remoteSleepDisabled) remoteIsSleeping = false;
    }

    // 3. Đồng bộ cấu hình Vô hiệu hóa tự động Đèn 12V & Bật/Tắt đèn bằng tay
    bool newLampAutoDis = lampAutoDisabled;
    json.get(d, "lamp_auto_disabled");
    if (d.success) {
      newLampAutoDis = d.boolValue;
    }

    uint64_t newResetTs = lastLampResetTs;
    json.get(d, "lamp_cycle_reset_ts");
    if (d.success) {
      newResetTs = (uint64_t)d.doubleValue;
    }

    bool modeJustChanged = (newLampAutoDis != lampAutoDisabled) ||
                           (newResetTs > 0 && newResetTs != lastLampResetTs && lastLampResetTs > 0);
    if (lastLampResetTs == 0 && newResetTs > 0) {
      lastLampResetTs = newResetTs;
    }

    if (newLampAutoDis != lampAutoDisabled || modeJustChanged) {
      lampAutoDisabled = newLampAutoDis;
      lastLampResetTs = newResetTs;
      prefs.putBool("lamp_dis", lampAutoDisabled);

      if (lampAutoDisabled) {
        // Vừa BẬT vô hiệu hóa tự động đèn -> Đèn luôn về TẮT!
        lampManualState = false;
        prefs.putBool("lamp_man", false);
        setLamp12vRelay(false);
        wasSleepingForLamp = false;
        Serial.println(">> [LAMP CONFIG] Da BAT Vo hieu hoa tu dong den -> Den 12V chuyen ve TAT (San sang bat/tat tay)!");
      } else {
        // Vừa TẮT vô hiệu hóa tự động đèn -> Bắt đầu lại chu kỳ tự động (BẬT lampOnSec trước)
        lampManualState = false;
        prefs.putBool("lamp_man", false);
        wasSleepingForLamp = isSystemCurrentlySleeping();
        lampAutoPhase = true;
        lampPhaseStartMs = millis();
        setLamp12vRelay(wasSleepingForLamp);
        Serial.printf(">> [LAMP CONFIG] Da TAT Vo hieu hoa tu dong den -> Chay tu dong: BAT %lu phut / TAT %lu phut!\n",
                      (unsigned long)(lampOnSec / 60), (unsigned long)(lampOffSec / 60));
      }
      pushVocIscToFirebase();
    } else if (lampAutoDisabled) {
      // Đang ở chế độ thủ công -> Đọc trạng thái bật/tắt tay từ Web
      json.get(d, "lamp_manual_state");
      if (d.success) {
        bool manSt = d.boolValue;
        if (manSt != lampManualState) {
          lampManualState = manSt;
          prefs.putBool("lamp_man", lampManualState);
          setLamp12vRelay(lampManualState);
          Serial.printf(">> [LAMP MANUAL WEB] Nguoi dung %s Den 12V bang tay!\n",
                        lampManualState ? "BAT (ON)" : "TAT (OFF)");
          pushVocIscToFirebase();
        }
      }
    }

    // 4. Đồng bộ chu kỳ BẬT / TẮT tùy chỉnh từ Web (lamp_on_min & lamp_off_min)
    uint32_t newOnMin = 0;
    json.get(d, "lamp_on_min");
    if (d.success && d.intValue >= 1 && d.intValue <= 360) {
      newOnMin = (uint32_t)d.intValue;
    }
    uint32_t newOffMin = 0;
    json.get(d, "lamp_off_min");
    if (d.success && d.intValue >= 1 && d.intValue <= 360) {
      newOffMin = (uint32_t)d.intValue;
    }

    uint64_t newApplyTs = lastLampConfigApplyTs;
    json.get(d, "lamp_config_apply_ts");
    if (d.success) {
      newApplyTs = (uint64_t)d.doubleValue;
    }

    bool timingChanged = false;
    if (newOnMin > 0 && newOnMin * 60UL != lampOnSec) {
      lampOnSec = newOnMin * 60UL;
      prefs.putUInt("lamp_on_s", lampOnSec);
      timingChanged = true;
    }
    if (newOffMin > 0 && newOffMin * 60UL != lampOffSec) {
      lampOffSec = newOffMin * 60UL;
      prefs.putUInt("lamp_off_s", lampOffSec);
      timingChanged = true;
    }

    if (newApplyTs > 0 && newApplyTs != lastLampConfigApplyTs) {
      lastLampConfigApplyTs = newApplyTs;
      prefs.putULong64("lamp_app_ts", lastLampConfigApplyTs);

      // ÁP DỤNG NGAY: Luôn bắt đầu từ Pha 1 (BẬT ĐÈN) nếu hệ thống đang ngủ
      wasSleepingForLamp = isSystemCurrentlySleeping();
      lampAutoPhase = true;
      lampPhaseStartMs = millis();
      if (wasSleepingForLamp && !lampAutoDisabled) {
        setLamp12vRelay(true);
      } else {
        setLamp12vRelay(false);
      }
      Serial.printf(">> [LAMP CUSTOM CYCLE] Ap dung chu ky moi: BAT %lu phut / TAT %lu phut! (Phase: ON, Relay: %s)\n",
                    (unsigned long)(lampOnSec / 60), (unsigned long)(lampOffSec / 60),
                    (wasSleepingForLamp && !lampAutoDisabled) ? "BAT" : "TAT");
      pushVocIscToFirebase();
    } else if (timingChanged) {
      pushVocIscToFirebase();
    }

    // 5. Đồng bộ khóa đo tự động & lệnh test từng Relay an toàn
    parseVocIscRelayTestFromJson(json);
  }
}

void pushVocIscToFirebase(bool writeHistory) {
  if (WiFi.status() != WL_CONNECTED || !Firebase.ready()) return;

  updateBatteryVoltage(true);

  unsigned long lampRemainSec = 0;
  if (!lampAutoDisabled && wasSleepingForLamp) {
    unsigned long currentTargetMs = (lampAutoPhase ? lampOnSec : lampOffSec) * 1000UL;
    unsigned long elapsed = millis() - lampPhaseStartMs;
    if (elapsed < currentTargetMs) {
      lampRemainSec = (currentTargetMs - elapsed) / 1000UL;
    }
  }

  bool sleeping = isSystemCurrentlySleeping();

  // Cập nhật trực tiếp vào /solar/tracking và /solar/static để Web Dashboard hiển thị tức thời
  FirebaseJson trkPatch;
  trkPatch.set("voc_trk", liveVocTrk);
  trkPatch.set("isc_trk", liveIscTrk);
  if (!sleeping && tempTrkValid) {
    trkPatch.set("temp_trk", liveTempTrk);
  }
  trkPatch.set("bat_valid", batSensorValid);
  if (batSensorValid) {
    trkPatch.set("bat_v", roundf(liveBatVolt * 100.0f) / 100.0f);
    trkPatch.set("bat_pct", liveBatPct);
  }
  trkPatch.set("relayIntervalSec", (int)relayIntervalSec);
  trkPatch.set("lamp12vOn", lamp12vState);
  trkPatch.set("lampAutoDisabled", lampAutoDisabled);
  trkPatch.set("lampManualState", lampManualState);
  trkPatch.set("lampRemainSec", (int)lampRemainSec);
  trkPatch.set("lampOnMin", (int)(lampOnSec / 60));
  trkPatch.set("lampOffMin", (int)(lampOffSec / 60));
  trkPatch.set("lampAutoPhase", lampAutoPhase ? "ON" : "OFF");
  if (!Firebase.RTDB.updateNode(&fbdo, "/solar/tracking", &trkPatch)) {
    Serial.printf(">> [FB ERR] Cap nhat /solar/tracking that bai: %s\n", fbdo.errorReason().c_str());
    return; // Mạng đang lag/timeout -> bỏ qua phần còn lại trong lượt này tránh nghẽn loop()
  }

  FirebaseJson staPatch;
  staPatch.set("voc_sta", liveVocSta);
  staPatch.set("isc_sta", liveIscSta);
  if (!sleeping && tempStaValid) {
    staPatch.set("temp_sta", liveTempSta);
  }
  Firebase.RTDB.updateNode(&fbdo, "/solar/static", &staPatch);

  // Cập nhật nhánh chuyên biệt /solar/voc_isc_node để giám sát chẩn đoán
  FirebaseJson nodeJson;
  nodeJson.set("voc_trk", liveVocTrk);
  nodeJson.set("isc_trk", liveIscTrk);
  nodeJson.set("voc_sta", liveVocSta);
  nodeJson.set("isc_sta", liveIscSta);
  if (!sleeping && tempTrkValid) {
    nodeJson.set("temp_trk", liveTempTrk);
  }
  if (!sleeping && tempStaValid) {
    nodeJson.set("temp_sta", liveTempSta);
  }
  nodeJson.set("temp_trk_connected", !sleeping && tempTrkValid);
  nodeJson.set("temp_sta_connected", !sleeping && tempStaValid);
  nodeJson.set("bat_valid", batSensorValid);
  if (batSensorValid) {
    nodeJson.set("bat_v", roundf(liveBatVolt * 100.0f) / 100.0f);
    nodeJson.set("bat_pct", liveBatPct);
  }
  nodeJson.set("raw_bat_mv", rawBatMv);
  nodeJson.set("bat_scale", calBatScale);
  nodeJson.set("raw_voc_trk_mv", rawVocTrkMv);
  nodeJson.set("raw_voc_sta_mv", rawVocStaMv);
  nodeJson.set("raw_isc_trk_mv", rawIscTrkMv);
  nodeJson.set("raw_isc_sta_mv", rawIscStaMv);
  nodeJson.set("zero_acs_trk_mv", zeroAcsMvTrk);
  nodeJson.set("zero_acs_sta_mv", zeroAcsMvSta);
  nodeJson.set("relay_interval_sec", (int)relayIntervalSec);
  nodeJson.set("is_sleeping", isSystemCurrentlySleeping());
  nodeJson.set("sleep_disabled", remoteSleepDisabled);
  nodeJson.set("lamp_12v_on", lamp12vState);
  nodeJson.set("lamp_auto_disabled", lampAutoDisabled);
  nodeJson.set("lamp_manual_state", lampManualState);
  nodeJson.set("lamp_remain_sec", (int)lampRemainSec);
  nodeJson.set("lamp_phase_remain_sec", (int)lampRemainSec);
  nodeJson.set("lamp_on_min", (int)(lampOnSec / 60));
  nodeJson.set("lamp_off_min", (int)(lampOffSec / 60));
  nodeJson.set("lamp_auto_phase", lampAutoPhase ? "ON" : "OFF");
  nodeJson.set("auto_measure_paused", autoMeasurePaused);
  nodeJson.set("relay_test_active", relayTestState != RTEST_IDLE);
  nodeJson.set("relay_test_cmd", relayTestActiveCmd);
  nodeJson.set("relay_test_result", relayTestResult);
  nodeJson.set("relay_test_ok", relayTestOk);
  nodeJson.set("relay_test_ts_ack", (double)lastRelayTestTs);
  nodeJson.set("relay_test_remain_sec", 0);
  nodeJson.set("relay_a_on", relayAOn);
  nodeJson.set("relay_b_on", relayBOn);
  nodeJson.set("relay_c_on", relayCOn);
  nodeJson.set("relay_d_on", relayDOn);
  nodeJson.set("relay_e_on", lamp12vState);
  nodeJson.set("cycles_count", (int)totalMeasureCycles);
  nodeJson.set("online", true);
  nodeJson.set("ip", WiFi.localIP().toString());
  nodeJson.set("ota_hostname", "esp32-voc-isc-node");
  nodeJson.set("firmware", VOC_ISC_FIRMWARE_VERSION);
  nodeJson.set("fota_ready", true);
  nodeJson.set("ota_node", "/solar/ota_esp2");
  nodeJson.set("free_heap", (int)ESP.getFreeHeap());
  nodeJson.set("rssi", WiFi.RSSI());
  nodeJson.set("temp_chip_c", temperatureRead());
  time_t curEpoch = time(nullptr);
  nodeJson.set("ntp_synced", curEpoch > 1700000000);
  if (curEpoch > 1700000000) {
    nodeJson.set("epoch_now", (double)curEpoch);
  }
  nodeJson.set("updated_at/.sv", "timestamp");
  Firebase.RTDB.updateNode(&fbdo, "/solar/voc_isc_node", &nodeJson);

  // Ghi lịch sử Voc/Isc (+ nhiệt độ tấm pin nếu đã gắn) mỗi chu kỳ đo vào /solar/history
  if (writeHistory && !sleeping) {
    time_t nowEpoch = time(nullptr);
    if (nowEpoch > 1700000000) {
      uint32_t slotEpoch = ((uint32_t)nowEpoch / 60UL) * 60UL;
      char histPath[64];
      snprintf(histPath, sizeof(histPath), "/solar/history/%lu", (unsigned long)slotEpoch);
      FirebaseJson hVocJson;
      hVocJson.set("epoch_ts", (double)slotEpoch);
      hVocJson.set("voc_trk", liveVocTrk);
      hVocJson.set("isc_trk", liveIscTrk);
      hVocJson.set("voc_sta", liveVocSta);
      hVocJson.set("isc_sta", liveIscSta);
      if (tempTrkValid) hVocJson.set("temp_trk", liveTempTrk);
      if (tempStaValid) hVocJson.set("temp_sta", liveTempSta);
      if (batSensorValid) {
        hVocJson.set("bat_v", roundf(liveBatVolt * 100.0f) / 100.0f);
        hVocJson.set("bat_pct", liveBatPct);
      }
      hVocJson.set("source", "device");
      Firebase.RTDB.updateNode(&fbdo, histPath, &hVocJson);
    }
  }
  lastHeartbeatMs = millis();
}

void pushHeartbeatToFirebase() {
  if (WiFi.status() != WL_CONNECTED || !Firebase.ready()) return;

  updateBatteryVoltage(true);

  bool sleeping = isSystemCurrentlySleeping();
  unsigned long lampRemainSec = 0;
  if (!lampAutoDisabled && wasSleepingForLamp) {
    unsigned long currentTargetMs = (lampAutoPhase ? lampOnSec : lampOffSec) * 1000UL;
    unsigned long elapsed = millis() - lampPhaseStartMs;
    if (elapsed < currentTargetMs) {
      lampRemainSec = (currentTargetMs - elapsed) / 1000UL;
    }
  }

  FirebaseJson hbJson;
  hbJson.set("online", true);
  hbJson.set("is_sleeping", sleeping);
  hbJson.set("lamp_12v_on", lamp12vState);
  hbJson.set("lamp_auto_phase", lampAutoPhase ? "ON" : "OFF");
  hbJson.set("lamp_remain_sec", (int)lampRemainSec);
  hbJson.set("relay_interval_sec", (int)relayIntervalSec);
  hbJson.set("temp_chip_c", temperatureRead());
  hbJson.set("temp_trk_connected", !sleeping && tempTrkValid);
  hbJson.set("temp_sta_connected", !sleeping && tempStaValid);
  if (!sleeping && tempTrkValid) hbJson.set("temp_trk", liveTempTrk);
  if (!sleeping && tempStaValid) hbJson.set("temp_sta", liveTempSta);
  hbJson.set("bat_valid", batSensorValid);
  if (batSensorValid) {
    hbJson.set("bat_v", roundf(liveBatVolt * 100.0f) / 100.0f);
    hbJson.set("bat_pct", liveBatPct);
  }
  hbJson.set("raw_bat_mv", rawBatMv);
  hbJson.set("auto_measure_paused", autoMeasurePaused);
  hbJson.set("relay_test_active", relayTestState != RTEST_IDLE);
  hbJson.set("relay_test_cmd", relayTestActiveCmd);
  hbJson.set("relay_test_result", relayTestResult);
  hbJson.set("relay_test_ok", relayTestOk);
  hbJson.set("relay_test_ts_ack", (double)lastRelayTestTs);
  hbJson.set("relay_a_on", relayAOn);
  hbJson.set("relay_b_on", relayBOn);
  hbJson.set("relay_c_on", relayCOn);
  hbJson.set("relay_d_on", relayDOn);
  hbJson.set("relay_e_on", lamp12vState);
  hbJson.set("firmware", VOC_ISC_FIRMWARE_VERSION);
  hbJson.set("fota_ready", true);
  hbJson.set("ota_node", "/solar/ota_esp2");
  hbJson.set("free_heap", (int)ESP.getFreeHeap());
  hbJson.set("rssi", WiFi.RSSI());
  hbJson.set("ntp_synced", time(nullptr) > 1700000000);
  hbJson.set("ip", WiFi.localIP().toString());
  hbJson.set("updated_at/.sv", "timestamp");
  Firebase.RTDB.updateNode(&fbdo, "/solar/voc_isc_node", &hbJson);
}

void pushRelayTestStatusToFirebase() {
  if (WiFi.status() != WL_CONNECTED || !Firebase.ready()) return;

  int remainSec = 0;
  if (relayTestState == RTEST_HOLD_A || relayTestState == RTEST_HOLD_C || relayTestState == RTEST_PULSE_E) {
    unsigned long elapsed = millis() - relayTestStartMs;
    if (elapsed < relayTestDurationMs) {
      remainSec = (int)((relayTestDurationMs - elapsed + 999UL) / 1000UL);
    }
  }

  FirebaseJson rtJson;
  rtJson.set("online", true);
  rtJson.set("firmware", VOC_ISC_FIRMWARE_VERSION);
  rtJson.set("auto_measure_paused", autoMeasurePaused);
  rtJson.set("relay_test_active", relayTestState != RTEST_IDLE);
  rtJson.set("relay_test_cmd", relayTestActiveCmd);
  rtJson.set("relay_test_result", relayTestResult);
  rtJson.set("relay_test_ok", relayTestOk);
  rtJson.set("relay_test_ts_ack", (double)lastRelayTestTs);
  rtJson.set("relay_test_remain_sec", remainSec);
  rtJson.set("relay_a_on", relayAOn);
  rtJson.set("relay_b_on", relayBOn);
  rtJson.set("relay_c_on", relayCOn);
  rtJson.set("relay_d_on", relayDOn);
  rtJson.set("relay_e_on", lamp12vState);
  rtJson.set("voc_trk", liveVocTrk);
  rtJson.set("isc_trk", liveIscTrk);
  rtJson.set("voc_sta", liveVocSta);
  rtJson.set("isc_sta", liveIscSta);
  rtJson.set("raw_voc_trk_mv", rawVocTrkMv);
  rtJson.set("raw_voc_sta_mv", rawVocStaMv);
  rtJson.set("raw_isc_trk_mv", rawIscTrkMv);
  rtJson.set("raw_isc_sta_mv", rawIscStaMv);
  rtJson.set("zero_acs_trk_mv", zeroAcsMvTrk);
  rtJson.set("zero_acs_sta_mv", zeroAcsMvSta);
  rtJson.set("updated_at/.sv", "timestamp");
  Firebase.RTDB.updateNode(&fbdo, "/solar/voc_isc_node", &rtJson);
  lastRelayTestPushMs = millis();
  lastHeartbeatMs = millis();
}

// -------------------------------------------------------------------------
// 7B. CẬP NHẬT FIRMWARE TỪ XA QUA CLOUD (CLOUD FOTA - /solar/ota_esp2)
// -------------------------------------------------------------------------
void reportEsp2BootOtaReadiness() {
  if (otaBootStatusReported || otaInProgress) return;
  if (WiFi.status() != WL_CONNECTED || !Firebase.ready()) return;

  const esp_partition_t *running = esp_ota_get_running_partition();
  const char *partLabel = running ? running->label : "unknown";

  FirebaseJson bootOta;
  bootOta.set("fota_ready", true);
  bootOta.set("current_version", VOC_ISC_FIRMWARE_VERSION);
  bootOta.set("partition", partLabel);
  bootOta.set("ip", WiFi.localIP().toString());
  bootOta.set("rssi", WiFi.RSSI());
  bootOta.set("free_heap", (int)ESP.getFreeHeap());
  bootOta.set("updated_at/.sv", "timestamp");

  if (Firebase.RTDB.updateNode(&fbdo, "/solar/ota_esp2", &bootOta)) {
    otaBootStatusReported = true;
    Serial.printf(">> [FOTA READY] Da bao trang thai len /solar/ota_esp2 (FW %s, Part %s, Heap %uB, RSSI %ddBm)\n",
                  VOC_ISC_FIRMWARE_VERSION, partLabel, (unsigned)ESP.getFreeHeap(), WiFi.RSSI());
  }
}

bool eraseVerifyBlock64K(const esp_partition_t *part, size_t blkOff,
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

bool writeVerifyChunk(const esp_partition_t *part, size_t offset,
                      const uint8_t *data, size_t len, uint8_t *verifyBuf,
                      uint32_t &retryCounter) {
  for (int attempt = 1; attempt <= 5; attempt++) {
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
    Serial.println(">> [FOTA ERROR] URL FOTA khong hop le -> Tu choi nap!");
    if (WiFi.status() == WL_CONNECTED && Firebase.ready()) {
      FirebaseJson errOta;
      errOta.set("trigger", false);
      errOta.set("status", "FAILED");
      errOta.set("error", "Invalid FOTA URL");
      errOta.set("current_version", VOC_ISC_FIRMWARE_VERSION);
      errOta.set("target_version", targetVersion);
      errOta.set("updated_at/.sv", "timestamp");
      Firebase.RTDB.updateNode(&fbdo, "/solar/ota_esp2", &errOta);
    }
    return;
  }

  otaInProgress = true;

  // 1. Ngat an toan toan bo 5 Relay (A/B/C/D & E) truoc khi ghi Flash
  forceAllRelaysOff();
  setLamp12vRelay(false);

  Serial.println("\n=======================================================");
  Serial.println(">> [ESP2 FOTA START] Nhan lenh cap nhat firmware tu xa qua Cloud!");
  Serial.printf(">> URL          : %s\n", trimmedUrl.c_str());
  Serial.printf(">> Phien ban    : %s -> %s\n",
                VOC_ISC_FIRMWARE_VERSION,
                targetVersion.length() > 0 ? targetVersion.c_str() : "(khong ro)");
  Serial.printf(">> Free Heap    : %u bytes | WiFi RSSI: %d dBm\n",
                (unsigned)ESP.getFreeHeap(), WiFi.RSSI());
  Serial.println("=======================================================");

  // 2. Bao trang thai DOWNLOADING len /solar/ota_esp2 truoc khi dong session BearSSL
  if (WiFi.status() == WL_CONNECTED && Firebase.ready()) {
    FirebaseJson otaStatus;
    otaStatus.set("trigger", false);
    otaStatus.set("status", "DOWNLOADING");
    otaStatus.set("progress", 0);
    otaStatus.set("current_version", VOC_ISC_FIRMWARE_VERSION);
    otaStatus.set("target_version", targetVersion);
    otaStatus.set("url", trimmedUrl);
    otaStatus.set("error", "");
    otaStatus.set("free_heap_before", (int)ESP.getFreeHeap());
    otaStatus.set("rssi", WiFi.RSSI());
    otaStatus.set("updated_at/.sv", "timestamp");
    Firebase.RTDB.updateNode(&fbdo, "/solar/ota_esp2", &otaStatus);
  }

  // 3. Giai phong RAM BearSSL cua Firebase truoc khi mo WiFiClientSecure (mbedTLS ~50KB)
  fbdo.clear();
  fbPoll.clear();
  delay(50);
  Serial.printf(">> [FOTA HEAP] Sau dong Firebase SSL -> FreeHeap=%uB, MaxAlloc=%uB\n",
                (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());

  // 4. Go Watchdog trong thoi gian xoa/tai/ghi Flash tranh reset oan khi chip S25FL128S xoa lau
  esp_task_wdt_reset();
  esp_task_wdt_delete(NULL);

  // 5. Engine Cloud FOTA 64KB verify-on-erase & verify-on-write (tuong thich S25FL128S 01:2018)
  const esp_partition_t *updatePart = esp_ota_get_next_update_partition(NULL);
  bool fotaOk = false;
  String failReason = "";
  size_t totalSize = 0;
  size_t bytesWritten = 0;
  uint32_t eraseRetries = 0;
  uint32_t writeRetries = 0;

  uint8_t *chunkBuf = (uint8_t *)malloc(4096UL);
  uint8_t *verifyBuf = (uint8_t *)malloc(4096UL);

  if (!updatePart) {
    failReason = "No next OTA partition found";
  } else if (!chunkBuf || !verifyBuf) {
    failReason = "Out of heap for 4KB OTA buffers";
  } else {
    bool isHttps = trimmedUrl.startsWith("https://");
    int contentLen = -1;
    int headCode = 0;

    // Pha 1: HTTP HEAD lay dung luong chinh xac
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
      if (headCode != HTTP_CODE_OK || contentLen <= 4096 ||
          (size_t)contentLen > updatePart->size) {
        char buf[96];
        snprintf(buf, sizeof(buf), "Invalid HEAD code=%d size=%d partMax=%u",
                 headCode, contentLen, (unsigned)updatePart->size);
        failReason = buf;
      } else {
        totalSize = (size_t)contentLen;
      }
    }

    // Pha 2: Pre-erase toan bo block 64KB + xac minh 0xFF truoc khi mo luong GET
    if (failReason.length() == 0) {
      size_t eraseSize = (totalSize + 0xFFFFUL) & ~0xFFFFUL;
      if (eraseSize > updatePart->size) {
        failReason = "Aligned erase size exceeds OTA partition";
      } else {
        Serial.printf(">> [FOTA ERASE] Xoa %u KB (%s @ 0x%06X) theo block 64KB...\n",
                      (unsigned)(eraseSize / 1024UL), updatePart->label,
                      (unsigned)updatePart->address);
        for (size_t blkOff = 0; blkOff < eraseSize; blkOff += 0x10000UL) {
          if (!eraseVerifyBlock64K(updatePart, blkOff, verifyBuf, eraseRetries)) {
            char buf[64];
            snprintf(buf, sizeof(buf), "64KB erase verify failed at 0x%06X",
                     (unsigned)(updatePart->address + blkOff));
            failReason = buf;
            break;
          }
        }
        if (failReason.length() == 0) {
          Serial.printf(">> [FOTA ERASE OK] Da xac minh 0xFF sach se (erase_retries=%lu)\n",
                        (unsigned long)eraseRetries);
        }
      }
    }

    // Pha 3: HTTP GET stream theo tung block 4KB va xac minh bit-for-bit sau khi ghi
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
                writeOk = writeVerifyChunk(updatePart, 16, chunkBuf + 16,
                                           bufFill - 16, verifyBuf, writeRetries);
              } else {
                writeOk = writeVerifyChunk(updatePart, bytesWritten, chunkBuf,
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
                Serial.printf(">> [ESP2 FOTA] Tai & xac minh: %d%% (%u / %u B | wr_retry=%lu)\n",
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

    // Pha 4: Ghi 16 byte header (magic 0xE9) & kich hoat phan vung boot moi
    if (failReason.length() == 0) {
      if (!writeVerifyChunk(updatePart, 0, first16, 16, verifyBuf, writeRetries)) {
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

  // 6. Khoi phuc lai buffer Firebase & ghi ket qua cuoi len /solar/ota_esp2
  fbdo.setBSSLBufferSize(4096, 2048);
  fbdo.setResponseSize(2048);
  fbPoll.setBSSLBufferSize(4096, 1024);
  fbPoll.setResponseSize(2048);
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
  finalOta.set("updated_at/.sv", "timestamp");

  if (fotaOk) {
    Serial.printf("\n>> [ESP2 FOTA SUCCESS] Ghi & xac minh 100%% (%u B, er_retry=%lu, wr_retry=%lu)!\n",
                  (unsigned)bytesWritten, (unsigned long)eraseRetries, (unsigned long)writeRetries);
    finalOta.set("status", "SUCCESS");
    finalOta.set("progress", 100);
    finalOta.set("current_version", targetVersion.length() > 0 ? targetVersion : VOC_ISC_FIRMWARE_VERSION);
    finalOta.set("error", "");
    if (WiFi.status() == WL_CONNECTED && Firebase.ready()) {
      if (!Firebase.RTDB.updateNode(&fbdo, "/solar/ota_esp2", &finalOta)) {
        delay(500);
        Firebase.ready();
        Firebase.RTDB.updateNode(&fbdo, "/solar/ota_esp2", &finalOta);
      }
    }
    delay(1200);
    Serial.println(">> [ESP2 FOTA] Khoi dong lai ESP32 #2 de chay firmware moi...");
    ESP.restart();
    return;
  } else {
    int failPct = (totalSize > 0) ? (int)((bytesWritten * 100UL) / totalSize) : 0;
    Serial.printf(">> [ESP2 FOTA ERROR] %s\n", failReason.c_str());
    finalOta.set("status", "FAILED");
    finalOta.set("progress", failPct);
    finalOta.set("current_version", VOC_ISC_FIRMWARE_VERSION);
    finalOta.set("error", failReason);
  }

  if (WiFi.status() == WL_CONNECTED && Firebase.ready()) {
    if (!Firebase.RTDB.updateNode(&fbdo, "/solar/ota_esp2", &finalOta)) {
      delay(500);
      Firebase.ready();
      Firebase.RTDB.updateNode(&fbdo, "/solar/ota_esp2", &finalOta);
    }
  }

  // 7. Phuc hoi Watchdog & trang thai hoat dong binh thuong neu khong reboot
  esp_task_wdt_add(NULL);
  esp_task_wdt_reset();
  otaInProgress = false;
  if (lampAutoDisabled) {
    setLamp12vRelay(lampManualState);
  }
}

void checkEsp2CloudFotaTrigger() {
  if (otaInProgress || measState != MEAS_IDLE || relaysCurrentlyActive ||
      relayTestState != RTEST_IDLE || relayTestPulseEActive) return;
  if (WiFi.status() != WL_CONNECTED || !Firebase.ready()) return;

  if (Firebase.RTDB.getJSON(&fbPoll, "/solar/ota_esp2")) {
    FirebaseJson &json = fbPoll.jsonObject();
    FirebaseJsonData d;

    bool trigger = false;
    json.get(d, "trigger");
    if (d.success) trigger = d.boolValue;

    if (trigger) {
      String url = "";
      json.get(d, "url");
      if (d.success) {
        url = d.stringValue;
        url.trim();
      }

      String targetVer = "";
      json.get(d, "target_version");
      if (d.success) {
        targetVer = d.stringValue;
        targetVer.trim();
      }

      // Xoa co trigger ngay lap tuc truoc khi tai de chong bootloop
      Firebase.RTDB.setBool(&fbdo, "/solar/ota_esp2/trigger", false);
      executeCloudFOTA(url, targetVer);
    }
  }
}

// -------------------------------------------------------------------------
// 8. MÁY TRẠNG THÁI ĐO VOC & ISC KHÔNG CHẶN (NON-BLOCKING FSM)
// -------------------------------------------------------------------------
void runMeasurementStateMachine() {
  unsigned long now = millis();

  // Bảo vệ phần cứng: Nếu vì bất kỳ lý do gì Relay đóng quá 2500ms -> Ngắt khẩn cấp ngay!
  if (relaysCurrentlyActive && (now - relayActiveStartMs > 2500)) {
    forceAllRelaysOff();
    Serial.println(">> [SAFETY CUTOFF] Relay dong qua 2.5s -> Ngat khan cap toan bo Relay!");
    return;
  }

  // Nếu đang trong giờ ngủ phát sinh giữa chừng -> Ngắt toàn bộ relay đo Voc/Isc ngay
  if (!isRelayAllowedToClick()) {
    if (measState != MEAS_IDLE || relaysCurrentlyActive) {
      forceAllRelaysOff();
      Serial.println(">> [SLEEP GUARD] He thong vao gio ngu -> Ngat toan bo Relay A-B-C-D ngay lap tuc!");
    }
    return;
  }

  switch (measState) {
    case MEAS_IDLE: {
      uint32_t intervalMs = relayIntervalSec * 1000UL;
      if (forceSingleTest || (now - lastCycleFinishMs >= intervalMs)) {
        forceSingleTest = false;
        // BẮT ĐẦU PHA 1: Đóng Relay A + C để ngắt tải sạc, tạo trạng thái hở mạch (Open-Circuit)
        setRelayShortCircuit(false);
        setRelayCutLoad(true);
        measStateStartMs = now;
        measState = MEAS_PHASE1_WAIT_VOC_SETTLE;
      }
      break;
    }

    case MEAS_PHASE1_WAIT_VOC_SETTLE: {
      // Đợi 250ms cho tiếp điểm Relay A+C ổn định và tụ ngõ vào xả hết
      if (now - measStateStartMs >= 250) {
        // 1. Đọc điện áp hở mạch Voc của 2 tấm pin
        float mvVocTrk = readAdcMilliVoltsFiltered(PIN_ADC_VOC_TRK);
        float mvVocSta = readAdcMilliVoltsFiltered(PIN_ADC_VOC_STA);
        rawVocTrkMv = mvVocTrk;
        rawVocStaMv = mvVocSta;

        liveVocTrk = (mvVocTrk / 1000.0f) * calVocScaleTrk;
        liveVocSta = (mvVocSta / 1000.0f) * calVocScaleSta;
        if (liveVocTrk < 0.3f) liveVocTrk = 0.0f;
        if (liveVocSta < 0.3f) liveVocSta = 0.0f;

        // 2. Tự động lấy mẫu điểm 0A (Auto-Zero Offset) của 2 cảm biến ACS712 ngay khi dòng = 0A!
        float mvZeroTrk = readAdcMilliVoltsFiltered(PIN_ADC_ISC_TRK) * calAcsDividerGain;
        float mvZeroSta = readAdcMilliVoltsFiltered(PIN_ADC_ISC_STA) * calAcsDividerGain;
        if (mvZeroTrk > 1800.0f && mvZeroTrk < 3200.0f) {
          zeroAcsMvTrk = 0.8f * zeroAcsMvTrk + 0.2f * mvZeroTrk;
        }
        if (mvZeroSta > 1800.0f && mvZeroSta < 3200.0f) {
          zeroAcsMvSta = 0.8f * zeroAcsMvSta + 0.2f * mvZeroSta;
        }

        // CHUYỂN SANG PHA 2: Đóng Relay B + D để nối ngắn mạch tấm pin qua ACS712
        setRelayShortCircuit(true);
        measStateStartMs = millis();
        measState = MEAS_PHASE2_WAIT_ISC_SETTLE;
      }
      break;
    }

    case MEAS_PHASE2_WAIT_ISC_SETTLE: {
      // Bảo vệ quá dòng tức thời mỗi vòng lặp (~5ms) khi đang đóng ngắn mạch B+D
      float instMvTrk = 0.0f;
      float instMvSta = 0.0f;
      float instITrk = readInstantAcsCurrentA(PIN_ADC_ISC_TRK, zeroAcsMvTrk, instMvTrk);
      float instISta = readInstantAcsCurrentA(PIN_ADC_ISC_STA, zeroAcsMvSta, instMvSta);
      if (instITrk > RELAY_TEST_OVERCURRENT_A || instMvTrk > 4250.0f || instMvTrk < 750.0f) {
        triggerOvercurrentSafetyTrip("Tấm Xoay (Tự động)", instITrk, instMvTrk);
        return;
      }
      if (instISta > RELAY_TEST_OVERCURRENT_A || instMvSta > 4250.0f || instMvSta < 750.0f) {
        triggerOvercurrentSafetyTrip("Tấm Cố Định (Tự động)", instISta, instMvSta);
        return;
      }

      // Đợi 200ms cho dòng ngắn mạch ổn định rồi đọc ACS712
      if (now - measStateStartMs >= 200) {
        float mvIscAdcTrk = readAdcMilliVoltsFiltered(PIN_ADC_ISC_TRK);
        float mvIscAdcSta = readAdcMilliVoltsFiltered(PIN_ADC_ISC_STA);

        // Nhân trả lại hệ số cầu chia áp 10k/20k (x1.5)
        float mvSensorTrk = mvIscAdcTrk * calAcsDividerGain;
        float mvSensorSta = mvIscAdcSta * calAcsDividerGain;
        rawIscTrkMv = mvSensorTrk;
        rawIscStaMv = mvSensorSta;

        float iscTrk = fabs(mvSensorTrk - zeroAcsMvTrk) / calAcsSensMvPerA;
        float iscSta = fabs(mvSensorSta - zeroAcsMvSta) / calAcsSensMvPerA;
        if (iscTrk < 0.03f) iscTrk = 0.0f;
        if (iscSta < 0.03f) iscSta = 0.0f;

        liveIscTrk = iscTrk;
        liveIscSta = iscSta;

        // CHUYỂN SANG PHA 3: Ngắt Relay B + D TRƯỚC để dập hồ quang ngắn mạch
        setRelayShortCircuit(false);
        measStateStartMs = millis();
        measState = MEAS_PHASE3_WAIT_ARC_RELEASE;
      }
      break;
    }

    case MEAS_PHASE3_WAIT_ARC_RELEASE: {
      // Đợi 50ms sau khi nhả B+D rồi mới nhả Relay A+C trả tấm pin về mạch sạc
      if (now - measStateStartMs >= 50) {
        setRelayCutLoad(false);
        lastCycleFinishMs = millis();
        measState = MEAS_IDLE;
        totalMeasureCycles++;

        Serial.printf(">> [VOC/ISC #%lu] TRK: Voc=%.2fV, Isc=%.3fA, T=%.1fC | STA: Voc=%.2fV, Isc=%.3fA, T=%.1fC | Chu ky: %lus | Den 12V: %s\n",
                      (unsigned long)totalMeasureCycles,
                      liveVocTrk, liveIscTrk, tempTrkValid ? liveTempTrk : 0.0f,
                      liveVocSta, liveIscSta, tempStaValid ? liveTempSta : 0.0f,
                      (unsigned long)relayIntervalSec,
                      lamp12vState ? "ON" : "OFF");

        // Đẩy kết quả đo mới nhất lên Firebase ngay sau khi hoàn tất chu kỳ (kèm ghi lịch sử 1 phút)
        pushVocIscToFirebase(true);
      }
      break;
    }
  }
}

// -------------------------------------------------------------------------
// 8A. MÁY TRẠNG THÁI TEST TỪNG RELAY AN TOÀN (KHÓA LIÊN ĐỘNG + BẢO VỆ QUÁ DÒNG)
// -------------------------------------------------------------------------
void startRelayTestCommand(const String &cmd, uint32_t durationSec, uint64_t ts) {
  if (ts == 0 || ts == lastRelayTestTs || cmd.length() == 0) return;

  lastRelayTestTs = ts;
  prefs.putULong64("rtest_ts", lastRelayTestTs);

  // Luôn ngắt toàn bộ Relay trước khi bắt đầu lệnh test mới
  forceAllRelaysOff();

  uint32_t durSec = durationSec;
  if (durSec < 3) durSec = 3;
  if (durSec > 15) durSec = 15;
  relayTestDurationMs = durSec * 1000UL;
  if (relayTestDurationMs > RELAY_TEST_MAX_HOLD_MS) {
    relayTestDurationMs = RELAY_TEST_MAX_HOLD_MS;
  }

  unsigned long now = millis();
  if (cmd.equalsIgnoreCase("off")) {
    relayTestOk = true;
    relayTestResult = "Đã ngắt an toàn tất cả Relay A-B-C-D.";
    Serial.println(">> [RELAY TEST] Nhan lenh OFF -> Da ngat an toan tat ca Relay!");
    pushRelayTestStatusToFirebase();
  } else if (cmd.equalsIgnoreCase("hold_a")) {
    setRelayA(true);
    relayTestState = RTEST_HOLD_A;
    relayTestActiveCmd = "hold_a";
    relayTestStartMs = now;
    relayTestPhaseStartMs = now;
    rtestVocV = 0.0f;
    rtestZeroMv = 0.0f;
    relayTestOk = true;
    relayTestResult = "Đang hút Relay A (G38 - Cắt tải Xoay)... Hãy kiểm tra INA226 #1 sụt tải / nghe tiếng tạch.";
    Serial.printf(">> [RELAY TEST] Bat Relay A (G38) trong %lu s...\n", (unsigned long)(relayTestDurationMs / 1000UL));
    pushRelayTestStatusToFirebase();
  } else if (cmd.equalsIgnoreCase("hold_c")) {
    setRelayC(true);
    relayTestState = RTEST_HOLD_C;
    relayTestActiveCmd = "hold_c";
    relayTestStartMs = now;
    relayTestPhaseStartMs = now;
    rtestVocV = 0.0f;
    rtestZeroMv = 0.0f;
    relayTestOk = true;
    relayTestResult = "Đang hút Relay C (G40 - Cắt tải Cố định)... Hãy kiểm tra INA226 #2 sụt tải / nghe tiếng tạch.";
    Serial.printf(">> [RELAY TEST] Bat Relay C (G40) trong %lu s...\n", (unsigned long)(relayTestDurationMs / 1000UL));
    pushRelayTestStatusToFirebase();
  } else if (cmd.equalsIgnoreCase("safe_test_b")) {
    // Luon bat Relay A truoc roi moi dong xung ngan mach Relay B
    setRelayA(true);
    relayTestState = RTEST_SAFE_B_WAIT_A;
    relayTestActiveCmd = "safe_test_b";
    relayTestStartMs = now;
    relayTestPhaseStartMs = now;
    rtestPeakIscA = 0.0f;
    rtestLastIscA = 0.0f;
    relayTestOk = true;
    relayTestResult = "Đang test an toàn Relay B (liên động Relay A + bảo vệ quá dòng >4.5A)...";
    Serial.println(">> [RELAY TEST] Khoi dong SAFE TEST RELAY B (Cat tai A truoc 250ms)...");
  } else if (cmd.equalsIgnoreCase("safe_test_d")) {
    // Luon bat Relay C truoc roi moi dong xung ngan mach Relay D
    setRelayC(true);
    relayTestState = RTEST_SAFE_D_WAIT_C;
    relayTestActiveCmd = "safe_test_d";
    relayTestStartMs = now;
    relayTestPhaseStartMs = now;
    rtestPeakIscA = 0.0f;
    rtestLastIscA = 0.0f;
    relayTestOk = true;
    relayTestResult = "Đang test an toàn Relay D (liên động Relay C + bảo vệ quá dòng >4.5A)...";
    Serial.println(">> [RELAY TEST] Khoi dong SAFE TEST RELAY D (Cat tai C truoc 250ms)...");
  } else if (cmd.equalsIgnoreCase("pulse_e")) {
    savedLampStateBeforePulse = lamp12vState;
    relayTestPulseEActive = true;
    setLamp12vRelay(true);
    relayTestState = RTEST_PULSE_E;
    relayTestActiveCmd = "pulse_e";
    relayTestStartMs = now;
    relayTestPhaseStartMs = now;
    relayTestDurationMs = RELAY_TEST_LAMP_PULSE_MS;
    relayTestOk = true;
    relayTestResult = "Đang kích thử Relay E (G42 - Đèn 12V) trong 3 giây...";
    Serial.println(">> [RELAY TEST] Nhay thu Relay E (G42 - Den 12V) trong 3s...");
    pushRelayTestStatusToFirebase();
  } else {
    relayTestOk = false;
    relayTestResult = "Lệnh test Relay không hợp lệ: " + cmd;
    pushRelayTestStatusToFirebase();
  }
}

void runRelayTestStateMachine() {
  if (relayTestState == RTEST_IDLE) return;

  unsigned long now = millis();
  char msgBuf[220];

  // Watchdog cung chong ket bat ky che do test nao qua 16s
  if ((relayTestState != RTEST_HOLD_A && relayTestState != RTEST_HOLD_C && (now - relayTestStartMs > 5000UL)) ||
      (now - relayTestStartMs > RELAY_TEST_MAX_HOLD_MS + 1000UL)) {
    forceAllRelaysOff();
    relayTestOk = false;
    relayTestResult = "An toàn: Đã tự nhả Relay do vượt thời gian giữ tối đa.";
    pushRelayTestStatusToFirebase();
    return;
  }

  switch (relayTestState) {
    case RTEST_HOLD_A: {
      if (now - relayTestPhaseStartMs >= 250UL && (lastRelayTestPushMs == 0 || (now - lastRelayTestPushMs >= 2000UL))) {
        float mvVoc = readAdcMilliVoltsFiltered(PIN_ADC_VOC_TRK);
        rawVocTrkMv = mvVoc;
        float vTrk = (mvVoc / 1000.0f) * calVocScaleTrk;
        if (vTrk < 0.3f) vTrk = 0.0f;
        liveVocTrk = vTrk;
        rtestVocV = vTrk;

        float mvZero = readAdcMilliVoltsFiltered(PIN_ADC_ISC_TRK) * calAcsDividerGain;
        rtestZeroMv = mvZero;
        if (mvZero > 1800.0f && mvZero < 3200.0f) {
          zeroAcsMvTrk = 0.8f * zeroAcsMvTrk + 0.2f * mvZero;
        }
        pushRelayTestStatusToFirebase();
      }
      if (now - relayTestStartMs >= relayTestDurationMs) {
        float mvVoc = readAdcMilliVoltsFiltered(PIN_ADC_VOC_TRK);
        rawVocTrkMv = mvVoc;
        float vTrk = (mvVoc / 1000.0f) * calVocScaleTrk;
        if (vTrk < 0.3f) vTrk = 0.0f;
        liveVocTrk = vTrk;
        float mvZero = readAdcMilliVoltsFiltered(PIN_ADC_ISC_TRK) * calAcsDividerGain;

        setRelayA(false);
        relayTestState = RTEST_IDLE;
        relayTestActiveCmd = "idle";
        relayTestOk = true;
        snprintf(msgBuf, sizeof(msgBuf),
                 "OK Relay A (G38 - Cắt tải Xoay): Đã hút %lus → Nhả an toàn | Voc_trk=%.2fV, Zero_ACS=%.0fmV",
                 (unsigned long)(relayTestDurationMs / 1000UL), vTrk, mvZero);
        relayTestResult = String(msgBuf);
        Serial.printf(">> [RELAY TEST DONE] %s\n", msgBuf);
        pushRelayTestStatusToFirebase();
      }
      break;
    }

    case RTEST_HOLD_C: {
      if (now - relayTestPhaseStartMs >= 250UL && (lastRelayTestPushMs == 0 || (now - lastRelayTestPushMs >= 2000UL))) {
        float mvVoc = readAdcMilliVoltsFiltered(PIN_ADC_VOC_STA);
        rawVocStaMv = mvVoc;
        float vSta = (mvVoc / 1000.0f) * calVocScaleSta;
        if (vSta < 0.3f) vSta = 0.0f;
        liveVocSta = vSta;
        rtestVocV = vSta;

        float mvZero = readAdcMilliVoltsFiltered(PIN_ADC_ISC_STA) * calAcsDividerGain;
        rtestZeroMv = mvZero;
        if (mvZero > 1800.0f && mvZero < 3200.0f) {
          zeroAcsMvSta = 0.8f * zeroAcsMvSta + 0.2f * mvZero;
        }
        pushRelayTestStatusToFirebase();
      }
      if (now - relayTestStartMs >= relayTestDurationMs) {
        float mvVoc = readAdcMilliVoltsFiltered(PIN_ADC_VOC_STA);
        rawVocStaMv = mvVoc;
        float vSta = (mvVoc / 1000.0f) * calVocScaleSta;
        if (vSta < 0.3f) vSta = 0.0f;
        liveVocSta = vSta;
        float mvZero = readAdcMilliVoltsFiltered(PIN_ADC_ISC_STA) * calAcsDividerGain;

        setRelayC(false);
        relayTestState = RTEST_IDLE;
        relayTestActiveCmd = "idle";
        relayTestOk = true;
        snprintf(msgBuf, sizeof(msgBuf),
                 "OK Relay C (G40 - Cắt tải Cố định): Đã hút %lus → Nhả an toàn | Voc_sta=%.2fV, Zero_ACS=%.0fmV",
                 (unsigned long)(relayTestDurationMs / 1000UL), vSta, mvZero);
        relayTestResult = String(msgBuf);
        Serial.printf(">> [RELAY TEST DONE] %s\n", msgBuf);
        pushRelayTestStatusToFirebase();
      }
      break;
    }

    case RTEST_SAFE_B_WAIT_A: {
      if (now - relayTestPhaseStartMs >= 250UL) {
        float mvVoc = readAdcMilliVoltsFiltered(PIN_ADC_VOC_TRK);
        rawVocTrkMv = mvVoc;
        rtestVocV = (mvVoc / 1000.0f) * calVocScaleTrk;
        if (rtestVocV < 0.3f) rtestVocV = 0.0f;
        liveVocTrk = rtestVocV;

        rtestZeroMv = readAdcMilliVoltsFiltered(PIN_ADC_ISC_TRK) * calAcsDividerGain;
        if (rtestZeroMv < 1500.0f || rtestZeroMv > 3500.0f) {
          setRelayA(false);
          relayTestState = RTEST_IDLE;
          relayTestActiveCmd = "idle";
          relayTestOk = false;
          snprintf(msgBuf, sizeof(msgBuf),
                   "HỦY TEST RELAY B! ACS712 #2 lệch điểm 0 (%.0fmV ngoài 1500..3500mV) — Kiểm tra lại cầu chia áp 10k/20k!",
                   rtestZeroMv);
          relayTestResult = String(msgBuf);
          Serial.printf(">> [RELAY TEST ABORT] %s\n", msgBuf);
          pushRelayTestStatusToFirebase();
          return;
        }
        zeroAcsMvTrk = rtestZeroMv;
        setRelayB(true);
        relayTestPhaseStartMs = millis();
        relayTestState = RTEST_SAFE_B_PULSE;
      }
      break;
    }

    case RTEST_SAFE_B_PULSE: {
      float sensorMv = 0.0f;
      float instI = readInstantAcsCurrentA(PIN_ADC_ISC_TRK, rtestZeroMv, sensorMv);
      if (instI > rtestPeakIscA) rtestPeakIscA = instI;
      rtestLastIscA = instI;
      rawIscTrkMv = sensorMv;

      if (instI > RELAY_TEST_OVERCURRENT_A || sensorMv > 4250.0f || sensorMv < 750.0f) {
        triggerOvercurrentSafetyTrip("Relay B (Tấm Xoay)", instI, sensorMv);
        return;
      }

      if (now - relayTestPhaseStartMs >= RELAY_TEST_SHORT_MS) {
        float mvIscAdc = readAdcMilliVoltsFiltered(PIN_ADC_ISC_TRK);
        float mvSensor = mvIscAdc * calAcsDividerGain;
        rawIscTrkMv = mvSensor;
        float iscFinal = fabs(mvSensor - rtestZeroMv) / calAcsSensMvPerA;
        if (iscFinal < 0.03f) iscFinal = 0.0f;
        liveIscTrk = iscFinal;
        rtestLastIscA = iscFinal;

        setRelayB(false);
        relayTestPhaseStartMs = millis();
        relayTestState = RTEST_SAFE_B_ARC;
      }
      break;
    }

    case RTEST_SAFE_B_ARC: {
      if (now - relayTestPhaseStartMs >= 50UL) {
        setRelayA(false);
        relayTestState = RTEST_IDLE;
        relayTestActiveCmd = "idle";
        relayTestOk = true;
        snprintf(msgBuf, sizeof(msgBuf),
                 "OK Relay B (G41 + liên động A): Voc_trk=%.2fV | Isc_trk=%.2fA (đỉnh %.2fA) — Đã nhả an toàn!",
                 rtestVocV, rtestLastIscA, rtestPeakIscA);
        relayTestResult = String(msgBuf);
        Serial.printf(">> [RELAY TEST DONE] %s\n", msgBuf);
        pushRelayTestStatusToFirebase();
      }
      break;
    }

    case RTEST_SAFE_D_WAIT_C: {
      if (now - relayTestPhaseStartMs >= 250UL) {
        float mvVoc = readAdcMilliVoltsFiltered(PIN_ADC_VOC_STA);
        rawVocStaMv = mvVoc;
        rtestVocV = (mvVoc / 1000.0f) * calVocScaleSta;
        if (rtestVocV < 0.3f) rtestVocV = 0.0f;
        liveVocSta = rtestVocV;

        rtestZeroMv = readAdcMilliVoltsFiltered(PIN_ADC_ISC_STA) * calAcsDividerGain;
        if (rtestZeroMv < 1500.0f || rtestZeroMv > 3500.0f) {
          setRelayC(false);
          relayTestState = RTEST_IDLE;
          relayTestActiveCmd = "idle";
          relayTestOk = false;
          snprintf(msgBuf, sizeof(msgBuf),
                   "HỦY TEST RELAY D! ACS712 #1 lệch điểm 0 (%.0fmV ngoài 1500..3500mV) — Kiểm tra lại cầu chia áp 10k/20k!",
                   rtestZeroMv);
          relayTestResult = String(msgBuf);
          Serial.printf(">> [RELAY TEST ABORT] %s\n", msgBuf);
          pushRelayTestStatusToFirebase();
          return;
        }
        zeroAcsMvSta = rtestZeroMv;
        setRelayD(true);
        relayTestPhaseStartMs = millis();
        relayTestState = RTEST_SAFE_D_PULSE;
      }
      break;
    }

    case RTEST_SAFE_D_PULSE: {
      float sensorMv = 0.0f;
      float instI = readInstantAcsCurrentA(PIN_ADC_ISC_STA, rtestZeroMv, sensorMv);
      if (instI > rtestPeakIscA) rtestPeakIscA = instI;
      rtestLastIscA = instI;
      rawIscStaMv = sensorMv;

      if (instI > RELAY_TEST_OVERCURRENT_A || sensorMv > 4250.0f || sensorMv < 750.0f) {
        triggerOvercurrentSafetyTrip("Relay D (Tấm Cố Định)", instI, sensorMv);
        return;
      }

      if (now - relayTestPhaseStartMs >= RELAY_TEST_SHORT_MS) {
        float mvIscAdc = readAdcMilliVoltsFiltered(PIN_ADC_ISC_STA);
        float mvSensor = mvIscAdc * calAcsDividerGain;
        rawIscStaMv = mvSensor;
        float iscFinal = fabs(mvSensor - rtestZeroMv) / calAcsSensMvPerA;
        if (iscFinal < 0.03f) iscFinal = 0.0f;
        liveIscSta = iscFinal;
        rtestLastIscA = iscFinal;

        setRelayD(false);
        relayTestPhaseStartMs = millis();
        relayTestState = RTEST_SAFE_D_ARC;
      }
      break;
    }

    case RTEST_SAFE_D_ARC: {
      if (now - relayTestPhaseStartMs >= 50UL) {
        setRelayC(false);
        relayTestState = RTEST_IDLE;
        relayTestActiveCmd = "idle";
        relayTestOk = true;
        snprintf(msgBuf, sizeof(msgBuf),
                 "OK Relay D (G39 + liên động C): Voc_sta=%.2fV | Isc_sta=%.2fA (đỉnh %.2fA) — Đã nhả an toàn!",
                 rtestVocV, rtestLastIscA, rtestPeakIscA);
        relayTestResult = String(msgBuf);
        Serial.printf(">> [RELAY TEST DONE] %s\n", msgBuf);
        pushRelayTestStatusToFirebase();
      }
      break;
    }

    case RTEST_PULSE_E: {
      if (now - relayTestStartMs >= relayTestDurationMs) {
        setLamp12vRelay(savedLampStateBeforePulse);
        relayTestPulseEActive = false;
        relayTestState = RTEST_IDLE;
        relayTestActiveCmd = "idle";
        relayTestOk = true;
        relayTestResult = "OK Relay E (G42 - Đèn 12V): Đã nháy thử 3s → Trả về trạng thái cũ.";
        Serial.println(">> [RELAY TEST DONE] Relay E (Den 12V) da nhay thu 3s xong!");
        pushRelayTestStatusToFirebase();
      }
      break;
    }

    default:
      forceAllRelaysOff();
      break;
  }
}

// -------------------------------------------------------------------------
// 8B. ĐỌC NHIỆT ĐỘ BỀ MẶT 2 TẤM PIN DS18B20 KHÔNG CHẶN (TẮT KHI NGỦ)
// -------------------------------------------------------------------------
void initTempSensors() {
  dsTrk.begin();
  dsTrk.setResolution(12);
  dsTrk.setWaitForConversion(false);
  tempTrkCount = dsTrk.getDeviceCount();

  dsSta.begin();
  dsSta.setResolution(12);
  dsSta.setWaitForConversion(false);
  tempStaCount = dsSta.getDeviceCount();

  lastTempScanMs = millis();
  Serial.printf(">> [TEMP DS18B20] TRK (GPIO %d): %u cam bien | STA (GPIO %d): %u cam bien\n",
                PIN_TEMP_TRK, (unsigned)tempTrkCount, PIN_TEMP_STA, (unsigned)tempStaCount);
}

void readSingleDs18b20(DallasTemperature &bus, const char *label, uint8_t pin,
                       uint8_t &devCount, uint8_t &failStreak,
                       bool &isValid, float &liveVal) {
  if (devCount == 0) {
    isValid = false;
    return;
  }
  float t = bus.getTempCByIndex(0);
  if (t > -20.0f && t < 110.0f && fabs(t - 85.0f) > 0.01f) {
    liveVal = isValid ? (0.7f * liveVal + 0.3f * t) : t;
    isValid = true;
    failStreak = 0;
  } else {
    failStreak++;
    if (failStreak >= 3) {
      isValid = false;
      devCount = 0; // Cho phép quét lại khi gắn hoặc nối lại cảm biến
      Serial.printf(">> [TEMP] Mat ket noi DS18B20 %s (GPIO %u) -> Chuyen che do cho quet lai\n",
                    label, (unsigned)pin);
    }
  }
}

void updatePanelTemperatures() {
  if (otaInProgress) return;

  // Ban đêm / khi hệ thống ngủ: dừng đọc và không gửi dữ liệu nhiệt độ tấm pin
  if (isSystemCurrentlySleeping()) {
    tempConvPending = false;
    tempTrkValid = false;
    tempStaValid = false;
    return;
  }

  unsigned long now = millis();

  // Quét lại mỗi 60 giây nếu có kênh chưa gắn cảm biến (hỗ trợ gắn DS18B20 sau)
  if ((tempTrkCount == 0 || tempStaCount == 0) && (now - lastTempScanMs >= 60000UL)) {
    lastTempScanMs = now;
    if (tempTrkCount == 0) {
      dsTrk.begin();
      dsTrk.setResolution(12);
      dsTrk.setWaitForConversion(false);
      tempTrkCount = dsTrk.getDeviceCount();
      if (tempTrkCount > 0) {
        tempTrkFailStreak = 0;
        Serial.printf(">> [TEMP] Phat hien DS18B20 TRK tren GPIO %d!\n", PIN_TEMP_TRK);
      }
    }
    if (tempStaCount == 0) {
      dsSta.begin();
      dsSta.setResolution(12);
      dsSta.setWaitForConversion(false);
      tempStaCount = dsSta.getDeviceCount();
      if (tempStaCount > 0) {
        tempStaFailStreak = 0;
        Serial.printf(">> [TEMP] Phat hien DS18B20 STA tren GPIO %d!\n", PIN_TEMP_STA);
      }
    }
  }

  if (tempTrkCount == 0 && tempStaCount == 0) return;

  if (!tempConvPending && (now - lastTempPollMs >= 10000UL)) {
    if (tempTrkCount > 0) dsTrk.requestTemperatures();
    if (tempStaCount > 0) dsSta.requestTemperatures();
    tempConvPending = true;
    tempConvStartMs = now;
  } else if (tempConvPending && (now - tempConvStartMs >= 800UL)) {
    readSingleDs18b20(dsTrk, "TRK", PIN_TEMP_TRK, tempTrkCount, tempTrkFailStreak, tempTrkValid, liveTempTrk);
    readSingleDs18b20(dsSta, "STA", PIN_TEMP_STA, tempStaCount, tempStaFailStreak, tempStaValid, liveTempSta);
    tempConvPending = false;
    lastTempPollMs = now;
  }
}

// -------------------------------------------------------------------------
// 9. XỬ LÝ LỆNH SERIAL CLI CHẨN ĐOÁN & HIỆU CHUẨN NHANH
// -------------------------------------------------------------------------
void handleSerialCommands() {
  if (!Serial.available()) return;
  String cmd = Serial.readStringUntil('\n');
  cmd.trim();
  if (cmd.length() == 0) return;

  if (cmd.equalsIgnoreCase("test")) {
    forceSingleTest = true;
    Serial.println(">> [CLI] Kich hoat 1 chu ky do Voc/Isc ngay lap tuc!");
  } else if (cmd.equalsIgnoreCase("lamp on")) {
    lampCliOverride = 1;
    setLamp12vRelay(true);
    Serial.println(">> [CLI] Da EP BAT Den 12V (Relay E = ON)!");
  } else if (cmd.equalsIgnoreCase("lamp off")) {
    lampCliOverride = 0;
    setLamp12vRelay(false);
    Serial.println(">> [CLI] Da EP TAT Den 12V (Relay E = OFF)!");
  } else if (cmd.equalsIgnoreCase("lamp auto")) {
    lampCliOverride = -1;
    Serial.println(">> [CLI] Da chuyen Den 12V (Relay E) ve che do TU DONG (15p BAT / 15p TAT khi ngu)!");
  } else if (cmd.equalsIgnoreCase("status")) {
    time_t stEpoch = time(nullptr);
    const esp_partition_t *running = esp_ota_get_running_partition();
    const char *partLabel = running ? running->label : "unknown";
    Serial.println("\n================ TRANG THAI NODE VOC/ISC (#2) ================");
    Serial.printf(" Firmware          : %s (Partition: %s)\n", VOC_ISC_FIRMWARE_VERSION, partLabel);
    Serial.printf(" Cloud FOTA Node   : /solar/ota_esp2\n");
    Serial.printf(" WiFi IP           : %s (RSSI: %d dBm)\n", WiFi.localIP().toString().c_str(), WiFi.RSSI());
    Serial.printf(" Free Heap         : %u bytes\n", (unsigned)ESP.getFreeHeap());
    Serial.printf(" NTP Epoch         : %ld (%s)\n", (long)stEpoch, (stEpoch > 1700000000) ? "SYNCED" : "NOT_SYNCED");
    Serial.printf(" Chu ky Relay A-D  : %lu giay\n", (unsigned long)relayIntervalSec);
    Serial.printf(" Trang thai Ngu    : %s (Vo hieu hoa ngu: %s)\n",
                  isSystemCurrentlySleeping() ? "DANG NGU (Khoa Relay A-D, Chay Den 12V 15p/15p)" : "THUC (Cho phep Relay A-D)",
                  remoteSleepDisabled ? "BAT" : "TAT");
    Serial.printf(" Den 12V (Relay E) : %s (GPIO %d)\n",
                  lamp12vState ? "DANG BAT (ON)" : "DANG TAT (OFF)", PIN_RELAY_E_LAMP12V);
    Serial.printf(" Tam Xoay (TRK)    : Voc = %.2f V | Isc = %.3f A | Temp (G%d) = %s\n",
                  liveVocTrk, liveIscTrk, PIN_TEMP_TRK,
                  tempTrkValid ? (String(liveTempTrk, 1) + " C").c_str() : "CHUA GAN");
    Serial.printf(" Tam Co Dinh (STA) : Voc = %.2f V | Isc = %.3f A | Temp (G%d) = %s\n",
                  liveVocSta, liveIscSta, PIN_TEMP_STA,
                  tempStaValid ? (String(liveTempSta, 1) + " C").c_str() : "CHUA GAN");
    if (batSensorValid) {
      Serial.printf(" Ac Quy 12V (G%d)   : %.2f V (%d%%) | raw=%.0fmV | k=%.4f\n",
                    PIN_ADC_BAT_VOLT, liveBatVolt, liveBatPct, rawBatMv, calBatScale);
    } else {
      Serial.printf(" Ac Quy 12V (G%d)   : CHUA GAN (raw=%.0fmV)\n",
                    PIN_ADC_BAT_VOLT, rawBatMv);
    }
    Serial.println("==============================================================\n");
  } else if (cmd.startsWith("calbat ")) {
    float refV = cmd.substring(7).toFloat();
    if (refV >= 6.0f && refV <= 18.0f) {
      float mv = readAdcMilliVoltsFiltered(PIN_ADC_BAT_VOLT);
      if (mv > 200.0f) {
        calBatScale = refV / (mv / 1000.0f);
        prefs.putFloat("bat_k", calBatScale);
        updateBatteryVoltage(true);
        Serial.printf(">> [CALBAT] Da luu calBatScale = %.4f (ref=%.2fV, raw=%.0fmV) -> Vbat=%.2fV (%d%%)\n",
                      calBatScale, refV, mv, liveBatVolt, liveBatPct);
      } else {
        Serial.printf(">> [CALBAT ERR] Tin hieu ADC GPIO %d qua thap (%.0fmV), kiem tra lai day noi!\n",
                      PIN_ADC_BAT_VOLT, mv);
      }
    } else {
      Serial.println(">> [CALBAT ERR] Gia tri tham chieu phai nam trong 6.0..18.0 V (vd: calbat 12.65)");
    }
  } else if (cmd.startsWith("fota ")) {
    String url = cmd.substring(5);
    url.trim();
    executeCloudFOTA(url, "CLI_TEST");
  } else if (cmd.startsWith("interval ")) {
    int sec = cmd.substring(9).toInt();
    if (sec >= 3 && sec <= 3600) {
      relayIntervalSec = (uint32_t)sec;
      prefs.putUInt("rly_sec", relayIntervalSec);
      Serial.printf(">> [CLI] Da dat chu ky nhay Relay = %lu giay!\n", (unsigned long)relayIntervalSec);
    }
  }
}

// Helper kết nối Wi-Fi luân phiên giữa mạng chính (WIFI_SSID) và mạng dự phòng 4G (WIFI_BACKUP_SSID)
static bool esp2WifiUseBackup = false;
static const char* startEsp2WiFiAttempt(bool preferPrimary) {
  const char *backupSsid = WIFI_BACKUP_SSID;
  const char *backupPass = WIFI_BACKUP_PASSWORD;
  bool hasBackup = (backupSsid[0] != '\0');
  if (!hasBackup || preferPrimary) {
    esp2WifiUseBackup = false;
  } else {
    esp2WifiUseBackup = !esp2WifiUseBackup;
  }
  const char *targetSsid = (hasBackup && esp2WifiUseBackup) ? backupSsid : WIFI_SSID;
  const char *targetPass = (hasBackup && esp2WifiUseBackup) ? backupPass : WIFI_PASSWORD;
  WiFi.begin(targetSsid, targetPass);
  return targetSsid;
}

// -------------------------------------------------------------------------
// 10. SETUP & LOOP CHÍNH
// -------------------------------------------------------------------------
void setup() {
  // BƯỚC 1: KHÓA AN TOÀN TOÀN BỘ 5 RELAY (A, B, C, D, E) NGAY KHI CẤP NGUỒN!
  pinMode(PIN_RELAY_A_CUT, OUTPUT);
  pinMode(PIN_RELAY_C_CUT, OUTPUT);
  pinMode(PIN_RELAY_B_ISC, OUTPUT);
  pinMode(PIN_RELAY_D_ISC, OUTPUT);
  pinMode(PIN_RELAY_E_LAMP12V, OUTPUT);
  forceAllRelaysOff();
  setLamp12vRelay(false);

  Serial.begin(115200);
  delay(200);
  Serial.println("\n=======================================================");
  Serial.println("  ESP32-S3 #2: NODE DO VOC, ISC & DEN 12V (RELAY E)");
  Serial.println("=======================================================");

  // BƯỚC 2: Cấu hình 5 kênh ADC1 với suy hao 11dB (đo chuẩn dải 0..3100mV)
  analogReadResolution(12);
  pinMode(PIN_ADC_VOC_TRK, INPUT);
  pinMode(PIN_ADC_ISC_TRK, INPUT);
  pinMode(PIN_ADC_VOC_STA, INPUT);
  pinMode(PIN_ADC_ISC_STA, INPUT);
  pinMode(PIN_ADC_BAT_VOLT, INPUT);
  analogSetPinAttenuation(PIN_ADC_VOC_TRK, ADC_11db);
  analogSetPinAttenuation(PIN_ADC_ISC_TRK, ADC_11db);
  analogSetPinAttenuation(PIN_ADC_VOC_STA, ADC_11db);
  analogSetPinAttenuation(PIN_ADC_ISC_STA, ADC_11db);
  analogSetPinAttenuation(PIN_ADC_BAT_VOLT, ADC_11db);

  // BƯỚC 2B: Khởi tạo 2 cảm biến nhiệt độ DS18B20 độc lập (GPIO 15 TRK, GPIO 16 STA)
  initTempSensors();

  // BƯỚC 3: Khôi phục cấu hình từ NVS Flash
  prefs.begin("voc_isc_cfg", false);
  relayIntervalSec = prefs.getUInt("rly_sec", 60);
  if (relayIntervalSec < 3 || relayIntervalSec > 3600) relayIntervalSec = 60;
  lampAutoDisabled = prefs.getBool("lamp_dis", false);
  lampManualState = prefs.getBool("lamp_man", false);
  lampOnSec = prefs.getUInt("lamp_on_s", 15 * 60);
  lampOffSec = prefs.getUInt("lamp_off_s", 15 * 60);
  if (lampOnSec < 60 || lampOnSec > 360 * 60) lampOnSec = 15 * 60;
  if (lampOffSec < 60 || lampOffSec > 360 * 60) lampOffSec = 15 * 60;
  lastLampConfigApplyTs = prefs.getULong64("lamp_app_ts", 0);
  autoMeasurePaused = prefs.getBool("auto_pause", false);
  lastRelayTestTs = prefs.getULong64("rtest_ts", 0);
  if (lampAutoDisabled) {
    setLamp12vRelay(lampManualState);
  }
  calVocScaleTrk = prefs.getFloat("voc_k_trk", 9.8386f);
  calVocScaleSta = prefs.getFloat("voc_k_sta", 9.8386f);
  calBatScale = prefs.getFloat("bat_k", 5.0000f);
  if (isnan(calBatScale) || calBatScale < 2.0f || calBatScale > 12.0f) {
    calBatScale = 5.0000f;
  }
  updateBatteryVoltage(true);
  Serial.printf(">> [NVS] Chu ky nhay Relay A-D: %lu giay | Relay E (Den 12V): BAT %lu phut / TAT %lu phut (GPIO %d)\n",
                (unsigned long)relayIntervalSec, (unsigned long)(lampOnSec / 60), (unsigned long)(lampOffSec / 60), PIN_RELAY_E_LAMP12V);

  // BƯỚC 4: Kết nối WiFi & đồng bộ giờ NTP (múi giờ Việt Nam UTC+7)
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.setSleep(false);
  startEsp2WiFiAttempt(true);
  Serial.printf(">> Dang ket noi WiFi: %s ", WIFI_SSID);
  unsigned long t0 = millis();
  while (WiFi.status() != WL_CONNECTED && (millis() - t0 < 6000)) {
    delay(250);
    Serial.print(".");
  }
  const char *esp2BackupSsid = WIFI_BACKUP_SSID;
  if (WiFi.status() != WL_CONNECTED && esp2BackupSsid[0] != '\0') {
    const char *triedBackup = startEsp2WiFiAttempt(false);
    Serial.printf("\n>> [WIFI FALLBACK] Chuyen sang Wi-Fi du phong: %s ", triedBackup);
    unsigned long t1 = millis();
    while (WiFi.status() != WL_CONNECTED && (millis() - t1 < 6000)) {
      delay(250);
      Serial.print(".");
    }
  }
  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("\n>> [WIFI OK] IP ESP32-S3 #2: %s\n", WiFi.localIP().toString().c_str());
    configTime(7 * 3600, 0, "pool.ntp.org", "time.nist.gov");
    ntpConfigured = true;
    lastNtpRetryMs = millis();
  } else {
    Serial.println("\n>> [WIFI] Chua ket noi duoc ngay, se tu dong ket noi ngam...");
  }

  // BƯỚC 5: Khởi tạo Firebase
  fbConfig.api_key = API_KEY;
  fbConfig.database_url = DATABASE_URL;
  fbConfig.signer.test_mode = true;
  fbConfig.timeout.socketConnection = 3000;
  fbConfig.timeout.serverResponse = 3000;
  Firebase.begin(&fbConfig, &auth);
  Firebase.reconnectWiFi(true);
  fbdo.setBSSLBufferSize(4096, 2048);
  fbdo.setResponseSize(2048);
  fbPoll.setBSSLBufferSize(4096, 1024);
  fbPoll.setResponseSize(2048);

  // Xac nhan firmware hien tai hop le (huy co rollback neu vua FOTA thanh cong)
  esp_ota_mark_app_valid_cancel_rollback();
  const esp_partition_t *bootPart = esp_ota_get_running_partition();
  Serial.printf(">> [BOOT] ESP32 #2 FW v%s | Partition: %s | FreeHeap: %uB\n",
                VOC_ISC_FIRMWARE_VERSION,
                bootPart ? bootPart->label : "unknown",
                (unsigned)ESP.getFreeHeap());

  // BƯỚC 6: Khởi tạo ArduinoOTA cho ESP32-S3 #2
  ArduinoOTA.setHostname("esp32-voc-isc-node");
  ArduinoOTA.setPassword("solar2026");
  ArduinoOTA.onStart([]() {
    otaInProgress = true;
    esp_task_wdt_delete(NULL); // Hủy watchdog trong lúc đang nạp OTA để không bị timeout
    forceAllRelaysOff();
    setLamp12vRelay(false);
    Serial.println("\n>> [OTA] Ngat toan bo Relay an toan & bat dau nap OTA...");
  });
  ArduinoOTA.onProgress([](unsigned int progress, unsigned int total) {
    static unsigned long lastOtaPrintMs = 0;
    if (total > 0 && (millis() - lastOtaPrintMs >= 1500 || progress == total)) {
      lastOtaPrintMs = millis();
      Serial.printf(">> [OTA] Tien do: %u%%\n", (unsigned)((progress * 100UL) / total));
    }
  });
  ArduinoOTA.onError([](ota_error_t error) {
    Serial.printf(">> [OTA ERROR] Loi [%u]\n", (unsigned)error);
    esp_task_wdt_add(NULL);
    esp_task_wdt_reset();
    otaInProgress = false;
  });
  ArduinoOTA.begin();

  // BƯỚC 7: Watchdog bảo vệ 30 giây (chống reset oan khi mạng lag)
  esp_task_wdt_init(30, true);
  esp_task_wdt_add(NULL);

  lastCycleFinishMs = millis();
  Serial.println(">> [READY] He thong do Voc/Isc, Den 12V & Cloud FOTA (/solar/ota_esp2) da san sang!\n");
}

void loop() {
  if (!otaInProgress) {
    esp_task_wdt_reset();
  }

  if (WiFi.status() == WL_CONNECTED) {
    ArduinoOTA.handle();
  }

  // Tự động phục hồi WiFi chỉ khi mất kết nối liên tục >= 30s (tránh cắt ngang bắt tay WPA2/DHCP)
  static unsigned long wifiLostSinceMs = 0;
  static unsigned long lastWifiCheckMs = 0;
  if (WiFi.status() != WL_CONNECTED) {
    if (wifiLostSinceMs == 0) wifiLostSinceMs = millis();
    if (!otaInProgress && (millis() - wifiLostSinceMs >= 30000) && (millis() - lastWifiCheckMs >= 30000)) {
      lastWifiCheckMs = millis();
      WiFi.disconnect(false);
      startEsp2WiFiAttempt(false);
    }
  } else {
    wifiLostSinceMs = 0;
    time_t nowCheck = time(nullptr);
    if (!otaInProgress && (!ntpConfigured || (nowCheck < 1700000000 && (millis() - lastNtpRetryMs >= 30000)))) {
      configTime(7 * 3600, 0, "pool.ntp.org", "time.nist.gov");
      ntpConfigured = true;
      lastNtpRetryMs = millis();
      Serial.println(">> [NTP] Kich hoat dong bo gio NTP (UTC+7)...");
    }
  }

  // Bao san sang FOTA mot lan sau khi khoi dong & kiem tra co kich hoat FOTA tu xa moi 15s (ca ngay lan dem)
  if (!otaInProgress && measState == MEAS_IDLE && !relaysCurrentlyActive &&
      WiFi.status() == WL_CONNECTED && Firebase.ready()) {
    if (!otaBootStatusReported) {
      reportEsp2BootOtaReadiness();
    }
    if (millis() - lastFotaCheckMs >= 15000) {
      lastFotaCheckMs = millis();
      checkEsp2CloudFotaTrigger();
    }
  }

  // Đồng bộ trạng thái ngủ (isSleeping, sleepDisabled) và chu kỳ Relay từ Firebase mỗi 15 giây (khi đang ở MEAS_IDLE)
  static unsigned long lastFirebaseSyncMs = 0;
  if (!otaInProgress && measState == MEAS_IDLE && (millis() - lastFirebaseSyncMs >= 15000)) {
    lastFirebaseSyncMs = millis();
    pollSystemStateAndConfig();
  }

  // Cập nhật chu trình Đèn 12V qua Relay Kênh 5 (Relay E):
  // Khi hệ thống ngủ -> 15 phút BẬT / 15 phút TẮT luân phiên cho tới sáng
  if (!otaInProgress) {
    if (measState == MEAS_IDLE) {
      updateBatteryVoltage(false);
    }
    updateNightLamp12vCycle();
  }

  // Heartbeat mỗi 20 giây (cả ngày lẫn đêm khi MEAS_IDLE) để Web luôn báo ESP2 Online (< 45s)
  if (!otaInProgress && measState == MEAS_IDLE && (millis() - lastHeartbeatMs >= 20000)) {
    lastHeartbeatMs = millis();
    pushHeartbeatToFirebase();
  }

  // Chạy máy trạng thái test từng Relay an toàn & máy trạng thái đo Voc/Isc tự động
  if (!otaInProgress) {
    runRelayTestStateMachine();
    pollRelayTestFast();
    updatePanelTemperatures();
    runMeasurementStateMachine();
  }

  // Xử lý lệnh Serial CLI
  handleSerialCommands();

  delay(5);
}
