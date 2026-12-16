// Lists every chip that answers on the sensor bus, every 2 s, and reads the fuel gauge's cell voltage,
// charge and charge rate when it answers. The gauge runs from the cell itself, so a gauge missing from
// the list on a board with a cell means the cell is flat or not connected, or the gauge isn't soldered.
// Both boards: build with -DCHIPSAT_BOARD=1 for 2.7.1. Console PB7/PB6 at 115200

#include <Wire.h>
#include "../../../V2_6_X_Code/src/config.h"
#include "../../../V2_6_X_Code/src/constants.h"

using namespace ChipSatConstants;

HardwareSerial console(kConsoleRxPin, kConsoleTxPin);

constexpr uint8_t kGaugeCrate = 0x16;   // signed, 0.208 %/h a count

const char *name(uint8_t address)
{
  switch (address) {
    case 0x36: return "fuel gauge MAX17048";
    case 0x3A: return "MLX90632 (not fitted on our boards)";
    case 0x4A:
    case 0x4B: return "IMU BNO086";
    case 0x76:
    case 0x77: return "BME280";
    default: return "unknown";
  }
}

bool answers(uint8_t address)
{
  Wire.beginTransmission(address);
  return Wire.endTransmission() == 0;
}

bool readRegister(uint8_t reg, uint16_t &value)
{
  Wire.beginTransmission(kGaugeAddress);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0 || Wire.requestFrom(kGaugeAddress, static_cast<uint8_t>(2)) != 2) {
    return false;
  }
  value = static_cast<uint16_t>(Wire.read() << 8);
  value |= static_cast<uint16_t>(Wire.read());
  return true;
}

void setup()
{
  console.begin(ChipSatConfig::kConsoleBaud);
  // A reflash leaves the IMU as it was, and it has held SCL low before (boards 15 and 18)
  pinMode(kImuResetPin, OUTPUT);
  digitalWrite(kImuResetPin, LOW);
  delay(10);
  pinMode(kImuResetPin, INPUT);
  delay(200);
  pinMode(kI2cSdaPin, INPUT);
  pinMode(kI2cSclPin, INPUT);
  console.printf("i2c_scan board=%s sda=%s scl=%s\n", CHIPSAT_BOARD == CHIPSAT_BOARD_V272 ? "2.7.2" : "2.7.1",
                 digitalRead(kI2cSdaPin) ? "high" : "LOW, held", digitalRead(kI2cSclPin) ? "high" : "LOW, held");
  Wire.setSDA(kI2cSdaPin);
  Wire.setSCL(kI2cSclPin);
  Wire.begin();
  Wire.setClock(100000);
}

void loop()
{
  uint8_t found = 0;
  for (uint8_t address = 0x08; address < 0x78; address++) {
    if (answers(address)) {
      console.printf("  0x%02X %s\n", address, name(address));
      found++;
    }
  }
  uint16_t vcell = 0, soc = 0, crate = 0;
  if (!answers(kGaugeAddress)) {
    console.printf("found=%u gauge=NO ANSWER\n", found);
  } else if (readRegister(kGaugeRegVcell, vcell) && readRegister(kGaugeRegSoc, soc) && readRegister(kGaugeCrate, crate)) {
    // integers: the build's printf (newlib-nano) has no %f
    const unsigned long cellMv = vcell * 78125UL / 1000000UL;
    const unsigned long chargeTenths = soc * 10UL / 256UL;
    const long rateHundredths = static_cast<int16_t>(crate) * 208L / 10L;
    const unsigned long rateAbs = rateHundredths < 0 ? -rateHundredths : rateHundredths;
    console.printf("found=%u gauge=ok cell=%lu mV charge=%lu.%lu %% rate=%s%lu.%02lu %%/h\n", found, cellMv,
                   chargeTenths / 10, chargeTenths % 10, rateHundredths < 0 ? "-" : "", rateAbs / 100,
                   rateAbs % 100);
  } else {
    console.printf("found=%u gauge=answers, read failed\n", found);
  }
  delay(2000);
}
