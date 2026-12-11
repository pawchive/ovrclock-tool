// SPDX-License-Identifier: MIT
// ovrclock companion app: shows the clocks and edits the per-game profiles of
// the ovrclock kaiHEN plugin, through the plugin's IPC service.
//
// Service lookups: ldr:ro (kaiHEN's RO, to reach HEN and the plugin), ns:am2
// and set (installed games and their names, as local-update-tool uses them),
// and what every hbmenu app uses (display, input, SD). The app never asks for
// a service that might not exist on Switch 2; see the plugin's header comment.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <switch.h>
#include <kaihen.h>
#include "ovrclock_ipc.h"
#include "title_name.h"

#define MAX_INSTALLED 256
#define MAX_GAMES (MAX_INSTALLED + 32)
#define NAME_SIZE 64
// local-update-tool: Switch 2 control data needs more than
// sizeof(NsApplicationControlData); 0x5010 asks for a bigger buffer.
#define CONTROL_DATA_SIZE 0x36000u
#define CONTROL_DATA_MAX_SIZE 0x80000u
#define NS_CONTROL_BUFFER_TOO_SMALL 0x5010u
#define STATUS_REFRESH_NS 1000000000ULL

static const char* const g_clock_names[OvrModule_Count] = {"CPU", "GPU", "MEM"};
static const char* const g_mode_names[OvrMode_Count] = {"Handheld", "Docked"};
#define EDIT_ROWS (OvrMode_Count * OvrModule_Count)  // row = mode * 3 + clock

// Steps offered by Left/Right, in Hz; 0 = leave the clock to the system.
// Only the ones inside the range the plugin reports are shown, and the top of
// the range is always offered too. These are steps, not safety ratings.
static const u32 g_steps_cpu[] = {0, 998400000, 1100800000, 1203200000, 1305600000,
                                  1408000000, 1510400000, 1612800000};
static const u32 g_steps_gpu[] = {0, 561000000, 714000000, 816000000, 918000000,
                                  1007250000, 1108800000, 1209000000, 1305600000};
static const u32 g_steps_mem[] = {0, 2133000000, 2400000000u, 2666000000u, 3200000000u,
                                  3500000000u};

typedef struct {
    u32 hz[16];
    int count;
} Steps;

static Service g_plugin;
static bool g_connected;
static Result g_connect_rc;
static OvrStatus g_status;
static OvrRange g_range[OvrModule_Count];
static Steps g_steps[OvrModule_Count];

static u64 g_games[MAX_GAMES + 1];  // [0] is the default profile
static int g_game_count;

// Installed games, from ns.
static NsApplicationRecord g_records[MAX_INSTALLED];
static char g_record_names[MAX_INSTALLED][NAME_SIZE];
static s32 g_record_count;
static Result g_ns_rc;

typedef enum { ScreenList, ScreenEdit } Screen;
static Screen g_screen = ScreenList;
static int g_list_sel;
static int g_edit_sel;
static OvrProfile g_edit;          // the profile being edited
static char g_message[96];

//-----------------------------------------------------------------------------
// Plugin connection
//-----------------------------------------------------------------------------

static Result connectPlugin(void) {
    Service ro = {}, hen = {};
    Result rc = kaihenGetRoSession(&ro);
    if (R_SUCCEEDED(rc)) rc = kaihenOpenHomebrewSession(&ro, &hen);
    if (R_SUCCEEDED(rc)) {
        HenPluginName name = {};
        memcpy(name.name, OVRCLOCK_SERVICE_NAME, sizeof(OVRCLOCK_SERVICE_NAME));
        rc = henOpenPlugin(&hen, &name, &g_plugin);
    }
    if (serviceIsActive(&hen)) serviceClose(&hen);
    return rc;
}

static Result getStatus(void) {
    return serviceDispatchOut(&g_plugin, OvrCmd_GetStatus, g_status);
}

static Result getProfile(u64 program_id, OvrProfile* out) {
    return serviceDispatchInOut(&g_plugin, OvrCmd_GetProfile, program_id, *out);
}

static Result setProfile(const OvrProfile* p) {
    return serviceDispatchIn(&g_plugin, OvrCmd_SetProfile, *p);
}

static Result clearProfile(u64 program_id) {
    return serviceDispatchIn(&g_plugin, OvrCmd_ClearProfile, program_id);
}

static Result setTempLimit(u32 celsius) {
    return serviceDispatchIn(&g_plugin, OvrCmd_SetTempLimit, celsius);
}

static Result setEnabled(bool enabled) {
    u32 in = enabled;
    return serviceDispatchIn(&g_plugin, OvrCmd_SetEnabled, in);
}

//-----------------------------------------------------------------------------
// Installed games and names (ns), as local-update-tool reads them
//-----------------------------------------------------------------------------

// NACP language slot for the system language; English (slot 0) otherwise.
static unsigned nacpLanguageSlot(void) {
    unsigned slot = 0;
    if (R_FAILED(setInitialize())) return slot;
    u64 code = 0;
    SetLanguage language;
    if (R_SUCCEEDED(setGetSystemLanguage(&code)) && R_SUCCEEDED(setMakeLanguage(code, &language))) {
        // SetLanguage order differs from NACP slot order.
        static const u8 slots[] = {2, 0, 3, 4, 7, 6, 14, 12, 8, 10, 11, 13, 1, 9, 5, 14, 13, 15};
        if ((unsigned)language < sizeof(slots)) slot = slots[language];
    }
    setExit();
    return slot;
}

static bool isAscii(const char* s) {
    for (; *s; s++)
        if ((unsigned char)*s >= 0x80) return false;
    return true;
}

// The console font has ASCII only: show any other byte as '?', one per
// character (UTF-8 continuation bytes are dropped).
static void asciiOnly(char* s) {
    char* out = s;
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c < 0x80) *out++ = (char)c;
        else if ((c & 0xC0) != 0x80) *out++ = '?';
    }
    *out = 0;
}

static void readName(u64 app_id, unsigned language, void** buffer, size_t* size, char* out) {
    out[0] = 0;
    for (int attempt = 0; attempt < 2; attempt++) {
        Result rc;
        u64 actual = 0;
        for (;;) {
            memset(*buffer, 0, *size);
            u32 unused = 0;
            rc = attempt == 0
                ? nsGetApplicationControlData2(NsApplicationControlSource_Storage, app_id, *buffer,
                                               *size, 0, 0, &actual, &unused)
                : nsGetApplicationControlData(NsApplicationControlSource_Storage, app_id, *buffer,
                                              *size, &actual);
            if (rc != NS_CONTROL_BUFFER_TOO_SMALL || *size >= CONTROL_DATA_MAX_SIZE) break;
            void* larger = realloc(*buffer, CONTROL_DATA_MAX_SIZE);
            if (!larger) break;
            *buffer = larger;
            *size = CONTROL_DATA_MAX_SIZE;
        }
        if (R_FAILED(rc) || actual > *size) continue;
        NsApplicationControlData* control = *buffer;
        if (labReadTitleName(out, NAME_SIZE, &control->nacp, actual, language, NULL) == LabTitle_Ok) {
            // The console can't draw non-Latin names: prefer the English one.
            char english[NAME_SIZE];
            if (!isAscii(out) &&
                labReadTitleName(english, NAME_SIZE, &control->nacp, actual, 0, NULL) == LabTitle_Ok &&
                isAscii(english))
                strcpy(out, english);
            asciiOnly(out);
            return;
        }
    }
}

static void loadInstalled(void) {
    g_ns_rc = nsInitialize();
    if (R_FAILED(g_ns_rc)) return;
    g_ns_rc = nsListApplicationRecord(g_records, MAX_INSTALLED, 0, &g_record_count);
    if (R_FAILED(g_ns_rc) || g_record_count < 0 || g_record_count > MAX_INSTALLED) g_record_count = 0;

    unsigned language = nacpLanguageSlot();
    size_t size = CONTROL_DATA_SIZE;
    void* buffer = calloc(1, size);
    for (s32 i = 0; buffer && i < g_record_count; i++) {
        printf("\rReading game names... %d/%d", (int)i + 1, (int)g_record_count);
        consoleUpdate(NULL);
        readName(g_records[i].application_id, language, &buffer, &size, g_record_names[i]);
    }
    free(buffer);
    nsExit();
}

static const char* gameName(u64 id) {
    for (s32 i = 0; i < g_record_count; i++)
        if (g_records[i].application_id == id) return g_record_names[i][0] ? g_record_names[i] : NULL;
    return NULL;
}

static bool listed(u64 id) {
    for (int i = 1; i < g_game_count; i++)
        if (g_games[i] == id) return true;
    return false;
}

// Default, then the plugin's games (recently played, then profiled), then the
// rest of the installed games.
static void loadGames(void) {
    g_games[0] = OVRCLOCK_DEFAULT_PROFILE;
    g_game_count = 1;
    for (u32 i = 0; g_game_count <= MAX_GAMES; i++) {
        u64 id = 0;
        if (R_FAILED(serviceDispatchInOut(&g_plugin, OvrCmd_GetGame, i, id))) break;
        if (!listed(id)) g_games[g_game_count++] = id;
    }
    for (s32 i = 0; i < g_record_count && g_game_count <= MAX_GAMES; i++)
        if (!listed(g_records[i].application_id)) g_games[g_game_count++] = g_records[i].application_id;
}

static void buildSteps(int m, const u32* list, int count) {
    Steps* s = &g_steps[m];
    s->count = 0;
    for (int i = 0; i < count; i++) {
        u32 hz = list[i];
        if (hz == 0 || (hz >= g_range[m].min_hz && hz < g_range[m].max_hz)) s->hz[s->count++] = hz;
    }
    if (g_range[m].max_hz) s->hz[s->count++] = g_range[m].max_hz;
}

static void loadRanges(void) {
    for (u32 m = 0; m < OvrModule_Count; m++)
        serviceDispatchInOut(&g_plugin, OvrCmd_GetRange, m, g_range[m]);
    buildSteps(OvrModule_Cpu, g_steps_cpu, sizeof(g_steps_cpu) / sizeof(u32));
    buildSteps(OvrModule_Gpu, g_steps_gpu, sizeof(g_steps_gpu) / sizeof(u32));
    buildSteps(OvrModule_Mem, g_steps_mem, sizeof(g_steps_mem) / sizeof(u32));
}

//-----------------------------------------------------------------------------
// Drawing
//-----------------------------------------------------------------------------

static void printMhz(u32 hz, int width) {
    char text[24];
    if (hz == 0)
        snprintf(text, sizeof(text), "system");
    else
        snprintf(text, sizeof(text), "%u.%01u MHz", hz / 1000000, (hz / 100000) % 10);
    printf("%-*s", width, text);
}

static void printTemp(s16 dc) {
    if (dc == OVRCLOCK_TEMP_UNKNOWN) printf("--");
    else printf("%d.%d C", dc / 10, (dc < 0 ? -dc : dc) % 10);
}

// Short form for the list: whole MHz, or "system".
static void printShort(u32 hz) {
    if (hz) printf("%-8u", hz / 1000000);
    else printf("\x1b[2m%-8s\x1b[0m", "system");
}

// Whether a profile changes any clock (all "system" changes nothing).
static bool profileModifies(const OvrProfile* p) {
    if (!p->found) return false;
    for (int mode = 0; mode < OvrMode_Count; mode++)
        for (int m = 0; m < OvrModule_Count; m++)
            if (p->hz[mode][m]) return true;
    return false;
}

// highlight: the title in green, for a game whose clocks ovrclock changes.
static void printGameNameColored(u64 id, bool highlight) {
    const char* on = highlight ? "\x1b[32;1m" : "";
    const char* off = highlight ? "\x1b[0m" : "";
    if (id == OVRCLOCK_DEFAULT_PROFILE) {
        printf("%sDefault%s \x1b[2m(every game without its own)\x1b[0m", on, off);
        return;
    }
    const char* name = gameName(id);
    if (name) printf("%s%.48s%s  \x1b[2m%016lX\x1b[0m", on, name, off, id);
    else printf("%s%016lX%s", on, id, off);
}

static void printGameName(u64 id) {
    printGameNameColored(id, false);
}

static void drawHeader(void) {
    printf("\x1b[2J\x1b[H");
    printf("\x1b[1movrclock\x1b[0m  per-game clocks for Switch 2 (kaiHEN)\n\n");
    if (!g_connected) {
        printf("\x1b[31mCannot reach the ovrclock plugin (0x%08X).\x1b[0m\n\n", g_connect_rc);
        printf("Check that /kaihen/plugins/ovrclock.nso is on the SD card and that\n"
               "kaiHEN was restarted after copying it. /kaihen/plugin-status.txt\n"
               "says whether it started.\n\n+ exit\n");
        return;
    }
    const u16 f = g_status.flags;
    printf("Plugin: %s   Mode: %s\n",
           (f & OvrStatusFlag_Enabled) ? "\x1b[32menabled\x1b[0m" : "\x1b[33mdisabled\x1b[0m",
           !(f & OvrStatusFlag_ModeKnown) ? "unknown (handheld profile used)"
           : (f & OvrStatusFlag_Docked)   ? "docked"
                                          : "handheld");
    printf("SoC: ");
    printTemp(g_status.soc_temp_dc);
    printf("   Board: ");
    printTemp(g_status.pcb_temp_dc);
    if (g_status.temp_limit_c) printf("   Limit: %u C", g_status.temp_limit_c);
    else printf("   Limit: \x1b[33moff\x1b[0m");
    printf("\n");
    if (f & OvrStatusFlag_VoltageKnown) {
        u32 uv = g_status.cpu_voltage_uv;
        printf("CPU voltage: %u.%03u V\n", uv / 1000000, (uv / 1000) % 1000);
    }
    if (f & OvrStatusFlag_TooHot)
        printf("\x1b[31mSoC at the temperature limit: clocks are back with the system until it\n"
               "cools %d C below it.\x1b[0m\n", 5);
    printf("Running game: ");
    if (g_status.program_id) {
        printGameName(g_status.program_id);
        printf("\n\n");
    }
    else printf("none\n\n");

    printf("\x1b[2m       %-16s%-16s%s\x1b[0m\n", "Now", "Held at", "System");
    for (int m = 0; m < OvrModule_Count; m++) {
        printf("  %s  ", g_clock_names[m]);
        printMhz(g_status.current_hz[m], 16);
        printMhz(g_status.target_hz[m], 16);
        printMhz(g_status.system_hz[m], 0);
        printf("\n");
    }
    printf("\n");
}

static void drawList(void) {
    printf("\x1b[1mProfiles\x1b[0m");
    if (R_FAILED(g_ns_rc)) printf("  (installed games unavailable: 0x%08X)", g_ns_rc);
    printf("\n\n");
    // Each entry: title, a line per mode (or one line), then a blank line.
    // Show a window around the selection.
    const int visible = 6;
    int first = g_list_sel - visible / 2;
    if (first > g_game_count - visible) first = g_game_count - visible;
    if (first < 0) first = 0;
    if (first > 0) printf("  ...\n");
    for (int i = first; i < g_game_count && i < first + visible; i++) {
        OvrProfile p = {};
        getProfile(g_games[i], &p);
        printf("%s ", i == g_list_sel ? "\x1b[36m>\x1b[0m" : " ");
        printGameNameColored(g_games[i], profileModifies(&p));
        if (g_games[i] == g_status.program_id && g_status.program_id)
            printf("  \x1b[36m[running]\x1b[0m");
        printf("\n");
        if (p.found) {
            for (int mode = 0; mode < OvrMode_Count; mode++) {
                printf("     %-10s", g_mode_names[mode]);
                for (int m = 0; m < OvrModule_Count; m++) {
                    printf("%s ", g_clock_names[m]);
                    printShort(p.hz[mode][m]);
                }
                printf("\n");
            }
        } else if (g_games[i] != OVRCLOCK_DEFAULT_PROFILE) {
            printf("     \x1b[2muses Default\x1b[0m\n");
        } else {
            printf("     \x1b[2mnot set\x1b[0m\n");
        }
        printf("\n");
    }
    if (first + visible < g_game_count) printf("  ...\n");
}

static void drawEdit(void) {
    printf("\x1b[1mEditing:\x1b[0m ");
    printGameName(g_edit.program_id);
    printf("\n\n");
    for (int row = 0; row < EDIT_ROWS; row++) {
        int mode = row / OvrModule_Count, m = row % OvrModule_Count;
        if (m == 0) printf("%s%s\n", mode ? "\n" : "", g_mode_names[mode]);
        printf("%s %s  < ", row == g_edit_sel ? "\x1b[36m>\x1b[0m" : " ", g_clock_names[m]);
        printMhz(g_edit.hz[mode][m], 12);
        printf(" >\n");
    }
    printf("\n\x1b[33mHigher clocks mean more heat and battery drain. Please use with caution.\x1b[0m\n");
}

// Moves the cursor to a row counted from the bottom (1 = last row).
static void bottomRow(int from_bottom) {
    int height = consoleGetDefault()->consoleHeight;
    printf("\x1b[%d;1H", height - from_bottom + 1);
}

// The message and button hints, always on the last rows of the screen.
static void drawFooter(void) {
    if (g_message[0]) {
        bottomRow(4);
        printf("%s", g_message);
    }
    bottomRow(2);
    if (g_screen == ScreenList) {
        printf("\x1b[2mClocks in MHz; system = left to the system. Green = clocks changed.\x1b[0m");
        bottomRow(1);
        printf("Up/Down choose   A edit   Y %s ovrclock   L/R temp limit   + exit",
               (g_status.flags & OvrStatusFlag_Enabled) ? "disable" : "enable");
    } else {
        printf("Up/Down choose   Left/Right change   Y copy handheld to docked");
        bottomRow(1);
        printf("A save   X delete profile   B back");
    }
}

static void draw(void) {
    drawHeader();
    if (g_connected) {
        if (g_screen == ScreenList) drawList();
        else drawEdit();
        drawFooter();
    }
    consoleUpdate(NULL);
}

//-----------------------------------------------------------------------------
// Input
//-----------------------------------------------------------------------------

static int stepIndex(int m, u32 hz) {
    const Steps* s = &g_steps[m];
    int best = 0;
    for (int i = 0; i < s->count; i++) {
        if (s->hz[i] == hz) return i;
        if (s->hz[i] <= hz) best = i;
    }
    return best;
}

static void openEditor(void) {
    memset(&g_edit, 0, sizeof(g_edit));
    getProfile(g_games[g_list_sel], &g_edit);
    g_edit.program_id = g_games[g_list_sel];
    g_edit_sel = 0;
    g_screen = ScreenEdit;
    g_message[0] = 0;
}

static void handleList(u64 down) {
    if (down & HidNpadButton_AnyUp) g_list_sel = (g_list_sel + g_game_count - 1) % g_game_count;
    if (down & HidNpadButton_AnyDown) g_list_sel = (g_list_sel + 1) % g_game_count;
    if (down & HidNpadButton_A) openEditor();
    if (down & HidNpadButton_Y) {
        Result rc = setEnabled(!(g_status.flags & OvrStatusFlag_Enabled));
        snprintf(g_message, sizeof(g_message), R_SUCCEEDED(rc) ? "Saved." : "Failed: 0x%08X", rc);
    }
    // Temperature limit: off, then 60-95 C in steps of 5.
    if (down & (HidNpadButton_L | HidNpadButton_R)) {
        int limit = g_status.temp_limit_c;
        if (down & HidNpadButton_R) limit = limit == 0 ? 60 : limit + 5;
        if (down & HidNpadButton_L) limit = limit <= 60 ? 0 : limit - 5;
        if (limit > 95) limit = 95;
        Result rc = setTempLimit((u32)limit);
        if (R_FAILED(rc)) snprintf(g_message, sizeof(g_message), "Failed: 0x%08X", rc);
        else if (limit) snprintf(g_message, sizeof(g_message), "Temperature limit %d C.", limit);
        else snprintf(g_message, sizeof(g_message), "Temperature limit off: nothing protects against heat.");
    }
}

static void handleEdit(u64 down) {
    if (down & HidNpadButton_AnyUp) g_edit_sel = (g_edit_sel + EDIT_ROWS - 1) % EDIT_ROWS;
    if (down & HidNpadButton_AnyDown) g_edit_sel = (g_edit_sel + 1) % EDIT_ROWS;
    const int mode = g_edit_sel / OvrModule_Count, m = g_edit_sel % OvrModule_Count;
    const Steps* s = &g_steps[m];
    if (s->count && (down & (HidNpadButton_AnyLeft | HidNpadButton_AnyRight))) {
        int i = stepIndex(m, g_edit.hz[mode][m]);
        if (down & HidNpadButton_AnyLeft) i = i > 0 ? i - 1 : 0;
        if (down & HidNpadButton_AnyRight) i = i + 1 < s->count ? i + 1 : s->count - 1;
        g_edit.hz[mode][m] = s->hz[i];
    }
    if (down & HidNpadButton_Y)
        memcpy(g_edit.hz[OvrMode_Docked], g_edit.hz[OvrMode_Handheld], sizeof(g_edit.hz[0]));
    if (down & HidNpadButton_A) {
        Result rc = setProfile(&g_edit);
        if (R_SUCCEEDED(rc)) {
            g_screen = ScreenList;
            snprintf(g_message, sizeof(g_message), "Saved. Applies while that game runs.");
        } else {
            snprintf(g_message, sizeof(g_message), "Save failed: 0x%08X", rc);
        }
    }
    if (down & HidNpadButton_X) {
        Result rc = clearProfile(g_edit.program_id);
        g_screen = ScreenList;
        snprintf(g_message, sizeof(g_message), R_SUCCEEDED(rc) ? "Profile deleted." : "Delete failed: 0x%08X", rc);
    }
    if (down & HidNpadButton_B) {
        g_screen = ScreenList;
        g_message[0] = 0;
    }
}

int main(void) {
    consoleInit(NULL);
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);

    g_connect_rc = connectPlugin();
    g_connected = R_SUCCEEDED(g_connect_rc);
    if (g_connected) {
        Result rc = getStatus();
        if (R_FAILED(rc) || g_status.version != OVRCLOCK_PROTOCOL_VERSION) {
            g_connect_rc = R_FAILED(rc) ? rc : MAKERESULT(Module_Libnx, LibnxError_IncompatSysVer);
            g_connected = false;
            serviceClose(&g_plugin);
        }
    }
    if (g_connected) {
        printf("ovrclock: loading...\n");
        consoleUpdate(NULL);
        loadRanges();
        loadInstalled();
        loadGames();
    }

    u64 last_refresh = armTicksToNs(armGetSystemTick());
    draw();
    while (appletMainLoop()) {
        padUpdate(&pad);
        u64 down = padGetButtonsDown(&pad);
        if (down & HidNpadButton_Plus) break;

        bool redraw = false;
        if (g_connected && down) {
            if (g_screen == ScreenList) handleList(down);
            else handleEdit(down);
            getStatus();
            redraw = true;
        }
        u64 now = armTicksToNs(armGetSystemTick());
        if (g_connected && now - last_refresh >= STATUS_REFRESH_NS) {
            getStatus();
            last_refresh = now;
            redraw = true;
        }
        if (redraw) draw();
        else consoleUpdate(NULL);
    }

    if (g_connected) serviceClose(&g_plugin);
    consoleExit(NULL);
    return 0;
}
