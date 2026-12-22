// This is a blob (executable) that patches the LittleFS "erase" driver function, so that it waits for
// slow flash block erases to finish. The patch stays active after the blob returns, until a reboot.
//
// Motivation: The flight firmware's FLASH_wait_until_ready() polls the flash chip only 20 times, which
// can be shorter than a block erase (2 ms typical, 10 ms max). It then returns
// FLASH_ERR_DEVICE_BUSY_TIMEOUT (-6), and LittleFS fails the write, so data is lost. This affects
// everything that writes files (e.g., MPI data, logs, bulk uplink, and other blobs).
// See: https://github.com/CalgaryToSpace/CTS-SAT-1-OBC-Firmware/issues/697
//
// How it works:
// - LittleFS calls the driver through function pointers in `LFS_cfg`, which is in RAM. This blob copies
//   itself into a malloc'd buffer, then points `LFS_cfg.erase` at patched_erase() in that copy.
// - patched_erase() calls the firmware's own erase function. Only if that returns -6 does it do anything
//   else: it keeps polling until the chip is ready. The erase itself (e.g., the address) is unchanged.
//
// Args Format: <mode>
//  - INSTALL: Install the patch. Safe to re-run at any time:
//      - Already installed and intact: changes nothing (and allocates nothing).
//      - Installed, but damaged: installs a new copy elsewhere, leaking the memory of the old location.
//      - Another version of this blob is installed: may refuse (UNKNOWN_POINTER). UNINSTALL with that version first.
//  - STATUS: Read-only. Reports whether the patch is installed and intact, and its counters.
//  - UNINSTALL: Go back to the firmware's erase function, and free the patch's memory.
//
// Response Format (JSON):
// {"action":"patch_lfs_drivers_v1","mode":"INSTALL","result":"INSTALLED","before":"NOT_INSTALLED",
//  "after":"INSTALLED","erase_ptr":"0x20012345","image_bytes":N,
//  "stats":{"erases":N,"slow_erases":N,"failed_erases":N,"max_extra_wait_ms":N}}
//  - result: "INSTALLED", "ALREADY_INSTALLED", "REINSTALLED", "UNINSTALLED", "NOT_INSTALLED", "STATUS_ONLY",
//      or the error name (see BLOB_patch_lfs_drivers_error_enum_t) if the return code isn't 0.
//  - before/after: "NOT_INSTALLED", "INSTALLED", "INSTALLED_NOT_MATCHING" (damaged, or a similar version),
//      or "UNKNOWN_POINTER" (LFS_cfg.erase is neither the firmware's function nor this version of the patch).
//  - stats: Since the patch was installed. null if it's not installed. slow_erases counts the erases which
//      would have failed without the patch. max_extra_wait_ms is the longest wait after the firmware gave up.
//
// Return: 0 on success, else a BLOB_patch_lfs_drivers_error_enum_t value. STATUS returns 0 only if the
//  patch is installed and intact.
//
// Usage Example:
// After uplinking the blob as "blobs/patch_lfs_drivers_v1.blob", run (after every reboot):
// CTS1+exec_blob_from_fs(blobs/patch_lfs_drivers_v1.blob,0,INSTALL)!
//
// Notes:
// 1. A reboot removes the patch.
// 2. If the state is UNKNOWN_POINTER, INSTALL refuses to change anything. UNINSTALL still restores the
//    firmware's function, but can't free the memory.


#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#include "../lfs.h"
#include "littlefs/flash_driver.h"

static const char *BLOB_NAME = "patch_lfs_drivers_v1";

#define FLASH_CHIP_NUMBER 0 // Same as the firmware's LFS_get_chip_number().

// Triple the flash's max block erase time (10 ms).
#define ERASE_MAX_EXTRA_WAIT_MS 30
// Backstop, in case the uptime isn't advancing. Far more polls than fit in ERASE_MAX_EXTRA_WAIT_MS.
#define ERASE_MAX_EXTRA_POLLS 5000

#define PATCH_MAGIC 0x1F5E7A5Eu // Identifies a patch_state_t.

#define SRAM_START 0x20000000u
#define SRAM_END 0x200A0000u

// Resolved against the firmware ELF at link time.
extern struct lfs_config LFS_cfg;
extern volatile uint32_t TIME_uptime_ms_from_tim6;
extern int LFS_block_device_read(const struct lfs_config *c, lfs_block_t block, lfs_off_t off, void *buffer, lfs_size_t size);
extern int LFS_block_device_prog(const struct lfs_config *c, lfs_block_t block, lfs_off_t off, const void *buffer, lfs_size_t size);
extern int LFS_block_device_erase(const struct lfs_config *c, lfs_block_t block);
extern void *pvPortMalloc(size_t size);
extern void vPortFree(void *ptr);
extern int snprintf(char *buf, unsigned int size, const char *fmt, ...);
extern int strcmp(const char *a, const char *b);
extern int memcmp(const void *a, const void *b, size_t n);
extern void *memcpy(void *dst, const void *src, size_t n);

// "hidden" makes the compiler use PC-relative addresses for these. Otherwise, it'd read their link-time
// addresses (near 0) from the GOT, which are wrong at runtime.
__attribute__((visibility("hidden"))) extern const uint8_t blob_image_end[]; // From blob.ld.
__attribute__((visibility("hidden"))) uint8_t blob_main(
    const char *args_str, char *response_buf, unsigned short response_buf_len
);

typedef enum {
    BLOB_ERR_OK = 0,
    BLOB_ERR_NOT_INSTALLED = 1, // STATUS: The patch isn't installed.
    BLOB_ERR_INSTALLED_NOT_MATCHING = 2, // STATUS: The patch is damaged, or from a similar version of this blob.
    BLOB_ERR_UNKNOWN_POINTER = 3, // LFS_cfg.erase is neither the firmware's function nor this version of the patch. Nothing changed.
    BLOB_ERR_MALLOC_FAILED = 20, // Couldn't allocate the patch's memory (firmware's erase function is active).
    BLOB_ERR_COPY_VERIFY_FAILED = 21, // The malloc'd copy didn't match (firmware's erase function is active).
    BLOB_ERR_FIRMWARE_MISMATCH = 30, // LFS_cfg isn't as expected, so this isn't the firmware this blob is built for.
    BLOB_ERR_INVALID_MODE = 135, // The mode arg isn't one of INSTALL, STATUS, UNINSTALL.
} BLOB_patch_lfs_drivers_error_enum_t;

/// @brief Convert a BLOB_patch_lfs_drivers_error_enum_t into a short human-readable name.
/// @return Static string; never NULL. "UNKNOWN_ERROR" for values not in the enum.
static const char *patch_lfs_drivers_blob_error_to_str(BLOB_patch_lfs_drivers_error_enum_t err) {
    switch (err) {
        case BLOB_ERR_OK: return "OK";
        case BLOB_ERR_NOT_INSTALLED: return "NOT_INSTALLED";
        case BLOB_ERR_INSTALLED_NOT_MATCHING: return "INSTALLED_NOT_MATCHING";
        case BLOB_ERR_UNKNOWN_POINTER: return "UNKNOWN_POINTER";
        case BLOB_ERR_MALLOC_FAILED: return "MALLOC_FAILED";
        case BLOB_ERR_COPY_VERIFY_FAILED: return "COPY_VERIFY_FAILED";
        case BLOB_ERR_FIRMWARE_MISMATCH: return "FIRMWARE_MISMATCH";
        case BLOB_ERR_INVALID_MODE: return "INVALID_MODE";
    }
    return "UNKNOWN_ERROR";
}

/// @brief The malloc'd buffer: this struct, then a copy of the whole blob.
typedef struct {
    uint32_t magic; // PATCH_MAGIC.
    uint32_t self_address; // Address of this struct.
    uint32_t image_len;

    // Instrumentation fields for status reporting (via `stats_str` JSON when requested):
    uint32_t erase_count;
    uint32_t slow_erase_count;
    uint32_t failed_erase_count;
    uint32_t max_extra_wait_ms;

    uint32_t reserved; // Alignment.

    uint8_t image[];
} patch_state_t;

// pvPortMalloc() aligns to 8 bytes. The copied code needs the same alignment as the original.
_Static_assert(offsetof(patch_state_t, image) % 8 == 0, "image must stay 8-byte aligned");

typedef int (*erase_function_t)(const struct lfs_config *c, lfs_block_t block);

typedef enum {
    PATCH_STATUS_NOT_INSTALLED,
    PATCH_STATUS_INSTALLED,
    PATCH_STATUS_INSTALLED_NOT_MATCHING,
    PATCH_STATUS_UNKNOWN_POINTER,
} patch_status_t;

static const char *patch_status_to_str(patch_status_t status) {
    switch (status) {
        case PATCH_STATUS_NOT_INSTALLED: return "NOT_INSTALLED";
        case PATCH_STATUS_INSTALLED: return "INSTALLED";
        case PATCH_STATUS_INSTALLED_NOT_MATCHING: return "INSTALLED_NOT_MATCHING";
        case PATCH_STATUS_UNKNOWN_POINTER: return "UNKNOWN_POINTER";
    }
    return "UNKNOWN";
}


// ==================== The Patch (runs from the malloc'd copy) ====================

/// @brief Start of the image this code is running from (either the loaded blob, or the malloc'd copy).
static const uint8_t *get_running_image(void) {
    return (const uint8_t *)((uint32_t)blob_main & ~1u); // Without the Thumb bit.
}

/// @brief Wait for the erase that the firmware gave up on.
/// @note Does the same status register polling as the firmware's buggy `FLASH_wait_until_ready()`, except that it
///     gives up based on time (ERASE_MAX_EXTRA_WAIT_MS), not after only 20 polls. It runs after that function
///     has already timed out, and doesn't replace it.
static int wait_for_slow_erase(patch_state_t *state) {
    const uint32_t start_ms = TIME_uptime_ms_from_tim6;
    for (uint32_t polls = 0; polls < ERASE_MAX_EXTRA_POLLS; polls++) {
        // Read the time before the status, so there's always a poll after the full wait.
        const uint32_t waited_ms = TIME_uptime_ms_from_tim6 - start_ms;

        uint8_t status_register;
        const int err = FLASH_read_status_register(FLASH_CHIP_NUMBER, &status_register);
        if (err != 0) {
            return err;
        }

        if ((status_register & FLASH_OP_IN_PROGRESS_MASK) == 0) {
            if (waited_ms > state->max_extra_wait_ms) {
                state->max_extra_wait_ms = waited_ms;
            }
            return 0;
        }
        if (waited_ms > ERASE_MAX_EXTRA_WAIT_MS) {
            break;
        }
    }
    return FLASH_ERR_DEVICE_BUSY_TIMEOUT;
}

/// @brief Replacement for `LFS_cfg.erase`.
static int patched_erase(const struct lfs_config *c, lfs_block_t block) {
    patch_state_t *state = (patch_state_t *)(get_running_image() - offsetof(patch_state_t, image));

    state->erase_count++;
    int result = LFS_block_device_erase(c, block);
    if (result == FLASH_ERR_DEVICE_BUSY_TIMEOUT) {
        state->slow_erase_count++;
        result = wait_for_slow_erase(state);
    }
    if (result != 0) {
        state->failed_erase_count++;
    }
    return result;
}


// ==================== Install/Uninstall (runs from the loaded blob) ====================

static uint32_t get_image_len(void) {
    return (uint32_t)(blob_image_end - get_running_image());
}

/// @brief Offset of patched_erase() from the start of the image. Includes the Thumb bit.
static uint32_t get_erase_offset(void) {
    return (uint32_t)patched_erase - (uint32_t)get_running_image();
}

/// @brief Address of patched_erase() in the malloc'd copy.
static erase_function_t get_installed_erase(const patch_state_t *state) {
    return (erase_function_t)((uint32_t)state->image + get_erase_offset());
}

/// @brief Find the installed patch_state_t, which is at a fixed distance before the function that
///     LFS_cfg.erase points to.
/// @return NULL if LFS_cfg.erase isn't in a patch (or is in a version with a different get_erase_offset()).
static patch_state_t *find_installed_state(void) {
    const uint32_t address = (uint32_t)LFS_cfg.erase - get_erase_offset() - offsetof(patch_state_t, image);
    if (address < SRAM_START || address >= SRAM_END || (address % 8) != 0) {
        return NULL;
    }

    patch_state_t *state = (patch_state_t *)address;
    if (state->magic != PATCH_MAGIC || state->self_address != address) {
        return NULL;
    }
    return state;
}

static patch_status_t get_patch_status(const patch_state_t *state) {
    if (LFS_cfg.erase == LFS_block_device_erase) {
        return PATCH_STATUS_NOT_INSTALLED;
    }
    if (state == NULL) {
        return PATCH_STATUS_UNKNOWN_POINTER;
    }

    // The loaded blob was just read from the filesystem, so comparing to it also detects damage.
    const uint32_t image_len = get_image_len();
    const bool is_match = (state->image_len == image_len)
        && (LFS_cfg.erase == get_installed_erase(state))
        && (memcmp(state->image, get_running_image(), image_len) == 0);
    return is_match ? PATCH_STATUS_INSTALLED : PATCH_STATUS_INSTALLED_NOT_MATCHING;
}

/// @brief Install the patch in a new buffer.
/// @note If a damaged patch is installed, its buffer is intentionally leaked, so that nothing uses that memory
///     again (whatever damaged it could happen again).
/// @return BLOB_ERR_OK on success. On an error, the firmware's erase function is active.
static BLOB_patch_lfs_drivers_error_enum_t install_patch(void) {
    const uint32_t image_len = get_image_len();

    // Stop using the damaged patch (if any), even if the install fails.
    LFS_cfg.erase = LFS_block_device_erase;

    patch_state_t *state = pvPortMalloc(sizeof(patch_state_t) + image_len);
    if (state == NULL) {
        return BLOB_ERR_MALLOC_FAILED;
    }

    *state = (patch_state_t){
        .magic = PATCH_MAGIC,
        .self_address = (uint32_t)state,
        .image_len = image_len,
    };
    memcpy(state->image, get_running_image(), image_len);
    if (memcmp(state->image, get_running_image(), image_len) != 0) {
        state->magic = 0;
        vPortFree(state);
        return BLOB_ERR_COPY_VERIFY_FAILED;
    }

    __asm volatile ("dsb\n isb" ::: "memory"); // Finish writing the code before it can be called.
    LFS_cfg.erase = get_installed_erase(state);
    return BLOB_ERR_OK;
}

static void uninstall_patch(patch_state_t *state) {
    LFS_cfg.erase = LFS_block_device_erase;
    if (state != NULL) {
        state->magic = 0;
        vPortFree(state);
    }
}


__attribute__((used, section(".text.entry")))
uint8_t blob_main(
    const char *args_str,
    char *response_buf, unsigned short response_buf_len
) {
    const bool do_install = (strcmp(args_str, "INSTALL") == 0);
    const bool do_uninstall = (strcmp(args_str, "UNINSTALL") == 0);
    if (!do_install && !do_uninstall && strcmp(args_str, "STATUS") != 0) {
        snprintf(
            response_buf, response_buf_len, "%s error: %s (expected INSTALL, STATUS, or UNINSTALL)",
            BLOB_NAME, patch_lfs_drivers_blob_error_to_str(BLOB_ERR_INVALID_MODE)
        );
        return BLOB_ERR_INVALID_MODE;
    }

    // This blob never changes these, so they show whether LFS_cfg is where we expect it.
    if (LFS_cfg.read != LFS_block_device_read || LFS_cfg.prog != LFS_block_device_prog) {
        snprintf(
            response_buf, response_buf_len, "%s error: %s",
            BLOB_NAME, patch_lfs_drivers_blob_error_to_str(BLOB_ERR_FIRMWARE_MISMATCH)
        );
        return BLOB_ERR_FIRMWARE_MISMATCH;
    }

    // Note: FreeRTOS is cooperative (configUSE_PREEMPTION=0) and nothing here yields, so no other task
    // can be using LittleFS while this runs.
    patch_state_t *state = find_installed_state();
    const patch_status_t before = get_patch_status(state);

    BLOB_patch_lfs_drivers_error_enum_t err = BLOB_ERR_OK;
    const char *result = "STATUS_ONLY";
    if (do_uninstall) {
        uninstall_patch(state);
        result = (before == PATCH_STATUS_NOT_INSTALLED) ? "NOT_INSTALLED" : "UNINSTALLED";
    }
    else if (before == PATCH_STATUS_UNKNOWN_POINTER) {
        err = BLOB_ERR_UNKNOWN_POINTER;
    }
    else if (do_install && before == PATCH_STATUS_INSTALLED) {
        result = "ALREADY_INSTALLED";
    }
    else if (do_install) {
        err = install_patch();
        result = (before == PATCH_STATUS_NOT_INSTALLED) ? "INSTALLED" : "REINSTALLED";
    }
    else if (before == PATCH_STATUS_NOT_INSTALLED) {
        err = BLOB_ERR_NOT_INSTALLED;
    }
    else if (before == PATCH_STATUS_INSTALLED_NOT_MATCHING) {
        err = BLOB_ERR_INSTALLED_NOT_MATCHING;
    }
    if (err != BLOB_ERR_OK) {
        result = patch_lfs_drivers_blob_error_to_str(err);
    }

    state = find_installed_state();
    char stats_str[128] = "null";
    if (state != NULL) {
        snprintf(
            stats_str, sizeof(stats_str),
            "{\"erases\":%lu,\"slow_erases\":%lu,\"failed_erases\":%lu,\"max_extra_wait_ms\":%lu}",
            state->erase_count, state->slow_erase_count, state->failed_erase_count, state->max_extra_wait_ms
        );
    }
    snprintf(
        response_buf, response_buf_len,
        "{\"action\":\"%s\",\"mode\":\"%s\",\"result\":\"%s\",\"before\":\"%s\",\"after\":\"%s\","
        "\"erase_ptr\":\"0x%08lx\",\"image_bytes\":%lu,\"stats\":%s}",
        BLOB_NAME, args_str, result, patch_status_to_str(before), patch_status_to_str(get_patch_status(state)),
        (uint32_t)LFS_cfg.erase, get_image_len(), stats_str
    );

    return err;
}
