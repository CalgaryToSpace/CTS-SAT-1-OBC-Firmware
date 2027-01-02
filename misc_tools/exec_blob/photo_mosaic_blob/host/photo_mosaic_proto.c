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

#include <stdint.h>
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

int main(int argc, char **argv) {
    const char *label = "time";
    int32_t cols = 8, quality = 40;
    bool title = false, index = false, plain = false;
    int a = 1;
    for (; a < argc && strncmp(argv[a], "--", 2) == 0; a++) {
        if (strncmp(argv[a], "--label=", 8) == 0) {
            label = argv[a] + 8;
        } else if (strncmp(argv[a], "--cols=", 7) == 0) {
            cols = atoi(argv[a] + 7);
        } else if (strncmp(argv[a], "--quality=", 10) == 0) {
            quality = atoi(argv[a] + 10);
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
    put_u16(&e, 0xFFD8);
    write_mosaic_header(&e, cols * CELL_W, rows * CELL_H);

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
    FILE *f = fopen(out_path, "wb");
    if (f == NULL || fwrite(out, 1, e.out_len, f) != e.out_len || fclose(f) != 0) {
        perror(out_path);
        return 1;
    }
    printf("%s: %dx%d, %u bytes, %d packets, largest row of cells %u bytes\n",
        out_path, cols * CELL_W, rows * CELL_H, e.out_len, packets, max_row_bytes);
    return 0;
}
