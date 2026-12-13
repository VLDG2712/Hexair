// Network.h — WiFi connection and reconnection.
#pragma once

#include <Arduino.h>

void wifiConnect();
// Reconnects if the link dropped; safe to call every loop.
void wifiCheck();
