/*
 * powertune - battery-life and RAM optimiser for Linux laptops (command line)
 *
 * Usage: powertune <command> [options]
 *
 *   status                  battery, CPU, GPU, memory and top processes
 *   top [--count N]         process lists sorted by CPU and by RAM
 *   audit                   show every option's status, support and conflicts
 *   (no command)            status; as root also every low-level option
 *   presets                 list the presets
 *   apply [--battery]       apply preset (default: Power saver) when on battery
 *   preset <name|1..4>      apply a preset: Power saver (1), Balanced (2),
 *                           Performance (3), Ultra performance (4)
 *   set <opt|all> <level>   set one option (or all) to off | balanced | max | perf | ultra
 *   restore                 undo every active change
 *   trim [--force]          drop page cache / compact memory under pressure
 *   daemon [options]        event-driven AC/battery & hotplug daemon
 */

#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/netlink.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "core.h"

#define DEFAULT_DAEMON_INTERVAL 60
#define DEFAULT_TOP_COUNT       15
#define MAX_CONFLICTS           16

typedef struct {
    int pid;
    char comm[32];
    long rss_kb;
    unsigned long long jiffies;
    unsigned long long starttime;
    double cpu_pct;
} Proc;

static const char *const opt_keys[OPT_COUNT] = {
    [OPT_CPU_GOV]    = "cpu_gov",
    [OPT_EPP]        = "epp",
    [OPT_TURBO]      = "turbo",
    [OPT_PLATFORM]   = "platform",
    [OPT_GPU_PM]     = "gpu_pm",
    [OPT_PCIE_ASPM]  = "pcie_aspm",
    [OPT_PCI_PM]     = "pci_pm",
    [OPT_SATA_ALPM]  = "sata_alpm",
    [OPT_BRIGHTNESS] = "brightness",
    [OPT_VM_MEM]     = "vm_mem",
    [OPT_WRITEBACK]  = "writeback",
    [OPT_NMI]        = "nmi",
    [OPT_AUDIO]      = "audio",
    [OPT_USB]        = "usb",
    [OPT_WIFI]       = "wifi",
    [OPT_ETH_PM]     = "eth_pm",
    [OPT_RAPL]       = "rapl",
    [OPT_CPU_FLOOR]  = "cpu_floor",
    [OPT_CSTATES]    = "cstates",
};

static int sig_pipe[2] = { -1, -1 };

/* ---------- helpers ---------- */

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static bool parse_int_strict(const char *s, int min_v, int max_v, int *out)
{
    char *end;
    long v;
    if (!s || !s[0])
        return false;
    errno = 0;
    v = strtol(s, &end, 10);
    if (errno == ERANGE || end == s || *end != '\0')
        return false;
    if (v < min_v || v > max_v)
        return false;
    *out = (int)v;
    return true;
}

static char **saved_argv;

static void require_root(void)
{
    if (geteuid() != 0 && core_get_root()[0] == '\0' && !core_get_dry_run()) {
        fprintf(stderr, "powertune: this command needs root; run it with sudo\n");
        exit(1);
    }
}

/* For the everyday commands (preset, restore): when run interactively
 * without root, re-run through sudo instead of failing. */
static void require_root_or_sudo(void)
{
    if (geteuid() == 0 || core_get_root()[0] != '\0' || core_get_dry_run())
        return;
    if (saved_argv && isatty(STDIN_FILENO) && !getenv("POWERTUNE_NO_SUDO")) {
        char self[PATH_MAX];
        ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1);
        int argc = 0;
        while (saved_argv[argc])
            argc++;
        char **argv = calloc((size_t)argc + 3, sizeof *argv);
        if (n > 0 && argv) {
            self[n] = '\0';
            argv[0] = "sudo";
            argv[1] = self;
            for (int i = 1; i < argc; i++)
                argv[i + 1] = saved_argv[i];
            argv[argc + 1] = NULL;
            fflush(stdout);
            execvp("sudo", argv);
        }
        free(argv);
    }
    require_root();
}

static void proc_path(char *dst, size_t n, const char *rel)
{
    const char *root = core_get_root();
    if (root && root[0])
        snprintf(dst, n, "%s%s", root, rel);
    else
        snprintf(dst, n, "%s", rel);
}

static void print_json_str(const char *s)
{
    if (!s) {
        fputs("null", stdout);
        return;
    }
    putchar('"');
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        switch (*p) {
        case '"':  fputs("\\\"", stdout); break;
        case '\\': fputs("\\\\", stdout); break;
        case '\b': fputs("\\b", stdout);  break;
        case '\f': fputs("\\f", stdout);  break;
        case '\n': fputs("\\n", stdout);  break;
        case '\r': fputs("\\r", stdout);  break;
        case '\t': fputs("\\t", stdout);  break;
        default:
            if (*p < 0x20)
                printf("\\u%04x", *p);
            else
                putchar(*p);
            break;
        }
    }
    putchar('"');
}

static const char *status_str(OptStatus st)
{
    switch (st) {
    case OPT_STATUS_UNAVAILABLE: return "unavailable";
    case OPT_STATUS_OFF:         return "off";
    case OPT_STATUS_ON:          return "on";
    case OPT_STATUS_PARTIAL:     return "partial";
    }
    return "unknown";
}

static const char *level_str(int lvl)
{
    return opt_level_name(lvl);
}

/* "bal/max" style list of the non-off levels an option supports */
static void levels_list(int id, char *out, size_t n)
{
    static const char *const short_names[OPT_LEVEL_COUNT] = {
        "off", "bal", "max", "perf", "ultra"
    };
    size_t used = 0;
    out[0] = '\0';
    for (int l = OPT_LEVEL_BALANCED; l < OPT_LEVEL_COUNT; l++) {
        if (!opt_level_supported(id, l))
            continue;
        int w = snprintf(out + used, n - used, "%s%s", used ? "/" : "", short_names[l]);
        if (w < 0 || (size_t)w >= n - used)
            break;
        used += (size_t)w;
    }
}

static void print_dry_run_items(bool json)
{
    int n = core_dry_run_count();
    if (json) {
        printf("{\n  \"dry_run\": true,\n  \"count\": %d,\n  \"changes\": [\n", n);
        for (int i = 0; i < n; i++) {
            const DryRunItem *it = core_dry_run_item(i);
            const char *key = (it->opt_id >= 0 && it->opt_id < OPT_COUNT)
                              ? opt_keys[it->opt_id] : "system";
            printf("    {\"option\": ");
            print_json_str(key);
            printf(", \"path\": ");
            print_json_str(it->path);
            printf(", \"current\": ");
            print_json_str(it->current);
            printf(", \"target\": ");
            print_json_str(it->target);
            printf(", \"is_cmd\": %s}%s\n",
                   it->is_cmd ? "true" : "false", (i + 1 < n) ? "," : "");
        }
        printf("  ]\n}\n");
        return;
    }

    if (n == 0) {
        printf("Dry run: no changes needed.\n");
        return;
    }
    printf("Dry run (%d planned change%s):\n", n, n == 1 ? "" : "s");
    for (int i = 0; i < n; i++) {
        const DryRunItem *it = core_dry_run_item(i);
        const char *key = (it->opt_id >= 0 && it->opt_id < OPT_COUNT)
                          ? opt_keys[it->opt_id] : "system";
        printf("  [%-10s] %-46s : %s -> %s%s\n",
               key, it->path, it->current[0] ? it->current : "(unset)",
               it->target, it->is_cmd ? " [cmd]" : "");
    }
}

/* ---------- status & top ---------- */

static void print_battery_line(const SysInfo *si)
{
    if (!si->has_battery) {
        printf("Battery : none found\n");
        return;
    }
    printf("Battery : %d%%  (%s)  draw %.2f W", si->capacity, si->bat_status, si->watts);
    if (si->bat_count > 1)
        printf("  [%d batteries]", si->bat_count);
    if (si->hours_left >= 0)
        printf("  ~%dh %02dm left", (int)si->hours_left,
               (int)((si->hours_left - (int)si->hours_left) * 60));
    putchar('\n');
}

static void print_status_json(const SysInfo *si)
{
    bool active = profile_active();
    const char *preset_name = (si->active_preset >= 0 && si->active_preset < npresets)
                              ? presets[si->active_preset].name : NULL;

    printf("{\n");
    printf("  \"on_battery\": %s,\n", si->on_battery ? "true" : "false");
    printf("  \"ac_source\": "); print_json_str(si->ac_source); printf(",\n");
    printf("  \"has_battery\": %s,\n", si->has_battery ? "true" : "false");
    printf("  \"bat_count\": %d,\n", si->bat_count);
    printf("  \"bat_status\": "); print_json_str(si->bat_status); printf(",\n");
    printf("  \"capacity\": %d,\n", si->capacity);
    printf("  \"watts\": %.3f,\n", si->watts);
    if (si->hours_left >= 0)
        printf("  \"hours_left\": %.3f,\n", si->hours_left);
    else
        printf("  \"hours_left\": null,\n");
    printf("  \"cpufreq_driver\": "); print_json_str(si->cpufreq_driver); printf(",\n");
    printf("  \"governor\": "); print_json_str(si->governor); printf(",\n");
    printf("  \"mixed_gov\": %s,\n", si->mixed_gov ? "true" : "false");
    printf("  \"epp\": "); print_json_str(si->epp); printf(",\n");
    printf("  \"mixed_epp\": %s,\n", si->mixed_epp ? "true" : "false");
    printf("  \"turbo\": "); print_json_str(si->turbo); printf(",\n");
    printf("  \"avg_ghz\": %.3f,\n", si->avg_ghz);
    printf("  \"ncpu\": %d,\n", si->ncpu);
    printf("  \"platform\": "); print_json_str(si->platform); printf(",\n");
    printf("  \"aspm_policy\": "); print_json_str(si->aspm_policy); printf(",\n");
    if (si->gpu_freq_mhz >= 0)
        printf("  \"gpu_freq_mhz\": %d,\n", si->gpu_freq_mhz);
    else
        printf("  \"gpu_freq_mhz\": null,\n");
    if (si->gpu_max_mhz >= 0)
        printf("  \"gpu_max_mhz\": %d,\n", si->gpu_max_mhz);
    else
        printf("  \"gpu_max_mhz\": null,\n");
    printf("  \"ram_total_gib\": %.3f,\n", si->ram_total_gib);
    printf("  \"ram_used_gib\": %.3f,\n", si->ram_used_gib);
    printf("  \"ram_avail_gib\": %.3f,\n", si->ram_avail_gib);
    printf("  \"swap_total_gib\": %.3f,\n", si->swap_total_gib);
    printf("  \"swap_used_gib\": %.3f,\n", si->swap_used_gib);
    printf("  \"has_zram\": %s,\n", si->has_zram ? "true" : "false");
    printf("  \"swap_zram_gib\": %.3f,\n", si->swap_zram_gib);
    printf("  \"profile_active\": %s,\n", active ? "true" : "false");
    printf("  \"active_preset\": "); print_json_str(preset_name); printf(",\n");
    printf("  \"active_preset_index\": %d,\n", si->active_preset);
    printf("  \"active_knobs\": %d,\n", si->active_knobs);
    printf("  \"brightness_pct\": %d\n", si->brightness_pct);
    printf("}\n");
}

static void print_status_header(bool json)
{
    SysInfo si;
    sysinfo_read(&si);

    if (json) {
        print_status_json(&si);
        return;
    }

    printf("Power source : %s (%s)\n", si.on_battery ? "battery" : "AC",
           si.ac_source[0] ? si.ac_source : "none");
    print_battery_line(&si);
    printf("CPU     : driver %s, governor %s%s, EPP %s%s, turbo %s, avg %.2f GHz (%d cores)\n",
           si.cpufreq_driver[0] ? si.cpufreq_driver : "n/a",
           si.governor, si.mixed_gov ? " (mixed)" : "",
           si.epp, si.mixed_epp ? " (mixed)" : "",
           si.turbo, si.avg_ghz, si.ncpu);
    printf("Platform: firmware profile %s | PCIe ASPM %s",
           si.platform, si.aspm_policy[0] ? si.aspm_policy : "n/a");
    if (si.gpu_freq_mhz >= 0 || si.gpu_max_mhz >= 0) {
        printf(" | GPU %d/%d MHz",
               si.gpu_freq_mhz >= 0 ? si.gpu_freq_mhz : 0,
               si.gpu_max_mhz >= 0 ? si.gpu_max_mhz : 0);
    }
    putchar('\n');
    if (si.ram_total_gib > 0) {
        printf("Memory  : %.1f GiB used of %.1f GiB (%.0f%%), %.1f GiB available\n",
               si.ram_used_gib, si.ram_total_gib,
               100.0 * si.ram_used_gib / si.ram_total_gib, si.ram_avail_gib);
    }
    if (si.has_zram) {
        printf("Swap    : %.1f GiB used of %.1f GiB (zram %.1f GiB)\n",
               si.swap_used_gib, si.swap_total_gib, si.swap_zram_gib);
    } else {
        printf("Swap    : %.1f GiB used of %.1f GiB\n", si.swap_used_gib, si.swap_total_gib);
    }
    if (si.active_knobs > 0) {
        const char *pname = (si.active_preset >= 0 && si.active_preset < npresets)
                            ? presets[si.active_preset].name : "custom";
        printf("Profile : active (%s, %d knob%s, brightness target %d%%)\n",
               pname, si.active_knobs, si.active_knobs == 1 ? "" : "s",
               si.brightness_pct);
    } else {
        printf("Profile : not applied (brightness target %d%%)\n", si.brightness_pct);
    }
}

static int read_procs_file(const char *path, char *buf, size_t n)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    ssize_t r;
    if (fd < 0)
        return -1;
    r = read(fd, buf, n - 1);
    close(fd);
    if (r < 0)
        return -1;
    buf[r] = '\0';
    return 0;
}

static int read_procs(Proc **out_ptr, int *cap_ptr)
{
    char proc_dir[PATH_MAX];
    DIR *d;
    long page_kb = sysconf(_SC_PAGESIZE) / 1024;
    int n = 0;
    struct dirent *e;

    proc_path(proc_dir, sizeof proc_dir, "/proc");
    d = opendir(proc_dir);
    if (!d)
        return 0;

    while ((e = readdir(d))) {
        char path[PATH_MAX + 64], buf[2048];
        Proc p;
        unsigned long long ut = 0, st = 0, stime_start = 0, res = 0;
        char *lp, *rp, *sp;
        size_t cl;

        if (!isdigit((unsigned char)e->d_name[0]))
            continue;
        memset(&p, 0, sizeof p);
        p.pid = atoi(e->d_name);
        if (p.pid <= 0)
            continue;

        snprintf(path, sizeof path, "%s/%d/stat", proc_dir, p.pid);
        if (read_procs_file(path, buf, sizeof buf) < 0)
            continue;
        lp = strchr(buf, '(');
        rp = strrchr(buf, ')');
        if (!lp || !rp || rp < lp)
            continue;
        cl = (size_t)(rp - lp - 1);
        if (cl >= sizeof p.comm)
            cl = sizeof p.comm - 1;
        memcpy(p.comm, lp + 1, cl);
        p.comm[cl] = '\0';

        /* Fields after ')': 3=state 4..8=ids 9..13=flags/faults 14=utime 15=stime
         * 16..21=child/prio/nice/threads/itrealvalue 22=starttime */
        if (sscanf(rp + 1,
                   " %*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu"
                   " %*d %*d %*d %*d %*d %*d %llu",
                   &ut, &st, &stime_start) != 3)
            continue;
        p.jiffies = ut + st;
        p.starttime = stime_start;

        snprintf(path, sizeof path, "%s/%d/statm", proc_dir, p.pid);
        if (read_procs_file(path, buf, sizeof buf) == 0) {
            sp = strchr(buf, ' ');
            if (sp)
                res = strtoull(sp + 1, NULL, 10);
        }
        p.rss_kb = (long)(res * (unsigned long long)page_kb);

        if (n >= *cap_ptr) {
            int new_cap = (*cap_ptr == 0) ? 256 : (*cap_ptr * 2);
            Proc *grown = realloc(*out_ptr, (size_t)new_cap * sizeof *grown);
            if (!grown)
                break;
            *out_ptr = grown;
            *cap_ptr = new_cap;
        }
        (*out_ptr)[n++] = p;
    }
    closedir(d);
    return n;
}

static int cmp_pid(const void *a, const void *b)
{
    const Proc *x = a, *y = b;
    return (x->pid > y->pid) - (x->pid < y->pid);
}

static int cmp_rss(const void *a, const void *b)
{
    const Proc *x = a, *y = b;
    return (y->rss_kb > x->rss_kb) - (y->rss_kb < x->rss_kb);
}

static int cmp_cpu(const void *a, const void *b)
{
    const Proc *x = a, *y = b;
    double d = y->cpu_pct - x->cpu_pct;
    return (d > 0) - (d < 0);
}

static void print_proc_row(const Proc *p)
{
    printf("  %7d  %-20s %7.1f %10.1f MiB\n",
           p->pid, p->comm, p->cpu_pct, p->rss_kb / 1024.0);
}

static void print_proc_json_array(const Proc *arr, int total, int count)
{
    int limit = total < count ? total : count;
    putchar('[');
    for (int i = 0; i < limit; i++) {
        printf("%s\n    {\"pid\": %d, \"comm\": ", i > 0 ? "," : "", arr[i].pid);
        print_json_str(arr[i].comm);
        printf(", \"cpu_pct\": %.2f, \"rss_mib\": %.2f}",
               arr[i].cpu_pct, arr[i].rss_kb / 1024.0);
    }
    printf("%s]", limit > 0 ? "\n  " : "");
}

/* Samples the process table twice, one second apart, to get CPU usage. */
static void print_processes(int count, bool json)
{
    Proc *before = NULL, *after = NULL;
    int cap_b = 0, cap_a = 0;
    int nb = read_procs(&before, &cap_b);
    double t0 = now_s(), secs;
    struct timespec ts = { 1, 0 };
    int na;
    double hz = (double)sysconf(_SC_CLK_TCK);

    nanosleep(&ts, NULL);
    secs = now_s() - t0;
    if (secs <= 0.0)
        secs = 1.0;
    na = read_procs(&after, &cap_a);

    if (nb > 0)
        qsort(before, (size_t)nb, sizeof before[0], cmp_pid);

    for (int i = 0; i < na; i++) {
        Proc key = { .pid = after[i].pid };
        const Proc *match = nb > 0
            ? bsearch(&key, before, (size_t)nb, sizeof before[0], cmp_pid)
            : NULL;
        if (match && match->starttime == after[i].starttime &&
            after[i].jiffies >= match->jiffies) {
            after[i].cpu_pct = 100.0 * (double)(after[i].jiffies - match->jiffies)
                               / (hz * secs);
        }
    }

    if (json) {
        printf("{\n  \"count\": %d,\n  \"sample_secs\": %.3f,\n  \"total_procs\": %d,\n",
               count, secs, na);
        if (na > 0)
            qsort(after, (size_t)na, sizeof after[0], cmp_cpu);
        printf("  \"by_cpu\": ");
        print_proc_json_array(after, na, count);
        printf(",\n");
        if (na > 0)
            qsort(after, (size_t)na, sizeof after[0], cmp_rss);
        printf("  \"by_ram\": ");
        print_proc_json_array(after, na, count);
        printf("\n}\n");
    } else {
        if (na > 0)
            qsort(after, (size_t)na, sizeof after[0], cmp_cpu);
        printf("\nTop %d by CPU (%% of one core):\n", count);
        printf("  %7s  %-20s %7s %14s\n", "PID", "NAME", "CPU%", "RAM");
        for (int i = 0; i < na && i < count; i++)
            print_proc_row(&after[i]);

        if (na > 0)
            qsort(after, (size_t)na, sizeof after[0], cmp_rss);
        printf("\nTop %d by RAM (resident size; shared pages count in each process):\n", count);
        printf("  %7s  %-20s %7s %14s\n", "PID", "NAME", "CPU%", "RAM");
        for (int i = 0; i < na && i < count; i++)
            print_proc_row(&after[i]);
    }

    free(before);
    free(after);
}

/* ---------- option lookup, audit & trim ---------- */

static bool key_eq_norm(const char *a, const char *b)
{
    while (*a && *b) {
        char ca = (*a == '-') ? '_' : (char)tolower((unsigned char)*a);
        char cb = (*b == '-') ? '_' : (char)tolower((unsigned char)*b);
        if (ca != cb)
            return false;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static int find_option(const char *arg)
{
    static const struct {
        const char *alias;
        int id;
    } aliases[] = {
        { "gov",        OPT_CPU_GOV },
        { "governor",   OPT_CPU_GOV },
        { "cpu",        OPT_CPU_GOV },
        { "boost",      OPT_TURBO },
        { "aspm",       OPT_PCIE_ASPM },
        { "pci",        OPT_PCI_PM },
        { "nvme",       OPT_PCI_PM },
        { "sata",       OPT_SATA_ALPM },
        { "alpm",       OPT_SATA_ALPM },
        { "gpu",        OPT_GPU_PM },
        { "dim",        OPT_BRIGHTNESS },
        { "screen",     OPT_BRIGHTNESS },
        { "backlight",  OPT_BRIGHTNESS },
        { "swappiness", OPT_VM_MEM },
        { "vm",         OPT_VM_MEM },
        { "zram",       OPT_VM_MEM },
        { "dirty",      OPT_WRITEBACK },
        { "watchdog",   OPT_NMI },
        { "eth",        OPT_ETH_PM },
        { "ethernet",   OPT_ETH_PM },
    };
    int match_id = -1;
    int matches = 0;

    if (!arg || !arg[0])
        return -1;
    for (int i = 0; i < OPT_COUNT; i++) {
        if (key_eq_norm(arg, opt_keys[i]))
            return i;
    }
    for (size_t i = 0; i < sizeof aliases / sizeof aliases[0]; i++) {
        if (key_eq_norm(arg, aliases[i].alias))
            return aliases[i].id;
    }
    for (int i = 0; i < OPT_COUNT; i++) {
        if (strcasestr(option_info[i].name, arg) != NULL) {
            match_id = i;
            matches++;
        }
    }
    return matches == 1 ? match_id : -1;
}

static bool parse_level_arg(const char *arg, int *out)
{
    if (!arg)
        return false;
    if (strcasecmp(arg, "off") == 0 || strcmp(arg, "0") == 0 ||
        strcasecmp(arg, "false") == 0) {
        *out = OPT_LEVEL_OFF;
        return true;
    }
    if (strcasecmp(arg, "balanced") == 0 || strcasecmp(arg, "bal") == 0 ||
        strcmp(arg, "1") == 0 || strcasecmp(arg, "on") == 0 ||
        strcasecmp(arg, "true") == 0) {
        *out = OPT_LEVEL_BALANCED;
        return true;
    }
    if (strcasecmp(arg, "max") == 0 || strcmp(arg, "2") == 0 ||
        strcasecmp(arg, "saver") == 0) {
        *out = OPT_LEVEL_MAX;
        return true;
    }
    if (strcasecmp(arg, "perf") == 0 || strcasecmp(arg, "performance") == 0 ||
        strcmp(arg, "3") == 0) {
        *out = OPT_LEVEL_PERF;
        return true;
    }
    if (strcasecmp(arg, "ultra") == 0 || strcmp(arg, "4") == 0) {
        *out = OPT_LEVEL_ULTRA;
        return true;
    }
    return false;
}

static int cmd_audit(bool json)
{
    AuditConflict conflicts[MAX_CONFLICTS];
    int nconflicts;
    int ap;
    int supported_cnt = 0;

    state_load();
    nconflicts = core_detect_conflicts(conflicts, MAX_CONFLICTS);
    ap = core_get_active_preset();

    if (json) {
        const char *pname = (ap >= 0 && ap < npresets) ? presets[ap].name : NULL;
        printf("{\n");
        printf("  \"active_preset\": "); print_json_str(pname); printf(",\n");
        printf("  \"active_preset_index\": %d,\n", ap);
        printf("  \"options\": [\n");
        for (int i = 0; i < OPT_COUNT; i++) {
            OptStatus st = opt_status(i);
            int lvl = opt_level(i);
            bool sup = opt_supported(i);
            printf("    {\"id\": %d, \"key\": ", i);
            print_json_str(opt_keys[i]);
            printf(", \"name\": ");
            print_json_str(option_info[i].name);
            printf(", \"status\": ");
            print_json_str(status_str(st));
            printf(", \"supported\": %s, \"level\": %d, \"level_name\": ",
                   sup ? "true" : "false", lvl);
            print_json_str(level_str(lvl));
            printf("}%s\n", (i + 1 < OPT_COUNT) ? "," : "");
        }
        printf("  ],\n");
        printf("  \"conflicts\": [\n");
        int emitted = nconflicts < MAX_CONFLICTS ? nconflicts : MAX_CONFLICTS;
        for (int i = 0; i < emitted; i++) {
            printf("    {\"service\": ");
            print_json_str(conflicts[i].service);
            printf(", \"detail\": ");
            print_json_str(conflicts[i].detail);
            printf("}%s\n", (i + 1 < emitted) ? "," : "");
        }
        printf("  ]\n}\n");
        return 0;
    }

    printf("Options audit (%d options):\n", OPT_COUNT);
    printf("  %-12s  %-26s  %-11s  %-9s  %s\n", "KEY", "NAME", "STATUS", "LEVEL", "LEVELS");
    for (int i = 0; i < OPT_COUNT; i++) {
        OptStatus st = opt_status(i);
        int lvl = opt_level(i);
        char lv[48];
        if (opt_supported(i))
            supported_cnt++;
        levels_list(i, lv, sizeof lv);
        printf("  %-12s  %-26s  %-11s  %-9s  %s\n",
               opt_keys[i], option_info[i].name,
               status_str(st),
               st == OPT_STATUS_UNAVAILABLE ? "-" : level_str(lvl), lv);
    }
    printf("\nHardware support: %d/%d options available.\n", supported_cnt, OPT_COUNT);
    if (nconflicts == 0) {
        printf("Conflicts: none detected.\n");
    } else {
        int emitted = nconflicts < MAX_CONFLICTS ? nconflicts : MAX_CONFLICTS;
        printf("Conflicts detected (%d):\n", nconflicts);
        for (int i = 0; i < emitted; i++)
            printf("  - %s: %s\n", conflicts[i].service, conflicts[i].detail);
    }
    return 0;
}

static int cmd_presets(bool json)
{
    int ap;
    state_load();
    ap = core_get_active_preset();
    if (json) {
        printf("{\n  \"active_preset_index\": %d,\n  \"presets\": [\n", ap);
        for (int i = 0; i < npresets; i++) {
            printf("    {\"index\": %d, \"key\": ", i + 1);
            print_json_str(presets[i].key);
            printf(", \"name\": ");
            print_json_str(presets[i].name);
            printf(", \"active\": %s, \"info\": ", ap == i ? "true" : "false");
            print_json_str(presets[i].info);
            printf("}%s\n", (i + 1 < npresets) ? "," : "");
        }
        printf("  ]\n}\n");
        return 0;
    }
    printf("Presets:\n");
    for (int i = 0; i < npresets; i++) {
        printf("  %s %d  %-18s (%s)\n", ap == i ? "*" : " ", i + 1,
               presets[i].name, presets[i].key);
        printf("        %s\n", presets[i].info);
    }
    printf("\nApply with: powertune preset <1-%d|name>   undo with: powertune restore\n",
           npresets);
    return 0;
}

static int cmd_trim(bool force, bool json)
{
    TrimResult res;
    int rc;

    if (core_get_dry_run())
        core_dry_run_clear();
    rc = core_trim_memory(force, &res);

    if (core_get_dry_run() && !json) {
        print_dry_run_items(false);
        if (res.skipped)
            printf("Trim skipped: %s\n", res.reason);
        return rc == 0 ? 0 : 1;
    }

    if (json) {
        printf("{\n");
        printf("  \"ok\": %s,\n", rc == 0 ? "true" : "false");
        printf("  \"skipped\": %s,\n", res.skipped ? "true" : "false");
        printf("  \"compacted\": %s,\n", res.compacted ? "true" : "false");
        printf("  \"avail_before_gib\": %.3f,\n", res.avail_before_gib);
        printf("  \"avail_after_gib\": %.3f,\n", res.avail_after_gib);
        printf("  \"total_gib\": %.3f,\n", res.total_gib);
        if (res.psi_some_avg10 >= 0)
            printf("  \"psi_some_avg10\": %.2f,\n", res.psi_some_avg10);
        else
            printf("  \"psi_some_avg10\": null,\n");
        if (res.psi_full_avg10 >= 0)
            printf("  \"psi_full_avg10\": %.2f,\n", res.psi_full_avg10);
        else
            printf("  \"psi_full_avg10\": null,\n");
        printf("  \"reason\": "); print_json_str(res.reason); printf("\n");
        printf("}\n");
        return rc == 0 ? 0 : 1;
    }

    if (rc != 0) {
        fprintf(stderr, "powertune: %s\n", res.reason[0] ? res.reason : core_last_error());
        return 1;
    }
    if (res.skipped) {
        printf("Trim skipped: %s\n", res.reason);
    } else {
        printf("MemAvailable: %.2f GiB -> %.2f GiB (of %.2f GiB)%s\n",
               res.avail_before_gib, res.avail_after_gib, res.total_gib,
               res.compacted ? " [compacted]" : "");
        if (res.psi_some_avg10 >= 0) {
            printf("PSI memory  : some avg10=%.2f%%, full avg10=%.2f%%\n",
                   res.psi_some_avg10,
                   res.psi_full_avg10 >= 0 ? res.psi_full_avg10 : 0.0);
        }
        printf("Status      : %s\n", res.reason);
    }
    return 0;
}

/* ---------- daemon ---------- */

static void on_signal(int sig)
{
    unsigned char b = (unsigned char)sig;
    int saved = errno;
    if (sig_pipe[1] >= 0) {
        ssize_t w = write(sig_pipe[1], &b, 1);
        (void)w;
    }
    errno = saved;
}

static int open_uevent_socket(void)
{
    struct sockaddr_nl sa;
    int fd;

    if (core_get_root()[0] != '\0')
        return -1; /* Avoid host kernel uevents perturbing mock root runs */

    fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK, NETLINK_KOBJECT_UEVENT);
    if (fd < 0)
        return -1;

    memset(&sa, 0, sizeof sa);
    sa.nl_family = AF_NETLINK;
    sa.nl_pid = 0;
    sa.nl_groups = 1;
    if (bind(fd, (struct sockaddr *)&sa, sizeof sa) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static void drain_uevents(int nlfd, bool *power_ev, bool *hotplug_ev)
{
    char buf[4096];
    for (;;) {
        ssize_t len = recv(nlfd, buf, sizeof buf - 1, 0);
        if (len <= 0)
            break;
        buf[len] = '\0';
        for (ssize_t off = 0; off < len; ) {
            const char *line = buf + off;
            size_t slen = strlen(line);
            if (strncmp(line, "SUBSYSTEM=", 10) == 0) {
                const char *sub = line + 10;
                if (strcmp(sub, "power_supply") == 0)
                    *power_ev = true;
                else if (strcmp(sub, "usb") == 0 ||
                         strcmp(sub, "net") == 0 ||
                         strcmp(sub, "drm") == 0 ||
                         strcmp(sub, "pci") == 0 ||
                         strcmp(sub, "cpu") == 0)
                    *hotplug_ev = true;
            }
            off += (ssize_t)slen + 1;
        }
    }
}

static int ac_preset_idx = -1;   /* preset applied on AC power; -1 = restore */

static int apply_power_state(int bat, int preset_idx)
{
    int rc = 0;
    int idx = bat ? preset_idx : ac_preset_idx;
    printf("switching to %s profile (%s)\n",
           bat ? "battery" : "AC",
           idx >= 0 ? presets[idx].name : "restore");
    fflush(stdout);
    if (idx >= 0) {
        if (preset_apply(idx) != 0) {
            fprintf(stderr, "powertune daemon: %s\n", core_last_error());
            rc = -1;
        }
    } else {
        restore_all();
        if (core_last_error()[0]) {
            fprintf(stderr, "powertune daemon: %s\n", core_last_error());
            rc = -1;
        }
    }
    fflush(stdout);
    return rc;
}

static int run_daemon(int interval, int preset_idx, bool once)
{
    struct sigaction sa;
    int nlfd = -1;
    int last = -1; /* -1 unknown, 0 on AC, 1 on battery */
    int rc = 0;
    bool running = true;

    if (pipe2(sig_pipe, O_NONBLOCK | O_CLOEXEC) < 0) {
        perror("powertune: pipe2");
        return 1;
    }

    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sa.sa_flags = SA_RESTART;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);

    nlfd = open_uevent_socket();
    if (nlfd < 0 && core_get_root()[0] == '\0') {
        fprintf(stderr, "powertune daemon: netlink uevent unavailable, using periodic polling (%ds)\n",
                interval > 0 ? interval : DEFAULT_DAEMON_INTERVAL);
        if (interval == 0)
            interval = DEFAULT_DAEMON_INTERVAL;
    }

    /* Initial evaluation */
    last = on_battery() ? 1 : 0;
    if (last) {
        if (apply_power_state(1, preset_idx) != 0)
            rc = 1;
    } else if (ac_preset_idx >= 0 || profile_active()) {
        if (apply_power_state(0, preset_idx) != 0)
            rc = 1;
    }

    if (once) {
        if (nlfd >= 0)
            close(nlfd);
        close(sig_pipe[0]);
        close(sig_pipe[1]);
        sig_pipe[0] = sig_pipe[1] = -1;
        return rc;
    }

    while (running) {
        struct pollfd fds[2];
        nfds_t nfds = 1;
        int timeout_ms = (interval == 0) ? -1 : interval * 1000;
        int prc;

        fds[0].fd = sig_pipe[0];
        fds[0].events = POLLIN;
        fds[0].revents = 0;
        if (nlfd >= 0) {
            fds[1].fd = nlfd;
            fds[1].events = POLLIN;
            fds[1].revents = 0;
            nfds = 2;
        }

        prc = poll(fds, nfds, timeout_ms);
        if (prc < 0) {
            if (errno == EINTR)
                continue;
            perror("powertune daemon: poll");
            rc = 1;
            break;
        }

        if (fds[0].revents & POLLIN) {
            unsigned char sig_b;
            bool reload = false;
            while (read(sig_pipe[0], &sig_b, 1) == 1) {
                if (sig_b == SIGHUP)
                    reload = true;
                else
                    running = false;
            }
            if (!running)
                break;
            if (reload) {
                int bat = on_battery() ? 1 : 0;
                last = bat;
                if (bat)
                    apply_power_state(1, preset_idx);
                else
                    apply_power_state(0, preset_idx);
            }
        }

        bool power_ev = false, hotplug_ev = false;
        if (nfds == 2 && (fds[1].revents & POLLIN))
            drain_uevents(nlfd, &power_ev, &hotplug_ev);

        if (prc == 0 || power_ev || hotplug_ev) {
            int bat = on_battery() ? 1 : 0;
            if (bat != last) {
                apply_power_state(bat, preset_idx);
                last = bat;
            } else if (hotplug_ev && (bat || ac_preset_idx >= 0 || profile_active())) {
                if (core_reapply_active() != 0 && core_last_error()[0])
                    fprintf(stderr, "powertune daemon: hotplug reapply: %s\n", core_last_error());
            }
        }
    }

    restore_all();
    printf("powertune daemon stopped; settings restored.\n");
    fflush(stdout);

    if (nlfd >= 0)
        close(nlfd);
    close(sig_pipe[0]);
    close(sig_pipe[1]);
    sig_pipe[0] = sig_pipe[1] = -1;
    return rc;
}

/* ---------- main ---------- */

static void usage(FILE *out)
{
    fprintf(out,
        "usage: powertune [command] [args] [options]\n\n"
        "commands:\n"
        "  (none)                    status and presets; as root, every low-level option too\n"
        "  status                    battery, CPU, GPU, memory and top processes\n"
        "  presets                   list presets: 1 Power saver, 2 Balanced, 3 Performance,\n"
        "                            4 Ultra performance\n"
        "  top [--count N]           process lists sorted by CPU and by RAM\n"
        "  audit                     show every option's status, support and conflicts\n"
        "  apply [--battery]         apply preset (default: Power saver) when on battery\n"
        "  preset <name|1..4>        apply preset: saver, balanced, performance, ultra\n"
        "                            (re-runs itself through sudo when needed)\n"
        "  set <opt|all> <level>     set option (or 'all') to off | balanced | max | perf | ultra\n"
        "  restore                   undo every active change\n"
        "  trim [--force]            drop page cache / compact memory under pressure\n"
        "  daemon [options]          event-driven AC/battery & hotplug daemon\n\n"
        "options:\n"
        "  --root <dir>              sysfs/procfs/run root prefix (for testing)\n"
        "  --dry-run                 simulate changes without writing sysfs or state\n"
        "  --json                    machine-readable JSON output (status, top, audit, trim)\n"
        "  --preset <name|1..4>      preset for apply/daemon on battery (default: saver)\n"
        "  --ac-preset <name|1..4>   daemon: preset to apply on AC (default: restore originals)\n"
        "  --brightness <1-100>      screen brightness target (default: 40)\n"
        "  --brighten                allow brightness option to raise current level\n"
        "  --battery                 apply even when on AC power\n"
        "  --force                   force memory trim even when RAM is healthy\n"
        "  --count <N>               process count for top (1-1000, default: 15)\n"
        "  --interval <S>            daemon fallback interval in seconds (0=uevent only, default: 60)\n"
        "  --once                    run one daemon evaluation pass and exit\n"
        "  -h, --help                show this help\n\n"
        "option keys for 'set':\n"
        "  cpu_gov, epp, turbo, platform, gpu_pm, pcie_aspm, pci_pm, sata_alpm,\n"
        "  brightness, vm_mem, writeback, nmi, audio, usb, wifi, eth_pm, rapl,\n"
        "  cpu_floor, cstates, all   ('powertune audit' shows each option's levels)\n\n"
        "For an interactive interface, run powertune-tui.\n");
}

int main(int argc, char **argv)
{
    const char *cmd = NULL;
    const char *pos[2] = { NULL, NULL };
    int npos = 0;

    const char *root_dir = NULL;
    const char *preset_name = "saver";
    const char *ac_preset_name = NULL;
    int brightness = 40;
    int interval = DEFAULT_DAEMON_INTERVAL;
    int count = DEFAULT_TOP_COUNT;
    bool force_battery = false;
    bool dry_run = false;
    bool json = false;
    bool brighten = false;
    bool force_trim = false;
    bool daemon_once = false;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
            usage(stdout);
            return 0;
        } else if (strcmp(a, "--battery") == 0) {
            force_battery = true;
        } else if (strcmp(a, "--dry-run") == 0) {
            dry_run = true;
        } else if (strcmp(a, "--json") == 0) {
            json = true;
        } else if (strcmp(a, "--brighten") == 0) {
            brighten = true;
        } else if (strcmp(a, "--force") == 0) {
            force_trim = true;
        } else if (strcmp(a, "--once") == 0) {
            daemon_once = true;
        } else if (strcmp(a, "--root") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "powertune: --root requires a directory\n");
                return 2;
            }
            root_dir = argv[++i];
        } else if (strcmp(a, "--preset") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "powertune: --preset requires a name or number\n");
                return 2;
            }
            preset_name = argv[++i];
        } else if (strcmp(a, "--ac-preset") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "powertune: --ac-preset requires a name or number\n");
                return 2;
            }
            ac_preset_name = argv[++i];
        } else if (strcmp(a, "--brightness") == 0) {
            if (i + 1 >= argc || !parse_int_strict(argv[i + 1], 1, 100, &brightness)) {
                fprintf(stderr, "powertune: --brightness requires an integer 1-100\n");
                return 2;
            }
            i++;
        } else if (strcmp(a, "--interval") == 0) {
            if (i + 1 >= argc || !parse_int_strict(argv[i + 1], 0, 86400, &interval)) {
                fprintf(stderr, "powertune: --interval requires an integer 0-86400\n");
                return 2;
            }
            i++;
        } else if (strcmp(a, "--count") == 0) {
            if (i + 1 >= argc || !parse_int_strict(argv[i + 1], 1, 1000, &count)) {
                fprintf(stderr, "powertune: --count requires an integer 1-1000\n");
                return 2;
            }
            i++;
        } else if (a[0] == '-') {
            fprintf(stderr, "powertune: unknown option '%s'\n\n", a);
            usage(stderr);
            return 2;
        } else if (!cmd) {
            cmd = a;
        } else if (npos < 2) {
            pos[npos++] = a;
        } else {
            fprintf(stderr, "powertune: unexpected argument '%s'\n\n", a);
            usage(stderr);
            return 2;
        }
    }

    bool no_cmd = (cmd == NULL);
    saved_argv = argv;
    if (!cmd)
        cmd = "status";

    if (root_dir)
        core_set_root(root_dir);
    core_set_brightness(brightness);
    core_set_dim_only(!brighten);
    core_set_dry_run(dry_run);
    core_set_verbose(!dry_run && !json);

    if (strcmp(cmd, "status") == 0) {
        if (npos > 0) {
            fprintf(stderr, "powertune: unexpected argument '%s'\n", pos[0]);
            return 2;
        }
        print_status_header(json);
        if (json)
            return 0;
        if (no_cmd) {
            /* Bare 'powertune': everyday users get the presets; root (or a
             * test root) also gets every low-level option. */
            putchar('\n');
            cmd_presets(false);
            if (geteuid() == 0 || core_get_root()[0] != '\0') {
                putchar('\n');
                cmd_audit(false);
                printf("\nChange one option: powertune set <key> <level>\n");
            } else {
                printf("Run 'sudo powertune' to see and tune every low-level option.\n");
            }
            return 0;
        }
        print_processes(5, false);
        return 0;
    }

    if (strcmp(cmd, "presets") == 0) {
        if (npos > 0) {
            fprintf(stderr, "powertune: unexpected argument '%s'\n", pos[0]);
            return 2;
        }
        return cmd_presets(json);
    }

    if (strcmp(cmd, "top") == 0) {
        if (npos > 0) {
            fprintf(stderr, "powertune: unexpected argument '%s'\n", pos[0]);
            return 2;
        }
        print_processes(count, json);
        return 0;
    }

    if (strcmp(cmd, "audit") == 0) {
        if (npos > 0) {
            fprintf(stderr, "powertune: unexpected argument '%s'\n", pos[0]);
            return 2;
        }
        return cmd_audit(json);
    }

    if (strcmp(cmd, "apply") == 0) {
        int idx;
        if (npos > 0) {
            fprintf(stderr, "powertune: unexpected argument '%s'\n", pos[0]);
            return 2;
        }
        require_root();
        idx = preset_find(preset_name);
        if (idx < 0) {
            fprintf(stderr, "powertune: unknown preset '%s'\n", preset_name);
            return 2;
        }
        if (force_battery || on_battery()) {
            int rc;
            if (dry_run)
                core_dry_run_clear();
            rc = preset_apply(idx);
            if (dry_run)
                print_dry_run_items(json);
            if (rc != 0) {
                fprintf(stderr, "powertune: %s\n", core_last_error());
                return 1;
            }
            if (!dry_run && !json)
                printf("Preset '%s' applied. Undo with: sudo powertune restore\n",
                       presets[idx].name);
        } else {
            if (dry_run && json)
                print_dry_run_items(true);
            else if (!json)
                printf("On AC power: nothing to do (use --battery to force '%s').\n",
                       presets[idx].name);
        }
        return 0;
    }

    if (strcmp(cmd, "preset") == 0) {
        int idx, rc;
        if (npos != 1) {
            fprintf(stderr, "powertune: usage: powertune preset <name|1..%d>\n", npresets);
            return 2;
        }
        require_root_or_sudo();
        idx = preset_find(pos[0]);
        if (idx < 0) {
            fprintf(stderr, "powertune: unknown preset '%s' (expected 1-%d or name)\n",
                    pos[0], npresets);
            return 2;
        }
        if (dry_run)
            core_dry_run_clear();
        rc = preset_apply(idx);
        if (dry_run)
            print_dry_run_items(json);
        if (rc != 0) {
            fprintf(stderr, "powertune: %s\n", core_last_error());
            return 1;
        }
        if (!dry_run && !json)
            printf("Preset '%s' applied.\n", presets[idx].name);
        return 0;
    }

    if (strcmp(cmd, "set") == 0) {
        int lvl;
        int rc = 0;
        if (npos != 2) {
            fprintf(stderr, "powertune: usage: powertune set <option|all> <off|balanced|max|perf|ultra>\n");
            return 2;
        }
        if (!parse_level_arg(pos[1], &lvl)) {
            fprintf(stderr, "powertune: invalid level '%s' (expected off, balanced, max, perf, ultra)\n",
                    pos[1]);
            return 2;
        }
        require_root();
        if (dry_run)
            core_dry_run_clear();

        if (strcasecmp(pos[0], "all") == 0) {
            for (int id = 0; id < OPT_COUNT; id++) {
                /* 'all' skips options that have no such level (e.g. brightness/perf) */
                if (!opt_level_supported(id, lvl))
                    continue;
                if (opt_set_level(id, lvl) != 0)
                    rc = -1;
            }
            if (dry_run)
                print_dry_run_items(json);
            if (rc != 0) {
                fprintf(stderr, "powertune: %s\n", core_last_error());
                return 1;
            }
            if (!dry_run && !json)
                printf("All options set to %s.\n", level_str(lvl));
        } else {
            int id = find_option(pos[0]);
            if (id < 0) {
                fprintf(stderr, "powertune: unknown option '%s'\n", pos[0]);
                return 2;
            }
            if (!opt_level_supported(id, lvl)) {
                char lv[48];
                levels_list(id, lv, sizeof lv);
                fprintf(stderr, "powertune: option '%s' has no '%s' level (available: off/%s)\n",
                        opt_keys[id], level_str(lvl), lv);
                return 2;
            }
            rc = opt_set_level(id, lvl);
            if (dry_run)
                print_dry_run_items(json);
            if (rc != 0) {
                fprintf(stderr, "powertune: %s\n", core_last_error());
                return 1;
            }
            if (!dry_run && !json)
                printf("Option '%s' (%s) set to %s.\n",
                       opt_keys[id], option_info[id].name, level_str(lvl));
        }
        return 0;
    }

    if (strcmp(cmd, "restore") == 0) {
        int n;
        if (npos > 0) {
            fprintf(stderr, "powertune: unexpected argument '%s'\n", pos[0]);
            return 2;
        }
        require_root_or_sudo();
        if (dry_run)
            core_dry_run_clear();
        n = restore_all();
        if (dry_run)
            print_dry_run_items(json);
        if (n < 0 || core_last_error()[0] != '\0') {
            fprintf(stderr, "powertune: %s\n", core_last_error());
            return 1;
        }
        if (!dry_run && !json) {
            if (n == 0)
                printf("Nothing to restore.\n");
            else
                printf("Restored %d setting%s.\n", n, n == 1 ? "" : "s");
        }
        return 0;
    }

    if (strcmp(cmd, "trim") == 0) {
        if (npos > 0) {
            fprintf(stderr, "powertune: unexpected argument '%s'\n", pos[0]);
            return 2;
        }
        require_root();
        return cmd_trim(force_trim, json);
    }

    if (strcmp(cmd, "daemon") == 0) {
        int idx;
        if (npos > 0) {
            fprintf(stderr, "powertune: unexpected argument '%s'\n", pos[0]);
            return 2;
        }
        require_root();
        idx = preset_find(preset_name);
        if (idx < 0) {
            fprintf(stderr, "powertune: unknown preset '%s'\n", preset_name);
            return 2;
        }
        if (ac_preset_name) {
            ac_preset_idx = preset_find(ac_preset_name);
            if (ac_preset_idx < 0) {
                fprintf(stderr, "powertune: unknown AC preset '%s'\n", ac_preset_name);
                return 2;
            }
        }
        return run_daemon(interval, idx, daemon_once);
    }

    fprintf(stderr, "powertune: unknown command '%s'\n\n", cmd);
    usage(stderr);
    return 2;
}
