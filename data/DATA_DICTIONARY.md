# Data dictionary

## `flights/<date>_<kind>_<n>/board<id>.csv`

One row per flash record. `board<id>_radio.csv` has the same columns with one row per packet heard, for boards with no flash log of the flight; `uptime_ms`, `phase` and `transmitting` are empty there, and the time is when the transmission started.

| column | unit | meaning |
|---|---|---|
| time_s | s | time since this board's release, or since the launch, on the board's own clock |
| utc | ISO 8601 | see clock in flight.json for how good it is |
| uptime_ms | ms | since the board started |
| phase | | what the firmware thought: boot_air (just started, logs as in the air), ground, air, parked. Empty before 2026-11-08, when it wasn't logged |
| transmitting | 0, 1 | 1 from the record where the packet counter steps until the time on air is over, good to about one record. Empty where records are too far apart |
| lin_acc_x/y/z_m_s2 | m/s2 | acceleration without gravity, board axes, from the IMU's own fusion |
| gyro_x/y/z_rad_s | rad/s | rotation rate, board axes. Limit 34.9 per axis |
| mag_x/y/z_uT | uT | magnetic field, board axes |
| quat_i, quat_j, quat_k, quat_real | | unit quaternion, vector part first, turning a vector in board axes into east, north, up. North is magnetic. From the IMU's rotation vector (gyro, accelerometer and magnetometer). Not usable while the board falls, see README.md |
| pressure_Pa | Pa | in steps of 10 |
| temperature_C | deg C | on the board, warmer than the air |
| humidity_pct | % | relative |
| baro_altitude_m | m | from the unrounded pressure, standard atmosphere, 1013.25 hPa at sea level |
| gps_latitude_deg, gps_longitude_deg | deg | WGS 84 |
| gps_altitude_m | m | above mean sea level |
| cell_voltage_V | V | 2026-10-17 to 2026-11-22 flights |
| state_of_charge_pct | % | the other flights |
| valid_lin_acc, valid_gyro, valid_mag, valid_quat, valid_gps, valid_gauge, valid_env | 0, 1 | the board's validity bit for each sensor. env is pressure, temperature and humidity; gauge is the battery |
| packet_counter | | of the last packet sent. Starts at 0 with each start of the board |

Sensors run at their own pace, so a slow one repeats its last reading until a new one comes: the barometer about every 0.2 s, the GPS every 1 s.

The axes are those of the IMU chip. We haven't written down how they lie on the board outline.

## packets.csv

Every packet and CRC error the receivers printed during the flight, other boards on the same settings included.

| column | unit | meaning |
|---|---|---|
| time_s | s | since t0 of the flight, when the packet had arrived |
| utc | ISO 8601 | laptop clock less its offset to GPS, where that could be measured |
| receiver | | R1, R2, ... the same receiver keeps its number in every flight |
| spreading_factor | | the packet's on the software radio, else the receiver's setting |
| rssi_dbm | dBm | empty on the software radio |
| snr_db | dB | |
| freq_error_hz | Hz | as the receiver estimates it |
| board, flown, packet_counter | | flown is 1 if the board was on this flight. Empty after a CRC error, as it can't be known |
| crc_ok | 0, 1 | |

## events.csv

| column | unit | meaning |
|---|---|---|
| board, time_s, utc, uptime_ms | | as above. The list goes on to 400 s after the landing, so the firmware's own landing is in it |
| source | | sensor, bus, phase, radio, flash, battery, boot, log: written by the board. analysis: release, launch and landing as found in the data |
| event, part, reason | | what happened, to which part, and why. 2026-11-08 and later |
| count, last_uptime_ms | , ms | the board pools repeats: how many, and when the last was |
| detail | | depends on the event, see SystemEvent.h in the flight software |

## flight.json

| field | meaning |
|---|---|
| id, date, kind, vehicle, site | site to two decimals of a degree |
| t0 | the zero of packets.csv, with what it stands for |
| boards[].data, file | flash log, or radio packets only |
| boards[].boot, firmware, settings | settings are null where not recorded |
| boards[].battery_byte | whether the packet's battery byte was volts or percent in that firmware |
| boards[].streamer | "yes", "no" or "unknown": whether the board fell with a streamer on it |
| boards[].streamer_source | where that comes from, "not recorded" when unknown |
| boards[].release or launch | time, uncertainty and how it was found |
| boards[].landing | same. time_s is the length of the fall, or of the flight for a rocket |
| boards[].clock | GPS time anchors in the boot, heard packets used, distance to the nearest of either, and the uncertainty of utc |
| boards[].records, longest_gap_release_to_landing_ms | |
| receivers[] | type, station (always A here), spreading factors, and how far the laptop clock was ahead of GPS (null: not measured) |
| known_faults | of the flight, and of each board |

## `raw/<flight>/`

- `board<id>.txt`: `raw <slot> <flash address> <64 byte record in hex>`, as the board printed it. Packet records of the flight, and every time and event record of that start of the board.
- `radio.log`: `<laptop time, ms since 1970> <receiver> <line>`, tab separated. `PKT,55,<packet in hex>,<rssi>,<snr>,<frequency error>` or `ERR,-7,<rssi>,<snr>` for a CRC error. The laptop's offset is not taken out here.
- `receiver_table.csv`, `receiver_output.txt` (roof drop only): the receiver program's table and text, with latitude and longitude taken out. The table's quaternion headings W X Y Z hold i j k real.

A record, little endian: byte 0 type (A5 packet, A6 time, A7 event), 1-2 boot, 3-6 uptime in ms, 7-61 content, 62-63 CRC-16/CCITT-FALSE over 0-61.

A packet, in a record from byte 7 or on the air:

| bytes | content |
|---|---|
| 0-3, 4-7 | latitude, longitude, int32, 1e-7 deg |
| 8-11 | GPS altitude, int32, mm |
| 12-15 | barometer altitude, int32, cm |
| 16-21 | linear acceleration x y z, int16, 0.01 m/s2 |
| 22-27 | rotation x y z, int16, 0.1 deg/s |
| 28-33 | magnetic field x y z, int16, 0.1 uT |
| 34-41 | quaternion i j k real, int16, 1/32767 |
| 42-43 | temperature, int16, 0.01 deg C |
| 44-45 | pressure, uint16, 0.1 hPa |
| 46-47 | humidity, uint16, 0.01 % |
| 48-49 | packet counter, uint16 |
| 50 | board |
| 51 | battery: percent x 2, or (volts - 2.5) x 100 on the 2026-10-17 to 2026-11-22 flights |
| 52 | validity bits from bit 0: linear acceleration, gyro, magnetometer, quaternion, GPS, gauge, barometer. Bit 7: all of them fresh |
| 53-54 | CRC-16/CCITT-FALSE over bytes 0-52 |

A position in the raw bytes with the GPS bit clear is an old one.

A time record holds UTC seconds since 1970 (uint32, byte 7), nanoseconds (int32, byte 11), the receiver's validity bits (byte 15) and its accuracy in ns (uint32, byte 16). It ties that uptime to UTC.
