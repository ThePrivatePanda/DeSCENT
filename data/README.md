# DeSCENT ChipSat flight data

Sensor logs and radio packets from DeSCENT ChipSats, gram-scale boards with an IMU, a barometer, a GPS receiver and a LoRa radio. They were dropped from a roof and from drones and flown on rockets between September and December 2026. A board logs to flash at 20 Hz in the air and sends a 55 byte packet over LoRa at 915 MHz.

* flights/ - one folder per flight: a CSV per board, the packets heard, events, and flight.json
* raw/ - the records and receiver lines of those flights in their own format
* DATA_DICTIONARY.md - every file, column and unit
* CHECKSUMS - SHA-256 of every file

| flight | t0 (UTC) | boards with a flash log | boards by radio only | heard |
|---|---|---|---|---|
| 2026-09-15_roof_1 | 22:45:33.0 | - | 9 | 45 |
| 2026-10-13_drone_1 | 22:02:03.3 | - | 13 | 217 |
| 2026-10-13_drone_2 | 22:11:42.9 | - | 13 | 218 |
| 2026-10-17_drone_1 | 18:38:42.0 | 9 | 13 | 50 |
| 2026-10-17_drone_2 | 19:04:49.1 | 9 | 13 | 35 |
| 2026-11-08_drone_1 | 16:56:48.6 | 15 | - | 37 |
| 2026-11-08_drone_2 | 17:19:35.3 | 17, 18 | - | 98 |
| 2026-11-08_drone_3 | 17:34:17.2 | 17, 18 | - | 45 |
| 2026-11-08_drone_4 | 17:39:37.1 | 17 | - | 111 |
| 2026-11-17_drone_1 | 12:53:59.4 | 18, 19 | - | 109 |
| 2026-11-17_drone_2 | 13:20:26.5 | 19 | - | 40 |
| 2026-11-22_rocket_1 | 15:34:54.6 | - | 15, 19 | 149 |
| 2026-12-06_drone_1 | 16:28:53.4 | 15, 17 | - | 0 |
| 2026-12-06_drone_2 | 16:39:39.0 | 15, 17 | - | 0 |
| 2026-12-06_drone_3 | 16:55:11.1 | 16 | - | 0 |
| 2026-12-06_drone_4 | 16:58:34.8 | 16 | - | 0 |
| 2026-12-06_drone_5 | 17:08:21.3 | 18 | - | 0 |
| 2026-12-12_rocket_1 | 15:46:41.2 | 15, 17, 18 | - | 136 |

t0 is the release or launch of the first board, except where flight.json says otherwise. The two 2026-10-13 flights are doubtful as drops, see their flight.json.

## How it was collected

The boards were pulled over USB after each day and the whole flash was printed record by record, each with its own CRC. Receivers on the ground (LoRa boards, and a software radio on some days) printed every packet with its signal strength to a laptop. Boards that were lost, not logging or never pulled are here by their packets only, in `board<id>_radio.csv`.

A flight runs from 60 s before the release to 60 s after the landing, cut short where the board was switched on later or off earlier. The 2026-11-22 rocket runs 15 min either side. Values are the logged ones converted to units. Nothing is smoothed, filled in or left out, and a cell is empty where the board marked that sensor invalid.

## Loading it

```python
import json, pandas as pd
d = pd.read_csv('flights/2026-12-12_rocket_1/board17.csv')
meta = json.load(open('flights/2026-12-12_rocket_1/flight.json'))
fall = d[(d.time_s >= 0) & (d.time_s <= 67)]
clean = fall[fall.transmitting == 0]
```

## Known problems

- barometer readings taken during a transmission are off, from a few metres up to 80 m at 22 dBm, mostly high. The value repeats until the next conversion (about 0.2 s), so leave out a little after each transmission too. `transmitting` comes from the packet counter and the time on air, not from the radio itself. Boards set to send back to back (most drone flights) transmit all the way down, so those falls have no clear reading at all, only the hover before and the rest after at best.
- the gyro stops at 2000 deg/s (34.9 rad/s) on each axis. Fast flat spins sit at the limit, so their rates are lower bounds, and a 20 Hz quaternion can't follow them either (2000 deg/s is 100 deg between records).
- the logged quaternion can't be used inside a fall. While a board turns it is off by 5 to 90 degrees (median, by flight), and it recovers 1 to 3 s after the board lies still. The readings of one record are also up to 50 ms apart in time.
- on 2026-12-12 the magnetometers of boards 17 and 18 jumped by about 315 uT when the boards left the rocket and kept that offset. After landing the quaternion's heading is wrong by about 170 degrees on board 17 and 90 degrees on board 18. Its tilt is right.
- 22 records of 2026-11-08 hold a broken quaternion with `valid_quat` set (its length is not 1): nine on board 17 and three on board 18 in drone_2, ten on board 17 in drone_4. Check the length before use.
- the linear acceleration in those spins is mostly centripetal, from the IMU sitting off the spin axis, and may be at its limit too.
- each board's clock is off by up to about 1 % and the error moves with temperature. `time_s` is the board's own clock; `utc` is corrected with GPS time, or with packets heard on the ground where no GPS time is near. flight.json gives the uncertainty for each board.
- GPS altitude lags and wanders by tens of metres in a fall, and there is often no position at all in flight. On the 2026-11-22 boards an old position is sent again with its valid bit set.
- a board that was still in its ground phase kept one record every 5 s, so two falls on 2026-11-08 are a handful of records.
- one or two records are missing around each packet on 2026-10-17 and 2026-11-08.
- the landing shock falls between records and isn't measured.
- heights are against 1013.25 hPa, not the day's pressure. Use differences.
- receiver times are a laptop's clock. We took out its offset to GPS where packets allowed it (up to 2.0 s, on 2026-11-08).
- no receiver log exists for the flights of 2026-12-06.

## Streamers

Boards 17 and 18 on the 2026-12-12 rocket fell with red streamers on them so they could be seen, and no parachutes. Board 15 stayed attached to the rocket and came down with it, so its descent is the rocket's and not a ChipSat's. Some other tests were flown without a streamer. Which ones isn't recorded, so `streamer` in flight.json is "unknown" for every other board. A streamer changes the fall speed and the spin, so don't put those falls together with bare ones.

## Left out

Positions of the roof drop, hardware ids of the boards and receivers, and everything logged on the bench or between flights. Another team's receivers also heard both flights of 2026-10-17, and their packets are not here.
