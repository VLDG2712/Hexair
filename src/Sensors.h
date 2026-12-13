// Sensors.h — periodic sensor sampling.
#pragma once

#include <Arduino.h>

// Reads every sensor into the shared `sensors` struct.
void readSensors();

// Drains the PMS5003's UART, keeping the newest complete frame in pmsData.
// Non-blocking; call on every loop pass so frames never pile up in the
// buffer. Returns true if at least one new frame arrived.
bool pollPms();
