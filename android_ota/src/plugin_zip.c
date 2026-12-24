#define _GNU_SOURCE
#include "plugin_zip.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>

static uint16_t rd_le16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t rd_le32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static int64_t pz_monotonic_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000LL);
}

static char *pz_trim_ws(char *s)
{
    while (*s && isspace((unsigned char)*s)) s++;
    size_t n = strlen(s);
    while (n > 0 && isspace((unsigned char)s[n - 1])) {
        s[--n] = '\0';
    }
    return s;
}

static int pz_mkdir_p(const char *path, mode_t mode)
{
    char tmp[PATH_MAX];
    if (!path || !path[0]) return -1;
    snprintf(tmp, sizeof(tmp), "%s", path);
    size_t len = strlen(tmp);
    while (len > 1 && tmp[len - 1] == '/') tmp[--len] = '\0';
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, mode) != 0 && errno != EEXIST) return -1;
            *p = '/';
        }
    }
    if (mkdir(tmp, mode) != 0 && errno != EEXIST) return -1;
    return 0;
}

static int pz_rm_rf(const char *path)
{
    struct stat st;
    if (lstat(path, &st) != 0) {
        return (errno == ENOENT) ? 0 : -1;
    }
    if (!S_ISDIR(st.st_mode)) {
        return unlink(path);
    }
    DIR *d = opendir(path);
    if (!d) return -1;
    struct dirent *de;
    int rc = 0;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        char child[PATH_MAX];
        int n = snprintf(child, sizeof(child), "%s/%s", path, de->d_name);
        if (n <= 0 || (size_t)n >= sizeof(child)) {
            rc = -1;
            continue;
        }
        if (pz_rm_rf(child) != 0) rc = -1;
    }
    closedir(d);
    if (rmdir(path) != 0) rc = -1;
    return rc;
}

typedef struct {
    char     raw_name[512];
    char     rel_name[512];
    uint16_t method;
    uint32_t crc32;
    uint32_t comp_size;
    uint32_t uncomp_size;
    uint32_t external_attr;
    uint32_t local_hdr_off;
    int      is_dir;
} zip_ent_t;

static int is_safe_zip_relpath(const char *name)
{
    if (!name || !name[0]) return 0;
    if (name[0] == '/' || name[0] == '\\') return 0;
    if (strchr(name, '\\') != NULL) return 0;
    const char *p = name;
    while (*p) {
        const char *slash = strchr(p, '/');
        size_t seg_len = slash ? (size_t)(slash - p) : strlen(p);
        if (seg_len == 2 && p[0] == '.' && p[1] == '.') return 0;
        if (seg_len == 1 && p[0] == '.') return 0;
        if (seg_len == 0 && slash && slash[1] != '\0') return 0;
        if (!slash) break;
        p = slash + 1;
    }
    return 1;
}

static int parse_zip_central_dir(const uint8_t *buf,
                                 size_t sz,
                                 zip_ent_t *ents,
                                 size_t max_ents,
                                 size_t *out_cnt,
                                 char *err,
                                 size_t err_sz)
{
    *out_cnt = 0;
    if (sz < 22U) {
        snprintf(err, err_sz, "file is too small to be a valid ZIP archive");
        return -1;
    }

    size_t scan_min = (sz > 65557U) ? (sz - 65557U) : 0U;
    ssize_t eocd_off = -1;
    for (ssize_t pos = (ssize_t)sz - 22; pos >= (ssize_t)scan_min; pos--) {
        if (rd_le32(buf + pos) == 0x06054b50U) {
            uint16_t cmt_len = rd_le16(buf + pos + 20);
            if ((size_t)pos + 22U + (size_t)cmt_len == sz) {
                eocd_off = pos;
                break;
            }
        }
    }
    if (eocd_off < 0) {
        snprintf(err, err_sz, "ZIP end-of-central-directory record not found");
        return -1;
    }

    uint16_t disk_no = rd_le16(buf + eocd_off + 4);
    uint16_t cd_disk = rd_le16(buf + eocd_off + 6);
    uint16_t total_ents = rd_le16(buf + eocd_off + 10);
    uint32_t cd_size = rd_le32(buf + eocd_off + 12);
    uint32_t cd_off = rd_le32(buf + eocd_off + 16);

    if (disk_no != 0 || cd_disk != 0) {
        snprintf(err, err_sz, "multi-disk ZIP archives are not supported");
        return -1;
    }
    if (total_ents == 0 || total_ents > max_ents) {
        snprintf(err, err_sz, "ZIP entry count (%u) invalid or exceeds limit (%zu)",
                 (unsigned)total_ents, max_ents);
        return -1;
    }
    if ((uint64_t)cd_off + (uint64_t)cd_size > (uint64_t)sz) {
        snprintf(err, err_sz, "ZIP central directory out of bounds");
        return -1;
    }

    size_t pos = cd_off;
    size_t cd_end = (size_t)cd_off + (size_t)cd_size;
    uint64_t total_uncomp = 0;

    for (uint16_t i = 0; i < total_ents; i++) {
        if (pos + 46U > cd_end || rd_le32(buf + pos) != 0x02014b50U) {
            snprintf(err, err_sz, "corrupt ZIP central directory entry #%u", (unsigned)i);
            return -1;
        }
        uint16_t flags = rd_le16(buf + pos + 8);
        uint16_t method = rd_le16(buf + pos + 10);
        uint32_t crc = rd_le32(buf + pos + 16);
        uint32_t csz = rd_le32(buf + pos + 20);
        uint32_t usz = rd_le32(buf + pos + 24);
        uint16_t nlen = rd_le16(buf + pos + 28);
        uint16_t elen = rd_le16(buf + pos + 30);
        uint16_t clen = rd_le16(buf + pos + 32);
        uint32_t ext_attr = rd_le32(buf + pos + 38);
        uint32_t lhdr_off = rd_le32(buf + pos + 42);

        if (pos + 46U + nlen + elen + clen > cd_end) {
            snprintf(err, err_sz, "truncated ZIP entry #%u metadata", (unsigned)i);
            return -1;
        }
        if (flags & 0x0001U) {
            snprintf(err, err_sz, "encrypted ZIP entries are not supported");
            return -1;
        }
        if (method != 0 && method != 8) {
            snprintf(err, err_sz, "unsupported ZIP compression method %u", (unsigned)method);
            return -1;
        }
        if (nlen == 0 || nlen >= sizeof(ents[0].raw_name)) {
            snprintf(err, err_sz, "ZIP entry filename length invalid (%u)", (unsigned)nlen);
            return -1;
        }

        uint32_t unix_mode = (ext_attr >> 16) & 0xFFFFU;
        if ((unix_mode & S_IFMT) == S_IFLNK) {
            snprintf(err, err_sz, "ZIP archive contains forbidden symlink entry");
            return -1;
        }

        zip_ent_t *e = &ents[*out_cnt];
        memset(e, 0, sizeof(*e));
        memcpy(e->raw_name, buf + pos + 46U, nlen);
        e->raw_name[nlen] = '\0';
        e->method = method;
        e->crc32 = crc;
        e->comp_size = csz;
        e->uncomp_size = usz;
        e->external_attr = ext_attr;
        e->local_hdr_off = lhdr_off;
        e->is_dir = (e->raw_name[nlen - 1] == '/') ? 1 : 0;

        /* Skip macOS __MACOSX resource junk if present */
        if (strncmp(e->raw_name, "__MACOSX/", 9) == 0) {
            pos += 46U + nlen + elen + clen;
            continue;
        }

        if (!is_safe_zip_relpath(e->raw_name)) {
            snprintf(err, err_sz, "unsafe path in ZIP archive: '%s'", e->raw_name);
            return -1;
        }
        if (csz == 0xFFFFFFFFU || usz == 0xFFFFFFFFU) {
            snprintf(err, err_sz, "ZIP64 entries are not supported");
            return -1;
        }
        total_uncomp += (uint64_t)usz;
        if (total_uncomp > PABL_PLUGIN_ZIP_MAX_UNCOMP) {
            snprintf(err, err_sz, "ZIP uncompressed size exceeds limit (%llu B)",
                     (unsigned long long)PABL_PLUGIN_ZIP_MAX_UNCOMP);
            return -1;
        }

        (*out_cnt)++;
        pos += 46U + nlen + elen + clen;
    }

    if (*out_cnt == 0) {
        snprintf(err, err_sz, "ZIP archive contains no usable entries");
        return -1;
    }
    return 0;
}

static int extract_zip_entry_mem(const uint8_t *zip_buf,
                                 size_t zip_sz,
                                 const zip_ent_t *e,
                                 uint8_t **out_data,
                                 size_t *out_len,
                                 char *err,
                                 size_t err_sz)
{
    *out_data = NULL;
    *out_len = 0;

    if ((uint64_t)e->local_hdr_off + 30U > (uint64_t)zip_sz ||
        rd_le32(zip_buf + e->local_hdr_off) != 0x04034b50U) {
        snprintf(err, err_sz, "corrupt local header for '%s'", e->raw_name);
        return -1;
    }
    uint16_t lnlen = rd_le16(zip_buf + e->local_hdr_off + 26);
    uint16_t lelen = rd_le16(zip_buf + e->local_hdr_off + 28);
    uint64_t data_off = (uint64_t)e->local_hdr_off + 30U + lnlen + lelen;
    if (data_off + (uint64_t)e->comp_size > (uint64_t)zip_sz) {
        snprintf(err, err_sz, "truncated compressed payload for '%s'", e->raw_name);
        return -1;
    }

    uint8_t *out = (uint8_t *)malloc((size_t)e->uncomp_size + 1U);
    if (!out) {
        snprintf(err, err_sz, "out of memory extracting '%s'", e->raw_name);
        return -1;
    }

    const uint8_t *comp_ptr = zip_buf + data_off;
    if (e->method == 0) {
        if (e->comp_size != e->uncomp_size) {
            free(out);
            snprintf(err, err_sz, "STORE size mismatch for '%s'", e->raw_name);
            return -1;
        }
        if (e->uncomp_size > 0) {
            memcpy(out, comp_ptr, e->uncomp_size);
        }
    } else if (e->method == 8) {
        z_stream zs;
        memset(&zs, 0, sizeof(zs));
        if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) {
            free(out);
            snprintf(err, err_sz, "inflateInit2 failed for '%s'", e->raw_name);
            return -1;
        }
        zs.next_in = (Bytef *)comp_ptr;
        zs.avail_in = e->comp_size;
        zs.next_out = (Bytef *)out;
        zs.avail_out = e->uncomp_size;
        int zrc = inflate(&zs, Z_FINISH);
        size_t produced = zs.total_out;
        inflateEnd(&zs);
        if ((zrc != Z_STREAM_END && !(e->uncomp_size == 0 && zrc == Z_OK)) ||
            produced != (size_t)e->uncomp_size) {
            free(out);
            snprintf(err, err_sz, "DEFLATE decompression failed for '%s' (zrc=%d)", e->raw_name, zrc);
            return -1;
        }
    } else {
        free(out);
        snprintf(err, err_sz, "unsupported compression method %u", (unsigned)e->method);
        return -1;
    }

    uint32_t actual_crc = pabl_crc32_update(0U, out, e->uncomp_size);
    if (actual_crc != e->crc32) {
        free(out);
        snprintf(err, err_sz, "CRC32 mismatch on '%s' (got 0x%08x expected 0x%08x)",
                 e->raw_name, actual_crc, e->crc32);
        return -1;
    }
    out[e->uncomp_size] = '\0';
    *out_data = out;
    *out_len = e->uncomp_size;
    return 0;
}

typedef struct {
    char id[49];
    char name[65];
    char version[33];
    char description[161];
    int  api_version;
    int  customize_timeout_sec;
    char exec_files[16][128];
    size_t exec_file_count;
} plugin_prop_t;

static int parse_plugin_prop_buf(const char *buf, plugin_prop_t *prop, char *err, size_t err_sz)
{
    memset(prop, 0, sizeof(*prop));
    prop->customize_timeout_sec = PABL_PLUGIN_CUSTOMIZE_DEF_TIMEOUT_SEC;

    char *copy = strdup(buf ? buf : "");
    if (!copy) {
        snprintf(err, err_sz, "out of memory");
        return -1;
    }

    char *saveptr = NULL;
    char *line = strtok_r(copy, "\n", &saveptr);
    while (line) {
        char *s = pz_trim_ws(line);
        if (*s && *s != '#') {
            char *eq = strchr(s, '=');
            if (eq) {
                *eq = '\0';
                char *k = pz_trim_ws(s);
                char *v = pz_trim_ws(eq + 1);
                if (strcmp(k, "id") == 0) {
                    snprintf(prop->id, sizeof(prop->id), "%s", v);
                } else if (strcmp(k, "api_version") == 0) {
                    prop->api_version = atoi(v);
                } else if (strcmp(k, "name") == 0) {
                    pabl_plugin_sanitize_line(v, prop->name, sizeof(prop->name));
                } else if (strcmp(k, "version") == 0) {
                    pabl_plugin_sanitize_line(v, prop->version, sizeof(prop->version));
                } else if (strcmp(k, "description") == 0) {
                    pabl_plugin_sanitize_line(v, prop->description, sizeof(prop->description));
                } else if (strcmp(k, "customize_timeout_sec") == 0) {
                    int t = atoi(v);
                    if (t >= 5 && t <= PABL_PLUGIN_CUSTOMIZE_MAX_TIMEOUT_SEC) {
                        prop->customize_timeout_sec = t;
                    }
                } else if (strcmp(k, "exec_files") == 0) {
                    char ecopy[512];
                    snprintf(ecopy, sizeof(ecopy), "%s", v);
                    char *esave = NULL;
                    char *etok = strtok_r(ecopy, ",", &esave);
                    while (etok && prop->exec_file_count < 16U) {
                        char *et = pz_trim_ws(etok);
                        if (*et) {
                            snprintf(prop->exec_files[prop->exec_file_count++],
                                     sizeof(prop->exec_files[0]), "%s", et);
                        }
                        etok = strtok_r(NULL, ",", &esave);
                    }
                }
            }
        }
        line = strtok_r(NULL, "\n", &saveptr);
    }
    free(copy);

    if (!pabl_plugin_id_valid(prop->id)) {
        snprintf(err, err_sz, "%s missing or invalid id='%s'", PABL_PLUGIN_PROP_FILENAME, prop->id);
        return -1;
    }
    if (prop->api_version != (int)PABL_PLUGIN_API_VERSION) {
        snprintf(err, err_sz, "%s unsupported api_version=%d (expected %u)",
                 PABL_PLUGIN_PROP_FILENAME, prop->api_version, PABL_PLUGIN_API_VERSION);
        return -1;
    }
    return 0;
}

static int file_should_be_executable(const char *rel_name,
                                     const uint8_t *data,
                                     size_t len,
                                     uint32_t external_attr,
                                     const char *entry_rel,
                                     const plugin_prop_t *prop)
{
    if (strcmp(rel_name, PABL_PLUGIN_CUSTOMIZE_SH) == 0) return 1;
    if (entry_rel && entry_rel[0] && strcmp(rel_name, entry_rel) == 0) return 1;
    size_t rlen = strlen(rel_name);
    if (rlen >= 3U && strcmp(rel_name + rlen - 3U, ".sh") == 0) return 1;
    for (size_t i = 0; i < prop->exec_file_count; i++) {
        if (strcmp(rel_name, prop->exec_files[i]) == 0) return 1;
    }
    /* Detect ELF binary or shebang script automatically (handles Windows-built ZIPs) */
    if (len >= 4U && data[0] == 0x7F && data[1] == 'E' && data[2] == 'L' && data[3] == 'F') {
        return 1;
    }
    if (len >= 2U && data[0] == '#' && data[1] == '!') {
        return 1;
    }
    /* Honor UNIX execute bit from ZIP external_attr if present */
    uint32_t umode = (external_attr >> 16) & 0xFFFFU;
    if ((umode & 0111U) != 0) return 1;
    return 0;
}

static int run_plugin_customize(const pabl_plugin_paths_t *paths,
                                const char *plugin_id,
                                const char *install_dir,
                                const char *customize_abs,
                                int active_slot,
                                const char *byname_dir,
                                const char *device_key,
                                int timeout_sec,
                                char *err,
                                size_t err_sz)
{
    char pdata_dir[PATH_MAX];
    snprintf(pdata_dir, sizeof(pdata_dir), "%s/plugin_data/%s", paths->data_dir, plugin_id);
    (void)pz_mkdir_p(pdata_dir, 0700);

    int out_pipe[2] = { -1, -1 };
    if (pipe2(out_pipe, O_CLOEXEC) != 0) {
        snprintf(err, err_sz, "pipe2 failed: %s", strerror(errno));
        return -1;
    }
    int rfl = fcntl(out_pipe[0], F_GETFL, 0);
    if (rfl >= 0) (void)fcntl(out_pipe[0], F_SETFL, rfl | O_NONBLOCK);

    fflush(stdout);
    fflush(stderr);
    pid_t pid = fork();
    if (pid < 0) {
        int e = errno;
        close(out_pipe[0]);
        close(out_pipe[1]);
        snprintf(err, err_sz, "fork for customize.sh failed: %s", strerror(e));
        return -1;
    }

    if (pid == 0) {
        (void)setpgid(0, 0);
        close(out_pipe[0]);

        /* Strict non-interactive execution: bind stdin to /dev/null */
        int dn = open("/dev/null", O_RDONLY);
        if (dn >= 0) {
            dup2(dn, STDIN_FILENO);
            if (dn > 2) close(dn);
        }
        dup2(out_pipe[1], STDOUT_FILENO);
        dup2(out_pipe[1], STDERR_FILENO);
        if (out_pipe[1] > 2) close(out_pipe[1]);

        if (chdir(install_dir) != 0) {
            (void)chdir("/");
        }

#ifdef __ANDROID__
        setenv("PATH", "/data/adb/ksu/bin:/system/bin:/vendor/bin:/sbin", 1);
#endif
        setenv("PABL_API_VERSION", "1", 1);
        setenv("PABL_NONINTERACTIVE", "1", 1);
        setenv("PABL_INSTALL_MODE", "1", 1);
        setenv("PABL_BIN", paths->pabl_bin, 1);
        setenv("PABL_MOD_DIR", paths->mod_dir, 1);
        setenv("PABL_DATA_DIR", paths->data_dir, 1);
        setenv("PABL_RUN_DIR", paths->run_dir, 1);
        setenv("PABL_PLUGIN_ID", plugin_id, 1);
        setenv("PABL_PLUGIN_DIR", install_dir, 1);
        setenv("PABL_PLUGIN_DATA_DIR", pdata_dir, 1);
        setenv("PABL_ACTIVE_SLOT", (active_slot == 0) ? "a" : "b", 1);
        setenv("PABL_ACTIVE_SUFFIX", (active_slot == 0) ? "_a" : "_b", 1);
        setenv("PABL_TARGET_SLOT", (active_slot == 0) ? "b" : "a", 1);
        setenv("PABL_TARGET_SUFFIX", (active_slot == 0) ? "_b" : "_a", 1);
        setenv("PABL_BYNAME_DIR", (byname_dir && byname_dir[0]) ? byname_dir : PABL_BYNAME_DIR_A, 1);
        setenv("PABL_DEVICE_KEY", (device_key && device_key[0]) ? device_key : "unknown", 1);
        if (paths->host_test_mode) {
            setenv("PABL_HOST_TEST", "1", 1);
        }

        char *argv[] = { (char *)customize_abs, NULL };
        execv(customize_abs, argv);
        if (paths->host_test_mode && errno == ENOENT && access("/system/bin/sh", X_OK) != 0) {
            int sfd = open(customize_abs, O_RDONLY);
            if (sfd >= 0) {
                char hdr[32] = {0};
                ssize_t hn = read(sfd, hdr, sizeof(hdr) - 1);
                close(sfd);
                if (hn > 2 && strncmp(hdr, "#!/system/bin/sh", 16) == 0) {
                    char *sh_argv[] = { (char *)"/bin/sh", (char *)customize_abs, NULL };
                    execv("/bin/sh", sh_argv);
                }
            }
        }
        _exit(127);
    }

    (void)setpgid(pid, pid);
    close(out_pipe[1]);

    if (timeout_sec < 5) timeout_sec = 5;
    if (timeout_sec > PABL_PLUGIN_CUSTOMIZE_MAX_TIMEOUT_SEC) {
        timeout_sec = PABL_PLUGIN_CUSTOMIZE_MAX_TIMEOUT_SEC;
    }
    int64_t deadline = pz_monotonic_ms() + (int64_t)timeout_sec * 1000LL;
    int child_exited = 0;
    int pipe_open = 1;
    int status = 0;
    int timed_out = 0;
    int need_trailing_nl = 0;
    char last_line[220] = {0};
    char line_acc[512];
    size_t acc_len = 0;

    while (!child_exited || pipe_open) {
        if (!child_exited) {
            pid_t wr = waitpid(pid, &status, WNOHANG);
            if (wr == pid || (wr < 0 && errno == ECHILD)) {
                child_exited = 1;
            }
        }
        if (pipe_open) {
            struct pollfd pfd;
            pfd.fd = out_pipe[0];
            pfd.events = POLLIN | POLLHUP | POLLERR;
            pfd.revents = 0;
            int wait_ms = 0;
            if (!child_exited) {
                int64_t rem = deadline - pz_monotonic_ms();
                if (rem <= 0) {
                    timed_out = 1;
                    break;
                }
                wait_ms = (rem > 100) ? 100 : (int)rem;
            }
            int pr = poll(&pfd, 1, wait_ms);
            if (pr > 0 && (pfd.revents & (POLLIN | POLLHUP | POLLERR))) {
                char rbuf[512];
                for (;;) {
                    ssize_t nr = read(out_pipe[0], rbuf, sizeof(rbuf));
                    if (nr > 0) {
                        (void)fwrite(rbuf, 1, (size_t)nr, stdout);
                        fflush(stdout);
                        need_trailing_nl = (rbuf[nr - 1] != '\n') ? 1 : 0;
                        for (ssize_t i = 0; i < nr; i++) {
                            if (rbuf[i] == '\n') {
                                line_acc[acc_len] = '\0';
                                char *t = pz_trim_ws(line_acc);
                                if (*t) pabl_plugin_sanitize_line(t, last_line, sizeof(last_line));
                                acc_len = 0;
                            } else if (acc_len + 1 < sizeof(line_acc)) {
                                line_acc[acc_len++] = rbuf[i];
                            }
                        }
                    } else if (nr == 0) {
                        pipe_open = 0;
                        break;
                    } else {
                        if (errno == EAGAIN || errno == EWOULDBLOCK) {
                            if (child_exited) pipe_open = 0;
                            break;
                        }
                        if (errno == EINTR) continue;
                        pipe_open = 0;
                        break;
                    }
                }
            } else if (child_exited) {
                pipe_open = 0;
            }
        } else if (!child_exited) {
            if (pz_monotonic_ms() >= deadline) {
                timed_out = 1;
                break;
            }
            usleep(50000);
        }
    }

    if (need_trailing_nl) {
        putchar('\n');
        fflush(stdout);
    }
    if (acc_len > 0) {
        line_acc[acc_len] = '\0';
        char *t = pz_trim_ws(line_acc);
        if (*t) pabl_plugin_sanitize_line(t, last_line, sizeof(last_line));
    }
    close(out_pipe[0]);

    if (timed_out) {
        (void)kill(-pid, SIGTERM);
        int64_t kdl = pz_monotonic_ms() + 2000;
        while (!child_exited && pz_monotonic_ms() < kdl) {
            pid_t wr = waitpid(pid, &status, WNOHANG);
            if (wr == pid || (wr < 0 && errno == ECHILD)) {
                child_exited = 1;
                break;
            }
            usleep(50000);
        }
        if (!child_exited) {
            (void)kill(-pid, SIGKILL);
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        }
        snprintf(err, err_sz, "customize.sh timed out after %ds (interactive prompts are forbidden)",
                 timeout_sec);
        return -1;
    }

    /* Clean up any stray background children spawned by customize.sh */
    (void)kill(-pid, SIGTERM);

    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        int rc = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        snprintf(err, err_sz, "customize.sh failed (rc=%d)%s%s",
                 rc, last_line[0] ? ": " : "", last_line[0] ? last_line : "");
        return -1;
    }
    return 0;
}

int pabl_plugin_install_zip(const pabl_plugin_paths_t *paths,
                            const char *zip_path,
                            int active_slot,
                            const char *byname_dir,
                            const char *device_key,
                            pabl_plugin_install_result_t *out_res,
                            char *err,
                            size_t err_sz)
{
    if (out_res) memset(out_res, 0, sizeof(*out_res));
    if (!paths || !zip_path || !zip_path[0]) {
        snprintf(err, err_sz, "invalid arguments");
        return -1;
    }

    int zfd = open(zip_path, O_RDONLY | O_CLOEXEC);
    if (zfd < 0) {
        snprintf(err, err_sz, "open %s failed: %s", zip_path, strerror(errno));
        return -1;
    }
    struct stat zst;
    if (fstat(zfd, &zst) != 0 || !S_ISREG(zst.st_mode) || zst.st_size < 22) {
        close(zfd);
        snprintf(err, err_sz, "invalid plugin ZIP file '%s'", zip_path);
        return -1;
    }
    if ((uint64_t)zst.st_size > PABL_PLUGIN_ZIP_MAX_SIZE) {
        close(zfd);
        snprintf(err, err_sz, "plugin ZIP exceeds max size (%llu MiB)",
                 (unsigned long long)(PABL_PLUGIN_ZIP_MAX_SIZE / (1024ULL * 1024ULL)));
        return -1;
    }

    size_t zip_sz = (size_t)zst.st_size;
    printf("- Reading plugin archive (%llu bytes)...\n", (unsigned long long)zst.st_size);
    fflush(stdout);
    uint8_t *zip_buf = (uint8_t *)malloc(zip_sz);
    if (!zip_buf) {
        close(zfd);
        snprintf(err, err_sz, "out of memory reading ZIP");
        return -1;
    }
    size_t rd_done = 0;
    while (rd_done < zip_sz) {
        ssize_t r = read(zfd, zip_buf + rd_done, zip_sz - rd_done);
        if (r < 0) {
            if (errno == EINTR) continue;
            free(zip_buf);
            close(zfd);
            snprintf(err, err_sz, "read ZIP failed: %s", strerror(errno));
            return -1;
        }
        if (r == 0) break;
        rd_done += (size_t)r;
    }
    close(zfd);
    if (rd_done != zip_sz) {
        free(zip_buf);
        snprintf(err, err_sz, "short read on ZIP archive");
        return -1;
    }

    zip_ent_t *ents = (zip_ent_t *)calloc(PABL_PLUGIN_ZIP_MAX_ENTRIES, sizeof(zip_ent_t));
    if (!ents) {
        free(zip_buf);
        snprintf(err, err_sz, "out of memory");
        return -1;
    }

    size_t ent_cnt = 0;
    if (parse_zip_central_dir(zip_buf, zip_sz, ents, PABL_PLUGIN_ZIP_MAX_ENTRIES,
                              &ent_cnt, err, err_sz) != 0) {
        free(ents);
        free(zip_buf);
        return -1;
    }

    /* Locate pabl-fb-ota-plugin.prop at archive root OR inside a single common top-level folder */
    char strip_prefix[256] = {0};
    ssize_t prop_idx = -1;
    for (size_t i = 0; i < ent_cnt; i++) {
        if (ents[i].is_dir) continue;
        if (strcmp(ents[i].raw_name, PABL_PLUGIN_PROP_FILENAME) == 0) {
            prop_idx = (ssize_t)i;
            strip_prefix[0] = '\0';
            break;
        }
    }
    if (prop_idx < 0) {
        for (size_t i = 0; i < ent_cnt; i++) {
            if (ents[i].is_dir) continue;
            const char *sl = strchr(ents[i].raw_name, '/');
            if (sl && strcmp(sl + 1, PABL_PLUGIN_PROP_FILENAME) == 0) {
                size_t plen = (size_t)(sl - ents[i].raw_name) + 1U;
                if (plen < sizeof(strip_prefix)) {
                    memcpy(strip_prefix, ents[i].raw_name, plen);
                    strip_prefix[plen] = '\0';
                    prop_idx = (ssize_t)i;
                    break;
                }
            }
        }
        if (prop_idx >= 0 && strip_prefix[0]) {
            size_t plen = strlen(strip_prefix);
            for (size_t i = 0; i < ent_cnt; i++) {
                if (strncmp(ents[i].raw_name, strip_prefix, plen) != 0) {
                    /* Allow root-level pabl-fb-ota-plugin.prop or require all entries share prefix */
                    snprintf(err, err_sz, "ZIP mixes entries outside top folder '%s' ('%s')",
                             strip_prefix, ents[i].raw_name);
                    free(ents);
                    free(zip_buf);
                    return -1;
                }
            }
        }
    }

    if (prop_idx < 0) {
        snprintf(err, err_sz, "missing required marker file '%s' in plugin ZIP",
                 PABL_PLUGIN_PROP_FILENAME);
        free(ents);
        free(zip_buf);
        return -1;
    }

    /* Normalize relative paths and locate plugin.conf */
    size_t plen = strlen(strip_prefix);
    ssize_t conf_idx = -1;
    int has_customize = 0;
    for (size_t i = 0; i < ent_cnt; i++) {
        const char *rel = ents[i].raw_name + plen;
        snprintf(ents[i].rel_name, sizeof(ents[i].rel_name), "%s", rel);
        if (!ents[i].is_dir) {
            if (strcmp(ents[i].rel_name, "plugin.conf") == 0) conf_idx = (ssize_t)i;
            if (strcmp(ents[i].rel_name, PABL_PLUGIN_CUSTOMIZE_SH) == 0) has_customize = 1;
        }
    }
    if (conf_idx < 0) {
        snprintf(err, err_sz, "missing required 'plugin.conf' in plugin ZIP");
        free(ents);
        free(zip_buf);
        return -1;
    }

    /* Parse & validate pabl-fb-ota-plugin.prop */
    uint8_t *prop_data = NULL;
    size_t prop_len = 0;
    if (extract_zip_entry_mem(zip_buf, zip_sz, &ents[prop_idx],
                              &prop_data, &prop_len, err, err_sz) != 0) {
        free(ents);
        free(zip_buf);
        return -1;
    }
    plugin_prop_t prop;
    int prc = parse_plugin_prop_buf((const char *)prop_data, &prop, err, err_sz);
    free(prop_data);
    if (prc != 0) {
        free(ents);
        free(zip_buf);
        return -1;
    }

    /* Peek entry= from plugin.conf so we always mark it 0755 */
    char entry_rel[128] = "hook.sh";
    {
        uint8_t *cdata = NULL;
        size_t clen = 0;
        if (extract_zip_entry_mem(zip_buf, zip_sz, &ents[conf_idx],
                                  &cdata, &clen, err, err_sz) != 0) {
            free(ents);
            free(zip_buf);
            return -1;
        }
        char *ccopy = strdup((const char *)cdata);
        free(cdata);
        if (ccopy) {
            char *sp = NULL;
            char *l = strtok_r(ccopy, "\n", &sp);
            while (l) {
                char *t = pz_trim_ws(l);
                if (strncmp(t, "entry=", 6) == 0) {
                    char *v = pz_trim_ws(t + 6);
                    if (*v) snprintf(entry_rel, sizeof(entry_rel), "%s", v);
                }
                l = strtok_r(NULL, "\n", &sp);
            }
            free(ccopy);
        }
    }

    printf("- Verified %s (id=%s, version=%s)\n",
           PABL_PLUGIN_PROP_FILENAME, prop.id, prop.version[0] ? prop.version : "0.0.0");
    printf("- Decompressing module (%zu entries)...\n", ent_cnt);
    fflush(stdout);

    /* Extract all files into a clean temporary staging dir */
    char work_dir[PATH_MAX];
    snprintf(work_dir, sizeof(work_dir), "%s/work", paths->data_dir);
    (void)pz_mkdir_p(work_dir, 0700);

    char stage_dir[PATH_MAX];
    snprintf(stage_dir, sizeof(stage_dir), "%s/plugin_stage_%s_%d",
             work_dir, prop.id, (int)getpid());
    (void)pz_rm_rf(stage_dir);
    if (pz_mkdir_p(stage_dir, 0755) != 0) {
        snprintf(err, err_sz, "mkdir staging dir %s failed: %s", stage_dir, strerror(errno));
        free(ents);
        free(zip_buf);
        return -1;
    }
    (void)chmod(stage_dir, 0755);

    int extracted_files = 0;
    for (size_t i = 0; i < ent_cnt; i++) {
        if (!ents[i].rel_name[0]) continue;
        char dst[PATH_MAX];
        int dn = snprintf(dst, sizeof(dst), "%s/%s", stage_dir, ents[i].rel_name);
        if (dn <= 0 || (size_t)dn >= sizeof(dst)) {
            snprintf(err, err_sz, "destination path too long for '%s'", ents[i].rel_name);
            goto fail_stage;
        }
        if (ents[i].is_dir) {
            if (pz_mkdir_p(dst, 0755) != 0) {
                snprintf(err, err_sz, "mkdir %s failed: %s", dst, strerror(errno));
                goto fail_stage;
            }
            (void)chmod(dst, 0755);
            continue;
        }

        char parent[PATH_MAX];
        snprintf(parent, sizeof(parent), "%s", dst);
        char *sl = strrchr(parent, '/');
        if (sl && sl != parent) {
            *sl = '\0';
            if (pz_mkdir_p(parent, 0755) != 0) {
                snprintf(err, err_sz, "mkdir parent %s failed: %s", parent, strerror(errno));
                goto fail_stage;
            }
        }

        uint8_t *fdata = NULL;
        size_t flen = 0;
        if (extract_zip_entry_mem(zip_buf, zip_sz, &ents[i], &fdata, &flen, err, err_sz) != 0) {
            goto fail_stage;
        }

        int is_exec = file_should_be_executable(ents[i].rel_name, fdata, flen,
                                                ents[i].external_attr, entry_rel, &prop);
        mode_t fmode = is_exec ? 0755 : 0644;

        /* Normalize CRLF -> LF on shell scripts & .conf/.prop files to avoid Android mksh failures */
        int normalize_lf = 0;
        size_t rlen = strlen(ents[i].rel_name);
        if (strcmp(ents[i].rel_name, PABL_PLUGIN_CUSTOMIZE_SH) == 0 ||
            strcmp(ents[i].rel_name, PABL_PLUGIN_PROP_FILENAME) == 0 ||
            strcmp(ents[i].rel_name, "plugin.conf") == 0 ||
            (rlen >= 3U && strcmp(ents[i].rel_name + rlen - 3U, ".sh") == 0) ||
            (flen >= 2U && fdata[0] == '#' && fdata[1] == '!')) {
            normalize_lf = 1;
        }

        int ofd = open(dst, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, fmode);
        if (ofd < 0) {
            free(fdata);
            snprintf(err, err_sz, "create %s failed: %s", dst, strerror(errno));
            goto fail_stage;
        }
        if (normalize_lf && flen > 0) {
            for (size_t k = 0; k < flen; k++) {
                if (fdata[k] == '\r' && k + 1 < flen && fdata[k + 1] == '\n') continue;
                if (write(ofd, &fdata[k], 1) != 1) {
                    close(ofd);
                    free(fdata);
                    snprintf(err, err_sz, "write %s failed: %s", dst, strerror(errno));
                    goto fail_stage;
                }
            }
        } else if (flen > 0) {
            size_t wdone = 0;
            while (wdone < flen) {
                ssize_t w = write(ofd, fdata + wdone, flen - wdone);
                if (w < 0) {
                    if (errno == EINTR) continue;
                    close(ofd);
                    free(fdata);
                    snprintf(err, err_sz, "write %s failed: %s", dst, strerror(errno));
                    goto fail_stage;
                }
                wdone += (size_t)w;
            }
        }
        (void)fchmod(ofd, fmode);
        if (!paths->host_test_mode && geteuid() == 0) {
            (void)fchown(ofd, 0, 0);
        }
        (void)fsync(ofd);
        close(ofd);
        free(fdata);
        extracted_files++;
    }

    free(ents);
    ents = NULL;
    free(zip_buf);
    zip_buf = NULL;

    /* Validate staged plugin.conf + entry perms using standard discovery validator before committing */
    {
        pabl_plugin_paths_t check_paths = *paths;
        snprintf(check_paths.data_dir, sizeof(check_paths.data_dir), "%s", stage_dir);
        /* Verify plugin.conf parses cleanly via a mini temp root */
        char chk_root[PATH_MAX];
        snprintf(chk_root, sizeof(chk_root), "%s/plugin_chk_%s_%d",
                 work_dir, prop.id, (int)getpid());
        char chk_plugins[PATH_MAX];
        snprintf(chk_plugins, sizeof(chk_plugins), "%s/plugins", chk_root);
        char chk_link[PATH_MAX];
        snprintf(chk_link, sizeof(chk_link), "%s/%s", chk_plugins, prop.id);
        (void)pz_rm_rf(chk_root);
        if (pz_mkdir_p(chk_plugins, 0755) == 0 && symlink(stage_dir, chk_link) == 0) {
            snprintf(check_paths.mod_dir, sizeof(check_paths.mod_dir), "%s/empty_mod", chk_root);
            snprintf(check_paths.data_dir, sizeof(check_paths.data_dir), "%s", chk_root);
            pabl_plugin_desc_t pchk[4];
            size_t pcnt = pabl_plugin_discover(&check_paths, pchk, 4);
            int valid_ok = 0;
            for (size_t i = 0; i < pcnt; i++) {
                if (strcmp(pchk[i].id, prop.id) == 0) {
                    if (pchk[i].valid) {
                        valid_ok = 1;
                    } else {
                        snprintf(err, err_sz, "invalid plugin.conf or entry: %s", pchk[i].invalid_reason);
                    }
                    break;
                }
            }
            (void)pz_rm_rf(chk_root);
            if (!valid_ok) {
                if (!err[0]) snprintf(err, err_sz, "staged plugin failed validation");
                goto fail_stage;
            }
        } else {
            (void)pz_rm_rf(chk_root);
        }
    }

    printf("- Extracted %d file(s) with safe permissions\n", extracted_files);
    printf("- Copying content to user plugin directory (%s/plugins/%s)...\n",
           paths->data_dir, prop.id);
    fflush(stdout);

    /* Atomically swap staging dir into <data_dir>/plugins/<id> with rollback backup */
    char user_plugins_root[PATH_MAX];
    snprintf(user_plugins_root, sizeof(user_plugins_root), "%s/plugins", paths->data_dir);
    if (pz_mkdir_p(user_plugins_root, 0755) != 0) {
        snprintf(err, err_sz, "mkdir %s failed: %s", user_plugins_root, strerror(errno));
        goto fail_stage;
    }

    char final_dir[PATH_MAX];
    char backup_dir[PATH_MAX];
    snprintf(final_dir, sizeof(final_dir), "%s/%s", user_plugins_root, prop.id);
    snprintf(backup_dir, sizeof(backup_dir), "%s/.%s.prev_%d", user_plugins_root, prop.id, (int)getpid());
    (void)pz_rm_rf(backup_dir);

    int had_prev = (access(final_dir, F_OK) == 0);
    if (had_prev) {
        if (rename(final_dir, backup_dir) != 0) {
            snprintf(err, err_sz, "backup existing plugin dir failed: %s", strerror(errno));
            goto fail_stage;
        }
    }

    if (rename(stage_dir, final_dir) != 0) {
        int e = errno;
        if (had_prev) (void)rename(backup_dir, final_dir);
        snprintf(err, err_sz, "install move to %s failed: %s", final_dir, strerror(e));
        goto fail_stage;
    }

    /* Run non-interactive customize.sh if present; roll back on failure */
    if (has_customize) {
        char cust_abs[PATH_MAX];
        snprintf(cust_abs, sizeof(cust_abs), "%s/%s", final_dir, PABL_PLUGIN_CUSTOMIZE_SH);
        (void)chmod(cust_abs, 0755);
        if (!paths->host_test_mode && geteuid() == 0) {
            (void)chown(cust_abs, 0, 0);
        }
        printf("- Running installation script (%s, timeout=%ds)...\n",
               PABL_PLUGIN_CUSTOMIZE_SH, prop.customize_timeout_sec);
        fflush(stdout);

        if (run_plugin_customize(paths, prop.id, final_dir, cust_abs,
                                 active_slot, byname_dir, device_key,
                                 prop.customize_timeout_sec, err, err_sz) != 0) {
            printf("! Installation script failed; rolling back plugin '%s'...\n", prop.id);
            fflush(stdout);
            (void)pz_rm_rf(final_dir);
            if (had_prev) {
                (void)rename(backup_dir, final_dir);
            }
            return -1;
        }
        printf("- Installation script completed successfully\n");
        fflush(stdout);
    }

    if (had_prev) {
        (void)pz_rm_rf(backup_dir);
    }

    if (out_res) {
        snprintf(out_res->plugin_id, sizeof(out_res->plugin_id), "%s", prop.id);
        snprintf(out_res->name, sizeof(out_res->name), "%s", prop.name[0] ? prop.name : prop.id);
        snprintf(out_res->version, sizeof(out_res->version), "%s", prop.version[0] ? prop.version : "0.0.0");
        snprintf(out_res->install_dir, sizeof(out_res->install_dir), "%s", final_dir);
        out_res->had_customize = has_customize;
        out_res->was_upgrade = had_prev;
        out_res->files_extracted = extracted_files;
    }
    return 0;

fail_stage:
    (void)pz_rm_rf(stage_dir);
    free(ents);
    free(zip_buf);
    return -1;
}

int pabl_plugin_remove_user(const pabl_plugin_paths_t *paths,
                            const char *plugin_id,
                            int purge_data,
                            char *err,
                            size_t err_sz)
{
    if (!paths || !pabl_plugin_id_valid(plugin_id)) {
        snprintf(err, err_sz, "invalid plugin id '%s'", plugin_id ? plugin_id : "");
        return -1;
    }
    char udir[PATH_MAX];
    snprintf(udir, sizeof(udir), "%s/plugins/%s", paths->data_dir, plugin_id);
    if (access(udir, F_OK) != 0) {
        snprintf(err, err_sz, "user-installed plugin '%s' not found (built-in module plugins can only be disabled)",
                 plugin_id);
        return -1;
    }
    if (pz_rm_rf(udir) != 0) {
        snprintf(err, err_sz, "failed to remove %s: %s", udir, strerror(errno));
        return -1;
    }
    if (purge_data) {
        char pdata[PATH_MAX], pov[PATH_MAX], pst[PATH_MAX];
        snprintf(pdata, sizeof(pdata), "%s/plugin_data/%s", paths->data_dir, plugin_id);
        snprintf(pov, sizeof(pov), "%s/plugin_overrides/%s.conf", paths->data_dir, plugin_id);
        snprintf(pst, sizeof(pst), "%s/plugin_state/%s.state", paths->run_dir, plugin_id);
        (void)pz_rm_rf(pdata);
        (void)unlink(pov);
        (void)unlink(pst);
    }
    return 0;
}
