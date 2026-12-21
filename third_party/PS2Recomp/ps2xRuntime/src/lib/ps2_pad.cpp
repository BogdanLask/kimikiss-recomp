#include "runtime/ps2_pad.h"
#include "ps2_host_backend.h"
#if defined(PS2X_ENABLE_VULKAN) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)
#include <GLFW/glfw3.h>
#endif
#include <algorithm>
#include <cmath>
#include <cstring>

// Defined in ps2_host_config.cpp to avoid <windows.h> vs raylib header conflicts.
void ps2xSetXInputVibration(int preferredSlot, uint16_t leftMotor, uint16_t rightMotor);
bool ps2xIsGlfwWindowForeground(void *glfwWin);

namespace
{
    constexpr uint8_t kPadAnalogMarker = 0x73;
    constexpr uint8_t kPadStickCenter = 0x80;

    // Standard PS2 libpad bit positions in little-endian u16 (data[2] = bits 0..7, data[3] = bits 8..15).
    constexpr uint16_t PAD_SELECT = 0x0001u;
    constexpr uint16_t PAD_L3 = 0x0002u;
    constexpr uint16_t PAD_R3 = 0x0004u;
    constexpr uint16_t PAD_START = 0x0008u;
    constexpr uint16_t PAD_UP = 0x0010u;
    constexpr uint16_t PAD_RIGHT = 0x0020u;
    constexpr uint16_t PAD_DOWN = 0x0040u;
    constexpr uint16_t PAD_LEFT = 0x0080u;
    constexpr uint16_t PAD_L2 = 0x0100u;
    constexpr uint16_t PAD_R2 = 0x0200u;
    constexpr uint16_t PAD_L1 = 0x0400u;
    constexpr uint16_t PAD_R1 = 0x0800u;
    constexpr uint16_t PAD_TRIANGLE = 0x1000u;
    constexpr uint16_t PAD_CIRCLE = 0x2000u;
    constexpr uint16_t PAD_CROSS = 0x4000u;
    constexpr uint16_t PAD_SQUARE = 0x8000u;

    struct GamepadButtonMap
    {
        int hostButton;
        uint16_t ps2Mask;
    };

    struct KeyboardKeyMap
    {
        int hostKey;
        uint16_t ps2Mask;
    };

    constexpr GamepadButtonMap kGamepadButtonMap[] = {
        {GAMEPAD_BUTTON_LEFT_FACE_UP, PAD_UP},
        {GAMEPAD_BUTTON_LEFT_FACE_DOWN, PAD_DOWN},
        {GAMEPAD_BUTTON_LEFT_FACE_LEFT, PAD_LEFT},
        {GAMEPAD_BUTTON_LEFT_FACE_RIGHT, PAD_RIGHT},
        {GAMEPAD_BUTTON_RIGHT_FACE_LEFT, PAD_SQUARE},
        {GAMEPAD_BUTTON_RIGHT_FACE_UP, PAD_TRIANGLE},
        {GAMEPAD_BUTTON_LEFT_TRIGGER_1, PAD_L1},
        {GAMEPAD_BUTTON_RIGHT_TRIGGER_1, PAD_R1},
        {GAMEPAD_BUTTON_LEFT_TRIGGER_2, PAD_L2},
        {GAMEPAD_BUTTON_RIGHT_TRIGGER_2, PAD_R2},
        {GAMEPAD_BUTTON_MIDDLE_RIGHT, PAD_START},
        {GAMEPAD_BUTTON_MIDDLE_LEFT, PAD_SELECT},
        {GAMEPAD_BUTTON_LEFT_THUMB, PAD_L3},
        {GAMEPAD_BUTTON_RIGHT_THUMB, PAD_R3},
    };

    // [kimikiss-recomp] Japanese PS2 confirm/cancel layout (Circle=Confirm, Cross=Cancel):
    // Arrows / WASD = D-Pad, Z / Enter = Circle, X / Esc / Backspace = Cross,
    // C = Square, V = Triangle, Q / E = L1 / R1, 1 / 3 = L2 / R2,
    // Space = Start, Tab = Select, LeftCtrl / RightCtrl = L3 / R3.
    constexpr KeyboardKeyMap kKeyboardKeyMap[] = {
        {KEY_UP, PAD_UP},
        {KEY_W, PAD_UP},
        {KEY_DOWN, PAD_DOWN},
        {KEY_S, PAD_DOWN},
        {KEY_LEFT, PAD_LEFT},
        {KEY_A, PAD_LEFT},
        {KEY_RIGHT, PAD_RIGHT},
        {KEY_D, PAD_RIGHT},
        {KEY_Z, PAD_CIRCLE},
        {KEY_ENTER, PAD_CIRCLE},
        {KEY_KP_ENTER, PAD_CIRCLE},
        {KEY_X, PAD_CROSS},
        {KEY_ESCAPE, PAD_CROSS},
        {KEY_BACKSPACE, PAD_CROSS},
        {KEY_C, PAD_SQUARE},
        {KEY_V, PAD_TRIANGLE},
        {KEY_Q, PAD_L1},
        {KEY_E, PAD_R1},
        {KEY_ONE, PAD_L2},
        {KEY_KP_1, PAD_L2},
        {KEY_THREE, PAD_R2},
        {KEY_KP_3, PAD_R2},
        {KEY_SPACE, PAD_START},
        {KEY_TAB, PAD_SELECT},
        {KEY_LEFT_CONTROL, PAD_L3},
        {KEY_RIGHT_CONTROL, PAD_R3},
    };

    uint8_t axisToByte(float axis)
    {
        axis = std::clamp(axis, -1.0f, 1.0f);
        return static_cast<uint8_t>(std::lround((axis + 1.0f) * 127.5f));
    }

    uint64_t packSnapshot(uint16_t buttons, uint8_t lx, uint8_t ly, uint8_t rx, uint8_t ry)
    {
        return static_cast<uint64_t>(buttons) |
               (static_cast<uint64_t>(lx) << 16) |
               (static_cast<uint64_t>(ly) << 24) |
               (static_cast<uint64_t>(rx) << 32) |
               (static_cast<uint64_t>(ry) << 40);
    }

    void applyStickToDpad(float rawLx, float rawLy, float deadzone, uint16_t &buttons)
    {
        const float dz = std::clamp(deadzone, 0.05f, 0.80f);
        if (rawLx < -dz)
            buttons = static_cast<uint16_t>(buttons & ~PAD_LEFT);
        if (rawLx > dz)
            buttons = static_cast<uint16_t>(buttons & ~PAD_RIGHT);
        if (rawLy < -dz)
            buttons = static_cast<uint16_t>(buttons & ~PAD_UP);
        if (rawLy > dz)
            buttons = static_cast<uint16_t>(buttons & ~PAD_DOWN);
    }

    int resolveRaylibGamepadSlot(int port, int configuredIndex, int excludeSlot)
    {
        if (port == 0 && configuredIndex >= 0 && configuredIndex < 4)
        {
            return IsGamepadAvailable(configuredIndex) ? configuredIndex : -1;
        }
        for (int i = 0; i < 4; ++i)
        {
            if (i == excludeSlot)
                continue;
            if (IsGamepadAvailable(i))
                return i;
        }
        return -1;
    }

    void pollGamepadIntoState(int gamepadIndex,
                              const PSPadConfig &cfg,
                              uint16_t &buttons,
                              uint8_t &lx,
                              uint8_t &ly,
                              uint8_t &rx,
                              uint8_t &ry)
    {
        if (gamepadIndex < 0 || !IsGamepadAvailable(gamepadIndex))
        {
            return;
        }

        for (const GamepadButtonMap &entry : kGamepadButtonMap)
        {
            if (IsGamepadButtonDown(gamepadIndex, entry.hostButton))
            {
                buttons = static_cast<uint16_t>(buttons & ~entry.ps2Mask);
            }
        }

        const uint16_t maskA = cfg.swapAB ? PAD_CIRCLE : PAD_CROSS;
        const uint16_t maskB = cfg.swapAB ? PAD_CROSS : PAD_CIRCLE;
        if (IsGamepadButtonDown(gamepadIndex, GAMEPAD_BUTTON_RIGHT_FACE_DOWN))
            buttons = static_cast<uint16_t>(buttons & ~maskA);
        if (IsGamepadButtonDown(gamepadIndex, GAMEPAD_BUTTON_RIGHT_FACE_RIGHT))
            buttons = static_cast<uint16_t>(buttons & ~maskB);

        const float trigThresholdAxis = std::clamp(cfg.triggerThreshold, 0.05f, 0.95f) * 2.0f - 1.0f;
        if (GetGamepadAxisMovement(gamepadIndex, GAMEPAD_AXIS_LEFT_TRIGGER) > trigThresholdAxis)
            buttons = static_cast<uint16_t>(buttons & ~PAD_L2);
        if (GetGamepadAxisMovement(gamepadIndex, GAMEPAD_AXIS_RIGHT_TRIGGER) > trigThresholdAxis)
            buttons = static_cast<uint16_t>(buttons & ~PAD_R2);

        const float rawLx = GetGamepadAxisMovement(gamepadIndex, GAMEPAD_AXIS_LEFT_X);
        const float rawLy = GetGamepadAxisMovement(gamepadIndex, GAMEPAD_AXIS_LEFT_Y);
        if (cfg.stickToDpad)
            applyStickToDpad(rawLx, rawLy, cfg.stickDeadzone, buttons);

        lx = axisToByte(rawLx);
        ly = axisToByte(rawLy);
        rx = axisToByte(GetGamepadAxisMovement(gamepadIndex, GAMEPAD_AXIS_RIGHT_X));
        ry = axisToByte(GetGamepadAxisMovement(gamepadIndex, GAMEPAD_AXIS_RIGHT_Y));
    }

#if defined(PS2X_ENABLE_VULKAN) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)
    constexpr KeyboardKeyMap kGlfwKeyboardKeyMap[] = {
        {GLFW_KEY_UP, PAD_UP},
        {GLFW_KEY_W, PAD_UP},
        {GLFW_KEY_DOWN, PAD_DOWN},
        {GLFW_KEY_S, PAD_DOWN},
        {GLFW_KEY_LEFT, PAD_LEFT},
        {GLFW_KEY_A, PAD_LEFT},
        {GLFW_KEY_RIGHT, PAD_RIGHT},
        {GLFW_KEY_D, PAD_RIGHT},
        {GLFW_KEY_Z, PAD_CIRCLE},
        {GLFW_KEY_ENTER, PAD_CIRCLE},
        {GLFW_KEY_KP_ENTER, PAD_CIRCLE},
        {GLFW_KEY_X, PAD_CROSS},
        {GLFW_KEY_ESCAPE, PAD_CROSS},
        {GLFW_KEY_BACKSPACE, PAD_CROSS},
        {GLFW_KEY_C, PAD_SQUARE},
        {GLFW_KEY_V, PAD_TRIANGLE},
        {GLFW_KEY_Q, PAD_L1},
        {GLFW_KEY_E, PAD_R1},
        {GLFW_KEY_1, PAD_L2},
        {GLFW_KEY_KP_1, PAD_L2},
        {GLFW_KEY_3, PAD_R2},
        {GLFW_KEY_KP_3, PAD_R2},
        {GLFW_KEY_SPACE, PAD_START},
        {GLFW_KEY_TAB, PAD_SELECT},
        {GLFW_KEY_LEFT_CONTROL, PAD_L3},
        {GLFW_KEY_RIGHT_CONTROL, PAD_R3},
    };

    constexpr GamepadButtonMap kGlfwGamepadButtonMap[] = {
        {GLFW_GAMEPAD_BUTTON_DPAD_UP, PAD_UP},
        {GLFW_GAMEPAD_BUTTON_DPAD_DOWN, PAD_DOWN},
        {GLFW_GAMEPAD_BUTTON_DPAD_LEFT, PAD_LEFT},
        {GLFW_GAMEPAD_BUTTON_DPAD_RIGHT, PAD_RIGHT},
        {GLFW_GAMEPAD_BUTTON_X, PAD_SQUARE},
        {GLFW_GAMEPAD_BUTTON_Y, PAD_TRIANGLE},
        {GLFW_GAMEPAD_BUTTON_LEFT_BUMPER, PAD_L1},
        {GLFW_GAMEPAD_BUTTON_RIGHT_BUMPER, PAD_R1},
        {GLFW_GAMEPAD_BUTTON_START, PAD_START},
        {GLFW_GAMEPAD_BUTTON_BACK, PAD_SELECT},
        {GLFW_GAMEPAD_BUTTON_LEFT_THUMB, PAD_L3},
        {GLFW_GAMEPAD_BUTTON_RIGHT_THUMB, PAD_R3},
    };

    int resolveGlfwGamepadSlot(int port, int configuredIndex, int excludeSlot)
    {
        if (port == 0 && configuredIndex >= 0 && configuredIndex <= GLFW_JOYSTICK_LAST)
        {
            const int jid = GLFW_JOYSTICK_1 + configuredIndex;
            if (glfwJoystickPresent(jid) == GLFW_TRUE && glfwJoystickIsGamepad(jid) == GLFW_TRUE)
                return configuredIndex;
            return -1;
        }
        for (int slot = 0; slot <= GLFW_JOYSTICK_LAST; ++slot)
        {
            if (slot == excludeSlot)
                continue;
            const int jid = GLFW_JOYSTICK_1 + slot;
            if (glfwJoystickPresent(jid) == GLFW_TRUE && glfwJoystickIsGamepad(jid) == GLFW_TRUE)
                return slot;
        }
        return -1;
    }

    void pollGlfwGamepadIntoState(int slot,
                                  const PSPadConfig &cfg,
                                  uint16_t &buttons,
                                  uint8_t &lx,
                                  uint8_t &ly,
                                  uint8_t &rx,
                                  uint8_t &ry)
    {
        if (slot < 0 || slot > GLFW_JOYSTICK_LAST)
            return;

        const int jid = GLFW_JOYSTICK_1 + slot;
        if (!glfwJoystickIsGamepad(jid))
            return;

        GLFWgamepadstate gp{};
        if (!glfwGetGamepadState(jid, &gp))
            return;

        for (const GamepadButtonMap &entry : kGlfwGamepadButtonMap)
        {
            if (gp.buttons[entry.hostButton] == GLFW_PRESS)
                buttons = static_cast<uint16_t>(buttons & ~entry.ps2Mask);
        }

        const uint16_t maskA = cfg.swapAB ? PAD_CIRCLE : PAD_CROSS;
        const uint16_t maskB = cfg.swapAB ? PAD_CROSS : PAD_CIRCLE;
        if (gp.buttons[GLFW_GAMEPAD_BUTTON_A] == GLFW_PRESS)
            buttons = static_cast<uint16_t>(buttons & ~maskA);
        if (gp.buttons[GLFW_GAMEPAD_BUTTON_B] == GLFW_PRESS)
            buttons = static_cast<uint16_t>(buttons & ~maskB);

        // Xbox / standard analog triggers range from -1.0 (released) to +1.0 (pressed).
        const float trigThresholdAxis = std::clamp(cfg.triggerThreshold, 0.05f, 0.95f) * 2.0f - 1.0f;
        if (gp.axes[GLFW_GAMEPAD_AXIS_LEFT_TRIGGER] > trigThresholdAxis)
            buttons = static_cast<uint16_t>(buttons & ~PAD_L2);
        if (gp.axes[GLFW_GAMEPAD_AXIS_RIGHT_TRIGGER] > trigThresholdAxis)
            buttons = static_cast<uint16_t>(buttons & ~PAD_R2);

        const float rawLx = gp.axes[GLFW_GAMEPAD_AXIS_LEFT_X];
        const float rawLy = gp.axes[GLFW_GAMEPAD_AXIS_LEFT_Y];
        if (cfg.stickToDpad)
            applyStickToDpad(rawLx, rawLy, cfg.stickDeadzone, buttons);

        lx = axisToByte(rawLx);
        ly = axisToByte(rawLy);
        rx = axisToByte(gp.axes[GLFW_GAMEPAD_AXIS_RIGHT_X]);
        ry = axisToByte(gp.axes[GLFW_GAMEPAD_AXIS_RIGHT_Y]);
    }
#endif
}

PSPadBackend::~PSPadBackend()
{
    shutdown();
}

void PSPadBackend::shutdown()
{
    std::lock_guard<std::mutex> lock(m_configMutex);
    m_testRumbleActive = false;
    for (int port = 0; port < 2; ++port)
    {
        m_guestSmallMotor[port] = 0u;
        m_guestLargeMotor[port] = 0u;
        m_appliedSmallMotor[port] = 0u;
        m_appliedLargeMotor[port] = 0u;
        m_status[port].lastSmallMotor = 0u;
        m_status[port].lastLargeMotor = 0u;
    }
    ps2xSetXInputVibration(-1, 0u, 0u);
}

void PSPadBackend::setConfig(const PSPadConfig &config)
{
    std::lock_guard<std::mutex> lock(m_configMutex);
    m_config = config;
    m_config.stickDeadzone = std::clamp(m_config.stickDeadzone, 0.05f, 0.80f);
    m_config.triggerThreshold = std::clamp(m_config.triggerThreshold, 0.05f, 0.95f);
    m_config.rumbleStrength = std::clamp(m_config.rumbleStrength, 0.0f, 1.0f);
    m_config.gamepadIndex = std::clamp(m_config.gamepadIndex, -1, 15);

    for (int port = 0; port < 2; ++port)
    {
        applyRumbleOutputLocked(port, m_guestSmallMotor[port], m_guestLargeMotor[port], false);
    }
}

PSPadConfig PSPadBackend::config() const
{
    std::lock_guard<std::mutex> lock(m_configMutex);
    return m_config;
}

void PSPadBackend::setActuators(int port, uint8_t smallMotor, uint8_t largeMotor)
{
    if (port < 0 || port >= 2)
        return;

    std::lock_guard<std::mutex> lock(m_configMutex);
    m_guestSmallMotor[port] = smallMotor;
    m_guestLargeMotor[port] = largeMotor;
    m_status[port].lastSmallMotor = smallMotor;
    m_status[port].lastLargeMotor = largeMotor;
    if (!(port == 0 && m_testRumbleActive))
        applyRumbleOutputLocked(port, smallMotor, largeMotor, false);
}

void PSPadBackend::triggerTestRumble(uint32_t durationMs)
{
    std::lock_guard<std::mutex> lock(m_configMutex);
    m_testRumbleActive = true;
    m_testRumbleUntil = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::clamp(durationMs, 50u, 1500u));
    m_appliedSmallMotor[0] = 0u;
    m_appliedLargeMotor[0] = 0u;
    applyRumbleOutputLocked(0, 255u, 255u, false);
}

void PSPadBackend::addMouseScrollDelta(double yOffset)
{
    if (yOffset > 0.05)
    {
        m_wheelPulseUpFrames.store(2, std::memory_order_relaxed);
    }
    else if (yOffset < -0.05)
    {
        m_wheelPulseDownFrames.store(2, std::memory_order_relaxed);
    }
}

PSPadStatus PSPadBackend::status(int port) const
{
    if (port < 0 || port >= 2)
        return PSPadStatus{};
    std::lock_guard<std::mutex> lock(m_configMutex);
    return m_status[port];
}

void PSPadBackend::applyRumbleOutputLocked(int port, uint8_t smallMotor, uint8_t largeMotor, bool forceStop)
{
    if (port < 0 || port >= 2)
        return;

    uint8_t outSmall = 0u;
    uint8_t outLarge = 0u;
    if (!forceStop && m_config.rumbleEnabled && (m_windowFocused || !m_config.ignoreUnfocused))
    {
        const float strength = std::clamp(m_config.rumbleStrength, 0.0f, 1.0f);
        outSmall = static_cast<uint8_t>(std::lround(static_cast<float>(smallMotor) * strength));
        outLarge = static_cast<uint8_t>(std::lround(static_cast<float>(largeMotor) * strength));
    }

    if (outSmall == m_appliedSmallMotor[port] && outLarge == m_appliedLargeMotor[port])
        return;

    m_appliedSmallMotor[port] = outSmall;
    m_appliedLargeMotor[port] = outLarge;

    const int preferredSlot = (m_status[port].activeSlot >= 0) ? m_status[port].activeSlot : port;
    // PS2 large motor = low-frequency left motor; PS2 small motor = high-frequency right motor.
    const uint16_t leftWord = static_cast<uint16_t>(outLarge) * 257u;
    const uint16_t rightWord = static_cast<uint16_t>(outSmall) * 257u;
    ps2xSetXInputVibration(preferredSlot, leftWord, rightWord);
}

void PSPadBackend::pollHostInput(void *glfwWindow, bool blockMouse, bool blockKeyboard)
{
    PSPadConfig cfg{};
    bool testRumbleActive = false;
    {
        std::lock_guard<std::mutex> lock(m_configMutex);
        cfg = m_config;
        if (m_testRumbleActive)
        {
            if (std::chrono::steady_clock::now() >= m_testRumbleUntil)
            {
                m_testRumbleActive = false;
                applyRumbleOutputLocked(0, m_guestSmallMotor[0], m_guestLargeMotor[0], false);
            }
            else
            {
                testRumbleActive = true;
            }
        }
    }

#if defined(PS2X_ENABLE_VULKAN) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)
    if (glfwWindow != nullptr)
    {
        GLFWwindow *win = static_cast<GLFWwindow *>(glfwWindow);
        const bool focused = (glfwGetWindowAttrib(win, GLFW_FOCUSED) != 0) && ps2xIsGlfwWindowForeground(win);

        {
            std::lock_guard<std::mutex> lock(m_configMutex);
            const bool prevFocused = m_windowFocused;
            m_windowFocused = focused;
            if (prevFocused != focused && cfg.ignoreUnfocused)
            {
                for (int port = 0; port < 2; ++port)
                {
                    if (!focused)
                        applyRumbleOutputLocked(port, 0u, 0u, true);
                    else if (port == 0 && m_testRumbleActive)
                        applyRumbleOutputLocked(0, 255u, 255u, false);
                    else
                        applyRumbleOutputLocked(port, m_guestSmallMotor[port], m_guestLargeMotor[port], false);
                }
            }
        }

        if (cfg.ignoreUnfocused && !focused)
        {
            m_wheelPulseUpFrames.store(0, std::memory_order_relaxed);
            m_wheelPulseDownFrames.store(0, std::memory_order_relaxed);
            m_portSnapshots[0].store(kNeutralSnapshot, std::memory_order_relaxed);
            m_portSnapshots[1].store(kNeutralSnapshot, std::memory_order_relaxed);
            return;
        }

        const bool altHeld = glfwGetKey(win, GLFW_KEY_LEFT_ALT) == GLFW_PRESS ||
                             glfwGetKey(win, GLFW_KEY_RIGHT_ALT) == GLFW_PRESS;

        int slot0 = resolveGlfwGamepadSlot(0, cfg.gamepadIndex, -1);
        int slot1 = resolveGlfwGamepadSlot(1, -1, slot0);
        const int slots[2] = {slot0, slot1};

        {
            std::lock_guard<std::mutex> lock(m_configMutex);
            for (int port = 0; port < 2; ++port)
            {
                const int s = slots[port];
                m_status[port].activeSlot = s;
                m_status[port].connected = (s >= 0);
                if (s >= 0)
                {
                    const char *gpName = glfwGetGamepadName(GLFW_JOYSTICK_1 + s);
                    m_status[port].name = gpName ? gpName : "Gamepad";
                }
                else
                {
                    m_status[port].name.clear();
                }
            }
            if (testRumbleActive)
                applyRumbleOutputLocked(0, 255u, 255u, false);
        }

        for (int port = 0; port < 2; ++port)
        {
            uint16_t buttons = 0xFFFFu;
            uint8_t lx = kPadStickCenter;
            uint8_t ly = kPadStickCenter;
            uint8_t rx = kPadStickCenter;
            uint8_t ry = kPadStickCenter;

            pollGlfwGamepadIntoState(slots[port], cfg, buttons, lx, ly, rx, ry);

            if (port == 0)
            {
                if (!blockKeyboard)
                {
                    for (const KeyboardKeyMap &entry : kGlfwKeyboardKeyMap)
                    {
                        // Avoid Alt+Enter fullscreen toggle also triggering PS2 Circle.
                        if (altHeld && (entry.hostKey == GLFW_KEY_ENTER || entry.hostKey == GLFW_KEY_KP_ENTER))
                            continue;
                        if (glfwGetKey(win, entry.hostKey) == GLFW_PRESS)
                            buttons = static_cast<uint16_t>(buttons & ~entry.ps2Mask);
                    }

                    // [kimikiss-recomp] Dedicated I/J/K/L Left Stick mapping for keyboard-only
                    // players during the 7 *_FEV / PLY_JEV interactive camera scenes (separate
                    // from WASD/Arrows D-Pad zoom). Only applies when gamepad Left Stick is centered.
                    if (lx == kPadStickCenter && ly == kPadStickCenter)
                    {
                        float kx = 0.0f;
                        float ky = 0.0f;
                        if (glfwGetKey(win, GLFW_KEY_L) == GLFW_PRESS) kx += 1.0f;
                        if (glfwGetKey(win, GLFW_KEY_J) == GLFW_PRESS) kx -= 1.0f;
                        if (glfwGetKey(win, GLFW_KEY_K) == GLFW_PRESS) ky += 1.0f;
                        if (glfwGetKey(win, GLFW_KEY_I) == GLFW_PRESS) ky -= 1.0f;
                        if (kx != 0.0f) lx = axisToByte(kx);
                        if (ky != 0.0f) ly = axisToByte(ky);
                    }
                }

                if (cfg.mouseEnabled && !blockMouse)
                {
                    if (glfwGetMouseButton(win, GLFW_MOUSE_BUTTON_LEFT) == GLFW_PRESS)
                        buttons = static_cast<uint16_t>(buttons & ~PAD_CIRCLE);
                    if (glfwGetMouseButton(win, GLFW_MOUSE_BUTTON_RIGHT) == GLFW_PRESS)
                        buttons = static_cast<uint16_t>(buttons & ~PAD_CROSS);

                    int upFrames = m_wheelPulseUpFrames.load(std::memory_order_relaxed);
                    if (upFrames > 0)
                    {
                        m_wheelPulseUpFrames.store(upFrames - 1, std::memory_order_relaxed);
                        buttons = static_cast<uint16_t>(buttons & ~PAD_UP);
                    }
                    int downFrames = m_wheelPulseDownFrames.load(std::memory_order_relaxed);
                    if (downFrames > 0)
                    {
                        m_wheelPulseDownFrames.store(downFrames - 1, std::memory_order_relaxed);
                        buttons = static_cast<uint16_t>(buttons & ~PAD_DOWN);
                    }
                }
                else
                {
                    m_wheelPulseUpFrames.store(0, std::memory_order_relaxed);
                    m_wheelPulseDownFrames.store(0, std::memory_order_relaxed);
                }
            }

            m_portSnapshots[port].store(packSnapshot(buttons, lx, ly, rx, ry), std::memory_order_relaxed);
        }
        return;
    }
#else
    (void)glfwWindow;
#endif

    if (!IsWindowReady())
    {
        return;
    }

    const bool focused = IsWindowFocused();
    {
        std::lock_guard<std::mutex> lock(m_configMutex);
        const bool prevFocused = m_windowFocused;
        m_windowFocused = focused;
        if (prevFocused != focused && cfg.ignoreUnfocused)
        {
            for (int port = 0; port < 2; ++port)
            {
                applyRumbleOutputLocked(port,
                                        focused ? m_guestSmallMotor[port] : 0u,
                                        focused ? m_guestLargeMotor[port] : 0u,
                                        !focused);
            }
        }
    }

    if (cfg.ignoreUnfocused && !focused)
    {
        m_portSnapshots[0].store(kNeutralSnapshot, std::memory_order_relaxed);
        m_portSnapshots[1].store(kNeutralSnapshot, std::memory_order_relaxed);
        return;
    }

    int slot0 = resolveRaylibGamepadSlot(0, cfg.gamepadIndex, -1);
    int slot1 = resolveRaylibGamepadSlot(1, -1, slot0);
    const int slots[2] = {slot0, slot1};

    {
        std::lock_guard<std::mutex> lock(m_configMutex);
        for (int port = 0; port < 2; ++port)
        {
            const int s = slots[port];
            m_status[port].activeSlot = s;
            m_status[port].connected = (s >= 0);
            if (s >= 0)
            {
                const char *gpName = GetGamepadName(s);
                m_status[port].name = gpName ? gpName : "Gamepad";
            }
            else
            {
                m_status[port].name.clear();
            }
        }
    }

    for (int port = 0; port < 2; ++port)
    {
        uint16_t buttons = 0xFFFFu;
        uint8_t lx = kPadStickCenter;
        uint8_t ly = kPadStickCenter;
        uint8_t rx = kPadStickCenter;
        uint8_t ry = kPadStickCenter;

        pollGamepadIntoState(slots[port], cfg, buttons, lx, ly, rx, ry);

        if (port == 0)
        {
            if (!blockKeyboard)
            {
                for (const KeyboardKeyMap &entry : kKeyboardKeyMap)
                {
                    if (IsKeyDown(entry.hostKey))
                    {
                        buttons = static_cast<uint16_t>(buttons & ~entry.ps2Mask);
                    }
                }

                // [kimikiss-recomp] Dedicated I/J/K/L Left Stick mapping (mirrors GLFW path).
                if (lx == kPadStickCenter && ly == kPadStickCenter)
                {
                    float kx = 0.0f;
                    float ky = 0.0f;
                    if (IsKeyDown(KEY_L)) kx += 1.0f;
                    if (IsKeyDown(KEY_J)) kx -= 1.0f;
                    if (IsKeyDown(KEY_K)) ky += 1.0f;
                    if (IsKeyDown(KEY_I)) ky -= 1.0f;
                    if (kx != 0.0f) lx = axisToByte(kx);
                    if (ky != 0.0f) ly = axisToByte(ky);
                }
            }

            if (cfg.mouseEnabled && !blockMouse)
            {
                if (IsMouseButtonDown(MOUSE_BUTTON_LEFT))
                    buttons = static_cast<uint16_t>(buttons & ~PAD_CIRCLE);
                if (IsMouseButtonDown(MOUSE_BUTTON_RIGHT))
                    buttons = static_cast<uint16_t>(buttons & ~PAD_CROSS);
                const float wheel = GetMouseWheelMove();
                if (wheel > 0.1f)
                    buttons = static_cast<uint16_t>(buttons & ~PAD_UP);
                else if (wheel < -0.1f)
                    buttons = static_cast<uint16_t>(buttons & ~PAD_DOWN);
            }
        }

        m_portSnapshots[port].store(packSnapshot(buttons, lx, ly, rx, ry), std::memory_order_relaxed);
    }
}

bool PSPadBackend::readState(int port, int slot, uint8_t *data, size_t size)
{
    if (!data || size < 32 || port < 0 || port >= 2 || slot != 0)
        return false;

    const uint64_t packed = m_portSnapshots[port].load(std::memory_order_relaxed);
    const uint16_t btns = static_cast<uint16_t>(packed & 0xFFFFu);

    std::memset(data, 0, 32);
    data[0] = 0x01;
    data[1] = kPadAnalogMarker;
    data[2] = static_cast<uint8_t>(btns & 0xFFu);
    data[3] = static_cast<uint8_t>((btns >> 8) & 0xFFu);
    data[4] = static_cast<uint8_t>((packed >> 32) & 0xFFu);
    data[5] = static_cast<uint8_t>((packed >> 40) & 0xFFu);
    data[6] = static_cast<uint8_t>((packed >> 16) & 0xFFu);
    data[7] = static_cast<uint8_t>((packed >> 24) & 0xFFu);
    return true;
}
