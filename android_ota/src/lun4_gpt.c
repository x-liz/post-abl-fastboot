#define _GNU_SOURCE
#include "common.h"

#include <ctype.h>
#include <errno.h>
#include <linux/fs.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

static const pabl_gpt_hole_def_t TB522_GPT_HOLES[] = {
    { "vbmeta_a", 137946ULL, 16ULL,  SELINUX_CTX_VENDOR_AB_BLK, 0 },
    { "pvmfw_a",  217754ULL, 256ULL, SELINUX_CTX_VENDOR_AB_BLK, 0 },
    { "pvmfw_b",  428308ULL, 256ULL, SELINUX_CTX_VENDOR_AB_BLK, 1 },
};
#define TB522_GPT_HOLE_COUNT (sizeof(TB522_GPT_HOLES) / sizeof(TB522_GPT_HOLES[0]))

static const pabl_gpt_hole_def_t HAOTIAN_GPT_HOLES[] = {
    { "vbmeta_a", 164998ULL, 32ULL,  SELINUX_CTX_VENDOR_AB_BLK, 0 },
    { "pvmfw_a",  244822ULL, 256ULL, SELINUX_CTX_VENDOR_AB_BLK, 0 },
    { "pvmfw_b",  482444ULL, 256ULL, SELINUX_CTX_VENDOR_AB_BLK, 1 },
};
#define HAOTIAN_GPT_HOLE_COUNT (sizeof(HAOTIAN_GPT_HOLES) / sizeof(HAOTIAN_GPT_HOLES[0]))

static const pabl_gpt_hole_def_t DADA_GPT_HOLES[] = {
    { "vbmeta_a", 164998ULL, 32ULL,  SELINUX_CTX_VENDOR_AB_BLK, 0 },
    { "pvmfw_a",  244822ULL, 256ULL, SELINUX_CTX_VENDOR_AB_BLK, 0 },
    { "pvmfw_b",  482444ULL, 256ULL, SELINUX_CTX_VENDOR_AB_BLK, 1 },
};
#define DADA_GPT_HOLE_COUNT (sizeof(DADA_GPT_HOLES) / sizeof(DADA_GPT_HOLES[0]))

/* Xiaomi 13 (fuxi, MIUI 14 / Android 13) has vbmeta_a but no pvmfw partitions. */
static const pabl_gpt_hole_def_t FUXI_GPT_HOLES[] = {
    { "vbmeta_a", 198374ULL, 32ULL, SELINUX_CTX_VENDOR_AB_BLK, 0 },
};
#define FUXI_GPT_HOLE_COUNT (sizeof(FUXI_GPT_HOLES) / sizeof(FUXI_GPT_HOLES[0]))

static uint32_t read_le32(const uint8_t *p)
{
    return ((uint32_t)p[0]) |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t read_le64(const uint8_t *p)
{
    return ((uint64_t)p[0]) |
           ((uint64_t)p[1] << 8) |
           ((uint64_t)p[2] << 16) |
           ((uint64_t)p[3] << 24) |
           ((uint64_t)p[4] << 32) |
           ((uint64_t)p[5] << 40) |
           ((uint64_t)p[6] << 48) |
           ((uint64_t)p[7] << 56);
}

static int pread_full(int fd, void *buf, size_t len, uint64_t off)
{
    size_t done = 0;
    while (done < len) {
        ssize_t n = pread(fd, (uint8_t *)buf + done, len - done, (off_t)(off + done));
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) {
            errno = ENODATA;
            return -1;
        }
        done += (size_t)n;
    }
    return 0;
}

static char *trim_ascii(char *s)
{
    while (*s && isspace((unsigned char)*s)) s++;
    size_t n = strlen(s);
    while (n > 0 && isspace((unsigned char)s[n - 1])) {
        s[--n] = '\0';
    }
    return s;
}

static int is_tb522_alias(const char *device_key)
{
    if (!device_key || !device_key[0]) return 0;
    return (strcasecmp(device_key, "mojito") == 0 ||
            strcasecmp(device_key, "tb522fu") == 0 ||
            strcasecmp(device_key, "tb522") == 0 ||
            strcasecmp(device_key, "lenovo-tb522") == 0 ||
            strcasecmp(device_key, "sm8750/lenovo-tb522") == 0);
}

static int is_haotian_alias(const char *device_key)
{
    if (!device_key || !device_key[0]) return 0;
    return (strcasecmp(device_key, "haotian") == 0 ||
            strcasecmp(device_key, "2410DPN6CC") == 0 ||
            strcasecmp(device_key, "xiaomi-haotian") == 0 ||
            strcasecmp(device_key, "sm8750/xiaomi-haotian") == 0);
}

static int is_dada_alias(const char *device_key)
{
    if (!device_key || !device_key[0]) return 0;
    return (strcasecmp(device_key, "dada") == 0 ||
            strcasecmp(device_key, "24129PN74C") == 0 ||
            strcasecmp(device_key, "24129PN74G") == 0 ||
            strcasecmp(device_key, "24129PN74I") == 0 ||
            strcasecmp(device_key, "xiaomi-dada") == 0 ||
            strcasecmp(device_key, "sm8750/xiaomi-dada") == 0);
}

static int is_fuxi_alias(const char *device_key)
{
    if (!device_key || !device_key[0]) return 0;
    return (strcasecmp(device_key, "fuxi") == 0 ||
            strcasecmp(device_key, "2211133C") == 0 ||
            strcasecmp(device_key, "xiaomi-fuxi") == 0 ||
            strcasecmp(device_key, "sm8550/xiaomi-fuxi") == 0);
}

static int lookup_builtin_preset(const char *device_key,
                                 const pabl_gpt_hole_def_t **out_src,
                                 size_t *out_src_count)
{
    if (is_tb522_alias(device_key)) {
        *out_src = TB522_GPT_HOLES;
        *out_src_count = TB522_GPT_HOLE_COUNT;
        return 1;
    }
    if (is_haotian_alias(device_key)) {
        *out_src = HAOTIAN_GPT_HOLES;
        *out_src_count = HAOTIAN_GPT_HOLE_COUNT;
        return 1;
    }
    if (is_dada_alias(device_key)) {
        *out_src = DADA_GPT_HOLES;
        *out_src_count = DADA_GPT_HOLE_COUNT;
        return 1;
    }
    if (is_fuxi_alias(device_key)) {
        *out_src = FUXI_GPT_HOLES;
        *out_src_count = FUXI_GPT_HOLE_COUNT;
        return 1;
    }
    return 0;
}

static int copy_hole_preset(const pabl_gpt_hole_def_t *src, size_t src_count,
                            pabl_gpt_hole_def_t *out, size_t max_out,
                            size_t *out_count)
{
    size_t n = (src_count <= max_out) ? src_count : max_out;
    if (out && n > 0) {
        for (size_t i = 0; i < n; i++) {
            out[i] = src[i];
        }
    }
    if (out_count) *out_count = n;
    return (n == src_count) ? 0 : -1;
}

static int parse_u64_strict(const char *s, uint64_t *out_val)
{
    if (!s || !*s) return -1;
    for (size_t i = 0; s[i]; i++) {
        if (!isdigit((unsigned char)s[i])) return -1;
    }
    errno = 0;
    char *endp = NULL;
    unsigned long long v = strtoull(s, &endp, 10);
    if (errno == ERANGE || !endp || *endp != '\0') {
        return -1;
    }
    *out_val = (uint64_t)v;
    return 0;
}

static int infer_slot_hint(const char *name)
{
    size_t n = strlen(name);
    if (n >= 2 && strcmp(name + n - 2, "_a") == 0) return 0;
    if (n >= 2 && strcmp(name + n - 2, "_b") == 0) return 1;
    return -1;
}

size_t pabl_builtin_gpt_holes_for_device(const char *device_key,
                                         pabl_gpt_hole_def_t *out,
                                         size_t max_out)
{
    const pabl_gpt_hole_def_t *src = NULL;
    size_t src_count = 0;
    if (!lookup_builtin_preset(device_key, &src, &src_count)) {
        return 0;
    }
    size_t n = 0;
    (void)copy_hole_preset(src, src_count, out, max_out, &n);
    return n;
}

int pabl_parse_gpt_holes_spec(const char *spec,
                              pabl_gpt_hole_def_t *out,
                              size_t max_out,
                              size_t *out_count,
                              char *err,
                              size_t err_sz)
{
    if (err && err_sz > 0) err[0] = '\0';
    if (out_count) *out_count = 0;

    if (!spec) {
        return 0;
    }

    size_t spec_len = strlen(spec);
    if (spec_len >= 1024U) {
        if (err && err_sz > 0) {
            snprintf(err, err_sz, "gpt_holes spec too long");
        }
        return -1;
    }

    char buf[1024];
    memcpy(buf, spec, spec_len + 1U);
    char *trimmed = trim_ascii(buf);

    if (*trimmed == '\0' || strcasecmp(trimmed, "none") == 0 || strcmp(trimmed, "0") == 0) {
        return 0;
    }

    const pabl_gpt_hole_def_t *preset_src = NULL;
    size_t preset_count = 0;
    if (lookup_builtin_preset(trimmed, &preset_src, &preset_count)) {
        size_t n = 0;
        if (copy_hole_preset(preset_src, preset_count, out, max_out, &n) != 0) {
            if (err && err_sz > 0) {
                snprintf(err, err_sz, "%s preset exceeds max_out (%zu < %zu)",
                         trimmed, max_out, preset_count);
            }
            return -1;
        }
        if (out_count) *out_count = n;
        return 0;
    }

    pabl_gpt_hole_def_t parsed[PABL_MAX_GPT_HOLES];
    memset(parsed, 0, sizeof(parsed));
    size_t count = 0;
    size_t cap = (max_out < PABL_MAX_GPT_HOLES) ? max_out : PABL_MAX_GPT_HOLES;

    char *cursor = trimmed;
    while (1) {
        char *comma = strchr(cursor, ',');
        if (comma) *comma = '\0';
        char *tok = trim_ascii(cursor);
        if (*tok == '\0') {
            if (err && err_sz > 0) {
                snprintf(err, err_sz, "empty entry in gpt_holes spec");
            }
            return -1;
        }
        if (count >= cap) {
            if (err && err_sz > 0) {
                snprintf(err, err_sz, "too many gpt_holes entries (max=%zu)", cap);
            }
            return -1;
        }

        /* Split first 3 ':' delimiters only so selinux_ctx colons stay intact. */
        char *c1 = strchr(tok, ':');
        if (!c1) {
            if (err && err_sz > 0) {
                snprintf(err, err_sz, "invalid gpt_hole '%s' (expected name:first_lba:num_lbas[:ctx])", tok);
            }
            return -1;
        }
        *c1 = '\0';
        char *c2 = strchr(c1 + 1, ':');
        if (!c2) {
            if (err && err_sz > 0) {
                snprintf(err, err_sz, "invalid gpt_hole '%s' (missing num_lbas)", tok);
            }
            return -1;
        }
        *c2 = '\0';
        char *c3 = strchr(c2 + 1, ':');
        if (c3) {
            *c3 = '\0';
        }

        char *name = trim_ascii(tok);
        char *first_str = trim_ascii(c1 + 1);
        char *num_str = trim_ascii(c2 + 1);
        char *ctx = c3 ? trim_ascii(c3 + 1) : NULL;

        size_t nlen = strlen(name);
        if (nlen == 0 || nlen >= sizeof(parsed[0].name)) {
            if (err && err_sz > 0) {
                snprintf(err, err_sz, "invalid hole name length in gpt_holes spec");
            }
            return -1;
        }
        for (size_t i = 0; i < nlen; i++) {
            unsigned char ch = (unsigned char)name[i];
            if (!isalnum(ch) && ch != '_' && ch != '-') {
                if (err && err_sz > 0) {
                    snprintf(err, err_sz, "invalid character in hole name '%s'", name);
                }
                return -1;
            }
        }

        uint64_t first_lba = 0;
        uint64_t num_lbas = 0;
        if (parse_u64_strict(first_str, &first_lba) != 0 ||
            parse_u64_strict(num_str, &num_lbas) != 0 ||
            num_lbas == 0) {
            if (err && err_sz > 0) {
                snprintf(err, err_sz, "invalid LBA geometry for hole '%s'", name);
            }
            return -1;
        }
        if (first_lba > UINT64_MAX / PABL_SECTOR_SIZE ||
            num_lbas > (UINT64_MAX / PABL_SECTOR_SIZE) - first_lba) {
            if (err && err_sz > 0) {
                snprintf(err, err_sz, "LBA byte offset overflow for hole '%s'", name);
            }
            return -1;
        }

        uint64_t h_last = first_lba + num_lbas - 1ULL;
        for (size_t i = 0; i < count; i++) {
            if (strcmp(parsed[i].name, name) == 0) {
                if (err && err_sz > 0) {
                    snprintf(err, err_sz, "duplicate hole name '%s'", name);
                }
                return -1;
            }
            uint64_t p_first = parsed[i].first_lba;
            uint64_t p_last = parsed[i].first_lba + parsed[i].num_lbas - 1ULL;
            if (!(h_last < p_first || first_lba > p_last)) {
                if (err && err_sz > 0) {
                    snprintf(err, err_sz, "gpt_hole '%s' overlaps '%s'", name, parsed[i].name);
                }
                return -1;
            }
        }

        const char *eff_ctx = (ctx && ctx[0]) ? ctx : SELINUX_CTX_VENDOR_AB_BLK;
        if (strlen(eff_ctx) >= sizeof(parsed[0].selinux_ctx)) {
            if (err && err_sz > 0) {
                snprintf(err, err_sz, "selinux_ctx too long for hole '%s'", name);
            }
            return -1;
        }

        snprintf(parsed[count].name, sizeof(parsed[count].name), "%s", name);
        parsed[count].first_lba = first_lba;
        parsed[count].num_lbas = num_lbas;
        snprintf(parsed[count].selinux_ctx, sizeof(parsed[count].selinux_ctx), "%s", eff_ctx);
        parsed[count].slot_hint = infer_slot_hint(name);
        count++;

        if (!comma) break;
        cursor = comma + 1;
    }

    if (out && count > 0) {
        for (size_t i = 0; i < count; i++) {
            out[i] = parsed[i];
        }
    }
    if (out_count) *out_count = count;
    return 0;
}

int pabl_extract_sd_parent_name(const char *part_base, char *out_disk, size_t out_sz)
{
    if (!part_base || !out_disk || out_sz == 0) {
        return -1;
    }
    if (part_base[0] != 's' || part_base[1] != 'd') {
        return -1;
    }
    size_t i = 2;
    while (part_base[i] >= 'a' && part_base[i] <= 'z') {
        i++;
    }
    if (i <= 2 || part_base[i] == '\0') {
        return -1;
    }
    size_t disk_len = i;
    while (part_base[i] != '\0') {
        if (!isdigit((unsigned char)part_base[i])) {
            return -1;
        }
        i++;
    }
    if (disk_len >= out_sz) {
        return -1;
    }
    memcpy(out_disk, part_base, disk_len);
    out_disk[disk_len] = '\0';
    return 0;
}

int pabl_validate_lun4_gpt_holes_fd(int fd, const char *dev_path,
                                    const pabl_gpt_hole_def_t *holes, size_t hole_count,
                                    uint64_t *out_disk_sz, char *err, size_t err_sz)
{
    const char *label = (dev_path && dev_path[0]) ? dev_path : "<fd>";
    if (err && err_sz > 0) err[0] = '\0';
    if (hole_count > 0 && !holes) {
        if (err && err_sz > 0) {
            snprintf(err, err_sz, "missing GPT hole definitions");
        }
        return -1;
    }

    struct stat st;
    if (fstat(fd, &st) != 0) {
        if (err && err_sz > 0) {
            snprintf(err, err_sz, "fstat %s failed: %s", label, strerror(errno));
        }
        return -1;
    }

    uint64_t disk_sz = 0;
    if (S_ISBLK(st.st_mode)) {
        uint64_t bsz = 0;
        if (ioctl(fd, BLKGETSIZE64, &bsz) != 0) {
            if (err && err_sz > 0) {
                snprintf(err, err_sz, "BLKGETSIZE64 %s failed: %s", label, strerror(errno));
            }
            return -1;
        }
        disk_sz = bsz;
    } else {
        disk_sz = (uint64_t)st.st_size;
    }

    if (disk_sz < 2ULL * PABL_SECTOR_SIZE) {
        if (err && err_sz > 0) {
            snprintf(err, err_sz, "disk %s too small (%llu B)", label, (unsigned long long)disk_sz);
        }
        return -1;
    }

    for (size_t i = 0; i < hole_count; i++) {
        const pabl_gpt_hole_def_t *h = &holes[i];
        if (h->num_lbas == 0 ||
            h->first_lba > UINT64_MAX / PABL_SECTOR_SIZE ||
            h->num_lbas > (UINT64_MAX / PABL_SECTOR_SIZE) - h->first_lba) {
            if (err && err_sz > 0) {
                snprintf(err, err_sz, "invalid LBA geometry for GPT hole %s", h->name);
            }
            return -1;
        }
        uint64_t end_lba = h->first_lba + h->num_lbas;
        uint64_t end_byte = end_lba * PABL_SECTOR_SIZE;
        if (disk_sz < end_byte) {
            if (err && err_sz > 0) {
                snprintf(err, err_sz,
                         "disk %s (%llu B) too small for GPT hole %s (requires >= %llu B)",
                         label, (unsigned long long)disk_sz, h->name, (unsigned long long)end_byte);
            }
            return -1;
        }
    }

    uint8_t hdr[92];
    if (pread_full(fd, hdr, sizeof(hdr), PABL_SECTOR_SIZE) != 0) {
        if (err && err_sz > 0) {
            snprintf(err, err_sz, "read GPT header on %s failed: %s",
                     label, (errno == ENODATA) ? "unexpected EOF" : strerror(errno));
        }
        return -1;
    }
    if (memcmp(hdr, "EFI PART", 8) != 0) {
        if (err && err_sz > 0) {
            snprintf(err, err_sz, "missing GPT header on %s", label);
        }
        return -1;
    }

    uint32_t hdr_size = read_le32(hdr + 12);
    uint64_t first_usable = read_le64(hdr + 40);
    uint64_t last_usable = read_le64(hdr + 48);
    uint64_t part_entry_lba = read_le64(hdr + 72);
    uint32_t num_entries = read_le32(hdr + 80);
    uint32_t entry_size = read_le32(hdr + 84);

    if (hdr_size < 92U || hdr_size > PABL_SECTOR_SIZE ||
        first_usable > last_usable ||
        num_entries < 1U || num_entries > 1024U ||
        entry_size < 128U || entry_size > 4096U) {
        if (err && err_sz > 0) {
            snprintf(err, err_sz,
                     "invalid GPT geometry on %s (hdr_sz=%u usable=%llu..%llu entries=%ux%u)",
                     label, hdr_size, (unsigned long long)first_usable,
                     (unsigned long long)last_usable, num_entries, entry_size);
        }
        return -1;
    }

    for (size_t i = 0; i < hole_count; i++) {
        const pabl_gpt_hole_def_t *h = &holes[i];
        uint64_t h_first = h->first_lba;
        uint64_t h_last = h->first_lba + h->num_lbas - 1ULL;
        if (h_first < first_usable || h_last > last_usable) {
            if (err && err_sz > 0) {
                snprintf(err, err_sz,
                         "GPT hole %s (LBA %llu..%llu) outside usable range (%llu..%llu) on %s",
                         h->name, (unsigned long long)h_first, (unsigned long long)h_last,
                         (unsigned long long)first_usable, (unsigned long long)last_usable, label);
            }
            return -1;
        }
    }

    uint64_t arr_bytes = (uint64_t)num_entries * (uint64_t)entry_size;
    if (part_entry_lba > disk_sz / PABL_SECTOR_SIZE) {
        if (err && err_sz > 0) {
            snprintf(err, err_sz, "GPT entry table LBA %llu out of range on %s",
                     (unsigned long long)part_entry_lba, label);
        }
        return -1;
    }
    uint64_t arr_off = part_entry_lba * PABL_SECTOR_SIZE;
    if (arr_off > disk_sz || arr_bytes > disk_sz - arr_off) {
        if (err && err_sz > 0) {
            snprintf(err, err_sz, "GPT entry table (%llu B @ %llu) out of bounds on %s",
                     (unsigned long long)arr_bytes, (unsigned long long)arr_off, label);
        }
        return -1;
    }

    if (hole_count == 0) {
        if (out_disk_sz) *out_disk_sz = disk_sz;
        return 0;
    }

    uint8_t *entries = malloc((size_t)arr_bytes);
    if (!entries) {
        if (err && err_sz > 0) {
            snprintf(err, err_sz, "oom allocating %llu B for GPT entries",
                     (unsigned long long)arr_bytes);
        }
        return -1;
    }
    if (pread_full(fd, entries, (size_t)arr_bytes, arr_off) != 0) {
        free(entries);
        if (err && err_sz > 0) {
            snprintf(err, err_sz, "read GPT entry table on %s failed: %s",
                     label, (errno == ENODATA) ? "unexpected EOF" : strerror(errno));
        }
        return -1;
    }

    for (uint32_t e = 0; e < num_entries; e++) {
        const uint8_t *ent = entries + (size_t)e * entry_size;
        int type_zero = 1;
        for (size_t k = 0; k < 16; k++) {
            if (ent[k] != 0) {
                type_zero = 0;
                break;
            }
        }
        if (type_zero) continue;

        uint64_t e_first = read_le64(ent + 32);
        uint64_t e_last = read_le64(ent + 40);
        if (e_last < e_first) continue;

        for (size_t i = 0; i < hole_count; i++) {
            const pabl_gpt_hole_def_t *h = &holes[i];
            uint64_t h_first = h->first_lba;
            uint64_t h_last = h->first_lba + h->num_lbas - 1ULL;
            if (e_last < h_first || e_first > h_last) {
                continue;
            }

            char ename[37];
            size_t nlen = 0;
            for (size_t u = 0; u < 36; u++) {
                uint16_t ch = (uint16_t)ent[56 + u * 2] |
                              ((uint16_t)ent[56 + u * 2 + 1] << 8);
                if (ch == 0) break;
                ename[nlen++] = (ch < 0x80U) ? (char)ch : '?';
            }
            ename[nlen] = '\0';

            if (strcmp(ename, h->name) == 0 && e_first == h_first && e_last == h_last) {
                continue;
            }

            if (err && err_sz > 0) {
                snprintf(err, err_sz,
                         "GPT hole %s (LBA %llu..%llu) overlaps partition '%s' (LBA %llu..%llu) on %s",
                         h->name, (unsigned long long)h_first, (unsigned long long)h_last,
                         ename[0] ? ename : "<unnamed>",
                         (unsigned long long)e_first, (unsigned long long)e_last, label);
            }
            free(entries);
            return -1;
        }
    }

    free(entries);
    if (out_disk_sz) *out_disk_sz = disk_sz;
    return 0;
}

int pabl_validate_lun4_gpt_fd(int fd, const char *dev_path, uint64_t *out_disk_sz,
                              char *err, size_t err_sz)
{
    return pabl_validate_lun4_gpt_holes_fd(fd, dev_path,
                                           TB522_GPT_HOLES, TB522_GPT_HOLE_COUNT,
                                           out_disk_sz, err, err_sz);
}
