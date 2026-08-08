#pragma once
#include <stdint.h>

void imu_init(void);
void imu_tick(void);            // call from loop(), handles auto-rotation
uint8_t imu_get_rotation(void); // current rotation 0-3
bool imu_get_accel(float* ax, float* ay, float* az);
bool imu_get_gyro(float* gx, float* gy, float* gz); // deg/s
void imu_lock_rotation(bool locked);
