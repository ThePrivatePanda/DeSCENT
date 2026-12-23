#include "Settings.h"

#include "config.h"
#include "app/Telemetry.h"

using ChipSatTelemetry::calculateCRC16;
using namespace ChipSatConfig;
using namespace ChipSatDevices::LrFhss;

namespace ChipSatSettings
{

namespace
{

// The block itself, in the image. const so it sits in flash with the code, volatile so the compiler
// reads it rather than folding in the values it can see here - without that, patching the bytes
// would change nothing, because every use would already have been replaced by the initialiser.
//
// Built by a constexpr function so the CRC is computed over exactly these bytes while compiling.
// A freshly built image therefore holds a VALID block saying setBy = build: the values the firmware
// is really using, signed by a CRC that checks out. That matters on the ground - a bad CRC then means
// the block was damaged, and never means "nobody wrote it yet", so those two can be told apart
struct BlockBytes
{
  uint8_t b[kBlockBytes];
};

constexpr void put32(uint8_t* at, uint32_t v)
{
  at[0] = v & 0xFF;
  at[1] = (v >> 8) & 0xFF;
  at[2] = (v >> 16) & 0xFF;
  at[3] = (v >> 24) & 0xFF;
}

constexpr uint32_t get32(const uint8_t* at)
{
  return static_cast<uint32_t>(at[0]) | static_cast<uint32_t>(at[1]) << 8 |
         static_cast<uint32_t>(at[2]) << 16 | static_cast<uint32_t>(at[3]) << 24;
}

// What a fresh image carries in one slot. A log rate is flat, its bands the fixed gap, so it is the
// same with the table on or off
constexpr Rate defaultRate(uint32_t fixedMs, bool fromSoc, bool flat)
{
  Rate out = {};
  out.fixedMs = fixedMs;
  out.fromSoc = fromSoc;
  for (size_t i = 0; i < kSocBands - 1; i++) {
    out.socPercent[i] = kSocPercentDefault[i];
  }
  for (size_t i = 0; i < kSocBands; i++) {
    out.socIntervalMs[i] = flat ? fixedMs : kSocIntervalMsDefault[i];
  }
  return out;
}

constexpr Rate defaultTransmit(size_t phase)
{
  return defaultRate(kTransmitFixedMsDefault[phase], kRateFromSocDefault[phase], false);
}

constexpr Rate defaultLog(size_t phase)
{
  return defaultRate(kLogFixedMsDefault[phase], kRateFromSocDefault[phase], true);
}

constexpr void putRate(uint8_t* r, const Rate& rate)
{
  put32(r + kRateFixed, rate.fixedMs);
  r[kRateFromSoc] = rate.fromSoc ? 1 : 0;
  for (size_t i = 0; i < kSocBands - 1; i++) {
    r[kRatePercent + i] = rate.socPercent[i];
  }
  for (size_t i = 0; i < kSocBands; i++) {
    put32(r + kRateInterval + 4 * i, rate.socIntervalMs[i]);
  }
}

constexpr BlockBytes buildBlock()
{
  BlockBytes out = {};
  for (size_t i = 0; i < sizeof kMagic; i++) {
    out.b[i] = kMagic[i];
  }
  out.b[kOffLayout] = kLayoutVersion;
  out.b[kOffCsid] = CHIPSAT_ID;
  out.b[kOffModule] = CHIPSAT_RADIO_MODULE == CHIPSAT_RADIO_MODULE_HP ? kModuleHp : kModuleLe;
  out.b[kOffSf] = CHIPSAT_SPREADING_FACTOR;
  out.b[kOffDbm] = static_cast<uint8_t>(CHIPSAT_TARGET_DBM);
  out.b[kOffSetBy] = kSetByBuild;
  for (size_t p = 0; p < kPhases; p++) {
    putRate(out.b + kOffRates + kRateBytes * p, defaultTransmit(p));
    putRate(out.b + kOffRates + kRateBytes * (kPhases + p), defaultLog(p));
  }
  // the parked fields, the times and the slots stay 0, the defaults, so a ground app that wants a LoRa
  // image's 138 to 157 clear can still write it
#if CHIPSAT_DOWNLINK == CHIPSAT_DOWNLINK_LRFHSS
  const Format fhss = presetFormat(CHIPSAT_FHSS_PRESET, CHIPSAT_ID);
  out.b[kOffFhss] = static_cast<uint8_t>(static_cast<uint8_t>(fhss.codingRate) | (fhss.headers - 1) << 2 |
                                         (fhss.narrowGrid ? kFhssNarrowGrid : 0) | (fhss.rotatingHopId ? kFhssRotates : 0) |
                                         (fhss.deviceOffset ? kFhssOffset : 0));
  out.b[kOffFhssBandwidth] = static_cast<uint8_t>(fhss.bandwidth | fhss.hopId >> 8 << 4);
  out.b[kOffFhssHopId] = fhss.hopId & 0xFF;
#endif
  const uint16_t crc = calculateCRC16(out.b, kOffCrc);
  out.b[kOffCrc] = crc & 0xFF;
  out.b[kOffCrc + 1] = (crc >> 8) & 0xFF;
  return out;
}

const volatile BlockBytes storedBlock = buildBlock();

Settings compiledDefaults()
{
  Settings out;
  out.csid = kChipSatId;
#if CHIPSAT_RADIO_MODULE == CHIPSAT_RADIO_MODULE_HP
  out.module = kModuleHp;
#else
  out.module = kModuleLe;
#endif
  out.spreadingFactor = kRadioSpreadingFactor;
  out.targetDbm = kRadioTargetDbm;
  out.setBy = kSetByBuild;
  for (size_t p = 0; p < kPhases; p++) {
    out.transmit[p] = defaultTransmit(p);
    out.log[p] = defaultLog(p);
  }
  out.parkedWakeMs = 0;
  out.parkedFixEvery = 0;
  out.airMinS = 0;
  out.fixFirstS = 0;
  out.fixMoreS = 0;
  out.parkedFixS = 0;
#if CHIPSAT_DOWNLINK == CHIPSAT_DOWNLINK_LRFHSS
  out.fhss = presetFormat(CHIPSAT_FHSS_PRESET, CHIPSAT_ID);
  out.slotBoards = 0;
  out.slotPeriodMs = 0;
#endif
  return out;
}

Settings active_ = compiledDefaults();
Source source_ = Source::kDefaults;
const char* reject_ = nullptr;

}  // namespace

static bool logGapTooFast(uint32_t ms)
{
  return ms != 0 && ms < kLogMinMs;
}

bool usable(const Settings& settings, const char** whyNot)
{
  // 0 reads as a board that exists, so it is not allowed even though 255 is - 255 is the value that
  // says nobody configured this, and a board reporting 255 is a board you can go and fix
  if (settings.csid == 0) {
    *whyNot = "board id 0";
    return false;
  }
  if (settings.module != kModuleLe && settings.module != kModuleHp) {
    *whyNot = "radio module is neither LE nor HP";
    return false;
  }
  if (settings.spreadingFactor < 5 || settings.spreadingFactor > 12) {
    *whyNot = "spreading factor outside 5 to 12";
    return false;
  }
  // Each module has rows for its own powers and nothing else. Asking an LE module for 20 dBm used to
  // fail the build; now it has to fail here instead, because the value arrives after the build
  const bool ok = settings.module == kModuleHp
    ? (settings.targetDbm == 14 || settings.targetDbm == 17 ||
       settings.targetDbm == 20 || settings.targetDbm == 22)
    : (settings.targetDbm == 10 || settings.targetDbm == 14 || settings.targetDbm == 15);
  if (!ok) {
    *whyNot = settings.module == kModuleHp ? "HP takes 14, 17, 20 or 22 dBm"
                                           : "LE takes 10, 14 or 15 dBm";
    return false;
  }
  // Each table is read top down and the first threshold the charge reaches wins, so the thresholds
  // have to fall. 0 and 100 are refused because a band nothing can reach is a number somebody got
  // wrong. Checked whether or not the slot follows the battery, so a table that is off is still one
  // that could be switched on
  const Rate* const rates[kRateSlots] = {&settings.transmit[0], &settings.transmit[1], &settings.log[0], &settings.log[1]};
  for (const Rate* rate : rates) {
    for (size_t i = 0; i < kSocBands - 1; i++) {
      if (rate->socPercent[i] < 1 || rate->socPercent[i] > 99) {
        *whyNot = "a battery threshold outside 1 to 99 percent";
        return false;
      }
      if (i > 0 && rate->socPercent[i] >= rate->socPercent[i - 1]) {
        *whyNot = "battery thresholds that do not fall from one band to the next";
        return false;
      }
    }
  }
  // The flash log cannot take a record faster than the sensors make one: 0 is a record per IMU
  // reading, and anything between that and the floor is a number somebody got wrong. Every value,
  // because a band that is off today gets switched on by a flag
  for (size_t p = 0; p < kPhases; p++) {
    bool tooFast = logGapTooFast(settings.log[p].fixedMs);
    for (size_t i = 0; i < kSocBands; i++) {
      tooFast = tooFast || logGapTooFast(settings.log[p].socIntervalMs[i]);
    }
    if (tooFast) {
      *whyNot = "a flash log gap of 1 to 19 ms: 0 is every reading";
      return false;
    }
  }
  if (settings.parkedWakeMs != 0 && (settings.parkedWakeMs < kParkedWakeMinMs || settings.parkedWakeMs > kParkedWakeMaxMs)) {
    *whyNot = "a parked wake interval outside 5 s to 1 h";
    return false;
  }
  if (settings.parkedFixEvery > kParkedFixEveryMax) {
    *whyNot = "a GPS search every 1 to 1000 parked wakes";
    return false;
  }
  if (settings.airMinS > kAirMinMaxS) {
    *whyNot = "an air minimum over 1 h";
    return false;
  }
  if (settings.fixFirstS > kFixWindowMaxS || settings.fixMoreS > kFixWindowMaxS) {
    *whyNot = "a landed fix window over 1 h";
    return false;
  }
  if (settings.parkedFixS > kParkedFixMaxS) {
    *whyNot = "a parked GPS search over 30 min";
    return false;
  }
#if CHIPSAT_DOWNLINK == CHIPSAT_DOWNLINK_LRFHSS
  const Format& fhss = settings.fhss;
  if (fhss.bandwidth >= kBandwidths) {
    *whyNot = "an LR-FHSS bandwidth over 9";
    return false;
  }
  if (!hasHops(fhss.bandwidth, fhss.narrowGrid)) {
    *whyNot = "a 25.4 kHz grid under 722.7 kHz of bandwidth";
    return false;
  }
  if (fhss.hopId >= (fhss.rotatingHopId ? 1 : hopIds(fhss.bandwidth, fhss.narrowGrid))) {
    *whyNot = fhss.rotatingHopId ? "a fixed hop ID with a rotating one" : "a hop ID this grid and bandwidth don't have";
    return false;
  }
  const uint32_t onAirMs = airtimeUs(packetConfig(fhss, settings.csid, 0), sizeof(ChipSatTelemetry::TelemetryPacket)) / 1000;
  if (slotPeriodMs(settings) < onAirMs + kSlotMarginMs) {
    *whyNot = "a slot period shorter than a packet";
    return false;
  }
#endif
  *whyNot = nullptr;
  return true;
}

// FlightController takes the jitter off the interval with nothing to stop it going under 0
static_assert(kParkedWakeMinMs > kLandedJitterMs && kParkedWakeMsDefault > kLandedJitterMs, "parked wake interval under the jitter");
static_assert(kFixFirstMs > kFixAfterLandingMs, "CHIPSAT_FIX_FIRST_S ends the search before a fix counts");

uint32_t parkedWakeMs(const Settings& settings)
{
  return settings.parkedWakeMs != 0 ? settings.parkedWakeMs : kParkedWakeMsDefault;
}

uint16_t parkedFixEvery(const Settings& settings)
{
  return settings.parkedFixEvery != 0 ? settings.parkedFixEvery : kParkedFixEveryDefault;
}

static uint32_t secondsOr(uint16_t s, uint32_t defaultMs)
{
  return s != 0 ? s * 1000UL : defaultMs;
}

uint32_t airMinMs(const Settings& settings)
{
  return secondsOr(settings.airMinS, kAirMinMs);
}

uint32_t fixFirstMs(const Settings& settings)
{
  // A second past where fixes start to count, for the one NAV-PVT a second
  constexpr uint32_t leastMs = kFixAfterLandingMs + 1000;
  const uint32_t ms = secondsOr(settings.fixFirstS, kFixFirstMs);
  return ms < leastMs ? leastMs : ms;
}

uint32_t fixMoreMs(const Settings& settings)
{
  return secondsOr(settings.fixMoreS, kFixMoreMs);
}

uint32_t parkedFixMs(const Settings& settings)
{
  return secondsOr(settings.parkedFixS, kParkedFixMs);
}

#if CHIPSAT_DOWNLINK == CHIPSAT_DOWNLINK_LRFHSS
uint8_t slotBoards(const Settings& settings)
{
  return settings.slotBoards != 0 ? settings.slotBoards : kSlotBoardsDefault;
}

uint32_t slotPeriodMs(const Settings& settings)
{
  return settings.slotPeriodMs != 0 ? settings.slotPeriodMs : kSlotPeriodMsDefault;
}
#endif

static uint16_t get16(const uint8_t* at)
{
  return static_cast<uint16_t>(at[0] | at[1] << 8);
}

Parse parse(const uint8_t block[kBlockBytes], Settings* out, const char** whyNot)
{
  *whyNot = nullptr;
  const uint16_t want = static_cast<uint16_t>(block[kOffCrc]) |
                        static_cast<uint16_t>(block[kOffCrc + 1]) << 8;
  if (calculateCRC16(block, kOffCrc) != want) {
    // The build signs the block, so a CRC that does not check out is damage, not an empty slot
    *whyNot = "the settings block is damaged";
    return Parse::kDamaged;
  }
  if (block[kOffLayout] != kLayoutVersion) {
    *whyNot = "the block is a layout this firmware does not know";
    return Parse::kRejected;
  }
  Settings wanted;
  wanted.csid = block[kOffCsid];
  wanted.module = block[kOffModule];
  wanted.spreadingFactor = block[kOffSf];
  wanted.targetDbm = static_cast<int8_t>(block[kOffDbm]);
  wanted.setBy = block[kOffSetBy];
  for (size_t slot = 0; slot < kRateSlots; slot++) {
    const uint8_t* r = block + kOffRates + kRateBytes * slot;
    Rate& rate = slot < kPhases ? wanted.transmit[slot] : wanted.log[slot - kPhases];
    rate.fixedMs = get32(r + kRateFixed);
    if (r[kRateFromSoc] > 1) {
      *whyNot = "a battery flag that is neither 0 nor 1";
      return Parse::kRejected;
    }
    rate.fromSoc = r[kRateFromSoc] == 1;
    for (size_t i = 0; i < kSocBands - 1; i++) {
      rate.socPercent[i] = r[kRatePercent + i];
    }
    for (size_t i = 0; i < kSocBands; i++) {
      rate.socIntervalMs[i] = get32(r + kRateInterval + 4 * i);
    }
  }
  wanted.parkedWakeMs = get32(block + kOffParkedWake);
  wanted.parkedFixEvery = get16(block + kOffParkedFix);
  wanted.airMinS = get16(block + kOffAirMin);
  wanted.fixFirstS = get16(block + kOffFixFirst);
  wanted.fixMoreS = get16(block + kOffFixMore);
  wanted.parkedFixS = get16(block + kOffParkedFixTime);
#if CHIPSAT_DOWNLINK == CHIPSAT_DOWNLINK_LRFHSS
  const uint8_t fhss = block[kOffFhss];
  const uint8_t bandwidth = block[kOffFhssBandwidth];
  if ((fhss & 0x80) != 0 || (bandwidth & 0xE0) != 0) {
    *whyNot = "LR-FHSS bits this firmware does not know";
    return Parse::kRejected;
  }
  wanted.fhss.codingRate = static_cast<CodingRate>(fhss & 0x03);
  wanted.fhss.headers = static_cast<uint8_t>((fhss >> 2 & 0x03) + 1);
  wanted.fhss.narrowGrid = (fhss & kFhssNarrowGrid) != 0;
  wanted.fhss.rotatingHopId = (fhss & kFhssRotates) != 0;
  wanted.fhss.deviceOffset = (fhss & kFhssOffset) != 0;
  wanted.fhss.bandwidth = bandwidth & 0x0F;
  wanted.fhss.hopId = static_cast<uint16_t>((bandwidth & 0x10) << 4 | block[kOffFhssHopId]);
  wanted.slotBoards = block[kOffSlotBoards];
  wanted.slotPeriodMs = get16(block + kOffSlotPeriod);
#endif

  if (!usable(wanted, whyNot)) {
    return Parse::kRejected;
  }

  *out = wanted;
  return Parse::kGood;
}

void begin()
{
  uint8_t block[kBlockBytes];
  for (size_t i = 0; i < kBlockBytes; i++) {
    block[i] = storedBlock.b[i];
  }

  Settings wanted;
  const char* whyNot = nullptr;
  if (parse(block, &wanted, &whyNot) == Parse::kGood) {
    active_ = wanted;
    source_ = Source::kBlock;
    reject_ = nullptr;
    return;
  }
  // Anything short of a good block leaves the compiled values standing and says why, because with a
  // build-signed block there is no longer an innocent reason for one to be unreadable
  reject_ = whyNot;
}

const Settings& active()
{
  return active_;
}

Source source()
{
  return source_;
}

const char* rejectReason()
{
  return reject_;
}

}  // namespace ChipSatSettings
