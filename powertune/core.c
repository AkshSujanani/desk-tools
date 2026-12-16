/*
 * core.c - power-saving options, multi-level presets, state v2 tracking,
 *          multi-device hardware discovery, telemetry and memory trimming.
 * See core.h for the public API.
 */
#define _GNU_SOURCE
#include "core.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define STATE_FILE          "/run/powertune.state"
#define LOCK_FILE           "/run/powertune.lock"
#define SYS_PS_DIR          "/sys/class/power_supply"
#define SYS_CPU_DIR         "/sys/devices/system/cpu"
#define SYS_CPUPOL_DIR      "/sys/devices/system/cpu/cpufreq"
#define SYS_USB_DIR         "/sys/bus/usb/devices"
#define SYS_PCI_DIR         "/sys/bus/pci/devices"
#define SYS_I2C_DIR         "/sys/bus/i2c/devices"
#define SYS_NVME_DIR        "/sys/class/nvme"
#define SYS_SCSI_DIR        "/sys/class/scsi_host"
#define SYS_DRM_DIR         "/sys/class/drm"
#define SYS_BL_DIR          "/sys/class/backlight"
#define SYS_NET_DIR         "/sys/class/net"
#define SYS_BLOCK_DIR       "/sys/block"
#define SYS_PPROF_ACPI      "/sys/firmware/acpi/platform_profile"
#define SYS_PPROF_CHOICES   "/sys/firmware/acpi/platform_profile_choices"
#define SYS_PPROF_CLS       "/sys/class/platform-profile"
#define SYS_ASPM_POLICY     "/sys/module/pcie_aspm/parameters/policy"
#define SYS_POWERCAP_DIR    "/sys/class/powercap"
#define SYS_PSTATE_DIR      "/sys/devices/system/cpu/intel_pstate"
#define SYS_THP_ENABLED     "/sys/kernel/mm/transparent_hugepage/enabled"
#define PROC_SYS_VM         "/proc/sys/vm"
#define PROC_NMI_WATCHDOG   "/proc/sys/kernel/nmi_watchdog"
#define PROC_BOOT_ID        "/proc/sys/kernel/random/boot_id"
#define PROC_MEMINFO        "/proc/meminfo"
#define PROC_SWAPS          "/proc/swaps"
#define PROC_PSI_MEM        "/proc/pressure/memory"

#define WIFI_PREFIX         "wifi:"
#define NM_PREFIX           "nm:"
#define ETH_WOL_PREFIX      "ethwol:"
#define ETH_EEE_PREFIX      "etheee:"

#define MAX_C_PATH          512
#define MAX_P_PATH          640
#define MAX_R_PATH          (PATH_MAX + MAX_P_PATH)
#define MAX_DRY_RUN         512
#define DEFAULT_BRIGHTNESS  40

/* ---------- static metadata ---------- */

const OptionInfo option_info[OPT_COUNT] = {
    [OPT_CPU_GOV] = { "CPU governor",
        "Saver levels: 'powersave' on active EPP drivers (intel_pstate, amd_pstate_epp) "
        "or 'schedutil'/'ondemand' on passive drivers so clocks scale dynamically. "
        "Perf/Ultra: 'performance' governor, which holds every core at its highest "
        "clock (fastest response, most heat and power)." },
    [OPT_EPP] = { "Energy preference (EPP)",
        "Balanced: balance_power. Max: power. Perf/Ultra: performance, so the CPU "
        "ramps to full clock immediately. Falls back to Intel energy_perf_bias "
        "when EPP is unavailable." },
    [OPT_TURBO] = { "Turbo boost",
        "Saver levels disable turbo/boost (intel_pstate/no_turbo, cpufreq/boost or "
        "per-policy boost), removing the largest power and heat spikes. Perf/Ultra "
        "force turbo ON in case firmware or another tool switched it off." },
    [OPT_PLATFORM] = { "Firmware platform profile",
        "Saver levels select the firmware's quiet/cool/low-power profile (lower fan "
        "curves and power limits). Perf/Ultra select 'performance', which on many "
        "laptops raises the sustained CPU power limit several-fold." },
    [OPT_GPU_PM] = { "GPU power & freq cap",
        "Saver levels enable GPU runtime PM and cap boost/max clocks (Intel i915/xe) "
        "or set AMD DPM to auto/low. Perf: uncaps boost/max to the hardware maximum. "
        "Ultra: also raises the minimum GPU clock and keeps the GPU awake." },
    [OPT_PCIE_ASPM] = { "PCIe ASPM",
        "Balanced: 'powersave'. Max: 'powersupersave' (deep package C-states). "
        "Perf/Ultra: 'performance' disables link power states for the lowest PCIe "
        "latency at the cost of idle power." },
    [OPT_PCI_PM] = { "PCI / NVMe / I2C PM",
        "Saver levels enable runtime PM (power/control=auto) so idle PCI devices, "
        "NVMe controllers and I2C buses enter D3. Perf/Ultra keep them fully awake "
        "(power/control=on) to avoid wake-up latency." },
    [OPT_SATA_ALPM] = { "SATA / AHCI ALPM",
        "Balanced: 'med_power_with_dipm'. Max: 'min_power_with_partial'. "
        "Perf/Ultra: 'max_performance' keeps SATA links fully active." },
    [OPT_BRIGHTNESS] = { "Dim screen",
        "Dims primary raw backlights to the target percentage (respecting dim-only mode "
        "so an already dimmer screen is never brightened)." },
    [OPT_VM_MEM] = { "VM / ZRAM tuning",
        "ZRAM-aware memory tuning: sets swappiness high (120-150) and page-cluster=0 "
        "when zram-backed, or swappiness=10 and vfs_cache_pressure=50 on disk swap. "
        "Perf/Ultra: transparent huge pages 'always' (faster for large in-memory "
        "workloads such as LLMs and VMs) and swappiness=10 on disk swap." },
    [OPT_WRITEBACK] = { "Batch disk writes",
        "Batches dirty page writeback (15-60 s), extends dirty_expire_centisecs and "
        "enables laptop_mode=5 so storage stays asleep longer." },
    [OPT_NMI] = { "Disable NMI watchdog",
        "Turns off /proc/sys/kernel/nmi_watchdog to stop periodic lockup timer "
        "interrupts from waking idle CPUs and to free a hardware performance counter "
        "(same action at every level; skipped where unsupported)." },
    [OPT_AUDIO] = { "Audio power save",
        "Saver levels enable snd_hda_intel power_save=1, power_save_controller=Y, "
        "snd_ac97_codec power_save=1 and runtime PM for PCI audio controllers. "
        "Perf/Ultra turn codec power saving off (no pops or wake-up delay)." },
    [OPT_USB] = { "USB autosuspend",
        "Saver levels let idle USB devices suspend while skipping keyboards/mice "
        "(HID), USB audio devices and hubs that host HID peripherals. Perf/Ultra "
        "keep every USB device awake (power/control=on)." },
    [OPT_WIFI] = { "Wi-Fi power save",
        "Saver levels enable wireless power saving using iw (with nmcli or driver "
        "sysfs fallbacks); can add a few ms of latency. Perf/Ultra turn Wi-Fi "
        "power saving off for the lowest latency." },
    [OPT_ETH_PM] = { "Ethernet WoL / EEE",
        "Disables Wake-on-LAN (ethtool + device wakeup), enables NIC runtime PM and "
        "turns on Energy Efficient Ethernet (EEE) when supported by the adapter." },
    [OPT_RAPL] = { "CPU power limits (RAPL)",
        "Intel RAPL package limits. Balanced lowers the sustained limit (PL1) to 80%, "
        "Max to 60% (never below 5 W). Perf raises PL1 up to the short-term limit "
        "(PL2) so boost clocks can be held. Ultra also raises PL2 to the maximum the "
        "platform reports. Thermal protection (PROCHOT) stays active." },
    [OPT_CPU_FLOOR] = { "CPU boost & clock floor",
        "Perf: enables intel_pstate HWP dynamic boost (faster ramp-up after I/O "
        "waits). Ultra: also raises each core's minimum clock to its base frequency "
        "so it never drops to idle clocks under load." },
    [OPT_CSTATES] = { "Deep CPU idle states",
        "Perf disables CPU idle states with exit latency above 200 us, Ultra above "
        "20 us, for the lowest wake-up latency (audio, gaming, real-time). Raises idle "
        "power and heat, and on power-limited laptops can lower turbo headroom, "
        "so no preset enables it." },
};

const Preset presets[] = {
    { "saver", "Power saver",
      "Every power-saving option at maximum level, turbo off, quiet firmware profile "
      "and screen dimmed. Longest battery life.",
      {
          [OPT_CPU_GOV]    = OPT_LEVEL_MAX,
          [OPT_EPP]        = OPT_LEVEL_MAX,
          [OPT_TURBO]      = OPT_LEVEL_MAX,
          [OPT_PLATFORM]   = OPT_LEVEL_MAX,
          [OPT_GPU_PM]     = OPT_LEVEL_MAX,
          [OPT_PCIE_ASPM]  = OPT_LEVEL_MAX,
          [OPT_PCI_PM]     = OPT_LEVEL_MAX,
          [OPT_SATA_ALPM]  = OPT_LEVEL_MAX,
          [OPT_BRIGHTNESS] = OPT_LEVEL_MAX,
          [OPT_VM_MEM]     = OPT_LEVEL_MAX,
          [OPT_WRITEBACK]  = OPT_LEVEL_MAX,
          [OPT_NMI]        = OPT_LEVEL_MAX,
          [OPT_AUDIO]      = OPT_LEVEL_MAX,
          [OPT_USB]        = OPT_LEVEL_MAX,
          [OPT_WIFI]       = OPT_LEVEL_MAX,
          [OPT_ETH_PM]     = OPT_LEVEL_MAX,
      } },
    { "balanced", "Balanced",
      "Keeps turbo boost, firmware profile and screen brightness untouched, while "
      "enabling safe runtime, CPU, GPU, PCIe, memory, I/O and radio savers.",
      {
          [OPT_CPU_GOV]    = OPT_LEVEL_BALANCED,
          [OPT_EPP]        = OPT_LEVEL_BALANCED,
          [OPT_TURBO]      = OPT_LEVEL_OFF,
          [OPT_PLATFORM]   = OPT_LEVEL_OFF,
          [OPT_GPU_PM]     = OPT_LEVEL_BALANCED,
          [OPT_PCIE_ASPM]  = OPT_LEVEL_BALANCED,
          [OPT_PCI_PM]     = OPT_LEVEL_BALANCED,
          [OPT_SATA_ALPM]  = OPT_LEVEL_BALANCED,
          [OPT_BRIGHTNESS] = OPT_LEVEL_OFF,
          [OPT_VM_MEM]     = OPT_LEVEL_BALANCED,
          [OPT_WRITEBACK]  = OPT_LEVEL_BALANCED,
          [OPT_NMI]        = OPT_LEVEL_BALANCED,
          [OPT_AUDIO]      = OPT_LEVEL_BALANCED,
          [OPT_USB]        = OPT_LEVEL_BALANCED,
          [OPT_WIFI]       = OPT_LEVEL_BALANCED,
          [OPT_ETH_PM]     = OPT_LEVEL_BALANCED,
      } },
    { "performance", "Performance",
      "Fast and still sensible: turbo on, 'performance' EPP and firmware profile, GPU "
      "clocks uncapped, HWP dynamic boost on. Everything else is left at its original "
      "value. Use on AC power or for heavy work such as compiling or running LLMs.",
      {
          [OPT_EPP]        = OPT_LEVEL_PERF,
          [OPT_TURBO]      = OPT_LEVEL_PERF,
          [OPT_PLATFORM]   = OPT_LEVEL_PERF,
          [OPT_GPU_PM]     = OPT_LEVEL_PERF,
          [OPT_CPU_FLOOR]  = OPT_LEVEL_PERF,
      } },
    { "ultra", "Ultra performance",
      "Pushes the system to its limits: 'performance' governor (all cores at full "
      "clock), raised CPU power limits, GPU minimum clock raised, every PCIe/USB/"
      "SATA/Wi-Fi/audio power saving off and huge pages on. Runs hot and loud and "
      "drains the battery fast. Use on AC power only.",
      {
          [OPT_CPU_GOV]    = OPT_LEVEL_ULTRA,
          [OPT_EPP]        = OPT_LEVEL_ULTRA,
          [OPT_TURBO]      = OPT_LEVEL_ULTRA,
          [OPT_PLATFORM]   = OPT_LEVEL_ULTRA,
          [OPT_GPU_PM]     = OPT_LEVEL_ULTRA,
          [OPT_PCIE_ASPM]  = OPT_LEVEL_ULTRA,
          [OPT_PCI_PM]     = OPT_LEVEL_ULTRA,
          [OPT_SATA_ALPM]  = OPT_LEVEL_ULTRA,
          [OPT_VM_MEM]     = OPT_LEVEL_ULTRA,
          [OPT_NMI]        = OPT_LEVEL_ULTRA,
          [OPT_AUDIO]      = OPT_LEVEL_ULTRA,
          [OPT_USB]        = OPT_LEVEL_ULTRA,
          [OPT_WIFI]       = OPT_LEVEL_ULTRA,
          [OPT_RAPL]       = OPT_LEVEL_ULTRA,
          [OPT_CPU_FLOOR]  = OPT_LEVEL_ULTRA,
      } },
};
const int npresets = (int)(sizeof presets / sizeof presets[0]);

/* ---------- internal state ---------- */

typedef struct {
    int opt_id;
    int level;
    char *path;     /* canonical path (without root_prefix) or tool key */
    char *orig;     /* original value to restore */
    bool touched;   /* used when updating an active option to a new level */
} Entry;

static Entry *entries;
static int nentries;
static int capentries;
static bool opt_partial[OPT_COUNT];

static bool verbose;
static char last_error[512];

static char root_prefix[PATH_MAX];
static bool root_explicit;

static bool dry_run;
static DryRunItem dry_run_items[MAX_DRY_RUN];
static int dry_run_n;

static bool dim_only = true;
static bool dim_only_explicit;
static int brightness_pct = DEFAULT_BRIGHTNESS;
static bool brightness_explicit;
static int active_preset = -1;

/* ---------- configuration & error helpers ---------- */

void core_set_verbose(bool on) { verbose = on; }
const char *core_last_error(void) { return last_error; }

static void normalize_root(const char *src, char *dst, size_t n)
{
    size_t len;
    if (!src || !src[0] || strcmp(src, "/") == 0) {
        dst[0] = '\0';
        return;
    }
    snprintf(dst, n, "%s", src);
    len = strlen(dst);
    while (len > 0 && dst[len - 1] == '/')
        dst[--len] = '\0';
}

void core_set_root(const char *prefix)
{
    normalize_root(prefix, root_prefix, sizeof root_prefix);
    root_explicit = true;
}

const char *core_get_root(void)
{
    if (!root_explicit) {
        const char *env = getenv("POWERTUNE_ROOT");
        if (env && env[0])
            normalize_root(env, root_prefix, sizeof root_prefix);
        else
            root_prefix[0] = '\0';
    }
    return root_prefix;
}

static void core_path(char *dst, size_t n, const char *abs_path)
{
    const char *r = core_get_root();
    if (!r[0])
        snprintf(dst, n, "%s", abs_path);
    else
        snprintf(dst, n, "%s%s", r, abs_path);
}

void core_set_dry_run(bool on) { dry_run = on; }
bool core_get_dry_run(void) { return dry_run; }
int core_dry_run_count(void) { return dry_run_n; }
const DryRunItem *core_dry_run_item(int index)
{
    if (index < 0 || index >= dry_run_n)
        return NULL;
    return &dry_run_items[index];
}
void core_dry_run_clear(void) { dry_run_n = 0; }

static void record_dry_run(int opt_id, const char *path, const char *cur,
                           const char *tgt, bool is_cmd)
{
    DryRunItem *d;
    if (dry_run_n >= MAX_DRY_RUN)
        return;
    d = &dry_run_items[dry_run_n++];
    d->opt_id = opt_id;
    snprintf(d->path, sizeof d->path, "%s", path ? path : "");
    snprintf(d->current, sizeof d->current, "%s", cur ? cur : "");
    snprintf(d->target, sizeof d->target, "%s", tgt ? tgt : "");
    d->is_cmd = is_cmd;
    if (verbose)
        printf("  [dry-run] %-54s %s -> %s\n", d->path, d->current, d->target);
}

void core_set_dim_only(bool on)
{
    dim_only = on;
    dim_only_explicit = true;
}
bool core_get_dim_only(void) { return dim_only; }

void core_set_brightness(int pct)
{
    if (pct < 1) pct = 1;
    if (pct > 100) pct = 100;
    brightness_pct = pct;
    brightness_explicit = true;
}
int core_get_brightness(void) { return brightness_pct; }
int core_get_active_preset(void) { return active_preset; }

static void set_error(const char *what, const char *detail)
{
    snprintf(last_error, sizeof last_error, "%s: %s", what, detail ? detail : "");
    if (verbose)
        fprintf(stderr, "powertune: %s\n", last_error);
}

static char *xstrdup(const char *s)
{
    size_t len = strlen(s) + 1;
    char *p = malloc(len);
    if (p)
        memcpy(p, s, len);
    return p;
}

static void copy_str(char *dst, size_t n, const char *src)
{
    size_t len;
    if (!n)
        return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    len = strlen(src);
    if (len >= n)
        len = n - 1;
    memcpy(dst, src, len);
    dst[len] = '\0';
}

static void path_join(char *dst, size_t n, const char *base, const char *sub)
{
    size_t bl = strlen(base), sl = strlen(sub);
    if (bl + sl + 1 > n) {
        if (n)
            dst[0] = '\0';
        return;
    }
    memcpy(dst, base, bl);
    memcpy(dst + bl, sub, sl);
    dst[bl + sl] = '\0';
}

/* ---------- filesystem helpers (all honor core_get_root) ---------- */

static int mkdir_p(const char *dir)
{
    char tmp[MAX_R_PATH];
    size_t len;
    snprintf(tmp, sizeof tmp, "%s", dir);
    len = strlen(tmp);
    if (len == 0)
        return 0;
    if (tmp[len - 1] == '/')
        tmp[--len] = '\0';
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) < 0 && errno != EEXIST)
                return -1;
            *p = '/';
        }
    }
    if (mkdir(tmp, 0755) < 0 && errno != EEXIST)
        return -1;
    return 0;
}

static int read_raw(const char *abs_path, char *buf, size_t n)
{
    char rpath[MAX_R_PATH];
    int fd;
    ssize_t r;
    size_t len;
    core_path(rpath, sizeof rpath, abs_path);
    fd = open(rpath, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    r = read(fd, buf, n - 1);
    close(fd);
    if (r < 0)
        return -1;
    buf[r] = '\0';
    len = (size_t)r;
    while (len && isspace((unsigned char)buf[len - 1]))
        buf[--len] = '\0';
    return 0;
}

static int read_ll(const char *abs_path, long long *out)
{
    char b[128];
    char *end;
    if (read_raw(abs_path, b, sizeof b) < 0)
        return -1;
    errno = 0;
    long long v = strtoll(b, &end, 10);
    if (end == b || errno)
        return -1;
    *out = v;
    return 0;
}

static int write_raw(const char *abs_path, const char *val)
{
    char rpath[MAX_R_PATH];
    int fd, flags = O_WRONLY | O_CLOEXEC;
    size_t len;
    ssize_t w;
    core_path(rpath, sizeof rpath, abs_path);
    if (core_get_root()[0] != '\0')
        flags |= O_TRUNC;
    fd = open(rpath, flags);
    if (fd < 0)
        return -1;
    len = strlen(val);
    w = write(fd, val, len);
    if (w < 0) {
        int saved = errno;
        close(fd);
        errno = saved;
        return -1;
    }
    close(fd);
    if (w != (ssize_t)len) {
        errno = EIO;
        return -1;
    }
    return 0;
}

static bool path_exists(const char *abs_path)
{
    char rpath[MAX_R_PATH];
    core_path(rpath, sizeof rpath, abs_path);
    return access(rpath, F_OK) == 0;
}

/* Like path_exists() but true for dangling symlinks too (systemd's
 * /run/systemd/units/invocation:* entries point at non-existent targets). */
static bool path_lexists(const char *abs_path)
{
    char rpath[MAX_R_PATH];
    struct stat st;
    core_path(rpath, sizeof rpath, abs_path);
    return lstat(rpath, &st) == 0;
}

static bool path_writable(const char *abs_path)
{
    char rpath[MAX_R_PATH];
    core_path(rpath, sizeof rpath, abs_path);
    if (!dry_run || geteuid() == 0)
        return access(rpath, W_OK) == 0;
    struct stat st;
    if (stat(rpath, &st) < 0)
        return false;
    return (st.st_mode & S_IWUSR) != 0;
}

static DIR *open_sysdir(const char *abs_path)
{
    char rpath[MAX_R_PATH];
    core_path(rpath, sizeof rpath, abs_path);
    return opendir(rpath);
}

static FILE *fopen_sys(const char *abs_path, const char *mode)
{
    char rpath[MAX_R_PATH];
    core_path(rpath, sizeof rpath, abs_path);
    return fopen(rpath, mode);
}

/* ---------- locking & state v2 ---------- */

static int lock_acquire(void)
{
    char rpath[MAX_R_PATH], dir[MAX_R_PATH], *slash;
    int fd;
    core_path(rpath, sizeof rpath, LOCK_FILE);
    snprintf(dir, sizeof dir, "%s", rpath);
    slash = strrchr(dir, '/');
    if (slash) {
        *slash = '\0';
        mkdir_p(dir);
    }
    fd = open(rpath, O_CREAT | O_RDWR | O_CLOEXEC, 0644);
    if (fd < 0) {
        set_error("cannot open lock file", LOCK_FILE);
        return -1;
    }
    while (flock(fd, LOCK_EX) < 0) {
        if (errno != EINTR) {
            close(fd);
            set_error("cannot lock state", LOCK_FILE);
            return -1;
        }
    }
    return fd;
}

static void lock_release(int fd)
{
    if (fd >= 0) {
        flock(fd, LOCK_UN);
        close(fd);
    }
}

static void free_entries(void)
{
    for (int i = 0; i < nentries; i++) {
        free(entries[i].path);
        free(entries[i].orig);
    }
    free(entries);
    entries = NULL;
    nentries = 0;
    capentries = 0;
    memset(opt_partial, 0, sizeof opt_partial);
}

static char *escape_str(const char *s)
{
    size_t len = 0;
    char *out, *p;
    for (const char *c = s; *c; c++)
        len += (*c == '\\' || *c == '\t' || *c == '\n' || *c == '\r') ? 2 : 1;
    out = malloc(len + 1);
    if (!out)
        return NULL;
    p = out;
    for (const char *c = s; *c; c++) {
        if (*c == '\\') { *p++ = '\\'; *p++ = '\\'; }
        else if (*c == '\t') { *p++ = '\\'; *p++ = 't'; }
        else if (*c == '\n') { *p++ = '\\'; *p++ = 'n'; }
        else if (*c == '\r') { *p++ = '\\'; *p++ = 'r'; }
        else *p++ = *c;
    }
    *p = '\0';
    return out;
}

static char *unescape_str(const char *s)
{
    size_t len = strlen(s);
    char *out = malloc(len + 1), *p = out;
    if (!out)
        return NULL;
    for (const char *c = s; *c; c++) {
        if (*c == '\\' && c[1]) {
            c++;
            if (*c == 't') *p++ = '\t';
            else if (*c == 'n') *p++ = '\n';
            else if (*c == 'r') *p++ = '\r';
            else *p++ = *c;
        } else {
            *p++ = *c;
        }
    }
    *p = '\0';
    return out;
}

static Entry *find_entry(const char *path)
{
    for (int i = 0; i < nentries; i++)
        if (strcmp(entries[i].path, path) == 0)
            return &entries[i];
    return NULL;
}

static int add_entry(int opt_id, int level, const char *path, const char *orig)
{
    Entry *existing = find_entry(path);
    if (existing) {
        existing->opt_id = opt_id;
        existing->level = level;
        existing->touched = true;
        return 0;
    }
    if (nentries >= capentries) {
        int newcap = capentries ? capentries * 2 : 64;
        Entry *tmp = realloc(entries, (size_t)newcap * sizeof entries[0]);
        if (!tmp)
            return -1;
        entries = tmp;
        capentries = newcap;
    }
    entries[nentries].opt_id = opt_id;
    entries[nentries].level = level;
    entries[nentries].path = xstrdup(path);
    entries[nentries].orig = xstrdup(orig);
    entries[nentries].touched = true;
    if (!entries[nentries].path || !entries[nentries].orig) {
        free(entries[nentries].path);
        free(entries[nentries].orig);
        return -1;
    }
    nentries++;
    return 0;
}

static void remove_entry_at(int i)
{
    free(entries[i].path);
    free(entries[i].orig);
    if (i < nentries - 1)
        memmove(&entries[i], &entries[i + 1], (size_t)(nentries - i - 1) * sizeof entries[0]);
    nentries--;
}

static void read_boot_id(char *buf, size_t n)
{
    buf[0] = '\0';
    read_raw(PROC_BOOT_ID, buf, n);
}

static void state_save(void)
{
    char rstate[MAX_R_PATH], rtmp[MAX_R_PATH + 32], dir[MAX_R_PATH], *slash;
    char boot_id[128];
    int fd;
    FILE *f;

    core_path(rstate, sizeof rstate, STATE_FILE);
    if (nentries == 0) {
        unlink(rstate);
        return;
    }

    snprintf(dir, sizeof dir, "%s", rstate);
    slash = strrchr(dir, '/');
    if (slash) {
        *slash = '\0';
        mkdir_p(dir);
    }

    snprintf(rtmp, sizeof rtmp, "%s.tmp.XXXXXX", rstate);
    fd = mkstemp(rtmp);
    if (fd < 0) {
        set_error("cannot create temp state file", STATE_FILE);
        return;
    }
    (void)fchmod(fd, 0644);
    f = fdopen(fd, "w");
    if (!f) {
        close(fd);
        unlink(rtmp);
        set_error("cannot open temp state stream", STATE_FILE);
        return;
    }

    read_boot_id(boot_id, sizeof boot_id);
    fprintf(f, "#powertune-state-v2\n");
    if (boot_id[0]) {
        char *eb = escape_str(boot_id);
        if (eb) {
            fprintf(f, "boot_id\t%s\n", eb);
            free(eb);
        }
    }
    fprintf(f, "brightness\t%d\n", brightness_pct);
    fprintf(f, "dim_only\t%d\n", dim_only ? 1 : 0);
    fprintf(f, "preset\t%d\n", active_preset);
    for (int i = 0; i < OPT_COUNT; i++) {
        if (opt_partial[i])
            fprintf(f, "P\t%d\n", i);
    }
    for (int i = 0; i < nentries; i++) {
        char *ep = escape_str(entries[i].path);
        char *eo = escape_str(entries[i].orig);
        if (ep && eo)
            fprintf(f, "E\t%d\t%d\t%s\t%s\n",
                    entries[i].opt_id, entries[i].level, ep, eo);
        free(ep);
        free(eo);
    }

    if (fflush(f) != 0 || ferror(f)) {
        fclose(f);
        unlink(rtmp);
        set_error("failed writing state file", STATE_FILE);
        return;
    }
    if (fclose(f) != 0) {
        unlink(rtmp);
        set_error("failed closing state file", STATE_FILE);
        return;
    }
    if (rename(rtmp, rstate) < 0) {
        unlink(rtmp);
        set_error("failed replacing state file", STATE_FILE);
    }
}

static int infer_opt_id(const char *path)
{
    if (strstr(path, "cpufreq/scaling_governor")) return OPT_CPU_GOV;
    if (strstr(path, "/powercap/")) return OPT_RAPL;
    if (strstr(path, "hwp_dynamic_boost") || strstr(path, "scaling_min_freq")) return OPT_CPU_FLOOR;
    if (strstr(path, "/cpuidle/")) return OPT_CSTATES;
    if (strstr(path, "energy_performance_preference") ||
        strstr(path, "energy_perf_bias")) return OPT_EPP;
    if (strstr(path, "no_turbo") || strstr(path, "/boost")) return OPT_TURBO;
    if (strstr(path, "platform_profile") || strstr(path, "platform-profile")) return OPT_PLATFORM;
    if (strstr(path, "/drm/")) return OPT_GPU_PM;
    if (strstr(path, "pcie_aspm")) return OPT_PCIE_ASPM;
    if (strstr(path, "link_power_management_policy")) return OPT_SATA_ALPM;
    if (strstr(path, "/backlight/")) return OPT_BRIGHTNESS;
    if (strstr(path, "swappiness") || strstr(path, "page-cluster") ||
        strstr(path, "vfs_cache_pressure") || strstr(path, "transparent_hugepage"))
        return OPT_VM_MEM;
    if (strstr(path, "dirty_") || strstr(path, "laptop_mode")) return OPT_WRITEBACK;
    if (strstr(path, "nmi_watchdog")) return OPT_NMI;
    if (strstr(path, "snd_hda_intel") || strstr(path, "snd_ac97_codec")) return OPT_AUDIO;
    if (strstr(path, SYS_USB_DIR)) return OPT_USB;
    if (strncmp(path, WIFI_PREFIX, strlen(WIFI_PREFIX)) == 0 ||
        strncmp(path, NM_PREFIX, strlen(NM_PREFIX)) == 0 ||
        strstr(path, "iwlwifi") || strstr(path, "iwlmvm")) return OPT_WIFI;
    if (strncmp(path, ETH_WOL_PREFIX, strlen(ETH_WOL_PREFIX)) == 0 ||
        strncmp(path, ETH_EEE_PREFIX, strlen(ETH_EEE_PREFIX)) == 0 ||
        strstr(path, SYS_NET_DIR)) return OPT_ETH_PM;
    if (strstr(path, SYS_PCI_DIR) || strstr(path, SYS_I2C_DIR) ||
        strstr(path, SYS_NVME_DIR)) return OPT_PCI_PM;
    return -1;
}

void state_load(void)
{
    FILE *f;
    char *line = NULL;
    size_t cap = 0;
    ssize_t len;
    char cur_boot[128];
    bool is_v2 = false;
    bool first = true;

    free_entries();
    active_preset = -1;

    f = fopen_sys(STATE_FILE, "r");
    if (!f)
        return;

    read_boot_id(cur_boot, sizeof cur_boot);

    while ((len = getline(&line, &cap, f)) != -1) {
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r'))
            line[--len] = '\0';
        if (first) {
            first = false;
            if (strcmp(line, "#powertune-state-v2") == 0) {
                is_v2 = true;
                continue;
            }
        }
        if (!is_v2) {
            char *tab = strchr(line, '\t');
            int oid;
            if (!tab)
                continue;
            *tab = '\0';
            oid = infer_opt_id(line);
            if (oid >= 0)
                add_entry(oid, OPT_LEVEL_BALANCED, line, tab + 1);
            continue;
        }
        if (strncmp(line, "boot_id\t", 8) == 0) {
            char *saved_boot = unescape_str(line + 8);
            if (saved_boot && saved_boot[0] && cur_boot[0] &&
                strcmp(saved_boot, cur_boot) != 0) {
                free(saved_boot);
                free_entries();
                active_preset = -1;
                break;
            }
            free(saved_boot);
        } else if (strncmp(line, "brightness\t", 11) == 0) {
            if (!brightness_explicit) {
                int v = atoi(line + 11);
                if (v >= 1 && v <= 100)
                    brightness_pct = v;
            }
        } else if (strncmp(line, "dim_only\t", 9) == 0) {
            if (!dim_only_explicit)
                dim_only = (atoi(line + 9) != 0);
        } else if (strncmp(line, "preset\t", 7) == 0) {
            active_preset = atoi(line + 7);
        } else if (strncmp(line, "P\t", 2) == 0) {
            int oid = atoi(line + 2);
            if (oid >= 0 && oid < OPT_COUNT)
                opt_partial[oid] = true;
        } else if (strncmp(line, "E\t", 2) == 0) {
            char *p1 = line + 2;
            char *t1 = strchr(p1, '\t');
            char *t2 = t1 ? strchr(t1 + 1, '\t') : NULL;
            char *t3 = t2 ? strchr(t2 + 1, '\t') : NULL;
            int oid, lvl;
            char *path, *orig;
            if (!t1 || !t2 || !t3)
                continue;
            *t1 = *t2 = *t3 = '\0';
            oid = atoi(p1);
            lvl = atoi(t1 + 1);
            path = unescape_str(t2 + 1);
            orig = unescape_str(t3 + 1);
            if (oid >= 0 && oid < OPT_COUNT && path && orig)
                add_entry(oid, lvl, path, orig);
            free(path);
            free(orig);
        }
    }
    free(line);
    fclose(f);
}

bool profile_active(void)
{
    state_load();
    return nentries > 0;
}

/* ---------- knob write/record helpers ---------- */

static bool set_knob_ex(int opt_id, int level, const char *path, const char *val,
                        bool ignore_perm_err)
{
    char orig[256];
    Entry *existing = find_entry(path);

    if (!path_writable(path))
        return false;

    if (read_raw(path, orig, sizeof orig) < 0)
        return false;

    if (dry_run) {
        if (existing)
            existing->touched = true;
        record_dry_run(opt_id, path, orig, val, false);
        return true;
    }

    if (write_raw(path, val) < 0) {
        int err = errno;
        if (ignore_perm_err && (err == EPERM || err == EROFS))
            return false;
        opt_partial[opt_id] = true;
        set_error("could not set", path);
        return false;
    }

    if (add_entry(opt_id, level, path, orig) < 0) {
        opt_partial[opt_id] = true;
        set_error("out of memory recording", path);
        return false;
    }

    if (verbose)
        printf("  %-66s = %s\n", path, val);
    return true;
}

static bool set_knob(int opt_id, int level, const char *path, const char *val)
{
    return set_knob_ex(opt_id, level, path, val, false);
}

/* ---------- token & memory helpers ---------- */

static bool has_token(const char *haystack, const char *tok)
{
    size_t tl = strlen(tok);
    const char *p = haystack;
    while (*p) {
        while (*p && (isspace((unsigned char)*p) || *p == '[' || *p == ']'))
            p++;
        if (!*p)
            break;
        const char *start = p;
        while (*p && !isspace((unsigned char)*p) && *p != '[' && *p != ']')
            p++;
        if ((size_t)(p - start) == tl && strncmp(start, tok, tl) == 0)
            return true;
    }
    return false;
}

static long long mem_kb(const char *key)
{
    FILE *f = fopen_sys(PROC_MEMINFO, "r");
    char line[256];
    long long v = -1;
    size_t kl = strlen(key);
    if (!f)
        return -1;
    while (fgets(line, sizeof line, f)) {
        if (strncmp(line, key, kl) == 0 && line[kl] == ':') {
            long long tmp;
            if (sscanf(line + kl + 1, "%lld", &tmp) == 1)
                v = tmp;
            break;
        }
    }
    fclose(f);
    return v;
}

/* ---------- external tool runner (iw, nmcli, ethtool) ---------- */

static bool path_is_sys_dir(const char *dir)
{
    return strcmp(dir, "/usr/sbin") == 0 || strcmp(dir, "/sbin") == 0 ||
           strcmp(dir, "/usr/bin") == 0 || strcmp(dir, "/bin") == 0;
}

static bool find_tool(const char *name, char *out, size_t n)
{
    const char *root = core_get_root();
    const char *sys_dirs[] = { "/usr/sbin", "/sbin", "/usr/bin", "/bin" };
    const char *path_env = getenv("PATH");

    if (root[0]) {
        for (size_t i = 0; i < sizeof sys_dirs / sizeof sys_dirs[0]; i++) {
            snprintf(out, n, "%s%s/%s", root, sys_dirs[i], name);
            if (access(out, X_OK) == 0)
                return true;
        }
        if (path_env) {
            char *dup = xstrdup(path_env);
            if (dup) {
                char *save = NULL;
                for (char *tok = strtok_r(dup, ":", &save); tok;
                     tok = strtok_r(NULL, ":", &save)) {
                    if (path_is_sys_dir(tok))
                        continue;
                    snprintf(out, n, "%s/%s", tok, name);
                    if (access(out, X_OK) == 0) {
                        free(dup);
                        return true;
                    }
                }
                free(dup);
            }
        }
        return false;
    }

    if (path_env) {
        char *dup = xstrdup(path_env);
        if (dup) {
            char *save = NULL;
            for (char *tok = strtok_r(dup, ":", &save); tok;
                 tok = strtok_r(NULL, ":", &save)) {
                snprintf(out, n, "%s/%s", tok, name);
                if (access(out, X_OK) == 0) {
                    free(dup);
                    return true;
                }
            }
            free(dup);
        }
    }
    for (size_t i = 0; i < sizeof sys_dirs / sizeof sys_dirs[0]; i++) {
        snprintf(out, n, "%s/%s", sys_dirs[i], name);
        if (access(out, X_OK) == 0)
            return true;
    }
    return false;
}

static int run_tool(const char *bin, char *const argv[], char *out, size_t out_n)
{
    int pfd[2];
    pid_t pid;
    int status = 0;
    size_t pos = 0;

    if (out && out_n)
        out[0] = '\0';
    if (pipe2(pfd, O_CLOEXEC) < 0)
        return -1;
    pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return -1;
    }
    if (pid == 0) {
        int devnull = open("/dev/null", O_WRONLY);
        close(pfd[0]);
        if (out)
            dup2(pfd[1], STDOUT_FILENO);
        else if (devnull >= 0)
            dup2(devnull, STDOUT_FILENO);
        if (devnull >= 0) {
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        close(pfd[1]);
        execv(bin, argv);
        _exit(127);
    }
    close(pfd[1]);
    if (out && out_n > 1) {
        ssize_t r;
        while (pos < out_n - 1 &&
               (r = read(pfd[0], out + pos, out_n - 1 - pos)) > 0)
            pos += (size_t)r;
        out[pos] = '\0';
    }
    close(pfd[0]);
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR)
            return -1;
    }
    return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : -1;
}

/* ---------- power supply & battery aggregation ---------- */

static bool is_device_scope(const char *ps_dir)
{
    char p[MAX_C_PATH], scope[32];
    snprintf(p, sizeof p, "%s/scope", ps_dir);
    return read_raw(p, scope, sizeof scope) == 0 && strcmp(scope, "Device") == 0;
}

static bool is_usb_ac_type(const char *type)
{
    return strcmp(type, "USB") == 0 || strcmp(type, "USB_PD") == 0 ||
           strcmp(type, "USB_C") == 0 || strcmp(type, "USB_PD_DRP") == 0;
}

/* 1 = AC/USB-PD online, 0 = present but offline, -1 = none found. */
static int ac_online_ex(char *src_out, size_t src_n)
{
    DIR *d = open_sysdir(SYS_PS_DIR);
    int mains_res = -1, usb_res = -1;
    char mains_name[32] = "Mains", usb_name[32] = "USB";
    struct dirent *e;

    if (src_out && src_n)
        snprintf(src_out, src_n, "None");
    if (!d)
        return -1;
    while ((e = readdir(d))) {
        char p[MAX_P_PATH], dir[MAX_C_PATH], type[32];
        long long on = 0;
        if (e->d_name[0] == '.')
            continue;
        snprintf(dir, sizeof dir, SYS_PS_DIR "/%s", e->d_name);
        path_join(p, sizeof p, dir, "/type");
        if (read_raw(p, type, sizeof type) < 0)
            continue;
        if (strcmp(type, "Mains") == 0) {
            path_join(p, sizeof p, dir, "/online");
            if (read_ll(p, &on) == 0 && on == 1) {
                mains_res = 1;
                copy_str(mains_name, sizeof mains_name, e->d_name);
                break;
            }
            if (mains_res < 0) {
                mains_res = 0;
                copy_str(mains_name, sizeof mains_name, e->d_name);
            }
        } else if (is_usb_ac_type(type) && !is_device_scope(dir)) {
            path_join(p, sizeof p, dir, "/online");
            if (read_ll(p, &on) == 0) {
                if (on == 1) {
                    usb_res = 1;
                    copy_str(usb_name, sizeof usb_name, type);
                } else if (usb_res < 0) {
                    usb_res = 0;
                    copy_str(usb_name, sizeof usb_name, type);
                }
            }
        }
    }
    closedir(d);
    if (mains_res >= 0) {
        if (src_out && src_n)
            copy_str(src_out, src_n, mains_name);
        return mains_res;
    }
    if (usb_res >= 0) {
        if (src_out && src_n)
            copy_str(src_out, src_n, usb_name);
        return usb_res;
    }
    return -1;
}

static bool any_system_battery_discharging(void)
{
    DIR *d = open_sysdir(SYS_PS_DIR);
    struct dirent *e;
    bool discharging = false;
    if (!d)
        return false;
    while ((e = readdir(d))) {
        char dir[MAX_C_PATH], p[MAX_P_PATH], type[32], st[32];
        if (e->d_name[0] == '.')
            continue;
        snprintf(dir, sizeof dir, SYS_PS_DIR "/%s", e->d_name);
        path_join(p, sizeof p, dir, "/type");
        if (read_raw(p, type, sizeof type) < 0 || strcmp(type, "Battery") != 0)
            continue;
        if (is_device_scope(dir))
            continue;
        path_join(p, sizeof p, dir, "/status");
        if (read_raw(p, st, sizeof st) == 0 && strcmp(st, "Discharging") == 0) {
            discharging = true;
            break;
        }
    }
    closedir(d);
    return discharging;
}

bool on_battery(void)
{
    int ac = ac_online_ex(NULL, 0);
    if (ac >= 0)
        return ac == 0;
    return any_system_battery_discharging();
}

static long long llabs_val(long long v) { return v < 0 ? -v : v; }

static void read_batteries(SysInfo *si)
{
    DIR *d = open_sysdir(SYS_PS_DIR);
    struct dirent *e;
    long long total_energy_now = 0, total_energy_full = 0, total_power_uw = 0;
    long long cap_sum = 0;
    int cap_cnt = 0;
    bool any_discharging = false, any_charging = false, any_full = false;
    char first_status[32] = "";

    if (!d)
        return;

    while ((e = readdir(d))) {
        char dir[MAX_C_PATH], p[MAX_P_PATH], type[32], st[32];
        long long cap = -1, power_uw = 0, energy_now = -1, energy_full = -1;
        long long uv = 0;

        if (e->d_name[0] == '.')
            continue;
        snprintf(dir, sizeof dir, SYS_PS_DIR "/%s", e->d_name);
        path_join(p, sizeof p, dir, "/type");
        if (read_raw(p, type, sizeof type) < 0 || strcmp(type, "Battery") != 0)
            continue;
        if (is_device_scope(dir))
            continue;

        si->bat_count++;
        si->has_battery = true;

        path_join(p, sizeof p, dir, "/status");
        if (read_raw(p, st, sizeof st) < 0)
            snprintf(st, sizeof st, "Unknown");
        if (!first_status[0])
            copy_str(first_status, sizeof first_status, st);
        if (strcmp(st, "Discharging") == 0) any_discharging = true;
        else if (strcmp(st, "Charging") == 0) any_charging = true;
        else if (strcmp(st, "Full") == 0) any_full = true;

        path_join(p, sizeof p, dir, "/voltage_now");
        if (read_ll(p, &uv) < 0 || uv <= 0) {
            path_join(p, sizeof p, dir, "/voltage_min_design");
            read_ll(p, &uv);
        }

        path_join(p, sizeof p, dir, "/power_now");
        if (read_ll(p, &power_uw) == 0) {
            power_uw = llabs_val(power_uw);
        } else {
            long long ua = 0;
            path_join(p, sizeof p, dir, "/current_now");
            if (read_ll(p, &ua) == 0 && uv > 0)
                power_uw = llabs_val(ua) * uv / 1000000LL;
            else
                power_uw = 0;
        }
        total_power_uw += power_uw;

        path_join(p, sizeof p, dir, "/energy_now");
        if (read_ll(p, &energy_now) < 0) {
            long long ch_now = -1;
            path_join(p, sizeof p, dir, "/charge_now");
            if (read_ll(p, &ch_now) == 0 && ch_now >= 0 && uv > 0)
                energy_now = ch_now * uv / 1000000LL;
        }
        path_join(p, sizeof p, dir, "/energy_full");
        if (read_ll(p, &energy_full) < 0) {
            long long ch_full = -1;
            path_join(p, sizeof p, dir, "/charge_full");
            if (read_ll(p, &ch_full) == 0 && ch_full > 0 && uv > 0)
                energy_full = ch_full * uv / 1000000LL;
        }
        if (energy_now >= 0 && energy_full > 0) {
            total_energy_now += energy_now;
            total_energy_full += energy_full;
        } else if (energy_now >= 0) {
            total_energy_now += energy_now;
        }

        path_join(p, sizeof p, dir, "/capacity");
        if (read_ll(p, &cap) == 0 && cap >= 0) {
            cap_sum += cap;
            cap_cnt++;
        }
    }
    closedir(d);

    if (!si->has_battery)
        return;
    if (any_discharging)
        snprintf(si->bat_status, sizeof si->bat_status, "Discharging");
    else if (any_charging)
        snprintf(si->bat_status, sizeof si->bat_status, "Charging");
    else if (any_full)
        snprintf(si->bat_status, sizeof si->bat_status, "Full");
    else
        snprintf(si->bat_status, sizeof si->bat_status, "%s",
                 first_status[0] ? first_status : "Unknown");

    if (total_energy_full > 0)
        si->capacity = (int)((total_energy_now * 100LL + total_energy_full / 2) / total_energy_full);
    else if (cap_cnt > 0)
        si->capacity = (int)(cap_sum / cap_cnt);
    if (si->capacity > 100) si->capacity = 100;

    si->watts = total_power_uw / 1e6;
    if (any_discharging && total_power_uw > 0 && total_energy_now > 0)
        si->hours_left = (double)total_energy_now / (double)total_power_uw;
}

/* ---------- CPU, GPU, ZRAM, platform discovery helpers ---------- */

static bool is_digits_name(const char *s)
{
    if (!*s)
        return false;
    for (const char *p = s; *p; p++)
        if (!isdigit((unsigned char)*p))
            return false;
    return true;
}

static bool has_zram_swap(double *zram_gib_out)
{
    FILE *f = fopen_sys(PROC_SWAPS, "r");
    char line[512];
    long long zram_kb = 0;
    bool found = false;

    if (f) {
        while (fgets(line, sizeof line, f)) {
            char dev[256];
            long long size_kb = 0;
            if (sscanf(line, "%255s %*s %lld", dev, &size_kb) == 2) {
                if (strstr(dev, "zram")) {
                    found = true;
                    zram_kb += size_kb;
                }
            }
        }
        fclose(f);
    }
    if (!found) {
        DIR *d = open_sysdir(SYS_BLOCK_DIR);
        struct dirent *e;
        if (d) {
            while ((e = readdir(d))) {
                if (strncmp(e->d_name, "zram", 4) == 0) {
                    char p[MAX_C_PATH];
                    long long dsz = 0;
                    snprintf(p, sizeof p, SYS_BLOCK_DIR "/%s/disksize", e->d_name);
                    if (read_ll(p, &dsz) == 0 && dsz > 0) {
                        found = true;
                        zram_kb += dsz / 1024;
                    }
                }
            }
            closedir(d);
        }
    }
    if (zram_gib_out)
        *zram_gib_out = zram_kb / 1048576.0;
    return found;
}

static bool has_disk_swap(void)
{
    FILE *f = fopen_sys(PROC_SWAPS, "r");
    char line[512];
    bool found = false;
    if (!f)
        return false;
    while (fgets(line, sizeof line, f)) {
        char dev[256], type[64];
        if (sscanf(line, "%255s %63s", dev, type) == 2) {
            if (strcmp(type, "partition") == 0 || strcmp(type, "file") == 0) {
                if (!strstr(dev, "zram")) {
                    found = true;
                    break;
                }
            }
        }
    }
    fclose(f);
    return found;
}

static void read_active_aspm(char *out, size_t n)
{
    char buf[128];
    snprintf(out, n, "n/a");
    if (read_raw(SYS_ASPM_POLICY, buf, sizeof buf) < 0)
        return;
    char *lb = strchr(buf, '[');
    char *rb = lb ? strchr(lb + 1, ']') : NULL;
    if (lb && rb && rb > lb + 1) {
        *rb = '\0';
        copy_str(out, n, lb + 1);
    } else {
        copy_str(out, n, buf);
    }
}

static void read_platform_profile(char *out, size_t n)
{
    snprintf(out, n, "n/a");
    if (read_raw(SYS_PPROF_ACPI, out, n) == 0)
        return;
    DIR *d = open_sysdir(SYS_PPROF_CLS);
    struct dirent *e;
    if (!d)
        return;
    while ((e = readdir(d))) {
        char p[MAX_C_PATH];
        if (e->d_name[0] == '.')
            continue;
        snprintf(p, sizeof p, SYS_PPROF_CLS "/%s/profile", e->d_name);
        if (read_raw(p, out, n) == 0)
            break;
    }
    closedir(d);
}

static void read_gpu_freqs(SysInfo *si)
{
    DIR *d = open_sysdir(SYS_DRM_DIR);
    struct dirent *e;
    si->gpu_freq_mhz = -1;
    si->gpu_max_mhz = -1;
    if (!d)
        return;
    while ((e = readdir(d))) {
        char p[MAX_C_PATH];
        long long cur = -1, mx = -1;
        if (strncmp(e->d_name, "card", 4) != 0 || strchr(e->d_name, '-'))
            continue;
        snprintf(p, sizeof p, SYS_DRM_DIR "/%s/gt_act_freq_mhz", e->d_name);
        if (read_ll(p, &cur) < 0) {
            snprintf(p, sizeof p, SYS_DRM_DIR "/%s/gt_cur_freq_mhz", e->d_name);
            read_ll(p, &cur);
        }
        snprintf(p, sizeof p, SYS_DRM_DIR "/%s/gt_max_freq_mhz", e->d_name);
        read_ll(p, &mx);
        if (cur >= 0 || mx >= 0) {
            si->gpu_freq_mhz = (int)cur;
            si->gpu_max_mhz = (int)mx;
            break;
        }
        snprintf(p, sizeof p, SYS_DRM_DIR "/%s/device/tile0/gt0/freq0/cur_freq", e->d_name);
        read_ll(p, &cur);
        snprintf(p, sizeof p, SYS_DRM_DIR "/%s/device/tile0/gt0/freq0/max_freq", e->d_name);
        read_ll(p, &mx);
        if (cur >= 0 || mx >= 0) {
            si->gpu_freq_mhz = (int)cur;
            si->gpu_max_mhz = (int)mx;
            break;
        }
    }
    closedir(d);
}

void sysinfo_read(SysInfo *si)
{
    char val[32];
    long long khz_sum = 0, total, avail, swt, swf;
    int freq_cnt = 0;
    DIR *d;
    struct dirent *e;

    memset(si, 0, sizeof *si);
    si->hours_left = -1;
    si->gpu_freq_mhz = -1;
    si->gpu_max_mhz = -1;
    snprintf(si->ac_source, sizeof si->ac_source, "None");
    snprintf(si->governor, sizeof si->governor, "?");
    snprintf(si->epp, sizeof si->epp, "n/a");
    snprintf(si->cpufreq_driver, sizeof si->cpufreq_driver, "n/a");
    snprintf(si->turbo, sizeof si->turbo, "unknown");
    snprintf(si->platform, sizeof si->platform, "n/a");
    snprintf(si->aspm_policy, sizeof si->aspm_policy, "n/a");

    int ac = ac_online_ex(si->ac_source, sizeof si->ac_source);
    read_batteries(si);
    si->on_battery = (ac >= 0) ? (ac == 0) : any_system_battery_discharging();

    /* Enumerate CPUs under <root>/sys/devices/system/cpu/cpu[0-9]+ */
    d = open_sysdir(SYS_CPU_DIR);
    if (d) {
        while ((e = readdir(d))) {
            char p[MAX_C_PATH];
            long long khz = 0;
            if (strncmp(e->d_name, "cpu", 3) != 0 || !is_digits_name(e->d_name + 3))
                continue;
            si->ncpu++;
            snprintf(p, sizeof p, SYS_CPU_DIR "/%s/cpufreq/scaling_cur_freq", e->d_name);
            if (read_ll(p, &khz) == 0) {
                khz_sum += khz;
                freq_cnt++;
            }
        }
        closedir(d);
    }
    si->avg_ghz = freq_cnt ? khz_sum / (double)freq_cnt / 1e6 : 0.0;

    /* Enumerate cpufreq policies for driver, governor, EPP & mixed flags */
    d = open_sysdir(SYS_CPUPOL_DIR);
    if (d) {
        bool have_gov = false, have_epp = false, have_drv = false;
        while ((e = readdir(d))) {
            char p[MAX_C_PATH], buf[64];
            if (strncmp(e->d_name, "policy", 6) != 0)
                continue;
            if (!have_drv) {
                snprintf(p, sizeof p, SYS_CPUPOL_DIR "/%s/scaling_driver", e->d_name);
                if (read_raw(p, buf, sizeof buf) == 0) {
                    copy_str(si->cpufreq_driver, sizeof si->cpufreq_driver, buf);
                    have_drv = true;
                }
            }
            snprintf(p, sizeof p, SYS_CPUPOL_DIR "/%s/scaling_governor", e->d_name);
            if (read_raw(p, buf, sizeof buf) == 0) {
                if (!have_gov) {
                    copy_str(si->governor, sizeof si->governor, buf);
                    have_gov = true;
                } else if (strcmp(si->governor, buf) != 0) {
                    si->mixed_gov = true;
                }
            }
            snprintf(p, sizeof p, SYS_CPUPOL_DIR "/%s/energy_performance_preference", e->d_name);
            if (read_raw(p, buf, sizeof buf) == 0) {
                if (!have_epp) {
                    copy_str(si->epp, sizeof si->epp, buf);
                    have_epp = true;
                } else if (strcmp(si->epp, buf) != 0) {
                    si->mixed_epp = true;
                }
            }
        }
        closedir(d);
    }
    if (strcmp(si->epp, "n/a") == 0) {
        char epb[32];
        if (read_raw(SYS_CPU_DIR "/cpu0/power/energy_perf_bias", epb, sizeof epb) == 0)
            snprintf(si->epp, sizeof si->epp, "epb:%s", epb);
    }

    if (read_raw(SYS_CPU_DIR "/intel_pstate/no_turbo", val, sizeof val) == 0) {
        snprintf(si->turbo, sizeof si->turbo, "%s", val[0] == '1' ? "off" : "on");
    } else if (read_raw(SYS_CPUPOL_DIR "/boost", val, sizeof val) == 0) {
        snprintf(si->turbo, sizeof si->turbo, "%s", val[0] == '1' ? "on" : "off");
    } else {
        d = open_sysdir(SYS_CPUPOL_DIR);
        if (d) {
            while ((e = readdir(d))) {
                char p[MAX_C_PATH];
                if (strncmp(e->d_name, "policy", 6) != 0)
                    continue;
                snprintf(p, sizeof p, SYS_CPUPOL_DIR "/%s/boost", e->d_name);
                if (read_raw(p, val, sizeof val) == 0) {
                    snprintf(si->turbo, sizeof si->turbo, "%s", val[0] == '1' ? "on" : "off");
                    break;
                }
            }
            closedir(d);
        }
    }

    read_platform_profile(si->platform, sizeof si->platform);
    read_active_aspm(si->aspm_policy, sizeof si->aspm_policy);
    read_gpu_freqs(si);

    total = mem_kb("MemTotal");
    avail = mem_kb("MemAvailable");
    swt = mem_kb("SwapTotal");
    swf = mem_kb("SwapFree");
    if (total > 0) {
        si->ram_total_gib = total / 1048576.0;
        si->ram_avail_gib = avail / 1048576.0;
        si->ram_used_gib = (total - avail) / 1048576.0;
    }
    if (swt > 0) {
        si->swap_total_gib = swt / 1048576.0;
        si->swap_used_gib = (swt - swf) / 1048576.0;
    }
    si->has_zram = has_zram_swap(&si->swap_zram_gib);

    state_load();
    si->active_knobs = nentries;
    si->active_preset = active_preset;
    si->brightness_pct = brightness_pct;
}

/* ---------- option implementations ---------- */

static void choose_cpu_governor(const char *pol_dir, char *out, size_t n)
{
    char p[MAX_C_PATH], drv[64] = "", avail[256] = "", epp_p[MAX_C_PATH];
    out[0] = '\0';

    snprintf(p, sizeof p, "%s/scaling_driver", pol_dir);
    read_raw(p, drv, sizeof drv);
    snprintf(p, sizeof p, "%s/scaling_available_governors", pol_dir);
    if (read_raw(p, avail, sizeof avail) < 0)
        return;

    snprintf(epp_p, sizeof epp_p, "%s/energy_performance_preference", pol_dir);
    bool active_epp_drv = (strcmp(drv, "intel_pstate") == 0 ||
                           strcmp(drv, "amd_pstate_epp") == 0 ||
                           strcmp(drv, "amd-pstate-epp") == 0) &&
                          path_exists(epp_p);

    if (active_epp_drv && has_token(avail, "powersave")) {
        snprintf(out, n, "powersave");
    } else if (has_token(avail, "schedutil")) {
        snprintf(out, n, "schedutil");
    } else if (has_token(avail, "ondemand")) {
        snprintf(out, n, "ondemand");
    } else if (has_token(avail, "conservative")) {
        snprintf(out, n, "conservative");
    }
}

static void enable_cpu_gov(int level)
{
    DIR *d = open_sysdir(SYS_CPUPOL_DIR);
    struct dirent *e;
    bool any = false;
    if (d) {
        while ((e = readdir(d))) {
            char pol[MAX_C_PATH], p[MAX_P_PATH], gov[32];
            if (strncmp(e->d_name, "policy", 6) != 0)
                continue;
            any = true;
            snprintf(pol, sizeof pol, SYS_CPUPOL_DIR "/%s", e->d_name);
            choose_cpu_governor(pol, gov, sizeof gov);
            if (!gov[0])
                continue;
            path_join(p, sizeof p, pol, "/scaling_governor");
            set_knob(OPT_CPU_GOV, level, p, gov);
        }
        closedir(d);
    }
    if (!any) {
        DIR *cd = open_sysdir(SYS_CPU_DIR);
        if (cd) {
            while ((e = readdir(cd))) {
                char pol[MAX_C_PATH], p[MAX_P_PATH], gov[32];
                if (strncmp(e->d_name, "cpu", 3) != 0 || !is_digits_name(e->d_name + 3))
                    continue;
                snprintf(pol, sizeof pol, SYS_CPU_DIR "/%s/cpufreq", e->d_name);
                choose_cpu_governor(pol, gov, sizeof gov);
                if (!gov[0])
                    continue;
                path_join(p, sizeof p, pol, "/scaling_governor");
                set_knob(OPT_CPU_GOV, level, p, gov);
            }
            closedir(cd);
        }
    }
}

static void enable_epp(int level)
{
    DIR *d = open_sysdir(SYS_CPUPOL_DIR);
    struct dirent *e;
    bool did_epp = false;
    const char *pref = (level >= OPT_LEVEL_MAX) ? "power" : "balance_power";
    const char *alt  = (level >= OPT_LEVEL_MAX) ? "balance_power" : "power";

    if (d) {
        while ((e = readdir(d))) {
            char p[MAX_C_PATH], ap[MAX_C_PATH], avail[256] = "";
            const char *chosen = pref;
            if (strncmp(e->d_name, "policy", 6) != 0)
                continue;
            snprintf(p, sizeof p, SYS_CPUPOL_DIR "/%s/energy_performance_preference", e->d_name);
            if (!path_writable(p))
                continue;
            snprintf(ap, sizeof ap, SYS_CPUPOL_DIR "/%s/energy_performance_available_preferences",
                     e->d_name);
            if (read_raw(ap, avail, sizeof avail) == 0 && avail[0]) {
                if (has_token(avail, pref))
                    chosen = pref;
                else if (has_token(avail, alt))
                    chosen = alt;
                else
                    continue;
            }
            if (set_knob(OPT_EPP, level, p, chosen))
                did_epp = true;
        }
        closedir(d);
    }
    if (!did_epp) {
        DIR *cd = open_sysdir(SYS_CPU_DIR);
        const char *epb_val = (level >= OPT_LEVEL_MAX) ? "15" : "8";
        if (cd) {
            while ((e = readdir(cd))) {
                char p[MAX_C_PATH];
                if (strncmp(e->d_name, "cpu", 3) != 0 || !is_digits_name(e->d_name + 3))
                    continue;
                snprintf(p, sizeof p, SYS_CPU_DIR "/%s/power/energy_perf_bias", e->d_name);
                set_knob(OPT_EPP, level, p, epb_val);
            }
            closedir(cd);
        }
    }
}

static void enable_turbo(int level)
{
    DIR *d;
    struct dirent *e;
    set_knob(OPT_TURBO, level, SYS_CPU_DIR "/intel_pstate/no_turbo", "1");
    set_knob(OPT_TURBO, level, SYS_CPUPOL_DIR "/boost", "0");
    d = open_sysdir(SYS_CPUPOL_DIR);
    if (d) {
        while ((e = readdir(d))) {
            char p[MAX_C_PATH];
            if (strncmp(e->d_name, "policy", 6) != 0)
                continue;
            snprintf(p, sizeof p, SYS_CPUPOL_DIR "/%s/boost", e->d_name);
            set_knob(OPT_TURBO, level, p, "0");
        }
        closedir(d);
    }
}

static void pick_platform_choice(const char *choices, int level, char *out, size_t n)
{
    static const char *const max_order[] = { "low-power", "cool", "quiet" };
    static const char *const bal_order[] = { "quiet", "cool", "low-power", "balanced" };
    static const char *const perf_order[] = { "performance", "balanced-performance" };
    const char *const *order;
    size_t cnt;
    if (level >= OPT_LEVEL_PERF) {
        order = perf_order;
        cnt = 2;
    } else if (level == OPT_LEVEL_MAX) {
        order = max_order;
        cnt = 3;
    } else {
        order = bal_order;
        cnt = 4;
    }
    out[0] = '\0';
    for (size_t i = 0; i < cnt; i++) {
        if (has_token(choices, order[i])) {
            snprintf(out, n, "%s", order[i]);
            return;
        }
    }
}

static void enable_platform(int level)
{
    char choices[512], val[64];
    if (path_writable(SYS_PPROF_ACPI) &&
        read_raw(SYS_PPROF_CHOICES, choices, sizeof choices) == 0) {
        pick_platform_choice(choices, level, val, sizeof val);
        if (val[0]) {
            set_knob(OPT_PLATFORM, level, SYS_PPROF_ACPI, val);
            return;
        }
    }
    DIR *d = open_sysdir(SYS_PPROF_CLS);
    struct dirent *e;
    if (!d)
        return;
    while ((e = readdir(d))) {
        char pc[MAX_C_PATH], pp[MAX_C_PATH];
        if (e->d_name[0] == '.')
            continue;
        snprintf(pc, sizeof pc, SYS_PPROF_CLS "/%s/choices", e->d_name);
        snprintf(pp, sizeof pp, SYS_PPROF_CLS "/%s/profile", e->d_name);
        if (read_raw(pc, choices, sizeof choices) == 0) {
            pick_platform_choice(choices, level, val, sizeof val);
            if (val[0])
                set_knob(OPT_PLATFORM, level, pp, val);
        }
    }
    closedir(d);
}

static void enable_xe_gpu(const char *card_dir, int level)
{
    char tdir[MAX_P_PATH];
    DIR *td;
    struct dirent *te;
    path_join(tdir, sizeof tdir, card_dir, "/device");
    td = open_sysdir(tdir);
    if (!td)
        return;
    while ((te = readdir(td))) {
        char gdir[MAX_P_PATH + 260];
        DIR *gd;
        struct dirent *ge;
        if (strncmp(te->d_name, "tile", 4) != 0)
            continue;
        snprintf(gdir, sizeof gdir, "%s/%s", tdir, te->d_name);
        gd = open_sysdir(gdir);
        if (!gd)
            continue;
        while ((ge = readdir(gd))) {
            char fdir[MAX_P_PATH + 540], p[MAX_P_PATH + 580], val[32];
            long long rpn = -1, rp0 = -1, tgt = -1;
            if (strncmp(ge->d_name, "gt", 2) != 0)
                continue;
            snprintf(fdir, sizeof fdir, "%s/%s/freq0", gdir, ge->d_name);
            path_join(p, sizeof p, fdir, "/rpn_freq");
            if (read_ll(p, &rpn) < 0) {
                path_join(p, sizeof p, fdir, "/min_freq");
                read_ll(p, &rpn);
            }
            path_join(p, sizeof p, fdir, "/rp0_freq");
            read_ll(p, &rp0);
            if (rpn > 0 && rp0 >= rpn) {
                tgt = (level >= OPT_LEVEL_MAX)
                      ? (rpn + (rp0 - rpn) / 4)
                      : (rpn + (rp0 - rpn) / 2);
                snprintf(val, sizeof val, "%lld", tgt);
                path_join(p, sizeof p, fdir, "/max_freq");
                set_knob(OPT_GPU_PM, level, p, val);
            }
        }
        closedir(gd);
    }
    closedir(td);
}

static void enable_gpu_pm(int level)
{
    DIR *d = open_sysdir(SYS_DRM_DIR);
    struct dirent *e;
    if (!d)
        return;
    while ((e = readdir(d))) {
        char cdir[MAX_C_PATH], p[MAX_P_PATH], val[32];
        long long rp1 = -1, rpn = -1, rp0 = -1;
        if (strncmp(e->d_name, "card", 4) != 0 || strchr(e->d_name, '-'))
            continue;
        snprintf(cdir, sizeof cdir, SYS_DRM_DIR "/%s", e->d_name);

        path_join(p, sizeof p, cdir, "/device/power/control");
        set_knob(OPT_GPU_PM, level, p, "auto");

        /* Intel i915 */
        path_join(p, sizeof p, cdir, "/gt_RP1_freq_mhz");
        if (read_ll(p, &rp1) == 0 && rp1 > 0) {
            path_join(p, sizeof p, cdir, "/gt_RPn_freq_mhz");
            read_ll(p, &rpn);
            path_join(p, sizeof p, cdir, "/gt_RP0_freq_mhz");
            read_ll(p, &rp0);
            if (rpn > 0 && rp1 < rpn)
                rp1 = rpn;

            snprintf(val, sizeof val, "%lld", rp1);
            path_join(p, sizeof p, cdir, "/gt_boost_freq_mhz");
            set_knob(OPT_GPU_PM, level, p, val);

            long long max_tgt = rp1;
            if (level < OPT_LEVEL_MAX && rp0 > rp1)
                max_tgt = (rp1 + rp0) / 2;
            snprintf(val, sizeof val, "%lld", max_tgt);
            path_join(p, sizeof p, cdir, "/gt_max_freq_mhz");
            set_knob(OPT_GPU_PM, level, p, val);
            continue;
        }

        /* Intel xe */
        path_join(p, sizeof p, cdir, "/device/tile0/gt0/freq0/max_freq");
        if (path_exists(p)) {
            enable_xe_gpu(cdir, level);
            continue;
        }

        /* AMD amdgpu */
        path_join(p, sizeof p, cdir, "/device/power_dpm_force_performance_level");
        if (path_exists(p))
            set_knob(OPT_GPU_PM, level, p, (level >= OPT_LEVEL_MAX) ? "low" : "auto");
        path_join(p, sizeof p, cdir, "/device/power_dpm_state");
        if (path_exists(p))
            set_knob(OPT_GPU_PM, level, p, "battery");
    }
    closedir(d);
}

static void enable_pcie_aspm(int level)
{
    char policies[256];
    const char *tgt = NULL;
    if (read_raw(SYS_ASPM_POLICY, policies, sizeof policies) < 0)
        return;
    if (level >= OPT_LEVEL_MAX && has_token(policies, "powersupersave"))
        tgt = "powersupersave";
    else if (has_token(policies, "powersave"))
        tgt = "powersave";
    if (!tgt)
        return;
    if (!set_knob_ex(OPT_PCIE_ASPM, level, SYS_ASPM_POLICY, tgt, true)) {
        if (!dry_run && (errno == EPERM || errno == EROFS))
            set_error("PCIe ASPM locked by firmware/kernel", SYS_ASPM_POLICY);
    }
}

static bool pci_owned_elsewhere(const char *dev_dir)
{
    char p[MAX_P_PATH], cls[32];
    path_join(p, sizeof p, dev_dir, "/class");
    if (read_raw(p, cls, sizeof cls) < 0)
        return false;
    /* Display (0x03*), Audio (0x0401/0x0403), Ethernet (0x0200*) owned by dedicated opts */
    if (strncmp(cls, "0x03", 4) == 0 ||
        strncmp(cls, "0x0401", 6) == 0 ||
        strncmp(cls, "0x0403", 6) == 0 ||
        strncmp(cls, "0x0200", 6) == 0)
        return true;
    return false;
}

static void enable_pci_pm(int level)
{
    DIR *d;
    struct dirent *e;
    const char *val = (level >= OPT_LEVEL_PERF) ? "on" : "auto";

    d = open_sysdir(SYS_PCI_DIR);
    if (d) {
        while ((e = readdir(d))) {
            char dir[MAX_C_PATH], p[MAX_P_PATH];
            if (e->d_name[0] == '.')
                continue;
            snprintf(dir, sizeof dir, SYS_PCI_DIR "/%s", e->d_name);
            if (pci_owned_elsewhere(dir))
                continue;
            path_join(p, sizeof p, dir, "/power/control");
            set_knob(OPT_PCI_PM, level, p, val);
        }
        closedir(d);
    }

    d = open_sysdir(SYS_NVME_DIR);
    if (d) {
        while ((e = readdir(d))) {
            char p[MAX_C_PATH];
            if (e->d_name[0] == '.')
                continue;
            snprintf(p, sizeof p, SYS_NVME_DIR "/%s/device/power/control", e->d_name);
            set_knob(OPT_PCI_PM, level, p, val);
        }
        closedir(d);
    }

    d = open_sysdir(SYS_I2C_DIR);
    if (d) {
        while ((e = readdir(d))) {
            char p[MAX_C_PATH];
            if (e->d_name[0] == '.')
                continue;
            snprintf(p, sizeof p, SYS_I2C_DIR "/%s/power/control", e->d_name);
            set_knob(OPT_PCI_PM, level, p, val);
        }
        closedir(d);
    }
}

static void enable_sata_alpm(int level)
{
    DIR *d = open_sysdir(SYS_SCSI_DIR);
    struct dirent *e;
    const char *primary = (level >= OPT_LEVEL_MAX) ? "min_power_with_partial" : "med_power_with_dipm";
    const char *fallback = (level >= OPT_LEVEL_MAX) ? "min_power" : "medium_power";
    if (!d)
        return;
    while ((e = readdir(d))) {
        char p[MAX_C_PATH];
        if (e->d_name[0] == '.')
            continue;
        snprintf(p, sizeof p, SYS_SCSI_DIR "/%s/link_power_management_policy", e->d_name);
        if (!path_writable(p))
            continue;
        if (!set_knob_ex(OPT_SATA_ALPM, level, p, primary, false)) {
            if (!dry_run && errno == EINVAL) {
                last_error[0] = '\0';
                opt_partial[OPT_SATA_ALPM] = false;
                set_knob(OPT_SATA_ALPM, level, p, fallback);
            }
        }
    }
    closedir(d);
}

static void enable_brightness(int level)
{
    DIR *d = open_sysdir(SYS_BL_DIR);
    struct dirent *e;
    bool has_raw = false;
    if (!d)
        return;

    while ((e = readdir(d))) {
        char p[MAX_C_PATH], tp[32];
        long long mx = 0;
        if (e->d_name[0] == '.')
            continue;
        snprintf(p, sizeof p, SYS_BL_DIR "/%s/type", e->d_name);
        if (read_raw(p, tp, sizeof tp) == 0 && strcmp(tp, "raw") == 0) {
            snprintf(p, sizeof p, SYS_BL_DIR "/%s/max_brightness", e->d_name);
            if (read_ll(p, &mx) == 0 && mx > 0) {
                has_raw = true;
                break;
            }
        }
    }
    rewinddir(d);

    while ((e = readdir(d))) {
        char p[MAX_C_PATH], tp[32], val[32];
        long long mx = 0, cur = 0, tgt;
        if (e->d_name[0] == '.')
            continue;
        if (has_raw) {
            snprintf(p, sizeof p, SYS_BL_DIR "/%s/type", e->d_name);
            if (read_raw(p, tp, sizeof tp) < 0 || strcmp(tp, "raw") != 0)
                continue;
        }
        snprintf(p, sizeof p, SYS_BL_DIR "/%s/max_brightness", e->d_name);
        if (read_ll(p, &mx) < 0 || mx <= 0)
            continue;
        tgt = mx * brightness_pct / 100;
        if (tgt < 1)
            tgt = 1;
        if (tgt > mx)
            tgt = mx;
        snprintf(p, sizeof p, SYS_BL_DIR "/%s/brightness", e->d_name);
        if (dim_only && read_ll(p, &cur) == 0 && cur <= tgt) {
            Entry *existing = find_entry(p);
            if (existing)
                existing->touched = true;
            continue;
        }
        snprintf(val, sizeof val, "%lld", tgt);
        set_knob(OPT_BRIGHTNESS, level, p, val);
    }
    closedir(d);
}

static void enable_vm_mem(int level)
{
    bool zram = has_zram_swap(NULL);
    bool disk_swap = has_disk_swap();

    if (zram && !disk_swap) {
        set_knob(OPT_VM_MEM, level, PROC_SYS_VM "/swappiness",
                 (level >= OPT_LEVEL_MAX) ? "150" : "120");
        set_knob(OPT_VM_MEM, level, PROC_SYS_VM "/page-cluster", "0");
    } else {
        set_knob(OPT_VM_MEM, level, PROC_SYS_VM "/swappiness", "10");
        set_knob(OPT_VM_MEM, level, PROC_SYS_VM "/vfs_cache_pressure", "50");
        if (zram)
            set_knob(OPT_VM_MEM, level, PROC_SYS_VM "/page-cluster", "0");
    }

    if (level >= OPT_LEVEL_MAX) {
        char thp[128];
        Entry *ex = find_entry(SYS_THP_ENABLED);
        if (ex) {
            ex->level = level;
            ex->touched = true;
        }
        if (read_raw(SYS_THP_ENABLED, thp, sizeof thp) == 0 &&
            strstr(thp, "[always]"))
            set_knob(OPT_VM_MEM, level, SYS_THP_ENABLED, "madvise");
    }
}

static void enable_writeback(int level)
{
    set_knob(OPT_WRITEBACK, level, PROC_SYS_VM "/dirty_writeback_centisecs",
             (level >= OPT_LEVEL_MAX) ? "6000" : "1500");
    set_knob(OPT_WRITEBACK, level, PROC_SYS_VM "/dirty_expire_centisecs",
             (level >= OPT_LEVEL_MAX) ? "6000" : "3000");
    set_knob(OPT_WRITEBACK, level, PROC_SYS_VM "/laptop_mode", "5");
}

static void enable_audio(int level)
{
    DIR *d;
    struct dirent *e;
    set_knob(OPT_AUDIO, level, "/sys/module/snd_hda_intel/parameters/power_save", "1");
    set_knob(OPT_AUDIO, level, "/sys/module/snd_hda_intel/parameters/power_save_controller", "Y");
    set_knob(OPT_AUDIO, level, "/sys/module/snd_ac97_codec/parameters/power_save", "1");

    d = open_sysdir(SYS_PCI_DIR);
    if (d) {
        while ((e = readdir(d))) {
            char p[MAX_C_PATH], cls[32];
            if (e->d_name[0] == '.')
                continue;
            snprintf(p, sizeof p, SYS_PCI_DIR "/%s/class", e->d_name);
            if (read_raw(p, cls, sizeof cls) == 0 &&
                (strncmp(cls, "0x0401", 6) == 0 || strncmp(cls, "0x0403", 6) == 0)) {
                snprintf(p, sizeof p, SYS_PCI_DIR "/%s/power/control", e->d_name);
                set_knob(OPT_AUDIO, level, p, "auto");
            }
        }
        closedir(d);
    }
}

typedef struct {
    char name[128];
    char dev_cls[16];
    bool has_blocked_if;
} UsbDevInfo;

static bool usb_direct_if_blocked(const char *dev_name)
{
    char dir[MAX_C_PATH];
    DIR *d;
    struct dirent *e;
    size_t len = strlen(dev_name);
    bool blocked = false;

    snprintf(dir, sizeof dir, SYS_USB_DIR "/%s", dev_name);
    d = open_sysdir(dir);
    if (!d)
        return false;
    while (!blocked && (e = readdir(d))) {
        char p[MAX_C_PATH + 300], cls[16];
        if (strncmp(e->d_name, dev_name, len) != 0 || e->d_name[len] != ':')
            continue;
        snprintf(p, sizeof p, "%s/%s/bInterfaceClass", dir, e->d_name);
        if (read_raw(p, cls, sizeof cls) == 0 &&
            (strcmp(cls, "03") == 0 || strcmp(cls, "01") == 0))
            blocked = true;
    }
    closedir(d);
    return blocked;
}

static bool usb_is_descendant(const char *hub, const char *child)
{
    size_t hl = strlen(hub);
    return strncmp(child, hub, hl) == 0 &&
           (child[hl] == '.' || child[hl] == '-');
}

static void enable_usb(int level)
{
    DIR *d = open_sysdir(SYS_USB_DIR);
    struct dirent *e;
    UsbDevInfo *devs = NULL;
    int ndevs = 0, cap = 0;

    if (!d)
        return;
    while ((e = readdir(d))) {
        char p[MAX_C_PATH];
        if (e->d_name[0] == '.' || strncmp(e->d_name, "usb", 3) == 0 ||
            strchr(e->d_name, ':'))
            continue;
        if (ndevs >= cap) {
            int ncap = cap ? cap * 2 : 32;
            UsbDevInfo *tmp = realloc(devs, (size_t)ncap * sizeof devs[0]);
            if (!tmp)
                break;
            devs = tmp;
            cap = ncap;
        }
        UsbDevInfo *u = &devs[ndevs];
        copy_str(u->name, sizeof u->name, e->d_name);
        u->dev_cls[0] = '\0';
        snprintf(p, sizeof p, SYS_USB_DIR "/%s/bDeviceClass", e->d_name);
        read_raw(p, u->dev_cls, sizeof u->dev_cls);
        u->has_blocked_if = (strcmp(u->dev_cls, "03") == 0) ||
                            (strcmp(u->dev_cls, "01") == 0) ||
                            usb_direct_if_blocked(e->d_name);
        ndevs++;
    }
    closedir(d);

    for (int i = 0; i < ndevs; i++) {
        char p[MAX_C_PATH];
        /* Keeping a device awake is always safe, so perf levels skip nothing */
        bool skip = (level < OPT_LEVEL_PERF) && devs[i].has_blocked_if;
        if (!skip && level < OPT_LEVEL_PERF && strcmp(devs[i].dev_cls, "09") == 0) {
            for (int j = 0; j < ndevs; j++) {
                if (i != j && devs[j].has_blocked_if &&
                    usb_is_descendant(devs[i].name, devs[j].name)) {
                    skip = true;
                    break;
                }
            }
        }
        if (skip)
            continue;
        snprintf(p, sizeof p, SYS_USB_DIR "/%s/power/control", devs[i].name);
        set_knob(OPT_USB, level, p, (level >= OPT_LEVEL_PERF) ? "on" : "auto");
    }
    free(devs);
}

static bool wifi_iw_get(const char *iw_bin, const char *iface, char *out, size_t n)
{
    char buf[128];
    char *const argv[] = { (char *)iw_bin, "dev", (char *)iface, "get", "power_save", NULL };
    snprintf(out, n, "off");
    if (run_tool(iw_bin, argv, buf, sizeof buf) != 0)
        return false;
    if (strstr(buf, ": on"))
        snprintf(out, n, "on");
    return true;
}

static int wifi_iw_set(const char *iw_bin, const char *iface, const char *mode)
{
    char *const argv[] = { (char *)iw_bin, "dev", (char *)iface, "set", "power_save",
                           (char *)mode, NULL };
    return run_tool(iw_bin, argv, NULL, 0);
}

static bool nm_get_active_wifi_uuid(const char *nmcli_bin, const char *iface,
                                    char *uuid, size_t n)
{
    char buf[256];
    char *const argv[] = { (char *)nmcli_bin, "-g", "GENERAL.CONNECTION",
                           "-t", "device", "show", (char *)iface, NULL };
    char conn[128];
    if (run_tool(nmcli_bin, argv, buf, sizeof buf) != 0)
        return false;
    buf[strcspn(buf, "\r\n")] = '\0';
    if (!buf[0] || strcmp(buf, "--") == 0)
        return false;
    copy_str(conn, sizeof conn, buf);
    char *const argv2[] = { (char *)nmcli_bin, "-g", "connection.uuid",
                            "-t", "connection", "show", conn, NULL };
    if (run_tool(nmcli_bin, argv2, buf, sizeof buf) != 0)
        return false;
    buf[strcspn(buf, "\r\n")] = '\0';
    if (!buf[0])
        return false;
    copy_str(uuid, n, buf);
    return true;
}

static void enable_wifi(int level)
{
    DIR *d = open_sysdir(SYS_NET_DIR);
    struct dirent *e;
    char iw_bin[MAX_R_PATH] = "", nm_bin[MAX_R_PATH] = "";
    bool have_iw = find_tool("iw", iw_bin, sizeof iw_bin);
    bool have_nm = !have_iw && find_tool("nmcli", nm_bin, sizeof nm_bin);
    bool perf = (level >= OPT_LEVEL_PERF);
    const char *iw_mode = perf ? "off" : "on";
    const char *nm_mode = perf ? "2" : "3";   /* NM: 2 = disable, 3 = enable */

    set_knob(OPT_WIFI, level, "/sys/module/iwlwifi/parameters/power_save", perf ? "0" : "1");
    set_knob(OPT_WIFI, level, "/sys/module/iwlmvm/parameters/power_scheme", perf ? "1" : "3");

    if (!d)
        return;
    while ((e = readdir(d))) {
        char p[MAX_C_PATH], key[MAX_C_PATH], orig[64];
        if (e->d_name[0] == '.')
            continue;
        snprintf(p, sizeof p, SYS_NET_DIR "/%s/wireless", e->d_name);
        if (!path_exists(p))
            continue;

        if (have_iw) {
            snprintf(key, sizeof key, WIFI_PREFIX "%s", e->d_name);
            if (!wifi_iw_get(iw_bin, e->d_name, orig, sizeof orig))
                snprintf(orig, sizeof orig, "off");
            if (dry_run) {
                Entry *ex = find_entry(key);
                if (ex) ex->touched = true;
                record_dry_run(OPT_WIFI, key, orig, iw_mode, true);
                continue;
            }
            if (wifi_iw_set(iw_bin, e->d_name, iw_mode) == 0) {
                add_entry(OPT_WIFI, level, key, orig);
                if (verbose)
                    printf("  %-66s = %s\n", key, iw_mode);
            } else {
                opt_partial[OPT_WIFI] = true;
                set_error("Wi-Fi power save failed", e->d_name);
            }
        } else if (have_nm) {
            char uuid[128], ps[32];
            if (!nm_get_active_wifi_uuid(nm_bin, e->d_name, uuid, sizeof uuid))
                continue;
            char *const gargv[] = { nm_bin, "-g", "802-11-wireless.powersave",
                                    "-t", "connection", "show", uuid, NULL };
            if (run_tool(nm_bin, gargv, ps, sizeof ps) != 0)
                snprintf(ps, sizeof ps, "0");
            ps[strcspn(ps, "\r\n")] = '\0';
            if (!ps[0])
                snprintf(ps, sizeof ps, "0");
            snprintf(key, sizeof key, NM_PREFIX "%s", uuid);
            if (dry_run) {
                Entry *ex = find_entry(key);
                if (ex) ex->touched = true;
                record_dry_run(OPT_WIFI, key, ps, nm_mode, true);
                continue;
            }
            char *const sargv[] = { nm_bin, "connection", "modify", uuid,
                                    "802-11-wireless.powersave", (char *)nm_mode, NULL };
            if (run_tool(nm_bin, sargv, NULL, 0) == 0)
                add_entry(OPT_WIFI, level, key, ps);
            else {
                opt_partial[OPT_WIFI] = true;
                set_error("nmcli Wi-Fi powersave failed", e->d_name);
            }
        } else {
            opt_partial[OPT_WIFI] = true;
            set_error("Wi-Fi power save failed (neither 'iw' nor 'nmcli' found)", e->d_name);
        }
    }
    closedir(d);
}

static bool ethtool_get_wol(const char *et_bin, const char *iface, char *out, size_t n)
{
    char buf[2048];
    char *const argv[] = { (char *)et_bin, (char *)iface, NULL };
    char *p;
    if (run_tool(et_bin, argv, buf, sizeof buf) != 0)
        return false;
    p = strstr(buf, "Wake-on:");
    if (!p)
        return false;
    p += 8;
    while (*p == ' ' || *p == '\t')
        p++;
    size_t i = 0;
    while (*p && !isspace((unsigned char)*p) && i < n - 1)
        out[i++] = *p++;
    out[i] = '\0';
    return i > 0;
}

static bool ethtool_eee_is_disabled(const char *et_bin, const char *iface)
{
    char buf[1024];
    char *const argv[] = { (char *)et_bin, "--show-eee", (char *)iface, NULL };
    if (run_tool(et_bin, argv, buf, sizeof buf) != 0)
        return false;
    return strstr(buf, "EEE status:") && strstr(buf, "disabled");
}

static void enable_eth_pm(int level)
{
    DIR *d = open_sysdir(SYS_NET_DIR);
    struct dirent *e;
    char et_bin[MAX_R_PATH] = "";
    bool have_et = find_tool("ethtool", et_bin, sizeof et_bin);

    if (!d)
        return;
    while ((e = readdir(d))) {
        char wp[MAX_C_PATH], devp[MAX_C_PATH], p[MAX_P_PATH];
        if (e->d_name[0] == '.' || strcmp(e->d_name, "lo") == 0)
            continue;
        snprintf(wp, sizeof wp, SYS_NET_DIR "/%s/wireless", e->d_name);
        snprintf(devp, sizeof devp, SYS_NET_DIR "/%s/device", e->d_name);
        if (path_exists(wp) || !path_exists(devp))
            continue;

        path_join(p, sizeof p, devp, "/power/wakeup");
        set_knob(OPT_ETH_PM, level, p, "disabled");
        path_join(p, sizeof p, devp, "/power/control");
        set_knob(OPT_ETH_PM, level, p, "auto");

        if (have_et) {
            char wol[32], key[MAX_C_PATH];
            Entry *ex;

            snprintf(key, sizeof key, ETH_WOL_PREFIX "%s", e->d_name);
            ex = find_entry(key);
            if (ex) {
                ex->level = level;
                ex->touched = true;
            }
            if (ethtool_get_wol(et_bin, e->d_name, wol, sizeof wol) &&
                strcmp(wol, "d") != 0) {
                if (dry_run) {
                    record_dry_run(OPT_ETH_PM, key, wol, "d", true);
                } else {
                    char *const sargv[] = { et_bin, "-s", e->d_name, "wol", "d", NULL };
                    if (run_tool(et_bin, sargv, NULL, 0) == 0) {
                        add_entry(OPT_ETH_PM, level, key, wol);
                        if (verbose)
                            printf("  %-66s = d\n", key);
                    }
                }
            }

            snprintf(key, sizeof key, ETH_EEE_PREFIX "%s", e->d_name);
            ex = find_entry(key);
            if (ex) {
                ex->level = level;
                ex->touched = true;
            }
            if (ethtool_eee_is_disabled(et_bin, e->d_name)) {
                if (dry_run) {
                    record_dry_run(OPT_ETH_PM, key, "off", "on", true);
                } else {
                    char *const sargv[] = { et_bin, "--set-eee", e->d_name, "eee", "on", NULL };
                    if (run_tool(et_bin, sargv, NULL, 0) == 0) {
                        add_entry(OPT_ETH_PM, level, key, "off");
                        if (verbose)
                            printf("  %-66s = on\n", key);
                    }
                }
            }
        }
    }
    closedir(d);
}

/* ---------- performance-level implementations (OPT_LEVEL_PERF / ULTRA) ---------- */

static void perf_cpu_gov(int level)
{
    DIR *d = open_sysdir(SYS_CPUPOL_DIR);
    struct dirent *e;
    if (!d)
        return;
    while ((e = readdir(d))) {
        char p[MAX_C_PATH], avail[256] = "";
        if (strncmp(e->d_name, "policy", 6) != 0)
            continue;
        snprintf(p, sizeof p, SYS_CPUPOL_DIR "/%s/scaling_available_governors", e->d_name);
        if (read_raw(p, avail, sizeof avail) < 0 || !has_token(avail, "performance"))
            continue;
        snprintf(p, sizeof p, SYS_CPUPOL_DIR "/%s/scaling_governor", e->d_name);
        set_knob(OPT_CPU_GOV, level, p, "performance");
    }
    closedir(d);
}

static void perf_epp(int level)
{
    DIR *d = open_sysdir(SYS_CPUPOL_DIR);
    struct dirent *e;
    bool did_epp = false;

    if (d) {
        while ((e = readdir(d))) {
            char p[MAX_C_PATH], ap[MAX_C_PATH], avail[256] = "";
            const char *chosen = "performance";
            if (strncmp(e->d_name, "policy", 6) != 0)
                continue;
            snprintf(p, sizeof p, SYS_CPUPOL_DIR "/%s/energy_performance_preference", e->d_name);
            if (!path_writable(p))
                continue;
            snprintf(ap, sizeof ap, SYS_CPUPOL_DIR "/%s/energy_performance_available_preferences",
                     e->d_name);
            if (read_raw(ap, avail, sizeof avail) == 0 && avail[0]) {
                if (has_token(avail, "performance"))
                    chosen = "performance";
                else if (has_token(avail, "balance_performance"))
                    chosen = "balance_performance";
                else
                    continue;
            }
            if (set_knob(OPT_EPP, level, p, chosen))
                did_epp = true;
        }
        closedir(d);
    }
    if (!did_epp) {
        DIR *cd = open_sysdir(SYS_CPU_DIR);
        if (cd) {
            while ((e = readdir(cd))) {
                char p[MAX_C_PATH];
                if (strncmp(e->d_name, "cpu", 3) != 0 || !is_digits_name(e->d_name + 3))
                    continue;
                snprintf(p, sizeof p, SYS_CPU_DIR "/%s/power/energy_perf_bias", e->d_name);
                set_knob(OPT_EPP, level, p, "0");
            }
            closedir(cd);
        }
    }
}

static void perf_turbo(int level)
{
    DIR *d;
    struct dirent *e;
    set_knob(OPT_TURBO, level, SYS_PSTATE_DIR "/no_turbo", "0");
    set_knob(OPT_TURBO, level, SYS_CPUPOL_DIR "/boost", "1");
    d = open_sysdir(SYS_CPUPOL_DIR);
    if (d) {
        while ((e = readdir(d))) {
            char p[MAX_C_PATH];
            if (strncmp(e->d_name, "policy", 6) != 0)
                continue;
            snprintf(p, sizeof p, SYS_CPUPOL_DIR "/%s/boost", e->d_name);
            set_knob(OPT_TURBO, level, p, "1");
        }
        closedir(d);
    }
}

static void perf_xe_gpu(const char *card_dir, int level)
{
    char tdir[MAX_P_PATH];
    DIR *td;
    struct dirent *te;
    path_join(tdir, sizeof tdir, card_dir, "/device");
    td = open_sysdir(tdir);
    if (!td)
        return;
    while ((te = readdir(td))) {
        char gdir[MAX_P_PATH + 260];
        DIR *gd;
        struct dirent *ge;
        if (strncmp(te->d_name, "tile", 4) != 0)
            continue;
        snprintf(gdir, sizeof gdir, "%s/%s", tdir, te->d_name);
        gd = open_sysdir(gdir);
        if (!gd)
            continue;
        while ((ge = readdir(gd))) {
            char fdir[MAX_P_PATH + 540], p[MAX_P_PATH + 580], val[32];
            long long rp0 = -1, rpe = -1, rpn = -1;
            if (strncmp(ge->d_name, "gt", 2) != 0)
                continue;
            snprintf(fdir, sizeof fdir, "%s/%s/freq0", gdir, ge->d_name);
            path_join(p, sizeof p, fdir, "/rp0_freq");
            if (read_ll(p, &rp0) < 0 || rp0 <= 0)
                continue;
            snprintf(val, sizeof val, "%lld", rp0);
            path_join(p, sizeof p, fdir, "/max_freq");
            set_knob(OPT_GPU_PM, level, p, val);
            if (level >= OPT_LEVEL_ULTRA) {
                path_join(p, sizeof p, fdir, "/rpe_freq");
                if (read_ll(p, &rpe) < 0 || rpe <= 0) {
                    path_join(p, sizeof p, fdir, "/rpn_freq");
                    if (read_ll(p, &rpn) == 0 && rpn > 0 && rp0 > rpn)
                        rpe = (rpn + rp0) / 2;
                }
                if (rpe > 0 && rpe <= rp0) {
                    snprintf(val, sizeof val, "%lld", rpe);
                    path_join(p, sizeof p, fdir, "/min_freq");
                    set_knob(OPT_GPU_PM, level, p, val);
                }
            }
        }
        closedir(gd);
    }
    closedir(td);
}

static void perf_gpu(int level)
{
    DIR *d = open_sysdir(SYS_DRM_DIR);
    struct dirent *e;
    if (!d)
        return;
    while ((e = readdir(d))) {
        char cdir[MAX_C_PATH], p[MAX_P_PATH], val[32];
        long long rp0 = -1, rp1 = -1, cur_min = -1;
        if (strncmp(e->d_name, "card", 4) != 0 || strchr(e->d_name, '-'))
            continue;
        snprintf(cdir, sizeof cdir, SYS_DRM_DIR "/%s", e->d_name);

        if (level >= OPT_LEVEL_ULTRA) {
            path_join(p, sizeof p, cdir, "/device/power/control");
            set_knob(OPT_GPU_PM, level, p, "on");
        }

        /* Intel i915: raise max before min so min <= max always holds */
        path_join(p, sizeof p, cdir, "/gt_RP0_freq_mhz");
        if (read_ll(p, &rp0) == 0 && rp0 > 0) {
            snprintf(val, sizeof val, "%lld", rp0);
            path_join(p, sizeof p, cdir, "/gt_max_freq_mhz");
            set_knob(OPT_GPU_PM, level, p, val);
            path_join(p, sizeof p, cdir, "/gt_boost_freq_mhz");
            set_knob(OPT_GPU_PM, level, p, val);
            if (level >= OPT_LEVEL_ULTRA) {
                path_join(p, sizeof p, cdir, "/gt_RP1_freq_mhz");
                read_ll(p, &rp1);
                path_join(p, sizeof p, cdir, "/gt_min_freq_mhz");
                if (rp1 > 0 && rp1 <= rp0 && read_ll(p, &cur_min) == 0 && cur_min < rp1) {
                    snprintf(val, sizeof val, "%lld", rp1);
                    set_knob(OPT_GPU_PM, level, p, val);
                }
            }
            continue;
        }

        /* Intel xe */
        path_join(p, sizeof p, cdir, "/device/tile0/gt0/freq0/max_freq");
        if (path_exists(p)) {
            perf_xe_gpu(cdir, level);
            continue;
        }

        /* AMD amdgpu */
        path_join(p, sizeof p, cdir, "/device/power_dpm_force_performance_level");
        if (path_exists(p))
            set_knob(OPT_GPU_PM, level, p, (level >= OPT_LEVEL_ULTRA) ? "high" : "auto");
        path_join(p, sizeof p, cdir, "/device/power_dpm_state");
        if (path_exists(p))
            set_knob(OPT_GPU_PM, level, p, "performance");
    }
    closedir(d);
}

static void perf_pcie_aspm(int level)
{
    char policies[256];
    if (read_raw(SYS_ASPM_POLICY, policies, sizeof policies) < 0 ||
        !has_token(policies, "performance"))
        return;
    if (!set_knob_ex(OPT_PCIE_ASPM, level, SYS_ASPM_POLICY, "performance", true)) {
        if (!dry_run && (errno == EPERM || errno == EROFS))
            set_error("PCIe ASPM locked by firmware/kernel", SYS_ASPM_POLICY);
    }
}

static void perf_sata_alpm(int level)
{
    DIR *d = open_sysdir(SYS_SCSI_DIR);
    struct dirent *e;
    if (!d)
        return;
    while ((e = readdir(d))) {
        char p[MAX_C_PATH];
        if (e->d_name[0] == '.')
            continue;
        snprintf(p, sizeof p, SYS_SCSI_DIR "/%s/link_power_management_policy", e->d_name);
        if (path_writable(p))
            set_knob(OPT_SATA_ALPM, level, p, "max_performance");
    }
    closedir(d);
}

static void perf_vm_mem(int level)
{
    char thp[128];
    Entry *ex = find_entry(SYS_THP_ENABLED);
    if (ex) {
        ex->level = level;
        ex->touched = true;
    }
    if (read_raw(SYS_THP_ENABLED, thp, sizeof thp) == 0 &&
        has_token(thp, "always") && !strstr(thp, "[always]"))
        set_knob(OPT_VM_MEM, level, SYS_THP_ENABLED, "always");
    if (has_disk_swap())
        set_knob(OPT_VM_MEM, level, PROC_SYS_VM "/swappiness", "10");
}

static void perf_audio(int level)
{
    DIR *d;
    struct dirent *e;
    set_knob(OPT_AUDIO, level, "/sys/module/snd_hda_intel/parameters/power_save", "0");
    set_knob(OPT_AUDIO, level, "/sys/module/snd_hda_intel/parameters/power_save_controller", "N");
    set_knob(OPT_AUDIO, level, "/sys/module/snd_ac97_codec/parameters/power_save", "0");
    d = open_sysdir(SYS_PCI_DIR);
    if (!d)
        return;
    while ((e = readdir(d))) {
        char p[MAX_C_PATH], cls[32];
        if (e->d_name[0] == '.')
            continue;
        snprintf(p, sizeof p, SYS_PCI_DIR "/%s/class", e->d_name);
        if (read_raw(p, cls, sizeof cls) == 0 &&
            (strncmp(cls, "0x0401", 6) == 0 || strncmp(cls, "0x0403", 6) == 0)) {
            snprintf(p, sizeof p, SYS_PCI_DIR "/%s/power/control", e->d_name);
            set_knob(OPT_AUDIO, level, p, "on");
        }
    }
    closedir(d);
}

/* RAPL: top-level package zones only (intel-rapl:N, intel-rapl-mmio:N). */
static int rapl_constraint(const char *zone_dir, const char *name)
{
    for (int k = 0; k < 4; k++) {
        char p[MAX_P_PATH], nm[64];
        snprintf(p, sizeof p, "%s/constraint_%d_name", zone_dir, k);
        if (read_raw(p, nm, sizeof nm) == 0 && strcmp(nm, name) == 0)
            return k;
    }
    return -1;
}

static void set_rapl_limit(int level, const char *zone_dir, int k, long long uw)
{
    char p[MAX_P_PATH], val[32];
    snprintf(p, sizeof p, "%s/constraint_%d_power_limit_uw", zone_dir, k);
    snprintf(val, sizeof val, "%lld", uw);
    set_knob(OPT_RAPL, level, p, val);
}

static void enable_rapl(int level)
{
    DIR *d = open_sysdir(SYS_POWERCAP_DIR);
    struct dirent *e;
    if (!d)
        return;
    while ((e = readdir(d))) {
        char zone[MAX_C_PATH], p[MAX_P_PATH];
        const char *colon;
        long long pl1 = -1, pl2 = -1, pl1_max = -1, pl2_max = -1, orig_pl1, orig_pl2;
        int k1, k2;
        Entry *ex;

        if (strncmp(e->d_name, "intel-rapl", 10) != 0)
            continue;
        colon = strchr(e->d_name, ':');
        if (!colon || strchr(colon + 1, ':'))
            continue;   /* skip the type root and sub-zones (core, uncore, dram) */
        snprintf(zone, sizeof zone, SYS_POWERCAP_DIR "/%s", e->d_name);
        k1 = rapl_constraint(zone, "long_term");
        k2 = rapl_constraint(zone, "short_term");
        if (k1 < 0)
            continue;

        snprintf(p, sizeof p, "%s/constraint_%d_power_limit_uw", zone, k1);
        if (read_ll(p, &pl1) < 0 || pl1 <= 0)
            continue;
        /* Base decisions on the original values so switching levels is stable */
        ex = find_entry(p);
        orig_pl1 = (ex && ex->orig) ? atoll(ex->orig) : pl1;
        if (orig_pl1 <= 0)
            orig_pl1 = pl1;
        snprintf(p, sizeof p, "%s/constraint_%d_max_power_uw", zone, k1);
        read_ll(p, &pl1_max);

        orig_pl2 = -1;
        if (k2 >= 0) {
            snprintf(p, sizeof p, "%s/constraint_%d_power_limit_uw", zone, k2);
            read_ll(p, &pl2);
            ex = find_entry(p);
            orig_pl2 = (ex && ex->orig) ? atoll(ex->orig) : pl2;
            snprintf(p, sizeof p, "%s/constraint_%d_max_power_uw", zone, k2);
            read_ll(p, &pl2_max);
        }

        if (level == OPT_LEVEL_BALANCED || level == OPT_LEVEL_MAX) {
            long long tgt = orig_pl1 * ((level == OPT_LEVEL_MAX) ? 60 : 80) / 100;
            if (tgt < 5000000)
                tgt = 5000000;
            if (tgt < orig_pl1)
                set_rapl_limit(level, zone, k1, tgt);
            continue;
        }

        /* PERF / ULTRA */
        long long new_pl2 = orig_pl2;
        if (level >= OPT_LEVEL_ULTRA && k2 >= 0 && pl2_max > 0 && pl2_max > orig_pl2) {
            new_pl2 = pl2_max;
            set_rapl_limit(level, zone, k2, new_pl2);
        }
        if (new_pl2 > orig_pl1) {
            long long tgt = new_pl2;
            if (pl1_max > 0 && tgt > pl1_max)
                tgt = pl1_max;
            if (tgt > orig_pl1)
                set_rapl_limit(level, zone, k1, tgt);
        }
    }
    closedir(d);
}

static void perf_cpu_floor(int level)
{
    set_knob(OPT_CPU_FLOOR, level, SYS_PSTATE_DIR "/hwp_dynamic_boost", "1");
    if (level < OPT_LEVEL_ULTRA)
        return;
    DIR *d = open_sysdir(SYS_CPUPOL_DIR);
    struct dirent *e;
    if (!d)
        return;
    while ((e = readdir(d))) {
        char p[MAX_C_PATH], val[32];
        long long base = -1, cur_min = -1;
        Entry *ex;
        if (strncmp(e->d_name, "policy", 6) != 0)
            continue;
        snprintf(p, sizeof p, SYS_CPUPOL_DIR "/%s/base_frequency", e->d_name);
        if (read_ll(p, &base) < 0 || base <= 0)
            continue;
        snprintf(p, sizeof p, SYS_CPUPOL_DIR "/%s/scaling_min_freq", e->d_name);
        ex = find_entry(p);
        if (ex)
            ex->touched = true;   /* keep entry even if value already applied */
        if (read_ll(p, &cur_min) == 0 && cur_min < base) {
            snprintf(val, sizeof val, "%lld", base);
            set_knob(OPT_CPU_FLOOR, level, p, val);
        }
    }
    closedir(d);
}

static void perf_cstates(int level)
{
    long long max_lat = (level >= OPT_LEVEL_ULTRA) ? 20 : 200;
    DIR *cd = open_sysdir(SYS_CPU_DIR);
    struct dirent *e;
    if (!cd)
        return;
    while ((e = readdir(cd))) {
        if (strncmp(e->d_name, "cpu", 3) != 0 || !is_digits_name(e->d_name + 3))
            continue;
        for (int k = 0; k < 16; k++) {
            char p[MAX_C_PATH];
            long long lat = -1;
            snprintf(p, sizeof p, SYS_CPU_DIR "/%s/cpuidle/state%d/latency", e->d_name, k);
            if (read_ll(p, &lat) < 0)
                break;
            if (lat <= max_lat)
                continue;
            snprintf(p, sizeof p, SYS_CPU_DIR "/%s/cpuidle/state%d/disable", e->d_name, k);
            set_knob(OPT_CSTATES, level, p, "1");
        }
    }
    closedir(cd);
}

bool opt_level_supported(int id, int level)
{
    if (id < 0 || id >= OPT_COUNT || level < OPT_LEVEL_OFF || level >= OPT_LEVEL_COUNT)
        return false;
    if (level == OPT_LEVEL_OFF)
        return true;
    if (level <= OPT_LEVEL_MAX)   /* power-saving levels */
        return id != OPT_CPU_FLOOR && id != OPT_CSTATES;
    /* performance levels */
    return id != OPT_BRIGHTNESS && id != OPT_WRITEBACK && id != OPT_ETH_PM;
}

const char *opt_level_name(int level)
{
    switch (level) {
    case OPT_LEVEL_OFF:      return "off";
    case OPT_LEVEL_BALANCED: return "balanced";
    case OPT_LEVEL_MAX:      return "max";
    case OPT_LEVEL_PERF:     return "perf";
    case OPT_LEVEL_ULTRA:    return "ultra";
    }
    return "off";
}

static bool restore_entry(const Entry *e)
{
    if (dry_run) {
        record_dry_run(e->opt_id, e->path, "(active)", e->orig,
                       strchr(e->path, ':') && e->path[0] != '/');
        return true;
    }

    if (strncmp(e->path, WIFI_PREFIX, strlen(WIFI_PREFIX)) == 0) {
        char iw_bin[MAX_R_PATH];
        const char *iface = e->path + strlen(WIFI_PREFIX);
        char iface_dir[MAX_C_PATH];
        snprintf(iface_dir, sizeof iface_dir, SYS_NET_DIR "/%s", iface);
        if (!path_exists(iface_dir))
            return true;   /* hot-unplugged: drop stale entry */
        if (!find_tool("iw", iw_bin, sizeof iw_bin))
            return false;
        return wifi_iw_set(iw_bin, iface, e->orig) == 0;
    }
    if (strncmp(e->path, NM_PREFIX, strlen(NM_PREFIX)) == 0) {
        char nm_bin[MAX_R_PATH];
        const char *uuid = e->path + strlen(NM_PREFIX);
        if (!find_tool("nmcli", nm_bin, sizeof nm_bin))
            return false;
        char *const argv[] = { nm_bin, "connection", "modify", (char *)uuid,
                               "802-11-wireless.powersave", (char *)e->orig, NULL };
        return run_tool(nm_bin, argv, NULL, 0) == 0;
    }
    if (strncmp(e->path, ETH_WOL_PREFIX, strlen(ETH_WOL_PREFIX)) == 0) {
        char et_bin[MAX_R_PATH];
        const char *iface = e->path + strlen(ETH_WOL_PREFIX);
        char iface_dir[MAX_C_PATH];
        snprintf(iface_dir, sizeof iface_dir, SYS_NET_DIR "/%s", iface);
        if (!path_exists(iface_dir))
            return true;
        if (!find_tool("ethtool", et_bin, sizeof et_bin))
            return false;
        char *const argv[] = { et_bin, "-s", (char *)iface, "wol", (char *)e->orig, NULL };
        return run_tool(et_bin, argv, NULL, 0) == 0;
    }
    if (strncmp(e->path, ETH_EEE_PREFIX, strlen(ETH_EEE_PREFIX)) == 0) {
        char et_bin[MAX_R_PATH];
        const char *iface = e->path + strlen(ETH_EEE_PREFIX);
        char iface_dir[MAX_C_PATH];
        snprintf(iface_dir, sizeof iface_dir, SYS_NET_DIR "/%s", iface);
        if (!path_exists(iface_dir))
            return true;
        if (!find_tool("ethtool", et_bin, sizeof et_bin))
            return false;
        char *const argv[] = { et_bin, "--set-eee", (char *)iface, "eee", (char *)e->orig, NULL };
        return run_tool(et_bin, argv, NULL, 0) == 0;
    }

    if (write_raw(e->path, e->orig) < 0) {
        if (errno == ENOENT || errno == ENODEV)
            return true;   /* device hot-unplugged: drop stale entry */
        return false;
    }
    if (verbose)
        printf("  %-66s = %s\n", e->path, e->orig);
    return true;
}

static void disable_option(int id)
{
    opt_partial[id] = false;
    for (int i = nentries - 1; i >= 0; i--) {
        if (entries[i].opt_id != id)
            continue;
        if (restore_entry(&entries[i])) {
            if (!dry_run)
                remove_entry_at(i);
        } else {
            opt_partial[id] = true;
            set_error("could not restore", entries[i].path);
        }
    }
}

static void enable_option(int id, int level)
{
    if (level <= OPT_LEVEL_OFF) {
        disable_option(id);
        return;
    }
    if (level > OPT_LEVEL_ULTRA)
        level = OPT_LEVEL_ULTRA;
    if (!opt_level_supported(id, level)) {
        set_error("level not available for this option", opt_level_name(level));
        return;
    }

    opt_partial[id] = false;
    for (int i = 0; i < nentries; i++)
        if (entries[i].opt_id == id)
            entries[i].touched = false;

    if (level >= OPT_LEVEL_PERF) {
        switch (id) {
        case OPT_CPU_GOV:    perf_cpu_gov(level); break;
        case OPT_EPP:        perf_epp(level); break;
        case OPT_TURBO:      perf_turbo(level); break;
        case OPT_PLATFORM:   enable_platform(level); break;
        case OPT_GPU_PM:     perf_gpu(level); break;
        case OPT_PCIE_ASPM:  perf_pcie_aspm(level); break;
        case OPT_PCI_PM:     enable_pci_pm(level); break;
        case OPT_SATA_ALPM:  perf_sata_alpm(level); break;
        case OPT_VM_MEM:     perf_vm_mem(level); break;
        case OPT_NMI:        set_knob(OPT_NMI, level, PROC_NMI_WATCHDOG, "0"); break;
        case OPT_AUDIO:      perf_audio(level); break;
        case OPT_USB:        enable_usb(level); break;
        case OPT_WIFI:       enable_wifi(level); break;
        case OPT_RAPL:       enable_rapl(level); break;
        case OPT_CPU_FLOOR:  perf_cpu_floor(level); break;
        case OPT_CSTATES:    perf_cstates(level); break;
        }
    } else switch (id) {
    case OPT_CPU_GOV:    enable_cpu_gov(level); break;
    case OPT_EPP:        enable_epp(level); break;
    case OPT_TURBO:      enable_turbo(level); break;
    case OPT_PLATFORM:   enable_platform(level); break;
    case OPT_GPU_PM:     enable_gpu_pm(level); break;
    case OPT_PCIE_ASPM:  enable_pcie_aspm(level); break;
    case OPT_PCI_PM:     enable_pci_pm(level); break;
    case OPT_SATA_ALPM:  enable_sata_alpm(level); break;
    case OPT_BRIGHTNESS: enable_brightness(level); break;
    case OPT_VM_MEM:     enable_vm_mem(level); break;
    case OPT_WRITEBACK:  enable_writeback(level); break;
    case OPT_NMI:        set_knob(OPT_NMI, level, PROC_NMI_WATCHDOG, "0"); break;
    case OPT_AUDIO:      enable_audio(level); break;
    case OPT_USB:        enable_usb(level); break;
    case OPT_WIFI:       enable_wifi(level); break;
    case OPT_ETH_PM:     enable_eth_pm(level); break;
    case OPT_RAPL:       enable_rapl(level); break;
    }

    if (!dry_run) {
        for (int i = nentries - 1; i >= 0; i--) {
            if (entries[i].opt_id == id && !entries[i].touched) {
                if (restore_entry(&entries[i]))
                    remove_entry_at(i);
                else
                    opt_partial[id] = true;
            }
        }
    }
}

/* ---------- hardware capability probing ---------- */

static bool dir_has_prefix_file(const char *abs_dir, const char *prefix,
                                const char *suffix)
{
    DIR *d = open_sysdir(abs_dir);
    struct dirent *e;
    bool found = false;
    size_t pl = strlen(prefix);
    if (!d)
        return false;
    while (!found && (e = readdir(d))) {
        char p[MAX_C_PATH];
        if (e->d_name[0] == '.')
            continue;
        if (pl && strncmp(e->d_name, prefix, pl) != 0)
            continue;
        snprintf(p, sizeof p, "%s/%s%s", abs_dir, e->d_name, suffix);
        if (path_exists(p))
            found = true;
    }
    closedir(d);
    return found;
}

bool opt_supported(int id)
{
    switch (id) {
    case OPT_CPU_GOV:
        return dir_has_prefix_file(SYS_CPUPOL_DIR, "policy", "/scaling_governor") ||
               dir_has_prefix_file(SYS_CPU_DIR, "cpu", "/cpufreq/scaling_governor");
    case OPT_EPP:
        return dir_has_prefix_file(SYS_CPUPOL_DIR, "policy", "/energy_performance_preference") ||
               dir_has_prefix_file(SYS_CPU_DIR, "cpu", "/power/energy_perf_bias");
    case OPT_TURBO:
        return path_exists(SYS_CPU_DIR "/intel_pstate/no_turbo") ||
               path_exists(SYS_CPUPOL_DIR "/boost") ||
               dir_has_prefix_file(SYS_CPUPOL_DIR, "policy", "/boost");
    case OPT_PLATFORM:
        return path_exists(SYS_PPROF_ACPI) ||
               dir_has_prefix_file(SYS_PPROF_CLS, "", "/profile");
    case OPT_GPU_PM:
        return dir_has_prefix_file(SYS_DRM_DIR, "card", "/gt_max_freq_mhz") ||
               dir_has_prefix_file(SYS_DRM_DIR, "card", "/device/tile0/gt0/freq0/max_freq") ||
               dir_has_prefix_file(SYS_DRM_DIR, "card", "/device/power_dpm_force_performance_level") ||
               dir_has_prefix_file(SYS_DRM_DIR, "card", "/device/power/control");
    case OPT_PCIE_ASPM:
        return path_exists(SYS_ASPM_POLICY);
    case OPT_PCI_PM:
        return dir_has_prefix_file(SYS_PCI_DIR, "", "/power/control") ||
               dir_has_prefix_file(SYS_NVME_DIR, "nvme", "/device/power/control") ||
               dir_has_prefix_file(SYS_I2C_DIR, "", "/power/control");
    case OPT_SATA_ALPM:
        return dir_has_prefix_file(SYS_SCSI_DIR, "host", "/link_power_management_policy");
    case OPT_BRIGHTNESS: {
        DIR *d = open_sysdir(SYS_BL_DIR);
        struct dirent *e;
        bool ok = false;
        if (d) {
            while ((e = readdir(d))) {
                char p[MAX_C_PATH];
                long long mx = 0;
                if (e->d_name[0] == '.')
                    continue;
                snprintf(p, sizeof p, SYS_BL_DIR "/%s/max_brightness", e->d_name);
                if (read_ll(p, &mx) == 0 && mx > 0) {
                    ok = true;
                    break;
                }
            }
            closedir(d);
        }
        return ok;
    }
    case OPT_VM_MEM:
        return path_exists(PROC_SYS_VM "/swappiness");
    case OPT_WRITEBACK:
        return path_exists(PROC_SYS_VM "/dirty_writeback_centisecs") ||
               path_exists(PROC_SYS_VM "/dirty_expire_centisecs") ||
               path_exists(PROC_SYS_VM "/laptop_mode");
    case OPT_NMI:
        return path_exists(PROC_NMI_WATCHDOG);
    case OPT_AUDIO:
        return path_exists("/sys/module/snd_hda_intel/parameters/power_save") ||
               path_exists("/sys/module/snd_hda_intel/parameters/power_save_controller") ||
               path_exists("/sys/module/snd_ac97_codec/parameters/power_save") ||
               dir_has_prefix_file(SYS_PCI_DIR, "", "/class");
    case OPT_USB: {
        DIR *d = open_sysdir(SYS_USB_DIR);
        struct dirent *e;
        bool ok = false;
        if (d) {
            while ((e = readdir(d))) {
                char p[MAX_C_PATH];
                if (e->d_name[0] == '.' || strncmp(e->d_name, "usb", 3) == 0 ||
                    strchr(e->d_name, ':'))
                    continue;
                snprintf(p, sizeof p, SYS_USB_DIR "/%s/power/control", e->d_name);
                if (path_exists(p)) {
                    ok = true;
                    break;
                }
            }
            closedir(d);
        }
        return ok;
    }
    case OPT_WIFI:
        return dir_has_prefix_file(SYS_NET_DIR, "", "/wireless");
    case OPT_ETH_PM: {
        DIR *d = open_sysdir(SYS_NET_DIR);
        struct dirent *e;
        bool ok = false;
        if (d) {
            while ((e = readdir(d))) {
                char wp[MAX_C_PATH], dp[MAX_C_PATH];
                if (e->d_name[0] == '.' || strcmp(e->d_name, "lo") == 0)
                    continue;
                snprintf(wp, sizeof wp, SYS_NET_DIR "/%s/wireless", e->d_name);
                snprintf(dp, sizeof dp, SYS_NET_DIR "/%s/device", e->d_name);
                if (!path_exists(wp) && path_exists(dp)) {
                    ok = true;
                    break;
                }
            }
            closedir(d);
        }
        return ok;
    }
    case OPT_RAPL:
        return dir_has_prefix_file(SYS_POWERCAP_DIR, "intel-rapl", "/constraint_0_power_limit_uw");
    case OPT_CPU_FLOOR:
        return path_exists(SYS_PSTATE_DIR "/hwp_dynamic_boost") ||
               dir_has_prefix_file(SYS_CPUPOL_DIR, "policy", "/base_frequency");
    case OPT_CSTATES:
        return dir_has_prefix_file(SYS_CPU_DIR, "cpu", "/cpuidle/state0/disable");
    }
    return false;
}

/* ---------- public option API ---------- */

int opt_level(int id)
{
    int max_lvl = OPT_LEVEL_OFF;
    if (id < 0 || id >= OPT_COUNT)
        return OPT_LEVEL_OFF;
    for (int i = 0; i < nentries; i++) {
        if (entries[i].opt_id == id && entries[i].level > max_lvl)
            max_lvl = entries[i].level;
    }
    return max_lvl;
}

bool opt_is_on(int id)
{
    if (id < 0 || id >= OPT_COUNT)
        return false;
    for (int i = 0; i < nentries; i++)
        if (entries[i].opt_id == id)
            return true;
    return false;
}

OptStatus opt_status(int id)
{
    if (id < 0 || id >= OPT_COUNT)
        return OPT_STATUS_UNAVAILABLE;
    if (!opt_is_on(id))
        return opt_supported(id) ? OPT_STATUS_OFF : OPT_STATUS_UNAVAILABLE;
    if (opt_partial[id])
        return OPT_STATUS_PARTIAL;
    return OPT_STATUS_ON;
}

int opt_set_level(int id, int level)
{
    int lfd = -1;
    if (id < 0 || id >= OPT_COUNT)
        return -1;
    if (!opt_level_supported(id, level)) {
        set_error("level not available for this option", opt_level_name(level));
        return -1;
    }
    if (!dry_run) {
        lfd = lock_acquire();
        if (lfd < 0)
            return -1;
    }
    state_load();
    last_error[0] = '\0';
    if (level <= OPT_LEVEL_OFF)
        disable_option(id);
    else
        enable_option(id, level);
    active_preset = -1;
    if (!dry_run) {
        state_save();
        lock_release(lfd);
    }
    return last_error[0] ? -1 : 0;
}

int opt_set(int id, bool on)
{
    return opt_set_level(id, on ? OPT_LEVEL_BALANCED : OPT_LEVEL_OFF);
}

int preset_find(const char *name)
{
    static const struct { const char *alias; int idx; } aliases[] = {
        { "max", PRESET_SAVER }, { "max saver", PRESET_SAVER }, { "max-saver", PRESET_SAVER },
        { "powersave", PRESET_SAVER }, { "power-saver", PRESET_SAVER },
        { "battery", PRESET_SAVER }, { "low", PRESET_SAVER },
        { "bal", PRESET_BALANCED },
        { "perf", PRESET_PERFORMANCE },
        { "ultra-performance", PRESET_ULTRA }, { "ultra performance", PRESET_ULTRA },
        { "extreme", PRESET_ULTRA },
    };
    char *end;
    long idx;
    size_t len;

    if (!name || !name[0])
        return -1;
    idx = strtol(name, &end, 10);
    if (*end == '\0' && idx >= 1 && idx <= npresets)
        return (int)idx - 1;
    for (int i = 0; i < npresets; i++)
        if (strcasecmp(presets[i].key, name) == 0 || strcasecmp(presets[i].name, name) == 0)
            return i;
    for (size_t i = 0; i < sizeof aliases / sizeof aliases[0]; i++)
        if (strcasecmp(aliases[i].alias, name) == 0)
            return aliases[i].idx;
    /* Unambiguous shorthand like "sav", "perfor", "ult" */
    len = strlen(name);
    if (len >= 3) {
        int found = -1;
        for (int i = 0; i < npresets; i++) {
            if (strncasecmp(presets[i].key, name, len) == 0 ||
                strncasecmp(presets[i].name, name, len) == 0) {
                if (found >= 0 && found != i)
                    return -1;
                found = i;
            }
        }
        return found;
    }
    return -1;
}

int preset_apply(int index)
{
    int lfd = -1;
    if (index < 0 || index >= npresets)
        return -1;
    if (!dry_run) {
        lfd = lock_acquire();
        if (lfd < 0)
            return -1;
    }
    state_load();
    last_error[0] = '\0';
    for (int id = 0; id < OPT_COUNT; id++)
        enable_option(id, presets[index].level[id]);
    active_preset = (nentries > 0) ? index : -1;
    if (!dry_run) {
        state_save();
        lock_release(lfd);
    }
    return last_error[0] ? -1 : 0;
}

int preset_apply_name(const char *name)
{
    int idx = preset_find(name);
    if (idx < 0) {
        set_error("unknown preset", name ? name : "");
        return -1;
    }
    return preset_apply(idx);
}

int restore_all(void)
{
    int lfd = -1, restored = 0;
    if (!dry_run) {
        lfd = lock_acquire();
        if (lfd < 0)
            return -1;
    }
    state_load();
    last_error[0] = '\0';
    /* Two passes: some knobs only accept their original value once another
     * knob is restored (e.g. EPP is locked while the 'performance' governor
     * is active), so retry failures after everything else is back. */
    for (int pass = 0; pass < 2; pass++) {
        bool any_failed = false;
        for (int i = nentries - 1; i >= 0; i--) {
            if (restore_entry(&entries[i])) {
                restored++;
                if (!dry_run)
                    remove_entry_at(i);
            } else if (pass == 1) {
                opt_partial[entries[i].opt_id] = true;
                set_error("could not restore", entries[i].path);
            } else {
                any_failed = true;
            }
        }
        if (!any_failed || dry_run)
            break;
    }
    active_preset = (nentries > 0) ? active_preset : -1;
    if (!dry_run) {
        state_save();
        lock_release(lfd);
    }
    return restored;
}

int core_reapply_active(void)
{
    int lfd = -1;
    int levels[OPT_COUNT];
    if (!dry_run) {
        lfd = lock_acquire();
        if (lfd < 0)
            return -1;
    }
    state_load();
    last_error[0] = '\0';
    for (int id = 0; id < OPT_COUNT; id++)
        levels[id] = opt_level(id);
    for (int id = 0; id < OPT_COUNT; id++) {
        if (levels[id] > OPT_LEVEL_OFF)
            enable_option(id, levels[id]);
    }
    if (!dry_run) {
        state_save();
        lock_release(lfd);
    }
    return last_error[0] ? -1 : 0;
}

/* ---------- memory trimming & conflict audit ---------- */

static void read_psi_mem(double *some10, double *full10)
{
    FILE *f = fopen_sys(PROC_PSI_MEM, "r");
    char line[256];
    *some10 = -1.0;
    *full10 = -1.0;
    if (!f)
        return;
    while (fgets(line, sizeof line, f)) {
        double v = -1.0;
        char *p = strstr(line, "avg10=");
        if (p && sscanf(p + 6, "%lf", &v) == 1) {
            if (strncmp(line, "some ", 5) == 0)
                *some10 = v;
            else if (strncmp(line, "full ", 5) == 0)
                *full10 = v;
        }
    }
    fclose(f);
}

int core_trim_memory(bool force, TrimResult *out)
{
    TrimResult res;
    long long total_kb, before_kb, after_kb;
    double avail_ratio = 1.0;

    memset(&res, 0, sizeof res);
    res.psi_some_avg10 = -1.0;
    res.psi_full_avg10 = -1.0;

    total_kb = mem_kb("MemTotal");
    before_kb = mem_kb("MemAvailable");
    if (total_kb > 0)
        res.total_gib = total_kb / 1048576.0;
    if (before_kb >= 0) {
        res.avail_before_gib = before_kb / 1048576.0;
        res.avail_after_gib = res.avail_before_gib;
    }
    if (total_kb > 0 && before_kb >= 0)
        avail_ratio = (double)before_kb / (double)total_kb;

    read_psi_mem(&res.psi_some_avg10, &res.psi_full_avg10);

    /* Skip cache drop when memory is healthy (> 25% available and low PSI) */
    bool under_pressure = (avail_ratio < 0.25) ||
                          (res.psi_some_avg10 >= 5.0) ||
                          (res.psi_full_avg10 >= 1.0);
    if (!force && !under_pressure) {
        res.skipped = true;
        snprintf(res.reason, sizeof res.reason,
                 "memory healthy (%.0f%% available, PSI %.1f%%); use --force to trim anyway",
                 avail_ratio * 100.0,
                 res.psi_some_avg10 >= 0 ? res.psi_some_avg10 : 0.0);
        if (out)
            *out = res;
        return 0;
    }

    if (dry_run) {
        record_dry_run(-1, PROC_SYS_VM "/drop_caches", "0", "1", false);
        if (path_exists(PROC_SYS_VM "/compact_memory"))
            record_dry_run(-1, PROC_SYS_VM "/compact_memory", "0", "1", false);
        snprintf(res.reason, sizeof res.reason, "dry-run: would drop page cache");
        if (out)
            *out = res;
        return 0;
    }

    if (core_get_root()[0] == '\0')
        sync();
    if (write_raw(PROC_SYS_VM "/drop_caches", "1") < 0) {
        set_error("could not drop caches", PROC_SYS_VM "/drop_caches");
        copy_str(res.reason, sizeof res.reason, last_error);
        if (out)
            *out = res;
        return -1;
    }
    if (write_raw(PROC_SYS_VM "/compact_memory", "1") == 0)
        res.compacted = true;

    after_kb = mem_kb("MemAvailable");
    if (after_kb >= 0)
        res.avail_after_gib = after_kb / 1048576.0;
    snprintf(res.reason, sizeof res.reason,
             force ? "forced cache drop completed" : "trimmed under memory pressure");
    if (out)
        *out = res;
    return 0;
}

int core_detect_conflicts(AuditConflict *out, int max_out)
{
    static const struct {
        const char *service;
        const char *paths[4];
    } probes[] = {
        { "tlp", {
            "/run/tlp/lock",
            "/run/tlp/manual_mode",
            "/run/tlp/last_pwr",
            "/run/systemd/units/invocation:tlp.service"
        } },
        { "power-profiles-daemon", {
            "/run/power-profiles-daemon.pid",
            "/run/systemd/units/invocation:power-profiles-daemon.service",
            NULL, NULL
        } },
        { "tuned", {
            "/run/tuned/tuned.pid",
            "/run/systemd/units/invocation:tuned.service",
            NULL, NULL
        } },
        { "laptop-mode-tools", {
            "/run/laptop-mode-tools/enabled",
            "/run/systemd/units/invocation:laptop-mode.service",
            NULL, NULL
        } },
    };

    int count = 0;
    for (size_t i = 0; i < sizeof probes / sizeof probes[0]; i++) {
        for (size_t j = 0; j < 4 && probes[i].paths[j]; j++) {
            if (path_lexists(probes[i].paths[j])) {
                if (out && count < max_out) {
                    snprintf(out[count].service, sizeof out[count].service,
                             "%s", probes[i].service);
                    snprintf(out[count].detail, sizeof out[count].detail,
                             "active indicator found at %s", probes[i].paths[j]);
                }
                count++;
                break;
            }
        }
    }
    return count;
}
