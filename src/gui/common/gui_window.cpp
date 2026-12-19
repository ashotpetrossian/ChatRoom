#include "gui_window.hpp"

#include <GLFW/glfw3.h>
#include <imgui.h>
#include <imgui_impl_glfw.h>
#include <imgui_impl_opengl3.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <stdexcept>

namespace chat::gui {

namespace {

std::string find_first_existing_font(const auto& candidates) {
    std::error_code ec;
    for (const char* path : candidates) {
        if (path != nullptr && path[0] != '\0' && std::filesystem::exists(path, ec) && !ec) {
            return path;
        }
    }
    return {};
}

std::string find_ui_font() {
    static constexpr std::array<const char*, 8> kCandidates = {
#if defined(_WIN32)
        "C:/Windows/Fonts/segoeui.ttf",
        "C:/Windows/Fonts/arial.ttf",
        "C:/Windows/Fonts/tahoma.ttf",
        "C:/Windows/Fonts/consola.ttf",
#elif defined(__APPLE__)
        "/System/Library/Fonts/SFNS.ttf",
        "/System/Library/Fonts/Supplemental/Arial.ttf",
        "/Library/Fonts/Arial.ttf",
#else
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
        "/usr/share/fonts/TTF/DejaVuSans.ttf",
        "/usr/share/fonts/truetype/ubuntu/Ubuntu-R.ttf",
#endif
        ""
    };
    return find_first_existing_font(kCandidates);
}

std::string find_mono_font() {
    static constexpr std::array<const char*, 8> kCandidates = {
#if defined(_WIN32)
        "C:/Windows/Fonts/consola.ttf",
        "C:/Windows/Fonts/CascadiaMono.ttf",
        "C:/Windows/Fonts/lucon.ttf",
#elif defined(__APPLE__)
        "/System/Library/Fonts/Menlo.ttc",
        "/System/Library/Fonts/SFNSMono.ttf",
#else
        "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf",
        "/usr/share/fonts/truetype/liberation/LiberationMono-Regular.ttf",
        "/usr/share/fonts/TTF/DejaVuSansMono.ttf",
#endif
        ""
    };
    return find_first_existing_font(kCandidates);
}

} // namespace

GuiWindow::GuiWindow(int width, int height, const std::string& title, int cascade_offset_px) {
    if (!glfwInit()) {
        throw std::runtime_error("Failed to initialize GLFW");
    }

    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 3);
    glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
    glfwWindowHint(GLFW_SCALE_TO_MONITOR, GLFW_TRUE);
#ifdef __APPLE__
    glfwWindowHint(GLFW_OPENGL_FORWARD_COMPAT, GL_TRUE);
#endif

    window_ = glfwCreateWindow(width, height, title.c_str(), nullptr, nullptr);
    if (!window_) {
        glfwTerminate();
        throw std::runtime_error("Failed to create GLFW OpenGL 3.3 window");
    }

    if (GLFWmonitor* mon = glfwGetPrimaryMonitor()) {
        int wx = 0, wy = 0, ww = 0, wh = 0;
        glfwGetMonitorWorkarea(mon, &wx, &wy, &ww, &wh);
        int cur_w = 0, cur_h = 0;
        glfwGetWindowSize(window_, &cur_w, &cur_h);
        if (ww > 240 && wh > 240) {
            const int target_w = std::min(cur_w, std::max(720, ww - 48));
            const int target_h = std::min(cur_h, std::max(500, wh - 72));
            if (target_w != cur_w || target_h != cur_h) {
                glfwSetWindowSize(window_, target_w, target_h);
                cur_w = target_w;
                cur_h = target_h;
            }
            const int base_x = wx + std::max(0, (ww - cur_w) / 2);
            const int base_y = wy + std::max(24, (wh - cur_h) / 2);
            const int shift = std::max(0, cascade_offset_px) % 240;
            const int pos_x = std::clamp(base_x + shift, wx + 12, std::max(wx + 12, wx + ww - cur_w - 12));
            const int pos_y = std::clamp(base_y + shift, wy + 28, std::max(wy + 28, wy + wh - cur_h - 12));
            glfwSetWindowPos(window_, pos_x, pos_y);
        }
    }

    glfwMakeContextCurrent(window_);
    glfwSwapInterval(1);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;

    configure_hidpi_and_fonts();

    if (!ImGui_ImplGlfw_InitForOpenGL(window_, true)) {
        ImGui::DestroyContext();
        glfwDestroyWindow(window_);
        window_ = nullptr;
        glfwTerminate();
        throw std::runtime_error("Failed to initialize Dear ImGui GLFW backend");
    }

    if (!ImGui_ImplOpenGL3_Init("#version 330")) {
        ImGui_ImplGlfw_Shutdown();
        ImGui::DestroyContext();
        glfwDestroyWindow(window_);
        window_ = nullptr;
        glfwTerminate();
        throw std::runtime_error("Failed to initialize Dear ImGui OpenGL3 backend");
    }
}

GuiWindow::~GuiWindow() {
    if (window_) {
        ImGui_ImplOpenGL3_Shutdown();
        ImGui_ImplGlfw_Shutdown();
        ImGui::DestroyContext();
        glfwDestroyWindow(window_);
        window_ = nullptr;
    }
    glfwTerminate();
}

void GuiWindow::set_title(const std::string& title) {
    if (window_) {
        glfwSetWindowTitle(window_, title.c_str());
    }
}

void GuiWindow::configure_hidpi_and_fonts() {
    int win_w = 0, win_h = 0, fb_w = 0, fb_h = 0;
    glfwGetWindowSize(window_, &win_w, &win_h);
    glfwGetFramebufferSize(window_, &fb_w, &fb_h);
    const float fb_scale = (win_w > 0) ? (static_cast<float>(fb_w) / static_cast<float>(win_w)) : 1.0f;

    float content_x = 1.0f, content_y = 1.0f;
    glfwGetWindowContentScale(window_, &content_x, &content_y);
    const float dpi_scale = std::clamp(std::max(content_x, content_y), 1.0f, 3.0f);

    ui_scale_ = (fb_scale > 1.01f) ? 1.0f : dpi_scale;
    const float font_raster_scale = std::max(ui_scale_, fb_scale);

    apply_dark_theme(ui_scale_);

    ImGuiIO& io = ImGui::GetIO();
    constexpr float kBaseLogicalFontPx = 19.0f;
    const float raster_px = std::round(kBaseLogicalFontPx * font_raster_scale);
    const float mono_raster_px = std::round(17.0f * font_raster_scale);

    // Include Unicode symbols used in UI (● status dot, — em-dash, – en-dash, • bullet, → arrow)
    static ImVector<ImWchar> glyph_ranges;
    if (glyph_ranges.empty()) {
        ImFontGlyphRangesBuilder builder;
        builder.AddRanges(io.Fonts->GetGlyphRangesDefault());
        builder.AddChar(0x2013); // –
        builder.AddChar(0x2014); // —
        builder.AddChar(0x2022); // •
        builder.AddChar(0x2192); // →
        builder.AddChar(0x25CF); // ●
        builder.BuildRanges(&glyph_ranges);
    }

    const std::string ui_path = find_ui_font();
    ImFont* loaded = nullptr;
    if (!ui_path.empty()) {
        ImFontConfig cfg;
        cfg.OversampleH = 2;
        cfg.OversampleV = 2;
        cfg.PixelSnapH = true;
        loaded = io.Fonts->AddFontFromFileTTF(ui_path.c_str(), raster_px, &cfg, glyph_ranges.Data);
    }

    if (loaded != nullptr) {
        io.FontDefault = loaded;
        base_font_scale_ = (fb_scale > 1.01f) ? (1.0f / fb_scale) : 1.0f;
    } else {
        ImFontConfig cfg;
        cfg.SizePixels = std::max(13.0f, std::round(13.0f * std::max(1.0f, font_raster_scale)));
        io.Fonts->AddFontDefault(&cfg);
        base_font_scale_ = (kBaseLogicalFontPx / 13.0f) * ((fb_scale > 1.01f) ? (1.0f / fb_scale) : 1.0f);
    }

    const std::string mono_path = find_mono_font();
    if (!mono_path.empty()) {
        ImFontConfig mcfg;
        mcfg.OversampleH = 2;
        mcfg.OversampleV = 2;
        mcfg.PixelSnapH = true;
        mono_font_ = io.Fonts->AddFontFromFileTTF(mono_path.c_str(), mono_raster_px, &mcfg, glyph_ranges.Data);
    }
    if (mono_font_ == nullptr) {
        mono_font_ = io.FontDefault;
    }

    io.FontGlobalScale = base_font_scale_;
}

void GuiWindow::run(const std::function<void(float dt)>& render_frame) {
    using Clock = std::chrono::steady_clock;
    auto last = Clock::now();

    while (!glfwWindowShouldClose(window_)) {
        glfwPollEvents();
        if (glfwGetWindowAttrib(window_, GLFW_ICONIFIED) != 0) {
            glfwWaitEventsTimeout(0.1);
            last = Clock::now();
            continue;
        }

        const auto now = Clock::now();
        const float dt = std::clamp(std::chrono::duration<float>(now - last).count(), 0.001f, 0.05f);
        last = now;

        ImGui_ImplOpenGL3_NewFrame();
        ImGui_ImplGlfw_NewFrame();
        ImGui::NewFrame();

        ImGuiIO& io = ImGui::GetIO();
        if (io.KeyCtrl) {
            if (ImGui::IsKeyPressed(ImGuiKey_Equal) || ImGui::IsKeyPressed(ImGuiKey_KeypadAdd)) {
                io.FontGlobalScale = std::min(base_font_scale_ * 2.0f, io.FontGlobalScale * 1.1f);
            } else if (ImGui::IsKeyPressed(ImGuiKey_Minus) || ImGui::IsKeyPressed(ImGuiKey_KeypadSubtract)) {
                io.FontGlobalScale = std::max(base_font_scale_ * 0.65f, io.FontGlobalScale * 0.9f);
            } else if (ImGui::IsKeyPressed(ImGuiKey_0) || ImGui::IsKeyPressed(ImGuiKey_Keypad0)) {
                io.FontGlobalScale = base_font_scale_;
            }
        }

        ImGui::SetNextWindowPos(ImVec2(0, 0));
        ImGui::SetNextWindowSize(io.DisplaySize);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
        ImGui::Begin("##RootCanvas", nullptr,
                     ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                     ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse |
                     ImGuiWindowFlags_NoBringToFrontOnFocus);

        render_frame(dt);

        ImGui::End();
        ImGui::PopStyleVar();

        ImGui::Render();
        int display_w = 0, display_h = 0;
        glfwGetFramebufferSize(window_, &display_w, &display_h);
        glViewport(0, 0, display_w, display_h);
        glClearColor(0.06f, 0.07f, 0.10f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
        glfwSwapBuffers(window_);
    }
}

void GuiWindow::apply_dark_theme(float ui_scale) {
    ImGui::StyleColorsDark();
    ImGuiStyle& st = ImGui::GetStyle();
    st.WindowRounding = 8.0f;
    st.ChildRounding = 8.0f;
    st.FrameRounding = 6.0f;
    st.PopupRounding = 8.0f;
    st.GrabRounding = 6.0f;
    st.ScrollbarRounding = 6.0f;
    st.TabRounding = 6.0f;
    st.WindowPadding = ImVec2(14.0f, 12.0f);
    st.FramePadding = ImVec2(10.0f, 6.0f);
    st.ItemSpacing = ImVec2(8.0f, 8.0f);
    st.CellPadding = ImVec2(8.0f, 5.0f);

    if (ui_scale > 1.01f) {
        st.ScaleAllSizes(ui_scale);
    }

    auto& c = st.Colors;
    c[ImGuiCol_WindowBg]          = ImVec4(0.06f, 0.07f, 0.10f, 1.0f);
    c[ImGuiCol_ChildBg]           = ImVec4(0.10f, 0.12f, 0.16f, 1.0f);
    c[ImGuiCol_PopupBg]           = ImVec4(0.09f, 0.11f, 0.15f, 1.0f);
    c[ImGuiCol_Border]            = ImVec4(0.20f, 0.25f, 0.34f, 0.80f);
    c[ImGuiCol_FrameBg]           = ImVec4(0.14f, 0.17f, 0.23f, 1.0f);
    c[ImGuiCol_FrameBgHovered]    = ImVec4(0.19f, 0.23f, 0.31f, 1.0f);
    c[ImGuiCol_FrameBgActive]     = ImVec4(0.23f, 0.28f, 0.38f, 1.0f);
    c[ImGuiCol_Button]            = ImVec4(0.17f, 0.34f, 0.58f, 1.0f);
    c[ImGuiCol_ButtonHovered]     = ImVec4(0.23f, 0.44f, 0.74f, 1.0f);
    c[ImGuiCol_ButtonActive]      = ImVec4(0.14f, 0.28f, 0.50f, 1.0f);
    c[ImGuiCol_Header]            = ImVec4(0.17f, 0.27f, 0.42f, 0.85f);
    c[ImGuiCol_HeaderHovered]     = ImVec4(0.22f, 0.36f, 0.56f, 0.95f);
    c[ImGuiCol_HeaderActive]      = ImVec4(0.25f, 0.42f, 0.66f, 1.0f);
    c[ImGuiCol_TableHeaderBg]     = ImVec4(0.13f, 0.16f, 0.22f, 1.0f);
    c[ImGuiCol_TableRowBg]        = ImVec4(0.09f, 0.11f, 0.15f, 1.0f);
    c[ImGuiCol_TableRowBgAlt]     = ImVec4(0.11f, 0.14f, 0.19f, 1.0f);
    c[ImGuiCol_Tab]               = ImVec4(0.12f, 0.15f, 0.21f, 1.0f);
    c[ImGuiCol_TabHovered]        = ImVec4(0.22f, 0.40f, 0.66f, 1.0f);
    c[ImGuiCol_TabSelected]       = ImVec4(0.18f, 0.36f, 0.62f, 1.0f);
    c[ImGuiCol_PlotLines]         = ImVec4(0.22f, 0.84f, 0.62f, 1.0f);
    c[ImGuiCol_PlotHistogram]     = ImVec4(0.26f, 0.64f, 0.98f, 1.0f);
}

} // namespace chat::gui
