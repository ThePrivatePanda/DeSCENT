#include <Arduino.h>
#include <math.h>
#include "FlightController.h"
#include "ImuValidity.h"
#include "../Settings.h"
#include "../config.h"
#include "../constants.h"
#include "../devices/own/LrFhss.h"
#include "../log/Log.h"
#include "../log/SystemEvent.h"

namespace ChipSatApp
{

using ChipSatPlatform::Status;
using namespace ChipSatConfig;
using namespace ChipSatConstants;

[[maybe_unused]] static uint8_t imuValidBits(const ChipSatSensors::IMUData &imu)
{
  return (imu.linearAccelerationValid ? 1U : 0U) | (imu.gyroscopeValid ? 2U : 0U) |
         (imu.magnetometerValid ? 4U : 0U) | (imu.orientationValid ? 8U : 0U);
}

// What an awake line says woke it: the ways out of asleep
static const char *awakeWord(uint8_t why)
{
  switch (why) {
    case ChipSatLog::kWhyTilted: return "tilted";
    case ChipSatLog::kWhyMoved: return "moved";
    case ChipSatLog::kWhyClimb: return "climb";
    case ChipSatLog::kWhyDescent: return "descent";
  }
  return "?";
}

// Which way is up in the IMU's frame, a unit vector: the third row of the orientation's rotation to
// the world. The heading doesn't move it
static ChipSatSensors::Vector3f upOf(const ChipSatSensors::Quaternionf &q)
{
  return {2.0f * (q.i * q.k - q.real * q.j), 2.0f * (q.j * q.k + q.real * q.i), 1.0f - 2.0f * (q.i * q.i + q.j * q.j)};
}

static uint32_t xorshift(uint32_t &state)
{
  state ^= state << 13;
  state ^= state >> 17;
  state ^= state << 5;
  return state;
}

FlightController::FlightController(ChipSatPlatform::System &system,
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
                                   FlashLog &flashLog)
  : system_(system), i2c_(i2c), console_(console), gpsPort_(gpsPort), imu_(imu), gps_(gps), env_(env),
    gauge_(gauge), radio_(radio), led_(led), flash_(flash), flashLog_(flashLog),
    health_(system, i2c, imu, gps, env, gauge), txIntervalMs_(kTxIntervalMs)
{
}

// The gap between transmissions is measured from the end of one to the start of the next: the cycle
// stamps its clock after the radio is done, so an interval is time off air and nothing needs
// clamping to the time on air. 0 therefore means back to back

void FlightController::setup()
{
  system_.paintStack();   // first, so the high-water mark covers everything after
#if CHIPSAT_DOWNLINK == CHIPSAT_DOWNLINK_LRFHSS
  system_.startSlotClock();
#endif
  led_.begin();

  console_.begin(kConsoleBaud);
  ChipSatLog::begin(console_, system_);
  // first, so a radio that fails its setup below is pooled until the log is up
  ChipSatLog::setSystemSink([](void *log, const ChipSatLog::SystemEvent &event) {
    static_cast<FlashLog *>(log)->poolSystem(event);
  }, &flashLog_);

  LOG_BOOT(Boot, "start") {
    line.field("log", CHIPSAT_LOG_LEVEL);
    line.field("mhz", kRadioFrequencyMhz, 3);
  }
  if (kBenchParked) {
    LOG_BOOT(Boot, "bench") { line.field("parked", true); }
  }

  // Before anything is configured, because the radio and the packets both need to know which board
  // this is. Reads the settings block if a tool wrote one, and stands on the compiled defaults if not
  ChipSatSettings::begin();
  LOG_BOOT(Boot, "settings") {
    const ChipSatSettings::Settings& s = ChipSatSettings::active();
    line.field("from", ChipSatSettings::source() == ChipSatSettings::Source::kBlock ? "block" : "build");
    line.field("csid", s.csid);
    line.field("module", s.module == ChipSatSettings::kModuleHp ? "hp" : "le");
    line.field("sf", s.spreadingFactor);
    line.field("dbm", s.targetDbm);
    // ground then air, each the fixed gap and the block's battery switch, which the ground reads here
    // and this firmware ignores (Battery.h)
    uint32_t fixed[ChipSatSettings::kPhases];
    uint32_t soc[ChipSatSettings::kPhases];
    uint32_t logFixed[ChipSatSettings::kPhases];
    uint32_t logSoc[ChipSatSettings::kPhases];
    for (size_t p = 0; p < ChipSatSettings::kPhases; p++) {
      fixed[p] = s.transmit[p].fixedMs;
      soc[p] = s.transmit[p].fromSoc ? 1 : 0;
      logFixed[p] = s.log[p].fixedMs;
      logSoc[p] = s.log[p].fromSoc ? 1 : 0;
    }
    line.fieldList("fixedms", fixed, ChipSatSettings::kPhases);
    line.fieldList("soc", soc, ChipSatSettings::kPhases);
    line.fieldList("logms", logFixed, ChipSatSettings::kPhases);
    line.fieldList("logsoc", logSoc, ChipSatSettings::kPhases);
    line.field("parkms", ChipSatSettings::parkedWakeMs(s));
    line.field("parkgps", ChipSatSettings::parkedFixEvery(s));
    line.field("airmins", ChipSatSettings::airMinMs(s) / 1000);
    line.field("fixfirsts", ChipSatSettings::fixFirstMs(s) / 1000);
    line.field("fixmores", ChipSatSettings::fixMoreMs(s) / 1000);
    line.field("parkfixs", ChipSatSettings::parkedFixMs(s) / 1000);
#if CHIPSAT_DOWNLINK == CHIPSAT_DOWNLINK_LRFHSS
    line.field("mod", "lrfhss");
    static const char *const rates[4] = {"5/6", "2/3", "1/2", "1/3"};
    line.field("cr", rates[static_cast<size_t>(s.fhss.codingRate)]);
    line.field("hdr", s.fhss.headers);
    line.field("grid", s.fhss.narrowGrid ? "3.9" : "25.4");
    line.field("bw", ChipSatDevices::LrFhss::kCarriers[s.fhss.bandwidth] * ChipSatDevices::LrFhss::kCarrierKhz, 1);
    if (s.fhss.rotatingHopId) {
      line.field("hop", "rotate");
    } else {
      line.field("hop", s.fhss.hopId);
    }
    line.field("devoff", ChipSatDevices::LrFhss::packetConfig(s.fhss, s.csid, 0).deviceOffset);   // of 488.28 Hz
    line.field("boards", ChipSatSettings::slotBoards(s));
    line.field("periodms", ChipSatSettings::slotPeriodMs(s));
#endif
    // only when something was wrong with a block that was actually written, so a plain image is quiet
    if (ChipSatSettings::rejectReason() != nullptr) {
      line.field("refused", ChipSatSettings::rejectReason());
    }
  }
  logResetCause();
#if CHIPSAT_DOWNLINK == CHIPSAT_DOWNLINK_LRFHSS
  if (resetCause_.brownOut) {
    // The words can outlast a short cut with the LSI stopped. Cleared before the gauge read, where a
    // watchdog reset would otherwise find them again with nothing left to say the power had gone
    const uint32_t none[TxSchedule::kWords] = {};
    system_.keepWords(none, TxSchedule::kWords);
  }
#endif
  if (!kBenchSleep) {
    system_.startWatchdog(kWatchdogTimeoutMs);
  }

  // A reflash or a reset of the MCU leaves the IMU as it was, and twice (boards 15 and 18) that was
  // holding SCL low. Before Wire, so Wire starts on a free bus, and the hub has its ~94 ms to start
  // while the gauge, the flash and the GPS port come up
  imu_.pinReset(ChipSatLog::kWhyBoot);
  i2c_.begin(kI2cSdaPin, kI2cSclPin);
  // The gauge before the radio and any packet (decided 2026-12-05), so a board back from a cut at
  // about 3.5 V doesn't brown itself out again with its boot packet. The radio used to go first, so a
  // sensor that hung at boot still left one packet on air; the watchdog is on for that now
  startBand();
#if CHIPSAT_DOWNLINK == CHIPSAT_DOWNLINK_LRFHSS
  startSchedule();
#endif
  radioReady_ = configRadio();
  LOG_BOOT(Boot, "clock") {
    line.field("src", system_.clockSource());
    line.field("mhz", system_.clockHz() / 1000000UL);
  }
  txIntervalMs_ = transmitRate().fixedMs;   // boot-air's
  updateLogGaps();
  if (band_ == Band::Nominal && !kSlottedDownlink) {
    sendStatusPacket();
  } else if (radioReady_) {
    radio_.sleep();   // set up and asleep as after a packet, none goes out
  }

  beginSensors();
  health_.begin();
  if (band_ != Band::Nominal) {
    listening_ = true;
    listenFromMs_ = system_.nowMs();
  }
  // not before: parking stops the GPS and the IMU, which the boot packet's wait reaches before they are up
  if (kBenchParked) {
    phase_.park();
  }

  LOG_BOOT(Boot, "setup") {
    line.field("done", true);
    line.field("txms", txIntervalMs_);                          // what it will actually use
    line.field("radiostate", radio_.lastCode());
  }
}

void FlightController::logResetCause()
{
  const ChipSatPlatform::ResetCause cause = system_.readAndClearResetCause();
  resetCause_ = cause;
  resetCsr_ = cause.csr;   // the flash log isn't up yet

  LOG_BOOT(Rst, "cause") {
    line.fieldHex("csr", cause.csr, 8);
    line.field("lpwr", cause.lowPower);
    line.field("wwdg", cause.windowWatchdog);
    line.field("iwdg", cause.independentWatchdog);
    line.field("sft", cause.software);
    line.field("bor", cause.brownOut);
    line.field("pin", cause.pin);
    line.field("obl", cause.optionByteLoad);
    line.field("rfilar", cause.radioIllegalAccess);
  }
}

// The gauge's two VCELL reads kGaugeSettleMs apart, the second one taken, inside kGaugeStartMaxMs or
// none. A reset with the board still drawing little: the radio, GPS and the rest aren't started
void FlightController::startBand()
{
  const uint32_t fromMs = system_.nowMs();
  float volts = NAN;
  if (gauge_.begin() == Status::Ok && gauge_.read() == Status::Ok && system_.nowMs() - fromMs < kGaugeStartMaxMs) {
    system_.waitMs(kGaugeSettleMs);
    if (gauge_.read() == Status::Ok && system_.nowMs() - fromMs <= kGaugeStartMaxMs) {
      volts = gauge_.data().cellVoltage;
    }
  }
  quietVolts_ = volts;
  gaugeSeenMs_ = gauge_.data().updatedMs;
  const bool latched = gauge_.diedUnderLoad();
  setBand(bandFor(volts, Band::None, latched, false),
          isnan(volts) ? ChipSatLog::kWhyNoGauge : latched ? ChipSatLog::kWhyDiedUnderLoad : ChipSatLog::kWhyStart, volts);

  const ChipSatPlatform::ResetCause &c = resetCause_;
  const char *reset = c.brownOut ? "bor" : c.independentWatchdog ? "iwdg" : c.windowWatchdog ? "wwdg" : c.software ? "sft"
                    : c.lowPower ? "lpwr" : c.optionByteLoad ? "obl" : c.radioIllegalAccess ? "rfilar" : c.pin ? "pin" : "none";
  LOG_BOOT(Soc, "band") {
    line.field("band", bandWord(band_));
    line.field("v", volts, 3);
    line.field("vl", latched);
    line.field("reset", reset);
    if (kBenchNoCell) {
      line.field("nocell", true);   // so a bench image can't pass for a flight one in a log
    }
    line.field("ms", system_.nowMs() - fromMs);
  }
}

#if CHIPSAT_DOWNLINK == CHIPSAT_DOWNLINK_LRFHSS
// The reset flags read the same for a power-on and for the supervisor cutting the 3.3 V, so the gauge,
// which stays on the cell through a cut, tells them apart: VCELL went under kDiedUnderLoadV since the
// last start. A cut too short for it to see counts as a power-on
void FlightController::startSchedule()
{
  const ChipSatSettings::Settings &s = ChipSatSettings::active();
  schedule_.configure(s.csid, ChipSatSettings::slotBoards(s), ChipSatSettings::slotPeriodMs(s));
  uint32_t kept[TxSchedule::kWords];
  system_.keptWords(kept, TxSchedule::kWords);
  // the cell's last few counts of noise, for two cuts of one board not to land on the same phase
  const uint32_t seed = static_cast<uint32_t>(s.csid) << 24 ^
                        static_cast<uint32_t>(isnan(quietVolts_) ? 0.0f : quietVolts_ * 1000000.0f);
  const TxSchedule::Start from = schedule_.start(system_.clockUs(), system_.rtcTicks(), kept, resetCause_.brownOut,
                                                 gauge_.diedUnderLoad(), seed);
  // now and not at the loop's first save, for a reset in the rest of the setup
  schedule_.save(system_.clockUs(), system_.rtcTicks(), kept);
  system_.keepWords(kept, TxSchedule::kWords);
  const uint32_t atMs = schedule_.intoPeriodMs(system_.clockUs());
  ChipSatLog::noteSystem(ChipSatLog::kSourceSlots,
                         from == TxSchedule::Start::Restored ? ChipSatLog::kSlotsRestored
                         : from == TxSchedule::Start::Random ? ChipSatLog::kSlotsRandom
                                                             : ChipSatLog::kSlotsPowerOn,
                         ChipSatLog::kPartNone, 0, atMs, system_.nowMs());
  LOG_BOOT(Tx, "schedule") {
    line.field("from", from == TxSchedule::Start::Restored ? "restored" : from == TxSchedule::Start::Random ? "random" : "poweron");
    line.field("atms", atMs);
    line.field("slotms", schedule_.offsetMs());
  }
}

// Awake only: the slot clock stops in Stop1. Moving the slots right after a packet can't bring the next
// one inside the band's gap from the last one's end, which transmitDue still holds it to. Only a phase
// change or a first fix skips that gap, as in LoRa
void FlightController::followUtc()
{
  if (!gps_.utcValid()) {
    utc_.restart();
    return;
  }
  if (gps_.utcUptimeMs() == utcStampMs_) {
    return;
  }
  utcStampMs_ = gps_.utcUptimeMs();
  const uint64_t atUs = system_.clockUs() - static_cast<uint64_t>(system_.nowMs() - utcStampMs_) * 1000;
  const int64_t utcUs = static_cast<int64_t>(gps_.utcEpoch()) * 1000000 + gps_.utcNano() / 1000;
  const bool first = !schedule_.onUtc();
  int32_t movedMs = 0;
  if (!utc_.stamp(atUs, utcUs, gps_.utcAccNs()) || !schedule_.toUtc(utc_.aheadUs(), movedMs)) {
    return;
  }
  ChipSatLog::noteSystem(ChipSatLog::kSourceSlots, ChipSatLog::kSlotsGps, ChipSatLog::kPartGps,
                         first ? ChipSatLog::kWhyFirstTime : ChipSatLog::kWhyDrifted, static_cast<uint32_t>(movedMs),
                         system_.nowMs());
  LOG_I(Tx, "schedule") {
    line.field("from", "gps");
    line.field("first", first);
    line.field("movedms", movedMs);
    line.field("accns", gps_.utcAccNs());
  }
}
#endif

void FlightController::beginSensors()
{
  system_.releaseUnusedPins();
  gps_.powerOn();             // 2.7.2: the switch before the port, see Gps.h
  gpsPort_.begin(kGpsBaud);   // before the IMU

  if (flash_.begin() == Status::Ok) {
    flashLog_.begin();
    flashLog_.setAir(phase_.logsAir());   // boot-air
    const uint8_t csr[4] = {static_cast<uint8_t>(resetCsr_), static_cast<uint8_t>(resetCsr_ >> 8),
                            static_cast<uint8_t>(resetCsr_ >> 16), static_cast<uint8_t>(resetCsr_ >> 24)};
    flashLog_.appendEvent(kLogEventBoot, system_.nowMs(), csr, sizeof csr);
    // two erases at boot, so the first records aren't held: the end sector, then the next
    for (uint8_t i = 0; i < 2; ++i) {
      flashLog_.ensureSpace();
      const uint32_t startMs = system_.nowMs();
      while (flashLog_.busy() && system_.nowMs() - startMs < kFlashEraseTimeoutMs) {
        system_.waitMs(1);
      }
    }
    LOG_I(Flash, "log") {
      line.field("records", flashLog_.records());
      line.field("boot", flashLog_.bootCount());
      line.field("stopped", flashLog_.stopped());
    }
  }

  imu_.begin(kImuReportIntervalMs);
  keepAlive();
  gps_.begin();
  keepAlive();
  env_.begin();
}

// Whatever is known so far, all fresh bits clear
void FlightController::sendStatusPacket()
{
  ChipSatTelemetry::encodePacket(data_, packetCounter_, ChipSatSettings::active().csid, false, packet_);
  sentCounter_ = packetCounter_;
  packetCounter_++;
  LOG_PACKET(reinterpret_cast<const uint8_t *>(&packet_), sizeof(packet_));
  transmit(reinterpret_cast<const uint8_t *>(&packet_), sizeof(packet_));
}

// A slow sensor start after a reboot mid-flight shouldn't leave the air quiet. Not in Low or Critical,
// which send nothing at a start
void FlightController::keepAlive()
{
  if (!kSlottedDownlink && band_ == Band::Nominal && system_.nowMs() - lastTxMs_ >= kBootKeepAliveMs) {
    sendStatusPacket();
  }
}

// Only a quiet reading moves the band: none during a transmission or kQuietAfterTxMs after one ends,
// the cell still recovering. A failed read is no reading and leaves the band where it was: one bus
// error in the air would otherwise hold a board in Low to the ground (provisional, 2026-12-05)
void FlightController::judgeBand()
{
  const ChipSatSensors::StateOfChargeData &soc = gauge_.data();
  if (!soc.valid || soc.updatedMs == gaugeSeenMs_) {
    return;
  }
  gaugeSeenMs_ = soc.updatedMs;
  if (transmitting_ || (lastTxMs_ != 0 && soc.updatedMs - lastTxMs_ < kQuietAfterTxMs)) {
    return;
  }
  quietVolts_ = soc.cellVoltage;
  setBand(bandFor(quietVolts_, band_, false, phase_.phase() == Phase::Air), ChipSatLog::kWhyVolts, quietVolts_);
}

void FlightController::setBand(Band band, uint8_t why, float volts)
{
  if (band == band_) {
    return;
  }
  const Band was = band_;
  band_ = band;
  ChipSatLog::noteSystem(ChipSatLog::kSourceBattery, static_cast<uint8_t>(band), ChipSatLog::kPartGauge, why,
                         isnan(volts) ? 0 : static_cast<uint32_t>(volts * 1000.0f + 0.5f), system_.nowMs());
  if (was == Band::None) {
    return;   // the start's line says it
  }
  if (!asleep_) {
    txIntervalMs_ = phaseTxIntervalMs();
  }
  LOG_I(Soc, "band") {
    line.field("band", bandWord(band));
    line.field("was", bandWord(was));
    line.field("v", volts, 3);
  }
}

// Awake, every pass. Into the air ends a start's listening, and Critical there puts the GPS in standby
// (and keeps it there): no transmission and the receiver is the biggest draw left. On the ground, never
// landed (boot-air, or handled since) and not listening, Low and Critical park with no fix search. The
// band only rises on the ground, and out of Critical before it parks the receiver is on again for the search
void FlightController::actOnBand()
{
  if (phase_.phase() == Phase::Air) {
    listening_ = false;
    parkNow_ = false;   // flown before the ring was on the chip: landed, it looks for its fixes
    if (band_ == Band::Critical && !gps_.inStandby()) {
      gps_.standby();
    }
    return;
  }
  if (listening_ && system_.nowMs() - listenFromMs_ < kStartListenMs) {
    return;
  }
  listening_ = false;
  if (band_ != Band::Nominal && !phase_.landed() && !parkNow_) {
    parkNow_ = true;
    phase_.park();
  }
  if (gps_.inStandby() && band_ != Band::Critical && !parkNow_) {
    gps_.wake();
  }
}

// Critical sends nothing awake and its parked packets at low power. Then the gate: the last quiet
// voltage less the last packet's sag must stay at kTxFloorV. At low power the sag is taken as half,
// an estimate with no measured current to scale by. With no quiet voltage at all there is nothing to
// predict from, so low power (provisional)
FlightController::Send FlightController::sendHow() const
{
  if (listening_ || (band_ == Band::Critical && !asleep_)) {
    return Send::LogOnly;
  }
  if (isnan(quietVolts_)) {
    return kBenchNoCell ? Send::Configured : Send::LowPower;
  }
  const float sag = isnan(sagV_) ? kSagDefaultV : sagV_;
  if (band_ != Band::Critical && quietVolts_ - sag >= kTxFloorV) {
    return Send::Configured;
  }
  return quietVolts_ - 0.5f * sag >= kTxFloorV ? Send::LowPower : Send::LogOnly;
}

uint32_t FlightController::parkedWakeMs() const
{
  if (band_ != Band::Nominal) {
    return kParkedWakeLowMs;
  }
  const uint32_t wakeMs = gaugeWakeMs_ != 0 ? gaugeWakeMs_ : ChipSatSettings::parkedWakeMs(ChipSatSettings::active());
#if CHIPSAT_PARKED_BURST
  // A wake cuts the running burst off, and its gauge reading only moves the band kQuietAfterTxMs after
  // the last copy, so with the jitter against it the next wake still comes after both
  constexpr uint32_t leastMs = kParkedBurstMs + kQuietAfterTxMs + kLandedJitterMs;
  if (wakeMs < leastMs) {
    return leastMs;
  }
#endif
  return wakeMs;
}

bool FlightController::configRadio()
{
  LOG_I(Radio, "start");
  // begin resets the radio, which owns the TCXO's supply, and sets its voltage again (System.h)
  system_.stopTcxoClock();
  Status status = radio_.begin();
  LOG_D(Radio, "ldro") { line.field("code", radio_.ldroCode()); }
  if (status != Status::Ok) {
    LOG_E(Radio, "failed") {
      line.field("reason", "radiobegin");
      line.field("code", radio_.lastCode());
    }
    return false;
  }
  system_.startTcxoClock();
  LOG_I(Radio, "init") {
    line.field("ok", true);
    line.field("code", radio_.lastCode());
  }

  status = radio_.setCurrentLimit();
  if (status != Status::Ok) {
    LOG_E(Radio, "failed") {
      line.field("reason", "radioocp");
      line.field("code", radio_.lastCode());
    }
    return false;
  }
  status = radio_.setOutputPower();
  if (status != Status::Ok) {
    LOG_E(Radio, "failed") {
      line.field("reason", "radiopower");
      line.field("code", radio_.lastCode());
    }
    return false;
  }
  LOG_I(Radio, "power") { line.field("ok", true); }

  status = radio_.applyPaConfig();
  if (status != Status::Ok) {
    LOG_E(Radio, "failed") {
      line.field("reason", "radiopa");
      line.field("code", radio_.lastCode());
    }
    return false;
  }
  LOG_I(Radio, "pa") {
    line.field("ok", true);
    const ChipSatSettings::Settings& s = ChipSatSettings::active();
    const PaSettings pa = s.module == ChipSatSettings::kModuleHp ? paSettingsHighPower(s.targetDbm)
                                                                 : paSettingsLowPower(s.targetDbm);
    line.field("module", s.module == ChipSatSettings::kModuleHp ? "hp" : "le");
    line.field("want", s.targetDbm);  // what was asked for
    line.field("dbm", pa.txParamsDbm);   // what SetTxParams gets, the PA row decides the real output
    line.field("code", radio_.lastCode());
  }
  // SPI read, only compiled in with this log line. After the PA step, which resets it
  LOG_I(Radio, "ocp") { line.field("ma", radio_.currentLimitMa(), 2); }
  return true;
}

void FlightController::loop()
{
  system_.feedWatchdog();
  if (kBenchSleep && asleep_ && !(flashLog_.ready() && (flashLog_.waiting() > 0 || flashLog_.busy()))) {
    flash_.pause();
    led_.off();
    LOG_I(Boot, "bench") { line.field("sleep", true); }
    console_.flush();
    system_.sleepForever();
  }
  // Off again here kLedBlinkMs later, never a wait; parked the lit second is a Stop1 (restUntilDue).
  // Never lit through a parked wake, which can be a 2 min GPS search
  const uint32_t ledMs = system_.nowMs() - ledBlinkMs_;
  const bool waking = asleep_ && transmitDue();
  if (ledLit_ && (ledMs >= kLedBlinkMs || waking)) {
    led_.off();
    ledLit_ = false;
  } else if (!ledLit_ && ledMs >= kLedBlinkEveryMs && !waking) {
    ledBlinkMs_ = system_.nowMs();
    led_.on();
    ledLit_ = true;
  }
  if (const char *lost = system_.takeClockFailure()) {
    LOG_E(Boot, "clock") {
      line.field("src", system_.clockSource());
      line.field("mhz", system_.clockHz() / 1000000UL);
      line.field("lost", lost);
    }
  }
  if (asleep_) {
    if (transmitDue()) {
      cycleAsleep();
    } else {
      restUntilDue();
    }
    return;
  }
  imu_.service();
  gps_.service();
  sampleSensors();
  logIfDue();
  health_.service(phase_.logsAir());   // never inside the TX wait

  if (transmitDue()) {
    runCycle();
  } else {
    system_.idleUntilTick();
  }
}

// Parked between wakes. The chip only stays up while something waits to be written or an erase runs,
// then Stop1 until the next wake or the LED's next change, so its lit second is a Stop1 of its own,
// with the gauge and a barometer reading after every kParkedBaroEveryChunks of the dark ones. The
// IMU's INT is looked at before every Stop1, so after each one too
void FlightController::restUntilDue()
{
  if (flashLog_.ready() && (flashLog_.waiting() > 0 || flashLog_.busy())) {
    flash_.resume();   // a record can come between wakes, with the chip powered down
    flashLog_.ensureSpace();
    system_.idleUntilTick();
    return;
  }
  flash_.pause();
  if (wakeOnMotion()) {
    return;
  }
#if CHIPSAT_PARKED_BURST
  const uint32_t now = system_.nowMs();
  if (copiesLeft_ > 0 && static_cast<int32_t>(now - copyDueMs_) >= 0) {
    sendCopy();
    return;
  }
#endif
  if (kDeepSleepWhenLanded) {
    console_.flush();
    // none if either came due since loop() looked
    const uint32_t sinceWakeMs = system_.nowMs() - previousReadMs_;
    const uint32_t sinceBlinkMs = system_.nowMs() - ledBlinkMs_;
    const uint32_t blinkMs = ledLit_ ? kLedBlinkMs : kLedBlinkEveryMs;
    uint32_t forMs = sinceWakeMs < txIntervalMs_ ? txIntervalMs_ - sinceWakeMs : 0;
    const uint32_t ledMs = sinceBlinkMs < blinkMs ? blinkMs - sinceBlinkMs : 0;
    if (ledMs < forMs) {
      forMs = ledMs;
    }
#if CHIPSAT_PARKED_BURST
    if (copiesLeft_ > 0 && copyDueMs_ - now < forMs) {
      forMs = copyDueMs_ - now;
    }
#endif
    imuIntFell_ = system_.sleepFor(forMs).imuInt || imuIntFell_;
  } else {
    system_.idleUntilTick();
  }
  if (!transmitDue() && system_.nowMs() - baroCheckedMs_ >= kParkedBaroEveryChunks * kSleepMaxMs) {
    watchBarometer();
  }
}

// The gauge, then one barometer reading, to the phase as a wake's is, so the ground follows the weather
// and a climb of kRiseGainM on one reading is the air. One more than kParkedStepM off the ground keeps
// the MCU up reading it every kEnvIntervalMs for kParkedWatchMs, the IMU asleep, so the phase can see a
// climb or a descent come on; if it doesn't, back to sleep. waitMs and sleepFor feed the
// watchdog. Readings overlapping a transmission never reach the phase (followPhase), and parked there
// is none
void FlightController::watchBarometer()
{
  baroCheckedMs_ = system_.nowMs();
  // straight out of Stop1, before the barometer converts: the MAX17048's last conversion then comes
  // from the quiet board, not from a wake with the IMU at 20 Hz
  gauge_.read();
  gaugeQuiet_ = true;
  judgeBand();
  if (kParkedAdaptive) {
    chooseParkedWake();
  }
  if (!readBarometerParked()) {
    return;
  }
  const float aboveM = phase_.aboveGroundM();
  if (phase_.phase() != Phase::Air && fabsf(aboveM) > kParkedStepM) {
    const uint32_t fromMs = system_.nowMs();
    while (phase_.phase() != Phase::Air && system_.nowMs() - fromMs < kParkedWatchMs) {
      system_.waitMs(kEnvIntervalMs - kEnvConversionMs);
      readBarometerParked();
    }
    LOG_I(Env, "watched") {
      line.field("above", aboveM, 1);
      line.field("ms", system_.nowMs() - fromMs);
      line.field("air", phase_.phase() == Phase::Air);
    }
  }
  if (phase_.phase() == Phase::Air) {
    wakeUp(phase_.airPart(), phase_.airWhy(), 0);
  }
}

// The chunk's CRATE into the bucket filling. Once a kParkedBucketMs of parked time, that bucket into the
// hour and the interval chosen again, any rung from any other. The wake already waiting moves with it,
// so a 6 h one isn't sat out once the cell has charged
void FlightController::chooseParkedWake()
{
  const ChipSatSensors::StateOfChargeData &soc = gauge_.data();
  if (soc.valid) {
    bucket_.crateSumPctPerHour += soc.chargeRatePctPerHour;
    ++bucket_.crateReads;
  }
  if (system_.nowMs() - bucketFromMs_ < kParkedBucketMs) {
    return;
  }
  bucketFromMs_ += kParkedBucketMs;
  hour_[bucketsDone_ % kParkedBuckets] = bucket_;
  ++bucketsDone_;
  bucket_ = ParkedBucket();
  const uint32_t was = parkedWakeMs();
  gaugeWakeMs_ = parkedWakeFromGauge(hour_, bucketsDone_ < kParkedBuckets ? bucketsDone_ : kParkedBuckets, soc.valid,
                                     soc.cellPercentage, CHIPSAT_PARKED_BURST ? kBurstWakeMah : kPacketWakeMah,
                                     ChipSatSettings::parkedWakeMs(ChipSatSettings::active()));
  if (parkedWakeMs() != was) {
    txIntervalMs_ = parkedWakeMs();
    LOG_I(Soc, "wake") {
      line.field("nexts", txIntervalMs_ / 1000);
      line.field("was", was / 1000);
      line.field("pct", soc.cellPercentage, 1);
    }
  }
}

// The BME280 converts on its own, so the MCU can be in Stop1 for it (x16 takes up to 113 ms)
bool FlightController::readBarometerParked()
{
  envStartedMs_ = system_.nowMs();
  if (env_.startMeasurement() != Status::Ok) {
    return false;
  }
  imuIntFell_ = system_.sleepFor(kEnvConversionMs).imuInt || imuIntFell_;
  env_.read();
  const ChipSatSensors::EnvironmentalData &env = env_.data();
  if (!env.valid || env.updatedMs == envSeenMs_) {
    return false;
  }
  envSeenMs_ = env.updatedMs;
  phase_.envSample(system_.nowMs(), env.altitudeM);
  return true;
}

// One wake while parked. The gauge, then the IMU and the barometer, for a board that was moved or
// carried up, then the packet with the held fix, its record, and back to sleep. Every so many wakes
// (the settings' parked GPS search) the GPS first looks up to the settings' parked search time for a
// fresh fix, the others leave it in standby. The phase gets the barometer and no IMU readings: parked is
// no movement until gravity says otherwise. Health isn't run, an IMU that won't wake gets one pin reset
// a wake here
void FlightController::cycleAsleep()
{
  fixDue_ = false;
  const uint32_t startMs = system_.nowMs();
  // straight out of Stop1 as a chunk reads it: the last chunk's can be 30 s old, too old for the packet,
  // and read again after the IMU wakes it would come from under its 20 Hz
  gauge_.read();
  gaugeQuiet_ = true;
  judgeBand();
  const bool imuUp = wakeImu();
  readForPacket();
  phase_.imuLost(startMs);
  if (wakeIfMoved()) {
    return;
  }

  bool fresh = false;
  uint32_t searchedMs = 0;
  // the search only in Nominal: a 2 min search is most of a Low wake's cost
  if (band_ == Band::Nominal && ++wakes_ % ChipSatSettings::parkedFixEvery(ChipSatSettings::active()) == 0) {
    gps_.wake();
    const uint32_t searchFromMs = system_.nowMs();
    const uint32_t searchMs = ChipSatSettings::parkedFixMs(ChipSatSettings::active());
    while (!fresh && system_.nowMs() - searchFromMs < searchMs) {
      system_.waitMs(1);
      imu_.service();
      // The IMU is up for the search and its INT fires on every report, so a moving reading here is the
      // motion wake: a launch mid-search goes to the air now, not when the search runs out (the user,
      // 2026-12-11)
      const ChipSatSensors::IMUData &imu = imu_.data();
      if (imu.linearAccelerationValid && imu.gyroscopeValid && imu.gyroscopeUpdatedMs >= searchFromMs) {
        const ChipSatSensors::Vector3f &a = imu.linearAccelerationMps2;
        const ChipSatSensors::Vector3f &g = imu.gyroscopeRadPerSec;
        if (sqrtf(a.x * a.x + a.y * a.y + a.z * a.z) >= kQuietAccelMps2 ||
            sqrtf(g.x * g.x + g.y * g.y + g.z * g.z) >= kQuietGyroRadPerSec) {
          phase_.movedAsleep(system_.nowMs(), ChipSatLog::kWhyMoved);
          wakeUp(ChipSatLog::kPartImu, ChipSatLog::kWhyMoved, 0);
          fixKept_ = true;
          return;
        }
      }
      gps_.service();
      if (system_.nowMs() - gpsReadMs_ >= kGpsIntervalMs) {
        gps_.read();
        gpsReadMs_ = system_.nowMs();
      }
      if (gps_.pvtSeen() && gps_.lastPvtMs() != pvtSeenMs_) {
        pvtSeenMs_ = gps_.lastPvtMs();
        fresh = fixGood(system_.nowMs());
      }
    }
    searchedMs = system_.nowMs() - searchFromMs;
    if (fresh) {
      heldFix_ = gps_.data();
    }
    anchorUtc(system_.nowMs());   // the uptime drifts with the LSI in Stop1, this puts it right
    gps_.standby();

    // the readings from before the search are too old for the packet by now
    if (system_.nowMs() - env_.data().updatedMs > kEnvMaxAgeMs) {
      readForPacket();
      if (wakeIfMoved()) {
        return;
      }
    }
  }
  // The held position still goes out, but not as valid: on 2026-11-22 a lost board sent its pad
  // position as a valid fix for 3 hours and the ground took it as current (the user, 2026-11-24)
  if (!fresh) {
    heldFix_.valid = false;
  }

  flash_.resume();
  const uint32_t builtMs = system_.nowMs();
  runCycle();
  if (kParkedAdaptive) {
    ++(CHIPSAT_PARKED_BURST ? bucket_.burstWakes : bucket_.packetWakes);
  }
  flashLog_.append(packet_, builtMs);
  // the system events noted since the last wake, asleep's own among them: nothing else writes them
  // while parked
  flashLog_.ensureSpace();
  imu_.sleep();
  system_.watchImuInt(kWakeOnMotion && imu_.sleeping());
  baroCheckedMs_ = system_.nowMs();
  // The LED's cycle starts over from this barometer reading, its 29 s dark ending a whole chunk on: out
  // of step, the next chunk's reading would wait for the dark part after, up to a minute. Not with
  // wakes closer than the blinks, which would start it over before the first
  if (txIntervalMs_ > kLedBlinkEveryMs) {
    ledBlinkMs_ = baroCheckedMs_ - kLedBlinkMs;
  }
  if (!imuUp) {
    ChipSatLog::noteSystem(ChipSatLog::kSourceSensor, ChipSatLog::kSensorAside, ChipSatLog::kPartImu,
                           ChipSatLog::kWhyAsleep, txIntervalMs_, system_.nowMs());
  }
  LOG_I(Cyc, "asleep") {
    line.field("nexts", txIntervalMs_ / 1000);
    line.field("imu", imuUp);
    line.field("fix", fresh);
    line.field("searchms", searchedMs);
    line.field("wakems", system_.nowMs() - startMs);
  }
}

// Imu::wake() brings a healthy hub's readings within kImuWakeBudgetMs. One that doesn't gets one pin
// reset and kImuWatchSettleMs more, and the wake goes on without it
bool FlightController::wakeImu()
{
  const auto orientedSince = [this](uint32_t fromMs, uint32_t forMs) {
    for (;;) {
      const uint32_t now = system_.nowMs();
      const ChipSatSensors::IMUData &imu = imu_.data();
      if (imu_.ready() && imu.orientationValid && now - imu.orientationUpdatedMs <= now - fromMs) {
        return true;
      }
      if (now - fromMs >= forMs) {
        return false;
      }
      system_.waitMs(kImuFreshPollMs);
      imu_.service();
    }
  };
  // at 1 Hz the first readings can come after the wake has stopped waiting for them
  imu_.setReportInterval(kImuReportIntervalMs);
  const uint32_t startMs = system_.nowMs();
  imu_.wake();
  if (orientedSince(startMs, kImuWakeBudgetMs)) {
    return true;
  }
  imu_.pinReset(ChipSatLog::kWhyAsleep);
  return orientedSince(system_.nowMs(), kImuWatchSettleMs);
}

// Awake for good: the barometer taking it to the air, as anywhere on the ground, or gravity more than
// kAsleepTiltRad from where it lay as it fell asleep. No orientation now is no tilt; none then and
// this one is where it lies. Tilted it stays landed, pad landing or not
bool FlightController::wakeIfMoved()
{
  const uint32_t now = system_.nowMs();
  const ChipSatSensors::EnvironmentalData &env = env_.data();
  if (env.valid && env.updatedMs != envSeenMs_) {
    envSeenMs_ = env.updatedMs;
    phase_.envSample(now, env.altitudeM);
  }
  if (phase_.phase() == Phase::Air) {
    wakeUp(phase_.airPart(), phase_.airWhy(), 0);
    return true;
  }
  const ChipSatSensors::IMUData &imu = imu_.data();
  if (!imu.orientationValid || now - imu.orientationUpdatedMs > imuMaxAgeMs()) {
    return false;
  }
  const ChipSatSensors::Vector3f up = upOf(imu.orientation);
  if (!restUpKnown_) {
    restUp_ = up;
    restUpKnown_ = true;
    return false;
  }
  const float cosine = up.x * restUp_.x + up.y * restUp_.y + up.z * restUp_.z;
  if (cosine >= cosf(kAsleepTiltRad)) {
    return false;
  }
  phase_.movedAsleep(now, ChipSatLog::kWhyTilted);
  wakeUp(ChipSatLog::kPartImu, ChipSatLog::kWhyTilted, static_cast<uint32_t>(acosf(fmaxf(cosine, -1.0f)) * 57.29578f + 0.5f));
  return true;
}

// The IMU's stability detector saying it left stable is a board moved: awake for good as a tilt is, the
// take-off rules to decide the air, but its fix kept (followLanding). INT is a level as well as an
// edge: the hub holds it low until it is read, so with a packet queued no new edge would end a Stop1.
// Whatever is queued is read first, a stability report or anything else
bool FlightController::wakeOnMotion()
{
  const bool fell = imuIntFell_;
  imuIntFell_ = false;
  if (!kWakeOnMotion || !imu_.sleeping() || !(fell || system_.imuIntLow()) || !imu_.drainAsleep()) {
    return false;
  }
  phase_.movedAsleep(system_.nowMs(), ChipSatLog::kWhyMoved);
  wakeUp(ChipSatLog::kPartImu, ChipSatLog::kWhyMoved, 0);
  fixKept_ = true;
  return true;
}

// Each sensor at its own pace. Nothing here waits for the radio, and nothing waits for a reading it
// hasn't got yet
void FlightController::sampleSensors()
{
  const uint32_t now = system_.nowMs();
#if CHIPSAT_DOWNLINK == CHIPSAT_DOWNLINK_LRFHSS
  uint32_t kept[TxSchedule::kWords];
  if (schedule_.save(system_.clockUs(), system_.rtcTicks(), kept)) {
    system_.keepWords(kept, TxSchedule::kWords);
  }
  followUtc();
#endif
  if (!envMeasuring_) {
    if (now - envStartedMs_ >= kEnvIntervalMs) {
      envMeasuring_ = env_.startMeasurement() == Status::Ok;
      envStartedMs_ = now;
    }
  } else if (now - envStartedMs_ >= kEnvConversionMs) {
    env_.read();   // the conversion is over, so this doesn't wait
    envMeasuring_ = false;
  }

  if (now - gpsReadMs_ >= kGpsIntervalMs) {
    gps_.read();
    gpsReadMs_ = now;
    const bool fix = gps_.data().valid;
    if (fix && !hadFix_ && (fixDueMs_ == 0 || now - fixDueMs_ >= kFixPacketMinGapMs)) {
      fixDue_ = true;
      fixDueMs_ = now;
    }
    hadFix_ = fix;
  }

  if (now - gaugeReadMs_ >= kGaugeIntervalMs) {
    gauge_.read();
    gaugeReadMs_ = now;
    judgeBand();
  }
  followPhase();
}

// The gauge is read here, under the IMU's 20 Hz, only without a quiet reading young enough for the
// packet (kParkedGaugeMaxAgeMs): after a long search, or when the wake's own failed
void FlightController::readForPacket()
{
  if (!gaugeQuiet_ || !gauge_.data().valid || system_.nowMs() - gauge_.data().updatedMs > kParkedGaugeMaxAgeMs) {
    gauge_.read();
    gaugeQuiet_ = false;
    judgeBand();
  }
  envStartedMs_ = system_.nowMs();
  if (env_.startMeasurement() == Status::Ok) {
    system_.waitMs(kEnvConversionMs);
    env_.read();
  }
}

// ten reports' worth, at whatever pace the IMU runs
uint32_t FlightController::imuMaxAgeMs() const
{
  return kImuMaxAgeMs * imu_.reportIntervalMs() / kImuReportIntervalMs;
}

// Every fresh reading goes to the phase as it arrives, IMU at 50 ms and barometer at 200 ms, so a
// release is felt on the reading that shows it and not on the next log tick. A phase change
// makes the next packet due at once: the first thing a dropped sat should do is say so
void FlightController::followPhase()
{
  const uint32_t now = system_.nowMs();
  // read where it is used, like every other setting
  phase_.setAirMinMs(ChipSatSettings::airMinMs(ChipSatSettings::active()));
  const ChipSatSensors::IMUData imu = imu_.data();
  if (imu.linearAccelerationValid && imu.gyroscopeValid && imu.linearAccelerationUpdatedMs != imuSeenMs_) {
    imuSeenMs_ = imu.linearAccelerationUpdatedMs;
    const ChipSatSensors::Vector3f &a = imu.linearAccelerationMps2;
    const ChipSatSensors::Vector3f &g = imu.gyroscopeRadPerSec;
    // The BNO085 takes gravity out of the linear acceleration. Put back, from the third row of the
    // orientation's rotation to the world, it is what the sensor feels: 9.8 at rest, 0 falling free
    float felt = NAN;
    ChipSatSensors::Quaternionf q{0.0f, 0.0f, 0.0f, 0.0f};
    if (imu.orientationValid && now - imu.orientationUpdatedMs <= imuMaxAgeMs()) {
      q = imu.orientation;
      const ChipSatSensors::Vector3f up = upOf(q);
      const float x = a.x + 9.80665f * up.x;
      const float y = a.y + 9.80665f * up.y;
      const float z = a.z + 9.80665f * up.z;
      felt = sqrtf(x * x + y * y + z * z);
    }
    phase_.imuSample(now, sqrtf(a.x * a.x + a.y * a.y + a.z * a.z), sqrtf(g.x * g.x + g.y * g.y + g.z * g.z), felt, q);
  } else if (now - imuSeenMs_ > imuMaxAgeMs()) {
    phase_.imuLost(now);
  }
  // A conversion that overlaps a transmission reads off, so it never reaches the phase: on 2026-11-08
  // board 18 (22 dBm, SF12) read 11 m high for exactly its 3.2 s on air every packet and was never
  // flat, and board 17 read up to 10 m off as a packet started. The first conversion started after
  // the transmission ended was back on, so there is no settle. The packets and the log keep them all
  const ChipSatSensors::EnvironmentalData env = env_.data();
  if (env.valid && env.updatedMs != envSeenMs_) {
    envSeenMs_ = env.updatedMs;
    const bool readBeforeTx = now - env.updatedMs > now - txBeganMs_;
    // strictly after: one started in the millisecond the transmission ended may have overlapped it
    const bool startedAfterTx = !transmitting_ && now - envStartedMs_ < now - lastTxMs_;
    if (readBeforeTx || startedAfterTx) {
      phase_.envSample(now, env.altitudeM);
    }
  }
  // GPS altitude is judged beside the barometer, transmitting or not: the radio doesn't move it. The
  // driver's valid is a trusted 3D fix, fresh; the phase checks its vertical accuracy
  const ChipSatSensors::GPSData gps = gps_.data();
  if (gps.valid && gps.updatedMs != gpsSeenMs_) {
    gpsSeenMs_ = gps.updatedMs;
    phase_.gpsSample(now, static_cast<float>(gps.altitudeMSLmm) / 1000.0f, gps.verticalAccuracyMm);
  }
  if (phase_.changed()) {
    LOG_I(Phase, "now") {
      line.field("phase", static_cast<unsigned int>(phase_.phase()));
      line.field("source", static_cast<unsigned int>(phase_.altitudeSource()));
      line.field("rate", phase_.verticalRateMps(), 2);
      line.field("above", phase_.aboveGroundM(), 1);
    }
    txIntervalMs_ = phaseTxIntervalMs();
    updateLogGaps();
    phaseDue_ = true;   // not the clock, runCycle resets that after a TX this may be inside
  }
  // boot-air can end without a phase change
  if (phase_.logChanged()) {
    flashLog_.setAir(phase_.logsAir());   // into the air this writes the ring's last 30 s
    LOG_I(Phase, "log") { line.field("air", phase_.logsAir()); }
    txIntervalMs_ = phaseTxIntervalMs();
  }
  const uint16_t interval = phase_.imuFast() ? kImuReportIntervalMs : kImuGroundIntervalMs;
  if (imu_.reportIntervalMs() != interval) {
    imu_.setReportInterval(interval);
    LOG_I(Phase, "imu") { line.field("ms", interval); }
  }
  actOnBand();
  followLanding();
}

// Landed after a flight or on the pad (Phase.h landed()), the same either way. Up to the settings'
// first fix time (kFixFirstMs) for a first good fix, then up to their more fixes time (kFixMoreMs)
// from it for the rest of kFixesHeld; the best is held, and
// none parks with no position. Movement starts it over: the board may have been carried. Not after a
// motion wake that never reached the air, which is no new landing: that parks again once quiet, on the
// fix it held (the user, 2026-11-30)
void FlightController::followLanding()
{
  const uint32_t now = system_.nowMs();
  if (!phase_.landed()) {
    looking_ = false;
    fixKept_ = false;
    return;
  }
  if (!looking_) {
    looking_ = true;
    lookingSinceMs_ = now;
    fixes_ = 0;
    airWrittenSaid_ = false;
  }
  if (!airWrittenSaid_ && flashLog_.airWritten()) {
    airWrittenSaid_ = true;
    LOG_I(Flash, "landed") { line.field("records", flashLog_.records()); }
  }
  if (parkNow_) {
    if (airWrittenSaid_ || !flashLog_.ready()) {
      goAsleep(now);
    }
    return;
  }
  if (phase_.imuFast()) {
    lookingSinceMs_ = now;
    fixes_ = 0;
    return;
  }
  if (fixKept_) {
    goAsleep(now);
    return;
  }

  if (gps_.pvtSeen() && gps_.lastPvtMs() != pvtSeenMs_) {
    pvtSeenMs_ = gps_.lastPvtMs();
    const ChipSatSensors::GPSData &fix = gps_.data();
    if (fixGood(now)) {
      if (fixes_ == 0) {
        firstFixMs_ = now;
      }
      if (fixes_ == 0 || fix.horizontalAccuracyMm < bestFix_.horizontalAccuracyMm) {
        bestFix_ = fix;
      }
      ++fixes_;
    }
  }
  // Low: one window from the landing for all of them. Critical: none, parked on what it holds
  bool done = true;
  if (band_ == Band::Nominal) {
    const ChipSatSettings::Settings &s = ChipSatSettings::active();
    done = fixes_ == 0 ? now - lookingSinceMs_ >= ChipSatSettings::fixFirstMs(s)
                       : fixes_ >= kFixesHeld || now - firstFixMs_ >= ChipSatSettings::fixMoreMs(s);
  } else if (band_ == Band::Low) {
    done = fixes_ >= kFixesHeld || now - lookingSinceMs_ >= kFixLowMs;
  }
  if (kBenchParked || (done && (airWrittenSaid_ || !flashLog_.ready()))) {
    goAsleep(now);
  }
}

// The receiver's trusted 3D fix in the NAV-PVT last seen, under the hAcc limit, and not too soon after
// landing
bool FlightController::fixGood(uint32_t nowMs) const
{
  const ChipSatSensors::GPSData &fix = gps_.data();
  return fix.valid && fix.updatedMs == pvtSeenMs_ && fix.horizontalAccuracyMm < kFixGoodMm &&
         nowMs - lookingSinceMs_ >= kFixAfterLandingMs;
}

// With no fix the packets carry all zeros and the GPS bit clear, which the ground shows as no
// position at all (stream.js heldFix), never as a point at 0, 0. Back from a motion wake it keeps what
// it held, the fix from before or one a parked search found since
void FlightController::goAsleep(uint32_t nowMs)
{
  asleep_ = true;
  fixDue_ = false;
  if (!fixKept_) {
    heldFix_ = fixes_ > 0 ? bestFix_ : ChipSatSensors::GPSData();
  }
  heldFix_.valid = false;
  const bool holding = heldFix_.latitudeE7 != 0 || heldFix_.longitudeE7 != 0;
  system_.setWatchdog(kParkedWatchdogMs);
  // an hour parked before the gauge chooses: what came before was awake
  bucketsDone_ = 0;
  bucket_ = ParkedBucket();
  bucketFromMs_ = nowMs;
  gaugeWakeMs_ = 0;
  txIntervalMs_ = parkedWakeMs();
  if (kBenchParked) {
    // the first wake at once: the boot packet goes out before the sensors start, so without it the
    // bench would wait a whole wake interval for a packet with readings in it
    previousReadMs_ = nowMs - txIntervalMs_;
  }
  if (!gps_.inStandby()) {   // Critical in the air put it there, and on 2.7.1 any byte wakes it
    gps_.standby();
  }
  const ChipSatSensors::IMUData &imu = imu_.data();
  restUpKnown_ = imu.orientationValid && nowMs - imu.orientationUpdatedMs <= imuMaxAgeMs();
  restUp_ = upOf(imu.orientation);
  imu_.sleep();
  system_.watchImuInt(kWakeOnMotion && imu_.sleeping());
  flashLog_.setLanded(true);
  envMeasuring_ = false;
  gaugeQuiet_ = false;
  listening_ = false;
  parkNow_ = false;
  wakes_ = 0;
  jitter_ = (static_cast<uint32_t>(ChipSatSettings::active().csid) * 2654435761UL) ^ nowMs ^ 1U;
  health_.expect(false);
  ChipSatLog::noteSystem(ChipSatLog::kSourcePhase, ChipSatLog::kPhaseAsleep, ChipSatLog::kPartGps,
                         holding ? ChipSatLog::kWhyGoodFix : ChipSatLog::kWhyNoFix,
                         heldFix_.horizontalAccuracyMm, nowMs);
  LOG_I(Phase, "asleep") {
    line.field("fixes", fixes_);
    line.field("haccmm", heldFix_.horizontalAccuracyMm);
    line.field("deep", kDeepSleepWhenLanded);
    line.field("kept", fixKept_);
  }
  fixKept_ = false;
}

// A wake's IMU is already up; a barometer reading or a motion wake between wakes finds it asleep
void FlightController::wakeUp(uint8_t part, uint8_t why, uint32_t detail)
{
  asleep_ = false;
  system_.setWatchdog(kWatchdogTimeoutMs);
#if CHIPSAT_DOWNLINK == CHIPSAT_DOWNLINK_LRFHSS
  schedule_.woken();
  utc_.restart();
  ChipSatLog::noteSystem(ChipSatLog::kSourceSlots, ChipSatLog::kSlotsLost, ChipSatLog::kPartNone, ChipSatLog::kWhyStopped,
                         0, system_.nowMs());
  LOG_I(Tx, "schedule") { line.field("from", "lost"); }
#endif
#if CHIPSAT_PARKED_BURST
  copiesLeft_ = 0;
#endif
  system_.watchImuInt(false);
  if (imu_.sleeping()) {
    imu_.wake();
  }
  flash_.resume();
  flashLog_.setLanded(false);
  gps_.wake();
  txIntervalMs_ = phaseTxIntervalMs();
  health_.expect(true);
  ChipSatLog::noteSystem(ChipSatLog::kSourcePhase, ChipSatLog::kPhaseAwake, part, why, detail, system_.nowMs());
  LOG_I(Phase, "awake") {
    line.field("phase", static_cast<unsigned int>(phase_.phase()));
    line.field("why", awakeWord(why));
    line.field("detail", detail);
  }
}

// Boot-air transmits at the air's rate as it logs at it (decided 2026-11-16): a reset mid-fall is
// heard at the air's gap from the first packet
const ChipSatSettings::Rate &FlightController::transmitRate() const
{
  return ChipSatSettings::active().transmit[static_cast<size_t>(phase_.logsAir() ? Phase::Air : Phase::Ground)];
}

// The gap after a packet now: the rate's fixed gap, the settings' battery tables ignored since the
// bands (2026-12-05). Low in the air sends every other slot, a slot being the gap and the time on
// air, so a gap of 0 is still half the packets (provisional reading of "the air's gap doubled")
uint32_t FlightController::phaseTxIntervalMs() const
{
  const uint32_t gap = transmitRate().fixedMs;
  if (band_ == Band::Low && phase_.phase() == Phase::Air) {
#if CHIPSAT_DOWNLINK == CHIPSAT_DOWNLINK_LRFHSS
    return gap + schedule_.wholePeriodsMs(gap + radio_.timeOnAirMs(sizeof packet_));   // what Nominal's packets are apart
#else
    return 2 * gap + radio_.timeOnAirMs(sizeof packet_);
#endif
  }
  return gap;
}

// Both log gaps, the fixed ones: the air logs in full in every band. Whether the air's one is used is
// logIfDue's call, each record
void FlightController::updateLogGaps()
{
  const ChipSatSettings::Settings &s = ChipSatSettings::active();
  for (size_t p = 0; p < ChipSatSettings::kPhases; p++) {
    logGapMs_[p] = s.log[p].fixedMs;
  }
  flashLog_.setGroundGapMs(logGapMs_[static_cast<size_t>(Phase::Ground)]);
}

// The newest reading each sensor has, with anything too old marked invalid
void FlightController::buildPacket(ChipSatTelemetry::TelemetryPacket &into, bool &allFresh,
                                   uint16_t counter)
{
  const uint32_t now = system_.nowMs();

  data_.imu = imu_.data();
  data_.gps = asleep_ ? heldFix_ : gps_.data();
  data_.stateOfCharge = gauge_.data();
  data_.environmental = env_.data();
#if CHIPSAT_BOARD == CHIPSAT_BOARD_V272
  // read for every record and packet, so the log shows the two sides taking turns on a spinning board
  data_.sun.topMv = system_.readMv(kSunTopPin);
  data_.sun.bottomMv = system_.readMv(kSunBottomPin);
  data_.sun.valid = true;
#endif

  clearStaleImuReports(data_.imu, now, imuMaxAgeMs());
  if (now - data_.environmental.updatedMs > kEnvMaxAgeMs) {
    data_.environmental.valid = false;
  }
  if (now - data_.stateOfCharge.updatedMs > kGaugeMaxAgeMs) {
    data_.stateOfCharge.valid = false;
  }
  // the GPS driver already refuses anything older than kGpsPvtMaxAgeMs

  allFresh = data_.imu.linearAccelerationValid && data_.imu.gyroscopeValid &&
             data_.imu.magnetometerValid && data_.imu.orientationValid &&
             data_.gps.valid && data_.stateOfCharge.valid && data_.environmental.valid;

  ChipSatTelemetry::encodePacket(data_, counter, ChipSatSettings::active().csid, allFresh, into);
}

// The flash log's ring decides what gets written (FlashLog.h), this only makes the records. While the
// board logs as air that's one per the air's gap. Otherwise one per the faster of the ground gap and
// the air's fixed gap: the ground only writes at 580 pending, so
// the ring has to fill at the rate a take-off expects, and a ground gap faster than that has to get
// its own records (board 18 at 20 ms ground, 100 s air made one per 100 s). 0 is every IMU reading.
// Asked here and not in updateLogGaps, because boot-air can end between two cycles. The writer runs
// every call so the ring keeps emptying between records
void FlightController::logIfDue()
{
  // A stuck erase or failed writes end the log for this boot, a full chip never does (it's a ring).
  // No point building records nobody writes
  if (flashLog_.stopped()) {
    if (!logStopped_) {
      logStopped_ = true;
      LOG_W(Flash, "stopped") {
        line.field("records", flashLog_.records());
        line.field("dropped", flashLog_.dropped());
      }
    }
    return;
  }

  const uint32_t now = system_.nowMs();
  const uint32_t airFixed = ChipSatSettings::active().log[static_cast<size_t>(Phase::Air)].fixedMs;
  const uint32_t groundGap = logGapMs_[static_cast<size_t>(Phase::Ground)];
  // The true air logs at its own gap. Everywhere else, boot-air included, at the faster of the two:
  // boot-air took the air's gap alone, and a board set to 0 on the ground and 200 s in the air
  // logged nothing for its first 30 s after a reset (board 18, 2026-11-06)
  const uint32_t airGap = phase_.logsAir() ? logGapMs_[static_cast<size_t>(Phase::Air)] : airFixed;
  const uint32_t interval = phase_.phase() == Phase::Air ? airGap : (groundGap < airGap ? groundGap : airGap);
  bool due;
  if (interval == 0) {
    // every reading: a record each time the IMU delivers a new one, or at its rate with it dead
    const uint32_t imuMs = imu_.data().linearAccelerationUpdatedMs;
    const bool fresh = imu_.data().linearAccelerationValid && imuMs != logImuMs_;
    due = fresh || now - logWrittenMs_ >= kImuReportIntervalMs;
    if (due) {
      logImuMs_ = imuMs;
    }
  } else {
    due = now - logWrittenMs_ >= interval;
  }

  if (due) {
    logWrittenMs_ = now;
    // the counter of the packet that last went out, not the one being built next: the counter only
    // moves on a transmission, and a record carrying the next one can't be lined up against a radio log
    bool allFresh = false;
    buildPacket(logPacket_, allFresh, sentCounter_);
    anchorUtc(now);
    if (flashLog_.ready()) {
      flashLog_.append(logPacket_, now);
    }
  }
  if (flashLog_.ready()) {
    flashLog_.ensureSpace();
  }
}

// Ties this boot's uptime to UTC, in the log and on the console. One line is enough to put a clock on
// every record of the boot, the earlier ones included
void FlightController::anchorUtc(uint32_t nowMs)
{
  if (!gps_.utcValid()) {
    return;
  }
  if (utcAnchored_ && nowMs - utcAnchorMs_ < kUtcAnchorIntervalMs) {
    return;
  }
  utcAnchorMs_ = nowMs;
  utcAnchored_ = true;

  if (flashLog_.ready()) {
    flashLog_.appendTime(gps_.utcUptimeMs(), gps_.utcEpoch(), gps_.utcNano(), gps_.utcBits(),
                         gps_.utcAccNs());
  }
  LOG_I(Gps, "utc") {
    line.field("epoch", gps_.utcEpoch());
    line.field("uptime", gps_.utcUptimeMs());
    line.field("nano", gps_.utcNano());
    line.fieldHex("bits", gps_.utcBits(), 2);
    line.field("accns", gps_.utcAccNs());
  }
}

bool FlightController::transmitDue() const
{
#if CHIPSAT_DOWNLINK == CHIPSAT_DOWNLINK_LRFHSS
  // One packet a slot, a held one included, and nothing skips the slot itself
  if (!asleep_ && (system_.nowMs() - previousReadMs_ < kSlotWindowMs || !schedule_.inSlot(system_.clockUs()))) {
    return false;
  }
#endif
  // parked, a wake's own search sends the fix, so the flag only speeds up an awake board
  return phaseDue_ || (fixDue_ && !asleep_) || system_.nowMs() - previousReadMs_ >= txIntervalMs_;
}

void FlightController::runCycle()
{
  const bool wasAsleep = asleep_;
  ++cycle_;
  ChipSatLog::setCycle(cycle_);
  phaseDue_ = false;
  fixDue_ = false;

  const uint32_t now = system_.nowMs();
  CycleReads reads;
  reads.gateMs = now;

  bool allDataFresh = false;
  buildPacket(packet_, allDataFresh, packetCounter_);

  // how old each reading in this packet is
  reads.imuOkay = data_.imu.linearAccelerationValid;
  reads.gpsOkay = data_.gps.valid;
  reads.socOkay = data_.stateOfCharge.valid;
  reads.envOkay = data_.environmental.valid;
  reads.imuMs = now - data_.imu.linearAccelerationUpdatedMs;
  reads.gpsMs = now - data_.gps.updatedMs;
  reads.socMs = now - data_.stateOfCharge.updatedMs;
  reads.envMs = now - data_.environmental.updatedMs;

  logReads(reads);
  system_.waitMs(0);   // the console blocks while its buffer drains, read the GPS port

  const uint16_t counterUsed = packetCounter_;
  sentCounter_ = counterUsed;
  packetCounter_++;

  LOG_PACKET(reinterpret_cast<const uint8_t *>(&packet_), sizeof(packet_));
  system_.waitMs(0);
  LOG_I(Cyc, "packet") {
    line.field("ctr", counterUsed);
    line.fieldHex("valid", packet_.sensorValidity, 2);
    line.field("fresh", allDataFresh);
    line.field("gate", reads.gateMs);
    line.field("imuready", imu_.ready());
    line.field("phase", static_cast<unsigned int>(phase_.phase()));
    line.field("rec", flashLog_.records());
    line.field("drop", flashLog_.dropped());
  }

#if CHIPSAT_PARKED_BURST
  if (asleep_) {
    startBurst();
  } else {
    transmit(reinterpret_cast<const uint8_t *>(&packet_), sizeof(packet_));
  }
#else
  transmit(reinterpret_cast<const uint8_t *>(&packet_), sizeof(packet_));
#endif

  txIntervalMs_ = phaseTxIntervalMs();
  updateLogGaps();
  if (asleep_) {
    txIntervalMs_ = parkedWakeMs() + xorshift(jitter_) % (2 * kLandedJitterMs + 1) - kLandedJitterMs;
  }

  previousReadMs_ = system_.nowMs();
  // parked inside this cycle's TX wait: the bench image's first wake stays at once (goAsleep)
  if (kBenchParked && asleep_ && !wasAsleep) {
    previousReadMs_ -= txIntervalMs_;
  }

  LOG_I(Cyc, "end") {
    line.field("nextms", txIntervalMs_);
    line.field("logms", logGapMs_[static_cast<size_t>(phase_.logsAir() ? Phase::Air : Phase::Ground)]);
    line.field("phase", static_cast<unsigned int>(phase_.phase()));
    line.field("band", bandWord(band_));
    line.field("durms", previousReadMs_ - reads.gateMs);
    line.field("stackfree", system_.stackUntouchedBytes());   // the least ever free between heap and stack
  }
}

// Every packet, the boot packet included, goes through sendHow here: one it holds back is logged as
// built and never sent
void FlightController::transmit(const uint8_t *data, size_t length)
{
  const Send how = sendHow();
  if (how == Send::LogOnly) {
    LOG_I(Tx, "held") {
      line.field("band", bandWord(band_));
      line.field("listening", listening_);
      line.field("v", quietVolts_, 3);
      line.field("sag", isnan(sagV_) ? kSagDefaultV : sagV_, 3);
    }
    return;
  }
  bool freshSetup = false;
  if (!radioReady_) {
    freshSetup = true;
    radioReady_ = configRadio();
    noteResetup();
    if (!radioReady_) {
      LOG_E(Tx, "skipped") { line.field("reason", "radio"); }
      return;
    }
  }

  const bool low = how == Send::LowPower;
  if (radio_.lowPower() != low && radio_.setLowPower(low) != Status::Ok) {
    radioReady_ = false;
    LOG_E(Tx, "skipped") {
      line.field("reason", "power");
      line.field("code", radio_.lastCode());
    }
    return;
  }

#if CHIPSAT_DOWNLINK == CHIPSAT_DOWNLINK_LRFHSS
  radio_.setPacketCounter(sentCounter_);
  LOG_D(Tx, "send") {
    const ChipSatSettings::Settings &s = ChipSatSettings::active();
    line.field("step", "start");
    line.field("hop", ChipSatDevices::LrFhss::packetConfig(s.fhss, s.csid, sentCounter_).hopId);
    if (!asleep_) {
      line.field("slotus", schedule_.sinceSlotUs(system_.clockUs()));   // since the slot began
    }
  }
#else
  LOG_D(Tx, "send") { line.field("step", "start"); }
#endif

  const uint32_t startMs = system_.nowMs();
  transmitting_ = true;
  txBeganMs_ = startMs;
  led_.transmitStarted();
  Status status = radio_.startTransmit(data, length);
  if (status != Status::Ok && !freshSetup) {
    // a radio that reset itself fails here. Set it up again and try once more, so it costs no packet
    radioReady_ = configRadio();
    noteResetup();
    if (radioReady_) {
      status = radio_.startTransmit(data, length);
    }
  }
  const bool started = status == Status::Ok;
  if (started) {
    // time on air is exact, 100 ms covers TCXO start and ramp. waitMs keeps the GPS port read meanwhile
    const uint32_t onAirMs = radio_.timeOnAirMs(length);
    const uint32_t timeoutMs = onAirMs + 100;
    bool sagRead = false;
    while (!radio_.transmitDone() && system_.nowMs() - startMs <= timeoutMs) {
      system_.waitMs(1);
      const uint32_t sentMs = system_.nowMs() - startMs;
      if (!sagRead && sentMs >= kSagMinOnAirMs && sentMs + kSagReadBeforeEndMs >= onAirMs) {
        sagRead = true;
        float loaded = NAN;
        if (!isnan(quietVolts_) && gauge_.readVolts(loaded) == Status::Ok) {
          // A low power packet's sag doubled for the settings' power, the same estimate sendHow halves by
          const float sag = fmaxf(quietVolts_ - loaded, 0.0f);
          sagV_ = low ? 2.0f * sag : sag;
        }
      }
      imu_.service();
      if (!asleep_) {
        sampleSensors();
        logIfDue();
      }
    }
    const bool done = radio_.transmitDone();
    status = radio_.finishTransmit();
    if (!done) {
      status = Status::Timeout;
    }
  }
  led_.transmitEnded();
  transmitting_ = false;
  lastTxMs_ = system_.nowMs();
  const uint32_t txMs = lastTxMs_ - startMs;

  if (status == Status::Ok) {
    radio_.sleep();   // every state: the HAL wakes it for the next packet
    LOG_I(Tx, "done") {
      line.field("ok", true);
      line.field("code", radio_.lastCode());
      line.field("ms", txMs);
      line.field("low", low);
      line.field("sag", sagV_, 3);
    }
  } else {
    radioReady_ = false;   // set the radio up again before the next packet
    const uint32_t code = static_cast<uint32_t>(static_cast<int32_t>(radio_.lastCode()));
    if (!started) {
      ChipSatLog::noteSystem(ChipSatLog::kSourceRadio, ChipSatLog::kRadioTxFail, ChipSatLog::kPartRadio,
                             ChipSatLog::kWhyStartRefused, code, lastTxMs_);
    } else if (status == Status::Timeout) {
      ChipSatLog::noteSystem(ChipSatLog::kSourceRadio, ChipSatLog::kRadioTxTimeout, ChipSatLog::kPartRadio, 0, txMs,
                             lastTxMs_);
    } else {
      ChipSatLog::noteSystem(ChipSatLog::kSourceRadio, ChipSatLog::kRadioTxFail, ChipSatLog::kPartRadio,
                             ChipSatLog::kWhyFinishFailed, code, lastTxMs_);
    }
    LOG_E(Tx, "done") {
      line.field("ok", false);
      line.field("code", radio_.lastCode());
      line.field("ms", txMs);
    }
  }
}

#if CHIPSAT_PARKED_BURST
// The copies go out from restUntilDue, so between them the ring drains, the flash chip pauses, a motion
// wake or a climb is seen as on any parked rest, and the MCU is in Stop1. The fix age is taken once, so
// every copy carries the same bytes apart from its number
void FlightController::startBurst()
{
  const uint32_t now = system_.nowMs();
  ChipSatTelemetry::encodeGroundPacket(data_, ChipSatSettings::active().csid, now - heldFix_.updatedMs, groundPacket_);
  burstFromMs_ = now;
  copiesLeft_ = kParkedCopies;
  nextCopyDue();
}

// A random moment in the copy's own slot, from the same xorshift as the wake interval: seeded per board
// as it parks and moved on every wake
void FlightController::nextCopyDue()
{
  const uint32_t copy = kParkedCopies - copiesLeft_;
  copyDueMs_ = burstFromMs_ + copy * kParkedCopySlotMs + xorshift(jitter_) % (kParkedCopySlotMs - kParkedCopyGuardMs);
}

// At SF7, through the same gate and retries as any packet, then the settings' SF again and the radio
// asleep. A radio set up again for the copy keeps SF7 (Radio::setSpreadingFactor)
void FlightController::sendCopy()
{
  const uint8_t copy = kParkedCopies - copiesLeft_;
  ChipSatTelemetry::setGroundPacketCopy(groundPacket_, copy);
  LOG_I(Tx, "copy") {
    line.field("n", copy);
    line.field("of", kParkedCopies);
    line.field("sf", kGroundPacketSf);
  }
  LOG_PACKET(groundPacket_, sizeof groundPacket_);
  if (radio_.setSpreadingFactor(kGroundPacketSf) != Status::Ok) {
    radioReady_ = false;
  }
  transmit(groundPacket_, sizeof groundPacket_);
  if (radio_.setSpreadingFactor(ChipSatSettings::active().spreadingFactor) == Status::Ok) {
    radio_.sleep();
  } else {
    radioReady_ = false;
  }
  if (--copiesLeft_ > 0) {
    nextCopyDue();
  }
}
#endif

void FlightController::noteResetup()
{
  ChipSatLog::noteSystem(ChipSatLog::kSourceRadio, ChipSatLog::kRadioResetup, ChipSatLog::kPartRadio,
                         radioReady_ ? ChipSatLog::kWhySetupOk : ChipSatLog::kWhySetupFailed,
                         static_cast<uint32_t>(static_cast<int32_t>(radio_.lastCode())), system_.nowMs());
}

void FlightController::logReads(const CycleReads &reads) const
{
  LOG_I(Imu, "read") {
    line.field("ok", reads.imuOkay);
    line.field("age", reads.imuMs);
    line.fieldBits("valid", imuValidBits(data_.imu), 4);
    const uint32_t age[4] = {
      line.ms() - data_.imu.linearAccelerationUpdatedMs,
      line.ms() - data_.imu.gyroscopeUpdatedMs,
      line.ms() - data_.imu.magnetometerUpdatedMs,
      line.ms() - data_.imu.orientationUpdatedMs,
    };
    line.fieldList("age", age, 4);
  }
  LOG_I(Gps, "read") {
    line.field("ok", reads.gpsOkay);
    line.field("fix", gps_.fixType());
    if (gps_.llhChecked()) {
      line.field("llhbad", gps_.invalidLlh());
    }
    line.field("valid", data_.gps.valid);
    line.field("age", reads.gpsMs);
  }
  LOG_I(Soc, "read") {
    line.field("ok", reads.socOkay);
    line.field("valid", data_.stateOfCharge.valid);
    line.field("age", reads.socMs);
  }
  LOG_I(Env, "read") {
    line.field("ok", reads.envOkay);
    line.field("valid", data_.environmental.valid);
    line.field("age", reads.envMs);
  }

  LOG_D(Imu, "values") {
    line.field("ax", data_.imu.linearAccelerationMps2.x, 3);
    line.field("ay", data_.imu.linearAccelerationMps2.y, 3);
    line.field("az", data_.imu.linearAccelerationMps2.z, 3);
    line.field("gx", data_.imu.gyroscopeRadPerSec.x, 4);
    line.field("gy", data_.imu.gyroscopeRadPerSec.y, 4);
    line.field("gz", data_.imu.gyroscopeRadPerSec.z, 4);
    line.field("mx", data_.imu.magnetometerMicroTesla.x, 2);
    line.field("my", data_.imu.magnetometerMicroTesla.y, 2);
    line.field("mz", data_.imu.magnetometerMicroTesla.z, 2);
  }
  LOG_D(Imu, "quat") {
    line.field("qi", data_.imu.orientation.i, 5);
    line.field("qj", data_.imu.orientation.j, 5);
    line.field("qk", data_.imu.orientation.k, 5);
    line.field("qr", data_.imu.orientation.real, 5);
    const uint32_t updated[4] = {
      data_.imu.linearAccelerationUpdatedMs,
      data_.imu.gyroscopeUpdatedMs,
      data_.imu.magnetometerUpdatedMs,
      data_.imu.orientationUpdatedMs,
    };
    line.fieldList("upd", updated, 4);
    line.fieldList("events", imu_.eventCounts(), 4);
  }
  LOG_D(Gps, "values") {
    line.fieldFixed("lat", data_.gps.latitudeE7, 7);
    line.fieldFixed("lon", data_.gps.longitudeE7, 7);
    line.field("altmm", data_.gps.altitudeMSLmm);
    line.field("upd", data_.gps.updatedMs);
  }
  LOG_D(Soc, "values") {
    line.field("pct", data_.stateOfCharge.cellPercentage, 2);
    line.field("v", data_.stateOfCharge.cellVoltage, 3);
    line.field("raw", gauge_.rawPercent(), 2);
    line.field("upd", data_.stateOfCharge.updatedMs);
  }
  LOG_D(Env, "values") {
    line.field("temp", data_.environmental.temperatureC, 2);
    line.field("phpa", data_.environmental.pressurePa / 100.0f, 2);
    line.field("rh", data_.environmental.humidityPercent, 2);
    line.field("altm", data_.environmental.altitudeM, 2);
    line.field("upd", data_.environmental.updatedMs);
    if (data_.sun.valid) {
      line.field("suntopmv", static_cast<unsigned int>(data_.sun.topMv));
      line.field("sunbotmv", static_cast<unsigned int>(data_.sun.bottomMv));
    }
  }
}

} // namespace ChipSatApp
