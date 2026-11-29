/**
 * @file airfrog_ext_impl.h
 * @brief Code that airfrog_ext.h requires. Included by airfrog_ext.h.
 */
#ifndef AIRFROG_EXT_IMPL_H
#define AIRFROG_EXT_IMPL_H

#ifdef __wasm__

/* The log line buffer for afx_logf(). Airfrog truncates lines itself. */
#define AFX_IMPL_LOG_LINE     128
#define AFX_EXPORT(name) __attribute__((export_name(#name), weak))

/* AFX_API sets only the import module. Without an import name wasm-ld
 * reports each function as undefined, so each is declared again here with
 * one. */
#define AFX_IMPORT(name) __attribute__((import_name(#name)))

/* Airfrog calls afx_start() by its export name. */
__attribute__((export_name("afx_start"))) void afx_start(void);

AFX_IMPORT(afx_stop) afx_err_t afx_stop(void);
AFX_IMPORT(afx_timer_start) afx_err_t afx_timer_start(uint32_t ms, bool repeat, afx_timer_fn *fn, void *ctx, afx_timer_t *timer);
AFX_IMPORT(afx_timer_stop) afx_err_t afx_timer_stop(afx_timer_t timer);
AFX_IMPORT(afx_uptime_ms) uint64_t afx_uptime_ms(void);
AFX_IMPORT(afx_on_target) afx_err_t afx_on_target(afx_target_fn *fn, void *ctx);
AFX_IMPORT(afx_on_target_remove) afx_err_t afx_on_target_remove(void);
AFX_IMPORT(afx_claim) afx_err_t afx_claim(void);
AFX_IMPORT(afx_release) afx_err_t afx_release(void);
AFX_IMPORT(afx_identify) afx_err_t afx_identify(uint16_t flags, const af_firmware_t *firmware, uint32_t count, afx_done_fn *done, void *ctx);
AFX_IMPORT(afx_target_cmd) afx_err_t afx_target_cmd(uint16_t service, uint16_t operation, const void *fields, uint32_t len, afx_done_fn *done, void *ctx);
AFX_IMPORT(afx_target_offers) bool afx_target_offers(uint16_t service, uint16_t operation);
AFX_IMPORT(afx_on_command) afx_err_t afx_on_command(afx_command_fn *fn, void *ctx);
AFX_IMPORT(afx_on_command_remove) afx_err_t afx_on_command_remove(void);
AFX_IMPORT(afx_on_disconnect) afx_err_t afx_on_disconnect(afx_disconnect_fn *fn, void *ctx);
AFX_IMPORT(afx_on_disconnect_remove) afx_err_t afx_on_disconnect_remove(void);
AFX_IMPORT(afx_reply) afx_err_t afx_reply(const void *data, uint32_t len);
AFX_IMPORT(afx_notify) afx_err_t afx_notify(afx_client_t client, const void *data, uint32_t len);
AFX_IMPORT(afx_tcp_connect) afx_err_t afx_tcp_connect(const char *host, uint16_t port, afx_socket_fn *fn, void *ctx, afx_socket_t *socket);
AFX_IMPORT(afx_tls_connect) afx_err_t afx_tls_connect(const char *host, uint16_t port, const char *ca_pem, afx_socket_fn *fn, void *ctx, afx_socket_t *socket);
AFX_IMPORT(afx_udp_open) afx_err_t afx_udp_open(const char *host, uint16_t port, afx_socket_fn *fn, void *ctx, afx_socket_t *socket);
AFX_IMPORT(afx_socket_send) afx_err_t afx_socket_send(afx_socket_t socket, const void *data, uint32_t len, uint32_t *sent);
AFX_IMPORT(afx_socket_close) afx_err_t afx_socket_close(afx_socket_t socket);
AFX_IMPORT(afx_value_load) afx_err_t afx_value_load(const char *key, void *value, uint32_t size, uint32_t *len);
AFX_IMPORT(afx_value_save) afx_err_t afx_value_save(const char *key, const void *value, uint32_t len, afx_done_fn *done, void *ctx);
AFX_IMPORT(afx_value_delete) afx_err_t afx_value_delete(const char *key, afx_done_fn *done, void *ctx);
AFX_IMPORT(afx_status_led_set) afx_err_t afx_status_led_set(af_status_led_mode_t mode);
AFX_IMPORT(afx_rgb_set) afx_err_t afx_rgb_set(uint16_t flags, const uint8_t *colours, uint32_t count, afx_done_fn *done, void *ctx);
AFX_IMPORT(afx_airfrog_get) afx_err_t afx_airfrog_get(uint16_t command, const void *fields, uint32_t fields_len, void *response, uint32_t size, uint32_t *len);
AFX_IMPORT(afx_random_fill) afx_err_t afx_random_fill(void *buf, uint32_t len);
AFX_IMPORT(afx_log) afx_err_t afx_log(afx_log_level_t level, const char *line);

static inline void afx_put16(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static inline void afx_put32(uint8_t *p, uint32_t v)
{
    afx_put16(p, v);
    afx_put16(p + 2, v >> 16);
}

/* A pin name longer than the AWP pin field returns false. */
static inline bool afx_put_pin(uint8_t *p, const char *pin)
{
    unsigned i = 0;
    for (; pin && i < AF_PIN_NAME_LEN && pin[i]; i++)
        p[i] = (uint8_t)pin[i];
    for (unsigned j = i; j < AF_PIN_NAME_LEN; j++)
        p[j] = 0;
    return !pin || !pin[i];
}

static inline uint16_t afx_u16(const uint8_t *p)
{
    return (uint16_t)(p[0] | p[1] << 8);
}

static inline uint32_t afx_u32(const uint8_t *p)
{
    return afx_u16(p) | (uint32_t)afx_u16(p + 2) << 16;
}

static inline afx_err_t afx_reset(afx_done_fn *done, void *ctx)
{
    return afx_target_cmd(AF_SVC_RESET, AF_OP_RESET_RESET, 0, 0, done, ctx);
}

static inline afx_err_t afx_reset_boot(afx_done_fn *done, void *ctx)
{
    return afx_target_cmd(AF_SVC_RESET, AF_OP_RESET_RESET_BOOT, 0, 0, done, ctx);
}

static inline afx_err_t afx_reset_pins(const afx_reset_pins_t *pins, afx_done_fn *done,
                                       void *ctx)
{
    uint8_t f[AF_RESET_PINS_LEN] = {0};
    if (!afx_put_pin(f + AF_RESET_PINS_RESET_PIN_OFFSET, pins->reset_pin)
        || !afx_put_pin(f + AF_RESET_PINS_BOOT_PIN_OFFSET, pins->boot_pin))
        return AFX_ERR_OUT_OF_RANGE;
    afx_put16(f + AF_RESET_PINS_RESET_LEVEL_OFFSET, pins->reset_level);
    afx_put16(f + AF_RESET_PINS_RESET_MS_OFFSET, pins->reset_ms);
    afx_put16(f + AF_RESET_PINS_BOOT_LEVEL_OFFSET, pins->boot_level);
    afx_put16(f + AF_RESET_PINS_BOOT_DELAY_MS_OFFSET, pins->boot_delay_ms);
    afx_put16(f + AF_RESET_PINS_BOOT_HOLD_MS_OFFSET, pins->boot_hold_ms);
    return afx_target_cmd(AF_SVC_RESET, AF_OP_RESET_RESET_PINS, f, sizeof f, done, ctx);
}

static inline afx_err_t afx_swd_read(uint32_t address, uint32_t length, uint16_t width,
                                     uint16_t flags, afx_done_fn *done, void *ctx)
{
    uint8_t f[AF_SWD_READ_LEN];
    afx_put32(f + AF_SWD_READ_ADDRESS_OFFSET, address);
    afx_put32(f + AF_SWD_READ_LENGTH_OFFSET, length);
    afx_put16(f + AF_SWD_READ_WIDTH_OFFSET, width);
    afx_put16(f + AF_SWD_READ_FLAGS_OFFSET, flags);
    return afx_target_cmd(AF_SVC_SWD_MEMORY, AF_OP_SWD_MEMORY_READ, f, sizeof f, done, ctx);
}

static inline afx_err_t afx_gpio_set(const char *pin, af_pin_level_t level, afx_done_fn *done,
                                     void *ctx)
{
    uint8_t f[AF_GPIO_SET_LEN] = {0};
    if (!afx_put_pin(f + AF_GPIO_SET_PIN_OFFSET, pin))
        return AFX_ERR_OUT_OF_RANGE;
    afx_put16(f + AF_GPIO_SET_LEVEL_OFFSET, level);
    return afx_target_cmd(AF_SVC_GPIO, AF_OP_GPIO_SET, f, sizeof f, done, ctx);
}

static inline afx_err_t afx_gpio_get(const char *pin, afx_done_fn *done, void *ctx)
{
    uint8_t f[AF_GPIO_GET_LEN];
    if (!afx_put_pin(f + AF_GPIO_GET_PIN_OFFSET, pin))
        return AFX_ERR_OUT_OF_RANGE;
    return afx_target_cmd(AF_SVC_GPIO, AF_OP_GPIO_GET, f, sizeof f, done, ctx);
}

/* One buffer for the PICOBOOT and RBCP request fields and their data. */
static inline uint8_t *afx_fields(void)
{
    static uint8_t f[AF_PICOBOOT_HEAD + AFX_TRANSFER_MAX];
    return f;
}

static inline afx_err_t afx_picoboot_command(uint16_t service, uint16_t operation,
                                             uint32_t timeout_ms,
                                             const uint8_t packet[AF_PICOBOOT_PACKET_LEN],
                                             const void *out, uint32_t out_len,
                                             afx_done_fn *done, void *ctx)
{
    uint8_t *f = afx_fields();
    if (out_len > AFX_TRANSFER_MAX)
        return AFX_ERR_OUT_OF_RANGE;
    afx_put32(f + AF_PICOBOOT_TIMEOUT_MS_OFFSET, timeout_ms);
    for (uint32_t i = 0; i < AF_PICOBOOT_PACKET_LEN; i++)
        f[AF_PICOBOOT_PACKET_OFFSET + i] = packet[i];
    for (uint32_t i = 0; i < out_len; i++)
        f[AF_PICOBOOT_HEAD + i] = ((const uint8_t *)out)[i];
    return afx_target_cmd(service, operation, f, AF_PICOBOOT_HEAD + out_len, done, ctx);
}

static inline afx_err_t afx_picoboot_rp2350_command(uint32_t timeout_ms,
                                                    const uint8_t packet[AF_PICOBOOT_PACKET_LEN],
                                                    const void *out, uint32_t out_len,
                                                    afx_done_fn *done, void *ctx)
{
    return afx_picoboot_command(AF_SVC_PICOBOOT_RP2350_SWD, AF_OP_PICOBOOT_RP2350_SWD_COMMAND,
                                timeout_ms, packet, out, out_len, done, ctx);
}

static inline afx_err_t afx_picoboot_rp2350_interface_reset(afx_done_fn *done, void *ctx)
{
    return afx_target_cmd(AF_SVC_PICOBOOT_RP2350_SWD, AF_OP_PICOBOOT_RP2350_SWD_INTERFACE_RESET,
                          0, 0, done, ctx);
}

static inline afx_err_t afx_picoboot_rp2040_command(uint32_t timeout_ms,
                                                    const uint8_t packet[AF_PICOBOOT_PACKET_LEN],
                                                    const void *out, uint32_t out_len,
                                                    afx_done_fn *done, void *ctx)
{
    return afx_picoboot_command(AF_SVC_PICOBOOT_RP2040_SWD, AF_OP_PICOBOOT_RP2040_SWD_COMMAND,
                                timeout_ms, packet, out, out_len, done, ctx);
}

static inline afx_err_t afx_picoboot_rp2040_interface_reset(afx_done_fn *done, void *ctx)
{
    return afx_target_cmd(AF_SVC_PICOBOOT_RP2040_SWD, AF_OP_PICOBOOT_RP2040_SWD_INTERFACE_RESET,
                          0, 0, done, ctx);
}

static inline afx_err_t afx_picoboot_oricp_command(uint32_t timeout_ms,
                                                   const uint8_t packet[AF_PICOBOOT_PACKET_LEN],
                                                   const void *out, uint32_t out_len,
                                                   afx_done_fn *done, void *ctx)
{
    return afx_picoboot_command(AF_SVC_PICOBOOT_ORICP, AF_OP_PICOBOOT_ORICP_COMMAND,
                                timeout_ms, packet, out, out_len, done, ctx);
}

static inline afx_err_t afx_picoboot_oricp_interface_reset(afx_done_fn *done, void *ctx)
{
    return afx_target_cmd(AF_SVC_PICOBOOT_ORICP, AF_OP_PICOBOOT_ORICP_INTERFACE_RESET, 0, 0,
                          done, ctx);
}

static inline afx_err_t afx_rbcp_frame(uint32_t timeout_ms, uint32_t length,
                                       const void *frame, uint32_t frame_len,
                                       afx_done_fn *done, void *ctx)
{
    uint8_t *f = afx_fields();
    if (frame_len > AFX_TRANSFER_MAX)
        return AFX_ERR_OUT_OF_RANGE;
    afx_put32(f + AF_RBCP_TIMEOUT_MS_OFFSET, timeout_ms);
    afx_put32(f + AF_RBCP_LENGTH_OFFSET, length);
    for (uint32_t i = 0; i < frame_len; i++)
        f[AF_RBCP_HEAD + i] = ((const uint8_t *)frame)[i];
    return afx_target_cmd(AF_SVC_RBCP_ORICP, AF_OP_RBCP_ORICP_FRAME, f, AF_RBCP_HEAD + frame_len,
                          done, ctx);
}

/* Airfrog calls module callbacks through these exports, so WASM checks the
 * type of each callback inside the module. */
AFX_EXPORT(afx_call_timer) void afx_call_timer(afx_timer_fn *fn, void *ctx, afx_timer_t timer)
{
    fn(ctx, timer);
}

AFX_EXPORT(afx_call_target) void afx_call_target(afx_target_fn *fn, void *ctx,
                                                 const afx_target_t *target)
{
    fn(ctx, target);
}

AFX_EXPORT(afx_call_done) void afx_call_done(afx_done_fn *fn, void *ctx, afx_err_t status,
                                             const uint8_t *data, uint32_t len)
{
    fn(ctx, status, data, len);
}

AFX_EXPORT(afx_call_command) void afx_call_command(afx_command_fn *fn, void *ctx,
                                                   afx_client_t client, const uint8_t *data,
                                                   uint32_t len)
{
    fn(ctx, client, data, len);
}

AFX_EXPORT(afx_call_disconnect) void afx_call_disconnect(afx_disconnect_fn *fn, void *ctx,
                                                 afx_client_t client)
{
    fn(ctx, client);
}

AFX_EXPORT(afx_call_socket) void afx_call_socket(afx_socket_fn *fn, void *ctx,
                                                 afx_socket_t socket, afx_socket_event_t event,
                                                 afx_err_t status, const uint8_t *data,
                                                 uint32_t len)
{
    fn(ctx, socket, event, status, data, len);
}

static inline char *afx_put_number(char *p, char *end, uint32_t v, uint32_t base)
{
    char digits[11];
    int n = 0;
    do {
        digits[n++] = "0123456789abcdef"[v % base];
        v /= base;
    } while (v);
    while (n && p < end)
        *p++ = digits[--n];
    return p;
}

static inline afx_err_t afx_logf(afx_log_level_t level, const char *format, ...)
{
    char line[AFX_IMPL_LOG_LINE + 1];
    char *p = line, *end = line + AFX_IMPL_LOG_LINE;
    va_list args;

    va_start(args, format);
    for (const char *f = format; *f && p < end; f++) {
        if (*f != '%' || !f[1]) {
            *p++ = *f;
            continue;
        }
        switch (*++f) {
        case 'd': {
            int32_t v = va_arg(args, int32_t);
            if (v < 0 && p < end)
                *p++ = '-';
            p = afx_put_number(p, end, v < 0 ? 0u - (uint32_t)v : (uint32_t)v, 10);
            break;
        }
        case 'u': p = afx_put_number(p, end, va_arg(args, uint32_t), 10); break;
        case 'x': p = afx_put_number(p, end, va_arg(args, uint32_t), 16); break;
        case 'c': *p++ = (char)va_arg(args, int); break;
        case 's':
            for (const char *s = va_arg(args, const char *); *s && p < end; s++)
                *p++ = *s;
            break;
        default: *p++ = *f; break;
        }
    }
    va_end(args);
    *p = 0;
    return afx_log(level, line);
}

static inline const char *afx_err_name(afx_err_t err)
{
    switch (err) {
    case AFX_OK: return "OK";
    case AFX_ERR_BUSY: return "BUSY";
    case AFX_ERR_NOT_CLAIMED: return "NOT_CLAIMED";
    case AFX_ERR_NOT_OFFERED: return "NOT_OFFERED";
    case AFX_ERR_TRANSFER_FAILED: return "TRANSFER_FAILED";
    case AFX_ERR_MEMORY_FAULT: return "MEMORY_FAULT";
    case AFX_ERR_OUT_OF_RANGE: return "OUT_OF_RANGE";
    case AFX_ERR_INTERNAL_ERROR: return "INTERNAL_ERROR";
    case AFX_ERR_RESTARTING: return "RESTARTING";
    case AFX_ERR_LIMIT: return "LIMIT";
    case AFX_ERR_NOT_FOUND: return "NOT_FOUND";
    case AFX_ERR_AGAIN: return "AGAIN";
    case AFX_ERR_NO_MEMORY: return "NO_MEMORY";
    case AFX_ERR_NOT_NOW: return "NOT_NOW";
    case AFX_ERR_CONNECT_FAILED: return "CONNECT_FAILED";
    case AFX_ERR_TLS_FAILED: return "TLS_FAILED";
    case AFX_ERR_CLOSED: return "CLOSED";
    case AFX_ERR_IN_PROGRESS: return "IN_PROGRESS";
    case AFX_ERR_INVALID_HANDLE: return "INVALID_HANDLE";
    case AFX_ERR_STOPPED: return "STOPPED";
    }
    return "unknown";
}

#endif

#endif
