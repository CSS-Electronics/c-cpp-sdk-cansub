/* SPDX-License-Identifier: MIT */

/***********************************************************************************************************************
 * Includes.
 **********************************************************************************************************************/
/* Standard includes. */
#include <assert.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

/* Third-party includes. */
#include <mdns.h>

/* Project includes. */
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

/** DNS-SD service type of the device, without the trailing dot. */
#define SCAN_SERVICE                "_cansub._tcp.local"

/* The limits of sockets and instances are documented for cansub_socket_glue_scan() in cansub_socket_glue_helpers.h.
 * Keep the header in step when changing them. */

/** Limit of sockets the scan opens. */
#define SCAN_MAX_SOCKETS            32

/** Limit of instances and hosts the scan keeps track of. */
#define SCAN_MAX_INSTANCES          32

/** Size of a stored name, including the NUL terminator. Longer names are skipped. */
#define SCAN_NAME_SIZE              48

/** Size of the buffer for one mDNS packet, sent or received. Must be 32-bit aligned for mdns.h. */
#define SCAN_PACKET_SIZE            2048

/** Longest wait before checking the stop flag again. */
#define SCAN_SLICE_MS               50

/** Most TXT entries read from one record. */
#define SCAN_MAX_TXT                3

/** Length of a device ID (8 hex digits) without the NUL terminator, like CANSUB_DEVICE_ID_LENGTH in the core. */
#define SCAN_DEVICE_ID_LENGTH       8

_Static_assert(
    sizeof(((cansub_socket_glue_device *)0)->device_id) == SCAN_DEVICE_ID_LENGTH + 1,
    "device_id must hold a device ID and its NUL terminator");

/***********************************************************************************************************************
 * Private type definitions.
 **********************************************************************************************************************/

/** One CANsub device instance, based on the contents of the PTR, SRV and TXT records. */
typedef struct scan_instance
{
    /** Instance name without the trailing dot, e.g. `aabbccdd-usb._cansub._tcp.local`.
     * The PTR target and the owner of SRV and TXT values.  */
    char name[SCAN_NAME_SIZE];

    /** Host from the SRV record without the trailing dot, e.g. `aabbccdd-usb.local`.
     * The owner of the A record. */
    char host[SCAN_NAME_SIZE];

    /** Port from the SRV record. 0 if not received. */
    uint16_t port;

    /** API version from the TXT record, as from cansub_api_version_check(). 0 if not received. */
    uint32_t api_version;

    /** Number of channels from the TXT record. 0 if not received. */
    uint32_t channels;
} scan_instance;

/**
 * IPv4 address of a host, from its mDNS A record. As the A record can arrive before the SRV record, these need to be
 * kept track of separately.
 */
typedef struct scan_address
{
    /** Host without the trailing dot, e.g. `aabbccdd-usb.local`. */
    char host[SCAN_NAME_SIZE];

    /** IPv4 address in network byte order. */
    uint32_t ipv4;
} scan_address;

/** Context of a scan. */
typedef struct scan_context
{
    /** Storage for instances. */
    scan_instance instances[SCAN_MAX_INSTANCES];

    /** Number of instances in use/found so far. */
    size_t instances_count;

    /** Storage for addresses. */

    scan_address addresses[SCAN_MAX_INSTANCES];
    /** Number of addresses in use/found so far. */
    size_t addresses_count;
} scan_context;

/***********************************************************************************************************************
 * Private variable definitions.
 **********************************************************************************************************************/

/***********************************************************************************************************************
 * Private function declarations.
 **********************************************************************************************************************/

/**
 * Get the length of a decoded DNS name without its trailing dot.
 *
 * When using @ref mdns_string_extract() from the mdns library, every name ends with one.
 *
 * @param name Decoded name.
 * @return Length of the name without a trailing dot.
 */
static size_t name_length(mdns_string_t name);

/**
 * Compare a stored name with a decoded one, ignoring ASCII case.
 *
 * @param stored Stored name, NUL terminated.
 * @param name Decoded name.
 * @param length Length of the decoded name to compare.
 * @return True if both names are equal.
 */
static bool name_equal(char const *stored, char const *name, size_t length);

/**
 * Check whether a decoded name is an instance of the CANsub service, i.e. ends with `._cansub._tcp.local`.
 *
 * @param name Decoded name.
 * @param length Length of the name without the trailing dot.
 * @return True if the name is a CANsub instance.
 */
static bool is_instance_name(char const *name, size_t length);

/**
 * Check whether a character is a hex digit, like cansub_ascii_isxdigit() in the core, which the glue cannot call.
 *
 * @param c Character.
 * @return True for '0'-'9', 'a'-'f' and 'A'-'F'.
 */
static bool is_hex_digit(char c);

/**
 * Find an instance by name, or add it if there is space.
 *
 * @param ctx Scan context.
 * @param name Instance name.
 * @param length Length of the name without the trailing dot.
 * @return The instance, NULL if it is new and there is no space or the name is too long.
 */
static scan_instance *instance_get(scan_context *ctx, char const *name, size_t length);

/**
 * Find an address by host, or add it if there is space.
 *
 * @param ctx Scan context.
 * @param host Host name.
 * @param length Length of the host without the trailing dot.
 * @return The address, NULL if it is new and there is no space or the host is too long.
 */
static scan_address *address_get(scan_context *ctx, char const *host, size_t length);

/**
 * Store the `api` and `channels` entries of a TXT record in an instance.
 *
 * @param instance Instance to fill in.
 * @param data Packet.
 * @param size Size of the packet.
 * @param offset Offset of the record data.
 * @param length Length of the record data.
 */
static void parse_txt(scan_instance *instance, void const *data, size_t size, size_t offset, size_t length);

/**
 * Handle one record of a received mDNS packet, see mdns_record_callback_fn. Collects PTR, SRV, TXT and A records into
 * the scan context.
 *
 * @return Always 0, so mdns_query_recv() parses the remaining records of the packet.
 */
static int on_record(
    int sock,
    struct sockaddr const *from,
    size_t addrlen,
    mdns_entry_type_t entry,
    uint16_t query_id,
    uint16_t rtype,
    uint16_t rclass,
    uint32_t ttl,
    void const *data,
    size_t size,
    size_t name_offset,
    size_t name_length_wire,
    size_t record_offset,
    size_t record_length,
    void *user_data);

/**
 * Send the query on every passed socket.
 *
 * @param sockets Sockets.
 * @param count Number of sockets.
 * @param buffer Buffer for the packet, 32-bit aligned.
 * @param buffer_size Size of the buffer.
 * @return True if the query was sent on at least one socket.
 */
static bool send_queries(int const *sockets, size_t count, void *buffer, size_t buffer_size);

/**
 * Copy the instances with an SRV record into the devices array.
 *
 * @param ctx Scan context.
 * @param devices Devices array. Can be NULL if capacity is 0.
 * @param capacity Number of entries in devices.
 * @return Number of devices found, also those beyond capacity.
 */
static size_t report(scan_context const *ctx, cansub_socket_glue_device *devices, size_t capacity);

/***********************************************************************************************************************
 * Public function definitions.
 **********************************************************************************************************************/

cansub_result cansub_socket_glue_scan(
    cansub_socket_glue_device *devices,
    size_t capacity,
    uint32_t timeout_ms,
    volatile sig_atomic_t const *stop)
{
    cansub_result result = CANSUB_RESULT_ERROR;
    bool net_started = false;
    int sockets[SCAN_MAX_SOCKETS];
    size_t sockets_count = 0;
    scan_context ctx;
    uint32_t packet[SCAN_PACKET_SIZE / sizeof(uint32_t)];

    memset(&ctx, 0, sizeof(ctx));

    do
    {
        if (devices == NULL && capacity != 0)
        {
            result = CANSUB_RESULT_INVALID_ARG;
            break;
        }

        if (glue_net_init() != GLUE_IO_OK)
        {
            break;
        }
        net_started = true;

        /* A multicast query only leaves through the interface of its socket, so open one socket per interface.
         * Each is bound to an ephemeral port, so the devices answer by unicast. */
        struct sockaddr_in interfaces[SCAN_MAX_SOCKETS];
        size_t const interfaces_count = glue_net_ipv4_interfaces(interfaces, SCAN_MAX_SOCKETS);

        for (size_t i = 0; i < interfaces_count; ++i)
        {
            int const fd = mdns_socket_open_ipv4(&interfaces[i]);
            if (fd >= 0)
            {
                sockets[sockets_count++] = fd;
            }
        }

        if (sockets_count == 0)
        {
            result = CANSUB_RESULT_NOT_FOUND;
            break;
        }

        if (!send_queries(sockets, sockets_count, packet, sizeof(packet)))
        {
            break;
        }

        /* Collect answers until the deadline, in slices, so the stop flag is checked regularly. The query is repeated
         * once at half the time, as a query or its answer can get lost. */
        uint64_t const deadline = glue_deadline_in(timeout_ms);
        uint64_t const repeat_at = glue_deadline_in(timeout_ms / 2);
        bool repeated = false;
        bool wait_ok = true;

        for (uint32_t left_ms = glue_ms_left(deadline); wait_ok && left_ms > 0; left_ms = glue_ms_left(deadline))
        {
            if (stop != NULL && *stop != 0)
            {
                break;
            }

            if (!repeated && glue_now() >= repeat_at)
            {
                /* The first query went out, so a repeat that fails does not fail the scan. */
                (void)send_queries(sockets, sockets_count, packet, sizeof(packet));
                repeated = true;
            }

            int const slice_ms = (left_ms < SCAN_SLICE_MS) ? (int)left_ms : SCAN_SLICE_MS;

            glue_socket wait_sockets[SCAN_MAX_SOCKETS];
            for (size_t i = 0; i < sockets_count; ++i)
            {
                wait_sockets[i] = (glue_socket)sockets[i];
            }

            uint32_t readable = 0;
            if (glue_wait_readable(wait_sockets, sockets_count, slice_ms, &readable) != GLUE_IO_OK)
            {
                wait_ok = false;
                break;
            }

            for (size_t i = 0; i < sockets_count; ++i)
            {
                if ((readable & (UINT32_C(1) << i)) != 0)
                {
                    /* Query ID 0 accepts every answer, see send_queries(). */
                    (void)mdns_query_recv(sockets[i], packet, sizeof(packet), on_record, &ctx, 0);
                }
            }
        }

        if (!wait_ok)
        {
            break;
        }

        result = (cansub_result)report(&ctx, devices, capacity);
    } while (0);

    for (size_t i = 0; i < sockets_count; ++i)
    {
        mdns_socket_close(sockets[i]);
        sockets[i] = -1;
    }
    sockets_count = 0;

    if (net_started)
    {
        glue_net_deinit();
        net_started = false;
    }

    return result;
}

/***********************************************************************************************************************
 * Private function definitions.
 **********************************************************************************************************************/

static size_t name_length(mdns_string_t name)
{
    size_t length = name.length;

    if (length > 0 && name.str[length - 1] == '.')
    {
        --length;
    }

    return length;
}

static bool name_equal(char const *stored, char const *name, size_t length)
{
    bool result = true;

    assert(stored != NULL);
    assert(name != NULL || length == 0);

    for (size_t i = 0; result && i < length; ++i)
    {
        char a = stored[i];
        char b = name[i];

        /* The stored name ends here, so the decoded one is longer. */
        if (a == '\0')
        {
            result = false;
            break;
        }

        if (a >= 'A' && a <= 'Z')
        {
            a = (char)(a - 'A' + 'a');
        }
        if (b >= 'A' && b <= 'Z')
        {
            b = (char)(b - 'A' + 'a');
        }

        result = (a == b);
    }

    /* The stored name must end where the decoded one does. */
    return result && stored[length] == '\0';
}

static bool is_instance_name(char const *name, size_t length)
{
    static char const suffix[] = "." SCAN_SERVICE;
    size_t const suffix_length = sizeof(suffix) - 1;
    bool result = false;

    /* At least one character before the suffix, which is compared ignoring case. */
    if (name != NULL && length > suffix_length)
    {
        result = name_equal(suffix, name + length - suffix_length, suffix_length);
    }

    return result;
}

static bool is_hex_digit(char c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

static scan_instance *instance_get(scan_context *ctx, char const *name, size_t length)
{
    scan_instance *result = NULL;

    assert(ctx != NULL);

    for (size_t i = 0; result == NULL && i < ctx->instances_count; ++i)
    {
        if (name_equal(ctx->instances[i].name, name, length))
        {
            result = &ctx->instances[i];
        }
    }

    if (result == NULL && length < SCAN_NAME_SIZE && ctx->instances_count < SCAN_MAX_INSTANCES)
    {
        result = &ctx->instances[ctx->instances_count++];
        memcpy(result->name, name, length);
        result->name[length] = '\0';
    }

    return result;
}

static scan_address *address_get(scan_context *ctx, char const *host, size_t length)
{
    scan_address *result = NULL;

    assert(ctx != NULL);

    for (size_t i = 0; result == NULL && i < ctx->addresses_count; ++i)
    {
        if (name_equal(ctx->addresses[i].host, host, length))
        {
            result = &ctx->addresses[i];
        }
    }

    if (result == NULL && length < SCAN_NAME_SIZE && ctx->addresses_count < SCAN_MAX_INSTANCES)
    {
        result = &ctx->addresses[ctx->addresses_count++];
        memcpy(result->host, host, length);
        result->host[length] = '\0';
    }

    return result;
}

static void parse_txt(scan_instance *instance, void const *data, size_t size, size_t offset, size_t length)
{
    mdns_record_txt_t entries[SCAN_MAX_TXT];

    assert(instance != NULL);

    size_t const count = mdns_record_parse_txt(data, size, offset, length, entries, SCAN_MAX_TXT);

    for (size_t i = 0; i < count; ++i)
    {
        mdns_string_t const key = entries[i].key;
        mdns_string_t const value = entries[i].value;

        if (key.length == sizeof("api") - 1 && memcmp(key.str, "api", key.length) == 0 && value.str != NULL)
        {
            /* Unsupported versions are reported too, the caller decides. The version is written whenever it parses. */
            uint32_t version = 0;
            (void)cansub_api_version_check(value.str, value.length, &version);
            instance->api_version = version;
        }
        else if (key.length == sizeof("channels") - 1 && memcmp(key.str, "channels", key.length) == 0)
        {
            uint32_t channels = 0;
            bool valid = (value.str != NULL && value.length > 0 && value.length <= 2);

            for (size_t c = 0; valid && c < value.length; ++c)
            {
                valid = (value.str[c] >= '0' && value.str[c] <= '9');
                channels = channels * 10u + (uint32_t)(value.str[c] - '0');
            }

            instance->channels = valid ? channels : 0;
        }
    }
}

static int on_record(
    int sock,
    struct sockaddr const *from,
    size_t addrlen,
    mdns_entry_type_t entry,
    uint16_t query_id,
    uint16_t rtype,
    uint16_t rclass,
    uint32_t ttl,
    void const *data,
    size_t size,
    size_t name_offset,
    size_t name_length_wire,
    size_t record_offset,
    size_t record_length,
    void *user_data)
{
    scan_context *const ctx = user_data;
    char owner_buffer[SCAN_NAME_SIZE];
    char target_buffer[SCAN_NAME_SIZE];

    (void)sock;
    (void)from;
    (void)addrlen;
    (void)query_id;
    (void)rclass;
    (void)name_length_wire;

    assert(ctx != NULL);

    do
    {
        /* Only answers and their additional records. A TTL of 0 announces that a record goes away. */
        if ((entry != MDNS_ENTRYTYPE_ANSWER && entry != MDNS_ENTRYTYPE_ADDITIONAL) || ttl == 0)
        {
            break;
        }

        size_t offset = name_offset;
        mdns_string_t const owner = mdns_string_extract(data, size, &offset, owner_buffer, sizeof(owner_buffer));
        size_t const owner_length = name_length(owner);

        if (rtype == MDNS_RECORDTYPE_PTR)
        {
            /* The answer to the query: The owner is the service, the target an instance of it. */
            if (!name_equal(SCAN_SERVICE, owner.str, owner_length))
            {
                break;
            }

            mdns_string_t const target = mdns_record_parse_ptr(
                data,
                size,
                record_offset,
                record_length,
                target_buffer,
                sizeof(target_buffer));
            size_t const target_length = name_length(target);

            if (is_instance_name(target.str, target_length))
            {
                (void)instance_get(ctx, target.str, target_length);
            }
        }
        else if (rtype == MDNS_RECORDTYPE_SRV)
        {
            if (!is_instance_name(owner.str, owner_length))
            {
                break;
            }

            scan_instance *const instance = instance_get(ctx, owner.str, owner_length);
            if (instance == NULL)
            {
                break;
            }

            mdns_record_srv_t const srv = mdns_record_parse_srv(
                data,
                size,
                record_offset,
                record_length,
                target_buffer,
                sizeof(target_buffer));
            size_t const host_length = name_length(srv.name);

            if (host_length == 0 || host_length >= sizeof(instance->host))
            {
                break;
            }

            memcpy(instance->host, srv.name.str, host_length);
            instance->host[host_length] = '\0';
            instance->port = srv.port;
        }
        else if (rtype == MDNS_RECORDTYPE_TXT)
        {
            if (!is_instance_name(owner.str, owner_length))
            {
                break;
            }

            scan_instance *const instance = instance_get(ctx, owner.str, owner_length);
            if (instance == NULL)
            {
                break;
            }

            parse_txt(instance, data, size, record_offset, record_length);
        }
        else if (rtype == MDNS_RECORDTYPE_A)
        {
            scan_address *const address = address_get(ctx, owner.str, owner_length);
            if (address == NULL)
            {
                break;
            }

            struct sockaddr_in parsed;
            if (mdns_record_parse_a(data, size, record_offset, record_length, &parsed) != NULL)
            {
                address->ipv4 = parsed.sin_addr.s_addr;
            }
        }
    } while (0);

    /* Never stop the parsing: Other records of the packet, e.g. the A record after an NSEC record, are still needed. */
    return 0;
}

static bool send_queries(int const *sockets, size_t count, void *buffer, size_t buffer_size)
{
    static char const name[] = SCAN_SERVICE ".";
    size_t sent = 0;

    assert(sockets != NULL);

    /* An interface that fails, e.g. as it just went down, does not stop the scan. Query ID 0, as RFC 6762 asks for
     * multicast queries. */
    for (size_t i = 0; i < count; ++i)
    {
        if (mdns_query_send(sockets[i], MDNS_RECORDTYPE_PTR, name, sizeof(name) - 1, buffer, buffer_size, 0) >= 0)
        {
            ++sent;
        }
    }

    return sent > 0;
}

static size_t report(scan_context const *ctx, cansub_socket_glue_device *devices, size_t capacity)
{
    size_t found = 0;

    assert(ctx != NULL);
    assert(devices != NULL || capacity == 0);

    for (size_t i = 0; i < ctx->instances_count; ++i)
    {
        scan_instance const *const instance = &ctx->instances[i];
        size_t const host_length = strlen(instance->host);

        /* Without an SRV record there is no host to connect to. Hosts that do not fit the device are left out. */
        if (host_length == 0 || host_length >= sizeof(devices[0].host))
        {
            continue;
        }

        if (found < capacity)
        {
            cansub_socket_glue_device *const device = &devices[found];
            memset(device, 0, sizeof(*device));

            memcpy(device->host, instance->host, host_length + 1);
            device->port = instance->port;
            device->api_version = instance->api_version;
            device->channels = instance->channels;

            for (size_t a = 0; a < ctx->addresses_count; ++a)
            {
                /* DNS names are compared ignoring case, as when the records were collected. */
                if (name_equal(ctx->addresses[a].host, instance->host, host_length) && ctx->addresses[a].ipv4 != 0)
                {
                    /* The address is in network byte order, so the first byte in memory is the first octet. */
                    uint8_t const *const octets = (uint8_t const *)&ctx->addresses[a].ipv4;
                    (void)snprintf(
                        device->address,
                        sizeof(device->address),
                        "%u.%u.%u.%u",
                        (unsigned)octets[0],
                        (unsigned)octets[1],
                        (unsigned)octets[2],
                        (unsigned)octets[3]);
                    break;
                }
            }

            /* The hostname is `<device ID>-usb.local` or `<device ID>-eth.local`, with an 8 hex digit device ID. */
            bool has_id = (host_length > SCAN_DEVICE_ID_LENGTH && instance->host[SCAN_DEVICE_ID_LENGTH] == '-');
            for (size_t c = 0; has_id && c < SCAN_DEVICE_ID_LENGTH; ++c)
            {
                has_id = is_hex_digit(instance->host[c]);
            }
            if (has_id)
            {
                memcpy(device->device_id, instance->host, SCAN_DEVICE_ID_LENGTH);
                device->device_id[SCAN_DEVICE_ID_LENGTH] = '\0';
            }
        }

        ++found;
    }

    return found;
}
