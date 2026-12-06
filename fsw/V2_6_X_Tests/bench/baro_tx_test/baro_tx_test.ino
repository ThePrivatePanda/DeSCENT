// The BME280 converted back to back with the flight settings while SF12 packets go out on a fixed
// schedule, one BARO line per conversion, for why it reads low during 22 dBm packets. IMU reset and
// left alone, GPS untouched, no flash log. Console PB7/PB6 at 115200, tools/baro_tx_analyse.py reads it.
// ./build.sh flash --sketch baro_tx_test -DCHIPSAT_RADIO_MODULE=2 (HP) or =1 (LE)

#ifndef CHIPSAT_RADIO_MODULE
#define CHIPSAT_RADIO_MODULE 1   // 1 LE, 2 HP, from the module label
#endif

// 254 is no board, as in sensor_bench. An LE module has no 22 dBm row, so its p22 and b2b22 go at 14
#if defined(CHIPSAT_ID) || defined(CHIPSAT_TARGET_DBM) || defined(CHIPSAT_SPREADING_FACTOR)
#error "the test sets its own id, power and spreading factor"
#endif
#define CHIPSAT_ID 254
#define CHIPSAT_SPREADING_FACTOR 12
#if CHIPSAT_RADIO_MODULE == 2
#define CHIPSAT_TARGET_DBM 22
#else
#define CHIPSAT_TARGET_DBM 14
#endif

// -DCHIPSAT_COMMIT=0x$(git rev-parse --short=7 HEAD), printed in the header. Says nothing about
// uncommitted changes
#ifndef CHIPSAT_COMMIT
#define CHIPSAT_COMMIT 0
#endif

#include <stdio.h>
#include <string.h>
#include "../../../V2_6_X_Code/src/platform/arduino/SystemArduino.cpp"
#include "../../../V2_6_X_Code/src/platform/arduino/UartArduino.cpp"
#include "../../../V2_6_X_Code/src/platform/I2cWatch.cpp"
#include "../../../V2_6_X_Code/src/platform/arduino/I2cBusArduino.cpp"
#include "../../../V2_6_X_Code/src/log/Log.cpp"
#include "../../../V2_6_X_Code/src/app/Telemetry.cpp"
// For the radio's active(), which each phase's power rewrites. begin() is never called
#include "../../../V2_6_X_Code/src/Settings.cpp"
#include "../../../V2_6_X_Code/src/devices/own/EnvSensorBme280.cpp"
#include "../../../V2_6_X_Code/src/devices/own/FuelGaugeMax17048.cpp"
#include "../../../V2_6_X_Code/src/devices/own/RadioSubGhz.cpp"

using ChipSatPlatform::Status;
using namespace ChipSatConfig;
using namespace ChipSatConstants;
using namespace ChipSatLog;

ChipSatPlatform::System chipSystem;
ChipSatPlatform::I2cBus i2cBus;
ChipSatPlatform::Uart console(ChipSatPlatform::UartPort::Console);
ChipSatDevices::EnvSensor envSensor(i2cBus, chipSystem);
ChipSatDevices::FuelGauge fuelGauge(i2cBus, chipSystem);
ChipSatDevices::Radio radio(chipSystem);

constexpr uint32_t kBaroEveryMs = 150;   // a conversion takes up to 113 ms, collected at kEnvConversionMs
constexpr uint32_t kGaugeEveryMs = 1000;
constexpr uint8_t kCycles = 15;
constexpr uint32_t kOffMs = 10000;   // after each cycle's packet, and after the last back to back one

enum class Kind : uint8_t { Quiet, Cycles, BackToBack };

struct Phase
{
  const char *name;
  Kind kind;
  int8_t dbm;
  uint32_t ms;   // how long Quiet and BackToBack last; Cycles is kCycles packets
};

// plow is the flight software's low power packet, kLowPowerDbm on the module's lowest row
const Phase kPhases[] = {
  {"quiet1", Kind::Quiet, 0, 60000},
  {"p22", Kind::Cycles, kRadioTargetDbm, 0},
  {"b2b22", Kind::BackToBack, kRadioTargetDbm, 120000},
  {"p14", Kind::Cycles, 14, 0},
  {"plow", Kind::Cycles, kLowPowerDbm, 0},
  {"quiet2", Kind::Quiet, 0, 60000},
};
constexpr uint8_t kPhaseCount = sizeof kPhases / sizeof kPhases[0];

uint32_t sequence = 0;
uint8_t phaseIndex = 0;
uint32_t phaseStartMs = 0;
uint16_t packets = 0;   // tried in this phase, the CSV's cycle
uint32_t nextTxMs = 0;

bool radioReady = false;
bool txBusy = false;
uint32_t txStartMs = 0;
uint32_t txEndMs = 0;
uint32_t txTimeoutMs = 0;
int8_t txDbm = 0;   // the packet on air, or the last one
uint16_t counter = 0;
ChipSatTelemetry::TelemetryPacket packet{};

bool measuring = false;
bool started = false;
uint32_t baroStartMs = 0;
uint32_t nextBaroMs = 0;
bool txAtStart = false;
long txIntoMs = -1;
uint8_t baroErrors = 0;

uint32_t gaugeMs = 0;

static Status readEnv(uint8_t reg, uint8_t *buffer, size_t length)
{
  return i2cBus.writeThenRead(kEnvAddress, &reg, 1, buffer, length);
}

static void formatTrim(char *text, size_t size, const ChipSatDevices::Bme280Calibration &c)
{
  snprintf(text, size, "t=%u,%d,%d p=%u,%d,%d,%d,%d,%d,%d,%d,%d h=%u,%d,%u,%d,%d,%d",
           c.t1, c.t2, c.t3, c.p1, c.p2, c.p3, c.p4, c.p5, c.p6, c.p7, c.p8, c.p9,
           c.h1, c.h2, c.h3, c.h4, c.h5, c.h6);
}

// The trim read out of the chip again, against what the driver read at its start
static void checkTrim()
{
  uint8_t calib1[kEnvCalib1Length] = {0};
  uint8_t calib2[kEnvCalib2Length] = {0};
  const bool ok = readEnv(kEnvRegCalib1, calib1, sizeof calib1) == Status::Ok &&
                  readEnv(kEnvRegCalib2, calib2, sizeof calib2) == Status::Ok;
  ChipSatDevices::Bme280Calibration chip;
  ChipSatDevices::parseCalibration(calib1, calib2, chip);
  char now[128];
  char inUse[128];
  formatTrim(now, sizeof now, chip);
  formatTrim(inUse, sizeof inUse, ChipSatDevices::calibration);
  LOG_I(Env, "trim") {
    line.field("ok", ok);
    line.field("ready", envSensor.ready());
    line.field("same", ok && strcmp(now, inUse) == 0);
    line.text(" ");
    line.text(now);
  }
}

// The four steps and log lines of radio_test, which are FlightController::configRadio's
static bool setUpRadio()
{
  Status status = radio.begin();
  LOG_I(Radio, "init") {
    line.field("ok", status == Status::Ok);
    line.field("code", radio.lastCode());
  }
  if (status == Status::Ok) {
    status = radio.setCurrentLimit();
  }
  if (status == Status::Ok) {
    status = radio.setOutputPower();
  }
  if (status == Status::Ok) {
    status = radio.applyPaConfig();
  }
  LOG_I(Radio, "pa") {
    line.field("ok", status == Status::Ok);
    line.field("module", kRadioModuleName);
    line.field("code", radio.lastCode());
  }
  return status == Status::Ok;
}

static bool setPower(int8_t dbm)
{
  const bool low = dbm == kLowPowerDbm;
  if (!low) {
    ChipSatSettings::active_.targetDbm = dbm;
  }
  return radio.setLowPower(low) == Status::Ok;
}

static void startPhase(uint8_t index, uint32_t now)
{
  if (index == 0) {
    ++sequence;
    ChipSatLog::setCycle(sequence);
  }
  phaseIndex = index;
  phaseStartMs = now;
  packets = 0;
  nextTxMs = now;
  const Phase &phase = kPhases[index];
  if (phase.kind != Kind::Quiet && radioReady) {
    radioReady = setPower(phase.dbm);
  }
  LOG_I(Cyc, "phase") {
    line.field("name", phase.name);
    line.field("seq", sequence);
    if (phase.kind != Kind::Quiet) {
      line.field("dbm", phase.dbm);
      line.field("radio", radioReady);
    }
    if (phase.kind == Kind::Cycles) {
      line.field("cycles", kCycles);
      line.field("offms", kOffMs);
    } else {
      line.field("ms", phase.ms);
    }
  }
  checkTrim();
}

static void serviceRadio(uint32_t now)
{
  const Phase &phase = kPhases[phaseIndex];
  if (txBusy) {
    const bool done = radio.transmitDone();
    if (!done && now - txStartMs <= txTimeoutMs) {
      return;
    }
    Status status = radio.finishTransmit();
    if (!done) {
      status = Status::Timeout;
    }
    txBusy = false;
    txEndMs = now;
    nextTxMs = phase.kind == Kind::BackToBack ? now : now + kOffMs;
    radioReady = status == Status::Ok;
    LOG_I(Tx, "done") {
      line.field("ok", status == Status::Ok);
      line.field("n", packets);
      line.field("status", ChipSatPlatform::statusName(status));
      line.field("ms", now - txStartMs);
    }
    return;
  }

  const bool more = phase.kind == Kind::Cycles ? packets < kCycles
                  : phase.kind == Kind::BackToBack && now - phaseStartMs < phase.ms;
  const bool over = phase.kind == Kind::Quiet ? now - phaseStartMs >= phase.ms
                  : !more && now - txEndMs >= kOffMs;
  if (over) {
    startPhase((phaseIndex + 1) % kPhaseCount, now);
    return;
  }
  if (!more || static_cast<int32_t>(now - nextTxMs) < 0) {
    return;
  }

  ++packets;
  if (!radioReady) {
    radioReady = setUpRadio() && setPower(phase.dbm);
  }
  ChipSatSensors::SensorData nothing;
  ChipSatTelemetry::encodePacket(nothing, counter++, kChipSatId, false, packet);
  const Status status = radioReady ? radio.startTransmit(reinterpret_cast<const uint8_t *>(&packet), sizeof packet)
                                   : Status::NotReady;
  txDbm = phase.dbm;
  if (status == Status::Ok) {
    txBusy = true;
    txStartMs = chipSystem.nowMs();
    txTimeoutMs = 5 + 5 * radio.timeOnAirMs(sizeof packet);   // FlightController::transmit's
  } else {
    radioReady = false;
    txEndMs = now;
    nextTxMs = now + kOffMs;
  }
  LOG_I(Tx, "start") {
    line.field("ok", status == Status::Ok);
    line.field("n", packets);
    line.field("dbm", txDbm);
    line.field("status", ChipSatPlatform::statusName(status));
  }
}

// One line per conversion. The status register is read before the driver collects the reading, so
// a conversion still running or a chip copying its trim after a reset (bits 3 and 0) shows. P and T
// come from the raw counts through the driver's own maths, so a reading the driver refuses still
// has its values
static void finishConversion(uint32_t now)
{
  const bool txAtEnd = txBusy;
  uint8_t status = 0xFF;
  if (readEnv(kEnvRegStatus, &status, 1) != Status::Ok) {
    ++baroErrors;
  }
  bool ok = false;
  if (started) {
    const Status read = envSensor.read();
    ok = read == Status::Ok;
    if (!ok && read != Status::BadData) {
      ++baroErrors;
    }
  }
  uint8_t raw[kEnvDataLength] = {0};
  if (readEnv(kEnvRegData, raw, sizeof raw) != Status::Ok) {
    ++baroErrors;
  }
  const int32_t adcP = static_cast<int32_t>(raw[0]) << 12 | static_cast<int32_t>(raw[1]) << 4 | raw[2] >> 4;
  const int32_t adcT = static_cast<int32_t>(raw[3]) << 12 | static_cast<int32_t>(raw[4]) << 4 | raw[5] >> 4;
  const int32_t tFine = ChipSatDevices::temperatureFine(ChipSatDevices::calibration, adcT);
  const long centiC = (tFine * 5 + 128) / 256;
  const float pascals = ChipSatDevices::pressure(ChipSatDevices::calibration, adcP, tFine);

  char text[128];
  int n = snprintf(text, sizeof text, "BARO,%lu,%lu,%s,%u,%d,%d,%ld,", static_cast<unsigned long>(baroStartMs),
                   static_cast<unsigned long>(now), kPhases[phaseIndex].name, packets, txAtStart, txAtEnd,
                   txIntoMs);
  if (txAtStart || txAtEnd) {
    n += snprintf(text + n, sizeof text - n, "%d", txDbm);
  }
  n += snprintf(text + n, sizeof text - n, ",%ld,%ld,", static_cast<long>(adcP), static_cast<long>(adcT));
  // a long only holds 2e7 Pa in hundredths, and garbage trim can give anything
  if (pascals > 0.0f && pascals < 2.0e7f) {
    const long centiPa = lroundf(pascals * 100.0f);
    n += snprintf(text + n, sizeof text - n, "%ld.%02ld", centiPa / 100, centiPa % 100);
  }
  snprintf(text + n, sizeof text - n, ",%ld,%u,%d,%u\r\n", centiC, status, ok, baroErrors);
  console.write(text);
}

static void serviceBaro(uint32_t now)
{
  if (measuring) {
    if (now - baroStartMs >= kEnvConversionMs) {
      measuring = false;
      finishConversion(now);
    }
    return;
  }
  if (static_cast<int32_t>(now - nextBaroMs) < 0) {
    return;
  }
  nextBaroMs = now - nextBaroMs > kBaroEveryMs ? now + kBaroEveryMs : nextBaroMs + kBaroEveryMs;
  baroStartMs = now;
  txAtStart = txBusy;
  txIntoMs = txBusy ? static_cast<long>(now - txStartMs) : -1;
  baroErrors = 0;
  const Status status = envSensor.startMeasurement();
  started = status == Status::Ok;
  if (!started && status != Status::NotReady) {
    ++baroErrors;
  }
  measuring = true;
}

static void serviceGauge(uint32_t now)
{
  if (now - gaugeMs < kGaugeEveryMs) {
    return;
  }
  gaugeMs = now;
  if (!fuelGauge.ready()) {
    fuelGauge.restart();
  }
  float volts = 0.0f;
  const Status status = fuelGauge.readVolts(volts);
  LOG_I(Soc, "vcell") {
    line.field("ok", status == Status::Ok);
    line.field("v", volts, 3);
    line.field("tx", txBusy);
  }
}

void setup()
{
  console.begin(kConsoleBaud);
  ChipSatLog::begin(console, chipSystem);
  const ChipSatPlatform::ResetCause cause = chipSystem.readAndClearResetCause();
  chipSystem.startWatchdog(kWatchdogTimeoutMs);

  // Before anything touches the bus, so a part holding it at boot is on record. The IMU is then reset
  // so it sits at its defaults whatever the last image left it doing, and never started
  pinMode(kI2cSdaPin, INPUT);
  pinMode(kI2cSclPin, INPUT);
  const bool sdaHigh = digitalRead(kI2cSdaPin) == HIGH;
  const bool sclHigh = digitalRead(kI2cSclPin) == HIGH;
  pinMode(kImuResetPin, OUTPUT);
  digitalWrite(kImuResetPin, LOW);
  chipSystem.waitMs(10);
  pinMode(kImuResetPin, INPUT);   // R15 pulls it back up

  i2cBus.begin(kI2cSdaPin, kI2cSclPin);
  envSensor.begin();
  fuelGauge.begin();
  radioReady = setUpRadio();

  uint8_t chipId = 0;
  const bool idOk = readEnv(kEnvRegChipId, &chipId, 1) == Status::Ok;
  uint8_t control[4] = {0};   // ctrl_hum, status, ctrl_meas, config
  readEnv(kEnvRegCtrlHum, control, sizeof control);
  char trim[128];
  formatTrim(trim, sizeof trim, ChipSatDevices::calibration);
  char uid[25];
  snprintf(uid, sizeof uid, "%08lx%08lx%08lx", static_cast<unsigned long>(HAL_GetUIDw2()),
           static_cast<unsigned long>(HAL_GetUIDw1()), static_cast<unsigned long>(HAL_GetUIDw0()));

  LOG_BOOT(Boot, "baro") {
    line.field("module", kRadioModuleName);
    line.fieldHex("commit", CHIPSAT_COMMIT, 7);
    line.field("uid", uid);
    line.fieldHex("csr", cause.csr, 8);
    line.field("bor", cause.brownOut);
    line.field("iwdg", cause.independentWatchdog);
    line.field("sda", sdaHigh);
    line.field("scl", sclHigh);
    line.field("radio", radioReady);
    line.field("envready", envSensor.ready());
    line.fieldHex("chipid", idOk ? chipId : 0, 2);
    line.text(" ");
    line.text(trim);
    line.field("osrs", kEnvOversampling);
    line.fieldHex("ctrlhum", control[0], 2);
    line.fieldHex("ctrlmeas", control[2], 2);
    line.fieldHex("config", control[3], 2);
    line.field("mode", "forced");
    line.field("convms", kEnvConversionMs);
    line.field("everyms", kBaroEveryMs);
    line.field("sf", ChipSatSettings::active().spreadingFactor);
    line.field("mhz", kRadioFrequencyMhz, 1);
    line.field("topdbm", kRadioTargetDbm);
    line.field("lowdbm", kLowPowerDbm);
    line.field("bytes", static_cast<unsigned int>(sizeof packet));
    line.field("toams", radio.timeOnAirMs(sizeof packet));
  }
  console.write("BARO,t_start_ms,t_end_ms,phase,cycle,tx_start,tx_end,tx_ms,dbm,adc_p,adc_t,p_pa,t_cc,status,ok,i2c_err\r\n");

  const uint32_t now = chipSystem.nowMs();
  nextBaroMs = now;
  gaugeMs = now;
  startPhase(0, now);
}

void loop()
{
  chipSystem.feedWatchdog();
  uint32_t now = chipSystem.nowMs();
  serviceRadio(now);
  now = chipSystem.nowMs();
  serviceBaro(now);
  serviceGauge(now);
  if (i2cBus.recover(now)) {
    LOG_W(Bus, "clear") { line.field("tx", txBusy); }
  }
  chipSystem.waitMs(1);
}
