// Brings a 2.7.2 board down to the parked floor one part at a time and stays there, for measuring the
// floor with a shunt. Meant to stay under 20 mA throughout: no packet, the GPS never on, the IMU at
// 1 Hz until it sleeps. Then Stop1 for good, with no watchdog and no timer. The IMU sleeps with its
// motion detector armed and its INT as the one wake source, as on a parked board; a wake reads what
// the hub has and goes back into Stop1. Only a reset ends it.
// ./build.sh flash --sketch sleep_floor -DCHIPSAT_RADIO_MODULE=2. Console PB7/PB6 at 115200: one line
// per step, the IMU check, then "asleep" at about 6 s.
#include "../../../V2_6_X_Code/src/platform/arduino/SystemArduino.cpp"
#include "../../../V2_6_X_Code/src/platform/arduino/UartArduino.cpp"
#include "../../../V2_6_X_Code/src/platform/I2cWatch.cpp"
#include "../../../V2_6_X_Code/src/platform/arduino/I2cBusArduino.cpp"
#include "../../../V2_6_X_Code/src/log/Log.cpp"
#include "../../../V2_6_X_Code/src/app/Telemetry.cpp"
#include "../../../V2_6_X_Code/src/Settings.cpp"
#include "../../../V2_6_X_Code/src/devices/own/ImuSh2.cpp"
#include "../../../V2_6_X_Code/src/devices/own/EnvSensorBme280.cpp"
#include "../../../V2_6_X_Code/src/devices/own/FuelGaugeMax17048.cpp"
#include "../../../V2_6_X_Code/src/devices/own/FlashW25Q.cpp"
#include "../../../V2_6_X_Code/src/devices/own/RadioSubGhz.cpp"

#if CHIPSAT_BOARD != CHIPSAT_BOARD_V272
#error "sleep_floor needs the 2.7.2 GPS switch: on 2.7.1 the GPS runs at about 25 mA until told to sleep"
#endif

using ChipSatPlatform::Status;
using namespace ChipSatConfig;
using namespace ChipSatConstants;

ChipSatPlatform::System chipSystem;
ChipSatPlatform::I2cBus i2cBus;
ChipSatPlatform::Uart console(ChipSatPlatform::UartPort::Console);

ChipSatDevices::Radio radio(chipSystem);
ChipSatDevices::Flash flash(chipSystem);
ChipSatDevices::FuelGauge fuelGauge(i2cBus, chipSystem);
ChipSatDevices::EnvSensor envSensor(i2cBus, chipSystem);
ChipSatDevices::Imu imu(i2cBus, chipSystem);

// The hub keeps its own processor running while it has something for us, its INT low, so whatever it
// sent after the sleep command has to be read before it really sleeps
static void drainImu()
{
  for (uint8_t i = 0; i < 20 && chipSystem.imuIntLow(); ++i) {
    imu.drainAsleep();
  }
}

static void step(const char *what, Status status)
{
  LOG_I(Boot, "step") {
    line.field("part", what);
    line.field("ok", status == Status::Ok);
    line.field("ms", chipSystem.nowMs());
  }
}

void setup()
{
  // R34 already holds the GPS switch open from reset; driven low too, so nothing can float it
  pinMode(kGpsPowerPin, OUTPUT);
  digitalWrite(kGpsPowerPin, LOW);
  chipSystem.releaseUnusedPins();

  console.begin(kConsoleBaud);
  ChipSatLog::begin(console, chipSystem);
  LOG_I(Boot, "sleepfloor") { line.field("board", CHIPSAT_BOARD); }

  step("radio", radio.begin());
  step("radiosleep", radio.sleep());
  step("flash", flash.begin());
  step("flashsleep", flash.pause());   // deep power-down

  i2cBus.begin(kI2cSdaPin, kI2cSclPin);
  pinMode(kLedPin, OUTPUT);   // after the bus, Wire would take PA9 otherwise
  digitalWrite(kLedPin, LOW);

  step("gauge", fuelGauge.begin());
  step("baro", envSensor.begin());   // forced mode, asleep between conversions
  step("imu", imu.begin(1000));      // 1 Hz, the quiet ground rate, never the 20 Hz stream here
  step("imusleep", imu.sleep());     // arms the stability detector as a parked board does
  // At the firmware's 32 ms the detector reported every 62 ms on the wake channel, and the hub ran at
  // about 6 mA (found 2026-12-15: the current fell only with the IMU held in reset). Once a second
  // instead, still a wake sensor
  step("detector1s", ChipSatDevices::sendSetFeature(i2cBus, kSh2StabilityDetector, kSh2FeatureWake | kSh2FeatureAlwaysOn, 1000000));

  // Each detector report pulls INT low: about three in these 3 s at 1 s, about 50 at 32 ms
  uint16_t lows = 0;
  bool wasLow = false;
  for (const uint32_t until = millis() + 3000; static_cast<int32_t>(millis() - until) < 0;) {
    const bool low = chipSystem.imuIntLow();
    lows += low && !wasLow;
    wasLow = low;
    if (low) {
      imu.drainAsleep();
    }
    delay(2);
  }
  LOG_I(Boot, "imucheck") { line.field("intlows", lows); }
  const bool intBefore = chipSystem.imuIntLow();
  drainImu();
  const bool intAfter = chipSystem.imuIntLow();
  chipSystem.watchImuInt(true);

  // A flash through the probe leaves debug in Stop on until a power cycle, and that keeps the clocks
  // running in Stop1
  DBGMCU->CR &= ~(DBGMCU_CR_DBG_SLEEP | DBGMCU_CR_DBG_STOP | DBGMCU_CR_DBG_STANDBY);
  HAL_SuspendTick();
  SCB->ICSR = SCB_ICSR_PENDSTCLR_Msk;
  // anything still pending here ends every Stop1 at once
  LOG_I(Boot, "asleep") {
    line.field("ms", chipSystem.nowMs());
    line.field("imuintlow", intBefore);
    line.field("afterdrain", intAfter);
    line.fieldHex("pending0", NVIC->ISPR[0], 8);
    line.fieldHex("pending1", NVIC->ISPR[1], 8);
    line.fieldHex("pending2", NVIC->ISPR[2], 8);
  }
  console.flush();
}

void loop()
{
  // A tick left pending ends the WFI at once
  SCB->ICSR = SCB_ICSR_PENDSTCLR_Msk;
  HAL_PWREx_EnterSTOP1Mode(PWR_STOPENTRY_WFI);
  // Only the IMU's INT wakes it. Back on the core's clock for the bus, read what the hub has, sleep again
  SystemClock_Config();
  HAL_ResumeTick();
  drainImu();
  HAL_SuspendTick();
}
