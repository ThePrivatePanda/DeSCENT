#include <Arduino.h>
#include "../../config.h"
#include "../../constants.h"

#if CHIPSAT_SYSTEM_DRIVER == CHIPSAT_DRIVER_LIBRARY

#include <IWatchdog.h>
#include "../System.h"

extern "C" caddr_t _sbrk(int incr);

namespace ChipSatPlatform
{

namespace
{
constexpr uint32_t kStackPaint = 0x5AC3A55Cu;
uint32_t *paintBottom = nullptr;
uint32_t *paintTop = nullptr;
volatile bool imuIntFell = false;
bool imuIntWatched = false;

// The core's EXTI3_IRQHandler clears the pending bit and calls this, so the line never sits in the
// default handler the way an LPTIM1 match with no handler would
void latchImuInt()
{
  imuIntFell = true;
}
}

uint32_t System::nowMs() const
{
  return millis();
}

void System::waitMs(uint32_t ms) const
{
  const uint32_t startMs = millis();
  do {
    IWatchdog.reload();
    if (idle_ != nullptr) {
      idle_();
    }
    // not for 0, the IMU's read loops run it once a packet
    if (ms > 0 && millis() - startMs < ms) {
      idleUntilTick();
    }
  } while (millis() - startMs < ms);
}

void System::idleUntilTick() const
{
  if (ChipSatConfig::kSleepWhenIdle) {
    __WFI();
  }
}

// LPTIM1 counts LSI / 32, so about a ms a tick (LSI's own error, a few percent, is in the uptime
// too), and its match is the one interrupt Stop1 waits for. sleepFor clears it before interrupts are
// back on, so this only runs if that ever misses one; the default handler would hang
extern "C" void LPTIM1_IRQHandler(void)
{
  LPTIM1->ICR = LPTIM_ICR_ARRMCF;
}

Slept System::sleepFor(uint32_t ms) const
{
  static bool timerReady = false;
  if (!timerReady) {
    __HAL_RCC_LSI_ENABLE();   // the IWDG has it on already
    while ((RCC->CSR & RCC_CSR_LSIRDY) == 0) {
    }
    __HAL_RCC_LPTIM1_CONFIG(RCC_LPTIM1CLKSOURCE_LSI);
    __HAL_RCC_LPTIM1_CLK_ENABLE();
    LPTIM1->CR = 0;
    LPTIM1->CFGR = 5U << LPTIM_CFGR_PRESC_Pos;   // these two only while it's off
    LPTIM1->IER = LPTIM_IER_ARRMIE;
    EXTI->IMR1 |= EXTI_IMR1_IM29;   // LPTIM1's wake-up line
    NVIC_EnableIRQ(LPTIM1_IRQn);
    timerReady = true;
  }
  if (ms > ChipSatConfig::kSleepMaxMs) {
    ms = ChipSatConfig::kSleepMaxMs;
  }
  const uint32_t ticks = ms * LSI_VALUE / 32000UL;
  if (ticks < 2) {
    return Slept{};
  }

  IWatchdog.reload();
  LPTIM1->CR = LPTIM_CR_ENABLE;
  LPTIM1->ICR = LPTIM_ICR_ARROKCF | LPTIM_ICR_ARRMCF;
  LPTIM1->ARR = ticks;
  while ((LPTIM1->ISR & LPTIM_ISR_ARROK) == 0) {
  }
  HAL_SuspendTick();
  SCB->ICSR = SCB_ICSR_PENDSTCLR_Msk;   // a tick already pending would end the WFI at once

  // With interrupts masked the match can't be taken between starting the timer and the WFI, which
  // would sleep until the watchdog. A pending one still ends the WFI, the IMU's INT on EXTI3 included,
  // whose handler runs once they are back on
  __disable_irq();
  LPTIM1->CR = LPTIM_CR_ENABLE | LPTIM_CR_SNGSTRT;
  // Stop1, not Stop2: Stop2 resets the peripherals that cannot run in it. Read on board 18 on
  // 2026-11-19 after a power-on, USART1 (the console) and I2C2 (every sensor) came out of each Stop2
  // with CR1, BRR and TIMINGR at 0, while RCC and GPIO kept theirs. A debugger's "debug in Stop"
  // hides it until the next power-on. Stop1 keeps them, for a few uA more
  HAL_PWREx_EnterSTOP1Mode(PWR_STOPENTRY_WFI);
  // Stop1 wakes on MSI, at the range MSIRANGE or MSISRANGE gives (RM0461 not checked here), so the
  // core's own setup puts back MSI range 11, 48 MHz, and two flash wait states either way
  SystemClock_Config();
  uint32_t count = LPTIM1->CNT;
  while (count != LPTIM1->CNT) {   // read twice to agree, it runs on another clock
    count = LPTIM1->CNT;
  }
  const bool matched = (LPTIM1->ISR & LPTIM_ISR_ARRM) != 0;
  LPTIM1->ICR = LPTIM_ICR_ARRMCF;
  NVIC_ClearPendingIRQ(LPTIM1_IRQn);
  LPTIM1->CR = 0;
  const uint32_t slept = (matched ? ticks : count) * 32000UL / LSI_VALUE;
  uwTick += slept;   // before the tick's own interrupt can run again
  HAL_ResumeTick();
  __enable_irq();
  const bool fell = imuIntFell;
  imuIntFell = false;
  return Slept{slept, fell};
}

// attachInterrupt makes the IMU's INT pin an input, its pull as it was (none: the board has the pull-up), and maps
// EXTI3 to its own port. An EXTI line wakes Stop1 by itself
void System::watchImuInt(bool on)
{
  if (on == imuIntWatched) {
    return;
  }
  imuIntWatched = on;
  imuIntFell = false;
  if (on) {
    attachInterrupt(digitalPinToInterrupt(ChipSatConstants::kImuIntPin), latchImuInt, FALLING);
  } else {
    detachInterrupt(digitalPinToInterrupt(ChipSatConstants::kImuIntPin));
  }
}

bool System::imuIntLow() const
{
  return digitalRead(ChipSatConstants::kImuIntPin) == LOW;
}

// PB4 comes out of reset as NJTRST with its pull-up on (RM0461 GPIO, not measured on our boards). On
// 2.7.2 it carries the top sun sensor, and the pull-up would feed tens of uA into R36 for good
void System::releaseUnusedPins() const
{
#if CHIPSAT_BOARD == CHIPSAT_BOARD_V272
  pinMode(ChipSatConstants::kSunTopPin, INPUT_ANALOG);
  pinMode(ChipSatConstants::kSunBottomPin, INPUT_ANALOG);
#endif
}

// The IWDG was never started in this image: started, it can't be stopped and would end the sleep
void System::sleepForever() const
{
  detachInterrupt(digitalPinToInterrupt(ChipSatConstants::kImuIntPin));
  HAL_SuspendTick();
  while (true) {
    HAL_PWREx_EnterSTOP1Mode(PWR_STOPENTRY_WFI);
  }
}

void System::startWatchdog(uint32_t timeoutMs)
{
  IWatchdog.begin(timeoutMs * 1000UL);
}

void System::feedWatchdog() const
{
  IWatchdog.reload();
}

ResetCause System::readAndClearResetCause()
{
  ResetCause cause;
  cause.csr = RCC->CSR;
  cause.lowPower = (cause.csr & RCC_CSR_LPWRRSTF) != 0;
  cause.windowWatchdog = (cause.csr & RCC_CSR_WWDGRSTF) != 0;
  cause.independentWatchdog = (cause.csr & RCC_CSR_IWDGRSTF) != 0;
  cause.software = (cause.csr & RCC_CSR_SFTRSTF) != 0;
  cause.brownOut = (cause.csr & RCC_CSR_BORRSTF) != 0;
  cause.pin = (cause.csr & RCC_CSR_PINRSTF) != 0;
  cause.optionByteLoad = (cause.csr & RCC_CSR_OBLRSTF) != 0;
  cause.radioIllegalAccess = (cause.csr & RCC_CSR_RFILARSTF) != 0;

  __HAL_RCC_CLEAR_RESET_FLAGS();
  return cause;
}

// Stops 64 bytes below the stack pointer so this frame is left alone. Heap taken later shows up as
// used too, which is fine, it's room the two share
void System::paintStack()
{
  const uintptr_t bottom = (reinterpret_cast<uintptr_t>(_sbrk(0)) + 3U) & ~static_cast<uintptr_t>(3U);
  const uintptr_t top = (static_cast<uintptr_t>(__get_MSP()) - 64U) & ~static_cast<uintptr_t>(3U);
  if (top <= bottom) {
    return;
  }
  paintBottom = reinterpret_cast<uint32_t *>(bottom);
  paintTop = reinterpret_cast<uint32_t *>(top);
  for (volatile uint32_t *at = paintBottom; at < paintTop; ++at) {
    *at = kStackPaint;
  }
}

// From the heap's top as it is now, so heap the libraries took after boot isn't counted as stack
uint32_t System::stackUntouchedBytes() const
{
  if (paintBottom == nullptr) {
    return 0;
  }
  const uintptr_t heapTop = (reinterpret_cast<uintptr_t>(_sbrk(0)) + 3U) & ~static_cast<uintptr_t>(3U);
  const volatile uint32_t *from = heapTop > reinterpret_cast<uintptr_t>(paintBottom)
    ? reinterpret_cast<const uint32_t *>(heapTop) : paintBottom;
  const volatile uint32_t *at = from;
  while (at < paintTop && *at == kStackPaint) {
    ++at;
  }
  return at > from ? static_cast<uint32_t>(reinterpret_cast<uintptr_t>(at) - reinterpret_cast<uintptr_t>(from)) : 0;
}

} // namespace ChipSatPlatform

#endif
