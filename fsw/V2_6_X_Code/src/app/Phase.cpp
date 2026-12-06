#include "Phase.h"
#include <math.h>
#include "../config.h"
#include "../log/SystemEvent.h"

namespace ChipSatApp
{

using namespace ChipSatConfig;
using namespace ChipSatLog;

bool FlightPhase::Track::live(uint32_t nowMs) const
{
  return have && nowMs - lastMs <= kAltitudeStaleMs;
}

// The span goes on while every whole second's lowest stays within flatM of the others' lowest, and
// its highest of their highest. Broken, it starts again from this second
void FlightPhase::Track::closeBin()
{
  lowM = binLowM;
  if (flat) {
    lowMinM = fminf(lowMinM, binLowM);
    lowMaxM = fmaxf(lowMaxM, binLowM);
    highMinM = fminf(highMinM, binHighM);
    highMaxM = fmaxf(highMaxM, binHighM);
    flat = lowMaxM - lowMinM <= flatM && highMaxM - highMinM <= flatM;
  }
  if (!flat) {
    flat = true;
    flatSinceMs = binIndex * 1000;
    lowMinM = lowMaxM = binLowM;
    highMinM = highMaxM = binHighM;
  }
  flatToMs = (binIndex + 1) * 1000;
}

// What a window measures is the second highest of the newest kSmoothOf readings, not the readings
// themselves: one reading off either way, as board 17's jumped 34 m up or 40 m down once a second on
// 2026-11-08, or every other one lifted by a transmit, moves it no further than its neighbour. It
// lags a falling altitude by two readings, 400 ms on the barometer. Slots a gap skipped are emptied,
// so a window only ever holds readings from its own time
void FlightPhase::Track::keep(uint32_t nowMs)
{
  float highM = -INFINITY;
  smoothM = -INFINITY;
  for (uint8_t i = 1; i <= kSmoothOf; i++) {
    const float m = histM[(next + kHistory - i) % kHistory];
    if (m > highM) {
      smoothM = highM;
      highM = m;
    } else if (m > smoothM) {
      smoothM = m;
    }
  }
  const uint32_t slot = nowMs / kDescentSlotMs;
  if (keptSlot == UINT32_MAX || slot - keptSlot >= kSlots) {
    for (float &m : keptM) {
      m = NAN;
    }
  } else {
    for (uint32_t s = keptSlot + 1; s <= slot; s++) {
      keptM[s % kSlots] = NAN;
    }
  }
  keptSlot = slot;
  keptM[slot % kSlots] = fmaxf(keptM[slot % kSlots], smoothM);
}

// Height lost within windowMs: from the highest kept in it down to the newest, wherever in the window
// the fall happened, so readings missing in between don't matter. lowSinceMs is when it came within
// flatM of the newest: a fall that has stopped stays in the window up to windowMs, and must not hold
// the quiet timers off that long
float FlightPhase::Track::lostM(uint32_t nowMs, uint32_t windowMs, uint32_t *lowSinceMs) const
{
  const uint32_t now = nowMs / kDescentSlotMs;
  const uint32_t span = windowMs / kDescentSlotMs;
  if (!live(nowMs) || keptSlot == UINT32_MAX || now - keptSlot > span) {
    return 0.0f;
  }
  float highM = smoothM;
  bool low = true;
  for (uint32_t back = 0; back <= span - (now - keptSlot) && back <= keptSlot; back++) {
    const float m = keptM[(keptSlot - back) % kSlots];
    if (low && m > smoothM + flatM) {
      low = false;
      if (lowSinceMs != nullptr) {
        *lowSinceMs = back == 0 ? nowMs : (keptSlot - back + 1) * kDescentSlotMs;
      }
    }
    highM = fmaxf(highM, m);
  }
  return highM - smoothM;
}

void FlightPhase::envSample(uint32_t nowMs, float altitudeM)
{
  if (!isfinite(altitudeM)) {
    return;
  }
  baro_.riseGainM = kRiseGainM;
  baro_.flatM = kFlatAltitudeM;
  baro_.descentM = kDescentM;
  baro_.descentWindowMs = kDescentWindowMs;
  baro_.fallingM = kFallingM;
  baro_.fallingWindowMs = kFallingWindowMs;
  sample(baro_, nowMs, altitudeM);
}

void FlightPhase::gpsSample(uint32_t nowMs, float altitudeM, uint32_t vAccMm)
{
  if (!isfinite(altitudeM) || vAccMm > kGpsAltitudeVaccMm) {
    return;
  }
  gps_.riseGainM = kRiseGainGpsM;
  gps_.flatM = kFlatAltitudeGpsM;
  gps_.descentM = kDescentGpsM;
  gps_.descentWindowMs = kDescentGpsWindowMs;
  gps_.fallingM = kFallingGpsM;
  gps_.fallingWindowMs = kFallingGpsWindowMs;
  sample(gps_, nowMs, altitudeM);
}

// Every source keeps its own baseline whether or not it is the one deciding, so the one that takes
// over when the other dies is not starting from the air
void FlightPhase::sample(Track &t, uint32_t nowMs, float altitudeM)
{
  if (!t.have || nowMs - t.lastMs > kAltitudeStaleMs) {
    t.flat = false;   // back after a gap, so the flat starts again
    t.binIndex = UINT32_MAX;
    t.lowM = altitudeM;
    t.sinceGap = 0;
  }
  const uint32_t bin = nowMs / 1000;
  if (bin != t.binIndex) {
    if (t.binIndex != UINT32_MAX) {
      t.closeBin();
    }
    t.binIndex = bin;
    t.binLowM = altitudeM;
    t.binHighM = altitudeM;
  } else {
    t.binLowM = fminf(t.binLowM, altitudeM);
    t.binHighM = fmaxf(t.binHighM, altitudeM);
  }

  t.altM = altitudeM;
  t.lastMs = nowMs;
  t.histM[t.next] = altitudeM;
  t.histMs[t.next] = nowMs;
  t.next = static_cast<uint8_t>((t.next + 1) % Track::kHistory);
  if (t.count < Track::kHistory) {
    t.count++;
  }
  if (t.sinceGap < Track::kSmoothOf) {
    t.sinceGap++;
  }
  if (t.sinceGap == Track::kSmoothOf) {
    t.keep(nowMs);
  }

  // the rate against the oldest reading at least kPhaseRateWindowMs back, so one noisy reading
  // moves it little. 1.6 s of history on the barometer, 8 s on GPS
  t.rateMps = 0.0f;
  for (uint8_t i = 0; i < t.count; i++) {
    const uint8_t at = static_cast<uint8_t>((t.next + Track::kHistory - 1 - i) % Track::kHistory);
    const uint32_t ageMs = nowMs - t.histMs[at];
    if (ageMs >= kPhaseRateWindowMs) {
      t.rateMps = (altitudeM - t.histM[at]) * 1000.0f / static_cast<float>(ageMs);
      break;
    }
  }

  if (!t.have) {
    t.baselineM = altitudeM;
    t.have = true;
  } else if (phase_ != Phase::Air && fabsf(t.rateMps) < kPhaseBaselineRateMps) {
    // the ground is wherever it has been sitting: weather and a walk to the drone move it, a climb
    // does not get the chance to
    t.baselineM += (altitudeM - t.baselineM) * kPhaseBaselineGain;
  }
  judge(nowMs);
}

void FlightPhase::imuSample(uint32_t nowMs, float accelMps2, float gyroRadPerSec, float feltMps2,
                            const ChipSatSensors::Quaternionf &orientation)
{
  if (!isfinite(accelMps2) || !isfinite(gyroRadPerSec)) {
    return;
  }
  imuValid_ = true;
  const bool moving = accelMps2 >= kQuietAccelMps2 || gyroRadPerSec >= kQuietGyroRadPerSec;
  if (moving || turned(nowMs, orientation)) {
    stillSinceMs_ = nowMs;
  }
  // At 1 Hz the readings are a second apart, so neither spell can form there
  if (gyroRadPerSec >= kTumbleRadPerSec) {
    if (nowMs - spinLastMs_ > kSpellGapMs) {
      spinSinceMs_ = nowMs;
    }
    spinLastMs_ = nowMs;
  }
  if (feltMps2 < kFreeFallMps2) {
    if (!weightless_ || nowMs - weightlessLastMs_ > kSpellGapMs) {
      weightlessSinceMs_ = nowMs;
    }
    weightless_ = true;
    weightlessLastMs_ = nowMs;
  } else {
    weightless_ = false;
  }
  // One moving reading at 1 Hz is 20 Hz: the start of a fall is the part that must not be lost, and
  // a knock costs at most kWakeQuietMs at 20 Hz
  if (moving && !imuFast()) {
    waking_ = true;
    noteSystem(kSourcePhase, kPhaseImuFast, kPartImu, kWhyMoving, 0, nowMs);
  }

  // Empty every slot since the last reading up to this one, which last held a reading a window ago.
  // Two readings in one slot: the newer counts
  const uint32_t slot = nowMs / kMotionSlotMs;
  const uint32_t skipped = slot - lastSlot_ < kMotionSlots ? slot - lastSlot_ : kMotionSlots;
  for (uint32_t i = 1; i <= skipped; i++) {
    clearSlot((lastSlot_ + i) % kMotionSlots);
  }
  const uint32_t at = slot % kMotionSlots;
  clearSlot(at);
  lastSlot_ = slot;
  if (moving) {
    moved_[at / 8] |= static_cast<uint8_t>(1U << (at % 8));
    movedCount_++;
  }
  judge(nowMs);
}

// Against the orientation kTurnSpanMs before, through the angle between the two: 2 acos |q1 . q2|.
// All zeros is no orientation at all
bool FlightPhase::turned(uint32_t nowMs, const ChipSatSensors::Quaternionf &q)
{
  if (q.i == 0.0f && q.j == 0.0f && q.k == 0.0f && q.real == 0.0f) {
    return false;
  }
  const uint32_t second = nowMs / 1000 + 1;   // 0 is an empty slot
  const uint32_t at = second % kTurnSlots;
  if (turnSecond_[at] != second) {
    turnSecond_[at] = second;
    turn_[at] = q;
  }
  const uint32_t then = second - kTurnSpanMs / 1000;
  const ChipSatSensors::Quaternionf &p = turn_[then % kTurnSlots];
  if (second <= kTurnSpanMs / 1000 || turnSecond_[then % kTurnSlots] != then) {
    return false;
  }
  const float dot = fabsf(p.i * q.i + p.j * q.j + p.k * q.k + p.real * q.real);
  return dot < cosf(0.5f * kTurnedRad);
}

void FlightPhase::clearSlot(uint32_t at)
{
  const uint8_t mask = static_cast<uint8_t>(1U << (at % 8));
  if (moved_[at / 8] & mask) {
    movedCount_--;
    moved_[at / 8] = static_cast<uint8_t>(moved_[at / 8] & ~mask);
  }
}

// The window is left as it is: a gap only leaves its slots empty
void FlightPhase::imuLost(uint32_t nowMs)
{
  imuValid_ = false;
  judge(nowMs);
}

void FlightPhase::park()
{
  bootAir_ = false;
  logChanged_ = true;
  landed_ = true;
}

void FlightPhase::movedAsleep(uint32_t nowMs, uint8_t why)
{
  stillSinceMs_ = nowMs;
  if (!imuFast()) {
    waking_ = true;
    noteSystem(kSourcePhase, kPhaseImuFast, kPartImu, why, 0, nowMs);
  }
}

bool FlightPhase::changed()
{
  const bool was = changed_;
  changed_ = false;
  return was;
}

bool FlightPhase::logChanged()
{
  const bool was = logChanged_;
  logChanged_ = false;
  return was;
}

float FlightPhase::verticalRateMps() const
{
  switch (source_) {
    case AltitudeSource::Barometer: return baro_.rateMps;
    case AltitudeSource::Gps: return gps_.rateMps;
    default: return 0.0f;
  }
}

float FlightPhase::aboveGroundM() const
{
  switch (source_) {
    case AltitudeSource::Barometer: return baro_.altM - baro_.baselineM;
    case AltitudeSource::Gps: return gps_.altM - gps_.baselineM;
    default: return 0.0f;
  }
}

// The barometer while it is live, else GPS, else nothing
FlightPhase::Track *FlightPhase::deciding(uint32_t nowMs)
{
  if (baro_.live(nowMs)) {
    source_ = AltitudeSource::Barometer;
    return &baro_;
  }
  if (gps_.live(nowMs)) {
    source_ = AltitudeSource::Gps;
    return &gps_;
  }
  source_ = AltitudeSource::None;
  return nullptr;
}

uint8_t FlightPhase::partOf(const Track &t) const
{
  return &t == &baro_ ? kPartEnv : kPartGps;
}

// No source live is flat too: the IMU's quiet decides alone then
bool FlightPhase::flat(uint32_t nowMs) const
{
  return (!baro_.live(nowMs) || baro_.flatFor(nowMs, kLandedMs)) && (!gps_.live(nowMs) || gps_.flatFor(nowMs, kLandedMs));
}

void FlightPhase::enter(Phase next, uint32_t nowMs, uint8_t why, uint8_t part)
{
  if (next == phase_) {
    return;
  }
  noteSystem(kSourcePhase, next == Phase::Air ? kPhaseToAir : kPhaseToGround, part, why, 0, nowMs);
  const bool logged = logsAir();
  phase_ = next;
  changed_ = true;
  bootAir_ = false;
  waking_ = false;
  landed_ = next == Phase::Ground;
  if (next == Phase::Air) {
    airWhy_ = why;
    airPart_ = part;
    airSinceMs_ = nowMs;
    altitudeSeen_ = false;
    stillSinceMs_ = nowMs;
  } else {
    settle();
  }
  logChanged_ = logChanged_ || logsAir() != logged;
}

// the ground is where it came to rest
void FlightPhase::settle()
{
  baro_.baselineM = baro_.altM;
  gps_.baselineM = gps_.altM;
}

void FlightPhase::judge(uint32_t nowMs)
{
  const Track *t = deciding(nowMs);
  // Each altitude is judged on its own, and either one is enough to go up or to stay up: GPS falling
  // with the barometer flat is still a fall (the user, 2026-12-05)
  Track *const sources[] = {&baro_, &gps_};
  for (Track *s : sources) {
    uint32_t lowSinceMs = 0;
    const bool falling = s->live(nowMs) && s->lostM(nowMs, s->fallingWindowMs, &lowSinceMs) >= s->fallingM;
    if (falling) {
      if (lowSinceMs > stillSinceMs_) {
        stillSinceMs_ = lowSinceMs;
      }
      if (!s->falling && phase_ == Phase::Air) {
        noteSystem(kSourcePhase, kPhaseDescent, partOf(*s), s == &baro_ ? kWhyBaroDescent : kWhyGpsDescent, 0, nowMs);
      }
    }
    s->falling = falling;
  }

  if (phase_ != Phase::Air) {
    // The air at the slightest hint (decided 2026-11-09). A fall needs no climb: the board may have
    // been on the ground since a hover or a missed take-off, and a drop shorter than kRiseGainM never
    // climbs back past the baseline. A climb needs nothing from the IMU: with transmit readings kept
    // out the barometer can be taken at its word, and a drone climbs smoothly with its IMU often
    // quiet (board 15's missed drop, 2026-11-08). It is judged on the last whole second's lowest.
    // Height lost is a fall the IMU missed
    uint8_t why = 0;
    uint8_t part = kPartImu;
    if (imuValid_ && spinLastMs_ - spinSinceMs_ >= kTumbleMs && nowMs - spinLastMs_ <= kSpellGapMs) {
      why = kWhyTumbling;
    } else if (imuValid_ && weightless_ && weightlessLastMs_ - weightlessSinceMs_ >= kFreeFallMs &&
               nowMs - weightlessLastMs_ <= kSpellGapMs) {
      why = kWhyFreeFall;
    } else if (imuValid_ && movedCount_ >= kHintMoving) {
      why = kWhyMotionHint;
    } else {
      for (Track *s : sources) {
        if (!s->live(nowMs)) {
          continue;
        }
        if (s->lowM - s->baselineM >= s->riseGainM) {
          why = kWhyClimb;
        } else if (s->lostM(nowMs, s->descentWindowMs) >= s->descentM) {
          why = kWhyDescent;
        }
        if (why != 0) {
          part = partOf(*s);
          break;
        }
      }
    }
    if (why != 0) {
      enter(Phase::Air, nowMs, why, part);
      return;
    }
    if (waking_ && nowMs - stillSinceMs_ >= kWakeQuietMs) {
      waking_ = false;
      noteSystem(kSourcePhase, kPhaseImuSlow, kPartImu, kWhyQuiet, 0, nowMs);
    }
    if (t != nullptr) {
      altitudeSeen_ = true;
    }
    // without this boot-air might never end and the chip would wrap over older flights
    if (bootAir_) {
      const bool rest = nowMs >= airMinMs_ && nowMs - stillSinceMs_ >= kLandedMs && flat(nowMs);
      // the cap never cuts a configured air minimum short
      if (rest || nowMs >= (airMinMs_ > kBootAirMaxMs ? airMinMs_ : kBootAirMaxMs)) {
        if (rest) {
          noteSystem(kSourcePhase, kPhaseBootAirEnd, kPartImu, kWhyQuiet, 0, nowMs);
        } else {
          noteSystem(kSourcePhase, kPhaseBootAirEnd, kPartNone, kWhyBootAirLimit, 0, nowMs);
        }
        bootAir_ = false;
        logChanged_ = true;
        settle();
      }
      return;
    }
    // A board mounted and waiting lands too, on the same rules, so it parks and saves its battery
    // (the user, 2026-11-30). A still one does so on the reading after boot-air ends at rest. The
    // phase doesn't change, so changed() stays quiet and no packet is made due
    if (!landed_) {
      const uint8_t why = landing(nowMs);
      if (why != 0) {
        noteSystem(kSourcePhase, kPhaseToGround, kPartImu, kWhyPad, why, nowMs);
        landed_ = true;
        settle();
      }
    }
    return;
  }

  if (t != nullptr) {
    altitudeSeen_ = true;
  }
  if (nowMs - airSinceMs_ < airMinMs_) {
    return;
  }
  const uint8_t why = landing(nowMs);
  if (why != 0) {
    enter(Phase::Ground, nowMs, why, kPartImu);
  }
}

// At any height: a drone's IMU is never quiet for long while it flies (decided 2026-11-16). Every live
// altitude flat as well lands it at kLandedMs, and kLandedImuMs lands it whatever the altitude does:
// on 2026-11-08 the barometer kept boards lying still from ever reading flat. With no altitude live
// all through the air, kGroundQuietMs quiet. An IMU with no readings is quiet, dead or in a gap
// (decided 2026-11-16): the altitude is only the backup. Either source falling holds the quiet off
// (judge). The pad landing is judged the same way
uint8_t FlightPhase::landing(uint32_t nowMs)
{
  const uint32_t quietMs = nowMs - stillSinceMs_;
  if (!altitudeSeen_) {
    return quietMs >= kGroundQuietMs ? kWhyQuietNoAlt : 0;
  }
  if (quietMs >= kLandedMs && flat(nowMs)) {
    return kWhyQuiet;
  }
  return quietMs >= kLandedImuMs ? kWhyQuietImu : 0;
}

} // namespace ChipSatApp
