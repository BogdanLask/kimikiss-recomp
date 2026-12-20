#pragma once

#include "runtime/gs/gs_types.h"
#include "runtime/ps2_pad.h"

#include <cstdint>
#include <filesystem>
#include <string>

// [kimikiss-recomp] Compatibility mode for unofficial English translation patches
// (e.g. BrokenMesh/KimiKiss_AI_Translation D-027 string_from_cstr & D-041 draw-pool guard).
enum class PS2EnCompatMode : uint32_t
{
    Auto = 0, // Activate automatically when patched SLPS_258.50 or mod SCRIPT.IMG is detected
    On = 1,   // Force-enable D-027 + D-041 native hooks
    Off = 2,  // Disable EN hooks (strictly original JP code path)
};

// [kimikiss-recomp] Persistent PC host settings (kimikiss.ini).
// Defaults strictly match authentic PS2 behavior (960x720 4:3 DAR, 1x scale,
// bilinear, JP B=Circle/A=Cross, rumble enabled, audio 100%).
struct PS2HostConfig
{
    // [display]
    int windowWidth = 960;
    int windowHeight = 720;
    bool fullscreen = false;
    GSFullscreenMode fullscreenMode = GSFullscreenMode::Borderless;
    GSPresentScaleMode aspectMode = GSPresentScaleMode::Aspect4x3;
    float cropBiasY = 0.85f;
    uint32_t internalScale = 1u;
    GSPresentFilterMode filterMode = GSPresentFilterMode::Bilinear;
    GSAnime4KMode anime4kMode = GSAnime4KMode::Off;
    float scanlineIntensity = 0.0f;
    bool vsync = true;

    // [audio]
    float masterVolume = 1.0f;
    bool muteAudio = false;
    bool muteOnFocusLoss = false;

    // [controller] & [mouse]
    PSPadConfig pad{};

    // [paths]
    std::string isoPath;
    std::string saveDir;

    // [mods]
    std::string modDir;
    PS2EnCompatMode enCompatMode = PS2EnCompatMode::Auto;
    bool separateModSaves = false;

    // Returns the resolved path of the INI file (PS2X_CONFIG env override, or
    // <exe_dir>/kimikiss.ini).
    static std::filesystem::path defaultConfigPath();

    // Resolves the loose-file mod overlay directory (modDir if non-empty, else
    // <exe_dir>/mods if that directory exists).
    std::filesystem::path resolveModDir() const;

    // Loads settings from `path` if it exists (missing file leaves defaults intact).
    // Returns true if the file existed and was parsed.
    bool loadFromFile(const std::filesystem::path &path);

    // Writes all settings to `path`. Returns true on success.
    bool saveToFile(const std::filesystem::path &path) const;

    // Applies explicit PS2X_* environment overrides on top of loaded config.
    void applyEnvironmentOverrides();
};
