// Thumbnail mosaic of the camera's JPEGs: the part shared by the blob and the host prototype.
//
// Each 640x480 photo becomes an 80x60 thumbnail, made of its JPEG's DC (8x8 block average)
// coefficients, so nothing is inverse transformed. The JPEG reading is from Parker's
// find_aurora_jpgs_v1 blob.
//
// The mosaic is itself a JPEG of 80x64 cells. A restart marker follows every cell's width, so:
//  - Each 16-line strip of each cell is coded on its own. Photos are read one at a time, and only
//    one uncompressed cell is held in memory.
//  - A lost downlink packet damages only the strips it carried, not the rest of the mosaic.
//
// The includer defines the type `mosaic_file_t`, and
// `static int32_t mosaic_read(mosaic_file_t *file, uint8_t *buf, int32_t size)`, which returns the
// bytes read (0 at the end of the file, negative on an error). It also declares memcpy, memset, strchr and strlen.

#ifndef INCLUDE_GUARD__PHOTO_MOSAIC_CORE_H
#define INCLUDE_GUARD__PHOTO_MOSAIC_CORE_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#define CELL_W 80
#define CELL_H 64
#define THUMB_H 60
#define CELL_MCUS_ACROSS (CELL_W / 16)
#define CELL_MCU_ROWS (CELL_H / 16)
#define MOSAIC_READ_BUFFER_SIZE 256

typedef struct {
    uint8_t y[CELL_H][CELL_W];
    uint8_t cb[CELL_H / 2][CELL_W / 2];
    uint8_t cr[CELL_H / 2][CELL_W / 2];
} cell_t;

// ==================== Reading a photo's DC coefficients ====================

typedef struct {
    uint8_t vals[256];
    uint16_t short_codes[256]; // For codes up to 8 bits, indexed by the next 8 bits: length << 8 | value. Else 0.
    int32_t maxcode[17]; // Indexed by code length (1-16); -1 if no codes of that length.
    uint16_t mincode[17];
    uint16_t valptr[17];
} huffman_table_t;

typedef struct {
    uint8_t id;
    uint8_t h, v;
    uint8_t tq;
    uint8_t td, ta;
    int32_t dc_pred;
} jpeg_component_t;

typedef struct {
    mosaic_file_t *file;
    uint8_t buf[MOSAIC_READ_BUFFER_SIZE];
    int32_t buf_len;
    int32_t buf_pos;

    uint32_t bits;
    uint8_t bit_count;
    bool data_ended;

    huffman_table_t dc_tables[2];
    huffman_table_t ac_tables[2];
    uint8_t defined_tables; // Bits 0-1: DC tables, bits 2-3: AC tables.
    uint16_t q0[4];         // Each quantization table's DC entry.

    uint16_t width, height;
    jpeg_component_t comps[3];
} jpeg_decoder_t;

/// @brief Read the next byte of the photo.
/// @return The byte, or -1 at the end of the file or on a read error.
static int32_t read_byte(jpeg_decoder_t *j) {
    if (j->buf_pos >= j->buf_len) {
        if (j->buf_len < 0) {
            return -1;
        }
        j->buf_len = mosaic_read(j->file, j->buf, MOSAIC_READ_BUFFER_SIZE);
        j->buf_pos = 0;
        if (j->buf_len <= 0) {
            j->buf_len = -1;
            return -1;
        }
    }
    return j->buf[j->buf_pos++];
}

/// @brief Read the next two bytes of the photo, as a big-endian number.
/// @return The number, or -1 at the end of the file or on a read error.
static int32_t read_u16(jpeg_decoder_t *j) {
    const int32_t hi = read_byte(j);
    const int32_t lo = read_byte(j);
    return (hi < 0 || lo < 0) ? -1 : ((hi << 8) | lo);
}

/// @brief Skip the next `count` bytes of the photo.
/// @return false if the file ends first.
static bool skip_bytes(jpeg_decoder_t *j, int32_t count) {
    for (; count > 0; count--) {
        if (read_byte(j) < 0) {
            return false;
        }
    }
    return true;
}

/// @brief Read a DHT segment's tables into the decoder.
/// @param length Bytes in the segment, after its length field.
/// @return false if it's invalid or cut off.
static bool read_huffman_tables(jpeg_decoder_t *j, int32_t length) {
    while (length > 0) {
        const int32_t class_and_id = read_byte(j);
        if (class_and_id < 0 || (class_and_id & 0x0f) > 1 || (class_and_id >> 4) > 1) {
            return false;
        }
        const bool is_ac = (class_and_id >> 4) == 1;
        huffman_table_t *t = is_ac ? &j->ac_tables[class_and_id & 1] : &j->dc_tables[class_and_id & 1];

        uint8_t counts[17];
        uint16_t total = 0;
        for (uint8_t len = 1; len <= 16; len++) {
            const int32_t c = read_byte(j);
            if (c < 0) {
                return false;
            }
            counts[len] = c;
            total += c;
        }
        if (total > 256) {
            return false;
        }
        for (uint16_t i = 0; i < total; i++) {
            const int32_t v = read_byte(j);
            if (v < 0) {
                return false;
            }
            t->vals[i] = v;
        }

        uint16_t code = 0;
        uint16_t k = 0;
        memset(t->short_codes, 0, sizeof(t->short_codes));
        for (uint8_t len = 1; len <= 16; len++) {
            t->valptr[len] = k;
            t->mincode[len] = code;
            // A short code is followed by any bits, so it fills every entry that starts with it.
            for (int32_t i = 0; len <= 8 && i < counts[len]; i++) {
                for (int32_t next_bits = 0; next_bits < (1 << (8 - len)); next_bits++) {
                    t->short_codes[(((code + i) << (8 - len)) + next_bits) & 0xff] = (len << 8) | t->vals[k + i];
                }
            }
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

/// @brief Read a DQT segment, keeping only each table's DC entry.
/// @param length Bytes in the segment, after its length field.
/// @return false if it's invalid or cut off.
static bool read_quantization_tables(jpeg_decoder_t *j, int32_t length) {
    while (length > 0) {
        const int32_t precision_and_id = read_byte(j);
        if (precision_and_id < 0) {
            return false;
        }
        const bool is_16_bit = (precision_and_id >> 4) != 0;
        const int32_t q0 = is_16_bit ? read_u16(j) : read_byte(j);
        if (q0 < 0 || !skip_bytes(j, 63 * (is_16_bit ? 2 : 1))) {
            return false;
        }
        j->q0[precision_and_id & 3] = q0;
        length -= 1 + 64 * (is_16_bit ? 2 : 1);
    }
    return length == 0;
}

/// @brief Read the SOF segment: the photo's size and components.
/// @return true for what the camera writes: 4:2:0 colour that fits a cell at 1/8 size.
static bool read_frame_header(jpeg_decoder_t *j) {
    if (read_byte(j) != 8) {
        return false;
    }
    const int32_t height = read_u16(j);
    const int32_t width = read_u16(j);
    if (height <= 0 || width <= 0 || read_byte(j) != 3) {
        return false;
    }
    if (width > CELL_W * 8 || height > THUMB_H * 8) {
        return false;
    }
    j->height = height;
    j->width = width;
    for (uint8_t i = 0; i < 3; i++) {
        jpeg_component_t *c = &j->comps[i];
        const int32_t id = read_byte(j);
        const int32_t sampling = read_byte(j);
        const int32_t tq = read_byte(j);
        if (id < 0 || tq < 0 || tq > 3 || sampling != ((i == 0) ? 0x22 : 0x11)) {
            return false;
        }
        c->id = id;
        c->tq = tq;
    }
    return true;
}

/// @brief Read the SOS segment: which Huffman tables each component uses.
/// @return false if it's invalid, or uses a table that wasn't defined.
static bool read_scan_header(jpeg_decoder_t *j) {
    if (read_byte(j) != 3) {
        return false;
    }
    for (uint8_t i = 0; i < 3; i++) {
        const int32_t id = read_byte(j);
        const int32_t tables = read_byte(j);
        if (id != j->comps[i].id || tables < 0) {
            return false;
        }
        j->comps[i].td = tables >> 4;
        j->comps[i].ta = tables & 0x0f;
        if (j->comps[i].td > 1 || j->comps[i].ta > 1) {
            return false;
        }
        if (!(j->defined_tables & (1u << j->comps[i].td))) {
            return false;
        }
        if (!(j->defined_tables & (1u << (2 + j->comps[i].ta)))) {
            return false;
        }
    }
    return skip_bytes(j, 3);
}

/// @brief Read everything before the picture data.
/// @return false if it isn't a JPEG the camera writes.
static bool read_headers(jpeg_decoder_t *j) {
    if (read_byte(j) != 0xFF || read_byte(j) != 0xD8) {
        return false;
    }
    bool have_frame = false;
    while (true) {
        if (read_byte(j) != 0xFF) {
            return false;
        }
        int32_t marker;
        do {
            marker = read_byte(j);
        } while (marker == 0xFF);
        if (marker < 0 || marker == 0xD9) {
            return false;
        }
        if (marker == 0x01 || (marker >= 0xD0 && marker <= 0xD8)) {
            continue;
        }

        const int32_t length = read_u16(j) - 2;
        if (length < 0) {
            return false;
        }

        bool ok;
        if (marker == 0xC0 || marker == 0xC1) {
            ok = have_frame = read_frame_header(j);
        } else if (marker == 0xC4) {
            ok = read_huffman_tables(j, length);
        } else if (marker == 0xDB) {
            ok = read_quantization_tables(j, length);
        } else if (marker == 0xDD) {
            ok = (read_u16(j) == 0);
        } else if (marker == 0xDA) {
            return have_frame && read_scan_header(j);
        } else if (marker >= 0xC2 && marker <= 0xCF) {
            return false;
        } else {
            ok = skip_bytes(j, length);
        }
        if (!ok) {
            return false;
        }
    }
}

/// @brief Take the next `count` bits of the picture data.
/// @return The bits. They are 0 after the data ends, and then `data_ended` is set.
static uint32_t get_bits(jpeg_decoder_t *j, uint8_t count) {
    while (j->bit_count < count) {
        int32_t byte = 0;
        if (!j->data_ended) {
            byte = read_byte(j);
            if (byte == 0xFF && read_byte(j) != 0x00) {
                byte = -1;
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

/// @brief Take as many bytes of picture data as fit into `bits`, so that most codes can be looked up at once.
/// @note Stops before an 0xFF or the end of the buffer. get_bits() handles those, when it needs the bits.
static void buffer_bits(jpeg_decoder_t *j) {
    while (j->bit_count <= 24 && j->buf_pos < j->buf_len && j->buf[j->buf_pos] != 0xFF && !j->data_ended) {
        j->bits = (j->bits << 8) | j->buf[j->buf_pos++];
        j->bit_count += 8;
    }
}

/// @brief Decode the next Huffman code.
/// @return The code's value, or -1 if it's invalid.
static int32_t decode_huffman(jpeg_decoder_t *j, const huffman_table_t *t) {
    if (j->bit_count < 16) {
        buffer_bits(j);
    }
    if (j->bit_count >= 8) {
        const uint16_t found = t->short_codes[(j->bits >> (j->bit_count - 8)) & 0xff];
        if (found != 0) {
            j->bit_count -= found >> 8;
            return found & 0xff;
        }
    }

    int32_t code = get_bits(j, 1);
    for (uint8_t len = 1; len <= 16; len++) {
        if (code <= t->maxcode[len]) {
            return t->vals[t->valptr[len] + code - t->mincode[len]];
        }
        code = (code << 1) | get_bits(j, 1);
    }
    return -1;
}

/// @brief Decode one 8x8 block to its average (0-255), skipping its AC coefficients.
/// @return false if the data is invalid or ends.
static bool decode_block_mean(jpeg_decoder_t *j, jpeg_component_t *c, uint8_t *mean) {
    const int32_t dc_size = decode_huffman(j, &j->dc_tables[c->td]);
    if (dc_size < 0 || dc_size > 11) {
        return false;
    }
    const int32_t dc_bits = get_bits(j, dc_size);
    if (dc_size > 0) {
        c->dc_pred += (dc_bits < (1 << (dc_size - 1))) ? dc_bits - (1 << dc_size) + 1 : dc_bits;
    }

    const huffman_table_t *ac = &j->ac_tables[c->ta];
    for (uint8_t k = 1; k < 64;) {
        const int32_t run_size = decode_huffman(j, ac);
        if (run_size < 0) {
            return false;
        }
        const uint8_t run = run_size >> 4;
        const uint8_t size = run_size & 0x0f;
        if (size == 0) {
            if (run != 15) {
                break;
            }
            k += 16;
        } else {
            get_bits(j, size);
            k += run + 1;
        }
    }
    const int32_t value = 128 + ((c->dc_pred * j->q0[c->tq] + 4) >> 3);
    *mean = (value < 0) ? 0 : (value > 255) ? 255 : value;
    return true;
}

static void fill_cell(cell_t *cell, uint8_t luma) {
    for (int32_t r = 0; r < CELL_H; r++) {
        for (int32_t x = 0; x < CELL_W; x++) {
            cell->y[r][x] = luma;
            cell->cb[r / 2][x / 2] = 128;
            cell->cr[r / 2][x / 2] = 128;
        }
    }
}

static void clear_cell(cell_t *cell) {
    fill_cell(cell, 0);
}

/// @brief What's shown for a photo that can't be read.
static void grey_cell(cell_t *cell) {
    fill_cell(cell, 128);
}

/// @brief Read a photo into a cell, one pixel per 8x8 block.
/// @param j Zeroed apart from `file`.
/// @return Percentage of the photo read (less than 100 if it's cut off or damaged), or -1 if it
///     isn't a JPEG the camera writes.
static int32_t read_thumbnail(jpeg_decoder_t *j, cell_t *cell) {
    clear_cell(cell);
    if (!read_headers(j)) {
        return -1;
    }
    const int32_t across = (j->width + 15) / 16;
    const int32_t total = across * ((j->height + 15) / 16);
    int32_t m = 0;
    for (; m < total && !j->data_ended; m++) {
        const int32_t mx = m % across;
        const int32_t my = m / across;
        bool ok = true;
        for (int32_t b = 0; b < 4 && ok; b++) {
            ok = decode_block_mean(j, &j->comps[0], &cell->y[2 * my + (b >> 1)][2 * mx + (b & 1)]);
        }
        ok = ok && decode_block_mean(j, &j->comps[1], &cell->cb[my][mx]);
        ok = ok && decode_block_mean(j, &j->comps[2], &cell->cr[my][mx]);
        if (!ok) {
            break;
        }
    }
    return 100 * m / total;
}

// ==================== Brightening and labels ====================

#define DARK_MEAN_LUMA 40
#define BLACK_LEVEL 12 // What the darkest part of a brightened photo becomes.

static uint8_t clamp_u8(int32_t v) {
    return (v < 0) ? 0 : (v > 255) ? 255 : v;
}

/// @brief Smooth a plane (weights 1 2 1 each way), then scale it: out = offset + (in - low) * gain.
/// @param low_x16 `low`, in sixteenths. Smoothing averages out the noise, so fractions of a level count.
/// @param histogram If not NULL, only count the smoothed values (in quarters of a level); don't change the plane.
static void smooth_and_scale(
    uint8_t *plane, int32_t w, int32_t h, int32_t low_x16, int32_t gain, int32_t offset, uint16_t *histogram
) {
    // The unsmoothed values of the previous and current lines, as the plane is overwritten on the way.
    uint8_t above[CELL_W];
    uint8_t here[CELL_W];
    memcpy(above, plane, w);
    for (int32_t r = 0; r < h; r++) {
        uint8_t *line = &plane[r * w];
        const uint8_t *below = (r + 1 < h) ? line + w : line;
        memcpy(here, line, w);
        for (int32_t x = 0; x < w; x++) {
            const int32_t l = (x > 0) ? x - 1 : 0;
            const int32_t n = (x + 1 < w) ? x + 1 : x;
            const int32_t below_l = (r + 1 < h) ? below[l] : here[l];
            const int32_t below_x = (r + 1 < h) ? below[x] : here[x];
            const int32_t below_n = (r + 1 < h) ? below[n] : here[n];
            const int32_t sum = above[l] + 2 * above[x] + above[n] + 2 * here[l] + 4 * here[x] + 2 * here[n]
                + below_l + 2 * below_x + below_n;
            if (histogram != NULL) {
                histogram[(sum >> 2 > 255) ? 255 : sum >> 2]++;
            } else {
                line[x] = clamp_u8(offset + (sum - low_x16) * gain / 16);
            }
        }
        memcpy(above, here, w);
    }
}

/// @brief Stretch a night photo's contrast, so faint aurora shows. Day photos are left alone.
/// @return The gain used (1 if unchanged).
static int32_t brighten_if_dark(cell_t *cell, int32_t max_gain) {
    int32_t sum = 0;
    for (int32_t r = 0; r < THUMB_H; r++) {
        for (int32_t x = 0; x < CELL_W; x++) {
            sum += cell->y[r][x];
        }
    }
    const int32_t count = THUMB_H * CELL_W;
    if (max_gain <= 1 || sum / count > DARK_MEAN_LUMA) {
        return 1;
    }

    // Scale between the darkest 5% and the brightest 3%, so that city lights don't set the scale.
    uint16_t histogram[256] = {0};
    smooth_and_scale(&cell->y[0][0], CELL_W, THUMB_H, 0, 0, 0, histogram);
    int32_t low = 0;
    int32_t high = 255;
    for (int32_t n = histogram[0]; n < count / 20; n += histogram[++low]) {}
    for (int32_t n = histogram[255]; n < count * 3 / 100; n += histogram[--high]) {}
    int32_t gain = 4 * 170 / ((high > low) ? high - low : 1);
    if (gain < 1) {
        gain = 1;
    }
    if (gain > max_gain) {
        gain = max_gain;
    }

    smooth_and_scale(&cell->y[0][0], CELL_W, THUMB_H, 4 * low, gain, BLACK_LEVEL, NULL);
    smooth_and_scale(&cell->cb[0][0], CELL_W / 2, THUMB_H / 2, 16 * 128, gain, 128, NULL);
    smooth_and_scale(&cell->cr[0][0], CELL_W / 2, THUMB_H / 2, 16 * 128, gain, 128, NULL);
    return gain;
}

/// @brief Draw text: 5x7 pixels a character, 6 apart. Characters that aren't in FONT_CHARS are left blank.
static void draw_text(cell_t *cell, int32_t x0, int32_t y0, const char *text, uint8_t background) {
    // Each character's rows of 5 pixels, leftmost in bit 4, in the order of FONT_CHARS.
    static const char FONT_CHARS[] = "0123456789-_Z:ciopst";
    static const uint8_t FONT[20][7] = {
        {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}, {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E},
        {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F}, {0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E},
        {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}, {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E},
        {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E}, {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08},
        {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E}, {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C},
        {0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00}, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1F},
        {0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F}, {0x00, 0x04, 0x04, 0x00, 0x04, 0x04, 0x00},
        {0x00, 0x00, 0x0E, 0x10, 0x10, 0x11, 0x0E}, {0x04, 0x00, 0x0C, 0x04, 0x04, 0x04, 0x0E},
        {0x00, 0x00, 0x0E, 0x11, 0x11, 0x11, 0x0E}, {0x00, 0x00, 0x1E, 0x11, 0x1E, 0x10, 0x10},
        {0x00, 0x00, 0x0E, 0x10, 0x0E, 0x01, 0x1E}, {0x08, 0x08, 0x1C, 0x08, 0x08, 0x09, 0x06},
    };
    for (int32_t i = 0; text[i] != '\0' && x0 + 6 * i + 6 <= CELL_W; i++) {
        const char *found = strchr(FONT_CHARS, text[i]);
        for (int32_t r = 0; r < 8; r++) {
            const uint8_t row = (found != NULL && r < 7) ? FONT[found - FONT_CHARS][r] : 0;
            for (int32_t c = 0; c < 6; c++) {
                const int32_t x = x0 + 6 * i + c;
                cell->y[y0 + r][x] = (c < 5 && (row >> (4 - c)) & 1) ? 235 : background;
                cell->cb[(y0 + r) / 2][x / 2] = 128;
                cell->cr[(y0 + r) / 2][x / 2] = 128;
            }
        }
    }
}

#define CAPTION_LUMA 70

/// @brief Draw a grey caption tab under the picture.
/// @note The grey line under the whole picture and the tab's text show which picture a label is for.
static void draw_caption(cell_t *cell, const char *text) {
    const int32_t len = strlen(text);
    const int32_t tab_w = (len > 0) ? 6 * len + 2 : 0;
    for (int32_t r = CELL_H - 8; r < CELL_H; r++) {
        for (int32_t x = 0; x < CELL_W; x++) {
            if (x >= tab_w && r < THUMB_H) {
                continue;
            }
            cell->y[r][x] = CAPTION_LUMA;
            cell->cb[r / 2][x / 2] = 128;
            cell->cr[r / 2][x / 2] = 128;
        }
    }
    draw_text(cell, 1, CELL_H - 8, text, CAPTION_LUMA);
}

// ==================== Writing the mosaic ====================

// The JPEG standard's example tables (Annex K), which the camera uses too.
static const uint8_t ZIGZAG[64] = {
    0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6,
    7, 14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31,
    39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
};
static const uint8_t QUANT_BASE[2][64] = {
    {16, 11, 10, 16, 24, 40, 51, 61, 12, 12, 14, 19, 26, 58, 60, 55, 14, 13, 16, 24, 40, 57, 69, 56,
     14, 17, 22, 29, 51, 87, 80, 62, 18, 22, 37, 56, 68, 109, 103, 77, 24, 35, 55, 64, 81, 104, 113, 92,
     49, 64, 78, 87, 103, 121, 120, 101, 72, 92, 95, 98, 112, 100, 103, 99},
    {17, 18, 24, 47, 99, 99, 99, 99, 18, 21, 26, 66, 99, 99, 99, 99, 24, 26, 56, 99, 99, 99, 99, 99,
     47, 66, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99,
     99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99},
};
static const uint8_t DC_COUNTS[2][16] = {
    {0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0}, {0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0},
};
static const uint8_t DC_VALS[12] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
static const uint8_t AC_COUNTS[2][16] = {
    {0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7d}, {0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77},
};
static const uint8_t AC_VALS[2][162] = {
    {0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07, 0x22, 0x71,
     0x14, 0x32, 0x81, 0x91, 0xa1, 0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0, 0x24, 0x33, 0x62, 0x72,
     0x82, 0x09, 0x0a, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x34, 0x35, 0x36, 0x37,
     0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59,
     0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x83,
     0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3,
     0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3,
     0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2,
     0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa},
    {0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71, 0x13, 0x22,
     0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0, 0x15, 0x62, 0x72, 0xd1,
     0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25, 0xf1, 0x17, 0x18, 0x19, 0x1a, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x35, 0x36,
     0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58,
     0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a,
     0x82, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a,
     0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba,
     0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda,
     0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa},
};

typedef struct {
    uint8_t quant[2][64]; // Luma, chroma. In row order, not zigzag.
    uint16_t dc_code[2][12];
    uint8_t dc_len[2][12];
    uint16_t ac_code[2][256];
    uint8_t ac_len[2][256];

    uint8_t *out;
    uint32_t out_size;
    uint32_t out_len; // Goes past out_size (without writing there) if the buffer is too small.
    uint32_t bits;
    uint8_t bit_count;
} encoder_t;

/// @brief Add a byte to the output. Past the end of the buffer, it's counted but not written.
static void put_byte(encoder_t *e, uint8_t value) {
    if (e->out_len < e->out_size) {
        e->out[e->out_len] = value;
    }
    e->out_len++;
}

static void put_u16(encoder_t *e, uint16_t value) {
    put_byte(e, value >> 8);
    put_byte(e, value & 0xff);
}

/// @brief Make the code and code length of every value in a Huffman table.
/// @param counts Number of codes of each length, 1-16.
/// @param vals The values, in code order.
/// @param code_out Set to each value's code, indexed by value.
/// @param len_out Set to each code's length in bits, indexed by value.
static void build_codes(const uint8_t counts[16], const uint8_t *vals, uint16_t *code_out, uint8_t *len_out) {
    uint16_t code = 0;
    int32_t k = 0;
    for (int32_t len = 1; len <= 16; len++) {
        for (int32_t i = 0; i < counts[len - 1]; i++, k++) {
            code_out[vals[k]] = code++;
            len_out[vals[k]] = len;
        }
        code <<= 1;
    }
}

/// @brief Set up the quantization and Huffman tables. The caller sets the output buffer.
/// @param quality 1-100, scaling the standard's tables as libjpeg does.
static void init_encoder(encoder_t *e, int32_t quality) {
    const int32_t scale = (quality < 50) ? 5000 / quality : 200 - 2 * quality;
    for (int32_t t = 0; t < 2; t++) {
        for (int32_t i = 0; i < 64; i++) {
            const int32_t q = (QUANT_BASE[t][i] * scale + 50) / 100;
            e->quant[t][i] = (q < 1) ? 1 : (q > 255) ? 255 : q;
        }
        build_codes(DC_COUNTS[t], DC_VALS, e->dc_code[t], e->dc_len[t]);
        build_codes(AC_COUNTS[t], AC_VALS[t], e->ac_code[t], e->ac_len[t]);
    }
}

/// @brief Write everything between the JPEG's metadata and the picture data. It depends only on the
///     size and quality, so if its packets are lost, the ground can put it back.
static void write_mosaic_header(encoder_t *e, int32_t width, int32_t height) {
    for (int32_t t = 0; t < 2; t++) {
        put_u16(e, 0xFFDB);
        put_u16(e, 67);
        put_byte(e, t);
        for (int32_t i = 0; i < 64; i++) {
            put_byte(e, e->quant[t][ZIGZAG[i]]);
        }
    }
    put_u16(e, 0xFFC0);
    put_u16(e, 17);
    put_byte(e, 8);
    put_u16(e, height);
    put_u16(e, width);
    put_byte(e, 3);
    for (int32_t c = 0; c < 3; c++) {
        put_byte(e, c + 1);
        put_byte(e, (c == 0) ? 0x22 : 0x11);
        put_byte(e, c != 0);
    }
    for (int32_t t = 0; t < 2; t++) {
        put_u16(e, 0xFFC4);
        put_u16(e, 2 + 17 + 12);
        put_byte(e, t);
        for (int32_t i = 0; i < 16; i++) {
            put_byte(e, DC_COUNTS[t][i]);
        }
        for (int32_t i = 0; i < 12; i++) {
            put_byte(e, DC_VALS[i]);
        }
        put_u16(e, 0xFFC4);
        put_u16(e, 2 + 17 + 162);
        put_byte(e, 0x10 | t);
        for (int32_t i = 0; i < 16; i++) {
            put_byte(e, AC_COUNTS[t][i]);
        }
        for (int32_t i = 0; i < 162; i++) {
            put_byte(e, AC_VALS[t][i]);
        }
    }
    put_u16(e, 0xFFDD);
    put_u16(e, 4);
    put_u16(e, CELL_MCUS_ACROSS);
    put_u16(e, 0xFFDA);
    put_u16(e, 12);
    put_byte(e, 3);
    for (int32_t c = 0; c < 3; c++) {
        put_byte(e, c + 1);
        put_byte(e, (c == 0) ? 0x00 : 0x11);
    }
    put_byte(e, 0);
    put_byte(e, 63);
    put_byte(e, 0);
}

/// @brief Add the low `count` bits of `value` to the picture data.
static void put_bits(encoder_t *e, uint32_t value, uint8_t count) {
    e->bits = (e->bits << count) | value;
    e->bit_count += count;
    while (e->bit_count >= 8) {
        e->bit_count -= 8;
        const uint8_t byte = (e->bits >> e->bit_count) & 0xff;
        put_byte(e, byte);
        if (byte == 0xFF) {
            put_byte(e, 0x00);
        }
    }
}

/// @brief Count the bits needed for the magnitude of `v` (its JPEG size category).
/// @return Number of bits (0 for 0).
static uint8_t bit_size(int32_t v) {
    uint8_t n = 0;
    for (uint32_t a = (v < 0) ? -v : v; a > 0; a >>= 1) {
        n++;
    }
    return n;
}

/// @brief Transform, quantize and encode one 8x8 block.
/// @param stride Bytes from one line of `pixels` to the next.
/// @param table 0: luma, 1: chroma.
/// @param dc_pred The component's previous DC value. Updated to this block's.
/// @note Integer maths only, so the satellite and a computer make exactly the same file.
static void encode_block(encoder_t *e, const uint8_t *pixels, int32_t stride, int32_t table, int32_t *dc_pred) {
    // 4096 cos((2x + 1) u pi / 16) for x = 0-3, or 4096 / sqrt(2) for u = 0. For x = 4-7, it's the same
    // backwards (negated for odd u), so opposite pixels are added (or subtracted) first.
    static const int16_t BASIS[8][4] = {
        {2896, 2896, 2896, 2896}, {4017, 3406, 2276, 799}, {3784, 1567, -1567, -3784}, {3406, -799, -4017, -2276},
        {2896, -2896, -2896, 2896}, {2276, -4017, 799, 3406}, {1567, -3784, 3784, -1567}, {799, -2276, 3406, -4017},
    };
    int32_t sums[4];
    int32_t differences[4];
    int32_t rows[8][8]; // Scaled by 32. Up to 2^15.
    for (int32_t r = 0; r < 8; r++) {
        const uint8_t *line = &pixels[r * stride];
        for (int32_t x = 0; x < 4; x++) {
            sums[x] = line[x] + line[7 - x] - 2 * 128;
            differences[x] = line[x] - line[7 - x];
        }
        for (int32_t u = 0; u < 8; u++) {
            const int32_t *in = (u & 1) ? differences : sums;
            const int16_t *b = BASIS[u];
            rows[r][u] = (64 + in[0] * b[0] + in[1] * b[1] + in[2] * b[2] + in[3] * b[3]) >> 7;
        }
    }
    int32_t coefs[64];
    for (int32_t u = 0; u < 8; u++) {
        for (int32_t r = 0; r < 4; r++) {
            sums[r] = rows[r][u] + rows[7 - r][u];
            differences[r] = rows[r][u] - rows[7 - r][u];
        }
        for (int32_t v = 0; v < 8; v++) {
            const int32_t *in = (v & 1) ? differences : sums;
            const int16_t *b = BASIS[v];
            // Scaled by 32 * 4096, and by 4 for the transform. Up to 2^30.
            const int32_t s = in[0] * b[0] + in[1] * b[1] + in[2] * b[2] + in[3] * b[3];
            const int32_t half_divisor = (int32_t)e->quant[table][8 * v + u] << 18;
            if (s > -half_divisor && s < half_divisor) {
                coefs[8 * v + u] = 0; // Most are, and dividing is slow.
            } else {
                coefs[8 * v + u] = (s + ((s < 0) ? -half_divisor : half_divisor)) / (2 * half_divisor);
            }
        }
    }

    const int32_t diff = coefs[0] - *dc_pred;
    *dc_pred = coefs[0];
    uint8_t size = bit_size(diff);
    put_bits(e, e->dc_code[table][size], e->dc_len[table][size]);
    if (size) {
        put_bits(e, (diff < 0 ? diff - 1 : diff) & ((1 << size) - 1), size);
    }

    int32_t run = 0;
    for (int32_t i = 1; i < 64; i++) {
        const int32_t value = coefs[ZIGZAG[i]];
        if (value == 0) {
            run++;
            continue;
        }
        for (; run > 15; run -= 16) {
            put_bits(e, e->ac_code[table][0xF0], e->ac_len[table][0xF0]);
        }
        size = bit_size(value);
        put_bits(e, e->ac_code[table][run << 4 | size], e->ac_len[table][run << 4 | size]);
        put_bits(e, (value < 0 ? value - 1 : value) & ((1 << size) - 1), size);
        run = 0;
    }
    if (run > 0) {
        put_bits(e, e->ac_code[table][0], e->ac_len[table][0]);
    }
}

/// @brief Encode one 16-line strip of a cell: one restart interval, without its marker.
static void encode_cell_strip(encoder_t *e, const cell_t *cell, int32_t strip) {
    int32_t dc_pred[3] = {0};
    for (int32_t m = 0; m < CELL_MCUS_ACROSS; m++) {
        for (int32_t b = 0; b < 4; b++) {
            encode_block(e, &cell->y[16 * strip + 8 * (b >> 1)][16 * m + 8 * (b & 1)], CELL_W, 0, &dc_pred[0]);
        }
        encode_block(e, &cell->cb[8 * strip][8 * m], CELL_W / 2, 1, &dc_pred[1]);
        encode_block(e, &cell->cr[8 * strip][8 * m], CELL_W / 2, 1, &dc_pred[2]);
    }
    // Fill the last byte with ones.
    if (e->bit_count > 0) {
        put_bits(e, (1u << (8 - e->bit_count)) - 1, 8 - e->bit_count);
    }
    e->bits = 0;
}

#endif // INCLUDE_GUARD__PHOTO_MOSAIC_CORE_H
