#include "Telemetry.h"
#include <Arduino.h>

#include <math.h>
#include <limits.h>

namespace ChipSatTelemetry {

// ---------------------------------------------------------------------------
// Safe scaling helpers
// ---------------------------------------------------------------------------

static int16_t scaleToInt16(
  float value,
  float scaleFactor) {
  if (!isfinite(value)) {
    return 0;
  }

  float scaled = roundf(value * scaleFactor);

  if (scaled > INT16_MAX) {
    return INT16_MAX;
  }

  if (scaled < INT16_MIN) {
    return INT16_MIN;
  }

  return static_cast<int16_t>(scaled);
}

static uint16_t scaleToUint16(
  float value,
  float scaleFactor) {
  if (!isfinite(value) || value <= 0.0f) {
    return 0;
  }

  float scaled = roundf(value * scaleFactor);

  if (scaled > UINT16_MAX) {
    return UINT16_MAX;
  }

  return static_cast<uint16_t>(scaled);
}

static uint8_t scaleToUint8(
  float value,
  float scaleFactor) {
  if (!isfinite(value) || value <= 0.0f) {
    return 0;
  }

  float scaled = roundf(value * scaleFactor);

  if (scaled > UINT8_MAX) {
    return UINT8_MAX;
  }

  return static_cast<uint8_t>(scaled);
}

static int32_t scaleToInt32(
  float value,
  float scaleFactor) {
  if (!isfinite(value)) {
    return 0;
  }

  double scaled = round(
    static_cast<double>(value) * static_cast<double>(scaleFactor));

  if (scaled > INT32_MAX) {
    return INT32_MAX;
  }

  if (scaled < INT32_MIN) {
    return INT32_MIN;
  }

  return static_cast<int32_t>(scaled);
}

// degrees x 10^7 into signed 24 bits, full scale at rangeDegrees
static void putPosition24(
  int32_t e7,
  double rangeDegrees,
  uint8_t *out) {
  double scaled = round(
    static_cast<double>(e7) * 8388608.0 / (rangeDegrees * 1e7));

  if (scaled > 8388607.0) {
    scaled = 8388607.0;
  }

  if (scaled < -8388607.0) {
    scaled = -8388607.0;
  }

  const uint32_t bits = static_cast<uint32_t>(static_cast<int32_t>(scaled));
  out[0] = static_cast<uint8_t>(bits);
  out[1] = static_cast<uint8_t>(bits >> 8);
  out[2] = static_cast<uint8_t>(bits >> 16);
}

#if CHIPSAT_BOARD == CHIPSAT_BOARD_V272
static constexpr uint16_t kCrcInit = ChipSatConstants::kSunPacketCrcInit;

static uint8_t sunSteps(
  bool valid,
  uint16_t mv) {
  if (!valid) {
    return 255;
  }

  const uint16_t steps = static_cast<uint16_t>((mv + 1) / 2);
  return static_cast<uint8_t>(steps > 254 ? 254 : steps);
}
#else
static constexpr uint16_t kCrcInit = ChipSatConstants::kPacketCrcInit;
#endif

// ---------------------------------------------------------------------------
// Encode readable sensor data into the compact packet
// ---------------------------------------------------------------------------

void encodePacket(
  const ChipSatSensors::SensorData &source,
  uint16_t packetCounter,
  uint8_t chipsatID,
  bool allDataFresh,
  TelemetryPacket &packet) {
  // Clear the entire packet first.
  packet = {};

#if CHIPSAT_BOARD == CHIPSAT_BOARD_V272
  putPosition24(source.gps.latitudeE7, 90.0, packet.latitude24);
  putPosition24(source.gps.longitudeE7, 180.0, packet.longitude24);
  packet.sunTop2mV = sunSteps(source.sun.valid, source.sun.topMv);
  packet.sunBottom2mV = sunSteps(source.sun.valid, source.sun.bottomMv);
#else
  // GPS values are already supplied by the u-blox library in compact units.
  packet.latitudeE7 =
    source.gps.latitudeE7;

  packet.longitudeE7 =
    source.gps.longitudeE7;
#endif

  packet.gpsAltitudeMSLmm =
    source.gps.altitudeMSLmm;

  // Environmental altitude:
  // meters -> centimeters
  packet.environmentalAltitudeCm =
    scaleToInt32(
      source.environmental.altitudeM,
      100.0f);

  // Linear acceleration:
  // m/s^2 -> 0.01 m/s^2
  packet.accelerationCentiMps2[0] =
    scaleToInt16(
      source.imu.linearAccelerationMps2.x,
      100.0f);

  packet.accelerationCentiMps2[1] =
    scaleToInt16(
      source.imu.linearAccelerationMps2.y,
      100.0f);

  packet.accelerationCentiMps2[2] =
    scaleToInt16(
      source.imu.linearAccelerationMps2.z,
      100.0f);

  // Gyroscope:
  // rad/s -> degrees/s -> 0.1 degrees/s
  constexpr float GYRO_SCALE =
    RAD_TO_DEG * 10.0f;

  packet.gyroDeciDegPerSec[0] =
    scaleToInt16(
      source.imu.gyroscopeRadPerSec.x,
      GYRO_SCALE);

  packet.gyroDeciDegPerSec[1] =
    scaleToInt16(
      source.imu.gyroscopeRadPerSec.y,
      GYRO_SCALE);

  packet.gyroDeciDegPerSec[2] =
    scaleToInt16(
      source.imu.gyroscopeRadPerSec.z,
      GYRO_SCALE);

  // Magnetometer:
  // microtesla -> 0.1 microtesla
  packet.magneticFieldDeciMicroTesla[0] =
    scaleToInt16(
      source.imu.magnetometerMicroTesla.x,
      10.0f);

  packet.magneticFieldDeciMicroTesla[1] =
    scaleToInt16(
      source.imu.magnetometerMicroTesla.y,
      10.0f);

  packet.magneticFieldDeciMicroTesla[2] =
    scaleToInt16(
      source.imu.magnetometerMicroTesla.z,
      10.0f);

  // Quaternion:
  // -1.0 through +1.0 -> approximately -32767 through +32767
  packet.orientationQ15[0] =
    scaleToInt16(
      constrain(source.imu.orientation.i,
                -1.0f,
                1.0f),
      32767.0f);

  packet.orientationQ15[1] =
    scaleToInt16(
      constrain(source.imu.orientation.j,
                -1.0f,
                1.0f),
      32767.0f);

  packet.orientationQ15[2] =
    scaleToInt16(
      constrain(source.imu.orientation.k,
                -1.0f,
                1.0f),
      32767.0f);

  packet.orientationQ15[3] =
    scaleToInt16(
      constrain(source.imu.orientation.real,
                -1.0f,
                1.0f),
      32767.0f);

  // Temperature:
  // degrees C -> 0.01 degrees C
  packet.temperatureCentiC =
    scaleToInt16(
      source.environmental.temperatureC,
      100.0f);

  // Pressure:
  // SensorData is in Pa.
  // Divide by 10 to produce units of 0.1 hPa.
  packet.pressureDeciHpa =
    scaleToUint16(
      source.environmental.pressurePa,
      0.1f);

  // Humidity:
  // percent -> 0.01 percent
  packet.humidityCentiPercent =
    scaleToUint16(
      constrain(
        source.environmental.humidityPercent,
        0.0f,
        100.0f),
      100.0f);

  // State of charge:
  // percent -> 0.5 percent increments
  packet.cellPercentageX2 =
    scaleToUint8(
      constrain(
        source.stateOfCharge.cellPercentage,
        0.0f,
        100.0f),
      2.0f);

  packet.packetCounter = packetCounter;
  packet.CSID = chipsatID;

  packet.sensorValidity = 0;

  if (source.imu.linearAccelerationValid) { packet.sensorValidity |= kLinearAccelerationValidBit; }
  if (source.imu.gyroscopeValid) { packet.sensorValidity |= kGyroscopeValidBit; }
  if (source.imu.magnetometerValid) { packet.sensorValidity |= kMagnetometerValidBit; }
  if (source.imu.orientationValid) { packet.sensorValidity |= kQuaternionValidBit; }
  if (source.gps.valid) { packet.sensorValidity |= kGPSValidBit; }
  if (source.stateOfCharge.valid) { packet.sensorValidity |= kStateOfChargeValidBit; }
  if (source.environmental.valid) { packet.sensorValidity |= kEnvironmentalValidBit; }

  if (allDataFresh &&
      (packet.sensorValidity & kAllSensorDataValidMask) == kAllSensorDataValidMask) {
    packet.sensorValidity |= kAllDataFreshBit;
  }

  // Calculate this last. It covers bytes 0 through 52.
  packet.crc16 = calculateCRC16(
    reinterpret_cast<const uint8_t *>(&packet),
    offsetof(TelemetryPacket, crc16),
    kCrcInit);
}

#if CHIPSAT_BOARD == CHIPSAT_BOARD_V272
// x1.5 a step from 2 mV: 0 under 2, k from 2 x 1.5^(k-1), 14 from 389.24. All of these are exact in a float
static uint8_t sunCode(uint16_t mv)
{
  uint8_t code = 0;
  for (float from = 2.0f; code < 14 && mv >= from; from *= 1.5f) {
    ++code;
  }
  return code;
}
#endif

// 0 under a minute, k from 2^(k-1) minutes, 14 from 8192
static uint8_t fixAgeCode(uint32_t ageMs)
{
  uint32_t minutes = ageMs / 60000;
  uint8_t code = 0;
  while (minutes != 0 && code < 14) {
    minutes >>= 1;
    ++code;
  }
  return code;
}

static uint8_t fixAccuracyCode(uint32_t haccMm)
{
  constexpr uint32_t kFromMm[7] = {2000, 4000, 6000, 10000, 15000, 20000, 30000};
  uint8_t code = 0;
  while (code < 7 && haccMm >= kFromMm[code]) {
    ++code;
  }
  return code;
}

void encodeGroundPacket(
  const ChipSatSensors::SensorData &source,
  uint8_t chipsatID,
  uint32_t fixAgeMs,
  uint8_t (&packet)[kGroundPacketBytes]) {
  packet[0] = chipsatID;
  putPosition24(source.gps.latitudeE7, 90.0, &packet[1]);
  putPosition24(source.gps.longitudeE7, 180.0, &packet[4]);

  const bool position = source.gps.latitudeE7 != 0 || source.gps.longitudeE7 != 0;
  const uint32_t charge = source.stateOfCharge.valid
    ? static_cast<uint32_t>(lroundf(constrain(source.stateOfCharge.cellPercentage, 0.0f, 100.0f) * 62.0f / 100.0f))
    : 63;
#if CHIPSAT_BOARD == CHIPSAT_BOARD_V272
  const uint32_t sunTop = source.sun.valid ? sunCode(source.sun.topMv) : 15;
  const uint32_t sunBottom = source.sun.valid ? sunCode(source.sun.bottomMv) : 15;
#else
  const uint32_t sunTop = 15;
  const uint32_t sunBottom = 15;
#endif
  const uint32_t status = charge | sunTop << 6 | sunBottom << 10 |
                          static_cast<uint32_t>(position ? fixAgeCode(fixAgeMs) : 15) << 14 |
                          static_cast<uint32_t>(fixAccuracyCode(source.gps.horizontalAccuracyMm)) << 18;
  packet[7] = static_cast<uint8_t>(status);
  packet[8] = static_cast<uint8_t>(status >> 8);
  packet[9] = static_cast<uint8_t>(status >> 16);

  packet[10] = 255;
  if (source.environmental.valid && isfinite(source.environmental.temperatureC)) {
    const long halves = lroundf((source.environmental.temperatureC + 40.0f) * 2.0f);
    packet[10] = static_cast<uint8_t>(halves < 0 ? 0 : halves > 254 ? 254 : halves);
  }
  setGroundPacketCopy(packet, 0);
}

void setGroundPacketCopy(
  uint8_t (&packet)[kGroundPacketBytes],
  uint8_t copy) {
  packet[9] = static_cast<uint8_t>((packet[9] & 0x1F) | (copy & 0x07) << 5);
  packet[11] = calculateCRC8(packet, kGroundPacketBytes - 1);
}

bool packetCRCIsValid(
  const TelemetryPacket &packet) {
  uint16_t calculatedCRC = calculateCRC16(
    reinterpret_cast<const uint8_t *>(&packet),
    offsetof(TelemetryPacket, crc16),
    kCrcInit);

  return calculatedCRC == packet.crc16;
}


}  // namespace ChipSatTelemetry
