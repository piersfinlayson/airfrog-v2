// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// The extension commands of AIRFROG_CMD, and EXT_CMD, on the store
// (docs/websocket-protocol.md). It doesn't depend on ESP-IDF.

#ifndef AF_EXT_COMMAND_H
#define AF_EXT_COMMAND_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "command.h"
#include "extensions.h"

// Runs the AIRFROG_CMD command, GET_EXTENSIONS to GET_EXTENSION_METADATA,
// with fields p[0..len) from caller, as af_command() does. A response with
// fields is in result->msg.
void af_ext_command(af_ext_store_t *store, const af_core_t *core,
                    const af_caller_t *caller, uint16_t command,
                    const uint8_t *p, size_t len,
                    af_command_result_t *result);

// EXT_CMD's ERROR code for a payload p that af_receive() accepted, when the
// extension's module can't accept it: OUT_OF_RANGE when the extension isn't
// installed, otherwise NOT_RUNNING.
af_err_t af_ext_cmd(const af_ext_store_t *store, const uint8_t *p);

#endif
