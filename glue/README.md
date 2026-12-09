# Socket glue

Optional library on top of the sans-IO core. It owns the sockets and one I/O thread for servicing them, and drives the transports of one or more CANsub contexts, e.g. one per CAN channel. Functions that act on one context take its index (0 for a single channel). `cansub_socket_glue_wait_multiple()` waits on all of them. The host keeps using the CANsub API (`include/cansub/cansub_ffi.h`) for frames, state and errors. REST requests go through `cansub_socket_glue_request()` on any context that uses the helpers, see [Responsibilities](#responsibilities). The API is in `include/cansub/cansub_socket_glue.h`, and the helpers are in `include/cansub/cansub_socket_glue_helpers.h`.

Use it when the host has no event loop of its own to drive the sockets, e.g. a driver behind a blocking or polling API (RP1210, CAN back-ends of other projects, command-line tools). Hosts with their own socket framework (e.g. Qt) can drive the core directly instead.

## Build
CMake option `CANSUB_BUILD_SOCKET_GLUE` (default `ON` on Windows and Linux), targets `cansub::cansub_socket_glue` (static, links `cansub::cansub`) and `cansub::cansub_socket_glue_shared` (shared, links `cansub::cansub_shared`, so the host and the glue share one core). The shared glue only exports its own functions (`CANSUB_SOCKET_GLUE_API`). macOS is not supported yet (the POSIX layer uses Linux eventfd).

## Versions
The glue has a version of its own, `CANSUB_SOCKET_GLUE_VERSION`, in the same CalVer layout as `CANSUB_VERSION` of the core (`0xYYYYMMDD`). The glue can be released without a change to the core, but a release of the core is always a release of the glue as well. The glue version is therefore never older than the core version, which the header checks at compile time, and each glue version belongs to exactly one core version. No ABI compatibility is guaranteed across versions of either library, and the glue does not check the version of its caller. Before the first call, check both against the headers you built with: `cansub_socket_glue_version()` must return `CANSUB_SOCKET_GLUE_VERSION` and `cansub_version()` must return `CANSUB_VERSION`. `cansub_socket_glue_core_version()` returns the core version the glue was built with. It must equal `cansub_version()`, a check that needs no header and so also works for callers that load the libraries at runtime.

## Usage

```c
cansub_context_options const options = {.struct_size = sizeof(options), .host = "1a2b3c4d-eth.local", .device_id = "1a2b3c4d", .channel = 1};
cansub_socket_glue_phy const phy = {.bitrate = 500000, .auto_reset = 1};
char error[256];

cansub_socket_glue_ctx *glue = cansub_socket_glue_create(&options, 1, error, sizeof(error));
if (cansub_socket_glue_open(glue, 0, &phy, 5000, NULL, error, sizeof(error)) == CANSUB_RESULT_OK)
{
    while (running)
    {
        cansub_socket_glue_wait(glue, 0, CANSUB_READY_CAN_RX, 100);
        CANSUB_SOCKET_GLUE_WITH(glue, 0, api)
        {
            cansub_frame frame;
            while (cansub_frame_recv(api, &frame) == CANSUB_RESULT_OK)
            {
                /* Handle the frame. cansub_frame_send(api, &frame) sends one. */
            }
        }
    }
    cansub_socket_glue_close(glue, 0, 2000);
}
cansub_socket_glue_destroy(glue);
```

## Responsibilities

| Area                                                                  | Glue | Helpers (optional) | Host |
|-----------------------------------------------------------------------|------|--------------------|------|
| `cansub_library_init()` / `_deinit()`, context create / destroy       | Yes  |                    |      |
| Name resolution (once, IPv4, port 443, system resolver incl. mDNS)    | Yes  |                    |      |
| Sockets, poll, I/O thread, SINK / DRAIN / TRANSPORT_OPEN / _CLOSE     | Yes  |                    |      |
| TCP connect timeout (3 s), TCP_NODELAY, keep-alive                    | Yes  |                    |      |
| Version check, PHY (bit rate, listen-only), open with timeout         |      | `open` (= `setup` + `start`) | or own code |
| Blocking REST request with timeout                                    |      | `request`          | or own code |
| Close escalation (close, force, end transports)                       |      | `close`            | or own code |
| Device discovery (mDNS and DNS-SD, IPv4, all multicast interfaces)    |      | `scan`             | or own code |
| Frames, other requests, filters, transmit sequences, JSON             |      |                    | Yes  |

`cansub_socket_glue_scan()` needs no glue context. It sends an mDNS query for `_cansub._tcp` per IPv4 interface that is up and supports multicast. The query is repeated once. It collects the PTR, SRV, TXT and A records until its timeout or a stop flag, and copies the devices into a caller-supplied array: hostname, IPv4 address, device ID, port, API version and channel count. A device appears once, however many answers it sent. Devices behind a VPN or a router are not found, as multicast does not cross them.

The helpers leave the filters and transmit sequences of the device unchanged. A host that needs them calls `setup()`, sends its own requests (`cansub_socket_glue_request()`, JSON from its own stack), then `start()`. `cansub_socket_glue_request()` can return one response header, e.g. `Location`, which is the only place the device reports the ID of a new filter or transmit sequence.

Helper requests on one context run one at a time and are matched to their response by tag; after a timeout (`CANSUB_SOCKET_GLUE_RESULT_TIMEOUT`) the helper waits until the I/O thread has ended the control transport, which fails the request, so the next request starts on a new transport. Do not mix the helpers with requests of your own from `cansub_request_send()` on the same context, as the helpers discard every response that is not theirs. `close()` discards frames received while closing, as the remote's close confirmation is only processed behind them.

## Threading and locking

- One lock per glue context serializes every call on its CANsub contexts (`CANSUB_SOCKET_GLUE_WITH()` or `cansub_socket_glue_lock()` / `_unlock()`). Releasing the lock wakes the I/O thread, so it picks up the work the host's calls created.
- The I/O thread cannot move data while a host thread holds the lock. Hold it for short batches and: Read the frames that are there, send what is queued, release. Never wait while holding it.
- Create and destroy start and join the I/O thread. In a DLL, never call them from `DllMain` or destructors of static objects (loader lock).
- `cansub_socket_glue_wait()` waits without the lock until a masked ready flag is set, the state changes or the timeout expires. Any number of threads may wait at the same time, e.g. a reader on CAN_RX and a writer on CAN_TX. CAN_TX and CONTROL_REQUEST report capacity, so only add them to the mask while there is something to send.

## Transport handling

The I/O loop pumps every transport until a pass makes no progress (at most 16 passes, then it polls without waiting), wakes the waiters, and polls the sockets that have work: Readable while SINK is set and `recv()` would block, writable while drained bytes wait or a connect runs. The wake-up is an eventfd on Linux and a loopback TCP pair on Windows (WSAPoll does not return for a datagram that arrives during the call). Unused sockets are left out of the poll array, as WSAPoll reports an invalid socket as POLLNVAL.

One function ends a transport on every path (failed connect, connect timeout, send or receive error, POLLERR, TRANSPORT_CLOSE, `cansub_socket_glue_end_transport()`): It closes the socket and calls `cansub_data_eof()`. After a remote close, the data stream is only ended once CAN_RX is clear, as the library holds back unread data that may contain the remote's close.

Keep-alive (best effort): First probe after 5 s idle, then every 2 s, 3 probes (older versions of Windows sends 10). On Linux, TCP_USER_TIMEOUT bounds unacknowledged data the same way.

## Platforms

| Need              | Linux                                           | Windows                                                                                                                   |
|-------------------|-------------------------------------------------|---------------------------------------------------------------------------------------------------------------------------|
| Lock, cond        | `pthread_mutex_t`, `pthread_cond_t` (monotonic) | `SRWLOCK`, `CONDITION_VARIABLE`                                                                                           |
| Thread            | `pthread_create()`                              | `_beginthreadex()`                                                                                                        |
| Poll              | `poll()`                                        | `WSAPoll()`                                                                                                               |
| Wake-up           | eventfd                                         | Loopback TCP pair                                                                                                         |
| No SIGPIPE        | `MSG_NOSIGNAL`                                  | Not needed                                                                                                                |
| Startup           | Nothing                                         | `WSAStartup()` / `WSACleanup()` per glue context and per scan (hosts using Winsock themselves start it for their own use) |
| Interfaces (scan) | `getifaddrs()`                                  | `GetAdaptersAddresses()`, allocated for the duration of the scan                                                          |
| Wait (scan)       | `poll()`                                        | `select()`, as WSAPoll misses datagrams                                                                                   |
