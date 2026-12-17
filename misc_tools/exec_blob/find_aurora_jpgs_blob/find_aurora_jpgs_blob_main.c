// This is a blob (executable) that lists every file under a directory in LFS (recursively), and
// scores each `.jpg` for how likely it is to show aurora (green, red/pink, or blue/purple light on
// a dark night image).
//
// Motivation: Some night photos (from camera_capture_v2) show aurora, but only after a hard
// contrast stretch shows the faint colour. Downlinking every photo to look is slow; this finds the
// ones worth downlinking.
//
// Args Format: <dir_path>  or  <dir_path>;kwarg1=val;kwarg2=val
// - dir_path: directory to list (e.g., "camera"). Use "/" for the whole filesystem.
// Supported kwargs:
//  - skip: Leave out the first N files (to get the next page; see "next"). Default: 0.
//  - min_blocks: Blocks of one aurora colour needed to flag a .jpg as aurora. Default: 60.
//  - min_luma: Dimmest block (0-255 luma) counted as lit; the camera's night black level is ~14.
//      Default: 15.
//  - max_mean_luma: Brightest whole-image mean luma (0-255) that's flagged; daytime photos and
//      sun glare (mean 70-115) are blue or pink all over. Default: 40.
//
// Response Format (JSON):
// {"action":"find_aurora_jpgs_v1","dir":"camera","min_luma":15,"max_mean_luma":40,
//  "min_blocks":60,"skip":0,"files":[["camera/2026-12/a.jpg",6387,18,782,0,0,1],
//  ["camera/2026-12/a.img",13000],["camera/2026-12/b.jpg",6387,-3],...],"aurora_count":N,"next":38}
// Each file is one of:
//  - [path, size]: not a .jpg.
//  - [path, size, err]: a .jpg that couldn't be scored. -2: an LFS error reading it. -3: not a
//      readable baseline colour JPEG.
//  - [path, size, mean_luma, green, red, blue, aurora]: the image's mean luma (0-255), and its
//      number of lit 16x16-pixel blocks of each colour (see below). aurora is 1 if
//      mean_luma <= max_mean_luma and any colour has at least min_blocks blocks.
// "next" is the `skip` value to get the rest (null when every file was listed). A page ends when
// the response buffer is full, or after MAX_RUN_TIME_MS. "lfs_err" is added if listing failed.
//
// Usage Example:
// After uplinking the blob as "blobs/find_aurora_jpgs_v1.blob", run:
// CTS1+exec_blob_from_fs(blobs/find_aurora_jpgs_v1.blob,0,camera)!
// CTS1+exec_blob_from_fs(blobs/find_aurora_jpgs_v1.blob,0,camera;skip=33;min_blocks=100)!
//
// How a .jpg is scored:
// Only the DC (average) coefficient of each 8x8 block is used (the AC coefficients are Huffman-
// decoded only to skip them; there's no IDCT), which gives each 16x16 MCU's mean Y, Cb, and Cr.
// A block counts if it's lit (min_luma <= Y < 200) and tinted (Cb and Cr relative to 128):
//  - green (557.7 nm oxygen):         Cr <= -1.5 and Cb < 0.5
//  - red to pink/magenta (630 nm O):  Cr >= 1.5 and Cb > -0.5 Cr
//  - blue to purple (427.8 nm N2+):   Cb >= 1.5 and Cr < 1.5
// The camera's noise speckle is grey, and sodium city lights are orange/yellow (Cr > 0 but
// Cb <= -0.5 Cr), so neither counts.
// Tuned on 87 downlinked 640x480 photos (Dec 2026), which only had green aurora: aurora scored
// 60-780 green blocks, and dark frames with only noise or city lights scored at most ~55 green,
// 40 red, and 13 blue. Red/pink and blue/purple were only checked on synthetic bands (faint
// coloured bands added to a real dark frame: each scored ~190, orange and grey ones under 10).
// Thin arcs (near the limb) can score as low as 13, and city lights under a diffuse green cast
// (airglow?) scored up to 660, so the score ranks photos to look at; check them by eye
// (downlink and contrast-stretch them).
//
// Notes:
// 1. Only baseline (SOF0/SOF1) JPEGs without restart markers are scored (as camera_capture_v2
//    writes). A cut-off JPEG is scored on what's there.
// 2. Directories are listed up to MAX_DEPTH deep; deeper ones, and paths longer than
//    LFS_MAX_PATH_LENGTH, are left out.

#include <stdint.h>
#include <stdbool.h>
#include <stdarg.h>

#include "../lfs.h"

#define LFS_MAX_PATH_LENGTH 200

static const char ARG_DELIM = ';';
static const char KWARG_DELIM = '=';
static const char *BLOB_NAME = "find_aurora_jpgs_v1";

#define DEFAULT_MIN_BLOCKS 60
#define DEFAULT_MIN_LUMA 15
#define DEFAULT_MAX_MEAN_LUMA 40
#define MAX_DEPTH 4
#define MAX_RUN_TIME_MS 40000 // Limits how long the telecommand executor is blocked.
// The STM32 IWDG must be petted at least every 16 s, and no more often than every 200 ms.
#define WATCHDOG_PET_INTERVAL_MS 2000
// Room kept at the end of the response for its tail (`],"aurora_count":N,"next":N,"lfs_err":N}`).
#define RESPONSE_TAIL_RESERVE 64

#define READ_BUFFER_SIZE 256

// Global variables defined in the firmware ELF (CTS-SAT-1_FW_rc3.elf).
extern lfs_t LFS_filesystem;
extern uint8_t LFS_is_lfs_mounted;
extern volatile uint32_t TIME_uptime_ms_from_tim6;
extern volatile uint32_t STM32_watchdog_uptime_last_pet_ms;

extern int snprintf(char *buf, unsigned int size, const char *fmt, ...);
extern int vsnprintf(char *buf, unsigned int size, const char *fmt, va_list args);
extern int strlen(const char *s);
extern void STM32_pet_watchdog(void);

// lfs_file_* and lfs_dir_* are declared in lfs.h; their definitions are resolved against the
// firmware ELF at link time.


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
static int32_t parse_int(const char *s, bool *ok) {
    uint32_t result = 0;
    *ok = (s[0] != '\0');
    for (; *s != '\0'; s++) {
        if (*s < '0' || *s > '9') {
            *ok = false;
            return 0;
        }
        result = result * 10 + (*s - '0');
    }
    return (int32_t)result;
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
static bool parse_kwarg(char *token, const char **key_out, uint32_t *value_out) {
    uint16_t i = 0;
    while (token[i] != '\0' && token[i] != KWARG_DELIM) i++;
    if (token[i] != KWARG_DELIM) return false;

    token[i] = '\0';
    *key_out = token;

    bool ok;
    const int32_t value = parse_int(&token[i + 1], &ok);
    if (!ok || value <= 0) return false;
    *value_out = (uint32_t)value;
    return true;
}

/// @brief Appends to a response buffer, tracking the position.
/// @note Anything that doesn't fit is silently cut off at the end of the buffer.
typedef struct {
    char *buf;
    uint16_t size;
    uint16_t pos;
} response_writer_t;

static void response_append(response_writer_t *w, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    const int written = vsnprintf(&w->buf[w->pos], w->size - w->pos, fmt, args);
    va_end(args);

    w->pos += written;
    if (w->pos >= w->size) w->pos = w->size - 1; // Full (vsnprintf null-terminated it).
}

static void pet_watchdog_if_due(void) {
    if (TIME_uptime_ms_from_tim6 - STM32_watchdog_uptime_last_pet_ms >= WATCHDOG_PET_INTERVAL_MS) {
        STM32_pet_watchdog();
    }
}

// ==================== JPEG DC-only decoding ====================

#define JPEG_ERR_LFS -2
#define JPEG_ERR_UNREADABLE -3

/// @brief A canonical Huffman table (JPEG spec Annex C/F.2.2.3 decoding procedure).
typedef struct {
    uint8_t vals[256];
    int32_t maxcode[17]; // Indexed by code length (1-16); -1 if no codes of that length.
    uint16_t mincode[17];
    uint16_t valptr[17];
} huffman_table_t;

typedef struct {
    uint8_t id;
    uint8_t h, v;      // Sampling factors (blocks per MCU, across and down).
    uint8_t tq;        // Quantization table.
    uint8_t td, ta;    // DC and AC Huffman tables.
    int32_t dc_pred;   // Previous block's DC coefficient.
} jpeg_component_t;

typedef struct {
    lfs_file_t *file;
    uint8_t buf[READ_BUFFER_SIZE];
    int32_t buf_len;
    int32_t buf_pos;
    int32_t lfs_err;

    uint32_t bits;
    uint8_t bit_count;
    bool data_ended; // Hit a marker (EOI) or the end of the file in the entropy-coded data.

    huffman_table_t dc_tables[2];
    huffman_table_t ac_tables[2];
    uint8_t defined_tables; // Bits 0-1: DC tables, bits 2-3: AC tables.
    uint16_t q0[4]; // Each quantization table's DC entry.

    uint16_t width, height;
    uint8_t component_count;
    jpeg_component_t comps[3];
} jpeg_decoder_t;

/// @return The next byte of the file, or -1 at the end of the file (or on an LFS error).
static int32_t read_byte(jpeg_decoder_t *j) {
    if (j->buf_pos >= j->buf_len) {
        if (j->buf_len < 0) return -1; // Already ended.
        j->buf_len = lfs_file_read(&LFS_filesystem, j->file, j->buf, READ_BUFFER_SIZE);
        j->buf_pos = 0;
        if (j->buf_len <= 0) {
            if (j->buf_len < 0) j->lfs_err = j->buf_len;
            j->buf_len = -1;
            return -1;
        }
    }
    return j->buf[j->buf_pos++];
}

/// @return The next big-endian 16-bit value, or -1 at the end of the file.
static int32_t read_u16(jpeg_decoder_t *j) {
    const int32_t hi = read_byte(j);
    const int32_t lo = read_byte(j);
    return (hi < 0 || lo < 0) ? -1 : ((hi << 8) | lo);
}

static bool skip_bytes(jpeg_decoder_t *j, int32_t count) {
    for (; count > 0; count--) {
        if (read_byte(j) < 0) return false;
    }
    return true;
}

/// @brief Read a DHT segment's tables (`length` bytes, after the length field).
static bool read_huffman_tables(jpeg_decoder_t *j, int32_t length) {
    while (length > 0) {
        const int32_t class_and_id = read_byte(j);
        if (class_and_id < 0 || (class_and_id & 0x0f) > 1 || (class_and_id >> 4) > 1) return false;
        const bool is_ac = (class_and_id >> 4) == 1;
        huffman_table_t *t = is_ac ? &j->ac_tables[class_and_id & 1] : &j->dc_tables[class_and_id & 1];

        uint8_t counts[17];
        uint16_t total = 0;
        for (uint8_t len = 1; len <= 16; len++) {
            const int32_t c = read_byte(j);
            if (c < 0) return false;
            counts[len] = c;
            total += c;
        }
        if (total > 256) return false;
        for (uint16_t i = 0; i < total; i++) {
            const int32_t v = read_byte(j);
            if (v < 0) return false;
            t->vals[i] = v;
        }

        // Canonical codes: each length's codes follow on from the last length's, shifted left.
        uint16_t code = 0;
        uint16_t k = 0;
        for (uint8_t len = 1; len <= 16; len++) {
            t->valptr[len] = k;
            t->mincode[len] = code;
            code += counts[len];
            k += counts[len];
            t->maxcode[len] = counts[len] ? (int32_t)code - 1 : -1;
            code <<= 1;
        }
        j->defined_tables |= 1u << ((is_ac ? 2 : 0) + (class_and_id & 1));
        length -= 17 + total;
    }
    return length == 0;
}

/// @brief Read a DQT segment, keeping each table's DC entry.
static bool read_quantization_tables(jpeg_decoder_t *j, int32_t length) {
    while (length > 0) {
        const int32_t precision_and_id = read_byte(j);
        if (precision_and_id < 0) return false;
        const bool is_16_bit = (precision_and_id >> 4) != 0;
        const int32_t q0 = is_16_bit ? read_u16(j) : read_byte(j);
        if (q0 < 0 || !skip_bytes(j, 63 * (is_16_bit ? 2 : 1))) return false;
        j->q0[precision_and_id & 3] = q0;
        length -= 1 + 64 * (is_16_bit ? 2 : 1);
    }
    return length == 0;
}

static bool read_frame_header(jpeg_decoder_t *j) {
    if (read_byte(j) != 8) return false; // Sample precision.
    const int32_t height = read_u16(j);
    const int32_t width = read_u16(j);
    const int32_t count = read_byte(j);
    if (height <= 0 || width <= 0 || count != 3) return false; // Colour images only.
    j->height = height;
    j->width = width;
    j->component_count = count;
    for (uint8_t i = 0; i < count; i++) {
        jpeg_component_t *c = &j->comps[i];
        const int32_t id = read_byte(j);
        const int32_t sampling = read_byte(j);
        const int32_t tq = read_byte(j);
        if (id < 0 || sampling < 0 || tq < 0 || tq > 3) return false;
        c->id = id;
        c->h = sampling >> 4;
        c->v = sampling & 0x0f;
        c->tq = tq;
        if (c->h < 1 || c->h > 2 || c->v < 1 || c->v > 2) return false;
    }
    // Chroma must be one block per MCU (4:2:0, 4:2:2, or 4:4:4).
    return j->comps[1].h == 1 && j->comps[1].v == 1 && j->comps[2].h == 1 && j->comps[2].v == 1;
}

static bool read_scan_header(jpeg_decoder_t *j) {
    if (j->component_count != 3 || read_byte(j) != 3) return false; // Interleaved scans only.
    for (uint8_t i = 0; i < 3; i++) {
        const int32_t id = read_byte(j);
        const int32_t tables = read_byte(j);
        if (id != j->comps[i].id || tables < 0) return false;
        j->comps[i].td = tables >> 4;
        j->comps[i].ta = tables & 0x0f;
        if (j->comps[i].td > 1 || j->comps[i].ta > 1) return false;
        if (!(j->defined_tables & (1u << j->comps[i].td))) return false;
        if (!(j->defined_tables & (1u << (2 + j->comps[i].ta)))) return false;
    }
    return skip_bytes(j, 3); // Spectral selection and successive approximation (fixed in baseline).
}

/// @brief Read the markers up to the start of the entropy-coded data.
static bool read_headers(jpeg_decoder_t *j) {
    if (read_byte(j) != 0xFF || read_byte(j) != 0xD8) return false; // SOI
    bool have_frame = false;
    while (true) {
        if (read_byte(j) != 0xFF) return false;
        int32_t marker;
        do {
            marker = read_byte(j); // 0xFF fill bytes may come before a marker.
        } while (marker == 0xFF);
        if (marker < 0 || marker == 0xD9) return false; // End of file or EOI, before any scan.
        if (marker == 0x01 || (marker >= 0xD0 && marker <= 0xD8)) continue; // No length.

        const int32_t length = read_u16(j) - 2;
        if (length < 0) return false;

        bool ok;
        switch (marker) {
            case 0xC0: case 0xC1: ok = read_frame_header(j); have_frame = ok; break;
            case 0xC4: ok = read_huffman_tables(j, length); break;
            case 0xDB: ok = read_quantization_tables(j, length); break;
            case 0xDD: ok = (read_u16(j) == 0); break; // Restart markers aren't supported.
            case 0xDA: return have_frame && read_scan_header(j);
            default:
                // Other SOFn (progressive, lossless, arithmetic) aren't supported.
                if (marker >= 0xC2 && marker <= 0xCF && marker != 0xC4 && marker != 0xC8 && marker != 0xCC) {
                    return false;
                }
                ok = skip_bytes(j, length); // APPn (EXIF), COM, etc.
                break;
        }
        if (!ok) return false;
    }
}

/// @brief The next `count` (0-16) bits of entropy-coded data. Past its end, zeros.
static uint32_t get_bits(jpeg_decoder_t *j, uint8_t count) {
    while (j->bit_count < count) {
        int32_t byte = 0;
        if (!j->data_ended) {
            byte = read_byte(j);
            if (byte == 0xFF) {
                // 0xFF00 is a stuffed 0xFF; anything else is a marker (EOI, as there's no DRI).
                if (read_byte(j) != 0x00) byte = -1;
            }
            if (byte < 0) {
                j->data_ended = true;
                byte = 0;
            }
        }
        j->bits = (j->bits << 8) | (uint32_t)byte;
        j->bit_count += 8;
    }
    j->bit_count -= count;
    return (j->bits >> j->bit_count) & ((1u << count) - 1);
}

/// @return The next Huffman-coded value, or -1 if no code matches.
static int32_t decode_huffman(jpeg_decoder_t *j, const huffman_table_t *t) {
    int32_t code = get_bits(j, 1);
    for (uint8_t len = 1; len <= 16; len++) {
        if (code <= t->maxcode[len]) {
            return t->vals[t->valptr[len] + code - t->mincode[len]];
        }
        code = (code << 1) | get_bits(j, 1);
    }
    return -1;
}

/// @brief An `size`-bit value's sign extension (JPEG spec F.2.2.1 EXTEND).
static int32_t extend(uint32_t value, uint8_t size) {
    if (size == 0) return 0;
    return (value < (1u << (size - 1))) ? (int32_t)value - (1 << size) + 1 : (int32_t)value;
}

/// @brief Decode one 8x8 block, skipping its AC coefficients.
/// @param[out] dc The block's (dequantization-free) DC coefficient.
static bool decode_block(jpeg_decoder_t *j, jpeg_component_t *c, int32_t *dc) {
    const int32_t dc_size = decode_huffman(j, &j->dc_tables[c->td]);
    if (dc_size < 0 || dc_size > 11) return false;
    c->dc_pred += extend(get_bits(j, dc_size), dc_size);
    *dc = c->dc_pred;

    const huffman_table_t *ac = &j->ac_tables[c->ta];
    for (uint8_t k = 1; k < 64;) {
        const int32_t run_size = decode_huffman(j, ac);
        if (run_size < 0) return false;
        const uint8_t run = run_size >> 4;
        const uint8_t size = run_size & 0x0f;
        if (size == 0) {
            if (run != 15) break; // End of block.
            k += 16;              // A run of 16 zeros.
        } else {
            get_bits(j, size);
            k += run + 1;
        }
    }
    return true;
}

/// @brief A JPEG's score: its mean luma, and its count of lit blocks of each aurora colour.
typedef struct {
    int32_t mean_luma;
    int32_t green; // Green (557.7 nm oxygen): the usual aurora.
    int32_t red;   // Red to pink/magenta (630 nm oxygen; mixed with blue N2+).
    int32_t blue;  // Blue to purple (427.8 nm N2+).
} jpeg_score_t;

/// @brief Score the JPEG at `path`: count its lit 16x16 blocks (MCUs) of each aurora colour.
/// @return 0, JPEG_ERR_LFS, or JPEG_ERR_UNREADABLE.
static int32_t score_jpeg(const char *path, uint8_t min_luma, jpeg_score_t *score) {
    jpeg_decoder_t j = {0};
    lfs_file_t file;
    if (lfs_file_open(&LFS_filesystem, &file, path, LFS_O_RDONLY) < 0) return JPEG_ERR_LFS;
    j.file = &file;

    int32_t result = JPEG_ERR_UNREADABLE;
    if (read_headers(&j)) {
        jpeg_component_t *y = &j.comps[0];
        const uint8_t y_blocks = y->h * y->v;
        const uint32_t mcus_across = (j.width + 8 * y->h - 1) / (8 * y->h);
        const uint32_t mcus_down = (j.height + 8 * y->v - 1) / (8 * y->v);
        // A DC coefficient is 8x the block's mean (level-shifted by -128), before dequantization.
        const float y_scale = (float)j.q0[y->tq] / (8.0f * y_blocks);
        const float cb_scale = (float)j.q0[j.comps[1].tq] / 8.0f;
        const float cr_scale = (float)j.q0[j.comps[2].tq] / 8.0f;

        float luma_sum = 0.0f;
        uint32_t m = 0;
        for (; m < mcus_across * mcus_down && !j.data_ended; m++) {
            int32_t y_sum = 0;
            int32_t dc;
            bool ok = true;
            for (uint8_t b = 0; b < y_blocks && ok; b++) {
                ok = decode_block(&j, y, &dc);
                y_sum += dc;
            }
            int32_t cb_dc = 0;
            int32_t cr_dc = 0;
            ok = ok && decode_block(&j, &j.comps[1], &cb_dc) && decode_block(&j, &j.comps[2], &cr_dc);
            if (!ok) break; // Corrupt data: keep the counts so far.

            const float luma = 128.0f + (float)y_sum * y_scale;
            const float cb = (float)cb_dc * cb_scale; // Blue (+) to yellow (-).
            const float cr = (float)cr_dc * cr_scale; // Red (+) to green (-).
            luma_sum += luma;
            // 1.5 is under one quantization step (~2) of the camera's chroma DC, so the faintest
            // tint counts. Sodium city lights (orange/yellow: cb <= -0.5 cr) and grey noise don't.
            if (luma >= (float)min_luma - 0.5f && luma < 200.0f) {
                if (cr <= -1.5f && cb < 0.5f) score->green++;
                else if (cr >= 1.5f && cb > -0.5f * cr) score->red++;
                else if (cb >= 1.5f && cr < 1.5f) score->blue++;
            }
            if ((m & 0xff) == 0) pet_watchdog_if_due();
        }
        score->mean_luma = (m > 0) ? (int32_t)(luma_sum / (float)m + 0.5f) : 0;
        result = 0;
    }
    if (j.lfs_err < 0) result = JPEG_ERR_LFS;
    lfs_file_close(&LFS_filesystem, &file);
    return result;
}

// ==================== Directory listing ====================

typedef struct {
    char path[LFS_MAX_PATH_LENGTH];
    uint16_t path_len;
    struct lfs_info info;
    response_writer_t *w;
    uint32_t skip;
    uint32_t min_blocks;
    uint8_t min_luma;
    uint8_t max_mean_luma;
    uint32_t file_index;    // Files seen so far (including skipped ones).
    uint32_t listed_count;
    uint32_t aurora_count;
    bool stopped;           // Out of room or time: `file_index` is the next page's `skip`.
    uint32_t start_ms;
} walk_state_t;

static bool has_jpg_extension(const char *path, uint16_t len) {
    if (len < 4) return false;
    const char *ext = &path[len - 4];
    return ext[0] == '.' && (ext[1] | 0x20) == 'j' && (ext[2] | 0x20) == 'p' && (ext[3] | 0x20) == 'g';
}

/// @brief List the file at `s->path`, scoring it if it's a .jpg.
static void list_file(walk_state_t *s, uint32_t size) {
    if (s->file_index < s->skip) {
        s->file_index++;
        return;
    }
    if (TIME_uptime_ms_from_tim6 - s->start_ms > MAX_RUN_TIME_MS) {
        s->stopped = true;
        return;
    }
    pet_watchdog_if_due();

    // Rows: [path,size] (not a .jpg), [path,size,err], or
    // [path,size,mean_luma,green,red,blue,aurora].
    const char *sep = (s->listed_count == 0) ? "" : ",";
    char row[LFS_MAX_PATH_LENGTH + 64];
    int row_len;
    bool is_aurora = false;
    jpeg_score_t score = {0};
    const int32_t result = has_jpg_extension(s->path, s->path_len)
        ? score_jpeg(s->path, s->min_luma, &score)
        : 1;
    if (result == 1) {
        row_len = snprintf(row, sizeof(row), "%s[\"%s\",%lu]", sep, s->path, (unsigned long)size);
    } else if (result < 0) {
        row_len = snprintf(
            row, sizeof(row), "%s[\"%s\",%lu,%ld]", sep, s->path, (unsigned long)size, (long)result
        );
    } else {
        // Daytime photos and sun glare are bright and blue/pink all over: only dark frames count.
        const int32_t most = (score.green > score.red)
            ? ((score.green > score.blue) ? score.green : score.blue)
            : ((score.red > score.blue) ? score.red : score.blue);
        is_aurora = score.mean_luma <= s->max_mean_luma && most >= (int32_t)s->min_blocks;
        row_len = snprintf(
            row, sizeof(row), "%s[\"%s\",%lu,%ld,%ld,%ld,%ld,%d]", sep, s->path, (unsigned long)size,
            (long)score.mean_luma, (long)score.green, (long)score.red, (long)score.blue, is_aurora
        );
    }
    if (s->w->pos + row_len + RESPONSE_TAIL_RESERVE >= s->w->size) {
        s->stopped = true;
        return;
    }
    response_append(s->w, "%s", row);
    s->listed_count++;
    s->aurora_count += is_aurora;
    s->file_index++;
}

/// @brief List every file in the directory at `s->path` (recursively).
/// @return 0, or a negative LFS error code.
static int32_t walk_dir(walk_state_t *s, uint8_t depth) {
    lfs_dir_t dir;
    const int32_t open_result = lfs_dir_open(&LFS_filesystem, &dir, s->path_len ? s->path : "/");
    if (open_result < 0) return open_result;

    const uint16_t dir_len = s->path_len;
    int32_t result = 0;
    while (!s->stopped && (result = lfs_dir_read(&LFS_filesystem, &dir, &s->info)) > 0) {
        const char *name = s->info.name;
        if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'))) continue;
        if (s->info.type == LFS_TYPE_DIR && depth + 1 >= MAX_DEPTH) continue;

        // Append "/name" (or just "name" at the root) to the path.
        const int name_len = strlen(name);
        if (dir_len + 1 + name_len >= LFS_MAX_PATH_LENGTH) continue;
        uint16_t pos = dir_len;
        if (pos > 0) s->path[pos++] = '/';
        for (int i = 0; i <= name_len; i++) s->path[pos + i] = name[i]; // With the null.
        s->path_len = pos + name_len;

        if (s->info.type == LFS_TYPE_DIR) {
            result = walk_dir(s, depth + 1);
        } else {
            list_file(s, s->info.size);
        }
        s->path_len = dir_len;
        s->path[dir_len] = '\0';
        if (result < 0) break;
    }
    lfs_dir_close(&LFS_filesystem, &dir);
    return (result < 0) ? result : 0;
}


__attribute__((used, section(".text.entry")))
uint8_t blob_main(
    const char *args_str,
    char *response_buf, unsigned short response_buf_len
) {
    const uint16_t args_str_len = strlen(args_str);
    uint16_t pos = 0;

    walk_state_t s = {0};
    pos = parse_token(args_str, pos, args_str_len, s.path, sizeof(s.path));

    // "/", "camera/" and "/camera" are all fine: keep the "camera/sub" form, without slashes at
    // either end (an empty path is the root).
    uint16_t start = 0;
    while (s.path[start] == '/') start++;
    uint16_t len = 0;
    while (s.path[start + len] != '\0') {
        s.path[len] = s.path[start + len];
        len++;
    }
    while (len > 0 && s.path[len - 1] == '/') len--;
    s.path[len] = '\0';
    s.path_len = len;

    if (len == 0 && start == 0) {
        snprintf(response_buf, response_buf_len, "%s error: missing dir_path arg!", BLOB_NAME);
        return 135;
    }

    s.min_blocks = DEFAULT_MIN_BLOCKS;
    uint32_t min_luma = DEFAULT_MIN_LUMA;
    uint32_t max_mean_luma = DEFAULT_MAX_MEAN_LUMA;

    // Parse kwargs.
    while (pos < args_str_len) {
        char kwarg_token[48];
        pos = parse_token(args_str, pos, args_str_len, kwarg_token, sizeof(kwarg_token));
        if (kwarg_token[0] == '\0') continue; // Tolerate empty tokens (e.g., trailing ';').

        const char *key;
        uint32_t value;
        if (!parse_kwarg(kwarg_token, &key, &value)) {
            snprintf(
                response_buf, response_buf_len,
                "%s error: invalid kwarg '%s' (need key=positive_int)",
                BLOB_NAME, kwarg_token
            );
            return 136;
        }

        if (str_equal(key, "skip")) {
            s.skip = value;
        }
        else if (str_equal(key, "min_blocks")) {
            s.min_blocks = value;
        }
        else if (str_equal(key, "max_mean_luma") && value <= 255) {
            max_mean_luma = value;
        }
        else if (str_equal(key, "min_luma") && value <= 255) {
            min_luma = value;
        }
        else {
            snprintf(
                response_buf, response_buf_len,
                "%s error: unknown kwarg '%s' (or out of range)",
                BLOB_NAME, key
            );
            return 137;
        }
    }
    s.min_luma = min_luma;
    s.max_mean_luma = max_mean_luma;

    if (!LFS_is_lfs_mounted) {
        snprintf(response_buf, response_buf_len, "%s error: LFS not mounted", BLOB_NAME);
        return 138;
    }

    response_writer_t w = { .buf = response_buf, .size = response_buf_len, .pos = 0 };
    s.w = &w;
    s.start_ms = TIME_uptime_ms_from_tim6;

    response_append(
        &w,
        "{\"action\":\"%s\",\"dir\":\"%s\",\"min_luma\":%lu,\"max_mean_luma\":%lu,\"min_blocks\":%lu,"
        "\"skip\":%lu,\"files\":[",
        BLOB_NAME, s.path_len ? s.path : "/", (unsigned long)min_luma, (unsigned long)max_mean_luma,
        (unsigned long)s.min_blocks, (unsigned long)s.skip
    );
    const int32_t result = walk_dir(&s, 0);
    response_append(&w, "],\"aurora_count\":%lu,\"next\":", (unsigned long)s.aurora_count);
    if (s.stopped) {
        response_append(&w, "%lu", (unsigned long)s.file_index);
    } else {
        response_append(&w, "null");
    }
    if (result < 0) response_append(&w, ",\"lfs_err\":%ld", (long)result);
    response_append(&w, "}");

    return (result < 0) ? 1 : 0;
}
