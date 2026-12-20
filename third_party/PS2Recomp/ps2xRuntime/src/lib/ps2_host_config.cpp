#include "runtime/ps2_host_config.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#if defined(PS2X_ENABLE_VULKAN) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)
#include <GLFW/glfw3.h>
#define GLFW_EXPOSE_NATIVE_WIN32
#include <GLFW/glfw3native.h>
#endif
#endif

namespace
{
    std::string trimWhitespace(std::string s)
    {
        auto isSpace = [](unsigned char c) { return std::isspace(c) != 0; };
        while (!s.empty() && isSpace(static_cast<unsigned char>(s.front())))
            s.erase(s.begin());
        while (!s.empty() && isSpace(static_cast<unsigned char>(s.back())))
            s.pop_back();
        return s;
    }

    std::string toLowerAscii(std::string s)
    {
        for (char &c : s)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return s;
    }

    bool parseBool(const std::string &raw, bool fallback)
    {
        const std::string v = toLowerAscii(trimWhitespace(raw));
        if (v == "1" || v == "true" || v == "yes" || v == "on")
            return true;
        if (v == "0" || v == "false" || v == "no" || v == "off")
            return false;
        return fallback;
    }

    GSPresentScaleMode parseAspectMode(const std::string &raw, GSPresentScaleMode fallback)
    {
        const std::string v = toLowerAscii(trimWhitespace(raw));
        if (v == "4:3" || v == "4x3")
            return GSPresentScaleMode::Aspect4x3;
        if (v == "integer" || v == "int")
            return GSPresentScaleMode::Integer;
        if (v == "16:9-crop" || v == "crop" || v == "16x9-crop")
            return GSPresentScaleMode::Crop16x9;
        if (v == "16:9-stretch" || v == "stretch" || v == "16x9-stretch" || v == "16:9")
            return GSPresentScaleMode::Stretch16x9;
        return fallback;
    }

    const char *aspectModeToString(GSPresentScaleMode mode)
    {
        switch (mode)
        {
        case GSPresentScaleMode::Integer:
            return "integer";
        case GSPresentScaleMode::Crop16x9:
            return "16:9-crop";
        case GSPresentScaleMode::Stretch16x9:
            return "16:9-stretch";
        case GSPresentScaleMode::Aspect4x3:
        default:
            return "4:3";
        }
    }

    GSPresentFilterMode parseFilterMode(const std::string &raw, GSPresentFilterMode fallback)
    {
        const std::string v = toLowerAscii(trimWhitespace(raw));
        if (v == "nearest" || v == "point")
            return GSPresentFilterMode::Nearest;
        if (v == "bilinear" || v == "linear")
            return GSPresentFilterMode::Bilinear;
        if (v == "sharp-bilinear" || v == "sharp" || v == "sharp_bilinear")
            return GSPresentFilterMode::SharpBilinear;
        if (v == "bicubic" || v == "cubic")
            return GSPresentFilterMode::Bicubic;
        return fallback;
    }

    const char *filterModeToString(GSPresentFilterMode mode)
    {
        switch (mode)
        {
        case GSPresentFilterMode::Nearest:
            return "nearest";
        case GSPresentFilterMode::SharpBilinear:
            return "sharp-bilinear";
        case GSPresentFilterMode::Bicubic:
            return "bicubic";
        case GSPresentFilterMode::Bilinear:
        default:
            return "bilinear";
        }
    }

    GSAnime4KMode parseAnime4KMode(const std::string &raw, GSAnime4KMode fallback)
    {
        const std::string v = toLowerAscii(trimWhitespace(raw));
        if (v == "off" || v == "0" || v == "false" || v == "none")
            return GSAnime4KMode::Off;
        if (v == "characters" || v == "char" || v == "sprites" || v == "1")
            return GSAnime4KMode::Characters;
        if (v == "full" || v == "full-frame" || v == "fullframe" || v == "2")
            return GSAnime4KMode::FullFrame;
        return fallback;
    }

    const char *anime4KModeToString(GSAnime4KMode mode)
    {
        switch (mode)
        {
        case GSAnime4KMode::Characters:
            return "characters";
        case GSAnime4KMode::FullFrame:
            return "full-frame";
        case GSAnime4KMode::Off:
        default:
            return "off";
        }
    }

    GSFullscreenMode parseFullscreenMode(const std::string &raw, GSFullscreenMode fallback)
    {
        const std::string v = toLowerAscii(trimWhitespace(raw));
        if (v == "exclusive")
            return GSFullscreenMode::Exclusive;
        if (v == "borderless")
            return GSFullscreenMode::Borderless;
        return fallback;
    }

    const char *fullscreenModeToString(GSFullscreenMode mode)
    {
        return mode == GSFullscreenMode::Exclusive ? "exclusive" : "borderless";
    }

    PS2EnCompatMode parseEnCompatMode(const std::string &raw, PS2EnCompatMode fallback)
    {
        const std::string v = toLowerAscii(trimWhitespace(raw));
        if (v == "auto")
            return PS2EnCompatMode::Auto;
        if (v == "on" || v == "1" || v == "true" || v == "yes")
            return PS2EnCompatMode::On;
        if (v == "off" || v == "0" || v == "false" || v == "no")
            return PS2EnCompatMode::Off;
        return fallback;
    }

    const char *enCompatModeToString(PS2EnCompatMode mode)
    {
        switch (mode)
        {
        case PS2EnCompatMode::On:
            return "on";
        case PS2EnCompatMode::Off:
            return "off";
        case PS2EnCompatMode::Auto:
        default:
            return "auto";
        }
    }

    std::filesystem::path executableDirectory()
    {
#if defined(_WIN32)
        wchar_t buf[MAX_PATH]{};
        const DWORD len = GetModuleFileNameW(nullptr, buf, MAX_PATH);
        if (len > 0 && len < MAX_PATH)
        {
            return std::filesystem::path(buf).parent_path();
        }
#endif
        std::error_code ec;
        const std::filesystem::path cwd = std::filesystem::current_path(ec);
        return ec ? std::filesystem::path(".") : cwd;
    }
}

std::filesystem::path PS2HostConfig::defaultConfigPath()
{
    if (const char *envPath = std::getenv("PS2X_CONFIG"); envPath != nullptr && envPath[0] != '\0')
    {
        return std::filesystem::path(envPath);
    }
    return executableDirectory() / "kimikiss.ini";
}

std::filesystem::path PS2HostConfig::resolveModDir() const
{
    std::error_code ec;
    if (!modDir.empty())
    {
        const std::filesystem::path configured(modDir);
        if (std::filesystem::is_directory(configured, ec))
            return configured;
        return {};
    }
    const std::filesystem::path defaultMods = executableDirectory() / "mods";
    if (std::filesystem::is_directory(defaultMods, ec))
        return defaultMods;
    return {};
}

bool PS2HostConfig::loadFromFile(const std::filesystem::path &path)
{
    std::ifstream in(path);
    if (!in.is_open())
        return false;

    std::string section;
    std::string line;
    while (std::getline(in, line))
    {
        const std::string trimmed = trimWhitespace(line);
        if (trimmed.empty() || trimmed[0] == '#' || trimmed[0] == ';')
            continue;

        if (trimmed.front() == '[' && trimmed.back() == ']')
        {
            section = toLowerAscii(trimWhitespace(trimmed.substr(1, trimmed.size() - 2)));
            continue;
        }

        const size_t eq = trimmed.find('=');
        if (eq == std::string::npos)
            continue;

        const std::string key = toLowerAscii(trimWhitespace(trimmed.substr(0, eq)));
        const std::string val = trimWhitespace(trimmed.substr(eq + 1));

        if (section == "display")
        {
            if (key == "width")
                windowWidth = std::clamp(std::atoi(val.c_str()), 320, 7680);
            else if (key == "height")
                windowHeight = std::clamp(std::atoi(val.c_str()), 240, 4320);
            else if (key == "fullscreen")
                fullscreen = parseBool(val, fullscreen);
            else if (key == "fullscreen_mode")
                fullscreenMode = parseFullscreenMode(val, fullscreenMode);
            else if (key == "aspect")
                aspectMode = parseAspectMode(val, aspectMode);
            else if (key == "crop_bias")
                cropBiasY = std::clamp(static_cast<float>(std::atof(val.c_str())), 0.0f, 1.0f);
            else if (key == "internal_scale")
                internalScale = std::clamp<uint32_t>(static_cast<uint32_t>(std::max(1, std::atoi(val.c_str()))), 1u, 8u);
            else if (key == "filter")
                filterMode = parseFilterMode(val, filterMode);
            else if (key == "anime4k")
                anime4kMode = parseAnime4KMode(val, anime4kMode);
            else if (key == "scanlines")
                scanlineIntensity = std::clamp(static_cast<float>(std::atof(val.c_str())), 0.0f, 1.0f);
            else if (key == "vsync")
                vsync = parseBool(val, vsync);
        }
        else if (section == "audio")
        {
            if (key == "volume")
                masterVolume = std::clamp(static_cast<float>(std::atof(val.c_str())), 0.0f, 1.0f);
            else if (key == "mute")
                muteAudio = parseBool(val, muteAudio);
            else if (key == "mute_unfocused")
                muteOnFocusLoss = parseBool(val, muteOnFocusLoss);
        }
        else if (section == "controller")
        {
            if (key == "swap_ab")
                pad.swapAB = parseBool(val, pad.swapAB);
            else if (key == "stick_to_dpad")
                pad.stickToDpad = parseBool(val, pad.stickToDpad);
            else if (key == "deadzone")
                pad.stickDeadzone = std::clamp(static_cast<float>(std::atof(val.c_str())), 0.05f, 0.80f);
            else if (key == "trigger_threshold")
                pad.triggerThreshold = std::clamp(static_cast<float>(std::atof(val.c_str())), 0.05f, 0.95f);
            else if (key == "rumble")
                pad.rumbleEnabled = parseBool(val, pad.rumbleEnabled);
            else if (key == "rumble_strength")
                pad.rumbleStrength = std::clamp(static_cast<float>(std::atof(val.c_str())), 0.0f, 1.0f);
            else if (key == "gamepad_index")
                pad.gamepadIndex = std::clamp(std::atoi(val.c_str()), -1, 15);
            else if (key == "ignore_unfocused")
                pad.ignoreUnfocused = parseBool(val, pad.ignoreUnfocused);
        }
        else if (section == "mouse")
        {
            if (key == "enabled")
                pad.mouseEnabled = parseBool(val, pad.mouseEnabled);
        }
        else if (section == "paths")
        {
            if (key == "iso_path")
                isoPath = val;
            else if (key == "save_dir")
                saveDir = val;
        }
        else if (section == "mods")
        {
            if (key == "mod_dir")
                modDir = val;
            else if (key == "en_compat")
                enCompatMode = parseEnCompatMode(val, enCompatMode);
            else if (key == "separate_mod_saves")
                separateModSaves = parseBool(val, separateModSaves);
        }
    }

    return true;
}

bool PS2HostConfig::saveToFile(const std::filesystem::path &path) const
{
    std::error_code ec;
    if (path.has_parent_path())
    {
        std::filesystem::create_directories(path.parent_path(), ec);
    }

    std::ofstream out(path, std::ios::trunc);
    if (!out.is_open())
        return false;

    auto fmtFloat = [](float v) -> std::string
    {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%.2f", v);
        return buf;
    };

    out << "# KimiKiss: EbiKore+ PC Port Settings\n";
    out << "# Generated automatically; environment variables (PS2X_*) override values here.\n\n";

    out << "[display]\n";
    out << "width = " << std::clamp(windowWidth, 320, 7680) << "\n";
    out << "height = " << std::clamp(windowHeight, 240, 4320) << "\n";
    out << "fullscreen = " << (fullscreen ? "true" : "false") << "\n";
    out << "fullscreen_mode = " << fullscreenModeToString(fullscreenMode) << "\n";
    out << "aspect = " << aspectModeToString(aspectMode) << "\n";
    out << "crop_bias = " << fmtFloat(std::clamp(cropBiasY, 0.0f, 1.0f)) << "\n";
    out << "internal_scale = " << std::clamp<uint32_t>(internalScale, 1u, 8u) << "\n";
    out << "filter = " << filterModeToString(filterMode) << "\n";
    out << "anime4k = " << anime4KModeToString(anime4kMode) << "\n";
    out << "scanlines = " << fmtFloat(std::clamp(scanlineIntensity, 0.0f, 1.0f)) << "\n";
    out << "vsync = " << (vsync ? "true" : "false") << "\n\n";

    out << "[audio]\n";
    out << "volume = " << fmtFloat(std::clamp(masterVolume, 0.0f, 1.0f)) << "\n";
    out << "mute = " << (muteAudio ? "true" : "false") << "\n";
    out << "mute_unfocused = " << (muteOnFocusLoss ? "true" : "false") << "\n\n";

    out << "[controller]\n";
    out << "swap_ab = " << (pad.swapAB ? "true" : "false") << "\n";
    out << "stick_to_dpad = " << (pad.stickToDpad ? "true" : "false") << "\n";
    out << "deadzone = " << fmtFloat(std::clamp(pad.stickDeadzone, 0.05f, 0.80f)) << "\n";
    out << "trigger_threshold = " << fmtFloat(std::clamp(pad.triggerThreshold, 0.05f, 0.95f)) << "\n";
    out << "rumble = " << (pad.rumbleEnabled ? "true" : "false") << "\n";
    out << "rumble_strength = " << fmtFloat(std::clamp(pad.rumbleStrength, 0.0f, 1.0f)) << "\n";
    out << "gamepad_index = " << std::clamp(pad.gamepadIndex, -1, 15) << "\n";
    out << "ignore_unfocused = " << (pad.ignoreUnfocused ? "true" : "false") << "\n\n";

    out << "[mouse]\n";
    out << "enabled = " << (pad.mouseEnabled ? "true" : "false") << "\n\n";

    out << "[paths]\n";
    out << "iso_path = " << isoPath << "\n";
    out << "save_dir = " << saveDir << "\n\n";

    out << "[mods]\n";
    out << "mod_dir = " << modDir << "\n";
    out << "en_compat = " << enCompatModeToString(enCompatMode) << "\n";
    out << "separate_mod_saves = " << (separateModSaves ? "true" : "false") << "\n";

    return out.good();
}

void PS2HostConfig::applyEnvironmentOverrides()
{
    if (const char *resEnv = std::getenv("PS2X_RES"); resEnv != nullptr && resEnv[0] != '\0')
    {
        int parsedW = 0, parsedH = 0;
        if (std::sscanf(resEnv, "%dx%d", &parsedW, &parsedH) == 2 ||
            std::sscanf(resEnv, "%dX%d", &parsedW, &parsedH) == 2)
        {
            windowWidth = std::clamp(parsedW, 320, 7680);
            windowHeight = std::clamp(parsedH, 240, 4320);
        }
    }
    if (const char *fsEnv = std::getenv("PS2X_FULLSCREEN"); fsEnv != nullptr && fsEnv[0] != '\0')
    {
        if (std::strcmp(fsEnv, "0") == 0 || toLowerAscii(fsEnv) == "false")
        {
            fullscreen = false;
        }
        else
        {
            fullscreen = true;
            if (toLowerAscii(fsEnv) == "exclusive")
                fullscreenMode = GSFullscreenMode::Exclusive;
            else if (toLowerAscii(fsEnv) == "borderless")
                fullscreenMode = GSFullscreenMode::Borderless;
        }
    }
    if (const char *intScale = std::getenv("PS2X_INTEGER_SCALE");
        intScale != nullptr && intScale[0] != '\0' && std::strcmp(intScale, "0") != 0)
    {
        aspectMode = GSPresentScaleMode::Integer;
        filterMode = GSPresentFilterMode::Nearest;
    }
    if (const char *aspectEnv = std::getenv("PS2X_ASPECT"); aspectEnv != nullptr && aspectEnv[0] != '\0')
    {
        aspectMode = parseAspectMode(aspectEnv, aspectMode);
        if (aspectMode == GSPresentScaleMode::Integer)
            filterMode = GSPresentFilterMode::Nearest;
    }
    if (const char *cropBiasEnv = std::getenv("PS2X_CROP_BIAS"); cropBiasEnv != nullptr && cropBiasEnv[0] != '\0')
    {
        cropBiasY = std::clamp(static_cast<float>(std::atof(cropBiasEnv)), 0.0f, 1.0f);
    }
    if (const char *gsScaleEnv = std::getenv("PS2X_GS_SCALE"); gsScaleEnv != nullptr && gsScaleEnv[0] != '\0')
    {
        const int parsed = std::atoi(gsScaleEnv);
        internalScale = std::clamp<uint32_t>(static_cast<uint32_t>(std::max(parsed, 1)), 1u, 8u);
    }
    if (const char *filterEnv = std::getenv("PS2X_FILTER"); filterEnv != nullptr && filterEnv[0] != '\0')
    {
        filterMode = parseFilterMode(filterEnv, filterMode);
    }
    if (const char *a4kEnv = std::getenv("PS2X_ANIME4K"); a4kEnv != nullptr && a4kEnv[0] != '\0')
    {
        anime4kMode = parseAnime4KMode(a4kEnv, anime4kMode);
    }
    if (const char *scanEnv = std::getenv("PS2X_SCANLINES"); scanEnv != nullptr && scanEnv[0] != '\0')
    {
        scanlineIntensity = std::clamp(static_cast<float>(std::atof(scanEnv)), 0.0f, 1.0f);
    }
    if (const char *vsyncEnv = std::getenv("PS2X_VSYNC"); vsyncEnv != nullptr && vsyncEnv[0] != '\0')
    {
        vsync = parseBool(vsyncEnv, vsync);
    }
    if (const char *volEnv = std::getenv("PS2X_AUDIO_VOLUME"); volEnv != nullptr && volEnv[0] != '\0')
    {
        masterVolume = std::clamp(static_cast<float>(std::atof(volEnv)), 0.0f, 1.0f);
    }
    if (const char *muteEnv = std::getenv("PS2X_MUTE_UNFOCUSED"); muteEnv != nullptr && muteEnv[0] != '\0')
    {
        muteOnFocusLoss = parseBool(muteEnv, muteOnFocusLoss);
    }
    if (const char *swapEnv = std::getenv("PS2X_PAD_SWAP_AB"); swapEnv != nullptr && swapEnv[0] != '\0')
    {
        pad.swapAB = parseBool(swapEnv, pad.swapAB);
    }
    if (const char *stickEnv = std::getenv("PS2X_PAD_STICK_DPAD"); stickEnv != nullptr && stickEnv[0] != '\0')
    {
        pad.stickToDpad = parseBool(stickEnv, pad.stickToDpad);
    }
    if (const char *rumbleEnv = std::getenv("PS2X_PAD_RUMBLE"); rumbleEnv != nullptr && rumbleEnv[0] != '\0')
    {
        pad.rumbleEnabled = parseBool(rumbleEnv, pad.rumbleEnabled);
    }
    if (const char *mouseEnv = std::getenv("PS2X_MOUSE_VN"); mouseEnv != nullptr && mouseEnv[0] != '\0')
    {
        pad.mouseEnabled = parseBool(mouseEnv, pad.mouseEnabled);
    }
    if (const char *isoEnv = std::getenv("PS2X_ISO"); isoEnv != nullptr && isoEnv[0] != '\0')
    {
        isoPath = isoEnv;
    }
    if (const char *saveEnv = std::getenv("PS2X_SAVE_DIR"); saveEnv != nullptr && saveEnv[0] != '\0')
    {
        saveDir = saveEnv;
    }
    if (const char *modEnv = std::getenv("PS2X_MOD_DIR"); modEnv != nullptr && modEnv[0] != '\0')
    {
        modDir = modEnv;
    }
    if (const char *enEnv = std::getenv("PS2X_EN_COMPAT"); enEnv != nullptr && enEnv[0] != '\0')
    {
        enCompatMode = parseEnCompatMode(enEnv, enCompatMode);
    }
    if (const char *modSavesEnv = std::getenv("PS2X_MOD_SAVES"); modSavesEnv != nullptr && modSavesEnv[0] != '\0')
    {
        separateModSaves = parseBool(modSavesEnv, separateModSaves);
    }
}

namespace
{
    char g_activeModStatus[256] = "Vanilla JP (no mod active)";
}

void ps2xSetActiveModStatus(const char *status)
{
    if (!status)
        return;
    std::snprintf(g_activeModStatus, sizeof(g_activeModStatus), "%s", status);
}

const char *ps2xGetActiveModStatus()
{
    return g_activeModStatus;
}

// [kimikiss-recomp] Dynamic Windows XInput vibration bridge (kept here so
// ps2_pad.cpp does not need <windows.h> alongside raylib headers).
namespace
{
    char g_lastXInputRumbleStatus[160] = "Idle";
}

const char *ps2xLastXInputRumbleStatus()
{
    return g_lastXInputRumbleStatus;
}

void ps2xSetXInputVibration(int preferredSlot, uint16_t leftMotor, uint16_t rightMotor)
{
#if defined(_WIN32)
    struct XInputVibrationRaw
    {
        uint16_t wLeftMotorSpeed;
        uint16_t wRightMotorSpeed;
    };
    struct XInputGamepadRaw
    {
        uint16_t wButtons;
        uint8_t bLeftTrigger;
        uint8_t bRightTrigger;
        int16_t sThumbLX;
        int16_t sThumbLY;
        int16_t sThumbRX;
        int16_t sThumbRY;
    };
    struct XInputStateRaw
    {
        uint32_t dwPacketNumber;
        XInputGamepadRaw Gamepad;
    };

    using SetStateFn = DWORD(WINAPI *)(DWORD, XInputVibrationRaw *);
    using GetStateFn = DWORD(WINAPI *)(DWORD, XInputStateRaw *);
    using EnableFn = void(WINAPI *)(BOOL);

    struct XInputApi
    {
        SetStateFn setState = nullptr;
        GetStateFn getState = nullptr;
        const char *dllName = "none";
        XInputApi()
        {
            static constexpr const char *kDlls[] = {"xinput1_4.dll", "xinput1_3.dll", "xinput9_1_0.dll"};
            for (const char *dll : kDlls)
            {
                if (HMODULE mod = LoadLibraryA(dll))
                {
                    setState = reinterpret_cast<SetStateFn>(GetProcAddress(mod, "XInputSetState"));
                    getState = reinterpret_cast<GetStateFn>(GetProcAddress(mod, "XInputGetState"));
                    if (auto enableFn = reinterpret_cast<EnableFn>(GetProcAddress(mod, "XInputEnable")))
                    {
                        enableFn(TRUE);
                    }
                    if (setState != nullptr)
                    {
                        dllName = dll;
                        break;
                    }
                }
            }
        }
    };
    static XInputApi s_api;
    if (!s_api.setState)
    {
        std::snprintf(g_lastXInputRumbleStatus, sizeof(g_lastXInputRumbleStatus),
                      "XInput DLL unavailable");
        return;
    }

    XInputVibrationRaw vib{leftMotor, rightMotor};

    if (preferredSlot < 0)
    {
        // Broadcast stop to all 4 XInput slots (used on shutdown/unfocus).
        for (DWORD u = 0; u < 4; ++u)
            (void)s_api.setState(u, &vib);
        return;
    }

    DWORD targetUser = static_cast<DWORD>(std::clamp(preferredSlot, 0, 3));
    if (s_api.getState)
    {
        XInputStateRaw st{};
        if (s_api.getState(targetUser, &st) != ERROR_SUCCESS)
        {
            // Fallback to first connected XInput controller if GLFW slot shifted.
            for (DWORD u = 0; u < 4; ++u)
            {
                if (s_api.getState(u, &st) == ERROR_SUCCESS)
                {
                    targetUser = u;
                    break;
                }
            }
        }
    }
    const DWORD rc = s_api.setState(targetUser, &vib);
    if (leftMotor != 0u || rightMotor != 0u)
    {
        std::snprintf(g_lastXInputRumbleStatus, sizeof(g_lastXInputRumbleStatus),
                      "%s user %lu: L=%u R=%u (rc=%lu)",
                      s_api.dllName,
                      static_cast<unsigned long>(targetUser),
                      static_cast<unsigned int>(leftMotor),
                      static_cast<unsigned int>(rightMotor),
                      static_cast<unsigned long>(rc));
    }
#else
    (void)preferredSlot;
    (void)leftMotor;
    (void)rightMotor;
#endif
}

// [kimikiss-recomp] Authoritative Win32 foreground check using GetForegroundWindow()
// (strictly stronger than GLFW's thread-local GetActiveWindow() check).
bool ps2xIsGlfwWindowForeground(void *glfwWin)
{
#if defined(_WIN32) && defined(PS2X_ENABLE_VULKAN) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)
    if (!glfwWin)
        return false;
    HWND hwnd = glfwGetWin32Window(static_cast<GLFWwindow *>(glfwWin));
    if (!hwnd)
        return false;
    return (GetForegroundWindow() == hwnd) && !IsIconic(hwnd);
#else
    (void)glfwWin;
    return true;
#endif
}

// [kimikiss-recomp] Win32 modal move/resize live-render hook.
// While dragging or resizing a window on Windows, DefWindowProc enters an internal
// modal loop inside glfwPollEvents(). Installing a 16 ms WM_TIMER on WM_ENTERSIZEMOVE
// lets the Vulkan swapchain presenter keep rendering smoothly at ~60 Hz during drag/resize.
#if defined(_WIN32) && defined(PS2X_ENABLE_VULKAN) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)
namespace
{
    constexpr UINT_PTR kModalMoveTimerId = 0x50533252u;
    WNDPROC g_origGlfwWndProc = nullptr;
    HWND g_hookedGlfwHwnd = nullptr;
    void (*g_modalMoveTickFn)(void *) = nullptr;
    void *g_modalMoveTickUser = nullptr;
    bool g_inModalSizeMove = false;

    LRESULT CALLBACK ps2xModalMoveWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
    {
        switch (msg)
        {
        case WM_ENTERSIZEMOVE:
            g_inModalSizeMove = true;
            SetTimer(hwnd, kModalMoveTimerId, 16u, nullptr);
            break;
        case WM_EXITSIZEMOVE:
            KillTimer(hwnd, kModalMoveTimerId);
            g_inModalSizeMove = false;
            break;
        case WM_TIMER:
            if (wParam == kModalMoveTimerId && g_inModalSizeMove && g_modalMoveTickFn != nullptr)
            {
                g_modalMoveTickFn(g_modalMoveTickUser);
                return 0;
            }
            break;
        case WM_NCDESTROY:
            KillTimer(hwnd, kModalMoveTimerId);
            g_inModalSizeMove = false;
            if (g_origGlfwWndProc != nullptr && hwnd == g_hookedGlfwHwnd)
            {
                WNDPROC orig = g_origGlfwWndProc;
                SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(orig));
                g_origGlfwWndProc = nullptr;
                g_hookedGlfwHwnd = nullptr;
                g_modalMoveTickFn = nullptr;
                g_modalMoveTickUser = nullptr;
                return CallWindowProcW(orig, hwnd, msg, wParam, lParam);
            }
            break;
        default:
            break;
        }
        return g_origGlfwWndProc ? CallWindowProcW(g_origGlfwWndProc, hwnd, msg, wParam, lParam)
                                 : DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}
#endif

void ps2xInstallModalMoveRenderHook(void *glfwWin, void (*tickFn)(void *), void *userData)
{
#if defined(_WIN32) && defined(PS2X_ENABLE_VULKAN) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)
    if (!glfwWin || !tickFn)
        return;
    HWND hwnd = glfwGetWin32Window(static_cast<GLFWwindow *>(glfwWin));
    if (!hwnd || g_hookedGlfwHwnd == hwnd)
        return;
    g_modalMoveTickFn = tickFn;
    g_modalMoveTickUser = userData;
    g_hookedGlfwHwnd = hwnd;
    g_inModalSizeMove = false;
    g_origGlfwWndProc = reinterpret_cast<WNDPROC>(
        SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&ps2xModalMoveWndProc)));
#else
    (void)glfwWin;
    (void)tickFn;
    (void)userData;
#endif
}

void ps2xUninstallModalMoveRenderHook(void *glfwWin)
{
#if defined(_WIN32) && defined(PS2X_ENABLE_VULKAN) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)
    if (!glfwWin)
        return;
    HWND hwnd = glfwGetWin32Window(static_cast<GLFWwindow *>(glfwWin));
    if (hwnd && hwnd == g_hookedGlfwHwnd && g_origGlfwWndProc != nullptr)
    {
        KillTimer(hwnd, kModalMoveTimerId);
        g_inModalSizeMove = false;
        g_modalMoveTickFn = nullptr;
        g_modalMoveTickUser = nullptr;
        if (GetWindowLongPtrW(hwnd, GWLP_WNDPROC) == reinterpret_cast<LONG_PTR>(&ps2xModalMoveWndProc))
        {
            SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(g_origGlfwWndProc));
            g_origGlfwWndProc = nullptr;
            g_hookedGlfwHwnd = nullptr;
        }
    }
#else
    (void)glfwWin;
#endif
}

