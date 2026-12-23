#include <Arduino.h>
#include "../../config.h"
#include "../../constants.h"

#if CHIPSAT_SYSTEM_DRIVER == CHIPSAT_DRIVER_LIBRARY

#include <IWatchdog.h>
#include <stm32wlxx_ll_rtc.h>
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

#if CHIPSAT_CLOCK == CHIPSAT_CLOCK_HSE32
volatile bool onTcxo = false;   // from a start to a stop or a failure, Stop1 included
bool tcxoLost = false;
const char *volatile clockFailure = nullptr;

void loseTcxo(const char *why)
{
  onTcxo = false;
  tcxoLost = true;
  clockFailure = why;
}

// RCC_HSE_BYPASS_PWR also hands PB0 to VDDTCXO, which the HAL wants in analog mode first. It is from
// reset and nothing here uses it. The HSE32 and MSI both run at 32 MHz, so nothing set up from the
// clock needs telling
bool selectTcxo()
{
  __HAL_RCC_HSE_CONFIG(RCC_HSE_BYPASS_PWR);
  const uint32_t startMs = millis();
  while (!LL_RCC_HSE_IsReady()) {
    if (millis() - startMs > HSE_STARTUP_TIMEOUT) {
      __HAL_RCC_HSE_CONFIG(RCC_HSE_OFF);
      return false;
    }
  }
  LL_RCC_SetSysClkSource(LL_RCC_SYS_CLKSOURCE_HSE);
  while (LL_RCC_GetSysClkSource() != LL_RCC_SYS_CLKSOURCE_STATUS_HSE) {
  }
  // Hardware turns MSI back on itself for a Stop wake and a CSS fallback (RM0461 RCC_CR MSION)
  LL_RCC_MSI_Disable();
  return true;
}
#endif
}

#if CHIPSAT_CLOCK == CHIPSAT_CLOCK_HSE32
// Takes the place of the core's MSI at 48 MHz (generic_clock.c, weak). MSI at 32 MHz is what the
// board boots on, what Stop1 wakes on and what the clock security system falls back to (STOPWUCK 0),
// so SYSCLK is 32 MHz whichever oscillator runs. Baud rates, Wire's TIMINGR, SysTick and the SPI
// dividers are worked out from it once and stay right through every switch, which is why the UARTs
// and I2C can stay on PCLK rather than move to HSI16. One wait state is enough up to 36 MHz in range 1
// (HAL rcc.c Table 1), and range 2 would stop SYSCLK at 16 MHz (RM0461 Rev 11, 6.2.8)
extern "C" void SystemClock_Config(void)
{
  RCC_OscInitTypeDef osc = {};
  RCC_ClkInitTypeDef clk = {};
  __HAL_PWR_VOLTAGESCALING_CONFIG(PWR_REGULATOR_VOLTAGE_SCALE1);
  osc.OscillatorType = RCC_OSCILLATORTYPE_MSI;
  osc.MSIState = RCC_MSI_ON;
  osc.MSICalibrationValue = RCC_MSICALIBRATION_DEFAULT;
  osc.MSIClockRange = RCC_MSIRANGE_10;
  osc.PLL.PLLState = RCC_PLL_NONE;
  if (HAL_RCC_OscConfig(&osc) != HAL_OK) {
    Error_Handler();
  }
  clk.ClockType = RCC_CLOCKTYPE_HCLK3 | RCC_CLOCKTYPE_HCLK | RCC_CLOCKTYPE_SYSCLK | RCC_CLOCKTYPE_PCLK1 |
                  RCC_CLOCKTYPE_PCLK2;
  clk.SYSCLKSource = RCC_SYSCLKSOURCE_MSI;
  clk.AHBCLKDivider = RCC_SYSCLK_DIV1;
  clk.APB1CLKDivider = RCC_HCLK_DIV1;
  clk.APB2CLKDivider = RCC_HCLK_DIV1;
  clk.AHBCLK3Divider = RCC_SYSCLK_DIV1;
  if (HAL_RCC_ClockConfig(&clk, FLASH_LATENCY_1) != HAL_OK) {
    Error_Handler();
  }
}

// The CSS interrupt is the NMI. By the time it runs, hardware has stopped the HSE32 and put SYSCLK on
// MSI. Any other NMI source isn't cleared here and comes straight back until the watchdog ends it, as
// the startup file's default handler did
extern "C" void NMI_Handler(void)
{
  HAL_RCC_NMI_IRQHandler();
}

extern "C" void HAL_RCC_CSSCallback(void)
{
  loseTcxo("css");
}
#endif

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
  // Stop1 wakes on MSI at MSIRANGE: MSIRGSEL, which the HAL sets, is only cleared by a reset or a
  // Standby exit (RM0461 Rev 11, RCC_CR). So this is the same MSI again, 48 MHz from the core or
  // 32 MHz from ours, with its wait states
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
#if CHIPSAT_CLOCK == CHIPSAT_CLOCK_HSE32
  // Stop1 stopped the HSE32 (RM0461 RCC_CR HSEON). Started again with interrupts on, so the tick bounds
  // the wait. The TCXO's own start is in it: every wake runs that much longer on MSI
  if (onTcxo && !selectTcxo()) {
    loseTcxo("start");
  }
#endif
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

#if CHIPSAT_CLOCK == CHIPSAT_CLOCK_HSE32
// RM0461 Rev 11, 6.2.1: the radio sets the TCXO's voltage with Set_TcxoMode before HSEBYPPWR turns
// VDDTCXO on, and the TCXO and HSE32 only stop when the CPU is in a low-power mode and the radio is
// asleep. So the radio's Sleep and Standby after each packet leave the CPU's clock running
bool System::startTcxoClock()
{
  if (tcxoLost) {
    return false;
  }
  if (!selectTcxo()) {
    loseTcxo("start");
    return false;
  }
  onTcxo = true;
  // Can only be set. Its detector runs while the HSE32 does, so a Stop1 or a stop below isn't a
  // failure (RM0461 6.2.10)
  HAL_RCC_EnableCSS();
  return true;
}

// The manual doesn't say what a radio reset does to VDDTCXO, and losing it under SYSCLK would be a CSS
// failure for good. So the radio is reset with the HSE32 off and HSEBYPPWR clear, as before the HSE32
// was used. HSEBYPPWR can only be written once HSERDY is low
void System::stopTcxoClock()
{
  onTcxo = false;
  LL_RCC_MSI_Enable();
  while (!LL_RCC_MSI_IsReady()) {
  }
  LL_RCC_SetSysClkSource(LL_RCC_SYS_CLKSOURCE_MSI);
  while (LL_RCC_GetSysClkSource() != LL_RCC_SYS_CLKSOURCE_STATUS_MSI) {
  }
  LL_RCC_HSE_Disable();
  while (LL_RCC_HSE_IsReady()) {
  }
  LL_RCC_HSE_DisableTcxo();
}

const char *System::takeClockFailure()
{
  const char *why = clockFailure;
  clockFailure = nullptr;
  return why;
}
#else
bool System::startTcxoClock()
{
  return false;
}

void System::stopTcxoClock()
{
}

const char *System::takeClockFailure()
{
  return nullptr;
}
#endif

const char *System::clockSource() const
{
  return LL_RCC_GetSysClkSource() == LL_RCC_SYS_CLKSOURCE_STATUS_HSE ? "hse32" : "msi";
}

uint32_t System::clockHz() const
{
  return HAL_RCC_GetSysClockFreq();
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

// The nominal rail and not VREFINT: the regulator's own tolerance goes straight into the reading, 5 mV
// at 500 mV for a rail 1 % off. The core sets the ADC up and shuts it down around every read, so it
// draws nothing in between
uint16_t System::readMv(uint32_t pin) const
{
  analogReadResolution(12);
  return static_cast<uint16_t>((analogRead(pin) * 3300UL + 2047) / 4095);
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

// set() waits for the IWDG to take the new values, a few LSI cycles (not measured), then reloads it
void System::setWatchdog(uint32_t timeoutMs)
{
  if (IWatchdog.isEnabled()) {
    IWatchdog.set(timeoutMs * 1000UL);
  }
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

#if CHIPSAT_DOWNLINK == CHIPSAT_DOWNLINK_LRFHSS
// Nothing else here uses TIM2 or the RTC. The core only has a use for backup registers 1, 4 and 10, in
// its HID bootloader, which isn't built
constexpr uint32_t kFirstKeptWord = LL_RTC_BKP_DR11;
constexpr uint32_t kRtcInitMs = 10;   // two LSI cycles are enough

void System::startSlotClock()
{
  __HAL_RCC_TIM2_CLK_ENABLE();
  TIM2->PSC = clockHz() / 1000000UL - 1;
  TIM2->EGR = TIM_EGR_UG;   // loads the prescaler, and starts at 0
  TIM2->CR1 = TIM_CR1_CEN;

  __HAL_RCC_LSI_ENABLE();
  while ((RCC->CSR & RCC_CSR_LSIRDY) == 0) {
  }
  __HAL_RCC_RTCAPB_CLK_ENABLE();
  HAL_PWR_EnableBkUpAccess();
  if ((RCC->BDCR & (RCC_BDCR_RTCEN | RCC_BDCR_RTCSEL)) == (RCC_BDCR_RTCEN | RCC_RTCCLKSOURCE_LSI) &&
      LL_RTC_GetBinaryMode(RTC) == LL_RTC_BINARY_ONLY) {
    return;   // running since before the reset
  }
  // Its clock can only be chosen once after a backup domain reset, which clears the words too
  __HAL_RCC_BACKUPRESET_FORCE();
  __HAL_RCC_BACKUPRESET_RELEASE();
  __HAL_RCC_RTC_CONFIG(RCC_RTCCLKSOURCE_LSI);
  __HAL_RCC_RTC_ENABLE();
  LL_RTC_DisableWriteProtection(RTC);
  LL_RTC_EnableInitMode(RTC);
  const uint32_t startMs = millis();
  while (LL_RTC_IsActiveFlag_INIT(RTC) == 0 && millis() - startMs < kRtcInitMs) {
  }
  LL_RTC_SetAsynchPrescaler(RTC, 31);
  LL_RTC_SetBinaryMode(RTC, LL_RTC_BINARY_ONLY);
  LL_RTC_EnableShadowRegBypass(RTC);
  LL_RTC_DisableInitMode(RTC);
  LL_RTC_EnableWriteProtection(RTC);
}

uint64_t System::clockUs() const
{
  static uint32_t last = 0;
  static uint32_t wraps = 0;
  const uint32_t now = TIM2->CNT;
  if (now < last) {
    ++wraps;
  }
  last = now;
  return static_cast<uint64_t>(wraps) << 32 | now;
}

// The sub-second register counts down through all 32 bits. Read twice to agree, it runs on another clock
uint32_t System::rtcTicks() const
{
  uint32_t count = RTC->SSR;
  while (count != RTC->SSR) {
    count = RTC->SSR;
  }
  return ~count;
}

void System::keepWords(const uint32_t *words, size_t count)
{
  for (size_t i = 0; i < count; ++i) {
    LL_RTC_BKP_SetRegister(RTC, kFirstKeptWord + i, words[i]);
  }
}

void System::keptWords(uint32_t *words, size_t count) const
{
  for (size_t i = 0; i < count; ++i) {
    words[i] = LL_RTC_BKP_GetRegister(RTC, kFirstKeptWord + i);
  }
}
#endif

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
