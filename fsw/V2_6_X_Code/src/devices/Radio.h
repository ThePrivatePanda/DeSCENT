#pragma once

#include <stddef.h>
#include <stdint.h>
#include "../platform/Status.h"
#include "../platform/System.h"

namespace ChipSatDevices
{

// The STM32WL's built in radio, sending LoRa or LR-FHSS (config.h CHIPSAT_DOWNLINK). Setup is split into steps so the caller can log each one
class Radio
{
public:
  explicit Radio(ChipSatPlatform::System &system);

  ChipSatPlatform::Status begin();
  ChipSatPlatform::Status setCurrentLimit();
  float currentLimitMa();   // reads it back over SPI
  ChipSatPlatform::Status setOutputPower();
  // Also puts the current limit back to 60 mA LP / 140 mA HP (DS_SX1261-2 Rev 2.2 Table 5-2)
  ChipSatPlatform::Status applyPaConfig();
  // kLowPowerDbm instead of the settings' power, from this call on, the setup steps above included.
  // Writes the PA rows at once
  ChipSatPlatform::Status setLowPower(bool low);
  bool lowPower() const { return lowPower_; }
  // Another spreading factor from now on, the settings' again when given that. Written at once if the
  // radio is set up, and kept by begin, so a radio set up again mid-copy still sends at it. Leaves the
  // radio in standby. Our driver only (config.h CHIPSAT_PARKED_BURST)
  ChipSatPlatform::Status setSpreadingFactor(uint8_t spreadingFactor);

  // LR-FHSS only: the counter in the packet about to go out, which its hop ID can come from
  void setPacketCounter(uint16_t counter);

  // Transmit in three steps so the caller can do the waiting, see FlightController::transmit
  ChipSatPlatform::Status startTransmit(const uint8_t *data, size_t length);
  bool transmitDone();
  ChipSatPlatform::Status finishTransmit();   // clears the flags, back to standby

  // Warm sleep between packets. The HAL wakes it before any command after (stm32wlxx_hal_subghz.c,
  // SUBGHZ_CheckDeviceReady), startTransmit's standby included
  ChipSatPlatform::Status sleep();
  uint32_t timeOnAirMs(size_t length);
  uint8_t headerType();   // explicit from SF7 up, none below: the receiver cannot read one there

  // Raw codes for logging, RadioLib's or ours depending on the driver
  int16_t lastCode() const { return lastCode_; }
  int16_t ldroCode() const { return ldroCode_; }

private:
  ChipSatPlatform::System &system_;
  int16_t lastCode_ = 0;
  int16_t ldroCode_ = 0;
  bool lowPower_ = false;
};

} // namespace ChipSatDevices
