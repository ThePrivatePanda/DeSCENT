# V2_6_X_Code

Flight software for the DeSCENT ChipSats (Wio-E5 boards)

## Before flashing
Configure src/config.h - most importantly, look at the id `kChipSatId` (different on every board) and radio module `CHIPSAT_RADIO_MODULE`. The ground app's ChipSats screen sets the id, spreading factor, power and the per-phase gaps in the image's settings block instead, with no compiler

## Build
From fsw/, with only CMake installed:
```
./build.sh                    # build.cmd on Windows
./build.sh flash
./build.sh probes             # lists the ST-Links plugged in
./build.sh flash --probe SN   # when more than one is

./build.sh flash --sketch flash_dump    # a bench sketch instead of the flight software
./build.sh flash                        # and back to the flight software
```
The first run downloads everything into fsw/deps, pinned and checked by sha256: the Arduino STM32
core 2.12.0 and CMSIS sources, the compiler, ninja and OpenOCD. Deleting deps/ and build/ is always safe

The library drivers (`-DCHIPSAT_<PART>_DRIVER=1`) need their libraries, which the build doesn't fetch,
except RadioLib 7.1.2: build.sh fetches that for the bench sketches that use it (lrfhss_tx)

- STM32 core 2.12.0
- fly at log level 3 (`CHIPSAT_LOG_LEVEL`), level 4 prints enough to overflow the GPS port buffer. 4 is still what a LoRa build gets, an LR-FHSS one gets 3
- 915.0 MHz unless built with `-DCHIPSAT_RADIO_FREQUENCY_MHZ=903.5` or the like. The first line at boot says both, `start log=4 mhz=915.000`. The ground app's ChipSats page builds with either and sets the T-Beams to match
- LoRa unless built with `-DCHIPSAT_DOWNLINK=2`, which sends LR-FHSS instead: only an SDR hears it, not the T-Beams. The settings block has every value of what it sends (src/Settings.h kOffFhss): coding rate, headers, grid, bandwidth, hop ID and device offset. A fresh image has the ground app's Preset A, or B with `-DCHIPSAT_FHSS_PRESET=2`. Awake every packet starts in the board's own time slot, 100 boards in 8 s unless the block says otherwise (src/app/TxSchedule.h). The slots are counted from power-on until the GPS has had good time for 5 s, then in UTC, and a board woken from parked has lost them until it has it again; `schedule from=` on the console says which. The settings line at boot says `mod=lrfhss` with these and the slots. Not run on a board yet

## Notes

- our own drivers for all five parts by default. The library versions of the barometer and the gauge can be picked per part in config.h, the other three have fallen behind the flight code and don't build (SparkFun BNO08x 1.0.6, SparkFun u-blox GNSS 2.2.28, Adafruit BME280 2.3.0, Adafruit MAX1704X 1.0.3, RadioLib 7.1.2)
- two phases, ground and air, and two landed states after a flight, looking for a fix and asleep. The IMU decides and a live altitude has to agree, except a fall: tumbling a second or 150 ms near 0 g is the air at once. A 15 m climb is the air too, and so is the IMU moving half of 2 s: the air at the slightest hint, the ground after a long quiet. A minute with the IMU quiet lands a board at any height. docs/phases.md has every rule
- a packet every 60 s on the ground and every 1 s in the air, as shipped
- after any reset it logs as in the air but transmits at the ground rate until it really climbs, for 5 min at most, so a reboot mid-fall keeps the fall
- the flash log is a ring over the whole chip, a full chip overwrites its oldest sector. The last 30 s sit in RAM, so a take-off writes the 30 s before it. On the ground one record per 10 s reaches the chip. It only stops, for the rest of a boot, after an erase that times out or 3 failed writes in a row, and says `W FLASH stopped` once
- every boot writes its reset cause to the log, and how many records it dropped when that grows
- a missing or dead sensor never stops setup or the packets, its data just goes out marked invalid
- IMU data older than 500 ms goes out marked invalid
- each sensor and the I2C bus has its own watchdog (app/Health, platform/I2cWatch): retry, reset the part, set it aside and try again later. In the air only a part that is fully dead gets reset. Host tested, not run on a board yet
- the board's watchdog resets it if nothing feeds it for 5 s
- packets print as `I PKT` lines too and descent_decode.py reads them
- the Cyc end line carries `stackfree=`, the least free stack since boot. Not looked at on a board yet
