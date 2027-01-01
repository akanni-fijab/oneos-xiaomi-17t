/*
 * oneos_prop_patch.c — Private Guest Bionic Property-Area Patcher (ErvinOS)
 *
 * Patches property values strictly inside a PRIVATE COPY of a Bionic
 * /dev/__properties__/u:object_r:*_prop:s0 file (never touches host /dev/__properties__!).
 *
 * This lets SDK 37/38 guest ROMs (PixelOS 17, ColorOS 17, One UI 9.5, Nothing OS 5,
 * LineageOS 24, Evolution X 17, OriginOS 7, HyperOS 4, Android 18) run natively on
 * an Android 16 (SDK 36) host with ZERO host property mutations!
 *
 * Usage:
 *   oneos-prop-patch <private_prop_area_file> <key=value> [key=value ...]
 */

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define PROP_VALUE_MAX 92
#define PROP_AREA_MAGIC 0x504f5250U /* "PROP" */

/* Bionic prop_info layout:
 *   +0x00 : uint32_t serial   (bits 31..24 = value length, bits 23..0 = even counter)
 *   +0x04 : char value[92]    (null-terminated string, len <= 91)
 *   +0x60 : char name[...]    (null-terminated property key)
 */
static int patch_prop_in_area(uint8_t *buf, size_t size, const char *key, const char *val) {
    size_t klen = strlen(key);
    size_t vlen = strlen(val);
    if (klen == 0 || vlen >= PROP_VALUE_MAX) return 0;

    int patched = 0;
    /* Scan for exact "\0<key>\0" or prop_info header at offset - 96 */
    for (size_t pos = 96; pos + klen + 1 <= size; pos++) {
        if (buf[pos] != (uint8_t)key[0]) continue;
        if (memcmp(buf + pos, key, klen + 1) != 0) continue;

        /* Candidate prop_info starts at pos - 96 (4-byte aligned) */
        size_t info_off = pos - 96;
        if ((info_off & 3U) != 0) continue;

        uint32_t serial = 0;
        memcpy(&serial, buf + info_off, sizeof(serial));
        uint32_t old_len = serial >> 24;
        if (old_len >= PROP_VALUE_MAX) continue;
        /* Verify value[old_len] == '\0' and value[0..old_len-1] has no NUL */
        const uint8_t *old_val = buf + info_off + 4;
        int valid = 0;
        if (old_len == 0 && old_val[0] == 0) {
            valid = 1;
        } else if (old_len > 0 && old_val[old_len] == 0) {
            valid = 1;
            for (uint32_t i = 0; i < old_len; i++) {
                if (old_val[i] == 0) { valid = 0; break; }
            }
        }
        if (!valid && old_len > 0 && old_val[old_len - 1] == 0) {
            /* Some property areas store length including the NUL terminator. */
            valid = 1;
            for (uint32_t i = 0; i < old_len - 1; i++) {
                if (old_val[i] == 0) { valid = 0; break; }
            }
        }
        if (!valid) continue;

        /* Safe in-place update inside our private copy */
        memset(buf + info_off + 4, 0, PROP_VALUE_MAX);
        memcpy(buf + info_off + 4, val, vlen);
        uint32_t counter = ((serial & 0x00ffffffU) + 2U) & 0x00fffffeU;
        uint32_t new_serial = ((uint32_t)vlen << 24) | counter;
        memcpy(buf + info_off, &new_serial, sizeof(new_serial));
        patched++;
    }
    return patched;
}

/*
 * Standard Bionic prop_area trie layout (starting at file offset 128):
 *   header (128 bytes): uint32 bytes_used, uint32 serial, uint32 magic, uint32 version, ...
 *   data[] (starts at +128):
 *     prop_bt   { uint32 namelen; uint32 prop; uint32 left; uint32 right; uint32 children; char name[]; }
 *     prop_info { uint32 serial; char value[92]; char name[]; }
 * All offsets in prop_bt are relative to data[] (file offset 128), 4-byte aligned.
 */
#define PA_HDR_SIZE 128U

typedef struct {
    uint32_t namelen;
    uint32_t prop;
    uint32_t left;
    uint32_t right;
    uint32_t children;
    char name[];
} PropBt;

static uint32_t pa_alloc(uint8_t *buf, size_t file_size, uint32_t obj_size) {
    uint32_t bytes_used = 0;
    memcpy(&bytes_used, buf, 4);
    uint32_t aligned = (obj_size + 3U) & ~3U;
    if ((size_t)PA_HDR_SIZE + (size_t)bytes_used + (size_t)aligned > file_size) {
        return 0;
    }
    uint32_t off = bytes_used;
    bytes_used += aligned;
    memcpy(buf, &bytes_used, 4);
    memset(buf + PA_HDR_SIZE + off, 0, aligned);
    return off;
}

static int pa_cmp_name(const char *a, uint32_t alen, const char *b, uint32_t blen) {
    if (alen < blen) return -1;
    if (alen > blen) return 1;
    return memcmp(a, b, alen);
}

static uint32_t pa_new_bt(uint8_t *buf, size_t file_size, const char *seg, uint32_t seglen) {
    uint32_t off = pa_alloc(buf, file_size, (uint32_t)sizeof(PropBt) + seglen + 1U);
    if (off == 0) return 0;
    PropBt *bt = (PropBt *)(buf + PA_HDR_SIZE + off);
    bt->namelen = seglen;
    memcpy(bt->name, seg, seglen);
    bt->name[seglen] = '\0';
    return off;
}

static uint32_t pa_new_info(uint8_t *buf, size_t file_size, const char *key, const char *val) {
    size_t klen = strlen(key);
    size_t vlen = strlen(val);
    if (vlen >= PROP_VALUE_MAX) return 0;
    uint32_t off = pa_alloc(buf, file_size, 96U + (uint32_t)klen + 1U);
    if (off == 0) return 0;
    uint8_t *p = buf + PA_HDR_SIZE + off;
    uint32_t serial = ((uint32_t)vlen << 24);
    memcpy(p, &serial, 4);
    memcpy(p + 4, val, vlen);
    p[4 + vlen] = '\0';
    memcpy(p + 96, key, klen + 1);
    return off;
}

static int add_prop_in_area(uint8_t *buf, size_t file_size, const char *key, const char *val) {
    uint32_t magic = 0;
    memcpy(&magic, buf + 8, 4);
    if (magic != PROP_AREA_MAGIC || file_size <= PA_HDR_SIZE + sizeof(PropBt)) return 0;

    uint32_t cur_off = 0; /* root prop_bt at data offset 0 */
    const char *rem = key;
    for (;;) {
        const char *dot = strchr(rem, '.');
        uint32_t seglen = dot ? (uint32_t)(dot - rem) : (uint32_t)strlen(rem);
        if (seglen == 0) return 0;

        PropBt *parent = (PropBt *)(buf + PA_HDR_SIZE + cur_off);
        uint32_t child_off = parent->children;
        if (child_off == 0) {
            child_off = pa_new_bt(buf, file_size, rem, seglen);
            if (child_off == 0) return 0;
            parent->children = child_off;
            cur_off = child_off;
        } else {
            uint32_t node_off = child_off;
            for (;;) {
                if ((size_t)PA_HDR_SIZE + node_off + sizeof(PropBt) > file_size) return 0;
                PropBt *node = (PropBt *)(buf + PA_HDR_SIZE + node_off);
                int cmp = pa_cmp_name(rem, seglen, node->name, node->namelen);
                if (cmp == 0) {
                    cur_off = node_off;
                    break;
                } else if (cmp < 0) {
                    if (node->left == 0) {
                        uint32_t noff = pa_new_bt(buf, file_size, rem, seglen);
                        if (noff == 0) return 0;
                        node->left = noff;
                        cur_off = noff;
                        break;
                    }
                    node_off = node->left;
                } else {
                    if (node->right == 0) {
                        uint32_t noff = pa_new_bt(buf, file_size, rem, seglen);
                        if (noff == 0) return 0;
                        node->right = noff;
                        cur_off = noff;
                        break;
                    }
                    node_off = node->right;
                }
            }
        }
        if (!dot) break;
        rem = dot + 1;
    }

    PropBt *leaf = (PropBt *)(buf + PA_HDR_SIZE + cur_off);
    if (leaf->prop != 0) {
        /* Already exists — update in place */
        uint8_t *p = buf + PA_HDR_SIZE + leaf->prop;
        size_t vlen = strlen(val);
        if (vlen >= PROP_VALUE_MAX) return 0;
        uint32_t serial = 0;
        memcpy(&serial, p, 4);
        memset(p + 4, 0, PROP_VALUE_MAX);
        memcpy(p + 4, val, vlen);
        uint32_t new_serial = ((uint32_t)vlen << 24) | (((serial & 0x00ffffffU) + 2U) & 0x00fffffeU);
        memcpy(p, &new_serial, 4);
        return 1;
    }
    uint32_t info_off = pa_new_info(buf, file_size, key, val);
    if (info_off == 0) return 0;
    leaf->prop = info_off;
    return 1;
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: %s <prop_file> <key=value>...\n", argv[0]);
        return 1;
    }
    const char *path = argv[1];
    /* Safety guardrail: NEVER modify real host /dev/__properties__/ directly */
    if (strncmp(path, "/dev/__properties__", 19) == 0) {
        fprintf(stderr, "REFUSED: never patch live host /dev/__properties__\n");
        return 2;
    }

    int fd = open(path, O_RDWR);
    if (fd < 0) {
        fprintf(stderr, "open(%s) failed: %s\n", path, strerror(errno));
        return 3;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < 128) {
        close(fd);
        return 4;
    }
    size_t sz = (size_t)st.st_size;
    uint8_t *buf = (uint8_t *)mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (buf == MAP_FAILED) {
        close(fd);
        return 5;
    }
    uint32_t magic = 0;
    memcpy(&magic, buf + 8, sizeof(magic));
    if (magic != PROP_AREA_MAGIC) {
        fprintf(stderr, "WARN: %s magic=0x%08x (expected 0x%08x)\n", path, magic, PROP_AREA_MAGIC);
    }

    int allow_add = 0;
    int first_kv = 2;
    if (argc >= 3 && strcmp(argv[2], "--add") == 0) {
        allow_add = 1;
        first_kv = 3;
    }
    for (int i = first_kv; i < argc; i++) {
        const char *eq = strchr(argv[i], '=');
        if (!eq || eq == argv[i]) continue;
        size_t klen = (size_t)(eq - argv[i]);
        if (klen >= 128) continue;
        char key[128];
        memcpy(key, argv[i], klen);
        key[klen] = '\0';
        const char *val = eq + 1;
        int n = patch_prop_in_area(buf, sz, key, val);
        if (n == 0 && allow_add) {
            n = add_prop_in_area(buf, sz, key, val);
            if (n > 0) {
                fprintf(stderr, "[oneos-prop-patch] %s: ADD %s=%s\n", path, key, val);
            }
        } else if (n > 0) {
            fprintf(stderr, "[oneos-prop-patch] %s: %s=%s (hits=%d)\n", path, key, val, n);
        }
    }
    msync(buf, sz, MS_SYNC);
    munmap(buf, sz);
    close(fd);
    return 0;
}
