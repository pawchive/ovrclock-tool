// SPDX-License-Identifier: MIT
// The ovrclock plugin's IPC protocol, shared by the plugin and the app.
//
// The plugin publishes a kaiHEN plugin service named "ovrclock". Each command
// is a scalar CMIF request: at most 64 input bytes and 64 reply bytes
// (KAIHEN_PLUGIN_MESSAGE_SIZE). All rates are in Hz; 0 means "leave this
// clock to the system".
#pragma once

#include <switch.h>

#define OVRCLOCK_SERVICE_NAME "ovrclock"
#define OVRCLOCK_PROTOCOL_VERSION 3

// A CPU voltage that could not be read.
#define OVRCLOCK_VOLTAGE_UNKNOWN 0u

typedef enum {
    OvrModule_Cpu = 0,
    OvrModule_Gpu = 1,
    OvrModule_Mem = 2,
    OvrModule_Count
} OvrModule;

typedef enum {
    OvrMode_Handheld = 0,
    OvrMode_Docked = 1,
    OvrMode_Count
} OvrMode;

// Program ID of the profile that applies to every game without its own.
#define OVRCLOCK_DEFAULT_PROFILE 0ULL

// A temperature that could not be read.
#define OVRCLOCK_TEMP_UNKNOWN INT16_MIN

typedef enum {
    OvrCmd_GetStatus = 0,     // in: -                 out: OvrStatus
    OvrCmd_GetRange = 1,      // in: u32 module        out: OvrRange
    OvrCmd_GetProfile = 2,    // in: u64 program_id    out: OvrProfile
    OvrCmd_SetProfile = 3,    // in: OvrProfile        out: -   (saved to SD, applied now)
    OvrCmd_ClearProfile = 4,  // in: u64 program_id    out: -   (saved to SD, applied now)
    OvrCmd_SetEnabled = 5,    // in: u32 enabled       out: -   (saved to SD)
    OvrCmd_ReloadConfig = 6,  // in: -                 out: -
    OvrCmd_GetGame = 7,       // in: u32 index         out: u64 program_id
                              // Games to show in the app: recently played
                              // first, then others with a profile.
                              // NotFound past the end.
    OvrCmd_SetTempLimit = 8,  // in: u32 celsius (0 = off)  out: -  (saved to SD)
} OvrCmd;

enum {
    OvrStatusFlag_Enabled = BIT(0),
    OvrStatusFlag_Docked = BIT(1),      // valid when ModeKnown
    OvrStatusFlag_ModeKnown = BIT(2),
    OvrStatusFlag_TooHot = BIT(3),      // temperature limit reached: clocks left to the system
    OvrStatusFlag_VoltageKnown = BIT(4),  // cpu_voltage_uv holds a real reading
};

typedef struct {
    u16 version;                     // OVRCLOCK_PROTOCOL_VERSION
    u16 flags;                       // OvrStatusFlag_*
    u16 temp_limit_c;                // SoC limit in degrees C, 0 = off
    u16 reserved;
    u64 program_id;                  // running game, 0 if none
    u32 current_hz[OvrModule_Count];
    u32 target_hz[OvrModule_Count];  // what the plugin holds the clock at, 0 = system
    u32 system_hz[OvrModule_Count];  // the rate the system chose, restored when ovrclock lets go
    s16 soc_temp_dc;                 // SoC temperature, tenths of a degree C
    s16 pcb_temp_dc;                 // board temperature, tenths of a degree C
    u32 cpu_voltage_uv;              // CPU rail voltage in microvolts, valid when VoltageKnown
} OvrStatus;

typedef struct {
    u32 min_hz;
    u32 max_hz;
} OvrRange;

typedef struct {
    u64 program_id;
    u32 found;                       // GetProfile: 1 if a profile exists
    u32 hz[OvrMode_Count][OvrModule_Count];
} OvrProfile;

_Static_assert(sizeof(OvrStatus) <= 64, "fits a plugin reply");
_Static_assert(sizeof(OvrProfile) <= 64, "fits a plugin request");
