// The GT911 touch controller on Arduino's Wire bus, shared by both boards (board.cpp for
// the Waveshare ESP32-S3, board_p4.cpp for the CrowPanel ESP32-P4). The board resets the
// controller with INT held low first, which selects its 0x5D address.
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "board.h"

namespace gt911 {

// One I2C write under the bus lock the touch task also takes, for other chips on the same
// bus (the S3 board's CH422G expander). Before startTask() there is no lock and none needed.
bool i2cWrite(uint8_t addr, const uint8_t *data, size_t len);

// Checks the controller answers and raises its low-power timeout. False if it isn't there.
bool begin();

// Starts the touch task: it polls the GT911 every 8 ms on core 0, so touch keeps being read
// while the loop draws. False if there's no GT911 or it couldn't start (read() then polls
// the controller itself).
bool startTask();

// The latest, in the controller's own coordinates. See board::readTouch().
bool read(int16_t &x, int16_t &y);

board::TouchInfo info();

}  // namespace gt911
