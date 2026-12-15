#include <RadioLib.h>

// The receiver has to match all of these
const float kFrequencyMhz = 915.0;
const uint8_t kBandwidth = RADIOLIB_SX126X_LR_FHSS_BW_1523_4;
const uint8_t kCodingRate = RADIOLIB_SX126X_LR_FHSS_CR_2_3;
const bool kNarrowGrid = false;   // false: 25.4 kHz channels
const uint8_t kHeaderCount = 2;
const uint16_t kHopSequence = 0x13A;
uint8_t kSyncWord[4] = {0x2C, 0x0F, 0x79, 0x95};

const uint8_t kCsid = 254;
const uint32_t kGapMs = 1000;

HardwareSerial console(PB7, PB6);
STM32WLx radio = new STM32WLx_Module();

// PA4/PA5 drive the board's RF switch: both low idle, PA5 high to transmit (HP module)
static const uint32_t rfswitchPins[] = {PA4, PA5, RADIOLIB_NC, RADIOLIB_NC, RADIOLIB_NC};
static const Module::RfSwitchMode_t rfswitchTable[] = {
  {STM32WLx::MODE_IDLE, {LOW, LOW}},
  {STM32WLx::MODE_RX, {HIGH, LOW}},
  {STM32WLx::MODE_TX_HP, {LOW, HIGH}},
  END_OF_MODE_TABLE,
};

uint16_t counter = 0;

void check(int16_t code, const char *step)
{
  if (code != RADIOLIB_ERR_NONE) {
    console.printf("FAIL %s %d\n", step, code);
    while (true) {
    }
  }
}

// CRC-16/CCITT-FALSE, the one the flight software puts on every packet
uint16_t crc16(const uint8_t *data, size_t length)
{
  uint16_t crc = 0xFFFF;
  for (size_t i = 0; i < length; i++) {
    crc ^= data[i] << 8;
    for (int bit = 0; bit < 8; bit++) {
      crc = (crc & 0x8000) ? (crc << 1) ^ 0x1021 : crc << 1;
    }
  }
  return crc;
}

void setup()
{
  console.begin(115200);
  radio.setRfSwitchTable(rfswitchPins, rfswitchTable);
  check(radio.beginLRFHSS(kFrequencyMhz, kBandwidth, kCodingRate, kNarrowGrid, 22, 1.7), "begin");
  // On the WL, DIO2 is the radio's interrupt line, not an RF switch; beginLRFHSS turns it into one
  check(radio.setDio2AsRfSwitch(false), "dio2");
  check(radio.setLrFhssConfig(kBandwidth, kCodingRate, kHeaderCount, kHopSequence), "config");
  check(radio.setSyncWord(kSyncWord, 4), "syncword");
  check(radio.setOutputPower(22), "power");
  // beginLRFHSS leaves the current limit at 60 mA, which would hold 22 dBm back
  check(radio.setCurrentLimit(140), "ocp");
}

void loop()
{
  // The flight packet layout: counter at bytes 48-49, CSID at 50, CRC at 53-54, the rest zero
  uint8_t packet[55] = {0};
  packet[48] = counter;
  packet[49] = counter >> 8;
  packet[50] = kCsid;
  uint16_t crc = crc16(packet, 53);
  packet[53] = crc;
  packet[54] = crc >> 8;

  uint32_t start = millis();
  int16_t code = radio.transmit(packet, 55);   // RadioLib does the hopping until it's sent
  console.printf("TX ctr=%u code=%d ms=%lu\n", counter, code, millis() - start);
  counter++;
  delay(kGapMs);
}
