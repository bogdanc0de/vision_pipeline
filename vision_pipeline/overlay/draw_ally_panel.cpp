#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <commdlg.h>

#include "imgui/imgui.h"
#include "cv_vision_pipeline.h"
#include "capture.h"
#include "virtual_camera.h"
#include "nodes/node_graph.h"
#include "overlay/config_dirty.h"
#include "overlay/draw_settings.h"
#include "overlay/node_editor.h"
#include "overlay/node_preview.h"
#include "path_utf8.h"
#include "overlay/overlay.h"
#include "runtime/input_state.h"
#include "runtime/thread_loops.h"

#include <algorithm>
#include <cfloat>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <initializer_list>
#include <string>
#include <vector>

namespace
{
struct ModelChoice
{
    std::string label;
    std::string value;
};

std::vector<ModelChoice> findModels()
{
    std::vector<ModelChoice> models;
    std::error_code error;
    for (std::filesystem::directory_iterator it("models", error), end;
         !error && it != end; it.increment(error))
    {
        if (!it->is_regular_file(error) || it->path().extension() != ".onnx")
            continue;
        const auto name = vision_pipeline::utf8String(it->path().filename());
        models.push_back({name, name});
    }
    std::sort(models.begin(), models.end(),
        [](const ModelChoice& lhs, const ModelChoice& rhs) { return lhs.label < rhs.label; });
    return models;
}

bool selectOnnxModel(std::string& path)
{
    wchar_t fileName[32768]{};
    OPENFILENAMEW dialog{};
    dialog.lStructSize = sizeof(dialog);
    dialog.lpstrFile = fileName;
    dialog.nMaxFile = static_cast<DWORD>(sizeof(fileName) / sizeof(fileName[0]));
    dialog.lpstrFilter = L"ONNX Models (*.onnx)\0*.onnx\0\0";
    dialog.nFilterIndex = 1;
    dialog.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&dialog))
        return false;
    path = vision_pipeline::utf8String(std::filesystem::path(fileName));
    return !path.empty();
}

void cardHeading(const char* title, const char* subtitle)
{
    ImGui::TextUnformatted(title);
    ImGui::TextDisabled("%s", subtitle);
    ImGui::Separator();
    ImGui::Spacing();
}

bool combo(const char* label, int* value, const char* const* items, int count)
{
    ImGui::TextUnformatted(label);
    ImGui::SetNextItemWidth(-FLT_MIN);
    return ImGui::Combo((std::string("##") + label).c_str(), value, items, count);
}

template<typename T, typename Widget>
bool setting(T& value, Widget&& widget)
{
    return widget(&value);
}

bool searchMatches(const std::string& query, std::initializer_list<const char*> terms)
{
    if (query.empty())
        return true;
    for (const char* term : terms)
    {
        std::string normalized(term);
        std::transform(normalized.begin(), normalized.end(), normalized.begin(),
            [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
        if (normalized.find(query) != std::string::npos)
            return true;
    }
    return false;
}

NodeGraph::Preview currentVisionPreview(int& previewNode)
{
    const auto workspace = NodeGraph::service().workspaceMetadata();
    if (workspace.graphs.size() <= 3)
        return {};

    std::vector<int> requested;
    for (const auto& node : workspace.graphs[3].nodes)
        if (node.kind == NodeGraph::NodeKind::ImagePreview && !node.disabled && !node.bypassed)
            requested.push_back(NodeGraph::previewKey(3, node.id));
    NodeGraph::service().setPreviewNodes(requested);

    const auto telemetry = NodeGraph::service().telemetry();
    for (const auto& node : telemetry.graphs[3])
    {
        if (node.value.preview)
        {
            previewNode = NodeGraph::previewKey(3, node.nodeId);
            return node.value.preview;
        }
    }
    return {};
}

void readObjectDefaults(int& bodyClass, int& headClass, int& ObjectMode)
{
    const auto workspace = NodeGraph::service().workspaceMetadata();
    for (const auto& graph : workspace.graphs)
    {
        if (!graph.active || !graph.enabled)
            continue;
        for (const auto& node : graph.nodes)
        {
            if (node.kind != NodeGraph::NodeKind::Object &&
                node.kind != NodeGraph::NodeKind::ObjectTracker &&
                node.kind != NodeGraph::NodeKind::ObjectNearest &&
                node.kind != NodeGraph::NodeKind::ObjectAnchor &&
                node.kind != NodeGraph::NodeKind::trackingPoint)
                continue;
            const auto body = node.parameters.find("class_player");
            const auto head = node.parameters.find("class_head");
            const auto bodyOnly = node.parameters.find("disable_PrimaryTarget");
            if (body != node.parameters.end())
                bodyClass = static_cast<int>(body->second);
            if (head != node.parameters.end())
                headClass = static_cast<int>(head->second);
            if (bodyOnly != node.parameters.end() && bodyOnly->second != 0)
                ObjectMode = 1;
            else if (body != node.parameters.end() && head != node.parameters.end() &&
                static_cast<int>(body->second) == static_cast<int>(head->second))
                ObjectMode = 2;
            else
                ObjectMode = 0;
            return;
        }
    }
}
}

void draw_ally_panel()
{
    const bool russian = config.language == "Русский";
    const auto tr = [russian](const char* english, const char* russianText)
    {
        return russian ? russianText : english;
    };
    static std::vector<ModelChoice> models = findModels();
    static std::vector<std::string> cameras;
    static int bodyClass = 0;
    static int headClass = 1;
    static int ObjectMode = 0;
    static int previewNode = 0;
    static bool previewEnabled = false;
    static bool ObjectDefaultsRead = false;
    static std::string editError;
    static char settingsSearch[128]{};

    if (!ObjectDefaultsRead)
    {
        ObjectMode = config.disable_PrimaryTarget ? 1 : 0;
        readObjectDefaults(bodyClass, headClass, ObjectMode);
        ObjectDefaultsRead = true;
    }

    bool configChanged = false;
    bool graphChanged = false;
    bool captureChanged = false;
    bool inputChanged = false;
    bool profileChanged = false;
    static int displayedProfile = 0;
    const int selectedProfile = activeConfigProfile.load();
    if (displayedProfile != 0 && displayedProfile != selectedProfile)
    {
        bodyClass = config.class_player;
        headClass = config.class_head;
        ObjectMode = config.disable_PrimaryTarget ? 1 : 0;
        configChanged = graphChanged = profileChanged = true;
    }
    displayedProfile = selectedProfile;

    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(12.0f, 9.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(12.0f, 12.0f));

    for (int i = 1; i <= 3; ++i)
    {
        if (i > 1)
            ImGui::SameLine();
        const bool active = activeConfigProfile.load() == i;
        if (active)
            ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
        if (ImGui::Button(("Profile " + std::to_string(i)).c_str()))
        {
            if (!active)
            {
                bool loaded = false;
                const Config previous = config;
                loaded = config.loadProfile(i);
                if (loaded && !config.sameInputDeviceSettings(previous))
                    inputChanged = true;
                if (loaded && (config.capture_method != previous.capture_method ||
                    config.capture_Object != previous.capture_Object ||
                    config.capture_window_title != previous.capture_window_title ||
                    config.capture_fps != previous.capture_fps ||
                    config.detection_resolution != previous.detection_resolution))
                    captureChanged = true;
                if (loaded && config.ai_model != previous.ai_model)
                    detector_model_changed = true;
                if (loaded)
                {
                    activeConfigProfile = i;
                    displayedProfile = i;
                    bodyClass = config.class_player;
                    headClass = config.class_head;
                    ObjectMode = config.disable_PrimaryTarget ? 1 : 0;
                    configChanged = graphChanged = profileChanged = true;
                }
            }
        }
        if (active)
            ImGui::PopStyleColor();
    }
    ImGui::SameLine();
    if (ImGui::Button(tr("Save Profile", "Сохранить профиль")))
    {
        const int profile = activeConfigProfile.load();
        config.saveProfile(profile);
        NodeEditor_Flush();
    }
    ImGui::Spacing();
    const bool focusSearch = ImGui::GetIO().KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_K, false);
    if (focusSearch)
        ImGui::SetKeyboardFocusHere();
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::InputTextWithHint("##settingsSearch",
        tr("Search settings (Ctrl+K)...", "Поиск настроек (Ctrl+K)..."),
        settingsSearch, sizeof(settingsSearch));
    std::string searchQuery(settingsSearch);
    std::transform(searchQuery.begin(), searchQuery.end(), searchQuery.begin(),
        [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    const char* stateText[] = {
        tr("Idle", "Ожидание"), tr("Target in FOV", "Цель в зоне"), tr("Locked / Deadzone", "Заблокировано")
    };
    const ImVec4 stateColor[] = {
        ImVec4(0.45f, 0.45f, 0.48f, 1.0f),
        ImVec4(0.20f, 0.72f, 0.36f, 1.0f),
        ImVec4(0.90f, 0.62f, 0.18f, 1.0f)
    };
    const int telemetryState = std::clamp(g_trackingTelemetryState.load(), 0, 2);
    const int liveCaptureFps = captureFps.load();
    ImGui::Text("Capture %d FPS  |  Inference %.0f FPS  |  Input %s  |  E2E %.1f ms",
        liveCaptureFps,
        g_inferenceFps.load(), config.input_method.c_str(), g_endToEndLatencyMs.load());
    if (liveCaptureFps <= 0)
    {
        ImGui::SameLine();
        ImGui::TextColored(ImVec4(1.0f, 0.3f, 0.25f, 1.0f), "STALLED");
    }
    ImGui::SameLine();
    ImGui::TextColored(stateColor[telemetryState], "%s",
        stateText[telemetryState]);
    if (ImGui::Button(tr("Save Config", "Сохранить конфигурацию"), ImVec2(190.0f, 44.0f)))
    {
        OverlayConfig_SaveNow();
        NodeEditor_Flush();
    }
    if (ImGui::Button(tr("Refresh model list", "Обновить список моделей"), ImVec2(220.0f, 44.0f)))
        models = findModels();
    const float totalWidth = ImGui::GetContentRegionAvail().x;

    double inferenceMs = 0.0;
#ifdef USE_CUDA
    inferenceMs = trt_detector.lastInferenceTime.count();
#else
    if (dml_detector)
        inferenceMs = dml_detector->lastInferenceTimeDML.count();
#endif
    double preprocessMs = 0.0;
    double postprocessMs = 0.0;
#ifdef USE_CUDA
    preprocessMs = trt_detector.lastPreprocessTime.count();
    postprocessMs = trt_detector.lastPostprocessTime.count();
#else
    if (dml_detector)
    {
        preprocessMs = dml_detector->lastPreprocessTimeDML.count();
        postprocessMs = dml_detector->lastPostprocessTimeDML.count();
    }
#endif

    ImGui::Spacing();
    const float columnWidth = std::max(1.0f, totalWidth);
    if (searchMatches(searchQuery, {"capture", "model", "neural", "onnx", "scan", "window", "confidence", "fixed", "preview", "захват", "модель", "нейросеть", "сканирование", "окно"}))
    {
    ImGui::BeginChild("##capture_model_card", ImVec2(columnWidth, 520.0f),
        ImGuiChildFlags_Borders);
    cardHeading(tr("Capture & Model", "Захват и модель"),
        tr("Select the capture source and active detection model.", "Выберите источник захвата и модель распознавания."));

    const char* captureMethods[] = {"virtual_camera", "duplication_api", "winrt", "udp_capture"};
    int captureMethod = 0;
    for (int i = 0; i < IM_ARRAYSIZE(captureMethods); ++i)
        if (config.capture_method == captureMethods[i])
            captureMethod = i;
    if (combo(tr("Capture method", "Метод захвата"), &captureMethod, captureMethods, IM_ARRAYSIZE(captureMethods)))
    {
        config.capture_method = captureMethods[captureMethod];
        captureChanged = configChanged = graphChanged = true;
    }

    if (cameras.empty())
    {
        cameras = VirtualCameraCapture::GetAvailableVirtualCameras();
        if (cameras.empty())
            cameras.push_back(config.virtual_camera_name.empty() ? "None" : config.virtual_camera_name);
    }
    if (std::find(cameras.begin(), cameras.end(), config.virtual_camera_name) == cameras.end())
        cameras.insert(cameras.begin(), config.virtual_camera_name);
    std::vector<const char*> cameraItems;
    for (const auto& camera : cameras)
        cameraItems.push_back(camera.c_str());
    int cameraIndex = 0;
    for (int i = 0; i < static_cast<int>(cameras.size()); ++i)
        if (cameras[i] == config.virtual_camera_name)
            cameraIndex = i;
    if (combo(tr("Camera", "Камера"), &cameraIndex, cameraItems.data(), static_cast<int>(cameraItems.size())))
    {
        config.virtual_camera_name = cameras[cameraIndex];
        captureChanged = configChanged = graphChanged = true;
    }

    const char* fpsValues[] = {"60 FPS", "120 FPS"};
    int fpsIndex = config.capture_fps >= 100 ? 1 : 0;
    if (combo(tr("Capture FPS", "Частота захвата"), &fpsIndex, fpsValues, IM_ARRAYSIZE(fpsValues)))
    {
        config.capture_fps = fpsIndex == 1 ? 120 : 60;
        captureChanged = configChanged = graphChanged = true;
    }

    const char* resolutionValues[] = {"1280 x 720", "1920 x 1080"};
    int resolutionIndex = (config.virtual_camera_width == 1280 && config.virtual_camera_heigth == 720) ? 0 : 1;
    if (combo(tr("Resolution", "Разрешение"), &resolutionIndex, resolutionValues, IM_ARRAYSIZE(resolutionValues)))
    {
        if (resolutionIndex == 0)
        {
            config.virtual_camera_width = 1280;
            config.virtual_camera_heigth = 720;
        }
        else
        {
            config.virtual_camera_width = 1920;
            config.virtual_camera_heigth = 1080;
        }
        captureChanged = configChanged = graphChanged = true;
    }

    std::vector<const char*> modelItems;
    for (const auto& model : models)
        modelItems.push_back(model.label.c_str());
    std::string selectedModel = vision_pipeline::utf8String(std::filesystem::path(config.ai_model).filename());
    int modelIndex = -1;
    for (int i = 0; i < static_cast<int>(models.size()); ++i)
        if (models[i].label == selectedModel)
            modelIndex = i;
    ImGui::TextUnformatted(tr("ONNX model", "Модель ONNX"));
    ImGui::SetNextItemWidth(-FLT_MIN);
    const char* modelPreview = modelIndex >= 0 ? models[modelIndex].label.c_str() :
        (selectedModel.empty() ? tr("Choose model...", "Выберите модель...") : selectedModel.c_str());
    if (ImGui::BeginCombo("##ally_model", modelPreview))
    {
        for (int i = 0; i < static_cast<int>(models.size()); ++i)
        {
            const bool selected = i == modelIndex;
            if (ImGui::Selectable(models[i].label.c_str(), selected))
            {
                config.ai_model = models[i].value;
                detector_model_changed = true;
                configChanged = graphChanged = true;
            }
            if (selected)
                ImGui::SetItemDefaultFocus();
        }
        if (models.empty())
            ImGui::TextDisabled("No .onnx files found in models/.");
        ImGui::EndCombo();
    }
    if (ImGui::Button(tr("Select Model (.onnx)...", "Выбрать модель (.onnx)...")))
    {
        std::string selectedPath;
        if (selectOnnxModel(selectedPath))
        {
            config.ai_model = std::move(selectedPath);
            detector_model_changed = true;
            configChanged = graphChanged = true;
            models = findModels();
        }
    }
    if (ImGui::Checkbox(tr("Fixed model input size", "Фиксированный размер входа"), &config.fixed_input_size))
        configChanged = graphChanged = true;
    const char* scanWindowValues[] = {"320 px", "384 px", "416 px", "512 px", "640 px"};
    int scanWindowIndex = config.detection_resolution == 384 ? 1 :
        config.detection_resolution == 416 ? 2 : config.detection_resolution == 512 ? 3 :
        config.detection_resolution == 640 ? 4 : 0;
    if (combo(tr("Scan Window", "Область сканирования"), &scanWindowIndex, scanWindowValues, IM_ARRAYSIZE(scanWindowValues)))
    {
        const int scanWidths[] = {320, 384, 416, 512, 640};
        config.detection_resolution = scanWidths[scanWindowIndex];
        config.action_zone_width = std::min(config.action_zone_width, config.detection_resolution);
        config.action_zone_height = std::min(config.action_zone_height, config.detection_resolution);
        configChanged = graphChanged = true;
    }

    bool newPreviewEnabled = previewEnabled;
    if (ImGui::Checkbox("Live Preview (Vision graph)", &newPreviewEnabled))
    {
        previewEnabled = newPreviewEnabled;
        if (!previewEnabled)
            NodeGraph::service().setPreviewNodes({});
    }
    if (previewEnabled)
    {
        const auto preview = currentVisionPreview(previewNode);
        const ImVec2 available = ImGui::GetContentRegionAvail();
        if (preview && preview->width > 0 && preview->height > 0)
        {
            const float scale = std::min(available.x / preview->width,
                300.0f / preview->height);
            const ImVec2 imageSize(preview->width * scale, preview->height * scale);
            const ImVec2 imagePosition = ImGui::GetCursorScreenPos();
            ImGui::Image(NodePreview::texture(previewNode, preview, g_pd3dDevice,
                g_pd3dDeviceContext), imageSize);
            const float zoneSide = std::min(imageSize.x, imageSize.y);
            const ImVec2 zoneMin(imagePosition.x + (imageSize.x - zoneSide) * 0.5f,
                imagePosition.y + (imageSize.y - zoneSide) * 0.5f);
            const ImVec2 zoneMax(zoneMin.x + zoneSide, zoneMin.y + zoneSide);
            const float scanScale = zoneSide /
                static_cast<float>(std::max(1, config.detection_resolution));
            const float actionWidth = std::clamp(config.action_zone_width * scanScale, 0.0f, zoneSide);
            const float actionHeight = std::clamp(config.action_zone_height * scanScale, 0.0f, zoneSide);
            const ImVec2 actionMin(zoneMin.x + (zoneSide - actionWidth) * 0.5f,
                zoneMin.y + (zoneSide - actionHeight) * 0.5f);
            const ImVec2 actionMax(actionMin.x + actionWidth, actionMin.y + actionHeight);
            auto* draw = ImGui::GetWindowDrawList();
            draw->AddRect(zoneMin, zoneMax, IM_COL32(84, 210, 255, 220), 0.0f, 0, 2.0f);
            draw->AddRect(actionMin, actionMax, IM_COL32(255, 194, 84, 235), 0.0f, 0, 2.0f);
        }
        else
            ImGui::TextWrapped("Add an Image Preview node to the Vision graph and connect the desired frame output.");
    }
    ImGui::Separator();
    ImGui::TextUnformatted(tr("Latency Breakdown", "Задержка по этапам"));
    ImGui::Text(tr("Capture: %.2f ms", "Захват: %.2f мс"), g_captureStageMs.load());
    ImGui::Text(tr("Preprocess: %.2f ms", "Предобработка: %.2f мс"), preprocessMs);
    ImGui::Text(tr("Inference: %.2f ms", "Инференс: %.2f мс"), inferenceMs);
    ImGui::Text(tr("Postprocess: %.2f ms", "Постобработка: %.2f мс"), postprocessMs);
    ImGui::Text(tr("Tracking graph: %.2f ms", "Граф наведения: %.2f мс"), g_trackingStageMs.load());
    ImGui::Text(tr("Total E2E: %.2f ms", "Полная задержка: %.2f мс"), g_endToEndLatencyMs.load());
    ImGui::EndChild();
    }

    if (searchMatches(searchQuery, {"tracking", "speed", "action", "deceleration", "lock", "deadzone", "prediction", "smoothing", "fov", "sensitivity", "target", "наведение", "скорость", "зона", "прогноз", "сглаживание", "чувствительность"}))
    {
    ImGui::BeginChild("##tracking_speed_card", ImVec2(columnWidth, 520.0f),
        ImGuiChildFlags_Borders);
    cardHeading(tr("Tracking & Speed", "Наведение и скорость"),
        tr("Large controls apply directly to active graph workflows.", "Параметры применяются к активному графу."));

    if (ImGui::Checkbox(tr("Automatic tracking", "Автоматическое наведение"), &config.auto_tracking))
        configChanged = graphChanged = true;
    ImGui::Separator();
    ImGui::TextUnformatted(tr("Sensitivity", "Чувствительность"));
    ImGui::TextUnformatted(tr("Horizontal FOV", "Горизонтальный FOV"));
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::SliderInt("##fovX", &config.fovX, 1, 179))
        configChanged = graphChanged = true;
    ImGui::TextUnformatted(tr("Vertical FOV", "Вертикальный FOV"));
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::SliderInt("##fovY", &config.fovY, 1, 179))
        configChanged = graphChanged = true;
    ImGui::TextUnformatted(tr("Minimum speed", "Минимальная скорость"));
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::SliderFloat("##minSpeed", &config.minSpeedMultiplier, 0.01f, 20.0f, "%.2f"))
        configChanged = graphChanged = true;
    ImGui::TextUnformatted(tr("Maximum speed", "Максимальная скорость"));
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::SliderFloat("##maxSpeed", &config.maxSpeedMultiplier, 0.01f, 20.0f, "%.2f"))
        configChanged = graphChanged = true;
    ImGui::TextUnformatted(tr("Prediction (seconds)", "Прогнозирование (сек.)"));
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::SliderFloat("##prediction", &config.predictionInterval, 0.0f, 1.5f, "%.3f"))
        configChanged = graphChanged = true;
    ImGui::TextUnformatted(tr("Tracking Smoothing", "Сглаживание наведения"));
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::SliderFloat("##trackingSmoothing", &config.tracking_smoothing, 0.0f, 20.0f, "%.2f"))
        configChanged = graphChanged = true;
    ImGui::TextUnformatted(tr("Action Zone Width (px)", "Ширина зоны действия (пкс)"));
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::SliderInt("##actionZoneWidth", &config.action_zone_width, 1, config.detection_resolution))
        configChanged = graphChanged = true;
    ImGui::TextUnformatted(tr("Action Zone Height (px)", "Высота зоны действия (пкс)"));
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::SliderInt("##actionZoneHeight", &config.action_zone_height, 1, config.detection_resolution))
        configChanged = graphChanged = true;
    ImGui::TextUnformatted(tr("Deceleration Radius (px)", "Радиус замедления (пкс)"));
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::SliderFloat("##decelerationRadius", &config.deceleration_radius_px, 40.0f, 150.0f, "%.0f"))
        configChanged = graphChanged = true;
    ImGui::TextUnformatted(tr("Deceleration Curve", "Кривая замедления"));
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::SliderFloat("##decelerationCurve", &config.deceleration_curve, 1.2f, 2.5f, "%.2f"))
        configChanged = graphChanged = true;
    ImGui::TextUnformatted(tr("Lock Deadzone Inner / Outer (px)", "Внутренняя / внешняя мёртвая зона (пкс)"));
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::SliderFloat("##innerDeadzone", &config.inner_deadzone_px, 0.0f, 20.0f, "%.1f"))
    {
        config.outer_deadzone_px = std::max(config.outer_deadzone_px, config.inner_deadzone_px);
        configChanged = graphChanged = true;
    }
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::SliderFloat("##outerDeadzone", &config.outer_deadzone_px, config.inner_deadzone_px, 40.0f, "%.1f"))
        configChanged = graphChanged = true;
    ImGui::TextUnformatted(tr("Target Center Deadzone (px)", "Мёртвая зона центра цели (пкс)"));
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::SliderFloat("##targetDeadzone", &config.target_deadzone, 0.0f, 20.0f, "%.1f"))
        configChanged = graphChanged = true;
    ImGui::TextUnformatted(tr("X/Y Axis Sensitivity Ratio", "Соотношение чувствительности X/Y"));
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::SliderInt("##xyRatio", &config.xy_ratio, 0, 100))
        configChanged = graphChanged = true;
    ImGui::TextUnformatted(tr("Velocity Prediction Lead", "Опережение по скорости"));
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::SliderInt("##predictionLead", &config.prediction_lead, 0, 100))
        configChanged = graphChanged = true;
    ImGui::TextUnformatted(tr("Sticky Lock (Confidence Hysteresis)", "Фиксация цели (гистерезис уверенности)"));
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::SliderInt("##stickyLock", &config.sticky_lock, 0, 100))
        configChanged = graphChanged = true;
    ImGui::TextUnformatted(tr("Target Switch Delay (ms)", "Задержка смены цели (мс)"));
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::InputInt("##targetSwitchDelay", &config.target_switch_delay_ms, 1, 10))
    {
        config.target_switch_delay_ms = std::clamp(config.target_switch_delay_ms, 0, 5000);
        configChanged = graphChanged = true;
    }
    ImGui::TextUnformatted(tr("Body offset", "Смещение тела"));
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::SliderFloat("##bodyOffset", &config.body_y_offset, 0.0f, 1.0f, "%.2f"))
        configChanged = graphChanged = true;
    ImGui::TextUnformatted(tr("Head offset", "Смещение головы"));
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::SliderFloat("##headOffset", &config.head_y_offset, 0.0f, 1.0f, "%.2f"))
        configChanged = graphChanged = true;

    const char* ObjectModes[] = {"Body + head", "Body only", "Head only"};
    ObjectMode = std::clamp(ObjectMode, 0, 2);
    if (combo("Object bone", &ObjectMode, ObjectModes, IM_ARRAYSIZE(ObjectModes)))
    {
        config.disable_PrimaryTarget = ObjectMode == 1;
        configChanged = graphChanged = true;
    }
    if (ImGui::SliderInt("Body class ID", &bodyClass, 0, 1000))
        configChanged = graphChanged = true;
    if (ImGui::SliderInt("Head class ID", &headClass, 0, 1000))
        configChanged = graphChanged = true;
    ImGui::EndChild();
    }

    if (searchMatches(searchQuery, {"input", "device", "makcu", "com", "port", "reconnect", "ввод", "устройство", "порт"}))
    {
    ImGui::BeginChild("##makcu_input_card", ImVec2(columnWidth, 520.0f),
        ImGuiChildFlags_Borders);
    cardHeading(tr("MAKCU Input", "Ввод MAKCU"),
        tr("Medius/KMBox serial commands and connection controls.", "Управление подключением Medius/KMBox."));
    const char* inputMethods[] = {
        "WIN32", "GHUB", "RAZER", "ARDUINO", "RP2350",
        "TEENSY41", "TEENSY41_HID", "KMBOX_NET", "KMBOX_A", "MAKCU"
    };
    int inputIndex = 0;
    for (int i = 0; i < IM_ARRAYSIZE(inputMethods); ++i)
        if (config.input_method == inputMethods[i])
            inputIndex = i;
    if (combo("Input method", &inputIndex, inputMethods, IM_ARRAYSIZE(inputMethods)))
    {
        config.input_method = inputMethods[inputIndex];
        inputChanged = configChanged = true;
    }

    std::vector<std::string> ports{"COM0 (Auto)"};
    for (int i = 1; i <= 30; ++i)
        ports.push_back("COM" + std::to_string(i));
    std::vector<const char*> portItems;
    for (const auto& port : ports)
        portItems.push_back(port.c_str());
    int portIndex = config.makcu_port == "COM0" ? 0 : 1;
    for (int i = 1; i < static_cast<int>(ports.size()); ++i)
        if (ports[i] == config.makcu_port)
            portIndex = i;
    if (combo("MAKCU COM port", &portIndex, portItems.data(), static_cast<int>(portItems.size())))
    {
        config.makcu_port = portIndex == 0 ? "COM0" : ports[portIndex];
        inputChanged = configChanged = true;
    }

    if (ImGui::Button("Reconnect MAKCU", ImVec2(-FLT_MIN, 44.0f)))
        inputChanged = true;
    if (ImGui::Button("Test Move  (km.move 150,0)", ImVec2(-FLT_MIN, 44.0f)))
    {
        std::lock_guard<std::mutex> lock(inputDevicesMutex);
        if (makcuSerial && makcuSerial->isOpen())
            makcuSerial->move(150, 0);
    }

    ImGui::TextWrapped("The test sends a horizontal movement of 150 counts.");
    ImGui::EndChild();
    }

    if (configChanged)
        OverlayConfig_MarkDirty();
    if (captureChanged)
        capture_method_changed = true;
    if (inputChanged)
        input_method_changed = true;
    if (graphChanged)
    {
        if (NodeEditor_ApplyAllyPanelSettings(config, bodyClass, headClass,
                ObjectMode, editError))
        {
            editError.clear();
        }
        if (profileChanged)
            OverlayConfig_MarkDirty();
    }

    if (!editError.empty())
    {
        ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.3f, 1.0f), "%s", editError.c_str());
    }

    ImGui::PopStyleVar(2);
}
