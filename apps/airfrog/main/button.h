// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// The recovery button while Airfrog runs. A 3 s hold starts the access point
// started with the recovery button (server_button()).

#ifndef BUTTON_H
#define BUTTON_H

#include "esp_err.h"

esp_err_t button_start(void);

#endif
