#pragma once

#include <Arduino.h>
#include <stddef.h>
#include "../constants.h"
#include "../devices/SensorData.h"

namespace ChipSatTelemetry
{

// Sensor validity bit assignments.
// Bits 0 through 6 show whether each stored measurement is valid.
// Bit 7 shows whether every required measurement was freshly collected for
// the current packet cycle.
constexpr uint8_t kLinearAccelerationValidBit = 1U << 0;
constexpr uint8_t kGyroscopeValidBit          = 1U << 1;
constexpr uint8_t kMagnetometerValidBit       = 1U << 2;
constexpr uint8_t kQuaternionValidBit         = 1U << 3;
constexpr uint8_t kGPSValidBit                = 1U << 4;
constexpr uint8_t kStateOfChargeValidBit      = 1U << 5;
constexpr uint8_t kEnvironmentalValidBit      = 1U << 6;
constexpr uint8_t kAllDataFreshBit            = 1U << 7;

constexpr uint8_t kAllSensorDataValidMask =
    kLinearAccelerationValidBit |
    kGyroscopeValidBit |
    kMagnetometerValidBit |
    kQuaternionValidBit |
    kGPSValidBit |
    kStateOfChargeValidBit |
    kEnvironmentalValidBit;

struct __attribute__((packed)) TelemetryPacket
{
  // GPS and environmental altitude: 16 bytes
#if CHIPSAT_BOARD == CHIPSAT_BOARD_V272
  // The position as the ground packet has it, 1.2 m steps north and 1.8 m east at Ithaca, which
  // leaves two bytes for the sun sensors. Signed, little endian
  uint8_t latitude24[3];    // degrees x 2^23 / 90
  uint8_t longitude24[3];   // degrees x 2^23 / 180
  uint8_t sunTop2mV;        // photodiode voltage in 2 mV steps, 0-254. 255 is no reading
  uint8_t sunBottom2mV;
#else
  int32_t latitudeE7;
  int32_t longitudeE7;
#endif
  int32_t gpsAltitudeMSLmm;
  int32_t environmentalAltitudeCm;

  // IMU: 26 bytes
  int16_t accelerationCentiMps2[3];
  int16_t gyroDeciDegPerSec[3];
  int16_t magneticFieldDeciMicroTesla[3];
  int16_t orientationQ15[4];

  // Environmental measurements: 6 bytes
  int16_t temperatureCentiC;
  uint16_t pressureDeciHpa;
  uint16_t humidityCentiPercent;

  // Packet information: 5 bytes
  uint16_t packetCounter;
  uint8_t CSID;
  uint8_t cellPercentageX2;   // the gauge's state of charge. The cell voltage, (V - 2.5) * 100, from 2026-10-17 to 2026-12-03
  uint8_t sensorValidity;

  // CRC over the preceding 53 bytes
  uint16_t crc16;
};

static_assert(
    sizeof(TelemetryPacket) == 55,
    "TelemetryPacket must be exactly 55 bytes");

static_assert(
    offsetof(TelemetryPacket, sensorValidity) == 52,
    "Sensor validity byte must begin at byte 52");

static_assert(
    offsetof(TelemetryPacket, crc16) == 53,
    "CRC must begin at byte 53");

// Convert readable sensor data into the compact packet.
// allDataFresh should be true only when all required sensor measurements were
// successfully refreshed during the current packet cycle.
void encodePacket(
    const ChipSatSensors::SensorData &source,
    uint16_t packetCounter,
    uint8_t chipsatID,
    bool allDataFresh,
    TelemetryPacket &destination);

// Calculate the packet CRC. CRC-16-CCITT-FALSE: polynomial 0x1021, initial value 0xFFFF unless given
// (kSunPacketCrcInit).
//
// Defined here rather than in the .cpp, and constexpr, because the settings block needs its own CRC
// computed while the image is being compiled - a block whose CRC were filled in afterwards would be
// wrong on any board flashed from the ELF. Three things use this one function now: the packet, the
// flash record and the settings block
constexpr uint16_t calculateCRC16(
    const uint8_t *data,
    size_t length,
    uint16_t crc = ChipSatConstants::kPacketCrcInit) {

  for (size_t byteIndex = 0;
       byteIndex < length;
       byteIndex++) {
    crc ^= static_cast<uint16_t>(data[byteIndex]) << 8;

    for (uint8_t bit = 0; bit < 8; bit++) {
      if (crc & 0x8000) {
        crc = static_cast<uint16_t>(
          (crc << 1) ^ 0x1021);
      } else {
        crc = static_cast<uint16_t>(crc << 1);
      }
    }
  }

  return crc;
}

// The ground packet: 12 bytes a parked wake sends in copies instead of the 55-byte packet when built
// with CHIPSAT_PARKED_BURST (config.h). Board ID, 24-bit latitude and longitude as above, 24 status bits
// (charge 6, sun top 4, sun bottom 4, fix age 4, fix accuracy 3, copy 3, from bit 0 up), temperature,
// CRC-8. Layout agreed 2026-12-16
constexpr size_t kGroundPacketBytes = 12;

// Copy 0. The fix age only counts with a position: latitude and longitude both 0 is none. Sun codes on
// 2.7.2 only, 15 (no reading) on 2.7.1
void encodeGroundPacket(
    const ChipSatSensors::SensorData &source,
    uint8_t chipsatID,
    uint32_t fixAgeMs,
    uint8_t (&destination)[kGroundPacketBytes]);

// Numbers a copy and puts its CRC right; bytes 1-10 otherwise stay as encoded, so the ground can merge
// the copies of one wake
void setGroundPacketCopy(
    uint8_t (&packet)[kGroundPacketBytes],
    uint8_t copy);

// CRC-8/SMBUS: polynomial 0x07, initial value 0, no reflection, no final XOR. "123456789" gives 0xF4
constexpr uint8_t calculateCRC8(
    const uint8_t *data,
    size_t length) {
  uint8_t crc = 0;
  for (size_t byteIndex = 0; byteIndex < length; byteIndex++) {
    crc ^= data[byteIndex];
    for (uint8_t bit = 0; bit < 8; bit++) {
      crc = static_cast<uint8_t>(crc & 0x80 ? (crc << 1) ^ 0x07 : crc << 1);
    }
  }
  return crc;
}

// Verify a received packet.
bool packetCRCIsValid(
    const TelemetryPacket &packet);

} // namespace ChipSatTelemetry
