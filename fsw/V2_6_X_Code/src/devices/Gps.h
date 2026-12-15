#pragma once

#include <stdint.h>
#include "../platform/Status.h"
#include "../platform/System.h"
#include "../platform/Uart.h"
#include "SensorData.h"

namespace ChipSatDevices
{

// MAX-M10S on LPUART1. Configured at boot and again when the settings look lost, in software standby
// once landed with a fix held. Which driver is behind this is picked by CHIPSAT_GPS_DRIVER in config.h
class Gps
{
public:
  Gps(ChipSatPlatform::Uart &port, ChipSatPlatform::System &system);

  // The port has to be open already
  ChipSatPlatform::Status begin();

  // Ok only with a trusted 3D fix, received within kGpsPvtMaxAgeMs
  ChipSatPlatform::Status read();

  // Call often, the port buffers 64 bytes
  void service();

  bool ready() const { return ready_; }
  const ChipSatSensors::GPSData &data() const { return data_; }

  // For logging, kept from the last position so nothing has to ask the receiver again
  uint8_t fixType() const { return fixType_; }
  uint8_t satellites() const { return satellites_; }
  bool llhChecked() const { return llhChecked_; }

  // UTC from the receiver, which it has before it has a position. utcValid() only goes true once the
  // receiver calls its own time fully resolved. utcUptimeMs() is when the frame carrying it started
  // arriving, so the two can be lined up
  bool utcValid() const { return utcValid_; }
  uint32_t utcEpoch() const { return utcEpoch_; }      // seconds since 1970
  int32_t utcNano() const { return utcNano_; }         // the fraction of that second
  uint32_t utcAccNs() const { return utcAccNs_; }      // the receiver's own error estimate

  // The UTC time of day on its own, which the receiver has before it knows the date and before any
  // position: all that anything repeating within a day needs. Milliseconds since midnight
  bool timeOfDayValid() const { return timeOfDayValid_; }
  uint32_t timeOfDayMs() const { return timeOfDayMs_; }
  uint32_t timeOfDayUptimeMs() const { return timeOfDayUptimeMs_; }   // when its frame started arriving
  uint8_t utcBits() const { return utcBits_; }         // its validity bits, kept as they came
  uint32_t utcUptimeMs() const { return utcUptimeMs_; }
  bool invalidLlh() const { return invalidLlh_; }

  // for the watchdog, fix or no fix
  bool pvtSeen() const { return pvtSeen_; }
  uint32_t lastPvtMs() const { return lastPvtMs_; }
  bool byteSeen() const { return byteSeen_; }
  uint32_t lastByteMs() const { return lastByteMs_; }
  void restartPort();   // UART closed and opened, settings resent without waiting for acks
  void hotStart();      // UBX-CFG-RST, nothing cleared, not acknowledged

  // 2.7.2: closes the GPS power switch. Called before the port opens, because an open port holds
  // its TX high and would feed an unpowered receiver through its RX pin. Does nothing on 2.7.1
  void powerOn();

  // 2.7.1: UBX-RXM-PMREQ, software standby until a byte on its RX. 2.7.2: the port closed and the
  // power switched off. Either way nothing is written to it until wake(), and positions and time
  // go invalid
  void standby();
  bool inStandby() const { return standby_; }
  // 2.7.1: a byte to wake it. 2.7.2: power and the port back on. Then one setting until it is acked,
  // then all of them. Ok once it answered, and back to normal either way
  ChipSatPlatform::Status wake();

private:
  bool configureAirborne();
  bool configureNormalContinuous();

  // only the own driver uses these, the library one leaves them undefined
  void sendUbx(uint8_t cls, uint8_t id, const uint8_t *payload, uint16_t length);
  bool readUbx(uint32_t deadlineMs);
  bool waitForUbx(uint8_t cls, uint8_t id, uint16_t maxWaitMs);
  void sendKey(uint32_t key, uint32_t value, uint8_t valueBytes);
  bool setKey(uint32_t key, uint32_t value, uint8_t valueBytes);
  void resendConfig();
  void clearStoredPosition();
  bool configureOutput();
  void takePvt();
  void takeUtc();

  ChipSatPlatform::Uart &port_;
  ChipSatPlatform::System &system_;
  ChipSatSensors::GPSData data_;
  bool ready_ = false;

  bool rateOkay_ = false;
  bool navOkay_ = false;
  bool modeOkay_ = false;
  bool outputOkay_ = false;
  bool pvtSeen_ = false;
  uint32_t lastPvtMs_ = 0;
  bool byteSeen_ = false;
  uint32_t lastByteMs_ = 0;
  uint32_t lastConfigMs_ = 0;
  bool inRange_ = true;
  bool utcValid_ = false;
  uint32_t utcEpoch_ = 0;
  int32_t utcNano_ = 0;
  uint32_t utcAccNs_ = 0;
  uint8_t utcBits_ = 0;
  uint32_t utcUptimeMs_ = 0;
  bool timeOfDayValid_ = false;
  uint32_t timeOfDayMs_ = 0;
  uint32_t timeOfDayUptimeMs_ = 0;
  uint8_t fixType_ = 0;
  bool fixOk_ = false;
  uint8_t satellites_ = 0;
  bool llhChecked_ = false;
  bool invalidLlh_ = false;
  bool standby_ = false;
};

} // namespace ChipSatDevices
