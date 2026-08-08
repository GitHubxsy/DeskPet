#pragma once

#include <stdint.h>

enum motion_action_t : uint8_t {
    MOTION_NOD = 0x01,
    MOTION_SHAKE = 0x02,
    MOTION_CENTER = 0x03,
};

void motion_init(void);
void motion_tick(void);
bool motion_command(uint8_t action, uint8_t intensity, uint8_t repetitions);
