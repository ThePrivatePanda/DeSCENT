#pragma once

#include <math.h>
#include <stdint.h>
#include "../devices/EnvSensor.h"
#include "../devices/FuelGauge.h"
#include "../devices/Gps.h"
#include "../devices/Imu.h"
#include "../devices/Led.h"
#include "../devices/Radio.h"
#include "../devices/SensorData.h"
#include "../platform/I2cBus.h"
#include "../platform/System.h"
#include "../platform/Uart.h"
#include "../Settings.h"
#include "../config.h"
#include "../devices/Flash.h"
#include "Battery.h"
#include "FlashLog.h"
#include "Health.h"
#include "Phase.h"
#include "Telemetry.h"
#include "TxSchedule.h"
#include "UtcClock.h"

namespace ChipSatApp
{

// Boot sequence and the telemetry cycle. Landed, after a flight or on the pad, it first puts what it
// logged as air on the chip and looks for a fix to hold (kFixesHeld under the hAcc limit, or what it
// found in the time allowed), then parks: the IMU, GPS, radio and flash chip off, Stop1
// (kDeepSleepWhenLanded), the gauge and the barometer read every Stop1 chunk. Once a parked wake
// interval it wakes for one packet and its record, and a board turned, moved (kWakeOnMotion) or carried
// up stays awake (docs/phases.md). The battery band (Battery.h) changes each of these:
//   start:       Nominal the boot packet; Low and Critical none, kStartListenMs at 20 Hz for a
//                take-off, else parked
//   ground:      Nominal the ground rate; never flown, Low and Critical park at once
//   air:         Nominal the air rate; Low every other slot; Critical logs only, the GPS in standby
//   landed:      Nominal the fix search; Low one kFixLowMs window; Critical parks with what it holds
//   parked wake: Nominal as set, or from the gauge (kParkedAdaptive); Low and Critical every
//                kParkedWakeLowMs, no GPS search, Critical at kLowPowerDbm
// Every packet also goes through the transmit gate (sendHow) on the last quiet voltage and sag. An
// LR-FHSS image (config.h CHIPSAT_DOWNLINK) sends nothing from the setup, and awake each packet waits for
// the board's own slot (TxSchedule.h) once its gap is over; parked nothing changes
class FlightController
{
public:
  FlightController(ChipSatPlatform::System &system,
                   ChipSatPlatform::I2cBus &i2c,
                   ChipSatPlatform::Uart &console,
                   ChipSatPlatform::Uart &gpsPort,
                   ChipSatDevices::Imu &imu,
                   ChipSatDevices::Gps &gps,
                   ChipSatDevices::EnvSensor &env,
                   ChipSatDevices::FuelGauge &gauge,
                   ChipSatDevices::Radio &radio,
                   ChipSatDevices::Led &led,
                   ChipSatDevices::Flash &flash,
                   FlashLog &flashLog);

  void setup();
  void loop();

private:
  struct CycleReads
  {
    uint32_t gateMs = 0;
    bool imuOkay = false;
    bool gpsOkay = false;
    bool socOkay = false;
    bool envOkay = false;
    uint32_t imuMs = 0;
    uint32_t gpsMs = 0;
    uint32_t socMs = 0;
    uint32_t envMs = 0;
  };

  // What a packet does: the band's rule for where the board is, then the transmit gate
  enum class Send : uint8_t { Configured, LowPower, LogOnly };

  void logResetCause();
  void startBand();         // the gauge first at every start, its band
  void judgeBand();         // a fresh quiet gauge reading to the band
  void setBand(Band band, uint8_t why, float volts);
  void actOnBand();         // awake, what the band asks of where the board is
  Send sendHow() const;
  uint32_t parkedWakeMs() const;
  void beginSensors();
  void sendStatusPacket();
  void keepAlive();
  bool configRadio();                  // false if any step failed
  void sampleSensors();     // each sensor at its own pace, nothing waits on the radio
  void followPhase();       // hands fresh readings to the phase and acts on a change
  void followLanding();     // the fix to hold once landed, and parking
  void goAsleep(uint32_t nowMs);
  void wakeUp(uint8_t part, uint8_t why, uint32_t detail);
  void cycleAsleep();       // one wake while parked, the packet and its record
  bool wakeImu();           // parked, for one wake. false with no orientation after a pin reset
  bool wakeIfMoved();       // parked, the air or a tilt wakes it for good
  bool wakeOnMotion();      // parked, the IMU's stability detector wakes it for good
  bool fixGood(uint32_t nowMs) const;   // the NAV-PVT last seen is a fix to hold
  void readForPacket();     // parked: one barometer reading, and the gauge without a young chunk reading
  void restUntilDue();      // parked between wakes
  void watchBarometer();    // parked, every kParkedBaroEveryChunks Stop1 chunks, the gauge with it
  void chooseParkedWake();  // parked, the chunk's gauge reading to the hour kParkedAdaptive chooses from
  bool readBarometerParked();   // one reading with the MCU in Stop1 through the conversion, to the phase. false without one
  uint32_t imuMaxAgeMs() const;
  const ChipSatSettings::Rate &transmitRate() const;
  uint32_t phaseTxIntervalMs() const;
  void updateLogGaps();
  void logIfDue();
  void anchorUtc(uint32_t nowMs);
  void buildPacket(ChipSatTelemetry::TelemetryPacket &into, bool &allFresh, uint16_t counter);
  bool transmitDue() const;
  void runCycle();
  void transmit(const uint8_t *data, size_t length);
  void noteResetup();   // after configRadio() outside setup
  void logReads(const CycleReads &reads) const;

  ChipSatPlatform::System &system_;
  ChipSatPlatform::I2cBus &i2c_;
  ChipSatPlatform::Uart &console_;
  ChipSatPlatform::Uart &gpsPort_;
  ChipSatDevices::Imu &imu_;
  ChipSatDevices::Gps &gps_;
  ChipSatDevices::EnvSensor &env_;
  ChipSatDevices::FuelGauge &gauge_;
  ChipSatDevices::Radio &radio_;
  ChipSatDevices::Led &led_;
  ChipSatDevices::Flash &flash_;
  FlashLog &flashLog_;

  ChipSatSensors::SensorData data_;
  ChipSatTelemetry::TelemetryPacket packet_{};
  ChipSatTelemetry::TelemetryPacket logPacket_{};   // kept apart, the radio has the other one
  FlightPhase phase_;
  Health health_;
  uint32_t imuSeenMs_ = 0;   // the IMU reading last handed to the phase
  uint32_t envSeenMs_ = 0;   // and the barometer reading
  uint32_t gpsSeenMs_ = 0;
  uint32_t envStartedMs_ = 0;
  bool envMeasuring_ = false;
  uint32_t gpsReadMs_ = 0;
  uint32_t gaugeReadMs_ = 0;
  uint32_t logWrittenMs_ = 0;
  uint32_t logImuMs_ = 0;      // the IMU reading the last record carried, for a gap of 0
  uint32_t utcAnchorMs_ = 0;
  bool utcAnchored_ = false;
  bool logStopped_ = false;
  uint16_t packetCounter_ = 0;
  uint16_t sentCounter_ = 0;   // the counter on the last packet handed to the radio, sent or not
  uint32_t previousReadMs_ = 0;
  uint32_t ledBlinkMs_ = 0;   // when the LED last lit
  bool ledLit_ = false;
  bool phaseDue_ = false;   // a phase change wants the next packet now
  bool fixDue_ = false;     // a fix just arrived, and the ground should hear it now
  bool hadFix_ = false;
  uint32_t fixDueMs_ = 0;
  uint32_t txIntervalMs_;
  uint32_t logGapMs_[ChipSatSettings::kPhases] = {};
  ChipSatPlatform::ResetCause resetCause_;
  uint32_t resetCsr_ = 0;
  uint32_t cycle_ = 0;   // for logging
  bool radioReady_ = false;
  bool transmitting_ = false;
  uint32_t txBeganMs_ = 0;
  uint32_t lastTxMs_ = 0;   // when the last transmission ended

  Band band_ = Band::None;
  float quietVolts_ = NAN;    // the last quiet reading's cell voltage, NAN with none
  float sagV_ = NAN;          // the last packet's sag at the settings' power, NAN before one was measured
  uint32_t gaugeSeenMs_ = 0;  // the gauge reading last judged for the band
  bool listening_ = false;    // Low or Critical at a start: no packet, parked after kStartListenMs unless in the air
  uint32_t listenFromMs_ = 0;
  bool parkNow_ = false;      // the band parks it with no fix search, once the air's records are on the chip

  bool asleep_ = false;   // parked
  bool looking_ = false;   // landed and its fix search started
  bool airWrittenSaid_ = false;   // landed: the console has said what was logged as air is on the chip
  uint32_t lookingSinceMs_ = 0;   // landed, or last moved since
  uint32_t pvtSeenMs_ = 0;        // the last NAV-PVT the fix rule looked at
  uint8_t fixes_ = 0;             // good ones since lookingSinceMs_
  uint32_t firstFixMs_ = 0;
  ChipSatSensors::GPSData bestFix_;   // of those
  ChipSatSensors::GPSData heldFix_;   // what the packets carry parked, all zeros for no position
  uint32_t jitter_ = 0;   // xorshift state for the parked wake interval
  uint32_t wakes_ = 0;    // parked, for the GPS search every so many
  uint32_t baroCheckedMs_ = 0;   // parked, the last chunk's barometer reading
  bool gaugeQuiet_ = false;      // parked, the gauge's reading is a chunk's, taken with the board quiet
  ChipSatSensors::Vector3f restUp_;   // which way was up in the IMU's frame as it fell asleep
  bool restUpKnown_ = false;
  bool imuIntFell_ = false;   // parked, a sleepFor saw the IMU's INT fall and nothing has read the hub since
  bool fixKept_ = false;      // awake from a motion wake: parks again on the fix it held
  ParkedBucket hour_[ChipSatConfig::kParkedBuckets];   // parked, the last hour's buckets as a ring
  uint32_t bucketsDone_ = 0;   // since parking
  ParkedBucket bucket_;        // the one filling
  uint32_t bucketFromMs_ = 0;
  uint32_t gaugeWakeMs_ = 0;   // the wake interval chooseParkedWake chose, 0 for none yet

#if CHIPSAT_DOWNLINK == CHIPSAT_DOWNLINK_LRFHSS
  void startSchedule();
  void followUtc();
  TxSchedule schedule_;
  UtcClock utc_;
  uint32_t utcStampMs_ = 0;   // the last NAV-PVT it had
#endif

#if CHIPSAT_PARKED_BURST
  void startBurst();    // parked, the wake's ground packet in place of its 55-byte one
  void sendCopy();
  void nextCopyDue();
  uint8_t groundPacket_[ChipSatTelemetry::kGroundPacketBytes] = {};
  uint8_t copiesLeft_ = 0;
  uint32_t burstFromMs_ = 0;
  uint32_t copyDueMs_ = 0;
#endif
};

} // namespace ChipSatApp
