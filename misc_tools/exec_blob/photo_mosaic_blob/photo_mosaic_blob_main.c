// This is a blob (executable) that makes one small JPEG, a mosaic of thumbnails, from a folder of photos.
//
// Motivation: There can be 96 photos a day (8 auroral strips), at 6-10 KB each. The mosaic takes
// about 500 bytes a photo, so one short downlink shows which photos are worth downlinking in full.
// The UCalgary auroral cameras make a daily montage on site for the same reason.
//
// Args Format: <dir_path>;<out_path>[;kwarg=val]
// - dir_path: directory with the photos (not its subdirectories). Uses those named YYYY-MM-DD_HHMMSS*.jpg.
//     That's our naming convention (UTC), set by the file name given to the camera_capture commands.
// - out_path: the mosaic to write. It must not exist yet, so a typo can't replace a photo.
// Supported kwargs:
//  - quality: JPEG quality of the mosaic (1-95). Default: 40.
//  - max_gain: The most a dark photo is brightened (1-32; 1: not at all). Default: 16.
//
// Response Format (JSON):
// {"action":"photo_mosaic_v1","out":"<path>","result":0,"photos":37,"unreadable":0,"cut_off":0,"left_out":0,
//  "first":"2026-12-12_081329","last":"2026-12-12_222522","rows":5,"bytes":17528,"ms":N}
// - result: 0, or a negative LFS error from writing the mosaic (which is then deleted).
// - photos: thumbnails made, including unreadable ones (drawn grey: not a JPEG the camera
//     writes, or too detailed to fit) and cut_off ones (the rest of the thumbnail is black).
// - left_out: the latest photos, if there are over MAX_PHOTOS or MAX_RUN_TIME_MS ran out.
//
// Usage Example:
// After uplinking the blob as "blobs/photo_mosaic_v1.blob", run:
// CTS1+exec_blob_from_fs(blobs/photo_mosaic_v1.blob,0,camera/2026-12-23;camera/2026-12-23/mosaic_2026-12-23.jpg)!
//
// Reading the mosaic:
//  - The first cell has the date, time range and photo count. Then, 8 to a row and in time order,
//    each photo has its UTC time under it (HH:MM:SSZ, from its file name).
//  - Photos with a mean brightness of 40 or less are smoothed and brightened, each by its own
//    amount, so brightness can't be compared between thumbnails.
//  - Faint bands aren't always aurora: airglow at the horizon looks similar in tilted photos.
//  - The EXIF metadata (see it with `exiftool mosaic.jpg`) has the blob's name as Software, and
//     ImageDescription: {"dir":"<dir_path>","quality":40,"max_gain":16,"files":["<name>",...]}, in
//     the order of the thumbnails.
//  - The last line of `strings mosaic.jpg` has the response's counts:
//     {"photos":37,"unreadable":0,"cut_off":0,"left_out":0}. They're in a JPEG comment at the end of the
//     file, because they aren't known until then. Most metadata tools don't look there.
//  - A lost downlink packet damages only the 80x16 pixel strips it carried, but common JPEG viewers
//    can then draw the rest in the wrong place.
//
// Notes:
// 1. Always use "0" as the second argument (i.e., always run with malloc).
// 2. Uses about 42 kB of the FreeRTOS heap while it runs, and always frees it.
// 3. Blocks the telecommand executor while it runs (at most about MAX_RUN_TIME_MS).

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#include "../lfs.h"

// Global variables defined in the firmware ELF (CTS-SAT-1_FW_rc3.elf).
extern lfs_t LFS_filesystem;
extern uint8_t LFS_is_lfs_mounted;
extern volatile uint32_t TIME_uptime_ms_from_tim6;
extern volatile uint32_t STM32_watchdog_uptime_last_pet_ms;

extern int snprintf(char *buf, unsigned int size, const char *fmt, ...);
extern int strlen(const char *s);
extern char *strchr(const char *s, int c);
extern int strcmp(const char *a, const char *b);
extern int strncmp(const char *a, const char *b, unsigned int n);
extern void *memcpy(void *dst, const void *src, unsigned int n);
extern void *memmove(void *dst, const void *src, unsigned int n);
extern void *memset(void *dst, int value, unsigned int n);
extern void STM32_pet_watchdog(void);
extern void *pvPortMalloc(size_t xWantedSize);
extern void vPortFree(void *pv);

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
#define TIME_AT (DATE_LEN + 1) // Where the time starts in a photo's name.
#define TIME_TEXT_SIZE sizeof("HH:MM:SSZ")

#define EXIF_MAKE "CalgaryToSpace" // Same as camera_capture blob.

#define ROW_BUF_SIZE 20480
#define COLS 8
#define MAX_ROWS 32
#define MAX_PHOTOS (COLS * MAX_ROWS - 1) // The first cell is the title.
#define PHOTO_NAME_LEN 32
#define MAX_RUN_TIME_MS 80000
// The STM32 IWDG must be petted at least every 16 s, and no more often than every 200 ms.
#define WATCHDOG_PET_INTERVAL_MS 2000
// Room kept for each cell still to come in a row. A cell with only a caption takes about 200 bytes.
#define BLANK_CELL_MAX_BYTES 400

/// @brief Everything too big for the stack. Allocated from the FreeRTOS heap.
typedef struct {
    cell_t cell;
    jpeg_decoder_t decoder;
    encoder_t encoder;
    char names[MAX_PHOTOS][PHOTO_NAME_LEN]; // In time order.
    uint8_t row_buf[ROW_BUF_SIZE];          // One row of cells, compressed.
} work_t;
_Static_assert(MAX_PHOTOS * (PHOTO_NAME_LEN + 2) + 1024 <= ROW_BUF_SIZE, "The header must fit in row_buf");

typedef struct {
    char dir[PATH_BUF_LEN];
    char out_path[PATH_BUF_LEN];
    uint32_t quality;
    uint32_t max_gain;
} args_t;

typedef struct {
    int32_t photo_count; // Photos to draw.
    int32_t drawn;
    int32_t unreadable;
    int32_t cut_off;
    int32_t found;       // Photos in the folder.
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
    if (!next_token(&args_str, args->out_path, sizeof(args->out_path))) {
        return "bad out_path";
    }

    args->quality = 40;
    args->max_gain = 16;
    while (*args_str != '\0') {
        char token[24];
        if (!next_token(&args_str, token, sizeof(token))) {
            return "bad kwarg";
        }
        const char *text;
        uint32_t *dst;
        int32_t max;
        if ((text = kwarg_value(token, "quality")) != NULL) {
            dst = &args->quality;
            max = 95;
        } else if ((text = kwarg_value(token, "max_gain")) != NULL) {
            dst = &args->max_gain;
            max = 32;
        } else {
            return "unknown kwarg";
        }

        const int32_t len = strlen(text);
        const int32_t value = (len >= 1 && len <= 2) ? parse_digits(text, len) : -1;
        if (value < 1 || value > max) {
            return "bad kwarg value";
        }
        *dst = value;
    }
    return NULL;
}

// ==================== Finding the photos ====================

/// @brief Check that a file is named YYYY-MM-DD_HHMMSS*.jpg, and isn't too long for PHOTO_NAME_LEN.
/// @return true if it is. The date and time aren't range-checked.
static bool is_photo_name(const char *name) {
    const int32_t len = strlen(name);
    if (len < TIME_AT + TIME_LEN + 4 || len >= PHOTO_NAME_LEN) {
        return false;
    }
    const bool has_date = parse_digits(name, 4) >= 0 && name[4] == '-' && parse_digits(&name[5], 2) >= 0
        && name[7] == '-' && parse_digits(&name[8], 2) >= 0;
    const bool has_time = name[DATE_LEN] == '_' && parse_digits(&name[TIME_AT], TIME_LEN) >= 0;
    const bool is_jpg = strcmp(&name[len - 4], ".jpg") == 0;
    return has_date && has_time && is_jpg;
}

/// @brief Fill `names` with the folder's first MAX_PHOTOS photos, in time order.
/// @param r Sets photo_count and found.
/// @return 0, or a negative LFS error code.
static int32_t find_photos(const args_t *args, char names[MAX_PHOTOS][PHOTO_NAME_LEN], result_t *r) {
    lfs_dir_t dir;
    struct lfs_info info;
    int32_t err = lfs_dir_open(&LFS_filesystem, &dir, args->dir);
    if (err < 0) {
        return err;
    }

    r->photo_count = 0;
    r->found = 0;
    while ((err = lfs_dir_read(&LFS_filesystem, &dir, &info)) > 0) {
        pet_watchdog_if_due();
        if (info.type != LFS_TYPE_REG || !is_photo_name(info.name)) {
            continue;
        }
        r->found++;

        // The names sort in time order. LittleFS lists them that way, so this nearly always adds to the end.
        int32_t at = r->photo_count;
        while (at > 0 && strcmp(names[at - 1], info.name) > 0) {
            at--;
        }
        if (at == MAX_PHOTOS) {
            continue;
        }
        if (r->photo_count < MAX_PHOTOS) {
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

/// @brief Get the time from a photo's name, as HH:MM:SSZ (names are in UTC).
static void format_time(char dst[TIME_TEXT_SIZE], const char *name) {
    const char *time = &name[TIME_AT];
    snprintf(dst, TIME_TEXT_SIZE, "%.2s:%.2s:%.2sZ", time, &time[2], &time[4]);
}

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

    char caption[TIME_TEXT_SIZE];
    format_time(caption, name);
    draw_caption(&work->cell, caption);
}

/// @brief Draw the first cell: the date, the first and last photos' times, and the number of photos.
/// @note The last photo's date is only shown if it's a different one.
static void draw_title(cell_t *cell, const char names[][PHOTO_NAME_LEN], int32_t photo_count) {
    const char *first = names[0];
    const char *last = names[photo_count - 1];
    const bool is_one_date = strncmp(first, last, DATE_LEN) == 0;

    char text[16];
    char time[TIME_TEXT_SIZE];
    snprintf(text, sizeof(text), "%.10s", first);
    draw_text(cell, 8, is_one_date ? 8 : 4, text, 0);
    format_time(time, first);
    snprintf(text, sizeof(text), "%s to", time);
    draw_text(cell, 8, is_one_date ? 24 : 16, text, 0);
    if (!is_one_date) {
        snprintf(text, sizeof(text), "%.10s", last);
        draw_text(cell, 8, 28, text, 0);
    }
    format_time(time, last);
    draw_text(cell, 8, is_one_date ? 36 : 40, time, 0);
    snprintf(text, sizeof(text), "%ld pics", (long)photo_count);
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

/// @brief Add text to the output, without a null terminator.
static void put_text(encoder_t *e, const char *text) {
    while (*text != '\0') {
        put_byte(e, *text++);
    }
}

/// @brief Replace a 16-bit number that's already in the output.
static void patch_u16(encoder_t *e, uint32_t at, uint16_t value) {
    e->out[at] = value >> 8;
    e->out[at + 1] = value & 0xff;
}

/// @brief Add one text entry to the EXIF table.
/// @param count Length of the text, including its null terminator.
/// @param offset Where the text is, from the start of the TIFF header.
static void put_exif_entry(encoder_t *e, uint16_t tag, uint16_t count, uint16_t offset) {
    put_u16(e, tag);
    put_u16(e, 2); // ASCII
    put_u16(e, 0);
    put_u16(e, count);
    put_u16(e, 0);
    put_u16(e, offset);
}

/// @brief Write the EXIF segment: who made the mosaic, its settings, and the photos' names.
static void put_exif(encoder_t *e, const args_t *args, const char names[][PHOTO_NAME_LEN], int32_t photo_count) {
    put_u16(e, 0xFFE1);
    const uint32_t segment_start = e->out_len;
    put_u16(e, 0); // Length, filled in below.
    put_text(e, "Exif");
    put_u16(e, 0);

    // TIFF header: big-endian, with the table of entries right after it. Offsets count from here.
    const uint32_t tiff_start = e->out_len;
    put_text(e, "MM");
    put_u16(e, 42);
    put_u16(e, 0);
    put_u16(e, 8);

    // The texts follow the table. Each starts at an even offset.
    const uint16_t make_offset = 8 + 2 + 3 * 12 + 4;
    const uint16_t software_offset = make_offset + ((sizeof(EXIF_MAKE) + 1) & ~1u);
    const uint16_t description_offset = software_offset + ((sizeof(BLOB_NAME) + 1) & ~1u);
    put_u16(e, 3); // Number of entries. They must be in order of tag.
    const uint32_t description_entry = e->out_len;
    put_exif_entry(e, 0x010E, 0, description_offset); // ImageDescription. Length filled in below.
    put_exif_entry(e, 0x010F, sizeof(EXIF_MAKE), make_offset);
    put_exif_entry(e, 0x0131, sizeof(BLOB_NAME), software_offset);
    put_u16(e, 0); // No second table.
    put_u16(e, 0);

    put_text(e, EXIF_MAKE);
    while (e->out_len < tiff_start + software_offset) {
        put_byte(e, 0);
    }
    put_text(e, BLOB_NAME);
    while (e->out_len < tiff_start + description_offset) {
        put_byte(e, 0);
    }

    char settings[48];
    snprintf(
        settings, sizeof(settings), "\",\"quality\":%lu,\"max_gain\":%lu,\"files\":[",
        (unsigned long)args->quality, (unsigned long)args->max_gain
    );
    put_text(e, "{\"dir\":\"");
    put_text(e, args->dir);
    put_text(e, settings);
    for (int32_t i = 0; i < photo_count; i++) {
        put_text(e, (i == 0) ? "\"" : ",\"");
        put_text(e, names[i]);
        put_text(e, "\"");
    }
    put_text(e, "]}");
    put_byte(e, 0);

    patch_u16(e, description_entry + 6, e->out_len - tiff_start - description_offset);
    patch_u16(e, segment_start, e->out_len - segment_start);
}

/// @brief Write the JPEG comment with the final counts.
static void put_counts_comment(encoder_t *e, const result_t *r) {
    char text[96];
    snprintf(
        text, sizeof(text), "{\"photos\":%ld,\"unreadable\":%ld,\"cut_off\":%ld,\"left_out\":%ld}",
        (long)r->drawn, (long)r->unreadable, (long)r->cut_off, (long)(r->found - r->drawn)
    );
    put_u16(e, 0xFFFE);
    put_u16(e, 2 + strlen(text));
    put_text(e, text);
}

/// @brief Draw and write the whole mosaic to the open file.
/// @return 0, or a negative LFS error code.
static int32_t write_mosaic(
    lfs_file_t *file, work_t *work, const args_t *args, uint32_t start_ms, result_t *r
) {
    encoder_t *e = &work->encoder;
    uint8_t *row_buf = work->row_buf;
    memset(e, 0, sizeof(*e));
    init_encoder(e, args->quality);
    e->out = row_buf;
    e->out_size = ROW_BUF_SIZE;
    r->rows = (r->photo_count + 1 + COLS - 1) / COLS;
    put_u16(e, 0xFFD8);
    put_exif(e, args, work->names, r->photo_count);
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
            }

            if (name != NULL && !out_of_time) {
                draw_photo(work, args, name, r);
                r->drawn++;
            } else {
                clear_cell(&work->cell);
                if (i < 0) {
                    draw_title(&work->cell, work->names, r->photo_count);
                }
            }

            const uint32_t cell_start = e->out_len;
            for (int32_t attempt = 0; attempt < 2; attempt++) {
                for (int32_t strip = 0; strip < CELL_MCU_ROWS; strip++) {
                    strip_start[col][strip] = e->out_len;
                    encode_cell_strip(e, &work->cell, strip);
                }
                if (e->out_len + (COLS - 1 - col) * BLANK_CELL_MAX_BYTES <= ROW_BUF_SIZE) {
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
    if (err < 0) {
        return err;
    }
    e->out_len = 0;
    put_counts_comment(e, r);
    put_u16(e, 0xFFD9);
    return write_out(file, row_buf, e->out_len, r);
}

/// @brief Make the mosaic, and write the response. Doesn't allocate or free anything.
/// @return 0 on success, >0 on error.
static uint8_t make_mosaic(
    const args_t *args, work_t *work, uint32_t start_ms, char *response_buf, unsigned short response_buf_len
) {
    result_t r = {0};
    int32_t err = find_photos(args, work->names, &r);
    if (err < 0) {
        snprintf(response_buf, response_buf_len, "%s error: can't list %s (%ld)", BLOB_NAME, args->dir, (long)err);
        return 1;
    }
    if (r.photo_count == 0) {
        snprintf(response_buf, response_buf_len, "%s error: no photos in %s", BLOB_NAME, args->dir);
        return 2;
    }

    lfs_file_t file;
    err = lfs_file_open(&LFS_filesystem, &file, args->out_path, LFS_O_WRONLY | LFS_O_CREAT | LFS_O_EXCL);
    if (err < 0) {
        snprintf(
            response_buf, response_buf_len, "%s error: can't create %s (%ld%s)",
            BLOB_NAME, args->out_path, (long)err, (err == LFS_ERR_EXIST) ? ": it exists" : ""
        );
        return 3;
    }
    err = write_mosaic(&file, work, args, start_ms, &r);
    const int32_t close_err = lfs_file_close(&LFS_filesystem, &file);
    if (err == 0) {
        err = close_err;
    }
    if (err < 0) {
        // If this fails too, the first error is the one to report.
        (void)lfs_remove(&LFS_filesystem, args->out_path);
    }

    const int32_t last = (r.drawn > 0) ? r.drawn - 1 : 0;
    snprintf(
        response_buf, response_buf_len,
        "{\"action\":\"%s\",\"out\":\"%s\",\"result\":%ld,\"photos\":%ld,\"unreadable\":%ld,\"cut_off\":%ld,"
        "\"left_out\":%ld,\"first\":\"%.17s\",\"last\":\"%.17s\",\"rows\":%ld,\"bytes\":%lu,\"ms\":%lu}",
        BLOB_NAME, args->out_path, (long)err, (long)r.drawn, (long)r.unreadable, (long)r.cut_off,
        (long)(r.found - r.drawn), work->names[0], work->names[last], (long)r.rows,
        (unsigned long)r.bytes, (unsigned long)(TIME_uptime_ms_from_tim6 - start_ms)
    );
    return (err < 0) ? 4 : 0;
}

/// @brief Entry point of the blob. See the top of this file for the arguments and response.
/// @return 0 on success, >0 on error.
__attribute__((used, section(".text.entry")))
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

    // The only allocation. Nothing may return between here and vPortFree().
    work_t *work = (work_t *)pvPortMalloc(sizeof(work_t));
    if (work == NULL) {
        snprintf(
            response_buf, response_buf_len, "%s error: pvPortMalloc failed (%lu bytes)",
            BLOB_NAME, (unsigned long)sizeof(work_t)
        );
        return 137;
    }
    const uint8_t result = make_mosaic(&args, work, start_ms, response_buf, response_buf_len);
    vPortFree(work);
    return result;
}
