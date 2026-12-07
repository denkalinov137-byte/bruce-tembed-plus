#pragma once
#include <stdint.h>

// Session counters for radio activity. Reset on reboot; visible in Others > Radio Stats.
extern volatile uint32_t statDeauthFrames;
extern volatile uint32_t statBleAdverts;
