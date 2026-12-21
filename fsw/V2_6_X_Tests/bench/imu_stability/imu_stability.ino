// The IMU's motion wake. Reads the stability detector's FRS settings record and metadata from the hub,
// then arms the stability classifier as flight would arm a wake sensor, reporting only on a change, and
// logs every report. Leave the board still, then pick it up and move it.
// ./build.sh flash --sketch imu_stability (2.7.1: -DCHIPSAT_BOARD=1). Console PB7/PB6 at 115200

#include "../../../V2_6_X_Code/src/platform/arduino/SystemArduino.cpp"
#include "../../../V2_6_X_Code/src/platform/arduino/UartArduino.cpp"
#include "../../../V2_6_X_Code/src/platform/I2cWatch.cpp"
#include "../../../V2_6_X_Code/src/platform/arduino/I2cBusArduino.cpp"
#include "../../../V2_6_X_Code/src/log/Log.cpp"
#include "../../../V2_6_X_Code/src/devices/own/ImuSh2.cpp"

using namespace ChipSatConfig;
using namespace ChipSatConstants;
using namespace ChipSatDevices;
using ChipSatPlatform::Status;

ChipSatPlatform::System chipSystem;
ChipSatPlatform::I2cBus i2cBus;
ChipSatPlatform::Uart console(ChipSatPlatform::UartPort::Console);
ChipSatDevices::Imu imu(i2cBus, chipSystem);

// sh2.h: FRS read request and response, and the two records
constexpr uint8_t kFrsReadRequest = 0xF4;
constexpr uint8_t kFrsReadResponse = 0xF3;
constexpr uint8_t kFrsReadResponseLength = 16;
constexpr uint16_t kStabilityConfig = 0xED85;
constexpr uint16_t kStabilityMeta = 0xE31B;
constexpr uint8_t kStabilityClassifier = 0x13;
constexpr uint8_t kClassifierReportLength = 6;
constexpr uint32_t kFrsWaitMs = 2000;
constexpr uint8_t kFeatureChangeEnabled = 0x02;

// Every record in a packet's cargo, logged. Control replies other than FRS reads are left alone
void logPacket()
{
  const uint8_t channel = packet[2];
  const uint8_t *cargo = &packet[kShtpHeaderLength];
  const uint16_t length = static_cast<uint16_t>(packetLength - kShtpHeaderLength);
  uint16_t at = 0;
  while (at < length) {
    const uint8_t *r = &cargo[at];
    if (channel == kShtpChannelControl && r[0] == kFrsReadResponse && at + kFrsReadResponseLength <= length) {
      LOG_I(Imu, "frs") {
        line.fieldHex("type", r[12] | r[13] << 8, 4);
        line.field("status", r[1] & 0x0F);
        line.field("words", r[1] >> 4);
        line.field("offset", r[2] | r[3] << 8);
        line.fieldHex("w0", u32(&r[4]), 8);
        line.fieldHex("w1", u32(&r[8]), 8);
      }
      at += kFrsReadResponseLength;
    } else if (channel != kShtpChannelReports && channel != kShtpChannelWake) {
      return;
    } else if (r[0] == kSh2Timebase && at + kSh2TimeReportLength <= length) {
      at += kSh2TimeReportLength;
    } else if ((r[0] == kSh2StabilityDetector || r[0] == kStabilityClassifier) && at + kSh2StabilityReportLength <= length) {
      LOG_I(Imu, r[0] == kSh2StabilityDetector ? "detector" : "classifier") {
        line.field("channel", channel);
        line.field("seq", r[1]);
        line.field("status", r[2] & 0x03);
        line.fieldHex("value", r[4] | r[5] << 8, 4);
      }
      at += kSh2StabilityReportLength;
    } else {
      LOG_I(Imu, "other") {
        line.field("channel", channel);
        line.fieldHex("id", r[0], 2);
      }
      return;
    }
  }
}

void readFrs(uint16_t type)
{
  const uint8_t request[8] = {kFrsReadRequest, 0, 0, 0, static_cast<uint8_t>(type), static_cast<uint8_t>(type >> 8), 0, 0};
  if (sendPacket(i2cBus, kShtpChannelControl, request, sizeof request) != Status::Ok) {
    LOG_W(Imu, "frs") { line.fieldHex("type", type, 4); line.field("sent", false); }
    return;
  }
  const uint32_t start = chipSystem.nowMs();
  while (chipSystem.nowMs() - start < kFrsWaitMs) {
    if (readPacket(i2cBus) == Status::Ok && packetLength > 0) {
      logPacket();
    }
  }
}

void setup()
{
  console.begin(kConsoleBaud);
  ChipSatLog::begin(console, chipSystem);
  LOG_BOOT(Boot, "start") { line.field("test", "imu_stability"); }
  i2cBus.begin(kI2cSdaPin, kI2cSclPin);
  imu.begin(kImuReportIntervalMs);
  for (uint8_t i = 0; i < 4; ++i) {
    sendSetFeature(i2cBus, kReportIds[i], 0, 0);
  }
  // the first request after the reports go off got no answer on board 21, so the settings are asked twice
  readFrs(kStabilityConfig);
  readFrs(kStabilityMeta);
  readFrs(kStabilityConfig);
  // The detector's flags stay 0 on this hub whatever the board does (board 21, 2026-12-21), so the
  // classifier: a wake sensor as flight arms one, reporting only on a change of 1
  // (sh2.c FEAT_CHANGE_SENSITIVITY_ENABLED)
  uint8_t command[kSh2SetFeatureLength] = {kSh2SetFeature, kStabilityClassifier,
                                           static_cast<uint8_t>(kFeatureChangeEnabled | kSh2FeatureWake | kSh2FeatureAlwaysOn), 1, 0};
  for (uint8_t k = 0; k < 4; ++k) {
    command[5 + k] = static_cast<uint8_t>(kSh2StabilityIntervalUs >> (8 * k));
  }
  sendPacket(i2cBus, kShtpChannelControl, command, sizeof command);
  LOG_I(Imu, "watching") { line.fieldHex("classifier", kStabilityClassifier, 2); line.field("onchange", true); }
}

void loop()
{
  if (readPacket(i2cBus) == Status::Ok && packetLength > 0) {
    logPacket();
  }
}
