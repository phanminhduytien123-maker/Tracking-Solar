/**
 * ============================================================================
 * THUẬT TOÁN THIÊN VĂN NOAA & TÍNH TOÁN ĐỘNG HỌC 2 TRỤC (DÙNG CHUNG)
 * Đồng bộ 100% với firmware/esp32_tracker_control/lib/solar_core/solar_ephemeris.cpp
 * và firmware/esp32_devkit_test/src/main.cpp (computeNoaaAxisFeedforwardForCoords)
 * ============================================================================
 */

export const EL_SCREW_COUNTS = [0, 18690, 40629, 49125, 57620];
export const EL_SCREW_TILTS = [55.0, 27.5, 0.0, -7.5, -15.0];

export const SOLAR_LOCATION_PRESETS = [
  { id: 'hcm', label: 'TP.HCM (Vị trí giàn)', lat: 10.78816, lon: 106.66617, tz: 7 },
  { id: 'hanoi', label: 'Hà Nội', lat: 21.02851, lon: 105.85417, tz: 7 },
  { id: 'equator', label: 'Xích đạo', lat: 0.0, lon: 106.66617, tz: 7 },
  { id: 'sydney', label: 'Sydney', lat: -33.8688, lon: 151.2093, tz: 10 },
  { id: 'tokyo', label: 'Tokyo', lat: 35.6762, lon: 139.6503, tz: 9 }
];

export function calculateNoaaSolarPosition(dateObj, latDeg = 10.78816, lonDeg = 106.66617, tzOffsetHours = 7) {
  const DEG_TO_RAD = Math.PI / 180.0;
  const RAD_TO_DEG = 180.0 / Math.PI;
  const degToRad = (d) => d * DEG_TO_RAD;
  const radToDeg = (r) => r * RAD_TO_DEG;
  const clampVal = (v, lo, hi) => Math.max(lo, Math.min(hi, v));
  const wrap360 = (a) => {
    let r = a % 360.0;
    if (r < 0) r += 360.0;
    return r;
  };

  const year = dateObj.getFullYear();
  const month = dateObj.getMonth() + 1;
  const day = dateObj.getDate();
  const hour = dateObj.getHours();
  const minute = dateObj.getMinutes();
  const second = dateObj.getSeconds();

  let y = year;
  let m = month;
  if (m <= 2) {
    y -= 1;
    m += 12;
  }
  const aTerm = Math.floor(y / 100);
  const bTerm = 2 - aTerm + Math.floor(aTerm / 4);

  const dayFraction = (hour + minute / 60.0 + second / 3600.0 - tzOffsetHours) / 24.0;
  const jd =
    Math.floor(365.25 * (y + 4716)) +
    Math.floor(30.6001 * (m + 1)) +
    day +
    bTerm -
    1524.5 +
    dayFraction;

  const t = (jd - 2451545.0) / 36525.0;

  let l0 = wrap360(280.46646 + t * (36000.76983 + 0.0003032 * t));
  let mAnomaly = wrap360(357.52911 + t * (35999.05029 - 0.0001537 * t));
  const e = 0.016708634 - t * (0.000042037 + 0.0000001267 * t);

  const mRad = degToRad(mAnomaly);
  const c =
    Math.sin(mRad) * (1.914602 - t * (0.004817 + 0.000014 * t)) +
    Math.sin(2.0 * mRad) * (0.019993 - 0.000101 * t) +
    Math.sin(3.0 * mRad) * 0.000289;

  const sunTrueLon = l0 + c;
  const omega = 125.04 - 1934.136 * t;
  const lambda = sunTrueLon - 0.00569 - 0.00478 * Math.sin(degToRad(omega));

  const eps0 = 23.0 + (26.0 + (21.448 - t * (46.815 + t * (0.00059 - t * 0.001813))) / 60.0) / 60.0;
  const eps = eps0 + 0.00256 * Math.cos(degToRad(omega));

  const epsRad = degToRad(eps);
  const lambdaRad = degToRad(lambda);
  const sinDelta = Math.sin(epsRad) * Math.sin(lambdaRad);
  const deltaRad = Math.asin(clampVal(sinDelta, -1.0, 1.0));

  let yParam = Math.tan(epsRad / 2.0);
  yParam *= yParam;
  const l0Rad = degToRad(l0);

  const eot =
    4.0 *
    RAD_TO_DEG *
    (yParam * Math.sin(2.0 * l0Rad) -
      2.0 * e * Math.sin(mRad) +
      4.0 * e * yParam * Math.sin(mRad) * Math.cos(2.0 * l0Rad) -
      0.5 * yParam * yParam * Math.sin(4.0 * l0Rad) -
      1.25 * e * e * Math.sin(2.0 * mRad));

  const timeOffset = eot + 4.0 * lonDeg - 60.0 * tzOffsetHours;
  let trueSolarTimeMin = (hour * 60.0 + minute + second / 60.0 + timeOffset) % 1440.0;
  if (trueSolarTimeMin < 0) trueSolarTimeMin += 1440.0;

  let hourAngleDeg = trueSolarTimeMin / 4.0 - 180.0;
  if (hourAngleDeg < -180.0) hourAngleDeg += 360.0;

  const haRad = degToRad(hourAngleDeg);
  const latRad = degToRad(latDeg);

  const cosZenith = clampVal(
    Math.sin(latRad) * Math.sin(deltaRad) + Math.cos(latRad) * Math.cos(deltaRad) * Math.cos(haRad),
    -1.0,
    1.0
  );
  const zenithDeg = radToDeg(Math.acos(cosZenith));
  const elRaw = 90.0 - zenithDeg;

  let elCorrected = elRaw;
  if (elRaw > -0.85) {
    let rArcsec = 0.0;
    if (elRaw > 5.0) {
      const tanEl = Math.tan(degToRad(elRaw));
      rArcsec = 58.1 / tanEl - 0.07 / Math.pow(tanEl, 3) + 0.000086 / Math.pow(tanEl, 5);
    } else if (elRaw >= -0.575) {
      rArcsec = 1735.0 + elRaw * (-518.2 + elRaw * (103.4 + elRaw * (-12.79 + elRaw * 0.711)));
    } else {
      rArcsec = -20.774 / Math.tan(degToRad(elRaw));
    }
    elCorrected += rArcsec / 3600.0;
  }

  const sinHa = Math.sin(haRad);
  const cosHa = Math.cos(haRad);
  const xAz = Math.cos(latRad) * Math.sin(deltaRad) - Math.sin(latRad) * Math.cos(deltaRad) * cosHa;
  const yAz = -Math.cos(deltaRad) * sinHa;
  const azFromNorth = wrap360(radToDeg(Math.atan2(yAz, xAz)));

  const cosH0 =
    (Math.cos(degToRad(90.833)) - Math.sin(latRad) * Math.sin(deltaRad)) /
    (Math.cos(latRad) * Math.cos(deltaRad));
  let solarNoonMin = (720.0 - 4.0 * lonDeg - eot + 60.0 * tzOffsetHours) % 1440.0;
  if (solarNoonMin < 0) solarNoonMin += 1440.0;

  let sunriseMin = 345;
  let sunsetMin = 1065;
  if (cosH0 >= -1.0 && cosH0 <= 1.0) {
    const h0Deg = radToDeg(Math.acos(clampVal(cosH0, -1.0, 1.0)));
    sunriseMin = Math.round(clampVal(solarNoonMin - 4.0 * h0Deg, 0, 1440));
    sunsetMin = Math.round(clampVal(solarNoonMin + 4.0 * h0Deg, 0, 1440));
  }

  const formatMin = (mTotal) => {
    const hh = Math.floor(mTotal / 60).toString().padStart(2, '0');
    const mm = Math.floor(mTotal % 60).toString().padStart(2, '0');
    return `${hh}:${mm}`;
  };

  return {
    azimuthDeg: Math.round(azFromNorth * 10) / 10,
    elevationDeg: Math.round(elCorrected * 10) / 10,
    zenithDeg: Math.round((90.0 - elCorrected) * 10) / 10,
    isDaylight: elCorrected >= 0,
    sunriseStr: formatMin(sunriseMin),
    sunsetStr: formatMin(sunsetMin)
  };
}

/**
 * Tính góc mục tiêu cơ khí 2 trục từ góc phương vị và góc nâng Mặt trời NOAA.
 * Khớp với logic computeNoaaAxisFeedforwardForCoords trong ESP1 main.cpp.
 */
export function computeMechanicalTargetsFromNoaa(azSun, elSun, options = {}) {
  const baseAz = 180.0;
  const maxAzLimit = options.maxAzLimit ?? 200.0;
  const elMinTilt = options.elMinTilt ?? -14.5;
  const elMaxTilt = options.elMaxTilt ?? 54.5;

  const flipAz = maxAzLimit >= 180.0 ? baseAz : baseAz + (180.0 - maxAzLimit) * 0.5;
  let phiRaw = azSun <= baseAz ? baseAz - azSun : 360.0 - azSun;
  if (azSun > baseAz && azSun <= flipAz) {
    phiRaw = 0.0;
  }
  const phiTarget = Math.max(0.0, Math.min(maxAzLimit, phiRaw));

  const deltaZenith = Math.max(0.0, 90.0 - elSun);
  const elTiltRaw = azSun <= flipAz ? +deltaZenith : -deltaZenith;
  const elTiltTarget = Math.max(elMinTilt, Math.min(elMaxTilt, elTiltRaw));
  const epsilonTarget = 90.0 - Math.abs(elTiltTarget);

  return {
    phiTarget,
    elTiltTarget,
    epsilonTarget,
    isFlipped: azSun > flipAz,
    clampedAz: Math.abs(phiTarget - phiRaw) > 0.05,
    clampedEl: Math.abs(elTiltTarget - elTiltRaw) > 0.05
  };
}

/**
 * Nội suy ngược từ góc nghiêng có dấu Trục 2 (+55° .. -15°) sang xung encoder vít me.
 */
export function tiltSignedDegToElEncoder(tiltDeg) {
  const clamped = Math.max(EL_SCREW_TILTS[4], Math.min(EL_SCREW_TILTS[0], Number(tiltDeg) || 0));
  if (clamped >= EL_SCREW_TILTS[0]) return EL_SCREW_COUNTS[0];
  if (clamped <= EL_SCREW_TILTS[4]) return EL_SCREW_COUNTS[4];
  for (let i = 0; i < 4; i++) {
    const t0 = EL_SCREW_TILTS[i];
    const t1 = EL_SCREW_TILTS[i + 1];
    if (clamped <= t0 && clamped >= t1) {
      const ratio = (t0 - clamped) / (t0 - t1);
      return Math.round(EL_SCREW_COUNTS[i] + ratio * (EL_SCREW_COUNTS[i + 1] - EL_SCREW_COUNTS[i]));
    }
  }
  return EL_SCREW_COUNTS[2];
}

