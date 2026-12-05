// SPDX-License-Identifier: GPL-3.0-or-later
// Crashpad-free bridge used when SNOW_SHOT_ENABLE_CRASH_REPORTING is OFF.
// It keeps the logging/emergency surface intact while reporting crash capture
// as unavailable, so dynamic-CRT builds never link the static-CRT crashpad port.
#include "diagnosticsbridge.h"

namespace {
const char kEmpty[] = "";
}

extern "C" {
int snow_diag_start(const char*, const char*, const char*, const char*, const char*) {
    return 0;
}

int snow_diag_attach(const char*, const char*, const char*) {
    return 0;
}

void snow_diag_prepare(const char*, const char*, const char*) {}

const char* snow_diag_pipe(void) {
    return kEmpty;
}

const char* snow_diag_database(void) {
    return kEmpty;
}

#ifdef __APPLE__
int snow_diag_healthy(void) {
    return 0;
}
#endif

void snow_diag_open_emergency(const char*) {}

void snow_diag_emergency(const char*, size_t) {}

void snow_diag_fatal(const char*) {}

void snow_diag_breadcrumb(const char*, size_t) {}

void snow_diag_panic(const unsigned char*, size_t) {}

void snow_diag_shutdown(void) {}
}
