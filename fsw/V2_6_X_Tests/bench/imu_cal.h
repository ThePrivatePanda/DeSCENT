// Shared by imu_cal_accel, imu_cal_gyro and imu_cal_mag: runs one sensor's dynamic calibration on the
// IMU and saves it to the hub's own flash (DCD) once its accuracy has held at 3 for 5 s. Command bytes
// are from CEVA's SH-2 Reference Manual 1000-3625 v1.9, section 6.4, and match sh2.c in
// github.com/ceva-dsp/sh2 (b514b1e). The SHTP transport is the flight driver's, ImuSh2.cpp
#pragma once

#include <string.h>
#include "../../V2_6_X_Code/src/platform/arduino/SystemArduino.cpp"
#include "../../V2_6_X_Code/src/platform/arduino/UartArduino.cpp"
#include "../../V2_6_X_Code/src/platform/I2cWatch.cpp"
#include "../../V2_6_X_Code/src/platform/arduino/I2cBusArduino.cpp"
#include "../../V2_6_X_Code/src/log/Log.cpp"
#include "../../V2_6_X_Code/src/devices/own/ImuSh2.cpp"

using ChipSatPlatform::Status;
using namespace ChipSatConfig;
using namespace ChipSatConstants;
using ChipSatDevices::fixedPoint;
using ChipSatDevices::outSeq;
using ChipSatDevices::packet;
using ChipSatDevices::packetLength;
using ChipSatDevices::readPacket;
using ChipSatDevices::sendPacket;
using ChipSatDevices::sendSetFeature;

// In the order of the Configure ME Calibration enables P0, P1, P2 (manual 6.4.6.1)
enum class CalSensor : uint8_t { Accel, Gyro, Mag };

constexpr uint8_t kSh2CommandRequest = 0xF2;
constexpr uint8_t kSh2SaveDcd = 0x06;
constexpr uint8_t kSh2MeCalibration = 0x07;
constexpr uint8_t kMeCalGet = 0x01;           // P3 subcommand. 0x00 is configure
constexpr uint8_t kSh2Accelerometer = 0x01;   // with gravity, m/s^2 (manual 6.5.9)
constexpr uint8_t kSh2AccelerometerQ = 8;
// The magnetometer needs reports at 50 Hz to calibrate (CEVA 1000-4044 v1.6, 2.2)
constexpr uint32_t kCalIntervalUs = 20000;
constexpr uint32_t kHighHoldMs = 5000;
constexpr uint32_t kCommandWaitMs = 2000;   // Save DCD writes flash, the manual gives no time for it
constexpr uint32_t kNoReportsMs = 2000;

enum class Stage : uint8_t { Calibrating, Saved, Failed };

ChipSatPlatform::System chipSystem;
ChipSatPlatform::I2cBus i2cBus;
ChipSatPlatform::Uart console(ChipSatPlatform::UartPort::Console);
ChipSatDevices::Imu imu(i2cBus, chipSystem);   // only for pinReset, nothing else of it is started

static uint8_t reportId = 0;
static uint8_t reportQ = 0;
static Stage stage = Stage::Calibrating;
static bool resetComplete = false;
static uint8_t accuracy = 0;
static uint8_t loggedAccuracy = 0xFF;
static uint8_t shownAccuracy = 0;
static float value[3] = {0.0f, 0.0f, 0.0f};
static uint32_t reports = 0;
static uint32_t lastReportMs = 0;
static uint32_t notHighMs = 0;   // the last time the accuracy wasn't 3
static uint32_t rawMs = 0;
static uint32_t blinkMs = 0;

static uint8_t commandSeq = 0;
static uint8_t wantedCommand = 0;
static uint8_t wantedSeq = 0;
static bool answered = false;
static uint8_t answer[11];   // R0 to R10 of the matching 0xF1

// The 0xF1 matching the last request: byte 2 its command, byte 3 the request's sequence number, R0
// from byte 5 on (manual 6.3.9). Unsolicited ones carry sequence 0
static void takeControl(const uint8_t *cargo, uint16_t length)
{
  uint16_t at = 0;
  while (at < length) {
    const uint8_t id = cargo[at];
    uint8_t size = 0;
    if (id == kSh2CommandResponse) {
      size = kSh2CommandResponseLength;
    } else if (id == kSh2GetFeatureResponse) {
      size = kSh2GetFeatureResponseLength;
    } else if (id == kSh2ProductIdResponse) {
      size = kSh2ProductIdResponseLength;
    }
    if (size == 0 || at + size > length) {
      return;
    }
    const uint8_t *r = &cargo[at];
    if (id == kSh2CommandResponse && r[2] == wantedCommand && r[3] == wantedSeq) {
      memcpy(answer, &r[5], sizeof answer);
      answered = true;
    }
    at = static_cast<uint16_t>(at + size);
  }
}

// Only our one report and the timestamps in front of it are turned on
static void takeReports(const uint8_t *cargo, uint16_t length)
{
  uint16_t at = 0;
  while (at < length) {
    const uint8_t id = cargo[at];
    if (id == kSh2Timebase || id == kSh2TimestampRebase) {
      at = static_cast<uint16_t>(at + kSh2TimeReportLength);
      continue;
    }
    if (id != reportId || at + kSh2ReportLength > length) {
      return;
    }
    const uint8_t *r = &cargo[at];
    accuracy = r[2] & 0x03;   // status bits 1:0, 0 unreliable to 3 high (manual 6.5.1 Figure 65)
    for (uint8_t i = 0; i < 3; ++i) {
      value[i] = fixedPoint(&r[4 + 2 * i], reportQ);
    }
    ++reports;
    lastReportMs = millis();
    at = static_cast<uint16_t>(at + kSh2ReportLength);
  }
}

static void handlePacket()
{
  const uint8_t *cargo = &packet[kShtpHeaderLength];
  const uint16_t length = static_cast<uint16_t>(packetLength - kShtpHeaderLength);
  switch (packet[2]) {
    case kShtpChannelCommand:
      memset(outSeq, 0, sizeof outSeq);   // the advertisement after a reset, as in ImuSh2.cpp
      break;
    case kShtpChannelExecutable:
      if (length == 1 && cargo[0] == kImuResetComplete) {
        resetComplete = true;
      }
      break;
    case kShtpChannelControl:
      takeControl(cargo, length);
      break;
    case kShtpChannelReports:
      takeReports(cargo, length);
      break;
    default:
      break;
  }
}

static void poll()
{
  for (uint8_t i = 0; i < kImuRestartReads; ++i) {
    if (readPacket(i2cBus) != Status::Ok || packetLength == 0) {
      return;
    }
    handlePacket();
  }
}

static bool waitFor(const bool &flag, uint32_t ms)
{
  const uint32_t startMs = millis();
  while (!flag) {
    if (millis() - startMs >= ms) {
      return false;
    }
    poll();
    chipSystem.waitMs(kImuPollMs);
  }
  return true;
}

// Command request (manual 6.3.8): F2, sequence, command, P0 to P8. True once its 0xF1 is in answer
static bool command(uint8_t id, const uint8_t (&params)[9])
{
  uint8_t request[12] = {kSh2CommandRequest, commandSeq, id};
  memcpy(&request[3], params, sizeof params);
  wantedCommand = id;
  wantedSeq = commandSeq++;
  answered = false;
  return sendPacket(i2cBus, kShtpChannelControl, request, sizeof request) == Status::Ok &&
         waitFor(answered, kCommandWaitMs);
}

static void logEnables(const char *when)
{
  LOG_I(Imu, "dyncal") {
    line.field("at", when);
    line.field("accel", static_cast<unsigned int>(answer[1]));
    line.field("gyro", static_cast<unsigned int>(answer[2]));
    line.field("mag", static_cast<unsigned int>(answer[3]));
    line.field("planar", static_cast<unsigned int>(answer[4]));
    line.field("table", static_cast<unsigned int>(answer[5]));
  }
}

static void fail(const char *reason)
{
  stage = Stage::Failed;
  LOG_E(Imu, "calibration") {
    line.field("ok", false);
    line.field("reason", reason);
  }
}

static void save()
{
  const uint8_t none[9] = {0};
  if (!command(kSh2SaveDcd, none) || answer[0] != 0) {   // R0 0 is success (6.4.5.2)
    fail("save");
    return;
  }
  stage = Stage::Saved;
  LOG_I(Imu, "save") { line.field("ok", true); }

  // Every calibration off, so the RAM copy stays what was saved. A reset that isn't a power-up writes
  // the RAM copy to flash (BNO08X datasheet 1000-3927 v1.17, 3.4), and the flight firmware pin resets
  // the IMU at boot
  const bool frozen = command(kSh2MeCalibration, none) && answer[0] == 0;
  LOG_I(Imu, "dyncal") { line.field("off", frozen); }
}

// Every 2 s the accuracy as that many 200 ms blinks, 0 as one 40 ms flicker. Solid once saved, a
// 10 Hz flicker for good after any failure
static void showLed(uint32_t now)
{
  bool lit = true;
  if (stage == Stage::Failed) {
    lit = (now / 50) % 2 == 0;
  } else if (stage == Stage::Calibrating) {
    if (now - blinkMs >= 2000) {
      blinkMs = now;
      shownAccuracy = accuracy;
    }
    const uint32_t t = now - blinkMs;
    lit = shownAccuracy == 0 ? t < 40 : t < shownAccuracy * 400UL && t % 400 < 200;
  }
  digitalWrite(kLedPin, lit ? HIGH : LOW);   // HIGH lights it, config.h kLedLevel*
}

void calSetup(CalSensor sensor)
{
  static const uint8_t kIds[3] = {kSh2Accelerometer, kSh2Gyroscope, kSh2Magnetometer};
  static const uint8_t kQs[3] = {kSh2AccelerometerQ, kSh2GyroscopeQ, kSh2MagnetometerQ};
  static const char *const kNames[3] = {"accel", "gyro", "mag"};
  const uint8_t index = static_cast<uint8_t>(sensor);
  reportId = kIds[index];
  reportQ = kQs[index];

  console.begin(kConsoleBaud);
  ChipSatLog::begin(console, chipSystem);
  pinMode(kLedPin, OUTPUT);
  digitalWrite(kLedPin, LOW);
  LOG_I(Imu, "calibration") { line.field("sensor", kNames[index]); }

  // As FlightController::begin: NRST first, then Wire on a free bus while the hub starts
  imu.pinReset(ChipSatLog::kWhyBoot);
  i2cBus.begin(kI2cSdaPin, kI2cSclPin);
  // The hub's own init comes after reset complete, sometimes in the same read
  wantedCommand = kSh2UnsolicitedInit;
  wantedSeq = 0;
  answered = false;
  if (!waitFor(resetComplete, kImuResetWaitMs)) {
    fail("noimu");
    return;
  }
  // Goes on without it after the settle, like Imu::begin
  waitFor(answered, kImuBootSettleMs);
  resetComplete = false;

  // What the hub runs by itself after a reset, for the record
  uint8_t params[9] = {0};
  params[3] = kMeCalGet;
  if (!command(kSh2MeCalibration, params) || answer[0] != 0) {
    fail("getcal");
    return;
  }
  logEnables("boot");

  // The other sensors' calibration off, so their part of the DCD is saved back as it was loaded.
  // P5 is on-table calibration (v1.9 only, reserved in v1.2): the gyro's zero-rate offset found while
  // lying still
  memset(params, 0, sizeof params);
  params[index] = 1;
  params[5] = sensor == CalSensor::Gyro ? 1 : 0;
  if (!command(kSh2MeCalibration, params) || answer[0] != 0 || answer[1] != params[0] ||
      answer[2] != params[1] || answer[3] != params[2]) {
    fail("setcal");
    return;
  }
  logEnables("set");

  if (sendSetFeature(i2cBus, reportId, 0, kCalIntervalUs) != Status::Ok) {
    fail("enable");
    return;
  }
  const uint32_t now = millis();
  lastReportMs = now;
  notHighMs = now;
  rawMs = now;
  blinkMs = now;
}

void calLoop()
{
  if (stage != Stage::Failed) {
    poll();
    if (resetComplete) {
      fail("reset");   // the calibration enables don't survive a reset (BNO08X datasheet 3.1.1)
    } else if (millis() - lastReportMs > kNoReportsMs) {
      fail("noreports");
    }
  }

  const uint32_t now = millis();
  if (stage == Stage::Calibrating) {
    if (accuracy != loggedAccuracy) {
      LOG_I(Imu, "accuracy") { line.field("now", static_cast<unsigned int>(accuracy)); }
      loggedAccuracy = accuracy;
    }
    if (accuracy != 3) {
      notHighMs = now;
    } else if (now - notHighMs >= kHighHoldMs) {
      save();
    }
  }
  if (stage != Stage::Failed && now - rawMs >= 1000) {
    rawMs = now;
    LOG_I(Imu, "raw") {
      line.field("x", value[0], 3);
      line.field("y", value[1], 3);
      line.field("z", value[2], 3);
      line.field("accuracy", static_cast<unsigned int>(accuracy));
      line.field("reports", reports);
    }
  }
  showLed(millis());
}
