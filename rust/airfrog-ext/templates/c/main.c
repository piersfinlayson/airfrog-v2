/* The {{name}} extension's WASM module. Logs each event. */

#include "airfrog_ext.h"

static void on_target(void *ctx, const afx_target_t *target)
{
    (void)ctx;
    afx_logf(AFX_LOG_INFO, "target state %u, firmware %u",
             (uint32_t)target->state, (uint32_t)target->firmware);
}

static void on_command(void *ctx, afx_client_t client, const uint8_t *data,
                       uint32_t len)
{
    (void)ctx;
    (void)data;
    afx_logf(AFX_LOG_INFO, "command from client %d, %u bytes", client, len);
}

static void on_disconnect(void *ctx, afx_client_t client)
{
    (void)ctx;
    afx_logf(AFX_LOG_INFO, "client %d disconnected", client);
}

void afx_start(void)
{
    afx_log(AFX_LOG_INFO, "started");
    afx_on_target(on_target, 0);
    afx_on_command(on_command, 0);
    afx_on_disconnect(on_disconnect, 0);
}
