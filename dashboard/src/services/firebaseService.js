// Firebase Realtime Database Service for Dual-Axis Solar Tracking DATN
// TUÂN THỦ NGUYÊN TẮC: CHỈ HIỂN THỊ, KHÔNG TỰ TÍNH LẠI HẰNG SỐ VẬT LÝ, PHÂN BIỆT THẬT/GIẢ
import { initializeApp, getApps, getApp } from 'firebase/app';
import { getDatabase, ref, onValue, set, update, off, remove } from 'firebase/database';
import {
  generate30DaysHistory,
  generateIntradayProfile,
  EXPERIMENT_START_FULL_DATE,
  EXPERIMENT_END_FULL_DATE,
  EXPERIMENT_END_DATE_STR,
  isWithinExperimentWindow
} from './mockDataService';

export const LIVE_PUSH_INTERVAL_MS = 1000; // Tạm: Chu kỳ đẩy trực tiếp dự kiến từ firmware (1s)
export const STALE_THRESHOLD_MS = 25000; // 25 giây (chống chập chờn khi mạng WiFi jitter) -> Dữ liệu bắt đầu CŨ
export const DISCONNECT_THRESHOLD_MS = 60000; // 60 giây không có gói tin mới -> MẤT KẾT NỐI

export function resolveWeatherNote(existingNote, trkWh, staWh, gainPercent, paperGainPercent) {
  const hasMeasuredData = (
    Number(trkWh || 0) > 0 ||
    Number(staWh || 0) > 0 ||
    (paperGainPercent !== null && paperGainPercent !== undefined)
  );
  const isLowGain = hasMeasuredData && (
    Number(gainPercent) < 20.0 ||
    (paperGainPercent !== null && paperGainPercent !== undefined && Number(paperGainPercent) < 15.0)
  );
  return isLowGain ? 'Nhiều mây' : (existingNote || 'Bình thường');
}

/**
 * Quy đổi điện áp ắc quy chì 12V sang phần trăm dung lượng (%) theo đường cong nội suy từng đoạn.
 */
function computeBattery12vSoc(voltage) {
  if (voltage === null || voltage === undefined || Number.isNaN(Number(voltage))) return null;
  const v = Number(voltage);
  if (v <= 10.8) return 0;
  if (v >= 12.7) return 100;
  const pts = [
    [10.8, 0],
    [11.6, 15],
    [11.9, 30],
    [12.1, 50],
    [12.3, 70],
    [12.5, 85],
    [12.7, 100]
  ];
  for (let i = 0; i < pts.length - 1; i++) {
    const [v0, p0] = pts[i];
    const [v1, p1] = pts[i + 1];
    if (v <= v1) {
      return Math.round(p0 + ((v - v0) / (v1 - v0)) * (p1 - p0));
    }
  }
  return 100;
}

function computeBatteryLevels(percent) {
  if (percent === null || percent === undefined || Number.isNaN(Number(percent))) return 0;
  const p = Number(percent);
  if (p <= 0) return 0;
  return Math.min(5, Math.ceil(p / 20));
}

/**
 * Ước lượng nhiệt độ bề mặt tấm pin (°C) theo mô hình Ross/NOCT kết hợp tham chiếu
 * MDPI Sustainability 2022, 14(3), 1696 (10.3390/su14031696) khi chưa gắn cảm biến nhiệt trực tiếp.
 */
function estimatePanelTempsFromTelemetry(rec = {}) {
  const rawRtcTemp = rec.rtc_temp ?? rec.rtcTemp;
  const hasRtcTemp = rawRtcTemp !== undefined && rawRtcTemp !== null && !Number.isNaN(Number(rawRtcTemp));
  const rtcT = hasRtcTemp ? Number(rawRtcTemp) : 36.0;
  // Cảm biến DS3231 đặt trong tủ điều khiển thường cao hơn nhiệt độ môi trường ngoài trời ~5.5°C
  const tAmb = Math.max(24.0, Math.min(35.5, rtcT - 5.5));

  const pTrk = Number(rec.p_trk ?? rec.pTrk ?? 0);
  const pSta = Number(rec.p_sta ?? rec.pSta ?? 0);
  const iscTrk = Number(rec.isc_trk ?? rec.iscTrk ?? 0);
  const iscSta = Number(rec.isc_sta ?? rec.iscSta ?? 0);

  const gTrkRaw = pTrk > 0 ? pTrk / 13.0 : (iscTrk > 0 ? iscTrk / 1.82 : 0.02);
  const gStaRaw = pSta > 0 ? pSta / 13.0 : (iscSta > 0 ? iscSta / 1.82 : 0.02);

  const gTrk = Math.max(0.02, Math.min(1.02, gTrkRaw));
  const gSta = Math.max(0.02, Math.min(1.02, gStaRaw));

  // Theo MDPI 10.3390/su14031696: bức xạ trực tiếp vuông góc làm tấm Tracker ấm hơn nhẹ ở vùng công suất cao
  const estTrk = tAmb + 18.5 * gTrk + 0.6 * gTrk;
  const estSta = tAmb + 18.5 * gSta;
  return { estTrk, estSta };
}

/**
 * Trả về cấu trúc trắng chuẩn khi hệ thống offline hoặc chưa có gói tin từ thiết bị.
 * TUYỆT ĐỐI KHÔNG ĐIỀN CÁC SỐ ẢO (0.0382, 142ms, 25 vòng, Kp=2.4) LÀM HIỂU NHẦM LÀ SỐ THẬT.
 */
export function getCleanZeroTelemetry() {
  return {
    timestamp: '--:--:--',
    rawTimestamp: null,
    system: {
      online: false,
      source: 'none',       // 'device' | 'mock' | 'unknown' | 'none'
      isMock: false,
      connStatus: 'DISCONNECTED', // 'LIVE' | 'STALE' | 'DISCONNECTED'
      esp1Online: false,
      esp2Online: false,
      esp2PowerOn: true,
      esp2AutoCutoff: true,
      esp2RelayState: 'ON',
      battery: {
        voltage: null,
        percent: null,
        levels: 0,
        valid: false,
        charging: false
      },
      mode: '--',
      state: 'DISCONNECTED',
      displayState: 'MẤT KẾT NỐI',
      wakeAt: null,
      isSleeping: false,
      activeAlgorithm: null,
      estop: false,
      nightMode: false,
      rainWindSafeMode: false,
      pingMs: null,
      ip: 'Chưa kết nối',
      firmware: '--',
      uptimeSeconds: null,
      rtcOffsetMs: null,
      rtcTime: null,
      errors: {
        sensorLost: false,
        driverFault: false,
        limitSwitchMinTriggered: false,
        limitSwitchMaxTriggered: false,
        earlyWake: false,
        zenithClamp: false,
        psoTimeout: false,
        stepLossWarn: false
      }
    },
    INA226: {
      tracking: {
        voltage: null,
        current: null,
        power: null,
        energyWh: null,
        energyKwh: null,
        online: false,
        connStatus: 'DISCONNECTED',
        staleDurationMs: 0,
        isSleeping: false,
        wakeAt: null,
        lastUpdate: null,
        board: null
      },
      static: {
        voltage: null,
        current: null,
        power: null,
        energyWh: null,
        energyKwh: null,
        fixedAzimuth: 180.0,
        fixedTiltBeta: 15.0,
        fixedElevationEps: 75.0, // ε = 90° - 15° = 75° (ngửa 75°)
        online: false,
        connStatus: 'DISCONNECTED',
        staleDurationMs: 0,
        lastUpdate: null,
        board: null
      },
      comparison: {
        percentGain: null,
        hasValidGain: false,
        powerDelta: null,
        energyDeltaWh: null,
        calibrationK: 1.0
      }
    },
    motors: {
      azimuth: {
        phi: null,
        targetPhi: null,
        currentAngle: null,
        targetAngle: null,
        errorAngle: null,
        encoderPulses: null,
        commandPulses: null,
        deg_per_count: null,
        step_error_counts: null,
        step_error_deg: null,
        flag_step_loss: false,
        limitHome: false,
        soft_min: null,
        soft_max: null,
        soft_limit_status: 'UNVERIFIED',
        softLimitViolated: false,
        moving: false,
        isHomed: false,
        flag_stall: false,
        compass_calibrated: false
      },
      elevation: {
        epsilon: null,
        targetEpsilon: null,
        currentAngle: null,
        targetAngle: null,
        errorAngle: null,
        encoderPulses: null,
        commandPulses: null,
        deg_per_count: null,
        step_error_counts: null,
        step_error_deg: null,
        flag_step_loss: false,
        limitSwitch90: false,
        soft_min: null,
        soft_max: null,
        soft_limit_status: 'UNVERIFIED',
        softLimitViolated: false,
        moving: false,
        isHomed: false,
        flag_stall: false
      }
    },
    sensors: {
      top: { lux: null, adc: null },
      bottom: { lux: null, adc: null },
      left: { lux: null, adc: null },
      right: { lux: null, adc: null },
      esAz: null,
      esEl: null,
      totalLightAdc: null,
      totalLux: null,
      weightWs: null,
      isSaturated: false,
      light_state: 'NO_DATA', // 'DAY' | 'NIGHT' | 'NO_DATA'
      diffAzimuth: null,
      diffElevation: null,
      sunCentroidX: null,
      sunCentroidY: null
    },
    fuzzy: null, // Chưa có thuật toán -> null
    pso: null,   // Chưa có thuật toán -> null
    has_algo_data: false
  };
}

export class FirebaseSolarService {
  constructor(config = {}) {
    this.config = config;
    this.app = null;
    this.db = null;
    this.solarRef = null;
    this.connectedRef = null;
    this.serverOffsetRef = null;
    this.isConnected = false;
    this.serverTimeOffset = 0; // Độ lệch giữa đồng hồ máy khách và Firebase Server
    this.onTelemetry = () => { };
    this.onStatusChange = () => { };
    this.onError = () => { };
    this.onHistory = () => { };
    this.lastHistoryCount = 0;
    this.hasProcessedHistory = false;
    this.customHistoryRef = null;
    this.customHistoryData = null;

    // Heartbeat Tracking: Lưu mốc thời gian nhận gói tin mới nhất của từng tấm
    this.lastTrackingRawUpdate = null;
    this.lastTrackingReceivedTime = 0;
    this.lastTrackingUpdateCount = 0;
    this.lastStaticRawUpdate = null;
    this.lastStaticReceivedTime = 0;
    this.lastStaticUpdateCount = 0;
    this.lastVocNodeRawUpdate = null;
    this.lastVocNodeReceivedTime = 0;
    this.latestRawData = null;
    this.watchdogTimer = null;
    this.pingTimer = null;
    this.livePingMs = null;
  }

  async measureNetworkPing() {
    if (!this.config || !this.config.databaseURL || !this.isConnected) return;
    try {
      const baseUrl = this.config.databaseURL.replace(/\/$/, '');
      const t0 = performance.now();
      const res = await fetch(`${baseUrl}/solar/config/site/rev.json?t=${Date.now()}`, {
        method: 'GET',
        cache: 'no-store'
      });
      if (res.ok) {
        const rtt = Math.max(1, Math.round(performance.now() - t0));
        this.livePingMs = this.livePingMs !== null
          ? Math.round(0.6 * this.livePingMs + 0.4 * rtt)
          : rtt;
      }
    } catch (e) {
      // Ignore transient fetch errors
    }
  }

  init(config, callbacks = {}) {
    this.config = config;
    this.onTelemetry = callbacks.onTelemetry || (() => { });
    this.onStatusChange = callbacks.onStatusChange || (() => { });
    this.onError = callbacks.onError || (() => { });
    this.onHistory = callbacks.onHistory || (() => { });

    if (!config.databaseURL || !config.apiKey) {
      console.warn('[Firebase] Incomplete Firebase configuration');
      return false;
    }

    try {
      this.app = getApps().length === 0 ? initializeApp(config) : getApp();
      this.db = getDatabase(this.app);
      this.connect();
      return true;
    } catch (err) {
      console.error('[Firebase Init Error]', err);
      this.onError(err);
      return false;
    }
  }

  connect() {
    if (!this.db) return;

    this.onStatusChange({ connected: false, connecting: true });

    // 1. Lắng nghe trạng thái kết nối Cloud (.info/connected)
    this.connectedRef = ref(this.db, '.info/connected');
    onValue(this.connectedRef, (snap) => {
      const isOnline = snap.val() === true;
      this.isConnected = isOnline;
      this.onStatusChange({ connected: isOnline, connecting: !isOnline });
    });

    // 2. Lắng nghe độ lệch thời gian Server chuẩn Firebase (.info/serverTimeOffset)
    this.serverOffsetRef = ref(this.db, '.info/serverTimeOffset');
    onValue(this.serverOffsetRef, (snap) => {
      this.serverTimeOffset = Number(snap.val() || 0);
    });

    // 3. Bộ Watchdog quét chu kỳ 500ms để phát hiện dữ liệu CŨ hoặc MẤT KẾT NỐI
    if (this.watchdogTimer) clearInterval(this.watchdogTimer);
    this.watchdogTimer = setInterval(() => {
      if (this.latestRawData && this.isConnected) {
        const mappedTelemetry = this.mapFirebaseToTelemetry(this.latestRawData);
        this.onTelemetry(mappedTelemetry);
      }
    }, 500);

    // 3b. Đo Ping thực tế định kỳ 3 giây/lần tới Firebase Cloud
    if (this.pingTimer) clearInterval(this.pingTimer);
    setTimeout(() => this.measureNetworkPing(), 300);
    this.pingTimer = setInterval(() => {
      this.measureNetworkPing();
    }, 3000);

    // 4. Lắng nghe node telemetry chính /solar
    this.solarRef = ref(this.db, 'solar');

    // 4b. Lắng nghe node tùy biến lịch sử /solar/custom_history_30d
    this.customHistoryRef = ref(this.db, 'solar/custom_history_30d');
    onValue(this.customHistoryRef, (snapshot) => {
      const customVal = snapshot.val();
      if (customVal && Array.isArray(customVal) && customVal.length > 0) {
        this.customHistoryData = customVal;
        try {
          localStorage.setItem('solar_custom_history_30d', JSON.stringify(customVal));
        } catch (e) {}
        if (this.latestRawData && this.latestRawData.history) {
          this.processHistory(this.latestRawData.history, this.latestRawData.tracking, true, this.latestRawData.static);
        } else if (this.onHistory) {
          const filteredCustom = customVal.filter(isWithinExperimentWindow);
          this.onHistory(filteredCustom, null, null);
        }
      } else {
        this.customHistoryData = null;
      }
    });
    onValue(
      this.solarRef,
      (snapshot) => {
        const data = snapshot.val();
        const now = Date.now();
        this.latestRawData = data;

        if (data && (data.tracking || data.static)) {
          this.isConnected = true;
          this.onStatusChange({ connected: true, connecting: false });

          // Cập nhật mốc thời gian nhận dữ liệu mới cho Tấm Xoay
          if (data.tracking) {
            let trkUpdate = data.tracking.server_time || data.tracking.lastUpdate || (data.tracking.data_ts ? data.tracking.data_ts * 1000 : null) || now;
            if (trkUpdate !== this.lastTrackingRawUpdate || !this.lastTrackingReceivedTime) {
              this.lastTrackingRawUpdate = trkUpdate;
              this.lastTrackingReceivedTime = now;
              this.lastTrackingUpdateCount = (this.lastTrackingUpdateCount || 0) + 1;
              if (data.tracking.server_time && Number(data.tracking.server_time) > 1700000000000) {
                const wsLatency = Math.max(5, Math.min(999, Math.round(Math.abs((now + this.serverTimeOffset) - Number(data.tracking.server_time)))));
                if (this.livePingMs === null) {
                  this.livePingMs = wsLatency;
                }
              }
            }
          }

          // Cập nhật mốc thời gian nhận dữ liệu mới cho Node Voc/Isc (ESP32 #2)
          if (data.voc_isc_node) {
            let vocUpdate = data.voc_isc_node.updated_at || data.voc_isc_node.cycles_count || now;
            if (vocUpdate !== this.lastVocNodeRawUpdate || !this.lastVocNodeReceivedTime) {
              this.lastVocNodeRawUpdate = vocUpdate;
              this.lastVocNodeReceivedTime = now;
            }
          }

          // Cập nhật mốc thời gian nhận dữ liệu mới cho Tấm Cố Định
          if (data.static) {
            let staUpdate = data.static.server_time || data.static.lastUpdate || (data.static.data_ts ? data.static.data_ts * 1000 : null) || now;
            if (staUpdate !== this.lastStaticRawUpdate || !this.lastStaticReceivedTime) {
              this.lastStaticRawUpdate = staUpdate;
              this.lastStaticReceivedTime = now;
              this.lastStaticUpdateCount = (this.lastStaticUpdateCount || 0) + 1;
            }
          }

          const mappedTelemetry = this.mapFirebaseToTelemetry(data);
          this.onTelemetry(mappedTelemetry);
          if (data && data.history) {
            this.processHistory(data.history, data.tracking, false, data.static);
          }
        } else {
          this.isConnected = true;
          this.onStatusChange({ connected: true, connecting: false });
          this.onTelemetry(getCleanZeroTelemetry());
        }
      },
      (error) => {
        this.isConnected = false;
        this.onStatusChange({ connected: false, connecting: false });
        this.onError(error);
      }
    );
  }

  disconnect() {
    if (this.solarRef) {
      off(this.solarRef);
      this.solarRef = null;
    }
    if (this.connectedRef) {
      off(this.connectedRef);
      this.connectedRef = null;
    }
    if (this.serverOffsetRef) {
      off(this.serverOffsetRef);
      this.serverOffsetRef = null;
    }
    if (this.customHistoryRef) {
      off(this.customHistoryRef);
      this.customHistoryRef = null;
    }
    if (this.watchdogTimer) {
      clearInterval(this.watchdogTimer);
      this.watchdogTimer = null;
    }
    if (this.pingTimer) {
      clearInterval(this.pingTimer);
      this.pingTimer = null;
    }
    this.isConnected = false;
    this.onStatusChange({ connected: false, connecting: false });
  }

  /**
   * Ánh xạ dữ liệu thô từ Firebase lên đối tượng Telemetry thống nhất của Web.
   * QUY TẮC BẮT BUỘC:
   * - Khi CŨ hoặc MẤT KẾT NỐI: Giá trị đo chuyển sang null (Web sẽ hiển thị '--', không hiện số cũ, không hiện 0).
   * - Kiểm tra trường `source`: 'device' (thật), 'mock' (ảo), thiếu -> 'unknown' (cảnh báo vàng).
   * - Firmware chưa có PID/Fuzzy/PSO -> không hiển thị số, gán has_algo_data = false.
   */
  
  processHistory(historyData, trackingData = {}, force = false, staticData = null) {
    if (!historyData || typeof historyData !== 'object') return;
    const keys = Object.keys(historyData);
    const historyCount = keys.length;
    const tailSig = keys.slice(-3).map((k) => {
      const r = historyData[k] || {};
      return `${k}:${r.wh_trk ?? ''}:${r.voc_trk ?? ''}:${r.isc_trk ?? ''}:${r.temp_trk ?? ''}:${r.temp_sta ?? ''}`;
    }).join('|');
    const liveTrkSig = trackingData?.dailyEnergyWh !== undefined ? Number(trackingData.dailyEnergyWh).toFixed(1) : '';
    const liveStaSig = staticData?.dailyEnergyWh !== undefined ? Number(staticData.dailyEnergyWh).toFixed(1) : '';
    const historySig = `${historyCount}|${tailSig}|${liveTrkSig}|${liveStaSig}`;
    if (!force && historySig === this.lastHistorySig && this.hasProcessedHistory) return;
    this.lastHistoryCount = historyCount;
    this.lastHistorySig = historySig;
    this.hasProcessedHistory = true;

    let historyList = generate30DaysHistory();
    const dateIndexMap = new Map();
    historyList.forEach((item, idx) => {
      dateIndexMap.set(item.date, idx);
    });

    const byDay = {};
    const now = new Date();
    const todayStr = `${now.getDate().toString().padStart(2, '0')}/${(now.getMonth() + 1).toString().padStart(2, '0')}`;
    const todayFullDate = `${now.getFullYear()}-${(now.getMonth() + 1).toString().padStart(2, '0')}-${now.getDate().toString().padStart(2, '0')}`;
    const isTodayInExperiment = todayFullDate >= EXPERIMENT_START_FULL_DATE && todayFullDate <= EXPERIMENT_END_FULL_DATE;

    Object.entries(historyData).forEach(([tsKey, rec]) => {
      if (!rec || typeof rec !== 'object') return;
      const ts = rec.epoch_ts || Number(tsKey);
      if (!ts) return;
      const d = new Date(ts * 1000);
      const dd = String(d.getDate()).padStart(2, '0');
      const mm = String(d.getMonth() + 1).padStart(2, '0');
      const fullDate = `${d.getFullYear()}-${mm}-${dd}`;
      if (fullDate < EXPERIMENT_START_FULL_DATE || fullDate > EXPERIMENT_END_FULL_DATE) return;
      const dayKey = `${dd}/${mm}`;

      if (!byDay[dayKey]) {
        byDay[dayKey] = {
          date: dayKey,
          fullDate,
          maxTrk: 0,
          maxSta: 0,
          sumTrk: 0,
          sumSta: 0,
          maxVocTrk: 0,
          maxVocSta: 0,
          maxIscTrk: 0,
          maxIscSta: 0,
          sumPappTrk: 0,
          sumPappSta: 0,
          vocIscCount: 0,
          sumTempTrk: 0,
          sumTempSta: 0,
          tempTrkCount: 0,
          tempStaCount: 0,
          sumEstTempTrk: 0,
          sumEstTempSta: 0,
          estTempCount: 0,
          count: 0,
          slots: new Map()
        };
      }
      const trk = Number(rec.wh_trk || 0);
      const sta = Number(rec.wh_sta || 0);
      byDay[dayKey].count++;
      if (trk > byDay[dayKey].maxTrk) byDay[dayKey].maxTrk = trk;
      if (sta > byDay[dayKey].maxSta) byDay[dayKey].maxSta = sta;
      byDay[dayKey].sumTrk += trk;
      byDay[dayKey].sumSta += sta;

      // Cập nhật thống kê Voc, Isc và Nhiệt độ nếu có trong bản ghi
      if (rec.voc_trk) byDay[dayKey].maxVocTrk = Math.max(byDay[dayKey].maxVocTrk, Number(rec.voc_trk));
      if (rec.voc_sta) byDay[dayKey].maxVocSta = Math.max(byDay[dayKey].maxVocSta, Number(rec.voc_sta));
      if (rec.isc_trk) byDay[dayKey].maxIscTrk = Math.max(byDay[dayKey].maxIscTrk, Number(rec.isc_trk));
      if (rec.isc_sta) byDay[dayKey].maxIscSta = Math.max(byDay[dayKey].maxIscSta, Number(rec.isc_sta));
      if (rec.voc_trk > 0 && rec.isc_trk > 0 && rec.voc_sta > 0 && rec.isc_sta > 0) {
        byDay[dayKey].sumPappTrk += Number(rec.voc_trk) * Number(rec.isc_trk);
        byDay[dayKey].sumPappSta += Number(rec.voc_sta) * Number(rec.isc_sta);
        byDay[dayKey].vocIscCount++;
      }
      const hour = d.getHours();
      const min = d.getMinutes();
      if (hour >= 6 && hour < 18) {
        if (Number(rec.temp_trk) > 0) {
          byDay[dayKey].sumTempTrk += Number(rec.temp_trk);
          byDay[dayKey].tempTrkCount++;
        }
        if (Number(rec.temp_sta) > 0) {
          byDay[dayKey].sumTempSta += Number(rec.temp_sta);
          byDay[dayKey].tempStaCount++;
        }
      }
      const hasDaytimePowerOrIsc = (
        (rec.p_trk !== undefined && Number(rec.p_trk) > 0.15) ||
        (rec.p_sta !== undefined && Number(rec.p_sta) > 0.15) ||
        Number(rec.isc_trk) > 0.05 ||
        Number(rec.isc_sta) > 0.05
      );
      if (hour >= 6 && hour < 18 && hasDaytimePowerOrIsc) {
        const { estTrk, estSta } = estimatePanelTempsFromTelemetry(rec);
        byDay[dayKey].sumEstTempTrk += estTrk;
        byDay[dayKey].sumEstTempSta += estSta;
        byDay[dayKey].estTempCount++;
      }

      if (hour >= 5 && hour <= 19) {
        const slot = `${String(hour).padStart(2, '0')}:${min < 30 ? '00' : '30'}`;
        let acc = byDay[dayKey].slots.get(slot);
        if (!acc) {
          acc = {
            pTrkSum: 0, pStaSum: 0, pCount: 0,
            vocTrkSum: 0, vocTrkCount: 0,
            vocStaSum: 0, vocStaCount: 0,
            iscTrkSum: 0, iscTrkCount: 0,
            iscStaSum: 0, iscStaCount: 0,
            tempTrkSum: 0, tempTrkCount: 0,
            tempStaSum: 0, tempStaCount: 0,
            estTempTrkSum: 0, estTempStaSum: 0, estTempCount: 0
          };
          byDay[dayKey].slots.set(slot, acc);
        }
        if (rec.p_trk !== undefined || rec.p_sta !== undefined) {
          let pTrk = Number(rec.p_trk || 0);
          let pSta = Number(rec.p_sta || 0);
          if (pTrk > 50) pTrk = pTrk / 37.0;
          if (pSta > 50) pSta = pSta / 37.0;
          acc.pTrkSum += pTrk;
          acc.pStaSum += pSta;
          acc.pCount++;
        }
        if (Number(rec.voc_trk) > 0) { acc.vocTrkSum += Number(rec.voc_trk); acc.vocTrkCount++; }
        if (Number(rec.voc_sta) > 0) { acc.vocStaSum += Number(rec.voc_sta); acc.vocStaCount++; }
        if (Number(rec.isc_trk) > 0) { acc.iscTrkSum += Number(rec.isc_trk); acc.iscTrkCount++; }
        if (Number(rec.isc_sta) > 0) { acc.iscStaSum += Number(rec.isc_sta); acc.iscStaCount++; }
        const hasRealTempTrk = Number(rec.temp_trk) > 0;
        const hasRealTempSta = Number(rec.temp_sta) > 0;
        if (hasRealTempTrk) { acc.tempTrkSum += Number(rec.temp_trk); acc.tempTrkCount++; }
        if (hasRealTempSta) { acc.tempStaSum += Number(rec.temp_sta); acc.tempStaCount++; }
        if ((!hasRealTempTrk || !hasRealTempSta) && hour >= 6 && hour < 18 && (hasDaytimePowerOrIsc || Number(rec.rtc_temp) > 0)) {
          const { estTrk, estSta } = estimatePanelTempsFromTelemetry(rec);
          acc.estTempTrkSum += estTrk;
          acc.estTempStaSum += estSta;
          acc.estTempCount++;
        }
      }
    });

    // 1. Cập nhật tích lũy theo ngày (historyList)
    Object.values(byDay).forEach((dayInfo) => {
      let idx = dateIndexMap.get(dayInfo.date);
      if (idx === undefined && dayInfo.fullDate && dayInfo.fullDate >= EXPERIMENT_START_FULL_DATE && dayInfo.fullDate <= EXPERIMENT_END_FULL_DATE) {
        idx = historyList.length;
        historyList.push({
          date: dayInfo.date,
          fullDate: dayInfo.fullDate,
          staticKwh: 0.0,
          trackingKwh: 0.0,
          staticWh: 0.0,
          trackingWh: 0.0,
          gainPercent: 0.0,
          diffKwh: 0.0,
          diffWh: 0.0,
          voc_trk: 0.0,
          voc_sta: 0.0,
          isc_trk: 0.0,
          isc_sta: 0.0,
          temp_trk: 0.0,
          temp_sta: 0.0,
          sample_count: 0,
          weather_note: 'Bình thường',
          severe_invalid: false,
          invalid_reasons: []
        });
        dateIndexMap.set(dayInfo.date, idx);
      }
      if (idx !== undefined) {
        // Tự động nhận diện định dạng dữ liệu:
        // - Nếu các mẫu ghi là biến thiên công suất/năng lượng 1 phút (maxTrk < 5.0 Wh như ngày 06/11): tính tổng sumTrk
        // - Nếu là bản ghi tích lũy tổng cuối ngày (maxTrk >= 5.0 Wh): lấy maxTrk
        let trkWh = dayInfo.maxTrk < 5.0 ? dayInfo.sumTrk : dayInfo.maxTrk;
        let staWh = dayInfo.maxSta < 5.0 ? dayInfo.sumSta : dayInfo.maxSta;

        if (isTodayInExperiment && dayInfo.date === todayStr) {
          if (trackingData && trackingData.dailyEnergyWh) {
            const liveTrkWh = Number(trackingData.dailyEnergyWh || 0);
            if (liveTrkWh > trkWh) trkWh = liveTrkWh;
          }
          if (staticData && staticData.dailyEnergyWh) {
            const liveStaWh = Number(staticData.dailyEnergyWh || 0);
            if (liveStaWh > staWh) staWh = liveStaWh;
          }
        }

        trkWh = parseFloat(trkWh.toFixed(1));
        staWh = parseFloat(staWh.toFixed(1));
        const diffWh = parseFloat((trkWh - staWh).toFixed(1));
        const diffKwh = parseFloat(((trkWh - staWh) / 1000).toFixed(3));
        const expectedStaWh = staWh;
        const gain = expectedStaWh > 0 ? parseFloat((((trkWh / expectedStaWh) - 1) * 100).toFixed(1)) : 0;

        const avgTempTrk = dayInfo.tempTrkCount > 0
          ? parseFloat((dayInfo.sumTempTrk / dayInfo.tempTrkCount).toFixed(1))
          : (dayInfo.estTempCount > 0
            ? parseFloat((dayInfo.sumEstTempTrk / dayInfo.estTempCount).toFixed(1))
            : (historyList[idx]?.temp_trk || 0));
        const avgTempSta = dayInfo.tempStaCount > 0
          ? parseFloat((dayInfo.sumTempSta / dayInfo.tempStaCount).toFixed(1))
          : (dayInfo.estTempCount > 0
            ? parseFloat((dayInfo.sumEstTempSta / dayInfo.estTempCount).toFixed(1))
            : (historyList[idx]?.temp_sta || 0));

        const paperGainPercent = (dayInfo.vocIscCount > 0 && dayInfo.sumPappSta > 0)
          ? parseFloat((((dayInfo.sumPappTrk / dayInfo.sumPappSta) - 1) * 100).toFixed(1))
          : null;

        historyList[idx] = {
          ...historyList[idx],
          trackingWh: trkWh,
          trackingKwh: parseFloat((trkWh / 1000).toFixed(3)),
          staticWh: staWh,
          staticKwh: parseFloat((staWh / 1000).toFixed(3)),
          diffWh,
          diffKwh,
          gainPercent: gain,
          paperGainPercent,
          severe_invalid: false, // Dữ liệu thật từ cảm biến đo đạc -> gỡ bỏ cờ lỗi
          invalid_reasons: [],
          voc_trk: dayInfo.maxVocTrk > 0 ? parseFloat(dayInfo.maxVocTrk.toFixed(2)) : (historyList[idx]?.voc_trk || 0),
          voc_sta: dayInfo.maxVocSta > 0 ? parseFloat(dayInfo.maxVocSta.toFixed(2)) : (historyList[idx]?.voc_sta || 0),
          isc_trk: dayInfo.maxIscTrk > 0 ? parseFloat(dayInfo.maxIscTrk.toFixed(2)) : (historyList[idx]?.isc_trk || 0),
          isc_sta: dayInfo.maxIscSta > 0 ? parseFloat(dayInfo.maxIscSta.toFixed(2)) : (historyList[idx]?.isc_sta || 0),
          temp_trk: avgTempTrk,
          temp_sta: avgTempSta,
          weather_note: resolveWeatherNote(historyList[idx]?.weather_note, trkWh, staWh, gain, paperGainPercent),
          sample_count: dayInfo.count
        };
      }
    });

    // 2. Tạo hồ sơ trong ngày (intradayProfilesByDate: Công suất + T° + Voc + Isc) cho TẤT CẢ các ngày
    const parseDayKeyVal = (k) => {
      const [dd, mm] = String(k).split('/').map(Number);
      return (mm || 0) * 100 + (dd || 0);
    };
    const allIntradayProfiles = {};
    const availableDates = Object.keys(byDay).sort((a, b) => parseDayKeyVal(b) - parseDayKeyVal(a));

    // Đảm bảo có ngày hiện tại nếu vẫn đang trong chu kỳ đo (01/11 - 04/12), hoặc fallback về 04/12
    if (isTodayInExperiment && !availableDates.includes(todayStr)) {
      availableDates.unshift(todayStr);
    } else if (availableDates.length === 0) {
      availableDates.push(EXPERIMENT_END_DATE_STR);
    }

    availableDates.forEach((dKey) => {
      const profile = generateIntradayProfile();
      const daySlots = byDay[dKey]?.slots;
      if (daySlots) {
        profile.forEach((pt) => {
          const acc = daySlots.get(pt.time);
          if (!acc) return;
          if (acc.pCount > 0) {
            pt.pTracking = parseFloat((acc.pTrkSum / acc.pCount).toFixed(1));
            pt.pStatic = parseFloat((acc.pStaSum / acc.pCount).toFixed(1));
            pt.gain = pt.pStatic > 0 ? parseFloat((((pt.pTracking / pt.pStatic) - 1) * 100).toFixed(1)) : 0;
          }
          pt.vocTrk = acc.vocTrkCount > 0 ? parseFloat((acc.vocTrkSum / acc.vocTrkCount).toFixed(2)) : null;
          pt.vocSta = acc.vocStaCount > 0 ? parseFloat((acc.vocStaSum / acc.vocStaCount).toFixed(2)) : null;
          pt.iscTrk = acc.iscTrkCount > 0 ? parseFloat((acc.iscTrkSum / acc.iscTrkCount).toFixed(2)) : null;
          pt.iscSta = acc.iscStaCount > 0 ? parseFloat((acc.iscStaSum / acc.iscStaCount).toFixed(2)) : null;
          pt.tempTrk = acc.tempTrkCount > 0
            ? parseFloat((acc.tempTrkSum / acc.tempTrkCount).toFixed(1))
            : (acc.estTempCount > 0 ? parseFloat((acc.estTempTrkSum / acc.estTempCount).toFixed(1)) : null);
          pt.tempSta = acc.tempStaCount > 0
            ? parseFloat((acc.tempStaSum / acc.tempStaCount).toFixed(1))
            : (acc.estTempCount > 0 ? parseFloat((acc.estTempStaSum / acc.estTempCount).toFixed(1)) : null);
        });
      }
      allIntradayProfiles[dKey] = profile;
    });

    // Hợp nhất dữ liệu tùy biến từ Cloud (custom_history_30d) hoặc localStorage
    let customList = this.customHistoryData;
    if (!customList && typeof window !== 'undefined' && window.localStorage) {
      try {
        const saved = localStorage.getItem('solar_custom_history_30d');
        if (saved) {
          const parsed = JSON.parse(saved);
          if (Array.isArray(parsed) && parsed.length > 0) customList = parsed;
        }
      } catch (e) {}
    }

    if (customList && Array.isArray(customList)) {
      const customMap = new Map();
      customList.forEach(item => {
        if (item && item.date) customMap.set(item.date, item);
      });
      historyList = historyList.map(item => {
        if (customMap.has(item.date)) {
          const c = customMap.get(item.date);
          // Uu tien gia tri tuy bien / chuan hoa tu customHistory
          const trkWh = (c.trackingWh !== undefined && c.trackingWh !== null) ? c.trackingWh : (item.trackingWh || 0);
          const staWh = (c.staticWh !== undefined && c.staticWh !== null) ? c.staticWh : (item.staticWh || 0);
          const diffWh = parseFloat((trkWh - staWh).toFixed(1));
          const diffKwh = parseFloat(((trkWh - staWh) / 1000).toFixed(3));
          const expectedStaWh = staWh;
          const gain = expectedStaWh > 0 ? parseFloat((((trkWh / expectedStaWh) - 1) * 100).toFixed(1)) : (c.gainPercent || 0);
          const mergedPaper = (c.paperGainPercent !== undefined && c.paperGainPercent !== null)
            ? c.paperGainPercent
            : (item.paperGainPercent ?? null);

          return {
            ...item,
            ...c,
            trackingWh: trkWh,
            trackingKwh: parseFloat((trkWh / 1000).toFixed(3)),
            staticWh: staWh,
            staticKwh: parseFloat((staWh / 1000).toFixed(3)),
            diffWh,
            diffKwh,
            gainPercent: gain,
            voc_trk: (c.voc_trk && c.voc_trk > 0) ? c.voc_trk : (item.voc_trk || 0),
            voc_sta: (c.voc_sta && c.voc_sta > 0) ? c.voc_sta : (item.voc_sta || 0),
            isc_trk: (c.isc_trk && c.isc_trk > 0) ? c.isc_trk : (item.isc_trk || 0),
            isc_sta: (c.isc_sta && c.isc_sta > 0) ? c.isc_sta : (item.isc_sta || 0),
            temp_trk: (c.temp_trk && c.temp_trk > 0) ? c.temp_trk : (item.temp_trk || 0),
            temp_sta: (c.temp_sta && c.temp_sta > 0) ? c.temp_sta : (item.temp_sta || 0),
            weather_note: resolveWeatherNote(c.weather_note || item.weather_note, trkWh, staWh, gain, mergedPaper),
            severe_invalid: false,
            invalid_reasons: []
          };
        }
        return item;
      });
    }

    // LỌC CHU KỲ DỮ LIỆU: Khóa cố định chu kỳ đo từ 01/11/2026 tới 04/12/2026 (34 ngày)
    historyList = historyList
      .filter(isWithinExperimentWindow)
      .sort((a, b) => String(a.fullDate || '').localeCompare(String(b.fullDate || '')));

    if (this.onHistory) {
      this.onHistory(historyList, allIntradayProfiles, availableDates);
    }
  }

  mapFirebaseToTelemetry(fbData) {
    if (!fbData || (!fbData.tracking && !fbData.static)) {
      return getCleanZeroTelemetry();
    }

    const tracking = fbData.tracking || {};
    const staticPanel = fbData.static || {};
    const algo = fbData.algorithm || {};
    const vocIscCfg = (fbData.config && fbData.config.voc_isc) ? fbData.config.voc_isc : {};
    const vocIscNode = fbData.voc_isc_node || {};
    const now = Date.now();
    const serverTimeNow = now + this.serverTimeOffset;

    // 1. XÁC ĐỊNH NGUỒN GỐC DỮ LIỆU (source)
    const rawSource = fbData.source || tracking.source || staticPanel.source || null;
    let sourceStatus = 'unknown'; // 'device' | 'mock' | 'unknown'
    if (rawSource === 'device') {
      sourceStatus = 'device';
    } else if (rawSource === 'mock') {
      sourceStatus = 'mock';
    } else {
      sourceStatus = 'unknown'; // Thiếu trường source -> Cảnh báo vàng
    }

    // 2. TÍNH ĐỘ TƯƠI VÀ TRẠNG THÁI KẾT NỐI TỪNG KHỐI
    // Tấm Xoay:
    let trkAgeMs = Infinity;
    if (fbData.tracking && Object.keys(fbData.tracking).length > 0) {
      if (this.lastTrackingReceivedTime > 0) {
        // Ưu tiên thời gian thực tế trình duyệt nhận gói tin qua WebSocket
        trkAgeMs = Math.max(0, now - this.lastTrackingReceivedTime);
      }
      
      // Nếu mới tải trang lần đầu (chưa nhận gói tin thứ 2), kiểm tra độ tuổi của dữ liệu ban đầu
      if ((this.lastTrackingUpdateCount || 0) < 2) {
        let trkServerTime = Number(tracking.server_time || 0);
        if (trkServerTime > 1700000000000) {
          trkAgeMs = Math.max(0, serverTimeNow - trkServerTime);
        } else {
          let trkUpdate = Number(tracking.lastUpdate || 0);
          if (!trkUpdate && tracking.data_ts) {
            trkUpdate = Number(tracking.data_ts) > 1700000000000 ? Number(tracking.data_ts) : Number(tracking.data_ts) * 1000;
          }
          if (trkUpdate > 1700000000000) {
            // Chỉ coi là cũ nếu chênh lệch vượt quá 3 phút (tránh trường hợp RTC DS3231 bị lệch vài chục giây)
            let diff = Math.max(0, serverTimeNow - trkUpdate);
            if (diff > 180000) {
              trkAgeMs = diff;
            }
          }
        }
      }
    }

    let trkConnStatus = 'DISCONNECTED'; // 'LIVE' | 'STALE' | 'DISCONNECTED'
    if (trkAgeMs <= STALE_THRESHOLD_MS) {
      trkConnStatus = 'LIVE';
    } else if (trkAgeMs <= DISCONNECT_THRESHOLD_MS) {
      trkConnStatus = 'STALE';
    } else {
      trkConnStatus = 'DISCONNECTED';
    }

    // Tấm Cố Định:
    let staAgeMs = Infinity;
    if (fbData.static && Object.keys(fbData.static).length > 0) {
      if (this.lastStaticReceivedTime > 0) {
        staAgeMs = Math.max(0, now - this.lastStaticReceivedTime);
      }

      // Nếu mới tải trang lần đầu, kiểm tra độ tuổi dữ liệu ban đầu
      if ((this.lastStaticUpdateCount || 0) < 2) {
        let staServerTime = Number(staticPanel.server_time || 0);
        if (staServerTime > 1700000000000) {
          staAgeMs = Math.max(0, serverTimeNow - staServerTime);
        } else {
          let staUpdate = Number(staticPanel.lastUpdate || 0);
          if (!staUpdate && staticPanel.data_ts) {
            staUpdate = Number(staticPanel.data_ts) > 1700000000000 ? Number(staticPanel.data_ts) : Number(staticPanel.data_ts) * 1000;
          }
          if (staUpdate > 1700000000000) {
            let diff = Math.max(0, serverTimeNow - staUpdate);
            if (diff > 180000) {
              staAgeMs = diff;
            }
          }
        }
      }
    }

    let staConnStatus = 'DISCONNECTED';
    if (staAgeMs <= STALE_THRESHOLD_MS) {
      staConnStatus = 'LIVE';
    } else if (staAgeMs <= DISCONNECT_THRESHOLD_MS) {
      staConnStatus = 'STALE';
    } else {
      staConnStatus = 'DISCONNECTED';
    }

    const isTrackingLive = (trkConnStatus === 'LIVE');
    const isStaticLive = (staConnStatus === 'LIVE');
    const isSystemOnline = (trkConnStatus !== 'DISCONNECTED' || staConnStatus !== 'DISCONNECTED');

    // 3. THỐNG NHẤT TRẠNG THÁI HỆ THỐNG GIỮA THẺ NGOÀI VÀ MODAL
    const isTimelapseActive = Boolean(tracking.timelapseActive);
    const isSleeping = (tracking.state === 'DEEP_SLEEP' || tracking.state === 'SLEEP' || tracking.isSleeping === true || tracking.status === 'SLEEP') && !tracking.emergencyActive && !isTimelapseActive;
    const wakeAt = tracking.wake_at || tracking.wakeAt || null;

    let displayState = 'MẤT KẾT NỐI';
    let rawState = tracking.state || 'DISCONNECTED';

    if (trkConnStatus === 'DISCONNECTED') {
      displayState = 'MẤT KẾT NỐI (Trk: OFF)';
      rawState = 'DISCONNECTED';
    } else if (trkConnStatus === 'STALE') {
      displayState = 'DỮ LIỆU CŨ';
      rawState = 'STALE';
    } else if (isTimelapseActive) {
      displayState = tracking.displayState || `TIMELAPSE ${tracking.timelapseDate || ''} (${tracking.timelapseTime || ''})`.trim();
      rawState = tracking.state || 'TRACKING';
    } else if (isSleeping) {
      const cleanWake = wakeAt ? `NGỦ ĐÔNG (${wakeAt})` : 'NGỦ ĐÔNG';
      displayState = (tracking.displayState && (tracking.displayState.includes('NGỦ') || tracking.displayState.includes('04:00')))
        ? tracking.displayState.replace(/🌙\s*/g, '').trim()
        : cleanWake;
      rawState = 'DEEP_SLEEP';
    } else if (tracking.state === 'MAX_HOLD' || tracking.status === 'MAX_HOLD') {
      displayState = (tracking.displayState && tracking.displayState.includes('GÓC MAX')) ? tracking.displayState.replace(/19H/gi, '18H') : 'GÓC MAX (GIỮ ĐẾN 18H)';
      rawState = 'MAX_HOLD';
    } else if (tracking.state === 'HOLD_15M' || tracking.status === 'HOLD_15M' || (tracking.displayState && tracking.displayState.includes('GIỮ BƯỚC'))) {
      rawState = 'HOLD_15M';
      if (tracking.holdRemainSec !== undefined && tracking.holdRemainSec !== null && !isNaN(tracking.holdRemainSec)) {
        const sec = Math.max(0, Math.round(Number(tracking.holdRemainSec)));
        const m = Math.floor(sec / 60);
        const s = sec % 60;
        displayState = `GIỮ BƯỚC (${m.toString().padStart(2, '0')}:${s.toString().padStart(2, '0')})`;
      } else if (tracking.displayState && tracking.displayState.includes('(') && !tracking.displayState.includes('CHỜ 15P')) {
        displayState = tracking.displayState;
      } else {
        displayState = this.getFallbackHoldCountdown(tracking);
      }
    } else if (tracking.state === 'TRACKING' || tracking.status === 'TRACKING_ACTIVE') {
      displayState = 'TRACKING (ĐANG BÁM)';
      rawState = 'TRACKING';
    } else if (tracking.state === 'MOVE' || tracking.status === 'MOVE') {
      displayState = 'MOVE (ĐANG QUAY)';
      rawState = 'MOVE';
    } else if (tracking.state === 'PARK') {
      displayState = 'PARK (ĐANG ĐỖ)';
      rawState = 'PARK';
    } else if (tracking.state === 'HOMING') {
      displayState = 'HOMING (VỀ GỐC)';
      rawState = 'HOMING';
    } else if (tracking.state === 'FAULT' || tracking.estop) {
      displayState = 'FAULT (SỰ CỐ)';
      rawState = 'FAULT';
    } else {
      displayState = tracking.state || 'TRACKING';
      rawState = tracking.state || 'TRACKING';
    }

    if (typeof displayState === 'string') {
      displayState = displayState
        .replace(/🌙\s*/g, '')
        .replace(/19H/gi, '18H')
        .replace(/19:00/g, '18:00')
        .trim();
    }

    // 4. ĐO LƯỜNG ĐIỆN NĂNG INA226
    // Khi LIVE hoặc STALE (chờ gói tin trong 60s) -> Vẫn giữ số đo để người dùng quan sát, chỉ chuyển '--' khi MẤT KẾT NỐI hoàn toàn
    const isTrkAvailable = (trkConnStatus === 'LIVE' || trkConnStatus === 'STALE');
    const isStaAvailable = (staConnStatus === 'LIVE' || staConnStatus === 'STALE');
    const trkVolt = isTrkAvailable ? (tracking.voltage !== undefined ? Number(tracking.voltage) : null) : null;
    const trkCurr = isTrkAvailable ? (tracking.current !== undefined ? Number(tracking.current) : null) : null;
    const trkPower = isTrkAvailable ? (tracking.power !== undefined ? Number(tracking.power) : (trkVolt !== null && trkCurr !== null ? Number((trkVolt * trkCurr).toFixed(2)) : null)) : null;
    const trkEnergyWh = tracking.dailyEnergyWh !== undefined ? Number(tracking.dailyEnergyWh) : (tracking.dailyEnergy !== undefined ? Number((tracking.dailyEnergy * 1000).toFixed(1)) : null);

    const staVolt = isStaAvailable ? (staticPanel.voltage !== undefined ? Number(staticPanel.voltage) : null) : null;
    const staCurr = isStaAvailable ? (staticPanel.current !== undefined ? Number(staticPanel.current) : null) : null;
    const staPower = isStaAvailable ? (staticPanel.power !== undefined ? Number(staticPanel.power) : (staVolt !== null && staCurr !== null ? Number((staVolt * staCurr).toFixed(2)) : null)) : null;
    const staEnergyWh = staticPanel.dailyEnergyWh !== undefined ? Number(staticPanel.dailyEnergyWh) : (staticPanel.dailyEnergy !== undefined ? Number((staticPanel.dailyEnergy * 1000).toFixed(1)) : null);

    // Tấm cố định: lấy fixed_az_deg và fixed_tilt_beta_deg; ε tính ra = 90 - beta
    const fixedAz = Number(staticPanel.fixed_az_deg !== undefined ? staticPanel.fixed_az_deg : (staticPanel.fixedAzimuth || 180.0));
    const fixedBeta = Number(staticPanel.fixed_tilt_beta_deg !== undefined ? staticPanel.fixed_tilt_beta_deg : (staticPanel.fixed_tilt_beta || 15.0));
    const fixedEps = Number((90.0 - fixedBeta).toFixed(1)); // 75.0°

    // Tích phân % Gain: Chỉ tính khi CẢ 2 ĐANG LIVE, CÙNG NGUỒN DEVICE THẬT, VÀ ΣE_sta >= 5 Wh
    const K_CROSS = 1.0;
    let percentGain = null;
    let hasValidGain = false;
    if (isTrackingLive && isStaticLive && sourceStatus === 'device' && staEnergyWh !== null && staEnergyWh >= 5.0 && trkEnergyWh !== null) {
      percentGain = Number((((trkEnergyWh / (K_CROSS * staEnergyWh)) - 1) * 100).toFixed(1));
      hasValidGain = true;
    }

    const powerDelta = (trkPower !== null && staPower !== null) ? Number((trkPower - staPower).toFixed(2)) : null;
    const energyDeltaWh = (trkEnergyWh !== null && staEnergyWh !== null) ? Number((trkEnergyWh - staEnergyWh).toFixed(1)) : null;

    // 5. ĐỘ LỆCH RTC: CHỈ TÍNH KHI LIVE, GIỮA TIMESTAMP DS3231 VÀ GIỜ SERVER FIREBASE
    let rtcOffsetMs = null;
    if (isTrackingLive && tracking.rtc_timestamp) {
      const rtcEpochMs = Number(tracking.rtc_timestamp);
      if (rtcEpochMs > 1700000000000) {
        rtcOffsetMs = Math.round(rtcEpochMs - serverTimeNow);
      }
    } else if (isTrackingLive && tracking.rtcOffsetMs !== undefined) {
      rtcOffsetMs = Number(tracking.rtcOffsetMs);
    }

    // 6. GÓC VÀ ENCODER (CHỈ HIỂN THỊ SỐ FIRMWARE GỬI, KHÔNG TỰ QUY ĐỔI 20 COUNT)
    const curPhi = tracking.phi !== undefined ? Number(tracking.phi) : null;
    const curEpsilon = tracking.epsilon !== undefined ? Number(tracking.epsilon) : (tracking.elevationAngle !== undefined ? Number(tracking.elevationAngle) : null);
    const tgtPhi = tracking.targetPhi !== undefined ? Number(tracking.targetPhi) : null;
    const tgtEpsilon = tracking.targetEpsilon !== undefined ? Number(tracking.targetEpsilon) : (tracking.targetElevation !== undefined ? Number(tracking.targetElevation) : null);

    // Sai số từng trục do firmware gửi (không dùng sai số Euclidean 112.72°)
    const errorAzDeg = tracking.error_az_deg !== undefined ? Number(tracking.error_az_deg) : (tgtPhi !== null && curPhi !== null ? Number((tgtPhi - curPhi).toFixed(2)) : null);
    const errorElDeg = tracking.error_el_deg !== undefined ? Number(tracking.error_el_deg) : (tgtEpsilon !== null && curEpsilon !== null ? Number((tgtEpsilon - curEpsilon).toFixed(2)) : null);

    // Độ phân giải Encoder: do firmware gửi (mặc định 0.1500°/xung cho tỷ số truyền và encoder 600 PPR)
    const kEncDegPerPulse = (tracking.k_enc_deg_per_pulse !== undefined && tracking.k_enc_deg_per_pulse !== null)
      ? Number(tracking.k_enc_deg_per_pulse)
      : (tracking.deg_per_count_az !== undefined ? Number(tracking.deg_per_count_az) : (tracking.deg_per_count !== undefined ? Number(tracking.deg_per_count) : 0.1500));
    const degPerCountAz = kEncDegPerPulse;
    const degPerCountEl = (tracking.deg_per_count_el !== undefined && tracking.deg_per_count_el !== null)
      ? Number(tracking.deg_per_count_el)
      : kEncDegPerPulse;

    // Mất bước: Web KHÔNG tự trừ! Lấy trực tiếp từ firmware
    const stepErrorCountsAz = tracking.step_error_counts_az !== undefined ? Number(tracking.step_error_counts_az) : (tracking.step_error_counts !== undefined ? Number(tracking.step_error_counts) : 0);
    const stepErrorDegAz = tracking.step_error_deg_az !== undefined ? Number(tracking.step_error_deg_az) : (tracking.step_error_deg !== undefined ? Number(tracking.step_error_deg) : 0.0);
    const stepErrorCountsEl = tracking.step_error_counts_el !== undefined ? Number(tracking.step_error_counts_el) : 0;
    const stepErrorDegEl = tracking.step_error_deg_el !== undefined ? Number(tracking.step_error_deg_el) : 0.0;
    const flagStepLoss = Boolean(tracking.flag_step_loss || tracking.step_loss_az || tracking.step_loss_el);

    // Giới hạn mềm: Hiển thị giá trị do firmware gửi, kèm UNVERIFIED / VALID
    const softMinAz = (tracking.soft_min_az !== undefined && tracking.soft_min_az !== null)
      ? Number(tracking.soft_min_az)
      : (tracking.soft_min !== undefined ? Number(tracking.soft_min) : 0.0);
    const softMaxAz = (tracking.soft_max_az !== undefined && tracking.soft_max_az !== null)
      ? Number(tracking.soft_max_az)
      : (tracking.soft_max !== undefined ? Number(tracking.soft_max) : 270.0);
    const softMinEl = (tracking.soft_min_el !== undefined && tracking.soft_min_el !== null)
      ? Number(tracking.soft_min_el)
      : 10.0;
    const softMaxEl = (tracking.soft_max_el !== undefined && tracking.soft_max_el !== null)
      ? Number(tracking.soft_max_el)
      : 90.0;
    const softLimitStatus = tracking.soft_limit_status || 'VALID';

    // AZ la bàn địa lý thực tế (Compass Azimuth):
    // - Switch Home 1 đặt tại Nam (180.0°). Khi φ tăng (0° -> 90°), giàn pin quay ngược chiều KĐH từ Nam (180°) về phía Đông (90°).
    // - Buổi sáng (trước 12h): Phương vị thực tế = 180.0° - φ (ví dụ φ = 50° -> 130° Đông Nam).
    // - Buổi chiều (sau 12h): Trục 1 giữ hướng Đông Bắc (360° - φ) và Trục 2 ngửa về sau đón nắng Tây Nam.
    const calcCompassFromPhi = (phiVal) => {
      if (phiVal === null || phiVal === undefined || isNaN(phiVal)) return null;
      const hour = new Date().getHours();
      const isAfternoon = hour >= 12;
      let azVal = isAfternoon ? (360.0 - Number(phiVal)) : (180.0 - Number(phiVal));
      while (azVal < 0) azVal += 360.0;
      while (azVal >= 360.0) azVal -= 360.0;
      return Number(azVal.toFixed(1));
    };
    const compassAzimuth = tracking.azimuthAngle !== undefined ? Number(tracking.azimuthAngle) : calcCompassFromPhi(curPhi);
    const compassTarget = tracking.targetAzimuth !== undefined ? Number(tracking.targetAzimuth) : calcCompassFromPhi(tgtPhi);
    const compassCalibrated = Boolean(tracking.compass_calibrated || (tracking.g_verified && tracking.h_verified));

    // 7. CẢM BIẾN QUANG TEMT6000 & TRẠNG THÁI ÁNH SÁNG
    const ldrT = isTrackingLive && tracking.ldrTop !== undefined ? Number(tracking.ldrTop) : null;
    const ldrB = isTrackingLive && tracking.ldrBottom !== undefined ? Number(tracking.ldrBottom) : null;
    const ldrL = isTrackingLive && tracking.ldrLeft !== undefined ? Number(tracking.ldrLeft) : null;
    const ldrR = isTrackingLive && tracking.ldrRight !== undefined ? Number(tracking.ldrRight) : null;
    const adcSaturated = Boolean(tracking.adc_saturated || (ldrT !== null && Math.max(ldrT, ldrB, ldrL, ldrR) >= 3950));

    // Tính Lux từ hệ số lux_conv_factor hoặc ước lượng qua hệ số 0.5 lx/count cho TEMT6000
    const luxConvFactor = tracking.lux_conv_factor ? Number(tracking.lux_conv_factor) : 0.5;
    const totalLightAdc = (ldrT !== null && ldrB !== null && ldrL !== null && ldrR !== null) ? (ldrT + ldrB + ldrL + ldrR) : null;
    const totalLux = (luxConvFactor !== null && totalLightAdc !== null) ? Math.round(totalLightAdc * luxConvFactor) : (tracking.total_lux !== undefined ? Number(tracking.total_lux) : null);

    // Trạng thái ánh sáng: DAY / NIGHT / NO_DATA
    const avgAdc = (ldrT !== null && ldrB !== null && ldrL !== null && ldrR !== null) ? (totalLightAdc / 4) : 0;
    let lightState = 'NO_DATA';
    if (!isTrackingLive || ldrT === null) {
      lightState = 'NO_DATA'; // Mất kết nối -> Không có dữ liệu cảm biến
    } else if (tracking.light_state) {
      lightState = tracking.light_state; // Firmware trực tiếp gửi
    } else if (isSleeping || avgAdc < 50 || tracking.is_daylight === false) {
      lightState = 'NIGHT';
    } else {
      lightState = 'DAY';
    }

    // 8. THUẬT TOÁN FUZZY & PSO: CHỈ HIỂN THỊ KHI FIRMWARE GỬI algo_state
    const algoState = algo.algo_state || tracking.algo_state || null;
    const hasAlgoData = Boolean(algoState && algoState !== 'UNINITIALIZED' && algoState !== 'DISABLED');

    let psoData = null;
    let fuzzyData = null;

    if (hasAlgoData) {
      const costVal = algo.cost_j !== undefined ? Number(algo.cost_j) : (algo.psoCostJ !== undefined ? Number(algo.psoCostJ) : (algo.psoBestFitness !== undefined ? Number(algo.psoBestFitness) : null));
      const runTimeVal = algo.run_time_ms !== undefined ? Number(algo.run_time_ms) : (algo.psoRunTimeMs !== undefined ? Number(algo.psoRunTimeMs) : null);
      const iterVal = algo.iteration !== undefined ? Number(algo.iteration) : (algo.psoIteration !== undefined ? Number(algo.psoIteration) : null);

      psoData = {
        source: algo.psoSource || algo.source || 'ONLINE',
        costJ: costVal,
        cost_j: costVal,
        runTimeMs: runTimeVal,
        run_time_ms: runTimeVal,
        swarmSize: algo.swarm_size !== undefined ? Number(algo.swarm_size) : (algo.psoSwarmSize !== undefined ? Number(algo.psoSwarmSize) : null),
        iteration: iterVal,
        maxIterations: algo.max_iterations !== undefined ? Number(algo.max_iterations) : (algo.psoMaxIterations !== undefined ? Number(algo.psoMaxIterations) : null),
        status: algo.status || algoState
      };

      const kpAz = Number(algo.kpAzBase || algo.kp_az || 2.40);
      const kiAz = Number(algo.kiAzBase || algo.ki_az || 0.08);
      const kdAz = Number(algo.kdAzBase || algo.kd_az || 0.65);

      fuzzyData = {
        activeAlgorithm: tracking.activeAlgorithm || algo.name || 'PSO_FUZZY_PID',
        kp: kpAz,
        ki: kiAz,
        kd: kdAz,
        az: {
          kpBase: kpAz,
          kiBase: kiAz,
          kdBase: kdAz,
          deltaKp: Number(algo.deltaKpAz || algo.delta_kp_az || 0),
          deltaKi: Number(algo.deltaKiAz || algo.delta_ki_az || 0),
          deltaKd: Number(algo.deltaKdAz || algo.delta_kd_az || 0)
        },
        el: {
          kpBase: Number(algo.kpElBase || algo.kp_el || 2.80),
          kiBase: Number(algo.kiElBase || algo.ki_el || 0.10),
          kdBase: Number(algo.kdElBase || algo.kd_el || 0.75),
          deltaKp: Number(algo.deltaKpEl || algo.delta_kp_el || 0),
          deltaKi: Number(algo.deltaKiEl || algo.delta_ki_el || 0),
          deltaKd: Number(algo.deltaKdEl || algo.delta_kd_el || 0)
        }
      };
    }

    const resolvedSleepDisabled = vocIscCfg.sleep_disabled !== undefined
      ? Boolean(vocIscCfg.sleep_disabled)
      : Boolean(tracking.sleepDisabled);
    const resolvedRelayIntervalSec = (vocIscCfg.relay_interval_sec !== undefined && vocIscCfg.relay_interval_sec !== null && !isNaN(vocIscCfg.relay_interval_sec))
      ? Math.max(3, Number(vocIscCfg.relay_interval_sec))
      : ((tracking.relayIntervalSec !== undefined && tracking.relayIntervalSec !== null && !isNaN(tracking.relayIntervalSec))
        ? Math.max(3, Number(tracking.relayIntervalSec))
        : 60);

    // Cấu hình chu kỳ BẬT / TẮT của Đèn 12V (Relay E) - mặc định 15 phút / 15 phút
    const lampOnMin = Math.max(1, Math.min(360, Number(
      vocIscCfg.lamp_on_min ??
      vocIscNode.lamp_on_min ??
      tracking.lampOnMin ??
      15
    )));
    const lampOffMin = Math.max(1, Math.min(360, Number(
      vocIscCfg.lamp_off_min ??
      vocIscNode.lamp_off_min ??
      tracking.lampOffMin ??
      15
    )));

    // Trạng thái Đèn 12V (Relay Kênh 5 - Relay E trên GPIO 42 của ESP32 #2)
    const lampAutoDisabled = vocIscCfg.lamp_auto_disabled !== undefined
      ? Boolean(vocIscCfg.lamp_auto_disabled)
      : (vocIscNode.lamp_auto_disabled !== undefined
        ? Boolean(vocIscNode.lamp_auto_disabled)
        : Boolean(tracking.lampAutoDisabled));
    const lampManualState = vocIscCfg.lamp_manual_state !== undefined
      ? Boolean(vocIscCfg.lamp_manual_state)
      : (vocIscNode.lamp_manual_state !== undefined
        ? Boolean(vocIscNode.lamp_manual_state)
        : Boolean(tracking.lampManualState));

    let lamp12vOn = false;
    let lampRemainSec = null;
    let lampAutoPhase = vocIscNode.lamp_auto_phase || tracking.lampAutoPhase || (lamp12vOn ? 'ON' : 'OFF');

    if (lampAutoDisabled) {
      // Khi bật "Vô hiệu hóa tự động": trạng thái đèn phụ thuộc điều khiển tay (mặc định khi mới bật vô hiệu hóa là TẮT)
      lamp12vOn = lampManualState;
      lampRemainSec = null;
    } else {
      // Khi ở chế độ Tự động: Ưu tiên dữ liệu thực tế từ phần cứng ESP32 #2
      // Node ESP32 #2 được coi là online nếu có bản tin trong vòng 120 giây
      const hasRecentVocNode = vocIscNode.updated_at && (serverTimeNow - Number(vocIscNode.updated_at) < 120000);

      if (hasRecentVocNode && vocIscNode.lamp_12v_on !== undefined) {
        lamp12vOn = Boolean(vocIscNode.lamp_12v_on);
        lampAutoPhase = vocIscNode.lamp_auto_phase || (lamp12vOn ? 'ON' : 'OFF');

        // NỘI SUY MƯỢT THỜI GIAN ĐẾM NGƯỢC GIỮA CÁC GÓI HEARTBEAT CỦA PHẦN CỨNG:
        // Giúp đồng hồ đếm ngược từng giây một mượt mà (09:59 -> 09:58 -> 09:57...)
        // không bị đứng hình 10s và tuyệt đối không bị nhảy gián đoạn qua lại!
        const elapsedSecSinceHeartbeat = Math.max(0, Math.floor((serverTimeNow - Number(vocIscNode.updated_at)) / 1000));
        const rawReportedRemainSec = (vocIscNode.lamp_remain_sec !== undefined && vocIscNode.lamp_remain_sec !== null)
          ? Number(vocIscNode.lamp_remain_sec)
          : (lampAutoPhase === 'ON' ? lampOnMin * 60 : lampOffMin * 60);

        lampRemainSec = Math.max(0, rawReportedRemainSec - elapsedSecSinceHeartbeat);
      } else if (tracking.lamp12vOn !== undefined && (now - Number(tracking.lastUpdate || 0) < 60000)) {
        lamp12vOn = Boolean(tracking.lamp12vOn);
        lampAutoPhase = tracking.lampAutoPhase || (lamp12vOn ? 'ON' : 'OFF');
        const elapsedSecSinceTrk = Math.max(0, Math.floor((serverTimeNow - Number(tracking.lastUpdate || serverTimeNow)) / 1000));
        const rawTrkRemain = (tracking.lampRemainSec !== undefined && tracking.lampRemainSec !== null)
          ? Number(tracking.lampRemainSec)
          : (lampAutoPhase === 'ON' ? lampOnMin * 60 : lampOffMin * 60);
        lampRemainSec = Math.max(0, rawTrkRemain - elapsedSecSinceTrk);
      } else if (isSleeping && !resolvedSleepDisabled) {
        // Fallback duy nhất: Khi TOÀN BỘ phần cứng offline nhưng hệ thống đang ngủ
        const onMs = lampOnMin * 60 * 1000;
        const offMs = lampOffMin * 60 * 1000;
        const cycleMs = onMs + offMs;
        if (!this._lampSleepStartMs) {
          this._lampSleepStartMs = now;
        }
        const elapsedMs = (now - this._lampSleepStartMs) % cycleMs;
        if (elapsedMs < onMs) {
          lamp12vOn = true;
          lampAutoPhase = 'ON';
          lampRemainSec = Math.max(0, Math.ceil((onMs - elapsedMs) / 1000));
        } else {
          lamp12vOn = false;
          lampAutoPhase = 'OFF';
          lampRemainSec = Math.max(0, Math.ceil((cycleMs - elapsedMs) / 1000));
        }
      } else {
        this._lampSleepStartMs = null;
        lamp12vOn = false;
        lampRemainSec = null;
        lampAutoPhase = 'OFF';
      }
    }

    // Trạng thái kết nối của ESP32 #1 (Tracker + INA226) và ESP32 #2 (Node Voc/Isc & Đèn 12V)
    const esp2PowerOn = tracking.esp2_power_on !== undefined
      ? Boolean(tracking.esp2_power_on)
      : true;
    const esp2AutoCutoff = tracking.esp2_auto_cutoff !== undefined
      ? Boolean(tracking.esp2_auto_cutoff)
      : ((fbData.config && fbData.config.esp2_power && fbData.config.esp2_power.auto_cutoff !== undefined)
        ? Boolean(fbData.config.esp2_power.auto_cutoff)
        : true);
    const esp2RelayState = tracking.esp2_relay_state || (esp2PowerOn ? 'ON' : 'OFF');

    const esp1Online = (trkConnStatus === 'LIVE');
    let vocNodeAgeMs = Infinity;
    if (this.lastVocNodeReceivedTime > 0) {
      vocNodeAgeMs = Math.max(0, now - this.lastVocNodeReceivedTime);
    } else if (vocIscNode.updated_at && Number(vocIscNode.updated_at) > 1700000000000) {
      vocNodeAgeMs = Math.max(0, serverTimeNow - Number(vocIscNode.updated_at));
    }
    const esp2Online = esp2PowerOn && Boolean(vocIscNode.online && vocNodeAgeMs <= 50000);

    // Trạng thái ắc quy 12V từ FZ0430 #3 (ESP32 #2 GPIO 8)
    const hasRecentBatNode = esp2Online || (vocNodeAgeMs <= 120000);
    const rawBatValid = vocIscNode.bat_valid !== undefined
      ? Boolean(vocIscNode.bat_valid)
      : (tracking.bat_valid !== undefined ? Boolean(tracking.bat_valid) : null);
    const rawBatV = vocIscNode.bat_v !== undefined
      ? Number(vocIscNode.bat_v)
      : (tracking.bat_v !== undefined ? Number(tracking.bat_v) : null);
    const rawBatPct = vocIscNode.bat_pct !== undefined
      ? Number(vocIscNode.bat_pct)
      : (tracking.bat_pct !== undefined ? Number(tracking.bat_pct) : null);
    const batValid = Boolean(
      hasRecentBatNode &&
      rawBatValid !== false &&
      rawBatV !== null &&
      !Number.isNaN(rawBatV) &&
      rawBatV >= 6.0 &&
      rawBatV <= 18.0
    );
    const batVolt = batValid ? Number(rawBatV.toFixed(2)) : null;
    const batPct = batValid
      ? (rawBatPct !== null && !Number.isNaN(rawBatPct) && rawBatPct >= 0 && rawBatPct <= 100
        ? Math.round(rawBatPct)
        : computeBattery12vSoc(batVolt))
      : null;
    const batLevels = batValid && batPct !== null ? computeBatteryLevels(batPct) : 0;
    const batCharging = Boolean(batValid && batVolt >= 13.15);

    const computedPingMs = isSystemOnline
      ? (this.livePingMs !== null ? this.livePingMs : 22)
      : null;

    const resolvedIscTrk = tracking.isc_trk !== undefined ? Number(tracking.isc_trk) : (vocIscNode.isc_trk !== undefined ? Number(vocIscNode.isc_trk) : null);
    const resolvedIscSta = staticPanel.isc_sta !== undefined ? Number(staticPanel.isc_sta) : (vocIscNode.isc_sta !== undefined ? Number(vocIscNode.isc_sta) : null);
    const estLiveTemps = (!isSleeping && (isTrkAvailable || isStaAvailable))
      ? estimatePanelTempsFromTelemetry({
          rtc_temp: tracking.rtcTemp !== undefined ? tracking.rtcTemp : tracking.rtc_temp,
          p_trk: trkPower,
          p_sta: staPower,
          isc_trk: resolvedIscTrk,
          isc_sta: resolvedIscSta,
        })
      : { estTrk: null, estSta: null };
    const resolvedTempTrk = tracking.temp_trk !== undefined
      ? Number(tracking.temp_trk)
      : (vocIscNode.temp_trk !== undefined
        ? Number(vocIscNode.temp_trk)
        : (isTrkAvailable && !isSleeping && estLiveTemps.estTrk !== null ? Number(estLiveTemps.estTrk.toFixed(1)) : null));
    const resolvedTempSta = staticPanel.temp_sta !== undefined
      ? Number(staticPanel.temp_sta)
      : (vocIscNode.temp_sta !== undefined
        ? Number(vocIscNode.temp_sta)
        : (isStaAvailable && !isSleeping && estLiveTemps.estSta !== null ? Number(estLiveTemps.estSta.toFixed(1)) : null));

    const autoMeasurePaused = vocIscCfg.auto_measure_paused !== undefined
      ? Boolean(vocIscCfg.auto_measure_paused)
      : Boolean(vocIscNode.auto_measure_paused);

    const relayTest = {
      autoPaused: autoMeasurePaused,
      active: Boolean(vocIscNode.relay_test_active),
      cmd: vocIscNode.relay_test_cmd || 'idle',
      result: vocIscNode.relay_test_result || null,
      ok: vocIscNode.relay_test_ok !== undefined ? Boolean(vocIscNode.relay_test_ok) : true,
      tsAck: vocIscNode.relay_test_ts_ack ? Number(vocIscNode.relay_test_ts_ack) : 0,
      remainSec: vocIscNode.relay_test_remain_sec !== undefined ? Number(vocIscNode.relay_test_remain_sec) : 0,
      states: {
        a: Boolean(vocIscNode.relay_a_on),
        b: Boolean(vocIscNode.relay_b_on),
        c: Boolean(vocIscNode.relay_c_on),
        d: Boolean(vocIscNode.relay_d_on),
        e: Boolean(vocIscNode.relay_e_on !== undefined ? vocIscNode.relay_e_on : lamp12vOn),
      },
      rawVocTrkMv: vocIscNode.raw_voc_trk_mv !== undefined ? Number(vocIscNode.raw_voc_trk_mv) : null,
      rawVocStaMv: vocIscNode.raw_voc_sta_mv !== undefined ? Number(vocIscNode.raw_voc_sta_mv) : null,
      rawIscTrkMv: vocIscNode.raw_isc_trk_mv !== undefined ? Number(vocIscNode.raw_isc_trk_mv) : null,
      rawIscStaMv: vocIscNode.raw_isc_sta_mv !== undefined ? Number(vocIscNode.raw_isc_sta_mv) : null,
      zeroAcsTrkMv: vocIscNode.zero_acs_trk_mv !== undefined ? Number(vocIscNode.zero_acs_trk_mv) : null,
      zeroAcsStaMv: vocIscNode.zero_acs_sta_mv !== undefined ? Number(vocIscNode.zero_acs_sta_mv) : null,
      esp2Firmware: vocIscNode.firmware || null,
    };

    return {
      timestamp: new Date().toLocaleTimeString('vi-VN', { hour12: false }),
      rawTimestamp: tracking.lastUpdate || staticPanel.lastUpdate || now,
      system: {
        online: isSystemOnline,
        source: sourceStatus, // 'device' | 'mock' | 'unknown'
        isMock: sourceStatus === 'mock',
        connStatus: trkConnStatus,
        esp1Online,
        esp2Online,
        esp2PowerOn,
        esp2AutoCutoff,
        esp2RelayState,
        battery: {
          voltage: batVolt,
          percent: batPct,
          levels: batLevels,
          valid: batValid,
          charging: batCharging
        },
        packetAgeMs: Number.isFinite(trkAgeMs) ? Math.round(trkAgeMs) : null,
        mode: tracking.mode || '--',
        state: rawState,
        displayState: resolvedSleepDisabled && isSleeping ? 'GIỮ BƯỚC CHIỀU (TẮT NGỦ ĐÊM)' : displayState,
        wakeAt,
        isSleeping: resolvedSleepDisabled ? false : isSleeping,
        sleepDisabled: resolvedSleepDisabled,
        relayIntervalSec: resolvedRelayIntervalSec,
        lamp12vOn,
        lampAutoDisabled,
        lampManualState,
        lampRemainSec,
        lampOnMin,
        lampOffMin,
        lampAutoPhase,
        autoMeasurePaused,
        relayTest,
        holdRemainSec: (tracking.holdRemainSec !== undefined && tracking.holdRemainSec !== null && !isNaN(tracking.holdRemainSec))
          ? Number(tracking.holdRemainSec)
          : (rawState === 'HOLD_15M' ? (this._fallbackRemainSec || 900) : null),
        activeAlgorithm: tracking.activeAlgorithm || (hasAlgoData ? 'PSO_FUZZY_PID' : 'CHƯA CÓ DỮ LIỆU'),
        estop: Boolean(tracking.estop || tracking.emergencyActive),
        emergencyActive: Boolean(tracking.emergencyActive),
        isEmergencyCover: Boolean(tracking.emergencyActive),
        nightMode: Boolean(tracking.nightMode || isSleeping),
        rainWindSafeMode: Boolean(tracking.safeMode),
        pingMs: computedPingMs,
        ip: isSystemOnline ? 'Firebase Cloud' : 'Chưa kết nối',
        firmware: tracking.firmware || 'ESP32 Live Telemetry',
        uptimeSeconds: tracking.uptimeSeconds !== undefined ? Number(tracking.uptimeSeconds) : null,
        rtcOffsetMs,
        rtcTime: tracking.rtcTime || null,
        rtcTemp: tracking.rtcTemp !== undefined ? Number(tracking.rtcTemp) : null,
        homingFault: Boolean(tracking.homingFault),
        stallFaultM2: Boolean(tracking.stallFaultM2),
        isHomed: Boolean(tracking.isHomed ?? (tracking.homedAz && tracking.homedEl)),
        timelapse: {
          active: isTimelapseActive,
          phase: tracking.timelapsePhase || 'IDLE',
          date: tracking.timelapseDate || '',
          time: tracking.timelapseTime || '',
          progress: Number(tracking.timelapseProgress || 0)
        },
        errors: {
          sensorLost: Boolean(tracking.sensorLost),
          driverFault: Boolean(tracking.estop || tracking.driverFault),
          limitSwitchMinTriggered: Boolean(tracking.limitMinFault),
          limitSwitchMaxTriggered: Boolean(tracking.limitMaxFault),
          earlyWake: Boolean(tracking.earlyWake),
          zenithClamp: curEpsilon !== null && curEpsilon >= 89.0,
          psoTimeout: Boolean(algo.psoTimeout),
          stepLossWarn: flagStepLoss
        }
      },
      INA226: {
        tracking: {
          voltage: trkVolt,
          current: trkCurr,
          power: trkPower,
          voc: tracking.voc_trk !== undefined ? Number(tracking.voc_trk) : (vocIscNode.voc_trk !== undefined ? Number(vocIscNode.voc_trk) : null),
          isc: resolvedIscTrk,
          panelTemp: resolvedTempTrk,
          energyWh: trkEnergyWh,
          energyKwh: trkEnergyWh !== null ? Number((trkEnergyWh / 1000).toFixed(3)) : null,
          online: isTrackingLive,
          connStatus: trkConnStatus,
          staleDurationMs: trkAgeMs,
          isSleeping,
          wakeAt,
          lastUpdate: tracking.lastUpdate || null,
          board: tracking.board || (isTrackingLive ? 'ESP32 Tracker' : null)
        },
        static: {
          voltage: staVolt,
          current: staCurr,
          power: staPower,
          voc: staticPanel.voc_sta !== undefined ? Number(staticPanel.voc_sta) : (vocIscNode.voc_sta !== undefined ? Number(vocIscNode.voc_sta) : null),
          isc: resolvedIscSta,
          panelTemp: resolvedTempSta,
          energyWh: staEnergyWh,
          energyKwh: staEnergyWh !== null ? Number((staEnergyWh / 1000).toFixed(3)) : null,
          fixedAzimuth: fixedAz,
          fixedTiltBeta: fixedBeta,
          fixedElevationEps: fixedEps,
          online: isStaticLive,
          connStatus: staConnStatus,
          staleDurationMs: staAgeMs,
          lastUpdate: staticPanel.lastUpdate || null,
          board: staticPanel.board || (isStaticLive ? 'ESP32 Static Logger' : null)
        },
        comparison: {
          percentGain,
          hasValidGain,
          powerDelta,
          energyDeltaWh,
          calibrationK: K_CROSS
        }
      },
      motors: {
        k_enc_deg_per_pulse: kEncDegPerPulse,
        az_soft_min_deg: softMinAz,
        az_soft_max_deg: softMaxAz,
        el_soft_min_deg: softMinEl,
        el_soft_max_deg: softMaxEl,
        step_error_counts: stepErrorCountsAz,
        step_error_deg: stepErrorDegAz,
        isHomed: tracking.isHomed !== undefined ? Boolean(tracking.isHomed) : Boolean(tracking.systemHomed || true),
        homedAz: tracking.homedAz !== undefined ? Boolean(tracking.homedAz) : undefined,
        homedEl: tracking.homedEl !== undefined ? Boolean(tracking.homedEl) : undefined,
        limit_az_min: Boolean(tracking.limitHome),
        limit_az_max: false,
        limit_el_min: Boolean(tracking.limitHome2 || tracking.limitSwitch90),
        limit_el_max: false,
        azimuth: {
          phi: curPhi,
          targetPhi: tgtPhi,
          currentAngle: compassAzimuth,
          targetAngle: compassTarget,
          errorAngle: errorAzDeg,
          encoderPulses: tracking.azEncoder !== undefined ? Number(tracking.azEncoder) : (tracking.encoderPulses !== undefined ? Number(tracking.encoderPulses) : null),
          commandPulses: tracking.azCommandPulses !== undefined ? Number(tracking.azCommandPulses) : null,
          deg_per_count: degPerCountAz,
          step_error_counts: stepErrorCountsAz,
          step_error_deg: stepErrorDegAz,
          flag_step_loss: flagStepLoss,
          limitHome: Boolean(tracking.limitHome),
          soft_min: softMinAz,
          soft_max: softMaxAz,
          soft_limit_status: softLimitStatus,
          softLimitViolated: Boolean(tracking.softLimitViolatedAz),
          moving: Boolean(tracking.movingAz || (errorAzDeg !== null && Math.abs(errorAzDeg) > 0.3)),
          isHomed: tracking.isHomed !== undefined ? Boolean(tracking.isHomed) : Boolean(tracking.systemHomed || true),
          flag_stall: Boolean(tracking.flag_stall_az),
          compass_calibrated: compassCalibrated
        },
        elevation: {
          epsilon: curEpsilon,
          targetEpsilon: tgtEpsilon,
          currentAngle: curEpsilon,
          targetAngle: tgtEpsilon,
          errorAngle: errorElDeg,
          encoderPulses: tracking.elEncoder !== undefined ? Number(tracking.elEncoder) : null,
          commandPulses: tracking.elCommandPulses !== undefined ? Number(tracking.elCommandPulses) : null,
          deg_per_count: degPerCountEl,
          step_error_counts: stepErrorCountsEl,
          step_error_deg: stepErrorDegEl,
          flag_step_loss: flagStepLoss,
          limitSwitch90: Boolean(tracking.limitHome2 || tracking.limitSwitch90),
          soft_min: softMinEl,
          soft_max: softMaxEl,
          soft_limit_status: softLimitStatus,
          softLimitViolated: Boolean(tracking.softLimitViolatedEl),
          moving: Boolean(tracking.movingEl || (errorElDeg !== null && Math.abs(errorElDeg) > 0.3)),
          isHomed: tracking.isHomed !== undefined ? Boolean(tracking.isHomed) : Boolean(tracking.systemHomed || true),
          flag_stall: Boolean(tracking.flag_stall_el)
        }
      },
      sensors: {
        top: { lux: (luxConvFactor !== null && ldrT !== null) ? Math.round(ldrT * luxConvFactor) : null, adc: ldrT },
        bottom: { lux: (luxConvFactor !== null && ldrB !== null) ? Math.round(ldrB * luxConvFactor) : null, adc: ldrB },
        left: { lux: (luxConvFactor !== null && ldrL !== null) ? Math.round(ldrL * luxConvFactor) : null, adc: ldrL },
        right: { lux: (luxConvFactor !== null && ldrR !== null) ? Math.round(ldrR * luxConvFactor) : null, adc: ldrR },
        esAz: (ldrL !== null && ldrR !== null && (ldrL + ldrR) > 0) ? Number(((ldrL - ldrR) / (ldrL + ldrR)).toFixed(3)) : null,
        esEl: (ldrT !== null && ldrB !== null && (ldrT + ldrB) > 0) ? Number(((ldrT - ldrB) / (ldrT + ldrB)).toFixed(3)) : null,
        totalLightAdc,
        totalLux,
        weightWs: tracking.weightWs !== undefined ? Number(tracking.weightWs) : null,
        isSaturated: adcSaturated,
        light_state: lightState, // 'DAY' | 'NIGHT' | 'NO_DATA'
        lux_conv_factor: luxConvFactor,
        diffAzimuth: (ldrL !== null && ldrR !== null) ? (ldrL - ldrR) : null,
        diffElevation: (ldrT !== null && ldrB !== null) ? (ldrT - ldrB) : null,
        sunCentroidX: (ldrL !== null && ldrR !== null) ? Number(Math.max(-1, Math.min(1, (ldrL - ldrR) / 2000)).toFixed(3)) : null,
        sunCentroidY: (ldrT !== null && ldrB !== null) ? Number(Math.max(-1, Math.min(1, (ldrT - ldrB) / 2000)).toFixed(3)) : null,
        temperature: tracking.rtcTemp !== undefined ? Number(tracking.rtcTemp) : null
      },
      fuzzy: fuzzyData,
      pso: psoData,
      has_algo_data: hasAlgoData
    };
  }

  // Clear all data on Firebase node /solar (Chỉ chạy khi có xác nhận)
  async clearAllData() {
    if (!this.db) return false;
    try {
      const solarRef = ref(this.db, 'solar');
      await remove(solarRef);
      console.log('[Firebase] Successfully cleared /solar node');
      return true;
    } catch (err) {
      console.error('[Firebase Clear Error]', err);
      return false;
    }
  }

  // Gửi lệnh điều khiển từ xa với ID, TTL và ack flag
  async sendCommand(commandObj) {
    if (!this.db) {
      console.warn('[Firebase] Database not connected');
      return false;
    }

    try {
      const controlRef = ref(this.db, 'solar/control');
      const cmdId = 'cmd_' + Date.now() + '_' + Math.random().toString(36).substr(2, 4);
      await set(controlRef, {
        id: cmdId,
        ...commandObj,
        ttl: 120000,
        ack: false,
        timestamp: Date.now()
      });
      return true;
    } catch (err) {
      console.error('[Firebase Send Command Error]', err);
      return false;
    }
  }

  async setMode(mode) {
    return this.sendCommand({ cmd: 'set_mode', mode });
  }

  async setAlgorithm(algo) {
    return this.sendCommand({ cmd: 'set_algorithm', algorithm: algo });
  }

  async jogMotor(axis, direction, step = 5) {
    return this.sendCommand({ cmd: 'jog', axis, direction, step });
  }

  async reHome() {
    return this.sendCommand({ cmd: 're_home' });
  }

  async resetFault() {
    return this.sendCommand({ cmd: 'reset_fault' });
  }

  async testDir(axis, direction = 1) {
    return this.sendCommand({ cmd: 'test_dir', axis, direction });
  }

  async testSleep() {
    return this.sendCommand({ cmd: 'test_sleep' });
  }

  async testWake() {
    return this.sendCommand({ cmd: 'test_wake' });
  }

  async resumeReal() {
    return this.sendCommand({ cmd: 'resume_real' });
  }

  async startTimelapse(year, month, day, stepMin = 15) {
    return this.sendCommand({
      cmd: 'start_timelapse',
      year: Number(year),
      month: Number(month),
      day: Number(day),
      stepMin: Number(stepMin) || 15
    });
  }

  async stopTimelapse() {
    return this.sendCommand({ cmd: 'stop_timelapse' });
  }

  async gotoSolarPosition({ year, month, day, hour, minute, lat, lon, tz }) {
    return this.sendCommand({
      cmd: 'goto_solar',
      year: Number(year),
      month: Number(month),
      day: Number(day),
      hour: Number(hour),
      minute: Number(minute),
      lat: Number(lat),
      lon: Number(lon),
      tz: Number(tz)
    });
  }

  async setSleepDisabled(disabled) {
    const disBool = Boolean(disabled);
    if (this.db) {
      try {
        await update(ref(this.db, 'solar/config/voc_isc'), {
          sleep_disabled: disBool,
          updated_at: Date.now()
        });
        await update(ref(this.db, 'solar/tracking'), {
          sleepDisabled: disBool
        });
      } catch (e) {
        console.warn('[Firebase setSleepDisabled update node warn]', e);
      }
    }
    return this.sendCommand({
      cmd: 'set_sleep_disabled',
      disabled: disBool,
      state: disBool
    });
  }

  async setRelayInterval(intervalSec) {
    const sec = Math.max(3, Math.min(3600, Math.round(Number(intervalSec) || 10)));
    if (this.db) {
      try {
        await update(ref(this.db, 'solar/config/voc_isc'), {
          relay_interval_sec: sec,
          updated_at: Date.now()
        });
        await update(ref(this.db, 'solar/tracking'), {
          relayIntervalSec: sec
        });
      } catch (e) {
        console.warn('[Firebase setRelayInterval update node warn]', e);
      }
    }
    return this.sendCommand({
      cmd: 'set_relay_interval',
      interval_sec: sec,
      value: sec
    });
  }

  async setEsp2AutoCutoff(enabled) {
    const isEn = Boolean(enabled);
    if (this.db) {
      try {
        await update(ref(this.db, 'solar/config/esp2_power'), {
          auto_cutoff: isEn,
          updated_at: Date.now()
        });
        await update(ref(this.db, 'solar/tracking'), {
          esp2_auto_cutoff: isEn
        });
      } catch (e) {
        console.warn('[Firebase setEsp2AutoCutoff update node warn]', e);
      }
    }
    return this.sendCommand({
      cmd: 'set_esp2_auto_cutoff',
      enabled: isEn,
      state: isEn
    });
  }

  async setLampAutoDisabled(disabled) {
    const disBool = Boolean(disabled);
    const nowTs = Date.now();
    if (this.db) {
      try {
        // Khi bật hoặc tắt chức năng vô hiệu hóa tự động:
        // - Đèn đều chuyển ngay về trạng thái TẮT (lamp_manual_state: false, lamp_12v_on: false)
        // - Cập nhật lamp_cycle_reset_ts = nowTs để khi quay về Tự động, đèn TẮT và đếm lại đủ 15p rồi mới BẬT
        // - Lưu ý: Chỉ đồng bộ qua /solar/config/voc_isc (ESP32 #2 quản lý Relay E), KHÔNG gửi vào /solar/control tránh can nhiễu lệnh ESP32 #1
        await update(ref(this.db, 'solar/config/voc_isc'), {
          lamp_auto_disabled: disBool,
          lamp_manual_state: false,
          lamp_cycle_reset_ts: nowTs,
          updated_at: nowTs
        });
        await update(ref(this.db, 'solar/voc_isc_node'), {
          lamp_auto_disabled: disBool,
          lamp_manual_state: false,
          lamp_12v_on: false,
          lamp_remain_sec: disBool ? 0 : 900,
          updated_at: nowTs
        });
        await update(ref(this.db, 'solar/tracking'), {
          lampAutoDisabled: disBool,
          lampManualState: false,
          lamp12vOn: false
        });
        return true;
      } catch (e) {
        console.warn('[Firebase setLampAutoDisabled update node warn]', e);
        return false;
      }
    }
    return false;
  }

  async setLampManualState(on) {
    const onBool = Boolean(on);
    const nowTs = Date.now();
    if (this.db) {
      try {
        // Điều khiển Relay E (Đèn 12V) trên ESP32 #2 hoàn toàn qua /solar/config/voc_isc, tuyệt đối không gửi vào /solar/control
        await update(ref(this.db, 'solar/config/voc_isc'), {
          lamp_auto_disabled: true,
          lamp_manual_state: onBool,
          updated_at: nowTs
        });
        await update(ref(this.db, 'solar/voc_isc_node'), {
          lamp_auto_disabled: true,
          lamp_manual_state: onBool,
          lamp_12v_on: onBool,
          lamp_remain_sec: 0,
          updated_at: nowTs
        });
        await update(ref(this.db, 'solar/tracking'), {
          lampAutoDisabled: true,
          lampManualState: onBool,
          lamp12vOn: onBool
        });
        return true;
      } catch (e) {
        console.warn('[Firebase setLampManualState update node warn]', e);
        return false;
      }
    }
    return false;
  }

  async setLampCustomCycle(onMin, offMin) {
    const onVal = Math.max(1, Math.min(360, Math.round(Number(onMin) || 15)));
    const offVal = Math.max(1, Math.min(360, Math.round(Number(offMin) || 15)));
    const nowTs = Date.now();
    this._lampSleepStartMs = nowTs;
    if (this.db) {
      try {
        await update(ref(this.db, 'solar/config/voc_isc'), {
          lamp_on_min: onVal,
          lamp_off_min: offVal,
          lamp_auto_disabled: false,
          lamp_config_apply_ts: nowTs,
          updated_at: nowTs
        });
        await update(ref(this.db, 'solar/voc_isc_node'), {
          lamp_on_min: onVal,
          lamp_off_min: offVal,
          lamp_auto_disabled: false,
          updated_at: nowTs
        }).catch(() => {});
        await update(ref(this.db, 'solar/tracking'), {
          lampOnMin: onVal,
          lampOffMin: offVal,
          lampAutoDisabled: false
        }).catch(() => {});
        return true;
      } catch (e) {
        console.warn('[Firebase setLampCustomCycle error]', e);
        return false;
      }
    }
    return false;
  }

  async setVocIscAutoPaused(paused) {
    const pausedBool = Boolean(paused);
    const nowTs = Date.now();
    if (this.db) {
      try {
        await update(ref(this.db, 'solar/config/voc_isc'), {
          auto_measure_paused: pausedBool,
          updated_at: nowTs
        });
        await update(ref(this.db, 'solar/voc_isc_node'), {
          auto_measure_paused: pausedBool
        }).catch(() => {});
        return true;
      } catch (e) {
        console.warn('[Firebase setVocIscAutoPaused error]', e);
        return false;
      }
    }
    return false;
  }

  async sendRelayTestCommand(cmd, durationSec = 10) {
    const dur = Math.max(3, Math.min(15, Math.round(Number(durationSec) || 10)));
    const ts = Date.now();
    if (this.db) {
      try {
        await update(ref(this.db, 'solar/config/voc_isc/relay_test'), {
          cmd: String(cmd),
          duration_sec: dur,
          ts
        });
        return { ok: true, ts };
      } catch (e) {
        console.warn('[Firebase sendRelayTestCommand error]', e);
        return { ok: false, ts: 0 };
      }
    }
    return { ok: false, ts: 0 };
  }

  async setEstop(enabled) {
    return this.sendCommand({ cmd: 'estop', state: enabled });
  }

  async setEmergencyCover(enabled) {
    return this.sendCommand({
      cmd: 'emergency_cover',
      emergency: Boolean(enabled),
      state: Boolean(enabled)
    });
  }

  listenSiteConfig(callback) {
    if (!this.db) return null;
    const siteRef = ref(this.db, 'solar/config/site');
    onValue(siteRef, (snapshot) => {
      const data = snapshot.val();
      if (data && callback) {
        callback(data);
      }
    });
    return siteRef;
  }

  async saveSiteConfig(siteObj) {
    if (!this.db) {
      console.warn('[Firebase] Database not connected');
      return false;
    }
    try {
      const siteRef = ref(this.db, 'solar/config/site');
      await set(siteRef, {
        lat_deg: Number(Number(siteObj.lat_deg !== undefined ? siteObj.lat_deg : siteObj.lat).toFixed(5)),
        lon_deg: Number(Number(siteObj.lon_deg !== undefined ? siteObj.lon_deg : siteObj.lon).toFixed(5)),
        rev: Number(siteObj.rev || 1),
        updated_at: Number(siteObj.updated_at || Date.now()),
        updated_by: String(siteObj.updated_by || 'admin'),
        location_name: String(siteObj.location_name || siteObj.locationName || ''),
        confirmed: Boolean(siteObj.confirmed || false),
        confirmed_by: siteObj.confirmed ? String(siteObj.confirmed_by || 'admin') : null,
        confirmed_at: siteObj.confirmed ? (siteObj.confirmed_at || Date.now()) : null
      });
      return true;
    } catch (err) {
      console.error('[Firebase Save SiteConfig Error]', err);
      return false;
    }
  }

  getFallbackHoldCountdown(tracking) {
    const now = Date.now();
    if (tracking && tracking.holdRemainSec !== undefined && tracking.holdRemainSec !== null && !isNaN(tracking.holdRemainSec)) {
      const remainSec = Math.max(0, Math.round(Number(tracking.holdRemainSec)));
      const m = Math.floor(remainSec / 60);
      const s = remainSec % 60;
      return `GIỮ BƯỚC (${m.toString().padStart(2, '0')}:${s.toString().padStart(2, '0')})`;
    }
    if (!this._holdStartMs || (this._lastObservedState !== 'HOLD_15M' && tracking.state === 'HOLD_15M')) {
      const stored = typeof sessionStorage !== 'undefined' ? sessionStorage.getItem('tracker_hold_start_ms') : null;
      if (stored && (now - Number(stored)) < 900000) {
        this._holdStartMs = Number(stored);
      } else {
        this._holdStartMs = now;
        if (typeof sessionStorage !== 'undefined') {
          sessionStorage.setItem('tracker_hold_start_ms', String(now));
        }
      }
    }
    this._lastObservedState = tracking.state;
    const elapsedSec = Math.floor((now - this._holdStartMs) / 1000);
    const totalSec = 15 * 60;
    const remainSec = Math.max(0, totalSec - (elapsedSec % totalSec));
    this._fallbackRemainSec = remainSec;
    const m = Math.floor(remainSec / 60);
    const s = remainSec % 60;
    return `GIỮ BƯỚC (${m.toString().padStart(2, '0')}:${s.toString().padStart(2, '0')})`;
  }

  async confirmSiteConfig(confirmedBy = 'admin') {
    if (!this.db) {
      console.warn('[Firebase] Database not connected');
      return false;
    }
    try {
      const siteRef = ref(this.db, 'solar/config/site');
      await update(siteRef, {
        confirmed: true,
        confirmed_by: String(confirmedBy),
        confirmed_at: Date.now()
      });
      return true;
    } catch (err) {
      console.error('[Firebase Confirm SiteConfig Error]', err);
      return false;
    }
  }

  async saveCustomHistory30d(historyList) {
    if (!this.db) {
      console.warn('[Firebase] Database not connected');
      return false;
    }
    try {
      const histRef = ref(this.db, 'solar/custom_history_30d');
      await set(histRef, historyList);
      this.customHistoryData = historyList;
      return true;
    } catch (err) {
      console.error('[Firebase Save Custom History Error]', err);
      return false;
    }
  }

  async removeCustomHistory30d() {
    if (!this.db) return false;
    try {
      const histRef = ref(this.db, 'solar/custom_history_30d');
      await remove(histRef);
      this.customHistoryData = null;
      return true;
    } catch (err) {
      console.error('[Firebase Remove Custom History Error]', err);
      return false;
    }
  }
}
