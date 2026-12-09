/* SPDX-License-Identifier: MIT */

#ifndef CANSUB_LIBRARY_CANSUB_SOCKET_GLUE_HELPERS_H
#define CANSUB_LIBRARY_CANSUB_SOCKET_GLUE_HELPERS_H

#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cansub/cansub_socket_glue.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * CAN PHY settings applied by @ref cansub_socket_glue_setup() and @ref cansub_socket_glue_open().
 *
 * Zero-initialize the struct. Fields left 0 use the defaults.
 */
typedef struct cansub_socket_glue_phy
{
    /** Nominal bit rate in bit/s, e.g. 500000. Required. */
    uint32_t bitrate;
    /** Nominal sample point in 0.01 %. 0 means 8750 (87.5 %). */
    uint32_t sample_point;
    /** Data bit rate in bit/s for frames with BRS. 0 means the larger of bitrate and 1 Mbit/s. */
    uint32_t data_bitrate;
    /** Data sample point in 0.01 %. 0 means 8000 (80 %). */
    uint32_t data_sample_point;
    /** Non-zero for listen-only mode. */
    uint32_t listen_only;
    /** Non-zero to recover from bus-off automatically. */
    uint32_t auto_reset;
    /** Non-zero to receive error frames (@ref CANSUB_FRAME_FLAG_ERROR). */
    uint32_t error_frames;
    /** Non-zero to receive transmit acknowledgements (@ref CANSUB_FRAME_FLAG_TX). */
    uint32_t tx_ack_frames;
} cansub_socket_glue_phy;

/**
 * A CANsub device found by @ref cansub_socket_glue_scan(). A device is found once only.
 */
typedef struct cansub_socket_glue_device
{
    /** Hostname, NUL terminated and without a trailing dot, e.g. "aabbccdd-usb.local". Use it as the host in
     * @ref cansub_context_options. */
    char host[64];
    /** IPv4 address in dotted form, NUL terminated, e.g. "10.121.15.1". Empty if the device sent no address. */
    char address[16];
    /** Device ID from the hostname, 8 hex digits and NUL terminated, e.g. "aabbccdd". Empty if the hostname does not
     * start with one. Needed in @ref cansub_context_options when connecting by address. */
    char device_id[9];
    /** TCP port of the REST and WebSocket API, 443 on current devices. */
    uint16_t port;
    /** API version as from cansub_api_version_check(): MAJOR in the upper 16 bits, MINOR in the lower 16 bits. 0 if
     * the device did not send it. Check support with cansub_api_version_check() before connecting. */
    uint32_t api_version;
    /** Number of CAN channels, 0 if the device did not send it. */
    uint32_t channels;
} cansub_socket_glue_device;

/**
 * Scan the local networks for CANsub devices with mDNS and DNS-SD.
 *
 * Sends a query for the `_cansub._tcp` service on every IPv4 interface that is up and supports multicast, without
 * loopback and point-to-point interfaces such as VPN tunnels, and repeats it once after half the timeout. Collects the
 * answers until the timeout expires or the stop flag is set. Needs no glue context.
 *
 * Devices that cannot be reached by multicast are not found, e.g. behind a VPN or a router, or when a firewall blocks
 * the answers (UDP from port 5353 to an ephemeral port). Connect to those by hostname or address instead.
 *
 * On Windows, the scan starts Winsock for its own use and allocates the list of network interfaces for the duration of
 * the call.
 *
 * The scan has fixed limits:
 * - At most 32 local IPv4 addresses are collected from the interfaces, and the query is sent from each of them.
 *   Further addresses are left out.
 * - At most 32 devices are collected, counted per hostname, so the return value never exceeds 32. Answers from further
 *   devices are ignored.
 *
 * @param[out] devices Array for the devices found, in the order their answers arrived. Can be NULL if capacity is 0.
 * @param capacity Number of entries in devices.
 * @param timeout_ms How long to collect answers in milliseconds, e.g. 2000.
 * @param stop Flag that ends the scan early once non-zero, e.g. set from a SIGINT handler. It is checked at least every
 *             50 ms. Can be NULL.
 * @return Number of devices found (0 to 32), also when it exceeds capacity and only the first capacity devices were
 *         written. A stopped scan returns the devices found so far. Else a negative @ref cansub_result_code.
 * @retval CANSUB_RESULT_INVALID_ARG devices is NULL while capacity is not 0.
 * @retval CANSUB_RESULT_NOT_FOUND No interface to scan on.
 * @retval CANSUB_RESULT_ERROR The sockets could not be started, the query could not be sent on any interface or
 *                             waiting for answers failed.
 */
CANSUB_SOCKET_GLUE_API cansub_result cansub_socket_glue_scan(
    cansub_socket_glue_device *devices,
    size_t capacity,
    uint32_t timeout_ms,
    volatile sig_atomic_t const *stop);

/**
 * A REST request for @ref cansub_socket_glue_request().
 *
 * Zero-initialize the struct. Fields left 0 are not used.
 */
typedef struct cansub_socket_glue_http_request
{
    /** HTTP method, e.g. "GET". Required. */
    char const *method;
    /** Absolute path, e.g. "/api/info". Required. */
    char const *path;
    /** JSON body as a NUL-terminated string, sent as application/json. NULL for no body. */
    char const *body;
} cansub_socket_glue_http_request;

/**
 * Where @ref cansub_socket_glue_request() stores the response, and what it reads from it.
 *
 * Zero-initialize the struct, then set the buffers to fill. Fields left 0 are not used, so a zero-initialized struct
 * only receives the HTTP status code. The struct can be reused for the next request.
 */
typedef struct cansub_socket_glue_http_response
{
    /** Buffer for the response body, not NUL terminated. Can be NULL if buffer_size is 0. */
    void *buffer;
    /** Size of buffer. Longer bodies are truncated. */
    size_t buffer_size;
    /** Name of one response header to read, matched case-insensitively, e.g. "Location" for the path of a new filter or
     * transmit sequence. NULL to read none. */
    char const *header_name;
    /** Buffer for the header value, NUL terminated. Empty if the response has no such header, the value does not fit
     * or no response arrived. Repeated headers are joined with ", ". Must not be NULL if header_name is set, ignored
     * otherwise. */
    char *header;
    /** Size of header. Must not be 0 if header_name is set, ignored otherwise. */
    size_t header_size;
    /** HTTP status code, written by the call. 0 if no response arrived. */
    uint32_t http_status;
} cansub_socket_glue_http_response;

/**
 * Send a REST request and wait for its response.
 *
 * Responses are matched to the request by its tag. If the response does not arrive in time, the control transport is
 * ended, which fails the request, and the next request starts on a new transport.
 *
 * Do not mix this with requests of your own from @ref cansub_request_send() on the same context. While it waits, this
 * function consumes and discards every response with another tag, and after a timeout all pending ones. A host that
 * reads responses itself could in turn consume the one this function waits for. The same holds for
 * @ref cansub_socket_glue_setup() and @ref cansub_socket_glue_open(), which send their requests the same way.
 *
 * @param glue Glue context handle.
 * @param index Index of the CANsub context.
 * @param request Request to send.
 * @param[in,out] response Buffers for the response, and the HTTP status code.
 * @param timeout_ms Timeout in milliseconds.
 * @return Body size before truncation (0 or positive) on a response, else a negative @ref cansub_result_code or
 *         @ref cansub_socket_glue_result_code value.
 * @retval CANSUB_SOCKET_GLUE_RESULT_TIMEOUT No response arrived in time.
 * @retval CANSUB_RESULT_CONNECTION_LOST The connection failed or was lost.
 * @retval CANSUB_RESULT_CLOSED The context is closing or closed.
 * @retval CANSUB_RESULT_AGAIN The request queue of the context is full. This is reported without waiting for space, and
 *                             nothing is sent.
 * @retval CANSUB_RESULT_INVALID_ARG An argument is NULL or a field is invalid, e.g. header_name is set without a header
 *                                   buffer. Nothing is sent.
 */
CANSUB_SOCKET_GLUE_API cansub_result cansub_socket_glue_request(
    cansub_socket_glue_ctx *glue,
    size_t index,
    cansub_socket_glue_http_request const *request,
    cansub_socket_glue_http_response *response,
    uint32_t timeout_ms);

/**
 * Set up a context without opening it.
 *
 * Check the remote API version is supported. If the PHY configuration is supplied (via phy), wait until the channel is
 * stopped and set the new PHY configuration.
 *
 * Hosts that configure more before opening (e.g. filters or transmit sequences with
 * @ref cansub_socket_glue_request()) call this, then their own requests, then @ref cansub_socket_glue_start(). Others
 * call @ref cansub_socket_glue_open().
 *
 * @param glue Glue context handle.
 * @param index Index of the CANsub context.
 * @param phy PHY settings. NULL keeps the PHY settings of the device.
 * @param timeout_ms Timeout in milliseconds.
 * @param[out] api_version Remote API version as from cansub_api_version_check(): MAJOR in the upper 16 bits, MINOR
 *                         in the lower 16 bits. Written whenever the version can be parsed, else 0. Can be NULL.
 * @param[out] error Buffer for a message if it fails. Can be NULL if error_size is 0.
 * @param error_size Size of the error buffer.
 * @return Result, as for @ref cansub_socket_glue_open() except the data stream codes.
 */
CANSUB_SOCKET_GLUE_API cansub_result cansub_socket_glue_setup(
    cansub_socket_glue_ctx *glue,
    size_t index,
    cansub_socket_glue_phy const *phy,
    uint32_t timeout_ms,
    uint32_t *api_version,
    char *error,
    size_t error_size);

/**
 * Open the data stream of a context (cansub_open()) and wait for @ref CANSUB_STATE_OPEN. Call
 * @ref cansub_socket_glue_setup() or check the version yourself first.
 *
 * @param glue Glue context handle.
 * @param index Index of the CANsub context.
 * @param timeout_ms Timeout in milliseconds. On expiry, the data transport is ended.
 * @param[out] error Buffer for a message if it fails. Can be NULL if error_size is 0.
 * @param error_size Size of the error buffer.
 * @return Result, as for @ref cansub_socket_glue_open().
 */
CANSUB_SOCKET_GLUE_API cansub_result cansub_socket_glue_start(
    cansub_socket_glue_ctx *glue,
    size_t index,
    uint32_t timeout_ms,
    char *error,
    size_t error_size);

/**
 * Open a context. This is a convenience combination of @ref cansub_socket_glue_setup() followed by
 * @ref cansub_socket_glue_start().
 *
 * With the PHY configuration set (supplied via phy), the channel must be stopped (no other client on it), before the
 * new configuration can be applied. This helper waits for that within the timeout, e.g. while the device still stops
 * the channel of a previous session.
 *
 * @param glue Glue context handle.
 * @param index Index of the CANsub context.
 * @param phy PHY settings. NULL keeps the PHY settings of the device.
 * @param timeout_ms Timeout for the whole sequence in milliseconds.
 * @param[out] api_version Remote API version, as for @ref cansub_socket_glue_setup(). Can be NULL.
 * @param[out] error Buffer for a message if the open fails. Can be NULL if error_size is 0.
 * @param error_size Size of the error buffer.
 * @return Result.
 * @retval CANSUB_RESULT_OK The context is open (@ref CANSUB_STATE_OPEN).
 * @retval CANSUB_RESULT_NOT_SUPPORTED The remote API version is not supported by this library.
 * @retval CANSUB_RESULT_NOT_FOUND No bit timing matches the requested bit rates.
 * @retval CANSUB_RESULT_AGAIN The channel did not stop in time, e.g. another client uses it.
 * @retval CANSUB_SOCKET_GLUE_RESULT_TIMEOUT A request or the data stream did not complete in time.
 * @retval CANSUB_RESULT_CONNECTION_REJECTED The remote answered a request with an HTTP error.
 * @retval CANSUB_RESULT_CONNECTION_LOST The connection failed or was lost.
 * @retval Other The data stream failed, see @ref cansub_error().
 */
CANSUB_SOCKET_GLUE_API cansub_result cansub_socket_glue_open(
    cansub_socket_glue_ctx *glue,
    size_t index,
    cansub_socket_glue_phy const *phy,
    uint32_t timeout_ms,
    uint32_t *api_version,
    char *error,
    size_t error_size);

/**
 * Close a context and wait for @ref CANSUB_STATE_CLOSED.
 *
 * Escalates as @ref cansub_conventions_timeouts describes. It calls cansub_close(), then cansub_close_force() after
 * half the timeout, then ends both transports. Frames received meanwhile are discarded, as the remote's close
 * confirmation is only processed behind them. Read the frames you need before closing.
 *
 * The context cannot be opened again, destroy the glue context afterwards.
 *
 * @param glue Glue context handle.
 * @param index Index of the CANsub context.
 * @param timeout_ms Timeout in milliseconds.
 * @return Result.
 * @retval CANSUB_RESULT_OK Closed. @ref cansub_error() reports how the data stream ended.
 * @retval CANSUB_RESULT_AGAIN The transports were ended, but the context did not report closed in time.
 */
CANSUB_SOCKET_GLUE_API cansub_result cansub_socket_glue_close(
    cansub_socket_glue_ctx *glue,
    size_t index,
    uint32_t timeout_ms);

#ifdef __cplusplus
}
#endif

#endif // CANSUB_LIBRARY_CANSUB_SOCKET_GLUE_HELPERS_H
