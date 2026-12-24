// Optional authorization for firmware uploads.
//
// The web panel is passwordless on purpose (see README, "About the panel's
// security"), and this keeps that default: with no token stored, every request
// is accepted exactly as before. When a token IS stored, every state-changing
// request must carry it in the X-OTA-Token header. That header is the only
// accepted place for it, and there is deliberately no ?token= query parameter:
// a credential in a URL leaks through browser history, access logs, the serial
// log and the Referer header. It is what makes "the panel is open" a decision
// that can be narrowed without changing the firmware's architecture.
//
// Why it lives in its own NVS key and not in the settings blob: adding a field
// to settings_t makes the blob longer, and an older firmware rejects a longer
// blob and boots on RAM defaults. The token must not be able to trigger that,
// so it never touches `cfg`.
//
// What this is NOT: it is not authentication of the publisher, and it protects
// nothing against someone who can read the flash. It only stops an
// unauthenticated upload on an exposed interface.
#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "esp_err.h"

#define FW_AUTH_TOKEN_MIN 4
#define FW_AUTH_TOKEN_MAX 64

// Read the stored token (if any) into RAM. Called once at startup, before the
// web server accepts a request.
esp_err_t fw_auth_load(void);

// True when a token is stored, i.e. when the guard is in force.
bool fw_auth_required(void);

// Store (or clear, with NULL or an empty string) the token. Validates the
// length and rejects anything that could not be sent in a header.
esp_err_t fw_auth_set(const char *token);

// Compare a supplied token against the stored one. False when no token is
// stored is impossible: callers check fw_auth_required() first.
bool fw_auth_verify(const char *token);
