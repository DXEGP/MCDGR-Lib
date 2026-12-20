#include <imgui.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>

#include "mcdr_abi.h"

import mcdr.abi.common;

namespace {

constexpr uint32_t maxPanelWidth = 4096;
constexpr uint32_t maxPanelHeight = 2048;
constexpr size_t maxTextBytes = 4096;

using RgbaPixel = std::array<uint8_t, 4>;
constexpr RgbaPixel panelBackground{19, 22, 29, 255};

struct PanelPixels {
    std::span<uint8_t> bytes;
    int width;
    int height;
};

struct FontAtlas {
    const unsigned char* alpha;
    int width;
    int height;

    float sample(float u, float v) const {
        const float x = std::clamp(u * static_cast<float>(width) - 0.5f, 0.0f, static_cast<float>(width - 1));
        const float y = std::clamp(v * static_cast<float>(height) - 0.5f, 0.0f,
                                   static_cast<float>(height - 1));
        const int left = static_cast<int>(x);
        const int top = static_cast<int>(y);
        const int right = std::min(left + 1, width - 1);
        const int bottom = std::min(top + 1, height - 1);
        const float horizontal = x - static_cast<float>(left);
        const float vertical = y - static_cast<float>(top);
        const auto value = [&](int column, int row) {
            return static_cast<float>(alpha[row * width + column]) / 255.0f;
        };
        return std::lerp(std::lerp(value(left, top), value(right, top), horizontal),
                         std::lerp(value(left, bottom), value(right, bottom), horizontal), vertical);
    }
};

struct TriangleEdge {
    ImVec2 from;
    ImVec2 direction;

    TriangleEdge(ImVec2 start, ImVec2 end)
        : from(start), direction(end.x - start.x, end.y - start.y) {
    }

    float weight(ImVec2 point) const {
        return direction.x * (point.y - from.y) - direction.y * (point.x - from.x);
    }

    bool covers(float value) const {
        return value > 0.0f || (value == 0.0f &&
                                (direction.y < 0.0f || (direction.y == 0.0f && direction.x > 0.0f)));
    }
};

void rasterize(PanelPixels panel, const FontAtlas& atlas, const ImVec4& clip,
               const ImDrawVert& first, const ImDrawVert& second, const ImDrawVert& third) {
    const float area = TriangleEdge(first.pos, second.pos).weight(third.pos);
    if (area == 0.0f) return;
    const ImDrawVert& left = area > 0.0f ? second : third;
    const ImDrawVert& right = area > 0.0f ? third : second;
    const TriangleEdge firstEdge(left.pos, right.pos);
    const TriangleEdge leftEdge(right.pos, first.pos);
    const TriangleEdge rightEdge(first.pos, left.pos);
    const float inverseArea = 1.0f / std::abs(area);
    const int minColumn = std::max(0, static_cast<int>(std::ceil(
                                       std::max(clip.x, std::min({first.pos.x, left.pos.x, right.pos.x})) -
                                       0.5f)));
    const int minRow = std::max(0, static_cast<int>(std::ceil(
                                    std::max(clip.y, std::min({first.pos.y, left.pos.y,
                                                               right.pos.y})) - 0.5f)));
    const int maxColumn = std::min(panel.width, static_cast<int>(std::ceil(
                                       std::min(clip.z, std::max({first.pos.x, left.pos.x, right.pos.x})) -
                                       0.5f)));
    const int maxRow = std::min(panel.height, static_cast<int>(std::ceil(
                                    std::min(clip.w, std::max({first.pos.y, left.pos.y,
                                                               right.pos.y})) - 0.5f)));
    constexpr std::array shifts{IM_COL32_R_SHIFT, IM_COL32_G_SHIFT, IM_COL32_B_SHIFT, IM_COL32_A_SHIFT};
    const auto unpack = [](ImU32 color) {
        std::array<float, 4> components{};
        for (size_t component = 0; component < components.size(); ++component) {
            components[component] = static_cast<float>((color >> shifts[component]) & 0xffU);
        }
        return components;
    };
    const auto firstColor = unpack(first.col);
    const auto leftColor = unpack(left.col);
    const auto rightColor = unpack(right.col);
    for (int row = minRow; row < maxRow; ++row) {
        for (int column = minColumn; column < maxColumn; ++column) {
            const ImVec2 center(static_cast<float>(column) + 0.5f, static_cast<float>(row) + 0.5f);
            const float firstWeight = firstEdge.weight(center);
            const float leftWeight = leftEdge.weight(center);
            const float rightWeight = rightEdge.weight(center);
            if (!firstEdge.covers(firstWeight) || !leftEdge.covers(leftWeight) || !rightEdge.covers(
                    rightWeight))
                continue;
            const auto interpolate = [&](float firstValue, float leftValue, float rightValue) {
                return (firstValue * firstWeight + leftValue * leftWeight + rightValue * rightWeight) *
                       inverseArea;
            };
            const float textureAlpha = atlas.sample(interpolate(first.uv.x, left.uv.x, right.uv.x),
                                                    interpolate(first.uv.y, left.uv.y, right.uv.y));
            if (textureAlpha == 0.0f) continue;
            const float opacity = std::clamp(
                textureAlpha * interpolate(firstColor[3], leftColor[3], rightColor[3]) /
                255.0f, 0.0f, 1.0f);
            const size_t offset = (static_cast<size_t>(row) * static_cast<size_t>(panel.width) +
                                   static_cast<size_t>(column)) * panelBackground.size();
            for (size_t component = 0; component < 3; ++component) {
                const float color = interpolate(firstColor[component], leftColor[component],
                                                rightColor[component]);
                auto& target = panel.bytes[offset + component];
                target = static_cast<uint8_t>(std::clamp(
                                                  std::lerp(static_cast<float>(target), color, opacity), 0.0f,
                                                  255.0f) + 0.5f);
            }
        }
    }
}

int32_t panelError(const char* text) {
    mcdr::abi::setLastError("mcdr_debugPanelRenderV1", text);
    return -1;
}

}

int32_t MCDR_CALL mcdr_debugPanelRenderV1(const char* utf8, void* rgba, uint32_t width, uint32_t height) {
    if (!utf8 || !rgba || width == 0 || width > maxPanelWidth || height == 0 || height > maxPanelHeight) {
        return panelError("Invalid diagnostics panel buffer or size");
    }
    const size_t textLength = strnlen_s(utf8, maxTextBytes + 1);
    if (textLength > maxTextBytes) return panelError("Diagnostics panel text is too long");
    static std::mutex imguiMutex;
    std::lock_guard lock(imguiMutex);
    static const auto context = [] {
        IMGUI_CHECKVERSION();
        auto created = std::unique_ptr<ImGuiContext, decltype(&ImGui::DestroyContext)>(
            ImGui::CreateContext(), ImGui::DestroyContext);
        if (created) {
            auto& io = ImGui::GetIO();
            io.IniFilename = nullptr;
            io.LogFilename = nullptr;
            ImFontConfig font;
            font.SizePixels = 16.0f;
            font.OversampleH = 3;
            font.OversampleV = 2;
            font.PixelSnapH = false;
            io.Fonts->AddFontDefault(&font);
            io.Fonts->SetTexID(io.Fonts);
            ImGui::StyleColorsDark();
            auto& style = ImGui::GetStyle();
            style.WindowPadding = ImVec2(16.0f, 12.0f);
            style.WindowBorderSize = 0.0f;
        }
        return created;
    }();
    if (!context) return panelError("Diagnostics ImGui context creation failed");
    ImGui::SetCurrentContext(context.get());
    auto& io = ImGui::GetIO();
    static int atlasScaleWidth = 0;
    const int desiredFontWidth = std::clamp(static_cast<int>(width), 600, 3600);
    if (atlasScaleWidth != desiredFontWidth) {
        io.Fonts->Clear();
        ImFontConfig font;
        font.SizePixels = 16.0f * static_cast<float>(desiredFontWidth) / 600.0f;
        font.OversampleH = 3;
        font.OversampleV = 2;
        font.PixelSnapH = false;
        io.Fonts->AddFontDefault(&font);
        if (!io.Fonts->Build()) return panelError("Diagnostics font atlas creation failed");
        io.Fonts->SetTexID(io.Fonts);
        atlasScaleWidth = desiredFontWidth;
    }
    io.DisplaySize = ImVec2(static_cast<float>(width), static_cast<float>(height));
    io.DeltaTime = 0.25f;
    unsigned char* fontAlpha = nullptr;
    int fontWidth = 0;
    int fontHeight = 0;
    io.Fonts->GetTexDataAsAlpha8(&fontAlpha, &fontWidth, &fontHeight);
    if (!fontAlpha || fontWidth <= 0 || fontHeight <= 0) return panelError(
        "Diagnostics font atlas creation failed");

    ImGui::NewFrame();
    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
    ImGui::SetNextWindowSize(io.DisplaySize);
    constexpr auto flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoInputs
                           |
                           ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings |
                           ImGuiWindowFlags_NoBackground;
    if (ImGui::Begin("##diagnostics", nullptr, flags)) {
        ImGui::TextColored(ImVec4(0.46f, 0.78f, 1.0f, 1.0f), "DXRMC Diagnostics");
        ImGui::Separator();
        ImGui::PushTextWrapPos(0.0f);
        if (textLength == 0) ImGui::TextDisabled("Waiting for frame data");
        else ImGui::TextUnformatted(utf8, utf8 + textLength);
        ImGui::PopTextWrapPos();
    }
    ImGui::End();
    ImGui::Render();

    const size_t panelBytes = static_cast<size_t>(width) * height * panelBackground.size();
    const PanelPixels panel{std::span(static_cast<uint8_t*>(rgba), panelBytes), static_cast<int>(width),
                            static_cast<int>(height)};
    for (size_t offset = 0; offset < panelBytes; offset += panelBackground.size()) {
        std::ranges::copy(panelBackground, panel.bytes.data() + offset);
    }
    const FontAtlas atlas{fontAlpha, fontWidth, fontHeight};
    const ImDrawData& draw = *ImGui::GetDrawData();
    for (int listIndex = 0; listIndex < draw.CmdListsCount; ++listIndex) {
        const ImDrawList& list = *draw.CmdLists[listIndex];
        for (const ImDrawCmd& command : list.CmdBuffer) {
            const ImDrawIdx* indices = list.IdxBuffer.Data + command.IdxOffset;
            const ImDrawVert* vertices = list.VtxBuffer.Data + command.VtxOffset;
            for (unsigned index = 0; index + 2 < command.ElemCount; index += 3) {
                rasterize(panel, atlas, command.ClipRect, vertices[indices[index]],
                          vertices[indices[index + 1]],
                          vertices[indices[index + 2]]);
            }
        }
    }
    return 1;
}