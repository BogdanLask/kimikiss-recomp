#ifndef PS2_DEBUG_PANEL_H
#define PS2_DEBUG_PANEL_H

class PS2Runtime;

class PS2DebugPanel
{
public:
    void initialize(PS2Runtime &runtime);
    void shutdown();
    void draw(PS2Runtime &runtime);

    bool isVisible() const { return m_visible; }
    void setVisible(bool visible) { m_visible = visible; }
    void toggleVisible() { m_visible = !m_visible; }
    bool isSettingsVisible() const { return m_settingsVisible; }
    void setSettingsVisible(bool visible) { m_settingsVisible = visible; }
    void toggleSettingsVisible() { m_settingsVisible = !m_settingsVisible; }

private:
    bool m_initialized = false;
    bool m_useVulkanBackend = false; // [kimikiss-recomp]
    bool m_hasVulkanDrawData = false;
    bool m_prevF1Down = false;
    bool m_prevSettingsKeyDown = false; // [kimikiss-recomp] F2 / Alt+O toggle
    bool m_visible = false; // [kimikiss-recomp] Hidden until F1 (or PS2X_DEBUG_UI_OPEN=1)
    bool m_settingsVisible = false; // [kimikiss-recomp] Hidden until F2/Alt+O (or PS2X_SETTINGS_UI_OPEN=1)
    bool m_showRegisters = true;
    unsigned int m_memoryAddress = 0x00100000u;
    unsigned int m_memoryBytes = 0x100u;
};

#endif // PS2_DEBUG_PANEL_H
