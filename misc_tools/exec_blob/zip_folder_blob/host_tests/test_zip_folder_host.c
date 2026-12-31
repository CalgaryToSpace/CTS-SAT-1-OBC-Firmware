// Host-side harness for test_zip_folder.py: runs the blob on a RAM-backed copy of the firmware's LittleFS.
//
// Usage: <program> <blob_args> <ms_per_flash_read> <successful_writes_before_failure, or -1>
//     <successful_mallocs_before_failure, or -1> < files > zip
// Input: Repeated "<path> <size>\n<data>". A size of -1 makes a folder.
// Prints "<return code> <response>", then the paths left in LFS, to stderr. Writes /out.zip, if any, to stdout.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "littlefs/lfs.h"
#include "timekeeping/timekeeping.h"
#include "transforms/arrays.h"

#define BLOCK_SIZE (2048 * 64) // Same geometry as the flash chip, but with fewer blocks.
#define BLOCK_COUNT 128

static uint8_t flash[BLOCK_COUNT][BLOCK_SIZE];
static uint8_t file_data[4 * 1024 * 1024];
static uint8_t read_buffer[2048], prog_buffer[2048], lookahead_buffer[16]; // Static, like in the firmware.
static uint32_t ms_per_read = 0;
static int writes_until_failure = -1;
static int mallocs_until_failure = -1;

// Symbols which come from the firmware on the real target.
lfs_t LFS_filesystem;
volatile uint32_t TIME_uptime_ms_from_tim6 = 12345;
volatile uint32_t STM32_watchdog_uptime_last_pet_ms = 12345;
uint32_t LFS_debug_malloc_total_count, LFS_debug_malloc_failed_count, LFS_debug_free_total_count;
void STM32_pet_watchdog() { STM32_watchdog_uptime_last_pet_ms = TIME_uptime_ms_from_tim6; }
TIME_sync_source_enum_t TIME_last_synchronization_source = TIME_SYNC_SOURCE_GNSS_UART;
char TIME_sync_source_enum_to_letter_char(TIME_sync_source_enum_t source) {
    return (source == TIME_SYNC_SOURCE_GNSS_UART) ? 'G' : '?';
}
uint64_t TIME_convert_uptime_to_unix_epoch_time_ms(uint32_t uptime_ms) { return 1794882879000 + uptime_ms; }
void TIME_format_utc_datetime_str_no_ms(char *dest_str, size_t dest_str_size, uint64_t timestamp_ms) {
    const time_t seconds = timestamp_ms / 1000;
    strftime(dest_str, dest_str_size, "%Y-%m-%dT%H%M%SZ", gmtime(&seconds));
}
void GEN_uint64_to_str(uint64_t value, char *buffer) { sprintf(buffer, "%llu", (unsigned long long)value); }
void *pvPortMalloc(size_t size) {
    if (mallocs_until_failure == 0) {
        mallocs_until_failure = -1; // Fail only once.
        return NULL;
    }
    if (mallocs_until_failure > 0) {
        mallocs_until_failure--;
    }
    return malloc(size);
}
void vPortFree(void *ptr) { free(ptr); }

uint8_t blob_main(const char *args_str, char *response_buf, unsigned short response_buf_len);

static void check(int result) {
    if (result < 0) {
        fprintf(stderr, "harness error: %d\n", result);
        exit(99);
    }
}

static int flash_read(const struct lfs_config *c, lfs_block_t block, lfs_off_t off, void *buf, lfs_size_t size) {
    (void)c;
    memcpy(buf, &flash[block][off], size);
    TIME_uptime_ms_from_tim6 += ms_per_read;
    if (TIME_uptime_ms_from_tim6 - STM32_watchdog_uptime_last_pet_ms > 15000) {
        check(-1000); // The watchdog would have reset the OBC.
    }
    return 0;
}
static int flash_prog(const struct lfs_config *c, lfs_block_t block, lfs_off_t off, const void *buf, lfs_size_t size) {
    (void)c;
    if (writes_until_failure == 0) {
        writes_until_failure = -1; // Fail only once.
        return LFS_ERR_IO;
    }
    if (writes_until_failure > 0) {
        writes_until_failure--;
    }
    memcpy(&flash[block][off], buf, size);
    return 0;
}
static int flash_erase(const struct lfs_config *c, lfs_block_t block) {
    (void)c;
    memset(flash[block], 0xff, BLOCK_SIZE);
    return 0;
}
static int flash_sync(const struct lfs_config *c) { (void)c; return 0; }

static void list_files(const char *folder) {
    lfs_dir_t dir;
    struct lfs_info info;
    check(lfs_dir_open(&LFS_filesystem, &dir, folder));
    while (lfs_dir_read(&LFS_filesystem, &dir, &info) > 0) {
        if (info.name[0] != '.') {
            fprintf(stderr, "%s%s\n", folder, info.name);
        }
    }
    lfs_dir_close(&LFS_filesystem, &dir);
}

int main(int argc, char **argv) {
    if (argc != 5) {
        return 98;
    }
    const struct lfs_config cfg = {
        .read = flash_read, .prog = flash_prog, .erase = flash_erase, .sync = flash_sync,
        .read_size = 2048, .prog_size = 2048, .block_size = BLOCK_SIZE, .block_count = BLOCK_COUNT,
        .block_cycles = 500, .cache_size = 2048, .lookahead_size = 16, .metadata_max = 8192,
        .compact_thresh = -1,
        .read_buffer = read_buffer, .prog_buffer = prog_buffer, .lookahead_buffer = lookahead_buffer,
    };
    check(lfs_format(&LFS_filesystem, &cfg));
    check(lfs_mount(&LFS_filesystem, &cfg));

    char path[300];
    int size;
    lfs_file_t file;
    while (scanf("%299s %d", path, &size) == 2) {
        getchar(); // Newline.
        if (size < 0) {
            check(lfs_mkdir(&LFS_filesystem, path));
            continue;
        }
        if (fread(file_data, 1, size, stdin) != (size_t)size) {
            return 97;
        }
        check(lfs_file_open(&LFS_filesystem, &file, path, LFS_O_WRONLY | LFS_O_CREAT));
        check(lfs_file_write(&LFS_filesystem, &file, file_data, size));
        check(lfs_file_close(&LFS_filesystem, &file));
    }

    ms_per_read = atoi(argv[2]);
    writes_until_failure = atoi(argv[3]);
    mallocs_until_failure = atoi(argv[4]);
    char response[2048] = "";
    const int result = blob_main(argv[1], response, sizeof(response));
    ms_per_read = 0;
    writes_until_failure = -1;
    mallocs_until_failure = -1;
    if (LFS_filesystem.mlist != NULL) { // A file or folder was left open (a dangling pointer).
        check(-1001);
    }

    fprintf(stderr, "%d %s\n", result, response);
    list_files("/");

    if (lfs_file_open(&LFS_filesystem, &file, "/out.zip", LFS_O_RDONLY) == 0) {
        const int zip_size = lfs_file_read(&LFS_filesystem, &file, file_data, sizeof(file_data));
        check(zip_size);
        lfs_file_close(&LFS_filesystem, &file);
        fwrite(file_data, 1, zip_size, stdout);
    }
    return 0;
}
