#ifndef PS2_PAD_H
#define PS2_PAD_H

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>

// [kimikiss-recomp] Configurable host controller & mouse options (authentic PS2 defaults).
struct PSPadConfig
{
    bool swapAB = false;            // false: JP B=Circle/A=Cross; true: Western A=Circle/B=Cross
    bool stickToDpad = false;       // Map Left Stick (with deadzone) to D-Pad buttons for menus
    float stickDeadzone = 0.35f;    // Left stick -> D-Pad deadzone (0.05..0.80)
    float triggerThreshold = 0.35f; // Analog LT/RT press threshold in [0.05..0.95] travel
    bool rumbleEnabled = true;      // Forward scePadSetActDirect to XInput motors on Windows
    float rumbleStrength = 1.0f;    // Rumble scale (0.0..1.0)
    int gamepadIndex = -1;          // -1 = auto-detect first connected gamepad, 0..15 = fixed slot
    bool ignoreUnfocused = true;    // Ignore gamepad/mouse/key input when window is unfocused
    bool mouseEnabled = false;      // Opt-in VN QoL: LMB=Circle, RMB=Cross, Wheel=Up/Down
};

// [kimikiss-recomp] Live host gamepad status snapshot for Settings & Debug UI.
struct PSPadStatus
{
    bool connected = false;
    int activeSlot = -1;
    std::string name;
    uint8_t lastSmallMotor = 0u;
    uint8_t lastLargeMotor = 0u;
};

class PSPadBackend
{
public:
    // [kimikiss-recomp] Packed snapshot: bits 0..15 buttons (active-low),
    // bits 16..23 lx, 24..31 ly, 32..39 rx, 40..47 ry.
    static constexpr uint64_t kNeutralSnapshot = 0x808080800000FFFFull;

    PSPadBackend() = default;
    ~PSPadBackend();

    // Must be called from the main/window thread so EE pad reads stay thread-safe.
    // Pass a GLFWwindow* when using the direct Vulkan swapchain presenter; pass
    // nullptr to poll raylib's window backend (CPU/Vita/Android fallback).
    void pollHostInput(void *glfwWindow = nullptr,
                       bool blockMouse = false,
                       bool blockKeyboard = false);
    void shutdown();
    bool readState(int port, int slot, uint8_t *data, size_t size);

    // [kimikiss-recomp] Configuration, XInput rumble, mouse wheel & status helpers.
    void setConfig(const PSPadConfig &config);
    PSPadConfig config() const;
    void setActuators(int port, uint8_t smallMotor, uint8_t largeMotor);
    void triggerTestRumble(uint32_t durationMs = 250u);
    void addMouseScrollDelta(double yOffset);
    PSPadStatus status(int port = 0) const;

private:
    void applyRumbleOutputLocked(int port, uint8_t smallMotor, uint8_t largeMotor, bool forceStop);

    std::atomic<uint64_t> m_portSnapshots[2] = {kNeutralSnapshot, kNeutralSnapshot};

    mutable std::mutex m_configMutex;
    PSPadConfig m_config{};
    PSPadStatus m_status[2]{};
    uint8_t m_guestSmallMotor[2] = {0u, 0u};
    uint8_t m_guestLargeMotor[2] = {0u, 0u};
    uint8_t m_appliedSmallMotor[2] = {0u, 0u};
    uint8_t m_appliedLargeMotor[2] = {0u, 0u};
    bool m_testRumbleActive = false;
    std::chrono::steady_clock::time_point m_testRumbleUntil{};
    bool m_windowFocused = true;

    std::atomic<int> m_wheelPulseUpFrames{0};
    std::atomic<int> m_wheelPulseDownFrames{0};
};

#endif
