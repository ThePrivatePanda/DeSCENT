// Checks a board's parts from the console (help lists the commands): a line a second per part, the
// barometer against the radio, each part asleep or awake for a current profiler, and a verdict per
// part. Packets as CSID 254 from 30 s after boot. No phases, no flash log. Console PB7/PB6 at 115200.
// ./build.sh build --sketch sensor_bench -DCHIPSAT_RADIO_MODULE=1 (LE) or =2 (HP)

#ifndef CHIPSAT_RADIO_MODULE
#define CHIPSAT_RADIO_MODULE 1   // 1 LE, 2 HP, from the module label
#endif

// 254 is no board (255 means unconfigured). It starts at SF7 on the module's lowest PA row
// (constants.h), the receiver is a metre away and it loads a supply under test less. sf and dbm
// change them from the console
#if defined(CHIPSAT_ID) || defined(CHIPSAT_TARGET_DBM) || defined(CHIPSAT_SPREADING_FACTOR)
#error "the bench sets its own id, power and spreading factor"
#endif
#define CHIPSAT_ID 254
#define CHIPSAT_SPREADING_FACTOR 7
#if CHIPSAT_RADIO_MODULE == 2
#define CHIPSAT_TARGET_DBM 14
#else
#define CHIPSAT_TARGET_DBM 10
#endif

#include <ctype.h>
#include <string.h>
#include "../../../V2_6_X_Code/src/platform/arduino/SystemArduino.cpp"
#include "../../../V2_6_X_Code/src/platform/arduino/UartArduino.cpp"
#include "../../../V2_6_X_Code/src/platform/I2cWatch.cpp"
#include "../../../V2_6_X_Code/src/platform/arduino/I2cBusArduino.cpp"
#include "../../../V2_6_X_Code/src/log/Log.cpp"
#include "../../../V2_6_X_Code/src/app/Telemetry.cpp"
// For the radio's active(), which sf and dbm rewrite. begin() is never called, so the image has no
// settings block to rewrite
#include "../../../V2_6_X_Code/src/Settings.cpp"
#include "../../../V2_6_X_Code/src/devices/own/ImuSh2.cpp"
#include "../../../V2_6_X_Code/src/devices/own/GpsMaxM10s.cpp"
#include "../../../V2_6_X_Code/src/devices/own/EnvSensorBme280.cpp"
#include "../../../V2_6_X_Code/src/devices/own/FuelGaugeMax17048.cpp"
// flash and GPS drivers both have a file static called frame, and here they're one file
#define frame flashFrame
#include "../../../V2_6_X_Code/src/devices/own/FlashW25Q.cpp"
#undef frame
#include "../../../V2_6_X_Code/src/devices/own/RadioSubGhz.cpp"
#include "../../../V2_6_X_Code/src/app/SensorWatch.cpp"
#include "../../../V2_6_X_Code/src/app/Health.cpp"

using ChipSatPlatform::Status;
using namespace ChipSatConfig;
using namespace ChipSatConstants;
using namespace ChipSatLog;

ChipSatPlatform::System chipSystem;
ChipSatPlatform::I2cBus i2cBus;
ChipSatPlatform::Uart console(ChipSatPlatform::UartPort::Console);
ChipSatPlatform::Uart gpsPort(ChipSatPlatform::UartPort::Gps);

ChipSatDevices::Imu imu(i2cBus, chipSystem);
ChipSatDevices::Gps gps(gpsPort, chipSystem);
ChipSatDevices::EnvSensor envSensor(i2cBus, chipSystem);
ChipSatDevices::FuelGauge fuelGauge(i2cBus, chipSystem);
ChipSatDevices::Radio radio(chipSystem);
ChipSatDevices::Flash flash(chipSystem);
ChipSatApp::Health health(chipSystem, i2cBus, imu, gps, envSensor, fuelGauge);

constexpr uint32_t kTxOffAtBootMs = 30000;   // the sensors alone first, then the radio as well
constexpr uint32_t kBeatMs = 1000;           // the beat and every part's summary
constexpr uint32_t kImuLineMinMs = kImuReportIntervalMs;   // one line per IMU tick at most
constexpr uint32_t kImuLineMaxMs = 1000;                    // and one a second with nothing new
constexpr uint8_t kScanFirst = 0x08;   // the addresses I2C leaves for parts
constexpr uint8_t kScanLast = 0x77;
constexpr char kTxKey = 'R';
constexpr size_t kCommandMax = 40;   // the app's send box takes as many

// What sleep and wake take, in the order help lists them
enum BenchPart : uint8_t { kGps, kImu, kBaro, kFlash, kRadio, kGauge, kBenchParts };
const char *const kPartWords[kBenchParts] = {"gps", "imu", "baro", "flash", "radio", "gauge"};
const Tag kPartTags[kBenchParts] = {Tag::Gps, Tag::Imu, Tag::Env, Tag::Flash, Tag::Radio, Tag::Soc};
constexpr uint8_t kHealthParts = 1U << kGps | 1U << kImu | 1U << kBaro | 1U << kGauge;

// Readings since boot, the failed ones, and n as the last summary printed it
struct Tally
{
  uint32_t n = 0;
  uint32_t bad = 0;
  uint32_t shown = 0;
  Status last = Status::Ok;

  void add(Status status)
  {
    ++n;
    bad += status != Status::Ok ? 1 : 0;
    last = status;
  }
};

ChipSatSensors::SensorData data;
ChipSatTelemetry::TelemetryPacket packet{};

ChipSatPlatform::ResetCause resetCause;
bool answered[0x80] = {};   // by the scan at boot

bool radioReady = false;
bool radioSetupOk = false;
int16_t radioSetupCode = 0;
bool txOn = false;
bool txDecided = false;   // R pressed or the 30 s passed, the auto switch-on doesn't happen again
bool txBusy = false;
bool txEnded = false;     // a packet has ended since boot
uint32_t txStartMs = 0;   // FlightController's txBeganMs_
uint32_t txEndMs = 0;     // and its lastTxMs_
uint32_t txDeadlineMs = 0;
uint32_t txLastMs = 0;    // the last packet's time on air
uint32_t gapMs = 0;
uint16_t counter = 0;
Tally txTally;

bool detail = false;
bool baroLines = false;
uint8_t asleep = 0;   // a bit per BenchPart put to sleep from the console
uint32_t stop1Ms = 0;   // slept in this loop pass, kept out of loopmaxms

uint32_t imuLines = 0;
uint32_t imuLineMs = 0;
uint32_t imuSeenMs[4] = {0, 0, 0, 0};
uint32_t imuShown[4] = {0, 0, 0, 0};
Tally envTally;
uint32_t envOverlaps = 0;
uint32_t envOverlapsShown = 0;
uint32_t envStartedMs = 0;
bool envMeasuring = false;
uint32_t gpsReads = 0;
uint32_t gpsReadMs = 0;
uint32_t gpsBytes = 0;
uint32_t gpsFrames = 0;
uint32_t gpsFramesShown = 0;
uint32_t gpsBadSums = 0;
uint32_t gpsNotUbx = 0;
uint16_t gpsMostQueued = 0;   // since the last summary
Tally gaugeTally;
uint32_t gaugeReadMs = 0;

// Health, the bus watch and the IMU driver note their events here, as they do in the flight log
uint16_t sensorEvents[kPartGps + 1][kSensorDriverRestart + 1] = {};   // [part][what]
uint16_t busEvents[kPartBusOther + 1][kBusRelease + 1] = {};          // [part][what], part 0 the clears

uint32_t beats = 0;
uint32_t beatMs = 0;
uint32_t loopMaxMs = 0;

char commandLine[kCommandMax + 1];
size_t commandLength = 0;
bool commandTooLong = false;

static void serviceGps()
{
  gps.service();
}

// The console blocks about 5 ms per 64 byte buffer and the GPS port only holds 64 bytes, so it's read
// between lines
static void drainGps()
{
  chipSystem.waitMs(0);
}

static void countEvent(void *, const SystemEvent &event)
{
  if (event.source == kSourceSensor && event.part <= kPartGps && event.what <= kSensorDriverRestart) {
    ++sensorEvents[event.part][event.what];
  } else if (event.source == kSourceBus && event.part <= kPartBusOther && event.what <= kBusRelease) {
    ++busEvents[event.part][event.what];
  }
}

static unsigned int resetsOf(uint8_t part)
{
  return sensorEvents[part][kSensorReset] + sensorEvents[part][kSensorRestart];
}

static unsigned int busTroubleAt(uint8_t part)
{
  const uint16_t *e = busEvents[part];
  return e[kBusHeld] + e[kBusJam] + e[kBusTimeout] + e[kBusQuarantine];
}

static unsigned int busCount(uint8_t what)
{
  unsigned int sum = 0;
  for (uint8_t part = 0; part <= kPartBusOther; ++part) {
    sum += busEvents[part][what];
  }
  return sum;
}

static uint32_t perSecond(uint32_t count, uint32_t spanMs)
{
  return spanMs == 0 ? count : (count * 1000 + spanMs / 2) / spanMs;
}

// gps,imu or none
static const char *asleepWord()
{
  static char word[40];
  size_t at = 0;
  for (uint8_t p = 0; p < kBenchParts; ++p) {
    if ((asleep & 1U << p) == 0) {
      continue;
    }
    if (at > 0) {
      word[at++] = ',';
    }
    for (const char *c = kPartWords[p]; *c != '\0'; ++c) {
      word[at++] = *c;
    }
  }
  word[at] = '\0';
  return at > 0 ? word : "none";
}

// same line as FlightController::logResetCause
static void logResetCause()
{
  resetCause = chipSystem.readAndClearResetCause();

  LOG_BOOT(Rst, "cause") {
    line.fieldHex("csr", resetCause.csr, 8);
    line.field("lpwr", resetCause.lowPower);
    line.field("wwdg", resetCause.windowWatchdog);
    line.field("iwdg", resetCause.independentWatchdog);
    line.field("sft", resetCause.software);
    line.field("bor", resetCause.brownOut);
    line.field("pin", resetCause.pin);
    line.field("obl", resetCause.optionByteLoad);
    line.field("rfilar", resetCause.radioIllegalAccess);
  }
}

// Before any driver talks to the bus, so a part that won't start reads differently from one that
// isn't there. Gives up after three timeouts or held-bus failures in a row
static void scanI2c()
{
  char found[5 * (kScanLast - kScanFirst + 1) + 1];
  size_t at = 0;
  unsigned int count = 0;
  unsigned int noAck = 0;
  unsigned int timeouts = 0;
  unsigned int errors = 0;
  uint8_t timeoutsInRow = 0;
  bool stopped = false;
  static const char kHex[] = "0123456789ABCDEF";

  for (uint8_t address = kScanFirst; address <= kScanLast; ++address) {
    chipSystem.feedWatchdog();
    const Status status = i2cBus.probe(address);
    timeoutsInRow = status == Status::Timeout || status == Status::BusError ? timeoutsInRow + 1 : 0;
    if (status == Status::Ok) {
      answered[address] = true;
      if (count > 0) {
        found[at++] = ',';
      }
      found[at++] = '0';
      found[at++] = 'x';
      found[at++] = kHex[address >> 4];
      found[at++] = kHex[address & 0x0F];
      ++count;
    } else if (status == Status::NoAck) {
      ++noAck;
    } else if (status == Status::Timeout) {
      ++timeouts;
    } else {
      ++errors;
    }
    if (timeoutsInRow >= kI2cStuckTransfers) {
      stopped = true;
      break;
    }
  }
  found[at] = '\0';

  LOG_BOOT(Boot, "scan") {
    line.field("found", count > 0 ? found : "none");
    line.field("n", count);
    line.field("noack", noAck);
    line.field("timeouts", timeouts);
    line.field("errors", errors);
    line.field("stopped", stopped);
  }
}

// FlightController::configRadio, the same steps and lines
static bool configRadio()
{
  LOG_I(Radio, "start");
  Status status = radio.begin();
  LOG_D(Radio, "ldro") { line.field("code", radio.ldroCode()); }
  if (status != Status::Ok) {
    LOG_E(Radio, "failed") {
      line.field("reason", "radiobegin");
      line.field("code", radio.lastCode());
    }
    return false;
  }
  LOG_I(Radio, "init") {
    line.field("ok", true);
    line.field("code", radio.lastCode());
  }

  status = radio.setCurrentLimit();
  if (status != Status::Ok) {
    LOG_E(Radio, "failed") {
      line.field("reason", "radioocp");
      line.field("code", radio.lastCode());
    }
    return false;
  }
  status = radio.setOutputPower();
  if (status != Status::Ok) {
    LOG_E(Radio, "failed") {
      line.field("reason", "radiopower");
      line.field("code", radio.lastCode());
    }
    return false;
  }
  LOG_I(Radio, "power") { line.field("ok", true); }

  status = radio.applyPaConfig();
  if (status != Status::Ok) {
    LOG_E(Radio, "failed") {
      line.field("reason", "radiopa");
      line.field("code", radio.lastCode());
    }
    return false;
  }
  LOG_I(Radio, "pa") {
    line.field("ok", true);
    const ChipSatSettings::Settings& s = ChipSatSettings::active();
    const PaSettings pa = s.module == ChipSatSettings::kModuleHp ? paSettingsHighPower(s.targetDbm)
                                                                 : paSettingsLowPower(s.targetDbm);
    line.field("module", s.module == ChipSatSettings::kModuleHp ? "hp" : "le");
    line.field("want", s.targetDbm);
    line.field("dbm", pa.txParamsDbm);
    line.field("code", radio.lastCode());
  }
  LOG_I(Radio, "ocp") { line.field("ma", radio.currentLimitMa(), 2); }
  return true;
}

static void setUpRadio()
{
  radioReady = configRadio();
  radioSetupOk = radioReady;
  radioSetupCode = radio.lastCode();
}

static void setTx(bool on, const char *why)
{
  txOn = on;
  if (on) {
    asleep &= ~(1U << kRadio);
  }
  LOG_I(Radio, "tx") {
    line.field("on", on);
    line.field("why", why);
  }
}

// Health isn't run while a part it watches is asleep on purpose, it would reset it. After that, or a
// Stop1, a pass with expect(false) starts its limits and the IMU's grace again
static void restartHealth()
{
  health.expect(false);
  health.service(false);
  health.expect(true);
}

static uint8_t imuValidBits(const ChipSatSensors::IMUData &d)
{
  return (d.linearAccelerationValid ? 1U : 0U) | (d.gyroscopeValid ? 2U : 0U) |
         (d.magnetometerValid ? 4U : 0U) | (d.orientationValid ? 8U : 0U);
}

// detail on: at most every 50 ms, and once a second with nothing new so a frozen IMU still shows. A
// report that stops keeps its flag, new= and ev= are what show it
static void imuLine(uint32_t now)
{
  const ChipSatSensors::IMUData &d = imu.data();
  const uint32_t updated[4] = {d.linearAccelerationUpdatedMs, d.gyroscopeUpdatedMs, d.magnetometerUpdatedMs,
                               d.orientationUpdatedMs};
  uint8_t fresh = 0;
  for (uint8_t i = 0; i < 4; ++i) {
    if (updated[i] != imuSeenMs[i]) {
      fresh |= static_cast<uint8_t>(1U << i);
    }
  }
  const uint32_t sinceMs = now - imuLineMs;
  if (sinceMs < kImuLineMinMs || (fresh == 0 && sinceMs < kImuLineMaxMs)) {
    return;
  }
  imuLineMs = now;
  for (uint8_t i = 0; i < 4; ++i) {
    imuSeenMs[i] = updated[i];
  }
  ++imuLines;

  LOG_I(Imu, "reading") {
    line.field("n", imuLines);
    line.field("ok", imu.ready());
    line.fieldBits("valid", imuValidBits(d), 4);
    line.fieldBits("new", fresh, 4);
    line.field("ax", d.linearAccelerationMps2.x, 3);
    line.field("ay", d.linearAccelerationMps2.y, 3);
    line.field("az", d.linearAccelerationMps2.z, 3);
    line.field("gx", d.gyroscopeRadPerSec.x, 4);
    line.field("gy", d.gyroscopeRadPerSec.y, 4);
    line.field("gz", d.gyroscopeRadPerSec.z, 4);
    line.field("mx", d.magnetometerMicroTesla.x, 2);
    line.field("my", d.magnetometerMicroTesla.y, 2);
    line.field("mz", d.magnetometerMicroTesla.z, 2);
    line.field("qi", d.orientation.i, 5);
    line.field("qj", d.orientation.j, 5);
    line.field("qk", d.orientation.k, 5);
    line.field("qr", d.orientation.real, 5);
    line.fieldList("ev", imu.eventCounts(), 4);
  }
  drainGps();
}

// overlap is FlightController::followPhase's rule, the one that keeps a reading from the phase. The
// adc values are read again from 0xF7, the chip holds them until the next conversion
static void envRead()
{
  const Status status = envSensor.read();
  const uint32_t now = chipSystem.nowMs();
  const ChipSatSensors::EnvironmentalData &d = envSensor.data();
  const bool readBeforeTx = now - d.updatedMs > now - txStartMs;
  const bool startedAfterTx = !txBusy && now - envStartedMs <= now - txEndMs;
  const bool overlap = !(readBeforeTx || startedAfterTx);
  envTally.add(status);
  if (overlap && status == Status::Ok) {
    ++envOverlaps;
  }
  if (!detail && !baroLines) {
    return;
  }

  uint8_t raw[kEnvDataLength] = {0};
  const uint8_t reg = kEnvRegData;
  const bool rawOk = i2cBus.writeThenRead(kEnvAddress, &reg, 1, raw, sizeof raw) == Status::Ok;
  const long adcP = static_cast<long>(raw[0]) << 12 | static_cast<long>(raw[1]) << 4 | raw[2] >> 4;
  const long adcT = static_cast<long>(raw[3]) << 12 | static_cast<long>(raw[4]) << 4 | raw[5] >> 4;
  const long adcH = static_cast<long>(raw[6]) << 8 | raw[7];

  LOG_I(Env, "reading") {
    line.field("n", envTally.n);
    line.field("ok", status == Status::Ok);
    line.field("status", ChipSatPlatform::statusName(status));
    line.field("valid", d.valid);
    if (rawOk) {
      line.field("adcp", adcP);
      line.field("adct", adcT);
      line.field("adch", adcH);
    } else {
      line.field("adc", "none");
    }
    line.field("phpa", d.pressurePa / 100.0f, 2);
    line.field("temp", d.temperatureC, 2);
    line.field("rh", d.humidityPercent, 2);
    line.field("altm", d.altitudeM, 2);
    line.field("overlap", overlap);
    line.field("tx", txBusy);
    // Both from the conversion's start: after the last packet ended, and after the one on air now
    // began. Negative is before it
    if (txEnded) {
      line.field("sincetxms", static_cast<long>(envStartedMs - txEndMs));
    }
    if (txBusy) {
      line.field("intxms", static_cast<long>(envStartedMs - txStartMs));
    }
  }
  drainGps();
}

// The barometer as the flight loop paces it: a forced measurement every 200 ms, collected once the
// conversion is over. A start that fails still goes to read(), so every try counts. Asleep, no new
// conversion starts and the chip stays asleep after the last one (forced mode)
static void sampleEnv(uint32_t now)
{
  if (!envMeasuring) {
    if ((asleep & 1U << kBaro) == 0 && now - envStartedMs >= kEnvIntervalMs) {
      envStartedMs = now;
      if (envSensor.startMeasurement() == Status::Ok) {
        envMeasuring = true;
      } else {
        envRead();
      }
    }
  } else if (now - envStartedMs >= kEnvConversionMs) {
    envMeasuring = false;
    envRead();   // the conversion is over, so this doesn't wait
  }
}

static void sampleGps(uint32_t now)
{
  if (now - gpsReadMs < kGpsIntervalMs) {
    return;
  }
  gpsReadMs = now;
  // read() clears the driver's counters, so they are taken first
  const uint16_t bytes = ChipSatDevices::bytesIn;
  const uint16_t frames = ChipSatDevices::framesIn;
  const uint16_t bad = ChipSatDevices::badSums;
  const uint16_t notUbxBytes = ChipSatDevices::notUbx;
  const uint16_t queued = ChipSatDevices::mostQueued;
  const Status status = gps.read();
  const ChipSatSensors::GPSData &d = gps.data();
  ++gpsReads;
  gpsBytes += bytes;
  gpsFrames += frames;
  gpsBadSums += bad;
  gpsNotUbx += notUbxBytes;
  if (queued > gpsMostQueued) {
    gpsMostQueued = queued;
  }
  if (!detail) {
    return;
  }

  LOG_I(Gps, "reading") {
    line.field("n", gpsReads);
    line.field("ok", status == Status::Ok);
    line.field("status", ChipSatPlatform::statusName(status));
    line.field("valid", d.valid);
    line.field("fix", gps.fixType());
    line.field("sats", gps.satellites());
    line.field("utc", gps.utcValid());
    line.fieldFixed("lat", d.latitudeE7, 7);
    line.fieldFixed("lon", d.longitudeE7, 7);
    line.field("altmm", static_cast<long>(d.altitudeMSLmm));
    line.field("bytes", bytes);
    line.field("frames", frames);
    line.field("bad", bad);
    line.field("notubx", notUbxBytes);
    line.field("queued", queued);
  }
  drainGps();
}

static void sampleGauge(uint32_t now)
{
  if (now - gaugeReadMs < kGaugeIntervalMs) {
    return;
  }
  gaugeReadMs = now;
  const Status status = fuelGauge.read();
  const ChipSatSensors::StateOfChargeData &d = fuelGauge.data();
  gaugeTally.add(status);
  if (!detail) {
    return;
  }

  LOG_I(Soc, "reading") {
    line.field("n", gaugeTally.n);
    line.field("ok", status == Status::Ok);
    line.field("status", ChipSatPlatform::statusName(status));
    line.field("valid", d.valid);
    line.field("pct", d.cellPercentage, 2);
    line.field("v", d.cellVoltage, 3);
    line.field("raw", fuelGauge.rawPercent(), 2);
  }
  drainGps();
}

static void finishPacket(Status status);

// Bit 7 (all fresh) is never set, the bench has no staleness rule
static void startPacket()
{
  if (!radioReady) {
    setUpRadio();
    if (!radioReady) {
      txTally.add(Status::NotReady);
      txEndMs = chipSystem.nowMs();
      LOG_E(Tx, "done") {
        line.field("ok", false);
        line.field("ctr", static_cast<unsigned int>(counter));
        line.field("status", "radio");
        line.field("code", radio.lastCode());
        line.field("ms", 0U);
      }
      return;
    }
  }
  data.imu = imu.data();
  data.gps = gps.data();
  data.stateOfCharge = fuelGauge.data();
  data.environmental = envSensor.data();
  ChipSatTelemetry::encodePacket(data, counter, ChipSatSettings::active().csid, false, packet);
  if (detail) {
    LOG_PACKET(reinterpret_cast<const uint8_t *>(&packet), sizeof(packet));
    drainGps();
  }

  txStartMs = chipSystem.nowMs();
  const Status status = radio.startTransmit(reinterpret_cast<const uint8_t *>(&packet), sizeof(packet));
  if (status != Status::Ok) {
    finishPacket(status);
    return;
  }
  // SetTx has no timeout of its own (RadioSubGhz.cpp). 100 ms over time on air for the TCXO start
  // and the ramp, as in FlightController::transmit
  txDeadlineMs = radio.timeOnAirMs(sizeof(packet)) + 100;
  txBusy = true;
}

static void finishPacket(Status status)
{
  txBusy = false;
  txEnded = true;
  txEndMs = chipSystem.nowMs();
  txLastMs = txEndMs - txStartMs;
  txTally.add(status);
  if (status == Status::Ok) {
    radio.sleep();   // as FlightController::transmit does after every packet, the HAL wakes it for the next
    if (detail) {
      LOG_I(Tx, "done") {
        line.field("ok", true);
        line.field("ctr", static_cast<unsigned int>(counter));
        line.field("code", radio.lastCode());
        line.field("ms", txLastMs);
      }
    }
  } else {
    radioReady = false;   // set the radio up again before the next packet
    LOG_E(Tx, "done") {
      line.field("ok", false);
      line.field("ctr", static_cast<unsigned int>(counter));
      line.field("status", ChipSatPlatform::statusName(status));
      line.field("code", radio.lastCode());
      line.field("ms", txLastMs);
    }
  }
  ++counter;
  drainGps();
}

static void endPacketIfDone(uint32_t now)
{
  if (radio.transmitDone()) {
    finishPacket(radio.finishTransmit());
  } else if (now - txStartMs > txDeadlineMs) {
    radio.finishTransmit();
    finishPacket(Status::Timeout);
  }
}

// Sensors keep being read while a packet is on air. gap counts from the end of one to the next
static void serviceRadio(uint32_t now)
{
  if (txBusy) {
    endPacketIfDone(now);
  } else if (txOn && now - txEndMs >= gapMs) {
    startPacket();
  }
}

// Stop1, a new spreading factor or power and the radio's sleep would each cut a packet short
static void finishOnAir()
{
  while (txBusy) {
    chipSystem.waitMs(1);
    imu.service();
    endPacketIfDone(chipSystem.nowMs());
  }
}

static void imuSummary(uint32_t spanMs)
{
  const ChipSatSensors::IMUData &d = imu.data();
  const uint32_t *events = imu.eventCounts();
  uint32_t hz[4];
  uint32_t total = 0;
  for (uint8_t i = 0; i < 4; ++i) {
    hz[i] = perSecond(events[i] - imuShown[i], spanMs);
    imuShown[i] = events[i];
    total += events[i];
  }
  LOG_I(Imu, "bench") {
    line.field("n", total);
    line.field("ok", imu.ready());
    line.fieldBits("valid", imuValidBits(d), 4);
    line.fieldList("hz", hz, 4);
    line.field("ax", d.linearAccelerationMps2.x, 3);
    line.field("ay", d.linearAccelerationMps2.y, 3);
    line.field("az", d.linearAccelerationMps2.z, 3);
    line.field("gx", d.gyroscopeRadPerSec.x, 4);
    line.field("gy", d.gyroscopeRadPerSec.y, 4);
    line.field("gz", d.gyroscopeRadPerSec.z, 4);
    line.field("mx", d.magnetometerMicroTesla.x, 2);
    line.field("my", d.magnetometerMicroTesla.y, 2);
    line.field("mz", d.magnetometerMicroTesla.z, 2);
    line.field("qi", d.orientation.i, 5);
    line.field("qj", d.orientation.j, 5);
    line.field("qk", d.orientation.k, 5);
    line.field("qr", d.orientation.real, 5);
    line.field("wentbad", static_cast<unsigned int>(sensorEvents[kPartImu][kSensorRetry]));
    line.field("resets", resetsOf(kPartImu));
    line.field("asleep", imu.sleeping());
  }
  drainGps();
}

static void envSummary(uint32_t spanMs)
{
  const ChipSatSensors::EnvironmentalData &d = envSensor.data();
  const uint32_t hz = perSecond(envTally.n - envTally.shown, spanMs);
  const uint32_t overlaps = envOverlaps - envOverlapsShown;
  envTally.shown = envTally.n;
  envOverlapsShown = envOverlaps;
  LOG_I(Env, "bench") {
    line.field("n", envTally.n);
    line.field("ok", envTally.last == Status::Ok);
    line.field("status", ChipSatPlatform::statusName(envTally.last));
    line.field("valid", d.valid);
    line.field("phpa", d.pressurePa / 100.0f, 2);
    line.field("temp", d.temperatureC, 2);
    line.field("rh", d.humidityPercent, 2);
    line.field("altm", d.altitudeM, 2);
    line.field("hz", hz);
    line.field("overlap", overlaps);   // good readings this second that overlapped a packet
    line.field("bad", envTally.bad);
    line.field("resets", resetsOf(kPartEnv));
    line.field("asleep", (asleep & 1U << kBaro) != 0);
  }
  drainGps();
}

static void gpsSummary(uint32_t spanMs)
{
  const ChipSatSensors::GPSData &d = gps.data();
  const uint32_t hz = perSecond(gpsFrames - gpsFramesShown, spanMs);
  const uint16_t queued = gpsMostQueued;
  gpsFramesShown = gpsFrames;
  gpsMostQueued = 0;
  LOG_I(Gps, "bench") {
    line.field("n", gpsFrames);
    line.field("ok", d.valid);
    line.field("valid", d.valid);
    line.field("fix", gps.fixType());
    line.field("sats", gps.satellites());
    line.field("utc", gps.utcValid());
    line.fieldFixed("lat", d.latitudeE7, 7);
    line.fieldFixed("lon", d.longitudeE7, 7);
    line.field("altmm", static_cast<long>(d.altitudeMSLmm));
    line.field("hz", hz);
    line.field("bytes", gpsBytes);
    line.field("badsums", gpsBadSums);
    line.field("notubx", gpsNotUbx);
    line.field("queued", queued);
    line.field("resets", resetsOf(kPartGps));
    line.field("asleep", (asleep & 1U << kGps) != 0);
  }
  drainGps();
}

static void gaugeSummary(uint32_t spanMs)
{
  const ChipSatSensors::StateOfChargeData &d = fuelGauge.data();
  const uint32_t hz = perSecond(gaugeTally.n - gaugeTally.shown, spanMs);
  gaugeTally.shown = gaugeTally.n;
  LOG_I(Soc, "bench") {
    line.field("n", gaugeTally.n);
    line.field("ok", gaugeTally.last == Status::Ok);
    line.field("status", ChipSatPlatform::statusName(gaugeTally.last));
    line.field("valid", d.valid);
    line.field("pct", d.cellPercentage, 2);
    line.field("v", d.cellVoltage, 3);
    line.field("hz", hz);
    line.field("bad", gaugeTally.bad);
    line.field("resets", resetsOf(kPartGauge));
    line.field("asleep", (asleep & 1U << kGauge) != 0);
  }
  drainGps();
}

static void txSummary(uint32_t spanMs)
{
  const uint32_t hz = perSecond(txTally.n - txTally.shown, spanMs);
  txTally.shown = txTally.n;
  LOG_I(Tx, "bench") {
    line.field("n", txTally.n);
    line.field("ok", txTally.last == Status::Ok);
    line.field("on", txOn);
    line.field("sf", ChipSatSettings::active().spreadingFactor);
    line.field("dbm", ChipSatSettings::active().targetDbm);
    line.field("gapms", gapMs);
    line.field("hz", hz);
    line.field("lastms", txLastMs);
    line.field("bad", txTally.bad);
  }
  drainGps();
}

static void beat(uint32_t now)
{
  const uint32_t spanMs = now - beatMs;
  if (spanMs < kBeatMs) {
    return;
  }
  beatMs = now;
  ++beats;
  ChipSatLog::setCycle(beats);
  LOG_I(Cyc, "beat") {
    line.field("n", beats);
    line.field("txon", txOn);
    line.field("loopmaxms", loopMaxMs);
    line.field("sent", txTally.n - txTally.bad);
    line.field("txbad", txTally.bad);
    line.field("asleep", asleepWord());
  }
  loopMaxMs = 0;
  drainGps();
  imuSummary(spanMs);
  envSummary(spanMs);
  gpsSummary(spanMs);
  gaugeSummary(spanMs);
  txSummary(spanMs);
}

static char checkLevel(bool dead, const char *why)
{
  return dead ? 'E' : why != nullptr ? 'W' : 'I';
}

static void verdict(Line &line, bool dead, const char *why)
{
  line.field("verdict", dead ? "dead" : why != nullptr ? "flaky" : "ok");
  if (why != nullptr) {
    line.field("why", why);
  }
}

// A plain verdict per part from what the bench can see: the scan at boot, the ID registers read now,
// the drivers' own state, and what Health, the bus watch and the IMU driver have noted since boot
static void check()
{
  const uint32_t now = chipSystem.nowMs();

  // A power-on seems to set BOR as well on this family (not checked in RM0461), so only the
  // watchdogs, a low-power reset and an illegal radio access count against the board
  const char *resetWhy = resetCause.independentWatchdog ? "iwdg"
                       : resetCause.windowWatchdog ? "wwdg"
                       : resetCause.lowPower ? "lowpower"
                       : resetCause.radioIllegalAccess ? "radioaccess" : nullptr;
  {
    Line line{checkLevel(false, resetWhy), Tag::Rst, "check"};
    verdict(line, false, resetWhy);
    line.fieldHex("csr", resetCause.csr, 8);
  }

  const unsigned int held = busCount(kBusHeld);
  const unsigned int jams = busCount(kBusJam);
  const unsigned int timeouts = busCount(kBusTimeout) + busCount(kBusFault);
  const unsigned int clears = busCount(kBusClear);
  const bool faulted = i2cBus.faulted(now);
  const char *busWhy = faulted ? "faulted" : held > 0 ? "held" : jams > 0 ? "jams"
                     : timeouts > 0 ? "timeouts" : clears > 0 ? "cleared" : nullptr;
  {
    Line line{checkLevel(false, busWhy), Tag::Bus, "check"};
    verdict(line, false, busWhy);
    line.field("held", held);
    line.field("jams", jams);
    line.field("timeouts", timeouts);
    line.field("clears", clears);
    line.field("quarantines", busCount(kBusQuarantine));
    line.field("faulted", faulted);
  }
  drainGps();

  const uint16_t *imuEvents = sensorEvents[kPartImu];
  const bool imuFound = answered[kImuAddress];
  const bool imuDead = !imu.ready();
  const char *imuWhy = imuDead ? (imuFound ? "notready" : "noscan")
                     : resetsOf(kPartImu) + imuEvents[kSensorPinReset] > 0 ? "resets"
                     : imuEvents[kSensorRetry] > 0 ? "wentbad"
                     : !ChipSatDevices::productIdSeen ? "noproductid"
                     : busTroubleAt(kPartImu) > 0 ? "bus"
                     : health.imuWatch().rung() != ChipSatApp::Rung::Ok ? "watch" : nullptr;
  {
    Line line{checkLevel(imuDead, imuWhy), Tag::Imu, "check"};
    verdict(line, imuDead, imuWhy);
    line.field("scan", imuFound);
    line.field("ready", imu.ready());
    if (ChipSatDevices::productIdSeen) {
      line.field("part", ChipSatDevices::u32(&ChipSatDevices::productId[4]));
      line.field("ver", static_cast<unsigned int>(ChipSatDevices::productId[2]));
    }
    line.field("resets", resetsOf(kPartImu));
    line.field("pinresets", static_cast<unsigned int>(imuEvents[kSensorPinReset]));
    line.field("restarts", static_cast<unsigned int>(imuEvents[kSensorDriverRestart]));
    line.field("wentbad", static_cast<unsigned int>(imuEvents[kSensorRetry]));
    line.field("bus", busTroubleAt(kPartImu));
    line.fieldList("ev", imu.eventCounts(), 4);
    line.field("asleep", imu.sleeping());
  }
  drainGps();

  uint8_t chipId = 0;
  const Status idStatus = i2cBus.writeThenRead(kEnvAddress, &kEnvRegChipId, 1, &chipId, 1);
  const bool envFound = answered[kEnvAddress];
  const bool envDead = idStatus != Status::Ok || chipId != kEnvChipIdValue || !envSensor.ready();
  const char *envWhy = idStatus != Status::Ok ? (envFound ? "noanswer" : "noscan")
                     : chipId != kEnvChipIdValue ? "badid"
                     : !envSensor.ready() ? "notready"
                     : resetsOf(kPartEnv) > 0 ? "resets"
                     : sensorEvents[kPartEnv][kSensorRetry] > 0 ? "wentbad"
                     : envTally.bad > 0 ? "badreads"
                     : busTroubleAt(kPartEnv) > 0 ? "bus" : nullptr;
  {
    Line line{checkLevel(envDead, envWhy), Tag::Env, "check"};
    verdict(line, envDead, envWhy);
    line.field("scan", envFound);
    line.fieldHex("id", chipId, 2);
    line.field("ready", envSensor.ready());
    line.field("reads", envTally.n);
    line.field("bad", envTally.bad);
    line.field("resets", resetsOf(kPartEnv));
    line.field("bus", busTroubleAt(kPartEnv));
    line.field("asleep", (asleep & 1U << kBaro) != 0);
  }
  drainGps();

  uint8_t versionBytes[2] = {0, 0};
  const Status versionStatus = i2cBus.writeThenRead(kGaugeAddress, &kGaugeRegVersion, 1, versionBytes, 2);
  const uint16_t version = static_cast<uint16_t>(versionBytes[0] << 8 | versionBytes[1]);
  const bool gaugeFound = answered[kGaugeAddress];
  const bool versionRight = (version & kGaugeVersionMask) == kGaugeVersionValue;
  const bool gaugeDead = versionStatus != Status::Ok || !versionRight || !fuelGauge.ready();
  const char *gaugeWhy = versionStatus != Status::Ok ? (gaugeFound ? "noanswer" : "noscan")
                       : !versionRight ? "badversion"
                       : !fuelGauge.ready() ? "notready"
                       : resetsOf(kPartGauge) > 0 ? "resets"
                       : sensorEvents[kPartGauge][kSensorRetry] > 0 ? "wentbad"
                       : gaugeTally.bad > 0 ? "badreads"
                       : busTroubleAt(kPartGauge) > 0 ? "bus" : nullptr;
  {
    Line line{checkLevel(gaugeDead, gaugeWhy), Tag::Soc, "check"};
    verdict(line, gaugeDead, gaugeWhy);
    line.field("scan", gaugeFound);
    line.fieldHex("ver", version, 4);
    line.field("ready", fuelGauge.ready());
    line.field("reads", gaugeTally.n);
    line.field("bad", gaugeTally.bad);
    line.field("resets", resetsOf(kPartGauge));
    line.field("bus", busTroubleAt(kPartGauge));
    line.field("asleep", (asleep & 1U << kGauge) != 0);
  }
  drainGps();

  // the driver's counters since its last read() count as well. No PVT yet isn't held against it:
  // at boot the first one can still be on its way
  const uint32_t frames = gpsFrames + ChipSatDevices::framesIn;
  const uint32_t badSums = gpsBadSums + ChipSatDevices::badSums;
  const bool gpsDead = !gps.byteSeen();
  const char *gpsWhy = gpsDead ? "nobytes"
                     : !gps.ready() ? "notconfigured"
                     : resetsOf(kPartGps) > 0 ? "resets"
                     : sensorEvents[kPartGps][kSensorRetry] > 0 ? "wentbad"
                     : badSums > 0 ? "badsums" : nullptr;
  {
    Line line{checkLevel(gpsDead, gpsWhy), Tag::Gps, "check"};
    verdict(line, gpsDead, gpsWhy);
    line.field("bytes", gpsBytes + ChipSatDevices::bytesIn);
    line.field("frames", frames);
    line.field("badsums", badSums);
    line.field("pvt", gps.pvtSeen());
    line.field("fix", gps.fixType());
    line.field("ready", gps.ready());
    line.field("resets", resetsOf(kPartGps));
    line.field("asleep", (asleep & 1U << kGps) != 0);
  }
  drainGps();

  // Powered down the chip only answers the wake, so its JEDEC id is the one begin() read
  const bool flashAsleep = (asleep & 1U << kFlash) != 0;
  uint8_t id[3] = {0, 0, 0};
  Status flashStatus = Status::Ok;
  if (!flashAsleep) {
    flashStatus = ChipSatDevices::flashFrame(&kFlashCmdJedecId, 1, nullptr, id, 3);
  }
  const uint32_t jedec = static_cast<uint32_t>(id[0]) << 16 | static_cast<uint32_t>(id[1]) << 8 | id[2];
  const bool idRight = id[0] == kFlashManufacturerId && id[1] == kFlashMemoryType && id[2] == kFlashCapacity;
  const bool flashDead = !flash.ready() || (!flashAsleep && (flashStatus != Status::Ok || !idRight));
  // MISO has a pull-up, all FF is nothing answering
  const char *flashWhy = !flashAsleep && flashStatus != Status::Ok ? "spi"
                       : !flashAsleep && jedec == 0xFFFFFF ? "noanswer"
                       : !flashAsleep && !idRight ? "badid"
                       : !flash.ready() ? "notready" : nullptr;
  {
    Line line{checkLevel(flashDead, flashWhy), Tag::Flash, "check"};
    verdict(line, flashDead, flashWhy);
    if (!flashAsleep) {
      line.fieldHex("id", jedec, 6);
    }
    line.field("ready", flash.ready());
    line.field("asleep", flashAsleep);
  }
  drainGps();

  const bool radioDead = !radioSetupOk;
  const char *radioWhy = radioDead ? "setup" : txTally.bad > 0 ? "txfailed" : nullptr;
  {
    Line line{checkLevel(radioDead, radioWhy), Tag::Radio, "check"};
    verdict(line, radioDead, radioWhy);
    line.field("code", radioSetupCode);
    line.field("sf", ChipSatSettings::active().spreadingFactor);
    line.field("dbm", ChipSatSettings::active().targetDbm);
    line.field("sent", txTally.n - txTally.bad);
    line.field("bad", txTally.bad);
    line.field("asleep", (asleep & 1U << kRadio) != 0);
  }
  drainGps();
}

static void help()
{
  static const char *const kHelp[] = {
    "help           this list",
    "check          each part ok, flaky or dead, and why",
    "detail on|off  a line per reading as well as each part's line a second",
    "baro on|off    a line per barometer reading: raw adc, values, overlap with a packet",
    "tx on|off      packets on or off, R alone does the same",
    "sf 7-12        spreading factor",
#if CHIPSAT_RADIO_MODULE == 2
    "dbm 14|17|20|22  power, the HP module's rows",
#else
    "dbm 10|14|15   power, the LE module's rows",
#endif
    "gap MS         ms from the end of one packet to the start of the next, 0 back to back",
    "sleep PART     gps standby, imu sleep, baro no conversions, flash power-down, radio sleep and tx off, gauge hibernate",
    "wake PART      that part back up",
    "led on|off     the LED on PA9",
    "stop1 S        the MCU in Stop1 for S seconds, 1-3600, the parts left as they are",
  };
  for (const char *text : kHelp) {
    console.write(text);
    console.write("\r\n");
    drainGps();
  }
}

static void refuse(const char *reason)
{
  LOG_W(Cyc, "cmd") {
    line.field("ok", false);
    line.field("reason", reason);
  }
}

static bool number(const char *text, uint32_t &value)
{
  if (*text == '\0' || strlen(text) > 9) {
    return false;
  }
  value = 0;
  for (; *text != '\0'; ++text) {
    if (!isdigit(static_cast<unsigned char>(*text))) {
      return false;
    }
    value = value * 10 + static_cast<uint32_t>(*text - '0');
  }
  return true;
}

static void radioSetLine()
{
  LOG_I(Radio, "set") {
    line.field("ok", radioReady);
    line.field("sf", ChipSatSettings::active().spreadingFactor);
    line.field("dbm", ChipSatSettings::active().targetDbm);
    line.field("gapms", gapMs);
    line.field("toams", radio.timeOnAirMs(sizeof(packet)));
  }
}

// The power is checked by the flight software's own rule (Settings.cpp usable), the spreading factor
// is kept to 7-12
static void setRadio(uint32_t sf, uint32_t dbm)
{
  if (sf < 7 || sf > 12) {
    refuse("range");
    return;
  }
  ChipSatSettings::Settings wanted = ChipSatSettings::active();
  wanted.spreadingFactor = static_cast<uint8_t>(sf);
  wanted.targetDbm = static_cast<int8_t>(dbm > 22 ? 0 : dbm);
  const char *whyNot = nullptr;
  if (!ChipSatSettings::usable(wanted, &whyNot)) {
    refuse("notarow");
    return;
  }
  finishOnAir();
  ChipSatSettings::active_ = wanted;
  setUpRadio();
  asleep &= ~(1U << kRadio);
  radioSetLine();
}

// MAX17048 HIBRT, 0x0A (DS 19-6171 Rev 2 Table 2, POR 0x8030). 0xFFFF hibernates it now and 0x0000
// never, what Adafruit_MAX1704X's hibernate() and wake() write. The POR value hibernates it after
// 6 min of a steady cell, so on a bench supply it may be hibernating already; woken here it stays
// awake until the gauge loses power. Read back after the write
static Status hibernateGauge(bool on, uint16_t &readBack)
{
  const uint8_t value = on ? 0xFF : 0x00;
  const uint8_t tx[3] = {0x0A, value, value};
  Status status = i2cBus.write(kGaugeAddress, tx, sizeof tx);
  uint8_t rx[2] = {0, 0};
  if (status == Status::Ok) {
    status = i2cBus.writeThenRead(kGaugeAddress, tx, 1, rx, sizeof rx);
  }
  readBack = static_cast<uint16_t>(rx[0] << 8 | rx[1]);
  return status;
}

static void sleepOrWake(uint8_t part, bool sleep)
{
  const bool healthWasOff = (asleep & kHealthParts) != 0;
  Status status = Status::Ok;
  uint16_t hibrt = 0;
  switch (part) {
    case kGps:
      if (sleep) {
        gps.standby();
      } else {
        status = gps.wake();
      }
      break;
    case kImu:
      status = sleep ? imu.sleep() : imu.wake();
      break;
    case kBaro:
      break;   // sampleEnv stops starting conversions
    case kFlash:
      status = sleep ? flash.pause() : flash.resume();
      break;
    case kRadio:
      if (sleep) {
        txDecided = true;
        if (txOn) {
          setTx(false, "sleep");
        }
        finishOnAir();
        status = radio.sleep();
      } else {
        // Radio.h has no standby of its own. SetStandby as begin and finishTransmit send it, the
        // HAL waking the radio first
        const uint8_t standby = kRadioStandbyRc;
        ChipSatDevices::command(status, "standby", RADIO_SET_STANDBY, &standby, 1);
      }
      break;
    case kGauge:
      status = hibernateGauge(sleep, hibrt);
      break;
  }
  if (sleep && status == Status::Ok) {
    asleep |= static_cast<uint8_t>(1U << part);
  } else if (!sleep) {
    asleep &= static_cast<uint8_t>(~(1U << part));
  }
  if (healthWasOff && (asleep & kHealthParts) == 0) {
    restartHealth();
  }

  Line line{status == Status::Ok ? 'I' : 'W', kPartTags[part], sleep ? "asleep" : "awake"};
  line.field("ok", status == Status::Ok);
  line.field("status", ChipSatPlatform::statusName(status));
  if (part == kGauge) {
    line.fieldHex("hibrt", hibrt, 4);
  }
}

// Stop1 in kSleepMaxMs pieces as FlightController::restUntilDue sleeps, sleepFor feeding the watchdog
// before each, set to the parked kParkedWatchdogMs for it. Nothing is read meanwhile, a command
// typed then is lost, and the time is the LSI's, a few percent out
static void stop1(uint32_t seconds)
{
  finishOnAir();
  const uint32_t askedMs = seconds * 1000;
  LOG_I(Cyc, "stop1") {
    line.field("askms", askedMs);
    line.field("asleep", asleepWord());
  }
  console.flush();
  chipSystem.setWatchdog(kParkedWatchdogMs);
  uint32_t sleptMs = 0;
  unsigned int chunks = 0;
  unsigned int early = 0;   // pieces cut short by something other than the timer
  while (sleptMs < askedMs) {
    const uint32_t wantMs = askedMs - sleptMs < kSleepMaxMs ? askedMs - sleptMs : kSleepMaxMs;
    const uint32_t ms = chipSystem.sleepFor(wantMs).ms;
    ++chunks;
    if (ms + 2 < wantMs) {
      ++early;
    }
    if (ms == 0) {
      break;   // under two LSI ticks left, or woken straight away
    }
    sleptMs += ms;
  }
  chipSystem.setWatchdog(kWatchdogTimeoutMs);
  stop1Ms += sleptMs;
  if ((asleep & kHealthParts) == 0) {
    restartHealth();
  }
  LOG_I(Cyc, "woke") {
    line.field("askms", askedMs);
    line.field("sleptms", sleptMs);
    line.field("chunks", chunks);
    line.field("early", early);
  }
}

static bool onOff(const char *word, bool &on)
{
  on = strcmp(word, "on") == 0;
  return on || strcmp(word, "off") == 0;
}

static void runCommand(char *text)
{
  size_t length = strlen(text);
  while (length > 0 && text[length - 1] == ' ') {
    text[--length] = '\0';
  }
  console.write("> ");
  console.write(text);
  console.write("\r\n");

  char *arg = strchr(text, ' ');
  if (arg == nullptr) {
    arg = text + length;
  } else {
    *arg++ = '\0';
    while (*arg == ' ') {
      ++arg;
    }
  }
  const auto is = [text](const char *word) { return strcmp(text, word) == 0; };
  bool on = false;
  uint32_t value = 0;

  if (is("help")) {
    help();
  } else if (is("check")) {
    check();
  } else if (is("detail") || is("baro")) {
    if (!onOff(arg, on)) {
      refuse("arg");
      return;
    }
    (is("detail") ? detail : baroLines) = on;
    LOG_I(Cyc, "lines") {
      line.field("detail", detail);
      line.field("baro", baroLines);
    }
  } else if (is("tx")) {
    if (!onOff(arg, on)) {
      refuse("arg");
      return;
    }
    txDecided = true;
    setTx(on, "cmd");
  } else if (is("sf") || is("dbm")) {
    if (!number(arg, value)) {
      refuse("arg");
      return;
    }
    const ChipSatSettings::Settings &s = ChipSatSettings::active();
    if (is("sf")) {
      setRadio(value, static_cast<uint32_t>(s.targetDbm));
    } else {
      setRadio(s.spreadingFactor, value);
    }
  } else if (is("gap")) {
    if (!number(arg, value)) {
      refuse("arg");
      return;
    }
    gapMs = value;
    radioSetLine();
  } else if (is("sleep") || is("wake")) {
    uint8_t part = 0;
    while (part < kBenchParts && strcmp(arg, kPartWords[part]) != 0) {
      ++part;
    }
    if (part == kBenchParts) {
      refuse("arg");
      return;
    }
    sleepOrWake(part, is("sleep"));
  } else if (is("led")) {
    if (!onOff(arg, on)) {
      refuse("arg");
      return;
    }
    digitalWrite(kLedPin, on ? HIGH : LOW);
    LOG_I(Cyc, "led") { line.field("on", on); }
  } else if (is("stop1")) {
    if (!number(arg, value) || value < 1 || value > 3600) {
      refuse("arg");
      return;
    }
    stop1(value);
  } else {
    refuse("unknown");
  }
}

// A line at a time, case ignored, printable characters only. R as the first thing on a line turns
// the radio on or off at once: the app's Radio on/off button sends the R alone
static void readConsole()
{
  while (console.available() > 0) {
    const int c = console.read();
    if (c == kTxKey && commandLength == 0 && !commandTooLong) {
      txDecided = true;
      setTx(!txOn, "key");
    } else if (c == '\n' || c == '\r') {
      if (commandTooLong) {
        refuse("long");
      } else if (commandLength > 0) {
        commandLine[commandLength] = '\0';
        runCommand(commandLine);
      }
      commandLength = 0;
      commandTooLong = false;
    } else if (c >= ' ' && c <= '~') {
      if (commandLength < kCommandMax) {
        commandLine[commandLength++] = static_cast<char>(tolower(c));
      } else {
        commandTooLong = true;
      }
    }
  }
}

void setup()
{
  console.begin(kConsoleBaud);
  ChipSatLog::begin(console, chipSystem);
  LOG_BOOT(Boot, "start") {
    line.field("test", "bench");
    line.field("module", kRadioModuleName);
    line.field("csid", ChipSatSettings::active().csid);
    line.field("sf", ChipSatSettings::active().spreadingFactor);
    line.field("dbm", ChipSatSettings::active().targetDbm);
    line.field("txoffms", kTxOffAtBootMs);
  }
  logResetCause();

  // waitMs feeds it too, so this only catches a hard lock-up. A hung sensor shows as its lines
  // stopping and in the beat's loopmaxms
  chipSystem.startWatchdog(kWatchdogTimeoutMs);
  chipSystem.onWait(serviceGps);
  setSystemSink(countEvent, nullptr);

  i2cBus.begin(kI2cSdaPin, kI2cSclPin);
  pinMode(kLedPin, OUTPUT);   // after the bus, Wire would take PA9 otherwise
  digitalWrite(kLedPin, LOW);
  scanI2c();
  gps.powerOn();
  gpsPort.begin(kGpsBaud);   // before the IMU, as in flight

  // The order FlightController::beginSensors starts them in, the flash log left out
  flash.begin();
  imu.begin(kImuReportIntervalMs);
  gps.begin();
  fuelGauge.begin();
  envSensor.begin();
  setUpRadio();
  setTx(false, "start");
  health.begin();

  LOG_BOOT(Boot, "setup") {
    line.field("done", true);
    line.field("watchdogms", kWatchdogTimeoutMs);
  }
  check();
  beatMs = chipSystem.nowMs();
}

void loop()
{
  const uint32_t passStartMs = chipSystem.nowMs();
  chipSystem.feedWatchdog();

  readConsole();
  if (!txDecided && passStartMs >= kTxOffAtBootMs) {
    txDecided = true;
    setTx(true, "auto");
  }

  imu.service();
  gps.service();
  const uint32_t now = chipSystem.nowMs();
  if (detail) {
    imuLine(now);
  }
  sampleEnv(now);
  sampleGps(now);
  sampleGauge(now);
  if ((asleep & kHealthParts) == 0) {
    health.service(false);   // the bench is the ground
  }
  serviceRadio(chipSystem.nowMs());
  beat(chipSystem.nowMs());

  const uint32_t passMs = chipSystem.nowMs() - passStartMs - stop1Ms;
  stop1Ms = 0;
  if (passMs > loopMaxMs) {
    loopMaxMs = passMs;
  }
}
