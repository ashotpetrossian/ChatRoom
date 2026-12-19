#pragma once

#include <imgui.h>

#include <functional>
#include <string>

struct GLFWwindow;

namespace chat::gui {

// Zero-leak RAII wrapper owning GLFW, OpenGL3 context, HiDPI UI + Mono fonts, and Dear ImGui lifecycle.
class GuiWindow {
public:
    GuiWindow(int width, int height, const std::string& title, int cascade_offset_px = 0);
    ~GuiWindow();

    GuiWindow(const GuiWindow&) = delete;
    GuiWindow& operator=(const GuiWindow&) = delete;
    GuiWindow(GuiWindow&&) = delete;
    GuiWindow& operator=(GuiWindow&&) = delete;

    void set_title(const std::string& title);
    [[nodiscard]] ImFont* mono_font() const noexcept { return mono_font_; }
    [[nodiscard]] float ui_scale() const noexcept { return ui_scale_; }

    // Runs 60 FPS VSync loop calling render_frame(dt_seconds) inside a full-viewport dark root canvas.
    void run(const std::function<void(float dt)>& render_frame);

private:
    GLFWwindow* window_ = nullptr;
    ImFont* mono_font_ = nullptr;
    float ui_scale_ = 1.0f;
    float base_font_scale_ = 1.0f;

    void configure_hidpi_and_fonts();
    static void apply_dark_theme(float ui_scale);
};

} // namespace chat::gui
