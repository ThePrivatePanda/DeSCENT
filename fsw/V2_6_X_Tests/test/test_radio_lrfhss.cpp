// Our radio driver sending LR-FHSS, on a fake HAL and a fake radio that hops the way the datasheet says:
// at each hop it takes the length and the frequency out of the 16-entry table as it stands. So a
// refill in the wrong slot, or too late, is a hop on the wrong frequency here too. On a laptop.
//   for b in 1 2; do g++ -std=gnu++17 -Wall -Wextra -Itest/mock -I../V2_6_X_Code/src -DCHIPSAT_DOWNLINK=2 -DCHIPSAT_BOARD=$b test/test_radio_lrfhss.cpp ../V2_6_X_Code/src/devices/own/LrFhss.cpp ../V2_6_X_Code/src/Settings.cpp ../V2_6_X_Code/src/app/Telemetry.cpp ../V2_6_X_Code/src/log/Log.cpp -o /tmp/radiofhss$b && /tmp/radiofhss$b; done
#include <Arduino.h>
#include <cstdio>
#include <cstring>
#include <map>
#include <vector>

// The HAL's names the driver uses, the values stm32wlxx_hal_subghz.h's
enum HAL_StatusTypeDef { HAL_OK, HAL_ERROR, HAL_BUSY };
enum SUBGHZ_RadioSetCmd_t {
  RADIO_SET_SLEEP = 0x84, RADIO_SET_STANDBY = 0x80, RADIO_SET_TX = 0x83, RADIO_SET_PACKETTYPE = 0x8A,
  RADIO_SET_RFFREQUENCY = 0x86, RADIO_SET_TXPARAMS = 0x8E, RADIO_SET_PACONFIG = 0x95, RADIO_SET_BUFFERBASEADDRESS = 0x8F,
  RADIO_SET_MODULATIONPARAMS = 0x8B, RADIO_SET_PACKETPARAMS = 0x8C, RADIO_CFG_DIOIRQ = 0x08, RADIO_CLR_IRQSTATUS = 0x02,
  RADIO_CALIBRATE = 0x89, RADIO_CALIBRATEIMAGE = 0x98, RADIO_SET_REGULATORMODE = 0x96, RADIO_SET_TCXOMODE = 0x97,
  RADIO_SET_TXFALLBACKMODE = 0x93, RADIO_SET_RFSWITCHMODE = 0x9D, RADIO_CLR_ERROR = 0x07
};
enum SUBGHZ_RadioGetCmd_t { RADIO_GET_STATUS = 0xC0, RADIO_GET_PACKETTYPE = 0x11, RADIO_GET_IRQSTATUS = 0x12 };
struct SUBGHZ_HandleTypeDef
{
  struct { uint32_t BaudratePrescaler; } Init;
  uint32_t ErrorCode;
};
#define HAL_SUBGHZ_ERROR_NONE 0
#define HAL_SUBGHZ_ERROR_TIMEOUT 1
#define SUBGHZSPI_BAUDRATEPRESCALER_4 8
#define SUBGHZ_Radio_IRQn 50
#define __HAL_RCC_SUBGHZSPI_CLK_ENABLE()

static uint32_t fakeNow = 0;
static uint32_t millis() { return fakeNow; }

struct Chip
{
  std::map<int, std::vector<uint8_t>> commands;   // the last of each
  uint8_t registers[0x1000];
  uint8_t buffer[256];
  uint16_t flags;
  uint32_t carrier;
  bool irqOn;
  bool inHandler;
  bool sending;
  int trespasses;   // SPI from outside the handler while a packet is on air and the interrupt on
  bool stuck;       // every call fails, as the HAL does once it has timed out
  uint32_t txFromMs;
  int hop;          // on air
  int unsafe;       // entries written while on air or next
};
static Chip chip;

static HAL_StatusTypeDef spi()
{
  chip.trespasses += chip.sending && chip.irqOn && !chip.inHandler ? 1 : 0;
  return chip.stuck ? HAL_ERROR : HAL_OK;
}

static HAL_StatusTypeDef HAL_SUBGHZ_DeInit(SUBGHZ_HandleTypeDef *) { chip.sending = false; return HAL_OK; }
static HAL_StatusTypeDef HAL_SUBGHZ_Init(SUBGHZ_HandleTypeDef *handle) { handle->ErrorCode = 0; return HAL_OK; }
static HAL_StatusTypeDef HAL_SUBGHZ_ExecSetCmd(SUBGHZ_HandleTypeDef *handle, SUBGHZ_RadioSetCmd_t opcode, uint8_t *params, uint16_t length)
{
  const HAL_StatusTypeDef result = spi();
  handle->ErrorCode = result == HAL_OK ? 0 : HAL_SUBGHZ_ERROR_TIMEOUT;
  chip.commands[opcode].assign(params, params + length);
  if (opcode == RADIO_CLR_IRQSTATUS) {
    chip.flags &= static_cast<uint16_t>(~(params[0] << 8 | params[1]));
  } else if (opcode == RADIO_SET_TX) {
    chip.sending = true;
    chip.txFromMs = fakeNow;
  } else if (opcode == RADIO_SET_STANDBY) {
    chip.sending = false;
  } else if (opcode == RADIO_SET_RFFREQUENCY) {
    chip.carrier = static_cast<uint32_t>(params[0]) << 24 | params[1] << 16 | params[2] << 8 | params[3];
  }
  return result;
}
static HAL_StatusTypeDef HAL_SUBGHZ_ExecGetCmd(SUBGHZ_HandleTypeDef *, SUBGHZ_RadioGetCmd_t opcode, uint8_t *reply, uint16_t)
{
  const HAL_StatusTypeDef result = spi();
  if (opcode == RADIO_GET_IRQSTATUS) {
    reply[0] = static_cast<uint8_t>(chip.flags >> 8);
    reply[1] = static_cast<uint8_t>(chip.flags);
  } else {
    reply[0] = opcode == RADIO_GET_PACKETTYPE ? chip.commands[RADIO_SET_PACKETTYPE][0] : 0x22;
  }
  return result;
}
static HAL_StatusTypeDef HAL_SUBGHZ_WriteRegisters(SUBGHZ_HandleTypeDef *, uint16_t address, uint8_t *data, uint16_t length)
{
  if (chip.inHandler) {
    const int slot = (address - 0x0388) / 6;
    chip.unsafe += slot == chip.hop % 16 || slot == (chip.hop + 1) % 16 ? 1 : 0;
  }
  memcpy(chip.registers + address, data, length);
  return spi();
}
static HAL_StatusTypeDef HAL_SUBGHZ_ReadRegisters(SUBGHZ_HandleTypeDef *, uint16_t address, uint8_t *data, uint16_t length)
{
  memcpy(data, chip.registers + address, length);
  return spi();
}
static HAL_StatusTypeDef HAL_SUBGHZ_WriteBuffer(SUBGHZ_HandleTypeDef *, uint8_t offset, uint8_t *data, uint16_t length)
{
  memcpy(chip.buffer + offset, data, length);
  return spi();
}
static int irqPriority = -1;
static void HAL_NVIC_SetPriority(int, uint32_t priority, uint32_t) { irqPriority = static_cast<int>(priority); }
static void HAL_NVIC_EnableIRQ(int) { chip.irqOn = true; }
static void HAL_NVIC_DisableIRQ(int) { chip.irqOn = false; }
static void NVIC_DisableIRQ(int) { chip.irqOn = false; }
static void HAL_NVIC_ClearPendingIRQ(int) {}
void pinMode(uint32_t, uint32_t) {}
void digitalWrite(uint32_t, uint32_t) {}

#include "devices/own/RadioSubGhz.cpp"

namespace ChipSatPlatform
{
Uart::Uart(UartPort port) : port_(port) {}
size_t Uart::write(const uint8_t *, size_t length) { return length; }
size_t Uart::write(const char *text) { return strlen(text); }
uint32_t System::nowMs() const { return fakeNow; }
void System::waitMs(uint32_t ms) const { fakeNow += ms; }
}

using namespace ChipSatDevices;

static int failures = 0, checks = 0;
static void check(bool ok, const char *what)
{
  ++checks;
  failures += ok ? 0 : 1;
  printf("%s %s\n", ok ? "ok  " : "FAIL", what);
}

struct Sent
{
  std::vector<LrFhss::Hop> hops;   // what went on air, out of the table
  uint32_t doneMs = 0;             // when transmitDone first said so, 0 never
};

// The packet on air, a millisecond at a time: the driver's interrupt unless it is held off, main
// asking transmitDone. missTxDone: the radio never raises it
static Sent send(Radio &radio, uint32_t holdFromMs, uint32_t holdToMs, bool missTxDone, uint32_t forMs)
{
  const auto entry = [](uint8_t hop) {
    const uint8_t *at = chip.registers + 0x0388 + 6 * (hop % 16);
    const uint32_t word = static_cast<uint32_t>(at[2]) << 24 | at[3] << 16 | at[4] << 8 | at[5];
    return LrFhss::Hop{static_cast<uint16_t>(at[0] << 8 | at[1]), static_cast<int32_t>(word - chip.carrier)};
  };
  Sent sent;
  const uint8_t count = chip.registers[0x0387];
  sent.hops.push_back(entry(0));
  double nextMs = sent.hops[0].symbols * 2.048;
  bool over = false;
  for (uint32_t ms = 0; ms < forMs; ++ms) {
    fakeNow = chip.txFromMs + ms;
    chip.hop = static_cast<int>(sent.hops.size()) - 1;
    if (!over && ms >= nextMs) {
      if (sent.hops.size() == count) {
        over = true;
        chip.flags |= missTxDone ? 0 : 0x0001;
      } else {
        chip.flags |= 0x4000;
        sent.hops.push_back(entry(static_cast<uint8_t>(sent.hops.size())));
        ++chip.hop;
        nextMs += sent.hops.back().symbols * 2.048;
      }
    }
    const std::vector<uint8_t> &dio = chip.commands[RADIO_CFG_DIOIRQ];
    if ((chip.flags & (dio[2] << 8 | dio[3])) != 0 && chip.irqOn && (ms < holdFromMs || ms >= holdToMs)) {
      chip.inHandler = true;
      SUBGHZ_Radio_IRQHandler();
      chip.inHandler = false;
    }
    if (radio.transmitDone()) {
      sent.doneMs = ms;
      break;
    }
  }
  return sent;
}

static bool asPlanned(const Sent &sent, const LrFhss::Config &config)
{
  LrFhss::Hop plan[LrFhss::kMaxHops];
  const uint8_t count = LrFhss::planHops(config, 55, plan);
  bool same = sent.hops.size() == count;
  for (size_t i = 0; same && i < count; ++i) {
    same = sent.hops[i].symbols == plan[i].symbols && sent.hops[i].steps == plan[i].steps;
  }
  return same;
}

int main()
{
  ChipSatPlatform::System system;
  Radio radio(system);
  auto &settings = const_cast<ChipSatSettings::Settings &>(ChipSatSettings::active());
  settings.csid = 12;
  memcpy(chip.registers + 0x0320, "SX1261", 6);   // begin checks who answers
  uint8_t payload[55];
  for (size_t i = 0; i < sizeof payload; ++i) {
    payload[i] = static_cast<uint8_t>(i * 37 + 5);
  }

  check(radio.begin() == ChipSatPlatform::Status::Ok && chip.commands[RADIO_SET_PACKETTYPE] == std::vector<uint8_t>{0x03} &&
        chip.commands[RADIO_SET_PACKETPARAMS] == std::vector<uint8_t>(9, 0) &&
        chip.commands[RADIO_SET_MODULATIONPARAMS] == std::vector<uint8_t>{0x20, 0, 0, 0x0B, 0, 0, 0, 0} &&
        chip.commands[RADIO_CFG_DIOIRQ] == std::vector<uint8_t>{0x42, 0x01, 0x40, 0x01, 0, 0, 0, 0} &&
        chip.carrier == 0x39300000 && irqPriority > 2 && !chip.irqOn,
        "begin: LR-FHSS packets at 488 bit/s, TxDone and the hops on DIO1, 915 MHz, the interrupt under I2C and still off");

  // the two presets, then the longest and shortest packets there are
  const LrFhss::Format formats[4] = {LrFhss::presetFormat(1, 12), LrFhss::presetFormat(2, 12),
                                     {LrFhss::CodingRate::Third, 9, true, 4, true, 0, true},
                                     {LrFhss::CodingRate::FiveSixths, 0, true, 1, false, 1, false}};
  for (const LrFhss::Format &format : formats) {
    settings.fhss = format;
    unsigned int wrong = 0, late = 0;
    for (uint16_t counter = 0; counter < 40; ++counter) {
      radio.setPacketCounter(counter);
      const LrFhss::Config config = LrFhss::packetConfig(format, 12, counter);
      uint8_t frame[LrFhss::kMaxFrameBytes];
      const size_t bytes = LrFhss::buildFrame(config, payload, sizeof payload, frame);
      const bool started = radio.startTransmit(payload, sizeof payload) == ChipSatPlatform::Status::Ok;
      const bool loaded = memcmp(chip.buffer, frame, bytes) == 0 && chip.registers[0x0385] == 1 && chip.registers[0x0386] == bytes;
      // the interrupt held off for up to a second, somewhere else each time
      const Sent sent = send(radio, counter * 90U, counter * 90U + counter * 25U, false, 5000);
      const bool finished = radio.finishTransmit() == ChipSatPlatform::Status::Ok;
      wrong += started && loaded && finished && asPlanned(sent, config) ? 0 : 1;
      late += sent.doneMs >= radio.timeOnAirMs(55) && sent.doneMs <= radio.timeOnAirMs(55) + counter * 25U + 2 ? 0 : 1;
      radio.sleep();
      fakeNow += 1000;
    }
    printf("     40 packets of %u hops and %u ms, %u wrong, %u with TxDone at another time\n", chip.registers[0x0387], radio.timeOnAirMs(55), wrong, late);
    check(wrong == 0 && late == 0, "every hop on air as planned, the interrupt up to a second late, and TxDone ends the packet");
  }
  settings.fhss = LrFhss::presetFormat(2, 12);
  check(chip.unsafe == 0, "no table entry written while its hop is on air or next");
  check(chip.trespasses == 0, "nothing but the interrupt handler on the SPI while a packet is on air");

  radio.startTransmit(payload, sizeof payload);
  Sent sent = send(radio, 0, 0, true, 3900);
  check(sent.doneMs == 0 && radio.finishTransmit() != ChipSatPlatform::Status::Ok && !chip.irqOn && !chip.sending,
        "TxDone never raised: never done, and finishTransmit fails with the radio stopped and the interrupt off");

  check(radio.begin() == ChipSatPlatform::Status::Ok && radio.startTransmit(payload, sizeof payload) == ChipSatPlatform::Status::Ok,
        "set up again, it sends");
  chip.stuck = true;
  sent = send(radio, 0, 0, false, 3900);
  check(sent.doneMs > 230 && sent.doneMs < 240 && !chip.irqOn && radio.finishTransmit() != ChipSatPlatform::Status::Ok,
        "an SPI failure in the handler ends the packet at once, the interrupt off, and finishTransmit says so");
  chip.stuck = false;
  check(radio.begin() == ChipSatPlatform::Status::Ok, "and begin recovers it");

  printf("%s: %d checks, %d failed\n", failures ? "FAILED" : "PASSED", checks, failures);
  return failures ? 1 : 0;
}
