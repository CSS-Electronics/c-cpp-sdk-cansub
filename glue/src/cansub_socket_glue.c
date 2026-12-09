/* SPDX-License-Identifier: MIT */

/***********************************************************************************************************************
 * Includes.
 **********************************************************************************************************************/
/* Standard includes. */
#include <assert.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Third-party includes. */

/* Project includes. */
#include "cansub/cansub_socket_glue.h"
#include "cansub_socket_glue_internal.h"
#include "cansub_socket_glue_os.h"

/***********************************************************************************************************************
 * External declarations.
 **********************************************************************************************************************/

/***********************************************************************************************************************
 * Public variable definition.
 **********************************************************************************************************************/

/***********************************************************************************************************************
 * Private definitions.
 **********************************************************************************************************************/

#define MAX(a, b)                   ((a) > (b) ? (a) : (b))
#define MIN(a, b)                   ((a) < (b) ? (a) : (b))

#define GLUE_STREAM_COUNT           (MAX(CANSUB_STREAM_DATA, CANSUB_STREAM_CONTROL) + 1)

/** TCP connect timeout of each transport. The host bounds everything after the connect, see the CANsub header. */
#define GLUE_CONNECT_TIMEOUT_NS     (3000ull * 1000000ull)

/** Maximum number of pump passes before polling again, so one busy stream cannot starve the others. */
#define GLUE_PUMP_RUNS              16

/** Upper bound for one poll() without deadlines. Wake-ups are event driven, this only limits the cost of a missed
 * one. */
#define GLUE_POLL_CAP_MS            1000

/** Pause after a failed poll(), so a failure that persists paces the I/O loop instead of spinning it. */
#define GLUE_POLL_ERROR_BACKOFF_NS  (10ull * 1000000ull)

/** Bytes moved per send() or recv() call. */
#define GLUE_IO_CHUNK               4096

/** Alignment that suits any fundamental type, the same as the alignment of malloc() results. The C headers of MSVC
 * have no max_align_t, so there it is the alignment the Windows heap guarantees. */
#if defined(_MSC_VER)
    #define GLUE_MAX_ALIGN          MEMORY_ALLOCATION_ALIGNMENT
#else
    #define GLUE_MAX_ALIGN          _Alignof(max_align_t)
#endif

/** Round size up to the next multiple of align. align must be a power of two. */
#define GLUE_ALIGN_UP(size, align)  (((size) + ((align) - 1)) & ~((size_t)(align) - 1))

/***********************************************************************************************************************
 * Private type definitions.
 **********************************************************************************************************************/

/** One transport (TCP connection) of a stream.
 * NOTE: Does not follow the `cansub_glue_x` naming convention, as it is internal only. */
typedef struct glue_transport
{
    glue_socket socket;
    /** When the running connect times out, valid while connecting. */
    uint64_t connect_deadline;
    /** A non-blocking connect() is in progress. */
    bool connecting;
    /** recv() returned would-block, poll for readable. */
    bool want_read;
    /** send() returned would-block, poll for writable. */
    bool want_write;
    /** recv() returned 0. The transport ends once the received data is processed. */
    bool remote_closed;
    /** The host asked to end the transport, see cansub_socket_glue_end_transport(). */
    bool end_requested;
} glue_transport;

/** One CANsub context and its transports.
 * NOTE: Does not follow the `cansub_glue_x` naming convention, as it is internal only. */
typedef struct glue_channel
{
    /** CANsub API context. */
    cansub_ctx *ctx;

    /** Transports, indexed as the streams in the CANsub API. */
    glue_transport transports[GLUE_STREAM_COUNT];

    /** The remote address stays constant per channel. */
    struct sockaddr_in remote_addr;

    /** CAN channel on the device (1-based), from the options. Used by the helpers for the REST paths. */
    uint32_t channel_number;

    /* Collection of status variables for the cleanup */
    bool helper_lock_initialized;

    /** Lock for serializing access to the requests on this context, so concurrent helper calls cannot take each
     * other's responses. */
    glue_lock helper_lock;
} glue_channel;

typedef struct cansub_socket_glue_ctx
{
    /** Lock for serializing access to the CANsub API contexts and the transport state. */
    glue_lock lock;

    /** Condition variable for signaling/waiting */
    glue_cond cond;

    /** Signal handle compatible with poll. */
    glue_wakeup wakeup;

    /** IO thread. */
    glue_thread io_thread;

    /* Collection of status variables for the cleanup */
    bool net_initialized;
    bool library_initialized;
    bool lock_initialized;
    bool cond_initialized;
    bool wakeup_initialized;
    bool io_thread_initialized;

    /**
     * Set by cansub_socket_glue_interrupt(), also from a signal handler, so it is written without the lock. Waiters
     * read it under the lock after the wake-up, which the write to the wake-up handle orders after the store. The
     * waiter whose wait it ends clears it.
     */
    volatile sig_atomic_t interrupted;

    /* All variables below here should only be accessed under lock */
    bool stop_requested;

    /** Number of CANsub channels allocated. */
    size_t num_channels;

    /** Handles to the channels array. */
    glue_channel *channels;

    /** Poll handles. Ensure space for the wakeup handle. */
    glue_pollfd *poll_fds;

    /** For each poll entry after the wake-up: channel * 2 + stream. */
    uint8_t *poll_map;

    /** Number of poll entries in use. */
    size_t poll_count;
} cansub_socket_glue_ctx;

/***********************************************************************************************************************
 * Private variable definitions.
 **********************************************************************************************************************/

/***********************************************************************************************************************
 * Private function declarations.
 **********************************************************************************************************************/

/**
 * I/O thread function.
 *
 * @param arg Glue context handle.
 */
static void thread_run(void *arg);

/**
 * Pump all transports on all channels in this glue context.
 *
 * Clears the want_read and want_write flags of every transport, then runs passes over all transports until a pass
 * makes no progress, at most GLUE_PUMP_RUNS passes.
 *
 * @param glue Glue context handle.
 * @return True if the pass limit ended the pumping while the last pass still made progress, so work may remain and the
 *         caller must not wait in poll(). False if a pass made no progress, so every transport waits for an event.
 */
static bool pump_all(cansub_socket_glue_ctx *glue);

/**
 * Pump a single transport on a single channel by one step.
 *
 * Ends or opens the transport if that is due. Otherwise it moves at most one chunk in each direction, and ends the
 * transport after a remote close once the received data is processed.
 *
 * @param channel Glue channel.
 * @param stream Which stream to pump.
 * @return True if the step made progress, i.e. it moved bytes, saw the remote close or opened or ended the transport,
 *         so another step may do more. False if there was nothing to do or the socket would block.
 */
static bool pump_transport(glue_channel *channel, cansub_stream stream);

/**
 * Answer a TRANSPORT_OPEN.
 *
 * Start a non-blocking connect, or end the transport if it cannot be started.
 *
 * @param channel Glue channel.
 * @param stream CANsub API stream handle.
 */
static void transport_open(glue_channel *channel, cansub_stream stream);

/**
 * End a transport.
 *
 * Close the socket, reset the state and signal the EOF.
 *
 * @param channel Glue channel.
 * @param stream CANsub API stream handle.
 */
static void transport_end(glue_channel *channel, cansub_stream stream);

/**
 * Configure the poll based on the current state of the glue context.
 *
 * @param glue Glue context handle.
 */
static uint64_t glue_configure_poll(cansub_socket_glue_ctx *glue);

static void glue_handle_poll(cansub_socket_glue_ctx *glue);

/**
 * End transports whose connect timed out.
 *
 * @param glue Glue context handle.
 */
static void check_deadlines(cansub_socket_glue_ctx *glue);

/**
 * Wait with the lock held until a context has (ready & masks[i]) != 0 or changes state, the deadline passes or an
 * interrupt is pending, see cansub_socket_glue_interrupt(). A pending interrupt is cleared when it ends the wait. The
 * lock is released while sleeping.
 *
 * @param glue Glue context handle.
 * @param masks Array of masks to wait for.
 * @param from Array of the states a change is measured from, one per context. A context that is already in another
 *             state ends the wait at once. NULL measures from the states at the time of the call.
 * @param count Length of the masks array, and of the from array if it is given.
 * @param deadline When the wait times out with the monotonic clock.
 * @return Bit i is set if context i woke the wait. 0 on timeout or interrupt.
 */
static uint32_t wait_locked(
    cansub_socket_glue_ctx *glue,
    cansub_ready const *masks,
    cansub_state const *from,
    size_t count,
    uint64_t deadline);

/**
 * Store the error message.
 * @param error Error message buffer.
 * @param error_size Size of the error message buffer.
 * @param format Format string.
 * @param ... Format arguments.
 */
static void set_error(char *error, size_t error_size, char const *format, ...);

/***********************************************************************************************************************
 * Public function definitions.
 **********************************************************************************************************************/

cansub_socket_glue_ctx *cansub_socket_glue_create(
    cansub_context_options const *options,
    size_t num_configs,
    char *error,
    size_t error_size)
{
    cansub_socket_glue_ctx *result = NULL;
    cansub_socket_glue_ctx *glue = NULL;
    set_error(error, error_size, "");

    do
    {
        if ((options == NULL) || (num_configs == 0) || (num_configs > CANSUB_SOCKET_GLUE_MAX_CHANNELS))
        {
            set_error(error, error_size, "invalid argument");
            break;
        }

        /* We need multiple allocations:
         * - The main context.
         * - num_configs * channels.
         * - The poll_fds array (num_configs * 2 transports + 1 wake-up).
         * - The poll_map array (1 byte per poll_fds entry).
         *
         * To simplify things, we allocate a single block of memory for all of these and use offsets.
         */
        size_t const channels_offset = GLUE_ALIGN_UP(sizeof(*glue), GLUE_MAX_ALIGN);
        size_t const poll_offset = GLUE_ALIGN_UP(channels_offset + num_configs * sizeof(glue_channel), GLUE_MAX_ALIGN);
        size_t const entries = num_configs * GLUE_STREAM_COUNT + 1;
        size_t const map_offset = poll_offset + entries * sizeof(glue_pollfd);
        size_t const total_size = map_offset + entries;

        glue = calloc(1, total_size);
        if (glue == NULL)
        {
            set_error(error, error_size, "out of resources");
            break;
        }

        /* Update offsets. */
        glue->num_channels = num_configs;
        glue->channels = (glue_channel *)((uint8_t *)glue + channels_offset);
        glue->poll_fds = (glue_pollfd *)((uint8_t *)glue + poll_offset);
        glue->poll_map = (uint8_t *)glue + map_offset;

        for (size_t i = 0; i < num_configs; ++i)
        {
            for (size_t j = 0; j < GLUE_STREAM_COUNT; ++j)
            {
                glue->channels[i].transports[j].socket = GLUE_SOCKET_INVALID;
            }
        }

        if (glue_net_init() != GLUE_IO_OK)
        {
            set_error(error, error_size, "socket startup failed");
            break;
        }
        glue->net_initialized = true;

        if (cansub_library_init() != CANSUB_RESULT_OK)
        {
            set_error(error, error_size, "CANsub library initialization failed");
            break;
        }
        glue->library_initialized = true;

        bool channels_ok = true;
        for (size_t i = 0; (i < num_configs) && channels_ok; ++i)
        {
            glue_channel *const channel = &glue->channels[i];
            channel->channel_number = options[i].channel;

            cansub_options_faults faults = 0;
            if (cansub_context_create(&channel->ctx, &options[i]) != CANSUB_RESULT_OK)
            {
                (void)cansub_context_options_validate(&options[i], &faults);
                set_error(error, error_size, "invalid options (faults 0x%X, see cansub_options_fault_code)",
                          (unsigned)faults);
                channels_ok = false;
                break;
            }
            else if (glue_resolve(options[i].host, &channel->remote_addr) != GLUE_IO_OK)
            {
                set_error(error, error_size, "cannot resolve %s to an IPv4 address", options[i].host);
                channels_ok = false;
                break;
            }

            channel->helper_lock_initialized = (glue_lock_init(&channel->helper_lock) == 0);
            channels_ok = channel->helper_lock_initialized;
			if (!channels_ok)
            {
                set_error(error, error_size, "cannot create a lock");
                channels_ok = false;
            }
        }
        if (!channels_ok)
        {
            break;
        }

        if (glue_lock_init(&glue->lock) != 0)
        {
            set_error(error, error_size, "cannot create a lock");
            break;
        }
        glue->lock_initialized = true;

        if (glue_cond_init(&glue->cond) != 0)
        {
            set_error(error, error_size, "cannot create a condition variable");
            break;
        }
        glue->cond_initialized = true;

        if (glue_wakeup_init(&glue->wakeup) != GLUE_IO_OK)
        {
            set_error(error, error_size, "cannot create the wake-up handle of the I/O thread");
            break;
        }
        glue->wakeup_initialized = true;

        /* Create the IO thread as the last item, as it starts immediately. */
        if (glue_thread_create(&glue->io_thread, thread_run, glue) != 0)
        {
            set_error(error, error_size, "cannot start the I/O thread");
            break;
        }
        glue->io_thread_initialized = true;

        set_error(error, error_size, "");
        result = glue;
        glue = NULL;
    } while (0);

    if (glue != NULL)
    {
        cansub_socket_glue_destroy(glue);
        result = NULL;
        glue = NULL;
    }

    return result;
}

void cansub_socket_glue_destroy(cansub_socket_glue_ctx *glue)
{
    if (glue == NULL)
    {
        return;
    }

    /* Stop the IO thread. */
    if (glue->io_thread_initialized)
    {
        glue_lock_acquire(&glue->lock);
        glue->stop_requested = true;
        glue_lock_release(&glue->lock);

        glue_wakeup_signal(&glue->wakeup);
        glue_thread_join(&glue->io_thread);
    }

    /* The IO thread is gone, so nothing else touches the channels. */
    for (size_t i = 0; i < glue->num_channels; ++i)
    {
        glue_channel *const channel = &glue->channels[i];

        for (size_t j = 0; j < GLUE_STREAM_COUNT; ++j)
        {
            if (channel->transports[j].socket != GLUE_SOCKET_INVALID)
            {
                glue_socket_close(channel->transports[j].socket);
                channel->transports[j].socket = GLUE_SOCKET_INVALID;
            }
        }

        if (channel->ctx != NULL)
        {
            cansub_context_destroy(channel->ctx);
            channel->ctx = NULL;
        }

        if (channel->helper_lock_initialized)
        {
            glue_lock_destroy(&channel->helper_lock);
        }
    }

    if (glue->library_initialized)
    {
        cansub_library_deinit();
    }

    if (glue->wakeup_initialized)
    {
        glue_wakeup_destroy(&glue->wakeup);
    }

    if (glue->cond_initialized)
    {
        glue_cond_destroy(&glue->cond);
    }

    if (glue->lock_initialized)
    {
        glue_lock_destroy(&glue->lock);
    }

    if (glue->net_initialized)
    {
        glue_net_deinit();
    }

    free(glue);
    glue = NULL;
}

void cansub_socket_glue_lock(cansub_socket_glue_ctx *glue)
{
    if (glue != NULL)
    {
        glue_lock_acquire(&glue->lock);
    }
}

void cansub_socket_glue_unlock(cansub_socket_glue_ctx *glue)
{
    if (glue != NULL)
    {
        glue_lock_release(&glue->lock);

        /* The host's calls may have created transport work, e.g. a frame to drain or a transport to open. */
        glue_wakeup_signal(&glue->wakeup);
    }
}

cansub_ctx *cansub_socket_glue_context(cansub_socket_glue_ctx *glue, size_t index)
{
    if ((glue == NULL) || (index >= glue->num_channels))
    {
        return NULL;
    }

    return glue->channels[index].ctx;
}

cansub_ready cansub_socket_glue_wait(cansub_socket_glue_ctx *glue, size_t index, cansub_ready mask, uint32_t timeout_ms)
{
    cansub_ready ready = 0;

    if ((glue != NULL) && (index < glue->num_channels))
    {
        uint64_t const deadline = glue_deadline_in(timeout_ms);
        cansub_ready masks[CANSUB_SOCKET_GLUE_MAX_CHANNELS] = {0};
        masks[index] = mask;

        glue_lock_acquire(&glue->lock);
        (void)wait_locked(glue, masks, NULL, glue->num_channels, deadline);
        ready = cansub_get_ready(glue->channels[index].ctx);
        glue_lock_release(&glue->lock);
    }

    return ready;
}

uint32_t cansub_socket_glue_wait_multiple(cansub_socket_glue_ctx *glue, cansub_ready const *masks, uint32_t timeout_ms)
{
    uint32_t result = 0;

    if ((glue != NULL) && (masks != NULL))
    {
        uint64_t const deadline = glue_deadline_in(timeout_ms);

        glue_lock_acquire(&glue->lock);
        result = wait_locked(glue, masks, NULL, glue->num_channels, deadline);
        glue_lock_release(&glue->lock);
    }

    return result;
}

cansub_state glue_wait_state(
    cansub_socket_glue_ctx *glue,
    size_t index,
    cansub_ready mask,
    cansub_state from,
    uint64_t deadline)
{
    cansub_ready masks[CANSUB_SOCKET_GLUE_MAX_CHANNELS] = {0};
    cansub_state states[CANSUB_SOCKET_GLUE_MAX_CHANNELS];
    cansub_state state;

    assert(glue != NULL);
    assert(index < glue->num_channels);

    masks[index] = mask;

    glue_lock_acquire(&glue->lock);

    /* The context at index is measured from the state the caller saw, so a change since then ends the wait at once.
     * The other contexts are measured from now, as in the waits of the host. */
    for (size_t i = 0; i < glue->num_channels; ++i)
    {
        states[i] = cansub_get_state(glue->channels[i].ctx);
    }
    states[index] = from;

    (void)wait_locked(glue, masks, states, glue->num_channels, deadline);
    state = cansub_get_state(glue->channels[index].ctx);

    glue_lock_release(&glue->lock);

    return state;
}

void cansub_socket_glue_interrupt(cansub_socket_glue_ctx *glue)
{
    /* Only async-signal-safe operations: A store to a sig_atomic_t and a write() to the wake-up handle. The I/O thread
     * wakes, runs a round and broadcasts the condition, and the first waiter to see the flag clears it. */
    if (glue != NULL)
    {
        glue->interrupted = 1;
        glue_wakeup_signal(&glue->wakeup);
    }
}

void cansub_socket_glue_end_transport(cansub_socket_glue_ctx *glue, size_t index, cansub_stream stream)
{
    glue_end_transport_wait(glue, index, stream, 0);
}

void glue_end_transport_wait(cansub_socket_glue_ctx *glue, size_t index, cansub_stream stream, uint64_t deadline)
{
    if ((glue == NULL) || (index >= glue->num_channels) || (stream >= GLUE_STREAM_COUNT))
    {
        return;
    }

    glue_transport const *const transport = &glue->channels[index].transports[stream];

    glue_lock_acquire(&glue->lock);
    glue->channels[index].transports[stream].end_requested = true;
    glue_wakeup_signal(&glue->wakeup);

    /* transport_end() clears the request, and every I/O round broadcasts. */
    while (transport->end_requested && !glue->stop_requested && (glue_now() < deadline))
    {
        (void)glue_cond_wait(&glue->cond, &glue->lock, deadline);
    }
    glue_lock_release(&glue->lock);
}

uint64_t glue_deadline_in(uint32_t timeout_ms)
{
    return glue_now() + (uint64_t)timeout_ms * 1000000ull;
}

uint32_t glue_ms_left(uint64_t deadline)
{
    uint64_t const now = glue_now();
    return (deadline > now) ? (uint32_t)((deadline - now + 999999ull) / 1000000ull) : 0;
}

uint32_t cansub_socket_glue_version(void)
{
    /* The version of the glue alone. The core library reports its own with cansub_version(). */
    return CANSUB_SOCKET_GLUE_VERSION;
}

uint32_t cansub_socket_glue_core_version(void)
{
    /* The version of the core headers the glue was built with, not of the core library it runs with. */
    return CANSUB_VERSION;
}

uint64_t cansub_socket_glue_now(void)
{
    return glue_now();
}

bool cansub_socket_glue_sleep_until(uint64_t deadline)
{
    return glue_sleep_until(deadline);
}

uint32_t glue_channel_number(cansub_socket_glue_ctx const *glue, size_t index)
{
    return ((glue != NULL) && (index < glue->num_channels)) ? glue->channels[index].channel_number : 0;
}

void glue_helper_lock(cansub_socket_glue_ctx *glue, size_t index)
{
    glue_lock_acquire(&glue->channels[index].helper_lock);
}

void glue_helper_unlock(cansub_socket_glue_ctx *glue, size_t index)
{
    glue_lock_release(&glue->channels[index].helper_lock);
}

/***********************************************************************************************************************
 * Private function definitions.
 **********************************************************************************************************************/

static void thread_run(void *arg)
{
    cansub_socket_glue_ctx *const glue = arg;

    /* Ensure exclusive access to the context */
    glue_lock_acquire(&glue->lock);

    while (!glue->stop_requested)
    {
        /* Pump the transports. */
        bool const pump_finished = !pump_all(glue);

        /* Waiters check their own condition, so wake them after every round. A round only runs on an event. */
        glue_cond_broadcast(&glue->cond);

        /* Configure poll. */
        int const timeout_ms = (int)glue_configure_poll(glue);

        /* Release while polling */
        glue_lock_release(&glue->lock);
        int const active_handles = glue_poll(glue->poll_fds, glue->poll_count, pump_finished ? timeout_ms : 0);
        if (active_handles < 0)
        {
            /* The poll failed for a reason that may persist, e.g. a lack of memory. Pause without the lock instead of
             * spinning. */
            (void)glue_sleep_until(glue_now() + GLUE_POLL_ERROR_BACKOFF_NS);
        }
        glue_lock_acquire(&glue->lock);

        if (active_handles > 0)
        {
            glue_handle_poll(glue);
        }

        check_deadlines(glue);
    }

    glue_lock_release(&glue->lock);
}

static bool pump_all(cansub_socket_glue_ctx *glue)
{
    bool result = true;

    /* For each CANsub channel, pump each transport. */
    for (size_t i = 0; i < glue->num_channels; ++i)
    {
        for (size_t j = 0; j < GLUE_STREAM_COUNT; ++j)
        {
            glue->channels[i].transports[j].want_read = false;
            glue->channels[i].transports[j].want_write = false;
        }
    }

    for (int run = 0; (run < GLUE_PUMP_RUNS) && result; ++run)
    {
        bool progress = false;

        for (size_t i = 0; i < glue->num_channels; ++i)
        {
            progress |= pump_transport(&glue->channels[i], CANSUB_STREAM_DATA);
            progress |= pump_transport(&glue->channels[i], CANSUB_STREAM_CONTROL);
        }

        if (!progress)
        {
            result = false;
        }
    }

    return result;
}


static bool pump_transport(glue_channel *channel, cansub_stream stream)
{
    glue_transport *const transport = &channel->transports[stream];
    cansub_ready const ready_all = cansub_get_ready(channel->ctx);
    cansub_ready const ready = cansub_ready_stream(ready_all, stream);
    uint8_t buffer[GLUE_IO_CHUNK];
    bool progress = false;
    bool result = false;

    do
    {
        if (transport->end_requested)
        {
            transport_end(channel, stream);
            result = true;
            break;
        }

        /* A transport that was never opened is only answered with EOF. */
        if ((ready & CANSUB_READY_DATA_TRANSPORT_CLOSE) && (transport->socket == GLUE_SOCKET_INVALID))
        {
            transport_end(channel, stream);
            result = true;
            break;
        }

        if ((ready & CANSUB_READY_DATA_TRANSPORT_OPEN) && (transport->socket == GLUE_SOCKET_INVALID))
        {
            transport_open(channel, stream);
            result = true;
            break;
        }

        if (transport->connecting)
        {
            if (ready & CANSUB_READY_DATA_TRANSPORT_CLOSE)
            {
                transport_end(channel, stream);
                result = true;
            }
            break;
        }

        if (transport->socket == GLUE_SOCKET_INVALID)
        {
            break;
        }

        /* Drain, also while closing: The transport ends once the drain reports CLOSED. */
        if (ready & (CANSUB_READY_DATA_DRAIN | CANSUB_READY_DATA_TRANSPORT_CLOSE))
        {
            cansub_result const pending = cansub_data_drain_peek(channel->ctx, stream, buffer, sizeof(buffer));
            if (pending > 0)
            {
                size_t sent = 0;
                glue_io const io = glue_socket_send(transport->socket, buffer, (size_t)pending, &sent);
                if ((io == GLUE_IO_OK) && (sent > 0))
                {
                    (void)cansub_data_drain_consume(channel->ctx, stream, sent);
                    progress = true;
                }
                else if ((io == GLUE_IO_OK) || (io == GLUE_IO_AGAIN))
                {
                    transport->want_write = true;
                }
                else
                {
                    transport_end(channel, stream);
                    result = true;
                    break;
                }
            }
            else if ((pending == CANSUB_RESULT_CLOSED) && (ready & CANSUB_READY_DATA_TRANSPORT_CLOSE))
            {
                transport_end(channel, stream);
                result = true;
                break;
            }
        }

        /* Sink at most what the library accepts, so every received byte is accepted. */
        if ((ready & CANSUB_READY_DATA_SINK) && !transport->remote_closed)
        {
            cansub_result const space = cansub_data_sink_space(channel->ctx, stream);
            if (space > 0)
            {
                size_t received = 0;
                glue_io const io =
                    glue_socket_recv(transport->socket, buffer, MIN((size_t)space, sizeof(buffer)), &received);
                if (io == GLUE_IO_OK)
                {
                    (void)cansub_data_sink(channel->ctx, stream, buffer, received);
                    progress = true;
                }
                else if (io == GLUE_IO_AGAIN)
                {
                    transport->want_read = true;
                }
                else if (io == GLUE_IO_CLOSED)
                {
                    transport->remote_closed = true;
                    progress = true;
                }
                else
                {
                    transport_end(channel, stream);
                    result = true;
                    break;
                }
            }
        }

        /* After a remote close, end the transport once the received data is processed. On the data stream that is
         * when CAN_RX is clear, as the library holds back data while frames are unread. The host reads the frames. */
        if (transport->remote_closed)
        {
            bool const frames_pending = (stream == CANSUB_STREAM_DATA) && (ready_all & CANSUB_READY_CAN_RX);
            if (!frames_pending)
            {
                transport_end(channel, stream);
                result = true;
                break;
            }
        }

        result = progress;
    } while (0);

    return result;
}

static void transport_open(glue_channel *channel, cansub_stream stream)
{
    glue_transport *const transport = &channel->transports[stream];

    transport->socket = glue_socket_open();
    if (transport->socket == GLUE_SOCKET_INVALID)
    {
        transport_end(channel, stream);
        return;
    }

    glue_io const io = glue_socket_connect(transport->socket, &channel->remote_addr);
    if (io == GLUE_IO_OK)
    {
        if (cansub_data_connected(channel->ctx, stream) != CANSUB_RESULT_OK)
        {
            transport_end(channel, stream);
        }
    }
    else if (io == GLUE_IO_AGAIN)
    {
        transport->connecting = true;
        transport->connect_deadline = glue_now() + GLUE_CONNECT_TIMEOUT_NS;
    }
    else
    {
        transport_end(channel, stream);
    }
}

static void transport_end(glue_channel *channel, cansub_stream stream)
{
    glue_transport *const transport = &channel->transports[stream];

    if (transport->socket != GLUE_SOCKET_INVALID)
    {
        glue_socket_close(transport->socket);
    }

    memset(transport, 0, sizeof(*transport));
    transport->socket = GLUE_SOCKET_INVALID;

    /* Also answers a TRANSPORT_OPEN that could not be opened. Fails harmlessly if there is nothing to end. */
    (void)cansub_data_eof(channel->ctx, stream);
}

static uint64_t glue_configure_poll(cansub_socket_glue_ctx *glue)
{
    uint64_t const now = glue_now();
    uint64_t timeout_ns = (uint64_t)GLUE_POLL_CAP_MS * 1000000ull;
    size_t count = 0;

    /* Always use the wakeup handle as the base entry. */
    glue->poll_fds[count].fd = glue_wakeup_handle(&glue->wakeup);
    glue->poll_fds[count].events = POLLIN;
    glue->poll_fds[count].revents = 0;
    ++count;

    /* Loop over all channels and their transports. */
    for (size_t i = 0; i < glue->num_channels; ++i)
    {
        for (size_t j = 0; j < GLUE_STREAM_COUNT; ++j)
        {
            glue_transport const *const transport = &glue->channels[i].transports[j];
            short events = 0;

            if (transport->socket != GLUE_SOCKET_INVALID)
            {
                events |= (transport->connecting || transport->want_write) ? POLLOUT : 0;
                events |= transport->want_read ? POLLIN : 0;
            }

            /* Only sockets with events are polled. Errors and hang-ups are always reported, so a socket that hung up
             * while its data waits for the host would otherwise wake poll() repeatedly. Unused entries are left out
             * instead of passing an invalid socket. */
            if (events != 0)
            {
                glue->poll_fds[count].fd = transport->socket;
                glue->poll_fds[count].events = events;
                glue->poll_fds[count].revents = 0;
                glue->poll_map[count] = (uint8_t)(i * GLUE_STREAM_COUNT + j);
                ++count;
            }

            if (transport->connecting)
            {
                uint64_t const left = (transport->connect_deadline > now) ? (transport->connect_deadline - now) : 0;
                timeout_ns = MIN(timeout_ns, left);
            }
        }
    }

    glue->poll_count = count;

    /* Round up, so the deadline has passed when poll() returns. */
    return (timeout_ns + 999999ull) / 1000000ull;
}

static void glue_handle_poll(cansub_socket_glue_ctx *glue)
{
    /* Simply drain the wakeup, which is always at index 0. */
    if (glue->poll_fds[0].revents != 0)
    {
        glue_wakeup_drain(&glue->wakeup);
    }

    for (size_t k = 1; k < glue->poll_count; ++k)
    {
        glue_pollfd const *const pfd = &glue->poll_fds[k];
        glue_channel *const channel = &glue->channels[glue->poll_map[k] / GLUE_STREAM_COUNT];
        cansub_stream const stream = glue->poll_map[k] % GLUE_STREAM_COUNT;
        glue_transport *const transport = &channel->transports[stream];

        /* The transport may have changed since the poll was configured. */
        if ((pfd->revents == 0) || (pfd->fd != transport->socket))
        {
            continue;
        }

        if (transport->connecting)
        {
            glue_io const status = glue_socket_connect_result(transport->socket);
            if (status == GLUE_IO_OK)
            {
                transport->connecting = false;
                if (cansub_data_connected(channel->ctx, stream) != CANSUB_RESULT_OK)
                {
                    transport_end(channel, stream);
                }
            }
            else if (status != GLUE_IO_AGAIN)
            {
                transport_end(channel, stream);
            }
        }
        else if (pfd->revents & (POLLERR | POLLNVAL))
        {
            transport_end(channel, stream);
        }
        /* POLLIN, POLLOUT and POLLHUP are handled by the next pump: recv() reports the data or the close. */
    }
}

static void check_deadlines(cansub_socket_glue_ctx *glue)
{
    uint64_t const now = glue_now();

    for (size_t i = 0; i < glue->num_channels; ++i)
    {
        for (size_t j = 0; j < GLUE_STREAM_COUNT; ++j)
        {
            glue_transport const *const transport = &glue->channels[i].transports[j];
            if (transport->connecting && (now >= transport->connect_deadline))
            {
                transport_end(&glue->channels[i], (cansub_stream)j);
            }
        }
    }
}

static uint32_t wait_locked(
    cansub_socket_glue_ctx *glue,
    cansub_ready const *masks,
    cansub_state const *from,
    size_t count,
    uint64_t deadline)
{
    /* Keep track of the initial state for each glue channel: The one the caller saw, or else the one it has now. */
    cansub_state initial_state[CANSUB_SOCKET_GLUE_MAX_CHANNELS];

    for (size_t i = 0; i < count; ++i)
    {
        initial_state[i] = (from != NULL) ? from[i] : cansub_get_state(glue->channels[i].ctx);
    }

    while (true)
    {
        uint32_t result = 0;

        for (size_t i = 0; i < count; ++i)
        {
            cansub_ctx const *const ctx = glue->channels[i].ctx;

            if ((cansub_get_ready(ctx) & masks[i]) || (cansub_get_state(ctx) != initial_state[i]))
            {
                /* Mask ready flag match or state change. */
                result |= (uint32_t)1 << i;
            }
        }

        if ((result != 0) || (glue_now() >= deadline))
        {
            return result;
        }

        /* Checked under the lock before sleeping, so an interrupt after this check is seen after the next broadcast.
         * Only cleared when it ends this wait, so a pending interrupt is not lost to a wait that returns anyway. */
        if (glue->interrupted != 0)
        {
            glue->interrupted = 0;
            return 0;
        }

        (void)glue_cond_wait(&glue->cond, &glue->lock, deadline);
    }
}

static void set_error(char *error, size_t error_size, char const *format, ...)
{
    if ((error != NULL) && (error_size > 0))
    {
        va_list args;
        va_start(args, format);
        (void)vsnprintf(error, error_size, format, args);
        va_end(args);
    }
}
