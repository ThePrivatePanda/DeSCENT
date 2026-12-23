#pragma once

#include <stddef.h>
#include <stdint.h>
#include "config.h"
#include "devices/own/LrFhss.h"

// The things that differ between one board and the next: which board it is, which radio module is
// on it, the spreading factor and transmit power it should use, how often it transmits and logs,
// whether those follow the battery, how long it stays in the air and looks for a fix after landing,
// and how often and how long it looks for one once parked. They were compile-time constants, which meant a per-board image per
// board, and the dashboard has no compiler.
//
// So the image carries a 160-byte block at a fixed place, holding those values and a CRC. A tool
// patches the block in a copy of the image and flashes the whole image; the firmware reads the block
// at boot and uses it if the CRC is good, and falls back on the compiled defaults from config.h if
// it is absent, older than this firmware understands, or says something impossible.
//
// A freshly built image carries a VALID block holding the values it was compiled with and setBy =
// build. It is not an empty slot: it is a true statement about what this image does, signed by a CRC.
// That is what lets the ground tell two different things apart - a block that fails its CRC was
// damaged, and a board nobody has configured says so in a field instead of by an absence.
namespace ChipSatSettings
{

constexpr size_t kBlockBytes = 160;

// Bytes 2 to 11 spell CHIPSATCFG so a person can find the block with strings or a hex editor. The
// firmware never compares against this literal - it validates on the CRC - so the image holds
// exactly one copy and a tool scanning for it cannot match the comparison instead of the block
constexpr uint8_t kMagic[16] = {
  0x5A, 0xA5, 0x43, 0x48, 0x49, 0x50, 0x53, 0x41,
  0x54, 0x43, 0x46, 0x47, 0x5A, 0xA5, 0x7B, 0x3C };

// Layout 2 (2026-10) grew the block from 32 to 160 bytes: a transmit rate per flight phase, each
// with its own battery table. Layout 3 (2026-10-16) put the flash log gaps in what layout 2 kept
// reserved. Layout 4 (2026-10-31) makes the log a rate like transmit: ground and air transmit, then
// ground and air log, and the bytes that held the log gaps are reserved again. The parked wake
// interval and GPS search (2026-11-30) went into the first six of those without a new layout: a block
// written before reads 0 there, which is the compiled default. The air minimum and the landed and
// parked fix windows (2026-12-05) went into the next eight the same way. A reader has to take the
// layout byte first and only then knows where the CRC is: layout 1 had it at byte 30.
// An LR-FHSS image has layout 6 (2026-12-23), 4 with its own values from byte 152, and takes no other
#if CHIPSAT_DOWNLINK == CHIPSAT_DOWNLINK_LRFHSS
constexpr uint8_t kLayoutVersion = 6;
#else
constexpr uint8_t kLayoutVersion = 4;
#endif

constexpr size_t kPhases = 2;                 // ground, air, as in app/Phase.h
constexpr size_t kRateSlots = 2 * kPhases;    // ground transmit, air transmit, ground log, air log
constexpr size_t kSocBands = 5;    // one interval per state-of-charge band: four thresholds between

// byte offsets inside the block, after the magic
constexpr size_t kOffMagic       = 0;
constexpr size_t kOffLayout      = 16;
constexpr size_t kOffCsid        = 17;
constexpr size_t kOffModule      = 18;
constexpr size_t kOffSf          = 19;
constexpr size_t kOffDbm         = 20;
constexpr size_t kOffSetBy       = 21;
// Four rates, 29 bytes each: a fixed gap in ms (uint32), then whether the gap follows the battery
// instead (0/1), four thresholds in percent (falling, each 1 to 99) and five gaps in ms (uint32), one
// per band. This firmware uses the fixed gap only and ignores the battery bytes (app/Battery.h,
// 2026-12-05), which are still checked and kept so the layout stays 4. Each slot stands alone: the dashboard writes the same
// flag and thresholds to a phase's transmit and log slots, and one ground rate to both ground slots;
// this firmware does not care.
// Transmit: 0 sends back to back. Air log: 0 is a record per IMU reading (every 50 ms). Ground log:
// what's kept on the ground, 0 keeps every record. 1 to 19 is refused in every log value, used or not
constexpr size_t kOffRates       = 22;
constexpr size_t kRateBytes      = 29;
constexpr size_t kRateFixed      = 0;
constexpr size_t kRateFromSoc    = 4;
constexpr size_t kRatePercent    = 5;
constexpr size_t kRateInterval   = 9;
// Parked (landed, everything asleep): the gap between wakes in ms (uint32), and a GPS search every
// so many wakes (uint16). 0 in either is the compiled default (config.h kParkedWakeMsDefault,
// kParkedFixEveryDefault), and the build writes 0
constexpr size_t kOffParkedWake  = 138;
constexpr size_t kOffParkedFix   = 142;
// Four times in seconds (uint16), 0 the compiled default as above: the air minimum (config.h
// kAirMinMs), landed the time for a first good fix (kFixFirstMs) and from it for the rest
// (kFixMoreMs), and how long a parked GPS search lasts (kParkedFixMs). The build writes 0
constexpr size_t kOffAirMin      = 144;
constexpr size_t kOffFixFirst    = 146;
constexpr size_t kOffFixMore     = 148;
constexpr size_t kOffParkedFixTime = 150;
// Layout 6 only, what the board sends (devices/own/LrFhss.h Format), with no defaults read into a 0. At
// 152 the coding rate in bits 0 and 1, the headers less 1 in 2 and 3, then a bit each for the 3.9 kHz
// grid, a hop ID that rotates and the device offset. At 156 the bandwidth in bits 0 to 3 and the fixed
// hop ID's bit 8 in 4, at 157 the rest of it, 0 when it rotates. The bits left over are 0.
// Between them how many boards share a period (0 is 100) and the period in ms (uint16, 0 is 8000)
constexpr size_t kOffFhss        = 152;
constexpr size_t kOffSlotBoards  = 153;
constexpr size_t kOffSlotPeriod  = 154;
constexpr size_t kOffFhssBandwidth = 156;
constexpr size_t kOffFhssHopId   = 157;
constexpr uint8_t kFhssNarrowGrid = 0x10;
constexpr uint8_t kFhssRotates    = 0x20;
constexpr uint8_t kFhssOffset     = 0x40;
constexpr size_t kOffReserved    = 152;  // layout 4, zero to the CRC
constexpr uint32_t kLogMinMs     = 20;
constexpr uint32_t kParkedWakeMinMs = 5000;      // over the 2 s jitter either way, and a wake's own length
constexpr uint32_t kParkedWakeMaxMs = 3600000;
constexpr uint16_t kParkedFixEveryMax = 1000;
// Only nonsense is refused: an hour in the air before it may land, or an hour looking for a fix on
// the ground, is already a board that flies or sits with its GPS on far longer than any drop needs.
// A parked search over 30 min would hold the GPS on through three default wakes. A first fix time too
// short to hold a fix is taken and lengthened (fixFirstMs), since a refusal drops the whole block
constexpr uint16_t kAirMinMaxS   = 3600;
constexpr uint16_t kFixWindowMaxS = 3600;
constexpr uint16_t kParkedFixMaxS = 1800;
constexpr size_t kOffCrc         = 158;  // uint16 over bytes 0 to 157, low byte first

constexpr uint8_t kModuleLe = 1;
constexpr uint8_t kModuleHp = 2;

constexpr uint8_t kSetByBuild = 1;   // nobody has written it; the values are whatever was compiled
constexpr uint8_t kSetByTool  = 2;   // a tool wrote it

// How often something happens: the gap after each packet, or between flash log records
struct Rate
{
  uint32_t fixedMs;
  bool     fromSoc;
  uint8_t  socPercent[kSocBands - 1];
  uint32_t socIntervalMs[kSocBands];
};

struct Settings
{
  uint8_t  csid;
  uint8_t  module;
  uint8_t  spreadingFactor;
  int8_t   targetDbm;
  uint8_t  setBy;
  Rate     transmit[kPhases];   // ground, air
  Rate     log[kPhases];        // ground, air
  uint32_t parkedWakeMs;        // 0 is the default, as in the block
  uint16_t parkedFixEvery;
  uint16_t airMinS;             // and these four in seconds
  uint16_t fixFirstS;
  uint16_t fixMoreS;
  uint16_t parkedFixS;
#if CHIPSAT_DOWNLINK == CHIPSAT_DOWNLINK_LRFHSS
  ChipSatDevices::LrFhss::Format fhss;
  uint8_t  slotBoards;          // 0 is the default for these two as well
  uint16_t slotPeriodMs;
#endif
};

enum class Source : uint8_t
{
  kDefaults,   // compiled into this image
  kBlock,      // read from the block in flash
};

enum class Parse : uint8_t
{
  kDamaged,      // the CRC does not check out. Since the build writes a valid one, this only ever
                 // means the bytes were damaged - never that nobody has configured the board
  kRejected,     // something wrote it, and this firmware cannot transmit with what it says
  kGood,
};

// Reads 160 bytes as a block. Separate from begin() because the one block that matters lives in flash
// and cannot be moved, and a rule nobody can feed bad bytes to is a rule nobody has tested
Parse parse(const uint8_t block[kBlockBytes], Settings* out, const char** whyNot);

// Reads the block once and decides what this board is running. Called before the radio is configured
// and before the first packet is built, because both need the answer
void begin();

// What the board is actually using. Valid after begin(); before that it is the compiled defaults
const Settings& active();

Source source();

// Why the block was not used, for the boot line. nullptr when there was nothing wrong with it, which
// includes the ordinary case of an image nobody has written to yet
const char* rejectReason();

// Whether a set of values is one this firmware can transmit with. Separate from the block so the
// same rules can be tested on a laptop, and so a bad block and a bad default are judged identically
bool usable(const Settings& settings, const char** whyNot);

// The parked wake interval and GPS search in force, 0 read as the compiled default
uint32_t parkedWakeMs(const Settings& settings);
uint16_t parkedFixEvery(const Settings& settings);

// The air minimum, the two landed fix windows and the parked search in force, in ms, 0 read as the
// compiled default. The first fix time is at least 31 s: no fix counts before kFixAfterLandingMs
uint32_t airMinMs(const Settings& settings);
uint32_t fixFirstMs(const Settings& settings);
uint32_t fixMoreMs(const Settings& settings);
uint32_t parkedFixMs(const Settings& settings);

#if CHIPSAT_DOWNLINK == CHIPSAT_DOWNLINK_LRFHSS
// The slots in force, 0 read as the compiled default
uint8_t slotBoards(const Settings& settings);
uint32_t slotPeriodMs(const Settings& settings);
#endif

}  // namespace ChipSatSettings
