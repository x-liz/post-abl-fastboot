#define _GNU_SOURCE
#include "common.h"
#include "event_bus.h"
#include "plugin_zip.h"
#include "http_fetch.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/mount.h>
#include <linux/fs.h>
#include <linux/loop.h>
#include <linux/rtc.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif
#include <sys/types.h>
#include <sys/un.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>

#ifndef __NR_pidfd_open
#define __NR_pidfd_open 434
#endif

#define MAX_PINNED_PARTS 16
#define MAX_SHADOW_LOOPS 32
#define MAX_SYMLINK_ENTS 256

typedef struct {
    char     part_base[32]; /* e.g. "abl", "xbl" */
    char     selinux_ctx[96];
} pinned_part_cfg_t;

typedef struct {
    pinned_part_cfg_t   pinned[MAX_PINNED_PARTS];
    size_t              pinned_count;
    int                 check_oem_pubkey;
    int                 use_pinned_pabl_fb;
    int                 ksud_patch_ota;
    int                 ksud_restore_init_boot;
    char                ksud_kmi[64];
    char                update_manifest_url[512];
    char                device_id[64];
    char                gpt_holes_spec[512];
    pabl_gpt_hole_def_t gpt_holes[PABL_MAX_GPT_HOLES];
    size_t              gpt_hole_count;
    int                 gpt_holes_config_error;
    char                gpt_holes_config_err[160];
    char                detected_device[64];
    char                device_model[64];
    char                effective_device_key[64];
} pabld_config_t;

typedef struct {
    char     byname_name[64]; /* e.g. "vbmeta_a", "boot_b", "abl_b" */
    int      loop_nr;
    char     loop_dev[64];
    char     backing_path[PATH_MAX];
    char     selinux_ctx[96];
    int      is_hole;
    size_t   hole_index;
    uint8_t  init_sha256[32];
} shadow_loop_t;

typedef struct {
    char name[128];
    char target[PATH_MAX];
} symlink_ent_t;

static pabld_config_t g_cfg;
static int g_active_slot = -1; /* 0 = _a, 1 = _b */
static shadow_loop_t g_loops[MAX_SHADOW_LOOPS];
static size_t g_loop_count = 0;
static int g_holes_ready = 0;
static char g_lun4_dev[PATH_MAX] = {0};
static pthread_mutex_t g_mig_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile sig_atomic_t g_mig_active = 0;
static pthread_mutex_t g_ue_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_ue_cond;
static int g_ue_cond_init = 0;
static pid_t g_hooked_ue_pid = -1;
static uint64_t g_prepare_seq = 0;
static int g_global_ue_mounted = 0;
static int g_ue_hook_active = 0;
#ifdef __ANDROID__
static int g_ue_reinject_req = 0;
static int g_daemon_force_reinject = 0;
static char g_daemon_ue_service_hint[64] = {0};
static char g_ue_service_name[64] = "update_engine";
#endif
static volatile sig_atomic_t g_running = 1;
static volatile int g_listen_fd = -1;
static volatile sig_atomic_t g_boot_completed_fired = 0;
static pabl_plugin_paths_t g_plugin_paths;
static int g_plugin_paths_ready = 0;

static void ensure_plugin_paths_init(const char *argv0_opt)
{
    if (!g_plugin_paths_ready) {
        pabl_plugin_paths_init(&g_plugin_paths, argv0_opt);
        g_plugin_paths_ready = 1;
    }
}

static int resolve_platform_byname_dir(char *out_dir, size_t out_sz);

static void build_plugin_exec_ctx(pabl_plugin_exec_ctx_t *ctx,
                                  pabl_event_id_t ev,
                                  int active_slot,
                                  int target_slot,
                                  int budget_ms)
{
    memset(ctx, 0, sizeof(*ctx));
    ctx->event = ev;
    pabl_event_make_tx_id(ctx->tx_id, sizeof(ctx->tx_id));
    ctx->active_slot = (active_slot == 0 || active_slot == 1) ? active_slot : 0;
    ctx->target_slot = (target_slot == 0 || target_slot == 1) ? target_slot : (1 - ctx->active_slot);
    if (resolve_platform_byname_dir(ctx->byname_dir, sizeof(ctx->byname_dir)) != 0) {
        snprintf(ctx->byname_dir, sizeof(ctx->byname_dir), "%s", PABL_BYNAME_DIR_A);
    }
    snprintf(ctx->device_key, sizeof(ctx->device_key), "%s",
             g_cfg.effective_device_key[0] ? g_cfg.effective_device_key : "unknown");
    ctx->ksud_restore_init_boot = g_cfg.ksud_restore_init_boot;
    ctx->ksud_patch_ota = g_cfg.ksud_patch_ota;
    snprintf(ctx->ksud_kmi, sizeof(ctx->ksud_kmi), "%s",
             g_cfg.ksud_kmi[0] ? g_cfg.ksud_kmi : "auto");
    ctx->budget_ms = budget_ms;
}

static void log_kmsg_only(const char *fmt, ...)
{
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    char out[520];
    if (msg[0] != '<') {
        snprintf(out, sizeof(out), "<3>%s", msg);
    } else {
        snprintf(out, sizeof(out), "%s", msg);
    }

    int kfd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    if (kfd >= 0) {
        (void)write(kfd, out, strlen(out));
        close(kfd);
    }
}

static void log_msg(const char *level, const char *fmt, ...)
{
    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    char ts[32];
    strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tm_now);

    fprintf(stderr, "[%s] [%s] %s\n", ts, level, msg);

    int lfd = open(PABL_LOG_FILE, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (lfd >= 0) {
        dprintf(lfd, "[%s] [%s] %s\n", ts, level, msg);
        close(lfd);
    }

    if (strcmp(level, "ERROR") == 0 || strcmp(level, "WARN") == 0) {
        int kfd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
        if (kfd >= 0) {
            dprintf(kfd, "pabld[%s]: %s\n", level, msg);
            close(kfd);
        }
    }
}

static int mkdir_p(const char *path, mode_t mode)
{
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s", path);
    size_t len = strlen(tmp);
    if (len == 0) return -1;
    if (tmp[len - 1] == '/') tmp[len - 1] = '\0';

    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
                return -1;
            }
            *p = '/';
        }
    }
    if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
        return -1;
    }
    return 0;
}

static void ensure_dirs(void)
{
    mkdir_p(PABL_RUN_DIR, 0700);
    (void)chmod(PABL_RUN_DIR, 0700);
    mkdir_p(PABL_PLUGIN_STATE_DIR, 0700);
    mkdir_p(PABL_DATA_DIR, 0700);
    mkdir_p(PABL_PINNED_DIR, 0700);
    mkdir_p(PABL_STOCK_DIR "/slot_a", 0700);
    mkdir_p(PABL_STOCK_DIR "/slot_b", 0700);
    mkdir_p(PABL_WORK_DIR, 0700);
    mkdir_p(PABL_LOGS_DIR, 0700);
    mkdir_p(PABL_PLUGIN_LOGS_DIR, 0700);
    mkdir_p(PABL_USER_PLUGINS_DIR, 0700);
    mkdir_p(PABL_PLUGIN_OVERRIDES_DIR, 0700);
    mkdir_p(PABL_PLUGIN_DATA_DIR, 0700);
}

static const char *slot_suffix(int slot)
{
    return (slot == 0) ? "_a" : "_b";
}

static const char *slot_name(int slot)
{
    return (slot == 0) ? "slot_a" : "slot_b";
}

static const char *default_ctx_for_part(const char *part_base)
{
    if (strcmp(part_base, "boot") == 0 ||
        strcmp(part_base, "init_boot") == 0 ||
        strcmp(part_base, "vendor_boot") == 0) {
        return SELINUX_CTX_BOOT_BLK;
    }
    if (strcmp(part_base, "recovery") == 0) {
        return SELINUX_CTX_RECOVERY_BLK;
    }
    if (strncmp(part_base, "xbl", 3) == 0) {
        return SELINUX_CTX_XBL_BLK;
    }
    return SELINUX_CTX_VENDOR_AB_BLK;
}

static char *trim_ws(char *s)
{
    while (*s && isspace((unsigned char)*s)) s++;
    size_t n = strlen(s);
    while (n > 0 && isspace((unsigned char)s[n - 1])) {
        s[--n] = '\0';
    }
    return s;
}

static void read_android_prop_or_fallback(const char *prop_name, char *out, size_t out_sz);

static void resolve_device_and_holes_profile(void)
{
    char prop_dev[64] = {0};
    read_android_prop_or_fallback("ro.product.device", prop_dev, sizeof(prop_dev));
    if (!prop_dev[0]) {
        read_android_prop_or_fallback("ro.product.vendor.device", prop_dev, sizeof(prop_dev));
    }
    if (!prop_dev[0]) {
        read_android_prop_or_fallback("ro.build.product", prop_dev, sizeof(prop_dev));
    }
    snprintf(g_cfg.detected_device, sizeof(g_cfg.detected_device), "%s",
             prop_dev[0] ? prop_dev : "unknown");

    char prop_model[64] = {0};
    read_android_prop_or_fallback("ro.product.model", prop_model, sizeof(prop_model));
    if (!prop_model[0]) {
        read_android_prop_or_fallback("ro.product.vendor.model", prop_model, sizeof(prop_model));
    }
    snprintf(g_cfg.device_model, sizeof(g_cfg.device_model), "%s",
             prop_model[0] ? prop_model : "unknown");

    if (g_cfg.device_id[0] && strcasecmp(g_cfg.device_id, "auto") != 0) {
        snprintf(g_cfg.effective_device_key, sizeof(g_cfg.effective_device_key), "%s",
                 g_cfg.device_id);
    } else if (strcmp(g_cfg.detected_device, "unknown") != 0) {
        snprintf(g_cfg.effective_device_key, sizeof(g_cfg.effective_device_key), "%s",
                 g_cfg.detected_device);
    } else {
        snprintf(g_cfg.effective_device_key, sizeof(g_cfg.effective_device_key), "%s",
                 g_cfg.device_model);
    }

    g_cfg.gpt_hole_count = 0;
    g_cfg.gpt_holes_config_error = 0;
    g_cfg.gpt_holes_config_err[0] = '\0';

    if (!g_cfg.gpt_holes_spec[0] || strcasecmp(g_cfg.gpt_holes_spec, "auto") == 0) {
        size_t n = pabl_builtin_gpt_holes_for_device(g_cfg.effective_device_key,
                                                     g_cfg.gpt_holes, PABL_MAX_GPT_HOLES);
        if (n == 0 && strcmp(g_cfg.device_model, "unknown") != 0) {
            n = pabl_builtin_gpt_holes_for_device(g_cfg.device_model,
                                                  g_cfg.gpt_holes, PABL_MAX_GPT_HOLES);
        }
        g_cfg.gpt_hole_count = n;
    } else {
        if (pabl_parse_gpt_holes_spec(g_cfg.gpt_holes_spec,
                                      g_cfg.gpt_holes, PABL_MAX_GPT_HOLES,
                                      &g_cfg.gpt_hole_count,
                                      g_cfg.gpt_holes_config_err,
                                      sizeof(g_cfg.gpt_holes_config_err)) != 0) {
            g_cfg.gpt_holes_config_error = 1;
            g_cfg.gpt_hole_count = 0;
        }
    }
}

static int is_valid_pinned_part_name(const char *name, char *err, size_t err_sz)
{
    if (!name || !name[0]) {
        if (err && err_sz) snprintf(err, err_sz, "empty partition name");
        return 0;
    }
    size_t len = strlen(name);
    if (len >= 32U) {
        if (err && err_sz) snprintf(err, err_sz, "partition name '%s' too long (max 31)", name);
        return 0;
    }
    if (name[0] == '-' || name[0] == '.') {
        if (err && err_sz) snprintf(err, err_sz, "invalid partition name '%s'", name);
        return 0;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)name[i];
        if (!isalnum(c) && c != '_' && c != '-') {
            if (err && err_sz) snprintf(err, err_sz, "invalid character in partition name '%s'", name);
            return 0;
        }
    }
    if (len >= 2U && (strcmp(name + len - 2U, "_a") == 0 || strcmp(name + len - 2U, "_b") == 0)) {
        if (err && err_sz) {
            snprintf(err, err_sz, "partition '%s' must be a base name without _a/_b slot suffix", name);
        }
        return 0;
    }
    if (strcmp(name, "boot") == 0) {
        if (err && err_sz) snprintf(err, err_sz, "'boot' is managed by PABL-FB TrailingBoot and cannot be pinned");
        return 0;
    }
    if (strcmp(name, "init_boot") == 0) {
        if (err && err_sz) snprintf(err, err_sz, "'init_boot' is managed by ksud shadow/patch and cannot be pinned");
        return 0;
    }
    ensure_plugin_paths_init(NULL);
    {
        pabl_plugin_desc_t plugins[PABL_MAX_PLUGINS];
        size_t pcnt = pabl_plugin_discover(&g_plugin_paths, plugins, PABL_MAX_PLUGINS);
        char owner[64] = {0};
        if (pabl_plugin_is_part_managed(plugins, pcnt, name, owner, sizeof(owner))) {
            if (err && err_sz) {
                snprintf(err, err_sz, "'%s' is managed by plugin '%s' and cannot be pinned",
                         name, owner);
            }
            return 0;
        }
    }
    return 1;
}

static int parse_pinned_partitions_csv(const char *spec, char out_names[MAX_PINNED_PARTS][32],
                                       size_t *out_count, char *err, size_t err_sz)
{
    if (!out_count) return -1;
    *out_count = 0;
    if (!spec) return 0;

    char copy[1024];
    snprintf(copy, sizeof(copy), "%s", spec);
    char *trimmed = trim_ws(copy);
    if (*trimmed == '\0' || strcasecmp(trimmed, "none") == 0) {
        return 0;
    }

    char *p = trimmed;
    size_t cnt = 0;
    for (;;) {
        char *comma = strchr(p, ',');
        if (comma) *comma = '\0';
        char *tok = trim_ws(p);
        if (*tok == '\0') {
            if (err && err_sz) snprintf(err, err_sz, "empty entry in pinned_partitions list");
            return -1;
        }
        if (!is_valid_pinned_part_name(tok, err, err_sz)) {
            return -1;
        }
        for (size_t i = 0; i < cnt; i++) {
            if (strcmp(out_names[i], tok) == 0) {
                if (err && err_sz) snprintf(err, err_sz, "duplicate partition '%s' in pinned_partitions", tok);
                return -1;
            }
        }
        if (cnt >= MAX_PINNED_PARTS) {
            if (err && err_sz) snprintf(err, err_sz, "too many pinned partitions (max %d)", MAX_PINNED_PARTS);
            return -1;
        }
        snprintf(out_names[cnt], 32, "%s", tok);
        cnt++;
        if (!comma) break;
        p = comma + 1;
    }
    *out_count = cnt;
    return 0;
}

static void set_default_config_values(void)
{
    memset(&g_cfg, 0, sizeof(g_cfg));
    snprintf(g_cfg.pinned[0].part_base, sizeof(g_cfg.pinned[0].part_base), "abl");
    snprintf(g_cfg.pinned[0].selinux_ctx, sizeof(g_cfg.pinned[0].selinux_ctx), "%s", SELINUX_CTX_VENDOR_AB_BLK);
    snprintf(g_cfg.pinned[1].part_base, sizeof(g_cfg.pinned[1].part_base), "xbl");
    snprintf(g_cfg.pinned[1].selinux_ctx, sizeof(g_cfg.pinned[1].selinux_ctx), "%s", SELINUX_CTX_XBL_BLK);
    g_cfg.pinned_count = 2;
    g_cfg.check_oem_pubkey = 1;
    g_cfg.use_pinned_pabl_fb = 0;
    g_cfg.ksud_patch_ota = 1;
    g_cfg.ksud_restore_init_boot = 1;
    snprintf(g_cfg.ksud_kmi, sizeof(g_cfg.ksud_kmi), "auto");
    snprintf(g_cfg.update_manifest_url, sizeof(g_cfg.update_manifest_url),
             "%s", PABL_DEFAULT_UPDATE_JSON_URL);
    snprintf(g_cfg.device_id, sizeof(g_cfg.device_id), "auto");
    snprintf(g_cfg.gpt_holes_spec, sizeof(g_cfg.gpt_holes_spec), "auto");
}

static void load_config_from_path(const char *cfg_path)
{
    set_default_config_values();

    FILE *fp = cfg_path ? fopen(cfg_path, "r") : NULL;
    if (!fp) {
        resolve_device_and_holes_profile();
        return;
    }

    char line[1024];
    while (fgets(line, sizeof(line), fp)) {
        char *s = trim_ws(line);
        if (*s == '\0' || *s == '#') continue;
        char *eq = strchr(s, '=');
        if (!eq) continue;
        *eq = '\0';
        char *k = trim_ws(s);
        char *v = trim_ws(eq + 1);

        if (strcmp(k, "pinned_partitions") == 0) {
            char names[MAX_PINNED_PARTS][32];
            size_t cnt = 0;
            char perr[160] = {0};
            if (parse_pinned_partitions_csv(v, names, &cnt, perr, sizeof(perr)) == 0) {
                g_cfg.pinned_count = cnt;
                for (size_t i = 0; i < cnt; i++) {
                    snprintf(g_cfg.pinned[i].part_base,
                             sizeof(g_cfg.pinned[0].part_base), "%s", names[i]);
                    snprintf(g_cfg.pinned[i].selinux_ctx,
                             sizeof(g_cfg.pinned[0].selinux_ctx), "%s", default_ctx_for_part(names[i]));
                }
            } else {
                g_cfg.pinned_count = 0;
            }
        } else if (strcmp(k, "check_oem_pubkey") == 0) {
            g_cfg.check_oem_pubkey = (atoi(v) != 0);
        } else if (strcmp(k, "use_pinned_pabl_fb") == 0) {
            g_cfg.use_pinned_pabl_fb = (atoi(v) != 0);
        } else if (strcmp(k, "ksud_patch_ota") == 0) {
            g_cfg.ksud_patch_ota = (atoi(v) != 0);
        } else if (strcmp(k, "ksud_restore_init_boot") == 0) {
            g_cfg.ksud_restore_init_boot = (atoi(v) != 0);
        } else if (strcmp(k, "ksud_kmi") == 0) {
            if (*v) {
                snprintf(g_cfg.ksud_kmi, sizeof(g_cfg.ksud_kmi), "%s", v);
            }
        } else if (strcmp(k, "update_manifest_url") == 0) {
            if (*v) {
                snprintf(g_cfg.update_manifest_url, sizeof(g_cfg.update_manifest_url), "%s", v);
            }
        } else if (strcmp(k, "device_id") == 0) {
            if (*v) {
                snprintf(g_cfg.device_id, sizeof(g_cfg.device_id), "%s", v);
            }
        } else if (strcmp(k, "gpt_holes") == 0) {
            snprintf(g_cfg.gpt_holes_spec, sizeof(g_cfg.gpt_holes_spec), "%s",
                     *v ? v : "none");
        }
    }
    fclose(fp);
    resolve_device_and_holes_profile();
}

static void load_config(void)
{
    load_config_from_path(PABL_CONFIG_PATH);
}

static void reload_policy_fields_from_config(void)
{
    FILE *fp = fopen(PABL_CONFIG_PATH, "r");
    if (!fp) return;
    char line[1024];
    while (fgets(line, sizeof(line), fp)) {
        char *s = trim_ws(line);
        if (*s == '\0' || *s == '#') continue;
        char *eq = strchr(s, '=');
        if (!eq) continue;
        *eq = '\0';
        char *k = trim_ws(s);
        char *v = trim_ws(eq + 1);
        if (strcmp(k, "check_oem_pubkey") == 0) {
            g_cfg.check_oem_pubkey = (atoi(v) != 0);
        } else if (strcmp(k, "use_pinned_pabl_fb") == 0) {
            g_cfg.use_pinned_pabl_fb = (atoi(v) != 0);
        } else if (strcmp(k, "ksud_patch_ota") == 0) {
            g_cfg.ksud_patch_ota = (atoi(v) != 0);
        } else if (strcmp(k, "ksud_restore_init_boot") == 0) {
            g_cfg.ksud_restore_init_boot = (atoi(v) != 0);
        } else if (strcmp(k, "ksud_kmi") == 0 && *v) {
            snprintf(g_cfg.ksud_kmi, sizeof(g_cfg.ksud_kmi), "%s", v);
        }
    }
    fclose(fp);
}

static int update_config_kv_batch(const char *cfg_path, const char **keys, const char **vals,
                                  size_t count, char *err, size_t err_sz)
{
    if (!cfg_path || !cfg_path[0]) {
        if (err && err_sz) snprintf(err, err_sz, "empty config path");
        return -1;
    }
    char parent[PATH_MAX];
    snprintf(parent, sizeof(parent), "%s", cfg_path);
    char *slash = strrchr(parent, '/');
    if (slash && slash != parent) {
        *slash = '\0';
        (void)mkdir_p(parent, 0700);
    }

    char tmp[PATH_MAX];
    int tn = snprintf(tmp, sizeof(tmp), "%s.tmp", cfg_path);
    if (tn <= 0 || (size_t)tn >= sizeof(tmp)) {
        if (err && err_sz) snprintf(err, err_sz, "config path too long");
        return -1;
    }
    int out_fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (out_fd < 0) {
        if (err && err_sz) snprintf(err, err_sz, "open %s failed: %s", tmp, strerror(errno));
        return -1;
    }

    int written_flags[32] = {0};
    if (count > 32U) {
        close(out_fd);
        unlink(tmp);
        if (err && err_sz) snprintf(err, err_sz, "too many config keys in batch");
        return -1;
    }

    FILE *in = fopen(cfg_path, "r");
    if (in) {
        char line[1024];
        while (fgets(line, sizeof(line), in)) {
            char copy[1024];
            snprintf(copy, sizeof(copy), "%s", line);
            char *s = trim_ws(copy);
            int matched = -1;
            if (*s != '\0' && *s != '#') {
                char *eq = strchr(s, '=');
                if (eq) {
                    *eq = '\0';
                    char *k = trim_ws(s);
                    for (size_t i = 0; i < count; i++) {
                        if (strcmp(k, keys[i]) == 0) {
                            matched = (int)i;
                            break;
                        }
                    }
                }
            }
            if (matched >= 0) {
                if (!written_flags[matched]) {
                    dprintf(out_fd, "%s=%s\n", keys[matched], vals[matched]);
                    written_flags[matched] = 1;
                }
            } else {
                size_t llen = strlen(line);
                if (llen > 0) {
                    (void)write(out_fd, line, llen);
                    if (line[llen - 1] != '\n') {
                        (void)write(out_fd, "\n", 1);
                    }
                }
            }
        }
        fclose(in);
    }

    for (size_t i = 0; i < count; i++) {
        if (!written_flags[i]) {
            dprintf(out_fd, "%s=%s\n", keys[i], vals[i]);
        }
    }
    if (fsync(out_fd) != 0) {
        int ferr = errno;
        close(out_fd);
        unlink(tmp);
        if (err && err_sz) snprintf(err, err_sz, "fsync %s failed: %s", tmp, strerror(ferr));
        return -1;
    }
    close(out_fd);
    if (rename(tmp, cfg_path) != 0) {
        int rerr = errno;
        unlink(tmp);
        if (err && err_sz) snprintf(err, err_sz, "rename %s -> %s failed: %s", tmp, cfg_path, strerror(rerr));
        return -1;
    }
    return 0;
}

static int detect_active_slot(void)
{
    char pbuf[32] = {0};
    read_android_prop_or_fallback("ro.boot.slot_suffix", pbuf, sizeof(pbuf));
    if (pbuf[0]) {
        char *t = trim_ws(pbuf);
        if (strcmp(t, "_a") == 0 || strcmp(t, "a") == 0) return 0;
        if (strcmp(t, "_b") == 0 || strcmp(t, "b") == 0) return 1;
    }

    const char *proc_paths[] = { "/proc/bootconfig", "/proc/cmdline" };
    for (size_t i = 0; i < 2; i++) {
        int fd = open(proc_paths[i], O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            char buf[8192];
            ssize_t n = read(fd, buf, sizeof(buf) - 1);
            close(fd);
            if (n > 0) {
                buf[n] = '\0';
                if (strstr(buf, "slot_suffix = \"_a\"") || strstr(buf, "androidboot.slot_suffix=_a")) return 0;
                if (strstr(buf, "slot_suffix = \"_b\"") || strstr(buf, "androidboot.slot_suffix=_b")) return 1;
            }
        }
    }
    return -1;
}

static void get_build_fingerprint(char *out, size_t out_sz)
{
    char buf[256] = {0};
    read_android_prop_or_fallback("ro.build.fingerprint", buf, sizeof(buf));
    char *t = trim_ws(buf);
    snprintf(out, out_sz, "%s", *t ? t : "unknown");
}

static int write_kv_meta(const char *path, const char *fmt, ...)
{
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    va_list ap;
    va_start(ap, fmt);
    vdprintf(fd, fmt, ap);
    va_end(ap);
    fsync(fd);
    close(fd);
    if (rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

static void write_baseline_meta(int slot, const char *state, const char *source, const char *fp)
{
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/%s/baseline.meta", PABL_STOCK_DIR, slot_name(slot));
    (void)write_kv_meta(path, "state=%s\nsource=%s\nfingerprint=%s\ntime=%lld\n",
                        state, source, (fp && fp[0]) ? fp : "unknown", (long long)time(NULL));
}

static int read_baseline_meta(int slot, char *out_state, size_t s_sz,
                              char *out_src, size_t src_sz,
                              char *out_fp, size_t fp_sz)
{
    if (out_state && s_sz) out_state[0] = '\0';
    if (out_src && src_sz) out_src[0] = '\0';
    if (out_fp && fp_sz) out_fp[0] = '\0';

    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/%s/baseline.meta", PABL_STOCK_DIR, slot_name(slot));
    FILE *fp = fopen(path, "r");
    if (!fp) return -1;

    char line[384];
    while (fgets(line, sizeof(line), fp)) {
        char *s = trim_ws(line);
        char *eq = strchr(s, '=');
        if (!eq) continue;
        *eq = '\0';
        char *k = trim_ws(s);
        char *v = trim_ws(eq + 1);
        if (strcmp(k, "state") == 0 && out_state) snprintf(out_state, s_sz, "%s", v);
        else if (strcmp(k, "source") == 0 && out_src) snprintf(out_src, src_sz, "%s", v);
        else if (strcmp(k, "fingerprint") == 0 && out_fp) snprintf(out_fp, fp_sz, "%s", v);
    }
    fclose(fp);
    return 0;
}

static void write_pinned_meta(const char *source, int captured_slot)
{
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/pinned.meta", PABL_PINNED_DIR);
    (void)write_kv_meta(path, "source=%s\ncaptured_slot=%s\ntime=%lld\n",
                        source, (captured_slot >= 0) ? slot_suffix(captured_slot) : "manual",
                        (long long)time(NULL));
}

static int read_pinned_meta(char *out_src, size_t src_sz, char *out_slot, size_t slot_sz)
{
    if (out_src && src_sz) snprintf(out_src, src_sz, "unknown");
    if (out_slot && slot_sz) snprintf(out_slot, slot_sz, "unknown");
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/pinned.meta", PABL_PINNED_DIR);
    FILE *fp = fopen(path, "r");
    if (!fp) return -1;
    char line[256];
    while (fgets(line, sizeof(line), fp)) {
        char *s = trim_ws(line);
        char *eq = strchr(s, '=');
        if (!eq) continue;
        *eq = '\0';
        char *k = trim_ws(s);
        char *v = trim_ws(eq + 1);
        if (strcmp(k, "source") == 0 && out_src) snprintf(out_src, src_sz, "%s", v);
        else if (strcmp(k, "captured_slot") == 0 && out_slot) snprintf(out_slot, slot_sz, "%s", v);
    }
    fclose(fp);
    return 0;
}

static int get_fd_byte_size(int fd, uint64_t *out_sz)
{
    struct stat st;
    if (fstat(fd, &st) != 0) return -1;
    if (S_ISBLK(st.st_mode)) {
        uint64_t bsz = 0;
        if (ioctl(fd, BLKGETSIZE64, &bsz) == 0) {
            *out_sz = bsz;
            return 0;
        }
        return -1;
    }
    *out_sz = (uint64_t)st.st_size;
    return 0;
}

static int resolve_platform_byname_dir(char *out_dir, size_t out_sz)
{
    if (!out_dir || out_sz == 0) return -1;
    out_dir[0] = '\0';

    char resolved[PATH_MAX];
    if (realpath("/dev/block/bootdevice/by-name", resolved) != NULL) {
        struct stat st;
        if (stat(resolved, &st) == 0 && S_ISDIR(st.st_mode)) {
            snprintf(out_dir, out_sz, "%s", resolved);
            return 0;
        }
    }

    DIR *d = opendir("/dev/block/platform/soc");
    if (d) {
        char first_cand[PATH_MAX] = {0};
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
            if (strstr(de->d_name, "ufshc") == NULL) continue;
            char cand[PATH_MAX];
            int n = snprintf(cand, sizeof(cand), "/dev/block/platform/soc/%s/by-name", de->d_name);
            if (n <= 0 || (size_t)n >= sizeof(cand)) continue;
            struct stat st;
            if (stat(cand, &st) != 0 || !S_ISDIR(st.st_mode)) continue;
            if (!first_cand[0]) {
                snprintf(first_cand, sizeof(first_cand), "%s", cand);
            }
            char probe[PATH_MAX];
            snprintf(probe, sizeof(probe), "%s/boot_a", cand);
            if (access(probe, F_OK) == 0) {
                snprintf(out_dir, out_sz, "%s", cand);
                closedir(d);
                return 0;
            }
            snprintf(probe, sizeof(probe), "%s/boot_b", cand);
            if (access(probe, F_OK) == 0) {
                snprintf(out_dir, out_sz, "%s", cand);
                closedir(d);
                return 0;
            }
        }
        closedir(d);
        if (first_cand[0]) {
            snprintf(out_dir, out_sz, "%s", first_cand);
            return 0;
        }
    }

    struct stat st_fb;
    if (stat(PABL_BYNAME_DIR_B, &st_fb) == 0 && S_ISDIR(st_fb.st_mode)) {
        snprintf(out_dir, out_sz, "%s", PABL_BYNAME_DIR_B);
        return 0;
    }
    return -1;
}

static int resolve_real_part_dev(const char *part_name, char *out_dev, size_t out_sz)
{
    char link_path[PATH_MAX];
    char resolved[PATH_MAX];
    snprintf(link_path, sizeof(link_path), "%s/%s", PABL_BYNAME_DIR_A, part_name);
    if (realpath(link_path, resolved) != NULL) {
        if (strlen(resolved) >= out_sz) return -1;
        snprintf(out_dev, out_sz, "%s", resolved);
        return 0;
    }
    char plat_byname[PATH_MAX];
    if (resolve_platform_byname_dir(plat_byname, sizeof(plat_byname)) == 0) {
        int n = snprintf(link_path, sizeof(link_path), "%s/%s", plat_byname, part_name);
        if (n > 0 && (size_t)n < sizeof(link_path) && realpath(link_path, resolved) != NULL) {
            if (strlen(resolved) >= out_sz) return -1;
            snprintf(out_dev, out_sz, "%s", resolved);
            return 0;
        }
    }
    return -1;
}

static void resolve_part_selinux_ctx(const char *part_base, int slot, char *out_ctx, size_t out_sz)
{
    if (!out_ctx || out_sz == 0) return;
    snprintf(out_ctx, out_sz, "%s", default_ctx_for_part(part_base));
    if (slot != 0 && slot != 1) return;

    char part_slot[64], real_dev[PATH_MAX];
    snprintf(part_slot, sizeof(part_slot), "%s%s", part_base, slot_suffix(slot));
    if (resolve_real_part_dev(part_slot, real_dev, sizeof(real_dev)) != 0) {
        return;
    }
    char ctx[128] = {0};
    ssize_t n = lgetxattr(real_dev, "security.selinux", ctx, sizeof(ctx) - 1);
    if (n > 0) {
        ctx[n] = '\0';
        if (strncmp(ctx, "u:object_r:", 11) == 0) {
            snprintf(out_ctx, out_sz, "%s", ctx);
        }
    }
}

static int resolve_parent_disk_from_part(const char *part_dev, char *out_disk, size_t out_sz)
{
    if (!part_dev || !part_dev[0] || !out_disk || out_sz == 0) return -1;
    const char *part_base = strrchr(part_dev, '/');
    part_base = part_base ? (part_base + 1) : part_dev;
    if (!part_base[0]) return -1;

    char sys_part[PATH_MAX + 64];
    char real_sys[PATH_MAX];
    snprintf(sys_part, sizeof(sys_part), "/sys/class/block/%s", part_base);
    if (realpath(sys_part, real_sys) != NULL) {
        char part_marker[PATH_MAX + 32];
        snprintf(part_marker, sizeof(part_marker), "%s/partition", real_sys);
        if (access(part_marker, F_OK) == 0) {
            char *slash = strrchr(real_sys, '/');
            if (slash && slash != real_sys) {
                *slash = '\0';
                char parent_part_marker[PATH_MAX + 32];
                char parent_dev_marker[PATH_MAX + 32];
                snprintf(parent_part_marker, sizeof(parent_part_marker), "%s/partition", real_sys);
                snprintf(parent_dev_marker, sizeof(parent_dev_marker), "%s/dev", real_sys);
                if (access(parent_part_marker, F_OK) != 0 && access(parent_dev_marker, R_OK) == 0) {
                    const char *disk_name = strrchr(real_sys, '/');
                    disk_name = disk_name ? (disk_name + 1) : real_sys;
                    int valid_name = (disk_name[0] != '\0');
                    for (size_t i = 0; disk_name[i] != '\0'; i++) {
                        unsigned char c = (unsigned char)disk_name[i];
                        if (!isalnum(c) && c != '_' && c != '-') {
                            valid_name = 0;
                            break;
                        }
                    }
                    if (valid_name) {
                        char cand[PATH_MAX + 32];
                        int n = snprintf(cand, sizeof(cand), "/dev/block/%s", disk_name);
                        if (n > 0 && (size_t)n < sizeof(cand) && (size_t)n < out_sz) {
                            struct stat st;
                            if (stat(cand, &st) == 0 && S_ISBLK(st.st_mode)) {
                                snprintf(out_disk, out_sz, "%s", cand);
                                return 0;
                            }
                        }
                    }
                }
            }
        }
    }

    char disk_name[64];
    if (pabl_extract_sd_parent_name(part_base, disk_name, sizeof(disk_name)) == 0) {
        char cand[PATH_MAX];
        int n = snprintf(cand, sizeof(cand), "/dev/block/%s", disk_name);
        if (n > 0 && (size_t)n < sizeof(cand) && (size_t)n < out_sz) {
            struct stat st;
            if (stat(cand, &st) == 0 && S_ISBLK(st.st_mode)) {
                snprintf(out_disk, out_sz, "%s", cand);
                return 0;
            }
        }
    }
    return -1;
}

static int resolve_lun4_dev(char *out_dev, size_t out_sz, uint64_t *out_disk_sz,
                            char *err, size_t err_sz)
{
    static const char *const anchors[] = { "vbmeta_b", "boot_a", "boot_b", "abl_a", "abl_b" };
    const size_t num_anchors = sizeof(anchors) / sizeof(anchors[0]);

    char resolved_disk[PATH_MAX] = {0};
    size_t matched = 0;

    for (int attempt = 0; attempt < 20; attempt++) {
        resolved_disk[0] = '\0';
        matched = 0;
        for (size_t i = 0; i < num_anchors; i++) {
            char part_dev[PATH_MAX];
            if (resolve_real_part_dev(anchors[i], part_dev, sizeof(part_dev)) != 0) {
                continue;
            }
            char parent_disk[PATH_MAX];
            if (resolve_parent_disk_from_part(part_dev, parent_disk, sizeof(parent_disk)) != 0) {
                if (err && err_sz > 0) {
                    snprintf(err, err_sz, "cannot resolve parent whole-disk for %s (%s)",
                             anchors[i], part_dev);
                }
                return -1;
            }
            if (resolved_disk[0] == '\0') {
                snprintf(resolved_disk, sizeof(resolved_disk), "%s", parent_disk);
            } else if (strcmp(resolved_disk, parent_disk) != 0) {
                if (err && err_sz > 0) {
                    snprintf(err, err_sz,
                             "LUN4 anchor mismatch: %s -> %s vs prior %s",
                             anchors[i], parent_disk, resolved_disk);
                }
                return -1;
            }
            matched++;
        }
        if (matched >= 2) {
            break;
        }
        if (attempt < 19) {
            usleep(100000);
        }
    }

    if (matched < 2 || resolved_disk[0] == '\0') {
        if (err && err_sz > 0) {
            snprintf(err, err_sz,
                     "failed to resolve LUN4 whole-disk from anchor partitions (matched=%zu)",
                     matched);
        }
        return -1;
    }

    int fd = open(resolved_disk, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        if (err && err_sz > 0) {
            snprintf(err, err_sz, "open %s failed: %s", resolved_disk, strerror(errno));
        }
        return -1;
    }
    uint64_t disk_sz = 0;
    int vrc = pabl_validate_lun4_gpt_holes_fd(fd, resolved_disk,
                                             g_cfg.gpt_holes, g_cfg.gpt_hole_count,
                                             &disk_sz, err, err_sz);
    close(fd);
    if (vrc != 0) {
        return -1;
    }

    snprintf(out_dev, out_sz, "%s", resolved_disk);
    if (out_disk_sz) *out_disk_sz = disk_sz;
    return 0;
}

static int atomic_backup_partition(const char *part_dev, const char *dst_path, char *err, size_t err_sz);

static int copy_fd_region(int src_fd, uint64_t src_off, int dst_fd, uint64_t dst_off, uint64_t len)
{
    uint8_t buf[65536];
    uint64_t rem = len;
    uint64_t s = src_off;
    uint64_t d = dst_off;
    while (rem > 0) {
        size_t chunk = (rem > sizeof(buf)) ? sizeof(buf) : (size_t)rem;
        ssize_t n = pread(src_fd, buf, chunk, (off_t)s);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) {
            errno = ENODATA;
            return -1;
        }
        size_t wdone = 0;
        while (wdone < (size_t)n) {
            ssize_t w = pwrite(dst_fd, buf + wdone, (size_t)n - wdone, (off_t)(d + wdone));
            if (w < 0) {
                if (errno == EINTR) continue;
                return -1;
            }
            wdone += (size_t)w;
        }
        s += (uint64_t)n;
        d += (uint64_t)n;
        rem -= (uint64_t)n;
    }
    return 0;
}

static int write_sha256_sidecar(const char *file_path, const uint8_t hash[32])
{
    char sidecar[PATH_MAX];
    char hex[65];
    pabl_sha256_hex(hash, hex);
    snprintf(sidecar, sizeof(sidecar), "%s.sha256", file_path);

    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s.tmp", sidecar);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    dprintf(fd, "%s\n", hex);
    fsync(fd);
    close(fd);
    return rename(tmp, sidecar);
}

static int verify_optional_sha256_sidecar(const char *file_path, uint8_t out_hash[32], char *err, size_t err_sz)
{
    int fd = open(file_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        snprintf(err, err_sz, "cannot open %s: %s", file_path, strerror(errno));
        return -1;
    }
    uint64_t fsz = 0;
    if (get_fd_byte_size(fd, &fsz) != 0 || pabl_sha256_fd(fd, 0, fsz, out_hash) != 0) {
        close(fd);
        snprintf(err, err_sz, "failed hashing %s", file_path);
        return -1;
    }
    close(fd);

    char sidecar[PATH_MAX];
    snprintf(sidecar, sizeof(sidecar), "%s.sha256", file_path);
    FILE *fp = fopen(sidecar, "r");
    if (!fp) {
        return 0; /* sidecar optional if absent */
    }
    char exp_hex[128] = {0};
    if (!fgets(exp_hex, sizeof(exp_hex), fp)) {
        fclose(fp);
        snprintf(err, err_sz, "empty sidecar %s", sidecar);
        return -1;
    }
    fclose(fp);
    char *t = trim_ws(exp_hex);
    char got_hex[65];
    pabl_sha256_hex(out_hash, got_hex);
    if (strncasecmp(t, got_hex, 64) != 0) {
        snprintf(err, err_sz, "sha256 mismatch for %s (got=%s exp=%.64s)", file_path, got_hex, t);
        return -1;
    }
    return 0;
}

static int hex_nibble(unsigned char c)
{
    if (c >= '0' && c <= '9') return (int)(c - '0');
    if (c >= 'a' && c <= 'f') return (int)(c - 'a' + 10);
    if (c >= 'A' && c <= 'F') return (int)(c - 'A' + 10);
    return -1;
}

static int parse_hex64_to_bytes(const char *hex, uint8_t out[32])
{
    if (!hex) return -1;
    for (size_t i = 0; i < 32U; i++) {
        int hi = hex_nibble((unsigned char)hex[i * 2U]);
        int lo = hex_nibble((unsigned char)hex[i * 2U + 1U]);
        if (hi < 0 || lo < 0) return -1;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return 0;
}

static int read_cached_sha256_fast(const char *file_path, uint8_t out_hash[32], char *err, size_t err_sz)
{
    struct stat fst;
    if (stat(file_path, &fst) != 0 || !S_ISREG(fst.st_mode) || fst.st_size <= 0) {
        return verify_optional_sha256_sidecar(file_path, out_hash, err, err_sz);
    }

    char sidecar[PATH_MAX];
    int sn = snprintf(sidecar, sizeof(sidecar), "%s.sha256", file_path);
    if (sn > 0 && (size_t)sn < sizeof(sidecar)) {
        struct stat sst;
        if (stat(sidecar, &sst) == 0 && S_ISREG(sst.st_mode) &&
            (sst.st_mtim.tv_sec > fst.st_mtim.tv_sec ||
             (sst.st_mtim.tv_sec == fst.st_mtim.tv_sec &&
              sst.st_mtim.tv_nsec >= fst.st_mtim.tv_nsec))) {
            FILE *fp = fopen(sidecar, "r");
            if (fp) {
                char exp_hex[128] = {0};
                if (fgets(exp_hex, sizeof(exp_hex), fp)) {
                    char *t = trim_ws(exp_hex);
                    if (strlen(t) >= 64U &&
                        (t[64] == '\0' || isspace((unsigned char)t[64])) &&
                        parse_hex64_to_bytes(t, out_hash) == 0) {
                        fclose(fp);
                        return 0;
                    }
                }
                fclose(fp);
            }
        }
    }

    return verify_optional_sha256_sidecar(file_path, out_hash, err, err_sz);
}

static void detach_stale_loops(void)
{
    for (size_t i = 0; i < g_loop_count && i < MAX_SHADOW_LOOPS; i++) {
        if (strncmp(g_loops[i].loop_dev, "/dev/block/loop", 15) == 0) {
            int lfd = open(g_loops[i].loop_dev, O_RDONLY | O_CLOEXEC);
            if (lfd >= 0) {
                (void)ioctl(lfd, LOOP_CLR_FD, 0);
                close(lfd);
            }
        }
    }
    g_loop_count = 0;

    FILE *fp = fopen(PABL_LOOPS_STATE_PATH, "r");
    if (fp) {
        char line[128];
        while (fgets(line, sizeof(line), fp)) {
            char *dev = trim_ws(line);
            if (strncmp(dev, "/dev/block/loop", 15) == 0) {
                int lfd = open(dev, O_RDONLY | O_CLOEXEC);
                if (lfd >= 0) {
                    (void)ioctl(lfd, LOOP_CLR_FD, 0);
                    close(lfd);
                }
            }
        }
        fclose(fp);
    }
    unlink(PABL_LOOPS_STATE_PATH);
}

static void save_loops_state(void)
{
    int fd = open(PABL_LOOPS_STATE_PATH, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return;
    for (size_t i = 0; i < g_loop_count; i++) {
        dprintf(fd, "%s\n", g_loops[i].loop_dev);
    }
    close(fd);
}

static int ensure_loop_node(int nr, const char *loop_dev)
{
    for (int i = 0; i < 100; i++) {
        if (access(loop_dev, F_OK) == 0) {
            return 0;
        }
        usleep(20000); /* wait up to 2s for ueventd */
    }

    char sys_dev[128];
    snprintf(sys_dev, sizeof(sys_dev), "/sys/class/block/loop%d/dev", nr);
    FILE *fp = fopen(sys_dev, "r");
    if (!fp) {
        log_msg("ERROR", "loop node %s missing and %s unreadable: %s",
                loop_dev, sys_dev, strerror(errno));
        return -1;
    }
    unsigned int maj = 0, min = 0;
    int scanned = fscanf(fp, "%u:%u", &maj, &min);
    fclose(fp);
    if (scanned != 2) {
        log_msg("ERROR", "failed parsing %s", sys_dev);
        return -1;
    }
    if (mknod(loop_dev, S_IFBLK | 0600, makedev(maj, min)) != 0 && errno != EEXIST) {
        log_msg("ERROR", "mknod %s (%u:%u) failed: %s", loop_dev, maj, min, strerror(errno));
        return -1;
    }
    log_msg("INFO", "Created missing loop node %s (%u:%u) via sysfs", loop_dev, maj, min);
    return 0;
}

static int attach_loop_device(const char *backing_path, int readonly, const char *selinux_ctx,
                              int *out_loop_nr, char *out_loop_dev, size_t out_sz)
{
    int nr = -1;
    int bfd = -1;
    int lfd = -1;
    int attached = 0;

    for (int attempt = 0; attempt < 8; attempt++) {
        int ctl = open("/dev/loop-control", O_RDWR | O_CLOEXEC);
        if (ctl < 0) {
            log_msg("ERROR", "open /dev/loop-control failed: %s", strerror(errno));
            return -1;
        }

        nr = ioctl(ctl, LOOP_CTL_GET_FREE);
        close(ctl);
        if (nr < 0) {
            log_msg("ERROR", "LOOP_CTL_GET_FREE failed: %s", strerror(errno));
            return -1;
        }

        snprintf(out_loop_dev, out_sz, "/dev/block/loop%d", nr);
        if (ensure_loop_node(nr, out_loop_dev) != 0) {
            return -1;
        }

        bfd = open(backing_path, (readonly ? O_RDONLY : O_RDWR) | O_CLOEXEC);
        if (bfd < 0) {
            log_msg("ERROR", "open backing %s failed: %s", backing_path, strerror(errno));
            return -1;
        }
        lfd = open(out_loop_dev, (readonly ? O_RDONLY : O_RDWR) | O_CLOEXEC);
        if (lfd < 0) {
            close(bfd);
            log_msg("ERROR", "open %s failed: %s", out_loop_dev, strerror(errno));
            return -1;
        }

        if (ioctl(lfd, LOOP_SET_FD, bfd) == 0) {
            attached = 1;
            break;
        }

        int serr = errno;
        close(lfd);
        close(bfd);
        lfd = -1;
        bfd = -1;

        if ((serr == EBUSY || serr == EAGAIN) && attempt < 7) {
            log_msg("WARN", "LOOP_SET_FD %s -> %s returned %s (attempt %d/8), retrying",
                    out_loop_dev, backing_path, strerror(serr), attempt + 1);
            usleep(50000);
            continue;
        }
        log_msg("ERROR", "LOOP_SET_FD %s -> %s failed: %s", out_loop_dev, backing_path, strerror(serr));
        return -1;
    }

    if (!attached) {
        return -1;
    }

    struct loop_info64 li;
    memset(&li, 0, sizeof(li));
    li.lo_flags = readonly ? LO_FLAGS_READ_ONLY : 0;
    snprintf((char *)li.lo_file_name, LO_NAME_SIZE, "%s", backing_path);
    if (ioctl(lfd, LOOP_SET_STATUS64, &li) != 0) {
        log_msg("WARN", "LOOP_SET_STATUS64 on %s failed: %s", out_loop_dev, strerror(errno));
    }
    if (ioctl(lfd, LOOP_SET_BLOCK_SIZE, (unsigned long)PABL_SECTOR_SIZE) != 0) {
        log_msg("WARN", "LOOP_SET_BLOCK_SIZE(4096) on %s failed: %s", out_loop_dev, strerror(errno));
    }

    close(lfd);
    close(bfd);

    if (selinux_ctx && selinux_ctx[0]) {
        if (lsetxattr(out_loop_dev, "security.selinux", selinux_ctx, strlen(selinux_ctx) + 1, 0) != 0) {
            log_msg("WARN", "lsetxattr(%s, %s) failed: %s", out_loop_dev, selinux_ctx, strerror(errno));
        }
    }

    int pfd = open(out_loop_dev, O_RDONLY | O_CLOEXEC);
    uint8_t probe_buf[4096];
    ssize_t pr = -1;
    int probe_errno = errno;
    if (pfd >= 0) {
        (void)ioctl(pfd, BLKFLSBUF, 0);
        pr = pread(pfd, probe_buf, sizeof(probe_buf), 0);
        probe_errno = errno;
        if (pr <= 0) {
            (void)ioctl(pfd, LOOP_CLR_FD, 0);
        }
        close(pfd);
    }
    if (pr <= 0) {
        log_msg("ERROR", "loop readback probe failed on %s (%s): %s (check kernel sepolicy for loop backing file)",
                out_loop_dev, backing_path, strerror(probe_errno));
        return -1;
    }

    *out_loop_nr = nr;
    return 0;
}

static int hash_path_sha256(const char *path, uint8_t out_sha[32], char *err, size_t err_sz)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        if (err) snprintf(err, err_sz, "cannot open %s: %s", path, strerror(errno));
        return -1;
    }
    uint64_t sz = 0;
    if (get_fd_byte_size(fd, &sz) != 0 || sz == 0 || pabl_sha256_fd(fd, 0, sz, out_sha) != 0) {
        close(fd);
        if (err) snprintf(err, err_sz, "cannot hash %s", path);
        return -1;
    }
    close(fd);
    return 0;
}

static int is_abl_or_xbl_part(const char *part_base)
{
    return (part_base && (strcmp(part_base, "abl") == 0 || strcmp(part_base, "xbl") == 0));
}

static int is_single_pinned_stock_clean_ex(int slot, const char *part_base,
                                           int fast_sidecar,
                                           const uint8_t *opt_stock_sha, int has_stock_sha,
                                           const uint8_t *opt_pinned_sha, int has_pinned_sha,
                                           char *reason_buf, size_t reason_sz)
{
    if (reason_buf && reason_sz) reason_buf[0] = '\0';
    if (!part_base || !part_base[0]) {
        if (reason_buf && reason_sz) snprintf(reason_buf, reason_sz, "invalid partition");
        return 0;
    }

    char state[32] = {0}, src[64] = {0}, fp[256] = {0};
    int has_meta = (read_baseline_meta(slot, state, sizeof(state), src, sizeof(src), fp, sizeof(fp)) == 0);
    if (has_meta && strcmp(state, "CLEAN") != 0) {
        if (reason_buf && reason_sz) snprintf(reason_buf, reason_sz, "marked %s", state[0] ? state : "DIRTY");
        return 0;
    }

    char stock_path[PATH_MAX];
    snprintf(stock_path, sizeof(stock_path), "%s/%s/%s.img",
             PABL_STOCK_DIR, slot_name(slot), part_base);
    if (access(stock_path, R_OK) != 0) {
        if (reason_buf && reason_sz) snprintf(reason_buf, reason_sz, "missing %s", part_base);
        return 0;
    }

    uint8_t s_sha[32];
    char err[128];
    if (has_stock_sha && opt_stock_sha) {
        memcpy(s_sha, opt_stock_sha, 32);
    } else if ((fast_sidecar
                    ? read_cached_sha256_fast(stock_path, s_sha, err, sizeof(err))
                    : verify_optional_sha256_sidecar(stock_path, s_sha, err, sizeof(err))) != 0) {
        if (reason_buf && reason_sz) snprintf(reason_buf, reason_sz, "corrupt %s", part_base);
        return 0;
    }

    int core_bootchain = is_abl_or_xbl_part(part_base);
    if (core_bootchain && (!has_meta || strcmp(src, "native_noavb_confirmed") != 0)) {
        char pinned_path[PATH_MAX];
        snprintf(pinned_path, sizeof(pinned_path), "%s/%s.img", PABL_PINNED_DIR, part_base);
        uint8_t p_sha[32];
        int p_ready = 0;
        if (has_pinned_sha && opt_pinned_sha) {
            memcpy(p_sha, opt_pinned_sha, 32);
            p_ready = 1;
        } else if (access(pinned_path, R_OK) == 0) {
            char perr[128] = {0};
            if ((fast_sidecar
                     ? read_cached_sha256_fast(pinned_path, p_sha, perr, sizeof(perr))
                     : hash_path_sha256(pinned_path, p_sha, NULL, 0)) == 0) {
                p_ready = 1;
            }
        }
        if (p_ready && memcmp(s_sha, p_sha, 32) == 0) {
            if (reason_buf && reason_sz) {
                snprintf(reason_buf, reason_sz, "DIRTY (%s matches pinned NO_AVB)", part_base);
            }
            return 0;
        }
    }

    if (core_bootchain && !has_meta) {
        if (reason_buf && reason_sz) snprintf(reason_buf, reason_sz, "UNVERIFIED (missing baseline.meta)");
        return 0;
    }

    if (reason_buf && reason_sz) {
        snprintf(reason_buf, reason_sz, "CLEAN (%s)",
                 (has_meta && src[0]) ? src : "stock archived");
    }
    return 1;
}

static int is_single_pinned_stock_clean(int slot, const char *part_base, char *reason_buf, size_t reason_sz)
{
    return is_single_pinned_stock_clean_ex(slot, part_base, 0, NULL, 0, NULL, 0, reason_buf, reason_sz);
}

static int is_stock_baseline_clean(int slot, char *reason_buf, size_t reason_sz)
{
    if (g_cfg.pinned_count == 0) {
        char state[32] = {0}, src[64] = {0}, fp[256] = {0};
        int has_meta = (read_baseline_meta(slot, state, sizeof(state), src, sizeof(src), fp, sizeof(fp)) == 0);
        if (has_meta && strcmp(state, "CLEAN") != 0) {
            snprintf(reason_buf, reason_sz, "marked %s", state[0] ? state : "DIRTY");
            return 0;
        }
        snprintf(reason_buf, reason_sz, "CLEAN (no pinned partitions)");
        return 1;
    }

    char last_clean[128] = "CLEAN (verified)";
    for (size_t i = 0; i < g_cfg.pinned_count; i++) {
        char part_reason[128] = {0};
        if (!is_single_pinned_stock_clean(slot, g_cfg.pinned[i].part_base,
                                          part_reason, sizeof(part_reason))) {
            snprintf(reason_buf, reason_sz, "%s", part_reason);
            return 0;
        }
        snprintf(last_clean, sizeof(last_clean), "%s", part_reason);
    }
    snprintf(reason_buf, reason_sz, "%s", last_clean);
    return 1;
}

static void clear_last_error(void)
{
    unlink(PABL_LAST_ERR_FILE);
}

static void record_last_error(const char *err_msg)
{
    char clean[160];
    if (!err_msg || !err_msg[0]) {
        snprintf(clean, sizeof(clean), "migration failed");
    } else if (strstr(err_msg, "OEM AVB pubkey mismatch") != NULL) {
        snprintf(clean, sizeof(clean), "boot signature mismatch!");
    } else {
        size_t j = 0;
        for (size_t i = 0; err_msg[i] && j + 1 < sizeof(clean); i++) {
            unsigned char c = (unsigned char)err_msg[i];
            if (c == '\r' || c == '\n' || c == '\t') c = ' ';
            if (c == ' ' && (j == 0 || clean[j - 1] == ' ')) continue;
            if (c >= 0x20 && c < 0x7F) {
                clean[j++] = (char)c;
            }
        }
        clean[j] = '\0';
        if (j >= 140) {
            memcpy(clean + 136, "...", 4);
        }
    }
    (void)write_kv_meta(PABL_LAST_ERR_FILE, "%s\n", clean);
}

static int read_last_error(char *out, size_t out_sz)
{
    if (!out || out_sz == 0) return -1;
    out[0] = '\0';
    FILE *fp = fopen(PABL_LAST_ERR_FILE, "r");
    if (!fp) return -1;
    char buf[256] = {0};
    if (!fgets(buf, sizeof(buf), fp)) {
        fclose(fp);
        return -1;
    }
    fclose(fp);
    char *t = trim_ws(buf);
    if (!*t) return -1;
    snprintf(out, out_sz, "%s", t);
    return 0;
}

static int check_all_pinned_ready(void)
{
    for (size_t i = 0; i < g_cfg.pinned_count; i++) {
        char ppath[PATH_MAX];
        snprintf(ppath, sizeof(ppath), "%s/%s.img", PABL_PINNED_DIR, g_cfg.pinned[i].part_base);
        uint8_t sha[32];
        char err[128];
        if (access(ppath, R_OK) != 0 || verify_optional_sha256_sidecar(ppath, sha, err, sizeof(err)) != 0) {
            return 0;
        }
    }
    return 1;
}

static void inspect_active_boot_state(int slot, int *out_has_pabl, int *out_boot_ok, const char **out_desc)
{
    int has_pabl = 0;
    int boot_ok = 0;
    const char *desc = "UNKNOWN";
    if (slot >= 0) {
        char bname[32], bdev[PATH_MAX];
        snprintf(bname, sizeof(bname), "boot%s", slot_suffix(slot));
        if (resolve_real_part_dev(bname, bdev, sizeof(bdev)) == 0) {
            int bfd = open(bdev, O_RDONLY | O_CLOEXEC);
            if (bfd >= 0) {
                pabl_trailing_boot_meta_t meta;
                char berr[128];
                if (pabl_inspect_phys_boot_fd(bfd, &meta, NULL, NULL, NULL, berr, sizeof(berr)) == 0) {
                    has_pabl = 1;
                    if (meta.flags & PABL_TB_FLAG_LOSSLESS_AVB) {
                        boot_ok = 1;
                        desc = "LOSSLESS_V2 (self-reconstructs)";
                    } else {
                        char fb[PATH_MAX];
                        snprintf(fb, sizeof(fb), "%s/%s/boot.img", PABL_STOCK_DIR, slot_name(slot));
                        if (access(fb, R_OK) == 0) {
                            boot_ok = 1;
                            desc = "LEGACY_V1 (using stock/boot.img fallback)";
                        } else {
                            desc = "LEGACY_V1 (reflash PABL-FB+kernel_boot OR supply --stock-boot)";
                        }
                    }
                } else {
                    desc = "NO PABL-FB TRAILING BOOT";
                }
                close(bfd);
            }
        }
    }
    if (out_has_pabl) *out_has_pabl = has_pabl;
    if (out_boot_ok) *out_boot_ok = boot_ok;
    if (out_desc) *out_desc = desc;
}

static void update_module_prop_description(const char *migrated_slot_opt)
{
    const char *prop_path = getenv("PABL_MODULE_PROP");
    if (!prop_path || !prop_path[0]) {
        prop_path = PABL_DEFAULT_MODULE_PROP;
    }
    if (access(prop_path, R_OK) != 0) {
        return;
    }

    load_config();
    int slot = detect_active_slot();
    int pinned_ok = check_all_pinned_ready();
    char clean_reason[128] = {0};
    int stock_clean = (slot >= 0) ? is_stock_baseline_clean(slot, clean_reason, sizeof(clean_reason)) : 0;
    int has_pabl = 0, boot_ok = 0;
    inspect_active_boot_state(slot, &has_pabl, &boot_ok, NULL);
    int baseline_ok = (stock_clean && boot_ok);

    char err_txt[160] = {0};
    int has_err = (read_last_error(err_txt, sizeof(err_txt)) == 0);
    if (!has_err) {
        ensure_plugin_paths_init(NULL);
        pabl_plugin_desc_t plugins[PABL_MAX_PLUGINS];
        size_t pcnt = pabl_plugin_discover(&g_plugin_paths, plugins, PABL_MAX_PLUGINS);
        for (size_t i = 0; i < pcnt; i++) {
            if (!plugins[i].enabled) continue;
            if (!plugins[i].valid) {
                snprintf(err_txt, sizeof(err_txt), "plugin %s invalid: %s",
                         plugins[i].id, plugins[i].invalid_reason);
                has_err = 1;
                break;
            }
            pabl_plugin_state_snap_t snap;
            if (pabl_plugin_read_state(&g_plugin_paths, plugins[i].id, &snap) == 0 &&
                strcmp(snap.status, "ERROR") == 0) {
                snprintf(err_txt, sizeof(err_txt), "plugin %s: %s",
                         plugins[i].id, snap.message[0] ? snap.message : snap.code);
                has_err = 1;
                break;
            }
        }
    }

    const char *prefix = "Allows incremental/full OTA when NO_AVB PABL-FB is present. ";
    const char *ok_emo = "\xE2\x9C\x85";
    const char *no_emo = "\xE2\x9D\x8C";
    char new_desc[512];

    if (has_err) {
        snprintf(new_desc, sizeof(new_desc), "%s[Status: ERROR %s, %s]", prefix, no_emo, err_txt);
    } else if (slot >= 0 && !has_pabl) {
        snprintf(new_desc, sizeof(new_desc), "%s[Status: ERROR %s, active boot has no PABL-FB trailing boot]",
                 prefix, no_emo);
    } else if (migrated_slot_opt && migrated_slot_opt[0]) {
        snprintf(new_desc, sizeof(new_desc), "%s[Status: Baseline %s | Pinned %s, migrated to %s, reboot ready]",
                 prefix, ok_emo, ok_emo, migrated_slot_opt);
    } else if (baseline_ok && pinned_ok) {
        snprintf(new_desc, sizeof(new_desc), "%s[Status: Baseline %s | Pinned %s]",
                 prefix, ok_emo, ok_emo);
    } else if (!baseline_ok && pinned_ok) {
        snprintf(new_desc, sizeof(new_desc),
                 "%s[Status: Baseline %s | Pinned %s, apply full OTA or init-baseline first]",
                 prefix, no_emo, ok_emo);
    } else if (baseline_ok && !pinned_ok) {
        snprintf(new_desc, sizeof(new_desc),
                 "%s[Status: Baseline %s | Pinned %s, run capture-pinned first]",
                 prefix, ok_emo, no_emo);
    } else {
        snprintf(new_desc, sizeof(new_desc),
                 "%s[Status: Baseline %s | Pinned %s, run capture-pinned & apply full OTA or init-baseline]",
                 prefix, no_emo, no_emo);
    }

    FILE *in = fopen(prop_path, "r");
    if (!in) return;
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s.tmp", prop_path);
    int out_fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (out_fd < 0) {
        fclose(in);
        return;
    }

    char line[1024];
    int replaced = 0;
    while (fgets(line, sizeof(line), in)) {
        if (strncmp(line, "description=", 12) == 0) {
            dprintf(out_fd, "description=%s\n", new_desc);
            replaced = 1;
        } else {
            size_t len = strlen(line);
            (void)write(out_fd, line, len);
            if (len > 0 && line[len - 1] != '\n') {
                (void)write(out_fd, "\n", 1);
            }
        }
    }
    if (!replaced) {
        dprintf(out_fd, "description=%s\n", new_desc);
    }
    fclose(in);
    (void)fchmod(out_fd, 0644);
    fsync(out_fd);
    close(out_fd);
    if (rename(tmp, prop_path) != 0) {
        unlink(tmp);
    }
}

static int capture_pinned_from_active(int force, int quiet)
{
    ensure_dirs();
    load_config();
    int slot = detect_active_slot();
    if (slot < 0) {
        if (!quiet) fprintf(stderr, "capture-pinned: cannot detect active slot\n");
        return 1;
    }

    int captured_any = 0;
    for (size_t i = 0; i < g_cfg.pinned_count; i++) {
        const pinned_part_cfg_t *pc = &g_cfg.pinned[i];
        char dst[PATH_MAX];
        snprintf(dst, sizeof(dst), "%s/%s.img", PABL_PINNED_DIR, pc->part_base);
        if (!force && access(dst, R_OK) == 0) {
            uint8_t existing_sha[32];
            char err[128];
            if (verify_optional_sha256_sidecar(dst, existing_sha, err, sizeof(err)) == 0) {
                if (!quiet) printf("pinned/%s.img already present (kept; pass --force to recapture)\n", pc->part_base);
                continue;
            }
        }

        char part_slot[64], part_dev[PATH_MAX];
        snprintf(part_slot, sizeof(part_slot), "%s%s", pc->part_base, slot_suffix(slot));
        if (resolve_real_part_dev(part_slot, part_dev, sizeof(part_dev)) != 0) {
            if (!quiet) fprintf(stderr, "capture-pinned: cannot resolve %s\n", part_slot);
            return 1;
        }
        char err[256] = {0};
        if (atomic_backup_partition(part_dev, dst, err, sizeof(err)) != 0) {
            if (!quiet) fprintf(stderr, "capture-pinned: %s\n", err);
            return 1;
        }
        uint8_t sha[32];
        char hex[65] = {0};
        if (hash_path_sha256(dst, sha, NULL, 0) == 0) {
            pabl_sha256_hex(sha, hex);
        }
        if (!quiet) printf("Captured working NO_AVB %s (%s) -> %s (sha256=%.16s...)\n",
                           part_slot, part_dev, dst, hex);
        log_msg("INFO", "Captured pinned/%s.img from active %s (sha256=%.16s...)",
                pc->part_base, part_slot, hex);
        captured_any = 1;
    }

    if (captured_any || force) {
        write_pinned_meta("active_slot_capture", slot);
    }
    update_module_prop_description(NULL);
    return 0;
}

static int read_src_boot_meta(char *out_slot, size_t slot_sz,
                              char *out_fp_hex, size_t fp_sz,
                              uint64_t *out_orig_part_sz, uint32_t *out_payload_crc,
                              uint64_t *out_cache_size, uint64_t *out_cache_ino,
                              long long *out_mtime_sec, long long *out_mtime_nsec,
                              char *out_stock_sha, size_t sha_sz)
{
    if (out_slot && slot_sz) out_slot[0] = '\0';
    if (out_fp_hex && fp_sz) out_fp_hex[0] = '\0';
    if (out_stock_sha && sha_sz) out_stock_sha[0] = '\0';
    if (out_orig_part_sz) *out_orig_part_sz = 0;
    if (out_payload_crc) *out_payload_crc = 0;
    if (out_cache_size) *out_cache_size = 0;
    if (out_cache_ino) *out_cache_ino = 0;
    if (out_mtime_sec) *out_mtime_sec = 0;
    if (out_mtime_nsec) *out_mtime_nsec = 0;

    FILE *fp = fopen(PABL_SRC_BOOT_META_PATH, "r");
    if (!fp) return -1;

    char line[256];
    while (fgets(line, sizeof(line), fp)) {
        char *s = trim_ws(line);
        char *eq = strchr(s, '=');
        if (!eq) continue;
        *eq = '\0';
        char *k = trim_ws(s);
        char *v = trim_ws(eq + 1);
        if (strcmp(k, "slot") == 0 && out_slot) snprintf(out_slot, slot_sz, "%s", v);
        else if (strcmp(k, "phys_fp") == 0 && out_fp_hex) snprintf(out_fp_hex, fp_sz, "%s", v);
        else if (strcmp(k, "orig_partition_size") == 0 && out_orig_part_sz) *out_orig_part_sz = strtoull(v, NULL, 10);
        else if (strcmp(k, "payload_crc32") == 0 && out_payload_crc) *out_payload_crc = (uint32_t)strtoul(v, NULL, 16);
        else if (strcmp(k, "cache_size") == 0 && out_cache_size) *out_cache_size = strtoull(v, NULL, 10);
        else if (strcmp(k, "cache_ino") == 0 && out_cache_ino) *out_cache_ino = strtoull(v, NULL, 10);
        else if (strcmp(k, "cache_mtime_sec") == 0 && out_mtime_sec) *out_mtime_sec = strtoll(v, NULL, 10);
        else if (strcmp(k, "cache_mtime_nsec") == 0 && out_mtime_nsec) *out_mtime_nsec = strtoll(v, NULL, 10);
        else if (strcmp(k, "stock_sha256") == 0 && out_stock_sha) snprintf(out_stock_sha, sha_sz, "%s", v);
    }
    fclose(fp);
    return (out_slot && out_slot[0] && out_fp_hex && out_fp_hex[0]) ? 0 : -1;
}

static int try_reuse_cached_src_boot(int phys_fd, const char *backing_path,
                                     pabl_trailing_boot_meta_t *out_meta,
                                     char out_fp_hex[65], int *out_have_fast)
{
    *out_have_fast = 0;
    if (out_fp_hex) out_fp_hex[0] = '\0';
    if (phys_fd < 0) return 0;

    pabl_trailing_boot_meta_t meta;
    uint8_t phys_fp[32];
    char fast_err[256] = {0};
    if (pabl_read_phys_boot_meta_fast(phys_fd, &meta, phys_fp, fast_err, sizeof(fast_err)) != 0) {
        return 0;
    }
    if (out_meta) *out_meta = meta;
    pabl_sha256_hex(phys_fp, out_fp_hex);
    *out_have_fast = 1;

    struct stat st;
    if (stat(backing_path, &st) != 0 || !S_ISREG(st.st_mode)) {
        return 0;
    }

    char m_slot[32], m_fp[65], m_stock_sha[65];
    uint64_t m_orig_sz = 0, m_cache_sz = 0, m_ino = 0;
    uint32_t m_crc = 0;
    long long m_sec = 0, m_nsec = 0;
    if (read_src_boot_meta(m_slot, sizeof(m_slot), m_fp, sizeof(m_fp),
                           &m_orig_sz, &m_crc, &m_cache_sz, &m_ino,
                           &m_sec, &m_nsec, m_stock_sha, sizeof(m_stock_sha)) != 0) {
        return 0;
    }

    if (strcmp(m_slot, slot_suffix(g_active_slot)) != 0 ||
        strcmp(m_fp, out_fp_hex) != 0 ||
        m_orig_sz != meta.orig_partition_size ||
        m_crc != meta.payload_crc32 ||
        (uint64_t)st.st_size != meta.orig_partition_size ||
        m_cache_sz != (uint64_t)st.st_size ||
        m_ino != (uint64_t)st.st_ino ||
        m_sec != (long long)st.st_mtim.tv_sec ||
        m_nsec != (long long)st.st_mtim.tv_nsec) {
        return 0;
    }

    log_msg("INFO", "Reusing cached lossless stock boot%s (sha256=%s)",
            slot_suffix(g_active_slot), m_stock_sha[0] ? m_stock_sha : "cached");
    return 1;
}

static int restore_init_boot_shadow(int slot, int force, char *out_sha_hex, size_t sha_sz,
                                  char *err, size_t err_sz);

static int setup_shadow_devices(void)
{
    detach_stale_loops();
    g_loop_count = 0;

    if (g_cfg.gpt_holes_config_error) {
        log_msg("ERROR", "invalid gpt_holes config: %s", g_cfg.gpt_holes_config_err);
        return -1;
    }

    if (g_cfg.gpt_hole_count > 0) {
        char lun4_dev[PATH_MAX] = {0};
        uint64_t lun4_sz = 0;
        char lun4_err[256] = {0};
        if (resolve_lun4_dev(lun4_dev, sizeof(lun4_dev), &lun4_sz, lun4_err, sizeof(lun4_err)) != 0) {
            log_msg("ERROR", "resolve LUN4 failed: %s", lun4_err);
            return -1;
        }
        pthread_mutex_lock(&g_ue_lock);
        snprintf(g_lun4_dev, sizeof(g_lun4_dev), "%s", lun4_dev);
        pthread_mutex_unlock(&g_ue_lock);
        log_msg("INFO", "Resolved LUN4 whole-disk device: %s (%llu B, holes=%zu)",
                lun4_dev, (unsigned long long)lun4_sz, g_cfg.gpt_hole_count);

        int sde_fd = open(lun4_dev, O_RDONLY | O_CLOEXEC);
        if (sde_fd < 0) {
            log_msg("ERROR", "open %s failed: %s", lun4_dev, strerror(errno));
            return -1;
        }

        /* 1. Setup RW loops for configured GPT hole partitions */
        for (size_t i = 0; i < g_cfg.gpt_hole_count && g_loop_count < MAX_SHADOW_LOOPS; i++) {
            const pabl_gpt_hole_def_t *h = &g_cfg.gpt_holes[i];
            shadow_loop_t *sl = &g_loops[g_loop_count];
            memset(sl, 0, sizeof(*sl));
            snprintf(sl->byname_name, sizeof(sl->byname_name), "%s", h->name);
            snprintf(sl->backing_path, sizeof(sl->backing_path), "%s/hole_%s.img", PABL_WORK_DIR, h->name);
            snprintf(sl->selinux_ctx, sizeof(sl->selinux_ctx), "%s", h->selinux_ctx);
            sl->is_hole = 1;
            sl->hole_index = i;

            int bfd = open(sl->backing_path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
            if (bfd < 0) {
                close(sde_fd);
                log_msg("ERROR", "create %s failed: %s", sl->backing_path, strerror(errno));
                return -1;
            }
            uint64_t off = h->first_lba * PABL_SECTOR_SIZE;
            uint64_t byte_len = h->num_lbas * PABL_SECTOR_SIZE;
            if (copy_fd_region(sde_fd, off, bfd, 0, byte_len) != 0) {
                int cerr = errno;
                close(bfd);
                close(sde_fd);
                log_msg("ERROR",
                        "failed seeding GPT hole %s: copy from %s (off=%llu len=%llu disk_sz=%llu) failed: %s",
                        h->name, lun4_dev, (unsigned long long)off,
                        (unsigned long long)byte_len, (unsigned long long)lun4_sz,
                        (cerr == ENODATA) ? "unexpected EOF" : strerror(cerr));
                return -1;
            }
            if (fsync(bfd) != 0) {
                int ferr = errno;
                close(bfd);
                close(sde_fd);
                log_msg("ERROR", "failed seeding GPT hole %s: fsync %s failed: %s",
                        h->name, sl->backing_path, strerror(ferr));
                return -1;
            }
            if (pabl_sha256_fd(bfd, 0, byte_len, sl->init_sha256) != 0) {
                int herr = errno;
                close(bfd);
                close(sde_fd);
                log_msg("ERROR", "failed seeding GPT hole %s: sha256 %s failed: %s",
                        h->name, sl->backing_path, strerror(herr));
                return -1;
            }
            close(bfd);

            if (attach_loop_device(sl->backing_path, 0, sl->selinux_ctx,
                                   &sl->loop_nr, sl->loop_dev, sizeof(sl->loop_dev)) != 0) {
                close(sde_fd);
                return -1;
            }
            log_msg("INFO", "GPT hole shadow: %s -> %s (LBA %llu..%llu)",
                    sl->byname_name, sl->loop_dev,
                    (unsigned long long)h->first_lba,
                    (unsigned long long)(h->first_lba + h->num_lbas - 1));
            g_loop_count++;
        }
        close(sde_fd);
    } else {
        pthread_mutex_lock(&g_ue_lock);
        snprintf(g_lun4_dev, sizeof(g_lun4_dev), "none");
        pthread_mutex_unlock(&g_ue_lock);
        log_msg("INFO", "No GPT holes configured (device=%s, spec=%s); skipping LUN4 hole shadow loops",
                g_cfg.effective_device_key, g_cfg.gpt_holes_spec);
    }

    /* 2. Setup RO shadow for active slot boot_<active> */
    {
        char boot_part[32];
        snprintf(boot_part, sizeof(boot_part), "boot%s", slot_suffix(g_active_slot));
        char boot_dev[PATH_MAX];
        if (resolve_real_part_dev(boot_part, boot_dev, sizeof(boot_dev)) == 0) {
            shadow_loop_t *sl = &g_loops[g_loop_count];
            memset(sl, 0, sizeof(*sl));
            snprintf(sl->byname_name, sizeof(sl->byname_name), "%s", boot_part);
            snprintf(sl->backing_path, sizeof(sl->backing_path), "%s/src_boot.img", PABL_WORK_DIR);
            snprintf(sl->selinux_ctx, sizeof(sl->selinux_ctx), "%s", SELINUX_CTX_BOOT_BLK);

            int phys_fd = open(boot_dev, O_RDONLY | O_CLOEXEC);
            pabl_trailing_boot_meta_t fast_meta;
            char fast_fp_hex[65];
            int have_fast = 0;
            int ok = try_reuse_cached_src_boot(phys_fd, sl->backing_path,
                                               &fast_meta, fast_fp_hex, &have_fast);
            if (!ok) {
                char tmp_path[PATH_MAX];
                snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", sl->backing_path);
                int out_fd = open(tmp_path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
                char err[256] = {0};
                if (phys_fd >= 0 && out_fd >= 0) {
                    uint8_t sha[32];
                    if (pabl_reconstruct_stock_boot_fd(phys_fd, out_fd, sha, err, sizeof(err)) == 0) {
                        close(out_fd);
                        out_fd = -1;
                        if (rename(tmp_path, sl->backing_path) == 0) {
                            char hex[65];
                            pabl_sha256_hex(sha, hex);
                            log_msg("INFO", "Lossless stock %s reconstructed cleanly (sha256=%s)", boot_part, hex);
                            ok = 1;
                            if (have_fast) {
                                struct stat st;
                                if (stat(sl->backing_path, &st) == 0) {
                                    (void)write_kv_meta(
                                        PABL_SRC_BOOT_META_PATH,
                                        "slot=%s\nphys_fp=%s\norig_partition_size=%llu\n"
                                        "payload_crc32=0x%08x\ncache_size=%llu\ncache_ino=%llu\n"
                                        "cache_mtime_sec=%lld\ncache_mtime_nsec=%lld\nstock_sha256=%s\n",
                                        slot_suffix(g_active_slot),
                                        fast_fp_hex,
                                        (unsigned long long)fast_meta.orig_partition_size,
                                        fast_meta.payload_crc32,
                                        (unsigned long long)st.st_size,
                                        (unsigned long long)st.st_ino,
                                        (long long)st.st_mtim.tv_sec,
                                        (long long)st.st_mtim.tv_nsec,
                                        hex);
                                }
                            } else {
                                unlink(PABL_SRC_BOOT_META_PATH);
                            }
                        } else {
                            log_msg("WARN", "Rename %s -> %s failed: %s",
                                    tmp_path, sl->backing_path, strerror(errno));
                            unlink(tmp_path);
                        }
                    } else {
                        log_msg("WARN", "Reconstruct %s failed (%s), checking stock fallback", boot_part, err);
                    }
                }
                if (out_fd >= 0) close(out_fd);
                if (!ok) {
                    unlink(tmp_path);
                    unlink(PABL_SRC_BOOT_META_PATH);
                }
            }
            if (phys_fd >= 0) close(phys_fd);

            if (!ok) {
                char fb[PATH_MAX];
                snprintf(fb, sizeof(fb), "%s/%s/boot.img", PABL_STOCK_DIR, slot_name(g_active_slot));
                if (access(fb, R_OK) == 0) {
                    snprintf(sl->backing_path, sizeof(sl->backing_path), "%s", fb);
                    ok = 1;
                    log_msg("INFO", "Using stock fallback %s for %s", fb, boot_part);
                }
            }
            if (ok && g_loop_count < MAX_SHADOW_LOOPS) {
                if (attach_loop_device(sl->backing_path, 1, sl->selinux_ctx,
                                       &sl->loop_nr, sl->loop_dev, sizeof(sl->loop_dev)) == 0) {
                    log_msg("INFO", "Active boot RO shadow: %s -> %s", sl->byname_name, sl->loop_dev);
                    g_loop_count++;
                }
            }
        }
    }

    /* 3. Setup RO shadows for pinned partitions on active slot independently per partition */
    for (size_t i = 0; i < g_cfg.pinned_count && g_loop_count < MAX_SHADOW_LOOPS; i++) {
        const pinned_part_cfg_t *pc = &g_cfg.pinned[i];
        char clean_reason[128] = {0};
        if (!is_single_pinned_stock_clean(g_active_slot, pc->part_base,
                                          clean_reason, sizeof(clean_reason))) {
            log_msg("WARN", "Active slot %s stock %s not CLEAN (%s); skipping RO shadow for %s "
                    "(Full OTA ready; Incremental OTA requires clean baseline)",
                    slot_suffix(g_active_slot), pc->part_base, clean_reason, pc->part_base);
            continue;
        }
        char part_slot[64];
        snprintf(part_slot, sizeof(part_slot), "%s%s", pc->part_base, slot_suffix(g_active_slot));
        char stock_path[PATH_MAX];
        snprintf(stock_path, sizeof(stock_path), "%s/%s/%s.img",
                 PABL_STOCK_DIR, slot_name(g_active_slot), pc->part_base);
        shadow_loop_t *sl = &g_loops[g_loop_count];
        memset(sl, 0, sizeof(*sl));
        snprintf(sl->byname_name, sizeof(sl->byname_name), "%s", part_slot);
        snprintf(sl->backing_path, sizeof(sl->backing_path), "%s", stock_path);
        resolve_part_selinux_ctx(pc->part_base, g_active_slot,
                                 sl->selinux_ctx, sizeof(sl->selinux_ctx));
        if (attach_loop_device(sl->backing_path, 1, sl->selinux_ctx,
                               &sl->loop_nr, sl->loop_dev, sizeof(sl->loop_dev)) == 0) {
            log_msg("INFO", "Active pinned RO shadow: %s -> %s (%s, ctx=%s)",
                    sl->byname_name, sl->loop_dev, clean_reason, sl->selinux_ctx);
            g_loop_count++;
        }
    }

    /* 4. Dispatch shadow_prepare plugins (including built-in ksud_init_boot and user RO shadows) */
    {
        ensure_plugin_paths_init(NULL);
        pabl_plugin_exec_ctx_t pctx;
        build_plugin_exec_ctx(&pctx, PABL_EVT_SHADOW_PREPARE, g_active_slot,
                              1 - g_active_slot, PABL_SHADOW_PREP_BUDGET_MS);
        pabl_event_result_t ev_res;
        (void)pabl_event_dispatch_sync(&g_plugin_paths, &pctx, NULL, &ev_res);

        for (size_t i = 0; i < ev_res.shadow_count && g_loop_count < MAX_SHADOW_LOOPS; i++) {
            const pabl_plugin_shadow_req_t *sr = &ev_res.shadows[i];
            char part_slot[64];
            snprintf(part_slot, sizeof(part_slot), "%s%s", sr->part_base, slot_suffix(g_active_slot));

            int conflict = 0;
            for (size_t k = 0; k < g_loop_count; k++) {
                if (strcmp(g_loops[k].byname_name, part_slot) == 0) {
                    log_msg("WARN", "Plugin[%s] shadow %s conflicts with existing loop %s; skipping",
                            sr->plugin_id, part_slot, g_loops[k].loop_dev);
                    conflict = 1;
                    break;
                }
            }
            if (conflict) continue;

            uint8_t s_sha[32];
            char serr[128] = {0};
            if (access(sr->backing_path, R_OK) != 0 ||
                verify_optional_sha256_sidecar(sr->backing_path, s_sha, serr, sizeof(serr)) != 0) {
                log_msg("WARN", "Plugin[%s] shadow %s failed backing check (%s); skipping",
                        sr->plugin_id, part_slot, serr[0] ? serr : strerror(errno));
                continue;
            }

            shadow_loop_t *sl = &g_loops[g_loop_count];
            memset(sl, 0, sizeof(*sl));
            snprintf(sl->byname_name, sizeof(sl->byname_name), "%s", part_slot);
            snprintf(sl->backing_path, sizeof(sl->backing_path), "%s", sr->backing_path);
            if (sr->selinux_ctx[0]) {
                snprintf(sl->selinux_ctx, sizeof(sl->selinux_ctx), "%s", sr->selinux_ctx);
            } else {
                resolve_part_selinux_ctx(sr->part_base, g_active_slot,
                                         sl->selinux_ctx, sizeof(sl->selinux_ctx));
            }
            if (attach_loop_device(sl->backing_path, 1, sl->selinux_ctx,
                                   &sl->loop_nr, sl->loop_dev, sizeof(sl->loop_dev)) == 0) {
                log_msg("INFO", "Plugin[%s] RO shadow: %s -> %s (ctx=%s)",
                        sr->plugin_id, sl->byname_name, sl->loop_dev, sl->selinux_ctx);
                g_loop_count++;
            }
        }
    }

    save_loops_state();
    return 0;
}

static size_t snapshot_byname_symlinks(const char *dir_path, symlink_ent_t *ents, size_t max_ents)
{
    DIR *d = opendir(dir_path);
    if (!d) return 0;
    size_t cnt = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL && cnt < max_ents) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        char full[PATH_MAX];
        snprintf(full, sizeof(full), "%s/%s", dir_path, de->d_name);
        char tgt[PATH_MAX];
        ssize_t n = readlink(full, tgt, sizeof(tgt) - 1);
        if (n > 0) {
            tgt[n] = '\0';
            snprintf(ents[cnt].name, sizeof(ents[cnt].name), "%s", de->d_name);
            snprintf(ents[cnt].target, sizeof(ents[cnt].target), "%s", tgt);
            cnt++;
        }
    }
    closedir(d);
    return cnt;
}

static int inject_ns_mount(const char *dir_path, const symlink_ent_t *ents, size_t ent_cnt)
{
    if (access(dir_path, F_OK) != 0) return 0;
    if (mount("tmpfs", dir_path, "tmpfs", MS_NOSUID | MS_NODEV, "size=2M,mode=0755") != 0) {
        return -1;
    }

    for (size_t i = 0; i < ent_cnt; i++) {
        char link_p[PATH_MAX];
        snprintf(link_p, sizeof(link_p), "%s/%s", dir_path, ents[i].name);
        if (symlink(ents[i].target, link_p) == 0) {
            (void)lsetxattr(link_p, "security.selinux", SELINUX_CTX_LNK, sizeof(SELINUX_CTX_LNK), 0);
        }
    }

    for (size_t i = 0; i < g_loop_count; i++) {
        char link_p[PATH_MAX];
        snprintf(link_p, sizeof(link_p), "%s/%s", dir_path, g_loops[i].byname_name);
        unlink(link_p);
        if (symlink(g_loops[i].loop_dev, link_p) != 0) {
            return -1;
        }
        (void)lsetxattr(link_p, "security.selinux", SELINUX_CTX_LNK, sizeof(SELINUX_CTX_LNK), 0);
    }
    return 0;
}

static void ensure_global_ue_unmounted_locked(void)
{
    for (int i = 0; i < 4; i++) {
        if (umount2(PABL_SYS_UE_PATH, MNT_DETACH) != 0) {
            break;
        }
    }
    g_global_ue_mounted = 0;
}

#ifdef __ANDROID__
static int prepare_tmpfs_hook_assets(void)
{
    if (access(PABL_SHIM_PATH, X_OK) != 0) {
        log_msg("ERROR", "missing executable shim %s: %s", PABL_SHIM_PATH, strerror(errno));
        return -1;
    }
    if (access(PABL_LIB64_HOOK_FILE, R_OK) != 0) {
        log_msg("ERROR", "missing hook .so %s: %s", PABL_LIB64_HOOK_FILE, strerror(errno));
        return -1;
    }
    (void)chown(PABL_RUN_DIR, 0, 0);
    (void)chmod(PABL_RUN_DIR, 0700);
    (void)chown(PABL_SHIM_PATH, 0, 2000);
    (void)chmod(PABL_SHIM_PATH, 0755);
    (void)lsetxattr(PABL_SHIM_PATH, "security.selinux", SELINUX_CTX_UE_EXEC,
                    strlen(SELINUX_CTX_UE_EXEC) + 1, 0);
    (void)chown(PABL_LIB64_LAYER_DIR, 0, 0);
    (void)chmod(PABL_LIB64_LAYER_DIR, 0755);
    (void)lsetxattr(PABL_LIB64_LAYER_DIR, "security.selinux", SELINUX_CTX_SYS_LIB,
                    strlen(SELINUX_CTX_SYS_LIB) + 1, 0);
    (void)chown(PABL_LIB64_HOOK_FILE, 0, 0);
    (void)chmod(PABL_LIB64_HOOK_FILE, 0644);
    (void)lsetxattr(PABL_LIB64_HOOK_FILE, "security.selinux", SELINUX_CTX_SYS_LIB,
                    strlen(SELINUX_CTX_SYS_LIB) + 1, 0);
    return 0;
}
#endif

static int handle_prepare_ns(pid_t target_pid)
{
    struct stat st_shim;
    int have_shim_stat = (stat(PABL_SHIM_PATH, &st_shim) == 0);

    symlink_ent_t *ents_a = calloc(MAX_SYMLINK_ENTS, sizeof(symlink_ent_t));
    symlink_ent_t *ents_b = calloc(MAX_SYMLINK_ENTS, sizeof(symlink_ent_t));
    if (!ents_a || !ents_b) {
        free(ents_a);
        free(ents_b);
        return -1;
    }

    char plat_byname[PATH_MAX];
    int has_plat_byname = (resolve_platform_byname_dir(plat_byname, sizeof(plat_byname)) == 0 &&
                           strcmp(plat_byname, PABL_BYNAME_DIR_A) != 0);

    size_t cnt_a = snapshot_byname_symlinks(PABL_BYNAME_DIR_A, ents_a, MAX_SYMLINK_ENTS);
    size_t cnt_b = has_plat_byname
                       ? snapshot_byname_symlinks(plat_byname, ents_b, MAX_SYMLINK_ENTS)
                       : 0;

    char ns_path[64];
    snprintf(ns_path, sizeof(ns_path), "/proc/%d/ns/mnt", (int)target_pid);
    int ns_fd = open(ns_path, O_RDONLY | O_CLOEXEC);
    if (ns_fd < 0) {
        log_msg("ERROR", "open %s failed: %s", ns_path, strerror(errno));
        free(ents_a);
        free(ents_b);
        return -1;
    }

    pid_t child = fork();
    if (child < 0) {
        close(ns_fd);
        free(ents_a);
        free(ents_b);
        return -1;
    }

    if (child == 0) {
        if (setns(ns_fd, CLONE_NEWNS) != 0) {
            _exit(2);
        }
        close(ns_fd);
        if (mount(NULL, "/", NULL, MS_REC | MS_SLAVE, NULL) != 0) {
            _exit(6);
        }
        if (umount2(PABL_SYS_UE_PATH, MNT_DETACH) != 0) {
            int uerr = errno;
            struct stat st_now;
            int already_peeled = (have_shim_stat &&
                                  stat(PABL_SYS_UE_PATH, &st_now) == 0 &&
                                  (st_now.st_dev != st_shim.st_dev ||
                                   st_now.st_ino != st_shim.st_ino));
            if (!already_peeled) {
                log_kmsg_only("pabld: private umount %s failed: %s\n",
                              PABL_SYS_UE_PATH, strerror(uerr));
                _exit(5);
            }
        }
        if (mount("overlay", "/system/lib64", "overlay", MS_RDONLY,
                  "lowerdir=" PABL_LIB64_LAYER_DIR ":/system/lib64") != 0) {
            log_kmsg_only("pabld: private overlay /system/lib64 failed: %s\n",
                          strerror(errno));
            _exit(7);
        }
        if (inject_ns_mount(PABL_BYNAME_DIR_A, ents_a, cnt_a) != 0) _exit(3);
        if (has_plat_byname && inject_ns_mount(plat_byname, ents_b, cnt_b) != 0) _exit(4);
        _exit(0);
    }

    close(ns_fd);
    int status = 0;
    while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    free(ents_a);
    free(ents_b);

    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        log_msg("ERROR", "PREPARE_NS child failed status=0x%x for pid %d", status, (int)target_pid);
        return -1;
    }

    pthread_mutex_lock(&g_ue_lock);
    ensure_global_ue_unmounted_locked();
    g_hooked_ue_pid = target_pid;
    g_ue_hook_active = 1;
    g_prepare_seq++;
    if (g_ue_cond_init) {
        pthread_cond_broadcast(&g_ue_cond);
    }
    pthread_mutex_unlock(&g_ue_lock);

    log_msg("INFO",
            "PREPARE_NS succeeded for update_engine pid=%d (global mount detached, private /system/lib64 overlay active, a=%zu b=%zu loops=%zu)",
            (int)target_pid, cnt_a, cnt_b, g_loop_count);
    {
        ensure_plugin_paths_init(NULL);
        pabl_plugin_exec_ctx_t pctx;
        build_plugin_exec_ctx(&pctx, PABL_EVT_UE_HOOK_READY, g_active_slot, 1 - g_active_slot, 15000);
        (void)pabl_event_dispatch_async(&g_plugin_paths, &pctx);
    }
    return 0;
}

static void acquire_wakelock(int acquire)
{
    int fd = open(acquire ? "/sys/power/wake_lock" : "/sys/power/wake_unlock", O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        const char *name = "pabl_ota_migrate";
        (void)write(fd, name, strlen(name));
        close(fd);
    }
}

static int toggle_force_ro_if_exists(const char *part_dev, int new_val, int *had_sysfs, int *old_val)
{
    *had_sysfs = 0;
    *old_val = 0;
    const char *base = strrchr(part_dev, '/');
    if (!base) return 0;
    base++;

    char sys_part[PATH_MAX];
    snprintf(sys_part, sizeof(sys_part), "/sys/class/block/%s", base);
    char real_sys[PATH_MAX];
    if (!realpath(sys_part, real_sys)) return 0;

    char fro_path[PATH_MAX];
    snprintf(fro_path, sizeof(fro_path), "%s/force_ro", real_sys);
    if (access(fro_path, F_OK) != 0) {
        char *slash = strrchr(real_sys, '/');
        if (!slash) return 0;
        *slash = '\0';
        snprintf(fro_path, sizeof(fro_path), "%s/force_ro", real_sys);
        if (access(fro_path, F_OK) != 0) return 0;
    }

    int fd = open(fro_path, O_RDWR | O_CLOEXEC);
    if (fd < 0) return -1;
    char cur[8] = {0};
    ssize_t n = read(fd, cur, sizeof(cur) - 1);
    if (n > 0) {
        *had_sysfs = 1;
        *old_val = atoi(cur);
        if (*old_val != new_val) {
            lseek(fd, 0, SEEK_SET);
            dprintf(fd, "%d\n", new_val);
        }
    }
    close(fd);
    return 0;
}

static void prepare_block_rw(const char *part_dev, int *out_had_fro, int *out_old_fro, int *out_old_blkro)
{
    *out_had_fro = 0;
    *out_old_fro = 0;
    *out_old_blkro = 0;
    (void)toggle_force_ro_if_exists(part_dev, 0, out_had_fro, out_old_fro);

    int rfd = open(part_dev, O_RDONLY | O_CLOEXEC);
    if (rfd >= 0) {
        int cur_ro = 0;
        if (ioctl(rfd, BLKROGET, &cur_ro) == 0 && cur_ro != 0) {
            *out_old_blkro = cur_ro;
            int zero = 0;
            if (ioctl(rfd, BLKROSET, &zero) == 0) {
                log_msg("INFO", "Cleared BLKROSET on %s (was %d)", part_dev, cur_ro);
            } else {
                log_msg("WARN", "BLKROSET(0) failed on %s: %s", part_dev, strerror(errno));
            }
        }
        close(rfd);
    }
}

static void restore_block_ro(const char *part_dev, int had_fro, int old_fro, int old_blkro)
{
    if (old_blkro != 0) {
        int rfd = open(part_dev, O_RDONLY | O_CLOEXEC);
        if (rfd >= 0) {
            (void)ioctl(rfd, BLKROSET, &old_blkro);
            close(rfd);
        }
    }
    if (had_fro && old_fro != 0) {
        int dummy_h = 0, dummy_o = 0;
        (void)toggle_force_ro_if_exists(part_dev, old_fro, &dummy_h, &dummy_o);
    }
}

static int write_zeros_fd(int fd, uint64_t offset, uint64_t len)
{
    uint8_t zbuf[65536];
    memset(zbuf, 0, sizeof(zbuf));
    uint64_t rem = len;
    uint64_t off = offset;
    while (rem > 0) {
        size_t chunk = (rem > sizeof(zbuf)) ? sizeof(zbuf) : (size_t)rem;
        size_t wdone = 0;
        while (wdone < chunk) {
            ssize_t w = pwrite(fd, zbuf + wdone, chunk - wdone, (off_t)(off + wdone));
            if (w < 0) {
                if (errno == EINTR) continue;
                return -1;
            }
            wdone += (size_t)w;
        }
        off += (uint64_t)chunk;
        rem -= (uint64_t)chunk;
    }
    return 0;
}

static int verify_zeros_fd(int fd, uint64_t offset, uint64_t len)
{
    uint8_t buf[65536];
    uint64_t rem = len;
    uint64_t off = offset;
    while (rem > 0) {
        size_t chunk = (rem > sizeof(buf)) ? sizeof(buf) : (size_t)rem;
        ssize_t n = pread(fd, buf, chunk, (off_t)off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        for (ssize_t i = 0; i < n; i++) {
            if (buf[i] != 0) return -1;
        }
        off += (uint64_t)n;
        rem -= (uint64_t)n;
    }
    return 0;
}

static int atomic_import_padded_image(const char *src_path, const char *dst_path,
                                      uint64_t pad_to_size, char *err, size_t err_sz)
{
    int sfd = open(src_path, O_RDONLY | O_CLOEXEC);
    if (sfd < 0) {
        snprintf(err, err_sz, "open %s failed: %s", src_path, strerror(errno));
        return -1;
    }
    uint64_t src_sz = 0;
    if (get_fd_byte_size(sfd, &src_sz) != 0 || src_sz == 0) {
        close(sfd);
        snprintf(err, err_sz, "stat %s failed", src_path);
        return -1;
    }
    if (pad_to_size > 0 && src_sz > pad_to_size) {
        close(sfd);
        snprintf(err, err_sz, "image %s (%llu B) exceeds partition size (%llu B)",
                 src_path, (unsigned long long)src_sz, (unsigned long long)pad_to_size);
        return -1;
    }

    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s.tmp", dst_path);
    int dfd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (dfd < 0) {
        close(sfd);
        snprintf(err, err_sz, "create %s failed: %s", tmp, strerror(errno));
        return -1;
    }
    int copy_ok = (copy_fd_region(sfd, 0, dfd, 0, src_sz) == 0);
    close(sfd);
    if (copy_ok && pad_to_size > 0 && src_sz < pad_to_size) {
        copy_ok = (write_zeros_fd(dfd, src_sz, pad_to_size - src_sz) == 0);
    }
    if (!copy_ok || fsync(dfd) != 0) {
        close(dfd);
        unlink(tmp);
        snprintf(err, err_sz, "copy/pad %s -> %s failed", src_path, tmp);
        return -1;
    }
    close(dfd);

    uint64_t out_sz = (pad_to_size > 0) ? pad_to_size : src_sz;
    uint8_t sha[32];
    int vfd = open(tmp, O_RDONLY | O_CLOEXEC);
    if (vfd < 0 || pabl_sha256_fd(vfd, 0, out_sz, sha) != 0) {
        if (vfd >= 0) close(vfd);
        unlink(tmp);
        snprintf(err, err_sz, "hash imported %s failed", tmp);
        return -1;
    }
    close(vfd);

    if (rename(tmp, dst_path) != 0) {
        unlink(tmp);
        snprintf(err, err_sz, "rename %s -> %s failed: %s", tmp, dst_path, strerror(errno));
        return -1;
    }
    if (write_sha256_sidecar(dst_path, sha) != 0) {
        snprintf(err, err_sz, "write sidecar for %s failed", dst_path);
        return -1;
    }
    return 0;
}

static int atomic_backup_partition(const char *part_dev, const char *dst_path, char *err, size_t err_sz)
{
    int sfd = open(part_dev, O_RDONLY | O_CLOEXEC);
    if (sfd < 0) {
        snprintf(err, err_sz, "open %s failed: %s", part_dev, strerror(errno));
        return -1;
    }
    uint64_t sz = 0;
    if (get_fd_byte_size(sfd, &sz) != 0 || sz == 0) {
        close(sfd);
        snprintf(err, err_sz, "stat %s failed", part_dev);
        return -1;
    }

    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s.tmp", dst_path);
    int dfd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (dfd < 0) {
        close(sfd);
        snprintf(err, err_sz, "create %s failed: %s", tmp, strerror(errno));
        return -1;
    }
    if (copy_fd_region(sfd, 0, dfd, 0, sz) != 0 || fsync(dfd) != 0) {
        close(dfd);
        close(sfd);
        unlink(tmp);
        snprintf(err, err_sz, "copy %s -> %s failed", part_dev, tmp);
        return -1;
    }
    close(dfd);
    close(sfd);

    uint8_t sha[32];
    int vfd = open(tmp, O_RDONLY | O_CLOEXEC);
    if (vfd < 0 || pabl_sha256_fd(vfd, 0, sz, sha) != 0) {
        if (vfd >= 0) close(vfd);
        unlink(tmp);
        snprintf(err, err_sz, "hash backup %s failed", tmp);
        return -1;
    }
    close(vfd);

    if (rename(tmp, dst_path) != 0) {
        unlink(tmp);
        snprintf(err, err_sz, "rename backup %s failed: %s", dst_path, strerror(errno));
        return -1;
    }
    if (write_sha256_sidecar(dst_path, sha) != 0) {
        snprintf(err, err_sz, "write sidecar for %s failed", dst_path);
        return -1;
    }
    return 0;
}

static int write_file_to_block_verified(const char *src_path, const char *part_dev,
                                        const uint8_t expected_sha[32], char *err, size_t err_sz)
{
    int sfd = open(src_path, O_RDONLY | O_CLOEXEC);
    if (sfd < 0) {
        snprintf(err, err_sz, "open %s failed: %s", src_path, strerror(errno));
        return -1;
    }
    uint64_t src_sz = 0;
    if (get_fd_byte_size(sfd, &src_sz) != 0 || src_sz == 0) {
        close(sfd);
        snprintf(err, err_sz, "stat %s failed", src_path);
        return -1;
    }

    int had_fro = 0, old_fro = 0, old_blkro = 0;
    prepare_block_rw(part_dev, &had_fro, &old_fro, &old_blkro);

    int dfd = open(part_dev, O_RDWR | O_CLOEXEC);
    if (dfd < 0) {
        restore_block_ro(part_dev, had_fro, old_fro, old_blkro);
        close(sfd);
        snprintf(err, err_sz, "open block %s rw failed: %s", part_dev, strerror(errno));
        return -1;
    }
    uint64_t dst_sz = 0;
    if (get_fd_byte_size(dfd, &dst_sz) != 0 || src_sz == 0 || src_sz > dst_sz) {
        close(dfd);
        close(sfd);
        restore_block_ro(part_dev, had_fro, old_fro, old_blkro);
        snprintf(err, err_sz, "size mismatch writing %s (%llu) -> %s (%llu)",
                 src_path, (unsigned long long)src_sz, part_dev, (unsigned long long)dst_sz);
        return -1;
    }

    int rc = copy_fd_region(sfd, 0, dfd, 0, src_sz);
    if (rc == 0 && src_sz < dst_sz) {
        rc = write_zeros_fd(dfd, src_sz, dst_sz - src_sz);
    }
    if (rc == 0 && fsync(dfd) != 0) rc = -1;
    close(sfd);

    uint8_t rb_sha[32];
    if (rc == 0) {
        (void)ioctl(dfd, BLKFLSBUF, 0);
        if (pabl_sha256_fd(dfd, 0, src_sz, rb_sha) != 0 || memcmp(rb_sha, expected_sha, 32) != 0) {
            rc = -1;
            snprintf(err, err_sz, "readback sha256 mismatch on %s", part_dev);
        } else if (src_sz < dst_sz && verify_zeros_fd(dfd, src_sz, dst_sz - src_sz) != 0) {
            rc = -1;
            snprintf(err, err_sz, "readback zero-pad verification failed on %s", part_dev);
        }
    } else {
        snprintf(err, err_sz, "write failed on %s: %s", part_dev, strerror(errno));
    }
    close(dfd);
    restore_block_ro(part_dev, had_fro, old_fro, old_blkro);
    return rc;
}

static int resolve_ksud_path(char *out, size_t out_sz)
{
    static const char *cands[] = { "/data/adb/ksud", "/data/adb/ksu/bin/ksud" };
    for (size_t i = 0; i < sizeof(cands) / sizeof(cands[0]); i++) {
        if (access(cands[i], X_OK) == 0) {
            snprintf(out, out_sz, "%s", cands[i]);
            return 0;
        }
    }
    return -1;
}

static int is_valid_kmi_str(const char *s)
{
    if (!s || strncmp(s, "android", 7) != 0) return 0;
    int has_dash = 0, has_dot = 0;
    size_t len = strlen(s);
    if (len < 10 || len >= 64) return 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '-') has_dash = 1;
        else if (c == '.') has_dot = 1;
        else if (!isalnum(c) && c != '_') return 0;
    }
    return (has_dash && has_dot);
}

static int detect_ksud_kmi(const char *ksud_path, char *out_kmi, size_t out_sz, char *err, size_t err_sz)
{
    if (g_cfg.ksud_kmi[0] != '\0' && strcmp(g_cfg.ksud_kmi, "auto") != 0) {
        if (!is_valid_kmi_str(g_cfg.ksud_kmi)) {
            snprintf(err, err_sz, "invalid ksud_kmi '%s' in config.conf", g_cfg.ksud_kmi);
            return -1;
        }
        snprintf(out_kmi, out_sz, "%s", g_cfg.ksud_kmi);
        return 0;
    }

    struct utsname uts;
    if (uname(&uts) == 0) {
        unsigned int maj = 0, min = 0;
        const char *andr = strstr(uts.release, "-android");
        if (sscanf(uts.release, "%u.%u", &maj, &min) == 2 && andr != NULL) {
            const char *gp = andr + 8;
            unsigned int gen = 0;
            if (isdigit((unsigned char)*gp)) {
                while (isdigit((unsigned char)*gp)) {
                    gen = gen * 10U + (unsigned int)(*gp - '0');
                    gp++;
                }
                char cand[64];
                snprintf(cand, sizeof(cand), "android%u-%u.%u", gen, maj, min);
                if (is_valid_kmi_str(cand)) {
                    snprintf(out_kmi, out_sz, "%s", cand);
                    return 0;
                }
            }
        }
    }

    int pfd[2];
    if (pipe2(pfd, O_CLOEXEC) == 0) {
        pid_t pid = fork();
        if (pid == 0) {
            close(pfd[0]);
            dup2(pfd[1], STDOUT_FILENO);
            close(pfd[1]);
            int dn = open("/dev/null", O_RDWR);
            if (dn >= 0) {
                dup2(dn, STDIN_FILENO);
                dup2(dn, STDERR_FILENO);
                close(dn);
            }
            char *argv[] = { (char *)ksud_path, (char *)"boot-info", (char *)"current-kmi", NULL };
            execv(ksud_path, argv);
            _exit(127);
        }
        close(pfd[1]);
        char buf[128] = {0};
        size_t total = 0;
        while (total + 1 < sizeof(buf)) {
            ssize_t n = read(pfd[0], buf + total, sizeof(buf) - 1 - total);
            if (n < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (n == 0) break;
            total += (size_t)n;
        }
        close(pfd[0]);
        int st = 0;
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
        if (WIFEXITED(st) && WEXITSTATUS(st) == 0) {
            char *t = trim_ws(buf);
            if (is_valid_kmi_str(t)) {
                snprintf(out_kmi, out_sz, "%s", t);
                return 0;
            }
        }
    }

    snprintf(err, err_sz, "cannot detect KMI for ksud boot-patch (set ksud_kmi in config.conf)");
    return -1;
}

static void cleanup_dir_files(const char *dir_path)
{
    DIR *d = opendir(dir_path);
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        char full[PATH_MAX];
        snprintf(full, sizeof(full), "%s/%s", dir_path, de->d_name);
        unlink(full);
    }
    closedir(d);
}

static int run_ksud_boot_restore_cmd(const char *ksud_path, const char *live_img,
                                     const char *out_dir, const char *out_name_opt,
                                     int log_append)
{
    int flags = O_WRONLY | O_CREAT | O_CLOEXEC | (log_append ? O_APPEND : O_TRUNC);
    int lfd = open(PABL_KSUD_RESTORE_LOG_FILE, flags, 0600);
    pid_t pid = fork();
    if (pid < 0) {
        if (lfd >= 0) close(lfd);
        return -1;
    }
    if (pid == 0) {
        setenv("PATH", "/data/adb/ksu/bin:/system/bin:/vendor/bin:/sbin", 1);
        if (chdir(out_dir) != 0) {
            _exit(125);
        }
        int dn = open("/dev/null", O_RDONLY);
        if (dn >= 0) {
            dup2(dn, STDIN_FILENO);
            close(dn);
        }
        if (lfd >= 0) {
            dup2(lfd, STDOUT_FILENO);
            dup2(lfd, STDERR_FILENO);
            close(lfd);
        }
        if (out_name_opt && out_name_opt[0]) {
            char *argv[] = {
                (char *)ksud_path,
                (char *)"boot-restore",
                (char *)"-b",
                (char *)live_img,
                (char *)"-o",
                (char *)out_dir,
                (char *)"--out-name",
                (char *)out_name_opt,
                NULL
            };
            execv(ksud_path, argv);
        } else {
            char *argv[] = {
                (char *)ksud_path,
                (char *)"boot-restore",
                (char *)"-b",
                (char *)live_img,
                (char *)"-o",
                (char *)out_dir,
                NULL
            };
            execv(ksud_path, argv);
        }
        _exit(127);
    }

    if (lfd >= 0) close(lfd);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : -1;
}

static int find_restored_img_in_dir(const char *dir_path, const char *preferred_name,
                                    char *out_path, size_t out_sz)
{
    if (preferred_name && preferred_name[0]) {
        char cand[PATH_MAX];
        snprintf(cand, sizeof(cand), "%s/%s", dir_path, preferred_name);
        struct stat st;
        if (stat(cand, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
            snprintf(out_path, out_sz, "%s", cand);
            return 0;
        }
    }

    DIR *d = opendir(dir_path);
    if (!d) return -1;
    struct dirent *de;
    int found = 0;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        size_t nlen = strlen(de->d_name);
        if (nlen < 5 || strcmp(de->d_name + nlen - 4, ".img") != 0) continue;
        char cand[PATH_MAX];
        snprintf(cand, sizeof(cand), "%s/%s", dir_path, de->d_name);
        struct stat st;
        if (stat(cand, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
            snprintf(out_path, out_sz, "%s", cand);
            found = 1;
            break;
        }
    }
    closedir(d);
    return found ? 0 : -1;
}

static int restore_init_boot_shadow(int slot, int force, char *out_sha_hex, size_t sha_sz,
                                  char *err, size_t err_sz)
{
    if (out_sha_hex && sha_sz) out_sha_hex[0] = '\0';
    if (slot != 0 && slot != 1) {
        snprintf(err, err_sz, "invalid slot %d", slot);
        return -1;
    }
    ensure_dirs();

    char dst_path[PATH_MAX];
    snprintf(dst_path, sizeof(dst_path), "%s/%s/init_boot.img", PABL_STOCK_DIR, slot_name(slot));
    if (!force && access(dst_path, R_OK) == 0) {
        uint8_t existing_sha[32];
        char verr[128] = {0};
        if (verify_optional_sha256_sidecar(dst_path, existing_sha, verr, sizeof(verr)) == 0) {
            if (out_sha_hex && sha_sz >= 65U) {
                pabl_sha256_hex(existing_sha, out_sha_hex);
            }
            return 0;
        }
    }

    char ksud_path[PATH_MAX] = {0};
    if (resolve_ksud_path(ksud_path, sizeof(ksud_path)) != 0) {
        snprintf(err, err_sz, "ksud binary not found (/data/adb/ksud or /data/adb/ksu/bin/ksud)");
        return -1;
    }

    char ib_name[32], ib_dev[PATH_MAX];
    snprintf(ib_name, sizeof(ib_name), "init_boot%s", slot_suffix(slot));
    if (resolve_real_part_dev(ib_name, ib_dev, sizeof(ib_dev)) != 0) {
        snprintf(err, err_sz, "cannot resolve %s block device", ib_name);
        return -1;
    }

    int sfd = open(ib_dev, O_RDONLY | O_CLOEXEC);
    if (sfd < 0) {
        snprintf(err, err_sz, "open %s failed: %s", ib_dev, strerror(errno));
        return -1;
    }
    uint64_t part_sz = 0;
    if (get_fd_byte_size(sfd, &part_sz) != 0 || part_sz < PABL_BOOT_PAGE_SIZE) {
        close(sfd);
        snprintf(err, err_sz, "invalid size for %s", ib_dev);
        return -1;
    }

    char out_dir[PATH_MAX];
    snprintf(out_dir, sizeof(out_dir), "%s/out", PABL_KSUD_RESTORE_TMP_DIR);
    cleanup_dir_files(out_dir);
    (void)rmdir(out_dir);
    cleanup_dir_files(PABL_KSUD_RESTORE_TMP_DIR);

    if (mkdir_p(out_dir, 0700) != 0) {
        close(sfd);
        snprintf(err, err_sz, "mkdir %s failed: %s", out_dir, strerror(errno));
        return -1;
    }

    char live_img[PATH_MAX];
    snprintf(live_img, sizeof(live_img), "%s/live_init_boot.img", PABL_KSUD_RESTORE_TMP_DIR);
    int lfd = open(live_img, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (lfd < 0) {
        close(sfd);
        cleanup_dir_files(out_dir);
        (void)rmdir(out_dir);
        cleanup_dir_files(PABL_KSUD_RESTORE_TMP_DIR);
        snprintf(err, err_sz, "create %s failed: %s", live_img, strerror(errno));
        return -1;
    }
    int drc = copy_fd_region(sfd, 0, lfd, 0, part_sz);
    if (drc == 0 && fsync(lfd) != 0) drc = -1;
    close(lfd);
    close(sfd);
    if (drc != 0) {
        cleanup_dir_files(out_dir);
        (void)rmdir(out_dir);
        cleanup_dir_files(PABL_KSUD_RESTORE_TMP_DIR);
        snprintf(err, err_sz, "dump %s -> %s failed", ib_dev, live_img);
        return -1;
    }

    char restored_path[PATH_MAX] = {0};
    int cmd_ok = (run_ksud_boot_restore_cmd(ksud_path, live_img, out_dir,
                                            "restored_init_boot.img", 0) == 0 &&
                  find_restored_img_in_dir(out_dir, "restored_init_boot.img",
                                           restored_path, sizeof(restored_path)) == 0);
    if (!cmd_ok) {
        cleanup_dir_files(out_dir);
        cmd_ok = (run_ksud_boot_restore_cmd(ksud_path, live_img, out_dir, NULL, 1) == 0 &&
                  find_restored_img_in_dir(out_dir, NULL,
                                           restored_path, sizeof(restored_path)) == 0);
    }

    if (!cmd_ok) {
        char last_line[256] = {0};
        FILE *lfp = fopen(PABL_KSUD_RESTORE_LOG_FILE, "r");
        if (lfp) {
            char line[256];
            while (fgets(line, sizeof(line), lfp)) {
                char *t = trim_ws(line);
                if (*t) snprintf(last_line, sizeof(last_line), "%s", t);
            }
            fclose(lfp);
        }
        cleanup_dir_files(out_dir);
        (void)rmdir(out_dir);
        cleanup_dir_files(PABL_KSUD_RESTORE_TMP_DIR);
        snprintf(err, err_sz, "ksud boot-restore failed: %s",
                 last_line[0] ? last_line : "see logs/ksud_restore.log (ensure stock backup exists in init_boot)");
        return -1;
    }

    struct stat rst;
    uint8_t magic[8] = {0};
    int rfd = open(restored_path, O_RDONLY | O_CLOEXEC);
    ssize_t mr = (rfd >= 0) ? pread(rfd, magic, sizeof(magic), 0) : -1;
    int st_ok = (rfd >= 0 && fstat(rfd, &rst) == 0 && S_ISREG(rst.st_mode));
    if (rfd >= 0) close(rfd);
    if (!st_ok || mr != 8 || (uint64_t)rst.st_size < PABL_BOOT_PAGE_SIZE ||
        (uint64_t)rst.st_size > part_sz || memcmp(magic, "ANDROID!", 8) != 0) {
        cleanup_dir_files(out_dir);
        (void)rmdir(out_dir);
        cleanup_dir_files(PABL_KSUD_RESTORE_TMP_DIR);
        snprintf(err, err_sz, "invalid restored init_boot image produced by ksud (%s)", restored_path);
        return -1;
    }

    int irc = atomic_import_padded_image(restored_path, dst_path, part_sz, err, err_sz);
    cleanup_dir_files(out_dir);
    (void)rmdir(out_dir);
    cleanup_dir_files(PABL_KSUD_RESTORE_TMP_DIR);
    if (irc != 0) {
        return -1;
    }

    uint8_t final_sha[32];
    if (hash_path_sha256(dst_path, final_sha, err, err_sz) != 0) {
        return -1;
    }
    if (out_sha_hex && sha_sz >= 65U) {
        pabl_sha256_hex(final_sha, out_sha_hex);
    }
    return 0;
}

static int handle_pre_ota(int target_slot, char *err, size_t err_sz)
{
    pthread_mutex_lock(&g_mig_lock);
    __atomic_store_n(&g_mig_active, 1, __ATOMIC_RELEASE);
    acquire_wakelock(1);
    reload_policy_fields_from_config();

    if (target_slot != 0 && target_slot != 1) {
        snprintf(err, err_sz, "invalid target_slot %d", target_slot);
        goto fail;
    }
    if (target_slot == g_active_slot) {
        log_msg("INFO", "setSlotAsUnbootable(%d) matches active slot %s -> passthrough",
                target_slot, slot_suffix(g_active_slot));
        acquire_wakelock(0);
        __atomic_store_n(&g_mig_active, 0, __ATOMIC_RELEASE);
        pthread_mutex_unlock(&g_mig_lock);
        return 0;
    }

    log_msg("INFO", "=== PRE_OTA %s -> %s started ===",
            slot_suffix(g_active_slot), slot_suffix(target_slot));

    ensure_plugin_paths_init(NULL);
    pabl_plugin_exec_ctx_t pctx;
    build_plugin_exec_ctx(&pctx, PABL_EVT_OTA_PRE_START, g_active_slot, target_slot,
                          PABL_PRE_OTA_BUDGET_MS);
    pabl_event_result_t ev_res;
    if (pabl_event_dispatch_sync(&g_plugin_paths, &pctx, NULL, &ev_res) != 0 || ev_res.aborted) {
        snprintf(err, err_sz, "[plugin:%s] %s: %s",
                 ev_res.fail_plugin[0] ? ev_res.fail_plugin : "unknown",
                 ev_res.fail_code[0] ? ev_res.fail_code : "PRE_OTA_ABORT",
                 ev_res.fail_msg[0] ? ev_res.fail_msg : "ota_pre_start hook failed");
        goto fail;
    }

    log_msg("INFO", "=== PRE_OTA -> %s SUCCEEDED (ran=%d, warn=%d) ===",
            slot_suffix(target_slot), ev_res.ran_count, ev_res.warn_count);
    acquire_wakelock(0);
    __atomic_store_n(&g_mig_active, 0, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_mig_lock);
    return 0;

fail:
    record_last_error(err);
    update_module_prop_description(NULL);
    log_msg("ERROR", "=== PRE_OTA FAILED (fail-closed): %s ===", err);
    acquire_wakelock(0);
    __atomic_store_n(&g_mig_active, 0, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_mig_lock);
    return -1;
}

static int handle_migrate(int target_slot, char *err, size_t err_sz)
{
    char fail_stage[64] = "core_migrate";
    char fail_plugin[64] = {0};
    char fail_code[48] = "MIGRATE_FAILED";

    pthread_mutex_lock(&g_mig_lock);
    __atomic_store_n(&g_mig_active, 1, __ATOMIC_RELEASE);
    acquire_wakelock(1);
    reload_policy_fields_from_config();

    if (target_slot != 0 && target_slot != 1) {
        snprintf(err, err_sz, "invalid target_slot %d", target_slot);
        goto fail;
    }
    if (target_slot == g_active_slot) {
        /* update_engine calls setActiveBootSlot(current_active_slot) inside ResetStatus()
         * after a cancelled or failed OTA; pass through without touching baselines/partitions. */
        log_msg("INFO", "setActiveBootSlot(%d) targets current active slot %s -> passthrough (reset/cancel)",
                target_slot, slot_suffix(g_active_slot));
        acquire_wakelock(0);
        __atomic_store_n(&g_mig_active, 0, __ATOMIC_RELEASE);
        pthread_mutex_unlock(&g_mig_lock);
        {
            ensure_plugin_paths_init(NULL);
            pabl_plugin_exec_ctx_t rctx;
            build_plugin_exec_ctx(&rctx, PABL_EVT_OTA_RESET, g_active_slot,
                                  1 - g_active_slot, PABL_ROLLBACK_BUDGET_MS);
            (void)pabl_event_dispatch_async(&g_plugin_paths, &rctx);
        }
        return 0;
    }
    pthread_mutex_lock(&g_ue_lock);
    int holes_ready = g_holes_ready;
    pthread_mutex_unlock(&g_ue_lock);
    if (!holes_ready) {
        snprintf(err, err_sz, "shadow GPT hole loop devices were not initialized");
        goto fail;
    }

    log_msg("INFO", "=== MIGRATE %s -> %s started ===",
            slot_suffix(g_active_slot), slot_suffix(target_slot));

    /* 1. Pre-flight validate all pinned images */
    uint8_t pinned_shas[MAX_PINNED_PARTS][32];
    char pinned_paths[MAX_PINNED_PARTS][PATH_MAX];
    char target_devs[MAX_PINNED_PARTS][PATH_MAX];
    for (size_t i = 0; i < g_cfg.pinned_count; i++) {
        const pinned_part_cfg_t *pc = &g_cfg.pinned[i];
        snprintf(pinned_paths[i], sizeof(pinned_paths[i]), "%s/%s.img", PABL_PINNED_DIR, pc->part_base);
        if (verify_optional_sha256_sidecar(pinned_paths[i], pinned_shas[i], err, err_sz) != 0) {
            goto fail;
        }
        char part_slot[64];
        snprintf(part_slot, sizeof(part_slot), "%s%s", pc->part_base, slot_suffix(target_slot));
        if (resolve_real_part_dev(part_slot, target_devs[i], sizeof(target_devs[i])) != 0) {
            snprintf(err, err_sz, "cannot resolve target partition %s", part_slot);
            goto fail;
        }
        struct stat pst;
        if (stat(pinned_paths[i], &pst) != 0) {
            snprintf(err, err_sz, "cannot stat %s", pinned_paths[i]);
            goto fail;
        }
        int dfd = open(target_devs[i], O_RDONLY | O_CLOEXEC);
        uint64_t dsz = 0;
        if (dfd < 0 || get_fd_byte_size(dfd, &dsz) != 0 || pst.st_size <= 0 ||
            (uint64_t)pst.st_size > dsz) {
            if (dfd >= 0) close(dfd);
            snprintf(err, err_sz, "pinned %s size (%lld) invalid or exceeds target %s size (%llu)",
                     pinned_paths[i], (long long)pst.st_size, part_slot, (unsigned long long)dsz);
            goto fail;
        }
        close(dfd);
    }

    /* 1b. Dispatch ota_pre_migrate plugins (e.g. ksud_init_boot preflight & downstream checks) */
    {
        ensure_plugin_paths_init(NULL);
        pabl_plugin_exec_ctx_t pctx;
        build_plugin_exec_ctx(&pctx, PABL_EVT_OTA_PRE_MIGRATE, g_active_slot, target_slot,
                              PABL_MIGRATE_PLUGIN_BUDGET_MS / 3);
        pabl_event_result_t ev_res;
        if (pabl_event_dispatch_sync(&g_plugin_paths, &pctx, NULL, &ev_res) != 0 || ev_res.aborted) {
            snprintf(fail_stage, sizeof(fail_stage), "ota_pre_migrate");
            snprintf(fail_plugin, sizeof(fail_plugin), "%s",
                     ev_res.fail_plugin[0] ? ev_res.fail_plugin : "unknown");
            snprintf(fail_code, sizeof(fail_code), "%s",
                     ev_res.fail_code[0] ? ev_res.fail_code : "PRE_MIGRATE_ABORT");
            snprintf(err, err_sz, "[plugin:%s] %s: %s", fail_plugin, fail_code,
                     ev_res.fail_msg[0] ? ev_res.fail_msg : "ota_pre_migrate hook failed");
            goto fail;
        }
    }

    /* 2. Prepare front PABL-FB buffer and expected OEM pubkey from active slot */
    char act_boot_name[32], tgt_boot_name[32];
    char act_boot_dev[PATH_MAX], tgt_boot_dev[PATH_MAX];
    snprintf(act_boot_name, sizeof(act_boot_name), "boot%s", slot_suffix(g_active_slot));
    snprintf(tgt_boot_name, sizeof(tgt_boot_name), "boot%s", slot_suffix(target_slot));
    if (resolve_real_part_dev(act_boot_name, act_boot_dev, sizeof(act_boot_dev)) != 0 ||
        resolve_real_part_dev(tgt_boot_name, tgt_boot_dev, sizeof(tgt_boot_dev)) != 0) {
        snprintf(err, err_sz, "cannot resolve boot_a / boot_b block devices");
        goto fail;
    }

    uint8_t expected_pk[32];
    int has_expected_pk = 0;
    uint8_t *front_buf = NULL;
    size_t front_len = 0;

    {
        int afd = open(act_boot_dev, O_RDONLY | O_CLOEXEC);
        if (afd < 0) {
            snprintf(err, err_sz, "cannot open active %s", act_boot_dev);
            goto fail;
        }
        pabl_trailing_boot_meta_t act_meta;
        uint64_t front_end = 0;
        if (pabl_inspect_phys_boot_fd(afd, &act_meta, &front_end, &has_expected_pk,
                                      expected_pk, err, err_sz) != 0) {
            close(afd);
            goto fail;
        }
        if (!g_cfg.use_pinned_pabl_fb) {
            front_len = (size_t)front_end;
            front_buf = malloc(front_len);
            if (!front_buf) {
                close(afd);
                snprintf(err, err_sz, "oom allocating front PABL-FB");
                goto fail;
            }
            size_t done = 0;
            while (done < front_len) {
                ssize_t n = pread(afd, front_buf + done, front_len - done, (off_t)done);
                if (n <= 0) {
                    if (n < 0 && errno == EINTR) continue;
                    free(front_buf);
                    close(afd);
                    snprintf(err, err_sz, "failed reading front PABL-FB from %s", act_boot_dev);
                    goto fail;
                }
                done += (size_t)n;
            }
        }
        close(afd);
    }

    if (g_cfg.use_pinned_pabl_fb) {
        char ppath[PATH_MAX];
        snprintf(ppath, sizeof(ppath), "%s/pabl_fb.img", PABL_PINNED_DIR);
        uint8_t p_sha[32];
        if (verify_optional_sha256_sidecar(ppath, p_sha, err, sizeof(err)) != 0) {
            goto fail;
        }
        int pfd = open(ppath, O_RDONLY | O_CLOEXEC);
        uint64_t psz = 0;
        if (pfd < 0 || get_fd_byte_size(pfd, &psz) != 0 || psz > PABL_BOOT_META_OFFSET) {
            if (pfd >= 0) close(pfd);
            snprintf(err, err_sz, "invalid pinned pabl_fb.img");
            goto fail;
        }
        front_len = (size_t)psz;
        front_buf = malloc(front_len);
        if (!front_buf || read(pfd, front_buf, front_len) != (ssize_t)front_len) {
            free(front_buf);
            close(pfd);
            snprintf(err, err_sz, "failed reading pinned pabl_fb.img");
            goto fail;
        }
        close(pfd);
    }

    /* 3. Flush modified GPT holes to validated LUN4 whole-disk (if configured) */
    if (g_cfg.gpt_hole_count > 0) {
        char lun4_dev[PATH_MAX] = {0};
        uint64_t lun4_sz = 0;
        if (resolve_lun4_dev(lun4_dev, sizeof(lun4_dev), &lun4_sz, err, err_sz) != 0) {
            free(front_buf);
            goto fail;
        }
        pthread_mutex_lock(&g_ue_lock);
        char initial_lun4[PATH_MAX];
        snprintf(initial_lun4, sizeof(initial_lun4), "%s", g_lun4_dev);
        pthread_mutex_unlock(&g_ue_lock);
        if (initial_lun4[0] != '\0' && strcmp(initial_lun4, "none") != 0 &&
            strcmp(lun4_dev, initial_lun4) != 0) {
            free(front_buf);
            snprintf(err, err_sz, "LUN4 device changed unexpectedly (%s -> %s)",
                     initial_lun4, lun4_dev);
            goto fail;
        }

        int sde_had_fro = 0, sde_old_fro = 0, sde_old_blkro = 0;
        prepare_block_rw(lun4_dev, &sde_had_fro, &sde_old_fro, &sde_old_blkro);
        int sde_fd = open(lun4_dev, O_RDWR | O_CLOEXEC);
        if (sde_fd < 0) {
            restore_block_ro(lun4_dev, sde_had_fro, sde_old_fro, sde_old_blkro);
            free(front_buf);
            snprintf(err, err_sz, "open %s rw failed: %s", lun4_dev, strerror(errno));
            goto fail;
        }
        for (size_t i = 0; i < g_loop_count; i++) {
            shadow_loop_t *sl = &g_loops[i];
            if (!sl->is_hole) continue;
            if (sl->hole_index >= g_cfg.gpt_hole_count) continue;
            const pabl_gpt_hole_def_t *h = &g_cfg.gpt_holes[sl->hole_index];
            uint64_t byte_len = h->num_lbas * PABL_SECTOR_SIZE;

            int lfd = open(sl->loop_dev, O_RDONLY | O_CLOEXEC);
            if (lfd >= 0) {
                (void)ioctl(lfd, BLKFLSBUF, 0);
                close(lfd);
            }
            int bfd = open(sl->backing_path, O_RDONLY | O_CLOEXEC);
            if (bfd < 0) {
                close(sde_fd);
                restore_block_ro(lun4_dev, sde_had_fro, sde_old_fro, sde_old_blkro);
                free(front_buf);
                snprintf(err, err_sz, "open hole backing %s failed", sl->backing_path);
                goto fail;
            }
            uint8_t cur_sha[32];
            if (pabl_sha256_fd(bfd, 0, byte_len, cur_sha) != 0) {
                close(bfd);
                close(sde_fd);
                restore_block_ro(lun4_dev, sde_had_fro, sde_old_fro, sde_old_blkro);
                free(front_buf);
                snprintf(err, err_sz, "hash hole %s failed", h->name);
                goto fail;
            }
            if (memcmp(cur_sha, sl->init_sha256, 32) != 0) {
                if (copy_fd_region(bfd, 0, sde_fd, h->first_lba * PABL_SECTOR_SIZE, byte_len) != 0 ||
                    fsync(sde_fd) != 0) {
                    close(bfd);
                    close(sde_fd);
                    restore_block_ro(lun4_dev, sde_had_fro, sde_old_fro, sde_old_blkro);
                    free(front_buf);
                    snprintf(err, err_sz, "flush hole %s -> %s LBA %llu failed",
                             h->name, lun4_dev, (unsigned long long)h->first_lba);
                    goto fail;
                }
                (void)ioctl(sde_fd, BLKFLSBUF, 0);
                uint8_t rb_sha[32];
                if (pabl_sha256_fd(sde_fd, h->first_lba * PABL_SECTOR_SIZE, byte_len, rb_sha) != 0 ||
                    memcmp(rb_sha, cur_sha, 32) != 0) {
                    close(bfd);
                    close(sde_fd);
                    restore_block_ro(lun4_dev, sde_had_fro, sde_old_fro, sde_old_blkro);
                    free(front_buf);
                    snprintf(err, err_sz, "readback verify failed on GPT hole %s", h->name);
                    goto fail;
                }
                memcpy(sl->init_sha256, cur_sha, 32);
                log_msg("INFO", "Flushed & verified modified GPT hole %s -> %s LBA %llu",
                        h->name, lun4_dev, (unsigned long long)h->first_lba);
            }
            close(bfd);
        }
        close(sde_fd);
        restore_block_ro(lun4_dev, sde_had_fro, sde_old_fro, sde_old_blkro);
    } else {
        log_msg("INFO", "No GPT holes configured; skipping LUN4 hole flush");
    }

    /* 4. Archive pure stock target pinned partitions (abl, xbl) before overwriting */
    for (size_t i = 0; i < g_cfg.pinned_count; i++) {
        char bak_path[PATH_MAX];
        snprintf(bak_path, sizeof(bak_path), "%s/%s/%s.img",
                 PABL_STOCK_DIR, slot_name(target_slot), g_cfg.pinned[i].part_base);
        if (atomic_backup_partition(target_devs[i], bak_path, err, err_sz) != 0) {
            free(front_buf);
            goto fail;
        }
        log_msg("INFO", "Archived stock %s%s -> %s",
                g_cfg.pinned[i].part_base, slot_suffix(target_slot), bak_path);
    }
    write_baseline_meta(target_slot, "CLEAN", "ota_auto_archive", "ota_pending");

    /* 5. Migrate PABL-FB + lossless TrailingBoot to target boot_<target> via staging file */
    {
        char stage_boot[PATH_MAX];
        snprintf(stage_boot, sizeof(stage_boot), "%s/stage_stock_boot.img", PABL_WORK_DIR);
        if (atomic_backup_partition(tgt_boot_dev, stage_boot, err, err_sz) != 0) {
            free(front_buf);
            goto fail;
        }

        int boot_had_fro = 0, boot_old_fro = 0, boot_old_blkro = 0;
        prepare_block_rw(tgt_boot_dev, &boot_had_fro, &boot_old_fro, &boot_old_blkro);

        int sfd = open(stage_boot, O_RDONLY | O_CLOEXEC);
        int tfd = open(tgt_boot_dev, O_RDWR | O_CLOEXEC);
        uint8_t recon_sha[32];
        int rc = -1;
        if (sfd >= 0 && tfd >= 0) {
            rc = pabl_pack_lossless_trailing_boot(
                front_buf, front_len, sfd, tfd,
                (g_cfg.check_oem_pubkey && has_expected_pk) ? expected_pk : NULL,
                recon_sha, err, err_sz);
        } else {
            snprintf(err, err_sz, "open stage/target boot failed: %s", strerror(errno));
        }
        if (tfd >= 0) close(tfd);
        restore_block_ro(tgt_boot_dev, boot_had_fro, boot_old_fro, boot_old_blkro);
        if (sfd >= 0) close(sfd);
        unlink(stage_boot);
        {
            char sidecar[PATH_MAX];
            snprintf(sidecar, sizeof(sidecar), "%s.sha256", stage_boot);
            unlink(sidecar);
        }
        free(front_buf);
        front_buf = NULL;

        if (rc != 0) {
            goto fail;
        }
        char hex[65];
        pabl_sha256_hex(recon_sha, hex);
        log_msg("INFO", "Migrated PABL-FB + lossless TrailingBoot to %s (verified stock sha256=%s)",
                tgt_boot_name, hex);
    }

    /* 6. Backfill pinned NO_AVB abl & xbl into target slot */
    for (size_t i = 0; i < g_cfg.pinned_count; i++) {
        if (write_file_to_block_verified(pinned_paths[i], target_devs[i],
                                         pinned_shas[i], err, err_sz) != 0) {
            goto fail;
        }
        log_msg("INFO", "Backfilled pinned %s -> %s (%s) & verified sha256",
                pinned_paths[i], target_devs[i], g_cfg.pinned[i].part_base);
    }

    /* 6b. Dispatch ota_post_migrate plugins (built-in ksud_init_boot & user/downstream patchers) */
    {
        ensure_plugin_paths_init(NULL);
        pabl_plugin_exec_ctx_t pctx;
        build_plugin_exec_ctx(&pctx, PABL_EVT_OTA_POST_MIGRATE, g_active_slot, target_slot,
                              PABL_MIGRATE_PLUGIN_BUDGET_MS);
        pabl_event_result_t ev_res;
        if (pabl_event_dispatch_sync(&g_plugin_paths, &pctx, NULL, &ev_res) != 0 || ev_res.aborted) {
            snprintf(fail_stage, sizeof(fail_stage), "ota_post_migrate");
            snprintf(fail_plugin, sizeof(fail_plugin), "%s",
                     ev_res.fail_plugin[0] ? ev_res.fail_plugin : "unknown");
            snprintf(fail_code, sizeof(fail_code), "%s",
                     ev_res.fail_code[0] ? ev_res.fail_code : "POST_MIGRATE_ABORT");
            snprintf(err, err_sz, "[plugin:%s] %s: %s", fail_plugin, fail_code,
                     ev_res.fail_msg[0] ? ev_res.fail_msg : "ota_post_migrate hook failed");
            goto fail;
        }
    }

    /* 7. Record migration completion */
    {
        int mfd = open(PABL_LAST_MIG_FILE, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (mfd >= 0) {
            dprintf(mfd, "from=%s\nto=%s\ntime=%lld\nstatus=OK\n",
                    slot_suffix(g_active_slot), slot_suffix(target_slot), (long long)time(NULL));
            fsync(mfd);
            close(mfd);
        }
    }

    clear_last_error();
    update_module_prop_description(slot_suffix(target_slot));
    log_msg("INFO", "=== MIGRATE -> %s SUCCEEDED ===", slot_suffix(target_slot));
    acquire_wakelock(0);
    __atomic_store_n(&g_mig_active, 0, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_mig_lock);
    return 0;

fail:
    record_last_error(err);
    update_module_prop_description(NULL);
    log_msg("ERROR", "=== MIGRATE FAILED (fail-closed): %s ===", err);
    {
        ensure_plugin_paths_init(NULL);
        pabl_plugin_exec_ctx_t fctx;
        build_plugin_exec_ctx(&fctx, PABL_EVT_OTA_MIGRATE_FAILED, g_active_slot, target_slot,
                              PABL_ROLLBACK_BUDGET_MS);
        snprintf(fctx.fail_stage, sizeof(fctx.fail_stage), "%s", fail_stage);
        snprintf(fctx.fail_plugin, sizeof(fctx.fail_plugin), "%s", fail_plugin);
        snprintf(fctx.fail_code, sizeof(fctx.fail_code), "%s", fail_code);
        pabl_plugin_sanitize_line(err, fctx.fail_msg, sizeof(fctx.fail_msg));
        (void)pabl_event_dispatch_sync(&g_plugin_paths, &fctx, NULL, NULL);
    }
    acquire_wakelock(0);
    __atomic_store_n(&g_mig_active, 0, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_mig_lock);
    return -1;
}

static int handle_reload(size_t *out_loops, char *err, size_t err_sz)
{
    pthread_mutex_lock(&g_mig_lock);
    ensure_dirs();
    load_config();
    if (g_active_slot < 0) {
        g_active_slot = detect_active_slot();
    }
    if (g_active_slot < 0) {
        if (err && err_sz) snprintf(err, err_sz, "cannot detect active boot slot");
        pthread_mutex_unlock(&g_mig_lock);
        return -1;
    }
    (void)capture_pinned_from_active(0, 1);

    pthread_mutex_lock(&g_ue_lock);
    g_holes_ready = 0;
    g_lun4_dev[0] = '\0';
    pthread_mutex_unlock(&g_ue_lock);

    if (setup_shadow_devices() != 0) {
        record_last_error("shadow loop setup failed");
        update_module_prop_description(NULL);
        if (err && err_sz) snprintf(err, err_sz, "setup_shadow_devices failed");
        pthread_mutex_unlock(&g_mig_lock);
        return -1;
    }

    size_t loops = g_loop_count;
    pthread_mutex_lock(&g_ue_lock);
    g_holes_ready = 1;
#ifdef __ANDROID__
    g_ue_reinject_req = 1;
#endif
    pthread_mutex_unlock(&g_ue_lock);

    clear_last_error();
    update_module_prop_description(NULL);
    log_msg("INFO", "RELOAD succeeded (active_slot=%s, pinned=%zu, loops=%zu)",
            slot_suffix(g_active_slot), g_cfg.pinned_count, loops);
    if (out_loops) *out_loops = loops;
    pthread_mutex_unlock(&g_mig_lock);
    {
        ensure_plugin_paths_init(NULL);
        pabl_plugin_exec_ctx_t rctx;
        build_plugin_exec_ctx(&rctx, PABL_EVT_CONFIG_RELOAD, g_active_slot, 1 - g_active_slot, 15000);
        (void)pabl_event_dispatch_async(&g_plugin_paths, &rctx);
    }
    return 0;
}

static int send_daemon_reload(char *reply_buf, size_t reply_sz)
{
    if (reply_buf && reply_sz) reply_buf[0] = '\0';
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;

    struct timeval tv;
    tv.tv_sec = 30;
    tv.tv_usec = 0;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", PABL_SOCK_PATH);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return 1; /* daemon offline */
    }
    if (write(fd, "RELOAD\n", 7) != 7) {
        close(fd);
        return -1;
    }
    char resp[256] = {0};
    ssize_t n = read(fd, resp, sizeof(resp) - 1);
    close(fd);
    if (n <= 0) return -1;
    resp[n] = '\0';
    char *t = trim_ws(resp);
    if (reply_buf && reply_sz) snprintf(reply_buf, reply_sz, "%s", t);
    return (strncmp(t, "OK", 2) == 0) ? 0 : -1;
}

static int64_t posix_monotonic_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
}

static int read_trimmed_line_file(const char *path, char *out, size_t out_sz)
{
    if (!path || !out || out_sz == 0) return -1;
    out[0] = '\0';
    FILE *fp = fopen(path, "r");
    if (!fp) return -1;
    char buf[512];
    if (!fgets(buf, sizeof(buf), fp)) {
        fclose(fp);
        return -1;
    }
    fclose(fp);
    char *t = trim_ws(buf);
    if (*t == '\0') return -1;
    snprintf(out, out_sz, "%s", t);
    return 0;
}

static int check_ota_completed_this_boot(const char *boot_id_path, const char *completed_path)
{
    const char *bid_p = (boot_id_path && boot_id_path[0]) ? boot_id_path : PABL_KERNEL_BOOT_ID_PATH;
    const char *cmp_p = (completed_path && completed_path[0]) ? completed_path : PABL_UE_PREF_BOOT_ID_PATH;
    char cur_id[128] = {0};
    char done_id[128] = {0};
    if (read_trimmed_line_file(bid_p, cur_id, sizeof(cur_id)) != 0) return 0;
    if (read_trimmed_line_file(cmp_p, done_id, sizeof(done_id)) != 0) return 0;
    return (strcmp(cur_id, done_id) == 0) ? 1 : 0;
}

static int check_proc_ue_busy(const char *proc_root, pid_t ue_pid, char *reason, size_t reason_sz)
{
    if (ue_pid <= 1) return 0;
    const char *proot = (proc_root && proc_root[0]) ? proc_root : "/proc";

    char fd_dir_path[PATH_MAX];
    snprintf(fd_dir_path, sizeof(fd_dir_path), "%s/%d/fd", proot, (int)ue_pid);
    DIR *dfd = opendir(fd_dir_path);
    if (dfd) {
        struct dirent *de;
        while ((de = readdir(dfd)) != NULL) {
            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
            char link_p[PATH_MAX];
            int n = snprintf(link_p, sizeof(link_p), "%s/%s", fd_dir_path, de->d_name);
            if (n < 0 || (size_t)n >= sizeof(link_p)) continue;
            char tgt[PATH_MAX];
            ssize_t rn = readlink(link_p, tgt, sizeof(tgt) - 1);
            if (rn > 0) {
                tgt[rn] = '\0';
                if (strncmp(tgt, "/dev/block/", 11) == 0) {
                    if (reason && reason_sz) {
                        snprintf(reason, reason_sz, "ue_open_block_fd:%s", tgt);
                    }
                    closedir(dfd);
                    return 1;
                }
            }
        }
        closedir(dfd);
    }

    char task_dir_path[PATH_MAX];
    snprintf(task_dir_path, sizeof(task_dir_path), "%s/%d/task", proot, (int)ue_pid);
    DIR *tdir = opendir(task_dir_path);
    if (tdir) {
        struct dirent *de;
        while ((de = readdir(tdir)) != NULL) {
            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
            char ch_path[PATH_MAX];
            int n = snprintf(ch_path, sizeof(ch_path), "%s/%s/children", task_dir_path, de->d_name);
            if (n < 0 || (size_t)n >= sizeof(ch_path)) continue;
            int cfd = open(ch_path, O_RDONLY | O_CLOEXEC);
            if (cfd < 0) continue;
            char cbuf[256];
            ssize_t rn = read(cfd, cbuf, sizeof(cbuf) - 1);
            close(cfd);
            if (rn > 0) {
                cbuf[rn] = '\0';
                for (ssize_t i = 0; i < rn; i++) {
                    if (!isspace((unsigned char)cbuf[i])) {
                        if (reason && reason_sz) {
                            snprintf(reason, reason_sz, "ue_active_child");
                        }
                        closedir(tdir);
                        return 1;
                    }
                }
            }
        }
        closedir(tdir);
    }

    return 0;
}

static int check_dirty_gpt_holes_locked(char *reason, size_t reason_sz)
{
    for (size_t i = 0; i < g_loop_count; i++) {
        shadow_loop_t *sl = &g_loops[i];
        if (!sl->is_hole) continue;
        if (sl->hole_index >= g_cfg.gpt_hole_count) continue;
        const pabl_gpt_hole_def_t *h = &g_cfg.gpt_holes[sl->hole_index];
        uint64_t byte_len = h->num_lbas * PABL_SECTOR_SIZE;

        if (sl->loop_dev[0] != '\0') {
            int lfd = open(sl->loop_dev, O_RDONLY | O_CLOEXEC);
            if (lfd >= 0) {
                (void)ioctl(lfd, BLKFLSBUF, 0);
                close(lfd);
            }
        }
        int bfd = open(sl->backing_path, O_RDONLY | O_CLOEXEC);
        if (bfd < 0) {
            if (reason && reason_sz) {
                snprintf(reason, reason_sz, "dirty_gpt_hole:%s", sl->byname_name);
            }
            return 1;
        }
        uint8_t cur_sha[32];
        int hrc = pabl_sha256_fd(bfd, 0, byte_len, cur_sha);
        close(bfd);
        if (hrc != 0 || memcmp(cur_sha, sl->init_sha256, 32) != 0) {
            if (reason && reason_sz) {
                snprintf(reason, reason_sz, "dirty_gpt_hole:%s", sl->byname_name);
            }
            return 1;
        }
    }
    return 0;
}

#ifdef __ANDROID__
static pid_t find_service_pid(const char *svc_name, const char *comm_fallback, int require_uid0);
#endif

static int evaluate_daemon_ota_busy(char *reason, size_t reason_sz)
{
    if (reason && reason_sz) reason[0] = '\0';

    if (__atomic_load_n(&g_mig_active, __ATOMIC_ACQUIRE) != 0) {
        if (reason && reason_sz) snprintf(reason, reason_sz, "migrate_in_progress");
        return 1;
    }
    if (check_ota_completed_this_boot(NULL, NULL)) {
        if (reason && reason_sz) snprintf(reason, reason_sz, "ota_completed_pending_reboot");
        return 1;
    }

    if (pthread_mutex_trylock(&g_mig_lock) != 0) {
        if (reason && reason_sz) snprintf(reason, reason_sz, "daemon_busy");
        return 1;
    }
    int dirty = check_dirty_gpt_holes_locked(reason, reason_sz);
    pthread_mutex_unlock(&g_mig_lock);
    if (dirty) {
        return 1;
    }

    pthread_mutex_lock(&g_ue_lock);
    pid_t ue_pid = g_hooked_ue_pid;
    pthread_mutex_unlock(&g_ue_lock);

#ifdef __ANDROID__
    if (ue_pid <= 1) {
        static const char *const svcs[] = {
            "update_engine",
            "update_engine_resident",
            "update_engine_lazy",
        };
        for (size_t i = 0; i < sizeof(svcs) / sizeof(svcs[0]); i++) {
            ue_pid = find_service_pid(svcs[i], "update_engine", 1);
            if (ue_pid > 1) break;
        }
    }
#endif

    if (check_proc_ue_busy("/proc", ue_pid, reason, reason_sz)) {
        return 1;
    }
    return 0;
}

static void *client_thread(void *arg)
{
    int cfd = (int)(intptr_t)arg;
    struct ucred cred;
    socklen_t clen = sizeof(cred);
    if (getsockopt(cfd, SOL_SOCKET, SO_PEERCRED, &cred, &clen) != 0 || cred.uid != 0) {
        const char *msg = "ERR unauthorized peer\n";
        (void)write(cfd, msg, strlen(msg));
        close(cfd);
        return NULL;
    }

    char req[1024] = {0};
    ssize_t n = read(cfd, req, sizeof(req) - 1);
    if (n <= 0) {
        close(cfd);
        return NULL;
    }
    req[n] = '\0';
    char *cmd = trim_ws(req);

    if (strncmp(cmd, "PREPARE_NS ", 11) == 0) {
        pid_t pid = (pid_t)atoi(cmd + 11);
        if (pid <= 1 || handle_prepare_ns(pid) != 0) {
            const char *msg = "ERR prepare_ns failed\n";
            (void)write(cfd, msg, strlen(msg));
        } else {
            const char *msg = "OK\n";
            (void)write(cfd, msg, strlen(msg));
        }
    } else if (strncmp(cmd, "PRE_OTA ", 8) == 0) {
        int slot = atoi(cmd + 8);
        char err[384] = {0};
        if (handle_pre_ota(slot, err, sizeof(err)) != 0) {
            char resp[448];
            snprintf(resp, sizeof(resp), "ERR %s\n", err[0] ? err : "pre_ota failed");
            (void)write(cfd, resp, strlen(resp));
        } else {
            const char *msg = "OK\n";
            (void)write(cfd, msg, strlen(msg));
        }
    } else if (strncmp(cmd, "MIGRATE ", 8) == 0) {
        int slot = atoi(cmd + 8);
        char err[384] = {0};
        if (handle_migrate(slot, err, sizeof(err)) != 0) {
            char resp[448];
            snprintf(resp, sizeof(resp), "ERR %s\n", err[0] ? err : "migration failed");
            (void)write(cfd, resp, strlen(resp));
        } else {
            const char *msg = "OK\n";
            (void)write(cfd, msg, strlen(msg));
        }
    } else if (strncmp(cmd, "POST_SWITCH ", 12) == 0) {
        int slot = atoi(cmd + 12);
        const char *msg = "OK\n";
        (void)write(cfd, msg, strlen(msg));
        if ((slot == 0 || slot == 1) && slot != g_active_slot) {
            ensure_plugin_paths_init(NULL);
            pabl_plugin_exec_ctx_t pctx;
            build_plugin_exec_ctx(&pctx, PABL_EVT_OTA_SLOT_SWITCHED, g_active_slot, slot, 15000);
            (void)pabl_event_dispatch_async(&g_plugin_paths, &pctx);
        }
    } else if (strcmp(cmd, "BOOT_COMPLETED") == 0) {
        const char *msg = "OK\n";
        (void)write(cfd, msg, strlen(msg));
        if (__atomic_exchange_n(&g_boot_completed_fired, 1, __ATOMIC_ACQ_REL) == 0) {
            ensure_plugin_paths_init(NULL);
            pabl_plugin_exec_ctx_t bctx;
            build_plugin_exec_ctx(&bctx, PABL_EVT_BOOT_COMPLETED, g_active_slot,
                                  1 - g_active_slot, 30000);
            (void)pabl_event_dispatch_async(&g_plugin_paths, &bctx);
        }
    } else if (strncmp(cmd, "PLUGIN_REPORT ", 14) == 0) {
        char *p = cmd + 14;
        char tx_id[64] = {0}, pid_str[64] = {0}, ev_str[48] = {0};
        char lvl[16] = {0}, act[16] = {0}, code[48] = {0};
        int consumed = 0;
        if (sscanf(p, "%63s %63s %47s %15s %15s %47s%n",
                   tx_id, pid_str, ev_str, lvl, act, code, &consumed) == 6 &&
            pabl_plugin_id_valid(pid_str)) {
            const char *msg_tail = p + consumed;
            while (*msg_tail == ' ' || *msg_tail == '\t') msg_tail++;
            char clean_msg[256] = {0};
            pabl_plugin_sanitize_line(msg_tail, clean_msg, sizeof(clean_msg));
            ensure_plugin_paths_init(NULL);
            (void)pabl_plugin_record_external_report(&g_plugin_paths, pid_str, ev_str,
                                                     lvl, code, clean_msg);
            if (strcmp(lvl, "error") == 0) {
                log_msg("ERROR", "plugin[%s] external report (%s/%s): %s",
                        pid_str, ev_str, code, clean_msg);
                update_module_prop_description(NULL);
            } else if (strcmp(lvl, "warn") == 0) {
                log_msg("WARN", "plugin[%s] external report (%s/%s): %s",
                        pid_str, ev_str, code, clean_msg);
            } else {
                log_msg("INFO", "plugin[%s] external report (%s/%s): %s",
                        pid_str, ev_str, code, clean_msg);
            }
            (void)tx_id;
            (void)act;
            const char *okm = "OK\n";
            (void)write(cfd, okm, strlen(okm));
        } else {
            const char *errm = "ERR invalid PLUGIN_REPORT syntax\n";
            (void)write(cfd, errm, strlen(errm));
        }
    } else if (strcmp(cmd, "UE_STATUS") == 0) {
        pthread_mutex_lock(&g_ue_lock);
        int hooked = g_ue_hook_active;
        pid_t pid = g_hooked_ue_pid;
        int gmnt = g_global_ue_mounted;
        int holes_ready = g_holes_ready;
        size_t loops = g_loop_count;
        char lun4[128];
        snprintf(lun4, sizeof(lun4), "%s", g_lun4_dev[0] ? g_lun4_dev : "unknown");
        pthread_mutex_unlock(&g_ue_lock);
        char resp[256];
        snprintf(resp, sizeof(resp),
                 "OK hooked=%d pid=%d global_mount=%d holes_ready=%d loops=%zu lun4=%s\n",
                 hooked, (int)pid, gmnt, holes_ready, loops, lun4);
        (void)write(cfd, resp, strlen(resp));
    } else if (strcmp(cmd, "RELOAD") == 0) {
        char err[256] = {0};
        size_t loops = 0;
        if (handle_reload(&loops, err, sizeof(err)) != 0) {
            char resp[320];
            snprintf(resp, sizeof(resp), "ERR %s\n", err[0] ? err : "reload failed");
            (void)write(cfd, resp, strlen(resp));
        } else {
            char resp[128];
            snprintf(resp, sizeof(resp), "OK reloaded loops=%zu\n", loops);
            (void)write(cfd, resp, strlen(resp));
        }
    } else if (strcmp(cmd, "OTA_BUSY") == 0) {
        char reason[256] = {0};
        if (evaluate_daemon_ota_busy(reason, sizeof(reason))) {
            char resp[320];
            snprintf(resp, sizeof(resp), "BUSY %s\n", reason[0] ? reason : "busy");
            (void)write(cfd, resp, strlen(resp));
        } else {
            const char *msg = "OK idle\n";
            (void)write(cfd, msg, strlen(msg));
        }
    } else if (strcmp(cmd, "SHUTDOWN") == 0) {
        const char *msg = "OK shutting_down\n";
        (void)write(cfd, msg, strlen(msg));
        g_running = 0;
        pthread_mutex_lock(&g_ue_lock);
        if (g_ue_cond_init) {
            pthread_cond_broadcast(&g_ue_cond);
        }
        pthread_mutex_unlock(&g_ue_lock);
        int lfd = g_listen_fd;
        if (lfd >= 0) shutdown(lfd, SHUT_RDWR);
        kill(getpid(), SIGTERM);
    } else if (strcmp(cmd, "PING") == 0) {
        const char *msg = "OK PONG\n";
        (void)write(cfd, msg, strlen(msg));
    } else {
        const char *msg = "ERR unknown command\n";
        (void)write(cfd, msg, strlen(msg));
    }

    close(cfd);
    return NULL;
}

static void on_sig(int sig)
{
    (void)sig;
    g_running = 0;
}

static int sync_misc_rtc_anchor(const char *misc_override, int force_write, int quiet_kmsg);

#ifdef __ANDROID__
static pthread_mutex_t g_shutdown_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile sig_atomic_t g_shutdown_triggered = 0;

static int arm_misc_oneshot_pabl_path(const char *misc_override, pabl_misc_cfg_t *out_cfg,
                                      char *err, size_t err_sz);
static int probe_slot_has_pabl(const char *override_path, const char *slot_sfx,
                               int *out_has_trailing, uint64_t *out_trailing_sz);

static void powerctl_read_cb(void *cookie, const char *name, const char *value, uint32_t serial)
{
    (void)name;
    (void)serial;
    char *out = (char *)cookie;
    if (out && value) {
        snprintf(out, PROP_VALUE_MAX, "%s", value);
    }
}

static int check_prop_nonempty(const prop_info **ppi, const char *prop_name,
                               char *out, size_t out_sz)
{
    if (*ppi == NULL) {
        *ppi = __system_property_find(prop_name);
    }
    if (*ppi == NULL) {
        return 0;
    }
    out[0] = '\0';
    __system_property_read_callback(*ppi, powerctl_read_cb, out);
    (void)out_sz;
    return out[0] != '\0';
}

static void maybe_arm_pabl_reboot_for_prop(const char *prop_name, const char *prop_val)
{
    if (!pabl_prop_requests_pabl_reboot(prop_name, prop_val)) {
        return;
    }

    int slot = g_active_slot;
    int has_pabl = 0;
    if (slot >= 0) {
        has_pabl = probe_slot_has_pabl(NULL, slot_suffix(slot), NULL, NULL);
    } else {
        has_pabl = probe_slot_has_pabl(NULL, "_a", NULL, NULL) ||
                   probe_slot_has_pabl(NULL, "_b", NULL, NULL);
    }
    if (!has_pabl) {
        log_kmsg_only("pabld: %s='%s' ignored (active slot %s does not host PABL-FB)\n",
                      prop_name, prop_val, (slot >= 0) ? slot_suffix(slot) : "unknown");
        return;
    }

    pabl_misc_cfg_t cfg;
    char err[256] = {0};
    if (arm_misc_oneshot_pabl_path(NULL, &cfg, err, sizeof(err)) != 0) {
        log_kmsg_only("pabld: %s='%s' failed to arm misc+0x1000: %s\n",
                      prop_name, prop_val, err);
        return;
    }

    log_kmsg_only("pabld: %s='%s' armed misc+0x1000 one-shot PABL-FB (primary_boot_os=%s)\n",
                  prop_name, prop_val, pabl_primary_boot_name(cfg.primary_boot_esp));
}

static void trigger_daemon_shutdown(const char *trigger_name, const char *val)
{
    pthread_mutex_lock(&g_shutdown_lock);
    if (g_shutdown_triggered) {
        pthread_mutex_unlock(&g_shutdown_lock);
        return;
    }
    g_shutdown_triggered = 1;
    pthread_mutex_unlock(&g_shutdown_lock);

    log_kmsg_only("pabld: shutdown trigger (%s='%s') detected, detaching loops and exiting\n",
                  trigger_name, val);
    maybe_arm_pabl_reboot_for_prop(trigger_name, val);
    g_running = 0;
    pthread_mutex_lock(&g_ue_lock);
    if (g_ue_cond_init) {
        pthread_cond_broadcast(&g_ue_cond);
    }
    pthread_mutex_unlock(&g_ue_lock);
    int fd = g_listen_fd;
    if (fd >= 0) shutdown(fd, SHUT_RDWR);
    kill(getpid(), SIGTERM);
}

static void *kmsg_powerctl_watch_thread(void *arg)
{
    (void)arg;
    int kfd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (kfd < 0) {
        log_msg("WARN", "failed to open /dev/kmsg for sys.powerctl watch: %s", strerror(errno));
        return NULL;
    }
    (void)lseek(kfd, 0, SEEK_END);

    while (g_running) {
        struct pollfd pf;
        pf.fd = kfd;
        pf.events = POLLIN;
        pf.revents = 0;
        int pr = poll(&pf, 1, 500);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) {
            continue;
        }
        if (!(pf.revents & POLLIN)) {
            if (pf.revents & (POLLERR | POLLHUP | POLLNVAL)) break;
            continue;
        }

        for (;;) {
            char buf[4096];
            ssize_t n = read(kfd, buf, sizeof(buf) - 1);
            if (n < 0) {
                if (errno == EINTR || errno == EPIPE) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                close(kfd);
                return NULL;
            }
            if (n == 0) {
                break;
            }
            buf[n] = '\0';

            char val[PROP_VALUE_MAX];
            if (pabl_extract_kmsg_powerctl(buf, val, sizeof(val)) &&
                pabl_powerctl_is_shutdown_cmd(val)) {
                close(kfd);
                trigger_daemon_shutdown("sys.powerctl", val);
                return NULL;
            }
        }
    }

    close(kfd);
    return NULL;
}

static void *powerctl_watch_thread(void *arg)
{
    (void)arg;
    const prop_info *pi_powerctl = NULL;
    const prop_info *pi_shutdown = NULL;
    const prop_info *pi_vold = NULL;
    uint32_t area_serial = 0;
    int saw_vold_running = 0;

    while (g_running) {
        char val[PROP_VALUE_MAX] = {0};
        const char *trigger_name = NULL;

        if (check_prop_nonempty(&pi_powerctl, "sys.powerctl", val, sizeof(val)) &&
            pabl_powerctl_is_shutdown_cmd(val)) {
            trigger_name = "sys.powerctl";
        } else if (check_prop_nonempty(&pi_shutdown, "sys.shutdown.requested", val, sizeof(val))) {
            trigger_name = "sys.shutdown.requested";
        } else if (check_prop_nonempty(&pi_vold, "init.svc.vold", val, sizeof(val))) {
            if (strcmp(val, "running") == 0) {
                saw_vold_running = 1;
            } else if (saw_vold_running) {
                trigger_name = "init.svc.vold";
            }
        }

        if (trigger_name != NULL) {
            trigger_daemon_shutdown(trigger_name, val);
            break;
        }

        struct timespec ts = { 0, 200000000 };
        uint32_t next_serial = area_serial;
        if (__system_property_wait(NULL, area_serial, &next_serial, &ts)) {
            area_serial = next_serial;
        }
    }
    return NULL;
}

typedef struct {
    char  *buf;
    size_t sz;
} prop_read_ctx_t;

static void generic_prop_read_cb(void *cookie, const char *name, const char *value, uint32_t serial)
{
    (void)name;
    (void)serial;
    prop_read_ctx_t *ctx = (prop_read_ctx_t *)cookie;
    if (ctx && ctx->buf && ctx->sz > 0) {
        snprintf(ctx->buf, ctx->sz, "%s", value ? value : "");
    }
}

static int read_prop_value(const char *prop_name, char *out, size_t out_sz)
{
    if (!out || out_sz == 0) return -1;
    out[0] = '\0';
    const prop_info *pi = __system_property_find(prop_name);
    if (!pi) return -1;
    prop_read_ctx_t ctx = { out, out_sz };
    __system_property_read_callback(pi, generic_prop_read_cb, &ctx);
    return 0;
}

static int64_t monotonic_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
}

static void get_monotonic_deadline(struct timespec *ts, int timeout_ms)
{
    clock_gettime(CLOCK_MONOTONIC, ts);
    ts->tv_sec += timeout_ms / 1000;
    ts->tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (ts->tv_nsec >= 1000000000L) {
        ts->tv_sec += 1;
        ts->tv_nsec -= 1000000000L;
    }
}

static void sleep_interruptible_ms(int total_ms)
{
    int rem = total_ms;
    while (g_running && rem > 0) {
        int step = (rem > 50) ? 50 : rem;
        usleep((useconds_t)step * 1000U);
        rem -= step;
    }
}

static int wait_prop_eq(const char *prop_name, const char *expected, int timeout_ms)
{
    int64_t deadline = monotonic_now_ms() + (int64_t)timeout_ms;
    uint32_t area_serial = 0;

    while (g_running) {
        char val[PROP_VALUE_MAX] = {0};
        if (read_prop_value(prop_name, val, sizeof(val)) == 0 && strcmp(val, expected) == 0) {
            return 0;
        }
        int64_t rem = deadline - monotonic_now_ms();
        if (rem <= 0) {
            return -1;
        }
        int64_t wait_ms = (rem > 200) ? 200 : rem;
        struct timespec ts;
        ts.tv_sec = (time_t)(wait_ms / 1000);
        ts.tv_nsec = (long)(wait_ms % 1000) * 1000000L;
        uint32_t next_serial = area_serial;
        if (__system_property_wait(NULL, area_serial, &next_serial, &ts)) {
            area_serial = next_serial;
        }
    }
    return -1;
}

static pid_t find_service_pid(const char *svc_name, const char *comm_fallback, int require_uid0)
{
    char prop_key[128];
    char val[PROP_VALUE_MAX] = {0};
    snprintf(prop_key, sizeof(prop_key), "init.svc_debug_pid.%s", svc_name);
    if (read_prop_value(prop_key, val, sizeof(val)) == 0 && val[0] != '\0') {
        long p = strtol(val, NULL, 10);
        if (p > 1 && kill((pid_t)p, 0) == 0) {
            return (pid_t)p;
        }
    }

    if (!comm_fallback) return -1;
    DIR *d = opendir("/proc");
    if (!d) return -1;
    pid_t found = -1;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (!isdigit((unsigned char)de->d_name[0])) continue;
        char *endp = NULL;
        long p = strtol(de->d_name, &endp, 10);
        if (!endp || *endp != '\0' || p <= 1) continue;

        if (require_uid0) {
            char pdir[64];
            struct stat st;
            snprintf(pdir, sizeof(pdir), "/proc/%ld", p);
            if (stat(pdir, &st) != 0 || st.st_uid != 0) continue;
        }

        char cpath[64];
        snprintf(cpath, sizeof(cpath), "/proc/%ld/comm", p);
        int fd = open(cpath, O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        char comm[64] = {0};
        ssize_t n = read(fd, comm, sizeof(comm) - 1);
        close(fd);
        if (n > 0) {
            comm[n] = '\0';
            char *t = trim_ws(comm);
            if (strcmp(t, comm_fallback) == 0) {
                found = (pid_t)p;
                break;
            }
        }
    }
    closedir(d);
    return found;
}

static int is_pid_mnt_ns_isolated_from_init(pid_t pid)
{
    if (pid <= 1) return 0;
    char ns1[128] = {0};
    char ns2[128] = {0};
    char p2[64];
    snprintf(p2, sizeof(p2), "/proc/%d/ns/mnt", (int)pid);
    ssize_t n1 = readlink("/proc/1/ns/mnt", ns1, sizeof(ns1) - 1);
    ssize_t n2 = readlink(p2, ns2, sizeof(ns2) - 1);
    if (n1 <= 0 || n2 <= 0) return 0;
    ns1[n1] = '\0';
    ns2[n2] = '\0';
    return strcmp(ns1, ns2) != 0;
}

static int is_proc_loaded_hook(pid_t pid)
{
    if (pid <= 1) return 0;
    char mpath[64];
    snprintf(mpath, sizeof(mpath), "/proc/%d/maps", (int)pid);
    FILE *fp = fopen(mpath, "r");
    if (!fp) return 0;
    char line[512];
    int found = 0;
    while (fgets(line, sizeof(line), fp)) {
        if (strstr(line, "libpabl_ue_hook.so") != NULL) {
            found = 1;
            break;
        }
    }
    fclose(fp);
    return found;
}

static int is_shutdown_active(void)
{
    if (!g_running || g_shutdown_triggered) return 1;
    char val[PROP_VALUE_MAX] = {0};
    if (read_prop_value("sys.powerctl", val, sizeof(val)) == 0 && val[0] != '\0') return 1;
    if (read_prop_value("sys.shutdown.requested", val, sizeof(val)) == 0 && val[0] != '\0') return 1;
    return 0;
}

static int detect_ue_service_name(char *out_svc, size_t out_sz,
                                  char *out_state, size_t state_sz)
{
    static const char *const candidates[] = {
        "update_engine",
        "update_engine_resident",
        "update_engine_lazy",
    };
    const size_t n = sizeof(candidates) / sizeof(candidates[0]);

    for (int pass = 0; pass < 2; pass++) {
        if (pass == 1 && g_daemon_ue_service_hint[0] != '\0') {
            char prop_key[96];
            char val[PROP_VALUE_MAX] = {0};
            snprintf(prop_key, sizeof(prop_key), "init.svc.%s", g_daemon_ue_service_hint);
            if (read_prop_value(prop_key, val, sizeof(val)) == 0 && val[0] != '\0') {
                if (out_svc && out_sz > 0) {
                    snprintf(out_svc, out_sz, "%s", g_daemon_ue_service_hint);
                }
                if (out_state && state_sz > 0) {
                    snprintf(out_state, state_sz, "%s", val);
                }
                return 1;
            }
        }
        for (size_t i = 0; i < n; i++) {
            char prop_key[96];
            char val[PROP_VALUE_MAX] = {0};
            snprintf(prop_key, sizeof(prop_key), "init.svc.%s", candidates[i]);
            if (read_prop_value(prop_key, val, sizeof(val)) == 0 && val[0] != '\0') {
                if ((pass == 0 && strcmp(val, "running") == 0) || pass == 1) {
                    if (out_svc && out_sz > 0) {
                        snprintf(out_svc, out_sz, "%s", candidates[i]);
                    }
                    if (out_state && state_sz > 0) {
                        snprintf(out_state, state_sz, "%s", val);
                    }
                    return 1;
                }
            }
        }
    }
    if (out_svc && out_sz > 0) out_svc[0] = '\0';
    if (out_state && state_sz > 0) out_state[0] = '\0';
    return 0;
}

static int wait_for_zygote_and_ue_ready(void)
{
    char svc_name[64] = {0};
    char svc_state[PROP_VALUE_MAX] = {0};

    while (g_running) {
        if (detect_ue_service_name(svc_name, sizeof(svc_name),
                                   svc_state, sizeof(svc_state))) {
            if (strcmp(svc_state, "running") == 0) {
                break;
            }
            char bc[PROP_VALUE_MAX] = {0};
            if (read_prop_value("sys.boot_completed", bc, sizeof(bc)) == 0 &&
                strcmp(bc, "1") == 0) {
                break;
            }
        }
        sleep_interruptible_ms(200);
    }
    if (!g_running) return -1;

    pthread_mutex_lock(&g_ue_lock);
    snprintf(g_ue_service_name, sizeof(g_ue_service_name), "%s", svc_name);
    pthread_mutex_unlock(&g_ue_lock);
    log_msg("INFO", "Detected update_engine service '%s' (state=%s)", svc_name, svc_state);

    int confirmed = 0;
    pid_t last_zpid = -1;
    for (int i = 0; i < 100 && g_running; i++) {
        pid_t zpid = find_service_pid("zygote", "zygote64", 1);
        if (zpid <= 1) {
            zpid = find_service_pid("zygote", "zygote", 1);
        }
        last_zpid = zpid;
        int z_ok = (zpid > 1 && is_pid_mnt_ns_isolated_from_init(zpid));

        int z2_ok = 1;
        char z2_svc[PROP_VALUE_MAX] = {0};
        if (read_prop_value("init.svc.zygote_secondary", z2_svc, sizeof(z2_svc)) == 0 &&
            strcmp(z2_svc, "running") == 0) {
            pid_t z2pid = find_service_pid("zygote_secondary", "zygote", 1);
            z2_ok = (z2pid > 1 && is_pid_mnt_ns_isolated_from_init(z2pid));
        }

        if (z_ok && z2_ok) {
            confirmed = 1;
            break;
        }
        sleep_interruptible_ms(100);
    }

    if (!g_running) return -1;
    if (confirmed) {
        log_msg("INFO", "Confirmed zygote mount namespace isolation (zygote=%d), safe for transient hook",
                (int)last_zpid);
    } else {
        log_msg("WARN", "zygote mount namespace isolation check timed out (zygote=%d); proceeding with transient hook",
                (int)last_zpid);
    }
    return 0;
}

static int perform_transient_ue_hook(int force_reinject)
{
    if (!g_running) return -1;
    if (prepare_tmpfs_hook_assets() != 0) return -1;

    char svc_name[64] = {0};
    char svc_state[PROP_VALUE_MAX] = {0};
    if (!detect_ue_service_name(svc_name, sizeof(svc_name),
                                svc_state, sizeof(svc_state))) {
        pthread_mutex_lock(&g_ue_lock);
        snprintf(svc_name, sizeof(svc_name), "%s",
                 g_ue_service_name[0] ? g_ue_service_name : "update_engine");
        pthread_mutex_unlock(&g_ue_lock);
    } else {
        pthread_mutex_lock(&g_ue_lock);
        snprintf(g_ue_service_name, sizeof(g_ue_service_name), "%s", svc_name);
        pthread_mutex_unlock(&g_ue_lock);
    }

    char svc_prop[96];
    snprintf(svc_prop, sizeof(svc_prop), "init.svc.%s", svc_name);

    pid_t cur_pid = find_service_pid(svc_name, "update_engine", 1);
    if (!force_reinject && cur_pid > 1 && is_proc_loaded_hook(cur_pid)) {
        pthread_mutex_lock(&g_ue_lock);
        ensure_global_ue_unmounted_locked();
        g_hooked_ue_pid = cur_pid;
        g_ue_hook_active = 1;
        pthread_mutex_unlock(&g_ue_lock);
        log_msg("INFO", "update_engine (svc=%s, pid=%d) already carries libpabl_ue_hook.so",
                svc_name, (int)cur_pid);
        return 0;
    }

    int64_t t_start = monotonic_now_ms();
    svc_state[0] = '\0';
    if (read_prop_value(svc_prop, svc_state, sizeof(svc_state)) != 0 ||
        strcmp(svc_state, "stopped") != 0) {
        if (__system_property_set("ctl.stop", svc_name) != 0) {
            log_msg("ERROR", "__system_property_set(ctl.stop, %s) failed", svc_name);
            return -1;
        }
        if (wait_prop_eq(svc_prop, "stopped", 5000) != 0) {
            if (!g_running) return -1;
            svc_state[0] = '\0';
            (void)read_prop_value(svc_prop, svc_state, sizeof(svc_state));
            log_msg("WARN", "ctl.stop %s timed out (state=%s)", svc_name,
                    svc_state[0] ? svc_state : "unknown");
            return -1;
        }
    }

    if (!g_running) return -1;

    pthread_mutex_lock(&g_ue_lock);
    uint64_t seq_before = g_prepare_seq;
    g_ue_hook_active = 0;
    ensure_global_ue_unmounted_locked();
    if (mount(PABL_SHIM_PATH, PABL_SYS_UE_PATH, NULL, MS_BIND, NULL) != 0) {
        int merr = errno;
        pthread_mutex_unlock(&g_ue_lock);
        log_msg("ERROR", "transient bind-mount %s -> %s failed (svc=%s): %s",
                PABL_SHIM_PATH, PABL_SYS_UE_PATH, svc_name, strerror(merr));
        (void)__system_property_set("ctl.start", svc_name);
        return -1;
    }
    (void)mount(NULL, PABL_SYS_UE_PATH, NULL, MS_BIND | MS_REMOUNT | MS_RDONLY, NULL);
    g_global_ue_mounted = 1;
    pthread_mutex_unlock(&g_ue_lock);

    if (__system_property_set("ctl.start", svc_name) != 0) {
        pthread_mutex_lock(&g_ue_lock);
        ensure_global_ue_unmounted_locked();
        pthread_mutex_unlock(&g_ue_lock);
        log_msg("ERROR", "__system_property_set(ctl.start, %s) failed", svc_name);
        return -1;
    }

    struct timespec dl;
    get_monotonic_deadline(&dl, 5000);
    pthread_mutex_lock(&g_ue_lock);
    while (g_running && g_prepare_seq == seq_before) {
        int rc = pthread_cond_timedwait(&g_ue_cond, &g_ue_lock, &dl);
        if (rc == ETIMEDOUT) {
            break;
        }
    }
    ensure_global_ue_unmounted_locked();
    int ok = (g_prepare_seq > seq_before);
    pid_t hooked_pid = g_hooked_ue_pid;
    pthread_mutex_unlock(&g_ue_lock);

    int64_t elapsed = monotonic_now_ms() - t_start;
    if (ok) {
        log_msg("INFO", "Transient update_engine hook succeeded in %lld ms (svc=%s, pid=%d, global mount detached)",
                (long long)elapsed, svc_name, (int)hooked_pid);
        return 0;
    }
    log_msg("ERROR", "Transient update_engine hook failed/timed out after %lld ms (svc=%s)",
            (long long)elapsed, svc_name);
    return -1;
}

static void *ue_hook_manager_thread(void *arg)
{
    (void)arg;
    if (wait_for_zygote_and_ue_ready() != 0) {
        return NULL;
    }

    int force_reinject = g_daemon_force_reinject;
    while (g_running) {
        int hooked = 0;
        for (int attempt = 1; attempt <= 5 && g_running; attempt++) {
            if (perform_transient_ue_hook(force_reinject) == 0) {
                hooked = 1;
                force_reinject = 0;
                break;
            }
            if (attempt < 5 && g_running) {
                sleep_interruptible_ms(2000);
            }
        }

        if (!g_running) break;
        if (!hooked) {
            record_last_error("update_engine transient hook failed");
            update_module_prop_description(NULL);
            log_msg("ERROR", "Exhausted transient update_engine hook attempts");
            break;
        }

        pthread_mutex_lock(&g_ue_lock);
        pid_t pid = g_hooked_ue_pid;
        pthread_mutex_unlock(&g_ue_lock);

        int reload_requested = 0;
        int pfd = (pid > 1) ? (int)syscall(__NR_pidfd_open, pid, 0) : -1;
        if (pfd >= 0) {
            while (g_running) {
                pthread_mutex_lock(&g_ue_lock);
                if (g_ue_reinject_req) {
                    g_ue_reinject_req = 0;
                    reload_requested = 1;
                }
                pthread_mutex_unlock(&g_ue_lock);
                if (reload_requested) break;

                struct pollfd pf;
                pf.fd = pfd;
                pf.events = POLLIN;
                pf.revents = 0;
                int pr = poll(&pf, 1, 250);
                if (pr > 0 && (pf.revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL))) {
                    break;
                }
                if (pr < 0 && errno != EINTR) {
                    break;
                }
            }
            close(pfd);
        } else {
            while (g_running && pid > 1 && kill(pid, 0) == 0) {
                pthread_mutex_lock(&g_ue_lock);
                if (g_ue_reinject_req) {
                    g_ue_reinject_req = 0;
                    reload_requested = 1;
                }
                pthread_mutex_unlock(&g_ue_lock);
                if (reload_requested) break;
                sleep_interruptible_ms(250);
            }
        }

        if (is_shutdown_active()) {
            break;
        }

        if (reload_requested) {
            force_reinject = 1;
            log_msg("INFO", "Reload requested: re-injecting update_engine private mount namespace");
            continue;
        }

        char svc_name[64];
        pthread_mutex_lock(&g_ue_lock);
        g_ue_hook_active = 0;
        snprintf(svc_name, sizeof(svc_name), "%s",
                 g_ue_service_name[0] ? g_ue_service_name : "update_engine");
        pthread_mutex_unlock(&g_ue_lock);

        log_msg("WARN", "update_engine (svc=%s, pid=%d) exited unexpectedly; re-injecting hook",
                svc_name, (int)pid);
        sleep_interruptible_ms(300);
        if (strcmp(svc_name, "update_engine_lazy") != 0) {
            char svc_prop[96];
            snprintf(svc_prop, sizeof(svc_prop), "init.svc.%s", svc_name);
            (void)wait_prop_eq(svc_prop, "running", 5000);
        }
    }
    return NULL;
}
#endif

static int is_valid_ue_service_name(const char *s)
{
    if (!s || !s[0]) return 0;
    return (strcmp(s, "update_engine") == 0 ||
            strcmp(s, "update_engine_resident") == 0 ||
            strcmp(s, "update_engine_lazy") == 0);
}

static int run_daemon(int argc, char **argv)
{
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--force-reinject") == 0) {
#ifdef __ANDROID__
            g_daemon_force_reinject = 1;
#endif
        } else if (strcmp(argv[i], "--ue-service") == 0 && i + 1 < argc) {
            const char *svc = argv[++i];
            if (!is_valid_ue_service_name(svc)) {
                fprintf(stderr, "daemon: invalid --ue-service '%s'\n", svc);
                return 1;
            }
#ifdef __ANDROID__
            snprintf(g_daemon_ue_service_hint, sizeof(g_daemon_ue_service_hint), "%s", svc);
#endif
        } else {
            fprintf(stderr, "daemon: unknown option '%s'\n", argv[i]);
            return 1;
        }
    }

    (void)chdir("/");
    ensure_dirs();
    load_config();
    g_active_slot = detect_active_slot();
    if (g_active_slot < 0) {
        log_msg("ERROR", "cannot detect active boot slot");
        return 1;
    }
    log_msg("INFO", "pabld starting (active_slot=%s, pinned=%zu)",
            slot_suffix(g_active_slot), g_cfg.pinned_count);

    (void)capture_pinned_from_active(0, 1);

    pthread_mutex_lock(&g_ue_lock);
    g_holes_ready = 0;
    g_lun4_dev[0] = '\0';
    pthread_mutex_unlock(&g_ue_lock);
    if (setup_shadow_devices() != 0) {
        log_msg("ERROR", "setup_shadow_devices failed; continuing socket listener for update_engine hook (MIGRATE fail-closed)");
        record_last_error("shadow loop setup failed");
        update_module_prop_description(NULL);
    } else {
        pthread_mutex_lock(&g_ue_lock);
        g_holes_ready = 1;
        pthread_mutex_unlock(&g_ue_lock);
        clear_last_error();
        update_module_prop_description(NULL);
    }

    {
        pthread_condattr_t cattr;
        pthread_condattr_init(&cattr);
        pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC);
        if (pthread_cond_init(&g_ue_cond, &cattr) == 0) {
            g_ue_cond_init = 1;
        }
        pthread_condattr_destroy(&cattr);
    }

    unlink(PABL_SOCK_PATH);
    int sfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (sfd < 0) {
        log_msg("ERROR", "socket failed: %s", strerror(errno));
        return 1;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", PABL_SOCK_PATH);
    if (bind(sfd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(sfd, 16) != 0) {
        log_msg("ERROR", "bind/listen %s failed: %s", PABL_SOCK_PATH, strerror(errno));
        close(sfd);
        return 1;
    }
    chmod(PABL_SOCK_PATH, 0600);
    (void)lsetxattr(PABL_SOCK_PATH, "security.selinux", "u:object_r:device:s0", sizeof("u:object_r:device:s0"), 0);
    {
        int pfd = open(PABL_PID_PATH, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (pfd >= 0) {
            dprintf(pfd, "%d\n", (int)getpid());
            close(pfd);
        }
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_sig;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0; /* no SA_RESTART so SIGTERM interrupts accept4() immediately */
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    g_listen_fd = sfd;
#ifdef __ANDROID__
    {
        pthread_t pth;
        pthread_attr_t pattr;
        pthread_attr_init(&pattr);
        pthread_attr_setdetachstate(&pattr, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&pth, &pattr, powerctl_watch_thread, NULL) != 0) {
            log_msg("WARN", "failed to start sys.powerctl watcher thread");
        }
        pthread_attr_destroy(&pattr);
    }
    {
        pthread_t kth;
        pthread_attr_t kattr;
        pthread_attr_init(&kattr);
        pthread_attr_setdetachstate(&kattr, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&kth, &kattr, kmsg_powerctl_watch_thread, NULL) != 0) {
            log_msg("WARN", "failed to start /dev/kmsg sys.powerctl watcher thread");
        }
        pthread_attr_destroy(&kattr);
    }
    {
        pthread_t uth;
        pthread_attr_t uattr;
        pthread_attr_init(&uattr);
        pthread_attr_setdetachstate(&uattr, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&uth, &uattr, ue_hook_manager_thread, NULL) != 0) {
            log_msg("WARN", "failed to start update_engine transient hook thread");
        }
        pthread_attr_destroy(&uattr);
    }
#endif

    log_msg("INFO", "listening on %s", PABL_SOCK_PATH);

    while (g_running) {
        int cfd = accept4(sfd, NULL, NULL, SOCK_CLOEXEC);
        if (cfd < 0) {
            if (errno == EINTR) {
                if (!g_running) break;
                continue;
            }
            break;
        }
        pthread_t th;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&th, &attr, client_thread, (void *)(intptr_t)cfd) != 0) {
            close(cfd);
        }
        pthread_attr_destroy(&attr);
    }

    g_listen_fd = -1;
    close(sfd);
    unlink(PABL_SOCK_PATH);
    unlink(PABL_PID_PATH);
    pthread_mutex_lock(&g_ue_lock);
    ensure_global_ue_unmounted_locked();
    if (g_ue_cond_init) {
        pthread_cond_destroy(&g_ue_cond);
        g_ue_cond_init = 0;
    }
    pthread_mutex_unlock(&g_ue_lock);
    pthread_mutex_lock(&g_mig_lock);
    detach_stale_loops();
    pthread_mutex_unlock(&g_mig_lock);
    {
        ensure_plugin_paths_init(NULL);
        pabl_plugin_exec_ctx_t sctx;
        build_plugin_exec_ctx(&sctx, PABL_EVT_SHUTDOWN, g_active_slot, 1 - g_active_slot,
                              PABL_SHUTDOWN_BUDGET_MS);
        (void)pabl_event_dispatch_sync(&g_plugin_paths, &sctx, NULL, NULL);
    }
    (void)sync_misc_rtc_anchor(NULL, 0, 1);
    log_kmsg_only("pabld: clean shutdown complete\n");
    return 0;
}

static int cmd_verify_boot(const char *path)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        fprintf(stderr, "open %s failed: %s\n", path, strerror(errno));
        return 1;
    }

    pabl_trailing_boot_meta_t meta;
    uint64_t front_end = 0;
    int has_pk = 0;
    uint8_t pk[32];
    char err[256] = {0};

    if (pabl_inspect_phys_boot_fd(fd, &meta, &front_end, &has_pk, pk, err, sizeof(err)) == 0) {
        char pk_hex[65] = "none";
        if (has_pk) pabl_sha256_hex(pk, pk_hex);
        printf("Physical PABL-FB + TrailingBoot: %s\n", path);
        printf("  front_payload_end : 0x%llx (%llu B)\n",
               (unsigned long long)front_end, (unsigned long long)front_end);
        printf("  pabt_version      : %u\n", meta.version);
        printf("  payload_offset    : 0x%llx\n", (unsigned long long)meta.payload_offset);
        printf("  payload_size      : 0x%llx (%llu B)\n",
               (unsigned long long)meta.payload_size, (unsigned long long)meta.payload_size);
        printf("  flags             : 0x%x%s\n", meta.flags,
               (meta.flags & PABL_TB_FLAG_LOSSLESS_AVB) ? " (LOSSLESS_AVB)" : " (LEGACY_V1)");
        printf("  orig_image_size   : 0x%llx\n", (unsigned long long)meta.orig_image_size);
        printf("  orig_vbmeta_off   : 0x%llx\n", (unsigned long long)meta.orig_vbmeta_offset);
        printf("  orig_part_size    : 0x%llx\n", (unsigned long long)meta.orig_partition_size);
        printf("  oem_pubkey_sha256 : %s\n", pk_hex);

        if (meta.flags & PABL_TB_FLAG_LOSSLESS_AVB) {
            uint8_t rsha[32];
            if (pabl_reconstruct_stock_boot_fd(fd, -1, rsha, err, sizeof(err)) == 0) {
                char rhex[65];
                pabl_sha256_hex(rsha, rhex);
                printf("  lossless_stock_sha: %s (VERIFIED)\n", rhex);
            } else {
                printf("  lossless_recon    : FAILED (%s)\n", err);
            }
        }
        close(fd);
        return 0;
    }

    pabl_boot_avb_info_t info;
    if (pabl_inspect_stock_boot_fd(fd, &info, err, sizeof(err)) == 0) {
        char pk_hex[65] = "none";
        if (info.has_pubkey) pabl_sha256_hex(info.pubkey_sha256, pk_hex);
        printf("Stock Boot Image: %s\n", path);
        printf("  partition_size    : 0x%llx (%llu B)\n",
               (unsigned long long)info.partition_size, (unsigned long long)info.partition_size);
        printf("  header_version    : %u\n", info.header_version);
        printf("  pure_payload_end  : 0x%llx\n", (unsigned long long)info.pure_payload_end);
        printf("  orig_image_size   : 0x%llx\n", (unsigned long long)info.orig_image_size);
        printf("  orig_vbmeta_off   : 0x%llx\n", (unsigned long long)info.orig_vbmeta_offset);
        printf("  vbmeta_size       : 0x%llx\n", (unsigned long long)info.vbmeta_size);
        printf("  oem_pubkey_sha256 : %s\n", pk_hex);
        close(fd);
        return 0;
    }

    close(fd);
    fprintf(stderr, "verify-boot failed on %s: %s\n", path, err);
    return 1;
}

static int check_clean_stock_candidate(int slot, int active_slot, const char *part_base,
                                       const char *src_path, int native_noavb,
                                       char *err, size_t err_sz)
{
    if (!native_noavb && strncmp(src_path, "/dev/block/", 11) == 0) {
        snprintf(err, err_sz,
                 "REFUSED: dumping live %s (%s) creates a DIRTY stock baseline that breaks incremental OTA diffing! "
                 "Supply the unmodified stock image for your current OS build, use 'capture-pinned' + 1 Full OTA "
                 "to self-heal, or pass --stock-is-native-noavb if this build's stock %s natively supports NO_AVB.",
                 part_base, src_path, part_base);
        return -1;
    }

    uint8_t cand_sha[32];
    if (hash_path_sha256(src_path, cand_sha, err, err_sz) != 0) {
        return -1;
    }

    if (!native_noavb && is_abl_or_xbl_part(part_base)) {
        char pinned_path[PATH_MAX];
        snprintf(pinned_path, sizeof(pinned_path), "%s/%s.img", PABL_PINNED_DIR, part_base);
        uint8_t pinned_sha[32];
        if (access(pinned_path, R_OK) == 0 &&
            hash_path_sha256(pinned_path, pinned_sha, NULL, 0) == 0 &&
            memcmp(cand_sha, pinned_sha, 32) == 0) {
            snprintf(err, err_sz,
                     "REFUSED: %s matches pinned NO_AVB %s.img (dirty baseline)! "
                     "Supply unmodified stock %s for your current OS build, or rely on 1 Full OTA to self-heal.",
                     src_path, part_base, part_base);
            return -1;
        }

        if (slot == active_slot) {
            char part_slot[64], live_dev[PATH_MAX];
            snprintf(part_slot, sizeof(part_slot), "%s%s", part_base, slot_suffix(slot));
            uint8_t live_sha[32];
            if (resolve_real_part_dev(part_slot, live_dev, sizeof(live_dev)) == 0 &&
                hash_path_sha256(live_dev, live_sha, NULL, 0) == 0 &&
                memcmp(cand_sha, live_sha, 32) == 0) {
                snprintf(err, err_sz,
                         "REFUSED: %s is byte-identical to live booted %s (%s)! "
                         "Live booted %s is the replaced NO_AVB binary, not clean stock. "
                         "Use 'capture-pinned' + 1 Full OTA to self-heal, or pass --stock-is-native-noavb if confirmed native.",
                         src_path, part_slot, live_dev, part_base);
                return -1;
            }
        }
    }
    return 0;
}

typedef struct {
    char        part_base[32];
    const char *path;
} init_part_arg_t;

static uint64_t get_slot_partition_size_opt(const char *part_base, int slot)
{
    if (!part_base || !part_base[0] || (slot != 0 && slot != 1)) return 0;
    char part_slot[64], dev[PATH_MAX];
    snprintf(part_slot, sizeof(part_slot), "%s%s", part_base, slot_suffix(slot));
    if (resolve_real_part_dev(part_slot, dev, sizeof(dev)) != 0) return 0;
    int fd = open(dev, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    uint64_t sz = 0;
    if (get_fd_byte_size(fd, &sz) != 0) sz = 0;
    close(fd);
    return sz;
}

static int validate_android_boot_img_file(const char *path, uint64_t max_sz,
                                          char *err, size_t err_sz)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        snprintf(err, err_sz, "open %s failed: %s", path, strerror(errno));
        return -1;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        snprintf(err, err_sz, "%s is not a regular file", path);
        return -1;
    }
    if (st.st_size < (off_t)PABL_BOOT_PAGE_SIZE) {
        close(fd);
        snprintf(err, err_sz, "%s is too small (%lld B)", path, (long long)st.st_size);
        return -1;
    }
    if (max_sz > 0 && (uint64_t)st.st_size > max_sz) {
        close(fd);
        snprintf(err, err_sz, "%s (%lld B) exceeds partition size (%llu B)",
                 path, (long long)st.st_size, (unsigned long long)max_sz);
        return -1;
    }
    uint8_t magic[8] = {0};
    ssize_t nr = pread(fd, magic, sizeof(magic), 0);
    close(fd);
    if (nr != 8 || memcmp(magic, "ANDROID!", 8) != 0) {
        snprintf(err, err_sz, "%s lacks ANDROID! boot/recovery header magic", path);
        return -1;
    }
    return 0;
}

static int cmd_init_baseline(int argc, char **argv)
{
    const char *slot_arg = NULL;
    const char *stock_boot = NULL;
    const char *stock_init_boot = NULL;
    const char *pinned_pabl = NULL;
    const char *stock_dir_ovr = NULL;
    const char *pinned_dir_ovr = NULL;
    init_part_arg_t stock_parts[MAX_PINNED_PARTS];
    size_t stock_part_cnt = 0;
    init_part_arg_t pinned_parts[MAX_PINNED_PARTS];
    size_t pinned_part_cnt = 0;
    int native_noavb = 0;
    int no_capture = 0;
    int no_reload = 0;
    char err[512] = {0};

    for (int i = 2; i < argc; i++) {
        const char *add_stock_name = NULL, *add_stock_path = NULL;
        const char *add_pinned_name = NULL, *add_pinned_path = NULL;

        if (strcmp(argv[i], "--slot") == 0 && i + 1 < argc) {
            slot_arg = argv[++i];
        } else if (strcmp(argv[i], "--stock-abl") == 0 && i + 1 < argc) {
            add_stock_name = "abl";
            add_stock_path = argv[++i];
        } else if (strcmp(argv[i], "--stock-xbl") == 0 && i + 1 < argc) {
            add_stock_name = "xbl";
            add_stock_path = argv[++i];
        } else if (strcmp(argv[i], "--stock-recovery") == 0 && i + 1 < argc) {
            add_stock_name = "recovery";
            add_stock_path = argv[++i];
        } else if (strcmp(argv[i], "--stock-part") == 0 && i + 2 < argc) {
            add_stock_name = argv[++i];
            add_stock_path = argv[++i];
        } else if (strcmp(argv[i], "--stock-boot") == 0 && i + 1 < argc) {
            stock_boot = argv[++i];
        } else if (strcmp(argv[i], "--stock-init-boot") == 0 && i + 1 < argc) {
            stock_init_boot = argv[++i];
        } else if (strcmp(argv[i], "--pinned-abl") == 0 && i + 1 < argc) {
            add_pinned_name = "abl";
            add_pinned_path = argv[++i];
        } else if (strcmp(argv[i], "--pinned-xbl") == 0 && i + 1 < argc) {
            add_pinned_name = "xbl";
            add_pinned_path = argv[++i];
        } else if (strcmp(argv[i], "--pinned-recovery") == 0 && i + 1 < argc) {
            add_pinned_name = "recovery";
            add_pinned_path = argv[++i];
        } else if (strcmp(argv[i], "--pinned-part") == 0 && i + 2 < argc) {
            add_pinned_name = argv[++i];
            add_pinned_path = argv[++i];
        } else if (strcmp(argv[i], "--pinned-pabl-fb") == 0 && i + 1 < argc) {
            pinned_pabl = argv[++i];
        } else if (strcmp(argv[i], "--stock-dir") == 0 && i + 1 < argc) {
            stock_dir_ovr = argv[++i];
        } else if (strcmp(argv[i], "--pinned-dir") == 0 && i + 1 < argc) {
            pinned_dir_ovr = argv[++i];
        } else if (strcmp(argv[i], "--stock-is-native-noavb") == 0) {
            native_noavb = 1;
        } else if (strcmp(argv[i], "--no-capture") == 0) {
            no_capture = 1;
        } else if (strcmp(argv[i], "--no-reload") == 0) {
            no_reload = 1;
        } else {
            fprintf(stderr, "unknown argument: %s\n", argv[i]);
            return 1;
        }

        if (add_stock_name) {
            if (!is_valid_pinned_part_name(add_stock_name, err, sizeof(err))) {
                fprintf(stderr, "invalid stock partition name: %s\n", err);
                return 1;
            }
            if (stock_part_cnt >= MAX_PINNED_PARTS) {
                fprintf(stderr, "too many --stock-* arguments (max %d)\n", MAX_PINNED_PARTS);
                return 1;
            }
            snprintf(stock_parts[stock_part_cnt].part_base,
                     sizeof(stock_parts[0].part_base), "%s", add_stock_name);
            stock_parts[stock_part_cnt].path = add_stock_path;
            stock_part_cnt++;
        }
        if (add_pinned_name) {
            if (!is_valid_pinned_part_name(add_pinned_name, err, sizeof(err))) {
                fprintf(stderr, "invalid pinned partition name: %s\n", err);
                return 1;
            }
            if (pinned_part_cnt >= MAX_PINNED_PARTS) {
                fprintf(stderr, "too many --pinned-* arguments (max %d)\n", MAX_PINNED_PARTS);
                return 1;
            }
            snprintf(pinned_parts[pinned_part_cnt].part_base,
                     sizeof(pinned_parts[0].part_base), "%s", add_pinned_name);
            pinned_parts[pinned_part_cnt].path = add_pinned_path;
            pinned_part_cnt++;
        }
    }

    int custom_dirs = (stock_dir_ovr != NULL || pinned_dir_ovr != NULL);
    const char *stock_root = stock_dir_ovr ? stock_dir_ovr : PABL_STOCK_DIR;
    const char *pinned_root = pinned_dir_ovr ? pinned_dir_ovr : PABL_PINNED_DIR;
    if (!custom_dirs) {
        ensure_dirs();
    }
    load_config();

    int active_slot = detect_active_slot();
    int target_slot = -1;
    if (slot_arg) {
        if (strcmp(slot_arg, "a") == 0 || strcmp(slot_arg, "_a") == 0) target_slot = 0;
        else if (strcmp(slot_arg, "b") == 0 || strcmp(slot_arg, "_b") == 0) target_slot = 1;
        else {
            fprintf(stderr, "invalid --slot %s (expected a or b)\n", slot_arg);
            return 1;
        }
    } else {
        target_slot = active_slot;
        if (target_slot < 0) {
            fprintf(stderr, "cannot auto-detect active slot; specify --slot a|b\n");
            return 1;
        }
    }
    const char *sname = slot_name(target_slot);
    {
        char sdir[PATH_MAX];
        snprintf(sdir, sizeof(sdir), "%s/%s", stock_root, sname);
        if (mkdir_p(sdir, 0700) != 0 || mkdir_p(pinned_root, 0700) != 0) {
            fprintf(stderr, "failed creating target directories (%s / %s)\n", sdir, pinned_root);
            return 1;
        }
    }

    if (!no_capture && !custom_dirs && pinned_part_cnt == 0) {
        (void)capture_pinned_from_active(0, 0);
    }

    for (size_t i = 0; i < pinned_part_cnt; i++) {
        uint64_t part_sz = get_slot_partition_size_opt(pinned_parts[i].part_base, target_slot);
        if (strcmp(pinned_parts[i].part_base, "recovery") == 0) {
            if (validate_android_boot_img_file(pinned_parts[i].path, part_sz, err, sizeof(err)) != 0) {
                fprintf(stderr, "pinned-recovery error: %s\n", err);
                return 1;
            }
        } else if (part_sz > 0) {
            struct stat pst;
            if (stat(pinned_parts[i].path, &pst) == 0 && (uint64_t)pst.st_size > part_sz) {
                fprintf(stderr, "pinned-%s error: image size (%lld B) exceeds partition size (%llu B)\n",
                        pinned_parts[i].part_base, (long long)pst.st_size, (unsigned long long)part_sz);
                return 1;
            }
        }
        char dst[PATH_MAX];
        snprintf(dst, sizeof(dst), "%s/%s.img", pinned_root, pinned_parts[i].part_base);
        if (atomic_import_padded_image(pinned_parts[i].path, dst, 0, err, sizeof(err)) != 0) {
            fprintf(stderr, "pinned-%s error: %s\n", pinned_parts[i].part_base, err);
            return 1;
        }
        printf("Imported pinned %s -> %s\n", pinned_parts[i].part_base, dst);
    }
    if (pinned_part_cnt > 0 && !custom_dirs) {
        write_pinned_meta("user_import", -1);
    }
    if (pinned_pabl) {
        char dst[PATH_MAX];
        snprintf(dst, sizeof(dst), "%s/pabl_fb.img", pinned_root);
        if (atomic_import_padded_image(pinned_pabl, dst, 0, err, sizeof(err)) != 0) {
            fprintf(stderr, "pinned-pabl-fb error: %s\n", err);
            return 1;
        }
        printf("Imported pinned pabl_fb -> %s\n", dst);
    }

    int imported_stock = 0;
    int imported_core = 0;
    for (size_t i = 0; i < stock_part_cnt; i++) {
        const char *pbase = stock_parts[i].part_base;
        if (check_clean_stock_candidate(target_slot, active_slot, pbase,
                                        stock_parts[i].path, native_noavb, err, sizeof(err)) != 0) {
            fprintf(stderr, "stock-%s error: %s\n", pbase, err);
            return 1;
        }
        uint64_t part_sz = get_slot_partition_size_opt(pbase, target_slot);
        if (strcmp(pbase, "recovery") == 0) {
            if (validate_android_boot_img_file(stock_parts[i].path, part_sz, err, sizeof(err)) != 0) {
                fprintf(stderr, "stock-recovery error: %s\n", err);
                return 1;
            }
        }
        char dst[PATH_MAX];
        snprintf(dst, sizeof(dst), "%s/%s/%s.img", stock_root, sname, pbase);
        if (atomic_import_padded_image(stock_parts[i].path, dst, part_sz, err, sizeof(err)) != 0) {
            fprintf(stderr, "stock-%s error: %s\n", pbase, err);
            return 1;
        }
        printf("Imported CLEAN stock %s -> %s%s\n",
               pbase, dst, (part_sz > 0) ? " (partition-sized)" : "");
        imported_stock = 1;
        if (is_abl_or_xbl_part(pbase)) {
            imported_core = 1;
        }
    }
    if (stock_init_boot) {
        if (!native_noavb && strncmp(stock_init_boot, "/dev/block/", 11) == 0) {
            fprintf(stderr, "stock-init-boot error: REFUSED dumping live %s (dirty init_boot breaks OTA diff)\n",
                    stock_init_boot);
            return 1;
        }
        uint64_t part_sz = get_slot_partition_size_opt("init_boot", target_slot);
        if (validate_android_boot_img_file(stock_init_boot, part_sz, err, sizeof(err)) != 0) {
            fprintf(stderr, "stock-init-boot error: %s\n", err);
            return 1;
        }
        char dst[PATH_MAX];
        snprintf(dst, sizeof(dst), "%s/%s/init_boot.img", stock_root, sname);
        if (atomic_import_padded_image(stock_init_boot, dst, part_sz, err, sizeof(err)) != 0) {
            fprintf(stderr, "stock-init-boot error: %s\n", err);
            return 1;
        }
        printf("Imported CLEAN stock init_boot -> %s%s\n",
               dst, (part_sz > 0) ? " (partition-sized)" : "");
        imported_stock = 1;
    }
    if (stock_boot) {
        char dst[PATH_MAX];
        snprintf(dst, sizeof(dst), "%s/%s/boot.img", stock_root, sname);
        if (atomic_import_padded_image(stock_boot, dst, 0, err, sizeof(err)) != 0) {
            fprintf(stderr, "stock-boot error: %s\n", err);
            return 1;
        }
        printf("Imported stock boot -> %s\n", dst);
        imported_stock = 1;
    }

    if (imported_core && !custom_dirs) {
        char clean_reason[128] = {0};
        char fp[256] = {0};
        get_build_fingerprint(fp, sizeof(fp));
        write_baseline_meta(target_slot, "CLEAN",
                            native_noavb ? "native_noavb_confirmed" : "user_clean_import", fp);
        if (is_stock_baseline_clean(target_slot, clean_reason, sizeof(clean_reason))) {
            printf("Baseline status (%s): %s\n", sname, clean_reason);
        }
        clear_last_error();
    }
    if (!no_reload && !custom_dirs && (imported_stock || pinned_part_cnt > 0)) {
        (void)send_daemon_reload(NULL, 0);
    }
    if (!custom_dirs) {
        update_module_prop_description(NULL);
    }
    return 0;
}

static int cmd_status(void);

static void read_android_prop_or_fallback(const char *prop_name, char *out, size_t out_sz)
{
    if (!out || out_sz == 0) return;
    out[0] = '\0';
#ifdef __ANDROID__
    (void)__system_property_get(prop_name, out);
#else
    char cmd[160];
    snprintf(cmd, sizeof(cmd), "getprop %s 2>/dev/null", prop_name);
    FILE *fp = popen(cmd, "r");
    if (fp) {
        char buf[256] = {0};
        if (fgets(buf, sizeof(buf), fp)) {
            char *t = trim_ws(buf);
            if (*t) snprintf(out, out_sz, "%s", t);
        }
        pclose(fp);
    }
#endif
}

static int parse_proc_kv_token(const char *buf, const char *key_bc, const char *key_cmd,
                               char *out, size_t out_sz)
{
    const char *p = strstr(buf, key_bc);
    if (p) {
        p += strlen(key_bc);
        while (*p && (*p == ' ' || *p == '=' || *p == '"')) p++;
        size_t i = 0;
        while (*p && *p != '"' && *p != '\n' && *p != '\r' && i + 1 < out_sz) {
            out[i++] = *p++;
        }
        out[i] = '\0';
        if (i > 0) return 0;
    }
    p = strstr(buf, key_cmd);
    if (p) {
        p += strlen(key_cmd);
        size_t i = 0;
        while (*p && !isspace((unsigned char)*p) && i + 1 < out_sz) {
            out[i++] = *p++;
        }
        out[i] = '\0';
        if (i > 0) return 0;
    }
    return -1;
}

static void detect_running_pabl_version(uint32_t *out_code, char *out_name, size_t name_sz)
{
    uint32_t code = 0;
    char code_buf[64] = {0};
    char name_buf[64] = {0};

    read_android_prop_or_fallback("ro.boot.pabl_fb.ver_code", code_buf, sizeof(code_buf));
    read_android_prop_or_fallback("ro.boot.pabl_fb.ver_name", name_buf, sizeof(name_buf));

    if (!code_buf[0] || !name_buf[0]) {
        const char *proc_paths[] = { "/proc/bootconfig", "/proc/cmdline" };
        for (size_t i = 0; i < 2; i++) {
            int fd = open(proc_paths[i], O_RDONLY | O_CLOEXEC);
            if (fd < 0) continue;
            char buf[8192];
            ssize_t n = read(fd, buf, sizeof(buf) - 1);
            close(fd);
            if (n <= 0) continue;
            buf[n] = '\0';
            if (!code_buf[0]) {
                (void)parse_proc_kv_token(buf, "androidboot.pabl_fb.ver_code",
                                          "androidboot.pabl_fb.ver_code=",
                                          code_buf, sizeof(code_buf));
            }
            if (!name_buf[0]) {
                (void)parse_proc_kv_token(buf, "androidboot.pabl_fb.ver_name",
                                          "androidboot.pabl_fb.ver_name=",
                                          name_buf, sizeof(name_buf));
            }
        }
    }

    if (code_buf[0]) {
        char *endp = NULL;
        unsigned long v = strtoul(code_buf, &endp, 10);
        if (endp != code_buf) {
            code = (uint32_t)v;
        }
    }
    if (out_code) *out_code = code;
    if (out_name && name_sz > 0) {
        snprintf(out_name, name_sz, "%s", name_buf[0] ? name_buf : "unknown");
    }
}

static void read_module_prop_meta(char *out_ver, size_t ver_sz,
                                  uint32_t *out_ver_code,
                                  char *out_update_json, size_t uj_sz)
{
    if (out_ver && ver_sz > 0) snprintf(out_ver, ver_sz, "unknown");
    if (out_ver_code) *out_ver_code = 0;
    if (out_update_json && uj_sz > 0) out_update_json[0] = '\0';

    const char *prop_path = getenv("PABL_MODULE_PROP");
    if (!prop_path || !prop_path[0]) {
        prop_path = PABL_DEFAULT_MODULE_PROP;
    }
    FILE *fp = fopen(prop_path, "r");
    if (!fp) return;

    char line[1024];
    while (fgets(line, sizeof(line), fp)) {
        char *s = trim_ws(line);
        char *eq = strchr(s, '=');
        if (!eq) continue;
        *eq = '\0';
        char *k = trim_ws(s);
        char *v = trim_ws(eq + 1);
        if (strcmp(k, "version") == 0 && out_ver && ver_sz > 0) {
            snprintf(out_ver, ver_sz, "%s", v);
        } else if (strcmp(k, "versionCode") == 0 && out_ver_code) {
            *out_ver_code = (uint32_t)strtoul(v, NULL, 10);
        } else if (strcmp(k, "updateJson") == 0 && out_update_json && uj_sz > 0) {
            snprintf(out_update_json, uj_sz, "%s", v);
        }
    }
    fclose(fp);
}

static int resolve_misc_target(const char *override_path, char *out_path, size_t out_sz)
{
    if (override_path && override_path[0]) {
        snprintf(out_path, out_sz, "%s", override_path);
        return 0;
    }
    return resolve_real_part_dev("misc", out_path, out_sz);
}

static int read_misc_update_hint_path(const char *misc_override, pabl_update_hint_t *out_hint,
                                      int *out_state, char *err, size_t err_sz)
{
    char path[PATH_MAX];
    if (resolve_misc_target(misc_override, path, sizeof(path)) != 0) {
        if (err && err_sz) snprintf(err, err_sz, "cannot resolve misc partition");
        return -1;
    }
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        if (err && err_sz) snprintf(err, err_sz, "open %s failed: %s", path, strerror(errno));
        return -1;
    }
    uint64_t sz = 0;
    if (get_fd_byte_size(fd, &sz) != 0 || sz < PABL_UPD_MISC_OFFSET + PABL_UPD_MISC_BLOCK_SIZE) {
        close(fd);
        if (err && err_sz) snprintf(err, err_sz, "%s too small for misc+0x2000", path);
        return -1;
    }
    int rc = pabl_read_update_hint_fd(fd, out_hint, out_state, err, err_sz);
    close(fd);
    return rc;
}

static int write_misc_update_hint_path(const char *misc_override, const pabl_update_hint_t *hint,
                                       char *err, size_t err_sz)
{
    char path[PATH_MAX];
    if (resolve_misc_target(misc_override, path, sizeof(path)) != 0) {
        if (err && err_sz) snprintf(err, err_sz, "cannot resolve misc partition");
        return -1;
    }
    struct stat st;
    int is_blk = (stat(path, &st) == 0 && S_ISBLK(st.st_mode));
    int had_fro = 0, old_fro = 0, old_blkro = 0;
    if (is_blk) {
        prepare_block_rw(path, &had_fro, &old_fro, &old_blkro);
    }
    int fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        if (is_blk) restore_block_ro(path, had_fro, old_fro, old_blkro);
        if (err && err_sz) snprintf(err, err_sz, "open %s R/W failed: %s", path, strerror(errno));
        return -1;
    }
    uint64_t sz = 0;
    if (get_fd_byte_size(fd, &sz) != 0 || sz < PABL_UPD_MISC_OFFSET + PABL_UPD_MISC_BLOCK_SIZE) {
        close(fd);
        if (is_blk) restore_block_ro(path, had_fro, old_fro, old_blkro);
        if (err && err_sz) snprintf(err, err_sz, "%s too small for misc+0x2000", path);
        return -1;
    }
    int rc = pabl_write_update_hint_fd(fd, hint, err, err_sz);
    close(fd);
    if (is_blk) {
        restore_block_ro(path, had_fro, old_fro, old_blkro);
    }
    return rc;
}

static int clear_misc_update_hint_path(const char *misc_override, char *err, size_t err_sz)
{
    char path[PATH_MAX];
    if (resolve_misc_target(misc_override, path, sizeof(path)) != 0) {
        if (err && err_sz) snprintf(err, err_sz, "cannot resolve misc partition");
        return -1;
    }
    struct stat st;
    int is_blk = (stat(path, &st) == 0 && S_ISBLK(st.st_mode));
    int had_fro = 0, old_fro = 0, old_blkro = 0;
    if (is_blk) {
        prepare_block_rw(path, &had_fro, &old_fro, &old_blkro);
    }
    int fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        if (is_blk) restore_block_ro(path, had_fro, old_fro, old_blkro);
        if (err && err_sz) snprintf(err, err_sz, "open %s R/W failed: %s", path, strerror(errno));
        return -1;
    }
    uint64_t sz = 0;
    if (get_fd_byte_size(fd, &sz) != 0 || sz < PABL_UPD_MISC_OFFSET + PABL_UPD_MISC_BLOCK_SIZE) {
        close(fd);
        if (is_blk) restore_block_ro(path, had_fro, old_fro, old_blkro);
        if (err && err_sz) snprintf(err, err_sz, "%s too small for misc+0x2000", path);
        return -1;
    }
    int rc = pabl_clear_update_hint_fd(fd, err, err_sz);
    close(fd);
    if (is_blk) {
        restore_block_ro(path, had_fro, old_fro, old_blkro);
    }
    return rc;
}

static int read_misc_cfg_path(const char *misc_override, pabl_misc_cfg_t *out_cfg,
                              int *out_state, char *err, size_t err_sz)
{
    char path[PATH_MAX];
    if (resolve_misc_target(misc_override, path, sizeof(path)) != 0) {
        if (err && err_sz) snprintf(err, err_sz, "cannot resolve misc partition");
        return -1;
    }
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        if (err && err_sz) snprintf(err, err_sz, "open %s failed: %s", path, strerror(errno));
        return -1;
    }
    uint64_t sz = 0;
    if (get_fd_byte_size(fd, &sz) != 0 || sz < PABL_CFG_MISC_OFFSET + PABL_CFG_MISC_BLOCK_SIZE) {
        close(fd);
        if (err && err_sz) snprintf(err, err_sz, "%s too small for misc+0x1000", path);
        return -1;
    }
    int rc = pabl_read_misc_cfg_fd(fd, out_cfg, out_state, err, err_sz);
    close(fd);
    return rc;
}

static int arm_misc_oneshot_pabl_path(const char *misc_override, pabl_misc_cfg_t *out_cfg,
                                      char *err, size_t err_sz)
{
    char path[PATH_MAX];
    if (resolve_misc_target(misc_override, path, sizeof(path)) != 0) {
        if (err && err_sz) snprintf(err, err_sz, "cannot resolve misc partition");
        return -1;
    }
    struct stat st;
    int is_blk = (stat(path, &st) == 0 && S_ISBLK(st.st_mode));
    int had_fro = 0, old_fro = 0, old_blkro = 0;
    if (is_blk) {
        prepare_block_rw(path, &had_fro, &old_fro, &old_blkro);
    }
    int fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        if (is_blk) restore_block_ro(path, had_fro, old_fro, old_blkro);
        if (err && err_sz) snprintf(err, err_sz, "open %s R/W failed: %s", path, strerror(errno));
        return -1;
    }
    uint64_t sz = 0;
    if (get_fd_byte_size(fd, &sz) != 0 || sz < PABL_CFG_MISC_OFFSET + PABL_CFG_MISC_BLOCK_SIZE) {
        close(fd);
        if (is_blk) restore_block_ro(path, had_fro, old_fro, old_blkro);
        if (err && err_sz) snprintf(err, err_sz, "%s too small for misc+0x1000", path);
        return -1;
    }
    int rc = pabl_arm_oneshot_pabl_fd(fd, out_cfg, err, err_sz);
    close(fd);
    if (is_blk) {
        restore_block_ro(path, had_fro, old_fro, old_blkro);
    }
    return rc;
}

static int read_hw_rtc_raw_sec(uint32_t *out_sec)
{
    if (!out_sec) return -1;
    *out_sec = 0U;

    int sfd = open("/sys/class/rtc/rtc0/since_epoch", O_RDONLY | O_CLOEXEC);
    if (sfd >= 0) {
        char buf[64];
        ssize_t n = read(sfd, buf, sizeof(buf) - 1);
        close(sfd);
        if (n > 0) {
            buf[n] = '\0';
            char *endp = NULL;
            errno = 0;
            unsigned long long v = strtoull(buf, &endp, 10);
            if (errno == 0 && endp != buf && v > 0ULL && v <= (unsigned long long)UINT32_MAX) {
                *out_sec = (uint32_t)v;
                return 0;
            }
        }
    }

    int rfd = open("/dev/rtc0", O_RDONLY | O_CLOEXEC);
    if (rfd >= 0) {
        struct rtc_time rtm;
        memset(&rtm, 0, sizeof(rtm));
        int rc = ioctl(rfd, RTC_RD_TIME, &rtm);
        close(rfd);
        if (rc == 0) {
            struct tm tmv;
            memset(&tmv, 0, sizeof(tmv));
            tmv.tm_sec = rtm.tm_sec;
            tmv.tm_min = rtm.tm_min;
            tmv.tm_hour = rtm.tm_hour;
            tmv.tm_mday = rtm.tm_mday;
            tmv.tm_mon = rtm.tm_mon;
            tmv.tm_year = rtm.tm_year;
            tmv.tm_isdst = 0;
            time_t raw_t = timegm(&tmv);
            if (raw_t > 0 && (int64_t)raw_t <= (int64_t)UINT32_MAX) {
                *out_sec = (uint32_t)raw_t;
                return 0;
            }
        }
    }

    return -1;
}

static int read_current_local_time_info(int64_t *out_utc_sec, int32_t *out_tz_offset_sec)
{
    if (!out_utc_sec || !out_tz_offset_sec) return -1;
    tzset();
    time_t now = time(NULL);
    if ((int64_t)now < PABL_RTC_MIN_UTC_SEC) {
        return -1;
    }
    struct tm ltm;
    memset(&ltm, 0, sizeof(ltm));
    if (!localtime_r(&now, &ltm)) {
        return -1;
    }
    long gmtoff = ltm.tm_gmtoff;
    if (gmtoff < PABL_RTC_MIN_TZ_OFFSET_SEC || gmtoff > PABL_RTC_MAX_TZ_OFFSET_SEC) {
        return -1;
    }
    *out_utc_sec = (int64_t)now;
    *out_tz_offset_sec = (int32_t)gmtoff;
    return 0;
}

static int read_misc_rtc_anchor_path(const char *misc_override, pabl_rtc_anchor_t *out_anchor,
                                     int *out_state, char *err, size_t err_sz)
{
    char path[PATH_MAX];
    if (resolve_misc_target(misc_override, path, sizeof(path)) != 0) {
        if (err && err_sz) snprintf(err, err_sz, "cannot resolve misc partition");
        return -1;
    }
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        if (err && err_sz) snprintf(err, err_sz, "open %s failed: %s", path, strerror(errno));
        return -1;
    }
    uint64_t sz = 0;
    if (get_fd_byte_size(fd, &sz) != 0 || sz < PABL_UPD_MISC_OFFSET + PABL_UPD_MISC_BLOCK_SIZE) {
        close(fd);
        if (err && err_sz) snprintf(err, err_sz, "%s too small for misc+0x2100", path);
        return -1;
    }
    int rc = pabl_read_rtc_anchor_fd(fd, out_anchor, out_state, err, err_sz);
    close(fd);
    return rc;
}

static int write_misc_rtc_anchor_path(const char *misc_override, const pabl_rtc_anchor_t *anchor,
                                      char *err, size_t err_sz)
{
    char path[PATH_MAX];
    if (resolve_misc_target(misc_override, path, sizeof(path)) != 0) {
        if (err && err_sz) snprintf(err, err_sz, "cannot resolve misc partition");
        return -1;
    }
    struct stat st;
    int is_blk = (stat(path, &st) == 0 && S_ISBLK(st.st_mode));
    int had_fro = 0, old_fro = 0, old_blkro = 0;
    if (is_blk) {
        prepare_block_rw(path, &had_fro, &old_fro, &old_blkro);
    }
    int fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        if (is_blk) restore_block_ro(path, had_fro, old_fro, old_blkro);
        if (err && err_sz) snprintf(err, err_sz, "open %s R/W failed: %s", path, strerror(errno));
        return -1;
    }
    uint64_t sz = 0;
    if (get_fd_byte_size(fd, &sz) != 0 || sz < PABL_UPD_MISC_OFFSET + PABL_UPD_MISC_BLOCK_SIZE) {
        close(fd);
        if (is_blk) restore_block_ro(path, had_fro, old_fro, old_blkro);
        if (err && err_sz) snprintf(err, err_sz, "%s too small for misc+0x2100", path);
        return -1;
    }
    int rc = pabl_write_rtc_anchor_fd(fd, anchor, err, err_sz);
    close(fd);
    if (is_blk) {
        restore_block_ro(path, had_fro, old_fro, old_blkro);
    }
    return rc;
}

static int sync_misc_rtc_anchor(const char *misc_override, int force_write, int quiet_kmsg)
{
    uint32_t cur_rtc = 0U;
    int64_t cur_utc = 0;
    int32_t cur_tz = 0;

    if (read_hw_rtc_raw_sec(&cur_rtc) != 0) {
        if (quiet_kmsg) {
            log_kmsg_only("pabld: sync_misc_rtc_anchor skipped (hw rtc unavailable/zero)\n");
        } else {
            log_msg("WARN", "sync-rtc-anchor skipped: hardware RTC unavailable or zeroed");
        }
        return -1;
    }
    if (read_current_local_time_info(&cur_utc, &cur_tz) != 0) {
        if (quiet_kmsg) {
            log_kmsg_only("pabld: sync_misc_rtc_anchor skipped (system clock unsynced)\n");
        } else {
            log_msg("WARN", "sync-rtc-anchor skipped: system clock not synchronized");
        }
        return -1;
    }

    pabl_rtc_anchor_t prev;
    memset(&prev, 0, sizeof(prev));
    int prev_state = PABL_RTC_STATE_EMPTY;
    char err[256] = {0};
    if (!force_write &&
        read_misc_rtc_anchor_path(misc_override, &prev, &prev_state, err, sizeof(err)) == 0 &&
        prev_state == PABL_RTC_STATE_VALID &&
        cur_rtc >= prev.anchor_rtc_raw &&
        prev.tz_offset_sec == cur_tz) {
        int64_t predicted_utc = prev.anchor_utc_sec + (int64_t)(cur_rtc - prev.anchor_rtc_raw);
        if (llabs(predicted_utc - cur_utc) <= 60LL) {
            return 0;
        }
    }

    pabl_rtc_anchor_t next;
    memset(&next, 0, sizeof(next));
    next.flags = PABL_RTC_FLAG_VALID;
    next.anchor_rtc_raw = cur_rtc;
    next.tz_offset_sec = cur_tz;
    next.anchor_utc_sec = cur_utc;
    if (write_misc_rtc_anchor_path(misc_override, &next, err, sizeof(err)) != 0) {
        if (quiet_kmsg) {
            log_kmsg_only("pabld: sync_misc_rtc_anchor write failed: %s\n", err);
        } else {
            log_msg("ERROR", "sync-rtc-anchor write failed: %s", err);
        }
        return -1;
    }

    if (quiet_kmsg) {
        log_kmsg_only("pabld: synced misc+0x2100 RTC anchor (rtc=%u, utc=%lld, tz=%d)\n",
                      cur_rtc, (long long)cur_utc, cur_tz);
    } else {
        log_msg("INFO", "Synced misc+0x2100 RTC anchor (rtc=%u, utc=%lld, tz=%d)",
                cur_rtc, (long long)cur_utc, cur_tz);
    }
    return 0;
}

static void print_json_escaped(const char *s)
{
    putchar('"');
    if (s) {
        for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
            if (*p == '"' || *p == '\\') {
                putchar('\\');
                putchar((int)*p);
            } else if (*p == '\n') {
                fputs("\\n", stdout);
            } else if (*p == '\r') {
                fputs("\\r", stdout);
            } else if (*p == '\t') {
                fputs("\\t", stdout);
            } else if (*p < 0x20) {
                printf("\\u%04x", *p);
            } else {
                putchar((int)*p);
            }
        }
    }
    putchar('"');
}

static int parse_hex_sha256(const char *hex, uint8_t out[32])
{
    if (!hex || strlen(hex) != 64U) return -1;
    for (size_t i = 0; i < 32U; i++) {
        unsigned int b = 0;
        char c0 = hex[i * 2U];
        char c1 = hex[i * 2U + 1U];
        if (!isxdigit((unsigned char)c0) || !isxdigit((unsigned char)c1)) return -1;
        char pair[3] = { c0, c1, '\0' };
        if (sscanf(pair, "%02x", &b) != 1) return -1;
        out[i] = (uint8_t)b;
    }
    return 0;
}

static int probe_slot_has_pabl(const char *override_path, const char *slot_sfx,
                               int *out_has_trailing, uint64_t *out_trailing_sz)
{
    if (out_has_trailing) *out_has_trailing = 0;
    if (out_trailing_sz) *out_trailing_sz = 0;

    char path[PATH_MAX];
    if (override_path && override_path[0]) {
        snprintf(path, sizeof(path), "%s", override_path);
    } else {
        char part_name[32];
        snprintf(part_name, sizeof(part_name), "boot%s", slot_sfx);
        if (resolve_real_part_dev(part_name, path, sizeof(path)) != 0) {
            return 0;
        }
    }
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;

    uint64_t front_end = 0;
    int had_trailing = 0;
    pabl_trailing_boot_meta_t meta;
    char err[128];
    int ok = (pabl_slot_hosts_pabl_fb_fd(fd, &front_end, &had_trailing, &meta, err, sizeof(err)) == 0);
    close(fd);

    if (ok) {
        if (out_has_trailing) *out_has_trailing = had_trailing;
        if (out_trailing_sz && had_trailing) *out_trailing_sz = meta.payload_size;
    }
    return ok;
}

static int read_pinned_pabl_hex(char out_hex[65])
{
    out_hex[0] = '\0';
    char ppath[PATH_MAX];
    snprintf(ppath, sizeof(ppath), "%s/pabl_fb.img", PABL_PINNED_DIR);
    if (access(ppath, R_OK) != 0) return -1;
    uint8_t sha[32];
    char err[128];
    if (read_cached_sha256_fast(ppath, sha, err, sizeof(err)) != 0) {
        return -1;
    }
    pabl_sha256_hex(sha, out_hex);
    return 0;
}

static int update_pinned_pabl_fb(const char *pinned_dir, const uint8_t *buf, size_t len,
                                 uint8_t out_sha[32], char *err, size_t err_sz)
{
    if (!pinned_dir || !pinned_dir[0]) pinned_dir = PABL_PINNED_DIR;
    if (mkdir_p(pinned_dir, 0700) != 0) {
        snprintf(err, err_sz, "mkdir %s failed: %s", pinned_dir, strerror(errno));
        return -1;
    }

    char dst[PATH_MAX], tmp[PATH_MAX];
    snprintf(dst, sizeof(dst), "%s/pabl_fb.img", pinned_dir);
    snprintf(tmp, sizeof(tmp), "%s/pabl_fb.img.tmp", pinned_dir);

    int dfd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (dfd < 0) {
        snprintf(err, err_sz, "create %s failed: %s", tmp, strerror(errno));
        return -1;
    }
    size_t done = 0;
    while (done < len) {
        ssize_t n = write(dfd, buf + done, len - done);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            close(dfd);
            unlink(tmp);
            snprintf(err, err_sz, "write %s failed: %s", tmp, strerror(errno));
            return -1;
        }
        done += (size_t)n;
    }
    if (fsync(dfd) != 0) {
        close(dfd);
        unlink(tmp);
        snprintf(err, err_sz, "fsync %s failed: %s", tmp, strerror(errno));
        return -1;
    }
    close(dfd);

    uint8_t sha[32];
    int vfd = open(tmp, O_RDONLY | O_CLOEXEC);
    if (vfd < 0 || pabl_sha256_fd(vfd, 0, (uint64_t)len, sha) != 0) {
        if (vfd >= 0) close(vfd);
        unlink(tmp);
        snprintf(err, err_sz, "hash %s failed", tmp);
        return -1;
    }
    close(vfd);

    if (rename(tmp, dst) != 0) {
        unlink(tmp);
        snprintf(err, err_sz, "rename %s -> %s failed: %s", tmp, dst, strerror(errno));
        return -1;
    }
    if (write_sha256_sidecar(dst, sha) != 0) {
        snprintf(err, err_sz, "write %s.sha256 failed", dst);
        return -1;
    }
    if (out_sha) memcpy(out_sha, sha, 32);
    return 0;
}

static int b64_val(unsigned char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static int decode_b64_to_buf(const char *in, uint8_t *out, size_t out_cap, size_t *out_len)
{
    uint32_t acc = 0;
    int bits = 0;
    int pad = 0;
    size_t n = 0;

    for (const unsigned char *p = (const unsigned char *)in; *p; p++) {
        if (isspace(*p)) continue;
        if (*p == '=') {
            pad++;
            continue;
        }
        if (pad > 0) return -1;
        int v = b64_val(*p);
        if (v < 0) return -1;
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (n >= out_cap) return -1;
            out[n++] = (uint8_t)((acc >> bits) & 0xFFU);
        }
    }
    if (pad > 2) return -1;
    *out_len = n;
    return 0;
}

static int read_stdin_capped(char **out_buf, size_t *out_len, size_t max_bytes)
{
    if (!out_buf || !out_len) return -1;
    *out_buf = NULL;
    *out_len = 0;

    size_t cap = 65536U;
    size_t len = 0;
    char *buf = (char *)malloc(cap);
    if (!buf) return -1;

    for (;;) {
        if (len + 1U >= cap) {
            if (len >= max_bytes) {
                free(buf);
                errno = EFBIG;
                return -1;
            }
            size_t next_cap = cap * 2U;
            if (next_cap > max_bytes + 2U) next_cap = max_bytes + 2U;
            char *nb = (char *)realloc(buf, next_cap);
            if (!nb) {
                free(buf);
                return -1;
            }
            buf = nb;
            cap = next_cap;
        }
        size_t avail = cap - 1U - len;
        if (avail > (max_bytes + 1U - len)) {
            avail = max_bytes + 1U - len;
        }
        ssize_t n = read(STDIN_FILENO, buf + len, avail);
        if (n < 0) {
            if (errno == EINTR) continue;
            free(buf);
            return -1;
        }
        if (n == 0) break;
        len += (size_t)n;
        if (len > max_bytes) {
            free(buf);
            errno = EFBIG;
            return -1;
        }
    }
    buf[len] = '\0';
    *out_buf = buf;
    *out_len = len;
    return 0;
}

static int cmd_stage_b64(int argc, char **argv)
{
    int stage_target = 0; /* 0=pabl, 1=import, 2=plugin */
    const char *work_dir_ovr = NULL;
    int action = 0; /* 1=begin, 2=append, 3=commit, 4=abort */
    int use_stdin = 0;
    const char *b64_arg = NULL;

    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--target") == 0 && i + 1 < argc) {
            const char *tgt = argv[++i];
            if (strcmp(tgt, "pabl") == 0) {
                stage_target = 0;
            } else if (strcmp(tgt, "import") == 0) {
                stage_target = 1;
            } else if (strcmp(tgt, "plugin") == 0) {
                stage_target = 2;
            } else {
                fprintf(stderr, "stage-b64: invalid --target %s (expected pabl|import|plugin)\n", tgt);
                return 1;
            }
        } else if (strcmp(argv[i], "--work-dir") == 0 && i + 1 < argc) {
            work_dir_ovr = argv[++i];
        } else if (strcmp(argv[i], "--begin") == 0 && i + 1 < argc && action == 0) {
            action = 1;
            b64_arg = argv[++i];
        } else if (strcmp(argv[i], "--append") == 0 && i + 1 < argc && action == 0) {
            action = 2;
            b64_arg = argv[++i];
        } else if (strcmp(argv[i], "--begin-stdin") == 0 && action == 0) {
            action = 1;
            use_stdin = 1;
        } else if (strcmp(argv[i], "--append-stdin") == 0 && action == 0) {
            action = 2;
            use_stdin = 1;
        } else if (strcmp(argv[i], "--commit") == 0 && action == 0) {
            action = 3;
        } else if (strcmp(argv[i], "--abort") == 0 && action == 0) {
            action = 4;
        } else {
            fprintf(stderr,
                    "Usage: %s stage-b64 [--target pabl|import|plugin] [--work-dir <dir>] "
                    "<--begin b64|--append b64|--begin-stdin|--append-stdin|--commit|--abort>\n",
                    argv[0]);
            return 1;
        }
    }

    if (action == 0) {
        fprintf(stderr,
                "Usage: %s stage-b64 [--target pabl|import|plugin] [--work-dir <dir>] "
                "<--begin b64|--append b64|--begin-stdin|--append-stdin|--commit|--abort>\n",
                argv[0]);
        return 1;
    }

    if (work_dir_ovr) {
        if (mkdir_p(work_dir_ovr, 0700) != 0) {
            fprintf(stderr, "stage-b64: mkdir %s failed: %s\n", work_dir_ovr, strerror(errno));
            return 1;
        }
    } else {
        ensure_dirs();
    }

    const char *base_dir = work_dir_ovr ? work_dir_ovr : PABL_WORK_DIR;
    const char *img_name = (stage_target == 2) ? "plugin_stage.zip"
                                               : (stage_target == 1 ? "import_stage.img" : "pabl_stage.img");
    const char *tmp_name = (stage_target == 2) ? "plugin_stage.zip.tmp"
                                               : (stage_target == 1 ? "import_stage.img.tmp" : "pabl_stage.img.tmp");
    uint64_t max_stage_sz = (stage_target == 2) ? PABL_PLUGIN_ZIP_MAX_SIZE
                                                : (stage_target == 1 ? PABL_IMPORT_MAX_SIZE : PABL_BOOT_META_OFFSET);

    char tmp_path[PATH_MAX], img_path[PATH_MAX];
    snprintf(tmp_path, sizeof(tmp_path), "%s/%s", base_dir, tmp_name);
    snprintf(img_path, sizeof(img_path), "%s/%s", base_dir, img_name);

    if (action == 4) {
        unlink(tmp_path);
        unlink(img_path);
        printf("OK aborted\n");
        return 0;
    }

    if (action == 3) {
        int fd = open(tmp_path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            fprintf(stderr, "stage-b64 commit: open failed: %s\n", strerror(errno));
            return 1;
        }
        uint64_t sz = 0;
        uint8_t sha[32];
        if (get_fd_byte_size(fd, &sz) != 0 || sz == 0 || sz > max_stage_sz ||
            pabl_sha256_fd(fd, 0, sz, sha) != 0) {
            close(fd);
            fprintf(stderr, "stage-b64 commit: invalid staged file\n");
            return 1;
        }
        (void)fsync(fd);
        close(fd);
        if (rename(tmp_path, img_path) != 0) {
            fprintf(stderr, "stage-b64 commit: rename failed: %s\n", strerror(errno));
            return 1;
        }
        char hex[65];
        pabl_sha256_hex(sha, hex);
        printf("OK size=%llu sha256=%s\n", (unsigned long long)sz, hex);
        return 0;
    }

    int is_begin = (action == 1);
    char *stdin_buf = NULL;
    size_t in_len = 0;
    if (use_stdin) {
        static const size_t MAX_STDIN_B64 = 4U * 1024U * 1024U;
        if (read_stdin_capped(&stdin_buf, &in_len, MAX_STDIN_B64) != 0) {
            fprintf(stderr, "stage-b64: failed reading stdin (limit 4 MiB): %s\n", strerror(errno));
            return 1;
        }
        b64_arg = stdin_buf;
    } else {
        in_len = strlen(b64_arg);
    }

    size_t max_dec = (in_len / 4U + 1U) * 3U + 4U;
    uint8_t *dec = malloc(max_dec);
    if (!dec) {
        free(stdin_buf);
        fprintf(stderr, "stage-b64: oom\n");
        return 1;
    }
    size_t dec_len = 0;
    if (decode_b64_to_buf(b64_arg, dec, max_dec, &dec_len) != 0) {
        free(dec);
        free(stdin_buf);
        fprintf(stderr, "stage-b64: invalid base64 payload\n");
        return 1;
    }
    free(stdin_buf);

    int flags = O_WRONLY | O_CLOEXEC | (is_begin ? (O_CREAT | O_TRUNC) : O_APPEND);
    int fd = open(tmp_path, flags, 0600);
    if (fd < 0) {
        free(dec);
        fprintf(stderr, "stage-b64: open %s failed: %s\n", tmp_path, strerror(errno));
        return 1;
    }

    uint64_t cur_sz = 0;
    if (!is_begin && get_fd_byte_size(fd, &cur_sz) != 0) {
        close(fd);
        free(dec);
        fprintf(stderr, "stage-b64: stat failed\n");
        return 1;
    }
    if (cur_sz + dec_len > max_stage_sz) {
        close(fd);
        free(dec);
        unlink(tmp_path);
        fprintf(stderr, "stage-b64: staged size exceeds 0x%llx limit\n",
                (unsigned long long)max_stage_sz);
        return 1;
    }

    size_t done = 0;
    while (done < dec_len) {
        ssize_t n = write(fd, dec + done, dec_len - done);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            close(fd);
            free(dec);
            fprintf(stderr, "stage-b64: write failed: %s\n", strerror(errno));
            return 1;
        }
        done += (size_t)n;
    }
    close(fd);
    free(dec);
    printf("OK total=%llu\n", (unsigned long long)(cur_sz + dec_len));
    return 0;
}

static int cmd_flash_pabl(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr,
                "Usage: %s flash-pabl <img_path> [--sha256 <64hex>] [--slot auto|a|b|ab] "
                "[--boot-a <path>] [--boot-b <path>] [--pinned-dir <dir>]\n",
                argv[0]);
        return 1;
    }

    const char *img_path = argv[2];
    const char *req_sha_hex = NULL;
    const char *slot_mode = "auto";
    const char *boot_a_ovr = NULL;
    const char *boot_b_ovr = NULL;
    const char *pinned_dir_ovr = NULL;

    for (int i = 3; i < argc; i++) {
        if (strcmp(argv[i], "--sha256") == 0 && i + 1 < argc) {
            req_sha_hex = argv[++i];
        } else if (strcmp(argv[i], "--slot") == 0 && i + 1 < argc) {
            slot_mode = argv[++i];
        } else if (strcmp(argv[i], "--boot-a") == 0 && i + 1 < argc) {
            boot_a_ovr = argv[++i];
        } else if (strcmp(argv[i], "--boot-b") == 0 && i + 1 < argc) {
            boot_b_ovr = argv[++i];
        } else if (strcmp(argv[i], "--pinned-dir") == 0 && i + 1 < argc) {
            pinned_dir_ovr = argv[++i];
        } else {
            fprintf(stderr, "flash-pabl: unknown option %s\n", argv[i]);
            return 1;
        }
    }

    uint8_t exp_sha[32];
    if (req_sha_hex) {
        if (parse_hex_sha256(req_sha_hex, exp_sha) != 0) {
            fprintf(stderr, "flash-pabl: invalid --sha256 (expected 64 hex chars)\n");
            return 1;
        }
    }

    int sfd = open(img_path, O_RDONLY | O_CLOEXEC);
    if (sfd < 0) {
        fprintf(stderr, "flash-pabl: open %s failed: %s\n", img_path, strerror(errno));
        return 1;
    }
    uint64_t img_sz = 0;
    if (get_fd_byte_size(sfd, &img_sz) != 0 || img_sz < PABL_BOOT_PAGE_SIZE ||
        img_sz > 16ULL * 1024ULL * 1024ULL) {
        close(sfd);
        fprintf(stderr, "flash-pabl: invalid image size %llu B\n", (unsigned long long)img_sz);
        return 1;
    }

    uint8_t *img_buf = malloc((size_t)img_sz);
    if (!img_buf) {
        close(sfd);
        fprintf(stderr, "flash-pabl: oom allocating %llu B\n", (unsigned long long)img_sz);
        return 1;
    }
    size_t done = 0;
    while (done < (size_t)img_sz) {
        ssize_t n = read(sfd, img_buf + done, (size_t)img_sz - done);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            free(img_buf);
            close(sfd);
            fprintf(stderr, "flash-pabl: failed reading %s\n", img_path);
            return 1;
        }
        done += (size_t)n;
    }
    close(sfd);

    uint8_t file_sha[32];
    pabl_sha256_ctx_t ctx;
    pabl_sha256_init(&ctx);
    pabl_sha256_update(&ctx, img_buf, (size_t)img_sz);
    pabl_sha256_final(&ctx, file_sha);
    char file_sha_hex[65];
    pabl_sha256_hex(file_sha, file_sha_hex);

    if (req_sha_hex && memcmp(file_sha, exp_sha, 32) != 0) {
        free(img_buf);
        fprintf(stderr, "flash-pabl: SHA-256 mismatch! got=%s exp=%s\n",
                file_sha_hex, req_sha_hex);
        return 1;
    }

    char err[256] = {0};
    uint64_t pure_end = 0;
    uint32_t hdr_ver = 0;
    if (pabl_validate_front_pabl_buf(img_buf, (size_t)img_sz, &pure_end, &hdr_ver, err, sizeof(err)) != 0) {
        free(img_buf);
        fprintf(stderr, "flash-pabl: image validation failed: %s\n", err);
        return 1;
    }

    int active_slot = detect_active_slot();
    int want_a = 0, want_b = 0;
    if (strcmp(slot_mode, "auto") == 0) {
        want_a = probe_slot_has_pabl(boot_a_ovr, "_a", NULL, NULL);
        want_b = probe_slot_has_pabl(boot_b_ovr, "_b", NULL, NULL);
        if (!want_a && !want_b) {
            free(img_buf);
            fprintf(stderr, "flash-pabl: neither boot_a nor boot_b currently hosts PABL-FB\n");
            return 1;
        }
    } else if (strcmp(slot_mode, "a") == 0) {
        want_a = 1;
    } else if (strcmp(slot_mode, "b") == 0) {
        want_b = 1;
    } else if (strcmp(slot_mode, "ab") == 0) {
        want_a = 1;
        want_b = 1;
    } else {
        free(img_buf);
        fprintf(stderr, "flash-pabl: invalid --slot %s (expected auto|a|b|ab)\n", slot_mode);
        return 1;
    }

    /* Order inactive slot first, active slot second. */
    int order[2];
    size_t order_cnt = 0;
    if (active_slot == 0) {
        if (want_b) order[order_cnt++] = 1;
        if (want_a) order[order_cnt++] = 0;
    } else {
        if (want_a) order[order_cnt++] = 0;
        if (want_b) order[order_cnt++] = 1;
    }

    int flashed_active = 0;
    for (size_t i = 0; i < order_cnt; i++) {
        int s = order[i];
        const char *sfx = slot_suffix(s);
        const char *ovr = (s == 0) ? boot_a_ovr : boot_b_ovr;
        char part_path[PATH_MAX];
        if (ovr && ovr[0]) {
            snprintf(part_path, sizeof(part_path), "%s", ovr);
        } else {
            char pname[32];
            snprintf(pname, sizeof(pname), "boot%s", sfx);
            if (resolve_real_part_dev(pname, part_path, sizeof(part_path)) != 0) {
                free(img_buf);
                fprintf(stderr, "flash-pabl: cannot resolve %s\n", pname);
                return 1;
            }
        }

        struct stat st;
        int is_blk = (stat(part_path, &st) == 0 && S_ISBLK(st.st_mode));
        int had_fro = 0, old_fro = 0, old_blkro = 0;
        if (is_blk) {
            prepare_block_rw(part_path, &had_fro, &old_fro, &old_blkro);
        }

        int bfd = open(part_path, O_RDWR | O_CLOEXEC);
        if (bfd < 0) {
            if (is_blk) restore_block_ro(part_path, had_fro, old_fro, old_blkro);
            free(img_buf);
            fprintf(stderr, "flash-pabl: open %s R/W failed: %s\n", part_path, strerror(errno));
            return 1;
        }

        int preserved = 0;
        uint64_t trailing_sz = 0;
        int frc = pabl_flash_front_pabl_fd(bfd, img_buf, (size_t)img_sz, pure_end,
                                           &preserved, &trailing_sz, err, sizeof(err));
        close(bfd);
        if (is_blk) {
            restore_block_ro(part_path, had_fro, old_fro, old_blkro);
        }
        if (frc != 0) {
            free(img_buf);
            fprintf(stderr, "flash-pabl: failed on boot%s (%s): %s\n", sfx, part_path, err);
            return 1;
        }

        if (s == active_slot) flashed_active = 1;
        printf("Flashed PABL-FB to boot%s (%llu B, trailing=%s",
               sfx, (unsigned long long)pure_end,
               preserved ? "preserved" : "none");
        if (preserved) {
            printf(" %llu B", (unsigned long long)trailing_sz);
        }
        printf(")\n");
        log_msg("INFO", "Flashed PABL-FB to boot%s (%s, %llu B, trailing_preserved=%d, sha256=%s)",
                sfx, part_path, (unsigned long long)pure_end, preserved, file_sha_hex);
    }

    uint8_t pinned_sha[32];
    if (update_pinned_pabl_fb(pinned_dir_ovr, img_buf, (size_t)pure_end,
                              pinned_sha, err, sizeof(err)) != 0) {
        free(img_buf);
        fprintf(stderr, "flash-pabl: warning: slots flashed but pinned update failed: %s\n", err);
        return 1;
    }
    char pinned_hex[65];
    pabl_sha256_hex(pinned_sha, pinned_hex);
    printf("Updated pinned/pabl_fb.img (%llu B, sha256=%s)\n",
           (unsigned long long)pure_end, pinned_hex);
    log_msg("INFO", "Updated pinned/pabl_fb.img (%llu B, sha256=%s)",
            (unsigned long long)pure_end, pinned_hex);

    if (!pinned_dir_ovr && !boot_a_ovr && !boot_b_ovr && flashed_active) {
        unlink(PABL_SRC_BOOT_META_PATH);
    }

    free(img_buf);
    return 0;
}

static int emit_update_hint_json_body(const char *misc_override, int slot)
{
    uint32_t run_pabl_code = 0;
    char run_pabl_name[64] = {0};
    detect_running_pabl_version(&run_pabl_code, run_pabl_name, sizeof(run_pabl_name));

    char mod_ver[64] = {0}, mod_uj[512] = {0};
    uint32_t mod_code = 0;
    read_module_prop_meta(mod_ver, sizeof(mod_ver), &mod_code, mod_uj, sizeof(mod_uj));

    pabl_update_hint_t hint;
    memset(&hint, 0, sizeof(hint));
    int state = PABL_HINT_STATE_EMPTY;
    char err[256] = {0};
    int io_rc = read_misc_update_hint_path(misc_override, &hint, &state, err, sizeof(err));

    int valid = (io_rc == 0 && state == PABL_HINT_STATE_VALID);
    int update_active = (valid &&
                         (hint.flags & PABL_UPD_FLAG_ENABLED) != 0U &&
                         hint.latest_pabl_ver_code > run_pabl_code &&
                         hint.dismissed_ver_code < hint.latest_pabl_ver_code);

    int boot_a_pabl = probe_slot_has_pabl(NULL, "_a", NULL, NULL);
    int boot_b_pabl = probe_slot_has_pabl(NULL, "_b", NULL, NULL);
    char pinned_pabl_hex[65];
    (void)read_pinned_pabl_hex(pinned_pabl_hex);

    pabl_misc_cfg_t misc_cfg;
    memset(&misc_cfg, 0, sizeof(misc_cfg));
    int cfg_state = PABL_CFG_STATE_EMPTY;
    char cfg_err[256] = {0};
    int cfg_io_rc = read_misc_cfg_path(misc_override, &misc_cfg, &cfg_state, cfg_err, sizeof(cfg_err));
    const char *primary_os_str = "unavailable";
    uint32_t oneshot_action = 0U;
    if (cfg_io_rc == 0) {
        if (cfg_state == PABL_CFG_STATE_EMPTY) {
            primary_os_str = "Post-ABL Fastboot (default)";
        } else if (cfg_state == PABL_CFG_STATE_CORRUPT) {
            primary_os_str = "corrupt";
        } else {
            primary_os_str = pabl_primary_boot_name(misc_cfg.primary_boot_esp);
            oneshot_action = misc_cfg.one_shot_action;
        }
    }

    printf("{");
    printf("\"io_ok\":%s,", (io_rc == 0) ? "true" : "false");
    printf("\"state\":%d,", state);
    printf("\"valid\":%s,", valid ? "true" : "false");
    printf("\"update_active\":%s,", update_active ? "true" : "false");
    printf("\"error\":"); print_json_escaped(err); printf(",");
    printf("\"manifest_url\":"); print_json_escaped(g_cfg.update_manifest_url); printf(",");
    printf("\"device_id\":"); print_json_escaped(g_cfg.device_id); printf(",");
    printf("\"detected_device\":"); print_json_escaped(g_cfg.detected_device); printf(",");
    printf("\"device_model\":"); print_json_escaped(g_cfg.device_model); printf(",");
    printf("\"effective_device\":"); print_json_escaped(g_cfg.effective_device_key); printf(",");
    printf("\"gpt_hole_count\":%zu,", g_cfg.gpt_hole_count);
    printf("\"active_slot\":"); print_json_escaped((slot >= 0) ? slot_suffix(slot) : "unknown"); printf(",");
    printf("\"boot_a_has_pabl\":%s,", boot_a_pabl ? "true" : "false");
    printf("\"boot_b_has_pabl\":%s,", boot_b_pabl ? "true" : "false");
    printf("\"pinned_pabl_sha256\":"); print_json_escaped(pinned_pabl_hex); printf(",");
    printf("\"misc_cfg_state\":%d,", (cfg_io_rc == 0) ? cfg_state : PABL_CFG_STATE_CORRUPT);
    printf("\"primary_boot_os\":"); print_json_escaped(primary_os_str); printf(",");
    printf("\"oneshot_action\":%u,", oneshot_action);
    printf("\"running_pabl_code\":%u,", run_pabl_code);
    printf("\"running_pabl_name\":"); print_json_escaped(run_pabl_name); printf(",");
    printf("\"module_version\":"); print_json_escaped(mod_ver); printf(",");
    printf("\"module_version_code\":%u,", mod_code);
    printf("\"module_update_json\":"); print_json_escaped(mod_uj); printf(",");
    printf("\"flags\":%u,", valid ? hint.flags : 0U);
    printf("\"latest_pabl_code\":%u,", valid ? hint.latest_pabl_ver_code : 0U);
    printf("\"latest_pabl_name\":"); print_json_escaped(valid ? hint.latest_pabl_ver_name : ""); printf(",");
    printf("\"dismissed_code\":%u,", valid ? hint.dismissed_ver_code : 0U);
    printf("\"latest_mod_code\":%u,", valid ? hint.latest_mod_ver_code : 0U);
    printf("\"latest_mod_name\":"); print_json_escaped(valid ? hint.latest_mod_ver_name : ""); printf(",");
    printf("\"checked_unix_time\":%u", valid ? hint.checked_unix_time : 0U);
    printf("}");
    return io_rc;
}

static int cmd_update_hint_get(int argc, char **argv)
{
    int json_out = 0;
    const char *misc_override = NULL;
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--json") == 0) {
            json_out = 1;
        } else if (strcmp(argv[i], "--misc-file") == 0 && i + 1 < argc) {
            misc_override = argv[++i];
        } else {
            fprintf(stderr, "Unknown option: %s\n", argv[i]);
            return 1;
        }
    }

    load_config();
    int slot = detect_active_slot();
    if (json_out) {
        int io_rc = emit_update_hint_json_body(misc_override, slot);
        putchar('\n');
        return (io_rc == 0) ? 0 : 1;
    }

    uint32_t run_pabl_code = 0;
    char run_pabl_name[64] = {0};
    detect_running_pabl_version(&run_pabl_code, run_pabl_name, sizeof(run_pabl_name));

    char mod_ver[64] = {0}, mod_uj[512] = {0};
    uint32_t mod_code = 0;
    read_module_prop_meta(mod_ver, sizeof(mod_ver), &mod_code, mod_uj, sizeof(mod_uj));

    pabl_update_hint_t hint;
    memset(&hint, 0, sizeof(hint));
    int state = PABL_HINT_STATE_EMPTY;
    char err[256] = {0};
    int io_rc = read_misc_update_hint_path(misc_override, &hint, &state, err, sizeof(err));

    int valid = (io_rc == 0 && state == PABL_HINT_STATE_VALID);
    int update_active = (valid &&
                         (hint.flags & PABL_UPD_FLAG_ENABLED) != 0U &&
                         hint.latest_pabl_ver_code > run_pabl_code &&
                         hint.dismissed_ver_code < hint.latest_pabl_ver_code);

    pabl_misc_cfg_t misc_cfg;
    memset(&misc_cfg, 0, sizeof(misc_cfg));
    int cfg_state = PABL_CFG_STATE_EMPTY;
    char cfg_err[256] = {0};
    int cfg_io_rc = read_misc_cfg_path(misc_override, &misc_cfg, &cfg_state, cfg_err, sizeof(cfg_err));
    const char *primary_os_str = "unavailable";
    uint32_t oneshot_action = 0U;
    if (cfg_io_rc == 0) {
        if (cfg_state == PABL_CFG_STATE_EMPTY) {
            primary_os_str = "Post-ABL Fastboot (default)";
        } else if (cfg_state == PABL_CFG_STATE_CORRUPT) {
            primary_os_str = "corrupt";
        } else {
            primary_os_str = pabl_primary_boot_name(misc_cfg.primary_boot_esp);
            oneshot_action = misc_cfg.one_shot_action;
        }
    }

    printf("Module Version    : %s (#%u)\n", mod_ver, mod_code);
    printf("Running PABL-FB   : %s (#%u)\n", run_pabl_name, run_pabl_code);
    printf("Primary Boot OS   : %s%s\n", primary_os_str,
           (oneshot_action == PABL_ONESHOT_FASTBOOT_MENU) ? " [one-shot PABL-FB armed]" : "");
    printf("Device Profile    : %s (model=%s, device_id=%s, gpt_holes=%zu)\n",
           g_cfg.effective_device_key, g_cfg.device_model, g_cfg.device_id, g_cfg.gpt_hole_count);
    printf("Manifest URL      : %s\n", g_cfg.update_manifest_url);
    if (io_rc != 0) {
        fprintf(stderr, "misc+0x2000 Error : %s\n", err);
        return 1;
    }
    if (state == PABL_HINT_STATE_EMPTY) {
        printf("misc+0x2000 State : EMPTY (no PABU hint)\n");
    } else if (state == PABL_HINT_STATE_CORRUPT) {
        printf("misc+0x2000 State : CORRUPT (%s)\n", err);
    } else {
        printf("misc+0x2000 State : VALID (flags=0x%04x, active=%s)\n",
               hint.flags, update_active ? "YES" : "NO");
        printf("  Latest PABL-FB  : %s (#%u)\n", hint.latest_pabl_ver_name, hint.latest_pabl_ver_code);
        printf("  Dismissed Code  : %u\n", hint.dismissed_ver_code);
        printf("  Latest Module   : %s (#%u)\n", hint.latest_mod_ver_name, hint.latest_mod_ver_code);
        printf("  Checked Time    : %u\n", hint.checked_unix_time);
    }
    return 0;
}

static int cmd_update_hint_set(int argc, char **argv)
{
    uint32_t pabl_code = 0;
    int has_pabl_code = 0;
    const char *pabl_name = NULL;
    uint32_t mod_code = 0;
    int has_mod_code = 0;
    const char *mod_name = NULL;
    int module_upd = -1;
    int enabled = 1;
    int reset_dismiss = 0;
    const char *misc_override = NULL;

    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--pabl-code") == 0 && i + 1 < argc) {
            pabl_code = (uint32_t)strtoul(argv[++i], NULL, 10);
            has_pabl_code = 1;
        } else if (strcmp(argv[i], "--pabl-name") == 0 && i + 1 < argc) {
            pabl_name = argv[++i];
        } else if (strcmp(argv[i], "--mod-code") == 0 && i + 1 < argc) {
            mod_code = (uint32_t)strtoul(argv[++i], NULL, 10);
            has_mod_code = 1;
        } else if (strcmp(argv[i], "--mod-name") == 0 && i + 1 < argc) {
            mod_name = argv[++i];
        } else if (strcmp(argv[i], "--module-upd") == 0 && i + 1 < argc) {
            module_upd = (atoi(argv[++i]) != 0) ? 1 : 0;
        } else if (strcmp(argv[i], "--enabled") == 0 && i + 1 < argc) {
            enabled = (atoi(argv[++i]) != 0) ? 1 : 0;
        } else if (strcmp(argv[i], "--reset-dismiss") == 0) {
            reset_dismiss = 1;
        } else if (strcmp(argv[i], "--misc-file") == 0 && i + 1 < argc) {
            misc_override = argv[++i];
        } else {
            fprintf(stderr, "Unknown option: %s\n", argv[i]);
            return 1;
        }
    }

    if (!has_pabl_code || !pabl_name || pabl_validate_ver_name(pabl_name, 0) != 0) {
        fprintf(stderr, "update-hint-set requires valid --pabl-code <u32> and --pabl-name <str>\n");
        return 1;
    }
    if (mod_name && pabl_validate_ver_name(mod_name, 1) != 0) {
        fprintf(stderr, "update-hint-set: invalid --mod-name\n");
        return 1;
    }

    pabl_update_hint_t prev;
    memset(&prev, 0, sizeof(prev));
    int prev_state = PABL_HINT_STATE_EMPTY;
    char err[256] = {0};
    if (read_misc_update_hint_path(misc_override, &prev, &prev_state, err, sizeof(err)) != 0) {
        fprintf(stderr, "update-hint-set: %s\n", err);
        return 1;
    }

    pabl_update_hint_t next;
    memset(&next, 0, sizeof(next));
    if (prev_state == PABL_HINT_STATE_VALID && !reset_dismiss) {
        next.dismissed_ver_code = prev.dismissed_ver_code;
        next.latest_mod_ver_code = prev.latest_mod_ver_code;
        snprintf(next.latest_mod_ver_name, sizeof(next.latest_mod_ver_name),
                 "%s", prev.latest_mod_ver_name);
    }

    next.flags = enabled ? PABL_UPD_FLAG_ENABLED : 0U;
    if (module_upd > 0 || (module_upd < 0 && prev_state == PABL_HINT_STATE_VALID &&
                           (prev.flags & PABL_UPD_FLAG_MODULE_UPD) != 0U)) {
        next.flags |= PABL_UPD_FLAG_MODULE_UPD;
    }
    next.latest_pabl_ver_code = pabl_code;
    snprintf(next.latest_pabl_ver_name, sizeof(next.latest_pabl_ver_name), "%s", pabl_name);
    if (has_mod_code) {
        next.latest_mod_ver_code = mod_code;
    }
    if (mod_name) {
        snprintf(next.latest_mod_ver_name, sizeof(next.latest_mod_ver_name), "%s", mod_name);
    }
    time_t now = time(NULL);
    next.checked_unix_time = (now > 0) ? (uint32_t)now : 0U;

    if (write_misc_update_hint_path(misc_override, &next, err, sizeof(err)) != 0) {
        fprintf(stderr, "update-hint-set write failed: %s\n", err);
        return 1;
    }

    log_msg("INFO", "Updated misc+0x2000 hint: pabl=%s (#%u), mod=%s (#%u), flags=0x%04x, dismissed=%u",
            next.latest_pabl_ver_name, next.latest_pabl_ver_code,
            next.latest_mod_ver_name, next.latest_mod_ver_code,
            next.flags, next.dismissed_ver_code);
    printf("OK: wrote misc+0x2000 hint pabl=%s (#%u)\n",
           next.latest_pabl_ver_name, next.latest_pabl_ver_code);
    return 0;
}

static int cmd_update_hint_dismiss(int argc, char **argv)
{
    uint32_t pabl_code = 0;
    int has_pabl_code = 0;
    const char *misc_override = NULL;

    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--pabl-code") == 0 && i + 1 < argc) {
            pabl_code = (uint32_t)strtoul(argv[++i], NULL, 10);
            has_pabl_code = 1;
        } else if (strcmp(argv[i], "--misc-file") == 0 && i + 1 < argc) {
            misc_override = argv[++i];
        } else {
            fprintf(stderr, "Unknown option: %s\n", argv[i]);
            return 1;
        }
    }

    pabl_update_hint_t hint;
    int state = PABL_HINT_STATE_EMPTY;
    char err[256] = {0};
    if (read_misc_update_hint_path(misc_override, &hint, &state, err, sizeof(err)) != 0) {
        fprintf(stderr, "update-hint-dismiss: %s\n", err);
        return 1;
    }
    if (state != PABL_HINT_STATE_VALID) {
        if (!has_pabl_code) {
            fprintf(stderr, "update-hint-dismiss: no valid hint present (pass --pabl-code <u32>)\n");
            return 1;
        }
        memset(&hint, 0, sizeof(hint));
        hint.flags = PABL_UPD_FLAG_ENABLED;
        hint.latest_pabl_ver_code = pabl_code;
        snprintf(hint.latest_pabl_ver_name, sizeof(hint.latest_pabl_ver_name), "#%u", pabl_code);
    }

    uint32_t target_code = has_pabl_code ? pabl_code : hint.latest_pabl_ver_code;
    if (target_code > hint.dismissed_ver_code) {
        hint.dismissed_ver_code = target_code;
    }
    if (write_misc_update_hint_path(misc_override, &hint, err, sizeof(err)) != 0) {
        fprintf(stderr, "update-hint-dismiss write failed: %s\n", err);
        return 1;
    }
    log_msg("INFO", "Dismissed misc+0x2000 PABL-FB update up to #%u", hint.dismissed_ver_code);
    printf("OK: dismissed PABL-FB update #%u\n", hint.dismissed_ver_code);
    return 0;
}

static int cmd_update_hint_clear(int argc, char **argv)
{
    const char *misc_override = NULL;
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--misc-file") == 0 && i + 1 < argc) {
            misc_override = argv[++i];
        } else {
            fprintf(stderr, "Unknown option: %s\n", argv[i]);
            return 1;
        }
    }
    char err[256] = {0};
    if (clear_misc_update_hint_path(misc_override, err, sizeof(err)) != 0) {
        fprintf(stderr, "update-hint-clear failed: %s\n", err);
        return 1;
    }
    log_msg("INFO", "Cleared misc+0x2000 update hint");
    printf("OK: cleared misc+0x2000 update hint\n");
    return 0;
}

static int cmd_sync_rtc_anchor(int argc, char **argv)
{
    int force = 0;
    const char *misc_override = NULL;

    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--force") == 0) {
            force = 1;
        } else if (strcmp(argv[i], "--misc-file") == 0 && i + 1 < argc) {
            misc_override = argv[++i];
        } else {
            fprintf(stderr, "Unknown option: %s\n", argv[i]);
            return 1;
        }
    }

    if (sync_misc_rtc_anchor(misc_override, force, 0) != 0) {
        fprintf(stderr, "sync-rtc-anchor failed (check /data/adb/pabl_ota/logs/pabld.log)\n");
        return 1;
    }
    printf("OK: synced misc+0x2100 RTC anchor\n");
    return 0;
}

static int trigger_android_reboot(char *err, size_t err_sz)
{
#ifdef __ANDROID__
    sync();

    pid_t p1 = fork();
    if (p1 < 0) {
        log_msg("WARN", "fork() for reboot helper failed (%s), falling back to sys.powerctl=reboot",
                strerror(errno));
        if (__system_property_set("sys.powerctl", "reboot") != 0) {
            if (err && err_sz) {
                snprintf(err, err_sz, "fork failed and sys.powerctl reboot failed");
            }
            return -1;
        }
        return 0;
    }

    if (p1 == 0) {
        (void)setsid();
        pid_t p2 = fork();
        if (p2 < 0) {
            _exit(1);
        }
        if (p2 > 0) {
            _exit(0);
        }

        int devnull = open("/dev/null", O_RDWR | O_CLOEXEC);
        if (devnull >= 0) {
            (void)dup2(devnull, STDIN_FILENO);
            (void)dup2(devnull, STDOUT_FILENO);
            (void)dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO) {
                close(devnull);
            }
        }

        /* Allow caller stdout to flush back to ksu.exec() before shutdown begins. */
        usleep(200000);

        pid_t svc_pid = fork();
        if (svc_pid == 0) {
            execl("/system/bin/svc", "svc", "power", "reboot", (char *)NULL);
            _exit(127);
        }

        if (svc_pid > 0) {
            for (int i = 0; i < 40; i++) {
                if (is_shutdown_active()) {
                    _exit(0);
                }
                int st = 0;
                pid_t w = waitpid(svc_pid, &st, WNOHANG);
                if (w == svc_pid) {
                    if (WIFEXITED(st) && WEXITSTATUS(st) == 0) {
                        for (int j = 0; j < 15; j++) {
                            if (is_shutdown_active()) {
                                _exit(0);
                            }
                            usleep(100000);
                        }
                    }
                    break;
                }
                usleep(100000);
            }
        }

        log_kmsg_only("pabld: svc power reboot did not trigger shutdown, falling back to sys.powerctl=reboot\n");
        if (__system_property_set("sys.powerctl", "reboot") != 0) {
            execl("/system/bin/reboot", "reboot", (char *)NULL);
        }
        _exit(0);
    }

    int st1 = 0;
    while (waitpid(p1, &st1, 0) < 0 && errno == EINTR) {
    }
    return 0;
#else
    if (err && err_sz) {
        snprintf(err, err_sz, "reboot unsupported on non-Android host (use --no-reboot)");
    }
    return -1;
#endif
}

static int cmd_reboot_pabl(int argc, char **argv)
{
    int no_reboot = 0;
    int force = 0;
    const char *misc_override = NULL;

    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--no-reboot") == 0) {
            no_reboot = 1;
        } else if (strcmp(argv[i], "--force") == 0) {
            force = 1;
        } else if (strcmp(argv[i], "--misc-file") == 0 && i + 1 < argc) {
            misc_override = argv[++i];
            no_reboot = 1;
        } else {
            fprintf(stderr, "Usage: %s reboot-pabl [--no-reboot] [--force] [--misc-file <path>]\n", argv[0]);
            return 1;
        }
    }

    if (!force && !misc_override) {
        int slot = detect_active_slot();
        int has_pabl = 0;
        if (slot >= 0) {
            has_pabl = probe_slot_has_pabl(NULL, slot_suffix(slot), NULL, NULL);
        } else {
            has_pabl = probe_slot_has_pabl(NULL, "_a", NULL, NULL) ||
                       probe_slot_has_pabl(NULL, "_b", NULL, NULL);
        }
        if (!has_pabl) {
            fprintf(stderr,
                    "reboot-pabl: active slot (%s) does not host PABL-FB (pass --force to override)\n",
                    (slot >= 0) ? slot_suffix(slot) : "unknown");
            return 1;
        }
    }

    pabl_misc_cfg_t cfg;
    char err[256] = {0};
    if (arm_misc_oneshot_pabl_path(misc_override, &cfg, err, sizeof(err)) != 0) {
        fprintf(stderr, "reboot-pabl: failed to arm misc+0x1000 flag: %s\n", err);
        return 1;
    }

    const char *primary_name = pabl_primary_boot_name(cfg.primary_boot_esp);
    if (!misc_override) {
        log_msg("INFO", "Armed misc+0x1000 one-shot PABL-FB flag (primary_boot_os=%s, no_reboot=%d)",
                primary_name, no_reboot);
    }

    if (no_reboot) {
        printf("OK: armed misc+0x1000 one-shot PABL-FB flag (primary_boot_os=%s, reboot skipped)\n",
               primary_name);
        return 0;
    }

    printf("OK: armed misc+0x1000 one-shot PABL-FB flag (primary_boot_os=%s); rebooting...\n",
           primary_name);
    fflush(stdout);

    if (trigger_android_reboot(err, sizeof(err)) != 0) {
        fprintf(stderr, "reboot-pabl: armed flag, but reboot failed: %s\n", err);
        return 1;
    }
    return 0;
}

static int validate_manifest_url(const char *url, char *err, size_t err_sz)
{
    if (!url || (strncmp(url, "https://", 8) != 0 && strncmp(url, "http://", 7) != 0)) {
        if (err && err_sz) snprintf(err, err_sz, "URL must start with https:// or http://");
        return -1;
    }
    size_t len = strlen(url);
    if (len >= 500U) {
        if (err && err_sz) snprintf(err, err_sz, "URL too long");
        return -1;
    }
    for (size_t i = 0; i < len; i++) {
        uint8_t c = (uint8_t)url[i];
        if (c <= 0x20U || c > 0x7EU || c == '"' || c == '\'' || c == '\\') {
            if (err && err_sz) snprintf(err, err_sz, "URL contains invalid character");
            return -1;
        }
    }
    return 0;
}

static int cmd_config_set_url(const char *url)
{
    char err[256] = {0};
    if (validate_manifest_url(url, err, sizeof(err)) != 0) {
        fprintf(stderr, "config-set-url: %s\n", err);
        return 1;
    }
    ensure_dirs();
    const char *keys[] = { "update_manifest_url" };
    const char *vals[] = { url };
    if (update_config_kv_batch(PABL_CONFIG_PATH, keys, vals, 1, err, sizeof(err)) != 0) {
        fprintf(stderr, "config-set-url: %s\n", err);
        return 1;
    }
    printf("OK: update_manifest_url=%s\n", url);
    return 0;
}

static int part_exists_on_device(const char *part_base, int active_slot)
{
    if (!part_base || !part_base[0]) return 0;
    char part_slot[64], dev[PATH_MAX];
    if (active_slot == 0 || active_slot == 1) {
        snprintf(part_slot, sizeof(part_slot), "%s%s", part_base, slot_suffix(active_slot));
        return (resolve_real_part_dev(part_slot, dev, sizeof(dev)) == 0);
    }
    snprintf(part_slot, sizeof(part_slot), "%s_a", part_base);
    if (resolve_real_part_dev(part_slot, dev, sizeof(dev)) == 0) return 1;
    snprintf(part_slot, sizeof(part_slot), "%s_b", part_base);
    return (resolve_real_part_dev(part_slot, dev, sizeof(dev)) == 0);
}

static void emit_plugins_json_array(void)
{
    ensure_plugin_paths_init(NULL);
    pabl_plugin_desc_t plugins[PABL_MAX_PLUGINS];
    size_t pcnt = pabl_plugin_discover(&g_plugin_paths, plugins, PABL_MAX_PLUGINS);

    printf("[");
    for (size_t i = 0; i < pcnt; i++) {
        const pabl_plugin_desc_t *p = &plugins[i];
        pabl_plugin_state_snap_t snap;
        memset(&snap, 0, sizeof(snap));
        if (!p->valid) {
            snprintf(snap.status, sizeof(snap.status), "INVALID");
            snprintf(snap.code, sizeof(snap.code), "INVALID_PLUGIN");
            snprintf(snap.message, sizeof(snap.message), "%s", p->invalid_reason);
        } else if (pabl_plugin_read_state(&g_plugin_paths, p->id, &snap) != 0) {
            snprintf(snap.status, sizeof(snap.status), "IDLE");
        }

        if (i > 0) putchar(',');
        printf("{");
        printf("\"id\":"); print_json_escaped(p->id); printf(",");
        printf("\"name\":"); print_json_escaped(p->name); printf(",");
        printf("\"version\":"); print_json_escaped(p->version); printf(",");
        printf("\"description\":"); print_json_escaped(p->description); printf(",");
        printf("\"source\":"); print_json_escaped(pabl_plugin_source_name(p->source)); printf(",");
        printf("\"enabled\":%s,", p->enabled ? "true" : "false");
        printf("\"has_override\":%s,", p->has_override ? "true" : "false");
        printf("\"priority\":%d,", p->priority);
        printf("\"timeout_sec\":%d,", p->timeout_sec);
        printf("\"valid\":%s,", p->valid ? "true" : "false");
        printf("\"invalid_reason\":"); print_json_escaped(p->invalid_reason); printf(",");
        printf("\"failure_policy\":"); print_json_escaped(pabl_failure_policy_name(p->failure_policy)); printf(",");
        printf("\"allow_degrade\":%s,", p->allow_degrade ? "true" : "false");
        printf("\"has_schema\":%s,", p->has_schema ? "true" : "false");
        printf("\"has_web_ui\":%s,", p->has_web_ui ? "true" : "false");
        printf("\"events\":[");
        int ev_first = 1;
        for (int e = 0; e < PABL_EVT_COUNT; e++) {
            if (p->event_mask & PABL_EVT_BIT(e)) {
                if (!ev_first) putchar(',');
                print_json_escaped(pabl_event_name((pabl_event_id_t)e));
                ev_first = 0;
            }
        }
        printf("],");
        printf("\"managed_partitions\":[");
        for (size_t m = 0; m < p->managed_part_count; m++) {
            if (m > 0) putchar(',');
            print_json_escaped(p->managed_parts[m]);
        }
        printf("],");
        printf("\"state\":{");
        printf("\"status\":"); print_json_escaped(snap.status); printf(",");
        printf("\"last_event\":"); print_json_escaped(snap.last_event); printf(",");
        printf("\"code\":"); print_json_escaped(snap.code); printf(",");
        printf("\"message\":"); print_json_escaped(snap.message); printf(",");
        printf("\"updated_at\":%lld,", (long long)snap.updated_at);
        printf("\"meta\":{");
        for (size_t k = 0; k < snap.meta_count; k++) {
            if (k > 0) putchar(',');
            print_json_escaped(snap.metas[k].key);
            putchar(':');
            print_json_escaped(snap.metas[k].val);
        }
        printf("}}}");
    }
    printf("]");
}

static void emit_config_json_body(const char *cfg_path, int cfg_exists, int slot)
{
    char ksud_path[PATH_MAX] = {0};
    int ksud_avail = (resolve_ksud_path(ksud_path, sizeof(ksud_path)) == 0);
    char detected_kmi[64] = {0};
    if (ksud_avail) {
        char kerr[128] = {0};
        char saved_kmi[64];
        snprintf(saved_kmi, sizeof(saved_kmi), "%s", g_cfg.ksud_kmi);
        snprintf(g_cfg.ksud_kmi, sizeof(g_cfg.ksud_kmi), "auto");
        if (detect_ksud_kmi(ksud_path, detected_kmi, sizeof(detected_kmi), kerr, sizeof(kerr)) != 0) {
            detected_kmi[0] = '\0';
        }
        snprintf(g_cfg.ksud_kmi, sizeof(g_cfg.ksud_kmi), "%s", saved_kmi);
    }

    int init_boot_exists = part_exists_on_device("init_boot", slot);
    int ib_stock_present = 0;
    char ib_stock_sha[65] = {0};
    if (slot >= 0) {
        char ib_path[PATH_MAX];
        snprintf(ib_path, sizeof(ib_path), "%s/%s/init_boot.img", PABL_STOCK_DIR, slot_name(slot));
        uint8_t sha[32];
        char err[128] = {0};
        if (access(ib_path, R_OK) == 0 &&
            read_cached_sha256_fast(ib_path, sha, err, sizeof(err)) == 0) {
            ib_stock_present = 1;
            pabl_sha256_hex(sha, ib_stock_sha);
        }
    }

    int recovery_exists = part_exists_on_device("recovery", slot);
    int rec_pinned_present = 0;
    char rec_pinned_sha[65] = {0};
    {
        char rp[PATH_MAX];
        snprintf(rp, sizeof(rp), "%s/recovery.img", PABL_PINNED_DIR);
        uint8_t sha[32];
        char err[128] = {0};
        if (access(rp, R_OK) == 0 &&
            read_cached_sha256_fast(rp, sha, err, sizeof(err)) == 0) {
            rec_pinned_present = 1;
            pabl_sha256_hex(sha, rec_pinned_sha);
        }
    }
    int rec_stock_present = 0;
    char rec_stock_sha[65] = {0};
    if (slot >= 0) {
        char rs[PATH_MAX];
        snprintf(rs, sizeof(rs), "%s/%s/recovery.img", PABL_STOCK_DIR, slot_name(slot));
        uint8_t sha[32];
        char err[128] = {0};
        if (access(rs, R_OK) == 0 &&
            read_cached_sha256_fast(rs, sha, err, sizeof(err)) == 0) {
            rec_stock_present = 1;
            pabl_sha256_hex(sha, rec_stock_sha);
        }
    }

    static const char *const presets[] = { "abl", "xbl", "recovery", "vendor_boot", "dtbo" };
    const size_t num_presets = sizeof(presets) / sizeof(presets[0]);

    printf("{");
    printf("\"config_path\":"); print_json_escaped(cfg_path); printf(",");
    printf("\"config_exists\":%s,", cfg_exists ? "true" : "false");
    printf("\"active_slot\":"); print_json_escaped((slot >= 0) ? slot_suffix(slot) : "unknown"); printf(",");
    printf("\"pinned_partitions\":[");
    for (size_t i = 0; i < g_cfg.pinned_count; i++) {
        if (i > 0) putchar(',');
        print_json_escaped(g_cfg.pinned[i].part_base);
    }
    printf("],");
    printf("\"pinned_details\":[");
    for (size_t i = 0; i < g_cfg.pinned_count; i++) {
        const char *pb = g_cfg.pinned[i].part_base;
        char ppath[PATH_MAX];
        snprintf(ppath, sizeof(ppath), "%s/%s.img", PABL_PINNED_DIR, pb);
        uint8_t psha[32];
        char perr[128] = {0};
        int p_ok = (access(ppath, R_OK) == 0 &&
                    read_cached_sha256_fast(ppath, psha, perr, sizeof(perr)) == 0);
        char phex[65] = {0};
        if (p_ok) pabl_sha256_hex(psha, phex);

        int s_ok = 0;
        int s_clean = 0;
        char s_reason[128] = "unknown";
        if (slot >= 0) {
            char spath[PATH_MAX];
            snprintf(spath, sizeof(spath), "%s/%s/%s.img", PABL_STOCK_DIR, slot_name(slot), pb);
            uint8_t ssha[32];
            char serr[128] = {0};
            s_ok = (access(spath, R_OK) == 0 &&
                    read_cached_sha256_fast(spath, ssha, serr, sizeof(serr)) == 0);
            s_clean = is_single_pinned_stock_clean_ex(slot, pb, 1,
                                                      ssha, s_ok,
                                                      psha, p_ok,
                                                      s_reason, sizeof(s_reason));
        }
        int exists = part_exists_on_device(pb, slot);

        if (i > 0) putchar(',');
        printf("{");
        printf("\"name\":"); print_json_escaped(pb); printf(",");
        printf("\"pinned_ok\":%s,", p_ok ? "true" : "false");
        printf("\"pinned_sha256\":"); print_json_escaped(phex); printf(",");
        printf("\"stock_ok\":%s,", s_ok ? "true" : "false");
        printf("\"stock_clean\":%s,", s_clean ? "true" : "false");
        printf("\"stock_reason\":"); print_json_escaped(s_reason); printf(",");
        printf("\"part_exists\":%s", exists ? "true" : "false");
        printf("}");
    }
    printf("],");
    printf("\"available_presets\":{");
    for (size_t i = 0; i < num_presets; i++) {
        if (i > 0) putchar(',');
        print_json_escaped(presets[i]);
        printf(":%s", part_exists_on_device(presets[i], slot) ? "true" : "false");
    }
    printf("},");
    printf("\"ksud_restore_init_boot\":%s,", g_cfg.ksud_restore_init_boot ? "true" : "false");
    printf("\"ksud_patch_ota\":%s,", g_cfg.ksud_patch_ota ? "true" : "false");
    printf("\"ksud_kmi\":"); print_json_escaped(g_cfg.ksud_kmi); printf(",");
    printf("\"ksud_available\":%s,", ksud_avail ? "true" : "false");
    printf("\"ksud_path\":"); print_json_escaped(ksud_path); printf(",");
    printf("\"detected_kmi\":"); print_json_escaped(detected_kmi); printf(",");
    printf("\"init_boot_exists\":%s,", init_boot_exists ? "true" : "false");
    printf("\"init_boot_stock_present\":%s,", ib_stock_present ? "true" : "false");
    printf("\"init_boot_stock_sha256\":"); print_json_escaped(ib_stock_sha); printf(",");
    printf("\"recovery_exists\":%s,", recovery_exists ? "true" : "false");
    printf("\"recovery_pinned_present\":%s,", rec_pinned_present ? "true" : "false");
    printf("\"recovery_pinned_sha256\":"); print_json_escaped(rec_pinned_sha); printf(",");
    printf("\"recovery_stock_present\":%s,", rec_stock_present ? "true" : "false");
    printf("\"recovery_stock_sha256\":"); print_json_escaped(rec_stock_sha); printf(",");
    printf("\"check_oem_pubkey\":%s,", g_cfg.check_oem_pubkey ? "true" : "false");
    printf("\"use_pinned_pabl_fb\":%s,", g_cfg.use_pinned_pabl_fb ? "true" : "false");
    printf("\"manifest_url\":"); print_json_escaped(g_cfg.update_manifest_url); printf(",");
    printf("\"plugins\":"); emit_plugins_json_array();
    printf("}");
}

static int cmd_config_get(int argc, char **argv)
{
    int json_out = 0;
    const char *cfg_path = PABL_CONFIG_PATH;
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--json") == 0) {
            json_out = 1;
        } else if (strcmp(argv[i], "--config-file") == 0 && i + 1 < argc) {
            cfg_path = argv[++i];
        } else {
            fprintf(stderr, "Usage: %s config-get [--json] [--config-file <path>]\n", argv[0]);
            return 1;
        }
    }

    load_config_from_path(cfg_path);
    int cfg_exists = (access(cfg_path, R_OK) == 0);
    int slot = detect_active_slot();

    if (json_out) {
        emit_config_json_body(cfg_path, cfg_exists, slot);
        putchar('\n');
        return 0;
    }

    char ksud_path[PATH_MAX] = {0};
    int ksud_avail = (resolve_ksud_path(ksud_path, sizeof(ksud_path)) == 0);
    char detected_kmi[64] = {0};
    if (ksud_avail) {
        char kerr[128] = {0};
        char saved_kmi[64];
        snprintf(saved_kmi, sizeof(saved_kmi), "%s", g_cfg.ksud_kmi);
        snprintf(g_cfg.ksud_kmi, sizeof(g_cfg.ksud_kmi), "auto");
        if (detect_ksud_kmi(ksud_path, detected_kmi, sizeof(detected_kmi), kerr, sizeof(kerr)) != 0) {
            detected_kmi[0] = '\0';
        }
        snprintf(g_cfg.ksud_kmi, sizeof(g_cfg.ksud_kmi), "%s", saved_kmi);
    }

    printf("Config File            : %s (%s)\n", cfg_path, cfg_exists ? "present" : "using defaults");
    printf("Pinned Partitions      :");
    if (g_cfg.pinned_count == 0) {
        printf(" none");
    } else {
        for (size_t i = 0; i < g_cfg.pinned_count; i++) {
            printf(" %s", g_cfg.pinned[i].part_base);
        }
    }
    printf("\n");
    printf("KSUD Restore init_boot : %d (RO shadow auto-export)\n", g_cfg.ksud_restore_init_boot ? 1 : 0);
    printf("KSUD Patch OTA         : %d (kmi=%s, detected=%s)\n",
           g_cfg.ksud_patch_ota ? 1 : 0, g_cfg.ksud_kmi,
           detected_kmi[0] ? detected_kmi : "unknown");
    printf("Manifest URL           : %s\n", g_cfg.update_manifest_url);
    return 0;
}

static int cmd_webui_init(int argc, char **argv)
{
    const char *cfg_path = PABL_CONFIG_PATH;
    const char *misc_override = NULL;
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--json") == 0) {
            /* always JSON */
        } else if (strcmp(argv[i], "--config-file") == 0 && i + 1 < argc) {
            cfg_path = argv[++i];
        } else if (strcmp(argv[i], "--misc-file") == 0 && i + 1 < argc) {
            misc_override = argv[++i];
        } else {
            fprintf(stderr,
                    "Usage: %s webui-init [--json] [--config-file <path>] [--misc-file <path>]\n",
                    argv[0]);
            return 1;
        }
    }

    load_config_from_path(cfg_path);
    int cfg_exists = (access(cfg_path, R_OK) == 0);
    int slot = detect_active_slot();

    printf("{\"state\":");
    (void)emit_update_hint_json_body(misc_override, slot);
    printf(",\"config\":");
    emit_config_json_body(cfg_path, cfg_exists, slot);
    printf("}\n");
    return 0;
}

typedef struct {
    char     name[256];
    int      is_dir;
    uint64_t size;
    int64_t  mtime;
} list_dir_ent_t;

static int has_file_ext(const char *name, const char *ext)
{
    if (!name || !ext || !ext[0]) return 0;
    size_t len = strlen(name);
    size_t elen = strlen(ext);
    return (len > elen && strcasecmp(name + len - elen, ext) == 0);
}

static int cmp_list_dir_ent(const void *pa, const void *pb)
{
    const list_dir_ent_t *a = (const list_dir_ent_t *)pa;
    const list_dir_ent_t *b = (const list_dir_ent_t *)pb;
    if (a->is_dir != b->is_dir) {
        return b->is_dir - a->is_dir; /* dirs first */
    }
    if (a->is_dir) {
        return strcasecmp(a->name, b->name);
    }
    if (a->mtime != b->mtime) {
        return (a->mtime > b->mtime) ? -1 : 1; /* newest first */
    }
    return strcasecmp(a->name, b->name);
}

static void strip_trailing_slashes(char *p)
{
    size_t len = strlen(p);
    while (len > 1U && p[len - 1U] == '/') {
        p[--len] = '\0';
    }
}

static int is_dir_path(const char *p)
{
    struct stat st;
    return (p && stat(p, &st) == 0 && S_ISDIR(st.st_mode));
}

static int path_matches_prefix(const char *path, const char *prefix, const char **out_suffix)
{
    size_t plen = strlen(prefix);
    if (strncmp(path, prefix, plen) != 0) return 0;
    if (path[plen] == '\0') {
        if (out_suffix) *out_suffix = "";
        return 1;
    }
    if (path[plen] == '/') {
        if (out_suffix) *out_suffix = path + plen;
        return 1;
    }
    return 0;
}

static int cmd_list_dir(int argc, char **argv)
{
    int json_out = 0;
    int show_all = 0;
    const char *ext_filter = ".img";
    const char *req_arg = NULL;

    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--json") == 0) {
            json_out = 1;
        } else if (strcmp(argv[i], "--all") == 0) {
            show_all = 1;
        } else if (strcmp(argv[i], "--ext") == 0 && i + 1 < argc) {
            ext_filter = argv[++i];
            if (ext_filter[0] != '.' || strlen(ext_filter) > 16U) {
                fprintf(stderr, "list-dir: invalid --ext '%s'\n", ext_filter);
                return 1;
            }
        } else if (argv[i][0] == '-' && argv[i][1] != '\0') {
            fprintf(stderr, "Usage: %s list-dir [--json] [--all] [--ext <.ext>] [path]\n", argv[0]);
            return 1;
        } else if (!req_arg) {
            req_arg = argv[i];
        } else {
            fprintf(stderr, "Usage: %s list-dir [--json] [--all] [--ext <.ext>] [path]\n", argv[0]);
            return 1;
        }
    }

    char raw_path[PATH_MAX];
    if (!req_arg || !req_arg[0]) {
        static const char *const defaults[] = {
            "/storage/emulated/0/Download",
            "/storage/emulated/0",
            "/sdcard/Download",
            "/sdcard",
            "/data/local/tmp"
        };
        raw_path[0] = '\0';
        for (size_t i = 0; i < sizeof(defaults) / sizeof(defaults[0]); i++) {
            if (is_dir_path(defaults[i])) {
                snprintf(raw_path, sizeof(raw_path), "%s", defaults[i]);
                break;
            }
        }
        if (!raw_path[0]) {
            snprintf(raw_path, sizeof(raw_path), "/");
        }
    } else {
        if (req_arg[0] != '/') {
            fprintf(stderr, "list-dir: path must be absolute: %s\n", req_arg);
            return 1;
        }
        if (snprintf(raw_path, sizeof(raw_path), "%s", req_arg) >= (int)sizeof(raw_path)) {
            fprintf(stderr, "list-dir: path too long\n");
            return 1;
        }
    }
    strip_trailing_slashes(raw_path);

    int has_media0 = is_dir_path("/data/media/0");
    int has_emul0 = is_dir_path("/storage/emulated/0");
    char scan_input[PATH_MAX];
    const char *suffix = NULL;
    if (has_media0 && path_matches_prefix(raw_path, "/sdcard", &suffix)) {
        if (snprintf(scan_input, sizeof(scan_input), "/data/media/0%s", suffix) >= (int)sizeof(scan_input)) {
            fprintf(stderr, "list-dir: path too long\n");
            return 1;
        }
    } else if (has_media0 && path_matches_prefix(raw_path, "/storage/emulated/0", &suffix)) {
        if (snprintf(scan_input, sizeof(scan_input), "/data/media/0%s", suffix) >= (int)sizeof(scan_input)) {
            fprintf(stderr, "list-dir: path too long\n");
            return 1;
        }
    } else {
        snprintf(scan_input, sizeof(scan_input), "%s", raw_path);
    }

    char real_scan[PATH_MAX];
    if (realpath(scan_input, real_scan) == NULL) {
        fprintf(stderr, "list-dir: cannot resolve '%s': %s\n", req_arg ? req_arg : scan_input, strerror(errno));
        return 1;
    }
    strip_trailing_slashes(real_scan);

    struct stat root_st;
    if (stat(real_scan, &root_st) != 0 || !S_ISDIR(root_st.st_mode)) {
        fprintf(stderr, "list-dir: not a directory: %s\n", req_arg ? req_arg : real_scan);
        return 1;
    }

    char display_path[PATH_MAX];
    if (has_emul0 && path_matches_prefix(real_scan, "/data/media/0", &suffix)) {
        if (snprintf(display_path, sizeof(display_path), "/storage/emulated/0%s", suffix) >= (int)sizeof(display_path)) {
            snprintf(display_path, sizeof(display_path), "%s", real_scan);
        }
    } else {
        snprintf(display_path, sizeof(display_path), "%s", real_scan);
    }
    strip_trailing_slashes(display_path);

    char parent_path[PATH_MAX];
    if (strcmp(display_path, "/") == 0) {
        parent_path[0] = '\0';
    } else {
        snprintf(parent_path, sizeof(parent_path), "%s", display_path);
        char *slash = strrchr(parent_path, '/');
        if (!slash) {
            parent_path[0] = '\0';
        } else if (slash == parent_path) {
            parent_path[1] = '\0';
        } else {
            *slash = '\0';
        }
    }

    DIR *d = opendir(real_scan);
    if (!d) {
        fprintf(stderr, "list-dir: opendir '%s' failed: %s\n", display_path, strerror(errno));
        return 1;
    }

    static const size_t MAX_COLLECT = 2048U;
    static const size_t MAX_EMIT = 500U;
    size_t cap = 64U;
    size_t count = 0;
    size_t total_matched = 0;
    size_t skipped = 0;
    list_dir_ent_t *ents = (list_dir_ent_t *)malloc(cap * sizeof(*ents));
    if (!ents) {
        closedir(d);
        fprintf(stderr, "list-dir: oom\n");
        return 1;
    }

    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        const char *name = de->d_name;
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) continue;
        if (!show_all && name[0] == '.') {
            skipped++;
            continue;
        }
        size_t nlen = strlen(name);
        if (nlen >= sizeof(ents[0].name)) {
            skipped++;
            continue;
        }

        int is_dir = 0;
        uint64_t fsize = 0;
        int64_t fmtime = 0;
        char child[PATH_MAX];
        int cn;
        if (strcmp(real_scan, "/") == 0) {
            cn = snprintf(child, sizeof(child), "/%s", name);
        } else {
            cn = snprintf(child, sizeof(child), "%s/%s", real_scan, name);
        }
        if (cn <= 0 || (size_t)cn >= sizeof(child)) {
            skipped++;
            continue;
        }

#ifdef DT_REG
        if (de->d_type == DT_REG) {
            if (!show_all && !has_file_ext(name, ext_filter)) {
                skipped++;
                continue;
            }
            struct stat cst;
            if (stat(child, &cst) != 0) {
                skipped++;
                continue;
            }
            is_dir = 0;
            fsize = (uint64_t)cst.st_size;
            fmtime = (int64_t)cst.st_mtime;
        } else if (de->d_type == DT_DIR) {
            struct stat cst;
            if (stat(child, &cst) == 0) {
                fmtime = (int64_t)cst.st_mtime;
            }
            is_dir = 1;
        } else
#endif
        {
            struct stat cst;
            if (stat(child, &cst) != 0) {
                skipped++;
                continue;
            }
            if (S_ISDIR(cst.st_mode)) {
                is_dir = 1;
                fmtime = (int64_t)cst.st_mtime;
            } else if (S_ISREG(cst.st_mode)) {
                if (!show_all && !has_file_ext(name, ext_filter)) {
                    skipped++;
                    continue;
                }
                is_dir = 0;
                fsize = (uint64_t)cst.st_size;
                fmtime = (int64_t)cst.st_mtime;
            } else {
                skipped++;
                continue;
            }
        }

        total_matched++;
        if (count < MAX_COLLECT) {
            if (count >= cap) {
                size_t ncap = cap * 2U;
                if (ncap > MAX_COLLECT) ncap = MAX_COLLECT;
                list_dir_ent_t *ne = (list_dir_ent_t *)realloc(ents, ncap * sizeof(*ents));
                if (!ne) {
                    continue;
                }
                ents = ne;
                cap = ncap;
            }
            memcpy(ents[count].name, name, nlen + 1U);
            ents[count].is_dir = is_dir;
            ents[count].size = fsize;
            ents[count].mtime = fmtime;
            count++;
        }
    }
    closedir(d);

    if (count > 1U) {
        qsort(ents, count, sizeof(*ents), cmp_list_dir_ent);
    }

    size_t emit_count = (count > MAX_EMIT) ? MAX_EMIT : count;
    int truncated = (total_matched > emit_count);

    if (json_out) {
        printf("{\"path\":");
        print_json_escaped(display_path);
        printf(",\"parent\":");
        print_json_escaped(parent_path);
        printf(",\"total_matched\":%zu,\"skipped\":%zu,\"truncated\":%s,\"entries\":[",
               total_matched, skipped, truncated ? "true" : "false");
        for (size_t i = 0; i < emit_count; i++) {
            char ep[PATH_MAX];
            if (strcmp(display_path, "/") == 0) {
                snprintf(ep, sizeof(ep), "/%s", ents[i].name);
            } else {
                snprintf(ep, sizeof(ep), "%s/%s", display_path, ents[i].name);
            }
            if (i > 0) putchar(',');
            printf("{\"name\":");
            print_json_escaped(ents[i].name);
            printf(",\"path\":");
            print_json_escaped(ep);
            printf(",\"type\":\"%s\",\"size\":%llu,\"mtime\":%lld}",
                   ents[i].is_dir ? "dir" : "file",
                   (unsigned long long)ents[i].size,
                   (long long)ents[i].mtime);
        }
        printf("]}\n");
    } else {
        printf("Path: %s (matched=%zu, skipped=%zu%s)\n",
               display_path, total_matched, skipped, truncated ? ", truncated" : "");
        for (size_t i = 0; i < emit_count; i++) {
            if (ents[i].is_dir) {
                printf("  [DIR]  %s\n", ents[i].name);
            } else {
                printf("  [FILE] %s (%llu B)\n", ents[i].name, (unsigned long long)ents[i].size);
            }
        }
    }

    free(ents);
    return 0;
}

static int cmd_config_set(int argc, char **argv)
{
    const char *pinned_arg = NULL;
    const char *restore_ib_arg = NULL;
    const char *patch_ota_arg = NULL;
    const char *kmi_arg = NULL;
    const char *url_arg = NULL;
    const char *cfg_path = PABL_CONFIG_PATH;
    int no_reload = 0;
    int skip_part_check = 0;

    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--pinned-partitions") == 0 && i + 1 < argc) {
            pinned_arg = argv[++i];
        } else if (strcmp(argv[i], "--ksud-restore-init-boot") == 0 && i + 1 < argc) {
            restore_ib_arg = argv[++i];
        } else if (strcmp(argv[i], "--ksud-patch-ota") == 0 && i + 1 < argc) {
            patch_ota_arg = argv[++i];
        } else if (strcmp(argv[i], "--ksud-kmi") == 0 && i + 1 < argc) {
            kmi_arg = argv[++i];
        } else if (strcmp(argv[i], "--manifest-url") == 0 && i + 1 < argc) {
            url_arg = argv[++i];
        } else if (strcmp(argv[i], "--config-file") == 0 && i + 1 < argc) {
            cfg_path = argv[++i];
            no_reload = 1;
            skip_part_check = 1;
        } else if (strcmp(argv[i], "--no-reload") == 0) {
            no_reload = 1;
        } else if (strcmp(argv[i], "--skip-part-check") == 0) {
            skip_part_check = 1;
        } else {
            fprintf(stderr, "config-set: unknown option %s\n", argv[i]);
            return 1;
        }
    }

    if (!pinned_arg && !restore_ib_arg && !patch_ota_arg && !kmi_arg && !url_arg) {
        fprintf(stderr,
                "Usage: %s config-set [--pinned-partitions <csv|none>] "
                "[--ksud-restore-init-boot <0|1>] [--ksud-patch-ota <0|1>] "
                "[--ksud-kmi <auto|kmi>] [--manifest-url <url>] "
                "[--no-reload] [--skip-part-check] [--config-file <path>]\n",
                argv[0]);
        return 1;
    }

    char err[256] = {0};
    char normalized_pinned[512] = {0};
    const char *keys[8];
    const char *vals[8];
    size_t kv_cnt = 0;

    if (pinned_arg) {
        char names[MAX_PINNED_PARTS][32];
        size_t cnt = 0;
        if (parse_pinned_partitions_csv(pinned_arg, names, &cnt, err, sizeof(err)) != 0) {
            fprintf(stderr, "config-set: invalid --pinned-partitions: %s\n", err);
            return 1;
        }
        if (cnt == 0) {
            snprintf(normalized_pinned, sizeof(normalized_pinned), "none");
        } else {
            int active_slot = skip_part_check ? -1 : detect_active_slot();
            size_t off = 0;
            for (size_t i = 0; i < cnt; i++) {
                if (!skip_part_check && !part_exists_on_device(names[i], active_slot)) {
                    fprintf(stderr, "config-set: partition '%s' not found on this device\n", names[i]);
                    return 1;
                }
                int w = snprintf(normalized_pinned + off, sizeof(normalized_pinned) - off,
                                 "%s%s", (i > 0) ? "," : "", names[i]);
                if (w < 0 || (size_t)w >= sizeof(normalized_pinned) - off) {
                    fprintf(stderr, "config-set: pinned_partitions string too long\n");
                    return 1;
                }
                off += (size_t)w;
            }
        }
        keys[kv_cnt] = "pinned_partitions";
        vals[kv_cnt] = normalized_pinned;
        kv_cnt++;
    }

    if (restore_ib_arg) {
        if (strcmp(restore_ib_arg, "0") != 0 && strcmp(restore_ib_arg, "1") != 0) {
            fprintf(stderr, "config-set: --ksud-restore-init-boot must be 0 or 1\n");
            return 1;
        }
        keys[kv_cnt] = "ksud_restore_init_boot";
        vals[kv_cnt] = restore_ib_arg;
        kv_cnt++;
    }

    if (patch_ota_arg) {
        if (strcmp(patch_ota_arg, "0") != 0 && strcmp(patch_ota_arg, "1") != 0) {
            fprintf(stderr, "config-set: --ksud-patch-ota must be 0 or 1\n");
            return 1;
        }
        keys[kv_cnt] = "ksud_patch_ota";
        vals[kv_cnt] = patch_ota_arg;
        kv_cnt++;
    }

    if (kmi_arg) {
        if (strcmp(kmi_arg, "auto") != 0 && !is_valid_kmi_str(kmi_arg)) {
            fprintf(stderr, "config-set: invalid --ksud-kmi '%s' (expected 'auto' or e.g. android15-6.6)\n",
                    kmi_arg);
            return 1;
        }
        keys[kv_cnt] = "ksud_kmi";
        vals[kv_cnt] = kmi_arg;
        kv_cnt++;
    }

    if (url_arg) {
        if (validate_manifest_url(url_arg, err, sizeof(err)) != 0) {
            fprintf(stderr, "config-set: invalid --manifest-url: %s\n", err);
            return 1;
        }
        keys[kv_cnt] = "update_manifest_url";
        vals[kv_cnt] = url_arg;
        kv_cnt++;
    }

    if (strcmp(cfg_path, PABL_CONFIG_PATH) == 0) {
        ensure_dirs();
    }
    if (update_config_kv_batch(cfg_path, keys, vals, kv_cnt, err, sizeof(err)) != 0) {
        fprintf(stderr, "config-set: %s\n", err);
        return 1;
    }

    char reload_note[256] = "reload skipped";
    if (!no_reload) {
        if (pinned_arg) {
            (void)capture_pinned_from_active(0, 1);
        }
        char reply[256] = {0};
        int rrc = send_daemon_reload(reply, sizeof(reply));
        if (rrc == 0) {
            snprintf(reload_note, sizeof(reload_note), "%s", reply[0] ? reply : "reloaded");
        } else if (rrc == 1) {
            snprintf(reload_note, sizeof(reload_note), "daemon offline (saved to config)");
        } else {
            fprintf(stderr, "config-set: saved config, but daemon reload failed: %s\n",
                    reply[0] ? reply : "socket error");
            return 1;
        }
        update_module_prop_description(NULL);
    }

    printf("OK:");
    for (size_t i = 0; i < kv_cnt; i++) {
        printf(" %s=%s", keys[i], vals[i]);
    }
    printf(" (%s)\n", reload_note);
    return 0;
}

static int cmd_restore_init_boot(int argc, char **argv)
{
    int force = 0;
    int no_reload = 0;
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--force") == 0) {
            force = 1;
        } else if (strcmp(argv[i], "--no-reload") == 0) {
            no_reload = 1;
        } else {
            fprintf(stderr, "Usage: %s restore-init-boot [--force] [--no-reload]\n", argv[0]);
            return 1;
        }
    }

    ensure_dirs();
    int slot = detect_active_slot();
    if (slot < 0) {
        fprintf(stderr, "restore-init-boot: cannot detect active slot\n");
        return 1;
    }

    char sha_hex[65] = {0};
    char err[256] = {0};
    if (restore_init_boot_shadow(slot, force, sha_hex, sizeof(sha_hex), err, sizeof(err)) != 0) {
        fprintf(stderr, "restore-init-boot failed: %s\n", err);
        return 1;
    }

    if (!no_reload) {
        char reply[256] = {0};
        (void)send_daemon_reload(reply, sizeof(reply));
    }

    log_msg("INFO", "Restored stock init_boot%s to RO shadow baseline (sha256=%s)",
            slot_suffix(slot), sha_hex);
    printf("OK: restored stock init_boot%s to RO shadow baseline (sha256=%s)\n",
           slot_suffix(slot), sha_hex);
    return 0;
}

static int cmd_reload(void)
{
    char reply[256] = {0};
    int rc = send_daemon_reload(reply, sizeof(reply));
    if (rc == 0) {
        printf("%s\n", reply[0] ? reply : "OK reloaded");
        return 0;
    }
    if (rc == 1) {
        fprintf(stderr, "reload: daemon offline (%s)\n", PABL_SOCK_PATH);
        return 1;
    }
    fprintf(stderr, "reload failed: %s\n", reply[0] ? reply : "socket error");
    return 1;
}

static int cmd_status(void)
{
    load_config();
    int slot = detect_active_slot();
    char fp[256] = {0};
    get_build_fingerprint(fp, sizeof(fp));
    printf("Device Profile    : %s (model=%s, device_id=%s, gpt_holes=%zu, spec=%s)\n",
           g_cfg.effective_device_key, g_cfg.device_model, g_cfg.device_id,
           g_cfg.gpt_hole_count, g_cfg.gpt_holes_spec);
    printf("Active Slot       : %s\n", (slot >= 0) ? slot_suffix(slot) : "unknown");
    printf("Build Fingerprint : %s\n", fp);
    printf("Pinned Partitions :");
    if (g_cfg.pinned_count == 0) {
        printf(" (none)");
    } else {
        for (size_t i = 0; i < g_cfg.pinned_count; i++) {
            printf(" %s", g_cfg.pinned[i].part_base);
        }
    }
    printf("\n");

    char p_src[64], p_slot[32];
    read_pinned_meta(p_src, sizeof(p_src), p_slot, sizeof(p_slot));
    printf("Pinned Source     : %s (slot=%s)\n", p_src, p_slot);

    int all_pinned_ok = 1;
    for (size_t i = 0; i < g_cfg.pinned_count; i++) {
        char ppath[PATH_MAX];
        snprintf(ppath, sizeof(ppath), "%s/%s.img", PABL_PINNED_DIR, g_cfg.pinned[i].part_base);
        uint8_t sha[32];
        char err[128];
        if (access(ppath, R_OK) == 0 && read_cached_sha256_fast(ppath, sha, err, sizeof(err)) == 0) {
            char hex[65];
            pabl_sha256_hex(sha, hex);
            printf("  pinned/%-8s : OK (sha256=%.16s...)\n", g_cfg.pinned[i].part_base, hex);
        } else {
            printf("  pinned/%-8s : MISSING\n", g_cfg.pinned[i].part_base);
            all_pinned_ok = 0;
        }
        if (slot >= 0) {
            char spath[PATH_MAX];
            snprintf(spath, sizeof(spath), "%s/%s/%s.img",
                     PABL_STOCK_DIR, slot_name(slot), g_cfg.pinned[i].part_base);
            char serr[128];
            if (access(spath, R_OK) == 0 && read_cached_sha256_fast(spath, sha, serr, sizeof(serr)) == 0) {
                char hex[65];
                pabl_sha256_hex(sha, hex);
                printf("  stock/%s/%-3s : PRESENT (sha256=%.16s...)\n",
                       slot_name(slot), g_cfg.pinned[i].part_base, hex);
            } else {
                printf("  stock/%s/%-3s : MISSING\n", slot_name(slot), g_cfg.pinned[i].part_base);
            }
        }
    }
    if (slot >= 0) {
        char ibpath[PATH_MAX];
        snprintf(ibpath, sizeof(ibpath), "%s/%s/init_boot.img", PABL_STOCK_DIR, slot_name(slot));
        uint8_t ib_sha[32];
        char ierr[128];
        if (access(ibpath, R_OK) == 0 && read_cached_sha256_fast(ibpath, ib_sha, ierr, sizeof(ierr)) == 0) {
            char hex[65];
            pabl_sha256_hex(ib_sha, hex);
            printf("  stock/%s/init_boot : PRESENT (sha256=%.16s...)\n", slot_name(slot), hex);
        } else {
            printf("  stock/%s/init_boot : MISSING (will auto-archive on next OTA)\n", slot_name(slot));
        }
    }

    int boot_ok = 0;
    const char *boot_desc = "UNKNOWN";
    inspect_active_boot_state(slot, NULL, &boot_ok, &boot_desc);
    printf("Active Boot State : %s\n", boot_desc);

    uint32_t run_pabl_code = 0;
    char run_pabl_name[64] = {0};
    detect_running_pabl_version(&run_pabl_code, run_pabl_name, sizeof(run_pabl_name));
    printf("Running PABL-FB   : %s (#%u)\n", run_pabl_name, run_pabl_code);

    {
        char pinned_pabl_hex[65];
        int boot_a_pabl = probe_slot_has_pabl(NULL, "_a", NULL, NULL);
        int boot_b_pabl = probe_slot_has_pabl(NULL, "_b", NULL, NULL);
        printf("PABL-FB Slots     : boot_a=%s | boot_b=%s\n",
               boot_a_pabl ? "YES" : "NO", boot_b_pabl ? "YES" : "NO");
        if (read_pinned_pabl_hex(pinned_pabl_hex) == 0) {
            printf("Pinned PABL-FB    : OK (sha256=%.16s...)\n", pinned_pabl_hex);
        } else {
            printf("Pinned PABL-FB    : NOT SET (using active slot on OTA unless flashed)\n");
        }
    }

    {
        pabl_misc_cfg_t misc_cfg;
        int cfg_state = PABL_CFG_STATE_EMPTY;
        char cfg_err[128] = {0};
        if (read_misc_cfg_path(NULL, &misc_cfg, &cfg_state, cfg_err, sizeof(cfg_err)) != 0) {
            printf("Primary Boot OS   : UNAVAILABLE (%s)\n", cfg_err);
        } else if (cfg_state == PABL_CFG_STATE_EMPTY) {
            printf("Primary Boot OS   : Post-ABL Fastboot (default)\n");
        } else if (cfg_state == PABL_CFG_STATE_CORRUPT) {
            printf("Primary Boot OS   : CORRUPT (%s)\n", cfg_err);
        } else {
            printf("Primary Boot OS   : %s%s\n",
                   pabl_primary_boot_name(misc_cfg.primary_boot_esp),
                   (misc_cfg.one_shot_action == PABL_ONESHOT_FASTBOOT_MENU)
                       ? " [one-shot PABL-FB armed]"
                       : "");
        }
    }

    pabl_update_hint_t hint;
    int hint_state = PABL_HINT_STATE_EMPTY;
    char hint_err[128] = {0};
    if (read_misc_update_hint_path(NULL, &hint, &hint_state, hint_err, sizeof(hint_err)) != 0) {
        printf("Update Hint (misc): UNAVAILABLE (%s)\n", hint_err);
    } else if (hint_state == PABL_HINT_STATE_EMPTY) {
        printf("Update Hint (misc): NONE\n");
    } else if (hint_state == PABL_HINT_STATE_CORRUPT) {
        printf("Update Hint (misc): CORRUPT (%s)\n", hint_err);
    } else {
        int active = ((hint.flags & PABL_UPD_FLAG_ENABLED) != 0U &&
                      hint.latest_pabl_ver_code > run_pabl_code &&
                      hint.dismissed_ver_code < hint.latest_pabl_ver_code);
        printf("Update Hint (misc): %s (#%u, dismissed=#%u, active=%s)\n",
               hint.latest_pabl_ver_name, hint.latest_pabl_ver_code,
               hint.dismissed_ver_code, active ? "YES" : "NO");
    }

    if (!g_cfg.ksud_patch_ota) {
        printf("KernelSU OTA Patch: DISABLED\n");
    } else {
        char kp[PATH_MAX] = {0}, kk[64] = {0}, kerr[128] = {0};
        if (resolve_ksud_path(kp, sizeof(kp)) != 0) {
            printf("KernelSU OTA Patch: MISSING ksud binary\n");
        } else if (detect_ksud_kmi(kp, kk, sizeof(kk), kerr, sizeof(kerr)) != 0) {
            printf("KernelSU OTA Patch: KMI ERROR (%s)\n", kerr);
        } else {
            printf("KernelSU OTA Patch: ENABLED (ksud=%s, kmi=%s)\n", kp, kk);
        }
    }
    printf("InitBoot RO Shadow: %s\n",
           g_cfg.ksud_restore_init_boot ? "ENABLED (RO shadow auto-export)" : "DISABLED");

    {
        ensure_plugin_paths_init(NULL);
        pabl_plugin_desc_t plugins[PABL_MAX_PLUGINS];
        size_t pcnt = pabl_plugin_discover(&g_plugin_paths, plugins, PABL_MAX_PLUGINS);
        printf("Plugins           : %zu discovered\n", pcnt);
        for (size_t i = 0; i < pcnt; i++) {
            pabl_plugin_state_snap_t snap;
            memset(&snap, 0, sizeof(snap));
            if (!plugins[i].valid) {
                snprintf(snap.status, sizeof(snap.status), "INVALID");
                snprintf(snap.message, sizeof(snap.message), "%s", plugins[i].invalid_reason);
            } else if (pabl_plugin_read_state(&g_plugin_paths, plugins[i].id, &snap) != 0) {
                snprintf(snap.status, sizeof(snap.status), "IDLE");
            }
            printf("  plugin/%-18s : %s [%s, prio=%d, state=%s%s%s]\n",
                   plugins[i].id,
                   plugins[i].enabled ? "ENABLED" : "DISABLED",
                   pabl_plugin_source_name(plugins[i].source),
                   plugins[i].priority,
                   snap.status,
                   snap.message[0] ? ": " : "",
                   snap.message[0] ? snap.message : "");
        }
    }

    char clean_reason[128] = "unknown";
    int stock_clean = (slot >= 0) ? is_stock_baseline_clean(slot, clean_reason, sizeof(clean_reason)) : 0;
    printf("Stock Baseline    : %s\n", clean_reason);
    char last_err[160] = {0};
    if (read_last_error(last_err, sizeof(last_err)) == 0) {
        printf("Last Error        : %s\n", last_err);
    }

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    int alive = 0;
    int ue_hooked = 0;
    int ue_pid = -1;
    int ue_global_mnt = 0;
    int holes_ready = -1;
    unsigned long loops = 0;
    char lun4[128] = "unknown";
    if (fd >= 0) {
        struct sockaddr_un addr;
        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", PABL_SOCK_PATH);
        if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
            (void)write(fd, "UE_STATUS\n", 10);
            char resp[256] = {0};
            ssize_t n = read(fd, resp, sizeof(resp) - 1);
            if (n > 0) {
                resp[n] = '\0';
                if (strncmp(resp, "OK ", 3) == 0) {
                    alive = 1;
                    int parsed = sscanf(
                        resp,
                        "OK hooked=%d pid=%d global_mount=%d holes_ready=%d loops=%lu lun4=%127s",
                        &ue_hooked, &ue_pid, &ue_global_mnt, &holes_ready, &loops, lun4);
                    if (parsed < 4) {
                        holes_ready = -1;
                    }
                } else if (strncmp(resp, "ERR", 3) == 0) {
                    alive = 1;
                }
            }
        }
        close(fd);
    }

    int leaked_mount = ue_global_mnt;
    {
        FILE *mfp = fopen("/proc/self/mountinfo", "r");
        if (mfp) {
            char mline[1024];
            while (fgets(mline, sizeof(mline), mfp)) {
                if (strstr(mline, " " PABL_SYS_UE_PATH " ") != NULL ||
                    strstr(mline, PABL_RUN_DIR) != NULL) {
                    leaked_mount = 1;
                    break;
                }
            }
            fclose(mfp);
        }
    }

    if (!alive) {
        printf("Shadow Devices    : UNKNOWN (daemon offline)\n");
    } else if (holes_ready == 1 && strcmp(lun4, "none") == 0) {
        printf("Shadow Devices    : READY (loops=%lu, gpt_holes=none)\n", loops);
    } else if (holes_ready == 1) {
        printf("Shadow Devices    : READY (loops=%lu, lun4=%s)\n", loops, lun4);
    } else if (holes_ready == 0) {
        printf("Shadow Devices    : NOT READY (setup failed, loops=%lu, lun4=%s; MIGRATE fail-closed)\n",
               loops, lun4);
    } else {
        printf("Shadow Devices    : UNKNOWN (daemon does not report holes_ready)\n");
    }

    int hook_ready = (alive && ue_hooked && ue_pid > 1);
    int shadow_ready = (alive && holes_ready == 1);

    if (!all_pinned_ok) {
        printf("Full OTA Ready    : NOT READY (run capture-pinned)\n");
    } else if (!alive) {
        printf("Full OTA Ready    : NOT READY (daemon offline)\n");
    } else if (!shadow_ready) {
        printf("Full OTA Ready    : NOT READY (%s)\n",
               (holes_ready == 0) ? "shadow loop setup failed" : "shadow device status unknown");
    } else if (!hook_ready) {
        printf("Full OTA Ready    : PENDING (update_engine hook not active yet)\n");
    } else {
        printf("Full OTA Ready    : READY (self-heals target slot to CLEAN)\n");
    }

    if (!all_pinned_ok || !stock_clean || !boot_ok) {
        printf("Incr OTA Ready    : NOT READY (requires CLEAN stock abl/xbl + lossless boot; 1 Full OTA self-heals)\n");
    } else if (!alive) {
        printf("Incr OTA Ready    : NOT READY (daemon offline)\n");
    } else if (!shadow_ready) {
        printf("Incr OTA Ready    : NOT READY (%s)\n",
               (holes_ready == 0) ? "shadow loop setup failed" : "shadow device status unknown");
    } else if (!hook_ready) {
        printf("Incr OTA Ready    : PENDING (update_engine hook not active yet)\n");
    } else {
        printf("Incr OTA Ready    : READY\n");
    }

    printf("Daemon Socket     : %s\n", alive ? "ONLINE" : "OFFLINE");
    if (!alive) {
        printf("UpdateEngine Hook : INACTIVE (daemon offline, global_mount=%s)\n",
               leaked_mount ? "LEAKED" : "CLEAN");
    } else if (ue_hooked && ue_pid > 1) {
        printf("UpdateEngine Hook : ACTIVE (pid=%d, global_mount=%s, mode=transient-no-metamodule)\n",
               ue_pid, leaked_mount ? "LEAKED" : "CLEAN");
    } else {
        printf("UpdateEngine Hook : PENDING (global_mount=%s, mode=transient-no-metamodule)\n",
               leaked_mount ? "LEAKED" : "CLEAN");
    }
    return 0;
}

static int cmd_fetch_url(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr,
                "Usage: %s fetch-url <url> <--out <path>|--stdout> [--sha256 <64hex>] "
                "[--min-size <bytes>] [--max-size <bytes>] [--timeout <sec>] "
                "[--ca-file <path>] [--ca-dir <dir>] [--no-curl] [--json]\n",
                argv[0]);
        return 1;
    }

    pabl_http_fetch_opts_t opts;
    memset(&opts, 0, sizeof(opts));
    opts.url = argv[2];
    opts.timeout_sec = 120;
    int use_stdout = 0;
    int json_out = 0;

    for (int i = 3; i < argc; i++) {
        if (strcmp(argv[i], "--out") == 0 && i + 1 < argc) {
            opts.out_path = argv[++i];
        } else if (strcmp(argv[i], "--stdout") == 0) {
            use_stdout = 1;
        } else if (strcmp(argv[i], "--sha256") == 0 && i + 1 < argc) {
            opts.expected_sha256 = argv[++i];
        } else if (strcmp(argv[i], "--min-size") == 0 && i + 1 < argc) {
            char *endp = NULL;
            errno = 0;
            unsigned long long v = strtoull(argv[++i], &endp, 10);
            if (errno != 0 || !endp || *endp != '\0') {
                fprintf(stderr, "fetch-url: invalid --min-size\n");
                return 1;
            }
            opts.min_size = (uint64_t)v;
        } else if (strcmp(argv[i], "--max-size") == 0 && i + 1 < argc) {
            char *endp = NULL;
            errno = 0;
            unsigned long long v = strtoull(argv[++i], &endp, 10);
            if (errno != 0 || !endp || *endp != '\0') {
                fprintf(stderr, "fetch-url: invalid --max-size\n");
                return 1;
            }
            opts.max_size = (uint64_t)v;
        } else if (strcmp(argv[i], "--timeout") == 0 && i + 1 < argc) {
            char *endp = NULL;
            errno = 0;
            long v = strtol(argv[++i], &endp, 10);
            if (errno != 0 || !endp || *endp != '\0' || v <= 0 || v > 3600) {
                fprintf(stderr, "fetch-url: invalid --timeout (expected 1..3600)\n");
                return 1;
            }
            opts.timeout_sec = (int)v;
        } else if (strcmp(argv[i], "--ca-file") == 0 && i + 1 < argc) {
            opts.ca_file = argv[++i];
        } else if (strcmp(argv[i], "--ca-dir") == 0 && i + 1 < argc) {
            opts.ca_dir = argv[++i];
        } else if (strcmp(argv[i], "--no-curl") == 0) {
            opts.disable_curl = 1;
        } else if (strcmp(argv[i], "--json") == 0) {
            json_out = 1;
        } else {
            fprintf(stderr, "fetch-url: unknown option %s\n", argv[i]);
            return 1;
        }
    }

    if ((opts.out_path && use_stdout) || (!opts.out_path && !use_stdout)) {
        fprintf(stderr, "fetch-url: specify exactly one of --out <path> or --stdout\n");
        return 1;
    }
    if (json_out && use_stdout) {
        fprintf(stderr, "fetch-url: --json cannot be combined with --stdout\n");
        return 1;
    }
    if (opts.max_size > 0 && opts.min_size > opts.max_size) {
        fprintf(stderr, "fetch-url: --min-size cannot exceed --max-size\n");
        return 1;
    }
    if (opts.expected_sha256) {
        uint8_t dummy[32];
        if (parse_hex_sha256(opts.expected_sha256, dummy) != 0) {
            fprintf(stderr, "fetch-url: invalid --sha256 (expected 64 hex chars)\n");
            return 1;
        }
    }

    pabl_http_fetch_result_t res;
    char err[512] = {0};
    if (pabl_http_fetch_url(&opts, &res, err, sizeof(err)) != 0) {
        fprintf(stderr, "fetch-url: %s\n", err[0] ? err : "download failed");
        return 1;
    }

    if (use_stdout) {
        size_t off = 0;
        while (off < (size_t)res.bytes) {
            ssize_t w = write(STDOUT_FILENO, res.buf + off, (size_t)res.bytes - off);
            if (w < 0) {
                if (errno == EINTR) continue;
                fprintf(stderr, "fetch-url: write stdout failed: %s\n", strerror(errno));
                free(res.buf);
                return 1;
            }
            off += (size_t)w;
        }
        free(res.buf);
        return 0;
    }

    if (json_out) {
        printf("{\"size\":%llu,\"sha256\":", (unsigned long long)res.bytes);
        print_json_escaped(res.sha256_hex);
        printf(",\"engine\":");
        print_json_escaped(res.engine);
        printf("}\n");
    } else {
        printf("OK size=%llu sha256=%s engine=%s\n",
               (unsigned long long)res.bytes, res.sha256_hex, res.engine);
    }
    return 0;
}

static int connect_unix_sock_with_timeout(const char *sock_path, int timeout_sec)
{
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct timeval tv;
    tv.tv_sec = timeout_sec;
    tv.tv_usec = 0;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        int saved = errno;
        close(fd);
        errno = saved;
        return -1;
    }
    return fd;
}

static int verify_pid_is_pabld(pid_t pid, const char *proc_root)
{
    if (pid <= 1) return 0;
    const char *proot = (proc_root && proc_root[0]) ? proc_root : "/proc";
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/%d/comm", proot, (int)pid);
    FILE *fp = fopen(path, "r");
    if (fp) {
        char buf[128] = {0};
        if (fgets(buf, sizeof(buf), fp)) {
            fclose(fp);
            if (strstr(buf, "pabld") != NULL) return 1;
        } else {
            fclose(fp);
        }
    }
    snprintf(path, sizeof(path), "%s/%d/cmdline", proot, (int)pid);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        char buf[512];
        ssize_t n = read(fd, buf, sizeof(buf) - 1);
        close(fd);
        if (n > 0) {
            for (ssize_t i = 0; i < n; i++) {
                if (buf[i] == '\0') buf[i] = ' ';
            }
            buf[n] = '\0';
            if (strstr(buf, "pabld") != NULL) return 1;
        }
    }
    return 0;
}

static int cmd_ota_check(int argc, char **argv)
{
    const char *sock_path = PABL_SOCK_PATH;
    const char *proc_root = "/proc";
    const char *boot_id_file = PABL_KERNEL_BOOT_ID_PATH;
    const char *completed_file = PABL_UE_PREF_BOOT_ID_PATH;
    pid_t ue_pid = -1;
    int no_daemon = 0;

    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--sock") == 0 && i + 1 < argc) {
            sock_path = argv[++i];
        } else if (strcmp(argv[i], "--ue-pid") == 0 && i + 1 < argc) {
            char *endp = NULL;
            errno = 0;
            long v = strtol(argv[++i], &endp, 10);
            if (errno != 0 || !endp || *endp != '\0' || v <= 0) {
                fprintf(stderr, "ota-check: invalid --ue-pid\n");
                return 1;
            }
            ue_pid = (pid_t)v;
        } else if (strcmp(argv[i], "--proc-root") == 0 && i + 1 < argc) {
            proc_root = argv[++i];
        } else if (strcmp(argv[i], "--boot-id-file") == 0 && i + 1 < argc) {
            boot_id_file = argv[++i];
        } else if (strcmp(argv[i], "--completed-boot-id-file") == 0 && i + 1 < argc) {
            completed_file = argv[++i];
        } else if (strcmp(argv[i], "--no-daemon") == 0) {
            no_daemon = 1;
        } else {
            fprintf(stderr, "ota-check: unknown option '%s'\n", argv[i]);
            return 1;
        }
    }

    if (check_ota_completed_this_boot(boot_id_file, completed_file)) {
        printf("BUSY ota_completed_pending_reboot\n");
        return 2;
    }

    if (!no_daemon) {
        int fd = connect_unix_sock_with_timeout(sock_path, 5);
        if (fd >= 0) {
            if (write(fd, "OTA_BUSY\n", 9) == 9) {
                char resp[384] = {0};
                ssize_t n = read(fd, resp, sizeof(resp) - 1);
                if (n > 0) {
                    resp[n] = '\0';
                    char *t = trim_ws(resp);
                    if (strncmp(t, "BUSY ", 5) == 0) {
                        close(fd);
                        printf("%s\n", t);
                        return 2;
                    }
                }
            }
            close(fd);
        }
    }

#ifdef __ANDROID__
    if (ue_pid <= 1) {
        static const char *const svcs[] = {
            "update_engine",
            "update_engine_resident",
            "update_engine_lazy",
        };
        for (size_t i = 0; i < sizeof(svcs) / sizeof(svcs[0]); i++) {
            ue_pid = find_service_pid(svcs[i], "update_engine", 1);
            if (ue_pid > 1) break;
        }
    }
#endif

    char reason[256] = {0};
    if (check_proc_ue_busy(proc_root, ue_pid, reason, sizeof(reason))) {
        printf("BUSY %s\n", reason);
        return 2;
    }

    printf("OK idle\n");
    return 0;
}

static int is_pid_exited(pid_t pid)
{
    if (pid <= 1) return 1;
    if (kill(pid, 0) != 0 && errno == ESRCH) {
        return 1;
    }
    char stat_path[64];
    snprintf(stat_path, sizeof(stat_path), "/proc/%d/stat", (int)pid);
    FILE *fp = fopen(stat_path, "r");
    if (!fp) {
        return (kill(pid, 0) != 0 && errno == ESRCH) ? 1 : 0;
    }
    char buf[512];
    if (fgets(buf, sizeof(buf), fp)) {
        fclose(fp);
        char *rp = strrchr(buf, ')');
        if (rp && rp[1] == ' ') {
            char st = rp[2];
            if (st == 'Z' || st == 'X' || st == 'x') {
                return 1;
            }
        }
        return 0;
    }
    fclose(fp);
    return 0;
}

static int cmd_stop_daemon(int argc, char **argv)
{
    const char *sock_path = PABL_SOCK_PATH;
    const char *pid_file = PABL_PID_PATH;
    int timeout_ms = 5000;

    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--sock") == 0 && i + 1 < argc) {
            sock_path = argv[++i];
        } else if (strcmp(argv[i], "--pid-file") == 0 && i + 1 < argc) {
            pid_file = argv[++i];
        } else if (strcmp(argv[i], "--timeout-ms") == 0 && i + 1 < argc) {
            char *endp = NULL;
            errno = 0;
            long v = strtol(argv[++i], &endp, 10);
            if (errno != 0 || !endp || *endp != '\0' || v < 100 || v > 30000) {
                fprintf(stderr, "stop-daemon: invalid --timeout-ms (expected 100..30000)\n");
                return 1;
            }
            timeout_ms = (int)v;
        } else {
            fprintf(stderr, "stop-daemon: unknown option '%s'\n", argv[i]);
            return 1;
        }
    }

    pid_t pid = -1;
    int peer_verified = 0;
    {
        char pbuf[64] = {0};
        if (read_trimmed_line_file(pid_file, pbuf, sizeof(pbuf)) == 0) {
            long v = strtol(pbuf, NULL, 10);
            if (v > 1) pid = (pid_t)v;
        }
    }

    int sock_sent = 0;
    int sock_err = ENOENT;
    int fd = connect_unix_sock_with_timeout(sock_path, 2);
    if (fd >= 0) {
        struct ucred cred;
        socklen_t clen = sizeof(cred);
        if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &clen) == 0 && cred.pid > 1) {
            pid = cred.pid;
            peer_verified = 1;
        }
        if (write(fd, "SHUTDOWN\n", 9) == 9) {
            char resp[256] = {0};
            ssize_t n = read(fd, resp, sizeof(resp) - 1);
            if (n > 0) {
                resp[n] = '\0';
                char *t = trim_ws(resp);
                if (strncmp(t, "OK", 2) == 0) {
                    sock_sent = 1;
                }
            }
        }
        close(fd);
    } else {
        sock_err = errno;
    }

    if (!sock_sent && pid > 1 && kill(pid, 0) == 0) {
        if (peer_verified || verify_pid_is_pabld(pid, "/proc")) {
            (void)kill(pid, SIGTERM);
        } else {
            fprintf(stderr, "stop-daemon: pid %d is not verified as pabld; refusing signal\n", (int)pid);
            return 1;
        }
    }

    if (pid <= 1) {
        if (access(sock_path, F_OK) != 0 || sock_err == ENOENT || sock_err == ECONNREFUSED) {
            unlink(pid_file);
            unlink(sock_path);
            printf("OK already_stopped\n");
            return 0;
        }
        fprintf(stderr, "stop-daemon: daemon socket active but pid unknown\n");
        return 1;
    }

    int dead = 0;
    int64_t deadline = posix_monotonic_now_ms() + timeout_ms;
    while (posix_monotonic_now_ms() < deadline) {
        if (is_pid_exited(pid)) {
            dead = 1;
            break;
        }
        usleep(50000);
    }

    if (!dead && !is_pid_exited(pid)) {
        if (peer_verified || verify_pid_is_pabld(pid, "/proc")) {
            (void)kill(pid, SIGKILL);
        }
        int64_t kill_deadline = posix_monotonic_now_ms() + 1000;
        while (posix_monotonic_now_ms() < kill_deadline) {
            if (is_pid_exited(pid)) {
                dead = 1;
                break;
            }
            usleep(50000);
        }
    }

    if (dead || is_pid_exited(pid)) {
        unlink(sock_path);
        unlink(pid_file);
        printf("OK stopped pid=%d\n", (int)pid);
        return 0;
    }

    fprintf(stderr, "stop-daemon: timed out waiting for pid %d to exit\n", (int)pid);
    return 1;
}

static int cmd_wait_ready(int argc, char **argv)
{
    const char *sock_path = PABL_SOCK_PATH;
    int timeout_ms = 10000;
    int require_hook = 0;

    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--sock") == 0 && i + 1 < argc) {
            sock_path = argv[++i];
        } else if (strcmp(argv[i], "--timeout-ms") == 0 && i + 1 < argc) {
            char *endp = NULL;
            errno = 0;
            long v = strtol(argv[++i], &endp, 10);
            if (errno != 0 || !endp || *endp != '\0' || v < 100 || v > 30000) {
                fprintf(stderr, "wait-ready: invalid --timeout-ms (expected 100..30000)\n");
                return 1;
            }
            timeout_ms = (int)v;
        } else if (strcmp(argv[i], "--require-hook") == 0) {
            require_hook = 1;
        } else {
            fprintf(stderr, "wait-ready: unknown option '%s'\n", argv[i]);
            return 1;
        }
    }

    char last[256] = "offline";
    int64_t deadline = posix_monotonic_now_ms() + timeout_ms;
    for (;;) {
        int fd = connect_unix_sock_with_timeout(sock_path, 1);
        if (fd >= 0) {
            if (write(fd, "UE_STATUS\n", 10) == 10) {
                char resp[256] = {0};
                ssize_t n = read(fd, resp, sizeof(resp) - 1);
                if (n > 0) {
                    resp[n] = '\0';
                    char *t = trim_ws(resp);
                    snprintf(last, sizeof(last), "%s", t);
                    int hooked = 0, pid = -1, gmnt = 0, holes_ready = -1;
                    int parsed = sscanf(
                        t,
                        "OK hooked=%d pid=%d global_mount=%d holes_ready=%d",
                        &hooked, &pid, &gmnt, &holes_ready);
                    if (parsed >= 4 && holes_ready == 1 &&
                        (!require_hook || (hooked == 1 && pid > 1))) {
                        close(fd);
                        printf("%s\n", t);
                        return 0;
                    }
                }
            }
            close(fd);
        } else {
            snprintf(last, sizeof(last), "offline");
        }

        if (posix_monotonic_now_ms() >= deadline) {
            break;
        }
        usleep(100000);
    }

    fprintf(stderr, "wait-ready: timed out after %d ms (last=%s)\n", timeout_ms, last);
    return 1;
}

static int parse_ctl_fd_from_env(void)
{
    const char *s = getenv("PABL_CTL_FD");
    if (!s || !s[0]) return -1;
    char *end = NULL;
    long fd = strtol(s, &end, 10);
    if (!end || *end != '\0' || fd < 3 || fd > 1024) return -1;
    if (fcntl((int)fd, F_GETFD) < 0) return -1;
    return (int)fd;
}

static int write_ctl_line(int fd, const char *line)
{
    size_t len = strlen(line);
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, line + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        off += (size_t)n;
    }
    return 0;
}

static int cmd_notify_boot_completed(int argc, char **argv)
{
    const char *sock_path = PABL_SOCK_PATH;
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--sock") == 0 && i + 1 < argc) {
            sock_path = argv[++i];
        } else {
            fprintf(stderr, "Usage: %s notify-boot-completed [--sock <path>]\n", argv[0]);
            return 1;
        }
    }
    int fd = connect_unix_sock_with_timeout(sock_path, 3);
    if (fd < 0) {
        return 1;
    }
    const char *req = "BOOT_COMPLETED\n";
    (void)write(fd, req, strlen(req));
    char resp[128] = {0};
    ssize_t n = read(fd, resp, sizeof(resp) - 1);
    close(fd);
    return (n > 0 && strncmp(resp, "OK", 2) == 0) ? 0 : 1;
}

static int cmd_report(int argc, char **argv)
{
    const char *level = "info";
    const char *action = NULL;
    const char *code = "PLUGIN_MSG";
    const char *plugin_id = getenv("PABL_PLUGIN_ID");
    const char *event_name = getenv("PABL_EVENT");
    const char *tx_id = getenv("PABL_TX_ID");
    const char *sock_path = PABL_SOCK_PATH;
    char msg[512] = {0};

    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--level") == 0 && i + 1 < argc) {
            level = argv[++i];
        } else if (strcmp(argv[i], "--action") == 0 && i + 1 < argc) {
            action = argv[++i];
        } else if (strcmp(argv[i], "--code") == 0 && i + 1 < argc) {
            code = argv[++i];
        } else if (strcmp(argv[i], "--plugin") == 0 && i + 1 < argc) {
            plugin_id = argv[++i];
        } else if (strcmp(argv[i], "--event") == 0 && i + 1 < argc) {
            event_name = argv[++i];
        } else if (strcmp(argv[i], "--sock") == 0 && i + 1 < argc) {
            sock_path = argv[++i];
        } else if (argv[i][0] == '-' && argv[i][1] == '-') {
            fprintf(stderr, "report: unknown option '%s'\n", argv[i]);
            return 1;
        } else {
            if (msg[0]) {
                size_t cur = strlen(msg);
                if (cur + 1 < sizeof(msg)) {
                    msg[cur] = ' ';
                    msg[cur + 1] = '\0';
                }
            }
            size_t cur = strlen(msg);
            snprintf(msg + cur, sizeof(msg) - cur, "%s", argv[i]);
        }
    }

    if (strcmp(level, "info") != 0 && strcmp(level, "warn") != 0 &&
        strcmp(level, "error") != 0 && strcmp(level, "clear") != 0) {
        fprintf(stderr, "report: invalid --level '%s'\n", level);
        return 1;
    }
    if (!action) {
        action = (strcmp(level, "error") == 0) ? "abort" : "continue";
    }
    if (strcmp(action, "continue") != 0 && strcmp(action, "abort") != 0) {
        fprintf(stderr, "report: invalid --action '%s'\n", action);
        return 1;
    }
    if (!pabl_plugin_code_valid(code)) {
        fprintf(stderr, "report: invalid --code '%s'\n", code);
        return 1;
    }

    char clean_msg[256] = {0};
    pabl_plugin_sanitize_line(msg, clean_msg, sizeof(clean_msg));

    int ctl_fd = parse_ctl_fd_from_env();
    if (ctl_fd >= 0) {
        char line[PABL_PLUGIN_CTL_MAX_LINE];
        snprintf(line, sizeof(line), "REPORT level=%s action=%s code=%s msg=%s\n",
                 level, action, code, clean_msg);
        if (write_ctl_line(ctl_fd, line) != 0) {
            fprintf(stderr, "report: write PABL_CTL_FD failed: %s\n", strerror(errno));
            return 1;
        }
        return 0;
    }

    if (!plugin_id || !pabl_plugin_id_valid(plugin_id)) {
        fprintf(stderr, "report: missing --plugin (or PABL_PLUGIN_ID) outside hook context\n");
        return 1;
    }
    int fd = connect_unix_sock_with_timeout(sock_path, 5);
    if (fd < 0) {
        fprintf(stderr, "report: cannot connect %s: %s\n", sock_path, strerror(errno));
        return 1;
    }
    char req[768];
    snprintf(req, sizeof(req), "PLUGIN_REPORT %s %s %s %s %s %s %s\n",
             (tx_id && tx_id[0]) ? tx_id : "external",
             plugin_id,
             (event_name && event_name[0]) ? event_name : "external",
             level, action, code, clean_msg);
    (void)write(fd, req, strlen(req));
    char resp[128] = {0};
    ssize_t n = read(fd, resp, sizeof(resp) - 1);
    close(fd);
    if (n > 0 && strncmp(resp, "OK", 2) == 0) {
        return 0;
    }
    fprintf(stderr, "report: daemon rejected report (%s)\n", resp[0] ? resp : "no reply");
    return 1;
}

static int cmd_heartbeat(int argc, char **argv)
{
    char stage[128] = {0};
    for (int i = 2; i < argc; i++) {
        if (stage[0]) {
            size_t cur = strlen(stage);
            if (cur + 1 < sizeof(stage)) {
                stage[cur] = ' ';
                stage[cur + 1] = '\0';
            }
        }
        size_t cur = strlen(stage);
        snprintf(stage + cur, sizeof(stage) - cur, "%s", argv[i]);
    }
    int ctl_fd = parse_ctl_fd_from_env();
    if (ctl_fd < 0) return 0;
    char clean[128] = {0};
    pabl_plugin_sanitize_line(stage, clean, sizeof(clean));
    char line[256];
    snprintf(line, sizeof(line), "HEARTBEAT stage=%s\n", clean);
    return (write_ctl_line(ctl_fd, line) == 0) ? 0 : 1;
}

static int cmd_shadow_add(int argc, char **argv)
{
    const char *part = NULL;
    const char *file = NULL;
    const char *ctx = "auto";
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--part") == 0 && i + 1 < argc) {
            part = argv[++i];
        } else if (strcmp(argv[i], "--file") == 0 && i + 1 < argc) {
            file = argv[++i];
        } else if (strcmp(argv[i], "--ctx") == 0 && i + 1 < argc) {
            ctx = argv[++i];
        } else {
            fprintf(stderr, "Usage: %s shadow-add --part <base> --file <path> [--ctx <selinux_ctx>]\n",
                    argv[0]);
            return 1;
        }
    }
    if (!part || !file || !pabl_plugin_part_name_valid(part)) {
        fprintf(stderr, "shadow-add: valid --part and --file are required\n");
        return 1;
    }
    int ctl_fd = parse_ctl_fd_from_env();
    if (ctl_fd < 0) {
        fprintf(stderr, "shadow-add: must be called inside a shadow_prepare hook (PABL_CTL_FD missing)\n");
        return 1;
    }
    char clean_path[PATH_MAX];
    char clean_ctx[96];
    pabl_plugin_sanitize_line(file, clean_path, sizeof(clean_path));
    pabl_plugin_sanitize_line(ctx, clean_ctx, sizeof(clean_ctx));
    char line[PABL_PLUGIN_CTL_MAX_LINE];
    snprintf(line, sizeof(line), "SHADOW_ADD part=%s ctx=%s path=%s\n",
             part, clean_ctx[0] ? clean_ctx : "auto", clean_path);
    return (write_ctl_line(ctl_fd, line) == 0) ? 0 : 1;
}

static int cmd_plugin_meta(int argc, char **argv)
{
    const char *key = NULL;
    const char *val = "";
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--key") == 0 && i + 1 < argc) {
            key = argv[++i];
        } else if (strcmp(argv[i], "--val") == 0 && i + 1 < argc) {
            val = argv[++i];
        } else {
            fprintf(stderr, "Usage: %s plugin-meta --key <k> --val <v>\n", argv[0]);
            return 1;
        }
    }
    if (!key || !key[0]) {
        fprintf(stderr, "plugin-meta: --key is required\n");
        return 1;
    }
    int ctl_fd = parse_ctl_fd_from_env();
    if (ctl_fd < 0) return 0;
    char kclean[48], vclean[192];
    pabl_plugin_sanitize_line(key, kclean, sizeof(kclean));
    pabl_plugin_sanitize_line(val, vclean, sizeof(vclean));
    char line[320];
    snprintf(line, sizeof(line), "META key=%s val=%s\n", kclean, vclean);
    return (write_ctl_line(ctl_fd, line) == 0) ? 0 : 1;
}

static int resolve_slot_arg_ex(const char *spec, int *out_slot, int *out_active_slot)
{
    int active = -1;
    const char *env_act = getenv("PABL_ACTIVE_SLOT");
    if (env_act && strcmp(env_act, "a") == 0) active = 0;
    else if (env_act && strcmp(env_act, "b") == 0) active = 1;
    else active = detect_active_slot();

    if (out_active_slot) *out_active_slot = active;
    if (!spec || !spec[0]) return -1;

    if (strcmp(spec, "a") == 0 || strcmp(spec, "_a") == 0 || strcmp(spec, "0") == 0) {
        if (out_slot) *out_slot = 0;
        return 0;
    }
    if (strcmp(spec, "b") == 0 || strcmp(spec, "_b") == 0 || strcmp(spec, "1") == 0) {
        if (out_slot) *out_slot = 1;
        return 0;
    }
    if (strcmp(spec, "active") == 0) {
        if (active != 0 && active != 1) return -1;
        if (out_slot) *out_slot = active;
        return 0;
    }
    if (strcmp(spec, "target") == 0) {
        const char *env_tgt = getenv("PABL_TARGET_SLOT");
        if (env_tgt && strcmp(env_tgt, "a") == 0) {
            if (out_slot) *out_slot = 0;
            return 0;
        }
        if (env_tgt && strcmp(env_tgt, "b") == 0) {
            if (out_slot) *out_slot = 1;
            return 0;
        }
        if (active != 0 && active != 1) return -1;
        if (out_slot) *out_slot = 1 - active;
        return 0;
    }
    return -1;
}

static int resolve_block_target(const char *part,
                                const char *slot_spec,
                                const char *dev_override,
                                int allow_active_write,
                                int is_write,
                                char *out_dev,
                                size_t out_sz,
                                char *err,
                                size_t err_sz)
{
    int slot = -1;
    int active = -1;
    if (resolve_slot_arg_ex(slot_spec, &slot, &active) != 0) {
        snprintf(err, err_sz, "invalid or unresolvable slot '%s'", slot_spec ? slot_spec : "");
        return -1;
    }
    if (is_write && active >= 0 && slot == active && !allow_active_write) {
        snprintf(err, err_sz, "refusing to modify active slot %s without --allow-active-slot",
                 slot_suffix(slot));
        return -1;
    }
    if (dev_override && dev_override[0]) {
        snprintf(out_dev, out_sz, "%s", dev_override);
        return 0;
    }
    if (!part || !pabl_plugin_part_name_valid(part)) {
        snprintf(err, err_sz, "invalid partition base name '%s'", part ? part : "");
        return -1;
    }
    char part_slot[64];
    snprintf(part_slot, sizeof(part_slot), "%s%s", part, slot_suffix(slot));
    if (resolve_real_part_dev(part_slot, out_dev, out_sz) != 0) {
        snprintf(err, err_sz, "cannot resolve partition '%s'", part_slot);
        return -1;
    }
    return 0;
}

static int cmd_block_backup(int argc, char **argv)
{
    const char *part = NULL;
    const char *slot_spec = NULL;
    const char *out_path = NULL;
    const char *dev_override = NULL;
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--part") == 0 && i + 1 < argc) part = argv[++i];
        else if (strcmp(argv[i], "--slot") == 0 && i + 1 < argc) slot_spec = argv[++i];
        else if (strcmp(argv[i], "--out") == 0 && i + 1 < argc) out_path = argv[++i];
        else if (strcmp(argv[i], "--dev") == 0 && i + 1 < argc) dev_override = argv[++i];
        else {
            fprintf(stderr, "Usage: %s block-backup --part <base> --slot <a|b|active|target> --out <path> [--dev <path>]\n",
                    argv[0]);
            return 1;
        }
    }
    if (!slot_spec || !out_path || (!part && !dev_override)) {
        fprintf(stderr, "block-backup: --part, --slot and --out are required\n");
        return 1;
    }
    char dev[PATH_MAX], err[256] = {0};
    if (resolve_block_target(part, slot_spec, dev_override, 1, 0,
                             dev, sizeof(dev), err, sizeof(err)) != 0) {
        fprintf(stderr, "block-backup: %s\n", err);
        return 1;
    }
    if (atomic_backup_partition(dev, out_path, err, sizeof(err)) != 0) {
        fprintf(stderr, "block-backup: %s\n", err);
        return 1;
    }
    printf("OK: backed up %s -> %s\n", dev, out_path);
    return 0;
}

static int cmd_block_write(int argc, char **argv)
{
    const char *part = NULL;
    const char *slot_spec = NULL;
    const char *in_path = NULL;
    const char *sha_hex = NULL;
    const char *dev_override = NULL;
    int allow_active = 0;
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--part") == 0 && i + 1 < argc) part = argv[++i];
        else if (strcmp(argv[i], "--slot") == 0 && i + 1 < argc) slot_spec = argv[++i];
        else if (strcmp(argv[i], "--in") == 0 && i + 1 < argc) in_path = argv[++i];
        else if (strcmp(argv[i], "--sha256") == 0 && i + 1 < argc) sha_hex = argv[++i];
        else if (strcmp(argv[i], "--dev") == 0 && i + 1 < argc) dev_override = argv[++i];
        else if (strcmp(argv[i], "--allow-active-slot") == 0) allow_active = 1;
        else if (strcmp(argv[i], "--pad-zero") == 0) { /* write_file_to_block_verified always pads */ }
        else {
            fprintf(stderr, "Usage: %s block-write --part <base> --slot <a|b|active|target> --in <path> [--sha256 <64hex>] [--pad-zero] [--allow-active-slot] [--dev <path>]\n",
                    argv[0]);
            return 1;
        }
    }
    if (!slot_spec || !in_path || (!part && !dev_override)) {
        fprintf(stderr, "block-write: --part, --slot and --in are required\n");
        return 1;
    }
    char dev[PATH_MAX], err[256] = {0};
    if (resolve_block_target(part, slot_spec, dev_override, allow_active, 1,
                             dev, sizeof(dev), err, sizeof(err)) != 0) {
        fprintf(stderr, "block-write: %s\n", err);
        return 1;
    }
    uint8_t src_sha[32];
    if (hash_path_sha256(in_path, src_sha, err, sizeof(err)) != 0) {
        fprintf(stderr, "block-write: %s\n", err);
        return 1;
    }
    if (sha_hex && sha_hex[0]) {
        uint8_t exp_sha[32];
        if (parse_hex_sha256(sha_hex, exp_sha) != 0) {
            fprintf(stderr, "block-write: invalid --sha256 hex\n");
            return 1;
        }
        if (memcmp(src_sha, exp_sha, 32) != 0) {
            fprintf(stderr, "block-write: input sha256 does not match --sha256\n");
            return 1;
        }
    }
    if (write_file_to_block_verified(in_path, dev, src_sha, err, sizeof(err)) != 0) {
        fprintf(stderr, "block-write: %s\n", err);
        return 1;
    }
    char hex[65];
    pabl_sha256_hex(src_sha, hex);
    printf("OK: wrote & verified %s -> %s (sha256=%s)\n", in_path, dev, hex);
    return 0;
}

static int cmd_block_exec_rw(int argc, char **argv)
{
    const char *part = NULL;
    const char *slot_spec = NULL;
    const char *dev_override = NULL;
    int allow_active = 0;
    int cmd_idx = -1;
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--") == 0) {
            cmd_idx = i + 1;
            break;
        } else if (strcmp(argv[i], "--part") == 0 && i + 1 < argc) part = argv[++i];
        else if (strcmp(argv[i], "--slot") == 0 && i + 1 < argc) slot_spec = argv[++i];
        else if (strcmp(argv[i], "--dev") == 0 && i + 1 < argc) dev_override = argv[++i];
        else if (strcmp(argv[i], "--allow-active-slot") == 0) allow_active = 1;
        else {
            fprintf(stderr, "Usage: %s block-exec-rw --part <base> --slot <a|b|active|target> [--allow-active-slot] [--dev <path>] -- <cmd> [args...]\n",
                    argv[0]);
            return 1;
        }
    }
    if (!slot_spec || cmd_idx < 0 || cmd_idx >= argc || (!part && !dev_override)) {
        fprintf(stderr, "block-exec-rw: --part, --slot and '-- <cmd>' are required\n");
        return 1;
    }
    char dev[PATH_MAX], err[256] = {0};
    if (resolve_block_target(part, slot_spec, dev_override, allow_active, 1,
                             dev, sizeof(dev), err, sizeof(err)) != 0) {
        fprintf(stderr, "block-exec-rw: %s\n", err);
        return 1;
    }

    int had_fro = 0, old_fro = 0, old_blkro = 0;
    prepare_block_rw(dev, &had_fro, &old_fro, &old_blkro);

    pid_t pid = fork();
    if (pid < 0) {
        int e = errno;
        restore_block_ro(dev, had_fro, old_fro, old_blkro);
        fprintf(stderr, "block-exec-rw: fork failed: %s\n", strerror(e));
        return 1;
    }
    if (pid == 0) {
        execvp(argv[cmd_idx], &argv[cmd_idx]);
        fprintf(stderr, "block-exec-rw: exec %s failed: %s\n", argv[cmd_idx], strerror(errno));
        _exit(127);
    }

    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    restore_block_ro(dev, had_fro, old_fro, old_blkro);

    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return 1;
}

static int cmd_plugins(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr,
                "Usage: %s plugins <list [--json] | enable <id> [--no-reload] | "
                "disable <id> [--no-reload] | trigger <event> [--plugin <id>] [--slot <a|b>] [--target-slot <a|b>]>\n",
                argv[0]);
        return 1;
    }

    ensure_plugin_paths_init(argv[0]);

    if (strcmp(argv[2], "list") == 0) {
        int json_out = 0;
        for (int i = 3; i < argc; i++) {
            if (strcmp(argv[i], "--json") == 0) json_out = 1;
            else {
                fprintf(stderr, "Usage: %s plugins list [--json]\n", argv[0]);
                return 1;
            }
        }
        if (json_out) {
            emit_plugins_json_array();
            putchar('\n');
            return 0;
        }
        pabl_plugin_desc_t plugins[PABL_MAX_PLUGINS];
        size_t pcnt = pabl_plugin_discover(&g_plugin_paths, plugins, PABL_MAX_PLUGINS);
        printf("Discovered %zu plugin(s):\n", pcnt);
        for (size_t i = 0; i < pcnt; i++) {
            const pabl_plugin_desc_t *p = &plugins[i];
            pabl_plugin_state_snap_t snap;
            memset(&snap, 0, sizeof(snap));
            if (!p->valid) {
                snprintf(snap.status, sizeof(snap.status), "INVALID");
                snprintf(snap.message, sizeof(snap.message), "%s", p->invalid_reason);
            } else if (pabl_plugin_read_state(&g_plugin_paths, p->id, &snap) != 0) {
                snprintf(snap.status, sizeof(snap.status), "IDLE");
            }
            printf("  - %-20s enabled=%d source=%-13s prio=%-3d policy=%-11s state=%s%s%s\n",
                   p->id, p->enabled, pabl_plugin_source_name(p->source), p->priority,
                   pabl_failure_policy_name(p->failure_policy), snap.status,
                   snap.message[0] ? " (" : "", snap.message[0] ? snap.message : "");
            if (snap.message[0]) printf(")");
            printf("\n");
        }
        return 0;
    }

    if (strcmp(argv[2], "enable") == 0 || strcmp(argv[2], "disable") == 0) {
        int enable = (strcmp(argv[2], "enable") == 0);
        if (argc < 4) {
            fprintf(stderr, "Usage: %s plugins %s <id> [--no-reload]\n", argv[0], argv[2]);
            return 1;
        }
        const char *pid = argv[3];
        int no_reload = 0;
        for (int i = 4; i < argc; i++) {
            if (strcmp(argv[i], "--no-reload") == 0) no_reload = 1;
            else {
                fprintf(stderr, "Usage: %s plugins %s <id> [--no-reload]\n", argv[0], argv[2]);
                return 1;
            }
        }
        pabl_plugin_desc_t plugins[PABL_MAX_PLUGINS];
        size_t pcnt = pabl_plugin_discover(&g_plugin_paths, plugins, PABL_MAX_PLUGINS);
        int found = 0;
        for (size_t i = 0; i < pcnt; i++) {
            if (strcmp(plugins[i].id, pid) == 0) {
                found = 1;
                break;
            }
        }
        if (!found) {
            fprintf(stderr, "plugins %s: plugin '%s' not found\n", argv[2], pid);
            return 1;
        }
        char err[256] = {0};
        if (pabl_plugin_set_override_enabled(&g_plugin_paths, pid, enable, err, sizeof(err)) != 0) {
            fprintf(stderr, "plugins %s: %s\n", argv[2], err);
            return 1;
        }
        if (!no_reload) {
            char reply[256] = {0};
            if (send_daemon_reload(reply, sizeof(reply)) == 0) {
                printf("OK: plugin '%s' %s (%s)\n", pid, enable ? "enabled" : "disabled", reply);
                return 0;
            }
        }
        printf("OK: plugin '%s' %s\n", pid, enable ? "enabled" : "disabled");
        return 0;
    }

    if (strcmp(argv[2], "trigger") == 0) {
        if (argc < 4) {
            fprintf(stderr, "Usage: %s plugins trigger <event> [--plugin <id>] [--slot <a|b>] [--target-slot <a|b>]\n",
                    argv[0]);
            return 1;
        }
        pabl_event_id_t ev;
        if (pabl_event_from_name(argv[3], &ev) != 0) {
            fprintf(stderr, "plugins trigger: unknown event '%s'\n", argv[3]);
            return 1;
        }
        const char *only_plugin = NULL;
        int slot = detect_active_slot();
        if (slot < 0) slot = 0;
        int target_slot = 1 - slot;
        for (int i = 4; i < argc; i++) {
            if (strcmp(argv[i], "--plugin") == 0 && i + 1 < argc) only_plugin = argv[++i];
            else if (strcmp(argv[i], "--slot") == 0 && i + 1 < argc) {
                if (resolve_slot_arg_ex(argv[++i], &slot, NULL) != 0) {
                    fprintf(stderr, "plugins trigger: invalid --slot\n");
                    return 1;
                }
                target_slot = 1 - slot;
            } else if (strcmp(argv[i], "--target-slot") == 0 && i + 1 < argc) {
                if (resolve_slot_arg_ex(argv[++i], &target_slot, NULL) != 0) {
                    fprintf(stderr, "plugins trigger: invalid --target-slot\n");
                    return 1;
                }
            } else {
                fprintf(stderr, "plugins trigger: unknown arg '%s'\n", argv[i]);
                return 1;
            }
        }
        load_config();
        pabl_plugin_exec_ctx_t ctx;
        build_plugin_exec_ctx(&ctx, ev, slot, target_slot, PABL_MIGRATE_PLUGIN_BUDGET_MS);
        pabl_event_result_t res;
        int rc = pabl_event_dispatch_sync(&g_plugin_paths, &ctx, only_plugin, &res);
        printf("event=%s ran=%d ok=%d warn=%d aborted=%d shadows=%zu",
               pabl_event_name(ev), res.ran_count, res.ok_count, res.warn_count,
               res.aborted, res.shadow_count);
        if (res.fail_plugin[0]) {
            printf(" fail_plugin=%s fail_code=%s fail_msg=%s",
                   res.fail_plugin, res.fail_code, res.fail_msg);
        }
        printf("\n");
        for (size_t s = 0; s < res.shadow_count; s++) {
            printf("  shadow: plugin=%s part=%s path=%s ctx=%s\n",
                   res.shadows[s].plugin_id, res.shadows[s].part_base,
                   res.shadows[s].backing_path,
                   res.shadows[s].selinux_ctx[0] ? res.shadows[s].selinux_ctx : "auto");
        }
        return (rc == 0 && !res.aborted) ? 0 : 1;
    }

    if (strcmp(argv[2], "config-get") == 0) {
        if (argc < 4) {
            fprintf(stderr, "Usage: %s plugins config-get <id> [--json]\n", argv[0]);
            return 1;
        }
        const char *pid = argv[3];
        int json_out = 0;
        for (int i = 4; i < argc; i++) {
            if (strcmp(argv[i], "--json") == 0) json_out = 1;
            else {
                fprintf(stderr, "Usage: %s plugins config-get <id> [--json]\n", argv[0]);
                return 1;
            }
        }
        pabl_plugin_desc_t plugins[PABL_MAX_PLUGINS];
        size_t pcnt = pabl_plugin_discover(&g_plugin_paths, plugins, PABL_MAX_PLUGINS);
        const pabl_plugin_desc_t *found = NULL;
        for (size_t i = 0; i < pcnt; i++) {
            if (strcmp(plugins[i].id, pid) == 0) {
                found = &plugins[i];
                break;
            }
        }
        if (!found) {
            fprintf(stderr, "plugins config-get: plugin '%s' not found\n", pid);
            return 1;
        }

        pabl_plugin_setting_kv_t kvs[PABL_PLUGIN_MAX_SETTINGS];
        size_t kv_cnt = 0;
        (void)pabl_plugin_read_settings(&g_plugin_paths, pid, kvs, PABL_PLUGIN_MAX_SETTINGS, &kv_cnt);

        if (!json_out) {
            for (size_t i = 0; i < kv_cnt; i++) {
                printf("%s=%s\n", kvs[i].key, kvs[i].val);
            }
            return 0;
        }

        char *schema_buf = NULL;
        size_t schema_len = 0;
        char serr[128] = {0};
        int has_schema = (pabl_plugin_read_asset(found, "settings.schema.json",
                                                 PABL_PLUGIN_SCHEMA_MAX_BYTES,
                                                 &schema_buf, &schema_len,
                                                 serr, sizeof(serr)) == 0);
        printf("{");
        printf("\"plugin_id\":"); print_json_escaped(found->id); printf(",");
        printf("\"name\":"); print_json_escaped(found->name); printf(",");
        printf("\"has_schema\":%s,", has_schema ? "true" : "false");
        printf("\"has_web_ui\":%s,", found->has_web_ui ? "true" : "false");
        printf("\"schema_b64\":");
        if (has_schema && schema_buf) {
            char *b64 = pabl_b64_encode_alloc((const uint8_t *)schema_buf, schema_len);
            print_json_escaped(b64 ? b64 : "");
            free(b64);
        } else {
            printf("null");
        }
        free(schema_buf);
        printf(",\"values\":{");
        for (size_t i = 0; i < kv_cnt; i++) {
            if (i > 0) putchar(',');
            print_json_escaped(kvs[i].key);
            putchar(':');
            print_json_escaped(kvs[i].val);
        }
        printf("}}\n");
        return 0;
    }

    if (strcmp(argv[2], "config-set") == 0) {
        if (argc < 4) {
            fprintf(stderr, "Usage: %s plugins config-set <id> [--set KEY=VAL]... [--unset KEY]... [--no-reload]\n",
                    argv[0]);
            return 1;
        }
        const char *pid = argv[3];
        const char *set_keys[PABL_PLUGIN_MAX_SETTINGS];
        const char *set_vals[PABL_PLUGIN_MAX_SETTINGS];
        const char *unset_keys[PABL_PLUGIN_MAX_SETTINGS];
        char *owned_bufs[PABL_PLUGIN_MAX_SETTINGS];
        size_t set_cnt = 0, unset_cnt = 0, owned_cnt = 0;
        int no_reload = 0;

        for (int i = 4; i < argc; i++) {
            if (strcmp(argv[i], "--set") == 0 && i + 1 < argc) {
                if (set_cnt >= PABL_PLUGIN_MAX_SETTINGS) {
                    fprintf(stderr, "plugins config-set: too many --set options\n");
                    for (size_t o = 0; o < owned_cnt; o++) free(owned_bufs[o]);
                    return 1;
                }
                char *dup = strdup(argv[++i]);
                char *eq = dup ? strchr(dup, '=') : NULL;
                if (!dup || !eq) {
                    free(dup);
                    fprintf(stderr, "plugins config-set: --set expects KEY=VAL\n");
                    for (size_t o = 0; o < owned_cnt; o++) free(owned_bufs[o]);
                    return 1;
                }
                *eq = '\0';
                owned_bufs[owned_cnt++] = dup;
                set_keys[set_cnt] = dup;
                set_vals[set_cnt] = eq + 1;
                set_cnt++;
            } else if (strcmp(argv[i], "--unset") == 0 && i + 1 < argc) {
                if (unset_cnt >= PABL_PLUGIN_MAX_SETTINGS) {
                    fprintf(stderr, "plugins config-set: too many --unset options\n");
                    for (size_t o = 0; o < owned_cnt; o++) free(owned_bufs[o]);
                    return 1;
                }
                unset_keys[unset_cnt++] = argv[++i];
            } else if (strcmp(argv[i], "--no-reload") == 0) {
                no_reload = 1;
            } else {
                fprintf(stderr, "plugins config-set: unknown option '%s'\n", argv[i]);
                for (size_t o = 0; o < owned_cnt; o++) free(owned_bufs[o]);
                return 1;
            }
        }

        pabl_plugin_desc_t plugins[PABL_MAX_PLUGINS];
        size_t pcnt = pabl_plugin_discover(&g_plugin_paths, plugins, PABL_MAX_PLUGINS);
        int found = 0;
        for (size_t i = 0; i < pcnt; i++) {
            if (strcmp(plugins[i].id, pid) == 0) {
                found = 1;
                break;
            }
        }
        if (!found) {
            fprintf(stderr, "plugins config-set: plugin '%s' not found\n", pid);
            for (size_t o = 0; o < owned_cnt; o++) free(owned_bufs[o]);
            return 1;
        }

        char err[256] = {0};
        int wrc = pabl_plugin_write_settings(&g_plugin_paths, pid, set_keys, set_vals, set_cnt,
                                             unset_keys, unset_cnt, err, sizeof(err));
        for (size_t o = 0; o < owned_cnt; o++) free(owned_bufs[o]);
        if (wrc != 0) {
            fprintf(stderr, "plugins config-set: %s\n", err);
            return 1;
        }
        if (!no_reload) {
            char reply[256] = {0};
            if (send_daemon_reload(reply, sizeof(reply)) == 0) {
                printf("OK: saved settings for '%s' (%s)\n", pid, reply);
                return 0;
            }
        }
        printf("OK: saved settings for '%s'\n", pid);
        return 0;
    }

    if (strcmp(argv[2], "web-read") == 0) {
        if (argc < 4) {
            fprintf(stderr, "Usage: %s plugins web-read <id> [--raw]\n", argv[0]);
            return 1;
        }
        const char *pid = argv[3];
        int raw_out = 0;
        for (int i = 4; i < argc; i++) {
            if (strcmp(argv[i], "--raw") == 0) raw_out = 1;
            else {
                fprintf(stderr, "Usage: %s plugins web-read <id> [--raw]\n", argv[0]);
                return 1;
            }
        }
        pabl_plugin_desc_t plugins[PABL_MAX_PLUGINS];
        size_t pcnt = pabl_plugin_discover(&g_plugin_paths, plugins, PABL_MAX_PLUGINS);
        const pabl_plugin_desc_t *found = NULL;
        for (size_t i = 0; i < pcnt; i++) {
            if (strcmp(plugins[i].id, pid) == 0) {
                found = &plugins[i];
                break;
            }
        }
        if (!found) {
            fprintf(stderr, "plugins web-read: plugin '%s' not found\n", pid);
            return 1;
        }
        char *html_buf = NULL;
        size_t html_len = 0;
        char werr[160] = {0};
        if (pabl_plugin_read_asset(found, "web/index.html", PABL_PLUGIN_WEBUI_MAX_BYTES,
                                   &html_buf, &html_len, werr, sizeof(werr)) != 0) {
            fprintf(stderr, "plugins web-read: %s\n", werr);
            return 1;
        }
        if (raw_out) {
            (void)fwrite(html_buf, 1, html_len, stdout);
        } else {
            char *b64 = pabl_b64_encode_alloc((const uint8_t *)html_buf, html_len);
            if (!b64) {
                free(html_buf);
                fprintf(stderr, "plugins web-read: out of memory\n");
                return 1;
            }
            printf("%s\n", b64);
            free(b64);
        }
        free(html_buf);
        return 0;
    }

    if (strcmp(argv[2], "install") == 0) {
        if (argc < 4) {
            fprintf(stderr, "Usage: %s plugins install <zip_path> [--no-reload]\n", argv[0]);
            return 1;
        }
        const char *zip_path = argv[3];
        int no_reload = 0;
        for (int i = 4; i < argc; i++) {
            if (strcmp(argv[i], "--no-reload") == 0) no_reload = 1;
            else {
                fprintf(stderr, "Usage: %s plugins install <zip_path> [--no-reload]\n", argv[0]);
                return 1;
            }
        }
        setvbuf(stdout, NULL, _IOLBF, 0);
        setvbuf(stderr, NULL, _IOLBF, 0);
        load_config();
        int slot = detect_active_slot();
        if (slot < 0) slot = 0;
        char byname_dir[PATH_MAX];
        if (resolve_platform_byname_dir(byname_dir, sizeof(byname_dir)) != 0) {
            snprintf(byname_dir, sizeof(byname_dir), "%s", PABL_BYNAME_DIR_A);
        }
        pabl_plugin_install_result_t ires;
        char err[384] = {0};
        if (pabl_plugin_install_zip(&g_plugin_paths, zip_path, slot, byname_dir,
                                    g_cfg.effective_device_key, &ires, err, sizeof(err)) != 0) {
            fprintf(stderr, "plugins install: %s\n", err[0] ? err : "failed");
            return 1;
        }
        if (!no_reload) {
            printf("- Reloading plugin registry...\n");
            fflush(stdout);
            char reply[256] = {0};
            if (send_daemon_reload(reply, sizeof(reply)) == 0) {
                printf("OK: installed plugin '%s' (%s, %d files%s) (%s)\n",
                       ires.plugin_id, ires.version, ires.files_extracted,
                       ires.had_customize ? ", customize.sh ok" : "", reply);
                fflush(stdout);
                return 0;
            }
        }
        printf("OK: installed plugin '%s' (%s, %d files%s)\n",
               ires.plugin_id, ires.version, ires.files_extracted,
               ires.had_customize ? ", customize.sh ok" : "");
        fflush(stdout);
        return 0;
    }

    if (strcmp(argv[2], "remove") == 0) {
        if (argc < 4) {
            fprintf(stderr, "Usage: %s plugins remove <id> [--purge-data] [--no-reload]\n", argv[0]);
            return 1;
        }
        const char *pid = argv[3];
        int purge_data = 0;
        int no_reload = 0;
        for (int i = 4; i < argc; i++) {
            if (strcmp(argv[i], "--purge-data") == 0) purge_data = 1;
            else if (strcmp(argv[i], "--no-reload") == 0) no_reload = 1;
            else {
                fprintf(stderr, "Usage: %s plugins remove <id> [--purge-data] [--no-reload]\n", argv[0]);
                return 1;
            }
        }
        char err[256] = {0};
        if (pabl_plugin_remove_user(&g_plugin_paths, pid, purge_data, err, sizeof(err)) != 0) {
            fprintf(stderr, "plugins remove: %s\n", err);
            return 1;
        }
        if (!no_reload) {
            char reply[256] = {0};
            if (send_daemon_reload(reply, sizeof(reply)) == 0) {
                printf("OK: removed user plugin '%s' (%s)\n", pid, reply);
                return 0;
            }
        }
        printf("OK: removed user plugin '%s'\n", pid);
        return 0;
    }

    fprintf(stderr, "plugins: unknown action '%s'\n", argv[2]);
    return 1;
}

static int cmd_notify(int argc, char **argv)
{
    const char *title = "PABL-FB OTA Bridge";
    const char *tag = NULL;
    const char *cmd_bin = NULL;
    uint32_t uid = PABL_NOTIFY_DEFAULT_UID;
    int force = 0;
    int force_sync = 0;
    char body[512] = {0};

    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--title") == 0 && i + 1 < argc) {
            title = argv[++i];
        } else if (strcmp(argv[i], "--tag") == 0 && i + 1 < argc) {
            tag = argv[++i];
        } else if (strcmp(argv[i], "--uid") == 0 && i + 1 < argc) {
            long u = strtol(argv[++i], NULL, 10);
            if (u < 0 || u > 65535) {
                fprintf(stderr, "notify: invalid --uid\n");
                return 1;
            }
            uid = (uint32_t)u;
        } else if (strcmp(argv[i], "--cmd") == 0 && i + 1 < argc) {
            cmd_bin = argv[++i];
        } else if (strcmp(argv[i], "--force") == 0) {
            force = 1;
        } else if (strcmp(argv[i], "--sync") == 0) {
            force_sync = 1;
        } else if (argv[i][0] == '-' && argv[i][1] == '-') {
            fprintf(stderr, "notify: unknown option '%s'\n", argv[i]);
            return 1;
        } else {
            if (body[0]) {
                size_t cur = strlen(body);
                if (cur + 1 < sizeof(body)) {
                    body[cur] = ' ';
                    body[cur + 1] = '\0';
                }
            }
            size_t cur = strlen(body);
            snprintf(body + cur, sizeof(body) - cur, "%s", argv[i]);
        }
    }

    if (!body[0]) {
        fprintf(stderr,
                "Usage: %s notify [--title <title>] [--tag <tag>] [--uid <2000>] [--force] [--sync] [--cmd <path>] <message...>\n",
                argv[0]);
        return 1;
    }

    int ctl_fd = parse_ctl_fd_from_env();
    if (ctl_fd >= 0 && !force_sync && !cmd_bin && uid == PABL_NOTIFY_DEFAULT_UID) {
        char clean_title[97], clean_body[361];
        pabl_plugin_sanitize_line(title, clean_title, sizeof(clean_title));
        pabl_plugin_sanitize_line(body, clean_body, sizeof(clean_body));
        char *tb64 = pabl_b64_encode_alloc((const uint8_t *)clean_title, strlen(clean_title));
        if (!tb64) return 1;
        char line[PABL_PLUGIN_CTL_MAX_LINE];
        if (tag && tag[0]) {
            snprintf(line, sizeof(line), "NOTIFY tag=%s title_b64=%s msg=%s\n",
                     tag, tb64, clean_body);
        } else {
            snprintf(line, sizeof(line), "NOTIFY title_b64=%s msg=%s\n", tb64, clean_body);
        }
        free(tb64);
        return (write_ctl_line(ctl_fd, line) == 0) ? 0 : 1;
    }

    char err[256] = {0};
    if (pabl_send_shell_notification(title, body, tag, uid, force, cmd_bin, err, sizeof(err)) != 0) {
        fprintf(stderr, "notify: %s\n", err[0] ? err : "failed");
        return 1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    pabl_event_bus_set_logger(log_msg);
    ensure_plugin_paths_init((argc > 0) ? argv[0] : NULL);

    if (argc < 2) {
        fprintf(stderr,
                "Usage: %s <daemon [--force-reinject] [--ue-service <svc>]|status|reload|"
                "notify-boot-completed|ota-check ...|stop-daemon ...|wait-ready ...|"
                "capture-pinned [--force]|update-prop|clear-error|verify-boot <path>|"
                "init-baseline ...|restore-init-boot [--force] [--no-reload]|"
                "config-get [--json]|config-set ...|config-set-url <url>|webui-init [--json]|"
                "update-hint-get|update-hint-set|update-hint-dismiss|update-hint-clear|"
                "sync-rtc-anchor [--force]|reboot-pabl [--no-reboot] [--force]|"
                "list-dir [--json] [--all] [path]|stage-b64 ...|flash-pabl <img_path>|"
                "fetch-url <url> ...|plugins ...|report ...|heartbeat ...|shadow-add ...|"
                "plugin-meta ...|block-backup ...|block-write ...|block-exec-rw ...>\n",
                argv[0]);
        return 1;
    }
    if (strcmp(argv[1], "daemon") == 0) return run_daemon(argc, argv);
    if (strcmp(argv[1], "status") == 0) return cmd_status();
    if (strcmp(argv[1], "reload") == 0) return cmd_reload();
    if (strcmp(argv[1], "notify-boot-completed") == 0) return cmd_notify_boot_completed(argc, argv);
    if (strcmp(argv[1], "ota-check") == 0) return cmd_ota_check(argc, argv);
    if (strcmp(argv[1], "stop-daemon") == 0) return cmd_stop_daemon(argc, argv);
    if (strcmp(argv[1], "wait-ready") == 0) return cmd_wait_ready(argc, argv);
    if (strcmp(argv[1], "capture-pinned") == 0) {
        int force = (argc >= 3 && strcmp(argv[2], "--force") == 0);
        return capture_pinned_from_active(force, 0);
    }
    if (strcmp(argv[1], "update-prop") == 0) {
        ensure_dirs();
        update_module_prop_description(NULL);
        return 0;
    }
    if (strcmp(argv[1], "clear-error") == 0) {
        ensure_dirs();
        clear_last_error();
        update_module_prop_description(NULL);
        return 0;
    }
    if (strcmp(argv[1], "verify-boot") == 0 && argc >= 3) return cmd_verify_boot(argv[2]);
    if (strcmp(argv[1], "init-baseline") == 0) return cmd_init_baseline(argc, argv);
    if (strcmp(argv[1], "restore-init-boot") == 0) return cmd_restore_init_boot(argc, argv);
    if (strcmp(argv[1], "config-get") == 0) return cmd_config_get(argc, argv);
    if (strcmp(argv[1], "config-set") == 0) return cmd_config_set(argc, argv);
    if (strcmp(argv[1], "webui-init") == 0) return cmd_webui_init(argc, argv);
    if (strcmp(argv[1], "list-dir") == 0) return cmd_list_dir(argc, argv);
    if (strcmp(argv[1], "update-hint-get") == 0) return cmd_update_hint_get(argc, argv);
    if (strcmp(argv[1], "update-hint-set") == 0) return cmd_update_hint_set(argc, argv);
    if (strcmp(argv[1], "update-hint-dismiss") == 0) return cmd_update_hint_dismiss(argc, argv);
    if (strcmp(argv[1], "update-hint-clear") == 0) return cmd_update_hint_clear(argc, argv);
    if (strcmp(argv[1], "sync-rtc-anchor") == 0) return cmd_sync_rtc_anchor(argc, argv);
    if (strcmp(argv[1], "reboot-pabl") == 0) return cmd_reboot_pabl(argc, argv);
    if (strcmp(argv[1], "config-set-url") == 0 && argc >= 3) return cmd_config_set_url(argv[2]);
    if (strcmp(argv[1], "stage-b64") == 0) return cmd_stage_b64(argc, argv);
    if (strcmp(argv[1], "flash-pabl") == 0) return cmd_flash_pabl(argc, argv);
    if (strcmp(argv[1], "fetch-url") == 0) return cmd_fetch_url(argc, argv);
    if (strcmp(argv[1], "plugins") == 0) return cmd_plugins(argc, argv);
    if (strcmp(argv[1], "notify") == 0) return cmd_notify(argc, argv);
    if (strcmp(argv[1], "report") == 0) return cmd_report(argc, argv);
    if (strcmp(argv[1], "heartbeat") == 0) return cmd_heartbeat(argc, argv);
    if (strcmp(argv[1], "shadow-add") == 0) return cmd_shadow_add(argc, argv);
    if (strcmp(argv[1], "plugin-meta") == 0) return cmd_plugin_meta(argc, argv);
    if (strcmp(argv[1], "block-backup") == 0) return cmd_block_backup(argc, argv);
    if (strcmp(argv[1], "block-write") == 0) return cmd_block_write(argc, argv);
    if (strcmp(argv[1], "block-exec-rw") == 0) return cmd_block_exec_rw(argc, argv);
    fprintf(stderr, "Unknown subcommand: %s\n", argv[1]);
    return 1;
}
