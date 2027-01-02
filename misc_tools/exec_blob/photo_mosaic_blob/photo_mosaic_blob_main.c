// This is a blob (executable) that makes one small JPEG, a mosaic of thumbnails, from a day's photos.
//
// Motivation: There can be 96 photos a day (8 auroral strips), at 6-10 KB each. The mosaic takes
// about 500 bytes a photo, so one short downlink shows which photos are worth downlinking in full.
// The UCalgary auroral cameras make a daily montage on site for the same reason.
//
// Args Format: <dir_path>;<date>;<out_path>[;kwarg=val]
// - dir_path: directory with the photos (not its subdirectories).
// - date: YYYY-MM-DD. Photos named YYYY-MM-DD_HHMMSS*.jpg with this date are used.
//     That's our naming convention (UTC), set by the file name given to the camera_capture commands.
// - out_path: the mosaic to write. It must not exist yet, so a typo can't replace a photo.
// Supported kwargs:
//  - from, to: HHMMSS. Only use photos from this time to that one, both included. Default: all day.
//  - quality: JPEG quality of the mosaic (1-95). Default: 40.
//  - max_gain: The most a dark photo is brightened (1-32; 1: not at all). Default: 16.
//
// Response Format (JSON):
// {"action":"photo_mosaic_v1","date":"2026-12-12","out":"<path>","result":0,"photos":37,"unreadable":0,
//  "cut_off":0,"first":"081329","last":"222522","next":null,"rows":5,"bytes":17528,"ms":N}
// - result: 0, or a negative LFS error from writing the mosaic (which is then deleted).
// - photos: thumbnails made, including unreadable ones (drawn grey: not a JPEG the camera
//     writes, or too detailed to fit) and cut_off ones (the rest of the thumbnail is black).
// - next: the `from` value that makes a second mosaic with the rest of the photos, or null when
//     they all fit. There are more if over MAX_PHOTOS match, or after MAX_RUN_TIME_MS.
//
// Usage Example:
// After uplinking the blob as "blobs/photo_mosaic_v1.blob", run:
// CTS1+exec_blob_from_fs(blobs/photo_mosaic_v1.blob,0,camera/2026-12-23;2026-12-23;camera/2026-12-23/mosaic_1.jpg)!
// Only one strip of photos:
// CTS1+exec_blob_from_fs(blobs/photo_mosaic_v1.blob,0,camera/2026-12-23;2026-12-23;camera/2026-12-23/mosaic_2.jpg;from=041300;to=041930)!
//
// Reading the mosaic:
//  - The first cell has the date, time range and photo count. Then, 8 to a row and in time order,
//    each photo has its UTC time under it (HH:MM:SSZ, from its file name).
//  - Photos with a mean brightness of 40 or less are smoothed and brightened, each by its own
//    amount, so brightness can't be compared between thumbnails.
//  - Faint bands aren't always aurora: airglow at the horizon looks similar in tilted photos.
//  - A lost downlink packet damages only the 80x16 pixel strips it carried, but common JPEG viewers
//    can then draw the rest in the wrong place. See repair_mosaic() in host/photo_mosaic_proto.c.
//
// Notes:
// 1. Borrows both MPI science buffers as working memory, so it refuses to run while MPI is on.
//    Load the blob with where_to_load=0 (1 and 2 would load it into those buffers).
// 2. Blocks the telecommand executor while it runs (at most about MAX_RUN_TIME_MS).

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#include "../lfs.h"
#include "mpi/mpi_types.h"

// Global variables defined in the firmware ELF (CTS-SAT-1_FW_rc3.elf).
extern lfs_t LFS_filesystem;
extern uint8_t LFS_is_lfs_mounted;
extern volatile uint32_t TIME_uptime_ms_from_tim6;
extern volatile uint32_t STM32_watchdog_uptime_last_pet_ms;
extern volatile MPI_rx_mode_enum_t MPI_current_uart_rx_mode;
extern uint8_t MPI_science_data_file_is_open;
extern volatile uint8_t MPI_science_buffer_one[];
extern volatile uint8_t MPI_science_buffer_two[];

extern int snprintf(char *buf, unsigned int size, const char *fmt, ...);
extern int strlen(const char *s);
extern char *strchr(const char *s, int c);
extern int strcmp(const char *a, const char *b);
extern int strncmp(const char *a, const char *b, unsigned int n);
extern void *memcpy(void *dst, const void *src, unsigned int n);
extern void *memmove(void *dst, const void *src, unsigned int n);
extern void *memset(void *dst, int value, unsigned int n);
extern void STM32_pet_watchdog(void);

// lfs_file_*, lfs_dir_* and lfs_remove are declared in lfs.h; their definitions are resolved
// against the firmware ELF at link time.

typedef lfs_file_t mosaic_file_t;

/// @brief Read from an open photo, for photo_mosaic_core.h.
/// @return Bytes read (0 at the end of the file), or a negative LFS error code.
static int32_t mosaic_read(mosaic_file_t *file, uint8_t *buf, int32_t size) {
    return lfs_file_read(&LFS_filesystem, file, buf, size);
}

#include "photo_mosaic_core.h"

#define BLOB_NAME "photo_mosaic_v1"
#define ARG_DELIM ';'
#define PATH_BUF_LEN 128
#define DATE_LEN 10 // YYYY-MM-DD
#define TIME_LEN 6  // HHMMSS
#define HHMMSS_PARTS(t) (unsigned)((t) / 10000), (unsigned)((t) / 100 % 100), (unsigned)((t) % 100)

#define MPI_BUFFER_SIZE 20480 // Of each. Same as MPI_science_buffer_len.
#define COLS 8
#define MAX_ROWS 13
#define MAX_PHOTOS (COLS * MAX_ROWS - 1) // The first cell is the title.
#define PHOTO_NAME_LEN 32
#define MAX_RUN_TIME_MS 40000
// The STM32 IWDG must be petted at least every 16 s, and no more often than every 200 ms.
#define WATCHDOG_PET_INTERVAL_MS 2000
// Room kept for each cell still to come in a row. A cell with only a caption takes about 200 bytes.
#define BLANK_CELL_MAX_BYTES 400

/// @brief Everything too big for the stack. Lives in the first MPI science buffer.
typedef struct {
    cell_t cell;
    jpeg_decoder_t decoder;
    encoder_t encoder;
    char names[MAX_PHOTOS][PHOTO_NAME_LEN]; // In time order.
} work_t;
_Static_assert(sizeof(work_t) <= MPI_BUFFER_SIZE, "work_t must fit in an MPI science buffer");

typedef struct {
    char dir[PATH_BUF_LEN];
    char date[DATE_LEN + 1];
    char out_path[PATH_BUF_LEN];
    uint32_t from, to;
    uint32_t quality;
    uint32_t max_gain;
} args_t;

typedef struct {
    int32_t photo_count; // Photos to draw.
    int32_t drawn;
    int32_t unreadable;
    int32_t cut_off;
    int32_t next;        // HHMMSS of the first photo left out, or -1.
    int32_t rows;
    uint32_t bytes;
} result_t;

/// @brief Pet the watchdog if WATCHDOG_PET_INTERVAL_MS have passed since it was last petted.
static void pet_watchdog_if_due(void) {
    if (TIME_uptime_ms_from_tim6 - STM32_watchdog_uptime_last_pet_ms >= WATCHDOG_PET_INTERVAL_MS) {
        STM32_pet_watchdog();
    }
}

// ==================== Args ====================

/// @brief Copy the next ';'-separated token of `*src` into `dst`, and move `*src` past it.
/// @return false if it's empty or doesn't fit.
static bool next_token(const char **src, char *dst, uint32_t dst_size) {
    uint32_t n = 0;
    const char *s = *src;
    while (*s != '\0' && *s != ARG_DELIM) {
        if (n + 1 >= dst_size) {
            return false;
        }
        dst[n++] = *s++;
    }
    dst[n] = '\0';
    *src = (*s == ARG_DELIM) ? s + 1 : s;
    return n > 0;
}

/// @brief Parse a fixed-length number.
/// @return The number in the first `len` characters of `s`, or -1 if they aren't all digits.
static int32_t parse_digits(const char *s, int32_t len) {
    int32_t value = 0;
    for (int32_t i = 0; i < len; i++) {
        if (s[i] < '0' || s[i] > '9') {
            return -1;
        }
        value = value * 10 + (s[i] - '0');
    }
    return value;
}

/// @brief Check that a string looks like YYYY-MM-DD.
/// @return true if it does. The month and day aren't range-checked.
static bool is_date(const char *s) {
    return strlen(s) == DATE_LEN && parse_digits(s, 4) >= 0 && s[4] == '-'
        && parse_digits(&s[5], 2) >= 0 && s[7] == '-' && parse_digits(&s[8], 2) >= 0;
}

/// @brief Get the value of a "key=value" token.
/// @return What follows "key=" in `token`, or NULL if it doesn't start with that.
static const char *kwarg_value(const char *token, const char *key) {
    const int32_t key_len = strlen(key);
    if (strncmp(token, key, key_len) != 0 || token[key_len] != '=') {
        return NULL;
    }
    return &token[key_len + 1];
}

/// @brief Parse the blob's arguments, and fill in the defaults.
/// @return NULL on success, or what's wrong.
static const char *parse_args(const char *args_str, args_t *args) {
    if (!next_token(&args_str, args->dir, sizeof(args->dir))) {
        return "bad dir_path";
    }
    if (!next_token(&args_str, args->date, sizeof(args->date)) || !is_date(args->date)) {
        return "bad date (need YYYY-MM-DD)";
    }
    if (!next_token(&args_str, args->out_path, sizeof(args->out_path))) {
        return "bad out_path";
    }

    args->from = 0;
    args->to = 235959;
    args->quality = 40;
    args->max_gain = 16;
    while (*args_str != '\0') {
        char token[24];
        if (!next_token(&args_str, token, sizeof(token))) {
            return "bad kwarg";
        }
        const char *text;
        uint32_t *dst;
        int32_t digits = 0;
        uint32_t min = 1;
        uint32_t max;
        if ((text = kwarg_value(token, "from")) != NULL) {
            dst = &args->from;
            digits = TIME_LEN;
            min = 0;
            max = 235959;
        } else if ((text = kwarg_value(token, "to")) != NULL) {
            dst = &args->to;
            digits = TIME_LEN;
            min = 0;
            max = 235959;
        } else if ((text = kwarg_value(token, "quality")) != NULL) {
            dst = &args->quality;
            max = 95;
        } else if ((text = kwarg_value(token, "max_gain")) != NULL) {
            dst = &args->max_gain;
            max = 32;
        } else {
            return "unknown kwarg";
        }

        const int32_t len = strlen(text);
        const int32_t value = (len >= 1 && len <= TIME_LEN) ? parse_digits(text, len) : -1;
        if (value < (int32_t)min || value > (int32_t)max || (digits > 0 && len != digits)) {
            return "bad kwarg value";
        }
        *dst = value;
    }
    return NULL;
}

// ==================== Finding the photos ====================

/// @brief Get the time from a photo's file name.
/// @return The photo's time as an HHMMSS number, or -1 if `name` isn't a photo of this date.
static int32_t photo_time(const char *name, const char *date) {
    const int32_t len = strlen(name);
    if (len < DATE_LEN + 1 + TIME_LEN + 4 || len >= PHOTO_NAME_LEN) {
        return -1;
    }
    const bool is_same_date = strncmp(name, date, DATE_LEN) == 0 && name[DATE_LEN] == '_';
    const bool is_jpg = strcmp(&name[len - 4], ".jpg") == 0;
    if (!is_same_date || !is_jpg) {
        return -1;
    }
    return parse_digits(&name[DATE_LEN + 1], TIME_LEN);
}

/// @brief Fill `names` with the first MAX_PHOTOS photos of the date and time range, in time order.
/// @param r Sets photo_count and next.
/// @return 0, or a negative LFS error code.
static int32_t find_photos(const args_t *args, char names[MAX_PHOTOS][PHOTO_NAME_LEN], result_t *r) {
    lfs_dir_t dir;
    struct lfs_info info;
    int32_t err = lfs_dir_open(&LFS_filesystem, &dir, args->dir);
    if (err < 0) {
        return err;
    }

    r->photo_count = 0;
    r->next = -1;
    while ((err = lfs_dir_read(&LFS_filesystem, &dir, &info)) > 0) {
        pet_watchdog_if_due();
        const int32_t time = (info.type == LFS_TYPE_REG) ? photo_time(info.name, args->date) : -1;
        if (time < 0 || (uint32_t)time < args->from || (uint32_t)time > args->to) {
            continue;
        }

        // LittleFS lists names in order, so this nearly always adds to the end.
        int32_t at = r->photo_count;
        while (at > 0 && photo_time(names[at - 1], args->date) > time) {
            at--;
        }
        int32_t left_out = -1;
        if (r->photo_count == MAX_PHOTOS) {
            left_out = (at == MAX_PHOTOS) ? time : photo_time(names[MAX_PHOTOS - 1], args->date);
            if (r->next < 0 || left_out < r->next) {
                r->next = left_out;
            }
            if (at == MAX_PHOTOS) {
                continue;
            }
        } else {
            r->photo_count++;
        }

        // Move the later names down one place (if full, the last one is dropped), then insert this one.
        const int32_t later_count = r->photo_count - 1 - at;
        memmove(names[at + 1], names[at], later_count * PHOTO_NAME_LEN);
        memcpy(names[at], info.name, PHOTO_NAME_LEN);
    }
    const int32_t close_err = lfs_dir_close(&LFS_filesystem, &dir);
    return (err < 0) ? err : close_err;
}

// ==================== Making the mosaic ====================

/// @brief Draw one photo and its caption into the cell. A photo that can't be read is drawn grey.
/// @param r Counts the photo if it's unreadable or cut off.
static void draw_photo(work_t *work, const args_t *args, const char *name, result_t *r) {
    char path[PATH_BUF_LEN + PHOTO_NAME_LEN];
    snprintf(path, sizeof(path), "%s/%s", args->dir, name);

    int32_t percent = -1;
    lfs_file_t file;
    if (lfs_file_open(&LFS_filesystem, &file, path, LFS_O_RDONLY) >= 0) {
        memset(&work->decoder, 0, sizeof(work->decoder));
        work->decoder.file = &file;
        percent = read_thumbnail(&work->decoder, &work->cell);
        (void)lfs_file_close(&LFS_filesystem, &file); // Only read from, so a failed close loses nothing.
    }
    if (percent < 0) {
        r->unreadable++;
        grey_cell(&work->cell);
    } else {
        if (percent < 100) {
            r->cut_off++;
        }
        brighten_if_dark(&work->cell, args->max_gain);
    }

    char caption[sizeof("HH:MM:SSZ")]; // File names are in UTC.
    const char *time_in_name = &name[DATE_LEN + 1];
    snprintf(caption, sizeof(caption), "%.2s:%.2s:%.2sZ", time_in_name, &time_in_name[2], &time_in_name[4]);
    draw_caption(&work->cell, caption);
}

/// @brief Draw the first cell: the date, the time range and the number of photos.
static void draw_title(cell_t *cell, const args_t *args, const char names[][PHOTO_NAME_LEN], const result_t *r) {
    // If there were too many photos, this mosaic ends before the `to` that was asked for.
    const uint32_t from = args->from;
    const uint32_t to = (r->next >= 0) ? (uint32_t)photo_time(names[r->photo_count - 1], args->date) : args->to;

    char text[16];
    draw_text(cell, 8, 8, args->date, 0);
    snprintf(text, sizeof(text), "%02u:%02u:%02uZ to", HHMMSS_PARTS(from));
    draw_text(cell, 8, 24, text, 0);
    snprintf(text, sizeof(text), "%02u:%02u:%02uZ", HHMMSS_PARTS(to));
    draw_text(cell, 8, 36, text, 0);
    snprintf(text, sizeof(text), "%ld pics", (long)r->photo_count);
    draw_text(cell, 8, 52, text, 0);
}

/// @brief Add data to the mosaic file, and count it in `r->bytes`.
/// @return 0, or a negative LFS error code.
static int32_t write_out(lfs_file_t *file, const uint8_t *data, uint32_t len, result_t *r) {
    const int32_t written = lfs_file_write(&LFS_filesystem, file, data, len);
    if (written < 0) {
        return written;
    }
    r->bytes += written;
    return ((uint32_t)written == len) ? 0 : LFS_ERR_IO;
}

/// @brief Draw and write the whole mosaic to the open file.
/// @param row_buf The second MPI science buffer: holds one row of cells, compressed.
/// @return 0, or a negative LFS error code.
static int32_t write_mosaic(
    lfs_file_t *file, work_t *work, uint8_t *row_buf, const args_t *args, uint32_t start_ms, result_t *r
) {
    encoder_t *e = &work->encoder;
    memset(e, 0, sizeof(*e));
    init_encoder(e, args->quality);
    e->out = row_buf;
    e->out_size = MPI_BUFFER_SIZE;
    r->rows = (r->photo_count + 1 + COLS - 1) / COLS;
    write_mosaic_header(e, COLS * CELL_W, r->rows * CELL_H);
    int32_t err = write_out(file, row_buf, e->out_len, r);

    uint32_t marker = 0;
    bool out_of_time = false;
    for (int32_t row = 0; row < r->rows && err == 0; row++) {
        uint16_t strip_start[COLS][CELL_MCU_ROWS + 1];
        e->out_len = 0;
        for (int32_t col = 0; col < COLS; col++) {
            pet_watchdog_if_due();
            const int32_t i = row * COLS + col - 1;
            const char *name = (i >= 0 && i < r->photo_count) ? work->names[i] : NULL;
            if (name != NULL && !out_of_time && TIME_uptime_ms_from_tim6 - start_ms > MAX_RUN_TIME_MS) {
                // The size is already in the header, so the remaining cells are left black.
                out_of_time = true;
                r->next = photo_time(name, args->date);
            }

            if (name != NULL && !out_of_time) {
                draw_photo(work, args, name, r);
                r->drawn++;
            } else {
                clear_cell(&work->cell);
                if (i < 0) {
                    draw_title(&work->cell, args, work->names, r);
                }
            }

            const uint32_t cell_start = e->out_len;
            for (int32_t attempt = 0; attempt < 2; attempt++) {
                for (int32_t strip = 0; strip < CELL_MCU_ROWS; strip++) {
                    strip_start[col][strip] = e->out_len;
                    encode_cell_strip(e, &work->cell, strip);
                }
                if (e->out_len + (COLS - 1 - col) * BLANK_CELL_MAX_BYTES <= MPI_BUFFER_SIZE) {
                    break;
                }
                // Too detailed to fit at this quality: leave its picture out.
                e->out_len = cell_start;
                grey_cell(&work->cell);
                r->unreadable++;
            }
            strip_start[col][CELL_MCU_ROWS] = e->out_len;
        }

        for (int32_t strip = 0; strip < CELL_MCU_ROWS && err == 0; strip++) {
            for (int32_t col = 0; col < COLS && err == 0; col++) {
                if (marker > 0) {
                    const uint8_t restart[2] = {0xFF, 0xD0 + ((marker - 1) & 7)};
                    err = write_out(file, restart, 2, r);
                }
                marker++;
                const uint16_t start = strip_start[col][strip];
                if (err == 0) {
                    err = write_out(file, &row_buf[start], strip_start[col][strip + 1] - start, r);
                }
            }
        }
    }
    const uint8_t end[2] = {0xFF, 0xD9};
    return (err == 0) ? write_out(file, end, 2, r) : err;
}

/// @brief Entry point of the blob. See the top of this file for the arguments and response.
/// @return 0 on success, >0 on error.
/// @note "hidden" makes &blob_main the address it was loaded at, not the one it was linked at.
__attribute__((used, section(".text.entry"), visibility("hidden")))
uint8_t blob_main(
    const char *args_str,
    char *response_buf, unsigned short response_buf_len
) {
    const uint32_t start_ms = TIME_uptime_ms_from_tim6;

    args_t args;
    const char *problem = parse_args(args_str, &args);
    if (problem != NULL) {
        snprintf(response_buf, response_buf_len, "%s error: %s", BLOB_NAME, problem);
        return 135;
    }
    if (!LFS_is_lfs_mounted) {
        snprintf(response_buf, response_buf_len, "%s error: LFS not mounted", BLOB_NAME);
        return 136;
    }
    if (MPI_current_uart_rx_mode != MPI_RX_MODE_NOT_LISTENING_TO_MPI || MPI_science_data_file_is_open) {
        snprintf(response_buf, response_buf_len, "%s error: MPI is on (its buffers are needed)", BLOB_NAME);
        return 137;
    }
    // where_to_load 1 or 2 puts this code in the buffers it's about to overwrite.
    const uint32_t code_at = (uint32_t)(uintptr_t)&blob_main & ~1u;
    const uint32_t buffer_one = (uint32_t)(uintptr_t)MPI_science_buffer_one;
    const uint32_t buffer_two = (uint32_t)(uintptr_t)MPI_science_buffer_two;
    if (code_at == buffer_one || code_at == buffer_two) {
        snprintf(response_buf, response_buf_len, "%s error: need where_to_load=0", BLOB_NAME);
        return 138;
    }

    work_t *work = (work_t *)MPI_science_buffer_one;
    result_t r = {0};
    int32_t err = find_photos(&args, work->names, &r);
    if (err < 0) {
        snprintf(response_buf, response_buf_len, "%s error: can't list %s (%ld)", BLOB_NAME, args.dir, (long)err);
        return 1;
    }
    if (r.photo_count == 0) {
        snprintf(response_buf, response_buf_len, "%s error: no photos match", BLOB_NAME);
        return 2;
    }

    lfs_file_t file;
    err = lfs_file_open(&LFS_filesystem, &file, args.out_path, LFS_O_WRONLY | LFS_O_CREAT | LFS_O_EXCL);
    if (err < 0) {
        snprintf(
            response_buf, response_buf_len, "%s error: can't create %s (%ld%s)",
            BLOB_NAME, args.out_path, (long)err, (err == LFS_ERR_EXIST) ? ": it exists" : ""
        );
        return 3;
    }
    err = write_mosaic(&file, work, (uint8_t *)MPI_science_buffer_two, &args, start_ms, &r);
    const int32_t close_err = lfs_file_close(&LFS_filesystem, &file);
    if (err == 0) {
        err = close_err;
    }
    if (err < 0) {
        // If this fails too, the first error is the one to report.
        (void)lfs_remove(&LFS_filesystem, args.out_path);
    }

    char next[12] = "null";
    if (r.next >= 0) {
        snprintf(next, sizeof(next), "\"%06ld\"", (long)r.next);
    }
    const int32_t last = (r.drawn > 0) ? r.drawn - 1 : 0;
    snprintf(
        response_buf, response_buf_len,
        "{\"action\":\"%s\",\"date\":\"%s\",\"out\":\"%s\",\"result\":%ld,\"photos\":%ld,\"unreadable\":%ld,"
        "\"cut_off\":%ld,\"first\":\"%.6s\",\"last\":\"%.6s\",\"next\":%s,\"rows\":%ld,\"bytes\":%lu,\"ms\":%lu}",
        BLOB_NAME, args.date, args.out_path, (long)err, (long)r.drawn, (long)r.unreadable,
        (long)r.cut_off, &work->names[0][DATE_LEN + 1], &work->names[last][DATE_LEN + 1], next, (long)r.rows,
        (unsigned long)r.bytes, (unsigned long)(TIME_uptime_ms_from_tim6 - start_ms)
    );
    return (err < 0) ? 4 : 0;
}
