/* SPDX-License-Identifier: MIT */

#ifndef CANSUB_LIBRARY_CANSUB_SOCKET_GLUE_H
#define CANSUB_LIBRARY_CANSUB_SOCKET_GLUE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cansub/cansub_ffi.h"

/**
 * Export annotation of the socket glue functions, like CANSUB_API for the core library. The static glue target defines
 * CANSUB_SOCKET_GLUE_STATIC for its consumers, the shared one CANSUB_SOCKET_GLUE_BUILDING_SHARED while it is built.
 */
#ifndef CANSUB_SOCKET_GLUE_API
    #if defined(_WIN32) && defined(CANSUB_SOCKET_GLUE_BUILDING_SHARED)
        #define CANSUB_SOCKET_GLUE_API __declspec(dllexport)
    #elif defined(_WIN32) && !defined(CANSUB_SOCKET_GLUE_STATIC)
        #define CANSUB_SOCKET_GLUE_API __declspec(dllimport)
    #elif defined(__GNUC__)
        #define CANSUB_SOCKET_GLUE_API __attribute__((visibility("default")))
    #else
        #define CANSUB_SOCKET_GLUE_API
    #endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

/** Socket glue version as CalVer, in the layout of @ref CANSUB_VERSION, with the year in bits 31-16, the month in bits
 * 15-8 and the day in bits 7-0.
 *
 * E.g. 0x07EA0C0A is 2026-12-10.
 *
 * The socket glue has a version of its own, as it can be released without a change to the core library. A release of
 * the core library is always a release of the socket glue as well. The socket glue version is therefore never older
 * than @ref CANSUB_VERSION, and each socket glue version belongs to exactly one version of the core library.
 */
#define CANSUB_SOCKET_GLUE_VERSION 0x07EA0C0A

CANSUB_STATIC_ASSERT(
    CANSUB_SOCKET_GLUE_VERSION >= CANSUB_VERSION,
    "The socket glue version must not be older than the core library version");

/** Maximum number of channels supported in a single glue context. As we use an uint32_t to indicate ready channels via
 * bits, we can at most have 32 channels. */
#define CANSUB_SOCKET_GLUE_MAX_CHANNELS   32

/**
 * Result codes only the socket glue returns, in addition to the @ref cansub_result_code values. They use the block from
 * -0x10000 to -0x1FFFF, which the core library reserves for the socket glue.
 */
typedef enum cansub_socket_glue_result_code {
    /** The operation did not complete in time. The affected transport was ended. */
    CANSUB_SOCKET_GLUE_RESULT_TIMEOUT = -0x10001,
} cansub_socket_glue_result_code;

/** Socket glue context. */
typedef struct cansub_socket_glue_ctx cansub_socket_glue_ctx;

/**
 * Get the version of the socket glue library.
 *
 * The socket glue has a version of its own, which is never older than the version of the core library it belongs to.
 * No ABI compatibility is guaranteed across versions of either library. Before the first call into the socket glue,
 * check both against the headers the caller was built with: This function must return
 * @ref CANSUB_SOCKET_GLUE_VERSION, and @ref cansub_version() must return @ref CANSUB_VERSION. See
 * @ref cansub_socket_glue_core_version() for a check that needs no header.
 *
 * @return Socket glue version, see @ref CANSUB_SOCKET_GLUE_VERSION.
 */
CANSUB_SOCKET_GLUE_API uint32_t cansub_socket_glue_version(void);

/**
 * Get the version of the core library the socket glue was built with.
 *
 * The socket glue only works with the core library of this version. Before the first call into the socket glue, check
 * that this function and @ref cansub_version() return the same value. This check needs no header, so it also works
 * for callers that load the libraries at runtime.
 *
 * @return Version of the core library headers the socket glue was built with, see @ref CANSUB_VERSION.
 */
CANSUB_SOCKET_GLUE_API uint32_t cansub_socket_glue_core_version(void);

/**
 * Create a glue context with one or more CANsub contexts, all served by one I/O thread.
 *
 * @param options Array of options, one per CANsub context.
 * @param count Number of options in the array, 1 to @ref CANSUB_SOCKET_GLUE_MAX_CHANNELS.
 * @param[out] error Buffer for the reason if creating fails, e.g. a host that cannot be resolved. Can be NULL if
 *                   error_size is 0.
 * @param error_size Size of the error buffer.
 * @return Glue context handle on success, NULL on error.
 */
CANSUB_SOCKET_GLUE_API cansub_socket_glue_ctx *cansub_socket_glue_create(
    cansub_context_options const *options,
    size_t count,
    char *error,
    size_t error_size);

/**
 * Destroy a glue context.
 *
 * Stops the I/O thread, abandons any open transport and destroys the CANsub contexts. Close the contexts first for a
 * graceful shutdown, see @ref cansub_socket_glue_close().
 *
 * @param glue Glue context handle.
 */
CANSUB_SOCKET_GLUE_API void cansub_socket_glue_destroy(cansub_socket_glue_ctx *glue);

/**
 * Acquire the glue lock, which serializes all calls on the CANsub contexts of this glue context.
 *
 * @param glue Glue context handle.
 */
CANSUB_SOCKET_GLUE_API void cansub_socket_glue_lock(cansub_socket_glue_ctx *glue);

/**
 * Release the glue lock and wake the I/O thread, so it picks up any transport work the host's calls created.
 *
 * @param glue Glue context handle.
 */
CANSUB_SOCKET_GLUE_API void cansub_socket_glue_unlock(cansub_socket_glue_ctx *glue);

/**
 * Get a CANsub context by index. Only use it while holding the lock.
 *
 * @param glue Glue context handle.
 * @param index Index of the CANsub context.
 * @return CANsub context, NULL if glue is NULL or the index is out of range.
 */
CANSUB_SOCKET_GLUE_API cansub_ctx *cansub_socket_glue_context(cansub_socket_glue_ctx *glue, size_t index);

/**
 * Run a block with the glue lock held and `api` set to the CANsub context at `index`.
 *
 * The lock is released when the block ends. The block can be left early with break or continue, but not with return
 * or goto, as these skip the release.
 *
 * @param glue Glue context handle.
 * @param index Index of the CANsub context.
 * @param api Name of the cansub_ctx pointer declared for the block.
 */
#define CANSUB_SOCKET_GLUE_WITH(glue, index, api)                                                                   \
    for (int cansub_glue_guard_ = (cansub_socket_glue_lock(glue), 1); cansub_glue_guard_ != 0;                      \
         cansub_socket_glue_unlock(glue), cansub_glue_guard_ = 0)                                                   \
        /* The inner loop makes break and continue end the block without skipping the release. */                   \
        for (cansub_ctx *api = cansub_socket_glue_context((glue), (index)); cansub_glue_guard_ != 0;                \
             cansub_glue_guard_ = 0)

/**
 * Wait without holding the lock until the context at index has (ready & mask) != 0, a context changes state or the
 * timeout expires.
 *
 * CAN_TX and CONTROL_REQUEST report capacity and stay set while there is space. Only include them in the mask while
 * there is something to send, otherwise the wait returns at once.
 *
 * Returns early on a pending @ref cansub_socket_glue_interrupt(), and clears it.
 *
 * @param glue Glue context handle.
 * @param index Index of the CANsub context.
 * @param mask Ready flags to wait for, see @ref cansub_ready_code.
 * @param timeout_ms Timeout in milliseconds. 0 only checks.
 * @return The ready flags of the context at wake-up, 0 if the index is out of range. Compare with the mask, the state
 *         or the time to see why it returned.
 */
CANSUB_SOCKET_GLUE_API cansub_ready cansub_socket_glue_wait(
    cansub_socket_glue_ctx *glue,
    size_t index,
    cansub_ready mask,
    uint32_t timeout_ms);

/**
 * Wait without holding the lock until any context has (ready & masks[i]) != 0 or changes state, or the timeout expires.
 *
 * Returns early on a pending @ref cansub_socket_glue_interrupt(), and clears it.
 *
 * @param glue Glue context handle.
 * @param masks Ready flags to wait for, one per context.
 * @param timeout_ms Timeout in milliseconds. 0 only checks.
 * @return Bit i is set if context i woke the wait. 0 on timeout or interrupt.
 */
CANSUB_SOCKET_GLUE_API uint32_t cansub_socket_glue_wait_multiple(
    cansub_socket_glue_ctx *glue,
    cansub_ready const *masks,
    uint32_t timeout_ms);

/**
 * Interrupt a wait of the host, e.g. from a SIGINT handler. Async-signal-safe.
 *
 * Ends one wait, a @ref cansub_socket_glue_wait() or a @ref cansub_socket_glue_wait_multiple(). This is the one
 * running, or the next one if none is running. That wait returns early and clears the interrupt. With several waiting
 * threads, only the first to see it returns. Interrupts that arrive before one is cleared count as one.
 *
 * The helpers, e.g. cansub_socket_glue_close(), wait the same way. An interrupt only makes them check their condition
 * once more, so they keep their own deadlines, but they may consume an interrupt meant for the host. Keep a flag of
 * your own, e.g. a stop request, and check it before each wait.
 *
 * The glue must stay valid while this runs: Block the signal before destroying the glue.
 *
 * @param glue Glue context handle. Ignored if NULL.
 */
CANSUB_SOCKET_GLUE_API void cansub_socket_glue_interrupt(cansub_socket_glue_ctx *glue);

/**
 * End the transport of a stream without draining it, e.g. when a host timeout expires.
 *
 * Call without holding the lock. The I/O thread ends the transport on its next round, see
 * @ref cansub_conventions_timeouts for the effect.
 *
 * @param glue Glue context handle.
 * @param index Index of the CANsub context.
 * @param stream Stream, see @ref cansub_stream_code.
 */
CANSUB_SOCKET_GLUE_API void cansub_socket_glue_end_transport(
    cansub_socket_glue_ctx *glue,
    size_t index,
    cansub_stream stream);

/**
 * Get a monotonic time in ns, e.g. for @ref cansub_socket_glue_sleep_until().
 *
 * @return Monotonic time in ns.
 */
CANSUB_SOCKET_GLUE_API uint64_t cansub_socket_glue_now(void);

/**
 * Sleep until a deadline from @ref cansub_socket_glue_now().
 *
 * @param deadline Time to return (at the latest), in ns.
 * @return True if the deadline was reached, false if interrupted earlier.
 */
CANSUB_SOCKET_GLUE_API bool cansub_socket_glue_sleep_until(uint64_t deadline);

#ifdef __cplusplus
}
#endif

#endif // CANSUB_LIBRARY_CANSUB_SOCKET_GLUE_H
