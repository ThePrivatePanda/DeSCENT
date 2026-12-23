#pragma once

#include <stdint.h>

// Sensor recovery, the I2C bus watchdog, phase changes, radio and flash trouble, all as one kind of
// flash log record (kLogEventSystem, app/FlashLog.h) so they can be pooled and read together. Every
// one of them also has its console line, written by the caller as before.
//
// The numbers are what goes on the chip, so a code keeps its meaning once a board has flown with it.
// A new one gets the next free number here and in ground/app/src/dump.rs. A source or what is never 0,
// a part or reason of 0 is none

namespace ChipSatLog
{

// source
constexpr uint8_t kSourceSensor = 1;   // Health.cpp, a sensor's recovery ladder, and FlightController for an IMU that won't wake asleep
constexpr uint8_t kSourceBus = 2;      // platform/I2cWatch.cpp
constexpr uint8_t kSourcePhase = 3;    // Phase.cpp, and FlightController for asleep and awake
constexpr uint8_t kSourceRadio = 4;    // FlightController::transmit
constexpr uint8_t kSourceFlash = 5;    // FlashLog.cpp
constexpr uint8_t kSourceBattery = 6;  // FlightController, the battery band (app/Battery.h)
constexpr uint8_t kSourceSlots = 7;    // FlightController in an LR-FHSS image, what its slots are timed from (app/TxSchedule.h)

// part: what it happened to, 0 when nothing in particular
constexpr uint8_t kPartNone = 0;
constexpr uint8_t kPartImu = 1;
constexpr uint8_t kPartEnv = 2;     // BME280, also the barometer for the phase
constexpr uint8_t kPartGauge = 3;
constexpr uint8_t kPartGps = 4;
constexpr uint8_t kPartRadio = 5;
constexpr uint8_t kPartFlash = 6;
constexpr uint8_t kPartBusOther = 7;   // an I2C address that is none of the three above

// what, sensor. detail is the last one's of the run
constexpr uint8_t kSensorRetry = 1;     // went bad, the driver only re-reads. detail: IMU silent reports, bit 0 accel to bit 3 quat
constexpr uint8_t kSensorDefer = 2;     // reset held in the air, the part still partly works. detail as retry
constexpr uint8_t kSensorReset = 3;     // first reset: IMU soft reset, BME280 or gauge restart, GPS port. detail 1 if the driver said ok
constexpr uint8_t kSensorRestart = 4;   // second reset: IMU pin reset, GPS hot start. detail as reset
constexpr uint8_t kSensorAside = 5;     // resets didn't help, left alone. detail: backoff ms, asleep the gap to the next wake
constexpr uint8_t kSensorOk = 6;        // a good reading again. detail: ms it was bad, reason 0
constexpr uint8_t kSensorPinReset = 7;  // IMU NRST pulsed, whoever asked. reason: kWhyBoot, kWhyBusStuck, the restart's failure or the ladder's reason. detail: failed restarts in a row before it
constexpr uint8_t kSensorDriverRestart = 8;   // the IMU driver's own background restart ended. detail 1 ok, 0 failed. reason: kWhyNoAck, kWhyNoReset, kWhyNoEnable, 0 when ok
// reason, sensor
constexpr uint8_t kWhyAsleep = 1;     // IMU, asleep when it shouldn't be, or asleep after landing and it won't wake
constexpr uint8_t kWhySilent = 2;     // IMU, every report stopped
constexpr uint8_t kWhyPartial = 3;    // IMU, some reports stopped
constexpr uint8_t kWhyStale = 4;      // BME280 or gauge, ready but no fresh reading
constexpr uint8_t kWhyNotReady = 5;   // BME280 or gauge, the driver isn't up
constexpr uint8_t kWhyNoPvt = 6;      // GPS, bytes but no NAV-PVT
constexpr uint8_t kWhyNoBytes = 7;    // GPS, nothing at all
constexpr uint8_t kWhyBoot = 8;       // IMU pin reset at boot, before the first start
constexpr uint8_t kWhyBusStuck = 9;   // IMU pin reset before a bus clear the IMU is blamed for
constexpr uint8_t kWhyNoAck = 10;     // IMU restart, the probe or the reset write got no ACK
constexpr uint8_t kWhyNoReset = 11;   // IMU restart, no reset complete in time
constexpr uint8_t kWhyNoEnable = 12;  // IMU restart, a Set Feature write failed

// what, bus. part is whose address, kPartNone for the clear
constexpr uint8_t kBusHeld = 1;         // a line low before a transfer. reason: lines. detail: address
constexpr uint8_t kBusJam = 2;          // a line low right after one, blamed on that address. reason: lines. detail: address
constexpr uint8_t kBusTimeout = 3;      // timeouts in a row, part held back. detail: hold ms
constexpr uint8_t kBusFault = 4;        // two parts timing out together, the bus is cleared. detail: ms the transfer took
constexpr uint8_t kBusClear = 5;        // a clear ran. reason: kWhyClear*. detail: clock pulses it took
constexpr uint8_t kBusQuarantine = 6;   // jammed kBusJamsToQuarantine times. detail: quarantine ms
constexpr uint8_t kBusRelease = 7;      // out of quarantine, on probation. detail: address
// reason, bus: held and jam say which lines were low as bits, the clear how it ended
constexpr uint8_t kWhySdaLow = 1;
constexpr uint8_t kWhySclLow = 2;
constexpr uint8_t kWhyClearOk = 1;        // both lines high after it
constexpr uint8_t kWhyClearLow = 2;       // SDA still low after the pulses
constexpr uint8_t kWhyClearSclHeld = 3;   // SCL never came up, clocking can't help

// what, phase. part is what decided: the IMU, or the altitude source (env or GPS). detail 0 unless it says
constexpr uint8_t kPhaseToAir = 1;
constexpr uint8_t kPhaseToGround = 2;     // reason kWhyPad when it was the ground already: landed without a flight
constexpr uint8_t kPhaseDescent = 3;       // an altitude started falling in the air, which holds it there. part env, reason kWhyBaroDescent; part GPS, kWhyGpsDescent
constexpr uint8_t kPhaseBootAirEnd = 4;    // the log and transmit gap go from boot-air to the ground's, the phase doesn't move
constexpr uint8_t kPhaseImuFast = 5;       // the IMU to 20 Hz on the ground. reason kWhyMoving, or kWhyTilted or kWhyMoved out of asleep
constexpr uint8_t kPhaseImuSlow = 6;       // back to 1 Hz on the ground without going up. reason kWhyQuiet
constexpr uint8_t kPhaseAsleep = 7;        // parked: everything off, a wake each parked wake interval. part GPS, reason kWhyGoodFix (detail hAcc mm) or kWhyNoFix
constexpr uint8_t kPhaseAwake = 8;         // out of it, everything on again. reason kWhyTilted (detail deg), kWhyMoved, or the phase's own for the air, kWhyClimb or kWhyDescent; old records kWhyMoving, kWhyImuDead
// reason, phase
constexpr uint8_t kWhyImuMotion = 1;       // old records only: most of 10 s of IMU readings moved
constexpr uint8_t kWhyQuiet = 2;           // no moving reading for kLandedMs (30 s)
constexpr uint8_t kWhyQuietNoAlt = 3;      // kGroundQuietMs (3 min), no altitude live all flight
constexpr uint8_t kWhyBaroDescent = 4;
constexpr uint8_t kWhyImuDead = 5;         // old records only: the IMU missing a minute, the altitude's rest or climb decided
constexpr uint8_t kWhyBootAirLimit = 6;    // kBootAirMaxMs of uptime
constexpr uint8_t kWhyMotionHeld = 7;      // old records only: the 10 s window moving a minute, no climb
constexpr uint8_t kWhyQuietHigh = 8;       // old records only: quiet and flat 5 min, above half the climb
constexpr uint8_t kWhyMoving = 9;          // a reading at 1 Hz moved
constexpr uint8_t kWhyGoodFix = 10;        // the best of the good fixes found held, kFixesHeld or fewer once kFixMoreMs ran out; old records kFixRun in a row
constexpr uint8_t kWhyQuietImu = 11;       // no moving reading for kLandedImuMs (1 min), whatever the altitude says
constexpr uint8_t kWhyTumbling = 12;       // kTumbleRadPerSec held kTumbleMs
constexpr uint8_t kWhyFreeFall = 13;       // the felt acceleration under kFreeFallMps2 for kFreeFallMs
constexpr uint8_t kWhyClimb = 14;          // a climb of kRiseGainM (kRiseGainGpsM) on the altitude in part, either is enough
constexpr uint8_t kWhyMotionHint = 15;     // kHintMoving moving readings in kMotionWindowMs
constexpr uint8_t kWhyTilted = 16;         // asleep, gravity more than kAsleepTiltRad from where it lay
constexpr uint8_t kWhyDescent = 17;        // the altitude in part lost kDescentM within kDescentWindowMs (kDescentGpsM within kDescentGpsWindowMs on GPS), the IMU quiet or not
constexpr uint8_t kWhyPad = 18;            // on the ground since boot-air ended, never flown, at rest by a landing's rules. detail: that rule's kWhy
constexpr uint8_t kWhyNoFix = 19;          // parked with no good fix in kFixFirstMs, holding no position
constexpr uint8_t kWhyMoved = 20;          // asleep, the IMU's stability detector said it left stable (kWakeOnMotion)
constexpr uint8_t kWhyGpsDescent = 21;     // GPS altitude lost kFallingGpsM within kFallingGpsWindowMs

// what, radio. detail is the radio's last code (int16, sign extended) unless it says otherwise
constexpr uint8_t kRadioTxFail = 1;      // reason: kWhyStartRefused or kWhyFinishFailed
constexpr uint8_t kRadioTxTimeout = 2;   // not done within time on air + 100 ms. detail: ms waited
constexpr uint8_t kRadioResetup = 3;     // configRadio again. reason: kWhySetupOk or kWhySetupFailed
// reason, radio
constexpr uint8_t kWhyStartRefused = 1;
constexpr uint8_t kWhyFinishFailed = 2;
constexpr uint8_t kWhySetupOk = 1;
constexpr uint8_t kWhySetupFailed = 2;

// what, flash. Only a write failure can reach this boot's log: the other two end it
constexpr uint8_t kFlashWriteFail = 1;    // reason: ChipSatPlatform::Status as a number. detail: index of the next record
constexpr uint8_t kFlashEraseStuck = 2;   // past kFlashEraseTimeoutMs. detail: sector
constexpr uint8_t kFlashStopped = 3;      // logging over for this boot. detail: records on the chip

// what, battery: the band it went to, the same numbers as app/Battery.h. part kPartGauge. detail: the
// cell voltage that decided it in mV, 0 with none
constexpr uint8_t kBatteryNominal = 1;
constexpr uint8_t kBatteryLow = 2;
constexpr uint8_t kBatteryCritical = 3;
// reason, battery
constexpr uint8_t kWhyStart = 1;        // the start's reading, every boot
constexpr uint8_t kWhyNoGauge = 2;      // a start with no reading in kGaugeStartMaxMs, Low
constexpr uint8_t kWhyDiedUnderLoad = 3;   // a start with STATUS.VL set, one band under its reading's
constexpr uint8_t kWhyVolts = 4;        // a quiet reading crossed a line

// what, slots: where their time comes from now. One of the first three every boot, detail the ms into
// the slot period then. part kPartNone but for GPS
constexpr uint8_t kSlotsPowerOn = 1;
constexpr uint8_t kSlotsRestored = 2;   // the time from before the reset, whatever that was: GPS, or lost
constexpr uint8_t kSlotsRandom = 3;     // cut under load, a random place in the period
constexpr uint8_t kSlotsGps = 4;        // UTC. part kPartGps. detail: ms the slots moved, int32, positive for sooner
constexpr uint8_t kSlotsLost = 5;       // awake after parking, the time asleep not counted. detail 0
// reason, slots
constexpr uint8_t kWhyFirstTime = 1;    // GPS, the first since the start or the wake
constexpr uint8_t kWhyDrifted = 2;      // GPS, off by more than kUtcSlackMs since
constexpr uint8_t kWhyStopped = 3;      // lost, the slot clock stands still in Stop1

struct SystemEvent
{
  uint8_t source;
  uint8_t what;
  uint8_t part;
  uint8_t reason;
  uint32_t detail;
  uint32_t ms;
};

// The controller points this at the flash log, the way the console gets set for the log lines. A
// test of one module that sets nothing just doesn't keep them
using SystemSink = void (*)(void *context, const SystemEvent &event);
inline SystemSink systemSink = nullptr;
inline void *systemSinkContext = nullptr;

inline void setSystemSink(SystemSink sink, void *context)
{
  systemSink = sink;
  systemSinkContext = context;
}

inline void noteSystem(uint8_t source, uint8_t what, uint8_t part, uint8_t reason, uint32_t detail, uint32_t nowMs)
{
  if (systemSink != nullptr) {
    systemSink(systemSinkContext, SystemEvent{source, what, part, reason, detail, nowMs});
  }
}

} // namespace ChipSatLog
