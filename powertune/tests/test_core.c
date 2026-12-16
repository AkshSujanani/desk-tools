#define _GNU_SOURCE
#include "../core.h"

#include <dirent.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

static int tests_run;
static int tests_failed;

#define FAIL_MSG(fmt, ...) do { \
    fprintf(stderr, "FAIL [%s:%d]: " fmt "\n", __FILE__, __LINE__, ##__VA_ARGS__); \
    tests_failed++; \
} while (0)

#define CHECK(cond, fmt, ...) do { \
    tests_run++; \
    if (!(cond)) { \
        FAIL_MSG(fmt, ##__VA_ARGS__); \
    } \
} while (0)

#define CHECK_INT(got, exp, label) do { \
    int _g = (got), _e = (exp); \
    tests_run++; \
    if (_g != _e) { \
        FAIL_MSG("%s: expected %d, got %d", (label), _e, _g); \
    } \
} while (0)

#define CHECK_STR(got, exp, label) do { \
    const char *_g = (got), *_e = (exp); \
    tests_run++; \
    if (!_g || strcmp(_g, _e) != 0) { \
        FAIL_MSG("%s: expected '%s', got '%s'", (label), _e, _g ? _g : "(null)"); \
    } \
} while (0)

#define CHECK_NEAR(got, exp, eps, label) do { \
    double _g = (got), _e = (exp), _ep = (eps); \
    tests_run++; \
    if (fabs(_g - _e) > _ep) { \
        FAIL_MSG("%s: expected %.4f +/- %.4f, got %.4f", (label), _e, _ep, _g); \
    } \
} while (0)

/* ---------- filesystem & mock helpers ---------- */

static void mkdir_p(const char *path)
{
    char tmp[1024];
    size_t len;
    snprintf(tmp, sizeof tmp, "%s", path);
    len = strlen(tmp);
    if (len == 0)
        return;
    if (tmp[len - 1] == '/')
        tmp[--len] = '\0';
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
    mkdir(tmp, 0755);
}

static void rm_rf(const char *path)
{
    DIR *d = opendir(path);
    struct dirent *e;
    char child[1024];
    if (!d) {
        unlink(path);
        return;
    }
    while ((e = readdir(d))) {
        struct stat st;
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        snprintf(child, sizeof child, "%s/%s", path, e->d_name);
        if (lstat(child, &st) == 0 && S_ISDIR(st.st_mode))
            rm_rf(child);
        else
            unlink(child);
    }
    closedir(d);
    rmdir(path);
}

static void mk_root(char *out, size_t n, const char *tag)
{
    snprintf(out, n, "/tmp/powertune-test-%s-XXXXXX", tag);
    if (!mkdtemp(out)) {
        perror("mkdtemp");
        exit(1);
    }
}

static void wr_mode(const char *root, const char *rel, const char *content, mode_t mode)
{
    char full[1024], dir[1024];
    char *slash;
    FILE *f;
    snprintf(full, sizeof full, "%s%s", root, rel);
    snprintf(dir, sizeof dir, "%s", full);
    slash = strrchr(dir, '/');
    if (slash) {
        *slash = '\0';
        mkdir_p(dir);
    }
    chmod(full, 0644);
    f = fopen(full, "w");
    if (!f) {
        fprintf(stderr, "wr_mode(%s) failed: %s\n", full, strerror(errno));
        exit(1);
    }
    fputs(content, f);
    fclose(f);
    chmod(full, mode);
}

static void wr(const char *root, const char *rel, const char *val)
{
    char buf[1024];
    snprintf(buf, sizeof buf, "%s\n", val);
    wr_mode(root, rel, buf, 0644);
}

static void wr_raw(const char *root, const char *rel, const char *val)
{
    wr_mode(root, rel, val, 0644);
}

static void mkd(const char *root, const char *rel)
{
    char full[1024];
    snprintf(full, sizeof full, "%s%s", root, rel);
    mkdir_p(full);
}

static void rd_trimmed(const char *root, const char *rel, char *buf, size_t n)
{
    char full[1024];
    FILE *f;
    size_t r;
    snprintf(full, sizeof full, "%s%s", root, rel);
    buf[0] = '\0';
    f = fopen(full, "r");
    if (!f)
        return;
    r = fread(buf, 1, n - 1, f);
    fclose(f);
    buf[r] = '\0';
    while (r > 0 && (buf[r - 1] == '\n' || buf[r - 1] == '\r' ||
                     buf[r - 1] == ' ' || buf[r - 1] == '\t'))
        buf[--r] = '\0';
}

static void check_file(const char *root, const char *rel, const char *expected)
{
    char got[512];
    rd_trimmed(root, rel, got, sizeof got);
    CHECK_STR(got, expected, rel);
}

static bool file_exists(const char *root, const char *rel)
{
    char full[1024];
    snprintf(full, sizeof full, "%s%s", root, rel);
    return access(full, F_OK) == 0;
}

static void setup_common_proc(const char *root, long long mem_total_kb,
                              long long mem_avail_kb, bool zram, bool disk_swap)
{
    char buf[512];
    wr(root, "/proc/sys/kernel/random/boot_id", "aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee");
    snprintf(buf, sizeof buf,
             "MemTotal:       %lld kB\n"
             "MemFree:        %lld kB\n"
             "MemAvailable:   %lld kB\n"
             "SwapTotal:      %lld kB\n"
             "SwapFree:       %lld kB\n",
             mem_total_kb, mem_avail_kb / 2, mem_avail_kb,
             (zram || disk_swap) ? 4194300LL : 0LL,
             (zram || disk_swap) ? 4194300LL : 0LL);
    wr_raw(root, "/proc/meminfo", buf);

    if (zram && disk_swap) {
        wr_raw(root, "/proc/swaps",
               "Filename\t\tType\t\tSize\t\tUsed\t\tPriority\n"
               "/dev/zram0\t\tpartition\t4194300\t\t0\t\t100\n"
               "/swapfile\t\tfile\t\t4194300\t\t0\t\t-2\n");
    } else if (zram) {
        wr_raw(root, "/proc/swaps",
               "Filename\t\tType\t\tSize\t\tUsed\t\tPriority\n"
               "/dev/zram0\t\tpartition\t4194300\t\t0\t\t100\n");
        wr(root, "/sys/block/zram0/disksize", "4294967296");
    } else if (disk_swap) {
        wr_raw(root, "/proc/swaps",
               "Filename\t\tType\t\tSize\t\tUsed\t\tPriority\n"
               "/swapfile\t\tfile\t\t4194300\t\t0\t\t-2\n");
    } else {
        wr_raw(root, "/proc/swaps", "Filename\t\tType\t\tSize\t\tUsed\t\tPriority\n");
    }

    wr_raw(root, "/proc/pressure/memory",
           "some avg10=0.05 avg60=0.10 avg300=0.12 total=100\n"
           "full avg10=0.00 avg60=0.00 avg300=0.00 total=0\n");
}

static void install_fake_iw(const char *root, const char *iface, const char *init_state)
{
    char state_rel[256];
    snprintf(state_rel, sizeof state_rel, "/tmp/iw_%s", iface);
    wr(root, state_rel, init_state);
    wr_mode(root, "/usr/sbin/iw",
            "#!/bin/sh\n"
            "ROOT_DIR=\"$(cd \"$(dirname \"$0\")/../..\" && pwd)\"\n"
            "if [ -f \"$ROOT_DIR/tmp/iw_fail\" ]; then exit 1; fi\n"
            "STATE=\"$ROOT_DIR/tmp/iw_$2\"\n"
            "if [ \"$3\" = \"get\" ] && [ \"$4\" = \"power_save\" ]; then\n"
            "  val=$(cat \"$STATE\" 2>/dev/null || echo off)\n"
            "  echo \"Power save: $val\"\n"
            "  exit 0\n"
            "elif [ \"$3\" = \"set\" ] && [ \"$4\" = \"power_save\" ]; then\n"
            "  printf '%s\\n' \"$5\" > \"$STATE\"\n"
            "  exit 0\n"
            "fi\n"
            "exit 1\n",
            0755);
}

static void install_fake_nmcli(const char *root, const char *iface,
                               const char *conn_name, const char *uuid,
                               const char *init_ps)
{
    wr(root, "/tmp/nm_ps", init_ps);
    char script[2048];
    snprintf(script, sizeof script,
             "#!/bin/sh\n"
             "ROOT_DIR=\"$(cd \"$(dirname \"$0\")/../..\" && pwd)\"\n"
             "if [ \"$1\" = \"-g\" ] && [ \"$2\" = \"GENERAL.CONNECTION\" ] && [ \"$6\" = \"%s\" ]; then\n"
             "  echo \"%s\"\n"
             "  exit 0\n"
             "elif [ \"$1\" = \"-g\" ] && [ \"$2\" = \"connection.uuid\" ] && [ \"$6\" = \"%s\" ]; then\n"
             "  echo \"%s\"\n"
             "  exit 0\n"
             "elif [ \"$1\" = \"-g\" ] && [ \"$2\" = \"802-11-wireless.powersave\" ] && [ \"$6\" = \"%s\" ]; then\n"
             "  cat \"$ROOT_DIR/tmp/nm_ps\"\n"
             "  exit 0\n"
             "elif [ \"$1\" = \"connection\" ] && [ \"$2\" = \"modify\" ] && [ \"$3\" = \"%s\" ] && [ \"$4\" = \"802-11-wireless.powersave\" ]; then\n"
             "  printf '%%s\\n' \"$5\" > \"$ROOT_DIR/tmp/nm_ps\"\n"
             "  exit 0\n"
             "fi\n"
             "exit 1\n",
             iface, conn_name, conn_name, uuid, uuid, uuid);
    wr_mode(root, "/usr/sbin/nmcli", script, 0755);
}

static void install_fake_ethtool(const char *root, const char *iface,
                                 const char *init_wol, const char *init_eee)
{
    char rel[256];
    snprintf(rel, sizeof rel, "/tmp/et_wol_%s", iface);
    wr(root, rel, init_wol);
    snprintf(rel, sizeof rel, "/tmp/et_eee_%s", iface);
    wr(root, rel, init_eee);
    wr_mode(root, "/usr/sbin/ethtool",
            "#!/bin/sh\n"
            "ROOT_DIR=\"$(cd \"$(dirname \"$0\")/../..\" && pwd)\"\n"
            "if [ \"$1\" = \"--show-eee\" ]; then\n"
            "  val=$(cat \"$ROOT_DIR/tmp/et_eee_$2\" 2>/dev/null || echo off)\n"
            "  if [ \"$val\" = \"on\" ]; then\n"
            "    echo \"EEE status: enabled - active\"\n"
            "  else\n"
            "    echo \"EEE status: disabled\"\n"
            "  fi\n"
            "  exit 0\n"
            "elif [ \"$1\" = \"--set-eee\" ] && [ \"$3\" = \"eee\" ]; then\n"
            "  printf '%s\\n' \"$4\" > \"$ROOT_DIR/tmp/et_eee_$2\"\n"
            "  exit 0\n"
            "elif [ \"$1\" = \"-s\" ] && [ \"$3\" = \"wol\" ]; then\n"
            "  printf '%s\\n' \"$4\" > \"$ROOT_DIR/tmp/et_wol_$2\"\n"
            "  exit 0\n"
            "elif [ $# -eq 1 ]; then\n"
            "  val=$(cat \"$ROOT_DIR/tmp/et_wol_$1\" 2>/dev/null || echo d)\n"
            "  echo \"Settings for $1:\"\n"
            "  echo \"\tWake-on: $val\"\n"
            "  exit 0\n"
            "fi\n"
            "exit 1\n",
            0755);
}

static void reset_core_defaults(void)
{
    core_set_verbose(false);
    core_set_dry_run(false);
    core_dry_run_clear();
    core_set_dim_only(true);
    core_set_brightness(40);
}

/* ---------- Test 0: POWERTUNE_ROOT env fallback ---------- */

static void test_env_root_fallback(void)
{
    pid_t pid = fork();
    if (pid == 0) {
        char root[256];
        mk_root(root, sizeof root, "env");
        setup_common_proc(root, 8000000, 6000000, false, false);
        wr(root, "/proc/sys/kernel/nmi_watchdog", "1");
        setenv("POWERTUNE_ROOT", root, 1);
        int ok = 1;
        if (strcmp(core_get_root(), root) != 0) ok = 0;
        if (!opt_supported(OPT_NMI)) ok = 0;
        if (opt_set(OPT_NMI, true) != 0) ok = 0;
        char buf[32];
        rd_trimmed(root, "/proc/sys/kernel/nmi_watchdog", buf, sizeof buf);
        if (strcmp(buf, "0") != 0) ok = 0;
        if (restore_all() != 1) ok = 0;
        rd_trimmed(root, "/proc/sys/kernel/nmi_watchdog", buf, sizeof buf);
        if (strcmp(buf, "1") != 0) ok = 0;
        rm_rf(root);
        _exit(ok ? 0 : 1);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "POWERTUNE_ROOT env fallback");
}

/* ---------- Test 1: Device 1 — Intel Hybrid Laptop ---------- */

static void test_device1_intel_hybrid(void)
{
    char root[256];
    mk_root(root, sizeof root, "intel");
    reset_core_defaults();
    core_set_root(root);

    setup_common_proc(root, 16777216, 12582912, true, false);

    /* Power supply */
    wr(root, "/sys/class/power_supply/AC/type", "Mains");
    wr(root, "/sys/class/power_supply/AC/online", "0");
    wr(root, "/sys/class/power_supply/BAT0/type", "Battery");
    wr(root, "/sys/class/power_supply/BAT0/status", "Discharging");
    wr(root, "/sys/class/power_supply/BAT0/energy_now", "36000000");
    wr(root, "/sys/class/power_supply/BAT0/energy_full", "48000000");
    wr(root, "/sys/class/power_supply/BAT0/power_now", "9000000");

    /* Intel P-core policy0 + E-core policy1 */
    for (int c = 0; c < 4; c++) {
        char p[128];
        snprintf(p, sizeof p, "/sys/devices/system/cpu/cpu%d/cpufreq/scaling_cur_freq", c);
        wr(root, p, c < 2 ? "2400000" : "1600000");
    }
    wr(root, "/sys/devices/system/cpu/cpufreq/policy0/scaling_driver", "intel_pstate");
    wr(root, "/sys/devices/system/cpu/cpufreq/policy0/scaling_available_governors", "performance powersave");
    wr(root, "/sys/devices/system/cpu/cpufreq/policy0/scaling_governor", "performance");
    wr(root, "/sys/devices/system/cpu/cpufreq/policy0/energy_performance_preference", "balance_performance");
    wr(root, "/sys/devices/system/cpu/cpufreq/policy0/energy_performance_available_preferences",
       "default performance balance_performance balance_power power");

    wr(root, "/sys/devices/system/cpu/cpufreq/policy1/scaling_driver", "intel_pstate");
    wr(root, "/sys/devices/system/cpu/cpufreq/policy1/scaling_available_governors", "performance powersave");
    wr(root, "/sys/devices/system/cpu/cpufreq/policy1/scaling_governor", "performance");
    wr(root, "/sys/devices/system/cpu/cpufreq/policy1/energy_performance_preference", "balance_performance");
    wr(root, "/sys/devices/system/cpu/cpufreq/policy1/energy_performance_available_preferences",
       "default performance balance_performance balance_power power");

    wr(root, "/sys/devices/system/cpu/intel_pstate/no_turbo", "0");

    /* Platform profile */
    wr(root, "/sys/firmware/acpi/platform_profile_choices", "low-power balanced performance");
    wr(root, "/sys/firmware/acpi/platform_profile", "balanced");

    /* Intel i915 GPU */
    wr(root, "/sys/class/drm/card0/device/power/control", "on");
    wr(root, "/sys/class/drm/card0/gt_RPn_freq_mhz", "300");
    wr(root, "/sys/class/drm/card0/gt_RP1_freq_mhz", "400");
    wr(root, "/sys/class/drm/card0/gt_RP0_freq_mhz", "1300");
    wr(root, "/sys/class/drm/card0/gt_act_freq_mhz", "650");
    wr(root, "/sys/class/drm/card0/gt_boost_freq_mhz", "1300");
    wr(root, "/sys/class/drm/card0/gt_max_freq_mhz", "1300");

    /* PCIe ASPM */
    wr(root, "/sys/module/pcie_aspm/parameters/policy", "[default] performance powersave powersupersave");

    /* RAPL, HWP dynamic boost, cpuidle */
    wr(root, "/sys/class/powercap/intel-rapl:0/constraint_0_name", "long_term");
    wr(root, "/sys/class/powercap/intel-rapl:0/constraint_0_power_limit_uw", "15000000");
    wr(root, "/sys/devices/system/cpu/intel_pstate/hwp_dynamic_boost", "0");
    wr(root, "/sys/devices/system/cpu/cpu0/cpuidle/state0/latency", "0");
    wr(root, "/sys/devices/system/cpu/cpu0/cpuidle/state0/disable", "0");

    /* PCI / NVMe / I2C + owned PCI classes (display, audio, eth) */
    wr(root, "/sys/bus/pci/devices/0000:00:14.0/class", "0x0c0330");
    wr(root, "/sys/bus/pci/devices/0000:00:14.0/power/control", "on");
    wr(root, "/sys/bus/pci/devices/0000:00:02.0/class", "0x030000");
    wr(root, "/sys/bus/pci/devices/0000:00:02.0/power/control", "on");
    wr(root, "/sys/bus/pci/devices/0000:00:1f.3/class", "0x040300");
    wr(root, "/sys/bus/pci/devices/0000:00:1f.3/power/control", "on");
    wr(root, "/sys/bus/pci/devices/0000:00:1f.6/class", "0x020000");
    wr(root, "/sys/bus/pci/devices/0000:00:1f.6/power/control", "on");
    wr(root, "/sys/class/nvme/nvme0/device/power/control", "on");
    wr(root, "/sys/bus/i2c/devices/i2c-0/power/control", "on");

    /* SATA ALPM */
    wr(root, "/sys/class/scsi_host/host0/link_power_management_policy", "max_performance");

    /* Backlights: raw intel_backlight vs firmware acpi_video0 */
    wr(root, "/sys/class/backlight/acpi_video0/type", "firmware");
    wr(root, "/sys/class/backlight/acpi_video0/max_brightness", "100");
    wr(root, "/sys/class/backlight/acpi_video0/brightness", "80");
    wr(root, "/sys/class/backlight/intel_backlight/type", "raw");
    wr(root, "/sys/class/backlight/intel_backlight/max_brightness", "1000");
    wr(root, "/sys/class/backlight/intel_backlight/brightness", "700");

    /* VM / ZRAM / Writeback / NMI */
    wr(root, "/proc/sys/vm/swappiness", "60");
    wr(root, "/proc/sys/vm/page-cluster", "3");
    wr(root, "/proc/sys/vm/vfs_cache_pressure", "100");
    wr(root, "/sys/kernel/mm/transparent_hugepage/enabled", "[always] madvise never");
    wr(root, "/proc/sys/vm/dirty_writeback_centisecs", "500");
    wr(root, "/proc/sys/vm/dirty_expire_centisecs", "3000");
    wr(root, "/proc/sys/vm/laptop_mode", "0");
    wr(root, "/proc/sys/kernel/nmi_watchdog", "1");

    /* Audio */
    wr(root, "/sys/module/snd_hda_intel/parameters/power_save", "0");
    wr(root, "/sys/module/snd_hda_intel/parameters/power_save_controller", "N");
    wr(root, "/sys/module/snd_ac97_codec/parameters/power_save", "0");

    /* USB: HID, Audio, HID-hub (excluded), Mass-storage hub + device (tuned), root hub */
    wr(root, "/sys/bus/usb/devices/usb1/bDeviceClass", "09");
    wr(root, "/sys/bus/usb/devices/usb1/power/control", "on");
    wr(root, "/sys/bus/usb/devices/1-1/bDeviceClass", "00");
    wr(root, "/sys/bus/usb/devices/1-1/1-1:1.0/bInterfaceClass", "03"); /* HID */
    wr(root, "/sys/bus/usb/devices/1-1/power/control", "on");
    wr(root, "/sys/bus/usb/devices/1-2/bDeviceClass", "00");
    wr(root, "/sys/bus/usb/devices/1-2/1-2:1.0/bInterfaceClass", "01"); /* Audio */
    wr(root, "/sys/bus/usb/devices/1-2/power/control", "on");
    wr(root, "/sys/bus/usb/devices/1-3/bDeviceClass", "09"); /* Hub with HID child */
    wr(root, "/sys/bus/usb/devices/1-3/power/control", "on");
    wr(root, "/sys/bus/usb/devices/1-3.1/bDeviceClass", "00");
    wr(root, "/sys/bus/usb/devices/1-3.1/1-3.1:1.0/bInterfaceClass", "03");
    wr(root, "/sys/bus/usb/devices/1-3.1/power/control", "on");
    wr(root, "/sys/bus/usb/devices/1-4/bDeviceClass", "09"); /* Hub with storage child */
    wr(root, "/sys/bus/usb/devices/1-4/power/control", "on");
    wr(root, "/sys/bus/usb/devices/1-4.1/bDeviceClass", "00");
    wr(root, "/sys/bus/usb/devices/1-4.1/1-4.1:1.0/bInterfaceClass", "08");
    wr(root, "/sys/bus/usb/devices/1-4.1/power/control", "on");

    /* Wi-Fi & Ethernet */
    mkd(root, "/sys/class/net/wlan0/wireless");
    wr(root, "/sys/module/iwlwifi/parameters/power_save", "0");
    wr(root, "/sys/module/iwlmvm/parameters/power_scheme", "1");
    install_fake_iw(root, "wlan0", "off");

    wr(root, "/sys/class/net/eth0/device/power/wakeup", "enabled");
    wr(root, "/sys/class/net/eth0/device/power/control", "on");
    install_fake_ethtool(root, "eth0", "g", "off");

    /* Initial sysinfo check */
    SysInfo si;
    sysinfo_read(&si);
    CHECK(si.on_battery, "intel: on_battery");
    CHECK_INT(si.bat_count, 1, "intel: bat_count");
    CHECK_INT(si.capacity, 75, "intel: capacity");
    CHECK_NEAR(si.watts, 9.0, 0.01, "intel: watts");
    CHECK_NEAR(si.hours_left, 4.0, 0.01, "intel: hours_left");
    CHECK_INT(si.ncpu, 4, "intel: ncpu");
    CHECK_STR(si.cpufreq_driver, "intel_pstate", "intel: driver");
    CHECK(si.has_zram, "intel: has_zram");
    CHECK_INT(si.gpu_freq_mhz, 650, "intel: gpu_freq_mhz");
    CHECK_INT(si.gpu_max_mhz, 1300, "intel: gpu_max_mhz");

    /* All 16 options supported */
    for (int i = 0; i < OPT_COUNT; i++)
        CHECK(opt_supported(i), "intel: opt %d supported", i);

    /* Balanced preset */
    CHECK_INT(preset_apply_name("balanced"), 0, "intel: preset balanced");
    check_file(root, "/sys/devices/system/cpu/cpufreq/policy0/scaling_governor", "powersave");
    check_file(root, "/sys/devices/system/cpu/cpufreq/policy1/scaling_governor", "powersave");
    check_file(root, "/sys/devices/system/cpu/cpufreq/policy0/energy_performance_preference", "balance_power");
    check_file(root, "/sys/devices/system/cpu/cpufreq/policy1/energy_performance_preference", "balance_power");
    check_file(root, "/sys/devices/system/cpu/intel_pstate/no_turbo", "0");
    check_file(root, "/sys/class/drm/card0/gt_boost_freq_mhz", "400");
    check_file(root, "/sys/class/drm/card0/gt_max_freq_mhz", "850");
    check_file(root, "/sys/module/pcie_aspm/parameters/policy", "powersave");
    check_file(root, "/sys/class/scsi_host/host0/link_power_management_policy", "med_power_with_dipm");
    check_file(root, "/proc/sys/vm/swappiness", "120");
    check_file(root, "/proc/sys/vm/page-cluster", "0");
    check_file(root, "/proc/sys/vm/vfs_cache_pressure", "100");
    check_file(root, "/sys/kernel/mm/transparent_hugepage/enabled", "[always] madvise never");
    check_file(root, "/sys/class/backlight/intel_backlight/brightness", "700");

    /* USB exclusion checks */
    check_file(root, "/sys/bus/usb/devices/usb1/power/control", "on");
    check_file(root, "/sys/bus/usb/devices/1-1/power/control", "on");
    check_file(root, "/sys/bus/usb/devices/1-2/power/control", "on");
    check_file(root, "/sys/bus/usb/devices/1-3/power/control", "on");
    check_file(root, "/sys/bus/usb/devices/1-3.1/power/control", "on");
    check_file(root, "/sys/bus/usb/devices/1-4/power/control", "auto");
    check_file(root, "/sys/bus/usb/devices/1-4.1/power/control", "auto");

    /* PCI ownership exclusion checks */
    check_file(root, "/sys/bus/pci/devices/0000:00:14.0/power/control", "auto");
    check_file(root, "/sys/class/nvme/nvme0/device/power/control", "auto");
    check_file(root, "/sys/bus/i2c/devices/i2c-0/power/control", "auto");
    check_file(root, "/sys/bus/pci/devices/0000:00:02.0/power/control", "on");
    check_file(root, "/sys/bus/pci/devices/0000:00:1f.6/power/control", "on");

    /* Upgrade to Max saver (note: pcie_aspm regular mock file lacks kernel token list after balanced write,
     * so we verify pcie_aspm max after restoring, and verify balanced->max upgrade on EPP/GPU/SATA/VM/ETH) */
    CHECK_INT(preset_apply_name("max"), 0, "intel: preset max");
    check_file(root, "/sys/devices/system/cpu/cpufreq/policy0/energy_performance_preference", "power");
    check_file(root, "/sys/devices/system/cpu/intel_pstate/no_turbo", "1");
    check_file(root, "/sys/firmware/acpi/platform_profile", "low-power");
    check_file(root, "/sys/class/drm/card0/gt_boost_freq_mhz", "400");
    check_file(root, "/sys/class/drm/card0/gt_max_freq_mhz", "400");
    check_file(root, "/sys/class/scsi_host/host0/link_power_management_policy", "min_power_with_partial");
    check_file(root, "/proc/sys/vm/swappiness", "150");
    check_file(root, "/proc/sys/vm/page-cluster", "0");
    check_file(root, "/sys/kernel/mm/transparent_hugepage/enabled", "madvise");
    check_file(root, "/proc/sys/vm/dirty_writeback_centisecs", "6000");
    check_file(root, "/proc/sys/vm/dirty_expire_centisecs", "6000");
    check_file(root, "/proc/sys/vm/laptop_mode", "5");
    check_file(root, "/proc/sys/kernel/nmi_watchdog", "0");
    check_file(root, "/sys/module/snd_hda_intel/parameters/power_save", "1");
    check_file(root, "/sys/module/snd_hda_intel/parameters/power_save_controller", "Y");
    check_file(root, "/sys/module/snd_ac97_codec/parameters/power_save", "1");
    check_file(root, "/sys/bus/pci/devices/0000:00:1f.3/power/control", "auto");

    /* Backlight raw vs acpi_video0 + dim_only */
    check_file(root, "/sys/class/backlight/intel_backlight/brightness", "400");
    check_file(root, "/sys/class/backlight/acpi_video0/brightness", "80");

    /* dim_only=true must NOT brighten when target (80% = 800) > current (400) */
    core_set_dim_only(true);
    core_set_brightness(80);
    CHECK_INT(opt_set_level(OPT_BRIGHTNESS, OPT_LEVEL_MAX), 0, "intel: dim_only no brighten");
    check_file(root, "/sys/class/backlight/intel_backlight/brightness", "400");

    /* Wi-Fi & Eth tools */
    check_file(root, "/sys/module/iwlwifi/parameters/power_save", "1");
    check_file(root, "/sys/module/iwlmvm/parameters/power_scheme", "3");
    check_file(root, "/tmp/iw_wlan0", "on");
    check_file(root, "/sys/class/net/eth0/device/power/wakeup", "disabled");
    check_file(root, "/sys/class/net/eth0/device/power/control", "auto");
    check_file(root, "/tmp/et_wol_eth0", "d");
    check_file(root, "/tmp/et_eee_eth0", "on");

    /* Full restore_all() restores every original byte */
    int restored = restore_all();
    CHECK(restored > 0, "intel: restored entries (%d)", restored);
    CHECK(!profile_active(), "intel: profile inactive after restore");
    CHECK(!file_exists(root, "/run/powertune.state"), "intel: state file removed");

    check_file(root, "/sys/devices/system/cpu/cpufreq/policy0/scaling_governor", "performance");
    check_file(root, "/sys/devices/system/cpu/cpufreq/policy1/scaling_governor", "performance");
    check_file(root, "/sys/devices/system/cpu/cpufreq/policy0/energy_performance_preference", "balance_performance");
    check_file(root, "/sys/devices/system/cpu/cpufreq/policy1/energy_performance_preference", "balance_performance");
    check_file(root, "/sys/devices/system/cpu/intel_pstate/no_turbo", "0");
    check_file(root, "/sys/firmware/acpi/platform_profile", "balanced");
    check_file(root, "/sys/class/drm/card0/device/power/control", "on");
    check_file(root, "/sys/class/drm/card0/gt_boost_freq_mhz", "1300");
    check_file(root, "/sys/class/drm/card0/gt_max_freq_mhz", "1300");
    check_file(root, "/sys/module/pcie_aspm/parameters/policy", "[default] performance powersave powersupersave");
    check_file(root, "/sys/bus/pci/devices/0000:00:14.0/power/control", "on");
    check_file(root, "/sys/class/nvme/nvme0/device/power/control", "on");
    check_file(root, "/sys/bus/i2c/devices/i2c-0/power/control", "on");
    check_file(root, "/sys/class/scsi_host/host0/link_power_management_policy", "max_performance");
    check_file(root, "/sys/class/backlight/intel_backlight/brightness", "700");
    check_file(root, "/sys/class/backlight/acpi_video0/brightness", "80");
    check_file(root, "/proc/sys/vm/swappiness", "60");
    check_file(root, "/proc/sys/vm/page-cluster", "3");
    check_file(root, "/sys/kernel/mm/transparent_hugepage/enabled", "[always] madvise never");
    check_file(root, "/proc/sys/vm/dirty_writeback_centisecs", "500");
    check_file(root, "/proc/sys/vm/dirty_expire_centisecs", "3000");
    check_file(root, "/proc/sys/vm/laptop_mode", "0");
    check_file(root, "/proc/sys/kernel/nmi_watchdog", "1");
    check_file(root, "/sys/module/snd_hda_intel/parameters/power_save", "0");
    check_file(root, "/sys/module/snd_hda_intel/parameters/power_save_controller", "N");
    check_file(root, "/sys/module/snd_ac97_codec/parameters/power_save", "0");
    check_file(root, "/sys/bus/pci/devices/0000:00:1f.3/power/control", "on");
    check_file(root, "/sys/bus/usb/devices/1-4/power/control", "on");
    check_file(root, "/sys/bus/usb/devices/1-4.1/power/control", "on");
    check_file(root, "/sys/module/iwlwifi/parameters/power_save", "0");
    check_file(root, "/sys/module/iwlmvm/parameters/power_scheme", "1");
    check_file(root, "/tmp/iw_wlan0", "off");
    check_file(root, "/sys/class/net/eth0/device/power/wakeup", "enabled");
    check_file(root, "/sys/class/net/eth0/device/power/control", "on");
    check_file(root, "/tmp/et_wol_eth0", "g");
    check_file(root, "/tmp/et_eee_eth0", "off");

    /* Fresh apply of Max saver verifies pcie_aspm powersupersave directly */
    CHECK_INT(preset_apply_name("max"), 0, "intel: fresh preset max");
    check_file(root, "/sys/module/pcie_aspm/parameters/policy", "powersupersave");
    CHECK(restore_all() > 0, "intel: second restore");
    check_file(root, "/sys/module/pcie_aspm/parameters/policy", "[default] performance powersave powersupersave");

    rm_rf(root);
}

/* ---------- Test 2: Device 2 — AMD Laptop ---------- */

static void test_device2_amd_laptop(void)
{
    char root[256];
    mk_root(root, sizeof root, "amd");
    reset_core_defaults();
    core_set_root(root);

    setup_common_proc(root, 16000000, 10000000, false, true);

    /* Charge-only battery with negative current_now */
    wr(root, "/sys/class/power_supply/ADP0/type", "Mains");
    wr(root, "/sys/class/power_supply/ADP0/online", "0");
    wr(root, "/sys/class/power_supply/BAT0/type", "Battery");
    wr(root, "/sys/class/power_supply/BAT0/status", "Discharging");
    wr(root, "/sys/class/power_supply/BAT0/charge_now", "2500000");
    wr(root, "/sys/class/power_supply/BAT0/charge_full", "5000000");
    wr(root, "/sys/class/power_supply/BAT0/voltage_now", "12000000");
    wr(root, "/sys/class/power_supply/BAT0/current_now", "-1000000");

    /* amd_pstate passive + acpi-cpufreq style governors + EPB fallback + boost */
    wr(root, "/sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq", "1400000");
    wr(root, "/sys/devices/system/cpu/cpu1/cpufreq/scaling_cur_freq", "1400000");
    wr(root, "/sys/devices/system/cpu/cpu0/power/energy_perf_bias", "6");
    wr(root, "/sys/devices/system/cpu/cpu1/power/energy_perf_bias", "6");

    wr(root, "/sys/devices/system/cpu/cpufreq/policy0/scaling_driver", "amd-pstate");
    wr(root, "/sys/devices/system/cpu/cpufreq/policy0/scaling_available_governors",
       "conservative ondemand userspace powersave performance schedutil");
    wr(root, "/sys/devices/system/cpu/cpufreq/policy0/scaling_governor", "performance");
    wr(root, "/sys/devices/system/cpu/cpufreq/policy0/boost", "1");
    wr(root, "/sys/devices/system/cpu/cpufreq/boost", "1");

    /* amdgpu */
    wr(root, "/sys/class/drm/card0/device/power/control", "on");
    wr(root, "/sys/class/drm/card0/device/power_dpm_force_performance_level", "high");
    wr(root, "/sys/class/drm/card0/device/power_dpm_state", "performance");

    /* Disk-swap VM */
    wr(root, "/proc/sys/vm/swappiness", "60");
    wr(root, "/proc/sys/vm/vfs_cache_pressure", "100");

    SysInfo si;
    sysinfo_read(&si);
    CHECK(si.has_battery, "amd: has_battery");
    CHECK(si.on_battery, "amd: on_battery");
    CHECK_INT(si.capacity, 50, "amd: capacity from charge_now/charge_full");
    CHECK_NEAR(si.watts, 12.0, 0.01, "amd: positive watts from negative current_now");
    CHECK_NEAR(si.hours_left, 2.5, 0.01, "amd: hours_left > 0");
    CHECK_STR(si.epp, "epb:6", "amd: epb telemetry");
    CHECK_STR(si.turbo, "on", "amd: boost telemetry");

    /* Balanced */
    CHECK_INT(opt_set_level(OPT_CPU_GOV, OPT_LEVEL_BALANCED), 0, "amd: gov");
    check_file(root, "/sys/devices/system/cpu/cpufreq/policy0/scaling_governor", "schedutil");

    CHECK_INT(opt_set_level(OPT_EPP, OPT_LEVEL_BALANCED), 0, "amd: epb balanced");
    check_file(root, "/sys/devices/system/cpu/cpu0/power/energy_perf_bias", "8");
    check_file(root, "/sys/devices/system/cpu/cpu1/power/energy_perf_bias", "8");

    CHECK_INT(opt_set_level(OPT_GPU_PM, OPT_LEVEL_BALANCED), 0, "amd: gpu balanced");
    check_file(root, "/sys/class/drm/card0/device/power_dpm_force_performance_level", "auto");
    check_file(root, "/sys/class/drm/card0/device/power_dpm_state", "battery");

    CHECK_INT(opt_set_level(OPT_VM_MEM, OPT_LEVEL_BALANCED), 0, "amd: disk swap vm");
    check_file(root, "/proc/sys/vm/swappiness", "10");
    check_file(root, "/proc/sys/vm/vfs_cache_pressure", "50");

    /* Max */
    CHECK_INT(opt_set_level(OPT_EPP, OPT_LEVEL_MAX), 0, "amd: epb max");
    check_file(root, "/sys/devices/system/cpu/cpu0/power/energy_perf_bias", "15");
    CHECK_INT(opt_set_level(OPT_TURBO, OPT_LEVEL_MAX), 0, "amd: boost off");
    check_file(root, "/sys/devices/system/cpu/cpufreq/boost", "0");
    check_file(root, "/sys/devices/system/cpu/cpufreq/policy0/boost", "0");
    CHECK_INT(opt_set_level(OPT_GPU_PM, OPT_LEVEL_MAX), 0, "amd: gpu max");
    check_file(root, "/sys/class/drm/card0/device/power_dpm_force_performance_level", "low");
    check_file(root, "/sys/class/drm/card0/device/power_dpm_state", "battery");

    restore_all();
    check_file(root, "/sys/devices/system/cpu/cpufreq/policy0/scaling_governor", "performance");
    check_file(root, "/sys/devices/system/cpu/cpu0/power/energy_perf_bias", "6");
    check_file(root, "/sys/devices/system/cpu/cpufreq/boost", "1");
    check_file(root, "/sys/devices/system/cpu/cpufreq/policy0/boost", "1");
    check_file(root, "/sys/class/drm/card0/device/power_dpm_force_performance_level", "high");
    check_file(root, "/sys/class/drm/card0/device/power_dpm_state", "performance");
    check_file(root, "/proc/sys/vm/swappiness", "60");
    check_file(root, "/proc/sys/vm/vfs_cache_pressure", "100");

    rm_rf(root);
}

/* ---------- Test 3: Device 3 — Dual-Battery ThinkPad + HID Mouse ---------- */

static void test_device3_dual_battery_thinkpad(void)
{
    char root[256];
    mk_root(root, sizeof root, "thinkpad");
    reset_core_defaults();
    core_set_root(root);

    setup_common_proc(root, 16000000, 12000000, false, false);

    wr(root, "/sys/class/power_supply/AC/type", "Mains");
    wr(root, "/sys/class/power_supply/AC/online", "0");

    /* BAT0: 20/40 Wh = 50%, 10 W */
    wr(root, "/sys/class/power_supply/BAT0/type", "Battery");
    wr(root, "/sys/class/power_supply/BAT0/status", "Discharging");
    wr(root, "/sys/class/power_supply/BAT0/energy_now", "20000000");
    wr(root, "/sys/class/power_supply/BAT0/energy_full", "40000000");
    wr(root, "/sys/class/power_supply/BAT0/power_now", "10000000");
    wr(root, "/sys/class/power_supply/BAT0/capacity", "50");

    /* BAT1: 40/60 Wh = 66.7%, 5 W */
    wr(root, "/sys/class/power_supply/BAT1/type", "Battery");
    wr(root, "/sys/class/power_supply/BAT1/status", "Discharging");
    wr(root, "/sys/class/power_supply/BAT1/energy_now", "40000000");
    wr(root, "/sys/class/power_supply/BAT1/energy_full", "60000000");
    wr(root, "/sys/class/power_supply/BAT1/power_now", "5000000");
    wr(root, "/sys/class/power_supply/BAT1/capacity", "67");

    /* Wireless HID mouse battery: MUST be ignored because scope=Device */
    wr(root, "/sys/class/power_supply/hidpp_battery_0/type", "Battery");
    wr(root, "/sys/class/power_supply/hidpp_battery_0/scope", "Device");
    wr(root, "/sys/class/power_supply/hidpp_battery_0/status", "Discharging");
    wr(root, "/sys/class/power_supply/hidpp_battery_0/capacity", "10");
    wr(root, "/sys/class/power_supply/hidpp_battery_0/energy_now", "1000000");
    wr(root, "/sys/class/power_supply/hidpp_battery_0/energy_full", "10000000");
    wr(root, "/sys/class/power_supply/hidpp_battery_0/power_now", "5000000");

    SysInfo si;
    sysinfo_read(&si);
    CHECK(si.has_battery, "thinkpad: has_battery");
    CHECK(si.on_battery, "thinkpad: on_battery when AC online=0");
    CHECK(on_battery(), "thinkpad: on_battery() true");
    CHECK_INT(si.bat_count, 2, "thinkpad: bat_count == 2 (scope=Device skipped)");
    CHECK_INT(si.capacity, 60, "thinkpad: weighted capacity (60/100 Wh = 60%)");
    CHECK_NEAR(si.watts, 15.0, 0.01, "thinkpad: aggregated watts");
    CHECK_NEAR(si.hours_left, 4.0, 0.01, "thinkpad: aggregated hours_left");

    wr(root, "/sys/class/power_supply/AC/online", "1");
    CHECK(!on_battery(), "thinkpad: on_battery() false when AC online=1");
    sysinfo_read(&si);
    CHECK(!si.on_battery, "thinkpad: sysinfo on_battery false when AC online=1");

    rm_rf(root);
}

/* ---------- Test 4: Device 4 — ARM64 / Apple Silicon style ---------- */

static void test_device4_arm64_apple_silicon(void)
{
    char root[256];
    mk_root(root, sizeof root, "arm64");
    reset_core_defaults();
    core_set_root(root);

    setup_common_proc(root, 16000000, 11000000, true, false);

    /* USB-C PD AC online=1 + battery */
    wr(root, "/sys/class/power_supply/macsmc-ac/type", "USB_PD");
    wr(root, "/sys/class/power_supply/macsmc-ac/online", "1");
    wr(root, "/sys/class/power_supply/macsmc-battery/type", "Battery");
    wr(root, "/sys/class/power_supply/macsmc-battery/status", "Charging");
    wr(root, "/sys/class/power_supply/macsmc-battery/capacity", "82");

    /* scmi-cpufreq, NO epp, NO nmi_watchdog, NO platform_profile, NO pcie_aspm, NO sata */
    wr(root, "/sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq", "1200000");
    wr(root, "/sys/devices/system/cpu/cpufreq/policy0/scaling_driver", "scmi-cpufreq");
    wr(root, "/sys/devices/system/cpu/cpufreq/policy0/scaling_available_governors",
       "conservative ondemand userspace powersave performance schedutil");
    wr(root, "/sys/devices/system/cpu/cpufreq/policy0/scaling_governor", "performance");
    wr(root, "/sys/devices/system/cpu/cpufreq/policy1/scaling_driver", "scmi-cpufreq");
    wr(root, "/sys/devices/system/cpu/cpufreq/policy1/scaling_available_governors",
       "ondemand performance");
    wr(root, "/sys/devices/system/cpu/cpufreq/policy1/scaling_governor", "performance");

    wr(root, "/proc/sys/vm/swappiness", "60");
    wr(root, "/proc/sys/vm/page-cluster", "3");

    /* nmcli-only Wi-Fi fallback (no iw installed) */
    mkd(root, "/sys/class/net/wlan0/wireless");
    install_fake_nmcli(root, "wlan0", "HomeNet", "uuid-1234-5678", "2");

    SysInfo si;
    sysinfo_read(&si);
    CHECK(!si.on_battery, "arm64: USB_PD online=1 detects AC");
    CHECK_STR(si.ac_source, "USB_PD", "arm64: ac_source USB_PD");
    CHECK(!on_battery(), "arm64: on_battery() false with USB_PD online=1");

    wr(root, "/sys/class/power_supply/macsmc-ac/online", "0");
    CHECK(on_battery(), "arm64: on_battery() true with USB_PD online=0");

    /* Unavailable options check */
    CHECK_INT(opt_status(OPT_EPP), OPT_STATUS_UNAVAILABLE, "arm64: EPP unavailable");
    CHECK_INT(opt_status(OPT_TURBO), OPT_STATUS_UNAVAILABLE, "arm64: TURBO unavailable");
    CHECK_INT(opt_status(OPT_PLATFORM), OPT_STATUS_UNAVAILABLE, "arm64: PLATFORM unavailable");
    CHECK_INT(opt_status(OPT_PCIE_ASPM), OPT_STATUS_UNAVAILABLE, "arm64: ASPM unavailable");
    CHECK_INT(opt_status(OPT_SATA_ALPM), OPT_STATUS_UNAVAILABLE, "arm64: SATA unavailable");
    CHECK_INT(opt_status(OPT_BRIGHTNESS), OPT_STATUS_UNAVAILABLE, "arm64: BRIGHTNESS unavailable");
    CHECK_INT(opt_status(OPT_NMI), OPT_STATUS_UNAVAILABLE, "arm64: NMI unavailable");
    CHECK_INT(opt_status(OPT_AUDIO), OPT_STATUS_UNAVAILABLE, "arm64: AUDIO unavailable");
    CHECK_INT(opt_status(OPT_ETH_PM), OPT_STATUS_UNAVAILABLE, "arm64: ETH_PM unavailable");

    /* Apply Max saver succeeds cleanly without failing on missing knobs */
    CHECK_INT(preset_apply_name("max"), 0, "arm64: preset max succeeds");
    CHECK_STR(core_last_error(), "", "arm64: no error");
    check_file(root, "/sys/devices/system/cpu/cpufreq/policy0/scaling_governor", "schedutil");
    check_file(root, "/sys/devices/system/cpu/cpufreq/policy1/scaling_governor", "ondemand");
    check_file(root, "/tmp/nm_ps", "3");
    CHECK_INT(opt_status(OPT_WIFI), OPT_STATUS_ON, "arm64: WIFI on via nmcli");
    CHECK_INT(opt_status(OPT_EPP), OPT_STATUS_UNAVAILABLE, "arm64: EPP still unavailable");

    restore_all();
    check_file(root, "/sys/devices/system/cpu/cpufreq/policy0/scaling_governor", "performance");
    check_file(root, "/sys/devices/system/cpu/cpufreq/policy1/scaling_governor", "performance");
    check_file(root, "/tmp/nm_ps", "2");

    rm_rf(root);
}

/* ---------- Test 5: Device 5 — Desktop / Mini-PC ---------- */

static void test_device5_desktop_minipc(void)
{
    char root[256];
    mk_root(root, sizeof root, "desktop");
    reset_core_defaults();
    core_set_root(root);

    setup_common_proc(root, 32000000, 28000000, false, false);
    mkd(root, "/sys/class/power_supply");
    wr(root, "/sys/class/net/enp3s0/device/power/wakeup", "enabled");
    wr(root, "/sys/class/net/enp3s0/device/power/control", "on");
    install_fake_ethtool(root, "enp3s0", "g", "off");

    SysInfo si;
    sysinfo_read(&si);
    CHECK(!si.has_battery, "desktop: has_battery false");
    CHECK(!si.on_battery, "desktop: on_battery false");
    CHECK(!on_battery(), "desktop: on_battery() false");
    CHECK_INT(opt_status(OPT_BRIGHTNESS), OPT_STATUS_UNAVAILABLE, "desktop: brightness unavailable");
    CHECK_INT(opt_status(OPT_ETH_PM), OPT_STATUS_OFF, "desktop: eth_pm available");

    CHECK_INT(opt_set(OPT_ETH_PM, true), 0, "desktop: eth_pm on");
    check_file(root, "/sys/class/net/enp3s0/device/power/wakeup", "disabled");
    check_file(root, "/sys/class/net/enp3s0/device/power/control", "auto");
    check_file(root, "/tmp/et_wol_enp3s0", "d");
    check_file(root, "/tmp/et_eee_enp3s0", "on");

    restore_all();
    check_file(root, "/sys/class/net/enp3s0/device/power/wakeup", "enabled");
    check_file(root, "/sys/class/net/enp3s0/device/power/control", "on");
    check_file(root, "/tmp/et_wol_enp3s0", "g");
    check_file(root, "/tmp/et_eee_enp3s0", "off");

    rm_rf(root);
}

/* ---------- Test 6: State v2, Escaping & boot_id ---------- */

static void test_state_v2_escaping_and_boot_id(void)
{
    char root[256];
    mk_root(root, sizeof root, "escape");
    reset_core_defaults();
    core_set_root(root);

    setup_common_proc(root, 8000000, 6000000, false, false);
    /* Special characters (\t, \n, \\) inside sysfs original value */
    const char *tricky = "alpha\tbeta\ngamma\\delta";
    wr_raw(root, "/sys/module/pcie_aspm/parameters/policy", tricky);
    /* Wait: pcie_aspm checks has_token(policies, "powersave"). Add [powersave] */
    const char *tricky_aspm = "alpha\tbeta\ngamma\\delta [default] powersave";
    wr_raw(root, "/sys/module/pcie_aspm/parameters/policy", tricky_aspm);

    CHECK_INT(opt_set_level(OPT_PCIE_ASPM, OPT_LEVEL_BALANCED), 0, "escape: enable pcie_aspm");
    check_file(root, "/sys/module/pcie_aspm/parameters/policy", "powersave");

    /* Verify state file is v2 and escapes \t, \n, \\ */
    char state_buf[2048];
    rd_trimmed(root, "/run/powertune.state", state_buf, sizeof state_buf);
    CHECK(strstr(state_buf, "#powertune-state-v2") != NULL, "escape: state v2 header");
    CHECK(strstr(state_buf, "alpha\\tbeta\\ngamma\\\\delta") != NULL, "escape: escaped sequences in state");

    /* Reload state from disk and restore -> exact original bytes restored */
    state_load();
    CHECK(opt_is_on(OPT_PCIE_ASPM), "escape: active after state_load");
    CHECK_INT(restore_all(), 1, "escape: restore_all returns 1");

    char full[1024], got[256];
    snprintf(full, sizeof full, "%s/sys/module/pcie_aspm/parameters/policy", root);
    FILE *f = fopen(full, "r");
    size_t r = fread(got, 1, sizeof got - 1, f);
    fclose(f);
    got[r] = '\0';
    CHECK_STR(got, tricky_aspm, "escape: exact round-trip of \\t \\n \\\\");

    /* boot_id mismatch invalidates stale state */
    wr_raw(root, "/sys/module/pcie_aspm/parameters/policy", "[default] powersave");
    CHECK_INT(opt_set(OPT_PCIE_ASPM, true), 0, "boot_id: enable");
    wr(root, "/proc/sys/kernel/random/boot_id", "99999999-9999-9999-9999-999999999999");
    state_load();
    CHECK(!opt_is_on(OPT_PCIE_ASPM), "boot_id: mismatch clears stale state");

    rm_rf(root);
}

/* ---------- Test 7: Partial Failure & Hotplug ENOENT ---------- */

static void test_partial_failure_and_hotplug(void)
{
    char root[256];
    mk_root(root, sizeof root, "fail");
    reset_core_defaults();
    core_set_root(root);

    setup_common_proc(root, 8000000, 6000000, false, false);

    /* 1. Failed write (read-only nmi_watchdog): does NOT record entry or mark option on */
    wr_mode(root, "/proc/sys/kernel/nmi_watchdog", "1\n", 0444);
    opt_set(OPT_NMI, true);
    CHECK(!opt_is_on(OPT_NMI), "fail: read-only knob not recorded");
    CHECK(!file_exists(root, "/run/powertune.state"), "fail: no state file for unrecorded write");

    /* 2. Failed tool write (iw returns 1): does NOT record entry, sets opt_partial / error */
    mkd(root, "/sys/class/net/wlan0/wireless");
    install_fake_iw(root, "wlan0", "off");
    wr(root, "/tmp/iw_fail", "1");
    CHECK(opt_set(OPT_WIFI, true) < 0, "fail: iw failure returns -1");
    CHECK(!opt_is_on(OPT_WIFI), "fail: iw failure does not record entry");
    CHECK(core_last_error()[0] != '\0', "fail: last_error populated");
    char rm_fail[512];
    snprintf(rm_fail, sizeof rm_fail, "%s/tmp/iw_fail", root);
    unlink(rm_fail);

    /* 3. Failed restore retains entry, then succeeds when writable again */
    wr_mode(root, "/proc/sys/kernel/nmi_watchdog", "1\n", 0644);
    CHECK_INT(opt_set(OPT_NMI, true), 0, "restore-fail: enable nmi");
    check_file(root, "/proc/sys/kernel/nmi_watchdog", "0");

    char nmi_full[512];
    snprintf(nmi_full, sizeof nmi_full, "%s/proc/sys/kernel/nmi_watchdog", root);
    chmod(nmi_full, 0444);
    CHECK_INT(restore_all(), 0, "restore-fail: 0 restored while read-only");
    CHECK(opt_is_on(OPT_NMI), "restore-fail: entry retained");
    CHECK_INT(opt_status(OPT_NMI), OPT_STATUS_PARTIAL, "restore-fail: status PARTIAL");
    CHECK(file_exists(root, "/run/powertune.state"), "restore-fail: state retained");

    chmod(nmi_full, 0644);
    CHECK_INT(restore_all(), 1, "restore-fail: succeeds once writable");
    check_file(root, "/proc/sys/kernel/nmi_watchdog", "1");
    CHECK(!opt_is_on(OPT_NMI), "restore-fail: cleared after restore");

    /* 4. Hot-unplugged USB device (ENOENT) drops cleanly on restore_all() */
    wr(root, "/sys/bus/usb/devices/1-9/bDeviceClass", "00");
    wr(root, "/sys/bus/usb/devices/1-9/power/control", "on");
    CHECK_INT(opt_set(OPT_USB, true), 0, "hotplug-enoent: enable usb");
    check_file(root, "/sys/bus/usb/devices/1-9/power/control", "auto");

    char usb_dir[512];
    snprintf(usb_dir, sizeof usb_dir, "%s/sys/bus/usb/devices/1-9", root);
    rm_rf(usb_dir);

    CHECK_INT(restore_all(), 1, "hotplug-enoent: dropped cleanly");
    CHECK_STR(core_last_error(), "", "hotplug-enoent: no error");
    CHECK(!file_exists(root, "/run/powertune.state"), "hotplug-enoent: state cleaned");

    rm_rf(root);
}

/* ---------- Test 8: core_reapply_active() ---------- */

static void test_reapply_active(void)
{
    char root[256];
    mk_root(root, sizeof root, "reapply");
    reset_core_defaults();
    core_set_root(root);

    setup_common_proc(root, 8000000, 6000000, false, false);
    wr(root, "/sys/bus/usb/devices/1-1/bDeviceClass", "00");
    wr(root, "/sys/bus/usb/devices/1-1/power/control", "on");
    wr(root, "/sys/class/net/eth0/device/power/wakeup", "enabled");
    wr(root, "/sys/class/net/eth0/device/power/control", "on");

    CHECK_INT(opt_set_level(OPT_USB, OPT_LEVEL_MAX), 0, "reapply: enable usb");
    CHECK_INT(opt_set_level(OPT_ETH_PM, OPT_LEVEL_BALANCED), 0, "reapply: enable eth");

    /* Hotplug a new USB device + new Ethernet NIC */
    wr(root, "/sys/bus/usb/devices/1-2/bDeviceClass", "00");
    wr(root, "/sys/bus/usb/devices/1-2/power/control", "on");
    wr(root, "/sys/class/net/eth1/device/power/wakeup", "enabled");
    wr(root, "/sys/class/net/eth1/device/power/control", "on");

    CHECK_INT(core_reapply_active(), 0, "reapply: core_reapply_active succeeds");
    check_file(root, "/sys/bus/usb/devices/1-2/power/control", "auto");
    check_file(root, "/sys/class/net/eth1/device/power/wakeup", "disabled");
    check_file(root, "/sys/class/net/eth1/device/power/control", "auto");

    restore_all();
    check_file(root, "/sys/bus/usb/devices/1-1/power/control", "on");
    check_file(root, "/sys/bus/usb/devices/1-2/power/control", "on");
    check_file(root, "/sys/class/net/eth1/device/power/wakeup", "enabled");
    check_file(root, "/sys/class/net/eth1/device/power/control", "on");

    rm_rf(root);
}

/* ---------- Test 9: core_trim_memory() ---------- */

static void test_trim_memory(void)
{
    char root[256];
    mk_root(root, sizeof root, "trim");
    reset_core_defaults();
    core_set_root(root);

    /* 1. Healthy RAM + low PSI -> skipped */
    setup_common_proc(root, 16000000, 10000000, false, false);
    wr(root, "/proc/sys/vm/drop_caches", "0");
    wr(root, "/proc/sys/vm/compact_memory", "0");

    TrimResult tr;
    CHECK_INT(core_trim_memory(false, &tr), 0, "trim: healthy returns 0");
    CHECK(tr.skipped, "trim: healthy skipped");
    check_file(root, "/proc/sys/vm/drop_caches", "0");

    /* 2. Low available RAM (< 25%) -> drops + compacts */
    setup_common_proc(root, 16000000, 2000000, false, false);
    CHECK_INT(core_trim_memory(false, &tr), 0, "trim: low ram returns 0");
    CHECK(!tr.skipped, "trim: low ram not skipped");
    CHECK(tr.compacted, "trim: low ram compacted");
    check_file(root, "/proc/sys/vm/drop_caches", "1");
    check_file(root, "/proc/sys/vm/compact_memory", "1");

    /* 3. Healthy RAM + high PSI -> trims */
    setup_common_proc(root, 16000000, 10000000, false, false);
    wr_raw(root, "/proc/pressure/memory",
           "some avg10=7.50 avg60=3.00 avg300=1.00 total=5000\n"
           "full avg10=1.50 avg60=0.50 avg300=0.10 total=1000\n");
    wr(root, "/proc/sys/vm/drop_caches", "0");
    wr(root, "/proc/sys/vm/compact_memory", "0");
    CHECK_INT(core_trim_memory(false, &tr), 0, "trim: high PSI returns 0");
    CHECK(!tr.skipped, "trim: high PSI not skipped");
    check_file(root, "/proc/sys/vm/drop_caches", "1");

    /* 4. Healthy RAM + low PSI + force=true -> trims */
    setup_common_proc(root, 16000000, 12000000, false, false);
    wr(root, "/proc/sys/vm/drop_caches", "0");
    CHECK_INT(core_trim_memory(true, &tr), 0, "trim: forced returns 0");
    CHECK(!tr.skipped, "trim: forced not skipped");
    check_file(root, "/proc/sys/vm/drop_caches", "1");

    rm_rf(root);
}

/* ---------- Test 10: core_detect_conflicts() ---------- */

static void test_detect_conflicts(void)
{
    char root[256];
    mk_root(root, sizeof root, "conflicts");
    reset_core_defaults();
    core_set_root(root);

    AuditConflict out[8];
    CHECK_INT(core_detect_conflicts(out, 8), 0, "conflicts: none initially");

    /* systemd marks running units with a dangling symlink; it must still count */
    {
        char link[512];
        mkd(root, "/run/systemd/units");
        snprintf(link, sizeof link, "%s/run/systemd/units/invocation:power-profiles-daemon.service",
                 root);
        CHECK_INT(symlink("0123456789abcdef", link), 0, "conflicts: create dangling symlink");
        CHECK_INT(core_detect_conflicts(out, 8), 1, "conflicts: dangling invocation symlink = ppd");
        CHECK_STR(out[0].service, "power-profiles-daemon", "conflicts: symlink detected as ppd");
        unlink(link);
    }

    wr(root, "/run/tlp/lock", "123");
    wr(root, "/run/power-profiles-daemon.pid", "456");

    int n = core_detect_conflicts(out, 8);
    CHECK_INT(n, 2, "conflicts: detects tlp and ppd");
    CHECK_STR(out[0].service, "tlp", "conflicts[0] is tlp");
    CHECK_STR(out[1].service, "power-profiles-daemon", "conflicts[1] is ppd");

    rm_rf(root);
}

/* ---------- Performance / Ultra presets and levels ---------- */

static void setup_perf_laptop(const char *root)
{
    setup_common_proc(root, 16777216, 12582912, false, true);
    wr(root, "/sys/class/power_supply/AC/type", "Mains");
    wr(root, "/sys/class/power_supply/AC/online", "1");

    for (int pol = 0; pol < 2; pol++) {
        char p[160];
#define POL(f) (snprintf(p, sizeof p, "/sys/devices/system/cpu/cpufreq/policy%d/" f, pol), p)
        wr(root, POL("scaling_driver"), "intel_pstate");
        wr(root, POL("scaling_available_governors"), "performance powersave");
        wr(root, POL("scaling_governor"), "powersave");
        wr(root, POL("energy_performance_preference"), "balance_performance");
        wr(root, POL("energy_performance_available_preferences"),
           "default performance balance_performance balance_power power");
        wr(root, POL("base_frequency"), "1300000");
        wr(root, POL("scaling_min_freq"), "400000");
#undef POL
    }
    wr(root, "/sys/devices/system/cpu/intel_pstate/no_turbo", "1");
    wr(root, "/sys/devices/system/cpu/intel_pstate/hwp_dynamic_boost", "0");

    wr(root, "/sys/firmware/acpi/platform_profile_choices", "cool quiet balanced performance");
    wr(root, "/sys/firmware/acpi/platform_profile", "cool");

    wr(root, "/sys/class/drm/card1/device/power/control", "auto");
    wr(root, "/sys/class/drm/card1/gt_RPn_freq_mhz", "100");
    wr(root, "/sys/class/drm/card1/gt_RP1_freq_mhz", "400");
    wr(root, "/sys/class/drm/card1/gt_RP0_freq_mhz", "1200");
    wr(root, "/sys/class/drm/card1/gt_boost_freq_mhz", "750");
    wr(root, "/sys/class/drm/card1/gt_max_freq_mhz", "750");
    wr(root, "/sys/class/drm/card1/gt_min_freq_mhz", "100");

    wr(root, "/sys/module/pcie_aspm/parameters/policy", "[default] performance powersave powersupersave");
    wr(root, "/sys/class/scsi_host/host0/link_power_management_policy", "med_power_with_dipm");
    wr(root, "/sys/bus/pci/devices/0000:00:14.0/class", "0x0c0330");
    wr(root, "/sys/bus/pci/devices/0000:00:14.0/power/control", "auto");
    wr(root, "/sys/bus/usb/devices/1-1/bDeviceClass", "00");
    wr(root, "/sys/bus/usb/devices/1-1/1-1:1.0/bInterfaceClass", "03"); /* HID */
    wr(root, "/sys/bus/usb/devices/1-1/power/control", "auto");
    wr(root, "/sys/kernel/mm/transparent_hugepage/enabled", "always [madvise] never");
    wr(root, "/proc/sys/vm/swappiness", "60");
    wr(root, "/proc/sys/kernel/nmi_watchdog", "1");
    wr(root, "/proc/sys/vm/laptop_mode", "0");
    wr(root, "/sys/module/snd_hda_intel/parameters/power_save", "1");
    wr(root, "/sys/module/snd_hda_intel/parameters/power_save_controller", "Y");

    /* RAPL: PL1 8 W, PL2 25 W (max 40 W); MSR zone PL1 already above PL2 */
    wr(root, "/sys/class/powercap/intel-rapl-mmio:0/constraint_0_name", "long_term");
    wr(root, "/sys/class/powercap/intel-rapl-mmio:0/constraint_0_power_limit_uw", "8000000");
    wr(root, "/sys/class/powercap/intel-rapl-mmio:0/constraint_1_name", "short_term");
    wr(root, "/sys/class/powercap/intel-rapl-mmio:0/constraint_1_power_limit_uw", "25000000");
    wr(root, "/sys/class/powercap/intel-rapl-mmio:0/constraint_1_max_power_uw", "40000000");
    wr(root, "/sys/class/powercap/intel-rapl:0/constraint_0_name", "long_term");
    wr(root, "/sys/class/powercap/intel-rapl:0/constraint_0_power_limit_uw", "200000000");
    wr(root, "/sys/class/powercap/intel-rapl:0/constraint_1_name", "short_term");
    wr(root, "/sys/class/powercap/intel-rapl:0/constraint_1_power_limit_uw", "39000000");
    /* sub-zone must be ignored */
    wr(root, "/sys/class/powercap/intel-rapl:0:0/constraint_0_name", "long_term");
    wr(root, "/sys/class/powercap/intel-rapl:0:0/constraint_0_power_limit_uw", "1000000");

    for (int st = 0; st < 3; st++) {
        static const char *const lat[] = { "0", "100", "230" };
        char p[128];
        snprintf(p, sizeof p, "/sys/devices/system/cpu/cpu0/cpuidle/state%d/latency", st);
        wr(root, p, lat[st]);
        snprintf(p, sizeof p, "/sys/devices/system/cpu/cpu0/cpuidle/state%d/disable", st);
        wr(root, p, "0");
    }
}

static void check_perf_originals(const char *root, const char *label)
{
    (void)label;
    check_file(root, "/sys/devices/system/cpu/cpufreq/policy0/scaling_governor", "powersave");
    check_file(root, "/sys/devices/system/cpu/cpufreq/policy0/energy_performance_preference",
               "balance_performance");
    check_file(root, "/sys/devices/system/cpu/cpufreq/policy0/scaling_min_freq", "400000");
    check_file(root, "/sys/devices/system/cpu/intel_pstate/no_turbo", "1");
    check_file(root, "/sys/devices/system/cpu/intel_pstate/hwp_dynamic_boost", "0");
    check_file(root, "/sys/firmware/acpi/platform_profile", "cool");
    check_file(root, "/sys/class/drm/card1/gt_max_freq_mhz", "750");
    check_file(root, "/sys/class/drm/card1/gt_boost_freq_mhz", "750");
    check_file(root, "/sys/class/drm/card1/gt_min_freq_mhz", "100");
    check_file(root, "/sys/class/drm/card1/device/power/control", "auto");
    check_file(root, "/sys/class/powercap/intel-rapl-mmio:0/constraint_0_power_limit_uw", "8000000");
    check_file(root, "/sys/class/powercap/intel-rapl-mmio:0/constraint_1_power_limit_uw", "25000000");
    check_file(root, "/sys/bus/usb/devices/1-1/power/control", "auto");
    check_file(root, "/sys/kernel/mm/transparent_hugepage/enabled", "always [madvise] never");
    check_file(root, "/sys/devices/system/cpu/cpu0/cpuidle/state2/disable", "0");
}

static void test_performance_presets(void)
{
    char root[256];
    mk_root(root, sizeof root, "perf");
    reset_core_defaults();
    core_set_root(root);
    setup_perf_laptop(root);

    /* Preset names, keys and aliases */
    CHECK_INT(npresets, 4, "perf: four presets");
    CHECK_INT(preset_find("saver"), PRESET_SAVER, "find saver");
    CHECK_INT(preset_find("max"), PRESET_SAVER, "find legacy 'max'");
    CHECK_INT(preset_find("Max saver"), PRESET_SAVER, "find legacy 'Max saver'");
    CHECK_INT(preset_find("power saver"), PRESET_SAVER, "find 'power saver'");
    CHECK_INT(preset_find("bal"), PRESET_BALANCED, "find bal");
    CHECK_INT(preset_find("perf"), PRESET_PERFORMANCE, "find perf");
    CHECK_INT(preset_find("performance"), PRESET_PERFORMANCE, "find performance");
    CHECK_INT(preset_find("ultra"), PRESET_ULTRA, "find ultra");
    CHECK_INT(preset_find("4"), PRESET_ULTRA, "find 4");
    CHECK_INT(preset_find("5"), -1, "find 5 invalid");
    CHECK_INT(preset_find("zz"), -1, "find zz invalid");

    /* Level support matrix */
    CHECK(!opt_level_supported(OPT_BRIGHTNESS, OPT_LEVEL_PERF), "brightness has no perf");
    CHECK(!opt_level_supported(OPT_CPU_FLOOR, OPT_LEVEL_BALANCED), "cpu_floor has no saver");
    CHECK(opt_level_supported(OPT_RAPL, OPT_LEVEL_MAX), "rapl has max saver");
    CHECK(opt_level_supported(OPT_RAPL, OPT_LEVEL_ULTRA), "rapl has ultra");
    CHECK_INT(opt_set_level(OPT_BRIGHTNESS, OPT_LEVEL_PERF), -1, "set unsupported level fails");
    for (int p = 0; p < npresets; p++)
        for (int id = 0; id < OPT_COUNT; id++)
            CHECK(opt_level_supported(id, presets[p].level[id]),
                  "preset %d uses supported level for option %d", p, id);

    /* Performance preset */
    CHECK_INT(preset_apply_name("performance"), 0, "perf: apply performance");
    CHECK_STR(core_last_error(), "", "perf: no error");
    CHECK_INT(core_get_active_preset(), PRESET_PERFORMANCE, "perf: active preset");
    check_file(root, "/sys/devices/system/cpu/cpufreq/policy0/scaling_governor", "powersave");
    check_file(root, "/sys/devices/system/cpu/cpufreq/policy0/energy_performance_preference", "performance");
    check_file(root, "/sys/devices/system/cpu/cpufreq/policy1/energy_performance_preference", "performance");
    check_file(root, "/sys/devices/system/cpu/intel_pstate/no_turbo", "0");
    check_file(root, "/sys/devices/system/cpu/intel_pstate/hwp_dynamic_boost", "1");
    check_file(root, "/sys/firmware/acpi/platform_profile", "performance");
    check_file(root, "/sys/class/drm/card1/gt_max_freq_mhz", "1200");
    check_file(root, "/sys/class/drm/card1/gt_boost_freq_mhz", "1200");
    check_file(root, "/sys/class/drm/card1/gt_min_freq_mhz", "100");
    check_file(root, "/sys/devices/system/cpu/cpufreq/policy0/scaling_min_freq", "400000");
    check_file(root, "/sys/class/powercap/intel-rapl-mmio:0/constraint_0_power_limit_uw", "8000000");
    check_file(root, "/sys/bus/usb/devices/1-1/power/control", "auto");
    CHECK_INT(opt_level(OPT_EPP), OPT_LEVEL_PERF, "perf: epp level");

    /* Ultra preset on top of Performance */
    CHECK_INT(preset_apply_name("ultra"), 0, "perf: apply ultra");
    CHECK_STR(core_last_error(), "", "ultra: no error");
    CHECK_INT(core_get_active_preset(), PRESET_ULTRA, "ultra: active preset");
    check_file(root, "/sys/devices/system/cpu/cpufreq/policy0/scaling_governor", "performance");
    check_file(root, "/sys/devices/system/cpu/cpufreq/policy0/energy_performance_preference", "performance");
    check_file(root, "/sys/devices/system/cpu/cpufreq/policy0/scaling_min_freq", "1300000");
    check_file(root, "/sys/class/drm/card1/gt_min_freq_mhz", "400");
    check_file(root, "/sys/class/drm/card1/device/power/control", "on");
    check_file(root, "/sys/module/pcie_aspm/parameters/policy", "performance");
    check_file(root, "/sys/class/scsi_host/host0/link_power_management_policy", "max_performance");
    check_file(root, "/sys/bus/pci/devices/0000:00:14.0/power/control", "on");
    check_file(root, "/sys/bus/usb/devices/1-1/power/control", "on");
    check_file(root, "/sys/kernel/mm/transparent_hugepage/enabled", "always");
    check_file(root, "/proc/sys/kernel/nmi_watchdog", "0");
    check_file(root, "/sys/module/snd_hda_intel/parameters/power_save", "0");
    check_file(root, "/sys/module/snd_hda_intel/parameters/power_save_controller", "N");
    /* RAPL: PL2 raised to its max (40 W), PL1 raised to match */
    check_file(root, "/sys/class/powercap/intel-rapl-mmio:0/constraint_1_power_limit_uw", "40000000");
    check_file(root, "/sys/class/powercap/intel-rapl-mmio:0/constraint_0_power_limit_uw", "40000000");
    /* MSR zone: PL1 (200 W) already above PL2, untouched; sub-zone ignored */
    check_file(root, "/sys/class/powercap/intel-rapl:0/constraint_0_power_limit_uw", "200000000");
    check_file(root, "/sys/class/powercap/intel-rapl:0:0/constraint_0_power_limit_uw", "1000000");
    /* C-states are not in any preset */
    check_file(root, "/sys/devices/system/cpu/cpu0/cpuidle/state2/disable", "0");

    /* Back down to Performance: Ultra-only knobs return to their originals */
    CHECK_INT(preset_apply_name("performance"), 0, "perf: ultra -> performance");
    CHECK_STR(core_last_error(), "", "ultra->perf: no error");
    check_file(root, "/sys/devices/system/cpu/cpufreq/policy0/scaling_governor", "powersave");
    check_file(root, "/sys/devices/system/cpu/cpufreq/policy0/energy_performance_preference", "performance");
    check_file(root, "/sys/devices/system/cpu/cpufreq/policy0/scaling_min_freq", "400000");
    check_file(root, "/sys/class/drm/card1/gt_min_freq_mhz", "100");
    check_file(root, "/sys/class/drm/card1/gt_max_freq_mhz", "1200");
    check_file(root, "/sys/bus/usb/devices/1-1/power/control", "auto");
    check_file(root, "/sys/class/powercap/intel-rapl-mmio:0/constraint_0_power_limit_uw", "8000000");

    /* Ultra -> restore: originals everywhere (incl. EPP after the governor) */
    CHECK_INT(preset_apply_name("ultra"), 0, "perf: ultra again");
    CHECK(restore_all() > 0, "ultra: restore restored entries");
    CHECK_STR(core_last_error(), "", "ultra restore: no error");
    check_perf_originals(root, "after restore");
    CHECK(!profile_active(), "ultra restore: profile inactive");

    /* Performance -> Power saver: saver values, originals kept for restore */
    CHECK_INT(preset_apply_name("performance"), 0, "perf: performance again");
    CHECK_INT(preset_apply_name("saver"), 0, "perf: performance -> saver");
    check_file(root, "/sys/devices/system/cpu/cpufreq/policy0/energy_performance_preference", "power");
    check_file(root, "/sys/devices/system/cpu/intel_pstate/no_turbo", "1");
    check_file(root, "/sys/firmware/acpi/platform_profile", "cool");
    check_file(root, "/sys/devices/system/cpu/intel_pstate/hwp_dynamic_boost", "0");
    restore_all();
    check_perf_originals(root, "after saver restore");

    /* Individual new options */
    CHECK_INT(opt_set_level(OPT_RAPL, OPT_LEVEL_MAX), 0, "rapl max saver");
    check_file(root, "/sys/class/powercap/intel-rapl-mmio:0/constraint_0_power_limit_uw", "5000000");
    check_file(root, "/sys/class/powercap/intel-rapl:0/constraint_0_power_limit_uw", "120000000");
    CHECK_INT(opt_set_level(OPT_RAPL, OPT_LEVEL_BALANCED), 0, "rapl balanced (from original)");
    check_file(root, "/sys/class/powercap/intel-rapl-mmio:0/constraint_0_power_limit_uw", "6400000");
    check_file(root, "/sys/class/powercap/intel-rapl:0/constraint_0_power_limit_uw", "160000000");
    CHECK_INT(opt_set_level(OPT_RAPL, OPT_LEVEL_PERF), 0, "rapl perf");
    check_file(root, "/sys/class/powercap/intel-rapl-mmio:0/constraint_0_power_limit_uw", "25000000");
    check_file(root, "/sys/class/powercap/intel-rapl:0/constraint_0_power_limit_uw", "200000000");
    CHECK_INT(opt_set_level(OPT_CSTATES, OPT_LEVEL_PERF), 0, "cstates perf");
    check_file(root, "/sys/devices/system/cpu/cpu0/cpuidle/state1/disable", "0");
    check_file(root, "/sys/devices/system/cpu/cpu0/cpuidle/state2/disable", "1");
    CHECK_INT(opt_set_level(OPT_CSTATES, OPT_LEVEL_ULTRA), 0, "cstates ultra");
    check_file(root, "/sys/devices/system/cpu/cpu0/cpuidle/state0/disable", "0");
    check_file(root, "/sys/devices/system/cpu/cpu0/cpuidle/state1/disable", "1");
    check_file(root, "/sys/devices/system/cpu/cpu0/cpuidle/state2/disable", "1");
    CHECK_INT(opt_set_level(OPT_CSTATES, OPT_LEVEL_PERF), 0, "cstates ultra -> perf");
    check_file(root, "/sys/devices/system/cpu/cpu0/cpuidle/state1/disable", "0");
    restore_all();
    check_perf_originals(root, "after option restore");
    check_file(root, "/sys/devices/system/cpu/cpu0/cpuidle/state1/disable", "0");

    /* Dry run of Ultra writes nothing */
    core_set_dry_run(true);
    core_dry_run_clear();
    CHECK_INT(preset_apply_name("ultra"), 0, "ultra dry run");
    CHECK(core_dry_run_count() > 10, "ultra dry run lists planned changes");
    core_set_dry_run(false);
    check_perf_originals(root, "after dry run");

    rm_rf(root);
}

/* ---------- Test 11: Multi-process fork() concurrency stress ---------- */

static void test_concurrent_fork_stress(void)
{
    char root[256];
    mk_root(root, sizeof root, "fork");
    reset_core_defaults();
    core_set_root(root);

    setup_common_proc(root, 16000000, 12000000, true, false);
    wr(root, "/sys/devices/system/cpu/cpufreq/policy0/scaling_driver", "intel_pstate");
    wr(root, "/sys/devices/system/cpu/cpufreq/policy0/scaling_available_governors", "performance powersave");
    wr(root, "/sys/devices/system/cpu/cpufreq/policy0/scaling_governor", "performance");
    wr(root, "/sys/devices/system/cpu/cpufreq/policy0/energy_performance_preference", "balance_performance");
    wr(root, "/sys/devices/system/cpu/cpufreq/policy0/energy_performance_available_preferences",
       "performance balance_performance balance_power power");
    wr(root, "/sys/devices/system/cpu/intel_pstate/no_turbo", "0");
    wr(root, "/sys/module/pcie_aspm/parameters/policy", "[default] powersave powersupersave");
    wr(root, "/proc/sys/vm/swappiness", "60");
    wr(root, "/proc/sys/vm/page-cluster", "3");
    wr(root, "/proc/sys/kernel/nmi_watchdog", "1");

    const int nworkers = 6;
    pid_t pids[6];
    for (int w = 0; w < nworkers; w++) {
        pids[w] = fork();
        if (pids[w] == 0) {
            core_set_root(root);
            for (int it = 0; it < 20; it++) {
                int op = (w + it) % 4;
                if (op == 0) {
                    if (preset_apply_name("balanced") != 0) _exit(2);
                } else if (op == 1) {
                    if (preset_apply_name("max") != 0) _exit(3);
                } else if (op == 2) {
                    if (opt_set_level(OPT_NMI, OPT_LEVEL_MAX) != 0) _exit(4);
                    if (opt_set_level(OPT_EPP, OPT_LEVEL_BALANCED) != 0) _exit(5);
                } else {
                    if (restore_all() < 0) _exit(6);
                }
            }
            _exit(0);
        }
    }

    int all_ok = 1;
    for (int w = 0; w < nworkers; w++) {
        int st = 0;
        waitpid(pids[w], &st, 0);
        if (!WIFEXITED(st) || WEXITSTATUS(st) != 0)
            all_ok = 0;
    }
    CHECK(all_ok, "fork stress: all %d workers exited cleanly", nworkers);

    /* Validate state file structure if present (no corruption, no duplicate paths) */
    if (file_exists(root, "/run/powertune.state")) {
        char full[512];
        snprintf(full, sizeof full, "%s/run/powertune.state", root);
        FILE *f = fopen(full, "r");
        char *line = NULL;
        size_t cap = 0;
        ssize_t len;
        bool has_v2 = false;
        char seen[64][256];
        int nseen = 0;
        bool dup = false;
        while (f && (len = getline(&line, &cap, f)) != -1) {
            while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r'))
                line[--len] = '\0';
            if (strcmp(line, "#powertune-state-v2") == 0)
                has_v2 = true;
            if (strncmp(line, "E\t", 2) == 0) {
                char *t1 = strchr(line + 2, '\t');
                char *t2 = t1 ? strchr(t1 + 1, '\t') : NULL;
                char *t3 = t2 ? strchr(t2 + 1, '\t') : NULL;
                CHECK(t1 && t2 && t3, "fork stress: valid E line");
                if (t2 && t3) {
                    size_t plen = (size_t)(t3 - (t2 + 1));
                    if (plen >= sizeof seen[0]) plen = sizeof seen[0] - 1;
                    char pbuf[256];
                    memcpy(pbuf, t2 + 1, plen);
                    pbuf[plen] = '\0';
                    for (int s = 0; s < nseen; s++)
                        if (strcmp(seen[s], pbuf) == 0)
                            dup = true;
                    if (nseen < 64)
                        snprintf(seen[nseen++], sizeof seen[0], "%s", pbuf);
                }
            }
        }
        free(line);
        if (f) fclose(f);
        CHECK(has_v2, "fork stress: state v2 header intact");
        CHECK(!dup, "fork stress: no duplicate state paths");
    }

    /* Final restore in parent must bring every knob back to true original */
    restore_all();
    check_file(root, "/sys/devices/system/cpu/cpufreq/policy0/scaling_governor", "performance");
    check_file(root, "/sys/devices/system/cpu/cpufreq/policy0/energy_performance_preference", "balance_performance");
    check_file(root, "/sys/devices/system/cpu/intel_pstate/no_turbo", "0");
    check_file(root, "/sys/module/pcie_aspm/parameters/policy", "[default] powersave powersupersave");
    check_file(root, "/proc/sys/vm/swappiness", "60");
    check_file(root, "/proc/sys/vm/page-cluster", "3");
    check_file(root, "/proc/sys/kernel/nmi_watchdog", "1");

    rm_rf(root);
}

int main(void)
{
    /* Ensure host non-system PATH tools cannot interfere with mocked <root> tools */
    setenv("PATH", "/usr/bin:/bin:/usr/sbin:/sbin", 1);

    test_env_root_fallback();
    test_device1_intel_hybrid();
    test_device2_amd_laptop();
    test_device3_dual_battery_thinkpad();
    test_device4_arm64_apple_silicon();
    test_device5_desktop_minipc();
    test_state_v2_escaping_and_boot_id();
    test_partial_failure_and_hotplug();
    test_reapply_active();
    test_trim_memory();
    test_detect_conflicts();
    test_performance_presets();
    test_concurrent_fork_stress();

    printf("test_core: %d/%d assertions passed\n", tests_run - tests_failed, tests_run);
    return tests_failed ? 1 : 0;
}
