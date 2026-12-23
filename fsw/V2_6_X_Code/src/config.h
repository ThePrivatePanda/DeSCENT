#pragma once
// Everything you would realistically change: which board this is, which drivers to build, and the
// timings and thresholds of the flight cycle.
// Values fixed by the board, a datasheet or a protocol live in constants.h

#include <Arduino.h>

// Which implementation gets compiled for each part
#define CHIPSAT_DRIVER_LIBRARY 1
#define CHIPSAT_DRIVER_OWN     2

// Each one can be overridden with -DCHIPSAT_x_DRIVER=n. System, I2C and UART are library only, no own version
#ifndef CHIPSAT_SYSTEM_DRIVER
#define CHIPSAT_SYSTEM_DRIVER CHIPSAT_DRIVER_LIBRARY  // arduino core + ST HAL
#endif
#ifndef CHIPSAT_I2C_DRIVER
#define CHIPSAT_I2C_DRIVER    CHIPSAT_DRIVER_LIBRARY  // Wire
#endif
#ifndef CHIPSAT_UART_DRIVER
#define CHIPSAT_UART_DRIVER   CHIPSAT_DRIVER_LIBRARY  // HardwareSerial
#endif
#ifndef CHIPSAT_IMU_DRIVER
#define CHIPSAT_IMU_DRIVER    CHIPSAT_DRIVER_OWN      // ours, or SparkFun BNO08x 1.0.6
#endif
#ifndef CHIPSAT_GPS_DRIVER
#define CHIPSAT_GPS_DRIVER    CHIPSAT_DRIVER_OWN      // ours, or SparkFun u-blox GNSS 2.2.28
#endif
#ifndef CHIPSAT_ENV_DRIVER
#define CHIPSAT_ENV_DRIVER    CHIPSAT_DRIVER_OWN      // ours, or Adafruit BME280 2.3.0
#endif
#ifndef CHIPSAT_GAUGE_DRIVER
#define CHIPSAT_GAUGE_DRIVER  CHIPSAT_DRIVER_OWN      // ours, or Adafruit MAX1704X 1.0.3
#endif
#ifndef CHIPSAT_RADIO_DRIVER
#define CHIPSAT_RADIO_DRIVER  CHIPSAT_DRIVER_OWN      // ours, or RadioLib 7.1.2
#endif

// Which Wio-E5 is on the board, from the module label: "Wio-E5-LE" or plain "Wio-E5" (HP)
#define CHIPSAT_RADIO_MODULE_LE 1
#define CHIPSAT_RADIO_MODULE_HP 2
#ifndef CHIPSAT_RADIO_MODULE
#define CHIPSAT_RADIO_MODULE    CHIPSAT_RADIO_MODULE_LE
#endif

// Choose board generation
#define CHIPSAT_BOARD_V271 1
#define CHIPSAT_BOARD_V272 2
#ifndef CHIPSAT_BOARD
#define CHIPSAT_BOARD CHIPSAT_BOARD_V272
#endif

// Processor clock. HSE32 is the module's 32 MHz TCXO, a few ppm, run at 32 MHz. MSI is the internal RC
// at 48 MHz, measured 0.1 to 1.2 % fast against GPS on our pulls, kept so the old clock is one flag away
#define CHIPSAT_CLOCK_HSE32 1
#define CHIPSAT_CLOCK_MSI   2
#ifndef CHIPSAT_CLOCK
#define CHIPSAT_CLOCK CHIPSAT_CLOCK_HSE32
#endif

// How the 55-byte packet goes out. LR-FHSS hops across up to 1.5 MHz and starts each packet in the
// board's own time slot (app/TxSchedule.h). A LoRa build has none of it
#define CHIPSAT_DOWNLINK_LORA   1
#define CHIPSAT_DOWNLINK_LRFHSS 2
#ifndef CHIPSAT_DOWNLINK
#define CHIPSAT_DOWNLINK CHIPSAT_DOWNLINK_LORA
#endif
#if CHIPSAT_DOWNLINK != CHIPSAT_DOWNLINK_LORA && CHIPSAT_DOWNLINK != CHIPSAT_DOWNLINK_LRFHSS
#error "CHIPSAT_DOWNLINK must be 1 (LoRa) or 2 (LR-FHSS)"
#endif

// Console log level: 0 off, 1 error, 2 warn, 3 info, 4 debug. Level 4 prints enough to overflow the
// GPS port's buffer, and the LR-FHSS slots need the GPS time
#ifndef CHIPSAT_LOG_LEVEL
#if CHIPSAT_DOWNLINK == CHIPSAT_DOWNLINK_LRFHSS
#define CHIPSAT_LOG_LEVEL 3
#else
#define CHIPSAT_LOG_LEVEL 4
#endif
#endif

// A bench image for power profiling the parked cycle: boot-air ends with the setup, the board counts
// as landed and parks on its first loop with no fix to wait for. Never in a flight image
#ifndef CHIPSAT_BENCH_PARKED
#define CHIPSAT_BENCH_PARKED 0
#endif

// A bench image for a board without a cell. The fuel gauge runs off the cell, so it can't answer, and
// a start without a gauge reading counts as Low: no packets, parked after 10 s. This takes a missing
// reading as a full cell instead, full power included. NEVER IN A FLIGHT IMAGE
#ifndef CHIPSAT_BENCH_NO_CELL
#define CHIPSAT_BENCH_NO_CELL 0
#endif

// A bench image for measuring the floor with a shunt: parks as BENCH_PARKED does, then Stop1 for good,
// with no watchdog, no timed wake, no motion wake, no barometer check and no LED. Only a reset ends it.
// NEVER IN A FLIGHT IMAGE
#ifndef CHIPSAT_BENCH_SLEEP
#define CHIPSAT_BENCH_SLEEP 0
#endif

namespace ChipSatConfig
{

// 255 is "nobody set this". A default has to be something, because the id is compiled in, and the
// old default of 9 was a real board - so any build without -DCHIPSAT_ID impersonated board 9 and two
// unconfigured boards merged into one on the ground. 255 is not a board, so it shows up as unset
#ifndef CHIPSAT_ID
#define CHIPSAT_ID 255
#endif
constexpr uint8_t kChipSatId = CHIPSAT_ID;   // per board, -DCHIPSAT_ID=12
static_assert(kChipSatId != 0, "0 reads as a board that exists; 255 is the unset value");

// Awake, every packet waits for the board's own slot, so none goes out from the setup
constexpr bool kSlottedDownlink = CHIPSAT_DOWNLINK == CHIPSAT_DOWNLINK_LRFHSS;

constexpr uint32_t kConsoleBaud = 115200;
// The core's TX buffer, SERIAL_TX_BUFFER_SIZE, set in CMakeLists.txt. A packet's
// cycle prints about 900 bytes at log level 4 before the radio starts, and with the core's 64 bytes
// the loop waited about 70 ms for them to go out, losing one or two IMU readings each transmission
// (2026-11-08 pulls, gaps of 100-160 ms in the 20 Hz records). Holding a whole cycle, nothing waits
constexpr size_t   kConsoleTxBufferBytes = 2048;

// LED pin levels. PA9 drives the LED through 1.6k to ground, so HIGH lights it (V2.5/V2.6 and V2.7.1
// schematics, read 2026-11-24, not seen on a board). Lit it is 0.3 to 0.8 mA, most of a parked board's
// current once the GPS is switched off, so it stays dark and only blinks (decided 2026-12-15)
constexpr uint8_t kLedLevelAtBoot = LOW;
constexpr uint8_t kLedLevelDuringTx = LOW;
constexpr uint8_t kLedLevelAfterTx = LOW;
// A 1 s blink every 30 s (the user, 2026-12-22). Never a wait: awake the loop turns it off again a
// second later, as a 300 ms delay filled the GPS port's 64 bytes and lost NAV-PVTs. Parked the lit
// second is a Stop1 of its own, the pin keeping its level, so the LED costs its current / 30; 300 ms
// every 4 s waited out awake cost 0.59 mA
constexpr uint32_t kLedBlinkEveryMs = 30000;
constexpr uint32_t kLedBlinkMs = 1000;

// How the loop runs. Sensors keep their own pace, a packet takes the newest reading each one has as
// long as it is younger than its limit here, and anything older goes out with its validity bit clear
constexpr uint32_t kImuMaxAgeMs = 500;      // reports arrive every 50 ms
constexpr uint32_t kEnvMaxAgeMs = 2000;
constexpr uint32_t kGaugeMaxAgeMs = 30000;

// How often each sensor is asked, when nothing else is waiting on it
constexpr uint32_t kEnvIntervalMs = 200;
constexpr uint32_t kEnvConversionMs = 120;   // x16 takes 113, see kEnvOversampling
constexpr uint32_t kGpsIntervalMs = 500;     // the receiver only has a new one each second
// A trusted fix after none sends a packet at once, whatever the rate (the user, 2026-12-11), so a board on
// the pad says it has GPS without being shaken into the air. No more often than this, so a fix that
// comes and goes can't keep the radio on
constexpr uint32_t kFixPacketMinGapMs = 10000;
constexpr uint32_t kGaugeIntervalMs = 1000;

// How often the uptime is tied to GPS time in the log and on the console, once the receiver has it
constexpr uint32_t kUtcAnchorIntervalMs = 10000;

// Flash log. Records go onto the chip packed into pages, about 36 bytes each at 20 Hz (the 2026-12-12
// pulls, 64 before), so 20 Hz fills the 2 MB chip in about 48 minutes, which is why only the air is
// logged at that rate by default. Records go into a RAM ring first; on the ground
// only one per ground gap reaches the chip, so a take-off still writes the 30 s before it. The ring
// only moves at 580 pending on the ground, so while the board doesn't log as air the records come at
// the faster of the ground gap and the air's gap.
// The gaps are in the settings block, these are what a fresh image carries. ms, ground then air. The
// block's battery tables are still written but ignored: the log runs at its fixed gap in every battery
// band (app/Battery.h, 2026-12-05). A gap of 0 is
// every IMU reading (20 Hz) in either phase, all of it kept. On the ground that fills the 2 MB chip
// in about 48 minutes and then overwrites the oldest sectors, older flights included (decided
// 2026-11-06; from 2026-10-22 a ground 0 wrote nothing, before that it was every reading too).
// The ground's is the ground transmit gap: the page writes one ground rate to both (2026-11-16)
constexpr uint32_t kLogFixedMsDefault[2] = {60000, 50};

// 30 s at 50 ms, 38.4 KB of static RAM. A full chip overwrites its oldest sector, so a board nobody
// cleared still logs (decided 2026-10-19, was stop-when-full)
constexpr uint32_t kLogRingRecords = 600;
constexpr uint8_t  kLogDrainPerCall = 4;    // per call, so sampling and the radio keep going
constexpr uint32_t kLogRingSlackRecords = 20;   // 1 s of margin on the ground for an erase
// ms a page of records (app/FlashLog.h) waits in RAM for more before it's programmed half full. At
// 20 Hz a page fills well before this; slower, a reset loses at most this much more than the ring
constexpr uint32_t kLogPageMaxWaitMs = 2000;

// System events (log/SystemEvent.h) pool in RAM, one run per source, what, part and reason. A repeat
// within kLogSystemQuietMs of the last one is counted, not written again. A run is written once it
// has been quiet that long, or kLogSystemRunMs after it began, so a storm that never stops still
// reaches the chip and a reset loses at most that much. Board 15's IMU retrying every 300 ms for
// minutes is then 2 records a minute where it would be 200. Both picked, not measured
constexpr uint32_t kLogSystemQuietMs = 5000;
constexpr uint32_t kLogSystemRunMs = 30000;
constexpr uint8_t  kLogSystemRuns = 8;   // runs open at once, 20 bytes each. Full, the oldest is written early

// Flight phases (app/Phase.h): the ground and the air. Into the air on the IMU moving, tumbling or
// near 0 g, or on the live altitude alone: a clean climb, or height lost with the IMU quiet.
// Back to the ground only after the IMU has been quiet a long time. Barometer readings converted
// during a transmission never reach the phase: on 2026-11-01 those read about 46 m high at 22 dBm,
// desk boards went to the air on them, and one stayed there 46 minutes and wrapped its chip
//
// What decides the phase
constexpr float    kQuietAccelMps2 = 2.0f;      // a reading under this and kQuietGyro is quiet: lying in grass in some wind is not 0.5
constexpr float    kQuietGyroRadPerSec = 0.35f; // about 20 degrees a second
// The air at the slightest hint, the ground only after a long quiet (decided 2026-11-09): the old
// 10 s window, 80 % moving and 75 % filled, was lost to every brown-out, IMU gap and run of bad
// readings. Half the readings of 2 s at 20 Hz moving is a hint; a few bad readings are not, and a
// gap of up to a second still leaves room for it. Replayed on the 2026-11-07/08 pulls, 1-4 s windows
// and 10-40 readings put the same flights up within 1.5 s of each other and kept the boards in the
// air on handling alone just as long (fsw/tools/phase_replay.py)
constexpr uint32_t kMotionWindowMs = 2000;
constexpr uint32_t kMotionSlotMs = 50;          // one slot per IMU report
constexpr uint16_t kHintMoving = 20;            // moving readings in the window that are the air
constexpr uint32_t kLandedMs = 30000;           // no moving reading this long, flat with an altitude live, is the ground at any height
// No moving reading this long is the ground whatever the altitude says. Boards lying still on
// 2026-11-08 read under 0.14 m/s2 and 2 deg/s while their barometer jumped too much to read flat, and
// board 17 transmitted back to back until its battery browned out 8.5 min after touchdown. A running
// drone reads moving within seconds, a fall the barometer sees resets the count (kFallingM), and
// a tumble takes a board back to the air at once (kTumbleRadPerSec), so a minute costs little air
// time and strands a board for a minute at most
constexpr uint32_t kLandedImuMs = 60000;
constexpr uint32_t kGroundQuietMs = 180000;     // instead of kLandedMs when no altitude was live all flight
// No landing rule ends the air sooner than this after going up, nor boot-air sooner than this after a
// start: long enough for a board to fall and get a GPS reading, or to be jerked so the IMU's motion
// rules take over (the user, 2026-12-05). Only park() cuts boot-air short, for the bench image and a
// low battery. The settings block can set it per board (Settings.h); this is what 0 there means. Over
// kBootAirMaxMs it still lets boot-air end at kBootAirMaxMs
#ifndef CHIPSAT_AIR_MIN_S   // bench builds can shorten the phase times; a settings block still overrides
#define CHIPSAT_AIR_MIN_S 180
#endif
constexpr uint32_t kAirMinMs = CHIPSAT_AIR_MIN_S * 1000UL;
constexpr uint32_t kBootAirMaxMs = 300000;      // ms of uptime, boot-air logging ends here at the latest
constexpr float    kFlatAltitudeM = 3.0f;       // flat: each second's lowest and highest barometer reading both stay within this
constexpr float    kFlatAltitudeGpsM = 15.0f;   // the same on GPS altitude
constexpr uint32_t kWakeQuietMs = 30000;        // 20 Hz on the ground this long without a moving reading is 1 Hz again
// A fall at 20 Hz is the air at once, from the ground or boot-air, no climb needed. Every drop pulled
// so far (boards 9, 17, 18, 2026-10-18 and 11-08) tumbled at a median 448-663 deg/s for 7 s and
// more, handling never had a median over 188 deg/s and only in bursts. Some releases also read near
// 0 g for 250-370 ms before the tumble: the felt acceleration, gravity put back from the quaternion
constexpr float    kTumbleRadPerSec = 5.236f;   // 300 deg/s
constexpr uint32_t kTumbleMs = 1000;            // held this long
constexpr float    kFreeFallMps2 = 3.0f;        // felt acceleration under this
constexpr uint32_t kFreeFallMs = 150;           // held this long
constexpr uint32_t kSpellGapMs = 200;           // either goes on across a gap in the readings this short, a tumble across readings under its line too
// The orientation turned this much against kTurnSpanMs before counts as movement for the quiet
// timers, never for the air: a fall nearly always turns, if slowly. On 2026-11-08 boards lying still
// turned 0.03-0.6 deg in 5 s at the median and at most 7.3 deg at the 99th percentile, falls 74-131
// deg at the median and 8-31 deg in their slowest 5 s. One 70.6 deg jump on a still board (board 17
// boot 4, the magnetometer's heading coming in) is why it can't take a board to the air
constexpr float    kTurnedRad = 0.2618f;        // 15 deg, twice the still boards' 99th percentile
constexpr uint32_t kTurnSpanMs = 5000;

// Landed, after a flight or lying still on the pad, the GPS looks for a fix to hold, then everything
// sleeps and wakes once a parked wake interval for one packet (FlightController.h). A good fix is the
// receiver's trusted 3D fix with its own hAcc under kFixGoodMm. The first can take up to kFixFirstMs
// from landing, the rest of kFixesHeld up to kFixMoreMs from the first, not necessarily in a row, and
// the best found is held. None in kFixFirstMs parks holding no position (the user, 2026-11-30). Both
// times, and kParkedFixMs below, can be set per board in the settings block; these are what 0 means
// there. kFixLowMs stays whatever they are set to
// the receiver's own hAcc estimate; 30 m (the user, 2026-12-05) since bench and partly covered sky
// rarely reach 10 m, and a 30 m position still finds a board
constexpr uint32_t kFixGoodMm = 30000;
constexpr uint8_t  kFixesHeld = 3;
#ifndef CHIPSAT_FIX_FIRST_S
#define CHIPSAT_FIX_FIRST_S 300
#endif
constexpr uint32_t kFixFirstMs = CHIPSAT_FIX_FIRST_S * 1000UL;
#ifndef CHIPSAT_FIX_MORE_S
#define CHIPSAT_FIX_MORE_S 300
#endif
constexpr uint32_t kFixMoreMs = CHIPSAT_FIX_MORE_S * 1000UL;
constexpr uint32_t kFixAfterLandingMs = 30000;  // the first no sooner than this after landing, so kFixFirstMs has to be longer
constexpr uint32_t kLandedJitterMs = 2000;      // each wake interval parked moves up to this either way, so boards that landed together don't keep colliding
// Parked, a wake every parked wake interval and a GPS search every so many wakes, both in the settings
// block, where 0 is these. The search stops at the first good fix, which replaces the held one; the
// wakes between look for none (the user, 2026-11-30)
#ifndef CHIPSAT_PARKED_WAKE_S
#define CHIPSAT_PARKED_WAKE_S 600
#endif
constexpr uint32_t kParkedWakeMsDefault = CHIPSAT_PARKED_WAKE_S * 1000UL;     // 10 min (decided 2026-12-03)
#ifndef CHIPSAT_PARKED_FIX_EVERY
#define CHIPSAT_PARKED_FIX_EVERY 6
#endif
constexpr uint16_t kParkedFixEveryDefault = CHIPSAT_PARKED_FIX_EVERY;        // so once an hour at the default wake
#ifndef CHIPSAT_PARKED_FIX_S
#define CHIPSAT_PARKED_FIX_S 120
#endif
constexpr uint32_t kParkedFixMs = CHIPSAT_PARKED_FIX_S * 1000UL;
// What a parked wake sends: 0 one 55-byte packet at the settings' SF, as every board has flown so far;
// 1 a burst of the 12-byte ground packet (app/Telemetry.h) at SF7, kParkedCopies copies over
// kParkedBurstMs. The window is split into one slot per copy and each copy goes at a random moment in
// its slot, the radio asleep and the MCU in Stop1 between, so two boards waking together don't collide
// on every copy. The flash log keeps the full record either way. A parked wake interval too short for
// the burst is stretched to it, 13 s with these. Our radio driver only
#ifndef CHIPSAT_PARKED_BURST
#define CHIPSAT_PARKED_BURST 0
#endif
#if CHIPSAT_PARKED_BURST && CHIPSAT_RADIO_DRIVER != CHIPSAT_DRIVER_OWN
#error "CHIPSAT_PARKED_BURST=1 needs our radio driver (CHIPSAT_RADIO_DRIVER=2): only it switches to SF7 for the copies"
#endif
#if CHIPSAT_DOWNLINK == CHIPSAT_DOWNLINK_LRFHSS && CHIPSAT_RADIO_DRIVER != CHIPSAT_DRIVER_OWN
#error "CHIPSAT_DOWNLINK=2 needs our radio driver (CHIPSAT_RADIO_DRIVER=2): RadioLib 7.1.2 refills the hop table wrong past 16 hops"
#endif
#if CHIPSAT_DOWNLINK == CHIPSAT_DOWNLINK_LRFHSS && CHIPSAT_PARKED_BURST
#error "CHIPSAT_PARKED_BURST=1 is LoRa at SF7, it can't go with CHIPSAT_DOWNLINK=2"
#endif
#ifndef CHIPSAT_PARKED_COPIES
#define CHIPSAT_PARKED_COPIES 8
#endif
#ifndef CHIPSAT_PARKED_BURST_S
#define CHIPSAT_PARKED_BURST_S 10
#endif
constexpr uint8_t  kParkedCopies = CHIPSAT_PARKED_COPIES;   // 1 to 8, the packet numbers them in 3 bits
constexpr uint32_t kParkedBurstMs = CHIPSAT_PARKED_BURST_S * 1000UL;
constexpr uint32_t kParkedCopySlotMs = kParkedBurstMs / kParkedCopies;
// The end of each slot no copy starts in: 49.4 ms on air at SF7 plus the radio's setup, so a copy late
// in its slot still ends before the next slot begins
constexpr uint32_t kParkedCopyGuardMs = 100;
constexpr uint8_t  kGroundPacketSf = 7;
static_assert(kParkedCopies >= 1 && kParkedCopies <= 8, "the ground packet's copy field is 3 bits");
static_assert(kParkedCopySlotMs > 2 * kParkedCopyGuardMs, "a window this short leaves no room to spread the copies");
// Parked in Nominal, 1 chooses the wake interval from the fuel gauge (Battery.h parkedWakeFromGauge),
// once a kParkedBucketMs, from the last hour parked; 0 keeps the settings' parked wake interval. Without
// an hour parked, or a gauge reading, it is the settings' one either way. Low and Critical keep
// kParkedWakeLowMs. Our gauge driver only, the library one doesn't read CRATE
#ifndef CHIPSAT_PARKED_ADAPTIVE
#define CHIPSAT_PARKED_ADAPTIVE 0
#endif
#if CHIPSAT_PARKED_ADAPTIVE && CHIPSAT_GAUGE_DRIVER != CHIPSAT_DRIVER_OWN
#error "CHIPSAT_PARKED_ADAPTIVE=1 needs our gauge driver (CHIPSAT_GAUGE_DRIVER=2): only it reads the gauge's charge rate"
#endif
constexpr bool     kParkedAdaptive = CHIPSAT_PARKED_ADAPTIVE != 0;
// ms, shortest first: the shortest whose predicted drain fits the budget, the longest when none does
// (the user, 2026-12-22)
constexpr uint32_t kParkedRungsMs[] = {300000, 600000, 1800000, 7200000, 14400000, 21600000};
constexpr float    kParkedReservePct = 20.0f;   // % the budget never spends; at or under it, the longest rung
constexpr float    kParkedHorizonH = 24.0f;     // h the charge over the reserve has to last
constexpr uint32_t kParkedBucketMs = 600000;    // the drain and the wakes are kept per this much parked time
constexpr uint8_t  kParkedBuckets = 6;          // the hour the drain is averaged over
// mAh one wake costs, by kind. Provisional until measured on the supply: the 55-byte SF12 packet from a
// measured 510 mAs, the burst of SF7 copies modelled, not measured
constexpr float    kPacketWakeMah = 0.142f;
constexpr float    kBurstWakeMah = 0.034f;
// Parked, one barometer reading every kParkedBaroEveryChunks Stop1 chunks (kSleepMaxMs), about 30 s. One
// more than kParkedStepM off the ground keeps the MCU up reading it every kEnvIntervalMs for
// kParkedWatchMs, each reading to the phase, so a climb or a descent (kDescentM) wakes the board for
// good. Both provisional until the barometer is tested
constexpr float    kParkedStepM = 3.0f;
constexpr uint32_t kParkedWatchMs = 10000;
// Every chunk, a chunk being most of the LED's 30 s: the motion wake catches a board being moved,
// so this is for one carried up level, seen within the ~30 s (decided 2026-12-03, 2026-12-22).
// The gauge is read on the same chunk, and a wake's packet takes that reading while it is younger than
// kParkedGaugeMaxAgeMs; 5 s under kGaugeMaxAgeMs leaves the wake time to reach its packet with the soc
// still valid
constexpr uint32_t kParkedBaroEveryChunks = 1;
constexpr uint32_t kParkedGaugeMaxAgeMs = kGaugeMaxAgeMs - 5000;
// Gravity this far from where it lay when it fell asleep is a board that was moved: awake again. The
// same 15 deg as kTurnedRad, picked, not measured. Gravity only, so the heading the magnetometer
// corrects on a still board (70.6 deg once on board 17) can't wake it
constexpr float    kAsleepTiltRad = 0.2618f;

// Altitude: the vertical rate and height in the Phase log line, the climb, and the flat the IMU's
// landing needs
constexpr uint32_t kPhaseRateWindowMs = 800;    // the vertical rate is over at least this long
constexpr float    kPhaseBaselineRateMps = 0.3f; // the ground baseline only follows a sat this still
constexpr float    kPhaseBaselineGain = 0.02f;   // per altitude reading, so about 10 s to settle on the barometer
constexpr float    kRiseGainM = 15.0f;          // climbed this far above the baseline on the barometer, whatever the IMU says, is the air
constexpr float    kRiseGainGpsM = 30.0f;       // on GPS altitude: it drifted 13 m on the ground on 2026-10-13
// Height lost on the live altitude within a window is the air with the IMU quiet, and on the barometer
// falling holds a board in the air, so a slow fall that neither tumbles nor turns isn't landed
// mid-fall (the user, 2026-12-05). The drone drops averaged 6.9-8.9 m/s, their slowest seconds not
// measured; the slowest fall expected is about 1.7 m/s, so 10 m within 6 s on the barometer, the
// climb's scale and well over its 3 m flat. GPS altitude is noisier, so 25 m within 10 s; the
// barometer is the one that sees a short drop. A carry-down faster than about 1.7 m/s (a lift, the
// stairs) is then a take-off too, which the user accepted. Falling is 6 m within 4 s, 1.5 m/s, on the
// barometer. Each source is judged on its own and either is enough, to go up or to stay up (the user,
// 2026-12-05: not one sensor alone for a fall), so GPS falling holds a board in the air with the
// barometer flat. On GPS 6 m is inside its noise, so 15 m within 8 s, about 1.9 m/s: provisional,
// picked, not measured, like the rest
constexpr float    kDescentM = 10.0f;
constexpr uint32_t kDescentWindowMs = 6000;
constexpr float    kDescentGpsM = 25.0f;
constexpr uint32_t kDescentGpsWindowMs = 10000;
constexpr float    kFallingM = 6.0f;
constexpr uint32_t kFallingWindowMs = 4000;
constexpr float    kFallingGpsM = 15.0f;
constexpr uint32_t kFallingGpsWindowMs = 8000;
// GPS altitude reaches the phase only from a trusted fix (the driver's valid: 3D, fixOK) whose own
// vertical accuracy estimate (NAV-PVT vAcc) is this or better. The same as kFlatAltitudeGpsM: a
// reading that may be off by more than what counts as flat can't say flat or falling (the user,
// 2026-12-05, picked)
constexpr uint32_t kGpsAltitudeVaccMm = 15000;
constexpr uint32_t kDescentSlotMs = 500;        // the windows' step, so each reaches back up to this much further
constexpr uint32_t kAltitudeStaleMs = 3000;     // an altitude source older than this is not live

// How often a packet goes out: the gap after each, per flight phase (app/Phase.h), as a fresh image
// carries them in its settings block; the dashboard writes a board's own. Each phase has a fixed gap
// and a battery table (the defaults below fill the block's bytes), which this firmware ignores: the
// battery bands (app/Battery.h, 2026-12-05) slow a board running down instead.
// Battery data is read and sent every packet either way.
// Order: ground, air.
// The air is the whole flight and its gap is the flight rate; CHIPSAT_TX_INTERVAL_MS sets it on the
// build line, 0 sends back to back
#ifndef CHIPSAT_TX_INTERVAL_MS
#define CHIPSAT_TX_INTERVAL_MS 1000
#endif
constexpr uint32_t kTransmitFixedMsDefault[2] = {60000, CHIPSAT_TX_INTERVAL_MS};
constexpr bool     kRateFromSocDefault[2] = {false, false};
constexpr uint8_t  kSocPercentDefault[4] = {75, 50, 35, 20};
constexpr uint32_t kSocIntervalMsDefault[5] = {10000, 30000, 60000, 120000, 180000};
// The flight gap on its own, for the parts of the build that only know that one
constexpr uint32_t kTxIntervalMs = CHIPSAT_TX_INTERVAL_MS;

#if CHIPSAT_DOWNLINK == CHIPSAT_DOWNLINK_LRFHSS
// What an LR-FHSS image is built to send, 1 the ground app's Preset A and 2 its Preset B
// (devices/own/LrFhss.h presetFormat). Its settings block then has the values, not the number
#ifndef CHIPSAT_FHSS_PRESET
#define CHIPSAT_FHSS_PRESET 1
#endif
static_assert(CHIPSAT_FHSS_PRESET == 1 || CHIPSAT_FHSS_PRESET == 2, "CHIPSAT_FHSS_PRESET is 1 or 2");
// The slots, 0 in the settings block
constexpr uint8_t  kSlotBoardsDefault = 100;      // slots a period, one per board
constexpr uint32_t kSlotPeriodMsDefault = 8000;
// A period has to hold a packet and this, what a missed TxDone costs, or a packet runs into the board's
// own next slot
constexpr uint32_t kSlotMarginMs = 100;
// A packet starts this long after its slot does at most, or waits for the next one: room for a slow loop
// pass, while an I2C transfer that times out (100 ms) costs the slot. Picked, not measured
constexpr uint32_t kSlotWindowMs = 50;
constexpr uint32_t kScheduleSaveMs = 1000;        // how often the time is put where a reset leaves it
// GPS time for the slots (app/UtcClock.h): this many NAV-PVTs in a row, each under the error and all
// within the spread. Then only moved for more than the slack: the HSE32 is 2 ppm, 7 ms an hour. On the
// MSI fallback the slots saw-tooth past it, 28 ms at 0.1 % off and 96 ms at 1.2 % (simulated)
constexpr uint8_t  kUtcStamps = 5;
constexpr uint32_t kUtcMaxAccNs = 1000000;
constexpr uint32_t kUtcAgreeMs = 100;
constexpr uint32_t kUtcSlackMs = 20;
#endif

// Resets the board if the code hangs. Longest stretch with no wait in it is ~1.8 s (GPS setup with no
// receiver), by reading, not measured. 32 s at most on this chip
constexpr uint32_t kWatchdogTimeoutMs = 5000;
// Parked, over a whole Stop1 chunk (kSleepMaxMs). The IWDG and LPTIM1, which times the Stop1, both
// count LSI, so its few % of error moves both alike
constexpr uint32_t kParkedWatchdogMs = 32000;
static_assert(kWatchdogTimeoutMs >= 1 && kWatchdogTimeoutMs <= 32000, "IWatchdog ignores anything outside this");
static_assert(kParkedWatchdogMs >= 1 && kParkedWatchdogMs <= 32000, "IWatchdog ignores anything outside this");

// At boot a packet goes out between sensor starts if the last one is older than this
constexpr uint32_t kBootKeepAliveMs = 1000;

// Start attempts for the library drivers. Ours try once and keep retrying in the background
constexpr uint8_t  kInitAttempts = 5;
constexpr uint16_t kInitRetryDelayMs = 500;

// IMU
constexpr uint16_t kImuReportIntervalMs = 50;   // all four reports. The library driver overflows above 65 ms
constexpr uint16_t kImuGroundIntervalMs = 1000; // the same on the ground until something moves it, own driver only
constexpr uint8_t  kImuEnableAttempts = 5;       // tries per report when turning them on
constexpr uint16_t kImuEnableSpacingMs = 50;     // pause after a report turned on
constexpr uint16_t kImuEnableRetryDelayMs = 75;  // pause after one that didn't
constexpr uint16_t kImuBootSettleMs = 1000;      // after a reset. Ours stops early when the IMU says it's up
constexpr uint32_t kImuRetryMs = 10000;   // how often a lost IMU gets another try, own driver only
constexpr uint8_t  kImuInitAttempts = 1;   // at boot, after that the background retry takes over
constexpr uint16_t kImuWakeSettleMs = 150;       // after wake, before the reports are turned on again
constexpr uint16_t kImuFreshWaitWakeMs = 3000;   // the same after a wake
constexpr uint32_t kImuFreshPollMs = 2;          // between checks while waiting

// Own driver only. It waits for the IMU's own answers instead of fixed settles
constexpr uint16_t kImuResetWaitMs = 1500;    // for reset complete. The library waited 300 + 200 + our 1000
constexpr uint16_t kImuReplyWaitMs = 250;     // product id and each enable's reply, the first took 170 ms on the bench
constexpr uint32_t kImuIntFallbackMs = 2000;  // a read anyway when H_INTN stays high this long, a cut INT line; over the 1 s quiet report interval
constexpr uint16_t kImuPollMs = 5;            // between reads while waiting for an answer

// IMU health checks
constexpr uint8_t  kImuMaxServicePasses = 16;   // I2C reads per IMU update
constexpr uint32_t kImuSoftResetSettleMs = 300;   // after a soft reset, library driver only

// GPS
constexpr uint16_t kGpsPvtWaitMs = 1200;      // library driver only, it polls
constexpr uint16_t kGpsPvtMaxAgeMs = 1500;    // older positions go out invalid
constexpr uint8_t  kGpsInitAttempts = 1;      // read() resends the settings later, so boot doesn't wait
constexpr uint32_t kGpsReconfigMs = 5000;     // settings are resent at most this often while they look lost
constexpr uint16_t kGpsNmeaLostBytes = 20;    // more non-UBX bytes between reads means NMEA is back on, settings lost
constexpr uint16_t kGpsAckWaitMs = 300;     // a config reply is 10 bytes, about 10 ms on the wire
constexpr uint8_t  kGpsDynamicModel = 8;    // airborne <4g
constexpr uint16_t kGpsMeasurementIntervalMs = 1000;   // one position a second
constexpr uint16_t kGpsNavigationRate = 1;              // a solution every measurement
constexpr uint8_t  kGpsWakeAttempts = 3;   // out of standby the first bytes may only wake it, so a setting is sent until acked

// A fix needs this many satellites before we believe the position. Three fix the position, a fourth
// fixes the clock, so below four the receiver is still converging
constexpr uint8_t  kGpsMinSatellites = 4;

// Throw away the receiver's stored position at boot, so it can never report a stale location from a
// previous run. Keeps the almanac and ephemeris, so a warm start is still fast
constexpr bool     kGpsClearStoredPosition = false;
constexpr uint16_t kGpsResetSettleMs = 500;   // how long the receiver gets to restart afterwards

// BME280
constexpr uint8_t  kEnvOversampling = 0x05;   // 0 off, 1 x1, 2 x2, 3 x4, 4 x8, 5 x16. x16 takes up to 113 ms
constexpr uint16_t kEnvMeasureTimeoutMs = 100;   // on top of that
constexpr uint16_t kEnvMeasurePollMs = 5;
constexpr uint16_t kEnvCalibrationWaitMs = 50;   // the chip copies its calibration out after a reset
constexpr uint16_t kEnvResetSettleMs = 10;
constexpr uint32_t kEnvRetryMs = 10000;   // how often read() tries again to start a BME280 that failed

// Altitude is measured against this. 1013.25 hPa is the standard atmosphere, which is what to use
// unless someone can set the day's actual sea level pressure before launch
constexpr float kSeaLevelPressureHpa = 1013.25f;

// Fuel gauge
constexpr uint32_t kGaugeRetryMs = 10000;   // how often read() tries again to start a MAX17048 that failed
// Every start reads it before anything else is switched on: with hibernate off VCELL is converted
// every 250 ms, so two reads this far apart make the second a conversion from now, not one from up
// to 45 s back in hibernate or from before the reset. A start that takes longer than kGaugeStartMaxMs
// over all of it has no reading (app/Battery.h, Unknown)
constexpr uint32_t kGaugeSettleMs = 300;
constexpr uint32_t kGaugeStartMaxMs = 1000;

// Battery bands (app/Battery.h), from the gauge's cell voltage. The board dies below about 3.3 V and
// does not come back until about 3.5 V (the user's observation of this power circuit, 2026-12-05),
// so Nominal is over 3.50 V, Low 3.40-3.50 V and Critical under 3.40 V. Going up takes kBandRise*,
// so a cell resting back up after a packet can't flip it every few seconds; at a start there is no
// band to rise from and the plain lines apply. Hysteresis proposed and approved 2026-12-05, not tested
constexpr float    kBandLowV = 3.40f;
constexpr float    kBandNominalV = 3.50f;
constexpr float    kBandRiseLowV = 3.45f;
constexpr float    kBandRiseNominalV = 3.55f;
// VCELL under this sets STATUS.VL, which the gauge keeps through an MCU reset and a brown-out (it runs
// off the cell): set at a start, the last run went down near the 3.3 V cut, one band lower. 20 mV
// steps. Only from the register map, never seen set on a board
constexpr float    kDiedUnderLoadV = 3.32f;
// A reading this soon after a transmission ended, or during one, never moves the band: the cell is
// still recovering from the load. Picked, not measured
constexpr uint32_t kQuietAfterTxMs = 1000;
// The transmit gate. The last quiet voltage less the last packet's sag must stay at or above
// kTxFloorV, 50 mV over the 3.3 V cut, or the packet goes at kLowPowerDbm, or is only logged. The sag
// is the quiet voltage less a VCELL read kSagReadBeforeEndMs before the transmission's end, taken only
// once it has been on air kSagMinOnAirMs, a whole conversion under load; a shorter packet keeps the
// sag as it was. Before any: kSagDefaultV, from the 3.86 to 3.66 V drop seen sending back to back
// (estimate)
constexpr float    kTxFloorV = 3.35f;
constexpr float    kSagDefaultV = 0.15f;
constexpr uint32_t kSagReadBeforeEndMs = 100;
constexpr uint32_t kSagMinOnAirMs = 300;
// Low and Critical at a start: no packet, kStartListenMs at 20 Hz for a take-off rule, else parked.
// Landed in Low, one fix window of kFixLowMs; Critical none. Parked in Low or Critical, a wake every
// kParkedWakeLowMs and no GPS search (approved 2026-12-05; later from the observed solar charge)
constexpr uint32_t kStartListenMs = 10000;
constexpr uint32_t kFixLowMs = 120000;
constexpr uint32_t kParkedWakeLowMs = 1200000;   // 20 min

// Radio
// From the build like the spreading factor below, so the ground app can put one board on another
// channel: -DCHIPSAT_RADIO_FREQUENCY_MHZ=903.5. The T-Beams have to be told the same, or hear nothing
#ifndef CHIPSAT_RADIO_FREQUENCY_MHZ
#define CHIPSAT_RADIO_FREQUENCY_MHZ 915.0
#endif
constexpr float    kRadioFrequencyMhz = CHIPSAT_RADIO_FREQUENCY_MHZ;
constexpr float    kRadioBandwidthKhz = 125.0f;
// Both of these are free of the module. Spreading factor changes time on air and how far a packet
// carries, not how much power goes out: 55 bytes at 125 kHz CR 4/7 is 143 ms at SF7, 456 ms at SF9
// and 3187 ms at SF12 - figures from timeOnAirUs in RadioSubGhzBytes.h, not from memory.
// Transmit power is what the amplifier is set up for, and the module decides
// which rows exist - an LE board has no high power amplifier to ask
// Guarded like the driver selectors, so one board's settings can come from the build command instead
// of an edit: ./build.sh flash -DCHIPSAT_SPREADING_FACTOR=12 -DCHIPSAT_TARGET_DBM=20
#ifndef CHIPSAT_SPREADING_FACTOR
#define CHIPSAT_SPREADING_FACTOR 7
#endif
#ifndef CHIPSAT_TARGET_DBM
#define CHIPSAT_TARGET_DBM 14
#endif
constexpr uint8_t  kRadioSpreadingFactor = CHIPSAT_SPREADING_FACTOR;   // 5 to 12
constexpr int8_t   kRadioTargetDbm = CHIPSAT_TARGET_DBM;   // LE: 10, 14, 15. HP: 14, 17, 20, 22
// The battery's low power packet (app/Battery.h), on either module. A placeholder for the user to set,
// 0 dBm picked 2026-12-05. -20 to 10: the module's lowest row turned down (constants.h paSettingsLowest)
constexpr int8_t   kLowPowerDbm = 0;
constexpr uint8_t  kRadioCodingRate = 7;   // 4/7
constexpr uint8_t  kRadioSyncWord = 0x12;
constexpr uint16_t kRadioPreambleLength = 8;
constexpr float    kRadioCurrentLimitMa = 140.0f;   // 0 to 140. applyPaConfig overwrites it, see Radio.h

// Imu::wake(), ms, plus up to 325 ms for a try already started. Only asleep after landing, once a
// wake; flight no longer sleeps the IMU for a transmission (the new boards run every sensor through
// 22 dBm SF12). Unbounded it could take 9.7 s with a hub that takes writes and never answers. A
// guess, not measured
constexpr uint32_t kImuWakeBudgetMs = 1500;

// Sleep mode (WFI) between loop passes and in every wait of 1 ms or more. Only the core stops:
// SysTick, the UARTs, I2C, SPI and the radio run on and SysTick wakes it each ms, so nothing waits
// longer than it does now. Not Stop1, which stops millis() and the GPS port. The saving is not
// measured; false builds the old spinning loop for the comparison
constexpr bool kSleepWhenIdle = true;

// Parked, Stop1 instead of WFI between wakes; false keeps WFI, for an A/B
constexpr bool kDeepSleepWhenLanded = true;
// Parked, the IMU's stability detector wakes the board for good when it is moved, its INT (PA3, PB3 on
// 2.7.1) ending the Stop1; a wake that doesn't reach the air parks again keeping its fix
// (docs/phases.md). Only our IMU driver arms it, so it follows the driver; false turns it off and leaves
// the tilt check at each wake
constexpr bool kWakeOnMotion = CHIPSAT_IMU_DRIVER == CHIPSAT_DRIVER_OWN;
constexpr bool kBenchSleep = CHIPSAT_BENCH_SLEEP != 0;
constexpr bool kBenchParked = CHIPSAT_BENCH_PARKED != 0 || kBenchSleep;
constexpr bool kBenchNoCell = CHIPSAT_BENCH_NO_CELL != 0;
// One Stop1 at most: the IWDG (kParkedWatchdogMs) keeps counting through it. The LED's dark part, so a
// parked cycle is 29 s dark and 1 s lit
constexpr uint32_t kSleepMaxMs = kLedBlinkEveryMs - kLedBlinkMs;
static_assert(kSleepMaxMs < kParkedWatchdogMs, "a Stop1 chunk has to end before the watchdog does");

// Sensor watchdogs (app/Health.h), all ms
constexpr uint32_t kHealthGapMs = 200;                 // between any two recovery steps
constexpr uint32_t kRecoverBackoffMs = 1000;           // first set-aside, doubles
constexpr uint32_t kRecoverBackoffAirMs = 5000;        // ceiling in the air, a fall is ~15 s
constexpr uint32_t kRecoverBackoffGroundMs = 30000;    // ceiling on the ground
constexpr uint32_t kImuSilentMs = 1000;        // a report not moving this long is silent
constexpr uint32_t kImuGraceMs = 2000;         // after a wake or restart
constexpr uint32_t kImuWatchRetryMs = 1000;
constexpr uint32_t kImuWatchSettleMs = 5000;   // a restart can take ~2.5 s plus four enables
constexpr uint32_t kEnvStaleMs = 2000;
constexpr uint32_t kEnvWatchRetryMs = 2000;
constexpr uint32_t kEnvWatchSettleMs = 1000;
constexpr uint32_t kGaugeStaleMs = 5000;
constexpr uint32_t kGaugeWatchRetryMs = 5000;
constexpr uint32_t kGaugeWatchSettleMs = 3000;
constexpr uint32_t kGpsSilentMs = 10000;       // no NAV-PVT at all, fix or not
constexpr uint32_t kGpsWatchRetryMs = 0;       // the driver's own poll and reconfig already ran for kGpsSilentMs
constexpr uint32_t kGpsWatchSettleMs = 5000;

// I2C bus watchdog (platform/I2cWatch.h)
constexpr uint32_t kBusSlowMs = 20;             // ms, a failed transfer this slow spun in the HAL (100 ms, twi.c I2C_TIMEOUT_TICK)
constexpr uint32_t kBusFaultWindowMs = 1000;    // ms, timeouts on two parts within this = bus fault
constexpr uint8_t  kBusTimeoutsToHold = 2;      // in a row on one part
constexpr uint32_t kBusHoldMs = 1000;           // ms, doubles
constexpr uint32_t kBusHoldMaxMs = 30000;       // ms
constexpr uint8_t  kBusJamsToQuarantine = 2;
constexpr uint32_t kBusJamWindowMs = 60000;     // ms
constexpr uint32_t kBusQuarantineMs = 30000;    // ms, doubles
constexpr uint32_t kBusQuarantineMaxMs = 300000;   // ms
constexpr uint32_t kBusClearRetryMs = 1000;     // ms after a failed clear, doubles
constexpr uint32_t kBusClearRetryMaxMs = 30000; // ms
constexpr uint32_t kBusSettleMs = 1000;         // ms, sensor steps wait this long after a clear

// Sensor retries
// A sensor that fails its first try gets tried hard for the first half minute, then backs off to its
// own interval. Measured on the bench 2026-09-24: on a healthy rail the IMU is up 2.5 s after boot,
// but on a cell it took 19 s on one board and 66 s on another, all of it spent waiting between
// 10 s retries. A four minute fall can't spend a fifth of itself on that. The slow interval is still
// what a genuinely dead sensor gets, so the loop never sits on one
constexpr uint32_t kSensorRetryFastMs = 250;
constexpr uint32_t kSensorRetryFastForMs = 30000;

constexpr uint32_t sensorRetryMs(uint32_t uptimeMs, uint32_t slowMs)
{
  return uptimeMs < kSensorRetryFastForMs ? kSensorRetryFastMs : slowMs;
}

} // namespace ChipSatConfig
