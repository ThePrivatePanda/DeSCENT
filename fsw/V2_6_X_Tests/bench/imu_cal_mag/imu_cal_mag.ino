// Magnetometer hard and soft iron calibration, saved to the IMU's own flash (DCD). Only the mag's
// calibration runs, the accel's and gyro's saved ones are left as they are. Radio, GPS and flash untouched.
// ./build.sh flash --sketch imu_cal_mag, take it off the probe and run it on the battery. Away from
// metal, turn it slowly through every orientation (figure-8s, each axis about 180 deg and back) until
// the LED goes solid.
// LED every 2 s: 1-3 blinks is the accuracy (3 high), one quick flicker is 0. Solid: accuracy held at
// 3 for 5 s and the save went through. Fast flicker: error (no IMU, a command failed, save refused).
// Console PB7/PB6 at 115200 on the probe: the enables, accuracy changes, x y z in uT once a second.

#include "../imu_cal.h"

void setup()
{
  calSetup(CalSensor::Mag);
}

void loop()
{
  calLoop();
}
