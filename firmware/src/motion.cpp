#include "motion.h"

#include <Arduino.h>

#ifndef DESKPET_PAN_PIN
#define DESKPET_PAN_PIN 1
#endif

#ifndef DESKPET_TILT_PIN
#define DESKPET_TILT_PIN 3
#endif

// The defaults use the TF-card signal pads. Clawdmeter does not initialize
// the TF card; override these at build time if those pads are unavailable.
static_assert(DESKPET_PAN_PIN != DESKPET_TILT_PIN, "DeskPet servo pins must differ");
static_assert(DESKPET_PAN_PIN != 18 && DESKPET_TILT_PIN != 18,
              "GPIO18 is the Clawdmeter right button");

constexpr uint32_t SERVO_HZ = 50;
constexpr uint8_t SERVO_BITS = 14;
constexpr uint16_t SERVO_MIN_US = 500;
constexpr uint16_t SERVO_MAX_US = 2500;
constexpr int16_t CENTER_DEG = 90;
constexpr uint32_t STEP_MS = 20;
constexpr uint32_t SEGMENT_MS = 180;

struct PendingCommand {
    uint8_t action;
    uint8_t intensity;
    uint8_t repetitions;
    bool ready;
};

static portMUX_TYPE command_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile PendingCommand pending = {0, 0, 0, false};
static int16_t pan_deg = CENTER_DEG;
static int16_t tilt_deg = CENTER_DEG;
static int16_t start_pan = CENTER_DEG;
static int16_t start_tilt = CENTER_DEG;
static int16_t target_pan = CENTER_DEG;
static int16_t target_tilt = CENTER_DEG;
static uint8_t active_action = 0;
static uint8_t active_intensity = 0;
static uint8_t repetitions_left = 0;
static uint8_t phase = 0;
static uint32_t segment_started = 0;
static uint32_t last_step = 0;

static uint32_t degrees_to_duty(int16_t degrees) {
    degrees = constrain(degrees, 0, 180);
    uint32_t pulse_us = map(degrees, 0, 180, SERVO_MIN_US, SERVO_MAX_US);
    return (pulse_us * ((1UL << SERVO_BITS) - 1)) / 20000UL;
}

static void write_angles(int16_t pan, int16_t tilt) {
    pan_deg = constrain(pan, 55, 125);
    tilt_deg = constrain(tilt, 60, 120);
    ledcWrite(DESKPET_PAN_PIN, degrees_to_duty(pan_deg));
    ledcWrite(DESKPET_TILT_PIN, degrees_to_duty(tilt_deg));
}

static void begin_segment(int16_t pan, int16_t tilt, uint32_t now) {
    start_pan = pan_deg;
    start_tilt = tilt_deg;
    target_pan = pan;
    target_tilt = tilt;
    segment_started = now;
}

static void begin_phase(uint32_t now) {
    int16_t amplitude = active_intensity == 0 ? 12 : 22;
    if (active_action == MOTION_NOD) {
        if (phase == 0) begin_segment(CENTER_DEG, CENTER_DEG + amplitude, now);
        else if (phase == 1) begin_segment(CENTER_DEG, CENTER_DEG - amplitude, now);
        else begin_segment(CENTER_DEG, CENTER_DEG, now);
    } else if (active_action == MOTION_SHAKE) {
        if (phase == 0) begin_segment(CENTER_DEG - amplitude, CENTER_DEG, now);
        else if (phase == 1) begin_segment(CENTER_DEG + amplitude, CENTER_DEG, now);
        else begin_segment(CENTER_DEG, CENTER_DEG, now);
    } else {
        begin_segment(CENTER_DEG, CENTER_DEG, now);
    }
}

void motion_init(void) {
    bool pan_ok = ledcAttach(DESKPET_PAN_PIN, SERVO_HZ, SERVO_BITS);
    bool tilt_ok = ledcAttach(DESKPET_TILT_PIN, SERVO_HZ, SERVO_BITS);
    write_angles(CENTER_DEG, CENTER_DEG);
    Serial.printf("Motion: pan GPIO%d=%s, tilt GPIO%d=%s\n",
                  DESKPET_PAN_PIN, pan_ok ? "OK" : "FAILED",
                  DESKPET_TILT_PIN, tilt_ok ? "OK" : "FAILED");
}

bool motion_command(uint8_t action, uint8_t intensity, uint8_t repetitions) {
    if (action < MOTION_NOD || action > MOTION_CENTER || intensity > 1 ||
        repetitions < 1 || repetitions > 2) {
        return false;
    }
    portENTER_CRITICAL(&command_mux);
    pending.action = action;
    pending.intensity = intensity;
    pending.repetitions = action == MOTION_CENTER ? 1 : repetitions;
    pending.ready = true;
    portEXIT_CRITICAL(&command_mux);
    return true;
}

void motion_tick(void) {
    uint32_t now = millis();
    PendingCommand command = {};
    portENTER_CRITICAL(&command_mux);
    if (pending.ready) {
        command.action = pending.action;
        command.intensity = pending.intensity;
        command.repetitions = pending.repetitions;
        command.ready = true;
        pending.ready = false;
    }
    portEXIT_CRITICAL(&command_mux);

    if (command.ready) {
        active_action = command.action;
        active_intensity = command.intensity;
        repetitions_left = command.repetitions;
        phase = active_action == MOTION_CENTER ? 2 : 0;
        begin_phase(now);
    }
    if (active_action == 0 || now - last_step < STEP_MS) return;
    last_step = now;

    uint32_t elapsed = now - segment_started;
    uint32_t progress = min(elapsed, SEGMENT_MS);
    int16_t pan = start_pan + ((target_pan - start_pan) * (int32_t)progress) / SEGMENT_MS;
    int16_t tilt = start_tilt + ((target_tilt - start_tilt) * (int32_t)progress) / SEGMENT_MS;
    write_angles(pan, tilt);
    if (elapsed < SEGMENT_MS) return;

    if (phase < 2) {
        phase++;
        begin_phase(now);
    } else if (--repetitions_left > 0) {
        phase = 0;
        begin_phase(now);
    } else {
        active_action = 0;
        write_angles(CENTER_DEG, CENTER_DEG);
    }
}
