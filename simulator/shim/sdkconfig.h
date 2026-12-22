// Stand-in for ESP-IDF's build settings: the simulator is the S3 deck (800x480, board.h's
// default). Only what the firmware's shared sources read.
#pragma once

#define CONFIG_IDF_TARGET "esp32s3"
#define CONFIG_IDF_FIRMWARE_CHIP_ID 0x0009
