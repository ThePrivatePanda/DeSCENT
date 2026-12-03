// FlightController's loop on the laptop: the real phase, watchdogs, flash log and settings, fake
// drivers and a chip kept in RAM, and the landed states down to the wakes while asleep. Once per
// module
//   for m in 1 2; do g++ -std=gnu++17 -Wall -Wextra -Itest/mock -I../V2_6_X_Code/src -DCHIPSAT_RADIO_MODULE=$m test/test_flight_loop.cpp ../V2_6_X_Code/src/app/{FlightController,FlashLog,Phase,Health,SensorWatch,Telemetry,RateGap,ImuValidity}.cpp ../V2_6_X_Code/src/Settings.cpp ../V2_6_X_Code/src/log/Log.cpp -o /tmp/flightloop$m && /tmp/flightloop$m; done
// Once more with -DCHIPSAT_IMU_DRIVER=1 for the motion wake turned off (kWakeOnMotion follows the driver)
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <memory>
#include <string>
#include <vector>
#include "app/FlightController.h"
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
  int standbys = 0;
  int wakes = 0;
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
  bool gaugeValid = true;
  uint32_t imuStopsAtMs = 0xFFFFFFFF;   // no reports from here on, the hub still answers
  bool startFails = false;
  bool onAir = false;
  float txOffsetM = 0.0f;   // the barometer this far off on a conversion that overlaps a transmission
  uint32_t knockEveryMs = 0;   // one moving reading this often
  uint32_t envStartedMs = 0;
  std::string boot;   // the IMU's pin, Wire and the IMU's begin, in the order they ran
  uint32_t intFallsAtMs = 0xFFFFFFFF;   // the stability detector leaves stable: its report queued, INT low
  bool stabilityExited = false;   // queued since the IMU's last sleep
  bool intLow = false;            // the hub has something to be read
  bool intWatched = false;
  bool intWatchedEver = false;
  int drains = 0;
  int sleepsIntLow = 0;   // Stop1 entered with INT watched and already low: nothing would end it
};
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

// the packet records of one chip image between two uptimes, as uptimes in chip order
static std::vector<uint32_t> packetsIn(const std::vector<uint8_t> &chip, uint32_t fromMs, uint32_t toMs)
{
  std::vector<uint32_t> out;
  LogRecord record;
  for (uint32_t index = 0; index < ChipSatApp::kLogRecordCount; ++index) {
    if (ChipSatApp::decodeRecord(&chip[index * ChipSatApp::kLogRecordSize], record) &&
        record.type == ChipSatApp::kLogTypePacket && record.uptimeMs >= fromMs && record.uptimeMs <= toMs) {
      out.push_back(record.uptimeMs);
    }
  }
  return out;
}

static void fed()
{
  if (fakeNow >= world.asleepFromMs) {
    world.longestUnfedMs = std::max(world.longestUnfedMs, fakeNow - world.fedMs);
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
  world.sleepsWithRing += currentLog->waiting() > 0 ? 1 : 0;
  world.sleepsFlashOn += currentFlash->paused() ? 0 : 1;
  world.sleepsAwakeParts += !currentImu->sleeping() || world.gpsOn ? 1 : 0;
  world.sleepsIntLow += world.intWatched && world.intLow ? 1 : 0;
  if (world.intWatched && world.intFallsAtMs > fakeNow && world.intFallsAtMs - fakeNow <= ms) {
    const uint32_t slept = world.intFallsAtMs - fakeNow;
    fakeNow = world.intFallsAtMs;
    intFalls();
    return Slept{slept, true};
  }
  fakeNow += ms;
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
void System::startWatchdog(uint32_t) {}
void System::feedWatchdog() const { fed(); }
ResetCause System::readAndClearResetCause() { return ResetCause(); }
void System::paintStack() {}
uint32_t System::stackUntouchedBytes() const { return 1000; }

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

Status I2cBus::begin(uint32_t, uint32_t) { world.boot += "wire "; return Status::Ok; }
bool I2cBus::recover(uint32_t) { return false; }
bool I2cBus::faulted(uint32_t) const { return false; }
bool I2cBus::imuResetDue(uint32_t) const { return false; }
}

namespace ChipSatDevices
{
// lying still, a report every interval
Imu::Imu(ChipSatPlatform::I2cBus &bus, ChipSatPlatform::System &system) : bus_(bus), system_(system) {}
Status Imu::begin(uint16_t ms) { world.boot += "imu "; reportIntervalMs_ = ms; ready_ = true; return Status::Ok; }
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
Status Imu::wake() { sleeping_ = false; return Status::Ok; }
Status Imu::resetHub() { return Status::Ok; }
Status Imu::fullRestart() { return Status::Ok; }
void Imu::pinReset(uint8_t reason) { world.boot += "pin" + std::to_string(reason) + " "; }

// a NAV-PVT a second from fixFromMs, each a trusted fix up to noFixFromMs, its latitude the second it
// came. UTC from utcFromMs
Gps::Gps(ChipSatPlatform::Uart &port, ChipSatPlatform::System &system) : port_(port), system_(system) {}
Status Gps::begin() { ready_ = true; return Status::Ok; }
Status Gps::read() { return Status::Ok; }
void Gps::service()
{
  const uint32_t second = fakeNow - fakeNow % 1000;
  if (standby_ || fakeNow < world.fixFromMs || fakeNow - world.gpsWokeMs < world.fixAfterWakeMs ||
      (pvtSeen_ && second == lastPvtMs_) || second == world.fixMissingMs) {
    return;
  }
  pvtSeen_ = byteSeen_ = true;
  lastPvtMs_ = lastByteMs_ = second;
  data_.valid = fakeNow < world.noFixFromMs;
  data_.updatedMs = second;
  data_.latitudeE7 = 370000000 + static_cast<int32_t>(second / 1000);
  data_.horizontalAccuracyMm = world.fixHaccMm + (second / 1000 % 5) * 100;
  utcValid_ = fakeNow >= world.utcFromMs;
  utcUptimeMs_ = second;
  utcEpoch_ = 1794800000 + second / 1000;
}
void Gps::restartPort() { world.gpsTouchedAsleep += standby_ ? 1 : 0; }
void Gps::hotStart() { world.gpsTouchedAsleep += standby_ ? 1 : 0; }
void Gps::standby()
{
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

FuelGauge::FuelGauge(ChipSatPlatform::I2cBus &bus, ChipSatPlatform::System &system) : bus_(bus), system_(system) {}
Status FuelGauge::begin() { ready_ = true; return Status::Ok; }
Status FuelGauge::read()
{
  data_.valid = world.gaugeValid;
  data_.updatedMs = fakeNow;
  data_.cellPercentage = world.gaugePercent;
  data_.cellVoltage = 3.9f;
  return Status::Ok;
}
bool FuelGauge::restart() { return true; }

Radio::Radio(ChipSatPlatform::System &system) : system_(system) {}
Status Radio::begin() { return Status::Ok; }
Status Radio::setCurrentLimit() { return Status::Ok; }
float Radio::currentLimitMa() { return 140.0f; }
Status Radio::setOutputPower() { return Status::Ok; }
Status Radio::applyPaConfig() { return Status::Ok; }
Status Radio::startTransmit(const uint8_t *data, size_t length)
{
  if (world.startFails) {
    return Status::Failed;
  }
  world.txFromAwake += !world.txStart.empty() && !world.radioAsleep ? 1 : 0;
  world.radioAsleep = false;   // the HAL's wake, before the first command
  world.sent.emplace_back(data, data + length);
  world.onAir = true;
  world.txStartedMs = fakeNow;
  world.txStart.push_back(fakeNow);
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
// too, which wakes it on its 1 Hz reading and is the hint a second later
static std::unique_ptr<Board> boot(uint32_t airAtMs)
{
  fakeNow = 0;
  captured.clear();
  consoleSentNs = 0;
  world = World();
  if (airAtMs != 0xFFFFFFFF) {
    world.climbAtMs = airAtMs - airAtMs % 1000 - 1000;
    world.moveAtMs = world.climbAtMs;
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

// uptimes of this boot's packet records on the chip, sorted
static std::vector<uint32_t> packetUptimes()
{
  std::vector<uint32_t> out;
  LogRecord record;
  for (uint32_t index = 0; index < ChipSatApp::kLogRecordCount; ++index) {
    if (ChipSatApp::decodeRecord(&memory[index * ChipSatApp::kLogRecordSize], record) &&
        record.type == ChipSatApp::kLogTypePacket) {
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

// Boot-air sends at the air's 1 s gap until it ends at rest at 30 s, and the ground's 60 s gap puts
// the next packet at 90 s, on air 90.0-90.5 s. Barometer readings taken on air never reach the
// phase, so the take-off inside it is the IMU's: a knock at 75 s puts it at 20 Hz, and a drone
// starting at 89.3 s is the hint on its 20th moving reading, 90.25 s
static void testChangeDuringTx()
{
  std::unique_ptr<Board> board = boot(0xFFFFFFFF);
  world.knockEveryMs = 75000;
  world.moveAtMs = 89300;
  runUntil(*board, 93000);
  const size_t line = captured.find(": now phase=1");
  const uint32_t airMs = line == std::string::npos ? 0 : static_cast<uint32_t>(atol(captured.c_str() + captured.rfind("I PHASE ", line) + 8));
  const size_t during = txAfter(89000);
  check(during + 1 < world.txStart.size() && world.txStart[during] < airMs && world.txEnd[during] > airMs,
        "the take-off lands inside a transmission");
  if (during + 1 < world.txStart.size()) {
    const uint32_t wait = world.txStart[during + 1] - world.txEnd[during];
    printf("     next packet %u ms after that one ended\n", static_cast<unsigned int>(wait));
    check(wait <= 20, "a phase change during the TX wait still makes the next packet due at once");
  }
}

static void testChangeBetweenTx()
{
  std::unique_ptr<Board> board = boot(70000);
  runUntil(*board, 72000);
  const size_t line = captured.find(": now phase=1");
  const uint32_t airMs = line == std::string::npos ? 0 : static_cast<uint32_t>(atol(captured.c_str() + captured.rfind("I PHASE ", line) + 8));
  const size_t next = txAfter(61000);
  printf("     the air at %u ms, the next packet at %u ms\n", static_cast<unsigned int>(airMs),
         static_cast<unsigned int>(next < world.txStart.size() ? world.txStart[next] : 0));
  check(airMs > 61000 && next < world.txStart.size() && world.txStart[next] >= airMs && world.txStart[next] <= airMs + 400,
        "a phase change between packets makes the next one due at once");
}

// boot-air ends about 30 s in (IMU quiet, barometer still), then the ground keeps one record per
// 10 s. The take-off at 60.1 s puts the ring's last 30 s on the chip
static void testRingOnTakeoff()
{
  std::unique_ptr<Board> board = boot(60100);
  runUntil(*board, 66000);
  const std::vector<uint32_t> ups = packetUptimes();
  uint32_t worstGap = 0;
  uint32_t inWindow = 0;
  for (size_t i = 1; i < ups.size(); ++i) {
    if (ups[i - 1] >= 60100 - 28000 && ups[i] <= 65000) {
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
    groundKept += up >= 31000 && up < 60100 - 30000 ? 1 : 0;
  }
  check(groundKept == 0, "the ground before the ring's 30 s is only the trickle");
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

// In the air the band for the charge is the gap, and it moves at the next cycle
static void testAirLogBands()
{
  std::unique_ptr<Board> board = boot(60100);
  followBattery(logRate(ChipSatApp::Phase::Air), 200, 500);
  runUntil(*board, 64000);
  uint32_t least, most, count;
  gapsBetween(61000, 64000, least, most, count);
  check(count > 10 && least >= 195 && most <= 260, "air log follows the battery: 200 ms at 80 %");
  check(countOf(" logms=200") > 0, "the Cyc line says the log gap");
  world.gaugePercent = 10.0f;
  runUntil(*board, 72000);
  gapsBetween(67000, 72000, least, most, count);
  check(count > 5 && least >= 495 && most <= 560, "and 500 ms once the charge is under 20 %");
  check(countOf(" logms=500") > 0, "the Cyc line follows it");
}

// On the ground the ground slot sets what reaches the chip
static void testGroundLogBands()
{
  std::unique_ptr<Board> board = boot(0xFFFFFFFF);
  followBattery(logRate(ChipSatApp::Phase::Ground), 2000, 500);
  runUntil(*board, 115000);   // the gaps move at the first cycle, a second in, and the ring holds 29 s back
  uint32_t least, most, count;
  gapsBetween(62000, 85000, least, most, count);
  check(count > 8 && least >= 2000 && most <= 2100, "ground log follows the battery: one kept per 2 s");
  check(countOf(" logms=2000") > 0, "the Cyc line says the ground gap on the ground");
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
  std::unique_ptr<Board> board = boot(100000);
  followBattery(logRate(ChipSatApp::Phase::Air), 2000, 2000);
  runUntil(*board, 102000);
  uint32_t least, most, count;
  gapsBetween(100000 - 27000, 100000, least, most, count);
  check(count > 500 && most <= 60, "the ring on the ground ignores the air's bands");
}

// Boot-air is the ground to the phase and the air to the log, so the air's bands apply. It can end
// between two cycles, and the ring needs the fixed gap from that moment and not from the next cycle
static void testBootAirLogBands()
{
  std::unique_ptr<Board> board = boot(115000);
  followBattery(logRate(ChipSatApp::Phase::Air), 400, 400);
  // handled 5 s in every 10: never at rest, never the air
  for (uint32_t ms = 5000; ms <= 70000; ms += 5000) {
    world.imuAccel = ms % 10000 ? 5.0f : 0.1f;
    runUntil(*board, ms);
  }
  check(board->log.air(), "still boot-air at 70 s");
  uint32_t least, most, count;
  gapsBetween(62000, 70000, least, most, count);
  check(count > 10 && least >= 395 && most <= 460, "boot-air logs at the air's band, the phase being ground");
  world.imuAccel = 0.1f;
  while (board->log.air() && fakeNow < 113000) {
    board->flight.loop();
    ++fakeNow;
  }
  const uint32_t endedMs = fakeNow;
  check(!board->log.air() && endedMs < 110000, "boot-air ended at rest, between two cycles");
  runUntil(*board, 118000);
  gapsBetween(endedMs + 100, 115000, least, most, count);
  check(count > 20 && most <= 60, "the fixed gap is back as soon as boot-air ends");
}

// Boot-air transmits at the air's gap, as it logs (decided 2026-11-16). Left still it ends at rest
// about 30 s in and the next packets wait the ground's 60 s; flown out of it the gap stays the air's
static void testBootAirTransmitGap()
{
  std::unique_ptr<Board> board = boot(0xFFFFFFFF);
  while (board->log.air() && fakeNow < 60000) {
    board->flight.loop();
    ++fakeNow;
  }
  const uint32_t endedMs = fakeNow;
  runUntil(*board, 160000);
  uint32_t most = 0, count = 0;
  for (size_t i = 1; i < world.txStart.size() && world.txStart[i] < endedMs; ++i) {
    most = std::max(most, world.txStart[i] - world.txEnd[i - 1]);
    ++count;
  }
  printf("     boot-air ended at %u ms, %u gaps before it, the longest %u ms\n", static_cast<unsigned int>(endedMs),
         static_cast<unsigned int>(count), static_cast<unsigned int>(most));
  check(endedMs < 32000 && count >= 15 && most <= 1010, "boot-air, still: a packet every air gap (1 s) until it ends at rest");
  const size_t next = txAfter(endedMs);
  bool ground = next > 0 && next + 1 < world.txStart.size();
  for (size_t i = next; ground && i <= next + 1; ++i) {
    const uint32_t gap = world.txStart[i] - world.txEnd[i - 1];
    printf("     %u ms after boot-air ended: a packet %u ms after the last\n", static_cast<unsigned int>(world.txStart[i] - endedMs),
           static_cast<unsigned int>(gap));
    ground = gap >= 60000 && gap <= 60010;
  }
  check(ground, "after bootairend the next packets go at the ground gap (60 s)");

  board = boot(11000);   // the drone starts and climbs at 10 s, still in boot-air
  runUntil(*board, 40000);
  most = 0;
  count = 0;
  for (size_t i = 1; i < world.txStart.size(); ++i) {
    most = std::max(most, world.txStart[i] - world.txEnd[i - 1]);
    ++count;
  }
  check(captured.find(": now phase=1") != std::string::npos && board->log.air() && count >= 20 && most <= 1010,
        "boot-air into the air: a packet every air gap throughout");
}

// an erase that never finishes stops logging for the boot, said once
static void testStuckErase()
{
  std::unique_ptr<Board> board = boot(0xFFFFFFFF);
  nextEraseHangs = true;
  runUntil(*board, 20000);
  const int programsThen = programs;
  check(board->log.stopped(), "an erase past its timeout stops the log");
  runUntil(*board, 30000);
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
  LogRecord record;
  for (uint32_t index = 0; index < ChipSatApp::kLogRecordCount; ++index) {
    if (!ChipSatApp::decodeRecord(&memory[index * ChipSatApp::kLogRecordSize], record) ||
        record.type != ChipSatApp::kLogTypePacket || record.uptimeMs < 45000 || record.uptimeMs > 195000) {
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
  check(packets >= 40, "back to back at SF12: a packet about every 3.2 s");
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
  LogRecord r;
  for (uint32_t index = 0; index < ChipSatApp::kLogRecordCount; ++index) {
    if (ChipSatApp::decodeRecord(&memory[index * ChipSatApp::kLogRecordSize], r) && r.type == ChipSatApp::kLogTypeEvent &&
        r.eventKind == ChipSatApp::kLogEventSystem) {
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

// The take-off and the end of the boot-air
static void testSystemPhase()
{
  using namespace ChipSatLog;
  std::unique_ptr<Board> board = boot(60100);
  runUntil(*board, 70000);
  check(onChip(kSourcePhase, kPhaseBootAirEnd, kPartImu, kWhyQuiet), "phase: boot-air ending at rest is on the chip");
  check(onChip(kSourcePhase, kPhaseToAir, kPartImu, kWhyMotionHint) || onChip(kSourcePhase, kPhaseToAir, kPartEnv, kWhyClimb),
        "phase: the take-off on the hint or the climb is on the chip");
}

// A radio that refuses to start: set up again once, then the packet is lost. The first packet after
// boot-air is at 90 s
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

  std::unique_ptr<Board> board = boot(130000);
  ground.fromSoc = air.fromSoc = false;
  ground.fixedMs = 10000;
  air.fixedMs = 50;
  runUntil(*board, 140000);
  uint32_t least, most, count;
  gapsBetween(40000, 130000 - 31000, least, most, count);
  check(count >= 4 && least >= 10000 && most <= 10100, "ground 10 s, air 50 ms: one record per 10 s on the chip on the ground");
  gapsBetween(130000 - 28000, 138000, least, most, count);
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
  runUntil(*board, 72000);   // the first cycle, a second in, puts these gaps in force
  uint32_t least, most, count;
  gapsBetween(61000, 71000, least, most, count);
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

// Up at 60 s, down at 120 s, still from there. Fixes from fixFromMs with hAcc around haccMm
static std::unique_ptr<Board> flyAndLand(uint32_t fixFromMs, uint32_t haccMm)
{
  std::unique_ptr<Board> board = boot(60100);
  world.landAtMs = 120000;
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
  runUntil(*board, 230000);
  const uint32_t landed = landedMs();
  const uint32_t good = world.standbyMs;
  printf("     landed %u ms, parked %u ms\n", static_cast<unsigned int>(landed), static_cast<unsigned int>(good));
  check(landed > 145000 && landed < 155000, "landing 30 s after the board came to rest");
  check(world.standbys == 1 && good >= landed + 32000 && good <= landed + 34000,
        "5 m fixes all along: parked on the third, the first 30 s after landing");
  // the mock's hAcc is 5 m plus 100 mm for each second past a multiple of five
  uint32_t bestSecond = 0;
  for (uint32_t second = good / 1000 - 2; second <= good / 1000; ++second) {
    bestSecond = bestSecond == 0 || second % 5 < bestSecond % 5 ? second : bestSecond;
  }
  runUntil(*board, good + wakeMs + 10000);
  const std::vector<ChipSatTelemetry::TelemetryPacket> sent = sentAfter(good);
  check(!sent.empty() && sent[0].latitudeE7 == 370000000 + static_cast<int32_t>(bestSecond) &&
        !(sent[0].sensorValidity & ChipSatTelemetry::kGPSValidBit) &&
        systemDetail(kPhaseAsleep, kWhyGoodFix) == 5000 + (bestSecond % 5) * 100,
        "the best of the three is held, sent with the GPS bit clear, its hAcc in the asleep event");

  board = flyAndLand(100000, 5000);
  world.fixMissingMs = good - good % 1000 - 1000;   // the second of the three
  runUntil(*board, 230000);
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
        oneSent[0].latitudeE7 == 370000000 + static_cast<int32_t>(one / 1000) &&
        systemDetail(kPhaseAsleep, kWhyGoodFix) == 5000 + (one / 1000 % 5) * 100,
        "parked 5 min after it, holding that one");

  board = flyAndLand(100000, 30000);
  runUntil(*board, landed + 299000);
  check(world.standbys == 0, "30 m fixes: none good, still looking at 299 s");
  runUntil(*board, landed + 320000 + wakeMs);
  const std::vector<ChipSatTelemetry::TelemetryPacket> none = sentAfter(world.standbyMs);
  bool zero = !none.empty();
  for (const ChipSatTelemetry::TelemetryPacket &p : none) {
    zero = zero && p.latitudeE7 == 0 && p.longitudeE7 == 0 && p.gpsAltitudeMSLmm == 0 &&
           !(p.sensorValidity & ChipSatTelemetry::kGPSValidBit);
  }
  check(world.standbys == 1 && world.standbyMs >= landed + 300000 && world.standbyMs < landed + 302000 &&
        onChip(kSourcePhase, kPhaseAsleep, kPartGps, kWhyNoFix), "parked 5 min after landing, the asleep event saying nofix");
  check(zero, "and its packets carry 0, 0 with the GPS bit clear, no position, not a point");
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
  runUntil(*board, 100000 + wakeMs);
  printf("     pad, fixes to be had: parked %u ms\n", static_cast<unsigned int>(world.standbyMs));
  check(captured.find(": now phase=") == std::string::npos && systemDetail(kPhaseToGround, kWhyPad) == kWhyQuiet &&
        onChip(kSourcePhase, kPhaseAsleep, kPartGps, kWhyGoodFix),
        "pad: landed as boot-air ends at rest, said as toground pad, the phase unchanged, parked holding a fix");
  check(world.standbys == 1 && world.standbyMs >= 61000 && world.standbyMs <= 66000, "parked on the third fix, about 63 s in");

  board = boot(0xFFFFFFFF);
  runUntil(*board, 325000);
  check(world.standbys == 0, "pad, no fix: still looking at 325 s");
  runUntil(*board, 360000 + wakeMs);
  const std::vector<ChipSatTelemetry::TelemetryPacket> sent = sentAfter(world.standbyMs);
  bool zero = !sent.empty();
  for (const ChipSatTelemetry::TelemetryPacket &p : sent) {
    zero = zero && p.latitudeE7 == 0 && p.longitudeE7 == 0 && !(p.sensorValidity & ChipSatTelemetry::kGPSValidBit);
  }
  check(world.standbys == 1 && world.standbyMs >= 329000 && world.standbyMs <= 333000 &&
        onChip(kSourcePhase, kPhaseAsleep, kPartGps, kWhyNoFix) && zero,
        "and parked 5 min after landing with no position: nofix, packets 0, 0 with the GPS bit clear");
}

// Flown, landed at 120 s, parked on its third fix about 32 s later, on the parked fields given (0 is
// the default). The watchdog is watched from the return on
static std::unique_ptr<Board> asleep(uint32_t wakeMs = 0, uint16_t every = 0)
{
  std::unique_ptr<Board> board = flyAndLand(100000, 5000);
  parked(wakeMs, every);
  runUntil(*board, 230000);
  world.asleepFromMs = fakeNow;
  world.longestUnfedMs = 0;
  world.sleeps.clear();
  world.sleepsWithRing = world.sleepsFlashOn = world.sleepsAwakeParts = 0;
  return board;
}

// Parked with a fix held and the settings' parked fields 0, so their defaults: left one wake past the
// first GPS search, a wake each parked wake interval, one packet and one record each with the held
// position and the GPS bit clear. The GPS stays in standby but on the search wake, which finds a fresh
// fix in a second or so. Stop1 between, 4 s at a time with a barometer reading after each, everything off
static void testAsleep()
{
  const uint32_t wakeMs = ChipSatSettings::parkedWakeMs(ChipSatSettings::active());
  const uint16_t every = ChipSatSettings::parkedFixEvery(ChipSatSettings::active());
  const uint32_t runMs = (every + 1) * wakeMs;
  std::unique_ptr<Board> board = flyAndLand(100000, 5000);
  runUntil(*board, 230000);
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
  const int32_t heldLat = sent.empty() ? 0 : sent[0].latitudeE7;
  size_t freshAt = sent.size();
  bool held = sent.size() >= every;
  for (size_t i = 0; i < sent.size(); ++i) {
    const bool valid = sent[i].sensorValidity & ChipSatTelemetry::kGPSValidBit;
    if (valid && freshAt == sent.size()) {
      freshAt = i;
    } else {
      held = held && !valid && sent[i].latitudeE7 == (i < freshAt ? heldLat : sent[freshAt].latitudeE7);
    }
  }
  check(held && freshAt == every - 1u && sent[every - 1u].latitudeE7 > heldLat,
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
  check(world.sleeps.size() > 100 && longest <= ChipSatConfig::kSleepMaxMs &&
        world.longestUnfedMs < ChipSatConfig::kWatchdogTimeoutMs, "Stop1 4 s at a time at most, the watchdog fed between");
  check(conversions >= (runMs - 60000) / 4200 && countOf("watched above=") == 0,
        "a barometer reading after every 4 s, the MCU in Stop1 through its conversion; the ground still, so none watched");
  check(world.sleepsWithRing == 0 && world.sleepsFlashOn == 0 && world.sleepsAwakeParts == 0,
        "Stop1 never with the ring holding records, the chip, the IMU or the GPS awake");
  check(world.txFromAwake == 0 && world.radioSleeps == static_cast<int>(world.txStart.size()),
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
  const int32_t heldLat = sent.empty() ? 0 : sent[0].latitudeE7;
  bool held = sent.size() >= 10 && heldLat > 370000000 && heldLat <= 370000000 + static_cast<int32_t>(noFixMs / 1000);
  for (const ChipSatTelemetry::TelemetryPacket &p : sent) {
    held = held && (p.sensorValidity & bits) == bits && !(p.sensorValidity & ChipSatTelemetry::kGPSValidBit) &&
           p.latitudeE7 == heldLat;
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
  runUntil(*board, fakeNow + 100000);
  const std::vector<ChipSatTelemetry::TelemetryPacket> after = sentAfter(backMs);
  size_t freshAt = after.size();
  for (size_t i = 0; i < after.size() && freshAt == after.size(); ++i) {
    freshAt = after[i].sensorValidity & ChipSatTelemetry::kGPSValidBit ? i : freshAt;
  }
  const int32_t freshLat = freshAt < after.size() ? after[freshAt].latitudeE7 : 0;
  bool replaced = freshAt < after.size() - 1 && freshLat > 370000000 + static_cast<int32_t>(backMs / 1000);
  for (size_t i = 0; i < after.size(); ++i) {
    replaced = replaced && (i == freshAt || !(after[i].sensorValidity & ChipSatTelemetry::kGPSValidBit)) &&
               after[i].latitudeE7 == (i < freshAt ? heldLat : freshLat);
  }
  bool anchored = false;
  size_t heldRecords = 0, otherRecords = 0;
  LogRecord record;
  for (uint32_t index = 0; index < ChipSatApp::kLogRecordCount; ++index) {
    if (!ChipSatApp::decodeRecord(&memory[index * ChipSatApp::kLogRecordSize], record) || record.uptimeMs < noFixMs) {
      continue;
    }
    anchored = anchored || (record.type == ChipSatApp::kLogTypeTime && record.uptimeMs >= backMs);
    if (record.type == ChipSatApp::kLogTypePacket) {
      const bool heldRecord = record.uptimeMs < backMs && record.packet.latitudeE7 == heldLat &&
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

// Parked with the IMU still, carried 30 m up: the barometer read after the next 4 s Stop1 is the
// climb, the air without the IMU stepping up first, so it wakes saying climb with no wake due, and then
// the air's packets
static void testAsleepClimb()
{
  std::unique_ptr<Board> board = asleep();
  world.moveAtMs = 0xFFFFFFFF;
  world.climbAtMs = fakeNow + 500;
  world.landAtMs = 0xFFFFFFFF;
  const uint32_t climbMs = fakeNow;
  const size_t capturedAt = captured.size();
  runUntil(*board, fakeNow + 20000);
  size_t fastTx = 0;
  for (size_t i = txAfter(climbMs) + 1; i < world.txStart.size(); ++i) {
    fastTx += world.txStart[i] - world.txEnd[i - 1] < 2000 ? 1 : 0;
  }
  const uint32_t awakeMs = lineMs("awake phase=1", capturedAt);
  printf("     carried up 500 ms in: awake %u ms after\n", static_cast<unsigned int>(awakeMs - climbMs));
  check(awakeMs != 0 && awakeMs - climbMs <= 500 + ChipSatConfig::kSleepMaxMs + 200 &&
        onChip(ChipSatLog::kSourcePhase, ChipSatLog::kPhaseAwake, ChipSatLog::kPartEnv, ChipSatLog::kWhyClimb) &&
        onChip(ChipSatLog::kSourcePhase, ChipSatLog::kPhaseToAir, ChipSatLog::kPartEnv, ChipSatLog::kWhyClimb),
        "parked, carried 30 m up with the IMU still: woken by the climb at the next 4 s barometer reading, into the air");
  check(!board->flash.paused() && !board->imu.sleeping() && fastTx > 5, "and then the air: the chip and the IMU awake, packets at the air's gap");
}

// Parked with the IMU still, sinking 8 m/s: a 4 s barometer reading over 3 m below the ground keeps
// the MCU up reading it every 200 ms, and those are the descent, so it wakes saying descent
static void testAsleepDescent()
{
  std::unique_ptr<Board> board = asleep();
  world.sinkFromMs = fakeNow;
  const uint32_t sinkMs = fakeNow;
  const size_t capturedAt = captured.size();
  runUntil(*board, fakeNow + 20000);
  const uint32_t awakeMs = lineMs("awake phase=1", capturedAt);
  printf("     sinking from %u ms: awake %u ms after\n", static_cast<unsigned int>(sinkMs), static_cast<unsigned int>(awakeMs - sinkMs));
  check(awakeMs != 0 && awakeMs - sinkMs <= 2 * ChipSatConfig::kSleepMaxMs + 3000 && countOf("watched above=") == 1 &&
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
  check(world.sleeps.size() > sleepsBefore + 30 && world.longestUnfedMs < ChipSatConfig::kWatchdogTimeoutMs && board->flash.paused(),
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
  const size_t wakes = sentAfter(deadMs).size();
  printf("     IMU dead: %u wakes, %u pin resets\n", static_cast<unsigned int>(wakes),
         static_cast<unsigned int>(occurrences(world.boot, "pin1 ")));
  check(wakes >= 4 && occurrences(world.boot, "pin1 ") == wakes,
        "IMU dead while parked: one pin reset a wake, and every wake still sends its packet");
  check(onChip(ChipSatLog::kSourceSensor, ChipSatLog::kSensorAside, ChipSatLog::kPartImu, ChipSatLog::kWhyAsleep) &&
        captured.find("recover", capturedAt) == std::string::npos && captured.find("awake phase=", capturedAt) == std::string::npos,
        "set aside on the chip, Health touching nothing, and still parked");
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
  runUntil(*board, 230000);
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
static void testMotionWake()
{
  using namespace ChipSatLog;
  const uint32_t wakeMs = ChipSatSettings::parkedWakeMs(ChipSatSettings::active());
  std::unique_ptr<Board> board = asleep();
  runUntil(*board, world.standbyMs + wakeMs + 5000);
  const uint32_t heldHacc = systemDetail(kPhaseAsleep, kWhyGoodFix);
  const std::vector<ChipSatTelemetry::TelemetryPacket> before = sentAfter(world.standbyMs);
  const int32_t heldLat = before.empty() ? 0 : before[0].latitudeE7;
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
  check(heldLat != 0 && !after.empty() && after[0].latitudeE7 == heldLat && !(after[0].sensorValidity & ChipSatTelemetry::kGPSValidBit) &&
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
  runUntil(*board, fallMs + 20000 + 120000);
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
  runUntil(*board, 200000);
  const uint32_t landed = landedMs();
  printf("     transmissions 61-160 s %u, landed %u ms\n", static_cast<unsigned int>(txAfter(160000) - txAfter(61000)),
         static_cast<unsigned int>(landed));
  check(txAfter(160000) - txAfter(61000) >= 10, "transmitting every 8 s in the air");
  // 3.2 s on air outlasts kAltitudeStaleMs, so the barometer isn't live through each one and the
  // landing can come at the first transmission after the 30 s: within one 8.2 s cycle
  check(landed > 145000 && landed < 159000 &&
        onChip(ChipSatLog::kSourcePhase, ChipSatLog::kPhaseToGround, ChipSatLog::kPartImu, ChipSatLog::kWhyQuiet),
        "barometer off while transmitting: landed flat 30 s after rest, not on the IMU's minute");
  uint32_t offset = 0, clean = 0;
  LogRecord record;
  for (uint32_t index = 0; index < ChipSatApp::kLogRecordCount; ++index) {
    if (ChipSatApp::decodeRecord(&memory[index * ChipSatApp::kLogRecordSize], record) && record.type == ChipSatApp::kLogTypePacket &&
        record.uptimeMs > 125000 && (record.packet.sensorValidity & ChipSatTelemetry::kEnvironmentalValidBit) != 0) {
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
  check(!onChip(ChipSatLog::kSourcePhase, ChipSatLog::kPhaseToAir, ChipSatLog::kPartImu, ChipSatLog::kWhyClimb) &&
        captured.find(": now phase=1") == std::string::npos,
        "knocked on a desk, the barometer 40 m up through every packet: never the air");
  settings.transmit[static_cast<size_t>(ChipSatApp::Phase::Ground)].fixedMs = groundWas;
}

// Up at 60 s and down at 120 s with the receiver never finding a fix: the IMU's landing alone puts it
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
  runUntil(*board, 300000);
  const uint32_t landed = landedMs();

  uint32_t airMost = 0;
  for (size_t i = txAfter(62000) + 1; i < txAfter(118000); ++i) {
    airMost = std::max(airMost, world.txStart[i] - world.txEnd[i - 1]);
  }
  uint32_t least = 0xFFFFFFFF, most = 0;
  const size_t first = txAfter(landed + 1000);
  for (size_t i = first + 1; i < world.txStart.size(); ++i) {
    least = std::min(least, world.txStart[i] - world.txEnd[i - 1]);
    most = std::max(most, world.txStart[i] - world.txEnd[i - 1]);
  }
  printf("     no fix: landed %u ms, air gaps up to %u ms, %u packets after with gaps %u to %u ms\n",
         static_cast<unsigned int>(landed), static_cast<unsigned int>(airMost),
         static_cast<unsigned int>(world.txStart.size() - first), static_cast<unsigned int>(least),
         static_cast<unsigned int>(most));
  check(landed > 145000 && landed < 155000 &&
        onChip(ChipSatLog::kSourcePhase, ChipSatLog::kPhaseToGround, ChipSatLog::kPartImu, ChipSatLog::kWhyQuiet),
        "no fix all along: landed on the IMU 30 s after coming to rest");
  check(airMost <= 1100 && world.txStart.size() - first >= 6 && least >= 20000 && most <= 20100,
        "no fix: 1 s gaps in the air, the ground's 20 s from the landing on");
  check(world.standbys == 0 && world.gpsOn && countOf(" asleep fixes=") == 0,
        "and all the while still looking for a fix inside its 5 min: the GPS on, not parked");
  air = airWas;
  ground = groundWas;
}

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
#endif

int main()
{
#if CHIPSAT_BENCH_PARKED
  testBenchParked();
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
  testSystemSensor();
  testSystemPhase();
  testSystemRadio();
  testGroundGapRules();
  testFixToHold();
  testPadLanding();
  testAsleep();
  testAsleepGps();
  testAsleepTilt();
  testAsleepClimb();
  testAsleepDescent();
  testAsleepBaroStep();
  testAsleepImuDead();
  testAsleepGroundZero();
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
  printf("%s: %d checks, %d failed\n", failures == 0 ? "PASSED" : "FAILED", checks, failures);
  return failures == 0 ? 0 : 1;
}
