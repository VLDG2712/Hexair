// WebApi.h — HTTP API and the built-in dashboard.
#pragma once

#include <Arduino.h>

// Creates the WebServer on the configured port, registers every route
// and starts listening. Handlers themselves stay internal.
void webServerBegin();

// Snapshots the current readings as the /air response. Call on the sampling
// task right after readSensors(); /air then serves that snapshot to every
// client, and each response is one consistent sample.
void webApiPublishAir();
