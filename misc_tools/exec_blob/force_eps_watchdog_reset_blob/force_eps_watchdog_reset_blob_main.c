// This is a blob (executable) that tests the EPS watchdog by stalling the telecommand task for
// 6 minutes, while still petting the STM32 (IWDG) watchdog.
//
// Motivation: To confirm that the EPS watchdog still functions when the EPS is in the glitched
// reporting-zeros state.
//
// Details: The EPS resets the whole satellite (power cycle) if it receives no command for
// TTC_WDG_TIMEOUT (default 300 s), which `TASK_service_eps_watchdog` normally services. Tasks are
// cooperative, and `HAL_Delay` busy-waits without yielding, so no other task runs during the
// stall. If all is working, the EPS watchdog power-cycles the satellite ~5 minutes in.
//
// Args Format: none (any args are ignored).
//
// Response Format (only if the EPS watchdog did NOT reset the satellite):
// force_eps_watchdog_reset_v1: stalled for 360 s, but the EPS watchdog did not reset the satellite
//
// Usage Example:
// After uplinking the blob as "blobs/force_eps_watchdog_reset_v1.blob", run:
// CTS1+log_set_sink_enabled_state(1,1)!
// CTS1+exec_blob_from_fs(blobs/force_eps_watchdog_reset_v1.blob,0,0)!


#include <stdint.h>

static const char *BLOB_NAME = "force_eps_watchdog_reset_v1";

static const uint32_t PET_INTERVAL_MS = 10000; // Well under the ~16 s IWDG timeout.
static const uint32_t STALL_DURATION_MS = 6 * 60 * 1000;

// Clears the IWDG window (a pet <200 ms after the previous pet resets the OBC).
static const uint32_t WATCHDOG_WINDOW_CLEAR_MS = 500;

typedef enum {
    LOG_SEVERITY_DEBUG = 1 << 0,
    LOG_SEVERITY_NORMAL = 1 << 1,
    LOG_SEVERITY_WARNING = 1 << 2,
    LOG_SEVERITY_ERROR = 1 << 3,
    LOG_SEVERITY_CRITICAL = 1 << 4,
} LOG_severity_enum_t;

static const uint32_t LOG_SYSTEM_TELECOMMAND = 1 << 12;
static const uint32_t LOG_SINK_ALL = (1 << 4) - 1;

// Functions defined in the firmware ELF (CTS-SAT-1_FW_rc3.elf).
extern int snprintf(char *buf, unsigned int size, const char *fmt, ...);
extern void LOG_message(
    uint32_t source, LOG_severity_enum_t severity, uint32_t sink_mask,
    const char *fmt, ...
);
void HAL_Delay(uint32_t Delay);
void STM32_pet_watchdog();


__attribute__((used, section(".text.entry")))
uint8_t blob_main(
    const char *args_str,
    char *response_buf, unsigned short response_buf_len
) {
    (void)args_str; // Intentionally unused.

    // Logged so the reason for the upcoming reset is in the logs.
    LOG_message(
        LOG_SYSTEM_TELECOMMAND, LOG_SEVERITY_WARNING, LOG_SINK_ALL,
        "Blob (%s): stalling for %lu s. Expect an EPS watchdog reset in ~5 minutes.",
        BLOB_NAME, STALL_DURATION_MS / 1000
    );

    // The telecommand task may have just petted, so don't pet again right away.
    HAL_Delay(WATCHDOG_WINDOW_CLEAR_MS);
    STM32_pet_watchdog();

    for (uint32_t elapsed_ms = 0; elapsed_ms < STALL_DURATION_MS; elapsed_ms += PET_INTERVAL_MS) {
        HAL_Delay(PET_INTERVAL_MS);
        STM32_pet_watchdog();

        // TODO(v2): A log message with the countdown here would be excellent.
    }

    snprintf(
        response_buf, response_buf_len,
        "%s: VERY CONCERNING - stalled for %lu s, but the EPS watchdog did not reset the satellite",
        BLOB_NAME, STALL_DURATION_MS / 1000
    );
    return 1;
}
