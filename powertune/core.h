/*
 * core.h - shared logic for powertune (CLI) and powertune-tui
 *
 * Each power-saving "option" owns a set of sysfs/procfs/tool knobs. Enabling an
 * option records the original value of every knob it touches in
 * <root>/run/powertune.state (v2, escaped, flock-protected, atomic rename)
 * before writing the new one; disabling it writes the recorded originals back.
 * Options support multi-level intensity and can be toggled individually or
 * via presets. Levels are categorical, not a single scale:
 *   OFF       - untouched (original values)
 *   BALANCED  - moderate power saving
 *   MAX       - maximum power saving
 *   PERF      - tuned for speed (turbo on, performance EPP/firmware profile...)
 *   ULTRA     - everything pushed to its limits (performance governor,
 *               no runtime PM, raised power limits...)
 * Not every option has every level; see opt_level_supported().
 */
#ifndef POWERTUNE_CORE_H
#define POWERTUNE_CORE_H

#include <stdbool.h>
#include <stddef.h>

enum {
    OPT_CPU_GOV,      /* CPU frequency governor (powersave/schedutil) */
    OPT_EPP,          /* energy performance preference / EPB fallback */
    OPT_TURBO,        /* turbo / boost off                            */
    OPT_PLATFORM,     /* firmware quiet / low-power platform profile  */
    OPT_GPU_PM,       /* GPU DPM / frequency cap & runtime PM         */
    OPT_PCIE_ASPM,    /* PCIe Active State Power Management           */
    OPT_PCI_PM,       /* runtime PM for PCI, NVMe & I2C devices       */
    OPT_SATA_ALPM,    /* SATA / AHCI link power management            */
    OPT_BRIGHTNESS,   /* screen dimmed to brightness target           */
    OPT_VM_MEM,       /* ZRAM-aware swappiness, page-cluster & VM     */
    OPT_WRITEBACK,    /* batched disk writeback & laptop mode         */
    OPT_NMI,          /* NMI watchdog off                             */
    OPT_AUDIO,        /* audio codec & controller power save          */
    OPT_USB,          /* USB autosuspend (not HID/audio/HID-hubs)     */
    OPT_WIFI,         /* Wi-Fi power save                             */
    OPT_ETH_PM,       /* Ethernet WoL off, EEE on & NIC runtime PM    */
    OPT_RAPL,         /* CPU package power limits (RAPL PL1/PL2)      */
    OPT_CPU_FLOOR,    /* HWP dynamic boost & CPU minimum clock        */
    OPT_CSTATES,      /* deep CPU idle states (latency vs. power)     */
    OPT_COUNT
};

enum {
    OPT_LEVEL_OFF = 0,
    OPT_LEVEL_BALANCED = 1,
    OPT_LEVEL_MAX = 2,
    OPT_LEVEL_PERF = 3,
    OPT_LEVEL_ULTRA = 4,
    OPT_LEVEL_COUNT
};

typedef enum {
    OPT_STATUS_UNAVAILABLE = 0,
    OPT_STATUS_OFF,
    OPT_STATUS_ON,
    OPT_STATUS_PARTIAL
} OptStatus;

typedef struct {
    const char *name;   /* short label shown in lists */
    const char *info;   /* what it does, effect, trade-off */
} OptionInfo;

typedef struct {
    const char *key;        /* short CLI name: saver, balanced, performance, ultra */
    const char *name;
    const char *info;
    int level[OPT_COUNT];   /* OPT_LEVEL_* per option */
} Preset;

/* Preset indexes (stable: stored in the state file). */
enum {
    PRESET_SAVER = 0,
    PRESET_BALANCED = 1,
    PRESET_PERFORMANCE = 2,
    PRESET_ULTRA = 3
};

extern const OptionInfo option_info[OPT_COUNT];
extern const Preset presets[];
extern const int npresets;

typedef struct {
    bool on_battery;
    bool has_battery;
    int bat_count;
    char ac_source[32];
    char bat_status[32];
    int capacity;
    double watts;
    double hours_left;          /* < 0 when unknown */
    char governor[32];
    char epp[64];
    char cpufreq_driver[32];
    bool mixed_gov;
    bool mixed_epp;
    char turbo[16];
    char platform[64];
    char aspm_policy[64];
    int gpu_freq_mhz;           /* < 0 when unknown */
    int gpu_max_mhz;            /* < 0 when unknown */
    double avg_ghz;
    int ncpu;
    double ram_total_gib, ram_used_gib, ram_avail_gib;
    double swap_total_gib, swap_used_gib;
    bool has_zram;
    double swap_zram_gib;
    int active_knobs;
    int active_preset;          /* preset index or -1 if custom/none */
    int brightness_pct;
} SysInfo;

typedef struct {
    int opt_id;
    char path[320];
    char current[128];
    char target[128];
    bool is_cmd;
} DryRunItem;

typedef struct {
    double avail_before_gib;
    double avail_after_gib;
    double total_gib;
    double psi_some_avg10;      /* < 0 when PSI unavailable */
    double psi_full_avg10;      /* < 0 when PSI unavailable */
    bool skipped;
    bool compacted;
    char reason[128];
} TrimResult;

typedef struct {
    char service[64];
    char detail[192];
} AuditConflict;

/* Errors and verbose output. The TUI keeps verbose off so nothing prints
 * over the screen; the CLI turns it on. */
void core_set_verbose(bool on);
const char *core_last_error(void);

/* Root prefix for testing / alternate sysfs/proc/run trees.
 * If not explicitly set, POWERTUNE_ROOT env var is honored if non-empty. */
void core_set_root(const char *prefix);
const char *core_get_root(void);

/* Dry-run mode simulates changes without writing sysfs/procfs or state. */
void core_set_dry_run(bool on);
bool core_get_dry_run(void);
int core_dry_run_count(void);
const DryRunItem *core_dry_run_item(int index);
void core_dry_run_clear(void);

/* Brightness options: dim_only defaults to true (never brightens screen). */
void core_set_dim_only(bool on);
bool core_get_dim_only(void);
void core_set_brightness(int pct);
int core_get_brightness(void);
int core_get_active_preset(void);

/* Option state & mutations. */
void state_load(void);
OptStatus opt_status(int id);
bool opt_supported(int id);
bool opt_level_supported(int id, int level);  /* does option have this level */
const char *opt_level_name(int level);        /* off/balanced/max/perf/ultra */
int opt_level(int id);
bool opt_is_on(int id);
int opt_set_level(int id, int level);    /* 0 = ok, -1 = error */
int opt_set(int id, bool on);            /* 0 = ok, -1 = error (level BALANCED if on) */
int preset_apply(int index);             /* 0 = ok, -1 = some change failed */
int preset_apply_name(const char *name);
int preset_find(const char *name);       /* index or -1 if not found */
int restore_all(void);                   /* returns number of entries restored */
int core_reapply_active(void);           /* re-apply active options (e.g. hotplug) */
bool profile_active(void);               /* any setting currently changed by us */

/* Telemetry & maintenance. */
void sysinfo_read(SysInfo *si);
bool on_battery(void);
int core_trim_memory(bool force, TrimResult *out);
int core_detect_conflicts(AuditConflict *out, int max_out);

#endif
