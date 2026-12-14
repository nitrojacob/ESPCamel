#pragma once

#include <string>

// Start OTA from the provided HTTPS URL. Returns true if the OTA task was started.
// Accept a C string to avoid ABI/mangling issues across translation units.
bool ota_start_from_url(const char *url);
