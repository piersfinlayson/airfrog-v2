// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// The factory app in the factory partition.

#ifndef FACTORY_APP_H
#define FACTORY_APP_H

#include <stdint.h>

#include "command.h"

// Reads the factory app, checking its image. Run once, before
// factory_app_info().
void factory_app_read(void);

// af_factory_info() of the factory app. The version is 0.0.0 and the commit ""
// when there isn't a valid one.
void factory_app_info(uint8_t version[3], char commit[AF_COMMIT_MAX + 1]);

#endif
