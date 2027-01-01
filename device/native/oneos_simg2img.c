/*
 * oneos-simg2img — Lightweight standalone Android sparse image (0xed26ff3a) to raw image converter.
 * Used on-device by the OneOS 17T Android app so users can import sparse GSI .img files directly
 * without needing a PC.
 *
 * Usage: oneos-simg2img <input_sparse.img> <output_raw.img>
 */

#define _FILE_OFFSET_BITS 64
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define SPARSE_HEADER_MAGIC 0xed26ff3aU
#define CHUNK_TYPE_RAW       0xCAC1U
#define CHUNK_TYPE_FILL      0xCAC2U
#define CHUNK_TYPE_DONT_CARE 0xCAC3U
#define CHUNK_TYPE_CRC32     0xCAC4U

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint16_t major_version;
    uint16_t minor_version;
    uint16_t file_hdr_sz;
    uint16_t chunk_hdr_sz;
    uint32_t blk_sz;
    uint32_t total_blks;
    uint32_t total_chunks;
    uint32_t image_checksum;
} SparseHeader;

typedef struct __attribute__((packed)) {
    uint16_t chunk_type;
    uint16_t reserved1;
    uint32_t chunk_sz;  /* in blocks */
    uint32_t total_sz;  /* in bytes including chunk header */
} ChunkHeader;

static int read_full(int fd, void *buf, size_t n) {
    uint8_t *p = (uint8_t *)buf;
    size_t done = 0;
    while (done < n) {
        ssize_t r = read(fd, p + done, n - done);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) return -1;
        done += (size_t)r;
    }
    return 0;
}

static int write_full(int fd, const void *buf, size_t n) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t done = 0;
    while (done < n) {
        ssize_t w = write(fd, p + done, n - done);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        done += (size_t)w;
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc != 3) {
        fprintf(stderr, "usage: %s <sparse.img> <raw.img>\n", argv[0]);
        return 1;
    }

    int in_fd = open(argv[1], O_RDONLY);
    if (in_fd < 0) {
        fprintf(stderr, "open(%s) failed: %s\n", argv[1], strerror(errno));
        return 2;
    }

    SparseHeader hdr;
    if (read_full(in_fd, &hdr, sizeof(hdr)) != 0) {
        fprintf(stderr, "failed to read sparse header\n");
        close(in_fd);
        return 3;
    }
    if (hdr.magic != SPARSE_HEADER_MAGIC || hdr.major_version != 1 || hdr.blk_sz == 0) {
        fprintf(stderr, "not a valid Android v1 sparse image (magic=0x%08x)\n", hdr.magic);
        close(in_fd);
        return 4;
    }
    if (hdr.file_hdr_sz > sizeof(hdr)) {
        if (lseek(in_fd, (off_t)(hdr.file_hdr_sz - sizeof(hdr)), SEEK_CUR) < 0) {
            close(in_fd);
            return 5;
        }
    }

    int out_fd = open(argv[2], O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out_fd < 0) {
        fprintf(stderr, "open(%s) failed: %s\n", argv[2], strerror(errno));
        close(in_fd);
        return 6;
    }

    const size_t io_cap = 1024U * 1024U;
    uint8_t *buf = (uint8_t *)malloc(io_cap);
    if (!buf) {
        close(in_fd);
        close(out_fd);
        return 7;
    }

    uint64_t out_offset = 0;
    for (uint32_t c = 0; c < hdr.total_chunks; c++) {
        ChunkHeader ch;
        if (read_full(in_fd, &ch, sizeof(ch)) != 0) {
            fprintf(stderr, "truncated chunk header at %u/%u\n", c, hdr.total_chunks);
            free(buf); close(in_fd); close(out_fd);
            return 8;
        }
        if (hdr.chunk_hdr_sz > sizeof(ch)) {
            if (lseek(in_fd, (off_t)(hdr.chunk_hdr_sz - sizeof(ch)), SEEK_CUR) < 0) {
                free(buf); close(in_fd); close(out_fd);
                return 8;
            }
        }

        uint64_t chunk_bytes = (uint64_t)ch.chunk_sz * (uint64_t)hdr.blk_sz;
        uint32_t data_bytes = (ch.total_sz >= hdr.chunk_hdr_sz) ? (ch.total_sz - hdr.chunk_hdr_sz) : 0;

        if (ch.chunk_type == CHUNK_TYPE_RAW) {
            uint64_t rem = chunk_bytes;
            while (rem > 0) {
                size_t step = (rem > io_cap) ? io_cap : (size_t)rem;
                if (read_full(in_fd, buf, step) != 0 || write_full(out_fd, buf, step) != 0) {
                    fprintf(stderr, "RAW copy failed at chunk %u\n", c);
                    free(buf); close(in_fd); close(out_fd);
                    return 9;
                }
                rem -= step;
                out_offset += step;
            }
        } else if (ch.chunk_type == CHUNK_TYPE_FILL) {
            uint32_t fill_val = 0;
            if (data_bytes < 4 || read_full(in_fd, &fill_val, 4) != 0) {
                free(buf); close(in_fd); close(out_fd);
                return 10;
            }
            if (data_bytes > 4) {
                lseek(in_fd, (off_t)(data_bytes - 4), SEEK_CUR);
            }
            for (size_t i = 0; i < io_cap; i += 4) {
                memcpy(buf + i, &fill_val, 4);
            }
            uint64_t rem = chunk_bytes;
            while (rem > 0) {
                size_t step = (rem > io_cap) ? io_cap : (size_t)rem;
                if (write_full(out_fd, buf, step) != 0) {
                    free(buf); close(in_fd); close(out_fd);
                    return 11;
                }
                rem -= step;
                out_offset += step;
            }
        } else if (ch.chunk_type == CHUNK_TYPE_DONT_CARE) {
            if (data_bytes > 0) lseek(in_fd, (off_t)data_bytes, SEEK_CUR);
            out_offset += chunk_bytes;
            if (lseek(out_fd, (off_t)out_offset, SEEK_SET) < 0) {
                free(buf); close(in_fd); close(out_fd);
                return 12;
            }
        } else if (ch.chunk_type == CHUNK_TYPE_CRC32) {
            if (data_bytes > 0) lseek(in_fd, (off_t)data_bytes, SEEK_CUR);
        } else {
            fprintf(stderr, "unknown chunk type 0x%04x at chunk %u\n", ch.chunk_type, c);
            free(buf); close(in_fd); close(out_fd);
            return 13;
        }
    }

    uint64_t expected_size = (uint64_t)hdr.total_blks * (uint64_t)hdr.blk_sz;
    if (ftruncate(out_fd, (off_t)expected_size) != 0) {
        fprintf(stderr, "ftruncate(%llu) failed: %s\n", (unsigned long long)expected_size, strerror(errno));
        free(buf); close(in_fd); close(out_fd);
        return 14;
    }

    free(buf);
    close(in_fd);
    close(out_fd);
    fprintf(stderr, "SIMG2IMG_OK bytes=%llu\n", (unsigned long long)expected_size);
    return 0;
}
