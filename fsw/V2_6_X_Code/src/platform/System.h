#pragma once

#include <stdint.h>

namespace ChipSatPlatform
{

// RCC->CSR as read at boot
struct ResetCause
{
  uint32_t csr = 0;
  bool lowPower = false;
  bool windowWatchdog = false;
  bool independentWatchdog = false;
  bool software = false;
  bool brownOut = false;
  bool pin = false;
  bool optionByteLoad = false;
  bool radioIllegalAccess = false;
};

// What a sleepFor did: how long it slept, and whether the IMU's INT fell since the last one, during it
// or before (watchImuInt)
struct Slept
{
  uint32_t ms = 0;
  bool imuInt = false;
};

class System
{
public:
  uint32_t nowMs() const;   // wraps after ~49.7 days, compare as now - start
  void waitMs(uint32_t ms) const;   // runs the onWait function the whole time, at least once

  // Sleeps until the next interrupt, the 1 ms tick at the latest (config.h kSleepWhenIdle)
  void idleUntilTick() const;

  // Stop1 for ms, kSleepMaxMs at most, then back on the core's clock with nowMs() moved on by what
  // it slept. Everything but LSI stops: nothing is received meanwhile, and anything still being sent
  // is cut off. The IMU's INT falling ends it early while watched. Feeds the watchdog first
  Slept sleepFor(uint32_t ms) const;

  // The BNO085's H_INTN (kImuIntPin), low while the hub has something to be read. Watched, its falling
  // edge is a Stop1 wake source and is latched for sleepFor to report. Asking for what it is already
  // does nothing
  void watchImuInt(bool on);
  bool imuIntLow() const;

  // 2.7.2: the sun sensors' pins to analog, the lowest power a pin has. Nothing on 2.7.1
  void releaseUnusedPins() const;

  // Stop1 with every wake source off, for the BENCH_SLEEP image. Only a reset ends it
  [[noreturn]] void sleepForever() const;

  // for the GPS port, it only buffers 64 bytes
  void onWait(void (*idle)()) { idle_ = idle; }

  // Can't be stopped once started. waitMs feeds it, so only a hang with no wait in it trips it,
  // like a spin inside the HAL
  void startWatchdog(uint32_t timeoutMs);
  void feedWatchdog() const;

  // Clears the flags so the next boot only shows its own reset cause
  ResetCause readAndClearResetCause();

  // Stack high-water mark. paintStack fills the free RAM with a pattern at boot, stackUntouchedBytes
  // counts what's still the pattern. A few hundred us, fine once a packet
  void paintStack();
  uint32_t stackUntouchedBytes() const;

private:
  void (*idle_)() = nullptr;
};

} // namespace ChipSatPlatform
