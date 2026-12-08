import React, { useState, useRef, useEffect } from 'react';
import {
  X,
  ArrowUp,
  ArrowDown,
  ArrowLeft,
  ArrowRight,
  RotateCcw,
  Moon,
  Sun,
  RefreshCw,
  HelpCircle,
  ShieldCheck,
  ShieldAlert,
  PowerOff,
  Lock,
  Unlock,
  Lightbulb,
  Zap,
  Play,
  Square,
  Calendar,
  Compass,
  MapPin,
  Clock
} from 'lucide-react';
import { formatSignedNumber, formatValueOrDash, formatDecimal, computeSignedTiltFromTelemetry, getCompassDirectionName } from '../utils/formatters';
import { calculateNoaaSolarPosition, computeMechanicalTargetsFromNoaa, SOLAR_LOCATION_PRESETS } from '../utils/solarMath';

function HelpTip({ text }) {
  return (
    <span className="relative group inline-flex items-center ml-1 text-zinc-400 hover:text-zinc-600 cursor-help" title={text}>
      <HelpCircle className="w-3.5 h-3.5 shrink-0" />
      <span className="pointer-events-none absolute bottom-full left-0 mb-1.5 hidden group-hover:block z-50 w-60 sm:w-64 p-2 bg-zinc-900 text-white text-[11px] font-normal leading-relaxed rounded-xs shadow-lg text-left">
        {text}
        <span className="absolute top-full left-3 -mt-1 border-4 border-transparent border-t-zinc-900" />
      </span>
    </span>
  );
}

export default function ManualControlModal({
  isOpen,
  onClose,
  mode = 'AUTO',
  activeAlgorithm = 'PSO_FUZZY_PID',
  system = {},
  onSetMode,
  onSetAlgorithm,
  onJog,
  onCalibrate,
  onTriggerPso,
  onPark,
  onEstop,
  onReHome,
  onResetFault,
  onTestDir,
  onTestSleep,
  onTestWake,
  onResumeReal,
  onStartTimelapse,
  onStopTimelapse,
  onGotoSolarPosition,
  siteLocation = null,
  manualSolarPreview = null,
  onClearManualSolarPreview,
  onSetSleepDisabled,
  onSetLampAutoDisabled,
  onSetLampManualState,
  onSetEsp2AutoCutoff,
  INA226 = {},
  onSetVocIscAutoPaused,
  onRelayTestCommand,
  motors,
  isExperimentLocked = false
}) {
  const [stepSize, setStepSize] = useState(5.0); // 1.0, 5.0, 10.0 deg
  const [jogBusy, setJogBusy] = useState(false);
  const [jogFeedback, setJogFeedback] = useState(null);
  const [relayBusy, setRelayBusy] = useState(false);
  const [pendingTest, setPendingTest] = useState(null);
  const [testedA, setTestedA] = useState(false);
  const [testedC, setTestedC] = useState(false);
  const [tlDate, setTlDate] = useState(() => {
    const now = new Date();
    return `${now.getFullYear()}-${String(now.getMonth() + 1).padStart(2, '0')}-${String(now.getDate()).padStart(2, '0')}`;
  });
  const [tlStepMin, setTlStepMin] = useState(15);
  const [tlBusy, setTlBusy] = useState(false);
  const [tlFeedback, setTlFeedback] = useState(null);
  const [gotoDate, setGotoDate] = useState(() => {
    const now = new Date();
    return `${now.getFullYear()}-${String(now.getMonth() + 1).padStart(2, '0')}-${String(now.getDate()).padStart(2, '0')}`;
  });
  const [gotoTime, setGotoTime] = useState(() => {
    const now = new Date();
    return `${String(now.getHours()).padStart(2, '0')}:${String(now.getMinutes()).padStart(2, '0')}`;
  });
  const [gotoLat, setGotoLat] = useState(() => String(siteLocation?.lat ?? 10.78816));
  const [gotoLon, setGotoLon] = useState(() => String(siteLocation?.lon ?? 106.66617));
  const [gotoTz, setGotoTz] = useState('7');
  const [gotoBusy, setGotoBusy] = useState(false);
  const [gotoFeedback, setGotoFeedback] = useState(null);
  const jogTimerRef = useRef(null);
  const cooldownTimerRef = useRef(null);
  const relayCooldownTimerRef = useRef(null);

  const relayTest = system?.relayTest || {};
  const autoMeasurePaused = Boolean(system?.autoMeasurePaused || relayTest.autoPaused);
  const esp2Online = Boolean(system?.esp2Online);
  const esp2Fw = relayTest.esp2Firmware || null;
  const isOutdatedEsp2 = Boolean(esp2Online && esp2Fw && esp2Fw.localeCompare('1.2.3', undefined, { numeric: true }) < 0);

  useEffect(() => {
    if (pendingTest && relayTest.tsAck && Number(relayTest.tsAck) >= Number(pendingTest.ts) && !relayTest.active) {
      setPendingTest(null);
    }
  }, [pendingTest, relayTest.tsAck, relayTest.active]);

  useEffect(() => {
    return () => {
      if (jogTimerRef.current) clearTimeout(jogTimerRef.current);
      if (cooldownTimerRef.current) clearTimeout(cooldownTimerRef.current);
      if (relayCooldownTimerRef.current) clearTimeout(relayCooldownTimerRef.current);
    };
  }, []);

  if (!isOpen) return null;

  const isMockData = system.isMock || system.source === 'mock';

  const az = motors?.azimuth || { currentAngle: null, phi: null, limitHome: false, softLimitViolated: false };
  const el = motors?.elevation || { currentAngle: null, epsilon: null, limitSwitch90: false, softLimitViolated: false };

  const phiVal = az.phi !== undefined && az.phi !== null ? az.phi : az.currentAngle;
  const epsVal = el.epsilon !== undefined && el.epsilon !== null ? el.epsilon : el.currentAngle;
  const signedTilt2 = computeSignedTiltFromTelemetry(el.encoderPulses, epsVal);

  const azSoftLimitStr = (az.soft_min !== null && az.soft_max !== null) 
    ? `[${formatDecimal(az.soft_min, 1)}°, ${formatDecimal(az.soft_max, 1)}°]` 
    : 'Chưa đo';
  const elSoftLimitStr = (el.soft_min !== null && el.soft_max !== null) 
    ? `[${formatDecimal(el.soft_min, 1)}°, ${formatDecimal(el.soft_max, 1)}°]` 
    : 'Chưa đo';

  const isManual = mode === 'MANUAL';
  const canJog = isManual && !system?.emergencyActive;
  const isSleeping = Boolean(system?.isSleeping || system?.isTestSleep || mode === 'SLEEP' || system?.state === 'DEEP_SLEEP');

  const trkIna = INA226?.tracking || {};
  const staIna = INA226?.static || {};
  const relayStates = relayTest.states || { a: false, b: false, c: false, d: false, e: Boolean(system?.lamp12vOn) };

  const sendRelayCmd = async (cmd, durationSec = 10, label = '') => {
    if (!onRelayTestCommand) return;
    if (relayBusy && cmd !== 'off') return;

    if (cmd === 'safe_test_b' && !testedA) {
      const ok = window.confirm(
        'Khuyến cáo an toàn: Bạn nên bấm [Bước 1: Test Relay A — Cắt tải 10s] trước để kiểm tra INA226 #1 có thực sự cách ly không rồi mới test ngắn mạch Relay B.\n\n(Phần cứng ESP2 vẫn có khóa liên động bật Relay A trước 250ms và ngắt quá dòng >4.5A.) Bạn vẫn muốn chạy Test Relay B ngay?'
      );
      if (!ok) return;
    }
    if (cmd === 'safe_test_d' && !testedC) {
      const ok = window.confirm(
        'Khuyến cáo an toàn: Bạn nên bấm [Bước 1: Test Relay C — Cắt tải 10s] trước để kiểm tra INA226 #2 có thực sự cách ly không rồi mới test ngắn mạch Relay D.\n\n(Phần cứng ESP2 vẫn có khóa liên động bật Relay C trước 250ms và ngắt quá dòng >4.5A.) Bạn vẫn muốn chạy Test Relay D ngay?'
      );
      if (!ok) return;
    }

    setRelayBusy(true);
    const optimisticTs = Date.now();
    setPendingTest({ cmd, ts: optimisticTs, label: label || cmd });
    try {
      const res = await onRelayTestCommand(cmd, durationSec);
      if (!res?.ok) {
        setPendingTest({ cmd, ts: optimisticTs, error: 'Không gửi được lệnh test Relay — kiểm tra kết nối Firebase!' });
      } else if (res.ts) {
        setPendingTest({ cmd, ts: res.ts, label: label || cmd });
      }
      if (cmd === 'hold_a') setTestedA(true);
      if (cmd === 'hold_c') setTestedC(true);
      if (cmd === 'off') {
        setTimeout(() => setPendingTest(null), 1500);
      }
    } catch (err) {
      setPendingTest({ cmd, ts: optimisticTs, error: `Lỗi gửi lệnh: ${err?.message || 'Không xác định'}` });
    }
    if (relayCooldownTimerRef.current) clearTimeout(relayCooldownTimerRef.current);
    relayCooldownTimerRef.current = setTimeout(() => setRelayBusy(false), 900);
  };

  const handleJogClick = async (axis, delta) => {
    if (!canJog || !onJog || jogBusy) return;
    setJogBusy(true);
    const label = axis === 'azimuth'
      ? `Trục 1 (φ ${delta > 0 ? '+' : '−'}${formatDecimal(Math.abs(delta), 0)}°)`
      : `Trục 2 (${delta > 0 ? 'nghiêng sáng +' : 'nghiêng chiều −'}${formatDecimal(Math.abs(delta), 0)}°)`;
    setJogFeedback({ type: 'info', text: `Đang gửi lệnh ${label}...` });
    try {
      const ok = await onJog(axis, delta);
      if (ok === false) {
        setJogFeedback({ type: 'error', text: `Không gửi được lệnh ${label} — kiểm tra kết nối Firebase!` });
      } else {
        setJogFeedback({ type: 'ok', text: `Đã gửi lệnh ${label}. Mạch sẽ phản hồi trong ~1–2 giây.` });
      }
    } catch (err) {
      setJogFeedback({ type: 'error', text: `Lỗi gửi lệnh: ${err?.message || 'Không xác định'}` });
    }
    if (cooldownTimerRef.current) clearTimeout(cooldownTimerRef.current);
    cooldownTimerRef.current = setTimeout(() => setJogBusy(false), 700);
    if (jogTimerRef.current) clearTimeout(jogTimerRef.current);
    jogTimerRef.current = setTimeout(() => setJogFeedback(null), 2800);
  };

  return (
    <div
      data-testid="manual-modal-backdrop"
      onClick={onClose}
      className="fixed inset-x-0 top-0 bottom-[calc(62px+env(safe-area-inset-bottom,0px))] sm:inset-0 z-40 sm:z-50 flex items-center justify-center p-2.5 sm:p-6 bg-black/50 backdrop-blur-xs"
    >
      <div
        data-testid="manual-modal-card"
        onClick={(e) => e.stopPropagation()}
        className="bg-white border border-zinc-300 rounded-sm w-full max-w-2xl max-h-full sm:max-h-[92vh] flex flex-col shadow-xl overflow-hidden"
      >
        
        {/* Banner cảnh báo Khóa Dừng khẩn cấp / Phủ bạt */}
        {system?.emergencyActive && (
          <div className="bg-amber-500 text-slate-950 font-bold text-xs py-2 px-4 text-center shrink-0 border-b border-amber-600">
            ⚠️ HỆ THỐNG ĐANG KHÓA AN TOÀN (DỪNG KHẨN CẤP / PHỦ BẠT)
            <div className="font-normal text-[11px] mt-0.5 text-slate-900">
              Mọi lệnh di chuyển sẽ bị chặn cho đến khi mở khóa. Hãy nhấn nút màu cam <b>[MỞ KHÓA HOẠT ĐỘNG]</b> trên thanh tiêu đề!
            </div>
          </div>
        )}

        {/* Banner dữ liệu giả lập nếu có */}
        {isMockData && (
          <div className="bg-red-700 text-white text-xs font-semibold py-1.5 px-4 text-center shrink-0">
            Dữ liệu giả lập, không phải số đo thật từ firmware
          </div>
        )}

        {/* Tiêu đề Modal */}
        <div className="p-4 border-b border-zinc-200 flex items-center justify-between">
          <div>
            <div className="flex items-center gap-2">
              <h2 className="text-base font-bold text-zinc-950">
                Bảng điều khiển hệ thống
              </h2>
              {isExperimentLocked && (
                <span className="px-2 py-0.5 text-xs text-amber-800 bg-amber-50 border border-amber-300 rounded-sm">
                  Đang khóa thí nghiệm
                </span>
              )}
            </div>
            <p className="text-xs text-zinc-500 mt-0.5">
              Chọn chế độ vận hành, giải thuật và điều khiển dịch chuyển góc quay (Jog)
            </p>
          </div>
          <button
            onClick={onClose}
            className="p-1.5 text-zinc-500 hover:text-zinc-900 border border-zinc-300 rounded-sm cursor-pointer"
            title="Đóng cửa sổ"
          >
            <X className="w-4 h-4" />
          </button>
        </div>

        {/* Thân Modal */}
        <div className="p-4 sm:p-5 overflow-y-auto space-y-4 text-xs sm:text-sm flex-1">
          
          {/* 1. CHỌN CHẾ ĐỘ VẬN HÀNH */}
          <div>
            <div className="flex items-center justify-between mb-2">
              <label className="text-xs font-bold text-zinc-800">
                1. Chế độ vận hành
              </label>
              {isExperimentLocked && (
                <span className="text-xs text-amber-700">
                  Đang trong giai đoạn đo 30 ngày (Khóa Jog để bảo toàn số liệu)
                </span>
              )}
            </div>

            <div className="grid grid-cols-2 sm:grid-cols-4 gap-2">
              {/* Tự động */}
              <button
                type="button"
                onClick={() => onSetMode && onSetMode('AUTO')}
                className={`p-2.5 text-left border rounded-sm transition-colors cursor-pointer ${
                  mode === 'AUTO'
                    ? 'border-blue-700 bg-blue-50/60 text-blue-900 font-semibold'
                    : 'border-zinc-300 bg-white hover:bg-zinc-50 text-zinc-700'
                }`}
              >
                <div className="font-bold">Tự động</div>
                <div className="text-[11px] text-zinc-500 mt-0.5">Theo quang sai & quỹ đạo</div>
              </button>

              {/* Thủ công */}
              <button
                type="button"
                onClick={() => onSetMode && onSetMode('MANUAL')}
                className={`p-2.5 text-left border rounded-sm transition-colors cursor-pointer ${
                  mode === 'MANUAL'
                    ? 'border-blue-700 bg-blue-50/60 text-blue-900 font-semibold'
                    : 'border-zinc-300 bg-white hover:bg-zinc-50 text-zinc-700'
                }`}
              >
                <div className="font-bold">Thủ công</div>
                <div className="text-[11px] text-zinc-500 mt-0.5">Cho phép Jog góc</div>
              </button>

              {/* Vị trí nghỉ (Park) */}
              <button
                type="button"
                onClick={() => onSetMode && onSetMode('PARK')}
                className={`p-2.5 text-left border rounded-sm transition-colors cursor-pointer ${
                  mode === 'PARK'
                    ? 'border-blue-700 bg-blue-50/60 text-blue-900 font-semibold'
                    : 'border-zinc-300 bg-white hover:bg-zinc-50 text-zinc-700'
                }`}
              >
                <div className="font-bold">Vị trí nghỉ</div>
                <div className="text-[11px] text-zinc-500 mt-0.5">Park (φ=0°, ε=90°)</div>
              </button>

              {/* Dừng phần mềm */}
              <button
                type="button"
                onClick={onEstop}
                className={`p-2.5 text-left border rounded-sm transition-colors cursor-pointer ${
                  system?.estop
                    ? 'border-red-700 bg-red-100 text-red-900 font-bold'
                    : 'border-red-300 bg-red-50/50 hover:bg-red-50 text-red-800'
                }`}
                title="Dừng lệnh phần mềm (Software Stop)"
              >
                <div className="font-bold">Dừng phần mềm</div>
                <div className="text-[11px] text-red-600 mt-0.5">Hủy lệnh tức thời</div>
              </button>
            </div>
          </div>

          {/* 2. CHỌN THUẬT TOÁN ĐIỀU HƯỚNG */}
          <div className="p-3 bg-zinc-50 border border-zinc-200 rounded-sm space-y-2">
            <div className="flex items-center justify-between">
              <label className="text-xs font-bold text-zinc-800">
                2. Lựa chọn thuật toán điều hướng (Chạy đối chứng trên cùng giàn)
              </label>
            </div>

            <div className="grid grid-cols-3 gap-2">
              <button
                type="button"
                onClick={() => onSetAlgorithm && onSetAlgorithm('PID')}
                className={`p-2 border rounded-sm text-left transition-colors cursor-pointer ${
                  activeAlgorithm === 'PID'
                    ? 'border-blue-700 bg-white font-semibold text-blue-900 shadow-xs'
                    : 'border-zinc-200 bg-zinc-50 hover:bg-white text-zinc-700'
                }`}
              >
                <div className="font-bold text-xs">PID</div>
                <div className="text-[11px] text-zinc-500">Bộ điều khiển cơ bản</div>
              </button>

              <button
                type="button"
                onClick={() => onSetAlgorithm && onSetAlgorithm('FUZZY_PID')}
                className={`p-2 border rounded-sm text-left transition-colors cursor-pointer ${
                  activeAlgorithm === 'FUZZY_PID'
                    ? 'border-blue-700 bg-white font-semibold text-blue-900 shadow-xs'
                    : 'border-zinc-200 bg-zinc-50 hover:bg-white text-zinc-700'
                }`}
              >
                <div className="font-bold text-xs">Fuzzy-PID</div>
                <div className="text-[11px] text-zinc-500">Chỉnh định mờ Kp, Ki, Kd</div>
              </button>

              <button
                type="button"
                onClick={() => onSetAlgorithm && onSetAlgorithm('PSO_FUZZY_PID')}
                className={`p-2 border rounded-sm text-left transition-colors cursor-pointer ${
                  activeAlgorithm === 'PSO_FUZZY_PID'
                    ? 'border-blue-700 bg-white font-semibold text-blue-900 shadow-xs'
                    : 'border-zinc-200 bg-zinc-50 hover:bg-white text-zinc-700'
                }`}
              >
                <div className="font-bold text-xs text-blue-700">PSO + Fuzzy-PID</div>
                <div className="text-[11px] text-zinc-500">Tối ưu hóa bầy đàn</div>
              </button>
            </div>
          </div>

          {/* 3. ĐIỀU CHỈNH GÓC QUAY (JOG) */}
          <div className="p-3 bg-zinc-50 border border-zinc-200 rounded-sm space-y-3">
            <div className="flex flex-wrap items-center justify-between gap-2 pb-2 border-b border-zinc-200">
              <div>
                <span className="text-xs font-bold text-zinc-800 block">
                  3. Điều chỉnh góc quay (Jog)
                </span>
                {!isManual && (
                  <div className="flex flex-wrap items-center gap-2 mt-1">
                    <span className="text-[11px] text-amber-700">
                      (Đang ở chế độ <b>{mode || 'AUTO'}</b> — cần bật Thủ công để Jog)
                    </span>
                    <button
                      type="button"
                      onClick={() => onSetMode && onSetMode('MANUAL')}
                      className="px-2 py-0.5 text-[11px] font-semibold bg-blue-600 hover:bg-blue-700 text-white rounded-xs cursor-pointer"
                    >
                      Bấm để bật Thủ công &amp; mở khóa Jog
                    </button>
                  </div>
                )}
              </div>

              {/* Bộ chọn bước góc */}
              <div className="flex items-center gap-1 border border-zinc-300 rounded-sm p-0.5 bg-white text-xs">
                <span className="text-zinc-500 px-1">Bước:</span>
                {[1.0, 5.0, 10.0].map((step) => (
                  <button
                    key={step}
                    type="button"
                    onClick={() => setStepSize(step)}
                    className={`px-2 py-0.5 rounded-xs transition-colors cursor-pointer ${
                      stepSize === step
                        ? 'bg-zinc-800 text-white font-semibold'
                        : 'text-zinc-600 hover:text-zinc-900'
                    }`}
                  >
                    {formatDecimal(step, 0)}°
                  </button>
                ))}
              </div>
            </div>

            {/* Bảng góc hiện tại */}
            <div className="grid grid-cols-2 gap-3 text-xs">
              <div className="p-2.5 bg-white border border-zinc-200 rounded-sm">
                <span className="text-zinc-500 block">Động cơ 1: Góc quay φ (Azimuth)</span>
                <span className="text-base sm:text-lg font-bold text-zinc-900 block mt-0.5">
                  {phiVal !== null ? formatSignedNumber(phiVal, 1, '°') : '--'}
                </span>
                <span className="text-[11px] text-zinc-500 block mt-0.5">
                  Giới hạn mềm: {azSoftLimitStr}
                </span>
              </div>
              <div className="p-2.5 bg-white border border-zinc-200 rounded-sm">
                <span className="text-zinc-500 block">Động cơ 2: Độ ngửa ε (Elevation)</span>
                <span className="text-base sm:text-lg font-bold text-zinc-900 block mt-0.5">
                  {epsVal !== null ? formatValueOrDash(epsVal, 1, '°') : '--'}
                  {signedTilt2 !== null && (
                    <span className="text-xs font-semibold text-zinc-600 ml-1.5">
                      (Góc nghiêng: {formatSignedNumber(signedTilt2, 1, '°')})
                    </span>
                  )}
                </span>
                <span className="text-[11px] text-zinc-500 block mt-0.5">
                  Giới hạn mềm: {elSoftLimitStr}
                </span>
              </div>
            </div>

            {/* Bàn phím Jog 4 hướng */}
            <div className={`flex flex-col items-center justify-center pt-2 gap-2 ${!canJog ? 'opacity-40 pointer-events-none' : ''}`}>
              {/* Nghiêng sáng */}
              <button
                type="button"
                disabled={!canJog || jogBusy}
                onClick={() => handleJogClick('elevation', stepSize)}
                className="w-56 py-2 bg-white hover:bg-zinc-100 disabled:cursor-not-allowed border border-zinc-300 text-zinc-800 font-semibold text-xs rounded-sm flex items-center justify-center gap-1.5 cursor-pointer"
                title="Nghiêng về phía sáng (+tilt, tiến về CTHT 2)"
              >
                <ArrowUp className="w-3.5 h-3.5 text-zinc-600" />
                <span>Nghiêng sáng +{formatDecimal(stepSize, 0)}° (Về CTHT 2)</span>
              </button>

              {/* Trái / Phải */}
              <div className="flex items-center gap-2">
                <button
                  type="button"
                  disabled={!canJog || jogBusy}
                  onClick={() => handleJogClick('azimuth', -stepSize)}
                  className="w-44 py-2 bg-white hover:bg-zinc-100 disabled:cursor-not-allowed border border-zinc-300 text-zinc-800 font-semibold text-xs rounded-sm flex items-center justify-center gap-1.5 cursor-pointer"
                  title="Quay sang trái (φ giảm)"
                >
                  <ArrowLeft className="w-3.5 h-3.5 text-zinc-600" />
                  <span>Trái −{formatDecimal(stepSize, 0)}° (φ giảm)</span>
                </button>

                <button
                  type="button"
                  disabled={!canJog || jogBusy}
                  onClick={() => handleJogClick('azimuth', stepSize)}
                  className="w-44 py-2 bg-white hover:bg-zinc-100 disabled:cursor-not-allowed border border-zinc-300 text-zinc-800 font-semibold text-xs rounded-sm flex items-center justify-center gap-1.5 cursor-pointer"
                  title="Quay sang phải (φ tăng)"
                >
                  <span>Phải +{formatDecimal(stepSize, 0)}° (φ tăng)</span>
                  <ArrowRight className="w-3.5 h-3.5 text-zinc-600" />
                </button>
              </div>

              {/* Nghiêng chiều */}
              <button
                type="button"
                disabled={!canJog || jogBusy}
                onClick={() => handleJogClick('elevation', -stepSize)}
                className="w-56 py-2 bg-white hover:bg-zinc-100 disabled:cursor-not-allowed border border-zinc-300 text-zinc-800 font-semibold text-xs rounded-sm flex items-center justify-center gap-1.5 cursor-pointer"
                title="Nghiêng về phía chiều (−tilt, ra xa CTHT 2)"
              >
                <ArrowDown className="w-3.5 h-3.5 text-zinc-600" />
                <span>Nghiêng chiều −{formatDecimal(stepSize, 0)}° (Ra xa CTHT 2)</span>
              </button>
            </div>

            {jogFeedback && (
              <div className={`text-[11px] font-medium px-2.5 py-1.5 rounded-xs border text-center ${
                jogFeedback.type === 'error'
                  ? 'bg-red-50 text-red-700 border-red-200'
                  : jogFeedback.type === 'ok'
                    ? 'bg-emerald-50 text-emerald-700 border-emerald-200'
                    : 'bg-blue-50 text-blue-700 border-blue-200'
              }`}>
                {jogFeedback.text}
              </div>
            )}
          </div>

          {/* 3B. QUAY TỚI VỊ TRÍ MẶT TRỜI THEO THỜI GIAN & TỌA ĐỘ (THỦ CÔNG) */}
          {(() => {
            const parsedLat = parseFloat(String(gotoLat).replace(',', '.'));
            const parsedLon = parseFloat(String(gotoLon).replace(',', '.'));
            const parsedTz = parseFloat(String(gotoTz).replace(',', '.'));
            const dateParts = String(gotoDate || '').split('-').map(Number);
            const timeParts = String(gotoTime || '').split(':').map(Number);

            const dateValid =
              dateParts.length === 3 &&
              dateParts[0] >= 2020 &&
              dateParts[0] <= 2050 &&
              dateParts[1] >= 1 &&
              dateParts[1] <= 12 &&
              dateParts[2] >= 1 &&
              dateParts[2] <= 31;
            const timeValid =
              timeParts.length >= 2 &&
              !Number.isNaN(timeParts[0]) &&
              !Number.isNaN(timeParts[1]) &&
              timeParts[0] >= 0 &&
              timeParts[0] <= 23 &&
              timeParts[1] >= 0 &&
              timeParts[1] <= 59;
            const coordValid =
              !Number.isNaN(parsedLat) &&
              parsedLat >= -90 &&
              parsedLat <= 90 &&
              !Number.isNaN(parsedLon) &&
              parsedLon >= -180 &&
              parsedLon <= 180 &&
              !Number.isNaN(parsedTz) &&
              parsedTz >= -12 &&
              parsedTz <= 14;
            const inputsValid = dateValid && timeValid && coordValid;

            const previewSolar = inputsValid
              ? calculateNoaaSolarPosition(
                  new Date(dateParts[0], dateParts[1] - 1, dateParts[2], timeParts[0], timeParts[1], 0),
                  parsedLat,
                  parsedLon,
                  parsedTz
                )
              : null;
            const previewTargets =
              previewSolar && previewSolar.isDaylight
                ? computeMechanicalTargetsFromNoaa(previewSolar.azimuthDeg, previewSolar.elevationDeg)
                : { phiTarget: 0, elTiltTarget: 0, epsilonTarget: 90, isFlipped: false, clampedAz: false, clampedEl: false };

            const canGotoSolar =
              isManual && !system?.emergencyActive && !isExperimentLocked && inputsValid && !gotoBusy;

            const handleGotoSubmit = async () => {
              if (!canGotoSolar || !onGotoSolarPosition || !inputsValid) return;
              setGotoBusy(true);
              setGotoFeedback(null);
              const payload = {
                year: dateParts[0],
                month: dateParts[1],
                day: dateParts[2],
                hour: timeParts[0],
                minute: timeParts[1],
                lat: parsedLat,
                lon: parsedLon,
                tz: parsedTz,
                isDaylight: Boolean(previewSolar?.isDaylight)
              };
              try {
                const ok = await onGotoSolarPosition(payload);
                if (ok === false) {
                  setGotoFeedback({
                    type: 'error',
                    text: 'Không thể gửi lệnh quay tới vị trí Mặt trời — kiểm tra chế độ Thủ công hoặc kết nối!'
                  });
                } else {
                  const dStr = `${String(payload.day).padStart(2, '0')}/${String(payload.month).padStart(2, '0')}/${payload.year}`;
                  const tStr = `${String(payload.hour).padStart(2, '0')}:${String(payload.minute).padStart(2, '0')}`;
                  setGotoFeedback({
                    type: 'ok',
                    text: previewSolar?.isDaylight
                      ? `Đã gửi lệnh quay tới ${dStr} ${tStr} (φ=${formatDecimal(previewTargets.phiTarget, 1)}°, nghiêng=${formatSignedNumber(previewTargets.elTiltTarget, 1, '°')}).`
                      : `Đã gửi lệnh quay (${dStr} ${tStr}): Mặt trời dưới chân trời → đưa về tư thế nghỉ Zenith (0°).`
                  });
                }
              } catch (err) {
                setGotoFeedback({
                  type: 'error',
                  text: `Lỗi gửi lệnh: ${err?.message || 'Không xác định'}`
                });
              } finally {
                setTimeout(() => setGotoBusy(false), 500);
              }
            };

            return (
              <div data-testid="goto-solar-panel" className="p-3 bg-sky-50/50 border border-sky-200 rounded-sm space-y-2.5">
                <div className="flex flex-wrap items-center justify-between gap-2 pb-2 border-b border-sky-200/80">
                  <div>
                    <span className="text-xs font-bold text-zinc-900 flex items-center gap-1.5">
                      <Compass className="w-3.5 h-3.5 text-sky-700 shrink-0" />
                      <span>3B. Quay tới vị trí Mặt trời theo Thời gian &amp; Tọa độ (Thủ công)</span>
                      <HelpTip text="Chỉ khả dụng ở chế độ Thủ công (MANUAL). Nhập ngày/giờ và tọa độ (Vĩ độ, Kinh độ, UTC) để tính toán NOAA chuẩn xác và quay 2 trục thật đến góc đón nắng tương ứng mà không ghi đè tọa độ gốc của giàn pin." />
                    </span>
                    {!isManual && (
                      <div className="flex flex-wrap items-center gap-2 mt-1">
                        <span className="text-[11px] text-amber-700">
                          (Chỉ khả dụng ở chế độ <b>Thủ công</b> — hiện đang ở <b>{mode || 'AUTO'}</b>)
                        </span>
                        <button
                          type="button"
                          onClick={() => onSetMode && onSetMode('MANUAL')}
                          className="px-2 py-0.5 text-[11px] font-semibold bg-blue-600 hover:bg-blue-700 text-white rounded-xs cursor-pointer"
                        >
                          Chuyển sang Thủ công
                        </button>
                      </div>
                    )}
                  </div>
                  {manualSolarPreview && (
                    <span className="px-2 py-0.5 rounded-xs text-[11px] font-semibold border bg-sky-700 text-white border-sky-800">
                      ĐANG XEM MÔ PHỎNG NOAA
                    </span>
                  )}
                </div>

                {/* Ngày & Giờ */}
                <div className="grid grid-cols-1 sm:grid-cols-12 gap-2 items-center">
                  <div className="sm:col-span-4 flex items-center gap-1.5">
                    <label htmlFor="goto-solar-date" className="text-xs font-semibold text-zinc-700 shrink-0">
                      Ngày:
                    </label>
                    <input
                      id="goto-solar-date"
                      data-testid="input-goto-date"
                      type="date"
                      value={gotoDate}
                      onChange={(e) => setGotoDate(e.target.value)}
                      className="w-full px-2 py-1 text-xs bg-white border border-zinc-300 rounded-xs font-mono text-zinc-900"
                    />
                  </div>
                  <div className="sm:col-span-3 flex items-center gap-1.5">
                    <label htmlFor="goto-solar-time" className="text-xs font-semibold text-zinc-700 shrink-0 flex items-center gap-1">
                      <Clock className="w-3 h-3 text-zinc-500" />
                      <span>Giờ:</span>
                    </label>
                    <input
                      id="goto-solar-time"
                      data-testid="input-goto-time"
                      type="time"
                      value={gotoTime}
                      onChange={(e) => setGotoTime(e.target.value)}
                      className="w-full px-2 py-1 text-xs bg-white border border-zinc-300 rounded-xs font-mono text-zinc-900"
                    />
                  </div>
                  <div className="sm:col-span-5 flex flex-wrap items-center gap-1 sm:justify-end">
                    <span className="text-[11px] text-zinc-600 font-medium mr-0.5">Giờ nhanh:</span>
                    {['07:30', '12:00', '15:30'].map((tOpt) => (
                      <button
                        key={tOpt}
                        type="button"
                        onClick={() => setGotoTime(tOpt)}
                        className={`px-2 py-1 text-[11px] font-mono font-semibold border rounded-xs cursor-pointer ${
                          gotoTime === tOpt
                            ? 'bg-zinc-900 text-white border-zinc-900'
                            : 'bg-white text-zinc-700 border-zinc-300 hover:bg-zinc-50'
                        }`}
                      >
                        {tOpt}
                      </button>
                    ))}
                  </div>
                </div>

                {/* Vĩ độ, Kinh độ, UTC */}
                <div className="grid grid-cols-3 gap-2">
                  <div>
                    <label htmlFor="goto-solar-lat" className="text-[11px] font-semibold text-zinc-700 block mb-0.5">
                      Vĩ độ Lat (°)
                    </label>
                    <input
                      id="goto-solar-lat"
                      data-testid="input-goto-lat"
                      type="number"
                      step="0.0001"
                      min="-90"
                      max="90"
                      value={gotoLat}
                      onChange={(e) => setGotoLat(e.target.value)}
                      className="w-full px-2 py-1 text-xs bg-white border border-zinc-300 rounded-xs font-mono text-zinc-900"
                    />
                  </div>
                  <div>
                    <label htmlFor="goto-solar-lon" className="text-[11px] font-semibold text-zinc-700 block mb-0.5">
                      Kinh độ Lon (°)
                    </label>
                    <input
                      id="goto-solar-lon"
                      data-testid="input-goto-lon"
                      type="number"
                      step="0.0001"
                      min="-180"
                      max="180"
                      value={gotoLon}
                      onChange={(e) => setGotoLon(e.target.value)}
                      className="w-full px-2 py-1 text-xs bg-white border border-zinc-300 rounded-xs font-mono text-zinc-900"
                    />
                  </div>
                  <div>
                    <label htmlFor="goto-solar-tz" className="text-[11px] font-semibold text-zinc-700 block mb-0.5">
                      Múi giờ (UTC)
                    </label>
                    <input
                      id="goto-solar-tz"
                      data-testid="input-goto-tz"
                      type="number"
                      step="0.5"
                      min="-12"
                      max="14"
                      value={gotoTz}
                      onChange={(e) => setGotoTz(e.target.value)}
                      className="w-full px-2 py-1 text-xs bg-white border border-zinc-300 rounded-xs font-mono text-zinc-900"
                    />
                  </div>
                </div>

                {/* Preset tọa độ nhanh */}
                <div className="flex flex-wrap items-center gap-1.5">
                  <span className="text-[11px] text-zinc-600 font-medium inline-flex items-center gap-1">
                    <MapPin className="w-3 h-3 text-sky-700" />
                    Tọa độ nhanh:
                  </span>
                  {SOLAR_LOCATION_PRESETS.map((preset) => {
                    const effectiveLat = preset.id === 'hcm' && siteLocation?.lat ? Number(siteLocation.lat) : preset.lat;
                    const effectiveLon = preset.id === 'hcm' && siteLocation?.lon ? Number(siteLocation.lon) : preset.lon;
                    const isSelected =
                      !Number.isNaN(parsedLat) &&
                      !Number.isNaN(parsedLon) &&
                      Math.abs(parsedLat - effectiveLat) < 0.01 &&
                      Math.abs(parsedLon - effectiveLon) < 0.01;
                    return (
                      <button
                        key={preset.id}
                        type="button"
                        data-testid={`preset-loc-${preset.id}`}
                        onClick={() => {
                          setGotoLat(String(effectiveLat));
                          setGotoLon(String(effectiveLon));
                          setGotoTz(String(preset.tz));
                        }}
                        className={`px-2 py-1 text-[11px] font-medium border rounded-xs transition-colors cursor-pointer ${
                          isSelected
                            ? 'bg-sky-700 text-white border-sky-700'
                            : 'bg-white hover:bg-zinc-50 text-zinc-700 border-zinc-300'
                        }`}
                      >
                        {preset.label}
                      </button>
                    );
                  })}
                </div>

                {/* Xem trước NOAA & góc mục tiêu 2 trục */}
                {inputsValid && previewSolar ? (
                  <div data-testid="goto-solar-preview" className="bg-white border border-sky-200 rounded-xs p-2.5 space-y-2">
                    <div className="grid grid-cols-2 sm:grid-cols-4 gap-2 text-[11px]">
                      <div>
                        <span className="text-zinc-500 block">Phương vị NOAA</span>
                        <span className="font-bold text-zinc-900 font-mono">
                          {formatDecimal(previewSolar.azimuthDeg, 1)}° ({getCompassDirectionName(previewSolar.azimuthDeg)})
                        </span>
                      </div>
                      <div>
                        <span className="text-zinc-500 block">Góc nâng NOAA</span>
                        <span className="font-bold text-zinc-900 font-mono">
                          {formatSignedNumber(previewSolar.elevationDeg, 1, '°')}
                        </span>
                      </div>
                      <div>
                        <span className="text-zinc-500 block">Bình minh / Hoàng hôn</span>
                        <span className="font-semibold text-zinc-800 font-mono">
                          {previewSolar.sunriseStr} – {previewSolar.sunsetStr}
                        </span>
                      </div>
                      <div>
                        <span className="text-zinc-500 block">Mục tiêu 2 trục</span>
                        <span className="font-bold text-sky-800 font-mono">
                          φ={formatDecimal(previewTargets.phiTarget, 1)}° · {formatSignedNumber(previewTargets.elTiltTarget, 1, '°')}
                        </span>
                        <span className="text-[10px] text-zinc-500 block font-mono">
                          (ε={formatDecimal(previewTargets.epsilonTarget, 1)}°)
                        </span>
                      </div>
                    </div>

                    {!previewSolar.isDaylight && (
                      <div className="text-[11px] font-medium px-2 py-1 rounded-xs bg-amber-50 border border-amber-200 text-amber-800">
                        Mặt trời dưới đường chân trời (El &lt; 0°) → giàn pin sẽ về tư thế nghỉ Zenith (φ=0,0° · nghiêng ±0,0°).
                      </div>
                    )}

                    {previewSolar.isDaylight && (previewTargets.isFlipped || previewTargets.clampedAz || previewTargets.clampedEl) && (
                      <div className="flex flex-wrap gap-1.5 text-[10px] font-semibold">
                        {previewTargets.isFlipped && (
                          <span className="px-1.5 py-0.5 rounded-xs bg-indigo-50 text-indigo-800 border border-indigo-200">
                            Lật trục chiều (Az &gt; 180°)
                          </span>
                        )}
                        {(previewTargets.clampedAz || previewTargets.clampedEl) && (
                          <span className="px-1.5 py-0.5 rounded-xs bg-amber-50 text-amber-800 border border-amber-200">
                            Kẹp giới hạn mềm{previewTargets.clampedAz ? ' Trục 1' : ''}{previewTargets.clampedEl ? ' Trục 2' : ''}
                          </span>
                        )}
                      </div>
                    )}
                  </div>
                ) : (
                  <div className="text-[11px] text-red-700 bg-red-50 border border-red-200 rounded-xs px-2.5 py-1.5">
                    Giá trị ngày, giờ hoặc tọa độ không hợp lệ (Lat ∈ [-90, 90], Lon ∈ [-180, 180], UTC ∈ [-12, 14]).
                  </div>
                )}

                {/* Nút Quay tới vị trí này & Về bầu trời thực tế */}
                <div className={`grid grid-cols-1 ${manualSolarPreview ? 'sm:grid-cols-2' : ''} gap-2`}>
                  <button
                    type="button"
                    data-testid="btn-goto-solar"
                    disabled={!canGotoSolar}
                    onClick={handleGotoSubmit}
                    className={`py-2 px-3 rounded-sm text-xs font-bold border transition-colors flex items-center justify-center gap-1.5 ${
                      canGotoSolar
                        ? 'bg-sky-700 hover:bg-sky-800 text-white border-sky-800 cursor-pointer shadow-xs'
                        : 'bg-zinc-200 text-zinc-400 border-zinc-300 cursor-not-allowed'
                    }`}
                  >
                    <Compass className="w-3.5 h-3.5 shrink-0" />
                    <span>Quay tới vị trí này</span>
                  </button>

                  {manualSolarPreview && onClearManualSolarPreview && (
                    <button
                      type="button"
                      data-testid="btn-clear-solar-preview"
                      onClick={() => {
                        onClearManualSolarPreview();
                        setGotoFeedback({ type: 'info', text: 'Đã đưa mô hình 3D về bầu trời thực tế hiện tại.' });
                      }}
                      className="py-2 px-3 rounded-sm text-xs font-bold border bg-white hover:bg-zinc-50 text-zinc-800 border-zinc-300 cursor-pointer flex items-center justify-center gap-1.5"
                    >
                      <RefreshCw className="w-3.5 h-3.5 shrink-0" />
                      <span>Về bầu trời thực tế</span>
                    </button>
                  )}
                </div>

                {gotoFeedback && (
                  <div className={`text-[11px] font-medium px-2.5 py-1.5 rounded-xs border ${
                    gotoFeedback.type === 'error'
                      ? 'bg-red-50 text-red-700 border-red-200'
                      : gotoFeedback.type === 'ok'
                        ? 'bg-emerald-50 text-emerald-700 border-emerald-200'
                        : 'bg-white text-sky-900 border-sky-200'
                  }`}>
                    {gotoFeedback.text}
                  </div>
                )}
              </div>
            );
          })()}

          {/* 4. TÁC VỤ BẢO VỆ & XÁC NHẬN */}
          <div className="space-y-2">
            <label className="text-xs font-bold text-zinc-800 block">
              4. Tác vụ định vị & Xác nhận phần cứng
            </label>
            <div className="grid grid-cols-1 sm:grid-cols-3 gap-2">
              <button
                type="button"
                onClick={onReHome}
                className="p-2.5 bg-white hover:bg-zinc-50 border border-zinc-300 text-zinc-800 font-semibold text-xs rounded-sm flex items-center justify-center gap-1.5 cursor-pointer"
              >
                <RotateCcw className="w-3.5 h-3.5 text-zinc-600" />
                <span>Home lại hệ thống</span>
              </button>

              <button
                type="button"
                onClick={onResetFault}
                className="p-2.5 bg-white hover:bg-zinc-50 border border-zinc-300 text-zinc-800 font-semibold text-xs rounded-sm cursor-pointer"
              >
                <span>Reset cờ FAULT</span>
              </button>

              <button
                type="button"
                onClick={() => onTestDir && onTestDir('azimuth', 1)}
                className="p-2.5 bg-white hover:bg-zinc-50 border border-zinc-300 text-zinc-800 font-semibold text-xs rounded-sm cursor-pointer"
              >
                <span>Test DIR (Quay chậm)</span>
              </button>
            </div>
          </div>

          {/* 4B. MÔ PHỎNG TIMELAPSE 1 NGÀY LIÊN TỤC (CHỈ KHI THỦ CÔNG) */}
          {(() => {
            const timelapse = system?.timelapse || { active: false, phase: 'IDLE', date: '', time: '', progress: 0 };
            const isEmergency = Boolean(system?.emergencyActive);
            const canStartTl = isManual && !isEmergency && !timelapse.active && !isExperimentLocked;
            const todayIso = (() => {
              const now = new Date();
              return `${now.getFullYear()}-${String(now.getMonth() + 1).padStart(2, '0')}-${String(now.getDate()).padStart(2, '0')}`;
            })();
            const curYear = new Date().getFullYear();
            const quickDates = [
              { label: '21/06 (Hạ chí · Bắc)', value: `${curYear}-06-21` },
              { label: '20/03 (Xuân phân · δ=0°)', value: `${curYear}-03-20` },
              { label: '21/12 (Đông chí · Nam)', value: `${curYear}-12-21` },
              { label: 'Hôm nay', value: todayIso }
            ];
            const phaseLabel =
              timelapse.phase === 'PSO_INIT'
                ? 'Đang chạy PSO tối ưu hệ số PID'
                : timelapse.phase === 'SLEEPING'
                  ? 'Đang đưa về tư thế ngủ Zenith (0°)'
                  : timelapse.phase === 'TRACKING'
                    ? 'Đang chạy Fuzzy-PID liên tục theo quỹ đạo NOAA'
                    : 'Sẵn sàng';

            return (
              <div data-testid="timelapse-panel" className="p-3 bg-indigo-50/40 border border-indigo-200 rounded-sm space-y-2.5">
                <div className="flex flex-wrap items-center justify-between gap-2 pb-2 border-b border-indigo-200/80">
                  <div>
                    <span className="text-xs font-bold text-zinc-900 flex items-center gap-1.5">
                      <Calendar className="w-3.5 h-3.5 text-indigo-700 shrink-0" />
                      <span>Mô phỏng đường đi 1 ngày liên tục (Timelapse PSO + Fuzzy)</span>
                      <HelpTip text="Chỉ kích hoạt được ở chế độ Thủ công (MANUAL). Hệ thống tự chạy PSO rồi dùng Fuzzy-PID bám liên tục theo quỹ đạo NOAA từ bình minh đến hoàng hôn của ngày đã chọn (không nghỉ 15 phút), sau đó về tư thế ngủ an toàn. Có thể bấm Hủy tức thời bất kỳ lúc nào." />
                    </span>
                    {!isManual && (
                      <div className="flex flex-wrap items-center gap-2 mt-1">
                        <span className="text-[11px] text-amber-700">
                          (Chỉ khả dụng ở chế độ <b>Thủ công</b> — hiện đang ở <b>{mode || 'AUTO'}</b>)
                        </span>
                        <button
                          type="button"
                          onClick={() => onSetMode && onSetMode('MANUAL')}
                          className="px-2 py-0.5 text-[11px] font-semibold bg-blue-600 hover:bg-blue-700 text-white rounded-xs cursor-pointer"
                        >
                          Chuyển sang Thủ công
                        </button>
                      </div>
                    )}
                  </div>
                  <span className={`px-2 py-0.5 rounded-xs text-[11px] font-semibold border ${
                    timelapse.active
                      ? 'bg-indigo-700 text-white border-indigo-800'
                      : 'bg-white text-zinc-600 border-zinc-300'
                  }`}>
                    {timelapse.active ? `ĐANG CHẠY · ${timelapse.progress}%` : 'ĐANG DỪNG'}
                  </span>
                </div>

                {/* Chọn ngày & gợi ý 3 mùa thiên văn */}
                <div className="grid grid-cols-1 sm:grid-cols-12 gap-2 items-center">
                  <div className="sm:col-span-5 flex items-center gap-1.5">
                    <label htmlFor="timelapse-date-input" className="text-xs font-semibold text-zinc-700 shrink-0">
                      Ngày:
                    </label>
                    <input
                      id="timelapse-date-input"
                      data-testid="input-timelapse-date"
                      type="date"
                      value={tlDate}
                      disabled={timelapse.active}
                      onChange={(e) => setTlDate(e.target.value)}
                      className="w-full px-2 py-1 text-xs bg-white border border-zinc-300 rounded-xs font-mono text-zinc-900 disabled:opacity-60"
                    />
                  </div>
                  <div className="sm:col-span-7 flex flex-wrap items-center gap-1.5 justify-start sm:justify-end">
                    <span className="text-[11px] text-zinc-600 font-medium">Bước nhảy:</span>
                    {[15, 30].map((mOpt) => (
                      <button
                        key={mOpt}
                        type="button"
                        disabled={timelapse.active}
                        onClick={() => setTlStepMin(mOpt)}
                        className={`px-2.5 py-1 text-[11px] font-semibold border rounded-xs cursor-pointer disabled:opacity-60 ${
                          tlStepMin === mOpt
                            ? 'bg-zinc-900 text-white border-zinc-900'
                            : 'bg-white text-zinc-700 border-zinc-300 hover:bg-zinc-50'
                        }`}
                      >
                        {mOpt} phút {mOpt === 15 ? '(Mượt)' : '(Nhanh)'}
                      </button>
                    ))}
                  </div>
                </div>

                <div className="flex flex-wrap gap-1.5">
                  {quickDates.map((qd) => (
                    <button
                      key={qd.label}
                      type="button"
                      disabled={timelapse.active}
                      onClick={() => setTlDate(qd.value)}
                      className={`px-2 py-1 text-[11px] font-medium border rounded-xs transition-colors cursor-pointer disabled:opacity-60 ${
                        tlDate === qd.value
                          ? 'bg-indigo-700 text-white border-indigo-700'
                          : 'bg-white hover:bg-zinc-50 text-zinc-700 border-zinc-300'
                      }`}
                    >
                      {qd.label}
                    </button>
                  ))}
                </div>

                {/* Nút Chạy & Hủy tức thời */}
                <div className="grid grid-cols-1 sm:grid-cols-2 gap-2 pt-0.5">
                  <button
                    type="button"
                    data-testid="btn-start-timelapse"
                    disabled={!canStartTl || tlBusy}
                    onClick={async () => {
                      if (!onStartTimelapse || !canStartTl) return;
                      setTlBusy(true);
                      setTlFeedback(null);
                      try {
                        const ok = await onStartTimelapse(tlDate, tlStepMin);
                        setTlFeedback(
                          ok === false
                            ? 'Không thể bắt đầu Timelapse — kiểm tra chế độ Thủ công hoặc Homing!'
                            : `Đã gửi lệnh chạy Timelapse ngày ${tlDate.split('-').reverse().join('/')}.`
                        );
                      } catch (err) {
                        setTlFeedback(`Lỗi gửi lệnh: ${err?.message || 'Không xác định'}`);
                      } finally {
                        setTimeout(() => setTlBusy(false), 500);
                      }
                    }}
                    className={`py-2 px-3 rounded-sm text-xs font-bold border transition-colors flex items-center justify-center gap-1.5 ${
                      canStartTl && !tlBusy
                        ? 'bg-indigo-700 hover:bg-indigo-800 text-white border-indigo-800 cursor-pointer shadow-xs'
                        : 'bg-zinc-200 text-zinc-400 border-zinc-300 cursor-not-allowed'
                    }`}
                  >
                    <Play className="w-3.5 h-3.5 shrink-0" />
                    <span>Chạy Timelapse cả ngày</span>
                  </button>

                  <button
                    type="button"
                    data-testid="btn-stop-timelapse"
                    disabled={!timelapse.active}
                    onClick={async () => {
                      if (!onStopTimelapse || !timelapse.active) return;
                      try {
                        await onStopTimelapse();
                        setTlFeedback('Đã gửi lệnh Hủy Timelapse tức thời!');
                      } catch (err) {
                        setTlFeedback(`Lỗi hủy lệnh: ${err?.message || 'Không xác định'}`);
                      }
                    }}
                    className={`py-2 px-3 rounded-sm text-xs font-bold border transition-colors flex items-center justify-center gap-1.5 ${
                      timelapse.active
                        ? 'bg-red-600 hover:bg-red-700 text-white border-red-700 cursor-pointer shadow-xs'
                        : 'bg-white text-zinc-400 border-zinc-200 cursor-not-allowed'
                    }`}
                  >
                    <Square className="w-3.5 h-3.5 shrink-0" />
                    <span>Hủy tức thời</span>
                  </button>
                </div>

                {/* Tiến độ trực tiếp khi đang mô phỏng */}
                {timelapse.active && (
                  <div data-testid="timelapse-progress-box" className="bg-white border border-indigo-200 rounded-xs p-2.5 space-y-1.5">
                    <div className="flex flex-wrap items-center justify-between gap-2 text-[11px]">
                      <span className="font-bold text-indigo-900">
                        {timelapse.date || tlDate.split('-').reverse().join('/')} · {timelapse.time || '--:--'}
                      </span>
                      <span className="font-medium text-zinc-700">{phaseLabel}</span>
                    </div>
                    <div className="w-full h-2 bg-zinc-200 rounded-full overflow-hidden">
                      <div
                        className="h-full bg-indigo-600 transition-all duration-300"
                        style={{ width: `${Math.max(3, Math.min(100, timelapse.progress || 0))}%` }}
                      />
                    </div>
                  </div>
                )}

                {tlFeedback && (
                  <div className="text-[11px] font-medium px-2.5 py-1.5 rounded-xs border bg-white border-indigo-200 text-indigo-900">
                    {tlFeedback}
                  </div>
                )}
              </div>
            );
          })()}

          {/* 5. THỬ NGHIỆM CHU TRÌNH NGỦ ĐÔNG & THỨC DẬY */}
          <div className="p-3 bg-zinc-50 border border-zinc-200 rounded-sm space-y-2.5">
            <div className="flex items-center justify-between">
              <label className="text-xs font-bold text-zinc-800 flex items-center gap-1">
                <span>5. Thử nghiệm chu trình Ngủ đông & Thức dậy</span>
                <HelpTip text="Luôn tự động Home 2 trục trước khi thực hiện các tác vụ thử nghiệm chu trình ngủ và thức dậy." />
              </label>
            </div>

            {isSleeping && (
              <div className="text-[11px] text-zinc-700 bg-zinc-100 border border-zinc-300 px-2.5 py-1.5 rounded-xs font-medium flex items-center gap-1.5">
                <Moon className="w-3.5 h-3.5 text-zinc-600 shrink-0" />
                <span>Hệ thống đang ở trạng thái ngủ đông. Nút <b>[Test Wake Up]</b> đã sẵn sàng để thử nghiệm thức dậy!</span>
              </div>
            )}

            <div className="grid grid-cols-1 sm:grid-cols-3 gap-2">
              {/* Nút 1: Test Ngủ */}
              <button
                type="button"
                onClick={onTestSleep}
                className="p-2.5 bg-white hover:bg-zinc-50 border border-zinc-300 text-zinc-800 font-semibold text-xs rounded-sm flex items-center justify-center gap-1.5 cursor-pointer transition-colors shadow-2xs"
                title="Home 2 trục ➔ Đưa giàn pin vào thế ngủ an toàn ngay lập tức (không ảnh hưởng giờ RTC)"
              >
                <Moon className="w-3.5 h-3.5 text-zinc-600 shrink-0" />
                <span>1. Test Ngủ</span>
              </button>

              {/* Nút 2: Test Wake Up */}
              <button
                type="button"
                disabled={!isSleeping}
                onClick={onTestWake}
                className={`p-2.5 border rounded-sm font-semibold text-xs flex items-center justify-center gap-1.5 transition-colors ${
                  isSleeping
                    ? 'bg-white hover:bg-zinc-50 border-zinc-300 text-zinc-800 cursor-pointer shadow-2xs'
                    : 'bg-zinc-100 border-zinc-200 text-zinc-400 cursor-not-allowed opacity-60'
                }`}
                title={isSleeping ? "Home 2 trục ➔ Quay đón bình minh" : "Chỉ khả dụng khi hệ thống đang ở trạng thái ngủ"}
              >
                <Sun className={`w-3.5 h-3.5 shrink-0 ${isSleeping ? 'text-zinc-600' : 'text-zinc-400'}`} />
                <span>2. Test Wake Up</span>
              </button>

              {/* Nút 3: Quay về trạng thái thật (Reset) */}
              <button
                type="button"
                onClick={onResumeReal}
                className="p-2.5 bg-white hover:bg-zinc-50 border border-zinc-300 text-zinc-800 font-semibold text-xs rounded-sm flex items-center justify-center gap-1.5 cursor-pointer transition-colors shadow-2xs"
                title="Home 2 trục ➔ Khôi phục bám theo thời gian thực RTC/NOAA"
              >
                <RefreshCw className="w-3.5 h-3.5 text-zinc-600 shrink-0" />
                <span>3. Về trạng thái thật</span>
              </button>
            </div>

            {/* Tắt / Bật Vô hiệu hóa khả năng ngủ đêm */}
            <div className="pt-2 border-t border-zinc-200 flex flex-col sm:flex-row sm:items-center justify-between gap-2">
              <div className="flex items-center gap-1.5">
                <span className="text-xs font-bold text-zinc-900">
                  Chế độ ngủ đêm (18:00 – 04:00)
                </span>
                <HelpTip text="Bật: Tự động đưa giàn pin về thế nghỉ an toàn và ngắt relay từ 18:00 đến 04:00 để tiết kiệm điện. Tắt: Giữ nguyên vị trí giàn pin ở góc chiều, không ngủ." />
              </div>
              <div className="flex items-center gap-1.5 shrink-0">
                <button
                  type="button"
                  onClick={() => onSetSleepDisabled && onSetSleepDisabled(false)}
                  className={`px-3 py-1.5 rounded-sm text-xs font-semibold border transition-colors cursor-pointer ${
                    !system?.sleepDisabled
                      ? 'bg-zinc-800 text-white border-zinc-800'
                      : 'bg-white hover:bg-zinc-50 text-zinc-700 border-zinc-300'
                  }`}
                >
                  Bật
                </button>
                <button
                  type="button"
                  onClick={() => onSetSleepDisabled && onSetSleepDisabled(true)}
                  className={`px-3 py-1.5 rounded-sm text-xs font-semibold border transition-colors cursor-pointer ${
                    system?.sleepDisabled
                      ? 'bg-zinc-800 text-white border-zinc-800'
                      : 'bg-white hover:bg-zinc-50 text-zinc-700 border-zinc-300'
                  }`}
                >
                  Tắt
                </button>
              </div>
            </div>

            {/* Điều khiển Đèn */}
            <div className="pt-2.5 border-t border-zinc-200 space-y-2">
              <div className="flex flex-col sm:flex-row sm:items-center justify-between gap-2">
                <div className="flex items-center gap-2">
                  <span className="text-xs font-bold text-zinc-900">
                    Điều khiển đèn
                  </span>
                  <HelpTip text="Tự động: Đèn tự động bật/tắt luân phiên 15 phút khi giàn pin ngủ đêm. Thủ công: Cho phép người dùng bật hoặc tắt đèn trực tiếp bằng tay." />
                  <span className="px-2 py-0.5 rounded-xs text-[11px] font-semibold border bg-zinc-100 text-zinc-700 border-zinc-200">
                    Đèn: {system?.lamp12vOn ? 'BẬT' : 'TẮT'}
                  </span>
                </div>
                <div className="flex items-center gap-1.5 shrink-0">
                  <button
                    type="button"
                    onClick={() => onSetLampAutoDisabled && onSetLampAutoDisabled(false)}
                    className={`px-3 py-1.5 rounded-sm text-xs font-semibold border transition-colors cursor-pointer ${
                      !system?.lampAutoDisabled
                        ? 'bg-zinc-800 text-white border-zinc-800'
                        : 'bg-white hover:bg-zinc-50 text-zinc-700 border-zinc-300'
                    }`}
                  >
                    Tự động
                  </button>
                  <button
                    type="button"
                    onClick={() => onSetLampAutoDisabled && onSetLampAutoDisabled(true)}
                    className={`px-3 py-1.5 rounded-sm text-xs font-semibold border transition-colors cursor-pointer ${
                      system?.lampAutoDisabled
                        ? 'bg-zinc-800 text-white border-zinc-800'
                        : 'bg-white hover:bg-zinc-50 text-zinc-700 border-zinc-300'
                    }`}
                  >
                    Thủ công
                  </button>
                </div>
              </div>

              {/* Hàng nút Bật / Tắt đèn bằng tay */}
              <div className="flex flex-col sm:flex-row sm:items-center justify-between gap-2 bg-white p-2 rounded-sm border border-zinc-200">
                <div className="flex items-center gap-1.5">
                  <span className="text-xs font-semibold text-zinc-800">
                    Công tắc đèn {system?.lampAutoDisabled ? '(Thủ công)' : '(Khóa khi Tự động)'}:
                  </span>
                  <HelpTip text="Bật hoặc tắt đèn chủ động bằng tay. Chỉ khả dụng khi chọn chế độ Thủ công ở trên." />
                </div>
                <div className="flex items-center gap-1.5 shrink-0">
                  <button
                    type="button"
                    disabled={!system?.lampAutoDisabled}
                    onClick={() => onSetLampManualState && onSetLampManualState(true)}
                    className={`px-3 py-1 rounded-sm text-xs font-semibold border transition-colors ${
                      !system?.lampAutoDisabled
                        ? 'bg-zinc-100 text-zinc-400 border-zinc-200 cursor-not-allowed opacity-60'
                        : system?.lamp12vOn
                          ? 'bg-zinc-800 text-white border-zinc-800 cursor-pointer'
                          : 'bg-white hover:bg-zinc-50 text-zinc-700 border-zinc-300 cursor-pointer'
                    }`}
                  >
                    Bật đèn
                  </button>
                  <button
                    type="button"
                    disabled={!system?.lampAutoDisabled}
                    onClick={() => onSetLampManualState && onSetLampManualState(false)}
                    className={`px-3 py-1 rounded-sm text-xs font-semibold border transition-colors ${
                      !system?.lampAutoDisabled
                        ? 'bg-zinc-100 text-zinc-400 border-zinc-200 cursor-not-allowed opacity-60'
                        : !system?.lamp12vOn
                          ? 'bg-zinc-800 text-white border-zinc-800 cursor-pointer'
                          : 'bg-white hover:bg-zinc-50 text-zinc-700 border-zinc-300 cursor-pointer'
                    }`}
                  >
                    Tắt đèn
                  </button>
                </div>
              </div>
            </div>

            {/* Tự động ngắt nguồn ESP32 #2 (Node đo Voc/Isc) ban đêm */}
            <div className="flex flex-col sm:flex-row sm:items-center justify-between gap-2 bg-white p-2.5 rounded-sm border border-zinc-200">
              <div className="flex items-center gap-2">
                <span className="text-xs font-bold text-zinc-900 block">
                  Tự ngắt nguồn ESP32 #2 ban đêm
                </span>
                <HelpTip text="Bật: Tự động ngắt nguồn ESP32 #2 từ 18:01 tối đến 04:01 sáng để tiết kiệm ắc quy. Tắt: ESP32 #2 luôn được cấp nguồn hoạt động 24/24." />
                <span className="px-1.5 py-0.5 rounded-xs text-[10px] font-semibold border bg-zinc-100 text-zinc-700 border-zinc-200">
                  {system?.esp2PowerOn !== false ? 'Nguồn: ON' : 'Nguồn: OFF'}
                </span>
              </div>
              <div className="flex items-center gap-1.5 shrink-0">
                <button
                  type="button"
                  onClick={() => onSetEsp2AutoCutoff && onSetEsp2AutoCutoff(true)}
                  className={`px-3 py-1.5 rounded-sm text-xs font-semibold border transition-colors cursor-pointer ${
                    system?.esp2AutoCutoff !== false
                      ? 'bg-zinc-800 text-white border-zinc-800'
                      : 'bg-white hover:bg-zinc-50 text-zinc-700 border-zinc-300'
                  }`}
                >
                  Bật
                </button>
                <button
                  type="button"
                  onClick={() => onSetEsp2AutoCutoff && onSetEsp2AutoCutoff(false)}
                  className={`px-3 py-1.5 rounded-sm text-xs font-semibold border transition-colors cursor-pointer ${
                    system?.esp2AutoCutoff === false
                      ? 'bg-zinc-800 text-white border-zinc-800'
                      : 'bg-white hover:bg-zinc-50 text-zinc-700 border-zinc-300'
                  }`}
                >
                  Tắt
                </button>
              </div>
            </div>
          </div>

          {/* 6. TEST TỪNG RELAY AN TOÀN (ESP32 #2 — BẢO VỆ INA226) */}
          <div
            data-testid="safe-relay-test-section"
            className="p-3 bg-zinc-50 border border-zinc-200 rounded-sm space-y-2.5"
          >
            {/* Header + Trạng thái ESP2 + 5 đèn trạng thái Relay A-E */}
            <div className="flex flex-col sm:flex-row sm:items-center justify-between gap-2">
              <div className="flex items-center gap-1.5">
                <ShieldCheck className="w-4 h-4 text-emerald-600 shrink-0" />
                <span className="text-xs font-bold text-zinc-900">
                  6. Test từng Relay an toàn (ESP32 #2 — Bảo vệ INA226)
                </span>
                <HelpTip text="Quy trình an toàn 2 bước: Luôn khóa đo tự động và test Relay cắt tải (A hoặc C) trước để chắc chắn INA226 đã cách ly khỏi nguồn sạc, rồi mới test xung ngắn mạch 0.2s (B hoặc D). ESP2 có khóa liên động cứng và tự ngắt khẩn cấp nếu quá 4.5A." />
              </div>
              <div className="flex flex-wrap items-center gap-1">
                <span
                  className={`px-1.5 py-0.5 rounded-xs text-[10px] font-semibold border ${
                    esp2Online
                      ? 'bg-emerald-50 text-emerald-700 border-emerald-200'
                      : 'bg-amber-50 text-amber-700 border-amber-200'
                  }`}
                >
                  {esp2Online ? `ESP2 Online${esp2Fw ? ` v${esp2Fw}` : ''}` : 'ESP2 Offline'}
                </span>
                {[
                  { key: 'a', label: 'A' },
                  { key: 'b', label: 'B' },
                  { key: 'c', label: 'C' },
                  { key: 'd', label: 'D' },
                  { key: 'e', label: 'E' }
                ].map((r) => {
                  const isOn = Boolean(relayStates[r.key]);
                  return (
                    <span
                      key={r.key}
                      data-testid={`relay-pill-${r.key}`}
                      className={`px-1.5 py-0.5 rounded-xs text-[10px] font-mono font-bold border ${
                        isOn
                          ? 'bg-emerald-600 text-white border-emerald-700'
                          : 'bg-white text-zinc-500 border-zinc-200'
                      }`}
                    >
                      {r.label}:{isOn ? 'ON' : 'OFF'}
                    </span>
                  );
                })}
              </div>
            </div>

            {!esp2Online && !isMockData && (
              <div className="px-2.5 py-1.5 rounded-xs bg-amber-50 border border-amber-200 text-amber-800 text-[11px] leading-snug">
                <b>ESP32 #2 hiện đang Offline / mất nguồn:</b> Nút <b>Khóa đo tự động</b> vẫn được lưu sẵn lên Firebase để ESP2 tự khóa ngay khi bật nguồn lại. Để bấm test từng Relay trực tiếp, hãy cấp nguồn cho ESP2.
              </div>
            )}

            {isOutdatedEsp2 && (
              <div className="px-2.5 py-1.5 rounded-xs bg-blue-50 border border-blue-200 text-blue-800 text-[11px] leading-snug">
                ESP2 đang chạy bản <b>v{esp2Fw}</b> — cần hoàn tất Cloud FOTA lên <b>v1.2.3</b> để kích hoạt khóa liên động & test từng Relay an toàn.
              </div>
            )}

            {/* Hàng Khóa đo tự động (An toàn trước khi chạy thật) */}
            <div className="flex flex-col sm:flex-row sm:items-center justify-between gap-2 bg-white p-2.5 rounded-sm border border-zinc-200">
              <div className="flex items-center gap-1.5">
                {autoMeasurePaused ? (
                  <Lock className="w-3.5 h-3.5 text-amber-600 shrink-0" />
                ) : (
                  <Unlock className="w-3.5 h-3.5 text-emerald-600 shrink-0" />
                )}
                <div>
                  <div className="text-xs font-bold text-zinc-900">
                    Khóa chu kỳ đo Voc/Isc tự động
                  </div>
                  <div className="text-[10px] text-zinc-500">
                    {autoMeasurePaused
                      ? 'Đang TẠM DỪNG tự nhảy A-B-C-D — An toàn kiểm tra dây & test tay'
                      : 'Đang CHO PHÉP ESP2 tự đóng ngắt Relay A-B-C-D theo chu kỳ'}
                  </div>
                </div>
              </div>
              <div className="flex items-center gap-1.5 shrink-0">
                <button
                  type="button"
                  data-testid="btn-pause-auto-measure"
                  onClick={() => onSetVocIscAutoPaused && onSetVocIscAutoPaused(true)}
                  className={`px-2.5 py-1.5 rounded-sm text-xs font-semibold border transition-colors cursor-pointer ${
                    autoMeasurePaused
                      ? 'bg-amber-600 text-white border-amber-700'
                      : 'bg-white hover:bg-zinc-50 text-zinc-700 border-zinc-300'
                  }`}
                >
                  Khóa tự động
                </button>
                <button
                  type="button"
                  data-testid="btn-resume-auto-measure"
                  onClick={() => onSetVocIscAutoPaused && onSetVocIscAutoPaused(false)}
                  className={`px-2.5 py-1.5 rounded-sm text-xs font-semibold border transition-colors cursor-pointer ${
                    !autoMeasurePaused
                      ? 'bg-emerald-700 text-white border-emerald-800'
                      : 'bg-white hover:bg-zinc-50 text-zinc-700 border-zinc-300'
                  }`}
                >
                  Mở đo tự động
                </button>
              </div>
            </div>

            {/* 2 Nhánh độc lập: Tấm Xoay (A -> B) & Tấm Cố Định (C -> D) */}
            <div className="grid grid-cols-1 sm:grid-cols-2 gap-2.5">
              {/* Nhánh 1: Tấm Xoay */}
              <div className="bg-white border border-zinc-200 rounded-sm p-2.5 space-y-2">
                <div className="flex items-center justify-between">
                  <span className="text-xs font-bold text-zinc-900">Nhánh 1 — Tấm Xoay</span>
                  <span className="text-[10px] font-mono text-zinc-500">INA226 #1</span>
                </div>
                <div className="text-[11px] font-mono bg-zinc-50 border border-zinc-200 rounded-xs px-2 py-1 text-zinc-700 flex flex-wrap justify-between gap-1">
                  <span>INA: {formatValueOrDash(trkIna.voltage, 2, 'V')} / {formatValueOrDash(trkIna.current, 2, 'A')}</span>
                  <span>Voc: {formatValueOrDash(trkIna.voc, 2, 'V')}</span>
                  <span>Isc: {formatValueOrDash(trkIna.isc, 2, 'A')}</span>
                </div>
                <button
                  type="button"
                  data-testid="btn-test-relay-a"
                  disabled={relayBusy}
                  onClick={() => sendRelayCmd('hold_a', 10, 'Relay A (Cắt tải Xoay 10s)')}
                  className={`w-full py-1.5 px-2.5 rounded-sm text-xs font-semibold border transition-colors flex items-center justify-center gap-1.5 cursor-pointer disabled:opacity-60 ${
                    relayStates.a
                      ? 'bg-emerald-600 text-white border-emerald-700'
                      : 'bg-white hover:bg-zinc-50 text-zinc-800 border-zinc-300'
                  }`}
                >
                  <Zap className="w-3.5 h-3.5 shrink-0" />
                  <span>Bước 1: Test Relay A — Cắt tải 10s (G38)</span>
                </button>
                <button
                  type="button"
                  data-testid="btn-test-relay-b"
                  disabled={relayBusy}
                  onClick={() => sendRelayCmd('safe_test_b', 1, 'Relay B (Isc an toàn 0.2s)')}
                  className={`w-full py-1.5 px-2.5 rounded-sm text-xs font-semibold border transition-colors flex items-center justify-center gap-1.5 cursor-pointer disabled:opacity-60 ${
                    relayStates.b
                      ? 'bg-amber-600 text-white border-amber-700'
                      : testedA
                        ? 'bg-blue-50 hover:bg-blue-100 text-blue-800 border-blue-300'
                        : 'bg-zinc-50 hover:bg-zinc-100 text-zinc-700 border-zinc-300'
                  }`}
                >
                  <ShieldCheck className="w-3.5 h-3.5 shrink-0" />
                  <span>Bước 2: Test Relay B — Isc an toàn 0.2s (G41)</span>
                </button>
              </div>

              {/* Nhánh 2: Tấm Cố Định */}
              <div className="bg-white border border-zinc-200 rounded-sm p-2.5 space-y-2">
                <div className="flex items-center justify-between">
                  <span className="text-xs font-bold text-zinc-900">Nhánh 2 — Tấm Cố Định</span>
                  <span className="text-[10px] font-mono text-zinc-500">INA226 #2</span>
                </div>
                <div className="text-[11px] font-mono bg-zinc-50 border border-zinc-200 rounded-xs px-2 py-1 text-zinc-700 flex flex-wrap justify-between gap-1">
                  <span>INA: {formatValueOrDash(staIna.voltage, 2, 'V')} / {formatValueOrDash(staIna.current, 2, 'A')}</span>
                  <span>Voc: {formatValueOrDash(staIna.voc, 2, 'V')}</span>
                  <span>Isc: {formatValueOrDash(staIna.isc, 2, 'A')}</span>
                </div>
                <button
                  type="button"
                  data-testid="btn-test-relay-c"
                  disabled={relayBusy}
                  onClick={() => sendRelayCmd('hold_c', 10, 'Relay C (Cắt tải Cố định 10s)')}
                  className={`w-full py-1.5 px-2.5 rounded-sm text-xs font-semibold border transition-colors flex items-center justify-center gap-1.5 cursor-pointer disabled:opacity-60 ${
                    relayStates.c
                      ? 'bg-emerald-600 text-white border-emerald-700'
                      : 'bg-white hover:bg-zinc-50 text-zinc-800 border-zinc-300'
                  }`}
                >
                  <Zap className="w-3.5 h-3.5 shrink-0" />
                  <span>Bước 1: Test Relay C — Cắt tải 10s (G40)</span>
                </button>
                <button
                  type="button"
                  data-testid="btn-test-relay-d"
                  disabled={relayBusy}
                  onClick={() => sendRelayCmd('safe_test_d', 1, 'Relay D (Isc an toàn 0.2s)')}
                  className={`w-full py-1.5 px-2.5 rounded-sm text-xs font-semibold border transition-colors flex items-center justify-center gap-1.5 cursor-pointer disabled:opacity-60 ${
                    relayStates.d
                      ? 'bg-amber-600 text-white border-amber-700'
                      : testedC
                        ? 'bg-blue-50 hover:bg-blue-100 text-blue-800 border-blue-300'
                        : 'bg-zinc-50 hover:bg-zinc-100 text-zinc-700 border-zinc-300'
                  }`}
                >
                  <ShieldCheck className="w-3.5 h-3.5 shrink-0" />
                  <span>Bước 2: Test Relay D — Isc an toàn 0.2s (G39)</span>
                </button>
              </div>
            </div>

            {/* Hàng Test Relay E (Đèn 12V) + Ngắt khẩn cấp */}
            <div className="grid grid-cols-1 sm:grid-cols-2 gap-2">
              <button
                type="button"
                data-testid="btn-test-relay-e"
                disabled={relayBusy}
                onClick={() => sendRelayCmd('pulse_e', 3, 'Relay E (Nháy Đèn 12V 3s)')}
                className={`py-2 px-3 rounded-sm text-xs font-semibold border transition-colors flex items-center justify-center gap-1.5 cursor-pointer disabled:opacity-60 ${
                  relayStates.e && relayTest.cmd === 'pulse_e'
                    ? 'bg-amber-500 text-slate-950 border-amber-600'
                    : 'bg-white hover:bg-zinc-50 text-zinc-800 border-zinc-300'
                }`}
              >
                <Lightbulb className="w-3.5 h-3.5 text-amber-500 shrink-0" />
                <span>Test Relay E — Nháy Đèn 12V (3s, G42)</span>
              </button>

              <button
                type="button"
                data-testid="btn-relay-all-off"
                onClick={() => sendRelayCmd('off', 1, 'NGẮT TẤT CẢ RELAY')}
                className="py-2 px-3 rounded-sm text-xs font-bold border bg-red-600 hover:bg-red-700 text-white border-red-700 transition-colors flex items-center justify-center gap-1.5 cursor-pointer"
              >
                <PowerOff className="w-3.5 h-3.5 shrink-0" />
                <span>NGẮT TẤT CẢ RELAY NGAY</span>
              </button>
            </div>

            {/* Hộp phản hồi chẩn đoán trực tiếp */}
            {(pendingTest || relayTest.result) && (
              <div
                data-testid="relay-test-feedback"
                className={`px-2.5 py-2 rounded-xs border text-[11px] leading-relaxed ${
                  pendingTest?.error || relayTest.ok === false
                    ? 'bg-red-50 text-red-800 border-red-300 font-semibold'
                    : pendingTest || relayTest.active
                      ? 'bg-blue-50 text-blue-800 border-blue-200 font-medium'
                      : 'bg-emerald-50 text-emerald-800 border-emerald-200 font-medium'
                }`}
              >
                <div className="flex items-start gap-1.5">
                  {pendingTest?.error || relayTest.ok === false ? (
                    <ShieldAlert className="w-4 h-4 text-red-600 shrink-0 mt-0.5" />
                  ) : (
                    <ShieldCheck className="w-4 h-4 text-emerald-600 shrink-0 mt-0.5" />
                  )}
                  <div className="flex-1 min-w-0">
                    {pendingTest?.error
                      ? pendingTest.error
                      : pendingTest && !relayTest.active
                        ? `Đang gửi lệnh [${pendingTest.label}] xuống ESP2 (phản hồi trong ~1–3 giây)...`
                        : (
                          <>
                            <span>{relayTest.result}</span>
                            {relayTest.active && relayTest.remainSec > 0 && (
                              <span className="ml-1.5 font-mono font-bold">
                                ({relayTest.remainSec}s)
                              </span>
                            )}
                          </>
                        )}
                  </div>
                </div>
              </div>
            )}
          </div>

        </div>

        {/* Chân Modal */}
        <div className="p-3 border-t border-zinc-200 bg-zinc-50 flex justify-end">
          <button
            type="button"
            onClick={onClose}
            className="px-4 py-1.5 text-xs font-semibold text-zinc-800 bg-white hover:bg-zinc-100 border border-zinc-300 rounded-sm cursor-pointer"
          >
            Đóng cửa sổ
          </button>
        </div>

      </div>
    </div>
  );
}
