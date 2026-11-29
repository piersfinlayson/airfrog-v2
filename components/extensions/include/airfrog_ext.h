/**
 * @file airfrog_ext.h
 * @brief Airfrog Extension WASM API.
 *
 * An extension WASM module runs on Airfrog. The module implements
 * afx_start(), which Airfrog calls once when it starts the module. After
 * that, the module runs only when Airfrog calls a callback the module has
 * registered.
 *
 * Some operations can take longer than a callback is allowed to run,
 * because they depend on:
 * - the target, for example reading target memory
 * - the network, for example connecting to a server
 * - a timer, for example waiting 5 seconds
 *
 * The function that starts such an operation returns immediately, and
 * Airfrog later passes the result to the completion callback provided to
 * that function.
 *
 * Events, including a command from a client or a change in target state,
 * are passed to event handlers, which the module registers with the
 * afx_on_*() functions.
 *
 * Each callback receives the ctx pointer registered with the callback.
 *
 * Only one callback runs at a time, across all modules.
 *
 * The module's functions must return within 100 ms. Airfrog terminates a
 * callback that runs longer, and stops the module. This limit may change in
 * later firmware releases.
 *
 * API functions return AFX_OK on success, or a negative AFX_ERR_* code. A
 * few API functions cannot fail and return values instead.
 *
 * If a function that starts an operation fails, the completion callback
 * passed to it is not called. Otherwise the callback is called once, with
 * the result. Timer and socket callbacks are the exception, and are called
 * for every event until the timer is stopped or the socket closed.
 *
 * Pointers passed to a callback are valid only until the callback returns.
 *
 * Airfrog copies any buffer passed to an API function before the function
 * returns, so the module can reuse it immediately.
 *
 * String arguments to API functions are NUL-terminated UTF-8. String and
 * callback arguments must not be NULL.
 *
 * The amount of RAM a module uses, for data and stack, is fixed when the
 * module is built. It can't grow at run time, and there is no heap.
 * airfrog-ext package rejects a module that uses more than 64 KB of RAM.
 * This limit may change in later firmware releases.
 *
 * Airfrog stops a module automatically when there are no 
 * - running timers
 * - open sockets
 * - registered event handlers
 * - outstanding operations
 */
#ifndef AIRFROG_EXT_H
#define AIRFROG_EXT_H

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>

#include "airfrog_awp.h"

/** @brief Declares a function that Airfrog provides. */
#ifdef __wasm__
#define AFX_API __attribute__((import_module("afx")))
#else
#define AFX_API
#endif

/* ==========================================================================
 * Constants
 * ========================================================================== */

/** @brief Maximum size in bytes of a target transfer, client command, reply or notification. AWP requires max_transfer in HELLO to be at least this. */
#define AFX_TRANSFER_MAX        AF_MAX_TRANSFER_MIN

/** @brief Largest UDP datagram, in bytes. One WiFi frame not including the IP and UDP headers. */
#define AFX_UDP_DATAGRAM_MAX    1472

/** @brief Longest saved value key, in characters. The ESP-IDF NVS key length limit. */
#define AFX_VALUE_KEY_MAX       15

/* ==========================================================================
 * Errors
 * ========================================================================== */

/**
 * @brief Result of an API function or an asynchronous operation.
 *
 * Codes -1 to -99 are the AWP ERROR codes, negated, with the same names.
 */
typedef enum {
    AFX_OK                  = 0,

    AFX_ERR_BUSY            = -AF_ERR_BUSY,            /**< Another client or extension has claimed the target */
    AFX_ERR_NOT_CLAIMED     = -AF_ERR_NOT_CLAIMED,     /**< The module hasn't claimed the target */
    AFX_ERR_NOT_OFFERED     = -AF_ERR_NOT_OFFERED,     /**< Operation not currently supported on the target */
    AFX_ERR_TRANSFER_FAILED = -AF_ERR_TRANSFER_FAILED, /**< No response from the target */
    AFX_ERR_MEMORY_FAULT    = -AF_ERR_MEMORY_FAULT,    /**< Target memory access faulted */
    AFX_ERR_OUT_OF_RANGE    = -AF_ERR_OUT_OF_RANGE,    /**< Invalid argument */
    AFX_ERR_INTERNAL_ERROR  = -AF_ERR_INTERNAL_ERROR,  /**< Internal Airfrog error */
    AFX_ERR_RESTARTING      = -AF_ERR_RESTARTING,      /**< Airfrog is waiting to restart */

    AFX_ERR_LIMIT           = -100,                    /**< Count or quota limit reached */
    AFX_ERR_NOT_FOUND       = -101,                    /**< No saved value with that key, host name not found, or no handler registered */
    AFX_ERR_AGAIN           = -102,                    /**< Socket buffer full. Retry after AFX_SOCKET_WRITABLE */
    AFX_ERR_NO_MEMORY       = -103,                    /**< Not enough free memory on Airfrog */
    AFX_ERR_NOT_NOW         = -104,                    /**< Function not allowed in the current state */
    AFX_ERR_CONNECT_FAILED  = -105,                    /**< Connection refused or timed out */
    AFX_ERR_TLS_FAILED      = -106,                    /**< TLS handshake or certificate check failed */
    AFX_ERR_CLOSED          = -107,                    /**< Socket closed by the peer or network lost, or client disconnected */
    AFX_ERR_IN_PROGRESS     = -108,                    /**< The previous operation of the same kind from this module has not completed */
    AFX_ERR_INVALID_HANDLE  = -109,                    /**< Not a handle Airfrog returned to this module */
    AFX_ERR_STOPPED         = -110,                    /**< The timer has fired or been stopped */
} afx_err_t;

#ifdef __wasm__
/**
 * @brief Name of an error code without the AFX_ERR_ prefix, for example "BUSY".
 */
static inline const char *afx_err_name(afx_err_t err);
#endif

/* ==========================================================================
 * Module
 * ========================================================================== */

/**
 * @brief Module entry point, implemented by the module.
 *
 * Called once when Airfrog starts, and when the extension is installed or
 * updated. Typically loads saved values, starts timers and registers event
 * handlers.
 */
void afx_start(void);

/**
 * @brief Stops the module when the current callback returns.
 *
 * Airfrog then:
 * - releases the target, if the module has claimed the target
 * - closes every socket the module opened
 * - stops every timer the module started
 * - removes every event handler the module registered
 *
 * The module is not run again until Airfrog restarts or the extension is
 * reinstalled.
 *
 * @retval AFX_OK
 */
AFX_API afx_err_t afx_stop(void);

/* ==========================================================================
 * Completion callback
 * ========================================================================== */

/**
 * @brief Completion callback for an operation.
 *
 * If status is AFX_OK, data contains len bytes of response data. The comment
 * on each function that takes a completion callback describes the response
 * data. For an operation that returns no data, len is 0.
 */
typedef void afx_done_fn(void *ctx, afx_err_t status, const uint8_t *data, uint32_t len);

/* ==========================================================================
 * Timers
 * ========================================================================== */

/** @brief Timer handle. */
typedef int32_t afx_timer_t;

/** @brief Timer callback. */
typedef void afx_timer_fn(void *ctx, afx_timer_t timer);

/**
 * @brief Starts a timer.
 *
 * @param ms      Period in milliseconds. A period under the minimum, 50 ms,
 *                is not rejected. Instead, the timer runs at the minimum.
 *                The minimum may change in later firmware releases.
 * @param repeat  true to call fn every ms, false to call it once.
 * @param fn      Called when the timer expires.
 * @param ctx     Passed to fn.
 * @param timer   Set to the handle of the new timer.
 *
 * @retval AFX_OK
 * @retval AFX_ERR_NO_MEMORY
 */
AFX_API afx_err_t afx_timer_start(uint32_t ms, bool repeat, afx_timer_fn *fn, void *ctx,
                                  afx_timer_t *timer);

/**
 * @brief Stops a timer. The timer callback is not called again.
 *
 * @retval AFX_OK
 * @retval AFX_ERR_STOPPED         The timer has fired or been stopped.
 * @retval AFX_ERR_INVALID_HANDLE  timer is not a timer handle.
 */
AFX_API afx_err_t afx_timer_stop(afx_timer_t timer);

/** @brief Milliseconds since Airfrog booted. */
AFX_API uint64_t afx_uptime_ms(void);

/* ==========================================================================
 * Target state
 *
 * Register a handler with afx_on_target() to be notified of target state
 * changes. The handler receives the same information as AWP TARGET:
 * - whether Airfrog is still identifying the target
 * - SWD connection status
 * - the TARGETID register
 * - the identified firmware, if any, and whether it is running
 * ========================================================================== */

/** @brief Target state. */
typedef struct {
    uint32_t size;          /**< Size of this structure as provided by Airfrog. Fields that start at or after this offset are not set */
    /** AF_TARGET_STATE_IDENTIFYING from a reset or afx_identify() until identification completes */
    af_target_state_t state;
    uint32_t swd;           /**< AF_TARGET_SWD_* bits */
    uint32_t targetid;      /**< TARGETID register, 0 if not read */
    af_firmware_t firmware; /**< Firmware identified on the target */
    uint32_t fw_flags;      /**< AF_TARGET_FW_FLAG_* bits */
} afx_target_t;

/** @brief Target state event handler. */
typedef void afx_target_fn(void *ctx, const afx_target_t *target);

/**
 * @brief Registers the target state event handler, replacing any existing
 * registration.
 *
 * fn is called with the current state after the calling function returns,
 * then on every target change.
 *
 * @retval AFX_OK
 */
AFX_API afx_err_t afx_on_target(afx_target_fn *fn, void *ctx);

/**
 * @brief Removes the target state event handler.
 *
 * @retval AFX_OK
 * @retval AFX_ERR_NOT_FOUND  No handler is registered.
 */
AFX_API afx_err_t afx_on_target_remove(void);

/* ==========================================================================
 * Claiming the target
 *
 * Claiming the target provides exclusive use of the target (AWP CLAIM). Some
 * target commands require the target to be claimed. Those commands fail with
 * AFX_ERR_NOT_CLAIMED if the module hasn't claimed the target.
 *
 * A target claimed by a module stays claimed until afx_release() or the
 * module stops. Unlike a target claimed by an AWP client, the claim doesn't
 * time out.
 * ========================================================================== */

/**
 * @brief Claims the target. Succeeds if the module has already claimed the
 * target.
 *
 * @retval AFX_OK
 * @retval AFX_ERR_BUSY        Another client or extension has claimed the
 *                             target.
 * @retval AFX_ERR_RESTARTING  Airfrog is waiting to restart.
 */
AFX_API afx_err_t afx_claim(void);

/**
 * @brief Releases the target and every pin set with afx_gpio_set().
 *
 * If a target command that requires the claim is in progress, the target is
 * released when the command completes.
 *
 * @retval AFX_OK
 * @retval AFX_ERR_NOT_CLAIMED  The module hasn't claimed the target.
 */
AFX_API afx_err_t afx_release(void);

/* ==========================================================================
 * Target commands
 *
 * A target service is a set of operations Airfrog performs on the target,
 * for example reading target memory over SWD (AWP services). Each function
 * below sends a command for one operation (AWP TARGET_CMD) and returns
 * immediately.
 *
 * Each target command function takes:
 * - a completion callback, an afx_done_fn, which Airfrog calls when the
 *   command completes
 * - ctx, which Airfrog passes to the completion callback
 *
 * A module can have at most one target command in progress. Starting another
 * fails with AFX_ERR_IN_PROGRESS.
 *
 * Each target command function returns one of:
 * - AFX_OK
 * - AFX_ERR_OUT_OF_RANGE, for an invalid argument
 * - AFX_ERR_IN_PROGRESS
 * - AFX_ERR_NO_MEMORY
 *
 * The status Airfrog passes to the completion callback is AFX_OK, or the
 * AFX_ERR_* code of any ERROR that AWP TARGET_CMD can return.
 *
 * A pin name is an Airfrog connector pin name, for example "J1-4", or a
 * (target) name from the active pin map, at most 8 characters. The active
 * pin map is part of the board currently selected in the Airfrog settings, and
 * contains:
 * - pin names
 * - the reset pin and boot pin
 * - the reset timing
 * ========================================================================== */

#ifdef __wasm__
/**
 * @brief Resets the target using the reset pin and reset timing from the
 * active pin map.
 *
 * Requires the target to be claimed.
 */
static inline afx_err_t afx_reset(afx_done_fn *done, void *ctx);

/**
 * @brief Resets the target into its bootloader using the reset pin, boot pin
 * and reset timing of the active pin map.
 *
 * Requires the target to be claimed.
 */
static inline afx_err_t afx_reset_boot(afx_done_fn *done, void *ctx);
#endif

/** @brief Pins and timing for afx_reset_pins() (AWP RESET_PINS fields). */
typedef struct {
    const char *reset_pin;      /**< Pin name */
    af_pin_level_t reset_level; /**< Level that holds the target in reset */
    uint16_t reset_ms;          /**< Time reset is held */
    const char *boot_pin;       /**< Pin name, or NULL for no boot pin */
    af_pin_level_t boot_level;  /**< Level that selects the bootloader */
    uint16_t boot_delay_ms;     /**< Time from reset starting to setting the boot pin */
    uint16_t boot_hold_ms;      /**< Time the boot pin is held after reset ends */
} afx_reset_pins_t;

#ifdef __wasm__
/**
 * @brief Resets the target using the pins and timing in an afx_reset_pins_t.
 *
 * Requires the target to be claimed.
 *
 * Fails with AFX_ERR_OUT_OF_RANGE if:
 * - reset_pin or boot_pin is an invalid pin name
 * - reset_pin or boot_pin doesn't support the requested level
 * - reset_ms, boot_delay_ms or boot_hold_ms is over 10,000
 * - reset_ms is 0
 * - boot_pin is set and boot_delay_ms isn't less than reset_ms
 */
static inline afx_err_t afx_reset_pins(const afx_reset_pins_t *pins, afx_done_fn *done,
                                       void *ctx);

/**
 * @brief Reads target memory over SWD.
 *
 * @param address  Start address, a multiple of width.
 * @param length   Bytes to read, a multiple of width, at most AFX_TRANSFER_MAX.
 * @param width    Access size, 1, 2 or 4 bytes.
 * @param flags    0 or AF_READ_FLAG_NON_SECURE. AF_READ_FLAG_NON_SECURE is
 *                 required when afx_target_t swd has
 *                 AF_TARGET_SWD_SECURE_STATE set and
 *                 AF_TARGET_SWD_SECURE_ACCESS clear.
 *
 * Doesn't require the target to be claimed. On success, Airfrog passes the
 * memory contents to the completion callback. A read that faults fails with
 * AFX_ERR_MEMORY_FAULT.
 */
static inline afx_err_t afx_swd_read(uint32_t address, uint32_t length, uint16_t width,
                                     uint16_t flags, afx_done_fn *done, void *ctx);

/**
 * @brief Sets an Airfrog pin to level.
 *
 * The pin keeps the level until the pin is set again or the target is
 * released. Requires the target to be claimed.
 */
static inline afx_err_t afx_gpio_set(const char *pin, af_pin_level_t level, afx_done_fn *done,
                                     void *ctx);

/**
 * @brief Reads the level of an Airfrog pin.
 *
 * Requires the target to be claimed. On success, Airfrog passes the pin
 * level to the completion callback as a 2-byte value followed by 2 reserved
 * bytes, as in AWP GPIO GET. Read the level, an af_pin_level_t, with
 * afx_u16().
 */
static inline afx_err_t afx_gpio_get(const char *pin, afx_done_fn *done, void *ctx);
#endif

/**
 * @brief PICOBOOT command status, as GET_COMMAND_STATUS returns it (RP2350
 * datasheet section 5.6.5.2, AWP PICOBOOT COMMAND response status).
 */
typedef struct {
    uint32_t token;         /**< dToken */
    uint32_t status_code;   /**< dStatusCode. 0 is OK */
    uint8_t cmd_id;         /**< bCmdId */
    uint8_t in_progress;    /**< bInProgress */
    uint8_t reserved[6];
} afx_picoboot_status_t;

#ifdef __wasm__
/**
 * @brief Executes a PICOBOOT command on an RP2350.
 *
 * @param timeout_ms  Command timeout in milliseconds, or 0 for the Airfrog
 *                    default timeout.
 * @param packet      PICOBOOT command packet.
 * @param out         The data phase of a command that sends data to the
 *                    target, or NULL.
 * @param out_len     Bytes in out, at most AFX_TRANSFER_MAX.
 *
 * Requires the target to be claimed. On success, Airfrog passes an
 * afx_picoboot_status_t to the completion callback, followed by the data
 * phase of a command that returns data. If the target rejects the command,
 * the completion callback status is AFX_OK, and status_code in the
 * afx_picoboot_status_t contains the PICOBOOT error.
 */
static inline afx_err_t afx_picoboot_rp2350_command(uint32_t timeout_ms,
                                                    const uint8_t packet[AF_PICOBOOT_PACKET_LEN],
                                                    const void *out, uint32_t out_len,
                                                    afx_done_fn *done, void *ctx);

/**
 * @brief Resets the RP2350 PICOBOOT interface (PICOBOOT INTERFACE_RESET).
 *
 * Requires the target to be claimed.
 */
static inline afx_err_t afx_picoboot_rp2350_interface_reset(afx_done_fn *done, void *ctx);

/**
 * @brief Executes a PICOBOOT command on an RP2040.
 *
 * Parameters and completion callback data are as for
 * afx_picoboot_rp2350_command().
 */
static inline afx_err_t afx_picoboot_rp2040_command(uint32_t timeout_ms,
                                                    const uint8_t packet[AF_PICOBOOT_PACKET_LEN],
                                                    const void *out, uint32_t out_len,
                                                    afx_done_fn *done, void *ctx);

/**
 * @brief Resets the RP2040 PICOBOOT interface (PICOBOOT INTERFACE_RESET).
 *
 * Requires the target to be claimed.
 */
static inline afx_err_t afx_picoboot_rp2040_interface_reset(afx_done_fn *done, void *ctx);

/**
 * @brief Sends a PICOBOOT or One ROM picobootx command to the One ROM
 * firmware.
 *
 * Parameters and completion callback data are as for
 * afx_picoboot_rp2350_command().
 */
static inline afx_err_t afx_picoboot_oricp_command(uint32_t timeout_ms,
                                                   const uint8_t packet[AF_PICOBOOT_PACKET_LEN],
                                                   const void *out, uint32_t out_len,
                                                   afx_done_fn *done, void *ctx);

/**
 * @brief Resets the One ROM firmware PICOBOOT interface (PICOBOOT
 * INTERFACE_RESET).
 *
 * Requires the target to be claimed.
 */
static inline afx_err_t afx_picoboot_oricp_interface_reset(afx_done_fn *done, void *ctx);

/**
 * @brief Sends an RBCP command frame to the One ROM firmware.
 *
 * @param timeout_ms  Command timeout in milliseconds, or 0 for the Airfrog
 *                    default timeout.
 * @param length      Bytes of RBCP response data to return, at most
 *                    AFX_TRANSFER_MAX.
 * @param frame       The RBCP command frame.
 * @param frame_len   Bytes in frame, at most AFX_TRANSFER_MAX.
 *
 * Requires the target to be claimed. On success, Airfrog passes the 8-byte
 * RBCP response header to the completion callback, followed by length bytes
 * of RBCP response data.
 */
static inline afx_err_t afx_rbcp_frame(uint32_t timeout_ms, uint32_t length,
                                       const void *frame, uint32_t frame_len,
                                       afx_done_fn *done, void *ctx);
#endif

/**
 * @brief Re-identifies the target (AWP IDENTIFY).
 *
 * @param flags     0, or AF_IDENTIFY_FLAG_* flags.
 * @param firmware  Firmware to check, in order, over the protocol of each
 *                  firmware.
 * @param count     Entries in firmware.
 *
 * Requires the target to be claimed. On success, Airfrog passes a 2-byte
 * count to the completion callback, followed by a 2-byte
 * af_identify_result_t per firmware.
 */
AFX_API afx_err_t afx_identify(uint16_t flags, const af_firmware_t *firmware, uint32_t count,
                               afx_done_fn *done, void *ctx);

/**
 * @brief Sends a target command (AWP TARGET_CMD).
 *
 * @param service    AF_SVC_* value.
 * @param operation  AF_OP_* value.
 * @param fields     Request fields for the operation, in AWP wire format.
 * @param len        Bytes in fields.
 */
AFX_API afx_err_t afx_target_cmd(uint16_t service, uint16_t operation, const void *fields,
                                 uint32_t len, afx_done_fn *done, void *ctx);

/**
 * @brief Returns true if Airfrog currently offers the target service operation.
 *
 * service and operation are AF_SVC_* and AF_OP_* values.
 */
AFX_API bool afx_target_offers(uint16_t service, uint16_t operation);

/* ==========================================================================
 * Clients
 *
 * A client is a program connected to Airfrog over AWP, for example this
 * extension's UI. A client sends the module a command (AWP EXT_CMD) and waits
 * for the reply, which the module sets with afx_reply() before returning from
 * the command event handler. The module can send a notification (AWP
 * EXT_NOTIFY) to a client at any time.
 * ========================================================================== */

/**
 * @brief Identifies a client connection.
 *
 * After the client disconnects, afx_notify() with that handle fails with
 * AFX_ERR_CLOSED, even if another client has connected since.
 */
typedef int32_t afx_client_t;

/** @brief Pass as the client to afx_notify() to send the notification to every client. */
#define AFX_ALL_CLIENTS 0

/**
 * @brief Client command event handler.
 *
 * @param client  Handle of the client that sent the command.
 * @param data    Command data.
 * @param len     Bytes in data.
 *
 * Call afx_reply() before returning to set the reply data. If afx_reply()
 * isn't called, the reply is empty.
 */
typedef void afx_command_fn(void *ctx, afx_client_t client, const uint8_t *data,
                            uint32_t len);

/**
 * @brief Client disconnect event handler.
 *
 * @param client  Handle of the client that disconnected.
 */
typedef void afx_disconnect_fn(void *ctx, afx_client_t client);

/**
 * @brief Registers the client command event handler, replacing any existing
 * registration.
 *
 * Without a registered handler, client commands fail with AWP ERROR
 * NOT_OFFERED.
 *
 * @retval AFX_OK
 */
AFX_API afx_err_t afx_on_command(afx_command_fn *fn, void *ctx);

/**
 * @brief Removes the client command event handler.
 *
 * @retval AFX_OK
 * @retval AFX_ERR_NOT_FOUND  No handler is registered.
 */
AFX_API afx_err_t afx_on_command_remove(void);

/**
 * @brief Registers the client disconnect event handler, replacing any
 * existing registration.
 *
 * The handler is called when a client that has sent a command to the module
 * disconnects.
 *
 * @retval AFX_OK
 */
AFX_API afx_err_t afx_on_disconnect(afx_disconnect_fn *fn, void *ctx);

/**
 * @brief Removes the client disconnect event handler.
 *
 * @retval AFX_OK
 * @retval AFX_ERR_NOT_FOUND  No handler is registered.
 */
AFX_API afx_err_t afx_on_disconnect_remove(void);

/**
 * @brief Sets the reply data for the command being handled, replacing any
 * reply data set before.
 *
 * @retval AFX_OK
 * @retval AFX_ERR_NOT_NOW       Called outside the command event handler.
 * @retval AFX_ERR_OUT_OF_RANGE  len exceeds AFX_TRANSFER_MAX.
 * @retval AFX_ERR_NO_MEMORY
 */
AFX_API afx_err_t afx_reply(const void *data, uint32_t len);

/**
 * @brief Sends a notification.
 *
 * @param client  Client handle, or AFX_ALL_CLIENTS for every logged-in
 *                client, or every client when Airfrog has no password.
 * @param data    Notification data.
 * @param len     Bytes in data, at most AFX_TRANSFER_MAX.
 *
 * @retval AFX_OK
 * @retval AFX_ERR_CLOSED          The client has disconnected.
 * @retval AFX_ERR_INVALID_HANDLE  client is not a client handle or
 *                                 AFX_ALL_CLIENTS.
 * @retval AFX_ERR_OUT_OF_RANGE    len exceeds AFX_TRANSFER_MAX.
 * @retval AFX_ERR_NO_MEMORY
 */
AFX_API afx_err_t afx_notify(afx_client_t client, const void *data, uint32_t len);

/* ==========================================================================
 * Network
 *
 * A module can open TCP connections, TLS connections and UDP sockets to
 * other hosts over IPv4. Airfrog calls the socket event callback when:
 * - the socket opens or fails to open
 * - data arrives
 * - more data can be sent
 * - the socket closes
 *
 * Airfrog has a limited number of sockets for all extensions to use, first
 * come first served. TLS sockets have a separate limit. Opening a socket
 * fails with AFX_ERR_LIMIT when there is no socket free.
 * ========================================================================== */

/** @brief Socket handle. */
typedef int32_t afx_socket_t;

/** @brief Socket event. */
typedef enum {
    /**
     * Connection result. status is AFX_OK if the socket connected. Otherwise
     * the socket is closed and status is one of:
     * - AFX_ERR_NOT_FOUND
     * - AFX_ERR_CONNECT_FAILED
     * - AFX_ERR_TLS_FAILED
     * - AFX_ERR_NO_MEMORY
     */
    AFX_SOCKET_OPEN     = 1,
    /**
     * Data received. For TCP, the data is the next part of the stream. For
     * UDP, the data is one datagram.
     */
    AFX_SOCKET_DATA     = 2,
    /**
     * The socket is ready for more data, after afx_socket_send() returned
     * AFX_ERR_AGAIN or sent only part of the data.
     */
    AFX_SOCKET_WRITABLE = 3,
    /** Closed by the peer, or the network was lost. status is AFX_ERR_CLOSED. */
    AFX_SOCKET_CLOSED   = 4,
} afx_socket_event_t;

/**
 * @brief Socket event callback.
 *
 * @param socket  Handle of the socket.
 * @param event   The socket event.
 * @param status  AFX_OK, or the error described with the event.
 * @param data    Data received, for AFX_SOCKET_DATA.
 * @param len     Bytes in data, or 0 for the other events.
 */
typedef void afx_socket_fn(void *ctx, afx_socket_t socket, afx_socket_event_t event,
                           afx_err_t status, const uint8_t *data, uint32_t len);

/**
 * @brief Opens a TCP connection.
 *
 * @param host    Host name or IPv4 address.
 * @param port    TCP port.
 * @param fn      Called for each socket event, starting with AFX_SOCKET_OPEN.
 * @param ctx     Passed to fn.
 * @param socket  Set to the handle of the new socket.
 *
 * @retval AFX_OK
 * @retval AFX_ERR_LIMIT      No socket is free.
 * @retval AFX_ERR_NO_MEMORY
 */
AFX_API afx_err_t afx_tcp_connect(const char *host, uint16_t port, afx_socket_fn *fn, void *ctx,
                                  afx_socket_t *socket);

/** @brief afx_tls_connect() ca_pem value that selects the built-in CA certificate bundle. */
#define AFX_CA_BUNDLE ""

/**
 * @brief Opens a TLS connection.
 *
 * Parameters are as for afx_tcp_connect(), plus:
 *
 * @param ca_pem  PEM CA certificate to verify the server certificate
 *                against, or AFX_CA_BUNDLE for the built-in CA certificate
 *                bundle.
 *
 * The server certificate must match host. Certificate validity dates are not
 * checked.
 *
 * Airfrog sets aside the memory of the TLS handshake when the connection is
 * opened, before the host name is looked up.
 *
 * @retval AFX_OK
 * @retval AFX_ERR_LIMIT      No socket, or no TLS socket, is free.
 * @retval AFX_ERR_NO_MEMORY  There isn't enough memory for the socket and its
 *                            TLS handshake.
 */
AFX_API afx_err_t afx_tls_connect(const char *host, uint16_t port, const char *ca_pem,
                                  afx_socket_fn *fn, void *ctx, afx_socket_t *socket);

/**
 * @brief Opens a UDP socket that sends to and receives from a single host
 * and port. Parameters and return values are as for afx_tcp_connect().
 */
AFX_API afx_err_t afx_udp_open(const char *host, uint16_t port, afx_socket_fn *fn, void *ctx,
                               afx_socket_t *socket);

/**
 * @brief Sends data on a socket.
 *
 * @param socket  Socket handle.
 * @param data    Data to send.
 * @param len     Bytes in data.
 * @param sent    Set to the number of bytes sent.
 *
 * - TCP: sends as many bytes as fit in the socket buffer, so *sent can be
 *   less than len.
 * - UDP: sends data as one datagram of at most AFX_UDP_DATAGRAM_MAX bytes.
 *
 * @retval AFX_OK
 * @retval AFX_ERR_NOT_NOW         The socket hasn't connected yet.
 * @retval AFX_ERR_AGAIN           The socket buffer is full.
 * @retval AFX_ERR_CLOSED          The socket has closed.
 * @retval AFX_ERR_INVALID_HANDLE  socket is not a socket handle.
 * @retval AFX_ERR_OUT_OF_RANGE    A UDP datagram is longer than
 *                                 AFX_UDP_DATAGRAM_MAX.
 */
AFX_API afx_err_t afx_socket_send(afx_socket_t socket, const void *data, uint32_t len,
                                  uint32_t *sent);

/**
 * @brief Closes a socket. No more events for the socket are reported after
 * this call.
 *
 * @retval AFX_OK
 * @retval AFX_ERR_CLOSED          The socket has already closed.
 * @retval AFX_ERR_INVALID_HANDLE  socket is not a socket handle.
 */
AFX_API afx_err_t afx_socket_close(afx_socket_t socket);

/* ==========================================================================
 * Saved values
 *
 * Saved values are stored in Airfrog non-volatile storage. They are
 * referenced by key, and the same key name can be used by different
 * extension modules. A module can only access its own saved keys.
 *
 * Saved values survive Airfrog restarts and extension updates, and are
 * deleted when the extension is removed.
 *
 * A key is 1 to AFX_VALUE_KEY_MAX characters long, using ASCII letters,
 * digits, '-' and '_'.
 *
 * Each extension has a 4,096-byte quota for saved values. Each saved value
 * uses the value length rounded up to a multiple of 32 bytes, plus 96 bytes
 * of overhead. The quota may change up or down in later firmware releases.
 *
 * Saving and deleting write to flash, which can take tens of milliseconds, so
 * both are operations with a completion callback. A module can have one save
 * or delete in progress at a time.
 * ========================================================================== */

/**
 * @brief Loads a saved value.
 *
 * @param key    Key of the value.
 * @param value  Buffer for the value.
 * @param size   Size of the value buffer.
 * @param len    Set to the length of the saved value, which can be more than
 *               size.
 *
 * Copies up to size bytes of the saved value into value. While a save or
 * delete of the key is in progress, the value loaded is the value from
 * before the save or delete.
 *
 * @retval AFX_OK
 * @retval AFX_ERR_NOT_FOUND       No value is saved under key.
 * @retval AFX_ERR_OUT_OF_RANGE    The key is invalid.
 * @retval AFX_ERR_NO_MEMORY
 * @retval AFX_ERR_INTERNAL_ERROR  The value couldn't be read from flash.
 */
AFX_API afx_err_t afx_value_load(const char *key, void *value, uint32_t size, uint32_t *len);

/**
 * @brief Saves a value, replacing any existing using the same key.
 *
 * @param key    Key of the value.
 * @param value  The value.
 * @param len    Bytes in value.
 * @param done   Completion callback, called once the value is written to
 *               flash.
 * @param ctx    Passed to the completion callback.
 *
 * The completion callback status is one of:
 * - AFX_OK
 * - AFX_ERR_LIMIT, if the Airfrog saved-value flash is full
 * - AFX_ERR_INTERNAL_ERROR, if the flash write fails
 *
 * @retval AFX_OK
 * @retval AFX_ERR_IN_PROGRESS   Another save or delete is in progress.
 * @retval AFX_ERR_LIMIT         The value would exceed the extension quota.
 * @retval AFX_ERR_OUT_OF_RANGE  The key is invalid.
 * @retval AFX_ERR_NO_MEMORY
 */
AFX_API afx_err_t afx_value_save(const char *key, const void *value, uint32_t len,
                                 afx_done_fn *done, void *ctx);

/**
 * @brief Deletes a saved value.
 *
 * @param key   Key of the value.
 * @param done  Completion callback, called once the value is deleted from
 *              flash.
 * @param ctx   Passed to the completion callback.
 *
 * The completion callback status is AFX_OK, or AFX_ERR_INTERNAL_ERROR if the
 * flash write fails.
 *
 * @retval AFX_OK
 * @retval AFX_ERR_IN_PROGRESS   Another save or delete is in progress.
 * @retval AFX_ERR_NOT_FOUND     No value is saved under key.
 * @retval AFX_ERR_OUT_OF_RANGE  The key is invalid.
 * @retval AFX_ERR_NO_MEMORY
 */
AFX_API afx_err_t afx_value_delete(const char *key, afx_done_fn *done, void *ctx);

/* ==========================================================================
 * LEDs
 *
 * Each function does the same as its AWP AIRFROG_CMD command. GET_STATUS_LED
 * and GET_RGB are read with afx_airfrog_get().
 * ========================================================================== */

/**
 * @brief Sets or clears the status LED override, as SET_STATUS_LED.
 *
 * @param mode  AF_STATUS_LED_MODE_AUTO clears the override.
 *
 * @retval AFX_OK
 * @retval AFX_ERR_OUT_OF_RANGE  mode is not an af_status_led_mode_t value.
 */
AFX_API afx_err_t afx_status_led_set(af_status_led_mode_t mode);

/**
 * @brief Sets the RGB LED colours, as SET_RGB.
 *
 * @param flags    AF_RGB_FLAG_CURRENT, AF_RGB_FLAG_BOOT or both.
 * @param colours  count colours of 3 bytes each, red, green and blue,
 *                 starting with the on-board LED. GET_RGB's colours have this
 *                 layout.
 * @param count    Number of colours, 1 to GET_RGB's max_count.
 * @param done     Completion callback, called once the colours are set or
 *                 stored, as flags selects.
 * @param ctx      Passed to the completion callback.
 *
 * A module can have only one call in progress at a time.
 *
 * The completion callback status is one of:
 * - AFX_OK
 * - AFX_ERR_LIMIT, if the settings storage is full
 * - AFX_ERR_INTERNAL_ERROR, for any other failure
 *
 * @retval AFX_OK
 * @retval AFX_ERR_OUT_OF_RANGE  SET_RGB would fail with OUT_OF_RANGE.
 * @retval AFX_ERR_IN_PROGRESS   The module's previous call hasn't completed.
 * @retval AFX_ERR_NO_MEMORY
 */
AFX_API afx_err_t afx_rgb_set(uint16_t flags, const uint8_t *colours, uint32_t count,
                              afx_done_fn *done, void *ctx);

/* ==========================================================================
 * Airfrog
 * ========================================================================== */

/**
 * @brief Executes an AWP AIRFROG_CMD get command, for example GET_HW_INFO.
 *
 * @param command     AWP AIRFROG_CMD command number.
 * @param fields      Request fields for the command, in AWP wire format.
 * @param fields_len  Bytes in fields, 0 for a command without request
 *                    fields.
 * @param response    Buffer for the response.
 * @param size        Size of the response buffer.
 * @param len         Set to the length of the response, which can be more
 *                    than size.
 *
 * Copies up to size bytes of the response, in AWP wire format, into
 * response.
 *
 * @retval AFX_OK
 * @retval AFX_ERR_OUT_OF_RANGE    command is not an AWP AIRFROG_CMD get
 *                                 command, or fields are invalid for it, for
 *                                 example an unknown extension name for
 *                                 GET_EXTENSION_METADATA.
 * @retval AFX_ERR_NO_MEMORY
 * @retval AFX_ERR_INTERNAL_ERROR  The command failed, for example reading
 *                                 flash.
 */
AFX_API afx_err_t afx_airfrog_get(uint16_t command, const void *fields, uint32_t fields_len,
                                  void *response, uint32_t size, uint32_t *len);

/* ==========================================================================
 * Misc
 * ========================================================================== */

/**
 * @brief Fills buf with len random bytes from the ESP32 hardware random
 * number generator.
 *
 * @retval AFX_OK
 */
AFX_API afx_err_t afx_random_fill(void *buf, uint32_t len);

/* ==========================================================================
 * Logging
 *
 * Log lines are written to Airfrog's log including the name of the
 * extension. Strings longer than 128 characters are truncated. This limit
 * may change in later firmware releases.
 * ========================================================================== */

/** @brief Log level. */
typedef enum {
    AFX_LOG_ERROR = 1,
    AFX_LOG_WARN  = 2,
    AFX_LOG_INFO  = 3,
    AFX_LOG_DEBUG = 4,
} afx_log_level_t;

/**
 * @brief Writes a string to Airfrog's log.
 *
 * @retval AFX_OK
 * @retval AFX_ERR_OUT_OF_RANGE  level is not an afx_log_level_t value.
 * @retval AFX_ERR_NO_MEMORY     The line wasn't written, because too many
 *                               lines wait to be written or Airfrog is short
 *                               of memory.
 */
AFX_API afx_err_t afx_log(afx_log_level_t level, const char *line);

#ifdef __wasm__
/**
 * @brief Writes a printf-style formatted string to Airfrog's log.
 *
 * Supports only %d, %u, %x, %s, %c and %%, without width or precision.
 * Return values are as for afx_log().
 */
static inline afx_err_t afx_logf(afx_log_level_t level, const char *format, ...)
    __attribute__((format(printf, 2, 3)));
#endif

/* ==========================================================================
 * Response data
 * ========================================================================== */

#ifdef __wasm__
/** @brief Reads a little-endian 16-bit value from response data. */
static inline uint16_t afx_u16(const uint8_t *p);

/** @brief Reads a little-endian 32-bit value from response data. */
static inline uint32_t afx_u32(const uint8_t *p);
#endif

#include "airfrog_ext_impl.h"

#endif
