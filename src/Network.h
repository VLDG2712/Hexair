// Network.h — WiFi connection and reconnection.
#pragma once

#include <Arduino.h>

// Starts connecting with the stored credentials. Non-blocking.
void wifiConnect();
// Reconnects if the link dropped; safe to call every loop. If the stored
// credentials have not connected since boot (or since they were changed),
// attempts start alternating with the compiled-in secrets.h credentials
// after a few minutes, so a typo can't lock the device off the network.
void wifiCheck();
// Call after the stored WiFi credentials change. The reconnect happens in
// wifiCheck() shortly afterwards, so the HTTP response can still go out.
void wifiCredentialsChanged();
// True while the current attempt or connection uses the secrets.h fallback.
bool wifiOnFallback();
