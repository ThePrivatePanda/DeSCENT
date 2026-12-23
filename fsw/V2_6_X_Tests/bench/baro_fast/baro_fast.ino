// The barometer as fast as it converts, nothing else: no radio, no flash, no GPS handling.
// Registers and compensation straight from the BME280 datasheet (BST-BME280-DS002, 4.2.3 and 5.4),
// no library. Forced mode at x1 with the filter off is about 6 ms a conversion (appendix B), so every
// line is a fresh reading. Console PB7/PB6 at 115200:
//   ms  pascals  celsius  metres
#include <Wire.h>
#include "../../../V2_6_X_Code/src/constants.h"

HardwareSerial console(PB7, PB6);

constexpr uint8_t kAddress = 0x77;
using ChipSatConstants::kImuResetPin;   // the IMU has held SCL low after a reset before
constexpr float kSeaLevelPa = 101325.0f;

uint16_t digT1, digP1;
int16_t digT2, digT3, digP2, digP3, digP4, digP5, digP6, digP7, digP8, digP9;

bool readBytes(uint8_t reg, uint8_t *out, uint8_t n)
{
  Wire.beginTransmission(kAddress);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0 || Wire.requestFrom(kAddress, n) != n) {
    return false;
  }
  for (uint8_t i = 0; i < n; i++) {
    out[i] = Wire.read();
  }
  return true;
}

void writeByte(uint8_t reg, uint8_t value)
{
  Wire.beginTransmission(kAddress);
  Wire.write(reg);
  Wire.write(value);
  Wire.endTransmission();
}

void setup()
{
  console.begin(115200);
  delay(300);
  console.println();

  pinMode(kImuResetPin, OUTPUT);
  digitalWrite(kImuResetPin, LOW);
  delay(10);
  digitalWrite(kImuResetPin, HIGH);

  Wire.setSDA(PA15);
  Wire.setSCL(PB15);
  Wire.begin();
  Wire.setClock(400000);

  uint8_t id = 0, c[24];
  const bool ok = readBytes(0xD0, &id, 1) && readBytes(0x88, c, 24);
  digT1 = c[1] << 8 | c[0];  digT2 = c[3] << 8 | c[2];   digT3 = c[5] << 8 | c[4];
  digP1 = c[7] << 8 | c[6];  digP2 = c[9] << 8 | c[8];   digP3 = c[11] << 8 | c[10];
  digP4 = c[13] << 8 | c[12]; digP5 = c[15] << 8 | c[14]; digP6 = c[17] << 8 | c[16];
  digP7 = c[19] << 8 | c[18]; digP8 = c[21] << 8 | c[20]; digP9 = c[23] << 8 | c[22];
  writeByte(0xF2, 0x00);   // humidity off
  writeByte(0xF5, 0x00);   // filter off
  console.print("baro_fast ok=");
  console.print(ok);
  console.print(" chip_id=0x");
  console.println(id, HEX);   // 0x60 is a BME280
  console.println("ms pascals celsius metres");
}

void loop()
{
  writeByte(0xF4, 0b00100101);   // temperature x1, pressure x1, forced
  uint8_t status = 0x08;
  while (readBytes(0xF3, &status, 1) && (status & 0x08)) {
  }
  uint8_t d[6];
  if (!readBytes(0xF7, d, 6)) {
    console.println("read failed");
    return;
  }
  const int32_t adcP = (int32_t)d[0] << 12 | (int32_t)d[1] << 4 | d[2] >> 4;
  const int32_t adcT = (int32_t)d[3] << 12 | (int32_t)d[4] << 4 | d[5] >> 4;

  int32_t v1 = ((((adcT >> 3) - ((int32_t)digT1 << 1))) * digT2) >> 11;
  int32_t v2 = (((((adcT >> 4) - (int32_t)digT1) * ((adcT >> 4) - (int32_t)digT1)) >> 12) * digT3) >> 14;
  const int32_t tFine = v1 + v2;
  const float celsius = ((tFine * 5 + 128) >> 8) / 100.0f;

  int64_t p1 = (int64_t)tFine - 128000;
  int64_t p2 = p1 * p1 * digP6 + ((p1 * digP5) << 17) + ((int64_t)digP4 << 35);
  p1 = ((p1 * p1 * digP3) >> 8) + ((p1 * digP2) << 12);
  p1 = ((((int64_t)1) << 47) + p1) * digP1 >> 33;
  if (p1 == 0) {
    return;
  }
  int64_t p = 1048576 - adcP;
  p = (((p << 31) - p2) * 3125) / p1;
  p1 = ((int64_t)digP9 * (p >> 13) * (p >> 13)) >> 25;
  p2 = ((int64_t)digP8 * p) >> 19;
  const float pascals = (((p + p1 + p2) >> 8) + ((int64_t)digP7 << 4)) / 256.0f;

  console.print(millis());
  console.print(' ');
  console.print(pascals, 1);
  console.print(' ');
  console.print(celsius, 2);
  console.print(' ');
  console.println(44330.0f * (1.0f - powf(pascals / kSeaLevelPa, 0.1903f)), 2);
}
