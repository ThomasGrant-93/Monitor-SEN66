// Local web server: status panel, configuration and OTA update.
// All local, no cloud. Listens on port 80 both on the home network and on the
// configuration access point (192.168.4.1).
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#include "air.h"

// Callback through which the server asks for the latest sample (access to the
// shared state is protected by whoever implements it).
typedef void (*webcfg_sample_fn)(air_sample_t *out);

esp_err_t webcfg_start(webcfg_sample_fn get_sample);

// Forced CO2 recalibration. The panel only REQUESTS it; the sensor task runs
// it, because the command requires measurement to be STOPPED and doing the
// stop/start from the server thread would clash with the once-per-second
// read. `request` returns false if it cannot be accepted right now, and
// `status` gives the text of the last attempt to show in the panel.
typedef bool (*webcfg_recal_fn)(uint16_t target_ppm);

typedef void (*webcfg_recal_status_fn)(char *out, size_t len);

void webcfg_set_co2_recal(webcfg_recal_fn request, webcfg_recal_status_fn status);

// Stop and start measurement by hand, for diagnostics. Same route as
// recalibration: the panel only requests it. While stopped, nothing is
// measured.
typedef bool (*webcfg_fan_fn)(bool on);

void webcfg_set_fan(webcfg_fan_fn fn);

// Fan cleaning. Like recalibration: the panel only requests it, sensor_task
// runs it (the command requires the sensor to be stopped).
typedef bool (*webcfg_fanclean_fn)(void);

void webcfg_set_fan_clean(webcfg_fanclean_fn fn);
