// This is a blob (executable) that downlinks the stored extended beacons (from the beacon ring
// written by `extended_beacon_v6` or later) that match a filter.
//
// Motivation: The extended beacon blob only downlinks a random sample of its stored beacons.
// The beacons stored while the MPI was powered/active are the most valuable, so this companion
// blob scans the whole ring and downlinks every beacon that matches, in one telecommand.
//
// Args Format: <filters>  or  <filters>;kwarg1=val;kwarg2=val
// - filters: Filter name.
//   - MPI_POWERED: an MPI EPS channel (CH4 5V_MPI or CH12 12V_MPI) is on in eps_enabled_channels_bitfield.
//   - MPI_ACTIVE: mpi_rx_mode_enum is MPI_RX_MODE_SENSING_MODE.
//   - ALL: every stored beacon (use with the timestamp kwargs).
// Supported kwargs:
//  - start_unix_ms: Only beacons with unix_epoch_time_ms >= this. Default: no limit.
//  - end_unix_ms: Only beacons with unix_epoch_time_ms < this. Default: no limit.
//  - max_count: Stop after sending this many beacons. Default: 300.
// The run also stops after 50 seconds (MAX_RUN_TIME_MS), whichever comes first.
//
// Response Format (JSON):
// {"action":"get_stored_beacons_v1","scanned":N,"matched":N,"sent":N,"tx_failed":N,
//  "invalid":N,"files_read":N,"hit_max_count":0,"hit_time_limit":0}
// With hit_time_limit=1, the scan stopped early, so scanned/matched only cover part of the ring.
//
// Usage Example:
// After uplinking the blob as "blobs/get_stored_beacons_v1.blob", run:
// CTS1+exec_blob_from_fs(blobs/get_stored_beacons_v1.blob,0,MPI_POWERED)!
// CTS1+exec_blob_from_fs(blobs/get_stored_beacons_v1.blob,0,MPI_ACTIVE;start_unix_ms=1764900000000;max_count=500)!
//
// Notes:
// 1. Always use "0" as the second argument (i.e., always run with malloc).
// 2. Reads every file listed in `beacon_ring/` straight from LittleFS, read-only, as consecutive
//    198-byte records, in directory listing order (alphabetical: r0, r1, r10, ...; NOT
//    chronological). Records that don't look like a v6+ beacon are counted as invalid. Records the beacon blob
//    hasn't committed yet (in its open write file) aren't visible, so they're skipped.
// 3. Beacons are sent as stored, except the 'X' in end_message becomes 'S' (e.g., " S6\0"), same
//    as the beacon blob's history downlink.
// 4. Pacing: the AX100 TX queue holds ~20 packets. The first ~19 go back-to-back, then each send
//    waits for the queue to drain at `COMMS_bulk_downlink_delay_per_packet_ms` per packet (the
//    bulk downlink config var, default 208 ms).
// 5. Blocks the telecommand executor while running (other telecommands, including the extended
//    beacon's reschedules, wait), for at most 50 seconds (~230 beacons at 208 ms/packet).

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#include "../lfs.h"
#include "comms_drivers/comms_tx.h"
#include "eps_drivers/eps_types.h"
#include "mpi/mpi_types.h"

static const char ARG_DELIM = ';';
static const char KWARG_DELIM = '=';
static const char *BLOB_NAME = "get_stored_beacons_v1";

#define BEACON_RING_DIR "beacon_ring"
#define BEACON_RECORD_SIZE 198 // sizeof(COMMS_beacon_extended_packet_v5plus_t).
#define BEACON_END_MESSAGE_OFFSET 126 // offsetof(..., end_message); stable since v2.
#define DEFAULT_MAX_COUNT 300
#define MAX_RUN_TIME_MS 50000 // Limits how long the telecommand executor is blocked.
#define AX100_TX_QUEUE_DEPTH 20
// The STM32 IWDG must be petted at least every 16 s, and no more often than every 200 ms.
#define WATCHDOG_PET_INTERVAL_MS 2000

#define FILTER_MPI_POWERED (1u << 0)
#define FILTER_MPI_ACTIVE (1u << 1)
#define FILTER_ALL (1u << 2)

#pragma pack(push, 1)
// Start of COMMS_beacon_extended_packet_v5plus_t (extended_beacon_blob_main.c), up to the fields used here.
typedef struct {
    uint8_t packet_type;
    char satellite_name[4];
    uint8_t active_rf_switch_antenna;
    uint8_t active_rf_switch_control_mode;
    uint32_t uptime_ms;
    uint32_t duration_since_last_uplink_ms;
    uint64_t unix_epoch_time_ms;
    uint8_t last_time_sync_source_enum;
    uint8_t is_fs_mounted;
    uint16_t total_tcmd_queued_count;
    uint16_t pending_queued_tcmd_count;
    uint32_t total_beacon_count_since_boot;
    uint8_t eps_mode_enum;
    uint8_t eps_reset_cause_enum;
    uint32_t eps_uptime_sec;
    uint16_t eps_error_code;
    uint16_t eps_battery_voltage_mV;
    uint8_t eps_battery_percent;
    int16_t eps_battery_temperature_0_cC;
    int16_t eps_battery_temperature_1_cC;
    int32_t eps_total_fault_count;
    uint32_t eps_enabled_channels_bitfield; // Bit N = EPS channel N.
    int32_t eps_total_pcu_power_input_cW;
    int32_t eps_total_pcu_power_output_cW;
    int32_t eps_total_avg_pcu_power_input_cW;
    int32_t eps_total_avg_pcu_power_output_cW;
    int32_t obc_temperature_cC;
    uint8_t reboot_reason;
    uint8_t cts1_operation_state;
    uint8_t rbf_pin_state;
    uint8_t mpi_rx_mode_enum; // Enum: MPI_rx_mode_enum_t
} stored_beacon_head_t;
#pragma pack(pop)

// Guards against copying the layout above wrong (these offsets are from the beacon blob's struct).
_Static_assert(offsetof(stored_beacon_head_t, unix_epoch_time_ms) == 15, "beacon layout mismatch");
_Static_assert(offsetof(stored_beacon_head_t, eps_enabled_channels_bitfield) == 52, "beacon layout mismatch");
_Static_assert(offsetof(stored_beacon_head_t, mpi_rx_mode_enum) == 79, "beacon layout mismatch");

// Global variables defined in the firmware ELF (CTS-SAT-1_FW_rc3.elf).
extern lfs_t LFS_filesystem;
extern uint8_t LFS_is_lfs_mounted;
extern volatile uint32_t TIME_uptime_ms_from_tim6;
extern volatile uint32_t STM32_watchdog_uptime_last_pet_ms;
extern uint32_t COMMS_bulk_downlink_delay_per_packet_ms;

extern int snprintf(char *buf, unsigned int size, const char *fmt, ...);
extern int strlen(const char *s);
extern int memcmp(const void *a, const void *b, unsigned int n);
extern uint8_t AX100_downlink_bytes(uint8_t *data, uint16_t data_len);
extern void STM32_pet_watchdog(void);
extern void HAL_Delay(uint32_t Delay);


// MARK: Error Enum

// All named status/error codes returned by this blob's functions, including the values
// `blob_main()` itself returns to the telecommand executor (0 = success).
typedef enum {
    BLOB_ERR_OK = 0,
    BLOB_ERR_LFS_NOT_MOUNTED = 7, // Filesystem not mounted; nothing scanned.
    BLOB_ERR_NO_RING_FILES = 20, // None of the ring files could be opened (JSON stats still returned).
    BLOB_ERR_INVALID_FILTERS = 135, // Filters arg is missing, or has a name other than MPI_POWERED, MPI_ACTIVE, ALL.
    BLOB_ERR_INVALID_KWARG = 136, // A kwarg isn't key=positive_int.
    BLOB_ERR_UNKNOWN_KWARG = 137, // A kwarg key isn't start_unix_ms, end_unix_ms, or max_count.
} BLOB_get_stored_beacons_error_enum_t;

/// @brief Convert a BLOB_get_stored_beacons_error_enum_t into a short human-readable name, for use
///     in output strings.
/// @return Static string; never NULL. "UNKNOWN_ERROR" for values not in the enum.
static const char *get_stored_beacons_blob_error_to_str(BLOB_get_stored_beacons_error_enum_t err) {
    switch (err) {
        case BLOB_ERR_OK: return "OK";
        case BLOB_ERR_LFS_NOT_MOUNTED: return "LFS_NOT_MOUNTED";
        case BLOB_ERR_NO_RING_FILES: return "NO_RING_FILES";
        case BLOB_ERR_INVALID_FILTERS: return "INVALID_FILTERS";
        case BLOB_ERR_INVALID_KWARG: return "INVALID_KWARG";
        case BLOB_ERR_UNKNOWN_KWARG: return "UNKNOWN_KWARG";
    }
    return "UNKNOWN_ERROR";
}

/// @brief Fill the response with "<blob name> error: <error name>", plus " '<detail>'" if given.
/// @param detail The offending arg, or NULL.
/// @return `err`, for `return error_response(...)`.
static BLOB_get_stored_beacons_error_enum_t error_response(
    char *response_buf, uint16_t response_buf_len,
    BLOB_get_stored_beacons_error_enum_t err, const char *detail
) {
    snprintf(
        response_buf, response_buf_len, "%s error: %s%s%s%s",
        BLOB_NAME, get_stored_beacons_blob_error_to_str(err),
        (detail != NULL) ? " '" : "", (detail != NULL) ? detail : "", (detail != NULL) ? "'" : ""
    );
    return err;
}


static uint16_t parse_token(
    const char *src, uint16_t src_offset, uint16_t src_len,
    char *dst, uint16_t dst_size
) {
    uint16_t di = 0;
    uint16_t i  = src_offset;

    // Copy until next delimiter or end
    while (i < src_len && src[i] != ARG_DELIM && di < dst_size - 1) {
        dst[di++] = src[i++];
    }
    dst[di] = '\0';

    // Skip the delimiter itself
    if (i < src_len && src[i] == ARG_DELIM) i++;

    // Return index just past the token
    return i;
}

/// @brief Parse a string of decimal digits into an integer.
/// @param s String to parse. Decimal digits only (no sign, no "0x" prefix).
/// @param[out] ok Set to true if `s` is a valid non-empty decimal number.
/// @returns Parsed integer, or 0 if invalid.
static uint64_t parse_int(const char *s, bool *ok) {
    uint64_t result = 0;
    *ok = (s[0] != '\0');
    for (; *s != '\0'; s++) {
        if (*s < '0' || *s > '9') {
            *ok = false;
            return 0;
        }
        result = result * 10 + (*s - '0');
    }
    return result;
}

static bool str_equal(const char *a, const char *b) {
    while (*a != '\0' && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

/// @brief Parse a "key=value" token into a key and a positive integer value.
/// @param token The token. Modified in place (the '=' is replaced with a null terminator).
/// @param[out] key_out Set to point at the key within `token`.
/// @param[out] value_out Set to the parsed value.
/// @return true on success, false if there's no '=' or the value isn't a positive integer.
static bool parse_kwarg(char *token, const char **key_out, uint64_t *value_out) {
    uint16_t i = 0;
    while (token[i] != '\0' && token[i] != KWARG_DELIM) i++;
    if (token[i] != KWARG_DELIM) return false;

    token[i] = '\0';
    *key_out = token;

    bool ok;
    const uint64_t value = parse_int(&token[i + 1], &ok);
    if (!ok || value == 0) return false;
    *value_out = value;
    return true;
}

/// @brief Parse the comma-separated filter names into a FILTER_* bitmask. Modifies `s` in place.
/// @return The bitmask, or 0 if any name is unknown (or there are none).
static uint32_t parse_filters(char *s) {
    uint32_t mask = 0;
    while (*s != '\0') {
        char *name = s;
        // TODO(v2): Split on '|' instead of ','. The telecommand parser rejects extra commas in
        // exec_blob_from_fs args, so comma-chained filters can never reach this blob.
        while (*s != '\0' && *s != ',') s++;
        if (*s == ',') *s++ = '\0';

        if (str_equal(name, "MPI_POWERED")) mask |= FILTER_MPI_POWERED;
        else if (str_equal(name, "MPI_ACTIVE")) mask |= FILTER_MPI_ACTIVE;
        else if (str_equal(name, "ALL")) mask |= FILTER_ALL;
        else return 0;
    }
    return mask;
}

static bool beacon_matches_filters(const stored_beacon_head_t *b, uint32_t filters) {
    const uint32_t mpi_channels_mask = (1u << EPS_CHANNEL_5V_MPI) | (1u << EPS_CHANNEL_12V_MPI);
    return (
        ((filters & FILTER_ALL) != 0)
        || (((filters & FILTER_MPI_POWERED) != 0) && ((b->eps_enabled_channels_bitfield & mpi_channels_mask) != 0))
        || (((filters & FILTER_MPI_ACTIVE) != 0) && (b->mpi_rx_mode_enum == MPI_RX_MODE_SENSING_MODE))
    );
}

/// @brief Is this a live extended beacon stored by extended_beacon_v6 or later (end_message " X6\0", " X7\0", ...)?
static bool record_looks_valid(const uint8_t *record) {
    const stored_beacon_head_t *b = (const stored_beacon_head_t *)record;
    const char *end_message = (const char *)&record[BEACON_END_MESSAGE_OFFSET];
    return (
        (b->packet_type == COMMS_PACKET_TYPE_BEACON_EXTENDED_V5PLUS)
        && (memcmp(b->satellite_name, "CTS1", 4) == 0)
        && (end_message[0] == ' ') && (end_message[1] == 'X')
        && (end_message[2] >= '6') && (end_message[2] <= '9') && (end_message[3] == '\0')
    );
}

static void pet_watchdog_if_due(void) {
    if (TIME_uptime_ms_from_tim6 - STM32_watchdog_uptime_last_pet_ms >= WATCHDOG_PET_INTERVAL_MS) {
        STM32_pet_watchdog();
    }
}

/// @brief Wait until the modelled AX100 TX queue has room for one more packet, then account for it.
/// @param queue_empty_at_ms In/out: uptime at which the queue is predicted to be empty.
/// @details Leaky-bucket model: each packet takes COMMS_bulk_downlink_delay_per_packet_ms to drain.
///     Keeps at most (AX100_TX_QUEUE_DEPTH - 1) packets queued, for one packet of margin.
static void wait_for_ax100_queue_room(uint32_t *queue_empty_at_ms) {
    const uint32_t per_packet_ms = COMMS_bulk_downlink_delay_per_packet_ms;
    const int32_t max_backlog_ms = (int32_t)((AX100_TX_QUEUE_DEPTH - 2) * per_packet_ms);
    while (1) {
        const int32_t backlog_ms = (int32_t)(*queue_empty_at_ms - TIME_uptime_ms_from_tim6);
        if (backlog_ms <= 0) {
            *queue_empty_at_ms = TIME_uptime_ms_from_tim6;
            break;
        }
        if (backlog_ms <= max_backlog_ms) break;
        pet_watchdog_if_due();
        HAL_Delay((uint32_t)(backlog_ms - max_backlog_ms));
    }
    *queue_empty_at_ms += per_packet_ms;
}

typedef struct {
    uint32_t scanned;
    uint32_t matched;
    uint32_t sent;
    uint32_t tx_failed;
    uint32_t invalid;
    uint32_t files_read;
    bool hit_max_count;
    bool hit_time_limit;
} scan_stats_t;

/// @brief Scan every ring file, downlinking matching records until max_count are sent.
static void scan_and_downlink(
    uint32_t filters, uint64_t start_unix_ms, uint64_t end_unix_ms, uint32_t max_count,
    scan_stats_t *stats
) {
    const uint32_t start_uptime_ms = TIME_uptime_ms_from_tim6;
    uint32_t queue_empty_at_ms = start_uptime_ms;

    lfs_dir_t dir;
    if (lfs_dir_open(&LFS_filesystem, &dir, BEACON_RING_DIR) < 0) {
        return; // No ring yet (files_read stays 0).
    }

    // Every regular file in the dir is scanned as back-to-back records; validation skips
    // non-beacon contents (e.g., cursor.bin is shorter than one record, so it yields none).
    struct lfs_info info;
    while (!stats->hit_time_limit && (lfs_dir_read(&LFS_filesystem, &dir, &info) > 0)) {
        if (info.type != LFS_TYPE_REG) continue;

        char path[64];
        if (snprintf(path, sizeof(path), "%s/%s", BEACON_RING_DIR, info.name) >= (int)sizeof(path)) {
            continue; // Name too long to be a ring file.
        }

        lfs_file_t file;
        if (lfs_file_open(&LFS_filesystem, &file, path, LFS_O_RDONLY) < 0) {
            continue;
        }
        stats->files_read++;

        uint8_t record[BEACON_RECORD_SIZE];
        while (lfs_file_read(&LFS_filesystem, &file, record, BEACON_RECORD_SIZE) == BEACON_RECORD_SIZE) {
            pet_watchdog_if_due();
            if (TIME_uptime_ms_from_tim6 - start_uptime_ms >= MAX_RUN_TIME_MS) {
                stats->hit_time_limit = true;
                break;
            }
            stats->scanned++;

            if (!record_looks_valid(record)) {
                stats->invalid++;
                continue;
            }
            const stored_beacon_head_t *b = (const stored_beacon_head_t *)record;
            if (
                (b->unix_epoch_time_ms < start_unix_ms)
                || (b->unix_epoch_time_ms >= end_unix_ms)
                || !beacon_matches_filters(b, filters)
            ) {
                continue;
            }
            stats->matched++;

            if (stats->sent >= max_count) {
                stats->hit_max_count = true;
                continue; // Keep counting matches, so the ground knows how many remain.
            }

            record[BEACON_END_MESSAGE_OFFSET + 1] = 'S'; // Mark as stored (historical), like the beacon blob does.
            wait_for_ax100_queue_room(&queue_empty_at_ms);
            if (AX100_downlink_bytes(record, BEACON_RECORD_SIZE) == 0) {
                stats->sent++;
            }
            else {
                stats->tx_failed++;
            }
        }
        lfs_file_close(&LFS_filesystem, &file);
    }
    lfs_dir_close(&LFS_filesystem, &dir);
}


__attribute__((used, section(".text.entry")))
uint8_t blob_main(
    const char *args_str,
    char *response_buf, unsigned short response_buf_len
) {
    const uint16_t args_str_len = strlen(args_str);
    uint16_t pos = 0;

    char arg0_filters[64];
    pos = parse_token(args_str, pos, args_str_len, arg0_filters, sizeof(arg0_filters));

    const uint32_t filters = parse_filters(arg0_filters);
    if (filters == 0) {
        return error_response(response_buf, response_buf_len, BLOB_ERR_INVALID_FILTERS, NULL);
    }

    uint64_t start_unix_ms = 0;
    uint64_t end_unix_ms = UINT64_MAX;
    uint32_t max_count = DEFAULT_MAX_COUNT;

    // Parse kwargs.
    while (pos < args_str_len) {
        char kwarg_token[48];
        pos = parse_token(args_str, pos, args_str_len, kwarg_token, sizeof(kwarg_token));
        if (kwarg_token[0] == '\0') continue; // Tolerate empty tokens (e.g., trailing ';').

        const char *key;
        uint64_t value;
        if (!parse_kwarg(kwarg_token, &key, &value)) {
            return error_response(response_buf, response_buf_len, BLOB_ERR_INVALID_KWARG, kwarg_token);
        }

        if (str_equal(key, "start_unix_ms")) {
            start_unix_ms = value;
        }
        else if (str_equal(key, "end_unix_ms")) {
            end_unix_ms = value;
        }
        else if (str_equal(key, "max_count")) {
            max_count = (value > UINT32_MAX) ? UINT32_MAX : (uint32_t)value;
        }
        else {
            return error_response(response_buf, response_buf_len, BLOB_ERR_UNKNOWN_KWARG, key);
        }
    }

    if (!LFS_is_lfs_mounted) {
        return error_response(response_buf, response_buf_len, BLOB_ERR_LFS_NOT_MOUNTED, NULL);
    }

    scan_stats_t stats = {0};
    scan_and_downlink(filters, start_unix_ms, end_unix_ms, max_count, &stats);

    snprintf(
        response_buf, response_buf_len,
        "{\"action\":\"%s\",\"scanned\":%lu,\"matched\":%lu,\"sent\":%lu,\"tx_failed\":%lu,"
        "\"invalid\":%lu,\"files_read\":%lu,\"hit_max_count\":%d,\"hit_time_limit\":%d}",
        BLOB_NAME, stats.scanned, stats.matched, stats.sent, stats.tx_failed,
        stats.invalid, stats.files_read, stats.hit_max_count, stats.hit_time_limit
    );
    return (stats.files_read == 0) ? BLOB_ERR_NO_RING_FILES : BLOB_ERR_OK;
}
