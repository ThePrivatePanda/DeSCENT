// Gyro zero-rate offset calibration, saved to the IMU's own flash (DCD). Only the gyro's calibration
// runs (with on-table calibration), the accel's and mag's saved ones are left as they are. Radio, GPS
// and flash untouched.
// ./build.sh flash --sketch imu_cal_gyro, take it off the probe, plug in the battery and put it down
// on a table. Don't touch it until the LED goes solid.
// LED every 2 s: 1-3 blinks is the accuracy (3 high), one quick flicker is 0. Solid: accuracy held at
// 3 for 5 s and the save went through. Fast flicker: error (no IMU, a command failed, save refused).
// Console PB7/PB6 at 115200 on the probe: the enables, accuracy changes, x y z in rad/s once a second.

#include "../imu_cal.h"

void setup()
{
  calSetup(CalSensor::Gyro);
}

void loop()
{
  calLoop();
}
