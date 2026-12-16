#include "FlashLog.h"
#include <string.h>

namespace ChipSatApp
{

using ChipSatPlatform::Status;
using ChipSatTelemetry::calculateCRC16;
using namespace ChipSatConstants;
using namespace ChipSatConfig;
using namespace ChipSatLog;

static_assert(sizeof(ChipSatTelemetry::TelemetryPacket) == kLogCrcOffset - kLogPacketOffset, "the packet fills bytes 7-61");
static_assert(kFlashPageSize % kLogRecordSize == 0, "a record can't cross a page, the chip would wrap it");
static_assert(kLogSectorCount < kLogNoSector, "a sector number has to fit beside kLogNoSector");

using ChipSatTelemetry::TelemetryPacket;

// Packet bytes of each group of a packet entry, in the head's bit order. The environment is the
// pressure altitude and the three readings after the IMU, the last group counter to validity
struct PacketPiece
{
  uint8_t at;
  uint8_t size;
};
using GroupTable = PacketPiece[kLogPacketGroups][2];
static constexpr GroupTable kGroups = {
  {{0, 12}, {0, 0}},   // latitude, longitude and GPS altitude
  {{offsetof(TelemetryPacket, environmentalAltitudeCm), 4}, {offsetof(TelemetryPacket, temperatureCentiC), 6}},
  {{offsetof(TelemetryPacket, accelerationCentiMps2), 6}, {0, 0}},
  {{offsetof(TelemetryPacket, gyroDeciDegPerSec), 6}, {0, 0}},
  {{offsetof(TelemetryPacket, magneticFieldDeciMicroTesla), 6}, {0, 0}},
  {{offsetof(TelemetryPacket, orientationQ15), 8}, {0, 0}},
  {{offsetof(TelemetryPacket, packetCounter), 5}, {0, 0}},
};
// A sun page's. The sun bytes (6-7) go with the acceleration, which changes on nearly every record
// anyway, so they don't drag the position into every one
static constexpr GroupTable kSunGroups = {
  {{0, 6}, {offsetof(TelemetryPacket, gpsAltitudeMSLmm), 4}},
  {{offsetof(TelemetryPacket, environmentalAltitudeCm), 4}, {offsetof(TelemetryPacket, temperatureCentiC), 6}},
  {{offsetof(TelemetryPacket, accelerationCentiMps2), 6}, {6, 2}},
  {{offsetof(TelemetryPacket, gyroDeciDegPerSec), 6}, {0, 0}},
  {{offsetof(TelemetryPacket, magneticFieldDeciMicroTesla), 6}, {0, 0}},
  {{offsetof(TelemetryPacket, orientationQ15), 8}, {0, 0}},
  {{offsetof(TelemetryPacket, packetCounter), 5}, {0, 0}},
};
static_assert(12 + 10 + 6 + 6 + 6 + 8 + 5 == kLogPacketStored && 10 + 10 + 8 + 6 + 6 + 8 + 5 == kLogPacketStored &&
              offsetof(TelemetryPacket, crc16) == kLogPacketStored, "the groups cover the packet up to its CRC");
static constexpr uint8_t kAllGroups = (1U << kLogPacketGroups) - 1;

static const GroupTable &groupsOf(uint8_t pageType)
{
  return pageType == kLogTypeSunPage ? kSunGroups : kGroups;
}

static bool isPage(const uint8_t *page)
{
  return page[0] == kLogTypePage || page[0] == kLogTypeSunPage;
}

static void put16(uint8_t *at, uint16_t v)
{
  at[0] = static_cast<uint8_t>(v);
  at[1] = static_cast<uint8_t>(v >> 8);
}

static void put32(uint8_t *at, uint32_t v)
{
  for (uint8_t i = 0; i < 4; ++i) {
    at[i] = static_cast<uint8_t>(v >> (8 * i));
  }
}

static uint16_t get16(const uint8_t *at)
{
  return static_cast<uint16_t>(at[0] | at[1] << 8);
}

static uint32_t get32(const uint8_t *at)
{
  uint32_t v = 0;
  for (uint8_t i = 0; i < 4; ++i) {
    v |= static_cast<uint32_t>(at[i]) << (8 * i);
  }
  return v;
}

void encodeRecord(const LogRecord &record, uint8_t *bytes)
{
  bytes[0] = record.type;
  put16(&bytes[kLogBootOffset], record.bootCount);
  put32(&bytes[kLogUptimeOffset], record.uptimeMs);
  if (record.type == kLogTypeEvent) {
    bytes[kLogEventKindOffset] = record.eventKind;
    memcpy(&bytes[kLogEventDataOffset], record.eventData, kLogEventDataBytes);
  } else {
    memcpy(&bytes[kLogPacketOffset], &record.packet, sizeof record.packet);
  }
  const uint16_t crc = calculateCRC16(bytes, kLogCrcOffset);
  put16(&bytes[kLogCrcOffset], crc);
}

bool decodeRecord(const uint8_t *bytes, LogRecord &record)
{
  const uint16_t crc = get16(&bytes[kLogCrcOffset]);
  if ((bytes[0] != kLogTypePacket && bytes[0] != kLogTypeTime && bytes[0] != kLogTypeEvent) ||
      crc != calculateCRC16(bytes, kLogCrcOffset)) {
    return false;
  }
  record.type = bytes[0];
  record.bootCount = get16(&bytes[kLogBootOffset]);
  record.uptimeMs = get32(&bytes[kLogUptimeOffset]);
  if (record.type == kLogTypeTime) {
    record.utcEpoch = get32(&bytes[kLogUtcEpochOffset]);
    record.utcNano = static_cast<int32_t>(get32(&bytes[kLogUtcNanoOffset]));
    record.utcAccNs = get32(&bytes[kLogUtcAccOffset]);
    record.utcBits = bytes[kLogUtcValidOffset];
    return true;
  }
  if (record.type == kLogTypeEvent) {
    record.eventKind = bytes[kLogEventKindOffset];
    memcpy(record.eventData, &bytes[kLogEventDataOffset], kLogEventDataBytes);
    return true;
  }
  memcpy(&record.packet, &bytes[kLogPacketOffset], sizeof record.packet);
  return true;
}

static bool allFF(const uint8_t *bytes, uint16_t length)
{
  for (uint16_t i = 0; i < length; ++i) {
    if (bytes[i] != 0xFF) {
      return false;
    }
  }
  return true;
}

bool recordErased(const uint8_t *bytes)
{
  return allFF(bytes, kLogRecordSize);
}

static uint8_t groupBytes(const GroupTable &groups, uint8_t head)
{
  uint8_t size = 0;
  for (uint8_t group = 0; group < kLogPacketGroups; ++group) {
    if ((head >> group) & 1) {
      size = static_cast<uint8_t>(size + groups[group][0].size + groups[group][1].size);
    }
  }
  return size;
}

bool LogPageWriter::add(const uint8_t *record)
{
  const uint32_t ms = get32(&record[kLogUptimeOffset]);
  if (entries_ == 0) {
    memcpy(bytes_, record, kLogPageEntriesOffset);
    bytes_[0] = kLogTypePage;
    used_ = kLogPageEntriesOffset;
    lastMs_ = ms;
    packetIn_ = false;
  } else if (get16(&record[kLogBootOffset]) != get16(&bytes_[kLogBootOffset]) || ms - lastMs_ > 0xFF) {
    return false;
  }

  const uint8_t *payload = &record[kLogPacketOffset];
  uint8_t head = kLogEntryEvent;
  uint8_t size = kLogCrcOffset - kLogPacketOffset;
  // the packet's own CRC says which layout it is
  const uint8_t type = get16(&payload[kLogPacketStored]) == calculateCRC16(payload, kLogPacketStored, kSunPacketCrcInit)
    ? kLogTypeSunPage : kLogTypePage;
  const GroupTable &groups = groupsOf(type);
  if (record[0] == kLogTypeTime) {
    head = kLogEntryTime;
    size = kLogTimeBytes;
  } else if (record[0] == kLogTypePacket) {
    if (packetIn_ && type != bytes_[0]) {
      return false;
    }
    head = 0;
    for (uint8_t group = 0; group < kLogPacketGroups; ++group) {
      for (const PacketPiece &piece : groups[group]) {
        if (!packetIn_ || memcmp(&payload[piece.at], &packet_[piece.at], piece.size) != 0) {
          head = static_cast<uint8_t>(head | 1U << group);
        }
      }
    }
    size = groupBytes(groups, head);
  }
  if (used_ + 2 + size > kLogPageCrcOffset) {
    return false;
  }

  bytes_[used_++] = head;
  bytes_[used_++] = static_cast<uint8_t>(ms - lastMs_);
  if (head == kLogEntryTime || head == kLogEntryEvent) {
    memcpy(&bytes_[used_], payload, size);
    used_ = static_cast<uint8_t>(used_ + size);
  } else {
    for (uint8_t group = 0; group < kLogPacketGroups; ++group) {
      for (const PacketPiece &piece : groups[group]) {
        if ((head >> group) & 1) {
          memcpy(&bytes_[used_], &payload[piece.at], piece.size);
          used_ = static_cast<uint8_t>(used_ + piece.size);
        }
      }
    }
    memcpy(packet_, payload, kLogPacketStored);
    packetIn_ = true;
    bytes_[0] = type;
  }
  lastMs_ = ms;
  ++entries_;
  return true;
}

const uint8_t *LogPageWriter::finish()
{
  memset(&bytes_[used_], 0xFF, kLogPageCrcOffset - used_);
  put16(&bytes_[kLogPageCrcOffset], calculateCRC16(bytes_, kLogPageCrcOffset));
  return bytes_;
}

// A page with a good CRC can still be one a later layout wrote, so every head is checked before
// the first entry is given back
LogPageReader::LogPageReader(const uint8_t *page)
  : page_(page), at_(kLogPageEntriesOffset), ms_(get32(&page[kLogUptimeOffset]))
{
  erased_ = allFF(page, kLogPageSize);
  if (!isPage(page)) {
    at_ = 0;
    LogRecord record;
    for (uint8_t slot = 0; slot < kLogPageSlots; ++slot) {
      const uint8_t *bytes = &page[slot * kLogRecordSize];
      bad_ = static_cast<uint8_t>(bad_ + (!recordErased(bytes) && !decodeRecord(bytes, record) ? 1 : 0));
    }
    return;
  }
  bool good = get16(&page[kLogPageCrcOffset]) == calculateCRC16(page, kLogPageCrcOffset);
  bool packet = false;
  uint16_t at = kLogPageEntriesOffset;
  while (good && at < kLogPageCrcOffset && page[at] != 0xFF) {
    const uint8_t head = page[at];
    if (head == kLogEntryTime) {
      at = static_cast<uint16_t>(at + 2 + kLogTimeBytes);
    } else if (head == kLogEntryEvent) {
      at = static_cast<uint16_t>(at + 2 + kLogCrcOffset - kLogPacketOffset);
    } else if (head < 0x80 && (packet || head == kAllGroups)) {
      at = static_cast<uint16_t>(at + 2 + groupBytes(groupsOf(page[0]), head));
      packet = true;
    } else {
      good = false;
    }
  }
  if (!good || at > kLogPageCrcOffset) {
    bad_ = kLogPageSlots;
    at_ = kLogPageCrcOffset;
  }
}

bool LogPageReader::next(uint8_t *record)
{
  if (!isPage(page_)) {
    LogRecord decoded;
    while (at_ < kLogPageSlots) {
      const uint8_t *bytes = &page_[at_++ * kLogRecordSize];
      if (decodeRecord(bytes, decoded)) {
        memcpy(record, bytes, kLogRecordSize);
        return true;
      }
    }
    return false;
  }
  if (at_ >= kLogPageCrcOffset || page_[at_] == 0xFF) {
    return false;
  }
  const uint8_t head = page_[at_];
  ms_ += page_[at_ + 1];
  at_ = static_cast<uint8_t>(at_ + 2);
  memset(record, 0, kLogRecordSize);
  memcpy(&record[kLogBootOffset], &page_[kLogBootOffset], 2);
  put32(&record[kLogUptimeOffset], ms_);
  if (head == kLogEntryTime || head == kLogEntryEvent) {
    const uint8_t size = head == kLogEntryTime ? kLogTimeBytes : kLogCrcOffset - kLogPacketOffset;
    record[0] = head == kLogEntryTime ? kLogTypeTime : kLogTypeEvent;
    memcpy(&record[kLogPacketOffset], &page_[at_], size);
    at_ = static_cast<uint8_t>(at_ + size);
  } else {
    for (uint8_t group = 0; group < kLogPacketGroups; ++group) {
      for (const PacketPiece &piece : groupsOf(page_[0])[group]) {
        if ((head >> group) & 1) {
          memcpy(&packet_[piece.at], &page_[at_], piece.size);
          at_ = static_cast<uint8_t>(at_ + piece.size);
        }
      }
    }
    record[0] = kLogTypePacket;
    memcpy(&record[kLogPacketOffset], packet_, kLogPacketStored);
    put16(&record[kLogPacketOffset + kLogPacketStored],
          calculateCRC16(packet_, kLogPacketStored, page_[0] == kLogTypeSunPage ? kSunPacketCrcInit : kPacketCrcInit));
  }
  put16(&record[kLogCrcOffset], calculateCRC16(record, kLogCrcOffset));
  return true;
}

Status readSectorHead(ChipSatDevices::Flash &flash, uint32_t sector, SectorHead &head)
{
  head = SectorHead();
  uint8_t bytes[kLogPageSize];
  uint8_t record[kLogRecordSize];
  for (uint32_t page = 0; page < kLogPagesPerSector; ++page) {
    const Status status = flash.read((sector * kLogPagesPerSector + page) * kLogPageSize, bytes, sizeof bytes);
    if (status != Status::Ok) {
      return status;
    }
    LogPageReader reader(bytes);
    if (reader.erased()) {
      return Status::Ok;   // the rest of the sector is erased
    }
    head.erased = false;
    if (!reader.next(record)) {
      continue;
    }
    head.dated = true;
    head.boot = get16(&record[kLogBootOffset]);
    head.ms = get32(&record[kLogUptimeOffset]);
    return Status::Ok;
  }
  return Status::Ok;
}

bool headOlder(const SectorHead &a, const SectorHead &b)
{
  if (a.dated != b.dated) {
    return !a.dated;
  }
  return a.boot != b.boot ? a.boot < b.boot : a.ms < b.ms;
}

FlashLog::FlashLog(ChipSatDevices::Flash &flash, ChipSatPlatform::System &system)
  : flash_(flash), system_(system)
{
}

Status FlashLog::begin()
{
  ready_ = false;
  began_ = false;
  erasing_ = false;
  failures_ = 0;
  current_ = kLogNoSector;
  prepared_ = kLogNoSector;
  erasingSector_ = kLogNoSector;
  used_ = 0;
  wrapped_ = false;
  ringNext_ = 0;
  ringPending_ = 0;
  dragging_ = !air_;
  keptAny_ = false;
  page_.clear();
  memset(hasData_, 0, sizeof hasData_);
  if (!flash_.ready()) {
    return Status::NotReady;
  }

  // The log goes on from the newest sector. A chip that filled up under the old firmware has no
  // erased sector, and a wrapped one has older sectors after the newest
  SectorHead head;
  SectorHead newest;
  uint32_t newestSector = kLogNoSector;
  uint32_t dated = 0;
  bool found = false;
  uint16_t lastBoot = 0;
  for (uint32_t sector = 0; sector < kLogSectorCount; ++sector) {
    const Status status = readSectorHead(flash_, sector, head);
    if (status != Status::Ok) {
      return status;
    }
    if (!head.dated) {
      continue;   // erased, or nothing decodes (flash_test's pattern)
    }
    ++dated;
    hasData_[sector / 8] |= static_cast<uint8_t>(1U << (sector % 8));
    if (!found || head.boot > lastBoot) {
      lastBoot = head.boot;
    }
    found = true;
    if (newestSector == kLogNoSector || headOlder(newest, head)) {
      newest = head;
      newestSector = sector;
    }
  }

  // A page that isn't all FF is used up, whatever is in it: one cut off by a reset, or old slot
  // records that end partway through it. Pages only go into fully erased ones
  if (newestSector != kLogNoSector) {
    current_ = newestSector;
    next_ = (newestSector + 1) * kLogRecordsPerSector;
    uint8_t bytes[kLogPageSize];
    uint8_t record[kLogRecordSize];
    for (uint32_t index = newestSector * kLogRecordsPerSector; index < next_; index += kLogPageSlots) {
      const Status status = flash_.read(index * kLogRecordSize, bytes, sizeof bytes);
      if (status != Status::Ok) {
        return status;
      }
      LogPageReader reader(bytes);
      if (reader.erased()) {
        next_ = index;
        break;
      }
      while (reader.next(record)) {
        if (get16(&record[kLogBootOffset]) > lastBoot) {
          lastBoot = get16(&record[kLogBootOffset]);
        }
      }
    }
    used_ = (dated - 1) * kLogRecordsPerSector + (next_ - newestSector * kLogRecordsPerSector);
    // Anything after the newest sector is older, the ring went round
    for (uint32_t sector = newestSector + 1; sector < kLogSectorCount && !wrapped_; ++sector) {
      wrapped_ = (hasData_[sector / 8] >> (sector % 8)) & 1;
    }
  }
  // Highest boot anywhere, so the count keeps rising across the wrap
  bootCount_ = found ? static_cast<uint16_t>(lastBoot + 1) : 0;

  // The next sector always gets erased again before use, in case a reset caught it mid-erase
  ready_ = true;
  began_ = true;
  return Status::Ok;
}

// Once the chip is full this is the oldest
uint32_t FlashLog::pickSector() const
{
  return current_ == kLogNoSector ? 0 : (current_ + 1) % kLogSectorCount;
}

// Called just before the sector is erased
void FlashLog::forget(uint32_t sector)
{
  if ((hasData_[sector / 8] >> (sector % 8)) & 1) {
    hasData_[sector / 8] &= static_cast<uint8_t>(~(1U << (sector % 8)));
    used_ = used_ >= kLogRecordsPerSector ? used_ - kLogRecordsPerSector : 0;
    wrapped_ = true;
  }
}

// Collects a finished erase. One running past kFlashEraseTimeoutMs means the chip is stuck, and
// logging stops for this boot
bool FlashLog::eraseRunning()
{
  if (!erasing_) {
    return false;
  }
  if (flash_.busy()) {
    if (system_.nowMs() - eraseStartMs_ <= kFlashEraseTimeoutMs) {
      return true;
    }
    ready_ = false;
    poolSystem({kSourceFlash, kFlashEraseStuck, kPartFlash, 0, erasingSector_, system_.nowMs()});
    poolSystem({kSourceFlash, kFlashStopped, kPartFlash, 0, used_, system_.nowMs()});
  } else {
    prepared_ = erasingSector_;
  }
  erasingSector_ = kLogNoSector;
  erasing_ = false;
  return false;
}

void FlashLog::startSector()
{
  current_ = prepared_;
  prepared_ = kLogNoSector;
  next_ = current_ * kLogRecordsPerSector;
}

bool FlashLog::slotReady()
{
  if (!ready_ || erasing_ || flash_.paused()) {
    return false;
  }
  if (current_ != kLogNoSector && next_ < (current_ + 1) * kLogRecordsPerSector) {
    return true;
  }
  if (prepared_ == kLogNoSector) {
    return false;
  }
  startSector();
  return true;
}

// A page only counts as written once it reads back as something other than all FF. A gap of FF
// would end the log early for the next boot and for the ground sketch. A page left half written
// is used up, its CRC gives it away, and the same entries go into the next one. Ok only when it
// reads back right
Status FlashLog::writePage()
{
  const uint8_t *bytes = page_.finish();
  const uint32_t address = next_ * kLogRecordSize;
  Status status = flash_.program(address, bytes, kLogPageSize);
  uint8_t check[kLogPageSize];
  const Status readBack = flash_.read(address, check, sizeof check);
  if (readBack == Status::Ok && !allFF(check, kLogPageSize)) {
    next_ += kLogPageSlots;
    used_ += kLogPageSlots;
    hasData_[current_ / 8] |= static_cast<uint8_t>(1U << (current_ % 8));
    status = memcmp(check, bytes, kLogPageSize) == 0 ? Status::Ok : Status::BadData;
  } else if (status == Status::Ok) {
    status = readBack == Status::Ok ? Status::Failed : readBack;
  }

  if (status == Status::Ok) {
    page_.clear();
    failures_ = 0;
  } else if (status != Status::NotReady && ++failures_ >= kLogMaxFailures) {
    ready_ = false;
  }
  return status;
}

bool FlashLog::holding() const
{
  if (!page_.empty()) {
    return true;
  }
  for (uint16_t i = 0; i < ringPending_; ++i) {
    if (!dragging_ || kept(static_cast<uint16_t>((oldestSlot() + i) % kRing))) {
      return true;
    }
  }
  return false;
}

// A full ring drops its oldest, counted unless the ground had let it go anyway. On the ground a gap
// only thins the packet records to one per gap; the time and event records are always kept, and with
// a gap of 0 or landed every packet too
void FlashLog::push(const uint8_t *bytes)
{
  if (ringPending_ == kRing) {
    const uint16_t oldest = oldestSlot();
    if (!dragging_ || kept(oldest)) {
      ++dropped_;
    }
    --ringPending_;
  }
  const uint32_t uptimeMs = get32(&bytes[kLogUptimeOffset]);
  bool keep = true;
  if (bytes[0] == kLogTypePacket) {
    keep = air_ || landed_ || groundGapMs_ == 0 || !keptAny_ || uptimeMs - keptMs_ >= groundGapMs_;
    if (keep) {
      keptAny_ = true;
      keptMs_ = uptimeMs;
    }
  }
  memcpy(ring_[ringNext_], bytes, kLogRecordSize);
  const uint8_t mask = static_cast<uint8_t>(1U << (ringNext_ % 8));
  keep_[ringNext_ / 8] = static_cast<uint8_t>(keep ? keep_[ringNext_ / 8] | mask : keep_[ringNext_ / 8] & ~mask);
  ringNext_ = static_cast<uint16_t>((ringNext_ + 1) % kRing);
  ++ringPending_;
}

// At most kLogDrainPerCall pages a call. On the ground it waits until a record is about to leave
// the ring, kLogRingSlackRecords early so an erase doesn't cost a kept one. With a ground gap of 0
// every record is kept, so there is nothing to wait for: holding them only lost the last 29 s to a
// reset (board 18, 2026-11-06, pulled 9 s after boot-air ended with nothing on the chip)
Status FlashLog::drain()
{
  Status result = Status::Ok;
  uint8_t written = 0;
  while (ringPending_ > 0 && written < kLogDrainPerCall) {
    const uint16_t at = oldestSlot();
    if (dragging_ && groundGapMs_ != 0) {
      if (!landed_ && ringPending_ < kRing - kLogRingSlackRecords) {
        break;
      }
      if (!kept(at)) {
        --ringPending_;   // not kept
        continue;
      }
    }
    if (!slotReady()) {
      break;
    }
    if (page_.empty()) {
      pageStartMs_ = system_.nowMs();
    }
    if (page_.add(ring_[at])) {
      --ringPending_;
      continue;
    }
    result = writePage();
    ++written;
    if (result != Status::Ok) {
      break;
    }
  }
  // Landed, or on the ground with the air's last records just out of the ring: nothing more is
  // coming soon, so the page goes at once
  const bool caughtUp = !air_ && ringPending_ == 0;
  if (result == Status::Ok && !page_.empty() && written < kLogDrainPerCall &&
      (system_.nowMs() - pageStartMs_ >= kLogPageMaxWaitMs || (caughtUp && (landed_ || !dragging_))) && slotReady()) {
    result = writePage();
  }
  if (caughtUp && page_.empty()) {
    dragging_ = true;   // caught up after the air
  }
  // after the loop, since pooling can push and the loop holds a slot of the ring
  if (result != Status::Ok && result != Status::NotReady) {
    poolSystem({kSourceFlash, kFlashWriteFail, kPartFlash, static_cast<uint8_t>(result), next_, system_.nowMs()});
    if (!ready_) {
      poolSystem({kSourceFlash, kFlashStopped, kPartFlash, 0, used_, system_.nowMs()});
    }
  }
  return result;
}

void FlashLog::setAir(bool air)
{
  air_ = air;
  if (air) {
    dragging_ = false;
  } else if (ringPending_ == 0 && page_.empty()) {
    dragging_ = true;
  }
}

Status FlashLog::append(const ChipSatTelemetry::TelemetryPacket &packet, uint32_t uptimeMs)
{
  if (!ready_) {
    return Status::NotReady;
  }
  LogRecord record;
  record.type = kLogTypePacket;
  record.bootCount = bootCount_;
  record.uptimeMs = uptimeMs;
  record.packet = packet;
  uint8_t bytes[kLogRecordSize];
  encodeRecord(record, bytes);
  return appendBytes(bytes);
}

// The same UTC the receiver reported, with its own validity bits kept as they came
Status FlashLog::appendTime(uint32_t uptimeMs, uint32_t utcEpoch, int32_t utcNano,
                            uint8_t utcValidBits, uint32_t utcAccNs)
{
  if (!ready_) {
    return Status::NotReady;
  }

  uint8_t bytes[kLogRecordSize] = {0};
  bytes[0] = kLogTypeTime;
  put16(&bytes[kLogBootOffset], bootCount_);
  put32(&bytes[kLogUptimeOffset], uptimeMs);
  put32(&bytes[kLogUtcEpochOffset], utcEpoch);
  put32(&bytes[kLogUtcNanoOffset], static_cast<uint32_t>(utcNano));
  put32(&bytes[kLogUtcAccOffset], utcAccNs);
  bytes[kLogUtcValidOffset] = utcValidBits;
  put16(&bytes[kLogCrcOffset], calculateCRC16(bytes, kLogCrcOffset));
  return appendBytes(bytes);
}

void FlashLog::eventBytes(uint8_t kind, uint32_t uptimeMs, const uint8_t *data, uint8_t length,
                          uint8_t *bytes) const
{
  LogRecord record;
  record.type = kLogTypeEvent;
  record.bootCount = bootCount_;
  record.uptimeMs = uptimeMs;
  record.eventKind = kind;
  memcpy(record.eventData, data, length < kLogEventDataBytes ? length : kLogEventDataBytes);
  encodeRecord(record, bytes);
}

Status FlashLog::appendEvent(uint8_t kind, uint32_t uptimeMs, const uint8_t *data, uint8_t length)
{
  if (!ready_) {
    return Status::NotReady;
  }
  uint8_t bytes[kLogRecordSize];
  eventBytes(kind, uptimeMs, data, length, bytes);
  return appendBytes(bytes);
}

// Into the ring only, drain() writes it. Before begin() and after the log stopped it's lost, the
// console line is all there is then
void FlashLog::writeSystem(SystemRun &run)
{
  const SystemEvent &e = run.last;
  uint8_t data[19] = {kLogSystemLayout, e.source, e.what, e.part, e.reason};
  put16(&data[5], run.count);
  put32(&data[7], run.firstMs);
  put32(&data[11], e.ms);
  put32(&data[15], e.detail);
  run.count = 0;
  if (!ready_) {
    return;
  }
  uint8_t bytes[kLogRecordSize];
  eventBytes(kLogEventSystem, system_.nowMs(), data, sizeof data, bytes);
  push(bytes);
}

void FlashLog::poolSystem(const SystemEvent &event)
{
  for (SystemRun &run : runs_) {
    if (run.count != 0 && run.last.source == event.source && run.last.what == event.what &&
        run.last.part == event.part && run.last.reason == event.reason) {
      if (event.ms - run.last.ms < kLogSystemQuietMs && run.count < 0xFFFF) {
        ++run.count;
        run.last = event;
        return;
      }
      writeSystem(run);
      break;
    }
  }
  SystemRun *at = &runs_[0];
  for (SystemRun &run : runs_) {
    if (run.count == 0) {
      at = &run;
      break;
    }
    if (static_cast<int32_t>(run.firstMs - at->firstMs) < 0) {
      at = &run;
    }
  }
  if (at->count != 0) {
    writeSystem(*at);   // the table is full, the oldest goes early
  }
  at->last = event;
  at->firstMs = event.ms;
  at->count = 1;
}

// true if anything went into the ring
bool FlashLog::flushSystem(uint32_t nowMs)
{
  bool wrote = false;
  for (SystemRun &run : runs_) {
    if (run.count != 0 && (nowMs - run.last.ms >= kLogSystemQuietMs || nowMs - run.firstMs >= kLogSystemRunMs)) {
      writeSystem(run);
      wrote = true;
    }
  }
  return wrote;
}

Status FlashLog::appendBytes(const uint8_t *bytes)
{
  eraseRunning();
  if (!ready_) {
    return Status::Timeout;
  }
  // Waiting records first, so a ring that filled during an erase doesn't lose more
  const Status before = drain();
  if (!ready_) {
    return before;
  }
  push(bytes);
  const Status after = drain();
  return before != Status::Ok ? before : after;
}

Status FlashLog::ensureSpace()
{
  if (!ready_) {
    return Status::NotReady;
  }
  if (eraseRunning()) {
    return Status::Ok;
  }
  if (!ready_) {
    return Status::Timeout;
  }
  const Status written = drain();
  if (written != Status::Ok) {
    return written;
  }

  const uint32_t now = system_.nowMs();
  if (flushSystem(now)) {
    drain();
  }

  // Dropped count goes in the log too
  if (dropped_ != droppedLogged_ && now - droppedEventMs_ >= kLogDroppedEventMs) {
    uint8_t data[4];
    put32(data, dropped_);
    uint8_t bytes[kLogRecordSize];
    eventBytes(kLogEventDropped, now, data, sizeof data, bytes);
    droppedLogged_ = dropped_;
    droppedEventMs_ = now;
    push(bytes);
    drain();
  }

  if (prepared_ != kLogNoSector) {
    return Status::Ok;
  }
  const uint32_t sector = pickSector();
  const Status status = flash_.startSectorErase(sector * kFlashSectorSize);
  if (status == Status::Ok) {
    forget(sector);
    erasing_ = true;
    erasingSector_ = sector;
    eraseStartMs_ = system_.nowMs();
  }
  return status;
}

bool FlashLog::busy()
{
  if (!ready_) {
    return false;
  }
  if (eraseRunning()) {
    return true;
  }
  drain();
  return false;
}

} // namespace ChipSatApp
