// The flash log's pages on the laptop, against real logs: every record of the flash_dump printings you
// name goes through LogPageWriter and back out of LogPageReader, and has to come back byte for byte. Then
// the same again as 2.7.2 records, and with the two layouts mixed
//   g++ -std=gnu++17 -Wall -Wextra -Itest/mock -I../V2_6_X_Code/src/app test/test_log_pages.cpp ../V2_6_X_Code/src/app/{FlashLog,Telemetry}.cpp -o /tmp/logpages && /tmp/logpages ~/Documents/descent-rocket-day-logs/2026-12-12/pulls/*/dump.txt
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include "FlashLog.h"

using ChipSatApp::kLogPageSize;
using ChipSatApp::kLogRecordSize;
using ChipSatPlatform::Status;

// FlashLog.cpp links against a chip and a clock, nothing here calls them
namespace ChipSatPlatform
{
uint32_t System::nowMs() const { return 0; }
}

namespace ChipSatDevices
{
Status Flash::read(uint32_t, uint8_t *, size_t) { return Status::NotReady; }
Status Flash::program(uint32_t, const uint8_t *, size_t) { return Status::NotReady; }
Status Flash::startSectorErase(uint32_t) { return Status::NotReady; }
bool Flash::busy() { return false; }
}

static int checks = 0, failures = 0;

static void check(bool ok, const std::string &what)
{
  ++checks;
  if (!ok) {
    ++failures;
  }
  printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
}

// The slots that pass, in the order printed: oldest sector first, the order they were written in
static std::vector<std::vector<uint8_t>> slotsOf(const char *path)
{
  std::vector<std::vector<uint8_t>> slots;
  FILE *file = fopen(path, "r");
  if (file == nullptr) {
    return slots;
  }
  char line[512];
  char hex[129];
  while (fgets(line, sizeof line, file) != nullptr) {
    if (sscanf(line, "raw %*u %*x %128s", hex) != 1 || strlen(hex) != 2 * kLogRecordSize) {
      continue;
    }
    std::vector<uint8_t> slot(kLogRecordSize);
    for (size_t i = 0; i < kLogRecordSize; ++i) {
      unsigned int byte;
      sscanf(&hex[2 * i], "%2x", &byte);
      slot[i] = static_cast<uint8_t>(byte);
    }
    ChipSatApp::LogRecord record;
    if (ChipSatApp::decodeRecord(slot.data(), record)) {
      slots.push_back(slot);
    }
  }
  fclose(file);
  return slots;
}

static void put16(uint8_t *at, uint16_t v)
{
  at[0] = static_cast<uint8_t>(v);
  at[1] = static_cast<uint8_t>(v >> 8);
}

static void put24(uint8_t *at, int32_t e7, double rangeDegrees)
{
  const uint32_t bits = static_cast<uint32_t>(static_cast<int32_t>(round(e7 * 8388608.0 / (rangeDegrees * 1e7))));
  at[0] = static_cast<uint8_t>(bits);
  at[1] = static_cast<uint8_t>(bits >> 8);
  at[2] = static_cast<uint8_t>(bits >> 16);
}

// As a 2.7.2 board would have made them: the position in 24 bits, sun bytes that move with the
// acceleration, the packet's CRC from the sun init. Every other packet only when mixed
static std::vector<std::vector<uint8_t>> asSun(std::vector<std::vector<uint8_t>> records, bool mixed)
{
  bool odd = false;
  for (std::vector<uint8_t> &record : records) {
    if (record[0] != ChipSatApp::kLogTypePacket || (mixed && (odd = !odd))) {
      continue;
    }
    uint8_t *packet = &record[ChipSatApp::kLogPacketOffset];
    int32_t lat, lon;
    memcpy(&lat, packet, 4);
    memcpy(&lon, packet + 4, 4);
    put24(packet, lat, 90.0);
    put24(packet + 3, lon, 180.0);
    packet[6] = packet[16] >> 1;
    packet[7] = packet[18] >> 1;
    put16(packet + 53, ChipSatTelemetry::calculateCRC16(packet, 53, ChipSatConstants::kSunPacketCrcInit));
    put16(&record[ChipSatApp::kLogCrcOffset], ChipSatTelemetry::calculateCRC16(record.data(), ChipSatApp::kLogCrcOffset));
  }
  return records;
}

// The number of pages, 0 if a record didn't come back byte for byte and in order
static size_t throughPages(const std::vector<std::vector<uint8_t>> &records, size_t &sunPages)
{
  std::vector<std::vector<uint8_t>> pages;
    ChipSatApp::LogPageWriter writer;
    for (const std::vector<uint8_t> &record : records) {
      if (!writer.add(record.data())) {
        const uint8_t *page = writer.finish();
        pages.emplace_back(page, page + kLogPageSize);
        writer.clear();
        writer.add(record.data());
      }
    }
    const uint8_t *last = writer.finish();
    pages.emplace_back(last, last + kLogPageSize);

    size_t back = 0;
    size_t same = 0;
    size_t bad = 0;
    sunPages = 0;
    for (const std::vector<uint8_t> &page : pages) {
      ChipSatApp::LogPageReader reader(page.data());
      bad += reader.badSlots();
      sunPages += page[0] == ChipSatApp::kLogTypeSunPage ? 1 : 0;
      uint8_t record[kLogRecordSize];
      while (reader.next(record)) {
        same += back < records.size() && memcmp(record, records[back].data(), kLogRecordSize) == 0 ? 1 : 0;
        ++back;
      }
    }
    return bad == 0 && back == records.size() && same == records.size() ? pages.size() : 0;
}

int main(int argc, char **argv)
{
  size_t allRecords = 0;
  size_t allPages = 0;
  size_t allSunPages = 0;
  for (int i = 1; i < argc; ++i) {
    const std::vector<std::vector<uint8_t>> records = slotsOf(argv[i]);
    if (records.empty()) {
      printf("     %s: no records\n", argv[i]);
      continue;
    }

    size_t sunPages = 0;
    const size_t pages = throughPages(records, sunPages);
    const double perRecord = static_cast<double>(pages * kLogPageSize) / records.size();
    printf("     %s: %zu records in %zu pages, %.1f bytes a record, %.1f min at 20 Hz\n", argv[i], records.size(),
           pages, perRecord, ChipSatConstants::kFlashSize / perRecord / 20 / 60);
    check(pages > 0 && sunPages == 0, std::string(argv[i]) + ": every record back byte for byte, in order, from pages that all pass");

    const size_t asSunPages = throughPages(asSun(records, false), sunPages);
    printf("     as 2.7.2: %zu pages, %.1f bytes a record\n", asSunPages, static_cast<double>(asSunPages * kLogPageSize) / records.size());
    check(asSunPages > 0 && sunPages > 0, "as 2.7.2 records: every one back byte for byte, its packet CRC from the sun init");
    check(throughPages(asSun(records, true), sunPages) > 0, "the two layouts every other packet: every record back byte for byte");
    allRecords += records.size();
    allPages += pages;
    allSunPages += asSunPages;
  }

  if (allRecords > 0) {
    const double perRecord = static_cast<double>(allPages * kLogPageSize) / allRecords;
    printf("     all: %zu records, %.1f bytes a record, %.1f min at 20 Hz (64 byte slots: %.1f); as 2.7.2 %.1f bytes a record\n",
           allRecords, perRecord, ChipSatConstants::kFlashSize / perRecord / 20 / 60, ChipSatConstants::kFlashSize / 64.0 / 20 / 60,
           static_cast<double>(allSunPages * kLogPageSize) / allRecords);
  }
  check(allRecords > 0, "some records to go through");
  printf("%s: %d checks, %d failed\n", failures ? "FAILED" : "PASSED", checks, failures);
  return failures ? 1 : 0;
}
