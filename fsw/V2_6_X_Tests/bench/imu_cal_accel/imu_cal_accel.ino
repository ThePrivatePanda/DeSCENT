// Accelerometer zero-g offset calibration, saved to the IMU's own flash (DCD). Only the accel's
// calibration runs, the gyro's and mag's saved ones are left as they are. Radio, GPS and flash untouched.
// ./build.sh flash --sketch imu_cal_accel, take it off the probe and run it on the battery. Rest it
// still on each of its 6 faces in turn, a few seconds each, until the LED goes solid. CEVA says 4-6
// faces at about 1 s each is enough (1000-4044 v1.6), the order doesn't matter.
// LED every 2 s: 1-3 blinks is the accuracy (3 high), one quick flicker is 0. Solid: accuracy held at
// 3 for 5 s and the save went through. Fast flicker: error (no IMU, a command failed, save refused).
// Console PB7/PB6 at 115200 on the probe: the enables, accuracy changes, x y z in m/s^2 once a second.

#include "../imu_cal.h"

void setup()
{
  calSetup(CalSensor::Accel);
}

void loop()
{
  calLoop();
}
