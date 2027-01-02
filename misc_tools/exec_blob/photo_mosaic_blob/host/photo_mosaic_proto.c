// Host prototype of the photo mosaic: tries out thumbnail and label formats on downlinked photos.
//
// Build: cc -std=c99 -O2 -Wall -Wextra -o photo_mosaic_proto photo_mosaic_proto.c
// Usage: photo_mosaic_proto [options] <out.jpg> <photo.jpg>...
//   Photos are named YYYY-MM-DD_HHMMSS*.jpg, and are placed in the order given.
//   --label=time|datetime|number|none   What's printed on each thumbnail (default: time)
//   --title          Use the first cell for the first photo's date and the number of photos
//   --index          Add the photo names to the JPEG as a comment
//   --cols=<n>       Thumbnails per row (default: 8)
//   --quality=<n>    JPEG quality, 1-100 (default: 40)
//   --plain          Don't brighten night photos
//   --lose=<n>       Lose n of the 195-byte downlink packets, then repair the mosaic

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef FILE mosaic_file_t;

/// @brief Read from an open photo, for photo_mosaic_core.h.
/// @return Bytes read (0 at the end of the file or on an error).
static int32_t mosaic_read(mosaic_file_t *file, uint8_t *buf, int32_t size) {
    return (int32_t)fread(buf, 1, size, file);
}

#include "../photo_mosaic_core.h"

#define MAX_COLS 16
#define PACKET_SIZE 195

static uint8_t out[1 << 20];
static uint8_t row_buf[1 << 18];

static const char *base_name(const char *path) {
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

/// @brief Rebuild a mosaic that has missing packets, putting every strip back in its own place.
/// @param lost One byte per byte of `in`: nonzero where it was never received.
/// @param e Encoder set up as it was for the mosaic. Its output buffer receives the result.
/// @return Number of strips that were lost (drawn plain grey).
/// @note The restart markers count 0-7, so they show how many strips a gap swallowed, up to 7. A
///     strip takes at least 22 bytes, so one lost packet can't hide more than that, bar a run of
///     completely blank cells.
static int32_t repair_mosaic(const uint8_t *in, const uint8_t *lost, uint32_t len, uint32_t scan_start, int32_t strips, encoder_t *e) {
    static cell_t grey;
    memset(&grey, 128, sizeof(grey));
    for (uint32_t b = 0; b < scan_start; b++) {
        put_byte(e, in[b]);
    }

    int32_t placed = 0, lost_count = 0;
    uint32_t start = scan_start;
    bool damaged = false;
    for (uint32_t p = scan_start; p < len && placed < strips; p++) {
        if (lost[p]) {
            damaged = true;
            continue;
        }
        if (in[p] != 0xFF || p + 1 >= len || lost[p + 1]) {
            continue;
        }
        const uint8_t marker = in[p + 1];
        int32_t end_of = -1; // The strip this marker ends.
        if (marker >= 0xD0 && marker <= 0xD7) {
            end_of = placed + ((marker - 0xD0 - placed) & 7);
        } else if (marker == 0xD9 || marker == 0xFE) {
            end_of = strips - 1;
        } else {
            continue;
        }
        while (placed <= end_of && placed < strips) {
            if (placed > 0) {
                put_u16(e, 0xFFD0 + ((placed - 1) & 7));
            }
            if (damaged) {
                encode_cell_strip(e, &grey, 0);
                lost_count++;
            } else {
                for (uint32_t b = start; b < p; b++) {
                    put_byte(e, in[b]);
                }
            }
            placed++;
        }
        damaged = false;
        start = p + 2;
    }
    for (; placed < strips; placed++, lost_count++) {
        put_u16(e, 0xFFD0 + ((placed - 1) & 7));
        encode_cell_strip(e, &grey, 0);
    }
    put_u16(e, 0xFFD9);
    return lost_count;
}

int main(int argc, char **argv) {
    const char *label = "time";
    int32_t cols = 8, quality = 40, lose = 0;
    bool title = false, index = false, plain = false;
    int a = 1;
    for (; a < argc && strncmp(argv[a], "--", 2) == 0; a++) {
        if (strncmp(argv[a], "--label=", 8) == 0) {
            label = argv[a] + 8;
        } else if (strncmp(argv[a], "--cols=", 7) == 0) {
            cols = atoi(argv[a] + 7);
        } else if (strncmp(argv[a], "--quality=", 10) == 0) {
            quality = atoi(argv[a] + 10);
        } else if (strncmp(argv[a], "--lose=", 7) == 0) {
            lose = atoi(argv[a] + 7);
        } else if (strcmp(argv[a], "--title") == 0) {
            title = true;
        } else if (strcmp(argv[a], "--index") == 0) {
            index = true;
        } else if (strcmp(argv[a], "--plain") == 0) {
            plain = true;
        } else {
            fprintf(stderr, "unknown option %s\n", argv[a]);
            return 2;
        }
    }
    if (argc - a < 2 || cols < 1 || cols > MAX_COLS || quality < 1 || quality > 100) {
        fprintf(stderr, "usage: photo_mosaic_proto [options] <out.jpg> <photo.jpg>...\n");
        return 2;
    }
    const char *out_path = argv[a++];
    char **photos = &argv[a];
    const int32_t photo_count = argc - a;
    const int32_t first = title ? 1 : 0;
    const int32_t rows = (photo_count + first + cols - 1) / cols;

    static encoder_t e;
    init_encoder(&e, quality);
    e.out = out;
    e.out_size = sizeof(out);
    write_mosaic_header(&e, cols * CELL_W, rows * CELL_H);
    const uint32_t scan_start = e.out_len;

    uint32_t marker = 0, max_row_bytes = 0;
    for (int32_t row = 0; row < rows; row++) {
        uint32_t start[MAX_COLS][CELL_MCU_ROWS + 1];
        const uint32_t mosaic_len = e.out_len;
        e.out = row_buf;
        e.out_size = sizeof(row_buf);
        e.out_len = 0;
        for (int32_t col = 0; col < cols; col++) {
            static cell_t cell;
            const int32_t i = row * cols + col - first;
            clear_cell(&cell);
            if (i < 0) {
                char text[20];
                snprintf(text, sizeof(text), "%.10s", base_name(photos[0]));
                draw_text(&cell, 8, 16, text, 0);
                snprintf(text, sizeof(text), "%d pics", photo_count);
                draw_text(&cell, 8, 32, text, 0);
            } else if (i < photo_count) {
                static jpeg_decoder_t j;
                memset(&j, 0, sizeof(j));
                FILE *f = fopen(photos[i], "rb");
                int32_t percent = -1, gain = 1;
                if (f != NULL) {
                    j.file = f;
                    percent = read_thumbnail(&j, &cell);
                    fclose(f);
                }
                if (percent > 0 && !plain) {
                    gain = brighten_if_dark(&cell, 16);
                }
                const char *name = base_name(photos[i]);
                char text[16] = "";
                if (strcmp(label, "time") == 0) {
                    snprintf(text, sizeof(text), "%.2s:%.2s:%.2sZ", name + 11, name + 13, name + 15);
                } else if (strcmp(label, "datetime") == 0) {
                    snprintf(text, sizeof(text), "%.2s%.2s_%.6sZ", name + 5, name + 8, name + 11);
                } else if (strcmp(label, "number") == 0) {
                    snprintf(text, sizeof(text), "%d", i + 1);
                }
                draw_caption(&cell, text);
                fprintf(stderr, "%2d %s %d%% gain %d\n", i + 1, name, percent, gain);
            }
            for (int32_t strip = 0; strip < CELL_MCU_ROWS; strip++) {
                start[col][strip] = e.out_len;
                encode_cell_strip(&e, &cell, strip);
            }
            start[col][CELL_MCU_ROWS] = e.out_len;
        }
        if (e.out_len > max_row_bytes) {
            max_row_bytes = e.out_len;
        }
        e.out = out;
        e.out_size = sizeof(out);
        e.out_len = mosaic_len;
        for (int32_t strip = 0; strip < CELL_MCU_ROWS; strip++) {
            for (int32_t col = 0; col < cols; col++) {
                if (marker > 0) {
                    put_u16(&e, 0xFFD0 + ((marker - 1) & 7));
                }
                marker++;
                for (uint32_t b = start[col][strip]; b < start[col][strip + 1]; b++) {
                    put_byte(&e, row_buf[b]);
                }
            }
        }
    }
    if (index) {
        put_u16(&e, 0xFFFE);
        const uint32_t length_at = e.out_len;
        put_u16(&e, 0);
        for (int32_t i = 0; i < photo_count; i++) {
            const char *name = base_name(photos[i]);
            for (int32_t k = 0; k < 17; k++) {
                put_byte(&e, name[k]);
            }
            put_byte(&e, '\n');
        }
        const uint32_t length = e.out_len - length_at;
        out[length_at] = length >> 8;
        out[length_at + 1] = length & 0xff;
    }
    put_u16(&e, 0xFFD9);
    if (e.out_len > sizeof(out)) {
        return 1;
    }

    const int32_t packets = (e.out_len + PACKET_SIZE - 1) / PACKET_SIZE;
    const uint32_t mosaic_len = e.out_len;
    if (lose > 0) {
        // The header can be put back on the ground, so only picture packets are lost here.
        static uint8_t received[sizeof(out)], lost[sizeof(out)];
        memcpy(received, out, mosaic_len);
        srand(1);
        for (int32_t n = 0; n < lose; n++) {
            const uint32_t p = 4 + rand() % (packets - 4);
            for (uint32_t b = p * PACKET_SIZE; b < (p + 1) * PACKET_SIZE && b < mosaic_len; b++) {
                received[b] = 0;
                lost[b] = 1;
            }
        }
        e.out_len = 0;
        const int32_t strips = rows * cols * CELL_MCU_ROWS;
        const int32_t lost_strips = repair_mosaic(received, lost, mosaic_len, scan_start, strips, &e);
        printf("%d of %d packets lost: %d of %d strips\n", lose, packets, lost_strips, strips);
    }
    FILE *f = fopen(out_path, "wb");
    if (f == NULL || fwrite(out, 1, e.out_len, f) != e.out_len || fclose(f) != 0) {
        perror(out_path);
        return 1;
    }
    printf("%s: %dx%d, %u bytes, %d packets, largest row of cells %u bytes\n",
        out_path, cols * CELL_W, rows * CELL_H, mosaic_len, packets, max_row_bytes);
    return 0;
}
