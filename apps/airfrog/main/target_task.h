// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// The target's task. It owns SWD, I2C and Airfrog's GPIOs on J1 and J2, runs
// IDENTIFY and TARGET_CMD requests one at a time, and identifies and checks
// the target between them.

#ifndef TARGET_TASK_H
#define TARGET_TASK_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "command.h"
#include "esp_err.h"
#include "target.h"

typedef struct target_job {
    af_job_t job;
    // The session that sent the request.
    uint32_t session;
    // The extension module's operation the request is for, or NULL.
    void *ext;
    // The number of the claim the request runs under, or 0.
    uint32_t claim;
    atomic_bool gone;
    // The block from malloc() that contains the request, freed with the job, or
    // NULL.
    uint8_t *request;
    // The response payload is at msg + AF_HEADER_LEN.
    uint8_t *msg;
    // The next finished job waiting for the HTTP server's task.
    struct target_job *next;
} target_job_t;

// Both are called from the target's task. done is called for every job
// submitted.
typedef void (*target_done_t)(target_job_t *job);
typedef void (*target_changed_t)(void);

esp_err_t target_start(const af_settings_t *settings, target_done_t done,
                       target_changed_t changed);

// req stays valid until the job is freed. Returns NULL when out of memory.
target_job_t *target_job_new(uint16_t type, const uint8_t *req, size_t len);
void target_job_free(target_job_t *job);
bool target_submit(target_job_t *job);

// The latest TARGET payload. Returns its length.
size_t target_report(uint8_t *out);

uint32_t target_active_board(void);

// The claim numbered claim has ended. The target's task releases every line
// its holder used, unless a request under a later claim has done so.
void target_claim_ended(uint32_t claim);
void target_settings(const af_settings_t *settings);

#endif
