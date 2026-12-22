#include <Arduino.h>
#include "../../config.h"
#include "../../constants.h"

#if CHIPSAT_GAUGE_DRIVER == CHIPSAT_DRIVER_OWN

#include "../FuelGauge.h"
#include "../../log/Log.h"

namespace ChipSatDevices
{

using ChipSatPlatform::Status;
using namespace ChipSatConfig;
using namespace ChipSatConstants;

FuelGauge::FuelGauge(ChipSatPlatform::I2cBus &bus, ChipSatPlatform::System &system)
  : bus_(bus), system_(system)
{
}

Status FuelGauge::read16(uint8_t reg, uint16_t &value)
{
  uint8_t rx[2] = {0, 0};
  const Status status = bus_.writeThenRead(kGaugeAddress, &reg, 1, rx, sizeof rx);
  if (status != Status::Ok) {
    return status;
  }
  value = static_cast<uint16_t>(rx[0]) << 8 | rx[1];
  return Status::Ok;
}

Status FuelGauge::write16(uint8_t reg, uint16_t value)
{
  const uint8_t tx[3] = {reg, static_cast<uint8_t>(value >> 8), static_cast<uint8_t>(value)};
  return bus_.write(kGaugeAddress, tx, sizeof tx);
}

// One try. True when the gauge answered with the right version
bool FuelGauge::start()
{
  lastStartMs_ = system_.nowMs();

  uint16_t version = 0;
  if (bus_.probe(kGaugeAddress) != Status::Ok || read16(kGaugeRegVersion, version) != Status::Ok ||
      (version & kGaugeVersionMask) != kGaugeVersionValue) {
    return false;
  }
  ready_ = true;

  // The gauge tracks the cell over time. A power-up reading is taken under whatever load we are
  // drawing, so only clear the flag on a real power-up and leave a warm reboot's estimate alone
  uint16_t status = 0;
  const bool statusOk = read16(kGaugeRegStatus, status) == Status::Ok;
  const bool poweredUp = statusOk && ((status >> 8) & kGaugeStatusResetIndicator) != 0;
  if (poweredUp) {
    write16(kGaugeRegStatus, status & ~(static_cast<uint16_t>(kGaugeStatusResetIndicator) << 8));
  }
  // Every start, since a POR puts both back: hibernate off, so VCELL is converted every 250 ms and
  // not every 45 s, about 20 uA more parked (datasheet figures from memory, not measured here). The
  // low alert at kDiedUnderLoadV, the high one off
  write16(kGaugeRegHibrt, 0x0000);
  write16(kGaugeRegValrt, static_cast<uint16_t>(static_cast<uint16_t>(kDiedUnderLoadV / 0.02f + 0.5f) << 8 | 0xFF));

  LOG_I(Soc, "init") {
    line.field("ok", true);
    line.fieldHex("ver", version, 4);
    line.field("powerup", poweredUp);
  }
  return true;
}

// One try only, read() tries again every kGaugeRetryMs
Status FuelGauge::begin()
{
  LOG_I(Soc, "start");
  if (start()) {
    // The latch the last run left, then cleared for this one. ALRT goes with it, or the pin stays
    // low (not wired on these boards as far as we know)
    uint16_t status = 0;
    uint16_t config = 0;
    if (read16(kGaugeRegStatus, status) == Status::Ok) {
      diedUnderLoad_ = ((status >> 8) & kGaugeStatusVoltageLow) != 0;
      write16(kGaugeRegStatus, status & ~(static_cast<uint16_t>(kGaugeStatusVoltageLow) << 8));
    }
    if (read16(kGaugeRegConfig, config) == Status::Ok) {
      write16(kGaugeRegConfig, config & ~kGaugeConfigAlert);
    }
    return Status::Ok;
  }
  LOG_E(Soc, "init") {
    line.field("ok", false);
    line.field("retryms", kGaugeRetryMs);
  }
  return Status::NoAck;
}

// no POR, it would wipe the gauge's model of the cell
bool FuelGauge::restart()
{
  ready_ = false;
  data_.valid = false;
  return start();
}

Status FuelGauge::read()
{
  // An absent gauge only costs one unanswered address here
  const uint32_t nowMs = system_.nowMs();
  if (!ready_ && nowMs - lastStartMs_ >= sensorRetryMs(nowMs, kGaugeRetryMs)) {
    start();
  }
  if (!ready_) {
    data_.valid = false;
    LOG_W(Soc, "refused") {
      line.field("call", "read");
      line.field("ready", false);
    }
    return Status::NotReady;
  }

  uint16_t raw = 0;
  const Status status = read16(kGaugeRegSoc, raw);
  if (status != Status::Ok) {
    // A failed transfer stays a failure. The old value keeps its place in the packet, marked invalid
    data_.valid = false;
    rawPercent_ = 0.0f;
    LOG_W(Soc, "read") {
      line.field("ok", false);
      line.field("reason", "bus");
    }
    return status;
  }

  const float percentage = static_cast<float>(raw) / 256.0f;
  rawPercent_ = percentage;

  // The cell voltage too, for the console. Read second, so a gauge that answers
  // the first and not this one is still a failed read with the old values marked invalid
  uint16_t rawVolts = 0;
  const Status voltsStatus = read16(kGaugeRegVcell, rawVolts);
  if (voltsStatus != Status::Ok) {
    data_.valid = false;
    rawPercent_ = 0.0f;
    LOG_W(Soc, "read") {
      line.field("ok", false);
      line.field("reason", "vcell");
    }
    return voltsStatus;
  }
  data_.cellVoltage = static_cast<float>(rawVolts) * 78.125e-6f;

  // what the parked wake interval is chosen from (FlightController::chooseParkedWake)
  uint16_t rawRate = 0;
  const Status rateStatus = read16(kGaugeRegCrate, rawRate);
  if (rateStatus != Status::Ok) {
    data_.valid = false;
    rawPercent_ = 0.0f;
    LOG_W(Soc, "read") {
      line.field("ok", false);
      line.field("reason", "crate");
    }
    return rateStatus;
  }
  data_.chargeRatePctPerHour = static_cast<int16_t>(rawRate) * kGaugeCratePctPerHour;

  // constrain is a macro that evaluates its args twice, keep it on a local
  data_.cellPercentage = constrain(percentage, 0.0f, 100.0f);
  data_.updatedMs = system_.nowMs();
  data_.valid = true;
  return Status::Ok;
}

Status FuelGauge::readVolts(float &volts)
{
  if (!ready_) {
    return Status::NotReady;
  }
  uint16_t raw = 0;
  const Status status = read16(kGaugeRegVcell, raw);
  if (status == Status::Ok) {
    volts = static_cast<float>(raw) * 78.125e-6f;
  }
  return status;
}

} // namespace ChipSatDevices

#endif
