// native/boost.cc: Opt-in Root performance & background-freeze helper for Droidmony (libboost.so).
// Spawned by RootBoost.kt via `su -c "exec '<libboost.so>' <uid> <host_pid>"` ONLY when enabled.
// Event-driven single-writer loop on stdin + host pidfd + signalfd: 0 wakeups when backgrounded,
// automatic unfreeze + thread/GPU restore on stdin EOF, host exit, or SIGTERM/SIGINT.

#if !defined(__aarch64__)
#error "native/boost.cc requires arm64 (aarch64)"
#endif

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#ifndef SYS_sched_setattr
#define SYS_sched_setattr 274
#endif
#ifndef SYS_sched_getattr
#define SYS_sched_getattr 275
#endif
#ifndef SYS_pidfd_open
#define SYS_pidfd_open 434
#endif
#ifndef SYS_pidfd_send_signal
#define SYS_pidfd_send_signal 424
#endif
#ifndef SYS_process_madvise
#define SYS_process_madvise 440
#endif
#ifndef MADV_PAGEOUT
#define MADV_PAGEOUT 21
#endif
#ifndef SCHED_FLAG_RESET_ON_FORK
#define SCHED_FLAG_RESET_ON_FORK 0x01
#endif
#ifndef SCHED_FLAG_KEEP_POLICY
#define SCHED_FLAG_KEEP_POLICY 0x08
#endif
#ifndef SCHED_FLAG_KEEP_PARAMS
#define SCHED_FLAG_KEEP_PARAMS 0x10
#endif
#ifndef SCHED_FLAG_UTIL_CLAMP_MIN
#define SCHED_FLAG_UTIL_CLAMP_MIN 0x20
#endif
#ifndef SCHED_FLAG_UTIL_CLAMP_MAX
#define SCHED_FLAG_UTIL_CLAMP_MAX 0x40
#endif

struct k_sched_attr {
    uint32_t size;
    uint32_t sched_policy;
    uint64_t sched_flags;
    int32_t  sched_nice;
    uint32_t sched_priority;
    uint64_t sched_runtime;
    uint64_t sched_deadline;
    uint64_t sched_period;
    uint32_t sched_util_min;
    uint32_t sched_util_max;
};

static int k_sched_setattr(pid_t tid, const k_sched_attr *a) {
    return (int)syscall(SYS_sched_setattr, tid, a, 0U);
}
static int k_sched_getattr(pid_t tid, k_sched_attr *a) {
    memset(a, 0, sizeof(*a));
    return (int)syscall(SYS_sched_getattr, tid, a, (unsigned int)sizeof(*a), 0U);
}

static constexpr int MAX_TRACKED = 512;
static constexpr int MAX_FROZEN  = 256;
static constexpr int MAX_APP_SAMPLES = 64;
static constexpr int64_t TOUCH_HOLD_MS     = 350;
static constexpr int64_t TOUCH_MAX_BURST   = 3000;
static constexpr int64_t TOUCH_COOLDOWN_MS = 500;
static constexpr int64_t FREEZE_DELAY_MS    = 3000;
static constexpr int64_t RECLAIM_DELAY_MS   = 45000;
static constexpr int64_t RECLAIM_STEP_MS    = 50;
static constexpr int     RECLAIM_BATCH_MAX  = 16;
static constexpr int64_t FG_RESCAN_MS       = 2000;
static constexpr int64_t GPU_RETRY_MS       = 500;
static constexpr int     GPU_RETRY_MAX      = 6;
static constexpr int64_t GPU_ADAPT_MS       = 120;
static constexpr long    GPU_BUSY_HIGH      = 55;
static constexpr long    GPU_BUSY_LOW       = 15;
static constexpr long    KGSL_IDLE_TARGET   = 200;
static constexpr uint64_t RECLAIM_LOW_MEM_KB = 4UL * 1024 * 1024;

static uid_t g_uid = 0;
static pid_t g_host_pid = 0;
static bool  g_has_uclamp = false;
static bool  g_rt_ok = true;
static bool  g_madvise_ok = true;
static pid_t g_last_active_ui_pid = 0;
static uint64_t g_last_active_ui_st = 0;

// Incremental reclaim state so main loop stays responsive to `fg` / `unfreeze` / `quit`
static pid_t g_reclaim_pids[MAX_FROZEN];
static int   g_reclaim_total = 0;
static int   g_reclaim_idx   = 0;
static bool  g_reclaim_running = false;

static int g_ncpus = 0;
static cpu_set_t g_all_mask, g_big_mask, g_little_mask;

static int64_t now_ms() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static ssize_t read_file_buf(const char *path, char *buf, size_t cap) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = read(fd, buf, cap - 1);
    close(fd);
    if (n < 0) return -1;
    buf[n] = '\0';
    return n;
}

static bool write_file_str(const char *path, const char *val) {
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return false;
    size_t len = strlen(val);
    ssize_t n = write(fd, val, len);
    close(fd);
    return n == (ssize_t)len;
}

static void trim_nl(char *s) {
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ')) s[--n] = '\0';
}

static bool has_prefix(const char *s, const char *p) {
    return s && p && strncmp(s, p, strlen(p)) == 0;
}

static bool read_long_file(const char *path, long *out) {
    char buf[64];
    if (read_file_buf(path, buf, sizeof(buf)) <= 0) return false;
    char *end = nullptr;
    long v = strtol(buf, &end, 10);
    if (end == buf || v < 0) return false;
    *out = v;
    return true;
}

// ---- Verify trusted UID against /data/system/packages.list ----
static bool verify_package_uid(const char *pkg, uid_t want) {
    FILE *fp = fopen("/data/system/packages.list", "re");
    if (!fp) return false;
    char line[512];
    bool ok = false;
    while (fgets(line, sizeof(line), fp) != nullptr) {
        char name[256];
        unsigned int uid = 0;
        if (sscanf(line, "%255s %u", name, &uid) == 2 && strcmp(name, pkg) == 0) {
            // Support multi-user app UIDs (uid % 100000 == base appId)
            if ((uid_t)uid == want || (want >= 100000 && (want % 100000) == (uid_t)uid)) {
                ok = true;
            }
            break;
        }
    }
    fclose(fp);
    return ok;
}

static bool get_proc_uid(pid_t pid, uid_t *out_uid) {
    char path[64], buf[1024];
    snprintf(path, sizeof(path), "/proc/%d/status", pid);
    if (read_file_buf(path, buf, sizeof(buf)) <= 0) return false;
    char *p = strstr(buf, "\nUid:");
    if (!p && strncmp(buf, "Uid:", 4) == 0) p = buf;
    if (!p) return false;
    unsigned int ruid = 0;
    if (sscanf(p, "%*[^0-9]%u", &ruid) == 1) { *out_uid = (uid_t)ruid; return true; }
    return false;
}

static bool read_stat_info(pid_t tgid, pid_t tid, char *out_state, uint64_t *out_start,
                           uint64_t *out_cputicks = nullptr) {
    char path[96], buf[1024];
    if (tgid == tid) snprintf(path, sizeof(path), "/proc/%d/stat", tgid);
    else snprintf(path, sizeof(path), "/proc/%d/task/%d/stat", tgid, tid);
    if (read_file_buf(path, buf, sizeof(buf)) <= 0) return false;
    char *rp = strrchr(buf, ')');
    if (!rp || rp[1] != ' ') return false;
    char *p = rp + 2;
    if (out_state) *out_state = *p;
    unsigned long long utime = 0, stime = 0, st = 0;
    for (int field = 3; field <= 22; field++) {
        if (field == 14) utime = strtoull(p, nullptr, 10);
        else if (field == 15) stime = strtoull(p, nullptr, 10);
        else if (field == 22) {
            char *end = nullptr;
            st = strtoull(p, &end, 10);
            if (end == p) return false;
            break;
        }
        p = strchr(p, ' ');
        if (!p) return false;
        while (*p == ' ') p++;
    }
    if (out_start) *out_start = (uint64_t)st;
    if (out_cputicks) *out_cputicks = (uint64_t)(utime + stime);
    return true;
}

static void probe_uclamp() {
    k_sched_attr a;
    if (k_sched_getattr(0, &a) != 0) { g_has_uclamp = false; return; }
    k_sched_attr test = {};
    test.size = sizeof(test);
    test.sched_flags = SCHED_FLAG_KEEP_POLICY | SCHED_FLAG_KEEP_PARAMS |
                       SCHED_FLAG_UTIL_CLAMP_MIN | SCHED_FLAG_UTIL_CLAMP_MAX;
    test.sched_util_min = a.sched_util_min;
    test.sched_util_max = a.sched_util_max;
    g_has_uclamp = (k_sched_setattr(0, &test) == 0);
}

static void detect_cpu_topology() {
    long max_freqs[64] = {0};
    long highest = 0, lowest = 0;
    CPU_ZERO(&g_all_mask); CPU_ZERO(&g_big_mask); CPU_ZERO(&g_little_mask);
    for (int cpu = 0; cpu < 64; cpu++) {
        char path[128], buf[64];
        snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d", cpu);
        struct stat st;
        if (stat(path, &st) != 0) break;
        g_ncpus = cpu + 1;
        CPU_SET(cpu, &g_all_mask);
        snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", cpu);
        if (read_file_buf(path, buf, sizeof(buf)) > 0) {
            long f = strtol(buf, nullptr, 10);
            if (f > 0) {
                max_freqs[cpu] = f;
                if (f > highest) highest = f;
                if (lowest == 0 || f < lowest) lowest = f;
            }
        }
    }
    if (g_ncpus <= 0 || highest <= 0 || lowest <= 0) {
        if (g_ncpus <= 0) { g_ncpus = 8; for (int i = 0; i < g_ncpus; i++) CPU_SET(i, &g_all_mask); }
        g_big_mask = g_little_mask = g_all_mask;
        return;
    }
    bool homo = (highest <= lowest * 105 / 100);
    int n_big = 0, n_little = 0;
    for (int cpu = 0; cpu < g_ncpus; cpu++) {
        long f = max_freqs[cpu];
        if (f <= 0) continue;
        if (homo) { CPU_SET(cpu, &g_big_mask); CPU_SET(cpu, &g_little_mask); n_big++; n_little++; continue; }
        if (f <= lowest * 105 / 100) { CPU_SET(cpu, &g_little_mask); n_little++; }
        else { CPU_SET(cpu, &g_big_mask); n_big++; }
    }
    if (n_big < 4 && g_ncpus >= 4) g_big_mask = g_all_mask;
    if (n_little == 0) g_little_mask = g_all_mask;
}

// ---- KGSL devfreq/min_freq & idle_timer dynamic baseline boost ----
struct GpuCtrl {
    bool available = false;
    char path[192] = {};
    long boost_freq_low = 0;
    long boost_freq_mid = 0;
    long boost_freq_high = 0;
    long prev_freq = 0;
    long written_freq = 0;
    bool boosted = false;
    bool ownership_lost = false;
    int  restore_retries = 0;
    int64_t next_retry_ms = 0;

    bool busy_avail = false;
    char busy_path[128] = {};
    int64_t next_adapt_ms = 0;

    bool idle_avail = false;
    char idle_path[128] = {};
    long prev_idle = 0;
    long written_idle = 0;
    bool idle_boosted = false;
    int  idle_retries = 0;
    int64_t idle_next_retry_ms = 0;
};
static GpuCtrl g_gpu;

static long pick_freq_pct(const long *list, int cnt, int pct) {
    long want = list[cnt - 1] * pct / 100;
    for (int i = 0; i < cnt; i++)
        if (list[i] >= want) return list[i];
    return list[cnt - 1];
}

static long read_gpu_busy() {
    if (!g_gpu.busy_avail) return -1;
    char buf[64];
    if (read_file_buf(g_gpu.busy_path, buf, sizeof(buf)) <= 0) return -1;
    char *p = buf;
    while (*p && isspace((unsigned char)*p)) p++;
    char *end = nullptr;
    long v = strtol(p, &end, 10);
    if (end == p || v < 0 || v > 100) return -1;
    return v;
}

static bool try_gpu_dir(const char *dir_path) {
    char min_p[192], avail_p[192];
    snprintf(min_p, sizeof(min_p), "%s/min_freq", dir_path);
    snprintf(avail_p, sizeof(avail_p), "%s/available_frequencies", dir_path);
    long cur = 0;
    if (!read_long_file(min_p, &cur)) return false;
    char freqs[512];
    if (read_file_buf(avail_p, freqs, sizeof(freqs)) <= 0) return false;
    long list[32]; int cnt = 0;
    char *p = freqs;
    while (*p && cnt < 32) {
        while (*p && !isdigit((unsigned char)*p)) p++;
        if (!*p) break;
        long f = strtol(p, &p, 10);
        if (f > 0) list[cnt++] = f;
    }
    if (cnt < 2) return false;
    for (int i = 0; i < cnt; i++)
        for (int j = i + 1; j < cnt; j++)
            if (list[j] < list[i]) { long t = list[i]; list[i] = list[j]; list[j] = t; }
    snprintf(g_gpu.path, sizeof(g_gpu.path), "%s", min_p);
    g_gpu.boost_freq_low  = pick_freq_pct(list, cnt, 45);
    g_gpu.boost_freq_mid  = pick_freq_pct(list, cnt, 65);
    g_gpu.boost_freq_high = pick_freq_pct(list, cnt, 75);
    g_gpu.available = true;
    return true;
}

static void detect_gpu() {
    const char *idle_p = "/sys/class/kgsl/kgsl-3d0/idle_timer";
    long idle_cur = 0;
    if (read_long_file(idle_p, &idle_cur) && idle_cur > 0) {
        snprintf(g_gpu.idle_path, sizeof(g_gpu.idle_path), "%s", idle_p);
        g_gpu.idle_avail = true;
    }
    const char *busy_p = "/sys/class/kgsl/kgsl-3d0/gpu_busy_percentage";
    snprintf(g_gpu.busy_path, sizeof(g_gpu.busy_path), "%s", busy_p);
    g_gpu.busy_avail = true;
    if (read_gpu_busy() < 0) {
        g_gpu.busy_avail = false;
        g_gpu.busy_path[0] = '\0';
    }
    if (try_gpu_dir("/sys/class/kgsl/kgsl-3d0/devfreq")) return;
    DIR *d = opendir("/sys/class/devfreq");
    if (!d) return;
    dirent *de;
    while ((de = readdir(d)) != nullptr) {
        if (!strstr(de->d_name, "kgsl-3d0")) continue;
        char full[160];
        snprintf(full, sizeof(full), "/sys/class/devfreq/%.120s", de->d_name);
        if (try_gpu_dir(full)) break;
    }
    closedir(d);
}

static void gpu_set_idle_guard(bool on) {
    if (!g_gpu.idle_avail) return;
    if (on) {
        if (g_gpu.idle_boosted) { g_gpu.idle_retries = 0; g_gpu.idle_next_retry_ms = 0; return; }
        long cur = 0;
        if (!read_long_file(g_gpu.idle_path, &cur) || cur <= 0 || cur >= KGSL_IDLE_TARGET) return;
        char val[32];
        snprintf(val, sizeof(val), "%ld", KGSL_IDLE_TARGET);
        if (write_file_str(g_gpu.idle_path, val)) {
            g_gpu.prev_idle = cur;
            g_gpu.written_idle = KGSL_IDLE_TARGET;
            g_gpu.idle_boosted = true;
            g_gpu.idle_retries = 0;
            g_gpu.idle_next_retry_ms = 0;
        }
    } else {
        if (!g_gpu.idle_boosted) return;
        long cur = 0;
        if (!read_long_file(g_gpu.idle_path, &cur)) {
            if (++g_gpu.idle_retries <= GPU_RETRY_MAX) g_gpu.idle_next_retry_ms = now_ms() + GPU_RETRY_MS;
            else { g_gpu.idle_boosted = false; g_gpu.idle_retries = 0; g_gpu.idle_next_retry_ms = 0; }
            return;
        }
        if (cur != g_gpu.written_idle) {
            g_gpu.idle_boosted = false;
            g_gpu.idle_retries = 0;
            g_gpu.idle_next_retry_ms = 0;
            return;
        }
        char val[32];
        snprintf(val, sizeof(val), "%ld", g_gpu.prev_idle);
        if (write_file_str(g_gpu.idle_path, val)) {
            long verify = 0;
            if (read_long_file(g_gpu.idle_path, &verify) && verify == g_gpu.prev_idle) {
                g_gpu.idle_boosted = false;
                g_gpu.idle_retries = 0;
                g_gpu.idle_next_retry_ms = 0;
                return;
            }
        }
        if (++g_gpu.idle_retries <= GPU_RETRY_MAX) g_gpu.idle_next_retry_ms = now_ms() + GPU_RETRY_MS;
        else { g_gpu.idle_boosted = false; g_gpu.idle_retries = 0; g_gpu.idle_next_retry_ms = 0; }
    }
}

static void gpu_set_boost(bool on);

static void gpu_apply_freq(long target) {
    if (!g_gpu.available || target <= 0 || g_gpu.ownership_lost) return;
    if (!g_gpu.boosted) {
        long cur = 0;
        if (!read_long_file(g_gpu.path, &cur) || target <= cur) return;
        char val[32];
        snprintf(val, sizeof(val), "%ld", target);
        if (write_file_str(g_gpu.path, val)) {
            g_gpu.prev_freq = cur;
            g_gpu.written_freq = target;
            g_gpu.boosted = true;
            g_gpu.restore_retries = 0;
            g_gpu.next_retry_ms = 0;
        }
        return;
    }
    if (target == g_gpu.written_freq) {
        g_gpu.restore_retries = 0;
        g_gpu.next_retry_ms = 0;
        return;
    }
    long cur = 0;
    if (!read_long_file(g_gpu.path, &cur)) return;
    if (cur != g_gpu.written_freq) {
        g_gpu.boosted = false;
        g_gpu.ownership_lost = true;
        g_gpu.restore_retries = 0;
        g_gpu.next_retry_ms = 0;
        g_gpu.next_adapt_ms = 0;
        return;
    }
    if (target <= g_gpu.prev_freq) {
        gpu_set_boost(false);
        return;
    }
    char val[32];
    snprintf(val, sizeof(val), "%ld", target);
    if (write_file_str(g_gpu.path, val)) {
        g_gpu.written_freq = target;
        g_gpu.restore_retries = 0;
        g_gpu.next_retry_ms = 0;
    }
}

static void gpu_set_boost(bool on) {
    if (!g_gpu.available) return;
    if (on) {
        g_gpu.ownership_lost = false;
        g_gpu.restore_retries = 0;
        g_gpu.next_retry_ms = 0;
        long target = g_gpu.boost_freq_mid;
        if (g_gpu.busy_avail) {
            long busy = read_gpu_busy();
            target = (busy >= GPU_BUSY_HIGH) ? g_gpu.boost_freq_high : g_gpu.boost_freq_low;
        }
        gpu_apply_freq(target);
        if (g_gpu.busy_avail && !g_gpu.ownership_lost)
            g_gpu.next_adapt_ms = now_ms() + GPU_ADAPT_MS;
    } else {
        g_gpu.next_adapt_ms = 0;
        if (!g_gpu.boosted) { g_gpu.ownership_lost = false; return; }
        long cur = 0;
        if (!read_long_file(g_gpu.path, &cur)) {
            if (++g_gpu.restore_retries <= GPU_RETRY_MAX) g_gpu.next_retry_ms = now_ms() + GPU_RETRY_MS;
            else { g_gpu.boosted = false; g_gpu.restore_retries = 0; g_gpu.next_retry_ms = 0; }
            return;
        }
        if (cur != g_gpu.written_freq) {
            g_gpu.boosted = false;
            g_gpu.ownership_lost = true;
            g_gpu.restore_retries = 0;
            g_gpu.next_retry_ms = 0;
            return;
        }
        char val[32];
        snprintf(val, sizeof(val), "%ld", g_gpu.prev_freq);
        if (write_file_str(g_gpu.path, val)) {
            long verify = 0;
            if (read_long_file(g_gpu.path, &verify) && verify == g_gpu.prev_freq) {
                g_gpu.boosted = false;
                g_gpu.ownership_lost = false;
                g_gpu.restore_retries = 0;
                g_gpu.next_retry_ms = 0;
                return;
            }
        }
        if (++g_gpu.restore_retries <= GPU_RETRY_MAX) g_gpu.next_retry_ms = now_ms() + GPU_RETRY_MS;
        else { g_gpu.boosted = false; g_gpu.restore_retries = 0; g_gpu.next_retry_ms = 0; }
    }
}

static void gpu_adapt_step() {
    if (!g_gpu.available || !g_gpu.busy_avail || g_gpu.ownership_lost) {
        g_gpu.next_adapt_ms = 0;
        return;
    }
    long busy = read_gpu_busy();
    if (busy < 0) {
        g_gpu.next_adapt_ms = 0;
        return;
    }
    if (busy >= GPU_BUSY_HIGH) {
        gpu_apply_freq(g_gpu.boost_freq_high);
    } else if (busy <= GPU_BUSY_LOW) {
        if (g_gpu.boosted) gpu_set_boost(false);
    } else {
        gpu_apply_freq(g_gpu.boost_freq_low);
    }
    g_gpu.next_adapt_ms = g_gpu.ownership_lost ? 0 : (now_ms() + GPU_ADAPT_MS);
}

// ---- Thread tracking with full save/restore ----
enum Tier { TIER_NORM = 0, TIER_CRIT = 1, TIER_UI = 2, TIER_BG = 3, TIER_INACTIVE_UI = 4 };

struct TrackedThread {
    bool in_use;
    pid_t tgid, tid;
    uint64_t starttime;
    k_sched_attr orig_attr;
    cpu_set_t orig_mask;
    Tier tier;
    bool high_prio;   // true = Prime-core EAS steering (CRIT render/input or active FG OHOS app)
    bool rt;          // true = optional lightweight SCHED_FIFO(1) for ultra-short core threads
    bool applied_burst;
    uint64_t seen_gen;
};
static TrackedThread g_tracked[MAX_TRACKED];
static uint64_t g_scan_gen = 0;

struct AppCpuSample {
    bool in_use;
    pid_t pid;
    uint64_t starttime;
    uint64_t prev_ticks;
    int idle_scans;
    uint64_t seen_gen;
};
static AppCpuSample g_app_samples[MAX_APP_SAMPLES];

static uint64_t update_app_sample(pid_t pid, uint64_t st, uint64_t cur_ticks) {
    int free_idx = -1;
    for (int i = 0; i < MAX_APP_SAMPLES; i++) {
        if (g_app_samples[i].in_use) {
            if (g_app_samples[i].pid == pid && g_app_samples[i].starttime == st) {
                uint64_t delta = (cur_ticks >= g_app_samples[i].prev_ticks)
                                     ? (cur_ticks - g_app_samples[i].prev_ticks) : 0;
                g_app_samples[i].prev_ticks = cur_ticks;
                g_app_samples[i].idle_scans = (delta > 0) ? 0 : (g_app_samples[i].idle_scans + 1);
                g_app_samples[i].seen_gen = g_scan_gen;
                return delta;
            }
        } else if (free_idx < 0) free_idx = i;
    }
    if (free_idx >= 0) {
        g_app_samples[free_idx] = { true, pid, st, cur_ticks, 0, g_scan_gen };
    }
    return 0;
}

static int get_app_idle_scans(pid_t pid, uint64_t st) {
    for (int i = 0; i < MAX_APP_SAMPLES; i++) {
        if (g_app_samples[i].in_use && g_app_samples[i].pid == pid && g_app_samples[i].starttime == st)
            return g_app_samples[i].idle_scans;
    }
    return 0;
}

static bool verify_tid(pid_t tgid, pid_t tid, uint64_t st) {
    uid_t u = 0; uint64_t cur = 0;
    return get_proc_uid(tgid, &u) && u == g_uid &&
           read_stat_info(tgid, tid, nullptr, &cur) && cur == st;
}

static void restore_slot(TrackedThread *t, bool force_drop) {
    if (!t->in_use) return;
    if (!verify_tid(t->tgid, t->tid, t->starttime)) { t->in_use = false; return; }
    bool ok = true;
    k_sched_attr a = t->orig_attr;
    a.size = sizeof(a);
    a.sched_flags &= ~(uint64_t)(SCHED_FLAG_KEEP_POLICY | SCHED_FLAG_KEEP_PARAMS);
    if (g_has_uclamp) a.sched_flags |= SCHED_FLAG_UTIL_CLAMP_MIN | SCHED_FLAG_UTIL_CLAMP_MAX;
    else a.sched_flags &= ~(uint64_t)(SCHED_FLAG_UTIL_CLAMP_MIN | SCHED_FLAG_UTIL_CLAMP_MAX);
    if (k_sched_setattr(t->tid, &a) != 0 && errno != ESRCH) ok = false;
    if (sched_setaffinity(t->tid, sizeof(cpu_set_t), &t->orig_mask) != 0 && errno != ESRCH) ok = false;
    if (ok || force_drop) t->in_use = false;
}

static void restore_all_tracked(bool force_drop) {
    for (int i = 0; i < MAX_TRACKED; i++)
        if (g_tracked[i].in_use) restore_slot(&g_tracked[i], force_drop);
}

static TrackedThread *find_or_create_tracked(pid_t tgid, pid_t tid, uint64_t st) {
    int free_idx = -1;
    for (int i = 0; i < MAX_TRACKED; i++) {
        if (g_tracked[i].in_use) {
            if (g_tracked[i].tid == tid) {
                if (g_tracked[i].tgid == tgid && g_tracked[i].starttime == st) return &g_tracked[i];
                g_tracked[i].in_use = false;
                if (free_idx < 0) free_idx = i;
            }
        } else if (free_idx < 0) free_idx = i;
    }
    if (free_idx < 0) return nullptr;
    TrackedThread *t = &g_tracked[free_idx];
    memset(t, 0, sizeof(*t));
    if (k_sched_getattr(tid, &t->orig_attr) != 0 ||
        sched_getaffinity(tid, sizeof(cpu_set_t), &t->orig_mask) != 0) {
        return nullptr; // Refuse to modify if original state cannot be saved
    }
    t->in_use = true;
    t->tgid = tgid; t->tid = tid; t->starttime = st;
    return t;
}

static void apply_tracked(TrackedThread *t, bool burst) {
    if (!verify_tid(t->tgid, t->tid, t->starttime)) return;
    bool orig_rt = (t->orig_attr.sched_policy == SCHED_FIFO || t->orig_attr.sched_policy == SCHED_RR);
    k_sched_attr attr = {};
    attr.size = sizeof(attr);
    const cpu_set_t *mask = &g_big_mask;

    bool sched_ok = true;
    if (t->tier == TIER_CRIT || t->tier == TIER_UI) {
        bool applied_rt = false;
        if (burst && t->tier == TIER_CRIT && t->rt && !orig_rt && g_rt_ok) {
            k_sched_attr rt_attr = {};
            rt_attr.size = sizeof(rt_attr);
            rt_attr.sched_policy = SCHED_FIFO;
            rt_attr.sched_priority = 1;
            rt_attr.sched_flags = SCHED_FLAG_RESET_ON_FORK;
            if (g_has_uclamp) {
                rt_attr.sched_flags |= SCHED_FLAG_UTIL_CLAMP_MIN | SCHED_FLAG_UTIL_CLAMP_MAX;
                rt_attr.sched_util_min = burst ? 768 : 384;
                rt_attr.sched_util_max = 1024;
            }
            if (k_sched_setattr(t->tid, &rt_attr) == 0) {
                applied_rt = true;
            } else if (errno == ESRCH) {
                return;
            } else if (errno == EPERM || errno == EINVAL) {
                g_rt_ok = false;
            }
        }
        if (!applied_rt) {
            if (orig_rt) {
                attr.sched_flags = SCHED_FLAG_KEEP_POLICY | SCHED_FLAG_KEEP_PARAMS;
            } else {
                attr.sched_policy = SCHED_OTHER;
                attr.sched_nice = (t->tier == TIER_CRIT) ? (t->high_prio ? -12 : -8)
                                                         : (t->high_prio ? -10 : -6);
                attr.sched_flags = SCHED_FLAG_RESET_ON_FORK;
            }
            if (g_has_uclamp) {
                attr.sched_flags |= SCHED_FLAG_UTIL_CLAMP_MIN | SCHED_FLAG_UTIL_CLAMP_MAX;
                if (t->high_prio) {
                    // EAS Prime-core steering for critical render/input & active foreground OHOS app
                    attr.sched_util_min = burst ? 768 : 384;
                } else if (t->tier == TIER_CRIT) {
                    attr.sched_util_min = burst ? 512 : 256;
                } else {
                    // Persistent system UI (foundation/sceneboard/host RenderThread)
                    attr.sched_util_min = burst ? 512 : 256;
                }
                attr.sched_util_max = 1024;
            }
            if (k_sched_setattr(t->tid, &attr) != 0 && errno != ESRCH) sched_ok = false;
        }
        mask = &g_big_mask;
    } else if (t->tier == TIER_INACTIVE_UI) {
        if (orig_rt) return;
        attr.sched_policy = SCHED_OTHER;
        attr.sched_nice = 0;
        if (g_has_uclamp) {
            attr.sched_flags |= SCHED_FLAG_UTIL_CLAMP_MIN | SCHED_FLAG_UTIL_CLAMP_MAX;
            attr.sched_util_min = 0;
            attr.sched_util_max = 512;
        }
        mask = &g_little_mask;
        if (k_sched_setattr(t->tid, &attr) != 0 && errno != ESRCH) sched_ok = false;
    } else if (t->tier == TIER_BG) {
        if (orig_rt) return;
        attr.sched_policy = SCHED_OTHER;
        attr.sched_nice = 10;
        if (g_has_uclamp) {
            attr.sched_flags |= SCHED_FLAG_UTIL_CLAMP_MIN | SCHED_FLAG_UTIL_CLAMP_MAX;
            attr.sched_util_min = 0;
            attr.sched_util_max = 307;
        }
        mask = &g_little_mask;
        if (k_sched_setattr(t->tid, &attr) != 0 && errno != ESRCH) sched_ok = false;
    } else return;

    sched_setaffinity(t->tid, sizeof(cpu_set_t), mask);
    if (sched_ok) t->applied_burst = burst;
}

static void update_burst(bool burst) {
    for (int i = 0; i < MAX_TRACKED; i++) {
        TrackedThread *t = &g_tracked[i];
        if (t->in_use && (t->tier == TIER_CRIT || t->tier == TIER_UI) && t->applied_burst != burst)
            apply_tracked(t, burst);
    }
}

// ---- Experimental background freeze (pidfd_send_signal, never freezes msh -d) ----
// Using pidfd eliminates PID reuse races completely between validation and SIGSTOP/SIGCONT.
struct FrozenProc { pid_t pid; int pidfd; uint64_t starttime; };
static FrozenProc g_frozen[MAX_FROZEN];
static int g_n_frozen = 0;
static bool g_pidfd_signal_ok = true;

static int parse_nul_argv(const char *buf, size_t len, const char **argv, int max_args) {
    int argc = 0; size_t i = 0;
    while (i < len && argc < max_args) {
        if (buf[i] == '\0') { i++; continue; }
        argv[argc++] = buf + i;
        while (i < len && buf[i] != '\0') i++;
    }
    return argc;
}

static bool is_msh_daemon(const char *cmd, ssize_t cmdlen) {
    if (cmdlen <= 0) return true; // Fail-safe: unreadable cmdline -> treat as daemon and skip freezing
    const char *argv[8];
    int argc = parse_nul_argv(cmd, (size_t)cmdlen, argv, 8);
    if (argc < 2) return true;
    return strcmp(argv[1], "-d") == 0;
}

static int pidfd_sig(int pfd, int sig) {
    return (int)syscall(SYS_pidfd_send_signal, pfd, sig, nullptr, 0U);
}

static bool unfreeze_all() {
    int kept = 0;
    for (int i = 0; i < g_n_frozen; i++) {
        int pfd = g_frozen[i].pidfd;
        if (pidfd_sig(pfd, SIGCONT) == 0 || errno == ESRCH) {
            close(pfd);
        } else {
            // Keep entry so next attempt retries SIGCONT on the exact same pidfd
            g_frozen[kept++] = g_frozen[i];
        }
    }
    g_n_frozen = kept;
    return g_n_frozen == 0;
}

static void freeze_ohos() {
    if (!g_pidfd_signal_ok || g_n_frozen > 0) return;
    DIR *proc = opendir("/proc");
    if (!proc) return;
    dirent *de;
    while ((de = readdir(proc)) != nullptr && g_n_frozen < MAX_FROZEN) {
        if (!isdigit((unsigned char)de->d_name[0])) continue;
        pid_t pid = (pid_t)atoi(de->d_name);
        if (pid == g_host_pid) continue;

        int pfd = (int)syscall(SYS_pidfd_open, pid, 0U);
        if (pfd < 0) {
            if (errno == ENOSYS) { g_pidfd_signal_ok = false; break; }
            continue;
        }

        // Validate identity strictly AFTER acquiring pidfd so PID cannot be reused before SIGSTOP
        uid_t u = 0;
        char epath[64], exe[256];
        char cpath[64], cmd[512] = "";
        char state = 0; uint64_t st = 0;
        bool ok = get_proc_uid(pid, &u) && u == g_uid;
        if (ok) {
            snprintf(epath, sizeof(epath), "/proc/%d/exe", pid);
            ssize_t en = readlink(epath, exe, sizeof(exe) - 1);
            ok = (en > 0);
            if (ok) { exe[en] = '\0'; ok = (strstr(exe, "libmsh.so") != nullptr); }
        }
        if (ok) {
            snprintf(cpath, sizeof(cpath), "/proc/%d/cmdline", pid);
            ssize_t cmdlen = read_file_buf(cpath, cmd, sizeof(cmd));
            ok = (cmdlen > 0 && !is_msh_daemon(cmd, cmdlen));
        }
        if (ok) {
            ok = read_stat_info(pid, pid, &state, &st) && state != 'T' && state != 't' && state != 'Z';
        }
        if (!ok) { close(pfd); continue; }

        if (pidfd_sig(pfd, SIGSTOP) == 0) {
            g_frozen[g_n_frozen++] = { pid, pfd, st };
        } else {
            if (errno == ENOSYS) { g_pidfd_signal_ok = false; close(pfd); break; }
            close(pfd);
        }
    }
    closedir(proc);
}

// Forward declarations (defined below in process classification section)
static Tier classify_ohos(const char *comm, const char *cmd, size_t cmdlen, char *out_name, size_t cap);
static bool is_persistent_sysui(const char *name);

// ---- Watermark-triggered incremental cold-page reclaim (no oom_score_adj mutation) ----
// Batches process_madvise(MADV_PAGEOUT) so stdin commands (`fg`, `unfreeze`, `quit`) are never starved.
static bool read_meminfo(uint64_t *avail_kb, uint64_t *total_kb) {
    char buf[2048];
    if (read_file_buf("/proc/meminfo", buf, sizeof(buf)) <= 0) return false;
    bool got_a = false, got_t = false;
    char *p = buf;
    while (*p && (!got_a || !got_t)) {
        if (strncmp(p, "MemTotal:", 9) == 0) {
            *total_kb = strtoull(p + 9, nullptr, 10);
            got_t = true;
        } else if (strncmp(p, "MemAvailable:", 13) == 0) {
            *avail_kb = strtoull(p + 13, nullptr, 10);
            got_a = true;
        }
        p = strchr(p, '\n');
        if (!p) break;
        p++;
    }
    return got_a && got_t && *total_kb > 0;
}

static bool is_cold_anon_vma(const char *perms, const char *path) {
    if (strncmp(perms, "rw-p", 4) != 0) return false;
    if (!path || path[0] == '\0') return true;
    if (strncmp(path, "[anon:", 6) == 0 || strcmp(path, "[heap]") == 0) return true;
    return false;
}

static void reclaim_one_proc(int pfd, pid_t pid) {
    char mpath[64];
    snprintf(mpath, sizeof(mpath), "/proc/%d/maps", pid);
    FILE *fp = fopen(mpath, "re");
    if (!fp) return;
    iovec iovs[32];
    size_t niov = 0;
    size_t budget_bytes = 32UL << 20; // Cap per-process reclaim to 32 MB per pass for bounded latency
    size_t queued_bytes = 0;
    char line[512];
    while (fgets(line, sizeof(line), fp) != nullptr && budget_bytes > 0) {
        unsigned long start = 0, end = 0;
        char perms[8] = "";
        int pos = 0;
        if (sscanf(line, "%lx-%lx %7s %*x %*s %*u %n", &start, &end, perms, &pos) < 3) continue;
        if (end <= start) continue;
        size_t len = (size_t)(end - start);
        if (len < (64UL << 10) || len > (32UL << 20)) continue;
        const char *p = (pos > 0 && (size_t)pos < strlen(line)) ? line + pos : "";
        while (*p == ' ' || *p == '\t') p++;
        char pbuf[256];
        snprintf(pbuf, sizeof(pbuf), "%s", p);
        trim_nl(pbuf);
        if (!is_cold_anon_vma(perms, pbuf)) continue;
        if (len > budget_bytes) len = budget_bytes & ~4095UL;
        if (len == 0) break;
        iovs[niov].iov_base = (void *)start;
        iovs[niov].iov_len = len;
        niov++;
        budget_bytes -= len;
        queued_bytes += len;
        if (niov == 32) {
            long r = syscall(SYS_process_madvise, pfd, iovs, niov, MADV_PAGEOUT, 0U);
            if (r < 0 && errno == ENOSYS) { g_madvise_ok = false; fclose(fp); return; }
            niov = 0;
        }
    }
    fclose(fp);
    if (niov > 0 && queued_bytes > 0 && g_madvise_ok) {
        long r = syscall(SYS_process_madvise, pfd, iovs, niov, MADV_PAGEOUT, 0U);
        if (r < 0 && errno == ENOSYS) g_madvise_ok = false;
    }
}

static void cancel_reclaim() {
    g_reclaim_running = false;
    g_reclaim_total = 0;
    g_reclaim_idx = 0;
}

static void start_cold_reclaim() {
    cancel_reclaim();
    if (!g_madvise_ok) return;
    uint64_t avail_kb = 0, total_kb = 0;
    if (!read_meminfo(&avail_kb, &total_kb)) return;
    uint64_t thresh = total_kb * 35 / 100;
    if (thresh > RECLAIM_LOW_MEM_KB) thresh = RECLAIM_LOW_MEM_KB;
    if (avail_kb >= thresh) return; // RAM is plentiful: skip compression for instant resume

    DIR *proc = opendir("/proc");
    if (!proc) return;
    dirent *de;
    while ((de = readdir(proc)) != nullptr && g_reclaim_total < MAX_FROZEN) {
        if (!isdigit((unsigned char)de->d_name[0])) continue;
        pid_t pid = (pid_t)atoi(de->d_name);
        if (pid == g_host_pid) continue;
        g_reclaim_pids[g_reclaim_total++] = pid;
    }
    closedir(proc);
    if (g_reclaim_total > 0) g_reclaim_running = true;
}

static void step_cold_reclaim() {
    if (!g_reclaim_running || !g_madvise_ok) { cancel_reclaim(); return; }
    int processed = 0;
    while (g_reclaim_idx < g_reclaim_total && processed < RECLAIM_BATCH_MAX && g_madvise_ok) {
        pid_t pid = g_reclaim_pids[g_reclaim_idx++];
        processed++;

        int pfd = (int)syscall(SYS_pidfd_open, pid, 0U);
        if (pfd < 0) continue;

        uid_t u = 0;
        char epath[64], exe[256];
        char cpath[64], comm[64] = "", cmd[512] = "";
        uint64_t st = 0;
        bool ok = get_proc_uid(pid, &u) && u == g_uid;
        if (ok) {
            snprintf(epath, sizeof(epath), "/proc/%d/exe", pid);
            ssize_t en = readlink(epath, exe, sizeof(exe) - 1);
            ok = (en > 0);
            if (ok) { exe[en] = '\0'; ok = (strstr(exe, "libmsh.so") != nullptr); }
        }
        if (ok) {
            snprintf(cpath, sizeof(cpath), "/proc/%d/cmdline", pid);
            ssize_t cmdlen = read_file_buf(cpath, cmd, sizeof(cmd));
            ok = (cmdlen > 0 && !is_msh_daemon(cmd, cmdlen));
            if (ok) {
                snprintf(cpath, sizeof(cpath), "/proc/%d/comm", pid);
                read_file_buf(cpath, comm, sizeof(comm));
                trim_nl(comm);
                char ohos_name[64] = "";
                Tier tier = classify_ohos(comm, cmd, (size_t)cmdlen, ohos_name, sizeof(ohos_name));
                // Keep hot processes uncompressed so resume is instantaneous
                if (tier == TIER_CRIT || is_persistent_sysui(ohos_name) || is_persistent_sysui(comm))
                    ok = false;
            }
        }
        if (ok) {
            ok = read_stat_info(pid, pid, nullptr, &st);
            if (ok && pid == g_last_active_ui_pid && st == g_last_active_ui_st) ok = false;
        }
        if (ok) reclaim_one_proc(pfd, pid);
        close(pfd);
    }
    if (g_reclaim_idx >= g_reclaim_total || !g_madvise_ok) cancel_reclaim();
}

// ---- Process classification & scan ----
static const char *path_base(const char *p) {
    const char *s = strrchr(p, '/'); return s ? s + 1 : p;
}

static bool is_crit_thread(const char *ohos, const char *tcomm, bool is_main) {
    if (strcmp(ohos, "render_service") == 0)
        return is_main || strcmp(tcomm, "render_service") == 0 ||
               has_prefix(tcomm, "RSHardware") || has_prefix(tcomm, "RSUniRender") ||
               has_prefix(tcomm, "VSync");
    if (strcmp(ohos, "composer_host") == 0 || strcmp(ohos, "multimodalinput") == 0 ||
        strcmp(ohos, "audio_host") == 0)
        return is_main;
    return false;
}

static bool is_rt_thread(const char *ohos, const char *tcomm, bool is_main) {
    if (strcmp(ohos, "render_service") == 0)
        return has_prefix(tcomm, "VSync") || has_prefix(tcomm, "RSHardware");
    if (strcmp(ohos, "composer_host") == 0 || strcmp(ohos, "multimodalinput") == 0)
        return is_main;
    return false;
}

static bool is_ui_thread(const char *tcomm) {
    return has_prefix(tcomm, "RSRender") || has_prefix(tcomm, "RSUniRender") ||
           has_prefix(tcomm, "RSHardware") || has_prefix(tcomm, "1.ui") ||
           has_prefix(tcomm, "1.raster") || strcmp(tcomm, "RenderThread") == 0 ||
           has_prefix(tcomm, "ArkTS") || has_prefix(tcomm, "zink") ||
           has_prefix(tcomm, "gallium") || has_prefix(tcomm, "VSync") ||
           strcmp(tcomm, "vsync") == 0;
}

static Tier classify_ohos(const char *comm, const char *cmd, size_t cmdlen, char *out_name, size_t cap) {
    const char *argv[16];
    int argc = parse_nul_argv(cmd, cmdlen, argv, 16);
    const char *prog_base = comm;
    const char *host_name = nullptr;
    if (argc >= 3 && argv[2][0] == '/') {
        prog_base = path_base(argv[2]);
        if (strcmp(prog_base, "hdf_devhost") == 0) {
            for (int i = 3; i + 1 < argc; i++)
                if (strcmp(argv[i], "-n") == 0) { host_name = argv[i + 1]; break; }
        }
    }
    const char *name = host_name ? host_name : (comm[0] ? comm : prog_base);
    snprintf(out_name, cap, "%s", name);

    if (strcmp(name, "render_service") == 0 || strcmp(name, "multimodalinput") == 0 ||
        strcmp(name, "composer_host") == 0 || strcmp(name, "allocator_host") == 0 ||
        strcmp(name, "audio_host") == 0 || strcmp(name, "audio_server") == 0)
        return TIER_CRIT;
    if (strcmp(name, "hilogd") == 0 || strcmp(name, "hiview") == 0 ||
        strcmp(name, "hiviewdfx") == 0 || strcmp(name, "hisysevent") == 0 ||
        strcmp(name, "faultloggerd") == 0 || strcmp(name, "hidumper_servic") == 0 ||
        strcmp(name, "hianalytics") == 0 || strcmp(name, "bytrace") == 0 ||
        strcmp(name, "hitrace") == 0 || strcmp(name, "hiprofiler") == 0 ||
        strcmp(name, "cloudfiledaemon") == 0 || strcmp(name, "backup_sa") == 0 ||
        strcmp(name, "update_service") == 0 || strcmp(name, "oaid_service") == 0 ||
        strcmp(name, "ad_service") == 0 || strcmp(name, "stats_service") == 0 ||
        strcmp(name, "battery_stats") == 0)
        return TIER_BG;
    if (strcmp(name, "foundation") == 0 || strcmp(name, "appspawn") == 0 ||
        strcmp(name, "nwebspawn") == 0 || strcmp(name, "sceneboard") == 0 ||
        has_prefix(comm, "com.") || has_prefix(comm, "ohos."))
        return TIER_UI;
    return TIER_NORM;
}

static bool is_persistent_sysui(const char *name) {
    return strcmp(name, "foundation") == 0 || strcmp(name, "appspawn") == 0 ||
           strcmp(name, "nwebspawn") == 0 || strcmp(name, "sceneboard") == 0 ||
           strstr(name, "sceneboard") != nullptr || strstr(name, "systemui") != nullptr ||
           strstr(name, "inputmethod") != nullptr;
}

static void scan_and_apply(bool burst) {
    g_scan_gen++;

    // Boost Android host RenderThread & AAudio threads
    {
        char tdir[64];
        snprintf(tdir, sizeof(tdir), "/proc/%d/task", g_host_pid);
        if (DIR *td = opendir(tdir)) {
            dirent *te;
            while ((te = readdir(td)) != nullptr) {
                if (!isdigit((unsigned char)te->d_name[0])) continue;
                pid_t tid = (pid_t)atoi(te->d_name);
                char tcpath[96], tcomm[64] = "";
                snprintf(tcpath, sizeof(tcpath), "/proc/%d/task/%d/comm", g_host_pid, tid);
                if (read_file_buf(tcpath, tcomm, sizeof(tcomm)) <= 0) continue;
                trim_nl(tcomm);
                if (strcmp(tcomm, "RenderThread") == 0 || has_prefix(tcomm, "aaudio")) {
                    uint64_t st = 0;
                    if (!read_stat_info(g_host_pid, tid, nullptr, &st)) continue;
                    if (auto *t = find_or_create_tracked(g_host_pid, tid, st)) {
                        t->tier = TIER_UI; t->high_prio = false; t->rt = false; t->seen_gen = g_scan_gen;
                        apply_tracked(t, burst);
                    }
                }
            }
            closedir(td);
        }
    }

    // Collect candidate HarmonyOS (libmsh.so) processes under trusted g_uid
    struct ProcInfo { pid_t pid; uint64_t st; Tier tier; char name[64]; bool is_bundle; uint64_t delta; };
    ProcInfo procs[192];
    int n_procs = 0;
    pid_t active_ui_pid = 0;
    uint64_t best_delta = 0;

    DIR *proc = opendir("/proc");
    if (!proc) return;
    dirent *de;
    while ((de = readdir(proc)) != nullptr && n_procs < 192) {
        if (!isdigit((unsigned char)de->d_name[0])) continue;
        pid_t pid = (pid_t)atoi(de->d_name);
        uid_t u = 0;
        if (!get_proc_uid(pid, &u) || u != g_uid) continue;

        char epath[64], exe[256];
        snprintf(epath, sizeof(epath), "/proc/%d/exe", pid);
        ssize_t en = readlink(epath, exe, sizeof(exe) - 1);
        if (en <= 0) continue;
        exe[en] = '\0';
        if (!strstr(exe, "libmsh.so")) continue;

        char cpath[64], comm[64] = "", cmd[512] = "";
        snprintf(cpath, sizeof(cpath), "/proc/%d/comm", pid);
        if (read_file_buf(cpath, comm, sizeof(comm)) <= 0) continue;
        trim_nl(comm);

        snprintf(cpath, sizeof(cpath), "/proc/%d/cmdline", pid);
        ssize_t cmdlen = read_file_buf(cpath, cmd, sizeof(cmd));
        if (cmdlen < 0) cmdlen = 0;
        if (is_msh_daemon(cmd, cmdlen)) continue;

        char ohos_name[64] = "";
        Tier tier = classify_ohos(comm, cmd, (size_t)cmdlen, ohos_name, sizeof(ohos_name));
        if (tier == TIER_NORM) continue;

        uint64_t st = 0, ticks = 0;
        if (!read_stat_info(pid, pid, nullptr, &st, &ticks)) continue;
        bool is_bundle = (tier == TIER_UI) && !is_persistent_sysui(ohos_name) && !is_persistent_sysui(comm);
        uint64_t delta = is_bundle ? update_app_sample(pid, st, ticks) : 0;
        if (is_bundle && delta > best_delta) {
            best_delta = delta;
            active_ui_pid = pid;
            g_last_active_ui_pid = pid;
            g_last_active_ui_st = st;
        }

        ProcInfo &pi = procs[n_procs++];
        pi.pid = pid; pi.st = st; pi.tier = tier; pi.is_bundle = is_bundle; pi.delta = delta;
        snprintf(pi.name, sizeof(pi.name), "%s", ohos_name);
    }
    closedir(proc);

    // Apply per-thread policies with active foreground Prime steering & inactive app demotion
    for (int p = 0; p < n_procs; p++) {
        ProcInfo &pi = procs[p];
        // Re-verify process identity (UID + starttime) before Pass 2 to prevent PID reuse races
        if (!verify_tid(pi.pid, pi.pid, pi.st)) continue;
        Tier eff_tier = pi.tier;
        if (pi.is_bundle && pi.pid != active_ui_pid && get_app_idle_scans(pi.pid, pi.st) >= 2) {
            eff_tier = TIER_INACTIVE_UI;
        }

        char tdir[64];
        snprintf(tdir, sizeof(tdir), "/proc/%d/task", pi.pid);
        DIR *td = opendir(tdir);
        if (!td) continue;
        dirent *te;
        while ((te = readdir(td)) != nullptr) {
            if (!isdigit((unsigned char)te->d_name[0])) continue;
            pid_t tid = (pid_t)atoi(te->d_name);
            char tcpath[96], tcomm[64] = "";
            snprintf(tcpath, sizeof(tcpath), "/proc/%d/task/%d/comm", pi.pid, tid);
            if (read_file_buf(tcpath, tcomm, sizeof(tcomm)) <= 0) continue;
            trim_nl(tcomm);

            bool is_main = (tid == pi.pid);
            bool ui_thr = is_main || is_ui_thread(tcomm);
            if ((eff_tier == TIER_UI || eff_tier == TIER_INACTIVE_UI) && !ui_thr) continue;

            bool high = false;
            bool rt = false;
            if (eff_tier == TIER_CRIT) {
                high = is_crit_thread(pi.name, tcomm, is_main);
                rt = is_rt_thread(pi.name, tcomm, is_main);
            } else if (eff_tier == TIER_UI && pi.pid == active_ui_pid) {
                high = ui_thr;
            }

            uint64_t tst = 0;
            if (!read_stat_info(pi.pid, tid, nullptr, &tst)) continue;
            if (auto *t = find_or_create_tracked(pi.pid, tid, tst)) {
                t->tier = eff_tier; t->high_prio = high; t->rt = rt; t->seen_gen = g_scan_gen;
                apply_tracked(t, burst);
            }
        }
        closedir(td);
    }

    for (int i = 0; i < MAX_APP_SAMPLES; i++)
        if (g_app_samples[i].in_use && g_app_samples[i].seen_gen != g_scan_gen)
            g_app_samples[i].in_use = false;

    for (int i = 0; i < MAX_TRACKED; i++)
        if (g_tracked[i].in_use && g_tracked[i].seen_gen != g_scan_gen)
            restore_slot(&g_tracked[i], false);
}

static void write_stdout(const char *s) {
    ssize_t r = write(STDOUT_FILENO, s, strlen(s));
    (void)r;
}

int main(int argc, char **argv) {
    if (argc < 3 || geteuid() != 0) return 1;
    char *e1 = nullptr, *e2 = nullptr;
    unsigned long uid_v = strtoul(argv[1], &e1, 10);
    long pid_v = strtol(argv[2], &e2, 10);
    if (!e1 || *e1 != '\0' || !e2 || *e2 != '\0' || pid_v <= 1) return 1;
    g_uid = (uid_t)uid_v;
    g_host_pid = (pid_t)pid_v;

    if (!verify_package_uid("moe.n4tsu.ash", g_uid)) return 2;
    uid_t host_u = 0;
    if (!get_proc_uid(g_host_pid, &host_u) || host_u != g_uid) return 3;

    int pidfd = (int)syscall(SYS_pidfd_open, g_host_pid, 0U);

    sigset_t smask;
    sigemptyset(&smask);
    sigaddset(&smask, SIGINT);
    sigaddset(&smask, SIGTERM);
    sigaddset(&smask, SIGHUP);
    sigprocmask(SIG_BLOCK, &smask, nullptr);
    int sigfd = signalfd(-1, &smask, SFD_NONBLOCK | SFD_CLOEXEC);

    fcntl(STDIN_FILENO, F_SETFL, fcntl(STDIN_FILENO, F_GETFL, 0) | O_NONBLOCK);

    probe_uclamp();
    detect_cpu_topology();
    detect_gpu();
    write_stdout("READY\n");

    bool fg = false;
    bool burst = false;
    int64_t burst_start = 0, burst_until = 0, cooldown_until = 0;
    int64_t freeze_at = 0;
    int64_t reclaim_at = 0;
    int64_t next_scan = 0;
    bool quit = false;

    char linebuf[512];
    size_t linelen = 0;

    auto handle_line = [&](const char *line) {
        int64_t now = now_ms();
        if (strcmp(line, "fg") == 0) {
            freeze_at = 0;
            reclaim_at = 0;
            cancel_reclaim();
            unfreeze_all();
            fg = true;
            gpu_set_idle_guard(true);
            scan_and_apply(burst);
            next_scan = now + FG_RESCAN_MS;
        } else if (strncmp(line, "bg", 2) == 0) {
            int f_flag = 0, r_flag = 0;
            sscanf(line + 2, "%d %d", &f_flag, &r_flag);
            bool want_freeze = (f_flag != 0);
            bool want_reclaim = (r_flag != 0);
            fg = false;
            burst = false;
            gpu_set_boost(false);
            gpu_set_idle_guard(false);
            restore_all_tracked(false);
            if (!want_freeze) {
                freeze_at = 0;
                unfreeze_all();
            } else {
                freeze_at = now + FREEZE_DELAY_MS;
            }
            if (!want_reclaim) {
                reclaim_at = 0;
                cancel_reclaim();
            } else {
                reclaim_at = now + RECLAIM_DELAY_MS;
            }
        } else if (strcmp(line, "touch 1") == 0) {
            if (!fg) return;
            if (!burst && now >= cooldown_until) {
                burst_start = now;
                burst = true;
                gpu_set_boost(true);
                update_burst(true);
            }
            if (burst && now - burst_start < TOUCH_MAX_BURST) {
                int64_t t = now + TOUCH_HOLD_MS;
                if (t > burst_start + TOUCH_MAX_BURST) t = burst_start + TOUCH_MAX_BURST;
                burst_until = t;
            }
        } else if (strcmp(line, "touch 0") == 0) {
            if (burst) {
                int64_t t = now + TOUCH_HOLD_MS;
                if (t < burst_until || burst_until == 0) burst_until = t;
            }
        } else if (strcmp(line, "unfreeze") == 0) {
            freeze_at = 0;
            cancel_reclaim();
            bool ok = unfreeze_all();
            write_stdout(ok ? "OK\n" : "RETRY\n");
        } else if (strcmp(line, "quit") == 0) {
            cancel_reclaim();
            quit = true;
        }
    };

    while (!quit) {
        int64_t now = now_ms();

        if (burst && (!fg || now >= burst_until)) {
            bool hit_cap = (now - burst_start >= TOUCH_MAX_BURST);
            burst = false;
            if (hit_cap) cooldown_until = now + TOUCH_COOLDOWN_MS;
            gpu_set_boost(false);
            update_burst(false);
        }
        if (fg && burst && g_gpu.busy_avail && g_gpu.next_adapt_ms > 0 && now >= g_gpu.next_adapt_ms) {
            gpu_adapt_step();
        }
        if (g_gpu.boosted && (!fg || !burst) && g_gpu.next_retry_ms > 0 && now >= g_gpu.next_retry_ms) {
            gpu_set_boost(false);
        }
        if (g_gpu.idle_boosted && !fg && g_gpu.idle_next_retry_ms > 0 && now >= g_gpu.idle_next_retry_ms) {
            gpu_set_idle_guard(false);
        }
        if (!fg && freeze_at > 0 && now >= freeze_at) {
            freeze_at = 0;
            freeze_ohos();
        }
        if (!fg && reclaim_at > 0 && now >= reclaim_at) {
            reclaim_at = 0;
            start_cold_reclaim();
        }
        if (!fg && g_reclaim_running) {
            step_cold_reclaim();
        }
        if (fg && now >= next_scan) {
            scan_and_apply(burst);
            next_scan = now_ms() + FG_RESCAN_MS;
        }

        // Compute exact event-driven poll timeout (-1 = sleep forever with 0 wakeups!)
        int timeout_ms = -1;
        auto clamp_to = [&](int64_t deadline) {
            if (deadline <= 0) return;
            int rem = (int)(deadline - now_ms());
            if (rem < 5) rem = 5;
            if (timeout_ms < 0 || rem < timeout_ms) timeout_ms = rem;
        };
        if (fg) clamp_to(next_scan);
        if (burst) clamp_to(burst_until);
        if (fg && burst && g_gpu.next_adapt_ms > 0) clamp_to(g_gpu.next_adapt_ms);
        if (g_gpu.boosted && (!fg || !burst) && g_gpu.next_retry_ms > 0) clamp_to(g_gpu.next_retry_ms);
        if (g_gpu.idle_boosted && !fg && g_gpu.idle_next_retry_ms > 0) clamp_to(g_gpu.idle_next_retry_ms);
        if (!fg && freeze_at > 0) clamp_to(freeze_at);
        if (!fg && reclaim_at > 0) clamp_to(reclaim_at);
        if (!fg && g_reclaim_running) clamp_to(now_ms() + RECLAIM_STEP_MS);

        pollfd pfds[3];
        int nfds = 0;
        pfds[nfds++] = { STDIN_FILENO, POLLIN, 0 };
        int sig_idx = -1, pid_idx = -1;
        if (sigfd >= 0) { sig_idx = nfds; pfds[nfds++] = { sigfd, POLLIN, 0 }; }
        if (pidfd >= 0) { pid_idx = nfds; pfds[nfds++] = { pidfd, POLLIN, 0 }; }

        int r = poll(pfds, (nfds_t)nfds, timeout_ms);
        if (r < 0) { if (errno == EINTR) continue; break; }
        if (r == 0) continue;

        if (sig_idx >= 0 && (pfds[sig_idx].revents & POLLIN)) {
            signalfd_siginfo si;
            while (read(sigfd, &si, sizeof(si)) > 0) {}
            break;
        }
        if (pid_idx >= 0 && (pfds[pid_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
            break; // Host process exited
        }
        if (pfds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
            char chunk[256];
            ssize_t n;
            while ((n = read(STDIN_FILENO, chunk, sizeof(chunk))) > 0) {
                for (ssize_t i = 0; i < n; i++) {
                    if (chunk[i] == '\n') {
                        linebuf[linelen] = '\0';
                        if (linelen > 0 && linebuf[linelen - 1] == '\r') linebuf[--linelen] = '\0';
                        if (linelen > 0) handle_line(linebuf);
                        linelen = 0;
                    } else if (linelen + 1 < sizeof(linebuf)) {
                        linebuf[linelen++] = chunk[i];
                    }
                }
            }
            if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) break; // EOF -> cleanup
        }
    }

    // Best-effort final cleanup before exit (retry unfreeze briefly if needed)
    for (int i = 0; i < 3 && !unfreeze_all(); i++) usleep(50000);
    gpu_set_boost(false);
    gpu_set_idle_guard(false);
    restore_all_tracked(true);
    if (pidfd >= 0) close(pidfd);
    if (sigfd >= 0) close(sigfd);
    return 0;
}
