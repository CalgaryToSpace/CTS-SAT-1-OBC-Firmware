// This is a blob (executable) that packs the files in a folder into a single uncompressed .zip file.
//
// Motivation: Downlinking many small files (e.g., 10-50 KB camera .jpg files) takes one bulk downlink
// command per file. With a .zip, it's one file, and the zip's built-in CRC32 of each file shows which
// ones were damaged by missing packets (`unzip -t file.zip`).
//
// Args Format: <folder_path>;<output_zip_path>[;kwarg1=val;kwarg2=val]
// - folder_path: Folder to read.
// - output_zip_path: Must not exist yet, and must not be inside folder_path (when recursive=true, that
//   includes its subfolders).
// Supported kwargs:
// - suffix_filter: Only include files with names ending in this (case-sensitive). Default: all files.
// - recursive (default "false"): "true" includes the files in subfolders, up to 3 levels below folder_path.
//   "false" ignores subfolders.
//
// Response Format (JSON):
// {"action":"zip_folder_v1","folder":"<path>","zip":"<path>","files_added":N,"files_failed":N,
//  "folders_skipped":N,"zip_size":N,"hit_time_limit":false,"last_file":"<name>","duration_ms":N}
// - files_failed: Matching files left out of the zip because they couldn't be opened or read.
// - folders_skipped: Subfolders left out because they're nested too deeply, or couldn't be opened. Always 0
//   if not recursive.
// - hit_time_limit: true if it stopped early (MAX_RUN_TIME_MS). The .zip is still valid, but only has
//   the files up to and including last_file.
//
// If anything was left out (files_failed, folders_skipped, or hit_time_limit), the .zip ends with a
// "_PARTIAL_ZIP.txt" file (not counted in files_added), which lists what was skipped, and why. Files which don't
// match suffix_filter, and subfolders when not recursive, don't count as skipped.
//
// Every .zip starts with a "_zip_info.json" file (not counted in files_added), describing how it was made:
// {"blob":"zip_folder_v1","epoch_ms":N,"utc":"2026-11-17T023451Z","sync_src":"G","folder":"<path>",
//  "suffix_filter":".jpg","recursive":false}
// - epoch_ms and utc: The time when the blob started. Only as accurate as the OBC's clock.
// - sync_src: How the OBC's clock was last synchronized (e.g., "G" for GNSS, "T" for telecommand). "N" means it
//   hasn't been since the last reboot, so the time is wrong.
// - suffix_filter: Empty if there's no filter.
//
// Usage Example:
// After uplinking the blob as "blobs/zip_folder_v1.blob", run:
// CTS1+exec_blob_from_fs(blobs/zip_folder_v1.blob,0,camera/2026-11;camera/2026-11.zip;suffix_filter=.jpg)!
// CTS1+exec_blob_from_fs(blobs/zip_folder_v1.blob,0,camera;camera.zip;suffix_filter=.jpg;recursive=true)!
//
// Operational Notes:
// 1. Run the patch_lfs_drivers blob first (once per boot). Without it, a slow flash erase can make this fail.
// 2. To split up a folder which hits a limit (time, number of files, or the 1 MB bulk downlink limit), use longer
//    suffix filters (e.g., "0.jpg", then "1.jpg", etc.), with a different output path each time.
// 3. The .zip needs as much free space as the original files, which aren't deleted.
// 4. If the OBC resets while running, an incomplete .zip may be left behind. Delete it before retrying.
// 5. On the ground: `unzip -t` lists the damaged files. If the end of the .zip is missing, try `zip -FF`. Zip
//    timestamps have no timezone, and these are UTC, so extract with `TZ=UTC unzip`.
//
// Implementation Details:
// 1. Everything is written sequentially. Each file is read twice: once for the CRC32 (which goes before
//    the data in a .zip), and once to copy it.
// 2. The zip's index (the "central directory") goes at the end of the .zip. While running, it's stored in a
//    linked list on the FreeRTOS heap (~56 bytes per file, for 21-char names). If it would use over
//    MAX_INDEX_HEAP_BYTES (~560 files), the blob fails with ADD_FILE_FAILED and lfs_err=-12.
// 3. On error, the incomplete .zip is deleted.
// 4. The filenames in the .zip are relative to folder_path.
// 5. LittleFS has no file timestamps. For .jpg files from the camera_capture blobs (v2+), the capture time in
//    the EXIF metadata is used instead (UTC, rounded down to 2 seconds). All other files are 1980-01-01.
// 6. The time limit is checked between files, and during a file's first read, but not while copying it. The
//    watchdog is petted throughout.
// 7. The list of skipped files and folders is limited to SKIP_LOG_SIZE. If it's incomplete, the file says so (the
//    counts are always right).
// 8. Paths and the suffix filter aren't escaped in the JSON, so a '"' or '\' in them makes it invalid.


#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#include "../lfs.h"
#include "timekeeping/timekeeping.h"
#include "transforms/arrays.h"

#define LFS_MAX_PATH_LENGTH 200
#define BLOB_NAME "zip_folder_v1"
#define INFO_FILE_NAME "_zip_info.json" // Always added to the zip.
#define PARTIAL_MARKER_NAME "_PARTIAL_ZIP.txt" // Added to the zip if anything was left out.

static const char ARG_DELIM = ';';
static const char KWARG_DELIM = '=';

#define MAX_FOLDER_DEPTH 4 // Including the top folder.
#define KWARG_BUFFER_SIZE 48
#define PATH_BUFFER_SIZE (LFS_MAX_PATH_LENGTH + 1 + LFS_NAME_MAX + 1)

#define MAX_RUN_TIME_MS 50000 // Limits how long the telecommand executor is blocked.
#define WATCHDOG_PET_INTERVAL_MS 2000
#define READ_BUFFER_SIZE 512

// Leaves most of the 128 KiB FreeRTOS heap for everything else (e.g., LittleFS needs 2 KiB per open file).
#define MAX_INDEX_HEAP_BYTES 32768
#define HEAP_OVERHEAD_PER_MALLOC 16 // Upper bound: 8-byte block header, and rounding up to 8 bytes.

// Zip format constants. See: https://pkware.cachefly.net/webdocs/casestudies/APPNOTE.TXT
#define ZIP_LOCAL_HEADER_SIGNATURE 0x04034b50u
#define ZIP_INDEX_ENTRY_SIGNATURE 0x02014b50u
#define ZIP_END_RECORD_SIGNATURE 0x06054b50u
#define ZIP_LOCAL_HEADER_SIZE 30
#define ZIP_INDEX_ENTRY_SIZE 46
#define ZIP_END_RECORD_SIZE 22
#define ZIP_VERSION_NEEDED 10 // v1.0: Uncompressed files.
#define ZIP_DATETIME_1980_01_01 0x00210000u // The earliest valid date. Used for files with no known timestamp.

#define SKIP_LOG_SIZE 2048 // Allocated on the heap when the first file or folder is skipped.

typedef enum {
    BLOB_ERR_OPEN_FOLDER_FAILED = 20,
    BLOB_ERR_OPEN_OUTPUT_FOLDER_FAILED = 21,
    BLOB_ERR_OUTPUT_INSIDE_FOLDER = 22,
    BLOB_ERR_OPEN_ZIP_FAILED = 23, // lfs_err=-17 means it already exists.
    BLOB_ERR_WRITE_INFO_FAILED = 24,
    BLOB_ERR_READ_FOLDER_FAILED = 25,
    BLOB_ERR_ADD_FILE_FAILED = 26, // Failed part way through adding a file. lfs_err=-12 means out of memory.
    BLOB_ERR_WRITE_INDEX_FAILED = 27,
    BLOB_ERR_CLOSE_ZIP_FAILED = 28,
    BLOB_ERR_NO_FILES = 29, // No files matched, or none were readable.
    BLOB_ERR_INVALID_ARGS = 135,
    BLOB_ERR_INVALID_KWARG = 136,
} BLOB_zip_folder_error_enum_t;

// Resolved against the firmware ELF (CTS-SAT-1_FW_rc3.elf) at link time, like the functions in the included headers.
extern lfs_t LFS_filesystem;
extern volatile uint32_t STM32_watchdog_uptime_last_pet_ms;
extern void STM32_pet_watchdog();
extern uint32_t lfs_crc(uint32_t crc, const void *buffer, size_t size);

extern int snprintf(char *buf, size_t size, const char *fmt, ...);
extern size_t strlen(const char *s);
extern int strcmp(const char *a, const char *b);
extern void *pvPortMalloc(size_t size);
extern void vPortFree(void *ptr);
extern void *memcpy(void *dest, const void *src, size_t n);

/// @brief A file in the zip. Allocated on the FreeRTOS heap.
typedef struct index_entry {
    struct index_entry *next;
    uint32_t local_header_offset; // Position of the file's local header in the zip.
    uint32_t datetime; // In zip format (date in the upper 16 bits, time in the lower).
    uint32_t crc32;
    uint32_t size;
    char name[]; // Null-terminated.
} index_entry_t;

typedef struct {
    lfs_file_t zip_file;
    index_entry_t *first_entry; // Linked list, in the same order as the zip.
    index_entry_t *last_entry;
    uint32_t index_heap_bytes; // Heap space used by the linked list.
    uint32_t start_uptime_ms;
    uint32_t zip_size; // Bytes written to the zip so far.
    uint16_t files_added;
    uint16_t files_failed;
    uint16_t folders_skipped;
    bool hit_time_limit;
    char *skip_log; // One line of text per skipped file or folder. NULL until something is skipped.
    uint16_t skip_log_len;
    bool is_skip_log_incomplete; // True if anything didn't fit in it.
    char last_file[PATH_BUFFER_SIZE];
    uint32_t file_datetime; // Of the file being added, in zip format.

    // The folders being read: the top folder, then the subfolder of it being read, etc.
    lfs_dir_t open_folders[MAX_FOLDER_DEPTH];
    uint16_t open_folder_path_lens[MAX_FOLDER_DEPTH]; // Length of each one's path, within `path`.
    uint8_t open_folder_count;
    char path[PATH_BUFFER_SIZE]; // Path of the file or folder being read.
} zip_state_t;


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
    if (i < src_len && src[i] == ARG_DELIM) {
        i++;
    }

    // Return index just past the token
    return i;
}

static bool ends_with(const char *str, const char *suffix) {
    const size_t str_len = strlen(str);
    const size_t suffix_len = strlen(suffix);
    return (suffix_len <= str_len) && (strcmp(&str[str_len - suffix_len], suffix) == 0);
}

static void pet_watchdog_if_due(void) {
    if (TIME_uptime_ms_from_tim6 - STM32_watchdog_uptime_last_pet_ms >= WATCHDOG_PET_INTERVAL_MS) {
        STM32_pet_watchdog();
    }
}

static bool is_past_time_limit(const zip_state_t *z) {
    return TIME_uptime_ms_from_tim6 - z->start_uptime_ms >= MAX_RUN_TIME_MS;
}

/// @brief Append a little-endian integer to a buffer.
/// @return Pointer to just past the integer.
static uint8_t *put_le(uint8_t *dest, uint32_t value, uint8_t byte_count) {
    for (uint8_t i = 0; i < byte_count; i++) {
        *dest++ = (uint8_t)(value >> (8 * i));
    }
    return dest;
}

/// @brief Append the fields which are the same in a file's local header and its index entry.
static uint8_t *put_common_fields(uint8_t *dest, const index_entry_t *entry) {
    dest = put_le(dest, ZIP_VERSION_NEEDED, 2);
    dest = put_le(dest, 0, 2); // Flags.
    dest = put_le(dest, 0, 2); // Compression method: none.
    dest = put_le(dest, entry->datetime, 4);
    dest = put_le(dest, entry->crc32, 4);
    dest = put_le(dest, entry->size, 4); // Compressed size.
    dest = put_le(dest, entry->size, 4); // Uncompressed size.
    dest = put_le(dest, strlen(entry->name), 2);
    return put_le(dest, 0, 2); // Extra field length.
}

/// @brief Append data to the zip.
/// @return 0 on success, negative LFS error code on error.
static int32_t write_bytes(zip_state_t *z, const void *data, uint32_t len) {
    pet_watchdog_if_due();
    const int32_t written = lfs_file_write(&LFS_filesystem, &z->zip_file, data, len);
    if (written < 0) {
        return written;
    }
    if ((uint32_t)written != len) {
        return LFS_ERR_IO;
    }
    z->zip_size += len;
    return 0;
}

/// @brief Get the timestamp from a .jpg file's EXIF metadata, in zip format.
/// @param data The start of the file.
/// @return The timestamp, or ZIP_DATETIME_1980_01_01 if there isn't a valid one (or if it's before 1980).
static uint32_t get_exif_datetime(const uint8_t *data, uint32_t len) {
    // shortcut: finds the first "YYYY:MM:DD HH:MM:SS\0" in the first READ_BUFFER_SIZE bytes, instead of parsing
    // the EXIF tags. The camera_capture blobs put it in the first ~240. Parse the tags to support other .jpg files.
    static const char FORMAT[] = "0000:00:00 00:00:00"; // Each '0' is any digit.

    if (len < 4 || data[0] != 0xFF || data[1] != 0xD8 || data[2] != 0xFF || data[3] != 0xE1) {
        return ZIP_DATETIME_1980_01_01; // Not a .jpg which starts with EXIF.
    }

    for (uint32_t start = 4; start + sizeof(FORMAT) <= len; start++) {
        uint32_t fields[6] = {0}; // Year, month, day, hour, minute, second.
        uint8_t field = 0;
        uint8_t i = 0;
        for (; i < sizeof(FORMAT); i++) { // Includes the null terminator.
            const uint8_t c = data[start + i];
            if (FORMAT[i] == '0') {
                if (c < '0' || c > '9') {
                    break;
                }
                fields[field] = fields[field] * 10 + (c - '0');
            }
            else {
                if (c != FORMAT[i]) {
                    break;
                }
                field++;
            }
        }
        if (i < sizeof(FORMAT)) { // No match here.
            continue;
        }

        if (
            fields[0] < 1980 || fields[0] > 2107 || fields[1] < 1 || fields[1] > 12
            || fields[2] < 1 || fields[2] > 31 || fields[3] > 23 || fields[4] > 59 || fields[5] > 59
        ) {
            return ZIP_DATETIME_1980_01_01;
        }
        return ((fields[0] - 1980) << 25) | (fields[1] << 21) | (fields[2] << 16)
            | (fields[3] << 11) | (fields[4] << 5) | (fields[5] / 2);
    }
    return ZIP_DATETIME_1980_01_01;
}

/// @brief Read from the current position to the end of a file, computing its size and CRC32, and
///     optionally copying it into the zip.
/// @param copy_to_zip If false, sets `z->file_datetime`, and stops early at the time limit (setting `z->hit_time_limit`).
/// @return 0 on success, negative LFS error code on error.
static int32_t read_to_end(
    zip_state_t *z, lfs_file_t *file, bool copy_to_zip,
    uint32_t *size_out, uint32_t *crc32_out
) {
    uint8_t buffer[READ_BUFFER_SIZE];
    uint32_t crc = 0xffffffff;
    *size_out = 0;
    if (!copy_to_zip) { // In case the file is empty.
        z->file_datetime = ZIP_DATETIME_1980_01_01;
    }

    while (1) {
        pet_watchdog_if_due();
        if (!copy_to_zip && is_past_time_limit(z)) {
            z->hit_time_limit = true;
            return 0;
        }

        const int32_t bytes_read = lfs_file_read(&LFS_filesystem, file, buffer, sizeof(buffer));
        if (bytes_read < 0) {
            return bytes_read;
        }
        if (bytes_read == 0) {
            break;
        }

        if (!copy_to_zip && *size_out == 0) {
            z->file_datetime = get_exif_datetime(buffer, bytes_read);
        }
        crc = lfs_crc(crc, buffer, bytes_read); // Same polynomial as zip, but without the final inversion.
        *size_out += bytes_read;

        if (copy_to_zip) {
            const int32_t err = write_bytes(z, buffer, bytes_read);
            if (err < 0) {
                return err;
            }
        }
    }
    *crc32_out = ~crc;
    return 0;
}

/// @brief Start a new file in the zip: add it to the index, and write its local header and name into the zip.
///     The file's data must be written right after it.
/// @return 0 on success, negative LFS error code on error (the zip is then unusable).
static int32_t start_entry(zip_state_t *z, const char *name, uint32_t size, uint32_t crc32) {
    const uint32_t name_len = strlen(name);
    const uint32_t alloc_size = sizeof(index_entry_t) + name_len + 1;

    z->index_heap_bytes += alloc_size + HEAP_OVERHEAD_PER_MALLOC;
    if (z->index_heap_bytes > MAX_INDEX_HEAP_BYTES) {
        return LFS_ERR_NOMEM;
    }
    index_entry_t *entry = pvPortMalloc(alloc_size); // Freed by free_heap_data().
    if (entry == NULL) {
        return LFS_ERR_NOMEM;
    }
    entry->next = NULL;
    entry->local_header_offset = z->zip_size;
    entry->datetime = z->file_datetime;
    entry->crc32 = crc32;
    entry->size = size;
    memcpy(entry->name, name, name_len + 1);

    if (z->last_entry == NULL) {
        z->first_entry = entry;
    }
    else {
        z->last_entry->next = entry;
    }
    z->last_entry = entry;

    uint8_t header[ZIP_LOCAL_HEADER_SIZE];
    uint8_t *p = put_le(header, ZIP_LOCAL_HEADER_SIGNATURE, 4);
    put_common_fields(p, entry);
    const int32_t err = write_bytes(z, header, sizeof(header));
    if (err < 0) {
        return err;
    }
    return write_bytes(z, name, name_len);
}

/// @brief Free everything that's on the heap.
static void free_heap_data(zip_state_t *z) {
    while (z->first_entry != NULL) {
        index_entry_t *next = z->first_entry->next;
        vPortFree(z->first_entry);
        z->first_entry = next;
    }
    z->last_entry = NULL;

    if (z->skip_log != NULL) {
        vPortFree(z->skip_log);
        z->skip_log = NULL;
    }
}

/// @brief Count the file or folder at `z->path` as skipped, and add it to the skip log.
/// @param lfs_err The LFS error code, or 0 if it wasn't skipped because of an LFS error.
static void skip_current_path(zip_state_t *z, bool is_folder, const char *reason, int32_t lfs_err) {
    if (is_folder) {
        z->folders_skipped++;
    }
    else {
        z->files_failed++;
    }

    if (z->skip_log == NULL) {
        z->skip_log = pvPortMalloc(SKIP_LOG_SIZE); // Freed by free_heap_data().
        if (z->skip_log == NULL) {
            z->is_skip_log_incomplete = true;
            return;
        }
        z->skip_log_len = 0;
    }

    const uint32_t space = SKIP_LOG_SIZE - z->skip_log_len;
    const uint32_t line_len = snprintf(
        &z->skip_log[z->skip_log_len], space, "Skipped %s %s: %s (lfs_err=%ld)\n",
        is_folder ? "folder" : "file", &z->path[z->open_folder_path_lens[0] + 1], reason, (long)lfs_err
    );
    if (line_len >= space) {
        z->skip_log[z->skip_log_len] = '\0'; // Remove the cut-off line.
        z->is_skip_log_incomplete = true;
        return;
    }
    z->skip_log_len += line_len;
}

/// @brief Write an open file into the zip (local header, name, data), and add it to the index.
/// @return 0 on success, negative LFS error code on error (the zip is then unusable).
static int32_t write_zip_entry(
    zip_state_t *z, lfs_file_t *file, const char *name, uint32_t size, uint32_t crc32
) {
    int32_t err;

    if ((err = start_entry(z, name, size, crc32)) < 0) {
        return err;
    }

    if ((err = lfs_file_seek(&LFS_filesystem, file, 0, LFS_SEEK_SET)) < 0) {
        return err;
    }
    uint32_t copied_size, copied_crc32;
    if ((err = read_to_end(z, file, true, &copied_size, &copied_crc32)) < 0) {
        return err;
    }
    if (copied_size != size || copied_crc32 != crc32) { // The two reads didn't match.
        return LFS_ERR_CORRUPT;
    }
    return 0;
}

/// @brief Add a small text file to the zip. Its contents are the string in `z->path`, then `more_text`.
/// @details `z->path` is used to save stack space, so this can't be called while reading the folders.
/// @return 0 on success, negative LFS error code on error (the zip is then unusable).
static int32_t write_text_entry(zip_state_t *z, const char *name, const char *more_text) {
    const uint32_t len = strlen(z->path);
    const uint32_t more_len = strlen(more_text);
    const uint32_t crc32 = ~lfs_crc(lfs_crc(0xffffffff, z->path, len), more_text, more_len);
    int32_t err;

    z->file_datetime = ZIP_DATETIME_1980_01_01;
    if ((err = start_entry(z, name, len + more_len, crc32)) < 0) {
        return err;
    }
    if ((err = write_bytes(z, z->path, len)) < 0) {
        return err;
    }
    return write_bytes(z, more_text, more_len);
}

/// @brief Add the JSON file which describes how the zip was made.
/// @return 0 on success, negative LFS error code on error (the zip is then unusable).
static int32_t write_info_file(zip_state_t *z, const char *folder_path, const char *suffix, bool recursive) {
    const uint64_t epoch_ms = TIME_convert_uptime_to_unix_epoch_time_ms(z->start_uptime_ms);
    char epoch_ms_str[21];
    GEN_uint64_to_str(epoch_ms, epoch_ms_str); // The firmware's snprintf doesn't support 64-bit integers.
    char utc_str[24];
    TIME_format_utc_datetime_str_no_ms(utc_str, sizeof(utc_str), epoch_ms);

    // Always fits: up to ~160 chars, plus the folder path (max 199) and suffix (max 32).
    snprintf(
        z->path, sizeof(z->path),
        "{\"blob\":\"%s\",\"epoch_ms\":%s,\"utc\":\"%s\",\"sync_src\":\"%c\",\"folder\":\"%s\","
        "\"suffix_filter\":\"%s\",\"recursive\":%s}\n",
        BLOB_NAME, epoch_ms_str, utc_str,
        TIME_sync_source_enum_to_letter_char(TIME_last_synchronization_source),
        folder_path, suffix, recursive ? "true" : "false"
    );
    return write_text_entry(z, INFO_FILE_NAME, "");
}

/// @brief Add the text file which says that the zip is partial, and what was left out.
/// @return 0 on success, negative LFS error code on error (the zip is then unusable).
static int32_t write_partial_marker(zip_state_t *z) {
    // These always fit in `z->path`.
    const uint32_t len = snprintf(
        z->path, sizeof(z->path), "Partial zip: %u files added, %u files skipped, %u folders skipped.%s\n",
        z->files_added, z->files_failed, z->folders_skipped,
        z->is_skip_log_incomplete ? " Not all are listed." : ""
    );
    if (z->hit_time_limit) {
        snprintf(
            &z->path[len], sizeof(z->path) - len, "Hit the %u ms time limit. Last file added: %.250s\n",
            MAX_RUN_TIME_MS, z->last_file
        );
    }
    return write_text_entry(z, PARTIAL_MARKER_NAME, (z->skip_log == NULL) ? "" : z->skip_log);
}

/// @brief Add a file to the zip. If it can't be read, it's counted in `files_failed`, and left out.
/// @return 0 on success (including if it was left out), negative LFS error code if the zip is now unusable.
/// @details The file's path is `z->path`.
static int32_t add_file(zip_state_t *z) {
    const char *name = &z->path[z->open_folder_path_lens[0] + 1]; // Relative to the top folder.

    lfs_file_t file;
    int32_t err = lfs_file_open(&LFS_filesystem, &file, z->path, LFS_O_RDONLY);
    if (err < 0) {
        skip_current_path(z, false, "can't open", err);
        return 0;
    }

    uint32_t size, crc32;
    err = read_to_end(z, &file, false, &size, &crc32);
    if (err < 0) {
        skip_current_path(z, false, "can't read", err);
        err = 0; // Nothing was written, so the zip is still fine.
    }
    else if (!z->hit_time_limit) {
        err = write_zip_entry(z, &file, name, size, crc32);
        if (err == 0) {
            z->files_added++;
            memcpy(z->last_file, name, strlen(name) + 1);
        }
    }
    lfs_file_close(&LFS_filesystem, &file);
    return err;
}

/// @brief Append the partial marker (if anything was left out), the index, and the end record to the zip.
/// @return 0 on success, negative LFS error code on error.
static int32_t finish_zip(zip_state_t *z) {
    int32_t err;
    if (z->hit_time_limit || z->files_failed > 0 || z->folders_skipped > 0) {
        if ((err = write_partial_marker(z)) < 0) {
            return err;
        }
    }

    const uint32_t index_offset = z->zip_size;
    uint16_t entry_count = 0;
    for (const index_entry_t *entry = z->first_entry; entry != NULL; entry = entry->next) {
        uint8_t header[ZIP_INDEX_ENTRY_SIZE];
        uint8_t *p = put_le(header, ZIP_INDEX_ENTRY_SIGNATURE, 4);
        p = put_le(p, ZIP_VERSION_NEEDED, 2); // Version made by.
        p = put_common_fields(p, entry);
        p = put_le(p, 0, 2); // Comment length.
        p = put_le(p, 0, 2); // Disk number.
        p = put_le(p, 0, 2); // Internal attributes.
        p = put_le(p, 0, 4); // External attributes.
        put_le(p, entry->local_header_offset, 4);
        if ((err = write_bytes(z, header, sizeof(header))) < 0) {
            return err;
        }
        if ((err = write_bytes(z, entry->name, strlen(entry->name))) < 0) {
            return err;
        }
        entry_count++;
    }
    const uint32_t index_size = z->zip_size - index_offset;

    uint8_t record[ZIP_END_RECORD_SIZE];
    uint8_t *p = put_le(record, ZIP_END_RECORD_SIGNATURE, 4);
    p = put_le(p, 0, 4); // Disk numbers.
    p = put_le(p, entry_count, 2); // Entries on this disk.
    p = put_le(p, entry_count, 2); // Entries in total.
    p = put_le(p, index_size, 4);
    p = put_le(p, index_offset, 4);
    put_le(p, 0, 2); // Comment length.
    return write_bytes(z, record, sizeof(record));
}

/// @brief Start reading the subfolder at `z->path`. If it can't be read, it's counted in `folders_skipped`.
static void enter_subfolder(zip_state_t *z) {
    if (z->open_folder_count == MAX_FOLDER_DEPTH) {
        skip_current_path(z, true, "nested too deeply", 0);
        return;
    }
    const int32_t err = lfs_dir_open(&LFS_filesystem, &z->open_folders[z->open_folder_count], z->path);
    if (err < 0) {
        skip_current_path(z, true, "can't open", err);
        return;
    }
    z->open_folder_path_lens[z->open_folder_count] = strlen(z->path);
    z->open_folder_count++;
}

static void close_last_folder(zip_state_t *z) {
    z->open_folder_count--;
    lfs_dir_close(&LFS_filesystem, &z->open_folders[z->open_folder_count]);
}

/// @brief Write the whole zip: the info file, every matching file, and the index. The top folder must already be open.
/// @param[out] lfs_err_out Set to the LFS error code, if there is one.
/// @return 0 on success, or a BLOB_zip_folder_error_enum_t value.
static uint8_t fill_zip(
    zip_state_t *z, const char *folder_path, const char *suffix, bool recursive, int32_t *lfs_err_out
) {
    *lfs_err_out = write_info_file(z, folder_path, suffix, recursive);
    if (*lfs_err_out < 0) {
        return BLOB_ERR_WRITE_INFO_FAILED;
    }
    memcpy(z->path, folder_path, z->open_folder_path_lens[0] + 1);

    struct lfs_info info;
    while (z->open_folder_count > 0 && !z->hit_time_limit) {
        pet_watchdog_if_due();
        *lfs_err_out = lfs_dir_read(&LFS_filesystem, &z->open_folders[z->open_folder_count - 1], &info);
        if (*lfs_err_out < 0) {
            return BLOB_ERR_READ_FOLDER_FAILED;
        }
        if (*lfs_err_out == 0) { // No more files. Go back to the parent folder.
            close_last_folder(z);
            continue;
        }

        const bool is_folder = (info.type == LFS_TYPE_DIR);
        if (is_folder) {
            if (!recursive || strcmp(info.name, ".") == 0 || strcmp(info.name, "..") == 0) {
                continue;
            }
        }
        else if (!ends_with(info.name, suffix)) {
            continue;
        }

        const uint16_t folder_path_len = z->open_folder_path_lens[z->open_folder_count - 1];
        const uint32_t space = sizeof(z->path) - folder_path_len;
        if ((uint32_t)snprintf(&z->path[folder_path_len], space, "/%s", info.name) >= space) {
            skip_current_path(z, is_folder, "path too long", 0);
            continue;
        }

        if (is_folder) {
            enter_subfolder(z);
            continue;
        }
        *lfs_err_out = add_file(z);
        if (*lfs_err_out < 0) {
            return BLOB_ERR_ADD_FILE_FAILED;
        }
    }
    if (z->files_added == 0) {
        return BLOB_ERR_NO_FILES;
    }

    *lfs_err_out = finish_zip(z);
    return (*lfs_err_out < 0) ? BLOB_ERR_WRITE_INDEX_FAILED : 0;
}

/// @brief Check if a path is inside an open folder.
/// @details Compares the location in flash, so it works however the paths are written (e.g., "a", "/a/", "./a").
/// @param include_subfolders If false, only checks if it's directly inside the folder.
/// @return 1 if it is, 0 if not, negative LFS error code if one of the path's parent folders can't be opened.
static int32_t is_inside(const char *path, const lfs_dir_t *folder, bool include_subfolders) {
    char parent[LFS_MAX_PATH_LENGTH];
    uint16_t parent_len = strlen(path);
    memcpy(parent, path, parent_len + 1);

    do {
        // Go up one level, keeping the trailing '/'.
        if (parent_len > 0) {
            parent_len--;
        }
        while (parent_len > 0 && parent[parent_len - 1] != '/') {
            parent_len--;
        }
        parent[parent_len] = '\0';

        lfs_dir_t parent_dir;
        const int32_t err = lfs_dir_open(&LFS_filesystem, &parent_dir, (parent_len == 0) ? "/" : parent);
        if (err < 0) {
            return err;
        }
        const bool is_same = (parent_dir.head[0] == folder->head[0]) && (parent_dir.head[1] == folder->head[1]);
        lfs_dir_close(&LFS_filesystem, &parent_dir);
        if (is_same) {
            return 1;
        }
    } while (include_subfolders && parent_len > 0);
    return 0;
}

/// @brief Main operation in this blob: open everything, make the zip, and clean up.
/// @return 0 on success, or a BLOB_zip_folder_error_enum_t value.
static uint8_t zip_folder(
    zip_state_t *z, const char *folder_path, const char *zip_path, const char *suffix, bool recursive,
    int32_t *lfs_err_out
) {
    if ((*lfs_err_out = lfs_dir_open(&LFS_filesystem, &z->open_folders[0], folder_path)) < 0) {
        return BLOB_ERR_OPEN_FOLDER_FAILED;
    }
    z->open_folder_count = 1;
    z->open_folder_path_lens[0] = strlen(folder_path);

    uint8_t result = 0;
    const int32_t inside_result = is_inside(zip_path, &z->open_folders[0], recursive);
    if (inside_result < 0) {
        *lfs_err_out = inside_result;
        result = BLOB_ERR_OPEN_OUTPUT_FOLDER_FAILED;
    }
    else if (inside_result) {
        result = BLOB_ERR_OUTPUT_INSIDE_FOLDER;
    }
    // LFS_O_EXCL: Never overwrite an existing file.
    else if ((*lfs_err_out = lfs_file_open(
        &LFS_filesystem, &z->zip_file, zip_path, LFS_O_WRONLY | LFS_O_CREAT | LFS_O_EXCL
    )) < 0) {
        result = BLOB_ERR_OPEN_ZIP_FAILED;
        if (*lfs_err_out == LFS_ERR_NOMEM) {
            // LittleFS creates the file before it runs out of memory. This can't be a file which already existed,
            // because that's checked first (LFS_ERR_EXIST).
            lfs_remove(&LFS_filesystem, zip_path);
        }
    }
    if (result != 0) {
        close_last_folder(z);
        return result;
    }

    result = fill_zip(z, folder_path, suffix, recursive, lfs_err_out);
    free_heap_data(z);
    while (z->open_folder_count > 0) { // Any left open by an error or the time limit.
        close_last_folder(z);
    }

    pet_watchdog_if_due();
    const int32_t close_err = lfs_file_close(&LFS_filesystem, &z->zip_file);
    if (result == 0 && close_err < 0) {
        *lfs_err_out = close_err;
        result = BLOB_ERR_CLOSE_ZIP_FAILED;
    }
    if (result != 0) {
        lfs_remove(&LFS_filesystem, zip_path);
    }
    return result;
}

static const char *get_error_name(uint8_t error) {
    // Not a lookup table, because arrays of pointers don't work in blobs (no relocations).
    if (error == BLOB_ERR_OPEN_FOLDER_FAILED) {
        return "OPEN_FOLDER_FAILED";
    }
    if (error == BLOB_ERR_OPEN_OUTPUT_FOLDER_FAILED) {
        return "OPEN_OUTPUT_FOLDER_FAILED";
    }
    if (error == BLOB_ERR_OUTPUT_INSIDE_FOLDER) {
        return "OUTPUT_INSIDE_FOLDER";
    }
    if (error == BLOB_ERR_OPEN_ZIP_FAILED) {
        return "OPEN_ZIP_FAILED";
    }
    if (error == BLOB_ERR_READ_FOLDER_FAILED) {
        return "READ_FOLDER_FAILED";
    }
    if (error == BLOB_ERR_ADD_FILE_FAILED) {
        return "ADD_FILE_FAILED";
    }
    if (error == BLOB_ERR_WRITE_INDEX_FAILED) {
        return "WRITE_INDEX_FAILED";
    }
    if (error == BLOB_ERR_CLOSE_ZIP_FAILED) {
        return "CLOSE_ZIP_FAILED";
    }
    if (error == BLOB_ERR_NO_FILES) {
        return "NO_FILES";
    }
    if (error == BLOB_ERR_WRITE_INFO_FAILED) {
        return "WRITE_INFO_FAILED";
    }
    if (error == BLOB_ERR_INVALID_KWARG) {
        return "INVALID_KWARG";
    }
    return "INVALID_ARGS";
}

/// @brief Parse the kwargs, from `pos` to the end of the args.
/// @param[out] suffix Set to the suffix, or an empty string by default. Must be the same size as `kwarg_token`.
/// @return true on success, false if any kwarg is unknown or invalid.
static bool parse_kwargs(
    const char *args_str, uint16_t pos, uint16_t args_str_len,
    char suffix[KWARG_BUFFER_SIZE], bool *recursive
) {
    suffix[0] = '\0';
    *recursive = false;

    while (pos < args_str_len) {
        char kwarg_token[KWARG_BUFFER_SIZE];
        pos = parse_token(args_str, pos, args_str_len, kwarg_token, sizeof(kwarg_token));
        const uint16_t token_len = strlen(kwarg_token);
        if (token_len == 0) { // Tolerate empty tokens (e.g., trailing ';').
            continue;
        }
        if (token_len == sizeof(kwarg_token) - 1) { // Too long (may be cut off).
            return false;
        }

        uint16_t key_len = 0;
        while (key_len < token_len && kwarg_token[key_len] != KWARG_DELIM) {
            key_len++;
        }
        if (key_len + 1 >= token_len) { // No '=', or no value.
            return false;
        }
        kwarg_token[key_len] = '\0';
        const char *value = &kwarg_token[key_len + 1];

        if (strcmp(kwarg_token, "suffix_filter") == 0) {
            memcpy(suffix, value, strlen(value) + 1);
        }
        else if (strcmp(kwarg_token, "recursive") == 0) {
            *recursive = (strcmp(value, "true") == 0);
            if (!*recursive && strcmp(value, "false") != 0) {
                return false;
            }
        }
        else {
            return false;
        }
    }
    return true;
}


__attribute__((used, section(".text.entry")))
uint8_t blob_main(
    const char *args_str,
    char *response_buf, unsigned short response_buf_len
) {
    const uint16_t args_str_len = strlen(args_str);
    uint16_t pos = 0;

    char arg0_folder_path[LFS_MAX_PATH_LENGTH];
    char arg1_zip_path[LFS_MAX_PATH_LENGTH];
    char suffix[KWARG_BUFFER_SIZE];
    bool recursive;
    pos = parse_token(args_str, pos, args_str_len, arg0_folder_path, sizeof(arg0_folder_path));
    pos = parse_token(args_str, pos, args_str_len, arg1_zip_path, sizeof(arg1_zip_path));

    zip_state_t z;
    z.start_uptime_ms = TIME_uptime_ms_from_tim6;
    z.zip_size = 0;
    z.first_entry = NULL;
    z.last_entry = NULL;
    z.index_heap_bytes = 0;
    z.files_added = 0;
    z.files_failed = 0;
    z.folders_skipped = 0;
    z.open_folder_count = 0;
    z.hit_time_limit = false;
    z.skip_log = NULL;
    z.skip_log_len = 0;
    z.is_skip_log_incomplete = false;
    z.last_file[0] = '\0';

    int32_t lfs_err = 0;
    uint8_t result;
    if (arg0_folder_path[0] == '\0' || arg1_zip_path[0] == '\0') {
        result = BLOB_ERR_INVALID_ARGS;
    }
    // If a path was too long, the rest of it ends up here, and is rejected.
    else if (!parse_kwargs(args_str, pos, args_str_len, suffix, &recursive)) {
        result = BLOB_ERR_INVALID_KWARG;
    }
    else {
        result = zip_folder(&z, arg0_folder_path, arg1_zip_path, suffix, recursive, &lfs_err);
    }

    if (result != 0) {
        snprintf(
            response_buf, response_buf_len,
            "%s error: %s (lfs_err=%ld, files_added=%u, files_failed=%u, folders_skipped=%u, hit_time_limit=%s)",
            BLOB_NAME, get_error_name(result), (long)lfs_err,
            z.files_added, z.files_failed, z.folders_skipped, z.hit_time_limit ? "true" : "false"
        );
        return result;
    }

    snprintf(
        response_buf, response_buf_len,
        "{\"action\":\"%s\",\"folder\":\"%s\",\"zip\":\"%s\",\"files_added\":%u,\"files_failed\":%u,"
        "\"folders_skipped\":%u,\"zip_size\":%lu,\"hit_time_limit\":%s,\"last_file\":\"%s\",\"duration_ms\":%lu}",
        BLOB_NAME, arg0_folder_path, arg1_zip_path, z.files_added, z.files_failed, z.folders_skipped,
        (unsigned long)z.zip_size, z.hit_time_limit ? "true" : "false", z.last_file,
        (unsigned long)(TIME_uptime_ms_from_tim6 - z.start_uptime_ms)
    );
    return 0;
}
