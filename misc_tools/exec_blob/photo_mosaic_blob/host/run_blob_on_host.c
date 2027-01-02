// Runs the real photo_mosaic blob on a computer, with a local folder standing in for the satellite's
// filesystem. This tests the blob's logic, not the ARM build, its timing or its stack use.
//
// Build: cc -O2 -Wall -Wextra -c -I../../../../firmware/Core/Inc '-Dsection(x)=used' -Wno-incompatible-library-redeclaration
//            -o blob.o ../photo_mosaic_blob_main.c && cc -O2 -Wall -Wextra -o run_blob_on_host run_blob_on_host.c blob.o
// Usage: run_blob_on_host <root folder> <blob args>
// Environment, to try what can go wrong:
//   READ_MS=<n>     Each file read takes n ms (default: 1)
//   DISK_BYTES=<n>  Writing fails with "no space" after n bytes
//   REVERSE=1       List directories in reverse order
//   MALLOC_FAIL=1   The FreeRTOS heap is full

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "../../lfs.h"

extern uint8_t blob_main(const char *args_str, char *response_buf, unsigned short response_buf_len);

#define GUARD 64

lfs_t LFS_filesystem;
uint8_t LFS_is_lfs_mounted = 1;
volatile uint32_t TIME_uptime_ms_from_tim6 = 1000;
volatile uint32_t STM32_watchdog_uptime_last_pet_ms = 1000;

static const char *root;
static uint32_t read_ms = 1, longest_unpetted_ms = 0;
static long disk_bytes = -1;
static int open_files = 0;
static uint8_t *allocated = NULL; // The blob only makes one allocation at a time.
static size_t allocated_size = 0;
static struct { const void *key; FILE *f; } files[8];
static struct { const void *key; struct dirent **list; int count, at; } listing;

void *pvPortMalloc(size_t size) {
    if (getenv("MALLOC_FAIL")) {
        return NULL;
    }
    if (allocated != NULL) {
        printf("PROBLEM: allocated twice\n");
        exit(1);
    }
    // Old data in the memory, and a guard past its end.
    allocated = malloc(size + GUARD);
    allocated_size = size;
    memset(allocated, 0xA5, size + GUARD);
    return allocated;
}

void vPortFree(void *p) {
    if (p == NULL || p != allocated) {
        printf("PROBLEM: freed something that isn't allocated\n");
        exit(1);
    }
    for (size_t i = allocated_size; i < allocated_size + GUARD; i++) {
        if (allocated[i] != 0xA5) {
            printf("PROBLEM: wrote past the end of the allocation\n");
            exit(1);
        }
    }
    free(allocated);
    allocated = NULL;
}

void STM32_pet_watchdog(void) {
    const uint32_t gap = TIME_uptime_ms_from_tim6 - STM32_watchdog_uptime_last_pet_ms;
    if (gap > longest_unpetted_ms) {
        longest_unpetted_ms = gap;
    }
    if (gap < 200) {
        printf("PROBLEM: watchdog petted after %u ms\n", gap);
    }
    STM32_watchdog_uptime_last_pet_ms = TIME_uptime_ms_from_tim6;
}

/// @brief Put the root folder in front of a path on the satellite.
static void full_path(char *dst, size_t size, const char *path) {
    snprintf(dst, size, "%s/%s", root, path);
}

/// @brief Get the real file behind an open LFS file. Exits if it isn't open.
/// @return The file.
static FILE *find(const void *key) {
    for (int i = 0; i < 8; i++) {
        if (files[i].key == key) {
            return files[i].f;
        }
    }
    printf("PROBLEM: a file was used that isn't open\n");
    exit(1);
}

int lfs_file_open(lfs_t *lfs, lfs_file_t *file, const char *path, int flags) {
    (void)lfs;
    char p[1024];
    struct stat st;
    full_path(p, sizeof(p), path);
    const int exists = stat(p, &st) == 0;
    if ((flags & LFS_O_CREAT) && (flags & LFS_O_EXCL) && exists) {
        return LFS_ERR_EXIST;
    }
    FILE *f = fopen(p, (flags & LFS_O_CREAT) ? "wb" : "rb");
    if (f == NULL) {
        return LFS_ERR_NOENT;
    }
    for (int i = 0; i < 8; i++) {
        if (files[i].key == NULL) {
            files[i].key = file;
            files[i].f = f;
            open_files++;
            return 0;
        }
    }
    return LFS_ERR_NOMEM;
}

lfs_ssize_t lfs_file_read(lfs_t *lfs, lfs_file_t *file, void *buffer, lfs_size_t size) {
    (void)lfs;
    TIME_uptime_ms_from_tim6 += read_ms;
    return (lfs_ssize_t)fread(buffer, 1, size, find(file));
}

lfs_ssize_t lfs_file_write(lfs_t *lfs, lfs_file_t *file, const void *buffer, lfs_size_t size) {
    (void)lfs;
    if (disk_bytes >= 0 && (disk_bytes -= size) < 0) {
        return LFS_ERR_NOSPC;
    }
    return (lfs_ssize_t)fwrite(buffer, 1, size, find(file));
}

int lfs_file_close(lfs_t *lfs, lfs_file_t *file) {
    (void)lfs;
    fclose(find(file));
    for (int i = 0; i < 8; i++) {
        if (files[i].key == file) {
            files[i].key = NULL;
        }
    }
    open_files--;
    return 0;
}

int lfs_remove(lfs_t *lfs, const char *path) {
    (void)lfs;
    char p[1024];
    full_path(p, sizeof(p), path);
    return remove(p) == 0 ? 0 : LFS_ERR_NOENT;
}

/// @brief Compare names for scandir(), in reverse order.
/// @return Negative, 0 or positive, like strcmp().
static int reversed(const struct dirent **a, const struct dirent **b) {
    return strcmp((*b)->d_name, (*a)->d_name);
}

int lfs_dir_open(lfs_t *lfs, lfs_dir_t *dir, const char *path) {
    (void)lfs;
    char p[1024];
    full_path(p, sizeof(p), path);
    listing.count = scandir(p, &listing.list, NULL, getenv("REVERSE") ? reversed : alphasort);
    if (listing.count < 0) {
        return LFS_ERR_NOENT;
    }
    listing.key = dir;
    listing.at = 0;
    open_files++;
    return 0;
}

int lfs_dir_read(lfs_t *lfs, lfs_dir_t *dir, struct lfs_info *info) {
    (void)lfs;
    if (listing.key != dir || listing.at >= listing.count) {
        return 0;
    }
    const struct dirent *d = listing.list[listing.at++];
    memset(info, 0, sizeof(*info));
    info->type = (d->d_type == DT_DIR) ? LFS_TYPE_DIR : LFS_TYPE_REG;
    snprintf(info->name, sizeof(info->name), "%s", d->d_name);
    return 1;
}

int lfs_dir_close(lfs_t *lfs, lfs_dir_t *dir) {
    (void)lfs;
    if (listing.key == dir) {
        open_files--;
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc != 3) {
        fprintf(stderr, "usage: run_blob_on_host <root folder> <blob args>\n");
        return 2;
    }
    root = argv[1];
    if (getenv("READ_MS")) {
        read_ms = atoi(getenv("READ_MS"));
    }
    if (getenv("DISK_BYTES")) {
        disk_bytes = atol(getenv("DISK_BYTES"));
    }

    static char response[2048];
    const int code = blob_main(argv[2], response, sizeof(response));
    printf("code %d: %s\n", code, response);
    if (allocated != NULL) {
        printf("PROBLEM: memory wasn't freed\n");
    }
    if (open_files != 0) {
        printf("PROBLEM: %d files left open\n", open_files);
    }
    if (longest_unpetted_ms > 15000) {
        printf("PROBLEM: %u ms without petting the watchdog\n", longest_unpetted_ms);
    }
    return code;
}
