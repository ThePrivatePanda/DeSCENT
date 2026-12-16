// The flash log's pages on the laptop, against real logs: every record of the flash_dump printings you
// name goes through LogPageWriter and back out of LogPageReader, and has to come back byte for byte
//   g++ -std=gnu++17 -Wall -Wextra -Itest/mock -I../V2_6_X_Code/src/app test/test_log_pages.cpp ../V2_6_X_Code/src/app/{FlashLog,Telemetry}.cpp -o /tmp/logpages && /tmp/logpages ~/Documents/descent-rocket-day-logs/2026-12-12/pulls/*/dump.txt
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

int main(int argc, char **argv)
{
  size_t allRecords = 0;
  size_t allPages = 0;
  for (int i = 1; i < argc; ++i) {
    const std::vector<std::vector<uint8_t>> records = slotsOf(argv[i]);
    if (records.empty()) {
      printf("     %s: no records\n", argv[i]);
      continue;
    }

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
    for (const std::vector<uint8_t> &page : pages) {
      ChipSatApp::LogPageReader reader(page.data());
      bad += reader.badSlots();
      uint8_t record[kLogRecordSize];
      while (reader.next(record)) {
        same += back < records.size() && memcmp(record, records[back].data(), kLogRecordSize) == 0 ? 1 : 0;
        ++back;
      }
    }

    const double perRecord = static_cast<double>(pages.size() * kLogPageSize) / records.size();
    printf("     %s: %zu records in %zu pages, %.1f bytes a record, %.1f min at 20 Hz\n", argv[i], records.size(),
           pages.size(), perRecord, ChipSatConstants::kFlashSize / perRecord / 20 / 60);
    check(bad == 0 && back == records.size() && same == records.size(),
          std::string(argv[i]) + ": every record back byte for byte, in order, from pages that all pass");
    allRecords += records.size();
    allPages += pages.size();
  }

  if (allRecords > 0) {
    const double perRecord = static_cast<double>(allPages * kLogPageSize) / allRecords;
    printf("     all: %zu records, %.1f bytes a record, %.1f min at 20 Hz (64 byte slots: %.1f)\n", allRecords, perRecord,
           ChipSatConstants::kFlashSize / perRecord / 20 / 60, ChipSatConstants::kFlashSize / 64.0 / 20 / 60);
  }
  check(allRecords > 0, "some records to go through");
  printf("%s: %d checks, %d failed\n", failures ? "FAILED" : "PASSED", checks, failures);
  return failures ? 1 : 0;
}
