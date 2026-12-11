// SPDX-License-Identifier: MIT
// ovrclock: a kaiHEN plugin that holds the Switch 2's CPU, GPU and memory
// clocks at per-game rates.
//
// Install as /kaihen/plugins/ovrclock.nso. Settings live in
// sdmc:/ovrclock/config.ini; the companion app edits them through the
// plugin's IPC service ("ovrclock", see common/ovrclock_ipc.h).
//
// How it works: every 500 ms it checks which game runs (pm:dmnt) and picks
// that game's profile, or the [default] profile, in its handheld or docked
// half. For each clock with a rate it sets that rate through clkrst, and sets
// it again whenever the system changes it (a dock change, sleep, the game's
// own performance setting). The rate the system last chose is remembered and
// put back when no profile applies, when no game runs, when the SoC reaches
// the temperature limit, and when the plugin stops.
//
// Every 2 s it reads the SoC and board temperatures (ts) and the CPU
// voltage (rgltr) over sessions it opens once and keeps. Every 6 s it checks
// whether the console is docked (apm), opening apm only for that one read.
//
// Service lookups: only clkrst, pm:dmnt, ts, apm and rgltr, all known to
// exist on Switch 2. Through kaiHEN's SM proxy, a lookup of a service that does not
// exist stalls HEN and every program (kaiHEN hen/source/sm_proxy.hpp), so no
// other names are looked up.
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <switch.h>
#include <kaihen/plugin.h>
#include "ovrclock_ipc.h"

// Newer libkaihen lets a plugin clean up when HEN stops it; the devkit
// 20261115b does not have it yet. Declared weak: with an older library it is
// NULL, and HEN then ends the plugin at once, without putting the system's
// clocks back (they return at the next sleep, dock change or game start).
Result pluginServiceAcceptExit(PluginService* service, Handle* out_event) __attribute__((weak));

u32 __nx_applet_type = AppletType_None;
size_t __nx_heap_size = 0x200000;

void __appInit(void) {}
void __appExit(void) {}

#define DIR_PATH "/ovrclock"
#define CONFIG_PATH "/ovrclock/config.ini"
#define CONFIG_TMP_PATH "/ovrclock/config.ini.tmp"
#define LOG_PATH "/ovrclock/ovrclock.log"
#define RECENT_PATH "/ovrclock/recent.txt"
#define RECENT_TMP_PATH "/ovrclock/recent.txt.tmp"
#define MAX_RECENT 24
#define LOG_MAX_SIZE (64 * 1024)
#define CONFIG_MAX_SIZE (16 * 1024)
#define MAX_PROFILES 128
#define POLL_NS 500000000LL
#define SENSOR_EVERY 4                // polls between temperature/voltage reads (2 s)
#define MODE_EVERY 3                  // sensor reads between docked checks (6 s)
#define REOPEN_AFTER 30               // sensor reads before retrying a session that would not open (60 s)
#define DEFAULT_TEMP_LIMIT_C 80
#define TEMP_HYSTERESIS_C 5           // clocks come back this far below the limit

//-----------------------------------------------------------------------------
// State
//-----------------------------------------------------------------------------

typedef struct {
    u64 program_id;
    u32 hz[OvrMode_Count][OvrModule_Count];
} Profile;

typedef struct {
    const char* name;  // also the config key
    PcvModuleId id;
    ClkrstSession session;
    bool open;
    u32 min_hz, max_hz;
    bool overriding;   // ovrclock holds this clock
    u32 requested_hz;  // the rate ovrclock asked for
    u32 applied_hz;    // the rate the clock reported right after
    u32 system_hz;     // the rate the system chose
    u32 failed_hz;     // last rate that clkrst refused, so it is logged once
} Clock;

static Clock g_clocks[OvrModule_Count] = {
    [OvrModule_Cpu] = {.name = "cpu", .id = PcvModuleId_CpuBus},
    [OvrModule_Gpu] = {.name = "gpu", .id = PcvModuleId_GPU},
    [OvrModule_Mem] = {.name = "mem", .id = PcvModuleId_EMC},
};

static Mutex g_lock;
static bool g_enabled = true;
static Profile g_profiles[MAX_PROFILES];  // [0..g_profile_count), default has program_id 0
static size_t g_profile_count;
static u64 g_program_id;                  // running game, 0 if none
static u64 g_last_pid;
static u64 g_recent[MAX_RECENT];          // most recent first, 0-terminated

static u32 g_temp_limit_c = DEFAULT_TEMP_LIMIT_C;  // 0 = off
static bool g_too_hot;                    // at the limit: clocks left to the system
static s16 g_soc_dc = OVRCLOCK_TEMP_UNKNOWN, g_pcb_dc = OVRCLOCK_TEMP_UNKNOWN;
static bool g_mode_known, g_docked;
static bool g_have_ts;
static u32 g_cpu_uv;                       // CPU rail voltage, microvolts
static bool g_voltage_known;               // g_cpu_uv holds a real reading
static bool g_rgltr_logged;                // first rgltr failure logged once
static u32 g_cpu_uv_logged;                // last CPU voltage written to the log

// Log a CPU voltage change only when it moves this much, so the 2 s polling
// does not flood the log.
#define VOLTAGE_LOG_STEP_UV 10000u
static const char* const g_mode_names[OvrMode_Count] = {"handheld", "docked"};

static FsFileSystem g_sd;
static bool g_sd_open;

//-----------------------------------------------------------------------------
// SD helpers
//-----------------------------------------------------------------------------

static void appendLog(const char* fmt, ...) {
    if (!g_sd_open) return;
    char line[192];
    u64 ms = armTicksToNs(armGetSystemTick()) / 1000000;
    int n = snprintf(line, sizeof(line), "[%6lu.%03lu] ", ms / 1000, ms % 1000);
    va_list args;
    va_start(args, fmt);
    n += vsnprintf(line + n, sizeof(line) - n, fmt, args);
    va_end(args);
    if (n >= (int)sizeof(line)) n = sizeof(line) - 1;

    fsFsCreateFile(&g_sd, LOG_PATH, 0, 0);
    FsFile file;
    if (R_FAILED(fsFsOpenFile(&g_sd, LOG_PATH, FsOpenMode_Write | FsOpenMode_Append, &file)))
        return;
    s64 size = 0;
    fsFileGetSize(&file, &size);
    fsFileWrite(&file, size, line, n, FsWriteOption_Flush);
    fsFileClose(&file);
}

static void trimLog(void) {
    FsFile file;
    if (R_FAILED(fsFsOpenFile(&g_sd, LOG_PATH, FsOpenMode_Read, &file))) return;
    s64 size = 0;
    fsFileGetSize(&file, &size);
    fsFileClose(&file);
    if (size > LOG_MAX_SIZE) fsFsDeleteFile(&g_sd, LOG_PATH);
}

static bool writeFile(const char* tmp_path, const char* path, const char* data, size_t len) {
    fsFsDeleteFile(&g_sd, tmp_path);
    if (R_FAILED(fsFsCreateFile(&g_sd, tmp_path, (s64)len, 0))) return false;
    FsFile file;
    if (R_FAILED(fsFsOpenFile(&g_sd, tmp_path, FsOpenMode_Write, &file))) return false;
    Result rc = fsFileWrite(&file, 0, data, len, FsWriteOption_Flush);
    fsFileClose(&file);
    if (R_FAILED(rc)) return false;
    fsFsDeleteFile(&g_sd, path);
    return R_SUCCEEDED(fsFsRenameFile(&g_sd, tmp_path, path));
}

//-----------------------------------------------------------------------------
// Profiles and config
//-----------------------------------------------------------------------------

static Profile* findProfile(u64 program_id) {
    for (size_t i = 0; i < g_profile_count; i++)
        if (g_profiles[i].program_id == program_id) return &g_profiles[i];
    return NULL;
}

static Profile* addProfile(u64 program_id) {
    Profile* p = findProfile(program_id);
    if (p) return p;
    if (g_profile_count == MAX_PROFILES) return NULL;
    p = &g_profiles[g_profile_count++];
    memset(p, 0, sizeof(*p));
    p->program_id = program_id;
    return p;
}

static void removeProfile(u64 program_id) {
    Profile* p = findProfile(program_id);
    if (!p) return;
    *p = g_profiles[--g_profile_count];
}

static char* trim(char* s) {
    while (*s == ' ' || *s == '\t') s++;
    char* end = s + strlen(s);
    while (end > s && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r')) *--end = 0;
    return s;
}

// "1100.8" (MHz) -> 1100800000 Hz. Returns false for anything else.
static bool parseMhz(const char* s, u32* out_hz) {
    u64 whole = 0, frac = 0, scale = 1000000;
    bool digits = false;
    for (; *s >= '0' && *s <= '9'; s++, digits = true) whole = whole * 10 + (*s - '0');
    if (*s == '.') {
        for (s++; *s >= '0' && *s <= '9'; s++, digits = true) {
            if (scale > 1) {
                scale /= 10;
                frac += (u64)(*s - '0') * scale;
            }
        }
    }
    if (!digits || *s) return false;
    u64 hz = whole * 1000000 + frac;
    if (hz > 0xFFFFFFFFULL) return false;
    *out_hz = (u32)hz;
    return true;
}

static bool parseHex64(const char* s, u64* out) {
    u64 v = 0;
    int n = 0;
    for (; *s; s++, n++) {
        int d;
        if (*s >= '0' && *s <= '9') d = *s - '0';
        else if (*s >= 'a' && *s <= 'f') d = *s - 'a' + 10;
        else if (*s >= 'A' && *s <= 'F') d = *s - 'A' + 10;
        else return false;
        v = (v << 4) | (u64)d;
    }
    if (n != 16) return false;
    *out = v;
    return true;
}

static void loadConfig(void) {
    g_enabled = true;
    g_temp_limit_c = DEFAULT_TEMP_LIMIT_C;
    g_profile_count = 0;
    if (!g_sd_open) return;

    static char buf[CONFIG_MAX_SIZE + 1];
    FsFile file;
    if (R_FAILED(fsFsOpenFile(&g_sd, CONFIG_PATH, FsOpenMode_Read, &file))) {
        appendLog("config: none, using defaults\n");
        return;
    }
    u64 read = 0;
    fsFileRead(&file, 0, buf, CONFIG_MAX_SIZE, FsReadOption_None, &read);
    fsFileClose(&file);
    buf[read] = 0;

    enum { SecNone, SecMain, SecProfile } section = SecNone;
    Profile* profile = NULL;
    int line_no = 0;
    for (char* line = buf; line && *line;) {
        char* next = strchr(line, '\n');
        if (next) *next++ = 0;
        line_no++;
        char* s = trim(line);
        char* comment = strchr(s, ';');
        if (comment) *comment = 0;
        comment = strchr(s, '#');
        if (comment) *comment = 0;
        s = trim(s);

        if (*s == '[') {
            char* end = strchr(s, ']');
            if (end) *end = 0;
            const char* name = s + 1;
            u64 program_id;
            profile = NULL;
            if (strcmp(name, "ovrclock") == 0) {
                section = SecMain;
            } else if (strcmp(name, "default") == 0) {
                section = SecProfile;
                profile = addProfile(OVRCLOCK_DEFAULT_PROFILE);
            } else if (strncmp(name, "game.", 5) == 0 && parseHex64(name + 5, &program_id) &&
                       program_id != 0) {
                section = SecProfile;
                profile = addProfile(program_id);
            } else {
                section = SecNone;
                appendLog("config line %d: unknown section [%s]\n", line_no, name);
            }
        } else if (*s) {
            char* eq = strchr(s, '=');
            if (!eq) goto next_line;
            *eq = 0;
            char* key = trim(s);
            char* value = trim(eq + 1);
            if (section == SecMain && strcmp(key, "enabled") == 0) {
                g_enabled = strcmp(value, "0") != 0 && strcmp(value, "false") != 0;
            } else if (section == SecMain && strcmp(key, "temp_limit") == 0) {
                u32 hz;  // whole degrees, parsed as "MHz" and scaled back
                if (parseMhz(value, &hz) && hz / 1000000 <= 120) g_temp_limit_c = hz / 1000000;
                else appendLog("config line %d: bad temp_limit '%s'\n", line_no, value);
            } else if (section == SecProfile && profile) {
                // "cpu" sets both modes; "handheld_cpu" / "docked_cpu" one.
                for (int m = 0; m < OvrModule_Count; m++) {
                    char handheld[24], docked[24];
                    snprintf(handheld, sizeof(handheld), "handheld_%s", g_clocks[m].name);
                    snprintf(docked, sizeof(docked), "docked_%s", g_clocks[m].name);
                    bool both = strcmp(key, g_clocks[m].name) == 0;
                    bool h = both || strcmp(key, handheld) == 0;
                    bool d = both || strcmp(key, docked) == 0;
                    if (!h && !d) continue;
                    u32 hz;
                    if (!parseMhz(value, &hz)) {
                        appendLog("config line %d: bad MHz '%s'\n", line_no, value);
                        continue;
                    }
                    if (h) profile->hz[OvrMode_Handheld][m] = hz;
                    if (d) profile->hz[OvrMode_Docked][m] = hz;
                }
            }
        }
    next_line:
        line = next;
    }
    appendLog("config: loaded, enabled=%d, temp_limit=%u C, %u profile(s)\n", g_enabled,
              g_temp_limit_c, (unsigned)g_profile_count);
}

static int formatMhz(char* out, size_t size, u32 hz) {
    u32 khz = (hz % 1000000) / 1000;
    if (khz == 0) return snprintf(out, size, "%u", hz / 1000000);
    int n = snprintf(out, size, "%u.%03u", hz / 1000000, khz);
    while (n > 0 && out[n - 1] == '0') out[--n] = 0;  // 1100.800 -> 1100.8
    return n;
}

static void saveConfig(void) {
    if (!g_sd_open) return;
    static char buf[CONFIG_MAX_SIZE];
    size_t len = 0;
#define EMIT(...) \
    do { \
        int n_ = snprintf(buf + len, sizeof(buf) - len, __VA_ARGS__); \
        if (n_ > 0) len += (size_t)n_; \
        if (len >= sizeof(buf)) len = sizeof(buf) - 1; \
    } while (0)

    EMIT("; ovrclock settings. Rates are in MHz; 0 or a missing key leaves\n"
         "; that clock to the system. temp_limit is the SoC temperature in C at\n"
         "; which clocks go back to the system (0 = off). The companion app\n"
         "; rewrites this file.\n\n");
    EMIT("[ovrclock]\nenabled = %d\ntemp_limit = %u\n", g_enabled ? 1 : 0, g_temp_limit_c);
    // The default profile first, then the games.
    for (int pass = 0; pass < 2; pass++) {
        for (size_t i = 0; i < g_profile_count; i++) {
            const Profile* p = &g_profiles[i];
            if ((pass == 0) != (p->program_id == OVRCLOCK_DEFAULT_PROFILE)) continue;
            if (p->program_id == OVRCLOCK_DEFAULT_PROFILE) EMIT("\n[default]\n");
            else EMIT("\n[game.%016lX]\n", p->program_id);
            for (int mode = 0; mode < OvrMode_Count; mode++) {
                for (int m = 0; m < OvrModule_Count; m++) {
                    char mhz[24];
                    formatMhz(mhz, sizeof(mhz), p->hz[mode][m]);
                    EMIT("%s_%s = %s\n", g_mode_names[mode], g_clocks[m].name, mhz);
                }
            }
        }
    }
#undef EMIT
    fsFsCreateDirectory(&g_sd, DIR_PATH);
    if (!writeFile(CONFIG_TMP_PATH, CONFIG_PATH, buf, len)) appendLog("config: save FAILED\n");
}

//-----------------------------------------------------------------------------
// Recently played games
//
// The app lists these first: the games the plugin has seen run.
//-----------------------------------------------------------------------------

static void loadRecent(void) {
    memset(g_recent, 0, sizeof(g_recent));
    if (!g_sd_open) return;
    char buf[MAX_RECENT * 18 + 1];
    FsFile file;
    if (R_FAILED(fsFsOpenFile(&g_sd, RECENT_PATH, FsOpenMode_Read, &file))) return;
    u64 read = 0;
    fsFileRead(&file, 0, buf, sizeof(buf) - 1, FsReadOption_None, &read);
    fsFileClose(&file);
    buf[read] = 0;
    size_t n = 0;
    for (char* line = buf; line && *line && n < MAX_RECENT;) {
        char* next = strchr(line, '\n');
        if (next) *next++ = 0;
        u64 id;
        if (parseHex64(trim(line), &id) && id) g_recent[n++] = id;
        line = next;
    }
}

static void noteRecent(u64 program_id) {
    if (!program_id || g_recent[0] == program_id) return;
    size_t i = 0;
    while (i < MAX_RECENT - 1 && g_recent[i] && g_recent[i] != program_id) i++;
    memmove(&g_recent[1], &g_recent[0], i * sizeof(u64));
    g_recent[0] = program_id;
    if (!g_sd_open) return;
    char buf[MAX_RECENT * 18];
    size_t len = 0;
    for (size_t j = 0; j < MAX_RECENT && g_recent[j]; j++)
        len += snprintf(buf + len, sizeof(buf) - len, "%016lX\n", g_recent[j]);
    writeFile(RECENT_TMP_PATH, RECENT_PATH, buf, len);
}

// The index-th game for the app: recent games, then profiled games not in it.
static u64 gameAt(u32 index) {
    u32 n = 0;
    for (size_t i = 0; i < MAX_RECENT && g_recent[i]; i++)
        if (n++ == index) return g_recent[i];
    for (size_t i = 0; i < g_profile_count; i++) {
        u64 id = g_profiles[i].program_id;
        if (id == OVRCLOCK_DEFAULT_PROFILE) continue;
        bool seen = false;
        for (size_t j = 0; j < MAX_RECENT && g_recent[j]; j++) seen |= g_recent[j] == id;
        if (!seen && n++ == index) return id;
    }
    return 0;
}

//-----------------------------------------------------------------------------
// Clocks
//-----------------------------------------------------------------------------

static void openClocks(void) {
    for (int m = 0; m < OvrModule_Count; m++) {
        Clock* c = &g_clocks[m];
        Result rc = clkrstOpenSession(&c->session, c->id, 3);
        if (R_FAILED(rc)) {
            appendLog("%s: clkrstOpenSession FAILED 0x%08X\n", c->name, rc);
            continue;
        }
        u32 rates[8] = {};
        PcvClockRatesListType type = PcvClockRatesListType_Invalid;
        s32 count = 0;
        rc = clkrstGetPossibleClockRates(&c->session, rates, 8, &type, &count);
        if (R_FAILED(rc) || count <= 0) {
            appendLog("%s: GetPossibleClockRates FAILED 0x%08X\n", c->name, rc);
            clkrstCloseSession(&c->session);
            continue;
        }
        if (count > 8) count = 8;
        if (type == PcvClockRatesListType_Range && count >= 2) {
            c->min_hz = rates[0];
            c->max_hz = rates[1];
        } else {
            c->min_hz = c->max_hz = rates[0];
            for (s32 i = 1; i < count; i++) {
                if (rates[i] < c->min_hz) c->min_hz = rates[i];
                if (rates[i] > c->max_hz) c->max_hz = rates[i];
            }
        }
        clkrstGetClockRate(&c->session, &c->system_hz);
        c->open = true;
        appendLog("%s: range %u-%u Hz, now %u Hz\n", c->name, c->min_hz, c->max_hz, c->system_hz);
    }
}

static u32 clampHz(const Clock* c, u32 hz) {
    if (hz == 0) return 0;
    if (hz < c->min_hz) return c->min_hz;
    if (hz > c->max_hz) return c->max_hz;
    return hz;
}

// Handheld unless apm says docked: the lower clocks are the safer guess.
static OvrMode currentMode(void) {
    return g_mode_known && g_docked ? OvrMode_Docked : OvrMode_Handheld;
}

static u32 wantedHz(int m) {
    if (!g_enabled || g_too_hot) return 0;
    const Profile* p = NULL;
    if (g_program_id) {
        p = findProfile(g_program_id);
        if (!p) p = findProfile(OVRCLOCK_DEFAULT_PROFILE);
    }
    return p ? clampHz(&g_clocks[m], p->hz[currentMode()][m]) : 0;
}

static void releaseClock(Clock* c) {
    if (!c->overriding) return;
    if (c->system_hz) clkrstSetClockRate(&c->session, c->system_hz);
    c->overriding = false;
    appendLog("%s: back to the system's %u Hz\n", c->name, c->system_hz);
}

static void updateClock(int m) {
    Clock* c = &g_clocks[m];
    if (!c->open) return;
    u32 now = 0;
    if (R_FAILED(clkrstGetClockRate(&c->session, &now))) return;

    if (!c->overriding) {
        c->system_hz = now;
    } else if (now != c->applied_hz) {
        // The system moved the clock (dock change, sleep, the game's own
        // setting): that is the rate to go back to later. Logged only when it
        // changes, in case the system resets the clock again and again.
        if (now != c->system_hz)
            appendLog("%s: system set %u Hz; holding %u Hz again\n", c->name, now, c->requested_hz);
        c->system_hz = now;
    }

    u32 want = wantedHz(m);
    if (!want) {
        releaseClock(c);
        return;
    }
    if (c->overriding && want == c->requested_hz && now == c->applied_hz) return;

    Result rc = clkrstSetClockRate(&c->session, want);
    u32 after = 0;
    clkrstGetClockRate(&c->session, &after);
    if (R_FAILED(rc)) {
        if (c->failed_hz != want)
            appendLog("%s: set %u Hz FAILED 0x%08X; retrying quietly\n", c->name, want, rc);
        c->failed_hz = want;
    } else {
        if (!c->overriding || want != c->requested_hz)
            appendLog("%s: set %u Hz -> now %u Hz\n", c->name, want, after);
        c->failed_hz = 0;
    }
    c->overriding = R_SUCCEEDED(rc);
    c->requested_hz = want;
    c->applied_hz = after;
}

static void updateGame(void) {
    u64 pid = 0;
    if (R_FAILED(pmdmntGetApplicationProcessId(&pid))) pid = 0;
    if (pid == g_last_pid) return;
    g_last_pid = pid;

    u64 program_id = 0;
    if (pid && R_FAILED(pmdmntGetProgramId(&program_id, pid))) program_id = 0;
    if (program_id == g_program_id) return;
    if (program_id)
        appendLog("game %016lX started (pid %lu)%s\n", program_id, pid,
                  findProfile(program_id) ? ", has a profile" : "");
    else
        appendLog("game %016lX stopped\n", g_program_id);
    g_program_id = program_id;
    noteRecent(program_id);
}

//-----------------------------------------------------------------------------
// Temperatures and docked state, as Ultrahand's Switch 2 branch reads them
//-----------------------------------------------------------------------------

// A session the plugin opens once and keeps. If it will not open, the next
// try waits REOPEN_AFTER sensor reads, so a refused service is not asked
// again every 2 s. If a read on it fails, it is closed and reopened next time.
typedef struct {
    bool open;
    u32 wait;  // sensor reads left before the next open attempt
} Held;

static bool heldMayOpen(Held* h) {
    if (h->open) return true;
    if (h->wait) {
        h->wait--;
        return false;
    }
    return true;
}

static void heldOpenFailed(Held* h) {
    h->wait = REOPEN_AFTER;
}

// ts is served by ptm. One session per sensor, kept open.
typedef struct {
    Held held;
    u32 device_code;
    TsSession session;
} TsSensor;

static TsSensor g_soc_sensor = {.device_code = TsDeviceCode_LocationExternal};
static TsSensor g_pcb_sensor = {.device_code = TsDeviceCode_LocationInternal};

static void closeTsSensor(TsSensor* t) {
    if (!t->held.open) return;
    tsSessionClose(&t->session);
    t->held.open = false;
}

static s16 readTemperature(TsSensor* t) {
    if (!heldMayOpen(&t->held)) return OVRCLOCK_TEMP_UNKNOWN;
    if (!t->held.open) {
        if (R_FAILED(tsOpenSession(&t->session, t->device_code))) {
            heldOpenFailed(&t->held);
            return OVRCLOCK_TEMP_UNKNOWN;
        }
        t->held.open = true;
    }
    float celsius = 0.0f;
    if (R_FAILED(tsSessionGetTemperature(&t->session, &celsius))) {
        closeTsSensor(t);
        return OVRCLOCK_TEMP_UNKNOWN;
    }
    if (celsius < -100.0f || celsius > 200.0f) return OVRCLOCK_TEMP_UNKNOWN;
    return (s16)(celsius * 10.0f);
}

// "apm" is served by AM, the applet manager, which launches games, so it is
// the one service not kept open: Ultrahand found that holding an apm session
// kept games and homebrew from launching (its issue #350). It is opened for
// one GetPerformanceMode and closed, every MODE_EVERY sensor reads.
static bool readDocked(bool* out_docked) {
    Service apm;
    if (R_FAILED(smGetService(&apm, "apm"))) return false;
    u32 mode = 0;
    Result rc = serviceDispatchOut(&apm, 1, mode);  // GetPerformanceMode
    serviceClose(&apm);
    if (R_FAILED(rc)) return false;
    *out_docked = mode == ApmPerformanceMode_Boost;
    return true;
}

// The CPU rail's DeviceCode, from switchbrew's PowerDomain table (Max77812_Cpu
// / Max77621_Cpu). ovrclock-rgltrprobe confirmed it is the one rail "rgltr"
// exposes on Switch 2.
#define RGLTR_DEVICECODE_CPU 0x3A000003u

// "rgltr" (nn::regulator::IRegulatorManager) is served by pcv. The plugin
// opens the manager and one session on the CPU rail (manager cmd 0
// OpenSession) and keeps both. It only ever calls GetVoltageInMicroVolt
// (session cmd 4), which reads the live voltage; it never calls RequestOutput
// (session cmd 0) or RequestVoltageInMicroVolt (session cmd 5), so it cannot
// change any voltage. (The manager's state table holds only a static
// setpoint, as ovrclock-rgltrprobe showed.)
static Held g_rgltr_held;
static Service g_rgltr, g_rgltr_cpu;
static bool g_rgltr_manager_open;

static void closeRgltr(void) {
    if (g_rgltr_held.open) serviceClose(&g_rgltr_cpu);
    if (g_rgltr_manager_open) serviceClose(&g_rgltr);
    g_rgltr_held.open = false;
    g_rgltr_manager_open = false;
}

static bool readCpuVoltage(u32* out_uv) {
    if (!heldMayOpen(&g_rgltr_held)) return false;
    if (!g_rgltr_held.open) {
        u32 device_code = RGLTR_DEVICECODE_CPU;
        if (!g_rgltr_manager_open && R_SUCCEEDED(smGetService(&g_rgltr, "rgltr")))
            g_rgltr_manager_open = true;
        if (!g_rgltr_manager_open ||
            R_FAILED(serviceDispatchIn(&g_rgltr, 0, device_code,  // OpenSession
                                       .out_num_objects = 1, .out_objects = &g_rgltr_cpu))) {
            closeRgltr();
            heldOpenFailed(&g_rgltr_held);
            return false;
        }
        g_rgltr_held.open = true;
    }
    u32 uv = 0;
    if (R_FAILED(serviceDispatchOut(&g_rgltr_cpu, 4, uv))) {  // GetVoltageInMicroVolt
        closeRgltr();
        return false;
    }
    *out_uv = uv;
    return true;
}

static void updateSensors(void) {
    if (g_have_ts) {
        g_soc_dc = readTemperature(&g_soc_sensor);
        g_pcb_dc = readTemperature(&g_pcb_sensor);
    }

    u32 uv = 0;
    if (readCpuVoltage(&uv)) {
        u32 diff = uv > g_cpu_uv_logged ? uv - g_cpu_uv_logged : g_cpu_uv_logged - uv;
        if (!g_voltage_known || diff >= VOLTAGE_LOG_STEP_UV) {
            appendLog("CPU voltage: %u.%03u V (%u uV)\n", uv / 1000000, (uv / 1000) % 1000, uv);
            g_cpu_uv_logged = uv;
        }
        g_cpu_uv = uv;
        g_voltage_known = true;
    } else if (!g_voltage_known && !g_rgltr_logged) {
        appendLog("rgltr: no CPU voltage reading (CPU voltage will not be shown)\n");
        g_rgltr_logged = true;
    }

    static u32 mode_round;
    if (mode_round++ % MODE_EVERY == 0) {
        bool docked = false;
        bool known = readDocked(&docked);
        if (known != g_mode_known || docked != g_docked)
            appendLog("mode: %s\n", known ? g_mode_names[docked] : "unknown (using handheld)");
        g_mode_known = known;
        g_docked = known && docked;
    }

    // Temperature limit, with hysteresis so clocks don't flap at the edge.
    // An unreadable temperature changes nothing.
    if (g_soc_dc == OVRCLOCK_TEMP_UNKNOWN) return;
    if (!g_temp_limit_c) {
        g_too_hot = false;
    } else if (!g_too_hot && g_soc_dc >= (s32)g_temp_limit_c * 10) {
        g_too_hot = true;
        appendLog("SoC %d.%d C reached the %u C limit: clocks back to the system\n",
                  g_soc_dc / 10, g_soc_dc % 10, g_temp_limit_c);
    } else if (g_too_hot && g_soc_dc <= ((s32)g_temp_limit_c - TEMP_HYSTERESIS_C) * 10) {
        g_too_hot = false;
        appendLog("SoC %d.%d C: below the limit again, profiles back on\n", g_soc_dc / 10,
                  g_soc_dc % 10);
    }
}

//-----------------------------------------------------------------------------
// IPC
//-----------------------------------------------------------------------------

#define BAD_INPUT MAKERESULT(Module_Libnx, LibnxError_BadInput)

static Result handleCommand(u32 cmd, const void* in, size_t in_size, void* out,
                            size_t* out_size, void* context) {
    (void)context;
    Result rc = 0;
    mutexLock(&g_lock);
    switch (cmd) {
    case OvrCmd_GetStatus: {
        OvrStatus s = {.version = OVRCLOCK_PROTOCOL_VERSION,
                       .temp_limit_c = (u16)g_temp_limit_c,
                       .program_id = g_program_id,
                       .soc_temp_dc = g_soc_dc,
                       .pcb_temp_dc = g_pcb_dc,
                       .cpu_voltage_uv = g_cpu_uv};
        if (g_enabled) s.flags |= OvrStatusFlag_Enabled;
        if (g_mode_known) s.flags |= OvrStatusFlag_ModeKnown;
        if (g_docked) s.flags |= OvrStatusFlag_Docked;
        if (g_too_hot) s.flags |= OvrStatusFlag_TooHot;
        if (g_voltage_known) s.flags |= OvrStatusFlag_VoltageKnown;
        for (int m = 0; m < OvrModule_Count; m++) {
            Clock* c = &g_clocks[m];
            if (!c->open) continue;
            clkrstGetClockRate(&c->session, &s.current_hz[m]);
            s.target_hz[m] = c->overriding ? c->requested_hz : 0;
            s.system_hz[m] = c->system_hz;
        }
        memcpy(out, &s, sizeof(s));
        *out_size = sizeof(s);
        break;
    }
    case OvrCmd_GetRange: {
        u32 m;
        if (in_size < sizeof(m)) { rc = BAD_INPUT; break; }
        memcpy(&m, in, sizeof(m));
        if (m >= OvrModule_Count || !g_clocks[m].open) { rc = BAD_INPUT; break; }
        OvrRange r = {g_clocks[m].min_hz, g_clocks[m].max_hz};
        memcpy(out, &r, sizeof(r));
        *out_size = sizeof(r);
        break;
    }
    case OvrCmd_GetProfile: {
        u64 program_id;
        if (in_size < sizeof(program_id)) { rc = BAD_INPUT; break; }
        memcpy(&program_id, in, sizeof(program_id));
        OvrProfile p = {.program_id = program_id};
        const Profile* found = findProfile(program_id);
        if (found) {
            p.found = 1;
            memcpy(p.hz, found->hz, sizeof(p.hz));
        }
        memcpy(out, &p, sizeof(p));
        *out_size = sizeof(p);
        break;
    }
    case OvrCmd_SetProfile: {
        OvrProfile p;
        if (in_size < sizeof(p)) { rc = BAD_INPUT; break; }
        memcpy(&p, in, sizeof(p));
        Profile* dst = addProfile(p.program_id);
        if (!dst) { rc = MAKERESULT(Module_Libnx, LibnxError_OutOfMemory); break; }
        for (int mode = 0; mode < OvrMode_Count; mode++)
            for (int m = 0; m < OvrModule_Count; m++)
                dst->hz[mode][m] = g_clocks[m].open ? clampHz(&g_clocks[m], p.hz[mode][m]) : 0;
        saveConfig();
        appendLog("profile %016lX set by app\n", p.program_id);
        *out_size = 0;
        break;
    }
    case OvrCmd_ClearProfile: {
        u64 program_id;
        if (in_size < sizeof(program_id)) { rc = BAD_INPUT; break; }
        memcpy(&program_id, in, sizeof(program_id));
        removeProfile(program_id);
        saveConfig();
        appendLog("profile %016lX cleared by app\n", program_id);
        *out_size = 0;
        break;
    }
    case OvrCmd_SetEnabled: {
        u32 enabled;
        if (in_size < sizeof(enabled)) { rc = BAD_INPUT; break; }
        memcpy(&enabled, in, sizeof(enabled));
        g_enabled = enabled != 0;
        saveConfig();
        appendLog("%s by app\n", g_enabled ? "enabled" : "disabled");
        *out_size = 0;
        break;
    }
    case OvrCmd_ReloadConfig:
        loadConfig();
        *out_size = 0;
        break;
    case OvrCmd_SetTempLimit: {
        u32 limit;
        if (in_size < sizeof(limit)) { rc = BAD_INPUT; break; }
        memcpy(&limit, in, sizeof(limit));
        if (limit > 120) { rc = BAD_INPUT; break; }
        g_temp_limit_c = limit;
        if (!limit) g_too_hot = false;
        saveConfig();
        appendLog("temp limit %u C set by app\n", limit);
        *out_size = 0;
        break;
    }
    case OvrCmd_GetGame: {
        u32 index;
        if (in_size < sizeof(index)) { rc = BAD_INPUT; break; }
        memcpy(&index, in, sizeof(index));
        u64 id = gameAt(index);
        if (!id) { rc = MAKERESULT(Module_Libnx, LibnxError_NotFound); break; }
        memcpy(out, &id, sizeof(id));
        *out_size = sizeof(id);
        break;
    }
    default:
        rc = MAKERESULT(Module_Libnx, LibnxError_NotFound);
        break;
    }
    // Apply a change now rather than at the next poll.
    if (R_SUCCEEDED(rc) && cmd >= OvrCmd_SetProfile && cmd != OvrCmd_GetGame)
        for (int m = 0; m < OvrModule_Count; m++) updateClock(m);
    mutexUnlock(&g_lock);
    return rc;
}

//-----------------------------------------------------------------------------
// Main
//-----------------------------------------------------------------------------

int main(void) {
    Handle ready = INVALID_HANDLE;
    Handle control_session = INVALID_HANDLE;
    Result rc = pluginRuntimeInitializeWithService(&ready, &control_session);
    if (R_FAILED(rc)) return rc;
    mutexInit(&g_lock);

    bool fs_init = R_SUCCEEDED(fsInitialize());
    g_sd_open = fs_init && R_SUCCEEDED(fsOpenSdCardFileSystem(&g_sd));
    if (g_sd_open) {
        fsFsCreateDirectory(&g_sd, DIR_PATH);
        trimLog();
    }
    appendLog("ovrclock starting (protocol %d)\n", OVRCLOCK_PROTOCOL_VERSION);
    loadConfig();
    loadRecent();

    Result clk_rc = clkrstInitialize();
    Result pm_rc = pmdmntInitialize();
    Result ts_rc = tsInitialize();
    g_have_ts = R_SUCCEEDED(ts_rc);
    if (R_FAILED(clk_rc)) appendLog("clkrst FAILED 0x%08X: clocks stay with the system\n", clk_rc);
    if (R_FAILED(pm_rc)) appendLog("pm:dmnt FAILED 0x%08X: cannot see games\n", pm_rc);
    if (R_FAILED(ts_rc)) appendLog("ts FAILED 0x%08X: no temperatures, no temp limit\n", ts_rc);
    if (R_SUCCEEDED(clk_rc)) openClocks();
    updateSensors();

    PluginService service = {};
    Handle exit_event = INVALID_HANDLE;
    rc = pluginServiceStart(&service, control_session, handleCommand, NULL);
    if (R_SUCCEEDED(rc) && pluginServiceAcceptExit) {
        Result exit_rc = pluginServiceAcceptExit(&service, &exit_event);
        if (R_FAILED(exit_rc)) exit_event = INVALID_HANDLE;
    }
    if (R_SUCCEEDED(rc) && exit_event == INVALID_HANDLE)
        appendLog("no clean stop: this libkaihen cannot accept HEN's stop request\n");
    svcSignalEvent(ready);
    if (R_FAILED(rc)) appendLog("IPC service FAILED 0x%08X: the app cannot reach ovrclock\n", rc);

    // Poll until HEN asks us to stop. Without the exit event (service
    // failed), poll until HEN ends the process.
    for (u32 tick = 1;; tick++) {
        if (exit_event != INVALID_HANDLE) {
            if (R_SUCCEEDED(svcWaitSynchronizationSingle(exit_event, POLL_NS))) break;
        } else {
            svcSleepThread(POLL_NS);
        }
        mutexLock(&g_lock);
        if (tick % SENSOR_EVERY == 0) updateSensors();
        if (R_SUCCEEDED(pm_rc)) updateGame();
        for (int m = 0; m < OvrModule_Count; m++) updateClock(m);
        mutexUnlock(&g_lock);
    }

    appendLog("ovrclock stopping: restoring system clocks\n");
    mutexLock(&g_lock);
    for (int m = 0; m < OvrModule_Count; m++) {
        Clock* c = &g_clocks[m];
        if (!c->open) continue;
        releaseClock(c);
        clkrstCloseSession(&c->session);
        c->open = false;
    }
    mutexUnlock(&g_lock);

    if (service.started) pluginServiceStop(&service);
    closeRgltr();
    closeTsSensor(&g_soc_sensor);
    closeTsSensor(&g_pcb_sensor);
    if (g_have_ts) tsExit();
    if (R_SUCCEEDED(pm_rc)) pmdmntExit();
    if (R_SUCCEEDED(clk_rc)) clkrstExit();
    if (g_sd_open) fsFsClose(&g_sd);
    if (fs_init) fsExit();
    pluginRuntimeExit();
    return 0;
}
