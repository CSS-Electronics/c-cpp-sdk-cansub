/* SPDX-License-Identifier: MIT */

/***********************************************************************************************************************
 * Includes.
 **********************************************************************************************************************/
/* Standard includes. */
#include <assert.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

/* Project includes. */
#include "cansub/cansub_socket_glue.h"
#include "cansub/cansub_socket_glue_helpers.h"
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

/** Interval between channel state checks while waiting for the channel to stop. */
#define HELPER_STATE_POLL_NS            (100ull * 1000000ull)

/** Defaults for fields left 0 in cansub_socket_glue_phy. */
#define HELPER_SAMPLE_POINT             8750u
#define HELPER_DATA_SAMPLE_POINT        8000u
#define HELPER_MIN_DATA_BITRATE         1000000u

/** Time left for an ended transport to finish, e.g. after both close stages timed out. */
#define HELPER_END_GRACE_NS             (200ull * 1000000ull)

/** Size of the buffer for the response bodies the helpers read (version, channel state). */
#define HELPER_BODY_SIZE                1024

/***********************************************************************************************************************
 * Private function declarations.
 **********************************************************************************************************************/

/**
 * Send a REST request and wait for its response, like cansub_socket_glue_request() without the argument check.
 *
 * Must not be mixed with cansub_request_send() on the same context: While waiting, it consumes and discards every
 * response with another tag, and after a timeout all pending ones. A caller of cansub_response_recv() could in turn
 * consume the response this function waits for.
 *
 * @param glue Glue context handle. Must hold a context at index.
 * @param index Index of the CANsub context.
 * @param request Request to send. Must be valid as for cansub_socket_glue_request().
 * @param response Buffers for the response, and the HTTP status code. Must be valid as for
 *                 cansub_socket_glue_request().
 * @param timeout_ms Timeout in milliseconds.
 * @return As cansub_socket_glue_request().
 */
static cansub_result perform_request(
    cansub_socket_glue_ctx *glue,
    size_t index,
    cansub_socket_glue_http_request const *request,
    cansub_socket_glue_http_response *response,
    uint32_t timeout_ms);

static char const *result_name(cansub_result result, char *buffer, size_t buffer_size);
static void wait_change(cansub_socket_glue_ctx *glue, size_t index, cansub_ready mask, uint64_t deadline);
static bool wait_closed(cansub_socket_glue_ctx *glue, size_t index, uint64_t deadline);

/**
 * Find the string value of a key in a flat JSON object, e.g. "state" in {"state":"stopped",...}.
 *
 * This is a scanner for the fixed responses the helpers read, not a JSON parser: It takes the first quoted key that
 * is followed by a colon and a string, wherever it is in the text, and does not decode escapes.
 *
 * @param json JSON text, not necessarily NUL-terminated.
 * @param size Size of the JSON text.
 * @param key Key to look for, without the quotes.
 * @param out Buffer for the value, NUL-terminated. Empty if this fails.
 * @param out_size Size of out.
 * @return True if the text starts and ends as an object, bar surrounding whitespace, and the key has a string value
 *         without escapes that fits out.
 */
static bool find_string_field(char const *json, size_t size, char const *key, char *out, size_t out_size);

/**
 * Skip the JSON whitespace in a text.
 *
 * @param json JSON text.
 * @param begin Index to start at.
 * @param end Index after the last character of the text.
 * @return Index of the first character from begin that is no whitespace, or end if there is none.
 */
static size_t skip_whitespace(char const *json, size_t begin, size_t end);

static void set_error(char *error, size_t error_size, char const *format, ...);

/***********************************************************************************************************************
 * Public function definitions.
 **********************************************************************************************************************/

cansub_result cansub_socket_glue_request(
    cansub_socket_glue_ctx *glue,
    size_t index,
    cansub_socket_glue_http_request const *request,
    cansub_socket_glue_http_response *response,
    uint32_t timeout_ms)
{
    cansub_result result = CANSUB_RESULT_INVALID_ARG;

    do
    {
        if ((cansub_socket_glue_context(glue, index) == NULL) || (request == NULL) || (response == NULL))
        {
            break;
        }

        response->http_status = 0;

        if ((request->method == NULL) || (request->path == NULL))
        {
            break;
        }
        if ((response->buffer == NULL) && (response->buffer_size > 0))
        {
            break;
        }

        /* A header can only be read into a buffer that holds at least its NUL terminator. */
        if ((response->header_name != NULL) && ((response->header == NULL) || (response->header_size == 0)))
        {
            break;
        }

        result = perform_request(glue, index, request, response, timeout_ms);
    } while (0);

    return result;
}

cansub_result cansub_socket_glue_setup(
    cansub_socket_glue_ctx *glue,
    size_t index,
    cansub_socket_glue_phy const *phy,
    uint32_t timeout_ms,
    uint32_t *api_version,
    char *error,
    size_t error_size)
{
    uint64_t const deadline = glue_deadline_in(timeout_ms);
    uint32_t const channel = glue_channel_number(glue, index);
    char body[HELPER_BODY_SIZE];
    char path[64];
    char name[48];
    cansub_result result = CANSUB_RESULT_INVALID_ARG;

    set_error(error, error_size, "");
    if (api_version != NULL)
    {
        *api_version = 0;
    }

    do
    {
        if ((channel == 0) || ((phy != NULL) && (phy->bitrate == 0)))
        {
            set_error(error, error_size, "invalid argument");
            break;
        }

        /* 1. The remote API version, always the first request. */
        cansub_socket_glue_http_request const version_request = {.method = "GET", .path = "/api/version"};
        cansub_socket_glue_http_response version_response = {.buffer = body, .buffer_size = sizeof(body)};
        result = perform_request(glue, index, &version_request, &version_response, glue_ms_left(deadline));
        if (result < 0)
        {
            set_error(error, error_size, "GET /api/version failed: %s", result_name(result, name, sizeof(name)));
            break;
        }
        if (version_response.http_status != 200)
        {
            set_error(
                error,
                error_size,
                "GET /api/version failed: HTTP %u",
                (unsigned)version_response.http_status);
            result = CANSUB_RESULT_CONNECTION_REJECTED;
            break;
        }

        size_t version_size = ((size_t)result < sizeof(body)) ? (size_t)result : sizeof(body);
        while ((version_size > 0) && ((body[version_size - 1] == '\n') || (body[version_size - 1] == '\r') ||
                                      (body[version_size - 1] == ' ')))
        {
            --version_size;
        }

        uint32_t remote = 0;
        result = cansub_api_version_check(body, version_size, &remote);
        if (api_version != NULL)
        {
            *api_version = remote;
        }
        if (result == CANSUB_RESULT_NOT_SUPPORTED)
        {
            set_error(error, error_size, "remote API version %02u.%02u is not supported by this library",
                      (unsigned)(remote >> 16), (unsigned)(remote & 0xFFFFu));
            break;
        }
        if (result != CANSUB_RESULT_OK)
        {
            set_error(error, error_size, "unexpected response to GET /api/version");
            result = CANSUB_RESULT_CONNECTION_PROTOCOL;
            break;
        }

        /* 2. Optional PHY settings, applied while the channel is stopped. */
        if (phy != NULL)
        {
            uint32_t const sample_point = (phy->sample_point != 0) ? phy->sample_point : HELPER_SAMPLE_POINT;
            uint32_t const data_sample_point =
                (phy->data_sample_point != 0) ? phy->data_sample_point : HELPER_DATA_SAMPLE_POINT;
            uint32_t data_bitrate = phy->data_bitrate;
            if (data_bitrate == 0)
            {
                data_bitrate = (phy->bitrate > HELPER_MIN_DATA_BITRATE) ? phy->bitrate : HELPER_MIN_DATA_BITRATE;
            }

            cansub_bittiming timing;
            result = cansub_calculate_bittiming(&timing, phy->bitrate, sample_point, data_bitrate, data_sample_point);
            if (result != CANSUB_RESULT_OK)
            {
                set_error(error, error_size, "no bit timing for %u bit/s (data %u bit/s)", (unsigned)phy->bitrate,
                          (unsigned)data_bitrate);
                break;
            }

            (void)snprintf(path, sizeof(path), "/api/can/%u", (unsigned)channel);
            cansub_socket_glue_http_request const state_request = {.method = "GET", .path = path};
            cansub_socket_glue_http_response state_response = {.buffer = body, .buffer_size = sizeof(body)};
            char state[32] = "";
            bool stopped = false;
            while (true)
            {
                result = perform_request(glue, index, &state_request, &state_response, glue_ms_left(deadline));
                if ((result == CANSUB_SOCKET_GLUE_RESULT_TIMEOUT) && (state[0] != '\0') &&
                    (cansub_socket_glue_now() >= deadline))
                {
                    /* The time ran out while waiting for a running channel to stop. */
                    set_error(error, error_size,
                              "CAN channel %u is not stopped (state '%s'), another client may use it",
                              (unsigned)channel, state);
                    result = CANSUB_RESULT_AGAIN;
                    break;
                }
                if (result < 0)
                {
                    set_error(error, error_size, "GET %s failed: %s", path, result_name(result, name, sizeof(name)));
                    break;
                }
                if (state_response.http_status != 200)
                {
                    set_error(
                        error,
                        error_size,
                        "GET %s failed: HTTP %u",
                        path,
                        (unsigned)state_response.http_status);
                    result = CANSUB_RESULT_CONNECTION_REJECTED;
                    break;
                }

                /* A body larger than the buffer is cut off, which is rejected as it lacks the closing brace. */
                size_t const body_size = ((size_t)result < sizeof(body)) ? (size_t)result : sizeof(body);
                if (!find_string_field(body, body_size, "state", state, sizeof(state)))
                {
                    set_error(error, error_size, "unexpected response to GET %s", path);
                    result = CANSUB_RESULT_CONNECTION_PROTOCOL;
                    break;
                }
                if (strcmp(state, "stopped") == 0)
                {
                    stopped = true;
                    break;
                }

                uint64_t const next = cansub_socket_glue_now() + HELPER_STATE_POLL_NS;
                if (next >= deadline)
                {
                    set_error(error, error_size,
                              "CAN channel %u is not stopped (state '%s'), another client may use it",
                              (unsigned)channel, state);
                    result = CANSUB_RESULT_AGAIN;
                    break;
                }
                (void)cansub_socket_glue_sleep_until(next);
            }
            if (!stopped)
            {
                break;
            }

            (void)snprintf(path, sizeof(path), "/api/can/%u/phy", (unsigned)channel);
            (void)snprintf(
                body,
                sizeof(body),
                "{\"listen_only\":%s,\"auto_reset\":%s,\"error_frames\":%s,\"tx_ack_frames\":%s,"
                "\"timing\":{\"brp\":%u,\"seg1\":%u,\"seg2\":%u,\"sjw\":%u},"
                "\"timing_data\":{\"brp\":%u,\"seg1\":%u,\"seg2\":%u,\"sjw\":%u}}",
                phy->listen_only ? "true" : "false",
                phy->auto_reset ? "true" : "false",
                phy->error_frames ? "true" : "false",
                phy->tx_ack_frames ? "true" : "false",
                (unsigned)timing.nominal.brp,
                (unsigned)timing.nominal.seg1,
                (unsigned)timing.nominal.seg2,
                (unsigned)timing.nominal.sjw,
                (unsigned)timing.data.brp,
                (unsigned)timing.data.seg1,
                (unsigned)timing.data.seg2,
                (unsigned)timing.data.sjw);

            /* The state request is done, so its path buffer and body buffer are free for this one. */
            cansub_socket_glue_http_request const phy_request = {.method = "PUT", .path = path, .body = body};
            cansub_socket_glue_http_response phy_response = {.buffer = NULL};
            result = perform_request(glue, index, &phy_request, &phy_response, glue_ms_left(deadline));
            if (result < 0)
            {
                set_error(error, error_size, "PUT %s failed: %s", path, result_name(result, name, sizeof(name)));
                break;
            }
            if (phy_response.http_status != 200)
            {
                set_error(error, error_size, "PUT %s failed: HTTP %u", path, (unsigned)phy_response.http_status);
                result = CANSUB_RESULT_CONNECTION_REJECTED;
                break;
            }
        }

        result = CANSUB_RESULT_OK;
    } while (0);

    return result;
}

cansub_result cansub_socket_glue_start(
    cansub_socket_glue_ctx *glue,
    size_t index,
    uint32_t timeout_ms,
    char *error,
    size_t error_size)
{
    uint64_t const deadline = glue_deadline_in(timeout_ms);
    char name[48];
    cansub_result result = CANSUB_RESULT_INVALID_ARG;

    set_error(error, error_size, "");

    do
    {
        if (cansub_socket_glue_context(glue, index) == NULL)
        {
            set_error(error, error_size, "invalid argument");
            break;
        }

        /* Open the data stream and wait for OPEN, or for the failure. */
        cansub_state state = CANSUB_STATE_INVALID;
        CANSUB_SOCKET_GLUE_WITH(glue, index, api)
        {
            result = cansub_open(api);
            state = cansub_get_state(api);
        }
        if (result != CANSUB_RESULT_OK)
        {
            set_error(error, error_size, "cansub_open() failed: %s", result_name(result, name, sizeof(name)));
            break;
        }

        while (true)
        {
            if (state == CANSUB_STATE_OPEN)
            {
                result = CANSUB_RESULT_OK;
                break;
            }

            if ((state == CANSUB_STATE_CLOSING) || (state == CANSUB_STATE_CLOSED))
            {
                char message[128] = "";
                CANSUB_SOCKET_GLUE_WITH(glue, index, api)
                {
                    result = cansub_error(api, message, sizeof(message), NULL);
                }
                if (result == CANSUB_RESULT_OK)
                {
                    result = CANSUB_RESULT_CONNECTION_LOST;
                }
                set_error(error, error_size, "opening the data stream failed: %s%s%s",
                          result_name(result, name, sizeof(name)), (message[0] != '\0') ? ": " : "", message);
                break;
            }

            if (cansub_socket_glue_now() >= deadline)
            {
                /* Ending the transport finishes the data stream, see the CANsub header (timeouts). */
                cansub_socket_glue_end_transport(glue, index, CANSUB_STREAM_DATA);
                set_error(error, error_size, "timed out opening the data stream");
                result = CANSUB_SOCKET_GLUE_RESULT_TIMEOUT;
                break;
            }

            /* Wait from the state checked above, so a change since that check is not missed. An interrupt ends the wait
             * early with the state unchanged, after which the deadline is checked and the wait starts again. */
            state = glue_wait_state(glue, index, 0, state, deadline);
        }
    } while (0);

    return result;
}

cansub_result cansub_socket_glue_open(
    cansub_socket_glue_ctx *glue,
    size_t index,
    cansub_socket_glue_phy const *phy,
    uint32_t timeout_ms,
    uint32_t *api_version,
    char *error,
    size_t error_size)
{
    uint64_t const deadline = glue_deadline_in(timeout_ms);

    cansub_result const result =
        cansub_socket_glue_setup(glue, index, phy, timeout_ms, api_version, error, error_size);
    if (result != CANSUB_RESULT_OK)
    {
        return result;
    }

    return cansub_socket_glue_start(glue, index, glue_ms_left(deadline), error, error_size);
}

cansub_result cansub_socket_glue_close(cansub_socket_glue_ctx *glue, size_t index, uint32_t timeout_ms)
{
    uint64_t const deadline = glue_deadline_in(timeout_ms);
    uint64_t const force_at = glue_deadline_in(timeout_ms / 2);
    cansub_result result = CANSUB_RESULT_INVALID_ARG;

    do
    {
        if (cansub_socket_glue_context(glue, index) == NULL)
        {
            break;
        }

        /* Escalate as the CANsub header describes (timeouts): Close, abort the queued frames, end the transports.
         * Frames still arriving while closing are discarded, see wait_closed(). */
        CANSUB_SOCKET_GLUE_WITH(glue, index, api)
        {
            (void)cansub_close(api);
        }
        if (wait_closed(glue, index, force_at))
        {
            result = CANSUB_RESULT_OK;
            break;
        }

        CANSUB_SOCKET_GLUE_WITH(glue, index, api)
        {
            (void)cansub_close_force(api);
        }
        if (wait_closed(glue, index, deadline))
        {
            result = CANSUB_RESULT_OK;
            break;
        }

        cansub_socket_glue_end_transport(glue, index, CANSUB_STREAM_DATA);
        cansub_socket_glue_end_transport(glue, index, CANSUB_STREAM_CONTROL);

        result = wait_closed(glue, index, cansub_socket_glue_now() + HELPER_END_GRACE_NS) ? CANSUB_RESULT_OK
                                                                                          : CANSUB_RESULT_AGAIN;
    } while (0);

    return result;
}

/***********************************************************************************************************************
 * Private function definitions.
 **********************************************************************************************************************/

static cansub_result perform_request(
    cansub_socket_glue_ctx *glue,
    size_t index,
    cansub_socket_glue_http_request const *request,
    cansub_socket_glue_http_response *response,
    uint32_t timeout_ms)
{
    uint64_t const deadline = glue_deadline_in(timeout_ms);
    cansub_result result = CANSUB_RESULT_INVALID_ARG;
    bool done = false;

    assert(cansub_socket_glue_context(glue, index) != NULL);
    assert(request != NULL && request->method != NULL && request->path != NULL);
    assert(response != NULL);
    assert(response->buffer != NULL || response->buffer_size == 0);
    assert(response->header_name == NULL || (response->header != NULL && response->header_size > 0));

    /* The status stays 0 and the header empty unless a response arrives. */
    response->http_status = 0;
    if (response->header_name != NULL)
    {
        response->header[0] = '\0';
    }

    /* One helper request at a time per context. The tag is unique, as the clock advances between them. */
    glue_helper_lock(glue, index);
    uint64_t const tag = cansub_socket_glue_now();

    CANSUB_SOCKET_GLUE_WITH(glue, index, api)
    {
        result = cansub_request_send(
            api,
            tag,
            request->method,
            request->path,
            (request->body != NULL) ? "application/json" : NULL,
            request->body,
            (request->body != NULL) ? strlen(request->body) : 0);
    }

    while ((result == CANSUB_RESULT_OK) && !done)
    {
        bool discarded = false;

        CANSUB_SOCKET_GLUE_WITH(glue, index, api)
        {
            uint64_t response_tag = 0;
            cansub_result const peeked = cansub_response_peek(api, &response_tag, NULL);
            if (peeked == CANSUB_RESULT_AGAIN)
            {
                break;
            }
            if (peeked == CANSUB_RESULT_CLOSED)
            {
                result = CANSUB_RESULT_CLOSED;
                done = true;
                break;
            }

            if (response_tag != tag)
            {
                /* The late response or failure of an earlier request that timed out: discard it. */
                (void)cansub_response_recv(api, NULL, NULL, NULL, 0);
                discarded = true;
                break;
            }

            /* Headers can only be read before the response is consumed. A missing or too long header stays empty. */
            if (response->header_name != NULL)
            {
                cansub_result const header_result =
                    cansub_response_header(api, response->header_name, response->header, response->header_size);
                if (header_result <= 0 || (size_t)header_result > response->header_size)
                {
                    response->header[0] = '\0';
                }
            }

            uint32_t status = 0;
            result = cansub_response_recv(api, NULL, &status, response->buffer, response->buffer_size);
            response->http_status = status;
            done = true;
        }

        if (done || discarded)
        {
            continue;
        }

        if (cansub_socket_glue_now() >= deadline)
        {
            /* Ending the control transport fails the request, see the CANsub header (timeouts). Once the I/O thread has
             * ended it, discard the failure, so the next request starts on a new transport. */
            glue_end_transport_wait(glue, index, CANSUB_STREAM_CONTROL, cansub_socket_glue_now() + HELPER_END_GRACE_NS);
            CANSUB_SOCKET_GLUE_WITH(glue, index, api)
            {
                cansub_result peeked;
                while (((peeked = cansub_response_peek(api, NULL, NULL)) != CANSUB_RESULT_AGAIN) &&
                       (peeked != CANSUB_RESULT_CLOSED))
                {
                    (void)cansub_response_recv(api, NULL, NULL, NULL, 0);
                }
            }
            result = CANSUB_SOCKET_GLUE_RESULT_TIMEOUT;
            break;
        }

        wait_change(glue, index, CANSUB_READY_CONTROL_RESPONSE, deadline);
    }

    glue_helper_unlock(glue, index);
    return result;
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

static char const *result_name(cansub_result result, char *buffer, size_t buffer_size)
{
    if (result == CANSUB_SOCKET_GLUE_RESULT_TIMEOUT)
    {
        (void)snprintf(buffer, buffer_size, "%s", "CANSUB_SOCKET_GLUE_RESULT_TIMEOUT");
        return buffer;
    }

    cansub_result const size = cansub_result_name(result, buffer, buffer_size);
    if ((size <= 0) || ((size_t)size > buffer_size))
    {
        (void)snprintf(buffer, buffer_size, "result %d", (int)result);
    }
    return buffer;
}

/** Wait until the context at index has (ready & mask) != 0, any context changes state, or the deadline passes. */
static void wait_change(cansub_socket_glue_ctx *glue, size_t index, cansub_ready mask, uint64_t deadline)
{
    cansub_ready masks[CANSUB_SOCKET_GLUE_MAX_CHANNELS] = {0};
    masks[index] = mask;

    /* An interrupt ends one wait early, after which the callers check their condition and wait again. */
    (void)cansub_socket_glue_wait_multiple(glue, masks, glue_ms_left(deadline));
}

/** Wait for CLOSED. Received frames are discarded, as the remote's close confirmation is only processed behind them. */
static bool wait_closed(cansub_socket_glue_ctx *glue, size_t index, uint64_t deadline)
{
    bool result = false;

    while (true)
    {
        cansub_state state = CANSUB_STATE_INVALID;
        CANSUB_SOCKET_GLUE_WITH(glue, index, api)
        {
            cansub_frame frame;
            while (cansub_frame_recv(api, &frame) == CANSUB_RESULT_OK)
            {
            }
            state = cansub_get_state(api);
        }

        if (state == CANSUB_STATE_CLOSED)
        {
            result = true;
            break;
        }
        if (cansub_socket_glue_now() >= deadline)
        {
            break;
        }

        /* Wait from the state read above, so a change to CLOSED since then is not missed. */
        (void)glue_wait_state(glue, index, CANSUB_READY_CAN_RX, state, deadline);
    }

    return result;
}

static bool find_string_field(char const *json, size_t size, char const *key, char *out, size_t out_size)
{
    bool result = false;

    assert(json != NULL || size == 0);
    assert(key != NULL);
    assert(out != NULL);
    assert(out_size > 0);

    out[0] = '\0';

    /* The object without the surrounding whitespace. A cut-off body does not end with the closing brace. */
    size_t const begin = skip_whitespace(json, 0, size);
    size_t end = size;
    while (end > begin && skip_whitespace(json, end - 1, end) == end)
    {
        --end;
    }
    bool const is_object = (end - begin >= 2) && json[begin] == '{' && json[end - 1] == '}';

    /* Each round checks whether the quoted key starts at i. One that is not followed by a colon and a string is e.g. a
     * value with the same text, so the search goes on behind it. */
    size_t const key_length = strlen(key);
    for (size_t i = begin + 1; is_object && !result && i + key_length + 2 <= end; ++i)
    {
        if (json[i] == '"' && memcmp(json + i + 1, key, key_length) == 0 && json[i + 1 + key_length] == '"')
        {
            size_t at = skip_whitespace(json, i + key_length + 2, end);
            if (at < end && json[at] == ':')
            {
                at = skip_whitespace(json, at + 1, end);
            }
            else
            {
                at = end;
            }

            if (at < end && json[at] == '"')
            {
                /* The value ends at the next quote. An escape is not decoded, so such a value counts as not found. */
                size_t const value = at + 1;
                size_t length = 0;
                while (value + length < end && json[value + length] != '"' && json[value + length] != '\\')
                {
                    ++length;
                }

                if (value + length < end && json[value + length] == '"' && length < out_size)
                {
                    memcpy(out, json + value, length);
                    out[length] = '\0';
                    result = true;
                }
            }
        }
    }

    return result;
}

static size_t skip_whitespace(char const *json, size_t begin, size_t end)
{
    size_t at = begin;

    assert(json != NULL || begin >= end);

    while (at < end && (json[at] == ' ' || json[at] == '\t' || json[at] == '\r' || json[at] == '\n'))
    {
        ++at;
    }

    return at;
}
