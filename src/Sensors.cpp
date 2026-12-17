// Sensors.cpp — AHT21, ENS160, BMP580 and PMS5003 sampling.
#include "Sensors.h"

#include "Config.h"
#include "Constants.h"
#include "Globals.h"


// PMS5003 frame bookkeeping for pollPms().
static uint32_t pmsLastFrameMs = 0;
static bool     pmsHaveFrame   = false;
// The sensor's slowest frame interval is 2.3 s; several missed in a row
// means it is gone (unplugged, or the fan stopped).
static constexpr uint32_t PMS_STALE_MS = 10000;

bool pollPms() {
  bool got = false;
  while (pmsSerial.available()) {
    // PMS::read() consumes one byte per call and returns true on the byte
    // that completes a valid frame, at which point pmsData holds its values.
    if (pms.read(pmsData)) got = true;
  }
  if (got) {
    pmsLastFrameMs = millis();
    pmsHaveFrame   = true;
  }
  return got;
}

// AHT21/ENS160 are flagged after this many failed reads in a row. Reads keep
// being retried, and the flag clears on the next good one.
static constexpr uint8_t FAILS_BEFORE_FLAG = 3;
// In standard mode the ENS160 has new data every second. Going this long
// without any means it left standard mode (a brown-out resets it to sleep).
// Generous on purpose: re-initialising restarts the sensor's own warm-up.
static constexpr uint32_t ENS_STALL_MS = 30000;

static uint8_t  ahtFails     = 0;
static uint8_t  ensFails     = 0;
static bool     ensArmed     = false;   // stall timer started
static uint32_t ensLastNewMs = 0;

static void countFail(uint8_t& fails, bool& ok) {
  if (fails < 255) fails++;
  if (fails >= FAILS_BEFORE_FLAG) ok = false;
}

// One ENS160 read: DATA_STATUS (0x20) and, when it reports new data, the
// DATA_AQI/TVOC/ECO2 block (0x21-0x25). The status register is read exactly
// once: reading it separately and then calling ens160.measure(), which reads
// it again, never produced data on the real sensor (the first read appears
// to consume NEWDAT), and the stall check then reset the sensor every 10 s.
struct EnsSample {
  uint8_t  status;
  bool     fresh;
  uint8_t  aqi;
  uint16_t tvoc, eco2;
};

// Returns false if the sensor does not answer on the bus.
static bool ensRead(EnsSample& out) {
  Wire.beginTransmission(ADDR_ENS160);
  Wire.write(ENS160_REG_DATA_STATUS);
  if (Wire.endTransmission() != 0) return false;
  if (Wire.requestFrom((uint8_t)ADDR_ENS160, (uint8_t)6) != 6) return false;
  uint8_t b[6];
  for (uint8_t i = 0; i < 6; i++) b[i] = Wire.read();
  out.status = b[0];
  out.fresh  = IS_NEWDAT(b[0]);
  out.aqi    = b[1] & 0x07;  // AQI-UBA is bits 2:0; the rest is reserved
  out.tvoc   = b[2] | ((uint16_t)b[3] << 8);
  out.eco2   = b[4] | ((uint16_t)b[5] << 8);
  return true;
}

//Sensors
void readSensors() {
  if (sensors.ahtFound) {
    sensors_event_t hum, temp;
    // getEvent() returns false on an I2C error without filling hum/temp. The
    // result used to be ignored, publishing whatever was on the stack.
    if (aht.getEvent(&hum, &temp)) {
      sensors.temperature = temp.temperature + cfg.temp_offset;
      sensors.humidity    = constrain(hum.relative_humidity + cfg.hum_offset,
                                      0.0f, 100.0f);
      ahtFails = 0;
      sensors.ahtOk = true;
    } else {
      countFail(ahtFails, sensors.ahtOk);  // last good values stay
    }
  }

  if (sensors.ensFound) {
    // Compensate with real AHT21 data only; otherwise the ENS160 keeps
    // the last values it was given.
    if (sensors.ahtOk) ens160.set_envdata(sensors.temperature, sensors.humidity);

    // This used measure(true), which spins until new data arrives: an ENS160
    // that stopped producing data hung loop() until the watchdog rebooted the
    // board, and one that dropped off the bus read back as all 0xFF, which
    // was published as eCO2/TVOC 65535 and AQI 255.
    if (!ensArmed) {
      ensLastNewMs = millis();
      ensArmed = true;
    }
    EnsSample e;
    if (!ensRead(e)) {
      countFail(ensFails, sensors.ensOk);
    } else {
      ensFails = 0;
      sensors.ensValidity = (e.status >> 2) & 0x03;
      if (e.fresh) {
        sensors.eco2  = e.eco2;
        sensors.tvoc  = e.tvoc;
        sensors.aqi   = e.aqi;
        ensLastNewMs  = millis();
        sensors.ensOk = true;
      } else if (millis() - ensLastNewMs > ENS_STALL_MS) {
        Serial.println("ENS160: no new data for 30 s, re-initialising");
        if (ens160.begin()) ens160.setMode(ENS160_OPMODE_STD);
        ensLastNewMs  = millis();
        sensors.ensOk = false;
      }
    }
  }

  if (sensors.bmpOk) {
    // Adafruit_BMP5xx::readPressure() already returns hPa (see its doc comment
    // in Adafruit_BMP5xx.cpp) — no Pa->hPa conversion needed here.
    sensors.pressure_hPa = bmp.readPressure();
    sensors.bmp_temp     = bmp.readTemperature();
    sensors.altitude_m   = bmp.readAltitude(1013.25f);
  }

  // The PMS5003 streams on its own (active mode, see setup()); take the
  // newest frame and flag the sensor when frames stop arriving.
  pollPms();
  sensors.pmsOk = pmsHaveFrame && (millis() - pmsLastFrameMs < PMS_STALE_MS);
  if (sensors.pmsOk) {
    sensors.pm1_0 = pmsData.PM_AE_UG_1_0;
    sensors.pm2_5 = pmsData.PM_AE_UG_2_5;
    sensors.pm10  = pmsData.PM_AE_UG_10_0;
  }

  sensors.chipTemp = (float)temperatureRead();

  // Ready once the configured warm-up has passed and the ENS160 reports
  // normal operation itself. It flags warm-up for about 3 minutes after every
  // power-up, longer than the 120 s default, and readings were marked ready
  // a minute early. 64-bit uptime: with millis(), `ready` dropped back to
  // false for warmup_ms every 49.7 days.
  bool timerDone = uptimeMs() >= cfg.warmup_ms;
  bool ensValid  = !sensors.ensFound || sensors.ensValidity == 0;
  sensors.ready  = timerDone && ensValid;
}

