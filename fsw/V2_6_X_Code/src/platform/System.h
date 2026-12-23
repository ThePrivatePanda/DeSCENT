#pragma once

#include <stddef.h>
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

  // Stop1 for ms, kSleepMaxMs at most, then back on the clock it ran on before with nowMs() moved on
  // by what it slept. Everything but LSI stops: nothing is received meanwhile, and anything still
  // being sent is cut off. The IMU's INT falling ends it early while watched. Feeds the watchdog first
  Slept sleepFor(uint32_t ms) const;

  // The processor's clock (config.h CHIPSAT_CLOCK). The HSE32 runs off the TCXO, whose voltage only
  // the radio can set, so the board starts on MSI and moves over once the radio is set up, and goes
  // back to MSI before the radio is reset. After the HSE32 has been lost once, start does nothing
  // until a reset. Both do nothing in an MSI build. start says whether it now runs from the HSE32
  bool startTcxoClock();
  void stopTcxoClock();
  const char *clockSource() const;   // "hse32" or "msi", what SYSCLK is now
  uint32_t clockHz() const;

  // "css" once after the clock security system found the HSE32 gone, "start" once after it didn't
  // start, at the radio's setup or after a Stop1; nullptr otherwise. Either way it runs on MSI at the
  // same 32 MHz
  const char *takeClockFailure();

  // The BNO085's H_INTN (kImuIntPin), low while the hub has something to be read. Watched, its falling
  // edge is a Stop1 wake source and is latched for sleepFor to report. Asking for what it is already
  // does nothing
  void watchImuInt(bool on);
  bool imuIntLow() const;

  // 2.7.2: the sun sensors' pins to analog, the lowest power a pin has. Nothing on 2.7.1
  void releaseUnusedPins() const;

  // The pin's voltage off the 12 bit ADC, in mV of the nominal 3.3 V rail
  uint16_t readMv(uint32_t pin) const;

  // Stop1 with every wake source off, for the BENCH_SLEEP image. Only a reset ends it
  [[noreturn]] void sleepForever() const;

  // for the GPS port, it only buffers 64 bytes
  void onWait(void (*idle)()) { idle_ = idle; }

  // Can't be stopped once started. waitMs feeds it, so only a hang with no wait in it trips it,
  // like a spin inside the HAL
  void startWatchdog(uint32_t timeoutMs);
  void feedWatchdog() const;
  // A new timeout for the running watchdog, fed with it. Nothing before startWatchdog (BENCH_SLEEP)
  void setWatchdog(uint32_t timeoutMs);

  // Clears the flags so the next boot only shows its own reset cause
  ResetCause readAndClearResetCause();

  // The LR-FHSS image's slot timing (app/TxSchedule.h), only there in that build. TIM2 counts SYSCLK
  // down to 1 us from startSlotClock on, held still in Stop1; clockUs carries its 71 minute wraps, so it
  // has to be asked at least that often. rtcTicks is the RTC's 32 bit count of LSI / 32, about 1 ms
  // each, and the kept words are backup registers: both go on through any reset that leaves the power on
  void startSlotClock();
  uint64_t clockUs() const;
  uint32_t rtcTicks() const;
  void keepWords(const uint32_t *words, size_t count);
  void keptWords(uint32_t *words, size_t count) const;

  // Stack high-water mark. paintStack fills the free RAM with a pattern at boot, stackUntouchedBytes
  // counts what's still the pattern. A few hundred us, fine once a packet
  void paintStack();
  uint32_t stackUntouchedBytes() const;

private:
  void (*idle_)() = nullptr;
};

} // namespace ChipSatPlatform
