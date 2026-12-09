/* SPDX-License-Identifier: MIT */

#ifndef CANSUB_LIBRARY_CANSUB_SOCKET_GLUE_INTERNAL_H
#define CANSUB_LIBRARY_CANSUB_SOCKET_GLUE_INTERNAL_H

/***********************************************************************************************************************
 * Includes.
 **********************************************************************************************************************/
/* Standard includes. */
#include <stdbool.h>

/* Project includes. */
#include "cansub/cansub_socket_glue.h"

/***********************************************************************************************************************
 * Public definitions.
 **********************************************************************************************************************/

/***********************************************************************************************************************
 * Public type declarations.
 **********************************************************************************************************************/

/***********************************************************************************************************************
 * Public variable declarations.
 **********************************************************************************************************************/

/***********************************************************************************************************************
 * Public function declarations.
 **********************************************************************************************************************/



/** CAN channel (1-based) of the context at index, as given in its options. 0 if the index is out of range. */
uint32_t glue_channel_number(cansub_socket_glue_ctx const *glue, size_t index);

/** End a transport like cansub_socket_glue_end_transport(), and wait until the I/O thread has ended it or the deadline
 * (glue time, ns) passes. Ending a control transport fails its pending request before this returns. */
void glue_end_transport_wait(cansub_socket_glue_ctx *glue, size_t index, cansub_stream stream, uint64_t deadline);

/**
 * Wait without holding the lock until the context at index leaves the state `from` or has (ready & mask) != 0, or the
 * deadline passes. It may also return earlier, so check the returned state.
 *
 * @param glue Glue context handle.
 * @param index Index of the CANsub context (valid index required).
 * @param mask Ready flags to wait for, see cansub_ready_code. 0 only waits for a state change.
 * @param from State of the context at index when the caller last checked it under the lock.
 * @param deadline When the wait times out, in ns on the monotonic clock of glue_now().
 * @return State of the context at index when the wait ended.
 */
cansub_state glue_wait_state(
    cansub_socket_glue_ctx *glue,
    size_t index,
    cansub_ready mask,
    cansub_state from,
    uint64_t deadline);

/**
 * Calculate the deadline for a timeout from now.
 *
 * @param timeout_ms Timeout in milliseconds.
 * @return Deadline in nanoseconds on the monotonic clock of glue_now().
 */
uint64_t glue_deadline_in(uint32_t timeout_ms);

/**
 * Calculate the milliseconds left until a deadline, rounded up so the deadline has passed when a wait this long ends.
 *
 * @param deadline Deadline in nanoseconds on the monotonic clock of glue_now().
 * @return Milliseconds left until the deadline, 0 if it has passed.
 */
uint32_t glue_ms_left(uint64_t deadline);

/** Serialize the helpers' requests on the context at index (valid index required). */
void glue_helper_lock(cansub_socket_glue_ctx *glue, size_t index);
void glue_helper_unlock(cansub_socket_glue_ctx *glue, size_t index);

#endif
