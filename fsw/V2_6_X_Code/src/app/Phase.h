#pragma once

#include <stdint.h>
#include "../config.h"
#include "../devices/SensorData.h"

namespace ChipSatApp
{

// Where the sat is in its flight, on the ground or in the air. Along with boot-air it sets the
// transmit and log rates (one of each per phase in the settings block) and the IMU's rate. What
// decides each change, and why, is in docs/phases.md
//
// Same values as the old Waiting (0) and Rising (1) so old records still read. An old 3 (Landed) is
// the ground, an old 2 (Falling, never entered) the air
enum class Phase : uint8_t
{
  Ground = 0,
  Air = 1,
};

// After a reset the log and the transmit gap start as the air's so a reset mid-flight still keeps
// the fall (the log decided 2026-10-22, the radio 2026-11-16), the phase on the ground. Boot-air ends
// at rest once the air minimum is up, in the air, at kBootAirMaxMs, or on park()
constexpr Phase kPhaseAtBoot = Phase::Ground;
constexpr bool kLogAirAtBoot = true;

enum class AltitudeSource : uint8_t
{
  None = 0,
  Barometer = 1,
  Gps = 2,
};

class FlightPhase
{
public:
  // A fresh barometer reading. altitudeM is the sensor's own pressure altitude; only differences
  // are used, so the sea level it assumes does not matter
  void envSample(uint32_t nowMs, float altitudeM);

  // A fresh GPS altitude, from a trusted 3D fix only: before the fix the receiver says 0. One whose
  // vertical accuracy estimate is over kGpsAltitudeVaccMm is not taken
  void gpsSample(uint32_t nowMs, float altitudeM, uint32_t vAccMm);

  // A fresh IMU reading: the magnitude of the linear acceleration and of the rotation rate, and of
  // the acceleration the sensor feels, gravity included (about 9.8 at rest, near 0 falling free),
  // and the orientation. NAN and all zeros for the last two when the orientation isn't known
  void imuSample(uint32_t nowMs, float accelMps2, float gyroRadPerSec, float feltMps2,
                 const ChipSatSensors::Quaternionf &orientation);

  // Called when the IMU's data is older than the controller trusts, every loop until it is back
  void imuLost(uint32_t nowMs);

  // Asleep after landing the controller found the board moved: gravity turned since it fell asleep
  // (kWhyTilted) or the IMU's stability detector (kWhyMoved). As a moving reading at 1 Hz, 20 Hz and
  // the quiet timers from now
  void movedAsleep(uint32_t nowMs, uint8_t why);
  // On the ground and landed, with boot-air over at once, air minimum or not: CHIPSAT_BENCH_PARKED, and a
  // board parked on a low battery. The phase itself is left as it is
  void park();

  // No landing rule ends the air sooner than this after going up, nor boot-air sooner than this
  // after a start. The settings' air minimum, kAirMinMs until set
  void setAirMinMs(uint32_t ms) { airMinMs_ = ms; }

  Phase phase() const { return phase_; }

  // True once after each change of phase, so the controller can act on it (transmit at once)
  bool changed();

  bool logsAir() const { return phase_ == Phase::Air || bootAir_; }   // what the flash log and transmit gap follow
  bool logChanged();   // true once after each change

  // 20 Hz: boot-air, the air, and the ground once something moved. 1 Hz otherwise
  bool imuFast() const { return bootAir_ || phase_ == Phase::Air || waking_; }

  // On the ground and at rest by a landing's rules (landing()): after a spell in the air this boot,
  // or on the pad, never flown since boot-air ended (event reason kWhyPad). Boot-air ending is not
  // one by itself. Only going to the air clears it, so it holds through the parked state
  bool landed() const { return landed_; }

  // What took it to the air last, the reason and part its kPhaseToAir event had
  uint8_t airWhy() const { return airWhy_; }
  uint8_t airPart() const { return airPart_; }

  // Which altitude the log line and the parked watch read, as of the last sample: the barometer
  // first, else GPS. The phase judges each live one on its own
  AltitudeSource altitudeSource() const { return source_; }

  // The vertical rate over the last second on the deciding source, m/s, up positive. 0 without one
  float verticalRateMps() const;

  // Height above the ground baseline on the deciding source, m. 0 without one
  float aboveGroundM() const;

private:
  // One altitude source: its history for the rate, the ground it climbs from and the height it lost,
  // each judged on its own (the user, 2026-12-05)
  struct Track
  {
    static constexpr uint8_t kHistory = 8;
    static constexpr uint8_t kSmoothOf = 4;   // the newest readings each kept value is taken from
    static constexpr uint32_t kSlots = ChipSatConfig::kDescentGpsWindowMs / ChipSatConfig::kDescentSlotMs + 1;
    static_assert(ChipSatConfig::kDescentWindowMs <= ChipSatConfig::kDescentGpsWindowMs &&
                  ChipSatConfig::kFallingWindowMs <= ChipSatConfig::kDescentGpsWindowMs &&
                  ChipSatConfig::kFallingGpsWindowMs <= ChipSatConfig::kDescentGpsWindowMs, "kSlots holds the longest window");
    float histM[kHistory] = {};
    uint32_t histMs[kHistory] = {};
    uint8_t count = 0;
    uint8_t next = 0;
    float altM = 0.0f;
    float rateMps = 0.0f;
    float baselineM = 0.0f;
    bool have = false;
    uint32_t lastMs = 0;
    float riseGainM = 0.0f;   // how far above the baseline is the air, on this source
    float flatM = 0.0f;       // how far each second's lowest and highest may spread and still be flat
    float descentM = 0.0f;    // lost this far within descentWindowMs is the air
    uint32_t descentWindowMs = 0;
    float fallingM = 0.0f;    // and this far within fallingWindowMs holds it there
    uint32_t fallingWindowMs = 0;
    bool falling = false;     // on the last judge, for the event when it starts

    // By time, the highest kept in each kDescentSlotMs of the longest window, NAN for none, and the
    // newest kept. One is kept per reading from the kSmoothOf-th after a gap on
    float keptM[kSlots] = {};
    uint32_t keptSlot = UINT32_MAX;
    float smoothM = 0.0f;
    uint8_t sinceGap = 0;

    // The second filling now, and the span of whole seconds before it that stayed flat
    uint32_t binIndex = UINT32_MAX;
    float binLowM = 0.0f;
    float binHighM = 0.0f;
    float lowM = 0.0f;   // the last whole second's lowest
    bool flat = false;
    uint32_t flatSinceMs = 0;
    uint32_t flatToMs = 0;
    float lowMinM = 0.0f;
    float lowMaxM = 0.0f;
    float highMinM = 0.0f;
    float highMaxM = 0.0f;

    bool live(uint32_t nowMs) const;
    void closeBin();
    void keep(uint32_t nowMs);
    float lostM(uint32_t nowMs, uint32_t windowMs, uint32_t *lowSinceMs = nullptr) const;
    bool flatFor(uint32_t nowMs, uint32_t spanMs) const { return live(nowMs) && flat && flatToMs - flatSinceMs >= spanMs; }
  };

  void sample(Track &t, uint32_t nowMs, float altitudeM);
  Track *deciding(uint32_t nowMs);
  void judge(uint32_t nowMs);
  void enter(Phase next, uint32_t nowMs, uint8_t why, uint8_t part);   // ChipSatLog codes for the event
  uint8_t partOf(const Track &t) const;
  bool flat(uint32_t nowMs) const;    // every live source flat by its own rule
  uint8_t landing(uint32_t nowMs);   // the kWhy code, 0 still in the air
  bool turned(uint32_t nowMs, const ChipSatSensors::Quaternionf &q);
  void clearSlot(uint32_t slot);
  void settle();

  Phase phase_ = kPhaseAtBoot;
  bool changed_ = false;
  bool bootAir_ = kLogAirAtBoot;
  bool logChanged_ = false;
  bool waking_ = false;
  bool landed_ = false;
  uint8_t airWhy_ = 0;
  uint8_t airPart_ = 0;
  uint32_t airMinMs_ = ChipSatConfig::kAirMinMs;
  uint32_t airSinceMs_ = 0;   // when it last went to the air, for airMinMs_
  AltitudeSource source_ = AltitudeSource::None;

  Track baro_;
  Track gps_;
  bool altitudeSeen_ = false;   // a source was live at some point of this air, or of the ground before a pad landing

  // The last kMotionWindowMs of IMU readings by time, a bit for each slot whose reading moved. The
  // slots a gap skips are empty, so a slow feed can't stretch the window
  static constexpr uint32_t kMotionSlots = ChipSatConfig::kMotionWindowMs / ChipSatConfig::kMotionSlotMs;
  uint8_t moved_[(kMotionSlots + 7) / 8] = {};
  uint32_t lastSlot_ = 0;
  uint16_t movedCount_ = 0;

  bool imuValid_ = false;   // readings coming. The window is kept through a gap but only counts while they are
  uint32_t stillSinceMs_ = 0;   // the last moving reading or take-off, or where a fall came down to (lostM). No reading is quiet

  // the tumble: from its first reading over kTumbleRadPerSec to its last. A free fall: every reading
  // under kFreeFallMps2 since
  uint32_t spinSinceMs_ = 0;
  uint32_t spinLastMs_ = 0;
  bool weightless_ = false;
  uint32_t weightlessSinceMs_ = 0;
  uint32_t weightlessLastMs_ = 0;

  // the orientation at the first reading of each of the last few seconds, by second
  static constexpr uint32_t kTurnSlots = ChipSatConfig::kTurnSpanMs / 1000 + 2;
  ChipSatSensors::Quaternionf turn_[kTurnSlots];
  uint32_t turnSecond_[kTurnSlots] = {};
};

} // namespace ChipSatApp
