#include "imu.h"
#include "display_cfg.h"
#include <Arduino.h>

// Poll and hysteresis timing
#define IMU_POLL_MS       33     // read accel at ~30 Hz for fluid/motion responsiveness
#define STABLE_TIME_MS    300    // orientation must be stable this long before rotating
#define TILT_THRESHOLD    0.5f   // ~30 degrees from axis (sin(30) ~ 0.5)

static uint8_t  current_rotation = 0;
static uint8_t  candidate_rotation = 0;
static uint32_t candidate_since = 0;
static uint32_t last_poll_ms = 0;
static bool     imu_ok = false;
static float    last_ax = 0.0f;
static float    last_ay = 0.0f;
static float    last_az = -1.0f;
static float    last_gx = 0.0f;
static float    last_gy = 0.0f;
static float    last_gz = 0.0f;
static bool     gyro_ok = false;
static bool     rotation_locked = false;
static uint8_t  locked_rotation = 0;

// Determine target rotation from accelerometer gravity vector.
// Returns 0-3 or 255 if ambiguous (e.g. face-up/face-down).
static uint8_t accel_to_rotation(float ax, float ay) {
    float abs_ax = fabsf(ax);
    float abs_ay = fabsf(ay);

    if (abs_ax < TILT_THRESHOLD && abs_ay < TILT_THRESHOLD) {
        return 255;  // ambiguous, keep current
    }

    if (abs_ay > abs_ax) {
        return (ay > 0) ? 3 : 1;
    } else {
        return (ax > 0) ? 0 : 2;
    }
}

void imu_init(void) {
    if (!imu.begin(Wire, QMI8658_L_SLAVE_ADDRESS, IIC_SDA, IIC_SCL)) {
        Serial.println("QMI8658 init failed");
        return;
    }
    Serial.println("QMI8658 init OK");

    imu.configAccelerometer(
        SensorQMI8658::ACC_RANGE_4G,
        SensorQMI8658::ACC_ODR_125Hz,
        SensorQMI8658::LPF_MODE_3);
    imu.enableAccelerometer();

    gyro_ok = imu.configGyroscope(
        SensorQMI8658::GYR_RANGE_512DPS,
        SensorQMI8658::GYR_ODR_112_1Hz,
        SensorQMI8658::LPF_MODE_3) == 0;
    if (gyro_ok) imu.enableGyroscope();

    imu_ok = true;
}

void imu_tick(void) {
    if (!imu_ok) return;

    uint32_t now = millis();
    if (now - last_poll_ms < IMU_POLL_MS) return;
    last_poll_ms = now;

    float ax, ay, az;
    if (!imu.getAccelerometer(ax, ay, az)) return;
    last_ax = ax;
    last_ay = ay;
    last_az = az;

    float gx, gy, gz;
    if (gyro_ok && imu.getGyroscope(gx, gy, gz)) {
        last_gx = gx;
        last_gy = gy;
        last_gz = gz;
    }

    if (rotation_locked) return;

    uint8_t target = accel_to_rotation(ax, ay);
    if (target == 255 || target == current_rotation) {
        candidate_rotation = current_rotation;
        return;
    }

    if (target != candidate_rotation) {
        candidate_rotation = target;
        candidate_since = now;
    } else if (now - candidate_since >= STABLE_TIME_MS) {
        current_rotation = target;
        Serial.printf("Rotation: %d\n", current_rotation);
    }
}

uint8_t imu_get_rotation(void) {
    if (rotation_locked) return locked_rotation;
    return current_rotation;
}

bool imu_get_accel(float* ax, float* ay, float* az) {
    if (!imu_ok) return false;
    if (ax) *ax = last_ax;
    if (ay) *ay = last_ay;
    if (az) *az = last_az;
    return true;
}

bool imu_get_gyro(float* gx, float* gy, float* gz) {
    if (!imu_ok || !gyro_ok) return false;
    if (gx) *gx = last_gx;
    if (gy) *gy = last_gy;
    if (gz) *gz = last_gz;
    return true;
}

void imu_lock_rotation(bool locked) {
    if (locked && !rotation_locked) locked_rotation = current_rotation;
    rotation_locked = locked;
}
