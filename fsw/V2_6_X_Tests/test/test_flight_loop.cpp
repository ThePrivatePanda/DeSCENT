// FlightController's loop on the laptop: the real phase, watchdogs, flash log and settings, fake
// drivers and a chip kept in RAM, and the landed states down to the wakes while asleep. Once per
// module
//   for m in 1 2; do g++ -std=gnu++17 -Wall -Wextra -Itest/mock -I../V2_6_X_Code/src -DCHIPSAT_RADIO_MODULE=$m test/test_flight_loop.cpp ../V2_6_X_Code/src/app/{FlightController,FlashLog,Phase,Health,SensorWatch,Telemetry,Battery,ImuValidity,TxSchedule,UtcClock}.cpp ../V2_6_X_Code/src/Settings.cpp ../V2_6_X_Code/src/log/Log.cpp -o /tmp/flightloop$m && /tmp/flightloop$m; done
// Once more with -DCHIPSAT_IMU_DRIVER=1 for the motion wake turned off (kWakeOnMotion follows the driver),
// with -DCHIPSAT_PARKED_BURST=1 for the parked wakes' ground packet, and with -DCHIPSAT_PARKED_ADAPTIVE=1
// for the gauge choosing the parked wake interval, and with -DCHIPSAT_DOWNLINK=2 -DCHIPSAT_LOG_LEVEL=4 and devices/own/LrFhss.cpp for the LR-FHSS image
// (level 4 for the send lines it checks), on each board (-DCHIPSAT_BOARD=1)
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <functional>
#include <memory>
#include <numeric>
#include <string>
#include <vector>
#include "app/Battery.h"
#include "app/FlightController.h"
#include "devices/own/LrFhss.h"
#include "Settings.h"

using namespace ChipSatPlatform;
using ChipSatApp::FlashLog;
using ChipSatApp::FlightController;
using ChipSatApp::LogRecord;

static uint32_t fakeNow = 0;
static std::string captured;
static unsigned long long consoleSentNs = 0;   // when the last byte queued on the console is out

struct World
{
  float groundM = 100.0f;
  float climbM = 30.0f;
  uint32_t sinkFromMs = 0xFFFFFFFF;   // the barometer falls sinkMps from here on
  float sinkMps = 8.0f;
  uint32_t climbAtMs = 0xFFFFFFFF;   // the barometer reads groundM + climbM from here on
  uint32_t moveAtMs = 0xFFFFFFFF;    // and the IMU a running drone from here on
  uint32_t landAtMs = 0xFFFFFFFF;    // both back on the ground and still from here on
  uint32_t fixFromMs = 0xFFFFFFFF;   // a trusted fix every second from here
  uint32_t fixHaccMm = 5000;         // plus 100 mm per second past each fifth, so the run's best is the fifth
  uint32_t fixMissingMs = 0xFFFFFFFF;   // this second's NAV-PVT never comes
  uint32_t noFixFromMs = 0xFFFFFFFF;    // NAV-PVTs keep coming from here, none with a fix
  uint32_t utcFromMs = 0xFFFFFFFF;      // the receiver has resolved time from here
  uint32_t fixAfterWakeMs = 0;          // no NAV-PVT this long after each wake of the receiver
  uint64_t utcAtZeroMs = 1794800000000;   // UTC as this boot started
  uint32_t utcRoughMs = 0;                // its time 150 ms behind and good to 20 ms, this long after its first NAV-PVT
  uint32_t utcJumpAtMs = 0xFFFFFFFF;      // this second's 500 ms ahead
  uint32_t utcLateAtMs = 0xFFFFFFFF;      // this second's frame noticed utcLateMs late
  uint32_t utcLateMs = 0;
  uint32_t pvtTakesMs = 0;                // from a frame's start to its last byte
  int standbys = 0;
  int standbysAgain = 0;      // of a receiver already in it: on 2.7.1 the command's own bytes wake it
  int wakes = 0;
  bool gpsPowered = false;
  int gpsTouchedAsleep = 0;   // restarts while in standby
  uint32_t standbyMs = 0;     // the first standby, the one that is falling asleep
  std::vector<uint8_t> chipAtStandby;
  bool gpsOn = true;
  uint32_t gpsWokeMs = 0;
  std::vector<uint32_t> searches;   // ms from each wake of the GPS to its standby
  std::vector<uint32_t> gpsWakes;   // when
  ChipSatSensors::Quaternionf orientation;   // lying flat
  uint32_t fedMs = 0;
  uint32_t longestUnfedMs = 0;   // between two feeds of the watchdog, from asleepFromMs on
  uint32_t watchdogMs = 0;       // the timeout set last
  int starved = 0;               // feeds that came at or after the timeout in force, from asleepFromMs on
  std::vector<std::pair<uint32_t, uint32_t>> watchdogSets;   // when, to what
  uint32_t asleepFromMs = 0xFFFFFFFF;
  int sleepsAwakeParts = 0;   // Stop2 with the IMU or the GPS still on
  std::vector<std::pair<uint32_t, uint16_t>> intervals;   // when the IMU was set to which interval
  bool radioAsleep = false;
  int radioSleeps = 0;
  int txFromAwake = 0;   // transmissions after the first that found the radio not asleep
  std::vector<std::vector<uint8_t>> sent;
  std::vector<uint32_t> sleeps;
  int sleepsWithRing = 0;
  int sleepsFlashOn = 0;
  uint32_t toaMs = 500;
  std::vector<uint32_t> txStart;
  std::vector<uint32_t> txEnd;
  uint32_t txStartedMs = 0;
  float imuAccel = 0.1f;     // above 2 m/s2 is moving
  float gaugePercent = 80.0f;
  float gaugeSagPct = 0.0f;   // the gauge reads this much lower with the IMU awake
  bool gaugeValid = true;     // false: it doesn't answer
  float gaugeVolts = 3.9f;    // VCELL on a quiet board
  float gaugeCrate = 0.0f;    // %/h, CRATE
  float txSagV = 0.0f;        // and this much lower while a packet is on air
  float lowPowerSagV = 0.0f;  // instead of txSagV for a packet at kLowPowerDbm
  bool diedUnderLoad = false; // STATUS.VL as the board finds it at begin()
  std::vector<std::pair<uint32_t, float>> voltsFrom;   // gaugeVolts changes to this at that uptime, in order
  int loadedReads = 0;
  std::vector<bool> txLow;    // per transmission, at kLowPowerDbm
  std::string startOrder;     // the first few of: p the IMU's pin, w Wire, G the gauge's begin, g a gauge read, r the radio set up, t a transmission, i the IMU's begin
  std::vector<uint32_t> gaugeReadMs;   // the first few gauge reads
  std::string events;   // in order: s a Stop1, g a gauge read, b a barometer conversion started, i the IMU woken, r the radio set up, t a transmission
  uint32_t imuStopsAtMs = 0xFFFFFFFF;   // no reports from here on, the hub still answers
  bool startFails = false;
  bool onAir = false;
  float txOffsetM = 0.0f;   // the barometer this far off on a conversion that overlaps a transmission
  uint32_t knockEveryMs = 0;   // one moving reading this often
  uint32_t envStartedMs = 0;
  std::string boot;   // the IMU's pin, Wire and the IMU's begin, in the order they ran
  std::string clock;  // in order: m back to MSI, r the radio set up, h the HSE32 started, x the HSE32 lost
  const char *clockLost = nullptr;   // what takeClockFailure hands over once
  uint32_t intFallsAtMs = 0xFFFFFFFF;   // the stability detector leaves stable: its report queued, INT low
  bool stabilityExited = false;   // queued since the IMU's last sleep
  bool intLow = false;            // the hub has something to be read
  bool intWatched = false;
  bool intWatchedEver = false;
  int drains = 0;
  int sleepsIntLow = 0;   // Stop1 entered with INT watched and already low: nothing would end it
  uint8_t sfAsked = 0;    // Radio::setSpreadingFactor's, 0 for the settings'
  std::vector<uint8_t> txSf;   // per transmission
  bool ledLit = false;
  struct Blink
  {
    uint32_t onMs = 0;
    uint32_t offMs = 0;     // 0 while lit
    uint32_t sleptMs = 0;   // in Stop1s entered lit
  };
  std::vector<Blink> blinks;
  uint32_t sleptMs = 0;   // in Stop1, which TIM2 stands still through
  uint32_t kept[5] = {};  // the backup registers
  uint32_t rtcTicks = 0;  // the RTC's count at this boot's start
  double lsi = 1.0;       // its ticks a ms
  ResetCause resetCause;
  std::vector<int> txCounter;   // per transmission, what setPacketCounter was last given
  int counter = -1;
  bool resetInGauge = false;   // the board resets in the start's first gauge read
};
struct ResetInSetup {};
static World world;

// the chip, as in test_flash_log
static std::vector<uint8_t> memory(ChipSatConstants::kFlashSize, 0xFF);
static uint32_t eraseDoneMs = 0;
static bool eraseStuck = false;
static bool nextEraseHangs = false;
static int programs = 0;
static ChipSatApp::FlashLog *currentLog = nullptr;
static ChipSatDevices::Flash *currentFlash = nullptr;
static ChipSatDevices::Imu *currentImu = nullptr;

// every record of one chip image that reads back, in chip order
static std::vector<LogRecord> recordsIn(const std::vector<uint8_t> &chip)
{
  std::vector<LogRecord> out;
  for (uint32_t at = 0; at < chip.size(); at += ChipSatApp::kLogPageSize) {
    ChipSatApp::LogPageReader reader(&chip[at]);
    uint8_t bytes[ChipSatApp::kLogRecordSize];
    while (reader.next(bytes)) {
      out.emplace_back();
      ChipSatApp::decodeRecord(bytes, out.back());
    }
  }
  return out;
}

// the packet records of one chip image between two uptimes, as uptimes in chip order
static std::vector<uint32_t> packetsIn(const std::vector<uint8_t> &chip, uint32_t fromMs, uint32_t toMs)
{
  std::vector<uint32_t> out;
  for (const LogRecord &record : recordsIn(chip)) {
    if (record.type == ChipSatApp::kLogTypePacket && record.uptimeMs >= fromMs && record.uptimeMs <= toMs) {
      out.push_back(record.uptimeMs);
    }
  }
  return out;
}

static void fed()
{
  if (fakeNow >= world.asleepFromMs) {
    world.longestUnfedMs = std::max(world.longestUnfedMs, fakeNow - world.fedMs);
    world.starved += fakeNow - world.fedMs >= world.watchdogMs ? 1 : 0;
  }
  world.fedMs = fakeNow;
}

namespace ChipSatPlatform
{
uint32_t System::nowMs() const { return fakeNow; }
// the real one feeds the watchdog on every tick of it
void System::waitMs(uint32_t ms) const
{
  fed();
  fakeNow += ms;
  if (idle_ != nullptr) {
    idle_();
  }
  fed();
}
void System::idleUntilTick() const {}
static void intFalls()
{
  if (fakeNow >= world.intFallsAtMs) {
    world.intFallsAtMs = 0xFFFFFFFF;
    world.intLow = true;
    world.stabilityExited = true;
  }
}
// kSleepMaxMs at most and a feed before it, as the real one, and INT falling while watched ends it there
Slept System::sleepFor(uint32_t ms) const
{
  ms = std::min(ms, ChipSatConfig::kSleepMaxMs);
  fed();
  world.sleeps.push_back(ms);
  world.events += 's';
  if (world.ledLit) {
    world.blinks.back().sleptMs += ms;
  }
  world.sleepsWithRing += currentLog->waiting() > 0 ? 1 : 0;
  world.sleepsFlashOn += currentFlash->paused() ? 0 : 1;
  world.sleepsAwakeParts += !currentImu->sleeping() || world.gpsOn ? 1 : 0;
  world.sleepsIntLow += world.intWatched && world.intLow ? 1 : 0;
  if (world.intWatched && world.intFallsAtMs > fakeNow && world.intFallsAtMs - fakeNow <= ms) {
    const uint32_t slept = world.intFallsAtMs - fakeNow;
    world.sleptMs += slept;
    fakeNow = world.intFallsAtMs;
    intFalls();
    return Slept{slept, true};
  }
  fakeNow += ms;
  world.sleptMs += ms;
  return Slept{ms, false};
}
void System::watchImuInt(bool on)
{
  world.intWatched = on;
  world.intWatchedEver = world.intWatchedEver || on;
}
bool System::imuIntLow() const
{
  intFalls();
  return world.intLow;
}
void System::releaseUnusedPins() const {}
uint16_t System::readMv(uint32_t) const { return 0; }
void System::sleepForever() const { abort(); }
void System::startWatchdog(uint32_t ms) { world.watchdogMs = ms; }
void System::feedWatchdog() const { fed(); }
// IWatchdog.set reloads the counter
void System::setWatchdog(uint32_t ms)
{
  fed();
  world.watchdogMs = ms;
  world.watchdogSets.push_back({fakeNow, ms});
}
ResetCause System::readAndClearResetCause() { return world.resetCause; }
void System::startSlotClock() {}
uint64_t System::clockUs() const { return (fakeNow - world.sleptMs) * 1000ULL; }
uint32_t System::rtcTicks() const { return world.rtcTicks + static_cast<uint32_t>(fakeNow * world.lsi); }
void System::keepWords(const uint32_t *words, size_t count) { std::copy(words, words + count, world.kept); }
void System::keptWords(uint32_t *words, size_t count) const { std::copy(world.kept, world.kept + count, words); }
void System::paintStack() {}
uint32_t System::stackUntouchedBytes() const { return 1000; }
bool System::startTcxoClock() { world.clock += 'h'; return true; }
void System::stopTcxoClock() { world.clock += 'm'; }
const char *System::clockSource() const { return !world.clock.empty() && world.clock.back() == 'h' ? "hse32" : "msi"; }
uint32_t System::clockHz() const { return 32000000; }
const char *System::takeClockFailure()
{
  const char *lost = world.clockLost;
  world.clockLost = nullptr;
  return lost;
}

// The console as HardwareSerial runs it: kConsoleTxBufferBytes queued at kConsoleBaud, and a write
// that finds the buffer full waits there, the loop with it
static void consoleSends(size_t length)
{
  const unsigned long long byteNs = 10ULL * 1000000000ULL / ChipSatConfig::kConsoleBaud;
  const unsigned long long bufferNs = ChipSatConfig::kConsoleTxBufferBytes * byteNs;
  for (size_t i = 0; i < length; ++i) {
    consoleSentNs = std::max(consoleSentNs, fakeNow * 1000000ULL) + byteNs;
    while (consoleSentNs - fakeNow * 1000000ULL > bufferNs) {
      ++fakeNow;
    }
  }
}

Uart::Uart(UartPort port) : port_(port) {}
Status Uart::begin(uint32_t) { return Status::Ok; }
size_t Uart::write(const uint8_t *data, size_t length)
{
  captured.append(reinterpret_cast<const char *>(data), length);
  if (port_ == UartPort::Console) {
    consoleSends(length);
  }
  return length;
}
size_t Uart::write(const char *text) { return write(reinterpret_cast<const uint8_t *>(text), strlen(text)); }
size_t Uart::available() { return 0; }
int Uart::read() { return -1; }
void Uart::flush()
{
  if (port_ == UartPort::Console) {
    fakeNow = std::max(fakeNow, static_cast<uint32_t>((consoleSentNs + 999999) / 1000000));
  }
}

static void started(char what)
{
  if (world.startOrder.size() < 16) {
    world.startOrder += what;
  }
}

Status I2cBus::begin(uint32_t, uint32_t) { world.boot += "wire "; started('w'); return Status::Ok; }
bool I2cBus::recover(uint32_t) { return false; }
bool I2cBus::faulted(uint32_t) const { return false; }
bool I2cBus::imuResetDue(uint32_t) const { return false; }
}

namespace ChipSatDevices
{
// lying still, a report every interval
Imu::Imu(ChipSatPlatform::I2cBus &bus, ChipSatPlatform::System &system) : bus_(bus), system_(system) {}
Status Imu::begin(uint16_t ms) { world.boot += "imu "; started('i'); reportIntervalMs_ = ms; ready_ = true; return Status::Ok; }
Status Imu::setReportInterval(uint16_t ms)
{
  reportIntervalMs_ = ms;
  world.intervals.push_back({fakeNow, ms});
  return Status::Ok;
}
void Imu::service()
{
  if (!ready_ || sleeping_ || fakeNow >= world.imuStopsAtMs) {
    return;
  }
  const uint32_t at = fakeNow - fakeNow % reportIntervalMs_;
  if (at == data_.linearAccelerationUpdatedMs) {
    return;
  }
  data_.linearAccelerationValid = data_.gyroscopeValid = data_.magnetometerValid = data_.orientationValid = true;
  data_.linearAccelerationUpdatedMs = data_.gyroscopeUpdatedMs = data_.magnetometerUpdatedMs = data_.orientationUpdatedMs = at;
  data_.linearAccelerationMps2.x = fakeNow >= world.moveAtMs && fakeNow < world.landAtMs ? 5.0f : world.imuAccel;
  data_.orientation = world.orientation;
  if (world.knockEveryMs != 0 && at % world.knockEveryMs < reportIntervalMs_) {
    data_.linearAccelerationMps2.x = 3.0f;
  }
  for (uint8_t i = 0; i < 4; ++i) {
    ++events_[i];
  }
}
Status Imu::sleep() { sleeping_ = true; world.stabilityExited = false; return Status::Ok; }
bool Imu::drainAsleep()
{
  if (!ready_ || !sleeping_) {
    return false;
  }
  ++world.drains;
  world.intLow = false;
  return world.stabilityExited;
}
Status Imu::wake() { sleeping_ = false; world.events += 'i'; return Status::Ok; }
Status Imu::resetHub() { return Status::Ok; }
Status Imu::fullRestart() { return Status::Ok; }
void Imu::pinReset(uint8_t reason) { world.boot += "pin" + std::to_string(reason) + " "; started('p'); }

// a NAV-PVT a second from fixFromMs, each a trusted fix up to noFixFromMs, its latitude the second it
// came. UTC from utcFromMs
Gps::Gps(ChipSatPlatform::Uart &port, ChipSatPlatform::System &system) : port_(port), system_(system) {}
Status Gps::begin() { ready_ = true; return Status::Ok; }
Status Gps::read() { return Status::Ok; }
void Gps::service()
{
  const uint32_t second = fakeNow - fakeNow % 1000;
  if (!world.gpsPowered || standby_ || fakeNow < world.fixFromMs || fakeNow - world.gpsWokeMs < world.fixAfterWakeMs ||
      (pvtSeen_ && second == lastPvtMs_) || second == world.fixMissingMs) {
    return;
  }
  const uint32_t lateMs = second == world.utcLateAtMs ? world.utcLateMs : 0;
  if (fakeNow < second + lateMs + world.pvtTakesMs) {
    return;
  }
  pvtSeen_ = byteSeen_ = true;
  lastPvtMs_ = lastByteMs_ = second;
  data_.valid = fakeNow < world.noFixFromMs;
  data_.updatedMs = second;
  data_.latitudeE7 = 370000000 + static_cast<int32_t>(second / 1000) * 1000;   // 0.0001 deg, a 2.7.2 packet keeps them apart
  data_.horizontalAccuracyMm = world.fixHaccMm + (second / 1000 % 5) * 100;
  utcValid_ = fakeNow >= world.utcFromMs;
  utcUptimeMs_ = second + lateMs;
  // to the nearest second as the receiver does it, so the fraction can be negative
  const bool rough = fakeNow - std::max(world.fixFromMs, world.gpsWokeMs + world.fixAfterWakeMs) < world.utcRoughMs;
  const uint64_t utcMs = world.utcAtZeroMs + second + (second == world.utcJumpAtMs ? 500 : 0) - (rough ? 150 : 0);
  utcEpoch_ = static_cast<uint32_t>((utcMs + 500) / 1000);
  utcNano_ = static_cast<int32_t>(utcMs - utcEpoch_ * 1000ULL) * 1000000;
  utcAccNs_ = rough ? 20000000 : 300;
}
void Gps::powerOn() { world.gpsPowered = true; }
void Gps::restartPort() { world.gpsTouchedAsleep += standby_ ? 1 : 0; }
void Gps::hotStart() { world.gpsTouchedAsleep += standby_ ? 1 : 0; }
void Gps::standby()
{
  world.standbysAgain += standby_ ? 1 : 0;
  standby_ = true;
  data_.valid = false;
  utcValid_ = false;
  world.gpsOn = false;
  if (++world.standbys == 1) {
    world.standbyMs = fakeNow;
    world.chipAtStandby = memory;
  } else {
    world.searches.push_back(fakeNow - world.gpsWokeMs);
  }
}
Status Gps::wake()
{
  standby_ = false;
  world.gpsOn = true;
  world.gpsWokeMs = fakeNow;
  world.gpsWakes.push_back(fakeNow);
  ++world.wakes;
  return Status::Ok;
}

EnvSensor::EnvSensor(ChipSatPlatform::I2cBus &bus, ChipSatPlatform::System &system) : bus_(bus), system_(system) {}
Status EnvSensor::begin() { ready_ = true; return Status::Ok; }
Status EnvSensor::startMeasurement()
{
  world.envStartedMs = fakeNow;
  world.events += 'b';
  return Status::Ok;
}
Status EnvSensor::read()
{
  data_.valid = true;
  data_.updatedMs = fakeNow;
  data_.altitudeM = fakeNow >= world.climbAtMs && fakeNow < world.landAtMs ? world.groundM + world.climbM : world.groundM;
  if (fakeNow >= world.sinkFromMs) {
    data_.altitudeM -= world.sinkMps * static_cast<float>(fakeNow - world.sinkFromMs) / 1000.0f;
  }
  if (world.onAir || (!world.txEnd.empty() && world.txEnd.back() >= world.envStartedMs)) {
    data_.altitudeM += world.txOffsetM;
  }
  return Status::Ok;
}
bool EnvSensor::restart() { return true; }

static float cellVolts()
{
  while (!world.voltsFrom.empty() && fakeNow >= world.voltsFrom.front().first) {
    world.gaugeVolts = world.voltsFrom.front().second;
    world.voltsFrom.erase(world.voltsFrom.begin());
  }
  return world.gaugeVolts - (world.onAir ? (world.txLow.back() ? world.lowPowerSagV : world.txSagV) : 0.0f);
}

FuelGauge::FuelGauge(ChipSatPlatform::I2cBus &bus, ChipSatPlatform::System &system) : bus_(bus), system_(system) {}
Status FuelGauge::begin()
{
  started('G');
  ready_ = world.gaugeValid;
  diedUnderLoad_ = world.gaugeValid && world.diedUnderLoad;
  return ready_ ? Status::Ok : Status::NoAck;
}
Status FuelGauge::read()
{
  world.events += 'g';
  started('g');
  if (world.resetInGauge) {
    throw ResetInSetup();
  }
  if (world.gaugeReadMs.size() < 4) {
    world.gaugeReadMs.push_back(fakeNow);
  }
  data_.valid = world.gaugeValid;
  if (!world.gaugeValid) {
    return Status::NoAck;
  }
  data_.updatedMs = fakeNow;
  data_.cellPercentage = world.gaugePercent - (currentImu->sleeping() ? 0.0f : world.gaugeSagPct);
  data_.cellVoltage = cellVolts();
  data_.chargeRatePctPerHour = world.gaugeCrate;
  return Status::Ok;
}
bool FuelGauge::restart() { return true; }
Status FuelGauge::readVolts(float &volts)
{
  ++world.loadedReads;
  volts = cellVolts();
  return world.gaugeValid ? Status::Ok : Status::NoAck;
}

Radio::Radio(ChipSatPlatform::System &system) : system_(system) {}
Status Radio::begin() { world.events += 'r'; world.clock += 'r'; started('r'); return Status::Ok; }
Status Radio::setLowPower(bool low) { lowPower_ = low; return Status::Ok; }
// the HAL wakes it for the command, standby after
Status Radio::setSpreadingFactor(uint8_t sf) { world.sfAsked = sf; world.radioAsleep = false; return Status::Ok; }
Status Radio::setCurrentLimit() { return Status::Ok; }
float Radio::currentLimitMa() { return 140.0f; }
Status Radio::setOutputPower() { return Status::Ok; }
Status Radio::applyPaConfig() { return Status::Ok; }
void Radio::setPacketCounter(uint16_t counter) { world.counter = counter; }
Status Radio::startTransmit(const uint8_t *data, size_t length)
{
  if (world.startFails) {
    return Status::Failed;
  }
  world.txFromAwake += !world.txStart.empty() && !world.radioAsleep ? 1 : 0;
  world.radioAsleep = false;   // the HAL's wake, before the first command
  world.sent.emplace_back(data, data + length);
  world.txLow.push_back(lowPower_);
  world.txCounter.push_back(world.counter);
  world.txSf.push_back(world.sfAsked != 0 ? world.sfAsked : ChipSatSettings::active().spreadingFactor);
  started('t');
  world.onAir = true;
  world.txStartedMs = fakeNow;
  world.txStart.push_back(fakeNow);
  world.events += 't';
  return Status::Ok;
}
bool Radio::transmitDone() { return fakeNow - world.txStartedMs >= world.toaMs; }
Status Radio::finishTransmit()
{
  world.onAir = false;
  world.txEnd.push_back(fakeNow);
  return Status::Ok;
}
uint32_t Radio::timeOnAirMs(size_t) { return world.toaMs; }
Status Radio::sleep()
{
  world.radioAsleep = true;
  ++world.radioSleeps;
  return Status::Ok;
}

void Led::begin() {}
void Led::transmitStarted() {}
void Led::transmitEnded() {}
void Led::on()
{
  world.ledLit = true;
  world.blinks.push_back({fakeNow, 0, 0});
}
void Led::off()
{
  if (world.ledLit) {
    world.blinks.back().offMs = fakeNow;
  }
  world.ledLit = false;
}

Flash::Flash(ChipSatPlatform::System &system) : system_(system) {}
Status Flash::begin() { ready_ = true; paused_ = false; return Status::Ok; }
bool Flash::busy() { return !paused_ && (eraseStuck || fakeNow < eraseDoneMs); }
Status Flash::read(uint32_t address, uint8_t *buffer, size_t length)
{
  if (!ready_ || paused_ || busy()) {
    return Status::NotReady;
  }
  memcpy(buffer, &memory[address], length);
  return Status::Ok;
}
Status Flash::program(uint32_t address, const uint8_t *data, size_t length)
{
  if (!ready_ || paused_ || busy()) {
    return Status::NotReady;
  }
  ++programs;
  for (size_t i = 0; i < length; ++i) {
    memory[address + i] &= data[i];
  }
  return Status::Ok;
}
Status Flash::startSectorErase(uint32_t address)
{
  if (!ready_ || paused_ || busy()) {
    return Status::NotReady;
  }
  memset(&memory[address], 0xFF, ChipSatConstants::kFlashSectorSize);
  eraseDoneMs = fakeNow + 36;
  eraseStuck = nextEraseHangs;
  return Status::Ok;
}
Status Flash::pause() { paused_ = true; return Status::Ok; }
Status Flash::resume() { paused_ = false; return Status::Ok; }
}

static int checks = 0, failures = 0;

static void check(bool ok, const char *what)
{
  ++checks;
  if (!ok) {
    ++failures;
  }
  printf("%s %s\n", ok ? "ok  " : "FAIL", what);
}

static size_t countOf(const char *text)
{
  size_t n = 0;
  for (size_t at = captured.find(text); at != std::string::npos; at = captured.find(text, at + 1)) {
    ++n;
  }
  return n;
}

// One board, fresh chip and fresh fakes
struct Board
{
  System system;
  I2cBus i2c;
  Uart console{UartPort::Console};
  Uart gpsPort{UartPort::Gps};
  ChipSatDevices::Imu imu{i2c, system};
  ChipSatDevices::Gps gps{gpsPort, system};
  ChipSatDevices::EnvSensor env{i2c, system};
  ChipSatDevices::FuelGauge gauge{i2c, system};
  ChipSatDevices::Radio radio{system};
  ChipSatDevices::Led led;
  ChipSatDevices::Flash flash{system};
  FlashLog log{flash, system};
  FlightController flight{system, i2c, console, gpsPort, imu, gps, env, gauge, radio, led, flash, log};
};

// The air at airAtMs: the barometer climbs from the whole second before, so that second's lowest is
// the climb on the first reading after airAtMs's whole second starts, and the IMU moves from then
// too, which wakes it on its 1 Hz reading and is the hint a second later. before sets up the world
// the setup finds, the gauge's voltage say
static std::unique_ptr<Board> boot(uint32_t airAtMs, const std::function<void()> &before = nullptr)
{
  fakeNow = 0;
  captured.clear();
  consoleSentNs = 0;
  world = World();
  if (airAtMs != 0xFFFFFFFF) {
    world.climbAtMs = airAtMs - airAtMs % 1000 - 1000;
    world.moveAtMs = world.climbAtMs;
  }
  if (before) {
    before();
  }
  std::fill(memory.begin(), memory.end(), 0xFF);
  eraseDoneMs = 0;
  eraseStuck = false;
  nextEraseHangs = false;
  programs = 0;
  std::unique_ptr<Board> board(new Board());
  currentLog = &board->log;
  currentFlash = &board->flash;
  currentImu = &board->imu;
  board->flight.setup();
  return board;
}

static void runUntil(Board &board, uint32_t untilMs)
{
  while (fakeNow < untilMs) {
    board.flight.loop();
    ++fakeNow;
  }
}

// When a packet due at ms may start: then in a LoRa build; in an LR-FHSS one at the board's own slot of
// the default 100 in 8 s, from power-on and without the time in Stop1, up to 50 ms into it
constexpr uint32_t kSlotPeriodMs = ChipSatConfig::kSlottedDownlink ? 8000 : 0;
static uint32_t slotFrom(uint32_t ms)
{
  if (!ChipSatConfig::kSlottedDownlink) {
    return ms;
  }
  const uint32_t into = (ms - world.sleptMs + 8000 - ChipSatSettings::active().csid % 100 * 80) % 8000;
  return into < 50 ? ms : ms + 8000 - into;
}

// transmission i went out no later than gapMs after the one before, or the first slot after that
static bool onTime(size_t i, uint32_t gapMs)
{
  return world.txStart[i] <= slotFrom(world.txEnd[i - 1] + gapMs) + 10;
}

// uptimes of this boot's packet records on the chip, sorted
static std::vector<uint32_t> packetUptimes()
{
  std::vector<uint32_t> out;
  for (const LogRecord &record : recordsIn(memory)) {
    if (record.type == ChipSatApp::kLogTypePacket) {
      out.push_back(record.uptimeMs);
    }
  }
  std::sort(out.begin(), out.end());
  return out;
}

// the first transmission that started after ms, as an index
static size_t txAfter(uint32_t ms)
{
  for (size_t i = 0; i < world.txStart.size(); ++i) {
    if (world.txStart[i] > ms) {
      return i;
    }
  }
  return world.txStart.size();
}

// Boot-air sends at the air's 1 s gap until it ends at rest, no sooner than 3 min in, and the
// ground's 60 s gap puts the next packet about 240 s in, on air for 500 ms. Barometer readings taken
// on air never reach the phase, so the take-off inside it is the IMU's: a knock at 225 s puts it at
// 20 Hz, and a drone starting 700 ms before that packet is the hint on its 20th moving reading, 250 ms
// into it. Timed from the last packet, since the boot's length (the gauge read first) moves them all
static void testChangeDuringTx()
{
  std::unique_ptr<Board> board = boot(0xFFFFFFFF);
  world.knockEveryMs = 75000;
  runUntil(*board, 200000);
  world.moveAtMs = slotFrom(world.txEnd.back() + 60000) - 700;
  runUntil(*board, world.moveAtMs + 4000 + kSlotPeriodMs);
  const size_t line = captured.find(": now phase=1");
  const uint32_t airMs = line == std::string::npos ? 0 : static_cast<uint32_t>(atol(captured.c_str() + captured.rfind("I PHASE ", line) + 8));
  const size_t during = txAfter(world.moveAtMs);
  check(during + 1 < world.txStart.size() && world.txStart[during] < airMs && world.txEnd[during] > airMs,
        "the take-off lands inside a transmission");
  if (during + 1 < world.txStart.size()) {
    const uint32_t wait = world.txStart[during + 1] - world.txEnd[during];
    printf("     next packet %u ms after that one ended\n", static_cast<unsigned int>(wait));
    check(world.txStart[during + 1] <= slotFrom(world.txEnd[during]) + 20, "a phase change during the TX wait still makes the next packet due at once");
  }
}

// Up at 220 s, between boot-air's last packet (it ends at 3 min) and the ground's next, 60 s on
static void testChangeBetweenTx()
{
  std::unique_ptr<Board> board = boot(220000);
  runUntil(*board, 222000 + kSlotPeriodMs);
  const size_t line = captured.find(": now phase=1");
  const uint32_t airMs = line == std::string::npos ? 0 : static_cast<uint32_t>(atol(captured.c_str() + captured.rfind("I PHASE ", line) + 8));
  const size_t next = txAfter(211000);
  printf("     the air at %u ms, the next packet at %u ms\n", static_cast<unsigned int>(airMs),
         static_cast<unsigned int>(next < world.txStart.size() ? world.txStart[next] : 0));
  check(airMs > 211000 && next < world.txStart.size() && world.txStart[next] >= airMs && world.txStart[next] <= slotFrom(airMs) + 400,
        "a phase change between packets makes the next one due at once");
}

// boot-air ends 3 min in (IMU quiet, barometer still), then the ground keeps one record per its 60 s
// gap. The take-off at 260.1 s puts the ring's last 30 s on the chip
static void testRingOnTakeoff()
{
  std::unique_ptr<Board> board = boot(260100);
  runUntil(*board, 266000);
  const std::vector<uint32_t> ups = packetUptimes();
  uint32_t worstGap = 0;
  uint32_t inWindow = 0;
  for (size_t i = 1; i < ups.size(); ++i) {
    if (ups[i - 1] >= 260100 - 28000 && ups[i] <= 265000) {
      worstGap = std::max(worstGap, ups[i] - ups[i - 1]);
      ++inWindow;
    }
  }
  printf("     %u packet records, %u from 28 s before take-off to 65 s, worst gap %u ms, dropped %u\n",
         static_cast<unsigned int>(ups.size()), static_cast<unsigned int>(inWindow),
         static_cast<unsigned int>(worstGap), static_cast<unsigned int>(board->log.dropped()));
  check(inWindow > 600 && worstGap <= 60, "every 50 ms record from 28 s before take-off on is on the chip");
  check(board->log.dropped() == 0, "nothing dropped through the TX waits");

  uint32_t groundKept = 0;
  for (uint32_t up : ups) {
    groundKept += up >= 181000 && up < 260100 - 30000 ? 1 : 0;
  }
  check(groundKept <= 1, "the ground before the ring's 30 s is only the trickle");
}

// The block is flashed before boot on a real board. Here the board has booted on the defaults and
// the rate is changed under it, which active() would not allow outside a test
static ChipSatSettings::Rate &logRate(ChipSatApp::Phase phase)
{
  auto &settings = const_cast<ChipSatSettings::Settings &>(ChipSatSettings::active());
  return settings.log[static_cast<size_t>(phase)];
}

// at or above 20 % one gap, below it another
static void followBattery(ChipSatSettings::Rate &rate, uint32_t chargedMs, uint32_t lowMs)
{
  rate.fromSoc = true;
  for (size_t i = 0; i < ChipSatSettings::kSocBands - 1; ++i) {
    rate.socIntervalMs[i] = chargedMs;
  }
  rate.socIntervalMs[ChipSatSettings::kSocBands - 1] = lowMs;
}

// gaps between packet records with uptimes in [fromMs, toMs]
static void gapsBetween(uint32_t fromMs, uint32_t toMs, uint32_t &least, uint32_t &most, uint32_t &count)
{
  const std::vector<uint32_t> ups = packetUptimes();
  least = 0xFFFFFFFF;
  most = 0;
  count = 0;
  for (size_t i = 1; i < ups.size(); ++i) {
    if (ups[i - 1] >= fromMs && ups[i] <= toMs) {
      least = std::min(least, ups[i] - ups[i - 1]);
      most = std::max(most, ups[i] - ups[i - 1]);
      ++count;
    }
  }
  printf("     %u to %u ms: %u gaps, %u to %u ms\n", static_cast<unsigned int>(fromMs), static_cast<unsigned int>(toMs),
         static_cast<unsigned int>(count), static_cast<unsigned int>(least), static_cast<unsigned int>(most));
}

// The block's battery tables are ignored since the bands (2026-12-05), which log in full in every
// band: in the air the fixed 50 ms at 80 % and at 10 % alike. Until then the air logged at a set
// table's 200 ms and 500 ms here
static void testAirLogBands()
{
  std::unique_ptr<Board> board = boot(60100);
  followBattery(logRate(ChipSatApp::Phase::Air), 200, 500);
  runUntil(*board, 64000 + ChipSatConfig::kLogPageMaxWaitMs);   // the last page on the chip too
  uint32_t least, most, count;
  gapsBetween(61000, 64000, least, most, count);
  check(count > 50 && most <= 60, "air log ignores the block's battery table: the fixed 50 ms at 80 %");
  check(countOf(" logms=200") == 0, "the Cyc line never says the table's gap");
  world.gaugePercent = 10.0f;
  runUntil(*board, 72000 + ChipSatConfig::kLogPageMaxWaitMs);
  gapsBetween(67000, 72000, least, most, count);
  check(count > 90 && most <= 60, "and at 10 % still the fixed 50 ms");
  check(countOf(" logms=500") == 0, "the Cyc line the same");
}

// On the ground the ground slot's fixed gap sets what reaches the chip, the table set aside: one per
// 60 s, not one per 2 s as it was
static void testGroundLogBands()
{
  std::unique_ptr<Board> board = boot(0xFFFFFFFF);
  followBattery(logRate(ChipSatApp::Phase::Ground), 2000, 500);
  runUntil(*board, 265000);   // boot-air ends at 3 min, and the ring holds 29 s back
  uint32_t least, most, count;
  gapsBetween(212000, 235000, least, most, count);
  check(count == 0, "ground log ignores the block's battery table: none of its 2 s records");
  check(countOf(" logms=2000") == 0, "the Cyc line never says the table's gap");
}

// The same rule as transmit: no gauge, the fixed gap
static void testLogGaugeUnread()
{
  std::unique_ptr<Board> board = boot(60100);
  world.gaugeValid = false;
  followBattery(logRate(ChipSatApp::Phase::Air), 200, 500);
  runUntil(*board, 66000);   // HP pauses the flash through each TX, so give the ring time
  uint32_t least, most, count;
  gapsBetween(61000, 64000, least, most, count);
  check(count > 50 && most <= 60, "with the gauge unread the air logs at its fixed gap");
}

// The generator keeps the air's fixed gap on the ground whatever the air's bands say. The ring only
// reaches the chip at 580 pending, so a slow gap here would hold the wrong 30 s at take-off
static void testRingKeepsFixedGapOnGround()
{
  std::unique_ptr<Board> board = boot(260000);   // up after boot-air's 3 min
  followBattery(logRate(ChipSatApp::Phase::Air), 2000, 2000);
  runUntil(*board, 262000);
  uint32_t least, most, count;
  gapsBetween(260000 - 27000, 260000, least, most, count);
  check(count > 500 && most <= 60, "the ring on the ground ignores the air's bands");
}

// Boot-air is the ground to the phase and the air to the log, so the air's gap applies, the block's
// battery table never (it did until 2026-12-05). It can end between two cycles, and the ring needs the
// fixed gap from that moment and not from the next cycle. Handled to 70 s, it ends at rest at 3 min,
// and the take-off at 196 s puts the ring after it on the chip
static void testBootAirLogBands()
{
  std::unique_ptr<Board> board = boot(196000);
  followBattery(logRate(ChipSatApp::Phase::Air), 400, 400);
  // handled 5 s in every 10: never at rest, never the air
  for (uint32_t ms = 5000; ms <= 70000; ms += 5000) {
    world.imuAccel = ms % 10000 ? 5.0f : 0.1f;
    runUntil(*board, ms);
  }
  check(board->log.air(), "still boot-air at 70 s");
  uint32_t least, most, count;
  gapsBetween(62000, 70000, least, most, count);
  check(count > 100 && most <= 60, "boot-air logs at the air's fixed gap, the block's table (400 ms) ignored, the phase being ground");
  world.imuAccel = 0.1f;
  while (board->log.air() && fakeNow < 194000) {
    board->flight.loop();
    ++fakeNow;
  }
  const uint32_t endedMs = fakeNow;
  check(!board->log.air() && endedMs < 190000, "boot-air ended at rest, between two cycles");
  runUntil(*board, 198000);
  gapsBetween(endedMs + 100, 195000, least, most, count);
  check(count > 20 && most <= 60, "the fixed gap is back as soon as boot-air ends");
}

// Boot-air transmits at the air's gap, as it logs (decided 2026-11-16). Left still it ends at rest
// 3 min in (kAirMinMs) and the next packets wait the ground's 60 s; flown out of it the gap stays the
// air's
static void testBootAirTransmitGap()
{
  std::unique_ptr<Board> board = boot(0xFFFFFFFF);
  while (board->log.air() && fakeNow < 200000) {
    board->flight.loop();
    ++fakeNow;
  }
  const uint32_t endedMs = fakeNow;
  runUntil(*board, endedMs + 130000);
  uint32_t most = 0, count = 0;
  bool paced = true;
  for (size_t i = 1; i < world.txStart.size() && world.txStart[i] < endedMs; ++i) {
    most = std::max(most, world.txStart[i] - world.txEnd[i - 1]);
    paced = paced && onTime(i, 1000);
    ++count;
  }
  printf("     boot-air ended at %u ms, %u gaps before it, the longest %u ms\n", static_cast<unsigned int>(endedMs),
         static_cast<unsigned int>(count), static_cast<unsigned int>(most));
  check(endedMs >= ChipSatConfig::kAirMinMs && endedMs < ChipSatConfig::kAirMinMs + 2000 && count >= (ChipSatConfig::kSlottedDownlink ? 21U : 100U) && paced,
        "boot-air, still: a packet every air gap (1 s) until it ends at rest, 3 min in");
  const size_t next = txAfter(endedMs);
  bool ground = next > 0 && next + 1 < world.txStart.size();
  for (size_t i = next; ground && i <= next + 1; ++i) {
    const uint32_t gap = world.txStart[i] - world.txEnd[i - 1];
    printf("     %u ms after boot-air ended: a packet %u ms after the last\n", static_cast<unsigned int>(world.txStart[i] - endedMs),
           static_cast<unsigned int>(gap));
    ground = gap >= 60000 && onTime(i, 60000);
  }
  check(ground, "after bootairend the next packets go at the ground gap (60 s)");

  board = boot(11000);   // the drone starts and climbs at 10 s, still in boot-air
  runUntil(*board, 40000);
  paced = true;
  count = 0;
  for (size_t i = 1; i < world.txStart.size(); ++i) {
    paced = paced && onTime(i, 1000);
    ++count;
  }
  check(captured.find(": now phase=1") != std::string::npos && board->log.air() && count >= (ChipSatConfig::kSlottedDownlink ? 4U : 20U) && paced,
        "boot-air into the air: a packet every air gap throughout");
}

// an erase that never finishes stops logging for the boot, said once. Steady readings fill a page
// in kLogPageMaxWaitMs, so the erase ahead of sector 2 comes about 32 s in
static void testStuckErase()
{
  std::unique_ptr<Board> board = boot(0xFFFFFFFF);
  nextEraseHangs = true;
  runUntil(*board, 40000);
  const int programsThen = programs;
  check(board->log.stopped(), "an erase past its timeout stops the log");
  runUntil(*board, 50000);
  check(countOf(": stopped records=") == 1, "said once on the console as stopped");
  check(countOf(": full") == 0 && countOf("full=") == 0 && countOf(" stopped=1") == 0, "never called full, and not stopped at boot");
  check(programs == programsThen, "nothing programmed after it stopped");
}

// The air at SF12 with no gap: on air 3187 ms of every cycle (config.h), the way the new boards fly.
// Every 50 ms record still has to reach the chip and the IMU has to be read through each
// transmission. The drone keeps flying, so the board stays in the air throughout
static void testBackToBackSf12()
{
  std::unique_ptr<Board> board = boot(40000);
  world.toaMs = 3187;
  auto &settings = const_cast<ChipSatSettings::Settings &>(ChipSatSettings::active());
  settings.transmit[static_cast<size_t>(ChipSatApp::Phase::Air)].fixedMs = 0;
  runUntil(*board, 200000);

  uint32_t records = 0, imuValid = 0, worstGap = 0, last = 0;
  for (const LogRecord &record : recordsIn(memory)) {
    if (record.type != ChipSatApp::kLogTypePacket || record.uptimeMs < 45000 || record.uptimeMs > 195000) {
      continue;
    }
    ++records;
    imuValid += record.packet.sensorValidity & 1;
  }
  const std::vector<uint32_t> ups = packetUptimes();
  for (uint32_t up : ups) {
    if (up >= 45000 && up <= 195000) {
      worstGap = last ? std::max(worstGap, up - last) : 0;
      last = up;
    }
  }
  const size_t packets = txAfter(45000) < world.txStart.size() ? world.txStart.size() - txAfter(45000) : 0;
  printf("     45-195 s: %u records, IMU valid on %u, worst gap %u ms, %u packets, dropped %u\n",
         static_cast<unsigned int>(records), static_cast<unsigned int>(imuValid),
         static_cast<unsigned int>(worstGap), static_cast<unsigned int>(packets),
         static_cast<unsigned int>(board->log.dropped()));
  check(packets >= (ChipSatConfig::kSlottedDownlink ? 18U : 40U), "back to back at SF12: a packet about every 3.2 s, or one a slot");
  check(board->log.dropped() == 0 && records >= 2990 && worstGap <= 60, "back to back at SF12: every 50 ms record is on the chip");
  check(imuValid == records, "back to back at SF12: the IMU is read through every transmission");
}

// this boot's system records on the chip, as source, what, part, reason, count
struct SystemRecord
{
  uint8_t source, what, part, reason;
  uint16_t count;
  uint32_t detail;
};

static std::vector<SystemRecord> systemOnChip()
{
  std::vector<SystemRecord> out;
  for (const LogRecord &r : recordsIn(memory)) {
    if (r.type == ChipSatApp::kLogTypeEvent && r.eventKind == ChipSatApp::kLogEventSystem) {
      out.push_back({r.eventData[1], r.eventData[2], r.eventData[3], r.eventData[4],
                     static_cast<uint16_t>(r.eventData[5] | r.eventData[6] << 8),
                     static_cast<uint32_t>(r.eventData[15] | r.eventData[16] << 8 | r.eventData[17] << 16 |
                                           static_cast<uint32_t>(r.eventData[18]) << 24)});
    }
  }
  return out;
}

static bool onChip(uint8_t source, uint8_t what, uint8_t part, uint8_t reason)
{
  for (const SystemRecord &r : systemOnChip()) {
    if (r.source == source && r.what == what && r.part == part && r.reason == reason && r.count > 0) {
      return true;
    }
  }
  return false;
}

// A reflash leaves the IMU as it was, so it gets its NRST before Wire starts and before it is started
static void testImuPinAtBoot()
{
  std::unique_ptr<Board> board = boot(0xFFFFFFFF);
  check(world.boot == "pin" + std::to_string(ChipSatLog::kWhyBoot) + " wire imu ", "boot: IMU pin reset, then Wire, then the IMU's begin");
}

// The ground app reads which level and frequency a board was built with off this line. Run with
// -DCHIPSAT_RADIO_FREQUENCY_MHZ=903.5 as well; not another log level, the other checks read its lines
static void testStartLine()
{
  std::unique_ptr<Board> board = boot(0xFFFFFFFF);
  char want[64];
  snprintf(want, sizeof want, ": start log=%d mhz=%.3f\r\n", CHIPSAT_LOG_LEVEL, static_cast<double>(ChipSatConfig::kRadioFrequencyMhz));
  printf("%s", captured.substr(0, captured.find('\n') + 1).c_str());
  // the cycle count goes on from the boot before, a test process is one board
  check(captured.rfind("I BOOT 0 c", 0) == 0 && captured.find(want) + strlen(want) == captured.find('\n') + 1,
        "boot: the first line says the log level and the frequency");
}

// The IMU's reports stop on the ground: the ladder's steps reach the chip, and the console as before
static void testSystemSensor()
{
  using namespace ChipSatLog;
  std::unique_ptr<Board> board = boot(0xFFFFFFFF);
  world.imuStopsAtMs = 40000;
  runUntil(*board, 120000);
  check(onChip(kSourceSensor, kSensorRetry, kPartImu, kWhySilent) && onChip(kSourceSensor, kSensorReset, kPartImu, kWhySilent),
        "sensor: the IMU's retry and soft reset are on the chip, on the ground");
  check(countOf("recover step=retry reason=silent") > 0 && countOf("recover step=reset how=softreset") > 0,
        "sensor: and on the console as before");
}

// The end of the boot-air at 3 min, and the take-off after it
static void testSystemPhase()
{
  using namespace ChipSatLog;
  std::unique_ptr<Board> board = boot(200100);
  runUntil(*board, 210000);
  check(onChip(kSourcePhase, kPhaseBootAirEnd, kPartImu, kWhyQuiet), "phase: boot-air ending at rest is on the chip");
  check(onChip(kSourcePhase, kPhaseToAir, kPartImu, kWhyMotionHint) || onChip(kSourcePhase, kPhaseToAir, kPartEnv, kWhyClimb),
        "phase: the take-off on the hint or the climb is on the chip");
}

// A radio that refuses to start: set up again once, then the packet is lost. From 50 s on, boot-air's
// packets every second
static void testSystemRadio()
{
  using namespace ChipSatLog;
  std::unique_ptr<Board> board = boot(0xFFFFFFFF);
  runUntil(*board, 50000);
  world.startFails = true;
  runUntil(*board, 140000);
  check(onChip(kSourceRadio, kRadioResetup, kPartRadio, kWhySetupOk) &&
        onChip(kSourceRadio, kRadioTxFail, kPartRadio, kWhyStartRefused),
        "radio: the set up again and the refused start are on the chip");
  check(countOf(": done ok=0") > 0, "radio: the console still says the TX failed");
}

// The HSE32 runs off the TCXO, whose voltage only the radio sets: the clock moves over after the radio
// is set up and back to MSI before each set up again, and a lost clock is said once
static void testClockAroundRadio()
{
  std::unique_ptr<Board> board = boot(0xFFFFFFFF);
  check(world.clock == "mrh" && countOf(": clock src=hse32 mhz=32\r\n") == 1,
        "clock: MSI, the radio, then the HSE32, and the boot line says so");
  runUntil(*board, 50000);
  world.startFails = true;
  runUntil(*board, 60000);
  world.startFails = false;
  bool paired = world.clock.size() >= 6 && world.clock.size() % 3 == 0;
  for (size_t at = 0; paired && at < world.clock.size(); at += 3) {
    paired = world.clock.compare(at, 3, "mrh") == 0;
  }
  printf("     clock %s\n", world.clock.c_str());
  check(paired, "clock: every radio set up again has MSI before it and the HSE32 after");
  world.clock += 'x';
  world.clockLost = "css";
  runUntil(*board, 70000);
  check(countOf(": clock src=msi mhz=32 lost=css\r\n") == 1, "clock: the CSS fallback is on the console once");
}

// Off the air records come at the faster of the ground gap and the air's fixed gap, and the ground
// keeps one per its own gap (0 every record). Board 18 at 20 ms ground, 100 s air made one per 100 s
static void testGroundGapRules()
{
  ChipSatSettings::Rate &ground = logRate(ChipSatApp::Phase::Ground);
  ChipSatSettings::Rate &air = logRate(ChipSatApp::Phase::Air);
  const ChipSatSettings::Rate groundWas = ground, airWas = air;
  struct Case { uint32_t groundMs, airMs; };
  for (Case c : {Case{20, 100000}, Case{0, 100000}}) {
    // setup() reads the defaults again, and the ground gap moves at the first cycle, a second in
    std::unique_ptr<Board> board = boot(0xFFFFFFFF);
    ground.fromSoc = air.fromSoc = false;
    ground.fixedMs = c.groundMs;
    air.fixedMs = c.airMs;
    runUntil(*board, 225000);   // the ring holds the last 580 back
    uint32_t least, most, count;
    gapsBetween(62000, 182000, least, most, count);
    if (c.groundMs == 20) {
      check(count >= 5900 && count <= 6000 && most <= 25 && board->log.dropped() == 0,
            "ground 20 ms, air 100 s: two minutes on the ground are about 6000 records, one per 20 ms");
    } else {
      check(count >= 2350 && count <= 2400 && least >= 45 && most <= 55 && board->log.dropped() == 0,
            "ground 0, air 100 s: two minutes on the ground are one record per IMU reading");
    }
  }

  std::unique_ptr<Board> board = boot(280000);   // boot-air over at 3 min, then the ground
  ground.fromSoc = air.fromSoc = false;
  ground.fixedMs = 10000;
  air.fixedMs = 50;
  runUntil(*board, 290000);
  uint32_t least, most, count;
  gapsBetween(190000, 280000 - 31000, least, most, count);
  check(count >= 4 && least >= 10000 && most <= 10100, "ground 10 s, air 50 ms: one record per 10 s on the chip on the ground");
  gapsBetween(280000 - 28000, 288000, least, most, count);
  check(count > 700 && most <= 60 && board->log.dropped() == 0, "ground 10 s, air 50 ms: the take-off writes the last 30 s at 50 ms");
  ground = groundWas;
  air = airWas;
}

// Board 18 on 2026-11-06, ground 0 and air 200 s, pulled 9 s after boot-air ended: nothing on the chip
// but its events, because the ground held every record in RAM until 580 were pending. With a ground
// gap of 0 they go to the chip as they come
static void testGroundZeroReachesTheChipAtOnce()
{
  ChipSatSettings::Rate &ground = logRate(ChipSatApp::Phase::Ground);
  ChipSatSettings::Rate &air = logRate(ChipSatApp::Phase::Air);
  const ChipSatSettings::Rate groundWas = ground, airWas = air;
  std::unique_ptr<Board> board = boot(0xFFFFFFFF);
  ground.fromSoc = air.fromSoc = false;
  ground.fixedMs = 0;
  air.fixedMs = 200000;
  // boot-air over at 3 min. With slots no packet moves the pages along, so the last can wait its 2 s
  runUntil(*board, ChipSatConfig::kSlottedDownlink ? 221100 + ChipSatConfig::kLogPageMaxWaitMs : 222000);
  uint32_t least, most, count;
  gapsBetween(211000, 221000, least, most, count);
  check(count >= 190 && most <= 60, "ground 0: the last 10 s are on the chip already, one record per IMU reading");
  ground = groundWas;
  air = airWas;
}

// when the IMU went to 1 Hz after the flight: the landing
static uint32_t landedMs()
{
  for (const auto &i : world.intervals) {
    if (i.first > 70000 && i.second == ChipSatConfig::kImuGroundIntervalMs) {
      return i.first;
    }
  }
  return 0;
}

// Up at 60 s, down at 230 s, still from there: the landing 30 s after that, past the air's 3 min.
// Fixes from fixFromMs with hAcc around haccMm
static std::unique_ptr<Board> flyAndLand(uint32_t fixFromMs, uint32_t haccMm)
{
  std::unique_ptr<Board> board = boot(60100);
  world.landAtMs = 230000;
  world.fixFromMs = fixFromMs;
  world.fixHaccMm = haccMm;
  return board;
}

static ChipSatSettings::Rate &transmitRate(ChipSatApp::Phase phase)
{
  auto &settings = const_cast<ChipSatSettings::Settings &>(ChipSatSettings::active());
  return settings.transmit[static_cast<size_t>(phase)];
}

static size_t occurrences(const std::string &in, const char *text)
{
  size_t n = 0;
  for (size_t at = in.find(text); at != std::string::npos; at = in.find(text, at + 1)) {
    ++n;
  }
  return n;
}

// A packet's position in degrees x 10^7. A 2.7.2 one comes back out of 24 bits to the fake's 0.0001 degree
#if CHIPSAT_BOARD == CHIPSAT_BOARD_V272
static int32_t e7Of(const uint8_t *bits24, double rangeDegrees)
{
  const int32_t raw = static_cast<int32_t>(static_cast<uint32_t>(bits24[0] | bits24[1] << 8 | bits24[2] << 16) << 8) >> 8;
  return static_cast<int32_t>(lround(raw * rangeDegrees * 1e4 / 8388608.0)) * 1000;
}
static int32_t latOf(const ChipSatTelemetry::TelemetryPacket &p) { return e7Of(p.latitude24, 90.0); }
static int32_t lonOf(const ChipSatTelemetry::TelemetryPacket &p) { return e7Of(p.longitude24, 180.0); }
#else
static int32_t latOf(const ChipSatTelemetry::TelemetryPacket &p) { return p.latitudeE7; }
static int32_t lonOf(const ChipSatTelemetry::TelemetryPacket &p) { return p.longitudeE7; }
#endif

// the packets that went out after ms
static std::vector<ChipSatTelemetry::TelemetryPacket> sentAfter(uint32_t ms)
{
  std::vector<ChipSatTelemetry::TelemetryPacket> out;
  for (size_t i = txAfter(ms); i < world.sent.size(); ++i) {
    ChipSatTelemetry::TelemetryPacket p;
    memcpy(&p, world.sent[i].data(), sizeof p);
    out.push_back(p);
  }
  return out;
}

// The board has booted on the defaults and the parked fields are changed under it, as logRate does
static void parked(uint32_t wakeMs, uint16_t every)
{
  auto &settings = const_cast<ChipSatSettings::Settings &>(ChipSatSettings::active());
  settings.parkedWakeMs = wakeMs;
  settings.parkedFixEvery = every;
}

// The four times in the settings, in seconds, changed under a board that booted on the defaults
static void times(uint16_t airMinS, uint16_t fixFirstS, uint16_t fixMoreS, uint16_t parkedFixS)
{
  auto &settings = const_cast<ChipSatSettings::Settings &>(ChipSatSettings::active());
  settings.airMinS = airMinS;
  settings.fixFirstS = fixFirstS;
  settings.fixMoreS = fixMoreS;
  settings.parkedFixS = parkedFixS;
}

// the uptime of the first console line holding text after from, 0 if none
static uint32_t lineMs(const char *text, size_t from)
{
  const size_t at = captured.find(text, from);
  if (at == std::string::npos) {
    return 0;
  }
  const size_t start = captured.rfind('\n', at) + 1;
  return static_cast<uint32_t>(atol(captured.c_str() + captured.find(' ', captured.find(' ', start) + 1)));
}

static uint32_t systemDetail(uint8_t what, uint8_t reason)
{
  uint32_t detail = 0xFFFFFFFF;
  for (const SystemRecord &r : systemOnChip()) {
    if (r.source == ChipSatLog::kSourcePhase && r.what == what && r.reason == reason) {
      detail = r.detail;
    }
  }
  return detail;
}

// The fix to hold (the user, 2026-11-30): the first good one no sooner than 30 s after landing and
// within 5 min of it, then up to 5 min from it for two more, not necessarily in a row, the best of
// them held. None in 5 min parks holding no position: its packets 0, 0 with the GPS bit clear
static void testFixToHold()
{
  using namespace ChipSatLog;
  const uint32_t wakeMs = ChipSatSettings::parkedWakeMs(ChipSatSettings::active());
  std::unique_ptr<Board> board = flyAndLand(100000, 5000);
  runUntil(*board, 340000);
  const uint32_t landed = landedMs();
  const uint32_t good = world.standbyMs;
  printf("     landed %u ms, parked %u ms\n", static_cast<unsigned int>(landed), static_cast<unsigned int>(good));
  check(landed > 255000 && landed < 265000, "landing 30 s after the board came to rest");
  check(world.standbys == 1 && good >= landed + 32000 && good <= landed + 34000,
        "5 m fixes all along: parked on the third, the first 30 s after landing");
  // the mock's hAcc is 5 m plus 100 mm for each second past a multiple of five
  uint32_t bestSecond = 0;
  for (uint32_t second = good / 1000 - 2; second <= good / 1000; ++second) {
    bestSecond = bestSecond == 0 || second % 5 < bestSecond % 5 ? second : bestSecond;
  }
  runUntil(*board, good + wakeMs + 10000);
  const std::vector<ChipSatTelemetry::TelemetryPacket> sent = sentAfter(good);
  check(!sent.empty() && latOf(sent[0]) == 370000000 + static_cast<int32_t>(bestSecond) * 1000 &&
        !(sent[0].sensorValidity & ChipSatTelemetry::kGPSValidBit) &&
        systemDetail(kPhaseAsleep, kWhyGoodFix) == 5000 + (bestSecond % 5) * 100,
        "the best of the three is held, sent with the GPS bit clear, its hAcc in the asleep event");

  board = flyAndLand(100000, 5000);
  world.fixMissingMs = good - good % 1000 - 1000;   // the second of the three
  runUntil(*board, 340000);
  check(world.standbys == 1 && world.standbyMs >= good - good % 1000 + 1000 && world.standbyMs < good - good % 1000 + 2000,
        "a second missing between them: parked a second later, the three need not be in a row");

  const uint32_t late = (landed / 1000 + 240) * 1000;
  board = flyAndLand(late, 5000);
  runUntil(*board, late + 5000);
  check(world.standbys == 1 && world.standbyMs >= late + 2000 && world.standbyMs < late + 3000,
        "the first fix 4 min after landing: within the 5 min, parked on the third");

  const uint32_t one = (landed / 1000 + 60) * 1000;
  board = flyAndLand(one, 5000);
  world.noFixFromMs = one + 500;   // one good fix, then NAV-PVTs with none
  runUntil(*board, one + 299000);
  check(world.standbys == 0, "one fix and none after: still looking 299 s after it");
  runUntil(*board, one + 320000 + wakeMs);
  const std::vector<ChipSatTelemetry::TelemetryPacket> oneSent = sentAfter(world.standbyMs);
  check(world.standbys == 1 && world.standbyMs >= one + 300000 && world.standbyMs < one + 301000 && !oneSent.empty() &&
        latOf(oneSent[0]) == 370000000 + static_cast<int32_t>(one / 1000) * 1000 &&
        systemDetail(kPhaseAsleep, kWhyGoodFix) == 5000 + (one / 1000 % 5) * 100,
        "parked 5 min after it, holding that one");

  board = flyAndLand(100000, 30000);
  runUntil(*board, landed + 299000);
  check(world.standbys == 0, "30 m fixes: none good, still looking at 299 s");
  runUntil(*board, landed + 320000 + wakeMs);
  const std::vector<ChipSatTelemetry::TelemetryPacket> none = sentAfter(world.standbyMs);
  bool zero = !none.empty();
  for (const ChipSatTelemetry::TelemetryPacket &p : none) {
    zero = zero && latOf(p) == 0 && lonOf(p) == 0 && p.gpsAltitudeMSLmm == 0 &&
           !(p.sensorValidity & ChipSatTelemetry::kGPSValidBit);
  }
  check(world.standbys == 1 && world.standbyMs >= landed + 300000 && world.standbyMs < landed + 302000 &&
        onChip(kSourcePhase, kPhaseAsleep, kPartGps, kWhyNoFix), "parked 5 min after landing, the asleep event saying nofix");
  check(zero, "and its packets carry 0, 0 with the GPS bit clear, no position, not a point");
}

// A first trusted fix goes out at once, not at the next 60 s ground packet (the user, 2026-12-11), and a
// fix that holds doesn't keep forcing packets
static void testFixSentAtOnce()
{
  std::unique_ptr<Board> board = boot(0xFFFFFFFF);
  world.fixFromMs = 200000;
  runUntil(*board, 230000);
  uint32_t first = 0;
  size_t within = 0;
  for (uint32_t t : world.txStart) {
    if (t >= 200000 && first == 0) {
      first = t;
    }
    within += t >= 200000 && t < 215000 ? 1 : 0;
  }
  printf("     first fix at 200000 ms, packet at %u ms, %u packets in the next 15 s\n", static_cast<unsigned int>(first),
         static_cast<unsigned int>(within));
  check(first >= 200000 && first <= slotFrom(202500), "a first fix goes out within about 2 s, whatever the ground rate");
  check(within <= 2, "a fix that holds forces no more packets");
}

// A board that never flew lands too (the user, 2026-11-30). Lying still after boot-air with fixes to
// be had it parks on its third, 30 s after; with none it parks 5 min after landing, holding no
// position. The phase stays the ground, so the landing makes no packet due
static void testPadLanding()
{
  using namespace ChipSatLog;
  const uint32_t wakeMs = ChipSatSettings::parkedWakeMs(ChipSatSettings::active());
  std::unique_ptr<Board> board = boot(0xFFFFFFFF);
  world.fixFromMs = 0;
  runUntil(*board, 250000 + wakeMs);
  printf("     pad, fixes to be had: parked %u ms\n", static_cast<unsigned int>(world.standbyMs));
  check(captured.find(": now phase=") == std::string::npos && systemDetail(kPhaseToGround, kWhyPad) == kWhyQuiet &&
        onChip(kSourcePhase, kPhaseAsleep, kPartGps, kWhyGoodFix),
        "pad: landed as boot-air ends at rest, said as toground pad, the phase unchanged, parked holding a fix");
  check(world.standbys == 1 && world.standbyMs >= 211000 && world.standbyMs <= 216000,
        "parked on the third fix, about 213 s in (boot-air's 3 min, then 30 s to the first fix)");

  board = boot(0xFFFFFFFF);
  runUntil(*board, 475000);
  check(world.standbys == 0, "pad, no fix: still looking at 475 s");
  runUntil(*board, 510000 + wakeMs);
  const std::vector<ChipSatTelemetry::TelemetryPacket> sent = sentAfter(world.standbyMs);
  bool zero = !sent.empty();
  for (const ChipSatTelemetry::TelemetryPacket &p : sent) {
    zero = zero && latOf(p) == 0 && lonOf(p) == 0 && !(p.sensorValidity & ChipSatTelemetry::kGPSValidBit);
  }
  check(world.standbys == 1 && world.standbyMs >= 479000 && world.standbyMs <= 483000 &&
        onChip(kSourcePhase, kPhaseAsleep, kPartGps, kWhyNoFix) && zero,
        "and parked 5 min after landing with no position: nofix, packets 0, 0 with the GPS bit clear");
}

// Flown, landed at 260 s, parked on its third fix about 32 s later, on the parked fields given (0 is
// the default). The watchdog is watched from the return on
static std::unique_ptr<Board> asleep(uint32_t wakeMs = 0, uint16_t every = 0)
{
  std::unique_ptr<Board> board = flyAndLand(100000, 5000);
  parked(wakeMs, every);
  runUntil(*board, 340000);
  world.asleepFromMs = fakeNow;
  world.longestUnfedMs = 0;
  world.sleeps.clear();
  world.sleepsWithRing = world.sleepsFlashOn = world.sleepsAwakeParts = 0;
  return board;
}

// The times set in the settings instead of the defaults. Up at 60 s and down at 70 s, an air minimum of
// 60 s lands it at about 120 s, where the default 3 min would hold it to 240 s. Landed with no good
// fix, a first fix time of 2 min parks it 2 min after landing and 7 min holds it 7; one fix and none
// after, a more fixes time of 1 min parks it a minute after that one. Parked with no fix to be had, a
// search of 30 s lasts 30 s
static void testSetTimes()
{
  std::unique_ptr<Board> board = boot(60100);
  times(60, 0, 0, 0);
  world.landAtMs = 70000;
  runUntil(*board, 200000);
  const uint32_t short60 = landedMs();
  board = boot(60100);
  world.landAtMs = 70000;
  runUntil(*board, 300000);
  const uint32_t short180 = landedMs();
  printf("     up 60 s, down 70 s: landed %u ms with an air minimum of 60 s, %u ms with the default\n",
         static_cast<unsigned int>(short60), static_cast<unsigned int>(short180));
  check(short60 >= 119000 && short60 <= 123000 && short180 >= 239000 && short180 <= 243000,
        "an air minimum of 60 s lands a short flight a minute after it went up, not 3 min");

  board = flyAndLand(100000, 30000);
  times(0, 120, 0, 0);
  runUntil(*board, 400000);
  const uint32_t landed = landedMs();
  const uint32_t first120 = world.standbyMs;
  board = flyAndLand(100000, 30000);
  times(0, 420, 0, 0);
  runUntil(*board, landed + 400000);
  const bool lookingAt400 = world.standbys == 0;
  runUntil(*board, landed + 425000);
  printf("     no good fix: parked %u ms after landing with 120 s, %u ms with 420 s\n",
         static_cast<unsigned int>(first120 - landed), static_cast<unsigned int>(world.standbyMs - landed));
  check(first120 >= landed + 120000 && first120 < landed + 122000 && lookingAt400 && world.standbys == 1 &&
        world.standbyMs >= landed + 420000 && world.standbyMs < landed + 422000,
        "a first fix time of 2 min parks with no fix 2 min after landing, 7 min holds it to 7");

  for (uint16_t s : {1, 30}) {
    board = flyAndLand(1000, 5000);
    times(0, s, 0, 0);
    runUntil(*board, landed + 40000);
    printf("     a first fix time of %u s, good fixes all along: parked %u ms after landing\n", static_cast<unsigned int>(s),
           static_cast<unsigned int>(world.standbyMs - landed));
    check(world.standbys == 1 && countOf(" asleep fixes=3 ") == 1 && world.standbyMs <= landed + 34000,
          "a first fix time no fix counts within still gets the fix there is before it parks");
  }
  board = flyAndLand(100000, 30000);
  times(0, 1, 0, 0);
  runUntil(*board, landed + 40000);
  check(world.standbys == 1 && world.standbyMs >= landed + 31000 && world.standbyMs < landed + 33000,
        "and with none good it parks at 31 s");

  const uint32_t one = (landed / 1000 + 60) * 1000;
  board = flyAndLand(one, 5000);
  times(0, 0, 60, 0);
  world.noFixFromMs = one + 500;
  runUntil(*board, one + 120000);
  check(world.standbys == 1 && world.standbyMs >= one + 60000 && world.standbyMs < one + 61000,
        "a more fixes time of 1 min: one fix and none after parks a minute after it, holding that one");

  board = asleep(20000, 3);
  times(0, 0, 0, 30);
  world.noFixFromMs = fakeNow;
  const size_t searchesBefore = world.searches.size();
  runUntil(*board, fakeNow + 300000);
  bool bounded = world.searches.size() >= searchesBefore + 3;
  for (size_t i = searchesBefore; i < world.searches.size(); ++i) {
    bounded = bounded && world.searches[i] >= 30000 && world.searches[i] <= 30010;
  }
  check(bounded, "a parked search of 30 s with no fix to be had lasts 30 s, every third wake");
  times(0, 0, 0, 0);
  parked(0, 0);
}

// Parked with a fix held and the settings' parked fields 0, so their defaults: left one wake past the
// first GPS search, a wake each parked wake interval, one packet and one record each with the held
// position and the GPS bit clear. The GPS stays in standby but on the search wake, which finds a fresh
// fix in a second or so. Stop1 between, 29 s at a time with the gauge and a barometer reading after each,
// everything off
static void testAsleep()
{
  const uint32_t wakeMs = ChipSatSettings::parkedWakeMs(ChipSatSettings::active());
  const uint16_t every = ChipSatSettings::parkedFixEvery(ChipSatSettings::active());
  const uint32_t runMs = (every + 1) * wakeMs;
  std::unique_ptr<Board> board = flyAndLand(100000, 5000);
  runUntil(*board, 340000);
  const uint32_t landed = landedMs();
  const uint32_t asleepMs = world.standbyMs;
  const std::vector<uint32_t> fall = packetsIn(world.chipAtStandby, 62000, landed - 1000);
  uint32_t worst = 0;
  for (size_t i = 1; i < fall.size(); ++i) {
    worst = std::max(worst, fall[i] - fall[i - 1]);
  }
  printf("     fall on the chip at standby: %u records, worst gap %u ms\n", static_cast<unsigned int>(fall.size()),
         static_cast<unsigned int>(worst));
  check(fall.size() >= (landed - 1000 - 62000) / 50 && worst <= 50, "the whole fall, every 50 ms, is on the chip before anything sleeps");

  const size_t capturedAt = captured.size();
  world.asleepFromMs = fakeNow;
  world.sleeps.clear();
  const size_t searchesBefore = world.searches.size();
  runUntil(*board, asleepMs + runMs);
  check(captured.find("recover", capturedAt) == std::string::npos && world.boot.find("pin1 ") == std::string::npos &&
        world.gpsTouchedAsleep == 0, "parked to a wake past the search: Health touched nothing, no pin reset, the GPS left alone in standby");

  const std::vector<ChipSatTelemetry::TelemetryPacket> sent = sentAfter(asleepMs);
  const int32_t heldLat = sent.empty() ? 0 : latOf(sent[0]);
  size_t freshAt = sent.size();
  bool held = sent.size() >= every;
  for (size_t i = 0; i < sent.size(); ++i) {
    const bool valid = sent[i].sensorValidity & ChipSatTelemetry::kGPSValidBit;
    if (valid && freshAt == sent.size()) {
      freshAt = i;
    } else {
      held = held && !valid && latOf(sent[i]) == (i < freshAt ? heldLat : latOf(sent[freshAt]));
    }
  }
  check(held && freshAt == every - 1u && latOf(sent[every - 1u]) > heldLat,
        "default search wake: the wakes before carry the held position, GPS bit clear, the search wake a fresh fix, GPS valid, held after it");

  uint32_t least = 0xFFFFFFFF, most = 0;
  bool moved = false;
  const size_t first = txAfter(asleepMs);
  for (size_t i = first + 1; i < world.txStart.size(); ++i) {
    const uint32_t gap = world.txStart[i] - world.txEnd[i - 1];
    least = std::min(least, gap);
    most = std::max(most, gap);
    moved = moved || gap != world.txStart[first + 1] - world.txEnd[first];
  }
  const std::vector<uint32_t> searches(world.searches.begin() + searchesBefore, world.searches.end());
  printf("     parked: %u packets, gaps %u to %u ms, %u sleeps, %u GPS searches\n", static_cast<unsigned int>(sent.size()),
         static_cast<unsigned int>(least), static_cast<unsigned int>(most), static_cast<unsigned int>(world.sleeps.size()),
         static_cast<unsigned int>(searches.size()));
  check(least >= wakeMs - ChipSatConfig::kLandedJitterMs && most <= wakeMs + ChipSatConfig::kLandedJitterMs + 1500 && moved,
        "default wake interval, give or take 2 s, not the same each time, plus the wake");
  check(searches.size() == 1 && searches[0] <= 1500, "the GPS woken once, on the search wake, on a second or so");
  check(countOf("asleep nexts=") == sent.size(), "one console line a wake");
  bool counted = true;
  for (size_t i = 1; i < sent.size(); ++i) {
    counted = counted && sent[i].packetCounter == static_cast<uint16_t>(sent[i - 1].packetCounter + 1);
  }
  check(counted, "the packet counter goes up by one a packet");

  const std::vector<uint32_t> records = packetsIn(memory, asleepMs + 1, fakeNow);
  bool ordered = records.size() == sent.size();
  for (size_t i = 1; i < records.size(); ++i) {
    ordered = ordered && records[i] > records[i - 1];
  }
  check(ordered, "parked: one record a packet, in time order on the chip");

  uint32_t longest = 0;
  size_t conversions = 0;
  for (uint32_t ms : world.sleeps) {
    longest = std::max(longest, ms);
    conversions += ms == ChipSatConfig::kEnvConversionMs ? 1 : 0;
  }
  printf("     longest Stop1 %u ms, %u barometer conversions in Stop1, longest without a feed %u ms\n",
         static_cast<unsigned int>(longest), static_cast<unsigned int>(conversions), static_cast<unsigned int>(world.longestUnfedMs));
  check(world.sleeps.size() > 100 && longest <= ChipSatConfig::kSleepMaxMs && world.starved == 0 &&
        world.longestUnfedMs < ChipSatConfig::kParkedWatchdogMs, "Stop1 29 s at a time at most, the watchdog fed inside its timeout");
  check(!world.watchdogSets.empty() && world.watchdogSets.back().second == ChipSatConfig::kParkedWatchdogMs &&
        world.watchdogSets.back().first <= asleepMs, "the watchdog at 32 s from parking on");
  // each wake reads the barometer itself, awake, in place of a chunk's
  check(conversions >= runMs / (ChipSatConfig::kLedBlinkEveryMs + 1000) - (every + 2) &&
        conversions <= runMs / (ChipSatConfig::kParkedBaroEveryChunks * ChipSatConfig::kSleepMaxMs) && countOf("watched above=") == 0,
        "a barometer reading every 30 s, every chunk, the MCU in Stop1 through its conversion; the ground still, so none watched");
  check(world.sleepsWithRing == 0 && world.sleepsFlashOn == 0 && world.sleepsAwakeParts == 0,
        "Stop1 never with the ring holding records, the chip, the IMU or the GPS awake");
  // with no boot packet the setup puts it to sleep itself
  check(world.txFromAwake == 0 && world.radioSleeps == static_cast<int>(world.txStart.size()) + (ChipSatConfig::kSlottedDownlink ? 1 : 0),
        "the radio asleep after every packet, in every state, woken for the next");
}

// The wake interval and GPS search set in the settings: a wake every 20 s, a search every third. No
// fix to be had, the search runs its 2 min on every third wake and the others leave the GPS alone,
// and every packet carries the held position with the GPS bit clear, the barometer and gauge read
// again for the packet after a search. A fix again: the next search stops at it, it replaces the
// held one, GPS valid, and the time the receiver has is anchored on the chip
static void testAsleepGps()
{
  std::unique_ptr<Board> board = asleep(20000, 3);
  const uint32_t noFixMs = fakeNow;
  world.noFixFromMs = noFixMs;
  const size_t searchesBefore = world.searches.size();
  const size_t gpsWakesBefore = world.gpsWakes.size();
  runUntil(*board, fakeNow + 600000);
  const std::vector<uint32_t> searches(world.searches.begin() + searchesBefore, world.searches.end());
  const std::vector<uint32_t> gpsWakes(world.gpsWakes.begin() + gpsWakesBefore, world.gpsWakes.end());
  bool paced = searches.size() >= 3;
  for (uint32_t ms : searches) {
    paced = paced && ms >= ChipSatConfig::kParkedFixMs && ms <= ChipSatConfig::kParkedFixMs + 10;
  }
  for (size_t i = 1; i < gpsWakes.size(); ++i) {
    paced = paced && txAfter(gpsWakes[i]) - txAfter(gpsWakes[i - 1]) == 3;
  }
  uint32_t least = 0xFFFFFFFF, most = 0;
  for (size_t i = txAfter(noFixMs) + 1; i < world.txStart.size(); ++i) {
    const bool searched = std::any_of(gpsWakes.begin(), gpsWakes.end(), [i](uint32_t g) { return g > world.txEnd[i - 1] && g < world.txStart[i]; });
    if (!searched) {
      least = std::min(least, world.txStart[i] - world.txEnd[i - 1]);
      most = std::max(most, world.txStart[i] - world.txEnd[i - 1]);
    }
  }
  printf("     no fix: %u searches, %u packets, gaps without a search %u to %u ms\n", static_cast<unsigned int>(searches.size()),
         static_cast<unsigned int>(sentAfter(noFixMs).size()), static_cast<unsigned int>(least), static_cast<unsigned int>(most));
  check(paced, "a GPS search every third wake, 2 min each with no fix, none between");
  check(least >= 18000 && most <= 23500, "a wake every 20 s give or take 2 s, as set, plus the wake");

  const std::vector<ChipSatTelemetry::TelemetryPacket> sent = sentAfter(noFixMs);
  const uint8_t bits = ChipSatTelemetry::kEnvironmentalValidBit | ChipSatTelemetry::kStateOfChargeValidBit |
                       ChipSatTelemetry::kQuaternionValidBit;
  const int32_t heldLat = sent.empty() ? 0 : latOf(sent[0]);
  bool held = sent.size() >= 10 && heldLat > 370000000 && heldLat <= 370000000 + static_cast<int32_t>(noFixMs / 1000) * 1000;
  for (const ChipSatTelemetry::TelemetryPacket &p : sent) {
    held = held && (p.sensorValidity & bits) == bits && !(p.sensorValidity & ChipSatTelemetry::kGPSValidBit) &&
           latOf(p) == heldLat;
  }
  check(held, "and every packet carries the held position, GPS invalid, barometer, gauge and IMU fresh");

  // back between two wakes, not inside a search
  const size_t sentThen = world.txStart.size();
  while (world.txStart.size() == sentThen || world.gpsOn) {
    board->flight.loop();
    ++fakeNow;
  }
  world.noFixFromMs = 0xFFFFFFFF;
  world.utcFromMs = fakeNow;
  const uint32_t backMs = fakeNow;
  const size_t searchesBack = world.searches.size();
  // up to before the next search in its turn, about 100 s on, which an earlier packet can move nearer
  runUntil(*board, fakeNow + 90000);
  const std::vector<ChipSatTelemetry::TelemetryPacket> after = sentAfter(backMs);
  size_t freshAt = after.size();
  for (size_t i = 0; i < after.size() && freshAt == after.size(); ++i) {
    freshAt = after[i].sensorValidity & ChipSatTelemetry::kGPSValidBit ? i : freshAt;
  }
  const int32_t freshLat = freshAt < after.size() ? latOf(after[freshAt]) : 0;
  bool replaced = freshAt < after.size() - 1 && freshLat > 370000000 + static_cast<int32_t>(backMs / 1000) * 1000;
  for (size_t i = 0; i < after.size(); ++i) {
    replaced = replaced && (i == freshAt || !(after[i].sensorValidity & ChipSatTelemetry::kGPSValidBit)) &&
               latOf(after[i]) == (i < freshAt ? heldLat : freshLat);
  }
  bool anchored = false;
  size_t heldRecords = 0, otherRecords = 0;
  for (const LogRecord &record : recordsIn(memory)) {
    if (record.uptimeMs < noFixMs) {
      continue;
    }
    anchored = anchored || (record.type == ChipSatApp::kLogTypeTime && record.uptimeMs >= backMs);
    if (record.type == ChipSatApp::kLogTypePacket) {
      const bool heldRecord = record.uptimeMs < backMs && latOf(record.packet) == heldLat &&
                              !(record.packet.sensorValidity & ChipSatTelemetry::kGPSValidBit);
      heldRecords += heldRecord ? 1 : 0;
      otherRecords += record.uptimeMs >= backMs ? 1 : 0;
    }
  }
  check(world.searches.size() == searchesBack + 1 && world.searches.back() <= 1500 && replaced && anchored,
        "a fix again: the next search stops at it, it replaces the held one, valid once and held after, the time on the chip");
  check(heldRecords == sentAfter(noFixMs).size() - after.size() && otherRecords == after.size(),
        "on the chip the same: one record a packet, the held position with GPS invalid until the fix");
  parked(0, 0);
}

// Parked, turned about the vertical it sleeps on: that is the heading, which the magnetometer moves
// on a still board. Tipped 30 deg it is awake at the next wake, the IMU at 20 Hz, and the fix search
// starts again, parked once more on three
static void testAsleepTilt()
{
  const uint32_t wakeMs = ChipSatSettings::parkedWakeMs(ChipSatSettings::active());
  std::unique_ptr<Board> board = asleep();
  const size_t capturedAt = captured.size();
  world.orientation = {0.0f, 0.0f, sinf(0.7854f), cosf(0.7854f)};
  const uint32_t turnedMs = fakeNow;
  runUntil(*board, fakeNow + 3 * (wakeMs + 3500));
  check(sentAfter(turnedMs).size() >= 3 && captured.find("awake phase=", capturedAt) == std::string::npos,
        "turned 90 deg about the vertical: three wakes, still parked");

  world.orientation = {sinf(0.2618f), 0.0f, 0.0f, cosf(0.2618f)};
  const uint32_t tippedMs = fakeNow;
  runUntil(*board, tippedMs + wakeMs + 3500 + 6000);
  const uint32_t degrees = systemDetail(ChipSatLog::kPhaseAwake, ChipSatLog::kWhyTilted);
  printf("     tipped 30 deg: awake, detail %u deg\n", static_cast<unsigned int>(degrees));
  check(degrees == 30 && onChip(ChipSatLog::kSourcePhase, ChipSatLog::kPhaseImuFast, ChipSatLog::kPartImu, ChipSatLog::kWhyTilted),
        "tipped 30 deg: awake at the next wake, its reason tilted and the angle, the IMU to 20 Hz");
  runUntil(*board, tippedMs + wakeMs + 3500 + 75000);
  uint32_t slowMs = 0;
  for (const auto &i : world.intervals) {
    slowMs = i.first > tippedMs && i.second == ChipSatConfig::kImuGroundIntervalMs ? i.first : slowMs;
  }
  check(slowMs != 0 && occurrences(captured.substr(capturedAt), " asleep fixes=3 ") == 1,
        "lying still again: 1 Hz after its 30 s and parked on three fixes from 30 s after that");
}

// on to the next chunk's gauge and barometer reading
static void untilChunkRead(Board &board)
{
  const size_t from = world.events.size();
  while (world.events.find('g', from) == std::string::npos) {
    board.flight.loop();
    ++fakeNow;
  }
}

// Parked with the IMU still, carried 30 m up just after a chunk's barometer reading, the worst case:
// the next one, a barometer period later, is the climb, the air without the IMU stepping up first, so
// it wakes saying climb with no wake due, and then the air's packets. Carried up at 0.4 m/s instead,
// the next reading is 12 m up, short of the climb, and the watch it starts sees the rest
static void testAsleepClimb()
{
  // a dark chunk and the LED's lit one
  const uint32_t periodMs = ChipSatConfig::kLedBlinkEveryMs;
  std::unique_ptr<Board> board = asleep();
  untilChunkRead(*board);
  world.moveAtMs = 0xFFFFFFFF;
  world.climbAtMs = fakeNow;
  world.landAtMs = 0xFFFFFFFF;
  const uint32_t climbMs = fakeNow;
  const size_t capturedAt = captured.size();
  runUntil(*board, fakeNow + periodMs + 20000);
  size_t fastTx = 0;
  for (size_t i = txAfter(climbMs) + 1; i < world.txStart.size(); ++i) {
    fastTx += world.txStart[i] - world.txEnd[i - 1] < 2000 + kSlotPeriodMs ? 1 : 0;
  }
  const uint32_t awakeMs = lineMs("awake phase=1", capturedAt);
  printf("     carried up just after a reading: awake %u ms after\n", static_cast<unsigned int>(awakeMs - climbMs));
  check(awakeMs != 0 && awakeMs - climbMs <= periodMs + 300 &&
        onChip(ChipSatLog::kSourcePhase, ChipSatLog::kPhaseAwake, ChipSatLog::kPartEnv, ChipSatLog::kWhyClimb) &&
        onChip(ChipSatLog::kSourcePhase, ChipSatLog::kPhaseToAir, ChipSatLog::kPartEnv, ChipSatLog::kWhyClimb),
        "parked, carried 30 m up with the IMU still: woken by the climb at the next barometer reading, within 30 s, into the air");
  check(!board->flash.paused() && !board->imu.sleeping() && fastTx > (ChipSatConfig::kSlottedDownlink ? 0U : 5U) && world.gpsOn,
        "and then the air: the chip, the IMU and the GPS awake, packets at the air's gap");
  check(world.watchdogMs == ChipSatConfig::kWatchdogTimeoutMs, "and the watchdog back at its awake 5 s");

  board = asleep();
  untilChunkRead(*board);
  world.sinkFromMs = fakeNow;
  world.sinkMps = -0.4f;
  const uint32_t liftMs = fakeNow;
  const size_t liftAt = captured.size();
  runUntil(*board, fakeNow + periodMs + ChipSatConfig::kParkedWatchMs + 10000);
  const uint32_t liftAwakeMs = lineMs("awake phase=1", liftAt);
  const std::string out = captured.substr(liftAt);
  printf("     lifted 0.4 m/s from just after a reading: awake %u ms after\n", static_cast<unsigned int>(liftAwakeMs - liftMs));
  check(liftAwakeMs != 0 && liftAwakeMs - liftMs <= periodMs + ChipSatConfig::kParkedWatchMs + 300 &&
        occurrences(out, "watched above=") == 1 && out.find(" air=1") != std::string::npos &&
        onChip(ChipSatLog::kSourcePhase, ChipSatLog::kPhaseAwake, ChipSatLog::kPartEnv, ChipSatLog::kWhyClimb),
        "lifted 0.4 m/s: the next reading starts a watch and the watch sees the climb, within a barometer period plus the watch");
}

// The same bus error twice between two wakes: the second writes the first one's run, with the flash
// chip powered down. It is woken for that and the board goes on sleeping
static void testAsleepRecord()
{
  std::unique_ptr<Board> board = asleep();
  const auto busError = [] {
    ChipSatLog::noteSystem(ChipSatLog::kSourceBus, ChipSatLog::kBusTimeout, ChipSatLog::kPartGauge, 0, 1000, fakeNow);
  };
  busError();
  runUntil(*board, fakeNow + 60000);
  busError();
  const uint32_t fromMs = fakeNow;
  const size_t sleeps = world.sleeps.size();
  runUntil(*board, fakeNow + 120000);
  const uint32_t sleptMs = std::accumulate(world.sleeps.begin() + sleeps, world.sleeps.end(), 0u);
  check(sleptMs + 2000 > fakeNow - fromMs && currentLog->waiting() == 0 && currentFlash->paused(),
        "a record while parked: written, then Stop1 again");
}

// Parked, the gauge is read straight out of every Stop1 chunk, before the barometer starts, and straight
// out of the Stop1 that ends in a wake, before the IMU, so a wake's packet carries a quiet reading, soc
// valid, not one taken with the IMU at 20 Hz, which here reads 10 % low. A search wake that finds no
// fix outlasts it, so that wake reads the gauge again for its packet
static void testAsleepGauge()
{
  const uint32_t wakeMs = ChipSatSettings::parkedWakeMs(ChipSatSettings::active());
  std::unique_ptr<Board> board = asleep(0, 3);
  world.gaugeSagPct = 10.0f;
  world.noFixFromMs = fakeNow;
  world.events.clear();
  const uint32_t fromMs = fakeNow;
  runUntil(*board, fakeNow + 3 * wakeMs + ChipSatConfig::kParkedFixMs + 10000);

  // from each packet to the next wake: a dark Stop1, the gauge, the barometer started, its conversion
  // in Stop1, the LED's lit Stop1, over and over, then up to two more Stop1s and the wake's own gauge
  // reading before the IMU
  size_t between = 0;
  bool paced = true;
  for (size_t t = world.events.find('t'); t != std::string::npos; t = world.events.find('t', t + 1)) {
    const size_t i = world.events.find('i', t);
    if (i == std::string::npos) {
      break;
    }
    size_t at = t + 1;
    while (world.events.compare(at, 5, "sgbss") == 0) {
      at += 5;
    }
    // with slots the jitter falls so that one wake comes due in the lit Stop1's place
    if (ChipSatConfig::kSlottedDownlink && world.events.compare(at, 5, "sgbsg") == 0) {
      at += 4;
    }
    paced = paced && at > t + 1 && i > at && i - at <= 3 && world.events.find_first_not_of('s', at) == i - 1 && world.events[i - 1] == 'g';
    ++between;
  }
  std::vector<bool> wakeRead;
  for (size_t i = world.events.find('i'); i != std::string::npos; i = world.events.find('i', i + 1)) {
    wakeRead.push_back(world.events.find('g', i) < world.events.find('t', i));
  }
  const std::vector<ChipSatTelemetry::TelemetryPacket> sent = sentAfter(fromMs);
  const auto soc = [&sent](size_t n, uint8_t x2) {
    return n < sent.size() && (sent[n].sensorValidity & ChipSatTelemetry::kStateOfChargeValidBit) && sent[n].cellPercentageX2 == x2;
  };
  printf("     parked: %u wakes, %u stretches between them, %u gauge reads in all\n", static_cast<unsigned int>(wakeRead.size()),
         static_cast<unsigned int>(between), static_cast<unsigned int>(occurrences(world.events, "g")));
  check(between >= 2 && paced,
        "between wakes the gauge and the barometer every dark Stop1, the gauge first out of it, then the barometer; the gauge first at a wake");
  check(wakeRead.size() == 3 && sent.size() == 3 && !wakeRead[0] && !wakeRead[1] && soc(0, 160) && soc(1, 160),
        "a wake's packet carries the quiet 80 %, soc valid, and the wake reads no gauge with the IMU up");
  check(wakeRead.size() == 3 && wakeRead[2] && soc(2, 140),
        "after a 2 min search the chunk's reading is too old: the gauge read again for the packet, soc still valid");

  // 2 s, so with the jitter (2 s either way) the first wake still comes inside the first Stop1, before
  // its chunk reads anything; at 3 s it hung on the jitter the park time gave
  board = flyAndLand(100000, 5000);
  parked(2000, 0);
  while (world.standbys == 0) {
    board->flight.loop();
    ++fakeNow;
  }
  world.events.clear();
  const size_t sentBefore = world.sent.size();
  runUntil(*board, fakeNow + 10000);
  const size_t woke = world.events.find('i');
  // a packet can still go out in the pass that parks, before the first wake
  const size_t at = sentBefore + std::count(world.events.begin(), world.events.begin() + std::min(woke, world.events.size()), 't');
  ChipSatTelemetry::TelemetryPacket firstWake{};
  if (at < world.sent.size()) {
    memcpy(&firstWake, world.sent[at].data(), sizeof firstWake);
  }
  check(woke != std::string::npos && woke > 0 && world.events[woke - 1] == 'g' &&
        (firstWake.sensorValidity & ChipSatTelemetry::kStateOfChargeValidBit),
        "a 2 s wake, before any chunk has read the gauge: the park's first wake reads it itself, soc valid");
  parked(0, 0);
}

// Parked with the IMU still, sinking 8 m/s: a chunk's barometer reading over 3 m below the ground keeps
// the MCU up reading it every 200 ms, and those are the descent, so it wakes saying descent
static void testAsleepDescent()
{
  std::unique_ptr<Board> board = asleep();
  world.sinkFromMs = fakeNow;
  const uint32_t sinkMs = fakeNow;
  const size_t capturedAt = captured.size();
  runUntil(*board, fakeNow + ChipSatConfig::kLedBlinkEveryMs + 20000);
  const uint32_t awakeMs = lineMs("awake phase=1", capturedAt);
  printf("     sinking from %u ms: awake %u ms after\n", static_cast<unsigned int>(sinkMs), static_cast<unsigned int>(awakeMs - sinkMs));
  check(awakeMs != 0 && awakeMs - sinkMs <= ChipSatConfig::kLedBlinkEveryMs + 3000 &&
        countOf("watched above=") == 1 &&
        onChip(ChipSatLog::kSourcePhase, ChipSatLog::kPhaseAwake, ChipSatLog::kPartEnv, ChipSatLog::kWhyDescent) &&
        onChip(ChipSatLog::kSourcePhase, ChipSatLog::kPhaseToAir, ChipSatLog::kPartEnv, ChipSatLog::kWhyDescent) &&
        !onChip(ChipSatLog::kSourcePhase, ChipSatLog::kPhaseAwake, ChipSatLog::kPartEnv, ChipSatLog::kWhyClimb),
        "parked, sinking 8 m/s with the IMU still: a barometer watch, woken by the descent, not a climb");
}

// Parked, the barometer 5 m up from one chunk on and staying there, a shelf or the weather: one
// reading over the 3 m step, so 10 s awake reading it, neither a climb nor a descent, then asleep
// again. The ground follows it meanwhile, so the chunks after don't watch again
static void testAsleepBaroStep()
{
  std::unique_ptr<Board> board = asleep();
  world.moveAtMs = 0xFFFFFFFF;
  world.landAtMs = 0xFFFFFFFF;
  world.climbM = 5.0f;
  world.climbAtMs = fakeNow + 500;
  const size_t capturedAt = captured.size();
  const size_t sleepsBefore = world.sleeps.size();
  runUntil(*board, fakeNow + 150000);
  const std::string out = captured.substr(capturedAt);
  const size_t watched = out.find("watched above=");
  const uint32_t ms = watched == std::string::npos ? 0 : static_cast<uint32_t>(atol(out.c_str() + out.find(" ms=", watched) + 4));
  printf("     a 5 m step: watched %u ms\n", static_cast<unsigned int>(ms));
  check(occurrences(out, "watched above=") == 1 && occurrences(out, " air=0") == 1 && ms >= ChipSatConfig::kParkedWatchMs &&
        ms <= ChipSatConfig::kParkedWatchMs + 300 && out.find("awake phase=") == std::string::npos,
        "a 5 m step: one 10 s watch, not the air, and the chunks after it quiet");
  check(world.sleeps.size() > sleepsBefore + 10 && world.starved == 0 && board->flash.paused(),
        "asleep again after it, the watchdog fed all through");
}

// Parked, the IMU stops answering: each wake gives it one pin reset, goes on without it and still
// sends its packet. A dead IMU never wakes the board
static void testAsleepImuDead()
{
  const uint32_t wakeMs = ChipSatSettings::parkedWakeMs(ChipSatSettings::active());
  std::unique_ptr<Board> board = asleep();
  const size_t capturedAt = captured.size();
  const uint32_t deadMs = fakeNow;
  world.imuStopsAtMs = deadMs;
  runUntil(*board, fakeNow + 5 * (wakeMs + 10000));
  const std::vector<ChipSatTelemetry::TelemetryPacket> sent = sentAfter(deadMs);
  const size_t wakes = sent.size();
  printf("     IMU dead: %u wakes, %u pin resets\n", static_cast<unsigned int>(wakes),
         static_cast<unsigned int>(occurrences(world.boot, "pin1 ")));
  check(wakes >= 4 && occurrences(world.boot, "pin1 ") == wakes,
        "IMU dead while parked: one pin reset a wake, and every wake still sends its packet");
  check(onChip(ChipSatLog::kSourceSensor, ChipSatLog::kSensorAside, ChipSatLog::kPartImu, ChipSatLog::kWhyAsleep) &&
        captured.find("recover", capturedAt) == std::string::npos && captured.find("awake phase=", capturedAt) == std::string::npos,
        "set aside on the chip, Health touching nothing, and still parked");
  check(wakes > 0 && (sent.back().sensorValidity & 0x0F) == 0 && (sent.back().sensorValidity & ChipSatTelemetry::kEnvironmentalValidBit) != 0,
        "the dead IMU's last readings are not sent as valid, the barometer's are");
}

// The LED, 1 s lit every 30 s. Awake it is turned off by the clock a second later and the loop runs
// on through the lit second, nothing waiting on it (a wait filled the GPS port and lost NAV-PVTs).
// Parked the lit second is a Stop1 of its own, the pin held high, and the 29 s dark another
static void testLed()
{
  std::unique_ptr<Board> board = boot(0xFFFFFFFF);
  size_t litPasses = 0;
  while (fakeNow < 100000) {
    board->flight.loop();
    litPasses += world.ledLit ? 1 : 0;
    ++fakeNow;
  }
  // a packet's wait holds the off back, as it did any blink; the pin is low through it (Led::transmitStarted)
  const uint32_t slackMs = world.toaMs + 100;
  bool paced = world.blinks.size() >= 3;
  uint32_t litMs = 0;
  for (size_t i = 0; i < world.blinks.size(); ++i) {
    const World::Blink &b = world.blinks[i];
    const uint32_t lit = b.offMs - b.onMs;
    litMs += lit;
    paced = paced && b.offMs != 0 && b.sleptMs == 0 && lit >= ChipSatConfig::kLedBlinkMs && lit <= ChipSatConfig::kLedBlinkMs + slackMs;
    if (i > 0) {
      const uint32_t gap = b.onMs - world.blinks[i - 1].onMs;
      paced = paced && gap >= ChipSatConfig::kLedBlinkEveryMs && gap <= ChipSatConfig::kLedBlinkEveryMs + slackMs;
    }
  }
  printf("     awake: %u blinks, %u ms lit, %u loop passes lit\n", static_cast<unsigned int>(world.blinks.size()),
         static_cast<unsigned int>(litMs), static_cast<unsigned int>(litPasses));
  check(paced, "awake: lit 1 s every 30 s, off again by the clock, never a Stop1");
  check(litPasses * 2 >= litMs, "awake: the loop keeps running while it is lit, nothing waits on the LED");

  board = asleep();
  const uint32_t fromMs = fakeNow;
  runUntil(*board, fromMs + 300000);
  size_t blinks = 0;
  uint32_t awakeLitMs = 0;
  bool parkedPaced = true;
  for (const World::Blink &b : world.blinks) {
    if (b.onMs < fromMs || b.offMs == 0) {
      continue;
    }
    ++blinks;
    const uint32_t lit = b.offMs - b.onMs;
    awakeLitMs += lit - std::min(lit, b.sleptMs);
    parkedPaced = parkedPaced && lit <= ChipSatConfig::kLedBlinkMs + 50 && b.sleptMs > 0;   // a wake can cut one short
  }
  printf("     parked: %u blinks, %u ms of them lit and awake\n", static_cast<unsigned int>(blinks), static_cast<unsigned int>(awakeLitMs));
  check(blinks >= 8 && parkedPaced && awakeLitMs <= blinks * 50,
        "parked: each 1 s lit is a Stop1 of its own with the pin high, not a wait awake");

  board = asleep(10000);
  const size_t before = world.blinks.size();
  runUntil(*board, fakeNow + 120000);
  check(world.blinks.size() >= before + 3, "parked with a wake every 10 s: it still blinks");
  parked(0, 0);
}

// A ground rate of 0 in both slots: back to back and every reading on the ground, but parked the
// wakes go at the parked wake interval, which is no longer the ground's (the user, 2026-11-30)
static void testAsleepGroundZero()
{
  ChipSatSettings::Rate &tx = transmitRate(ChipSatApp::Phase::Ground);
  ChipSatSettings::Rate &log = logRate(ChipSatApp::Phase::Ground);
  const ChipSatSettings::Rate txWas = tx, logWas = log;
  const uint32_t wakeMs = ChipSatSettings::parkedWakeMs(ChipSatSettings::active());
  std::unique_ptr<Board> board = flyAndLand(100000, 5000);
  tx.fixedMs = log.fixedMs = 0;
  tx.fromSoc = log.fromSoc = false;
  runUntil(*board, 340000);
  const uint32_t asleepMs = world.standbyMs;
  runUntil(*board, std::max(fakeNow, asleepMs) + 3 * wakeMs + 20000);
  const size_t first = txAfter(asleepMs);
  uint32_t least = 0xFFFFFFFF, most = 0;
  for (size_t i = first + 1; i < world.txStart.size(); ++i) {
    least = std::min(least, world.txStart[i] - world.txEnd[i - 1]);
    most = std::max(most, world.txStart[i] - world.txEnd[i - 1]);
  }
  const size_t packets = world.txStart.size() - first;
  printf("     ground rate 0: parked at %u ms, %u wakes, gaps %u to %u ms\n", static_cast<unsigned int>(asleepMs),
         static_cast<unsigned int>(packets), static_cast<unsigned int>(least), static_cast<unsigned int>(most));
  check(asleepMs != 0 && packets >= 3 && least >= wakeMs - ChipSatConfig::kLandedJitterMs &&
        most <= wakeMs + ChipSatConfig::kLandedJitterMs + 1500 && packetsIn(memory, asleepMs + 1, fakeNow).size() == packets,
        "ground rate 0: parked all the same, a wake each parked wake interval, a packet and a record each");
  tx = txWas;
  log = logWas;
}

// Parked with a fix held and a wake gone by, picked up 10 s into a Stop1: the stability detector leaves
// stable, INT falls and ends the Stop1, and the board is awake at once saying moved, the IMU at 20 Hz.
// Put down again it parks once the 30 s of quiet are over, on the fix it held: no fix window started
// over, so no fresh fix in its packets (the user, 2026-11-30)
// A launch during a parked GPS search: the IMU is up for the search, so a moving reading ends it and
// wakes the board then, not when the search runs out (the user, 2026-12-11)
static void testMoveDuringSearch()
{
  // the run is the same every time: once to find when the first parked search starts (a whole search
  // runs inside one loop() call), then again with the board moved 5 s into it
  std::unique_ptr<Board> board = boot(0xFFFFFFFF);
  runUntil(*board, 5000000);
  check(!world.gpsWakes.empty(), "a parked board's first search, to move it during");
  const uint32_t searchFrom = world.gpsWakes.empty() ? 0 : world.gpsWakes.front();
  board = boot(0xFFFFFFFF);
  world.moveAtMs = searchFrom + 5000;
  runUntil(*board, world.moveAtMs - 1000);
  const size_t mark = captured.size();
  runUntil(*board, world.moveAtMs + 4000);
  // without the IMU looked at during the search it would only wake when the 2 min search ran out
  const size_t air = captured.find(": now phase=1", mark);
  unsigned int airMs = 0;
  if (air != std::string::npos) {
    const size_t from = captured.rfind('\n', air) + 1;
    sscanf(captured.c_str() + from, "%*s %*s %u", &airMs);
  }
  printf("     search from %u ms, moving from %u ms, in the air at %u ms\n", static_cast<unsigned int>(searchFrom),
         static_cast<unsigned int>(world.moveAtMs), airMs);
  check(air != std::string::npos && airMs >= world.moveAtMs && airMs <= world.moveAtMs + 2000,
        "moved mid-search: in the air within 2 s, not when the 2 min search runs out");
}

static void testMotionWake()
{
  using namespace ChipSatLog;
  const uint32_t wakeMs = ChipSatSettings::parkedWakeMs(ChipSatSettings::active());
  std::unique_ptr<Board> board = asleep();
  runUntil(*board, world.standbyMs + wakeMs + 5000);
  const uint32_t heldHacc = systemDetail(kPhaseAsleep, kWhyGoodFix);
  const std::vector<ChipSatTelemetry::TelemetryPacket> before = sentAfter(world.standbyMs);
  const int32_t heldLat = before.empty() ? 0 : latOf(before[0]);
  const size_t capturedAt = captured.size();
  const int standbys = world.standbys;
  const uint32_t fallMs = fakeNow + 10000;
  world.intFallsAtMs = fallMs;
  runUntil(*board, fallMs + 1000);
  const uint32_t awakeMs = lineMs("awake phase=0 why=moved detail=0", capturedAt);
  printf("     picked up at %u ms: awake %u ms after\n", static_cast<unsigned int>(fallMs), static_cast<unsigned int>(awakeMs - fallMs));
  check(world.intWatchedEver && awakeMs >= fallMs && awakeMs - fallMs <= 20 && world.sleepsIntLow == 0 &&
        !board->imu.sleeping() && !world.intWatched,
        "INT falls mid-Stop1: awake at once, the console saying why=moved, INT no longer watched");

  runUntil(*board, fallMs + 40000);
  const uint32_t parkedMs = lineMs(" asleep fixes=", capturedAt);
  runUntil(*board, parkedMs + wakeMs + 5000);
  const std::vector<ChipSatTelemetry::TelemetryPacket> after = sentAfter(parkedMs);
  printf("     put down: parked again %u ms after the wake\n", static_cast<unsigned int>(parkedMs - fallMs));
  check(onChip(kSourcePhase, kPhaseAwake, kPartImu, kWhyMoved) && onChip(kSourcePhase, kPhaseImuFast, kPartImu, kWhyMoved),
        "on the chip: awake and the IMU to 20 Hz, both saying moved");
  check(world.standbys == standbys + 1 && parkedMs >= fallMs + ChipSatConfig::kWakeQuietMs &&
        parkedMs <= fallMs + ChipSatConfig::kWakeQuietMs + 1000 &&
        occurrences(captured.substr(capturedAt), " asleep fixes=0 ") == 1 && captured.find(" kept=1", capturedAt) != std::string::npos,
        "quiet after it: parked again right after the 30 s, no fix searched for");
  check(heldLat != 0 && !after.empty() && latOf(after[0]) == heldLat && !(after[0].sensorValidity & ChipSatTelemetry::kGPSValidBit) &&
        systemDetail(kPhaseAsleep, kWhyGoodFix) == heldHacc,
        "and still holding the fix from before, GPS bit clear, the asleep event saying goodfix with its hAcc");
}

// Picked up and carried about: the motion hint at 20 Hz after the wake is the air, as from the ground.
// Put down that is a landing like any other, and the fix search starts over
static void testMotionWakeToAir()
{
  using namespace ChipSatLog;
  std::unique_ptr<Board> board = asleep();
  const size_t capturedAt = captured.size();
  const uint32_t fallMs = fakeNow + 10000;
  world.intFallsAtMs = fallMs;
  world.climbAtMs = 0xFFFFFFFF;
  world.moveAtMs = fallMs + 200;
  world.landAtMs = fallMs + 20000;
  runUntil(*board, fallMs + 5000);
  check(captured.find("why=moved", capturedAt) != std::string::npos && captured.find(": now phase=1", capturedAt) != std::string::npos &&
        onChip(kSourcePhase, kPhaseToAir, kPartImu, kWhyMotionHint),
        "moved, then carried about: the air on the hint");
  runUntil(*board, fallMs + ChipSatConfig::kAirMinMs + 120000);   // the air lasts its 3 min whatever
  const std::string out = captured.substr(capturedAt);
  check(occurrences(out, " asleep fixes=3 ") == 1 && out.find(" kept=1") == std::string::npos,
        "landed again: parked on three new fixes, not on the one held before");
}

// INT already low before a Stop1 (a reply or report still queued in the hub): no edge would come to end
// it, so the hub is read first. A Get Feature reply is no movement, so it stays parked
static void testImuIntLow()
{
  std::unique_ptr<Board> board = asleep();
  const size_t capturedAt = captured.size();
  const size_t sleepsBefore = world.sleeps.size();
  const int drainsBefore = world.drains;
  world.intLow = true;
  runUntil(*board, fakeNow + 10000);
  check(world.drains > drainsBefore && !world.intLow && world.sleepsIntLow == 0 && world.sleeps.size() > sleepsBefore &&
        captured.find("awake phase=", capturedAt) == std::string::npos && board->imu.sleeping(),
        "INT low before Stop1: the hub read first, never a Stop1 with it low, and no movement in it so still parked");
}

// kWakeOnMotion false: INT is never watched or read, a fall of it changes nothing
static void testMotionWakeOff()
{
  std::unique_ptr<Board> board = asleep();
  const size_t capturedAt = captured.size();
  const uint32_t fallMs = fakeNow + 10000;
  world.intFallsAtMs = fallMs;
  runUntil(*board, fallMs + 30000);
  check(!world.intWatchedEver && world.drains == 0 && captured.find("awake phase=", capturedAt) == std::string::npos &&
        board->imu.sleeping() && world.sleeps.size() > 5,
        "motion wake off: INT never watched nor read, still parked through the fall");
}

// Board 18 on 2026-11-08 at 22 dBm SF12: its barometer read 11 m high on every conversion that
// overlapped one of its 3.2 s transmissions. Here every 5 s in the air, up at 60 s and down at 120 s.
// Those readings never reach the phase, so the landing is the 30 s one after coming to rest, not
// the IMU's own minute. The log keeps every reading
static void testBarometerOffAir()
{
  std::unique_ptr<Board> board = flyAndLand(0xFFFFFFFF, 5000);
  world.toaMs = 3187;
  world.txOffsetM = 11.0f;
  auto &settings = const_cast<ChipSatSettings::Settings &>(ChipSatSettings::active());
  const uint32_t airWas = settings.transmit[static_cast<size_t>(ChipSatApp::Phase::Air)].fixedMs;
  settings.transmit[static_cast<size_t>(ChipSatApp::Phase::Air)].fixedMs = 5000;
  runUntil(*board, 310000);
  const uint32_t landed = landedMs();
  printf("     transmissions 61-160 s %u, landed %u ms\n", static_cast<unsigned int>(txAfter(160000) - txAfter(61000)),
         static_cast<unsigned int>(landed));
  check(txAfter(160000) - txAfter(61000) >= (ChipSatConfig::kSlottedDownlink ? 6U : 10U), "transmitting every 8 s in the air, or every other slot");
  // 3.2 s on air outlasts kAltitudeStaleMs, so the barometer isn't live through each one and the
  // landing can come at the first transmission after the 30 s: within one 8.2 s cycle, 16 s with slots
  check(landed > 255000 && landed < 269000 + kSlotPeriodMs &&
        onChip(ChipSatLog::kSourcePhase, ChipSatLog::kPhaseToGround, ChipSatLog::kPartImu, ChipSatLog::kWhyQuiet),
        "barometer off while transmitting: landed flat 30 s after rest, not on the IMU's minute");
  uint32_t offset = 0, clean = 0;
  for (const LogRecord &record : recordsIn(memory)) {
    if (record.type == ChipSatApp::kLogTypePacket && record.uptimeMs > 235000 && (record.packet.sensorValidity & ChipSatTelemetry::kEnvironmentalValidBit) != 0) {
      offset += record.packet.environmentalAltitudeCm == 11100 ? 1 : 0;
      clean += record.packet.environmentalAltitudeCm == 10000 ? 1 : 0;
    }
  }
  printf("     records after landing with the barometer 11 m off %u, clean %u\n", static_cast<unsigned int>(offset),
         static_cast<unsigned int>(clean));
  check(offset > 100 && clean > 100, "the log keeps the offset readings as well as the clean ones");
  settings.transmit[static_cast<size_t>(ChipSatApp::Phase::Air)].fixedMs = airWas;
}

// A desk board knocked every 3 s, transmitting at SF12 every 5 s, its barometer 40 m high on every
// conversion that overlaps a packet: whole seconds of it, which a climb with a moving reading near
// would take for the air. They never reach the phase, so it stays on the ground
static void testDeskKnockedOffAir()
{
  std::unique_ptr<Board> board = boot(0xFFFFFFFF);
  world.toaMs = 3187;
  world.txOffsetM = 40.0f;
  world.knockEveryMs = 3000;
  auto &settings = const_cast<ChipSatSettings::Settings &>(ChipSatSettings::active());
  const uint32_t groundWas = settings.transmit[static_cast<size_t>(ChipSatApp::Phase::Ground)].fixedMs;
  settings.transmit[static_cast<size_t>(ChipSatApp::Phase::Ground)].fixedMs = 5000;
  runUntil(*board, 300000);
  check(txAfter(61000) + 25 <= world.txStart.size(), "transmitting every 8 s from the first gap on");
  check(!onChip(ChipSatLog::kSourcePhase, ChipSatLog::kPhaseToAir, ChipSatLog::kPartEnv, ChipSatLog::kWhyClimb) &&
        captured.find(": now phase=1") == std::string::npos,
        "knocked on a desk, the barometer 40 m up through every packet: never the air");
  settings.transmit[static_cast<size_t>(ChipSatApp::Phase::Ground)].fixedMs = groundWas;
}

// Up at 60 s and down at 230 s with the receiver never finding a fix: the IMU's landing alone puts it
// on the ground's transmit gap, while it is still landed and looking for a fix, not asleep
static void testLandedNoFixGroundGap()
{
  ChipSatSettings::Rate &air = transmitRate(ChipSatApp::Phase::Air);
  ChipSatSettings::Rate &ground = transmitRate(ChipSatApp::Phase::Ground);
  const ChipSatSettings::Rate airWas = air, groundWas = ground;
  std::unique_ptr<Board> board = flyAndLand(0, 5000);
  world.noFixFromMs = 0;
  air.fromSoc = ground.fromSoc = false;
  air.fixedMs = 1000;
  ground.fixedMs = 20000;
  runUntil(*board, 410000);
  const uint32_t landed = landedMs();

  uint32_t airMost = 0;
  bool paced = true;
  for (size_t i = txAfter(62000) + 1; i < txAfter(118000); ++i) {
    airMost = std::max(airMost, world.txStart[i] - world.txEnd[i - 1]);
    paced = paced && world.txStart[i] <= slotFrom(world.txEnd[i - 1] + 1000) + 100;
  }
  uint32_t least = 0xFFFFFFFF, most = 0;
  const size_t first = txAfter(landed + 1000);
  for (size_t i = first + 1; i < world.txStart.size(); ++i) {
    least = std::min(least, world.txStart[i] - world.txEnd[i - 1]);
    most = std::max(most, world.txStart[i] - world.txEnd[i - 1]);
    paced = paced && world.txStart[i] <= slotFrom(world.txEnd[i - 1] + 20000) + 100;
  }
  printf("     no fix: landed %u ms, air gaps up to %u ms, %u packets after with gaps %u to %u ms\n",
         static_cast<unsigned int>(landed), static_cast<unsigned int>(airMost),
         static_cast<unsigned int>(world.txStart.size() - first), static_cast<unsigned int>(least),
         static_cast<unsigned int>(most));
  check(landed > 255000 && landed < 265000 &&
        onChip(ChipSatLog::kSourcePhase, ChipSatLog::kPhaseToGround, ChipSatLog::kPartImu, ChipSatLog::kWhyQuiet),
        "no fix all along: landed on the IMU 30 s after coming to rest");
  check(paced && world.txStart.size() - first >= 6 && least >= 20000,
        "no fix: 1 s gaps in the air, the ground's 20 s from the landing on");
  check(world.standbys == 0 && world.gpsOn && countOf(" asleep fixes=") == 0,
        "and all the while still looking for a fix inside its 5 min: the GPS on, not parked");
  air = airWas;
  ground = groundWas;
}

// The band's on-chip event with this what and reason, its detail (mV), 0xFFFFFFFF with none
static uint32_t batteryDetail(uint8_t band, uint8_t reason)
{
  uint32_t detail = 0xFFFFFFFF;
  for (const SystemRecord &r : systemOnChip()) {
    if (r.source == ChipSatLog::kSourceBattery && r.what == band && r.part == ChipSatLog::kPartGauge && r.reason == reason) {
      detail = r.detail;
    }
  }
  return detail;
}

// gaps between transmissions starting in [fromMs, toMs], least and most
static void txGaps(uint32_t fromMs, uint32_t toMs, uint32_t &least, uint32_t &most, uint32_t &count)
{
  least = 0xFFFFFFFF;
  most = 0;
  count = 0;
  for (size_t i = 1; i < world.txStart.size(); ++i) {
    if (world.txStart[i] >= fromMs && world.txStart[i] <= toMs) {
      least = std::min(least, world.txStart[i] - world.txEnd[i - 1]);
      most = std::max(most, world.txStart[i] - world.txEnd[i - 1]);
      ++count;
    }
  }
  printf("     transmissions %u to %u ms: %u gaps, %u to %u ms\n", static_cast<unsigned int>(fromMs), static_cast<unsigned int>(toMs),
         static_cast<unsigned int>(count), static_cast<unsigned int>(least), static_cast<unsigned int>(most));
}

static std::function<void()> volts(float v, bool diedUnderLoad = false)
{
  return [v, diedUnderLoad] {
    world.gaugeVolts = v;
    world.diedUnderLoad = diedUnderLoad;
  };
}

// Every line and either side of it, rising and falling, at a start, with the latch, in the air
static void testBandFunction()
{
  using ChipSatApp::Band;
  struct Case
  {
    float v;
    Band was;
    bool latched, air;
    Band want;
  };
  const Case cases[] = {
    {3.39f, Band::None, false, false, Band::Critical}, {3.40f, Band::None, false, false, Band::Low},
    {3.45f, Band::None, false, false, Band::Low}, {3.49f, Band::None, false, false, Band::Low},
    {3.50f, Band::None, false, false, Band::Low}, {3.51f, Band::None, false, false, Band::Nominal},
    {3.55f, Band::None, false, false, Band::Nominal}, {NAN, Band::None, false, false, Band::Low},
    {3.60f, Band::None, true, false, Band::Low}, {3.45f, Band::None, true, false, Band::Critical},
    {3.30f, Band::None, true, false, Band::Critical}, {NAN, Band::None, true, false, Band::Critical},
    {3.50f, Band::Nominal, false, false, Band::Low}, {3.51f, Band::Nominal, false, false, Band::Nominal},
    {3.40f, Band::Low, false, false, Band::Low}, {3.39f, Band::Low, false, false, Band::Critical},
    {3.44f, Band::Critical, false, false, Band::Critical}, {3.45f, Band::Critical, false, false, Band::Low},
    {3.49f, Band::Critical, false, false, Band::Low}, {3.54f, Band::Low, false, false, Band::Low},
    {3.55f, Band::Low, false, false, Band::Nominal}, {3.55f, Band::Critical, false, false, Band::Nominal},
    {3.70f, Band::Low, false, true, Band::Low}, {3.70f, Band::Critical, false, true, Band::Critical},
    {3.45f, Band::Nominal, false, true, Band::Low}, {3.39f, Band::Low, false, true, Band::Critical},
    {NAN, Band::Nominal, false, false, Band::Low}, {NAN, Band::Critical, false, false, Band::Critical},
  };
  int wrong = 0;
  for (const Case &c : cases) {
    const Band got = ChipSatApp::bandFor(c.v, c.was, c.latched, c.air);
    if (got != c.want) {
      ++wrong;
      printf("     bandFor(%.2f, %s, latched %d, air %d) = %s, want %s\n", static_cast<double>(c.v), ChipSatApp::bandWord(c.was),
             c.latched, c.air, ChipSatApp::bandWord(got), ChipSatApp::bandWord(c.want));
    }
  }
  check(wrong == 0, "bands: 3.39 critical, 3.40 to 3.50 low, 3.51 nominal; up only at 3.45 and 3.55; VL one lower at a start; no reading low and never up; in the air only down");
}

// Nominal: the IMU's pin and Wire, then the gauge, read twice at least 250 ms apart, before the radio is
// set up or anything is sent, and then the boot packet at the settings' power
// The parked wake interval from the gauge, worked by hand. CRATE in %/h of the 105 mAh cell, so 1 %/h
// is 1.05 mA. A 55-byte wake every 5 min is 1.704 mA, 10 min 0.852, 30 min 0.284, 2 h 0.071
static void testParkedWakeFunction()
{
  using ChipSatApp::ParkedBucket;
  const float packet = ChipSatConfig::kPacketWakeMah;
  const float burst = ChipSatConfig::kBurstWakeMah;
  const auto bucket = [](float drainMa, uint16_t packets, uint16_t bursts, uint16_t reads) {
    ParkedBucket b;
    b.crateSumPctPerHour = -drainMa / ChipSatConstants::kCellMah * 100.0f * reads;
    b.crateReads = reads;
    b.packetWakes = packets;
    b.burstWakes = bursts;
    return b;
  };
  // a 10 min wake each bucket over a 0.198 mA floor
  const ParkedBucket even = bucket(0.198f + 0.852f, 1, 0, 20);
  const ParkedBucket tenMin[6] = {even, even, even, even, even, even};
  // 5 min for half the hour and none for the other half, over a 0.2 mA floor: the floor still comes out
  const ParkedBucket mixed[6] = {bucket(0.2f + 1.704f, 2, 0, 20), bucket(0.2f + 1.704f, 2, 0, 20), bucket(0.2f + 1.704f, 2, 0, 20),
                                 bucket(0.2f, 0, 0, 20), bucket(0.2f, 0, 0, 20), bucket(0.2f, 0, 0, 20)};
  // bursts every 5 min over 0.2 mA
  const ParkedBucket burstEven = bucket(0.2f + 0.408f, 0, 2, 20);
  const ParkedBucket bursts[6] = {burstEven, burstEven, burstEven, burstEven, burstEven, burstEven};
  // charging
  const ParkedBucket sun = bucket(-2.0f, 1, 0, 20);
  const ParkedBucket charging[6] = {sun, sun, sun, sun, sun, sun};
  ParkedBucket gap[6] = {even, even, even, even, even, even};
  gap[3].crateReads = 0;
  gap[3].crateSumPctPerHour = 0.0f;

  struct Case
  {
    const char *what;
    const ParkedBucket *buckets;
    uint8_t count;
    bool socValid;
    float soc;
    float wakeMah;
    uint32_t want;
  };
  const uint32_t configured = 600000;
  const Case cases[] = {
    {"80 %: budget 2.625 mA, 5 min is 1.902", tenMin, 6, true, 80.0f, packet, 300000},
    {"50 %: budget 1.3125 mA, 10 min is 1.050", tenMin, 6, true, 50.0f, packet, 600000},
    {"30 %: budget 0.4375 mA, 30 min is 0.482, 2 h 0.269", tenMin, 6, true, 30.0f, packet, 7200000},
    {"21 %: budget 0.044 mA under the 0.198 floor", tenMin, 6, true, 21.0f, packet, 21600000},
    {"20 %: the reserve", tenMin, 6, true, 20.0f, packet, 21600000},
    {"10 %: under the reserve", tenMin, 6, true, 10.0f, packet, 21600000},
    {"interval changed in the hour, 50 %: floor 0.2, 10 min is 1.052", mixed, 6, true, 50.0f, packet, 600000},
    {"bursts, 30 %: floor 0.2, 10 min is 0.404", bursts, 6, true, 30.0f, burst, 600000},
    {"charging, 30 %", charging, 6, true, 30.0f, packet, 300000},
    {"five buckets", tenMin, 5, true, 80.0f, packet, configured},
    {"a bucket with no CRATE reading", gap, 6, true, 80.0f, packet, configured},
    {"no gauge reading", tenMin, 6, false, 10.0f, packet, configured},
  };
  int wrong = 0;
  for (const Case &c : cases) {
    const uint32_t got = ChipSatApp::parkedWakeFromGauge(c.buckets, c.count, c.socValid, c.soc, c.wakeMah, configured);
    if (got != c.want) {
      ++wrong;
      printf("     %s: %u ms, want %u\n", c.what, static_cast<unsigned int>(got), static_cast<unsigned int>(c.want));
    }
  }
  check(wrong == 0, "parked wake from the gauge: budget over the 20 % reserve for 24 h, floor from the hour's buckets, the shortest rung "
                    "that fits, else 6 h; under an hour, a bucket without CRATE or no gauge reading the configured interval");
}

static void testStartNominal()
{
  std::unique_ptr<Board> board = boot(0xFFFFFFFF);
  printf("     start order %s, gauge read at %u and %u ms\n", world.startOrder.c_str(),
         static_cast<unsigned int>(world.gaugeReadMs.size() > 0 ? world.gaugeReadMs[0] : 0),
         static_cast<unsigned int>(world.gaugeReadMs.size() > 1 ? world.gaugeReadMs[1] : 0));
  check(world.startOrder.rfind(ChipSatConfig::kSlottedDownlink ? "pwGggri" : "pwGggrt", 0) == 0 && world.gaugeReadMs.size() >= 2 && world.gaugeReadMs[1] - world.gaugeReadMs[0] >= 250,
        "start: the IMU's pin and Wire, then the gauge twice 250 ms apart, before the radio is set up or anything sent");
  if (!ChipSatConfig::kSlottedDownlink) {
    check(countOf("band band=nominal v=3.900 vl=0 reset=") == 1 && world.txStart.size() == 1 && !world.txLow[0],
          "start at 3.9 V: the console says nominal, the boot packet at the settings' power");
  } else {
    check(countOf("band band=nominal v=3.900 vl=0 reset=") == 1 && world.txStart.empty() && world.radioAsleep,
          "start at 3.9 V: the console says nominal, no packet from the setup, the radio asleep");
  }
  runUntil(*board, 10000);
  check(batteryDetail(ChipSatLog::kBatteryNominal, ChipSatLog::kWhyStart) == 3900, "and the start's band on the chip, 3900 mV");
}

// Low and Critical at a start: no packet, 20 Hz for 10 s, no take-off so parked, no fix search. Low's
// parked wake is 20 min and its packet passes the gate at low power (3.45 less half the default sag);
// Critical's would go at low power anyway, and at 3.35 V less half the default sag it is held: logged,
// not sent
static void testStartListens(float v, uint8_t band, const char *word)
{
  std::unique_ptr<Board> board = boot(0xFFFFFFFF, volts(v));
  parked(0, 1);
  runUntil(*board, 9500);
  char said[64];
  snprintf(said, sizeof said, "band band=%s v=%.3f vl=0", word, static_cast<double>(v));
  char what[160];
  snprintf(what, sizeof what, "start at %.2f V, %s: the console says so, no packet, the IMU at 20 Hz listening", static_cast<double>(v), word);
  check(countOf(said) == 1 && world.startOrder.find('t') == std::string::npos && world.txStart.empty() &&
        board->imu.reportIntervalMs() == ChipSatConfig::kImuReportIntervalMs && countOf("held band=") > 0 && world.standbys == 0, what);
  runUntil(*board, 20000);
  printf("     parked at %u ms\n", static_cast<unsigned int>(world.standbyMs));
  snprintf(what, sizeof what, "%s: no take-off in the 10 s, parked with no fix search", word);
  check(world.standbys == 1 && world.standbyMs >= ChipSatConfig::kStartListenMs && world.standbyMs <= 13000 &&
        countOf(" asleep fixes=0 ") == 1 && world.gpsWakes.empty(), what);
  const uint32_t parkedMs = world.standbyMs;
  runUntil(*board, parkedMs + 2 * ChipSatConfig::kParkedWakeLowMs + 10000);
  const std::vector<uint32_t> records = packetsIn(memory, parkedMs + 1, fakeNow);
  if (band == ChipSatLog::kBatteryLow) {
    uint32_t least, most, count;
    txGaps(parkedMs, fakeNow, least, most, count);
    check(world.txStart.size() == 2 && world.txLow[0] && world.txStart[0] >= parkedMs + ChipSatConfig::kParkedWakeLowMs - 3000 - kSlotPeriodMs &&
          count == 1 && least >= ChipSatConfig::kParkedWakeLowMs - ChipSatConfig::kLandedJitterMs &&
          most <= ChipSatConfig::kParkedWakeLowMs + ChipSatConfig::kLandedJitterMs + 1500 && world.gpsWakes.empty(),
          "low parked: a wake every 20 min, its packet at low power by the gate, no GPS search though it is set every wake");
  } else {
    check(world.txStart.empty() && records.size() == 2 && countOf("held band=critical listening=0") == 2 && world.gpsWakes.empty(),
          "critical parked: a wake every 20 min, its packet held by the gate with no sag measured yet, a record on the chip, no GPS");
  }
  snprintf(what, sizeof what, "%s: the start's band on the chip, %u mV", word, static_cast<unsigned int>(v * 1000.0f + 0.5f));
  check(batteryDetail(band, ChipSatLog::kWhyStart) == static_cast<uint32_t>(v * 1000.0f + 0.5f), what);
  parked(0, 0);
}

// The gauge silent at a start is Low with no voltage: no packet, parked after the listening, and the
// parked packet at low power with nothing to predict from (provisional)
static void testStartNoGauge()
{
  std::unique_ptr<Board> board = boot(0xFFFFFFFF, [] { world.gaugeValid = false; });
  runUntil(*board, 20000);
  check(countOf("band band=low v=") == 1 && world.txStart.empty() && world.standbys == 1 && world.standbyMs <= 13000,
        "no gauge at a start: low, no packet, parked after the 10 s");
  runUntil(*board, world.standbyMs + ChipSatConfig::kParkedWakeLowMs + 10000);
  check(batteryDetail(ChipSatLog::kBatteryLow, ChipSatLog::kWhyNoGauge) == 0 && world.txStart.size() == 1 && world.txLow[0],
        "on the chip as nogauge, and the parked packet at low power");
}

// STATUS.VL set at a start: the last run went down under load, one band lower
static void testStartLatch()
{
  std::unique_ptr<Board> board = boot(0xFFFFFFFF, volts(3.9f, true));
  runUntil(*board, 8000);
  check(countOf("band band=low v=3.900 vl=1") == 1 && world.txStart.empty() &&
        batteryDetail(ChipSatLog::kBatteryLow, ChipSatLog::kWhyDiedUnderLoad) == 3900,
        "3.9 V with VL set: low, no boot packet, on the chip as diedunderload");
  board = boot(0xFFFFFFFF, volts(3.45f, true));
  runUntil(*board, 8000);
  check(countOf("band band=critical v=3.450 vl=1") == 1 && world.txStart.empty(), "3.45 V with VL set: critical");
}

// Low and Critical at a start, flown within the 10 s: Low sends at every other slot of the air's gap
// (2 x 1000 ms + 500 ms on air), logging every 50 ms; Critical sends nothing, its GPS put in standby and
// left there, Health included, and logs every 50 ms
static void testStartTakeoff()
{
  std::unique_ptr<Board> board = boot(6000, volts(3.45f));
  runUntil(*board, 40000);
  uint32_t least, most, count;
  // Low skips every other packet of Nominal's: 2 x 1000 ms and the 500 on air, or 16 s of slots
  const uint32_t lowGapMs = ChipSatConfig::kSlottedDownlink ? 2 * kSlotPeriodMs - 500 : 2500;
  txGaps(ChipSatConfig::kSlottedDownlink ? 12000 : 9000, 40000, least, most, count);
  check(captured.find(": now phase=1") != std::string::npos && world.standbys == 0 && count >= (ChipSatConfig::kSlottedDownlink ? 1U : 10U) && least >= lowGapMs - 10 && most <= lowGapMs + 10,
        "low, flown in the 10 s: the air, a packet every other slot");
  gapsBetween(10000, 35000, least, most, count);
  check(count > 450 && most <= 60, "low in the air: logging every 50 ms all the same");

  board = boot(6000, volts(3.35f));
  runUntil(*board, 40000);
  check(captured.find(": now phase=1") != std::string::npos && world.txStart.empty() && world.standbys >= 1 && !world.gpsOn &&
        world.gpsTouchedAsleep == 0 && world.wakes == 0,
        "critical, flown in the 10 s: the air, no packet, the GPS sent to standby and left there");
  gapsBetween(10000, 35000, least, most, count);
  check(count > 450 && most <= 60, "critical in the air: logging every 50 ms all the same");
}

// Nominal at a start, the cell dropping under 3.50 V in boot-air, never flown: parked at once on the
// first quiet reading, no fix search. The air's gap 3 s so boot-air has quiet readings (at 1 s and
// 500 ms on air no reading is a second clear of a packet)
static void testGroundBandParks(float v, uint8_t band)
{
  ChipSatSettings::Rate &air = transmitRate(ChipSatApp::Phase::Air);
  const ChipSatSettings::Rate airWas = air;
  std::unique_ptr<Board> board = boot(0xFFFFFFFF);
  air.fixedMs = 3000;
  world.voltsFrom = {{8000, v}};
  runUntil(*board, 8000 + ChipSatConfig::kParkedWakeLowMs + 10000);   // the event reaches the chip at the first wake
  printf("     %.2f V from 8 s: parked at %u ms\n", static_cast<double>(v), static_cast<unsigned int>(world.standbyMs));
  char what[128];
  snprintf(what, sizeof what, "boot-air on the ground, %.2f V: parked at once, no fix search, the band change on the chip", static_cast<double>(v));
  check(world.standbys == 1 && world.standbyMs >= 8000 && world.standbyMs <= 14000 && countOf(" asleep fixes=0 ") == 1 &&
        batteryDetail(band, ChipSatLog::kWhyVolts) == static_cast<uint32_t>(v * 1000.0f + 0.5f), what);
  air = airWas;
}

// In the air at a 3 s gap: 3.45 V is Low, every other slot (2 x 3000 + 500); back up to 3.6 V it stays
// Low in the air; 3.35 V is Critical, nothing sent and the GPS in standby, the log going on. Landed in
// Critical it parks at once with no fix search, and once parked 3.6 V brings it up to Nominal
static void testAirBands()
{
  ChipSatSettings::Rate &air = transmitRate(ChipSatApp::Phase::Air);
  const ChipSatSettings::Rate airWas = air;
  std::unique_ptr<Board> board = boot(60100);
  air.fixedMs = 3000;
  world.landAtMs = 200000;
  world.voltsFrom = {{75000, 3.45f}, {95000, 3.60f}, {115000, 3.35f}};
  runUntil(*board, 195000);
  uint32_t least, most, count;
  txGaps(82000, 113000, least, most, count);
  const uint32_t lowGapMs = ChipSatConfig::kSlottedDownlink ? 2 * kSlotPeriodMs - 500 : 6500;
  check(count >= (ChipSatConfig::kSlottedDownlink ? 2U : 4U) && least >= lowGapMs - 10 && most <= lowGapMs + 10, "low in the air: every other slot, 3.6 V again not lifting it");
  check(countOf("band band=low was=nominal") == 1 && countOf("band band=nominal was=") == 0 && countOf("band band=critical was=low") == 1,
        "in the air the band only went down");
  const uint32_t criticalMs = lineMs("band band=critical", 0);
  check(criticalMs >= 115000 && txAfter(criticalMs) == world.txStart.size() && world.standbys == 1 &&
        world.standbyMs >= criticalMs && world.standbyMs <= criticalMs + 100 && !world.gpsOn,
        "critical in the air: no packet after it, the GPS sent to standby");
  gapsBetween(criticalMs + 1000, 190000, least, most, count);
  check(count > 1000 && most <= 60, "and the log at 50 ms all through");
  runUntil(*board, 400000);
  const uint32_t landed = landedMs();
  const uint32_t parkedMs = lineMs(" asleep fixes=", 0);
  printf("     landed %u ms, parked %u ms\n", static_cast<unsigned int>(landed), static_cast<unsigned int>(parkedMs));
  check(landed != 0 && parkedMs >= landed && parkedMs <= landed + 5000 && countOf(" asleep fixes=0 ") == 1,
        "landed in critical: parked at once, no fix search");
  check(!world.gpsOn && world.standbysAgain == 0, "and its receiver, in standby since the air, not sent there again");
  world.voltsFrom = {{fakeNow + 1000, 3.60f}};
  runUntil(*board, fakeNow + 60000);
  check(lineMs("band band=nominal was=critical", 0) > landed, "parked, 3.6 V lifts it from critical to nominal");
  air = airWas;
}

// Low on the ground in boot-air, waiting for the chip to take the ring before it parks, and flown just
// then: the parking is off, and landed it has Low's fix search as any flight
static void testTakeoffBeforePark()
{
  ChipSatSettings::Rate &air = transmitRate(ChipSatApp::Phase::Air);
  const ChipSatSettings::Rate airWas = air;
  std::unique_ptr<Board> board = boot(0xFFFFFFFF);
  air.fixedMs = 3000;
  world.fixFromMs = 1000;
  world.voltsFrom = {{8000, 3.47f}};
  runUntil(*board, 7900);
  eraseDoneMs = 15000;   // the chip busy, so the ring waits
  world.moveAtMs = 9000;
  world.landAtMs = 210000;
  runUntil(*board, world.landAtMs);
  const uint32_t lowMs = lineMs("band band=low", 0);
  check(lowMs >= 8000 && lineMs(": now phase=1", 0) > lowMs && world.standbys == 0, "low, flown before it had parked: the air");
  runUntil(*board, world.landAtMs + 100000);
  check(world.standbys == 1 && countOf(" asleep fixes=3 ") == 1, "and landed it looks for its fixes before it parks");
  air = airWas;
}

// Landed in Low: one 2 min window for the fixes, none to be had, so parked 2 min after landing
static void testLandedLow()
{
  ChipSatSettings::Rate &air = transmitRate(ChipSatApp::Phase::Air);
  const ChipSatSettings::Rate airWas = air;
  std::unique_ptr<Board> board = flyAndLand(0xFFFFFFFF, 5000);
  air.fixedMs = 3000;
  world.voltsFrom = {{100000, 3.45f}};
  runUntil(*board, 700000);
  const uint32_t landed = landedMs();
  printf("     low: landed %u ms, parked %u ms\n", static_cast<unsigned int>(landed), static_cast<unsigned int>(world.standbyMs));
  check(landed != 0 && world.standbys == 1 && world.standbyMs >= landed + ChipSatConfig::kFixLowMs &&
        world.standbyMs <= landed + ChipSatConfig::kFixLowMs + 2000, "landed in low: one 2 min fix window, then parked");
  air = airWas;
}

// Critical in the air, the receiver in standby, and knocked about as it lands so it stays awake a while.
// The band lifts then, and the receiver is on again for the fix search. Its first NAV-PVT takes 5 s, with
// the last one from minutes back, and Health lets it start
static void testLandedBandLifts(float v, const char *word)
{
  ChipSatSettings::Rate &air = transmitRate(ChipSatApp::Phase::Air);
  const ChipSatSettings::Rate airWas = air;
  std::unique_ptr<Board> board = flyAndLand(1000, 5000);
  air.fixedMs = 3000;
  world.fixAfterWakeMs = 5000;
  world.voltsFrom = {{100000, 3.35f}};
  while (board->imu.reportIntervalMs() != ChipSatConfig::kImuGroundIntervalMs) {
    runUntil(*board, fakeNow + 1);
  }
  const uint32_t landed = fakeNow;
  const bool offAllAir = !world.gpsOn && world.wakes == 0;
  world.knockEveryMs = 1000;
  runUntil(*board, landed + 5000);
  world.knockEveryMs = 0;
  world.voltsFrom = {{landed + 10000, v}};
  runUntil(*board, landed + 100000);
  const uint32_t parkedMs = lineMs(" asleep fixes=", 0);
  printf("     %s: landed %u ms, the receiver on %u ms, parked %u ms\n", word, static_cast<unsigned int>(landed),
         static_cast<unsigned int>(world.gpsWakes.empty() ? 0 : world.gpsWakes[0]), static_cast<unsigned int>(parkedMs));
  char what[128];
  snprintf(what, sizeof what, "critical through the air, %s once landed: the receiver on again within 2 s", word);
  check(offAllAir && world.wakes == 1 && world.gpsWakes[0] >= landed + 10000 && world.gpsWakes[0] <= landed + 12000, what);
  check(countOf(" asleep fixes=3 ") == 1 && countOf("how=port") == 0 && countOf("how=hotstart") == 0,
        "and parked on its third fix, Health leaving the receiver alone");
  air = airWas;
}

// Parked with a GPS search set for every wake. Down to 3.45 V: Low, a wake every 20 min and no search.
// Up to 3.6 V: Nominal again, a wake every 10 min with its search
static void testParkedLow()
{
  const uint32_t wakeMs = ChipSatSettings::parkedWakeMs(ChipSatSettings::active());
  std::unique_ptr<Board> board = asleep(0, 1);
  world.noFixFromMs = 0;
  world.voltsFrom = {{fakeNow + 1000, 3.45f}};
  const uint32_t lowMs = fakeNow;
  runUntil(*board, fakeNow + wakeMs + 2 * ChipSatConfig::kParkedWakeLowMs + 30000);
  const size_t gpsWakes = world.gpsWakes.size();
  uint32_t least, most, count;
  txGaps(lowMs + wakeMs + 5000, fakeNow, least, most, count);
  check(count >= 2 && least >= ChipSatConfig::kParkedWakeLowMs - ChipSatConfig::kLandedJitterMs &&
        most <= ChipSatConfig::kParkedWakeLowMs + ChipSatConfig::kLandedJitterMs + 1500 &&
        std::none_of(world.gpsWakes.begin(), world.gpsWakes.end(), [lowMs, wakeMs](uint32_t g) { return g > lowMs + wakeMs + 5000; }),
        "parked low: a wake every 20 min, no GPS search");
  world.voltsFrom = {{fakeNow + 1000, 3.60f}};
  const uint32_t upMs = fakeNow;
  runUntil(*board, fakeNow + ChipSatConfig::kParkedWakeLowMs + 3 * wakeMs + 3 * ChipSatConfig::kParkedFixMs + 30000);
  txGaps(upMs + ChipSatConfig::kParkedWakeLowMs + 10000, fakeNow, least, most, count);
  check(count >= 2 && world.gpsWakes.size() >= gpsWakes + 3 && most <= wakeMs + ChipSatConfig::kLandedJitterMs + ChipSatConfig::kParkedFixMs + 1500,
        "3.6 V: nominal again, a wake every 10 min with its search");
  parked(0, 0);
}

// Parked Critical after a sag was measured (40 mV at the settings' power): a wake every 20 min, the
// packet at low power (3.38 V less half of 40 mV passes), no GPS search
static void testParkedCritical()
{
  std::unique_ptr<Board> board = asleep(0, 1);
  world.txSagV = 0.04f;
  world.lowPowerSagV = 0.02f;
  const size_t sentBefore = world.txStart.size();
  runUntil(*board, fakeNow + ChipSatSettings::parkedWakeMs(ChipSatSettings::active()) + 10000);
  check(world.txStart.size() == sentBefore + 1 && !world.txLow.back(), "parked at 3.9 V: a packet at the settings' power, its sag measured");
  world.voltsFrom = {{fakeNow + 1000, 3.38f}};
  const uint32_t criticalMs = fakeNow;
  const size_t gpsWakes = world.gpsWakes.size();
  runUntil(*board, fakeNow + 3 * ChipSatConfig::kParkedWakeLowMs + 30000);
  // from the first wake in Critical on: the gap before it was set by the Nominal wake before
  uint32_t least, most, count;
  txGaps(txAfter(criticalMs) < world.txStart.size() ? world.txStart[txAfter(criticalMs)] + 1 : fakeNow, fakeNow, least, most, count);
  bool low = txAfter(criticalMs) < world.txStart.size();
  for (size_t i = txAfter(criticalMs); i < world.txStart.size(); ++i) {
    low = low && world.txLow[i];
  }
  check(count >= 2 && least >= ChipSatConfig::kParkedWakeLowMs - ChipSatConfig::kLandedJitterMs &&
        most <= ChipSatConfig::kParkedWakeLowMs + ChipSatConfig::kLandedJitterMs + 1500 && low && world.gpsWakes.size() == gpsWakes,
        "parked critical: a wake every 20 min, each packet at low power, no GPS search");
  parked(0, 0);
}

// The gate on parked wakes, 400 mV sag at the settings' power and 200 mV at low power. At 3.6 V the
// first wake sends as set (no sag measured since 3.9 V), measuring 0.4 V; 3.6 - 0.4 is under 3.35, so
// the next goes at low power (3.6 - 0.2 passes); at 3.52 V, still Nominal, neither passes: logged, not
// sent
static void testGate()
{
  const uint32_t wakeMs = ChipSatSettings::parkedWakeMs(ChipSatSettings::active());
  std::unique_ptr<Board> board = asleep();
  world.txSagV = 0.4f;
  world.lowPowerSagV = 0.2f;
  world.voltsFrom = {{fakeNow + 1000, 3.60f}};
  const size_t first = world.txStart.size();
  runUntil(*board, fakeNow + 2 * wakeMs + 10000);
  check(world.txStart.size() == first + 2 && !world.txLow[first] && world.txLow[first + 1] && world.loadedReads >= 2,
        "the gate: as set, then at low power once the measured sag says the settings' power would go under 3.35 V");
  world.voltsFrom = {{fakeNow + 1000, 3.52f}};
  const uint32_t heldMs = fakeNow;
  const size_t heldBefore = countOf("held band=nominal");
  runUntil(*board, fakeNow + wakeMs + 10000);
  check(world.txStart.size() == first + 2 && countOf("held band=nominal") == heldBefore + 1 &&
        packetsIn(memory, heldMs, fakeNow).size() == 1, "and at 3.52 V neither passes: logged on the chip, not sent");
}

// A motion wake into the air: Low sends at every other slot, Critical sends nothing and its GPS goes to
// standby again after the wake turned it on
static void testMotionWakeBands()
{
  for (float v : {3.45f, 3.35f}) {
    std::unique_ptr<Board> board = asleep();
    world.voltsFrom = {{fakeNow + 1000, v}};
    untilChunkRead(*board);
    untilChunkRead(*board);
    const uint32_t fallMs = fakeNow + 10000;
    world.intFallsAtMs = fallMs;
    world.climbAtMs = 0xFFFFFFFF;
    world.moveAtMs = fallMs + 200;
    world.landAtMs = 0xFFFFFFFF;
    runUntil(*board, fallMs + 20000 + 3 * kSlotPeriodMs);
    const bool air = captured.find(": now phase=1", captured.find("why=moved")) != std::string::npos;
    if (v > 3.4f) {
      uint32_t least, most, count;
      const uint32_t lowGapMs = ChipSatConfig::kSlottedDownlink ? 2 * kSlotPeriodMs - 500 : 2500;
      // with slots, from past the first packet awake, whose gap is the parked one
      txGaps(fallMs + 4000 + 2 * kSlotPeriodMs, fallMs + 20000 + 3 * kSlotPeriodMs, least, most, count);
      check(air && count >= (ChipSatConfig::kSlottedDownlink ? 1U : 5U) && least >= lowGapMs - 10 && most <= lowGapMs + 10, "low, moved and flown: the air, every other slot");
    } else {
      check(air && txAfter(fallMs) == world.txStart.size() && !world.gpsOn, "critical, moved and flown: the air, nothing sent, the GPS in standby");
    }
  }
}

#if CHIPSAT_PARKED_BURST
// changed under a board that booted on the defaults, the old one back
static uint8_t spreadingFactor(uint8_t sf)
{
  uint8_t &set = const_cast<ChipSatSettings::Settings &>(ChipSatSettings::active()).spreadingFactor;
  const uint8_t was = set;
  set = sf;
  return was;
}

// A ground packet's latitude back to degrees x 10^7 at the fake's 0.0001 degree
static int32_t groundLatE7(const std::vector<uint8_t> &p)
{
  const int32_t raw = static_cast<int32_t>(static_cast<uint32_t>(p[1] | p[2] << 8 | p[3] << 16) << 8) >> 8;
  return static_cast<int32_t>(lround(raw * 90.0 * 1e4 / 8388608.0)) * 1000;
}

// Parked with the burst, the settings at SF12: two wakes, each kParkedCopies copies of the 12-byte
// ground packet at SF7, copy k at a random moment in the k-th slot of the window, Stop1 between with the
// radio asleep and back on SF12. The same bytes in every copy of a wake but the copy number, the held
// position, 80 % as 50, the fake's 0 C and 0 mV, the fix 10 then 20 min old. The chip still gets one full
// record a wake
static void testBurst()
{
  const uint32_t wakeMs = ChipSatSettings::parkedWakeMs(ChipSatSettings::active());
  std::unique_ptr<Board> board = asleep();
  const uint8_t sfWas = spreadingFactor(12);
  const uint32_t asleepMs = world.standbyMs;
  const size_t first = world.txStart.size();
  const size_t eventsFrom = world.events.size();
  const int sleepsBefore = world.radioSleeps;
  runUntil(*board, asleepMs + 2 * (wakeMs + ChipSatConfig::kLandedJitterMs) + ChipSatConfig::kParkedBurstMs + 10000);

  const size_t n = ChipSatConfig::kParkedCopies;
  const std::vector<uint32_t> records = packetsIn(memory, asleepMs + 1, fakeNow);
  bool shape = world.txStart.size() == first + 2 * n && records.size() == 2;
  for (size_t i = first; shape && i < world.sent.size(); ++i) {
    shape = world.sent[i].size() == ChipSatTelemetry::kGroundPacketBytes && world.txSf[i] == 7;
  }
  printf("     parked: %u transmissions after parking, %u records\n", static_cast<unsigned int>(world.txStart.size() - first),
         static_cast<unsigned int>(records.size()));
  check(shape, "each wake sends its copies, 12 bytes at SF7, and nothing else; one record a wake on the chip");
  if (!shape) {
    spreadingFactor(sfWas);
    return;
  }

  std::vector<LogRecord> wakeRecords;
  for (const LogRecord &r : recordsIn(memory)) {
    if (r.type == ChipSatApp::kLogTypePacket && r.uptimeMs > asleepMs) {
      wakeRecords.push_back(r);
    }
  }
  bool slotted = true, spread = false, same = true, content = true;
  for (size_t w = 0; w < 2; ++w) {
    const uint32_t r = records[w];
    const std::vector<uint8_t> &c0 = world.sent[first + w * n];
    for (size_t k = 0; k < n; ++k) {
      const size_t i = first + w * n + k;
      const uint32_t offset = world.txStart[i] - r - k * ChipSatConfig::kParkedCopySlotMs;
      printf("     wake %u copy %u: %u ms into its slot\n", static_cast<unsigned int>(w), static_cast<unsigned int>(k),
             static_cast<unsigned int>(offset));
      slotted = slotted && world.txStart[i] >= r + k * ChipSatConfig::kParkedCopySlotMs &&
                offset < ChipSatConfig::kParkedCopySlotMs - ChipSatConfig::kParkedCopyGuardMs + 300;
      spread = spread || offset != world.txStart[first] - records[0];
      const std::vector<uint8_t> &c = world.sent[i];
      same = same && memcmp(&c[0], &c0[0], 9) == 0 && (c[9] & 0x1F) == (c0[9] & 0x1F) && c[10] == c0[10] &&
             c[9] >> 5 == k && c[11] == ChipSatTelemetry::calculateCRC8(c.data(), 11);
    }
    const uint32_t status = c0[7] | c0[8] << 8 | c0[9] << 16;
    const uint32_t sun = CHIPSAT_BOARD == CHIPSAT_BOARD_V272 ? 0 : 15;
    content = content && c0[0] == ChipSatSettings::active().csid && groundLatE7(c0) == latOf(wakeRecords[w].packet) &&
              groundLatE7(c0) > 370000000 && (status & 0x3F) == 50 && (status >> 6 & 0xF) == sun &&
              (status >> 10 & 0xF) == sun && (status >> 14 & 0xF) == (w == 0 ? 4u : 5u) && (status >> 18 & 0x7) == 2 &&
              c0[10] == 80;
  }
  check(slotted && spread, "copy k starts in slot k of the window, not at the same moment in each");
  check(same, "every copy of a wake the same bytes but its number 0 to n-1, each with its CRC-8");
  check(content, "the held position, charge 50, sun as read (15 on 2.7.1), fix age 10 then 20 min, 4-6 m, 0 C");

  // A copy keeps the board up for about half a second (the SF switch, the air time), so two copies
  // that land closer than that in neighbouring slots go back to back
  constexpr uint32_t kCopiesApartMs = 600;
  bool stopped = true;
  size_t previous = std::string::npos;
  size_t copy = first;
  for (size_t at = world.events.find('t', eventsFrom); at != std::string::npos; at = world.events.find('t', at + 1)) {
    const bool apart = previous != std::string::npos && world.txStart[copy] - world.txStart[copy - 1] > kCopiesApartMs;
    stopped = stopped && (!apart || world.events.find('s', previous) < at);
    previous = at;
    ++copy;
  }
  check(stopped && world.sleepsFlashOn == 0 && world.sleepsAwakeParts == 0 && world.sleepsWithRing == 0 && world.starved == 0,
        "Stop1 between every two copies more than 0.6 s apart, the chip, IMU and GPS off, the watchdog fed");
  check(world.radioSleeps - sleepsBefore >= static_cast<int>(2 * n) && world.radioAsleep && world.sfAsked == 12,
        "the radio asleep after each copy and on the settings' SF12 again");
  spreadingFactor(sfWas);
}

// Picked up and flown after a wake's third copy: the rest of the burst is dropped, and the next packet,
// the air's, is the 55-byte one at the settings' SF12
static void testBurstMotion()
{
  std::unique_ptr<Board> board = asleep();
  const uint8_t sfWas = spreadingFactor(12);
  const size_t first = world.txStart.size();
  while (world.txStart.size() < first + 3) {
    board->flight.loop();
    ++fakeNow;
  }
  const uint32_t movedMs = fakeNow + 500;
  world.intFallsAtMs = movedMs;
  world.moveAtMs = movedMs + 200;
  world.landAtMs = 0xFFFFFFFF;
  runUntil(*board, movedMs + 10000);
  const size_t next = txAfter(movedMs);
  check(captured.find("why=moved") != std::string::npos && next == first + 3 && next < world.sent.size() &&
        world.sent[next].size() == sizeof(ChipSatTelemetry::TelemetryPacket) && world.txSf[next] == 12,
        "moved mid-burst: no more copies, the air's next packet 55 bytes at SF12");
  spreadingFactor(sfWas);
}

// The shortest parked wake the settings take, 5 s, under the 10 s burst: every burst still goes out whole,
// and a wake's gauge reading is far enough from the last copy to move the band, here to Low's 20 min
static void testBurstShortWake()
{
  std::unique_ptr<Board> board = asleep(ChipSatSettings::kParkedWakeMinMs);
  const size_t n = ChipSatConfig::kParkedCopies;
  world.toaMs = 50;
  const uint32_t fromMs = fakeNow;
  runUntil(*board, fromMs + 300000);
  size_t wakes = 0;
  bool whole = true;
  size_t copies = n;
  for (size_t i = txAfter(fromMs); i < world.sent.size(); ++i) {
    if (world.sent[i][9] >> 5 == 0) {
      whole = whole && (wakes == 0 || copies == n);
      ++wakes;
      copies = 0;
    }
    ++copies;
  }
  printf("     a 5 s wake: %u bursts in 5 min\n", static_cast<unsigned int>(wakes));
  check(whole && wakes >= 15, "a parked wake under the burst's length: every copy of every burst goes out");
  world.voltsFrom = {{fakeNow, 3.47f}};
  runUntil(*board, fakeNow + 60000);
  check(countOf("band band=low was=nominal") == 1, "and the band still follows the cell");
  parked(0, 0);
}
#endif

#if CHIPSAT_BENCH_PARKED
// The bench parked image parks at the end of setup and wakes at once, so the boot packet, sent before
// the sensors start, is followed within seconds by one with readings, then one each parked wake interval
static void testBenchParked()
{
  std::unique_ptr<Board> board = boot(0xFFFFFFFF);
  const uint32_t wakeMs = ChipSatSettings::parkedWakeMs(ChipSatSettings::active());
  runUntil(*board, 30000);
  std::vector<ChipSatTelemetry::TelemetryPacket> first;   // sentAfter() skips the boot packet, sent at 0 ms here
  for (const std::vector<uint8_t> &raw : world.sent) {
    ChipSatTelemetry::TelemetryPacket p;
    memcpy(&p, raw.data(), sizeof p);
    first.push_back(p);
  }
  const uint8_t readings = ChipSatTelemetry::kQuaternionValidBit | ChipSatTelemetry::kEnvironmentalValidBit;
  check(first.size() == 2 && first[0].sensorValidity == 0 && (first[1].sensorValidity & readings) == readings &&
        world.txStart.size() == 2 && world.txStart[1] < 15000,
        "bench parked: the boot packet with nothing valid, then one with readings inside 15 s");
  if (world.txStart.size() < 2) {
    return;
  }
  runUntil(*board, world.txStart[1] + wakeMs + ChipSatConfig::kLandedJitterMs + 10000);
  check(world.txStart.size() == 3 && world.txStart[2] - world.txStart[1] >= wakeMs - ChipSatConfig::kLandedJitterMs - 4000 &&
        world.txStart[2] - world.txStart[1] <= wakeMs + ChipSatConfig::kLandedJitterMs + 4000,
        "and the next a parked wake interval later");
}

// The bench image booted in Low: no boot packet, parked at once all the same, its first wake at once
// with the packet at low power by the gate (3.45 V less half the default sag), then one each 20 min
static void testBenchParkedLow()
{
  std::unique_ptr<Board> board = boot(0xFFFFFFFF, volts(3.45f));
  runUntil(*board, 30000);
  check(countOf("band band=low v=3.450") == 1 && world.txStart.size() == 1 && world.txLow[0] && world.txStart[0] < 15000,
        "bench parked, low: no boot packet, the first wake's packet at low power inside 15 s");
  if (world.txStart.empty()) {
    return;
  }
  runUntil(*board, world.txStart[0] + ChipSatConfig::kParkedWakeLowMs + ChipSatConfig::kLandedJitterMs + 10000);
  check(world.txStart.size() == 2 && world.txStart[1] - world.txStart[0] >= ChipSatConfig::kParkedWakeLowMs - ChipSatConfig::kLandedJitterMs - 4000 &&
        world.txStart[1] - world.txStart[0] <= ChipSatConfig::kParkedWakeLowMs + ChipSatConfig::kLandedJitterMs + 4000,
        "and the next 20 min later, Low's parked wake");
}

#endif

#if CHIPSAT_PARKED_ADAPTIVE
static uint32_t widestGapAfter(uint32_t fromMs, uint32_t toMs, uint32_t &least)
{
  uint32_t most = 0;
  least = 0xFFFFFFFF;
  for (size_t i = txAfter(fromMs) + 1; i < world.txStart.size() && world.txStart[i] <= toMs; ++i) {
    least = std::min(least, world.txStart[i] - world.txEnd[i - 1]);
    most = std::max(most, world.txStart[i] - world.txEnd[i - 1]);
  }
  return most;
}

// Parked with the gauge choosing: the settings' 10 min until an hour of CRATE is in. Then, a 0.1 mA
// floor under the 10 min wakes at 80 %, the shortest rung, 5 min, the wake already waiting moved up. At
// the 20 % reserve the longest, 6 h. A motion wake clears the hour: parked again, the settings' 10 min
static void testParkedAdaptive()
{
  std::unique_ptr<Board> board = asleep();
  const uint32_t parkedMs = world.standbyMs;
  world.gaugeCrate = -(0.1f + 6 * ChipSatConfig::kPacketWakeMah) / ChipSatConstants::kCellMah * 100.0f;
  const size_t capturedAt = captured.size();
  runUntil(*board, parkedMs + 3600000 - 30000);
  uint32_t least = 0;
  uint32_t most = widestGapAfter(parkedMs, fakeNow, least);
  check(captured.find("wake nexts=", capturedAt) == std::string::npos && least >= 598000 && most <= 603500,
        "under an hour parked: the settings' 10 min");

  runUntil(*board, parkedMs + 3600000 + 1800000);
  const uint32_t chosenMs = lineMs("wake nexts=300 was=600", capturedAt);
  most = widestGapAfter(chosenMs, fakeNow, least);
  printf("     chose 5 min at %u ms, an hour %u ms after parking; gaps after %u to %u ms\n", static_cast<unsigned int>(chosenMs),
         static_cast<unsigned int>(chosenMs - parkedMs), static_cast<unsigned int>(least), static_cast<unsigned int>(most));
  check(chosenMs >= parkedMs + 3600000 && chosenMs <= parkedMs + 3600000 + 31000 && least >= 298000 && most <= 303500,
        "an hour parked, 80 % and a 0.1 mA floor: 5 min, from the next wake on");

  world.gaugePercent = 20.0f;
  const size_t reserveAt = captured.size();
  runUntil(*board, fakeNow + 700000);
  const uint32_t reserveMs = lineMs("wake nexts=21600 was=300", reserveAt);
  const size_t sentThen = world.txStart.size();
  runUntil(*board, fakeNow + 3600000);
  check(reserveMs != 0 && world.txStart.size() == sentThen, "at the 20 % reserve: 6 h, chosen at the next bucket, nothing sent for the hour after");

  const size_t movedAt = captured.size();
  world.gaugePercent = 80.0f;
  world.intFallsAtMs = fakeNow + 5000;
  runUntil(*board, fakeNow + 60000);
  const uint32_t againMs = lineMs(" asleep fixes=", movedAt);
  runUntil(*board, againMs + 3 * 600000 + 10000);
  most = widestGapAfter(againMs, fakeNow, least);
  check(againMs != 0 && captured.find("wake nexts=", movedAt) == std::string::npos && least >= 598000 && most <= 603500,
        "moved and parked again: the hour starts over, the settings' 10 min");
}
#endif

#if CHIPSAT_DOWNLINK == CHIPSAT_DOWNLINK_LRFHSS
static uint16_t counterOf(const std::vector<uint8_t> &sent)
{
  ChipSatTelemetry::TelemetryPacket packet;
  memcpy(&packet, sent.data(), sizeof packet);
  return packet.packetCounter;
}

// CSID 255 of the default 100 slots in 8 s is slot 55, 4400 ms into each period
static void testSlots()
{
  std::unique_ptr<Board> board = boot(0xFFFFFFFF);
  check(world.txStart.empty() && countOf("mod=lrfhss cr=2/3 hdr=3 grid=3.9 bw=722.7 hop=299 devoff=0 boards=100 periodms=8000") == 1 &&
        countOf("schedule from=poweron atms=300 slotms=4400") == 1,
        "slots: nothing sent by the setup, the console has what it sends, the slots and the schedule's start");
  runUntil(*board, 100000);
  bool inSlot = world.txStart.size() == 12, counted = true;
  for (size_t i = 0; i < world.txStart.size(); ++i) {
    inSlot = inSlot && world.txStart[i] >= 4400 + 8000 * i && world.txStart[i] < 4410 + 8000 * i;
    counted = counted && counterOf(world.sent[i]) == i && world.txCounter[i] == static_cast<int>(i);
  }
  check(inSlot, "slots: a packet in each of the board's own from the first on, at the air's 1 s gap");
  check(counted, "the first is counter 0, and the radio has each packet's own counter for its hop ID");
  check(countOf("send step=start hop=299 slotus=") == 12, "and the console the hop ID and the time into the slot");

  auto &settings = const_cast<ChipSatSettings::Settings &>(ChipSatSettings::active());
  const ChipSatDevices::LrFhss::Format was = settings.fhss;
  settings.fhss = ChipSatDevices::LrFhss::presetFormat(2, 255);
  runUntil(*board, 120000);
  char hop[48];
  snprintf(hop, sizeof hop, "start hop=%u slotus=", ChipSatDevices::LrFhss::rotatingHopId(255, 13, 384));
  check(countOf(hop) == 1, "a rotating hop ID: each packet's own, from the packet's counter");
  settings.fhss = was;

  // a pass 60 ms long over a slot's start
  runUntil(*board, 124390);
  fakeNow += 65;
  const size_t before = world.txStart.size();
  runUntil(*board, 132390);
  const size_t late = world.txStart.size();
  runUntil(*board, 133000);
  check(before == late && world.txStart.size() == late + 1, "a slot missed by over 50 ms is skipped, the next one used");
}

// Gap 0 and nothing sent: once a slot all the same
static void testSlotHeld()
{
  std::unique_ptr<Board> board = boot(6000, volts(3.35f));
  auto &settings = const_cast<ChipSatSettings::Settings &>(ChipSatSettings::active());
  const uint32_t was = settings.transmit[1].fixedMs;
  settings.transmit[1].fixedMs = 0;
  runUntil(*board, 84000);
  settings.transmit[1].fixedMs = was;
  printf("     held %u times in 10 slots\n", static_cast<unsigned int>(countOf("held band=critical")));
  check(world.txStart.empty() && countOf("held band=critical") == 10, "critical at gap 0: one packet held a slot, not one a pass");
}

// 100 s up, then a reset, the RTC 3 % fast and 5.2 s past the last save before the next boot reads it
static void testSlotsAfterReset()
{
  std::unique_ptr<Board> board = boot(0xFFFFFFFF, [] { world.lsi = 1.03; });
  runUntil(*board, 100000);
  const World was = world;
  const auto again = [&was](ResetCause cause, bool died, float v) {
    return [&was, cause, died, v] {
      std::copy(was.kept, was.kept + 5, world.kept);
      world.lsi = was.lsi;
      world.rtcTicks = static_cast<uint32_t>(105200 * was.lsi);
      world.resetCause = cause;
      world.diedUnderLoad = died;
      world.gaugeVolts = v;
    };
  };
  ResetCause watchdog;
  watchdog.independentWatchdog = watchdog.pin = true;
  board = boot(0xFFFFFFFF, again(watchdog, false, 3.9f));
  runUntil(*board, 60000);
  bool kept = world.txStart.size() >= 6;
  for (uint32_t t : world.txStart) {
    const uint32_t into = (105200 + t - 4400) % 8000;
    kept = kept && (into < 60 || into > 7990);
  }
  printf("     after the reset the first packet is %u ms into its old slot\n", (105200 + world.txStart[0] - 4400) % 8000);
  check(kept && countOf("schedule from=restored") == 1, "a watchdog reset 100 s in: the same slots as before it");

  ResetCause power;
  power.brownOut = power.pin = true;
  board = boot(0xFFFFFFFF, again(power, false, 3.9f));
  check(countOf("schedule from=poweron atms=300 ") == 1, "power gone: from 0, whatever the backup registers held on to");
  unsigned int atMs[2] = {};
  for (size_t i = 0; i < 2; ++i) {
    board = boot(0xFFFFFFFF, again(power, true, i == 0 ? 3.9f : 3.9001f));
    const size_t at = captured.find("schedule from=random atms=");
    if (at != std::string::npos) {
      atMs[i] = static_cast<unsigned int>(atoi(captured.c_str() + at + 26));
    }
  }
  printf("     cut under load, 0.1 mV apart: %u and %u ms\n", atMs[0], atMs[1]);
  check(atMs[0] != 0 && atMs[1] != 0 && atMs[0] != atMs[1], "power gone with VL set: a random place in the period, not the same one each time");

  // The cut's own boot reset before its first loop, 4 s after the power came back: once in the gauge
  // read, before the schedule has started, and once with the setup done
  const auto afterThat = [&watchdog](const World &before) {
    return [&watchdog, before] {
      std::copy(before.kept, before.kept + 5, world.kept);
      world.rtcTicks = before.rtcTicks + 4000;
      world.resetCause = watchdog;
    };
  };
  bool reset = false;
  try {
    boot(0xFFFFFFFF, [&again, &power] {
      again(power, false, 3.9f)();
      world.resetInGauge = true;
    });
  } catch (const ResetInSetup &) {
    reset = true;
  }
  board = boot(0xFFFFFFFF, afterThat(World(world)));
  check(reset && countOf("schedule from=poweron atms=300 ") == 1,
        "power gone, then a watchdog reset in the first gauge read: not the time from before the cut");
  board = boot(0xFFFFFFFF, [&again, &power] {
    again(power, false, 3.9f)();
    world.lsi = 1.0;
  });
  board = boot(0xFFFFFFFF, afterThat(World(world)));
  check(countOf("schedule from=restored atms=4300 ") == 1, "power gone, then a watchdog reset before the first loop: counted from the power coming back");

  board = boot(0xFFFFFFFF);
  board = boot(0xFFFFFFFF, afterThat(World(world)));
  check(countOf("schedule from=restored atms=4300 ") == 1, "a power-on, then a watchdog reset late in the setup: counted from the power-on");
}

// transmissions that started from ms on, and how many of them in CSID 255's slot of UTC
static size_t inUtcSlots(uint32_t fromMs, size_t &sent)
{
  size_t in = 0;
  sent = 0;
  for (uint32_t t : world.txStart) {
    if (t >= fromMs) {
      ++sent;
      in += (world.utcAtZeroMs + t - 4400) % 8000 < 60 ? 1 : 0;
    }
  }
  return in;
}

// the slot events on the chip in order, by what, the last one's detail in detail
static std::string slotEvents(int32_t &detail)
{
  std::string out;
  for (const SystemRecord &r : systemOnChip()) {
    if (r.source == ChipSatLog::kSourceSlots) {
      out += static_cast<char>('0' + r.what);
      detail = static_cast<int32_t>(r.detail);
    }
  }
  return out;
}

// Two boards switched on 37.723 s apart a minute before midnight, their first 6 s of GPS time 150 ms out
// at 20 ms. The second also has a frame 80 ms late, one 400 ms late and one 500 ms ahead
static void testSlotsGps()
{
  using namespace ChipSatLog;
  const uint64_t beforeMidnight = 20774ULL * 86400000 - 60000;
  std::unique_ptr<Board> board;
  for (uint32_t i = 0; i < 2; ++i) {
    board = boot(0xFFFFFFFF, [i, beforeMidnight] {
      world.utcAtZeroMs = beforeMidnight + i * 37723;
      world.fixFromMs = world.utcFromMs = 20000;
      world.utcRoughMs = 6000;
      world.pvtTakesMs = 100;
    });
    if (i == 1) {
      world.utcLateAtMs = 41000;
      world.utcLateMs = 80;
      world.utcJumpAtMs = 52000;
    }
    runUntil(*board, 58000);
    world.utcLateAtMs = 63000;
    world.utcLateMs = i * 400;
    runUntil(*board, 120000);
    const uint32_t lockMs = lineMs("schedule from=gps first=1", 0);
    size_t sent;
    const size_t in = inUtcSlots(lockMs, sent);
    int32_t movedMs = static_cast<int32_t>(world.utcAtZeroMs % 8000);
    movedMs -= movedMs > 4000 ? 8000 : 0;
    int32_t detail = 0;
    const std::string events = slotEvents(detail);
    printf("     board %u: GPS time at %u ms, %u of %u packets in their UTC slot, the slots moved %d ms\n", i,
           static_cast<unsigned int>(lockMs), static_cast<unsigned int>(in), static_cast<unsigned int>(sent), static_cast<int>(detail));
    check(lockMs >= 30000 && lockMs < 30200 && countOf("schedule from=gps") == 1, "GPS time from the fifth stamp under 1 ms, once");
    check(sent >= 10 && in == sent, "every packet after it in its slot of UTC, midnight included");
    check(events == "14" && abs(detail - movedMs) <= 1 && onChip(kSourceSlots, kSlotsGps, kPartGps, kWhyFirstTime),
          "on the chip: from power-on, then GPS with how far the slots moved");
  }

  world.utcAtZeroMs += 15;
  runUntil(*board, 140000);
  const size_t held = countOf("schedule from=gps");
  world.utcAtZeroMs += 15;
  runUntil(*board, 175000);
  size_t sent;
  check(held == 1 && countOf("schedule from=gps") == 2 && countOf("schedule from=gps first=0 movedms=30 ") == 1 &&
        inUtcSlots(151000, sent) == sent && sent >= 2, "15 ms off is left, 30 ms moved");

  const World was = world;
  board = boot(0xFFFFFFFF, [&was] {
    std::copy(was.kept, was.kept + 5, world.kept);
    world.utcAtZeroMs = was.utcAtZeroMs + 180200;
    world.rtcTicks = 180200;
    world.resetCause.independentWatchdog = world.resetCause.pin = true;
  });
  runUntil(*board, 60000);
  check(inUtcSlots(0, sent) == sent && sent >= 6 && countOf("schedule from=restored") == 1 && countOf("schedule from=gps") == 0,
        "a watchdog reset, no GPS yet: still in its slots of UTC");
}

// GPS time coming mid-packet and between packets, moving the slots by anything: never two packets on air
// at once or closer than the gap, and in Low no closer than its own
static ChipSatDevices::Gps *currentGps = nullptr;
static void testSlotsMovedUnderTx()
{
  uint32_t nearest = 0xFFFFFFFF, nearestLow = 0xFFFFFFFF;
  size_t moved = 0, midPacket = 0;
  for (uint32_t i = 0; i < 32; ++i) {
    const bool low = i % 2 != 0;
    std::unique_ptr<Board> board = boot(6000, [i, low] {
      world.gaugeVolts = low ? 3.45f : 3.9f;
      world.utcAtZeroMs += i / 2 * 511;
      world.fixFromMs = 8000;   // the first fix is sent whatever the band's gap, so before any of this
      world.utcFromMs = 20000 + i / 2 * 1000;
      world.toaMs = 2200;
    });
    currentGps = &board->gps;
    board->system.onWait([] { currentGps->service(); });   // as the sketch does
    runUntil(*board, 80000);
    const uint32_t lockMs = lineMs("schedule from=gps first=1", 0);
    moved += lockMs != 0 ? 1 : 0;
    for (size_t t = 1; t < world.txStart.size(); ++t) {
      uint32_t &least = low ? nearestLow : nearest;
      least = std::min(least, world.txStart[t] - world.txEnd[t - 1]);
      midPacket += lockMs > world.txStart[t] && lockMs < world.txEnd[t] ? 1 : 0;
    }
  }
  printf("     moved in %u of 32 runs, %u mid-packet; packets at least %u ms apart, low %u\n", static_cast<unsigned int>(moved),
         static_cast<unsigned int>(midPacket), static_cast<unsigned int>(nearest), static_cast<unsigned int>(nearestLow));
  check(moved == 32 && midPacket >= 3 && nearest >= 1000 && nearestLow >= 9000,
        "the slots moved under a packet or right after one: the air's 1 s gap still kept, low's 9 s too");
}

// On GPS time from its flight, parked, and picked up and flown 903 s later. Its GPS answers 4 s after a
// wake if at all
static std::unique_ptr<Board> flownAgain(uint32_t &wokeMs, size_t &capturedAt)
{
  std::unique_ptr<Board> board = flyAndLand(100000, 5000);
  world.utcFromMs = 100000;
  world.utcAtZeroMs += 1234;
  world.fixAfterWakeMs = 4000;
  runUntil(*board, 340000);
  check(countOf("schedule from=gps") == 1 && world.standbys == 1, "on GPS time in the air, then parked");
  capturedAt = captured.size();
  const uint32_t fallMs = fakeNow + 903456;
  world.intFallsAtMs = fallMs;
  world.climbAtMs = 0xFFFFFFFF;
  world.moveAtMs = fallMs + 200;
  world.landAtMs = 0xFFFFFFFF;
  runUntil(*board, fallMs + 500);
  wokeMs = lineMs("schedule from=", capturedAt);
  check(wokeMs >= fallMs && captured.find("schedule from=lost", capturedAt) != std::string::npos, "nothing about the slots till the wake, then lost");
  printf("     awake at %u ms, %u ms of them in Stop1\n", static_cast<unsigned int>(wokeMs), static_cast<unsigned int>(world.sleptMs));
  return board;
}

static void testSlotsAfterWake()
{
  using namespace ChipSatLog;
  uint32_t wokeMs;
  size_t capturedAt, sent;
  int32_t detail = 0;
  std::unique_ptr<Board> board = flownAgain(wokeMs, capturedAt);
  runUntil(*board, wokeMs + 90000);
  uint32_t lockMs = lineMs("schedule from=gps first=1", capturedAt);
  size_t in = inUtcSlots(lockMs, sent);
  printf("     back on GPS time %u ms after the wake, %u of %u packets in their UTC slot\n", static_cast<unsigned int>(lockMs - wokeMs),
         static_cast<unsigned int>(in), static_cast<unsigned int>(sent));
  check(wokeMs != 0 && lockMs >= wokeMs + 7000 && lockMs <= wokeMs + 10000 && sent >= 9 && in == sent,
        "woken by motion: lost, and back in its own slot of UTC on the fifth stamp since, inside 10 s");
  check(slotEvents(detail) == "1454" && onChip(kSourceSlots, kSlotsLost, kPartNone, kWhyStopped), "and all of it on the chip");

  board = flownAgain(wokeMs, capturedAt);
  world.fixFromMs = 0xFFFFFFFF;
  runUntil(*board, wokeMs + 90000);
  bool everyPeriod = true;
  size_t after = 0;
  for (size_t i = txAfter(wokeMs) + 1; i < world.txStart.size(); ++i, ++after) {
    const uint32_t gap = world.txStart[i] - world.txStart[i - 1];
    everyPeriod = everyPeriod && gap >= 7950 && gap <= 8050;
  }
  check(everyPeriod && after >= 9 && captured.find("schedule from=gps", capturedAt) == std::string::npos && slotEvents(detail) == "145",
        "the same with no GPS after it: a packet every period, the slots still lost on the console and the chip");

  board = flownAgain(wokeMs, capturedAt);
  world.utcRoughMs = 6000;
  runUntil(*board, wokeMs + 90000);
  lockMs = lineMs("schedule from=gps first=1", capturedAt);
  in = inUtcSlots(lockMs, sent);
  check(lockMs >= wokeMs + 13000 && lockMs <= wokeMs + 16000 && sent >= 8 && in == sent && occurrences(captured.substr(capturedAt), "from=gps") == 1,
        "and with 6 s of 20 ms stamps first: only the good ones after them count");

  board = asleep();
  capturedAt = captured.size();
  world.intFallsAtMs = fakeNow + 1000;
  runUntil(*board, fakeNow + 5000);
  check(countOf("schedule from=gps") == 0 && captured.find("schedule from=lost", capturedAt) != std::string::npos,
        "never had GPS time: the wake says lost as well");
}
#endif

int main()
{
#if CHIPSAT_DOWNLINK == CHIPSAT_DOWNLINK_LRFHSS
  testSlots();
  testSlotHeld();
  testSlotsAfterReset();
  testSlotsGps();
  testSlotsMovedUnderTx();
  if (ChipSatConfig::kWakeOnMotion) {
    testSlotsAfterWake();
  }
#endif
#if CHIPSAT_PARKED_BURST
  testBurst();
  testBurstShortWake();
  if (ChipSatConfig::kWakeOnMotion) {
    testBurstMotion();
  }
  printf("%s: %d checks, %d failed\n", failures == 0 ? "PASSED" : "FAILED", checks, failures);
  return failures == 0 ? 0 : 1;
#endif
#if CHIPSAT_PARKED_ADAPTIVE
  testParkedWakeFunction();
  testParkedAdaptive();
  printf("%s: %d checks, %d failed\n", failures == 0 ? "PASSED" : "FAILED", checks, failures);
  return failures == 0 ? 0 : 1;
#endif
#if CHIPSAT_BENCH_PARKED
  testBenchParked();
  testBenchParkedLow();
  printf("%s: %d checks, %d failed\n", failures == 0 ? "PASSED" : "FAILED", checks, failures);
  return failures == 0 ? 0 : 1;
#endif
  printf("module %s\n", ChipSatSettings::active().module == ChipSatSettings::kModuleHp ? "hp" : "le");
  testChangeDuringTx();
  testChangeBetweenTx();
  testRingOnTakeoff();
  testAirLogBands();
  testGroundLogBands();
  testLogGaugeUnread();
  testRingKeepsFixedGapOnGround();
  testBootAirLogBands();
  testBootAirTransmitGap();
  testStuckErase();
  testBackToBackSf12();
  testGroundZeroReachesTheChipAtOnce();
  testImuPinAtBoot();
  testStartLine();
  testClockAroundRadio();
  testSystemSensor();
  testSystemPhase();
  testSystemRadio();
  testGroundGapRules();
  testFixToHold();
  testSetTimes();
  testPadLanding();
  testFixSentAtOnce();
  testMoveDuringSearch();
  testAsleep();
  testAsleepRecord();
  testAsleepGauge();
  testAsleepGps();
  testAsleepTilt();
  testAsleepClimb();
  testAsleepDescent();
  testAsleepBaroStep();
  testAsleepImuDead();
  testAsleepGroundZero();
  testLed();
  if (ChipSatConfig::kWakeOnMotion) {
    testMotionWake();
    testMotionWakeToAir();
    testImuIntLow();
  } else {
    testMotionWakeOff();
  }
  testBarometerOffAir();
  testDeskKnockedOffAir();
  testLandedNoFixGroundGap();
  testBandFunction();
  testParkedWakeFunction();
  testStartNominal();
  testStartListens(3.45f, ChipSatLog::kBatteryLow, "low");
  testStartListens(3.35f, ChipSatLog::kBatteryCritical, "critical");
  testStartNoGauge();
  testStartLatch();
  testStartTakeoff();
  testGroundBandParks(3.45f, ChipSatLog::kBatteryLow);
  testGroundBandParks(3.30f, ChipSatLog::kBatteryCritical);
  testAirBands();
  testTakeoffBeforePark();
  testLandedBandLifts(3.47f, "low");
  testLandedBandLifts(3.60f, "nominal");
  testLandedLow();
  testParkedLow();
  testParkedCritical();
  testGate();
  if (ChipSatConfig::kWakeOnMotion) {
    testMotionWakeBands();
  }
  printf("%s: %d checks, %d failed\n", failures == 0 ? "PASSED" : "FAILED", checks, failures);
  return failures == 0 ? 0 : 1;
}
