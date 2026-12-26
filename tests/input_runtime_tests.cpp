#include "mouse.h"
#include "capture.h"
#include "config.h"
#include "detection_buffer.h"
#include "runtime/input_state.h"
#include "runtime/thread_loops.h"
#include "nodes/node_graph.h"
#include "nodes/node_config_bridge.h"
#include "nodes/vision_outputs.h"
#include "keyboard/graph_key_state.h"
#include "trackerTarget.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <future>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>

// Link the production mouse loop/worker without opening capture or real input.
Config config{};
std::mutex configMutex;
std::mutex inputDevicesMutex;
MouseThread* globalMouseThread = nullptr;
std::unique_ptr<IMouseInput> activeMouseInputOwner;
std::atomic<bool> shouldExit{ false };
std::atomic<bool> trackinging{ false };
std::atomic<bool> graphtrackingActive{ false };
std::atomic<bool> editorInputCaptured{ false };
std::atomic<bool> Triggering{ false };
std::atomic<bool> zooming{ false };
std::atomic<bool> input_method_changed{ false };
std::atomic<bool> detection_resolution_changed{ false };
std::atomic<int> captureFps{ 60 };
std::atomic<double> g_inferenceFps{ 0.0 };
std::atomic<double> g_endToEndLatencyMs{ 0.0 };
std::atomic<double> g_captureStageMs{ 0.0 };
std::atomic<double> g_trackingStageMs{ 0.0 };
std::atomic<int> g_trackingTelemetryState{ 0 };
std::mutex g_trackerDebugMutex;
std::vector<TrackDebugInfo> g_trackerDebugTracks;
int g_trackerLockedId = -1;

void createInputDevices() { throw std::runtime_error("Unexpected real device creation"); }
void assignInputDevices() { throw std::runtime_error("Unexpected real device assignment"); }

// Drawing publication is covered by vision_outputs_tests; keep this worker
// fixture independent of native rendering and image/data-collection services.
namespace NodeVision
{
std::mutex drawingMutex;
std::condition_variable drawingChanged;
NodeGraph::Drawing testDrawing;
int drawingCalls=0;
bool publishDrawingAtRevision(int,const NodeGraph::Drawing& drawing,NodeGraph::Point,const NodeGraph::Node&,std::uint64_t,std::uint64_t,bool)
{std::lock_guard<std::mutex> lock(drawingMutex);testDrawing=drawing;++drawingCalls;drawingChanged.notify_all();return true;}
void retainControlDrawings(const std::vector<int>& keys)
{if(keys.empty()){std::lock_guard<std::mutex> lock(drawingMutex);testDrawing.reset();}}
std::string nodeError(int){return {};}
}

namespace
{
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

void require(bool condition, const char* message)
{
    if (!condition)
        throw std::runtime_error(message);
}

struct FakeState
{
    std::mutex mutex;
    std::condition_variable cv;
    int moves = 0;
    int lastDx = 0;
    int lastDy = 0;
    std::vector<std::pair<int, int>> movements;
    int downs = 0;
    int ups = 0;
    bool blockMoves = false;
    int blockAtMove = 1;
    bool unblock = false;
};

class FakeInput final : public IMouseInput
{
public:
    explicit FakeInput(std::shared_ptr<FakeState> state) : state_(std::move(state)) {}
    const char* name() const override { return "TEST"; }
    bool isOpen() const override { return true; }
    bool move(int dx, int dy) override
    {
        std::unique_lock<std::mutex> lock(state_->mutex);
        ++state_->moves;
        state_->lastDx = dx;
        state_->lastDy = dy;
        state_->movements.emplace_back(dx, dy);
        state_->cv.notify_all();
        state_->cv.wait(lock, [&] {
            return !state_->blockMoves || state_->moves < state_->blockAtMove || state_->unblock;
        });
        return true;
    }
    bool leftDown() override
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        ++state_->downs;
        state_->cv.notify_all();
        return true;
    }
    bool leftUp() override
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        ++state_->ups;
        state_->cv.notify_all();
        return true;
    }

private:
    std::shared_ptr<FakeState> state_;
};

template <typename Predicate>
void waitFor(const std::shared_ptr<FakeState>& state, Predicate predicate, const char* message)
{
    std::unique_lock<std::mutex> lock(state->mutex);
    require(state->cv.wait_for(lock, 2s, predicate), message);
}

void unblock(const std::shared_ptr<FakeState>& state)
{
    std::lock_guard<std::mutex> lock(state->mutex);
    state->unblock = true;
    state->cv.notify_all();
}

struct UnblockOnExit
{
    std::shared_ptr<FakeState> state;
    ~UnblockOnExit() { unblock(state); }
};

struct MouseLoop
{
    std::thread thread;
    explicit MouseLoop(MouseThread& mouse)
        : thread([&mouse] { mouseThreadFunction(mouse); }) {}
    ~MouseLoop()
    {
        shouldExit = true;
        detectionBuffer.cv.notify_all();
        thread.join();
    }
};

void resetFixture()
{
    {std::lock_guard<std::mutex> lock(NodeVision::drawingMutex);NodeVision::drawingCalls=0;NodeVision::testDrawing.reset();}
    shouldExit = false;
    trackinging = true;
    graphtrackingActive = false;
    editorInputCaptured = false;
    Triggering = false;
    zooming = false;
    input_method_changed = false;
    detection_resolution_changed = false;
    if (detectionBuffer.isPaused())
        detectionBuffer.togglePaused();
    detectionBuffer.clear();

    config = Config{};
    config.detection_resolution = 320;
    config.fovX = 90;
    config.fovY = 90;
    config.minSpeedMultiplier = 1.0;
    config.maxSpeedMultiplier = 1.0;
    config.auto_Trigger = true;
    config.bScope_multiplier = 1.0f;
    config.wind_mouse_enabled = false;
    config.kalman_enabled = false;
    config.kalman_reset_timeout_sec = 0.5f;
    config.speedCurveExponent = 1.0f;
    config.body_y_offset = 0.5f;
    config.head_y_offset = 0.5f;
    config.class_player = 0;
    config.class_head = 1;
    config.active_game = "TEST";
    config.game_profiles.emplace("TEST", Config::GameProfile{ "TEST", 1.0, 1.0, 1.0, false, 90.0 });
    auto workspace=NodeGraph::defaults();
    NodeGraph::migrateLegacySettings(workspace,config,true);
    std::string graphError;
    require(NodeGraph::service().publish(workspace,graphError),"Could not reset graph fixture");
}

void setNodeParameter(NodeGraph::NodeKind kind,const char* key,double value)
{
    auto workspace=NodeGraph::service().workspace();
    for(auto& graph:workspace.graphs)for(auto& node:graph.nodes)if(node.kind==kind)node.parameters[key]=value;
    std::string error;
    require(NodeGraph::service().publish(workspace,error),"Could not publish node parameter");
}

std::unique_ptr<MouseThread> makeMouse(IMouseInput* input)
{
    return std::make_unique<MouseThread>(320,input);
}

void publishObject()
{
    require(detectionBuffer.setForGeneration(
        detectionBuffer.currentGeneration(), { cv::Rect(140, 120, 40, 80) }, { 0 }, { 0.9f }, Clock::now()),
        "Fresh detection must be accepted");
}

void idleStopAndDeviceLifetime()
{
    resetFixture();
    auto state = std::make_shared<FakeState>();
    auto device = std::make_unique<FakeInput>(state);
    // Repeatedly exercise the stop/wait boundary. CTest also bounds hangs.
    for (int i = 0; i < 200; ++i)
    {
        auto mouse = makeMouse(device.get());
        mouse->stop();
        mouse->stop();
    }
    auto mouse = makeMouse(device.get());
    mouse->pressMouse();
    mouse->stop();
    device.reset();
    mouse->dispatchGraphMovement(NodeGraph::Movement{{{1,1}}});
    require(state->downs == 1 && state->ups == 1 && state->moves == 0,
        "Stop must release and detach input before its owner is destroyed");
}

void stopDiscardsBacklog()
{
    resetFixture();
    auto state = std::make_shared<FakeState>();
    state->blockMoves = true;
    FakeInput device(state);
    auto mouse = makeMouse(&device);
    UnblockOnExit cleanup{ state };
    mouse->dispatchGraphMovement(NodeGraph::Movement{ { { 12, 0 } } });
    waitFor(state, [&] { return state->moves == 1; }, "Worker did not start the first move");
    for (int i = 0; i < 4; ++i)
        mouse->dispatchGraphMovement(NodeGraph::Movement{ { { 12, 0 } } });
    mouse->requestStop();
    unblock(state);
    mouse->stop();
    require(state->moves == 1, "Stop must discard the backlog, not drain it");
}

void deviceSwitchReleasesOldButton()
{
    resetFixture();
    auto oldState = std::make_shared<FakeState>();
    auto newState = std::make_shared<FakeState>();
    FakeInput oldDevice(oldState);
    FakeInput newDevice(newState);
    auto mouse = makeMouse(&oldDevice);
    mouse->pressMouse();
    mouse->setMouseInput(&newDevice);
    require(oldState->ups == 1, "Switch must release the old device");
    mouse->pressMouse();
    mouse->stop();
    require(newState->downs == 1 && newState->ups == 1, "Press ownership must reset for the new device");
}

void splitMouseConversionMatchesCombined()
{
    resetFixture();auto mouse=makeMouse(nullptr);
    for(int size:{160,320,640})for(double sensitivity:{0.0,0.12,1.75})for(double speed:{-1.0,0.0,0.05,1.7,20.0})for(bool scaled:{false,true})for(int fps:{20,60,144})
    {
        auto node=NodeGraph::defaultNode(NodeGraph::NodeKind::MouseDelta,1);
        node.parameters["fov_x"]=110;node.parameters["fov_y"]=75;node.parameters["sens"]=sensitivity;
        node.parameters["yaw"]=0.031;node.parameters["pitch"]=0.027;node.parameters["fov_scaled"]=scaled;node.parameters["base_fov"]=100;node.parameters["legacy_fps"]=1;
        mouse->setCaptureResolution(size);captureFps=fps;
        const NodeGraph::Point center{size*0.5,size*0.5},point{center.x+0.173*size,center.y-0.119*size};
        const auto original=mouse->graphMouseDelta(point.x,point.y,speed,center,node);
        auto split=NodeGraph::applyMouseSpeed(NodeGraph::pixelsToCounts({point.x-center.x,point.y-center.y},NodeGraph::mouseCalibration(node,{static_cast<double>(size),static_cast<double>(size)})),speed);
        if(fps>30)split=NodeGraph::applyMouseSpeed(split,30.0/fps);
        require(split.hasPreciseCounts==original.hasPreciseCounts&&split.steps.size()==original.steps.size(),"Split conversion changed zero sensitivity or quantization");
        require(split.preciseCounts.x==original.preciseCounts.x&&split.preciseCounts.y==original.preciseCounts.y&&split.pixelScaleX==original.pixelScaleX&&split.pixelScaleY==original.pixelScaleY,"Split conversion changed precise counts or calibration metadata");
        for(std::size_t i=0;i<split.steps.size();++i)require(split.steps[i].dx==original.steps[i].dx&&split.steps[i].dy==original.steps[i].dy,"Split conversion rounded counts before applying speed");
    }
    captureFps=60;
}
void xyRatioScalesOnlyVerticalMovement()
{
    resetFixture();
    auto mouse=makeMouse(nullptr);
    mouse->setCaptureResolution(320);
    auto node=NodeGraph::defaultNode(NodeGraph::NodeKind::MouseDelta,1);
    node.parameters["fov_x"]=node.parameters["fov_y"]=90;
    node.parameters["sens"]=node.parameters["yaw"]=node.parameters["pitch"]=1;
    const auto balanced=mouse->graphMouseDelta(160,240,1,{160,160},node);
    node.parameters["xy_ratio"]=0;
    const auto lower=mouse->graphMouseDelta(160,240,1,{160,160},node);
    node.parameters["xy_ratio"]=100;
    const auto upper=mouse->graphMouseDelta(160,240,1,{160,160},node);
    require(balanced.hasPreciseCounts&&lower.hasPreciseCounts&&upper.hasPreciseCounts,
        "Mouse conversion did not preserve precise count values");
    require(std::abs(lower.preciseCounts.y-balanced.preciseCounts.y*0.2)<1e-9&&
        std::abs(upper.preciseCounts.y-balanced.preciseCounts.y*1.8)<1e-9&&
        balanced.preciseCounts.x==lower.preciseCounts.x&&balanced.preciseCounts.x==upper.preciseCounts.x,
        "X/Y ratio did not scale vertical movement around the balanced midpoint");
}
void configProfilesPersistIndependently()
{
    const auto directory=std::filesystem::temp_directory_path()/
        ("vp_profiles_"+std::to_string(Clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(directory);
    struct Cleanup
    {
        std::filesystem::path path;
        ~Cleanup(){std::error_code error;std::filesystem::remove_all(path,error);}
    } cleanup{directory};
    const auto configPath=directory/"config.ini";
    {std::ofstream file(configPath);file<<"xy_ratio = 50\n";}
    Config profiles{};
    require(profiles.loadConfig(configPath.string()),"Could not load profile test config");
    profiles.xy_ratio=12;profiles.prediction_lead=25;profiles.sticky_lock=40;
    profiles.action_zone_width=280;profiles.deceleration_curve=2.1f;profiles.fixed_input_size=true;
    require(profiles.saveProfile(1),"Could not save the first tuning profile");
    profiles.xy_ratio=88;profiles.prediction_lead=75;profiles.sticky_lock=90;
    profiles.action_zone_width=320;profiles.deceleration_curve=1.2f;profiles.fixed_input_size=false;
    require(profiles.saveProfile(2),"Could not save the second tuning profile");
    require(profiles.loadProfile(1)&&profiles.xy_ratio==12&&profiles.prediction_lead==25&&profiles.sticky_lock==40&&
        profiles.action_zone_width==280&&profiles.deceleration_curve==2.1f&&profiles.fixed_input_size,
        "Loading profile 1 did not restore its independent tuning values");
    require(profiles.loadProfile(2)&&profiles.xy_ratio==88&&profiles.prediction_lead==75&&profiles.sticky_lock==90&&
        profiles.action_zone_width==320&&profiles.deceleration_curve==1.2f&&!profiles.fixed_input_size,
        "Loading profile 2 did not restore its independent tuning values");
    require(!profiles.saveProfile(0)&&!profiles.loadProfile(4),"An invalid profile index was accepted");
}
void captureGeometryUsesOnlyNodeTuning()
{
    resetFixture();auto mouse=makeMouse(nullptr);auto node=NodeGraph::defaultNode(NodeGraph::NodeKind::MouseDelta,1);
    node.parameters["sens"]=1;node.parameters["yaw"]=node.parameters["pitch"]=1;
    const auto before=mouse->graphMouseDelta(240,160,1,{160,160},node);
    config.fovX=1;config.game_profiles.at("TEST").sens=100;
    mouse->setCaptureResolution(640);
    const auto after=mouse->graphMouseDelta(240,160,1,{160,160},node);
    require(before.hasPreciseCounts&&after.hasPreciseCounts&&std::abs(after.preciseCounts.x*2-before.preciseCounts.x)<1e-9,
        "Capture geometry did not scale the explicit node conversion");
    require(after.pixelScaleX==before.pixelScaleX*2,"Movement calibration did not follow capture geometry");
}
void motionFeedbackUsesOnlyGraphCalibration()
{
    resetFixture();auto state=std::make_shared<FakeState>();FakeInput input(state);auto mouse=makeMouse(&input);
    auto profile=NodeGraph::defaultNode(NodeGraph::NodeKind::MouseCalibration,1);
    profile.parameters["fov_x"]=110;profile.parameters["fov_y"]=75;profile.parameters["sens"]=1.75;
    profile.parameters["yaw"]=0.031;profile.parameters["pitch"]=0.027;
    profile.parameters["fov_scaled"]=1;profile.parameters["base_fov"]=100;
    const auto calibration=NodeGraph::mousePixelCalibration(profile,{320,320});
    const auto since=Clock::now();mouse->dispatchGraphStabilization(5,calibration.y);
    require(std::abs(mouse->getMotionCompensationSince(since).second-5*1.75*0.027*1.1*320/75)<1e-9,
        "Stabilization motion feedback no longer matches the legacy profile conversion");
    NodeGraph::Movement calibrated;calibrated.steps={{4,2}};calibrated.pixelScaleX=2;calibrated.pixelScaleY=3;
    config.game_profiles.at("TEST").sens=1000;mouse->dispatchGraphMovement(calibrated);
    waitFor(state,[&]{return state->moves==2;},"Graph movement did not dispatch");
    mouse->stop();const auto motion=mouse->getMotionCompensationSince(since);
    require(motion.first==8&&std::abs(motion.second-(6+5*calibration.y))<1e-9,"Motion feedback ignored graph calibration or read global tuning");
}

void autoTriggerHoldsThenReleasesWhenDisabled()
{
    resetFixture();
    auto state = std::make_shared<FakeState>();
    FakeInput device(state);
    auto mouse = makeMouse(&device);
    MouseLoop loop(*mouse);
    publishObject();
    waitFor(state, [&] { return state->downs == 1; }, "Auto-Trigger did not press");
    {
        std::unique_lock<std::mutex> lock(state->mutex);
        require(!state->cv.wait_for(lock, 10ms, [&] { return state->ups != 0; }),
            "Polling timeout must not release a still-current Object");
    }
    {
        setNodeParameter(NodeGraph::NodeKind::AutoTriggerEnabled,"enabled",0);
    }
    waitFor(state, [&] { return state->ups == 1; }, "Disabling auto-Trigger must release its press");
}

void loopExitReleasesButton()
{
    resetFixture();
    auto state = std::make_shared<FakeState>();
    FakeInput device(state);
    auto mouse = makeMouse(&device);
    {
        MouseLoop loop(*mouse);
        publishObject();
        waitFor(state, [&] { return state->downs == 1; }, "Auto-Trigger did not press before exit");
    }
    require(state->ups == 1, "Leaving the mouse loop must release its press");
    mouse->dispatchGraphMovement(NodeGraph::Movement{{{1,1}}});
    require(state->moves == 0, "Stopped mouse loop must not dispatch more input");
}

void pauseRejectsLateResultsAndReleasesButton()
{
    resetFixture();
    auto state = std::make_shared<FakeState>();
    FakeInput device(state);
    auto mouse = makeMouse(&device);
    MouseLoop loop(*mouse);
    publishObject();
    waitFor(state, [&] { return state->downs == 1; }, "Auto-Trigger did not press before pause");
    const auto oldGeneration = detectionBuffer.currentGeneration();
    const auto oldFrameTime = Clock::now();
    detectionBuffer.togglePaused();
    waitFor(state, [&] { return state->ups == 1; }, "Pause must release our press");
    require(!detectionBuffer.setForGeneration(oldGeneration, { cv::Rect(140, 120, 40, 80) }, { 0 }, {}, Clock::now()),
        "In-flight result must be rejected during pause");
    detectionBuffer.togglePaused();
    require(!detectionBuffer.setForGeneration(oldGeneration, { cv::Rect(140, 120, 40, 80) }, { 0 }, {}, Clock::now()),
        "In-flight result must remain invalid after resume");
    require(!detectionBuffer.setForGeneration(detectionBuffer.currentGeneration(),
        { cv::Rect(140, 120, 40, 80) }, { 0 }, {}, oldFrameTime),
        "A frame captured before pause must not be relabeled as fresh");
    {
        std::unique_lock<std::mutex> lock(state->mutex);
        require(!state->cv.wait_for(lock, 10ms, [&] { return state->downs > 1; }),
            "Resume must not resurrect the previous Object");
    }
    publishObject();
    waitFor(state, [&] { return state->downs == 2; }, "Fresh detection must work after resume");
}

void explicitPauseIsIdempotent()
{
    DetectionBuffer buffer;const auto generation=buffer.currentGeneration();
    buffer.setPaused(false);require(buffer.currentGeneration()==generation,"Setting the existing pause state invalidated frames");
    buffer.setPaused(true);require(buffer.isPaused()&&buffer.currentGeneration()==generation+1,"Explicit pause did not invalidate the generation");
    buffer.setPaused(true);require(buffer.currentGeneration()==generation+1,"Repeated MCP pause toggled or invalidated frames again");
    buffer.setPaused(false);require(!buffer.isPaused()&&buffer.currentGeneration()==generation+2,"Explicit resume did not invalidate the paused generation");
}

void pauseResumeInvalidatesQueuedMoves()
{
    resetFixture();
    auto state = std::make_shared<FakeState>();
    state->blockMoves = true;
    FakeInput device(state);
    auto mouse = makeMouse(&device);
    UnblockOnExit cleanup{ state };
    mouse->dispatchGraphMovement(NodeGraph::Movement{ { { 12, 0 } } });
    waitFor(state, [&] { return state->moves == 1; }, "Worker did not start a move");
    for (int i = 0; i < 4; ++i)
        mouse->dispatchGraphMovement(NodeGraph::Movement{ { { 12, 0 } } });
    unblock(state);
    detectionBuffer.togglePaused();
    int movesAtPause=0;
    {std::lock_guard<std::mutex> lock(state->mutex);movesAtPause=state->moves;}
    // Commands still carry the previous observation generation, including
    // commands submitted while paused. They must remain invalid after resume.
    for(int i=0;i<4;++i)mouse->dispatchGraphMovement(NodeGraph::Movement{{{12,0}}});
    detectionBuffer.togglePaused();
    {
        std::unique_lock<std::mutex> lock(state->mutex);
        require(!state->cv.wait_for(lock, 10ms, [&] { return state->moves > movesAtPause; }),
            "Queued moves from before pause must not execute after resume");
    }
    mouse->stop();
}

void publicationDoesNotWaitForSlowInput()
{
    resetFixture();
    auto state = std::make_shared<FakeState>();
    state->blockMoves = true;
    FakeInput device(state);
    auto mouse = makeMouse(&device);
    UnblockOnExit cleanup{ state };
    const auto generation = detectionBuffer.currentGeneration();
    mouse->dispatchGraphMovement(NodeGraph::Movement{ { { 12, 0 } } });
    waitFor(state, [&] { return state->moves == 1; }, "Worker did not start a move");

    std::promise<bool> published;
    auto completion = published.get_future();
    std::thread inference([&] {
        published.set_value(detectionBuffer.setForGeneration(generation, {}, {}, {}, Clock::now()));
    });
    const bool ready = completion.wait_for(2s) == std::future_status::ready;
    // Always unblock and join before checking, including on a regression.
    unblock(state);
    inference.join();
    require(ready && completion.get(), "Slow input must not block inference publication");
    mouse->stop();
}

void verifyGraphEditReleasesButton(const std::function<void(NodeGraph::Graph&, int)>& edit)
{
    resetFixture();
    auto state = std::make_shared<FakeState>();
    FakeInput device(state);
    auto mouse = makeMouse(&device);
    MouseLoop loop(*mouse);
    publishObject();
    waitFor(state, [&] { return state->downs == 1; }, "Starter graph did not press");

    auto workspace = NodeGraph::service().workspace();
    auto& graph = workspace.graphs[static_cast<std::size_t>(NodeGraph::GraphKind::AutoTrigger)];
    int sinkId = 0;
    for (const auto& node : graph.nodes)
    {
        if (node.kind == NodeGraph::NodeKind::AutoTriggerOutput)
            sinkId = node.id;
    }
    require(sinkId != 0, "Starter graph needs auto-Trigger output");
    edit(graph, sinkId);
    std::string error;
    require(NodeGraph::service().publish(workspace, error), "Disabled auto-Trigger graph must compile");
    bool released = false;
    for (int i = 0; i < 30 && !released; ++i)
    {
        // Keep the Object current so a stale-Object timeout cannot pass this test.
        publishObject();
        std::unique_lock<std::mutex> lock(state->mutex);
        released = state->cv.wait_for(lock, 2ms, [&] { return state->ups == 1; });
    }
    require(released, "Changing output graph must release its press with a current Object");
    for (int i = 0; i < 10; ++i)
    {
        publishObject();
        std::unique_lock<std::mutex> lock(state->mutex);
        require(!state->cv.wait_for(lock, 2ms, [&] { return state->downs > 1; }),
            "Disabled graph must stay released while fresh Objects continue");
    }
}

void graphOutputReleasesButton()
{
    verifyGraphEditReleasesButton([](NodeGraph::Graph& graph, int sinkId) {
        int constantId = 1;
        for (const auto& node : graph.nodes)
            constantId = std::max(constantId, node.id + 1);
        graph.nodes.push_back({ constantId, NodeGraph::NodeKind::Boolean, 0.0f, 0.0f, 0.0 });
        for (auto& link : graph.links)
            if (link.toNode == sinkId && link.toPort == 0)
                link.fromNode = constantId;
    });
}

void disconnectingOutputReleasesButton()
{
    for (const int port : { 0, 1 })
        verifyGraphEditReleasesButton([port](NodeGraph::Graph& graph, int sinkId) {
            graph.links.erase(std::remove_if(graph.links.begin(), graph.links.end(),
                [sinkId, port](const NodeGraph::Link& link) {
                    return link.toNode == sinkId && link.toPort == port;
                }), graph.links.end());
        });
}

void deletingOutputReleasesButton()
{
    verifyGraphEditReleasesButton([](NodeGraph::Graph& graph, int sinkId) {
        graph.nodes.erase(std::remove_if(graph.nodes.begin(), graph.nodes.end(),
            [sinkId](const NodeGraph::Node& node) { return node.id == sinkId; }), graph.nodes.end());
        graph.links.erase(std::remove_if(graph.links.begin(), graph.links.end(),
            [sinkId](const NodeGraph::Link& link) {
                return link.fromNode == sinkId || link.toNode == sinkId;
            }), graph.links.end());
        for (auto& group : graph.groups)
            group.nodes.erase(std::remove(group.nodes.begin(), group.nodes.end(), sinkId), group.nodes.end());
    });
}

void bypassingOutputReleasesButton()
{
    verifyGraphEditReleasesButton([](NodeGraph::Graph& graph, int sinkId) {
        for (auto& node : graph.nodes)
            if (node.id == sinkId)
                node.bypassed = true;
    });
}

void layoutOnlyEditKeepsHeldButton()
{
    resetFixture();
    auto state = std::make_shared<FakeState>();
    FakeInput device(state);
    auto mouse = makeMouse(&device);
    MouseLoop loop(*mouse);
    publishObject();
    waitFor(state, [&] { return state->downs == 1; }, "Starter graph did not press before layout edit");
    auto workspace = NodeGraph::service().workspace();
    const auto revision = NodeGraph::service().revision();
    workspace.graphs[1].nodes.front().x += 64.0f;
    workspace.graphs[1].nodes.front().collapsed = true;
    workspace.graphs[1].panX += 32.0f;
    workspace.graphs[1].groups.front().title = "Moved controls";
    std::string error;
    require(NodeGraph::service().publish(workspace, error), "Layout-only graph edit must compile");
    require(NodeGraph::service().revision() == revision, "Layout-only edit must preserve execution revision");
    for (int i = 0; i < 15; ++i)
    {
        publishObject();
        std::unique_lock<std::mutex> lock(state->mutex);
        require(!state->cv.wait_for(lock, 2ms, [&] { return state->ups != 0 || state->downs != 1; }),
            "Moving or collapsing nodes must not interrupt the held output");
    }
}

void graphCoordinatesDriveMovement()
{
    resetFixture();
    auto workspace = NodeGraph::service().workspace();
    auto& graph = workspace.graphs[static_cast<std::size_t>(NodeGraph::GraphKind::tracking)];
    graph.groups.clear();
    graph.nodes = {
        { 1, NodeGraph::NodeKind::Boolean, 0.0f, 0.0f, 1.0 },
        { 2, NodeGraph::NodeKind::Number, 0.0f, 0.0f, 100.0 },
        { 3, NodeGraph::NodeKind::Number, 0.0f, 0.0f, 160.0 },
        { 4, NodeGraph::NodeKind::MakePoint },
        { 5, NodeGraph::NodeKind::trackingOutput },
        { 6, NodeGraph::NodeKind::Number, 0.0f, 0.0f, 1.0 },
        { 7, NodeGraph::NodeKind::MouseDelta },
        { 8, NodeGraph::NodeKind::Center }
    };
    graph.links = {
        { 1, 0, 5, 0 }, { 2, 0, 4, 0 }, { 3, 0, 4, 1 },
        { 4, 0, 7, 0 }, { 6, 0, 7, 1 }, { 8, 0, 7, 2 }, { 7, 0, 5, 1 }
    };
    // Disable the other output directly, so no Object selection is evaluated
    // anywhere in this workspace despite a detection being available.
    auto& TriggerGraph = workspace.graphs[static_cast<std::size_t>(NodeGraph::GraphKind::AutoTrigger)];
    int disabledSource = 0, TriggerSink = 0;
    for (auto& node : TriggerGraph.nodes)
    {
        if (node.kind == NodeGraph::NodeKind::AutoTriggerEnabled)
        {
            node.kind = NodeGraph::NodeKind::Boolean;
            node.value = 0.0;
            node.parameters.clear();node.textParameters.clear();
            disabledSource = node.id;
        }
        if (node.kind == NodeGraph::NodeKind::AutoTriggerOutput)
            TriggerSink = node.id;
    }
    for (auto& link : TriggerGraph.links)
        if (link.toNode == TriggerSink && link.toPort == 0)
            link.fromNode = disabledSource;
    std::string error;
    require(NodeGraph::service().publish(workspace, error), "Custom coordinates graph must compile");

    // No trackinging hotkey or Object source: this graph intentionally enables a
    // point assembled by the user and drives its own movement conversion.
    trackinging = false;
    config.tracker_enabled = true;
    auto state = std::make_shared<FakeState>();
    FakeInput device(state);
    auto mouse = makeMouse(&device);
    MouseLoop loop(*mouse);
    require(detectionBuffer.setForGeneration(detectionBuffer.currentGeneration(),
        { cv::Rect(220, 120, 40, 80) }, { 0 }, { 0.9f }, Clock::now()),
        "Custom graph Object must be accepted");
    waitFor(state, [&] { return state->moves > 0; }, "Graph gate did not activate movement");
    std::lock_guard<std::mutex> lock(state->mutex);
    require(state->lastDx < 0 && state->lastDy == 0,
        "Graph coordinates must drive movement rather than the detected pivot");
    {
        std::lock_guard<std::mutex> trackerLock(g_trackerDebugMutex);
        require(g_trackerDebugTracks.empty(), "Disconnected selection nodes must not run a hidden tracker");
    }
}

void StabilizationGraphWorksWithoutObject()
{
    resetFixture();
    trackinging = false;
    Triggering = true;
    zooming = true;
    config.easynoStabilization = true;
    config.easynoStabilizationstrength = 3.0f;
    setNodeParameter(NodeGraph::NodeKind::StabilizationEnabled,"enabled",1);
    setNodeParameter(NodeGraph::NodeKind::StabilizationStrength,"strength",3);
    setNodeParameter(NodeGraph::NodeKind::MouseProfile,"sens",2);
    setNodeParameter(NodeGraph::NodeKind::MouseProfile,"pitch",0.03);
    setNodeParameter(NodeGraph::NodeKind::MouseProfile,"fov_y",80);
    config.game_profiles.at("TEST").sens=1000;
    auto state = std::make_shared<FakeState>();
    state->blockMoves=true;
    FakeInput device(state);
    auto mouse = makeMouse(&device);
    const auto since=Clock::now();bool moved=false;
    {
        MouseLoop loop(*mouse);
        {std::unique_lock<std::mutex> lock(state->mutex);moved=state->cv.wait_for(lock,2s,[&]{return state->moves>0;});}
        shouldExit=true;unblock(state);
    }
    require(moved,"Stabilization graph must run without an tracking Object");
    require(state->lastDx == 0 && state->lastDy == 3,
        "Stabilization graph must use configured strength independently of inactive tracking");
    require(std::abs(mouse->getMotionCompensationSince(since).second-3*2*0.03*320/80)<1e-9,
        "The control loop failed to send node calibration to Stabilization feedback");
}

void fractionalStabilizationPreservesMovementAndFeedback()
{
    for (double strength : {0.4, 0.1, 0.99, 1.0, 1.25, 3.0})
    {
        resetFixture();
        trackinging = false;
        Triggering = zooming = true;
        setNodeParameter(NodeGraph::NodeKind::StabilizationEnabled, "enabled", 1);
        setNodeParameter(NodeGraph::NodeKind::StabilizationStrength, "strength", strength);
        setNodeParameter(NodeGraph::NodeKind::MouseProfile, "sens", 2);
        setNodeParameter(NodeGraph::NodeKind::MouseProfile, "pitch", 0.03);
        setNodeParameter(NodeGraph::NodeKind::MouseProfile, "fov_y", 80);
        auto state = std::make_shared<FakeState>();
        state->blockMoves = true;
        state->blockAtMove = 8;
        FakeInput device(state);
        auto mouse = makeMouse(&device);
        const auto since = Clock::now();
        bool moved = false;
        {
            MouseLoop loop(*mouse);
            {
                std::unique_lock<std::mutex> lock(state->mutex);
                moved = state->cv.wait_for(lock, 2s, [&] { return state->moves == state->blockAtMove; });
            }
            shouldExit = true;
            unblock(state);
        }
        const auto label = "Stabilization strength " + std::to_string(strength);
        require(moved, (label + " produced no sustained movement").c_str());
        int total = 0;
        bool sentFraction = false;
        for (const auto& [dx, dy] : state->movements)
        {
            require(dx == 0 && (dy == static_cast<int>(std::floor(strength)) ||
                dy == static_cast<int>(std::ceil(strength))),
                (label + " produced an unexpected device step").c_str());
            sentFraction = sentFraction || dy > strength;
            total += dy;
        }
        if (strength != std::floor(strength))
            require(sentFraction, (label + " lost its fractional counts").c_str());
        require(std::abs(mouse->getMotionCompensationSince(since).second - total * 2 * 0.03 * 320 / 80) < 1e-9,
            (label + " recorded feedback for unsent fractional movement").c_str());
    }
}

void editorCaptureReleasesAndBlocksInput()
{
    resetFixture();
    auto state=std::make_shared<FakeState>();FakeInput device(state);auto mouse=makeMouse(&device);
    MouseLoop loop(*mouse);publishObject();
    waitFor(state,[&]{return state->downs==1;},"Input capture fixture did not press");
    editorInputCaptured=true;detectionBuffer.cv.notify_all();
    waitFor(state,[&]{return state->ups==1;},"Opening the editor must release the held button");
    Triggering=true;zooming=true;setNodeParameter(NodeGraph::NodeKind::StabilizationEnabled,"enabled",1);
    setNodeParameter(NodeGraph::NodeKind::StabilizationStrength,"strength",3);
    publishObject();mouse->dispatchGraphMovement(NodeGraph::Movement{{{7,0}}});mouse->pressMouse();
    std::unique_lock<std::mutex> lock(state->mutex);const int moves=state->moves;
    require(!state->cv.wait_for(lock,25ms,[&]{return state->moves>moves||state->downs>1;}),
        "Editor gestures must not trigger tracking, Stabilization, queued movement or button presses");
    require(!graphtrackingActive.load(),"The editor must clear active control state");
    lock.unlock();Triggering=false;zooming=false;editorInputCaptured=false;publishObject();
    waitFor(state,[&]{return state->downs==2;},"Control must resume after the editor releases input");
}
void drawingSamplesLatestMotionWhileEditorOwnsInput()
{
    resetFixture();using namespace NodeGraph;
    auto workspace=service().workspace();for(auto& graph:workspace.graphs){graph.nodes.clear();graph.links.clear();graph.groups.clear();graph.ties.clear();}
    auto& graph=workspace.graphs[0];graph.nodes={defaultNode(NodeKind::Detections,1),defaultNode(NodeKind::ChooseObject,2),defaultNode(NodeKind::ObjectPosition,3),
        defaultNode(NodeKind::MotionEstimate,4),defaultNode(NodeKind::MotionVelocity,5),defaultNode(NodeKind::DrawPoint,6),defaultNode(NodeKind::RenderDrawing,7)};
    graph.nodes[3].parameters["kalman_enabled"]=1;graph.nodes[3].parameters["kalman_warmup_frames"]=0;graph.nodes[6].parameters["game_overlay_max_fps"]=30;
    graph.links={{1,0,2,0},{2,0,3,0},{3,0,4,0},{4,0,5,0},{5,0,6,1},{6,0,7,1}};
    std::string error;require(service().publish(workspace,error),error.c_str());editorInputCaptured=true;
    auto state=std::make_shared<FakeState>();FakeInput device(state);auto mouse=makeMouse(&device);MouseLoop loop(*mouse);publishObject();
    {
        std::unique_lock<std::mutex> lock(NodeVision::drawingMutex);
        require(NodeVision::drawingChanged.wait_for(lock,2s,[]{return NodeVision::drawingCalls>=1;}),"Opening the editor stopped the graph drawing worker");
    }
    require(detectionBuffer.setForGeneration(detectionBuffer.currentGeneration(),{cv::Rect(180,120,40,80)},{0},{0.9f},Clock::now()),"Drawing observation was rejected");
    {
        std::unique_lock<std::mutex> lock(NodeVision::drawingMutex);
        require(NodeVision::drawingChanged.wait_for(lock,2s,[]{return NodeVision::drawingCalls>=2;}),"Throttled drawing did not refresh");
        require(NodeVision::testDrawing&&NodeVision::testDrawing->commands[0].from.x>0,"A drawing sampled after frame arrival failed to update estimated velocity");
    }
    std::lock_guard<std::mutex> lock(state->mutex);require(state->moves==0&&state->downs==0,"Visual drawing injected physical controls while editing");
}

void explicitScopeNodeControlsTriggering()
{
    resetFixture();
    auto workspace = NodeGraph::service().workspace();
    auto& graph = workspace.graphs[static_cast<std::size_t>(NodeGraph::GraphKind::AutoTrigger)];
    int scopeId = 0;
    for (auto& node : graph.nodes)
    {
        if (node.kind == NodeGraph::NodeKind::BoxContainsPoint)
        {
            scopeId = node.id;
            node.kind = NodeGraph::NodeKind::Boolean;
            node.value = 1.0;
            node.parameters.clear();node.textParameters.clear();
        }
    }
    require(scopeId != 0, "Starter graph needs explicit scope check");
    graph.links.erase(std::remove_if(graph.links.begin(), graph.links.end(),
        [scopeId](const NodeGraph::Link& link) { return link.toNode == scopeId; }), graph.links.end());
    std::string error;
    require(NodeGraph::service().publish(workspace, error), "Explicit scope bypass graph must compile");
    auto state = std::make_shared<FakeState>();
    FakeInput device(state);
    auto mouse = makeMouse(&device);
    MouseLoop loop(*mouse);
    require(detectionBuffer.setForGeneration(detectionBuffer.currentGeneration(),
        { cv::Rect(220, 120, 40, 80) }, { 0 }, { 0.9f }, Clock::now()),
        "Scope graph Object must be accepted");
    waitFor(state, [&] { return state->downs == 1; },
        "Replacing ScopeCheck must remove the scope condition instead of retaining a hidden gate");
}

void graphApplyDoesNotResurrectExpiredObject()
{
    resetFixture();
    auto state = std::make_shared<FakeState>();
    FakeInput device(state);
    auto mouse = makeMouse(&device);
    MouseLoop loop(*mouse);
    publishObject();
    waitFor(state, [&] { return state->downs == 1; }, "Starter graph did not press before expiry");
    waitFor(state, [&] { return state->ups == 1; }, "Stale Object must release Triggering");
    std::string error;
    require(NodeGraph::service().publish(NodeGraph::service().workspace(), error), "Reapplying graph must compile");
    std::unique_lock<std::mutex> lock(state->mutex);
    require(!state->cv.wait_for(lock, 15ms, [&] { return state->downs > 1; }),
        "Reapplying graph must not relabel old detections as current Objects");
}

void modularPredictionMatchesOriginalFilter()
{
    using namespace NodeGraph;
    for(bool enabled:{false,true})for(int warmup:{0,2,20})for(double damping:{0.0,0.08,3.0})
    {
        resetFixture();captureFps=60;auto mouse=makeMouse(nullptr);
        Workspace original;for(std::size_t g=0;g<GraphCount;++g)original.graphs[g].kind=static_cast<GraphKind>(g);
        auto& graph=original.graphs[0];
        for(auto entry:std::vector<std::pair<int,NodeKind>>{{1,NodeKind::Boolean},{2,NodeKind::Center},{3,NodeKind::Prediction},{4,NodeKind::PointX},{5,NodeKind::StabilizationOutput},{6,NodeKind::ZoomHeld}})
            graph.nodes.push_back(defaultNode(entry.second,entry.first));
        auto& prediction=graph.nodes[2];prediction.parameters["lookahead"]=0.1;prediction.parameters["kalman_enabled"]=enabled;
        prediction.parameters["kalman_velocity_damping"]=damping;prediction.parameters["kalman_warmup_frames"]=warmup;
        prediction.parameters["kalman_additional_prediction_ms"]=-80;prediction.parameters["draw_futurePositions"]=1;
        graph.links={{2,0,3,0},{6,0,3,2},{3,0,4,0},{1,0,5,0},{4,0,5,1}};
        const auto pin=[](const char* key){const auto& inputs=definition(NodeKind::Prediction).inputs;for(std::size_t i=0;i<inputs.size();++i)if(inputs[i].defaultParameter&&std::string(inputs[i].defaultParameter)==key)return static_cast<int>(i);throw std::runtime_error("Missing prediction binding");};
        auto lead=defaultNode(NodeKind::Number,7);lead.value=0.1;auto decay=defaultNode(NodeKind::Number,8);decay.value=damping;
        graph.nodes.push_back(lead);graph.nodes.push_back(decay);
        graph.links.push_back({7,0,3,1});graph.links.push_back({8,0,3,pin("kalman_velocity_damping")});graph.links.push_back({1,0,3,pin("draw_futurePositions")});
        std::string text,error;require(serialize(original,text,error),"Cannot serialize the combined prediction fixture");
        text.replace(0,text.find('\n'),"VP_NODE_GRAPH 17");Workspace expanded;
        require(deserialize(text,expanded,error),"An old prediction graph did not expand");
        auto& split=expanded.graphs[0];int estimator=0,position=0;
        for(const auto& node:split.nodes){if(node.kind==NodeKind::MotionEstimate)estimator=node.id;if(node.kind==NodeKind::MotionPosition)position=node.id;}
        split.nodes.push_back(defaultNode(NodeKind::SetMotion,90));split.nodes.push_back(defaultNode(NodeKind::GetMotion,91));split.nodes.push_back(defaultNode(NodeKind::RerouteMotion,92));
        for(auto& link:split.links)if(link.toNode==position&&link.toPort==0)link.fromNode=92;
        split.links.push_back({estimator,0,90,0});split.links.push_back({91,0,92,0});
        Service service;require(service.publish(expanded,error),"Expanded prediction graph did not compile");
        Context context;context.captureFps=60;context.observationDelaySeconds=0.035;
        auto observed=Clock::now();int updates=0;std::vector<Point> trail;
        context.estimateMotion=[&](int key,Point point,const Node& node,bool reset){++updates;return mouse->graphEstimateMotion(key,point,observed,node,reset);};
        context.futureTrail=[&](const MotionData& motion,double seconds,const Node& node){trail.clear();for(int i=1;i<=parameter(node,"prediction_futurePositions");++i)trail.push_back(projectPoint(motion.position,motion.velocity,seconds+i/60.0,motion.damping,motion.futureReady));};
        tracking::trackingKalman2D reference;tracking::trackingKalmanSettings settings;
        settings.enabled=enabled;settings.velocity_damping=damping;settings.warmup_frames=warmup;
        for(int frame=0;frame<24;++frame)
        {
            const double gap=frame==0?0:frame==14?0.7:frame==19?-0.016:0.016;
            observed+=std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(gap));
            context.center={120+frame*1.7,140+std::sin(frame*0.3)*8};context.zoomHeld=frame==8;updates=0;
            reference.setSettings(settings);if(context.zoomHeld||gap<0||gap>0.5)reference.reset();
            const double seconds=0.1+0.035-0.08;
            const auto expected=reference.update(context.center.x,context.center.y,gap>0?std::clamp(gap,1.0/500,0.25):1.0/60,seconds);
            const auto actual=service.evaluate(context);
            require(actual.Stabilization&&updates==1,"Position, velocity and trail advanced the filter more than once per observation");
            require(std::abs(actual.StabilizationStrength-expected.predicted_x)<1e-8,"Modular projection changed Kalman, damping, warmup, delay or reset behavior");
            require(trail.size()==20,"Modular prediction lost future positions");
            for(std::size_t i=0;i<trail.size();++i)
            {const auto point=reference.predict(seconds+(i+1)/60.0);require(std::abs(point.first-trail[i].x)<1e-8&&std::abs(point.second-trail[i].y)<1e-8,"Modular prediction changed the future trail");}
        }
    }
}
void predictionNodesKeepIndependentState()
{
    resetFixture();
    config.kalman_enabled = true;
    config.kalman_process_noise_position = 40.0f;
    config.kalman_process_noise_velocity = 1800.0f;
    config.kalman_measurement_noise = 35.0f;
    config.kalman_velocity_damping = 0.08f;
    config.kalman_max_velocity = 20000.0f;
    config.kalman_warmup_frames = 0;
    config.predictionInterval = 0.1f;
    auto interleaved = makeMouse(nullptr);
    auto isolated = makeMouse(nullptr);
    const auto time = Clock::now();
    auto prediction=NodeGraph::defaultNode(NodeGraph::NodeKind::Prediction,1);
    prediction.parameters["kalman_warmup_frames"]=0;
    prediction.parameters["kalman_velocity_damping"]=0.08;
    prediction.parameters["kalman_compensate_detection_delay"]=0;
    interleaved->graphPredict(1, 100, 160, time,prediction,0.1,false);
    interleaved->graphPredict(2, 700, 160, time,prediction,0.1,false);
    isolated->graphPredict(1, 100, 160, time,prediction,0.1,false);
    isolated->graphPredict(3, 100, 160, time,prediction,0.0,false);
    const auto actual = interleaved->graphPredict(1, 115, 160, time + 16ms,prediction,0.1,false);
    const auto expected = isolated->graphPredict(1, 115, 160, time + 16ms,prediction,0.1,false);
    const auto unprojected = isolated->graphPredict(3, 115, 160, time + 16ms,prediction,0.0,false);
    require(std::abs(actual.first - expected.first) < 0.000001 &&
        std::abs(actual.second - expected.second) < 0.000001,
        "Prediction node filters must not consume another node's observations");
    tracking::trackingKalman2D reference;
    tracking::trackingKalmanSettings settings;
    settings.warmup_frames=0;
    reference.setSettings(settings);
    reference.update(100,160,0.016,0.0);
    const auto projection=reference.update(115,160,0.016,0.1);
    require(projection.predicted_x>projection.estimate_x &&
        std::abs(actual.first-projection.predicted_x)<0.000001 &&
        std::abs(unprojected.first-projection.estimate_x)<0.000001,
        "Configured lookahead must project motion when the optional prediction lead is zero");
}

void nodeProfilesIgnoreGlobalTuning()
{
    resetFixture();
    auto mouse=makeMouse(nullptr);
    auto a=NodeGraph::defaultNode(NodeGraph::NodeKind::MouseDelta,1),b=a;
    a.parameters["sens"]=b.parameters["sens"]=1;
    a.parameters["yaw"]=a.parameters["pitch"]=1;
    b.parameters["yaw"]=b.parameters["pitch"]=0.5;
    const auto first=mouse->graphMouseDelta(240,160,1,{160,160},a);
    const auto second=mouse->graphMouseDelta(240,160,1,{160,160},b);
    require(!first.steps.empty()&&!second.steps.empty()&&second.steps[0].dx>first.steps[0].dx*1.9,
        "Mouse Delta instances must have independent sensitivity");
    config.game_profiles.at("TEST").sens=100;
    config.fovX=1;
    const auto after=mouse->graphMouseDelta(240,160,1,{160,160},a);
    require(after.steps[0].dx==first.steps[0].dx&&after.pixelScaleX==first.pixelScaleX,
        "Node-owned profile must not read later global settings");
}

void cancelingtrackingQueueKeepsOtherWindState()
{
    resetFixture();
    auto mouse=makeMouse(nullptr);
    auto wind=NodeGraph::defaultNode(NodeGraph::NodeKind::WindMotion,1);
    wind.parameters["wind_G"]=0.05;wind.parameters["wind_W"]=0;
    wind.parameters["wind_M"]=10;wind.parameters["wind_D"]=100;
    NodeGraph::Movement input;input.steps.push_back({1,0});
    int moved=0;
    for(int i=0;i<40;++i)
    {
        const auto output=mouse->graphWindMotion(1000002,input,wind);
        for(const auto& step:output.steps)moved+=step.dx;
        // This cancellation happens for an inactive tracking output even while a
        // different graph continues using its own Wind node.
        mouse->clearQueuedMoves();
    }
    require(moved>0,"Canceling the tracking queue must not erase another active Wind node's residual state");
}

void predictionInTriggerBranchSurvivesInactivetracking()
{
    resetFixture();
    using K=NodeGraph::NodeKind;
    auto workspace=NodeGraph::service().workspace();
    workspace.graphs[0].nodes.clear();workspace.graphs[0].links.clear();workspace.graphs[0].groups.clear();
    auto& graph=workspace.graphs[1];graph.nodes.clear();graph.links.clear();graph.groups.clear();
    for(const auto& entry:std::vector<std::pair<int,K>>{{1,K::Detections},{2,K::ObjectNearest},{3,K::ObjectObserved},
        {4,K::trackingPoint},{5,K::Prediction},{6,K::PointX},{7,K::Greater},{8,K::Number},{9,K::AutoTriggerOutput}})
        graph.nodes.push_back(NodeGraph::defaultNode(entry.second,entry.first));
    graph.nodes[4].parameters["kalman_warmup_frames"]=0;
    graph.nodes[4].parameters["kalman_compensate_detection_delay"]=0;
    graph.nodes[4].parameters["lookahead"]=0.2;
    graph.nodes[7].value=1;
    graph.links={{1,0,2,0},{2,0,3,0},{2,0,4,0},{4,0,5,0},{5,0,6,0},{6,0,7,0},{8,0,7,1},{7,0,9,0},{2,0,9,1}};
    std::string error;require(NodeGraph::service().publish(workspace,error),"Trigger prediction graph must compile");
    auto state=std::make_shared<FakeState>();FakeInput input(state);auto mouse=makeMouse(&input);MouseLoop loop(*mouse);
    bool advanced=false;
    for(int frame=0;frame<20&&!advanced;++frame)
    {
        const int x=80+frame*5;
        require(detectionBuffer.setForGeneration(detectionBuffer.currentGeneration(),{cv::Rect(x,120,40,80)},{0},{0.9f},Clock::now()),"Moving observation must publish");
        std::this_thread::sleep_for(20ms);
        const auto telemetry=NodeGraph::service().telemetry();
        double raw=0,predicted=0;bool hasRaw=false,hasPrediction=false;
        for(const auto& sample:telemetry.graphs[1])
        {
            if(sample.nodeId==4&&sample.value.valid){raw=sample.value.point.x;hasRaw=true;}
            if(sample.nodeId==5&&sample.value.valid){predicted=sample.value.point.x;hasPrediction=true;}
        }
        advanced=hasRaw&&hasPrediction&&predicted>raw+1;
    }
    require(advanced,"Prediction used only by Auto Trigger must accumulate state while tracking output is inactive");
    require(!graphtrackingActive.load(),"Trigger-only prediction must not implicitly activate trackinging");
}

void selectionNodesUseTheirOwnFilteredStreams()
{
    resetFixture();
    using K=NodeGraph::NodeKind;
    auto workspace=NodeGraph::service().workspace();
    for(int index=0;index<2;++index)
    {
        auto& graph=workspace.graphs[index];graph.nodes.clear();graph.links.clear();graph.groups.clear();
        for(const auto& entry:std::vector<std::pair<int,K>>{{1,K::Detections},{2,K::FilterClasses},{3,K::ObjectTracker},
            {4,K::Boolean},{5,K::ObjectObserved}}) graph.nodes.push_back(NodeGraph::defaultNode(entry.second,entry.first));
        graph.nodes[1].parameters["class_a"]=index;graph.nodes[1].parameters["class_b_enabled"]=0;
        graph.nodes[3].value=1;
        graph.links={{1,0,2,0},{2,0,3,0},{4,0,3,1},{3,0,5,0}};
        if(index==0)
        {
            for(const auto& entry:std::vector<std::pair<int,K>>{{6,K::trackingPoint},{7,K::MouseDelta},{8,K::Number},{9,K::Center},{10,K::trackingOutput}})
                graph.nodes.push_back(NodeGraph::defaultNode(entry.second,entry.first));
            graph.nodes[7].value=1;
            graph.links.insert(graph.links.end(),{{3,0,6,0},{6,0,7,0},{8,0,7,1},{9,0,7,2},{5,0,10,0},{7,0,10,1}});
        }
        else
        {
            graph.nodes.push_back(NodeGraph::defaultNode(K::AutoTriggerOutput,10));
            graph.links.insert(graph.links.end(),{{5,0,10,0},{3,0,10,1}});
        }
    }
    std::string error;require(NodeGraph::service().publish(workspace,error),"Independent selection graphs must compile");
    auto state=std::make_shared<FakeState>();FakeInput input(state);auto mouse=makeMouse(&input);MouseLoop loop(*mouse);
    bool matched=false;
    for(int frame=0;frame<20&&!matched;++frame)
    {
        require(detectionBuffer.setForGeneration(detectionBuffer.currentGeneration(),
            {cv::Rect(140,120,40,80),cv::Rect(200,120,20,30)},{0,1},{0.25f,0.95f},Clock::now()),"Class-separated detections must publish");
        std::this_thread::sleep_for(10ms);
        const auto telemetry=NodeGraph::service().telemetry();bool first=false,second=false;
        for(const auto& sample:telemetry.graphs[0])if(sample.nodeId==3&&sample.value.valid)
            first=sample.value.Object.valid&&sample.value.Object.classId==0&&std::abs(sample.value.Object.confidence-0.25)<0.001;
        for(const auto& sample:telemetry.graphs[1])if(sample.nodeId==3&&sample.value.valid)
            second=sample.value.Object.valid&&sample.value.Object.classId==1&&std::abs(sample.value.Object.confidence-0.95)<0.001;
        matched=first&&second;
    }
    require(matched,"Each selection node must consume its own filtered list, class and confidence");
}
void trackingSmoothingAndDeadzoneApplyToSelectedPoints()
{
    resetFixture();
    using K=NodeGraph::NodeKind;
    auto workspace=NodeGraph::service().workspace();
    auto& graph=workspace.graphs[1];graph.nodes.clear();graph.links.clear();graph.groups.clear();
    for(const auto& entry:std::vector<std::pair<int,K>>{{1,K::Detections},{2,K::ObjectTracker},
        {3,K::Boolean},{4,K::ObjectObserved},{5,K::AutoTriggerOutput}})
        graph.nodes.push_back(NodeGraph::defaultNode(entry.second,entry.first));
    graph.nodes[2].value=1;
    graph.nodes[1].parameters["tracking_smoothing"]=3.0;
    graph.nodes[1].parameters["target_deadzone"]=20.0;
    graph.links={{1,0,2,0},{3,0,2,1},{2,0,4,0},{4,0,5,0},{2,0,5,1}};
    std::string error;require(NodeGraph::service().publish(workspace,error),error.c_str());

    auto state=std::make_shared<FakeState>();FakeInput input(state);auto mouse=makeMouse(&input);
    auto readPoint=[&](int boxX) {
        require(detectionBuffer.setForGeneration(detectionBuffer.currentGeneration(),
            {cv::Rect(boxX,140,20,40)},{0},{0.9f},Clock::now()),"Tracking test detection must publish");
        int version;
        {std::lock_guard<std::mutex> lock(detectionBuffer.mutex);version=detectionBuffer.version;}
        const auto deadline=Clock::now()+2s;
        while(Clock::now()<deadline)
        {
            const auto telemetry=NodeGraph::service().telemetry();
            bool received=false;
            for(const auto& sample:telemetry.graphs[1])
                if(sample.nodeId==1&&sample.value.valid&&sample.value.detections&&
                    sample.value.detections->version==version)received=true;
            if(received)
                for(const auto& sample:telemetry.graphs[1])
                    if(sample.nodeId==2&&sample.value.valid&&sample.value.Object.valid&&sample.value.Object.observed)
                        return sample.value.Object.point;
            std::this_thread::sleep_for(5ms);
        }
        throw std::runtime_error("Tracking test selection did not update");
    };
    {
        MouseLoop loop(*mouse);
        const auto initial=readPoint(100);
        require(std::abs(initial.x-110.0)<0.01,"Initial target point was changed unexpectedly");
        const auto smoothed=readPoint(120);
        require(std::abs(smoothed.x-115.0)<1.0,"Tracking smoothing did not damp the frame-to-frame target delta");
        const auto deadzoned=readPoint(150);
        require(std::abs(deadzoned.x-160.0)<0.01&&std::abs(deadzoned.y-160.0)<0.01,
            "Target deadzone did not suppress correction at the capture center");
    }
}
void trackingControllerGatesAndDecelerates()
{
    auto mouse=makeMouse(nullptr);
    auto node=NodeGraph::defaultNode(NodeGraph::NodeKind::MouseDelta,1);
    node.parameters["fov_x"]=90;node.parameters["fov_y"]=90;
    node.parameters["sens"]=1;node.parameters["yaw"]=1;node.parameters["pitch"]=1;
    node.parameters["action_zone_width"]=300;node.parameters["action_zone_height"]=300;
    node.parameters["deceleration_radius_px"]=80;node.parameters["deceleration_curve"]=1.8;
    node.parameters["inner_deadzone_px"]=5;node.parameters["outer_deadzone_px"]=10;
    const NodeGraph::Point center{160,160};
    require(mouse->graphMouseDelta(311,160,1,center,node).steps.empty(),
        "Targets outside the action zone generated movement");
    const auto nearMovement=mouse->graphMouseDelta(210,160,1,center,node);
    require(!nearMovement.steps.empty(),"Targets inside the action zone did not generate movement");
    require(std::hypot(nearMovement.preciseCounts.x*nearMovement.pixelScaleX,
        nearMovement.preciseCounts.y*nearMovement.pixelScaleY)<=50.001,
        "Near-target deceleration exceeded the remaining error distance");
    require(mouse->graphMouseDelta(164,160,1,center,node).steps.empty(),
        "Inner lock deadzone did not stop movement");
    require(mouse->graphMouseDelta(168,160,1,center,node).steps.empty(),
        "Deadzone lock was released before the outer threshold");
    require(!mouse->graphMouseDelta(171,160,1,center,node).steps.empty(),
        "Deadzone lock was not released beyond the outer threshold");
}
void applicationReloadPreservesGraphSettings()
{
    resetFixture();Config current=config;current.capture_method="duplication_api";current.ai_model="graph.onnx";current.capture_fps=91;current.arduino_port="COM4";
    const auto path=std::filesystem::temp_directory_path()/("vp_app_reload_"+std::to_string(Clock::now().time_since_epoch().count())+".ini");
    struct Cleanup{std::filesystem::path path;~Cleanup(){std::error_code error;std::filesystem::remove(path,error);}} cleanup{path};
    {std::ofstream file(path);file<<"capture_method = udp_capture\ndetection_resolution = 640\ncapture_fps = 30\nai_model = unrelated.onnx\nfovX = 120\ntracking_smoothing = 3.5\ntarget_deadzone = 4.5\ntarget_switch_delay_ms = 350\naction_zone_width = 275\naction_zone_height = 260\ndeceleration_radius_px = 125\ndeceleration_curve = 2.2\ninner_deadzone_px = 6\nouter_deadzone_px = 12\nfixed_input_size = false\narduino_port = COM99\ninput_method = ARDUINO\nbutton_exit = F10\nlocal_mcp_enabled = false\n[Games]\nOTHER = 10,0.05,0.05\n";}
    const auto previous=current;require(current.reloadApplicationSettings(path.string()),"Application reload failed");
    require(current.capture_method=="duplication_api"&&current.detection_resolution==320&&current.capture_fps==91&&current.ai_model=="graph.onnx"&&current.fovX==previous.fovX,"Reload imported old INI values into graph-owned runtime settings");
    require(current.arduino_port=="COM99"&&current.button_exit==std::vector<std::string>{"F10"}&&!current.sameInputDeviceSettings(previous),"Application reload lost device/hotkey changes");
    require(current.tracking_smoothing==3.5f&&current.target_deadzone==4.5f&&current.target_switch_delay_ms==350,
        "Tracking control values were not reloaded from config.ini");
    require(current.action_zone_width==275&&current.action_zone_height==260&&
        current.deceleration_radius_px==125&&current.deceleration_curve==2.2f&&
        current.inner_deadzone_px==6&&current.outer_deadzone_px==12&&!current.fixed_input_size,
        "Tracking controller and fixed-input settings were not reloaded");
    require(!current.local_mcp_enabled,"Application reload re-enabled disabled MCP access");
    auto uiOnly=current;uiOnly.overlay_opacity=252;require(uiOnly.sameInputDeviceSettings(current),"An appearance change requires a device reconnect");
    current.makcu_firmware="Medius";
    {std::ofstream file(path);file<<"makcu_firmware = standard\n";}
    auto firmwareOnly=current;
    require(firmwareOnly.reloadApplicationSettings(path.string()),"Firmware settings reload failed");
    require(firmwareOnly.makcu_firmware=="standard","Firmware setting was not reloaded");
    auto firmwareChanged=current;firmwareChanged.makcu_firmware="standard";
    require(!firmwareChanged.sameInputDeviceSettings(current),"Firmware change must trigger a device reconnect");
}
void trackerSwitchDelayUsesElapsedTime()
{
    ObjectSelectionSettings settings;
    settings.filterClasses=false;settings.preferHead=false;settings.mergeHeadBody=false;settings.applyOffsets=false;
    settings.targetSwitchDelayMs=100;
    MultiObjectTracker tracker;
    const auto start=Clock::now();
    const std::vector<cv::Rect> firstTarget{cv::Rect(20,140,20,40)};
    const std::vector<int> firstClass{0};
    tracker.update(firstTarget,firstClass,320,320,false,true,settings,{},start);
    const int original=tracker.getLockedTrackId();
    require(original>0,"Tracker did not acquire its initial target");

    const std::vector<cv::Rect> bothTargets{cv::Rect(20,140,20,40),cv::Rect(140,140,20,40)};
    const std::vector<int> bothClasses{0,0};
    tracker.update(bothTargets,bothClasses,320,320,false,true,settings,{},start+10ms);
    require(tracker.getLockedTrackId()==original,"Closer candidate bypassed switch delay");
    tracker.update(bothTargets,bothClasses,320,320,false,true,settings,{},start+50ms);
    require(tracker.getLockedTrackId()==original,"Closer candidate switched before its delay elapsed");
    tracker.update(bothTargets,bothClasses,320,320,false,true,settings,{},start+111ms);
    require(tracker.getLockedTrackId()!=original,"Closer candidate did not switch after its delay elapsed");

    tracker.reset();
    tracker.update(firstTarget,firstClass,320,320,false,true,settings,{},start);
    const int disappearing=tracker.getLockedTrackId();
    tracker.update({}, {},320,320,false,true,settings,{},start+50ms);
    require(tracker.getLockedTrackId()==disappearing,"Missing target was released before the delay");
    tracker.update({}, {},320,320,false,true,settings,{},start+151ms);
    require(tracker.getLockedTrackId()==-1,"Missing target remained locked past the delay");

    tracker.reset();
    tracker.update(firstTarget,firstClass,320,320,false,true,settings,{},start);
    const int returning=tracker.getLockedTrackId();
    tracker.update({}, {},320,320,false,true,settings,{},start+50ms);
    tracker.update(firstTarget,firstClass,320,320,false,true,settings,{},start+100ms);
    tracker.update({}, {},320,320,false,true,settings,{},start+149ms);
    require(tracker.getLockedTrackId()==returning,"Returning target did not reset the loss timer");
    tracker.update({}, {},320,320,false,true,settings,{},start+251ms);
    require(tracker.getLockedTrackId()==-1,"Reset loss timer did not expire after the full delay");
}
void trackerConfidenceHysteresisRetainsOnlyTheLockedTrack()
{
    ObjectSelectionSettings settings;
    settings.filterClasses=false;settings.preferHead=false;settings.mergeHeadBody=false;settings.applyOffsets=false;
    settings.confidenceThreshold=0.6;settings.stickyLock=100;
    MultiObjectTracker tracker;
    const auto now=Clock::now();
    const std::vector<cv::Rect> initial{cv::Rect(20,140,20,40)};
    const std::vector<int> classes{0};
    tracker.update(initial,classes,320,320,false,true,settings,{0.8f},now);
    const int locked=tracker.getLockedTrackId();
    require(locked>0,"High-confidence target was not acquired");
    const std::vector<cv::Rect> candidates{cv::Rect(20,140,20,40),cv::Rect(180,140,20,40)};
    tracker.update(candidates,{0,0},320,320,false,true,settings,{0.4f,0.4f},now+16ms);
    LockedObjectInfo info;
    require(tracker.getLockedObject(info)&&info.trackId==locked&&info.observedThisFrame&&
        tracker.getDebugTracks().size()==1,
        "Sticky retention did not preserve the low-confidence lock while rejecting a new target");
    settings.stickyLock=0;
    tracker.update(candidates,{0,0},320,320,false,true,settings,{0.4f,0.4f},now+32ms);
    require(tracker.getLockedObject(info)&&info.trackId==locked&&!info.observedThisFrame,
        "Zero sticky lock incorrectly retained a below-threshold observation");
}
void physicalKeyNodesRejectInjectedMouseButtons()
{
    struct Physical final:IMouseInput
    {
        bool left=false,f6=false;const char* name()const override{return "FAKE";}bool isOpen()const override{return true;}
        bool move(int,int)override{return true;}bool leftDown()override{return true;}bool leftUp()override{return true;}
        bool hasPhysicalButtonState()const override{return true;}
        bool keyPressed(const std::string& name)override{return name=="LeftMouseButton"?left:name=="F6"&&f6;}
    } input;
    require(!GraphInput::resolveKey(VK_LBUTTON,&input,true),"An injected mouse press feeds back into a physical key node");
    input.left=true;require(GraphInput::resolveKey(VK_LBUTTON,&input,false),"Key nodes do not read physical device buttons");
    input.f6=true;require(GraphInput::resolveKey(VK_F6,&input,false)&&GraphInput::resolveKey(VK_F7,&input,true),"Device keyboard input or Win32 fallback was lost");
    require(!GraphInput::resolveKey(0,&input,true)&&!GraphInput::resolveKey(256,&input,true),"Invalid virtual keys were accepted");
    editorInputCaptured=true;require(!GraphInput::keyDown(VK_LBUTTON),"Key nodes bypass menu input capture");editorInputCaptured=false;
}

}

int main()
{
    const std::pair<const char*, std::function<void()>> tests[] = {
        { "tracker switch delay uses elapsed time", trackerSwitchDelayUsesElapsedTime },
        { "tracker confidence hysteresis", trackerConfidenceHysteresisRetainsOnlyTheLockedTrack },
        { "tracking smoothing and deadzone", trackingSmoothingAndDeadzoneApplyToSelectedPoints },
        { "action zone and progressive deceleration", trackingControllerGatesAndDecelerates },
        { "application reload preserves graph settings", applicationReloadPreservesGraphSettings },
        { "physical key nodes reject synthetic feedback", physicalKeyNodesRejectInjectedMouseButtons },
        { "idle stop and device lifetime", idleStopAndDeviceLifetime },
        { "stop discards backlog", stopDiscardsBacklog },
        { "device switch releases button", deviceSwitchReleasesOldButton },
        { "capture geometry uses node tuning", captureGeometryUsesOnlyNodeTuning },
        { "split mouse conversion preserves precision", splitMouseConversionMatchesCombined },
        { "X/Y ratio scales vertical movement", xyRatioScalesOnlyVerticalMovement },
        { "configuration profiles persist independently", configProfilesPersistIndependently },
        { "motion feedback uses graph calibration", motionFeedbackUsesOnlyGraphCalibration },
        { "auto-Trigger hold and disable", autoTriggerHoldsThenReleasesWhenDisabled },
        { "loop exit releases button", loopExitReleasesButton },
        { "pause rejects late inference", pauseRejectsLateResultsAndReleasesButton },
        { "explicit pause is idempotent", explicitPauseIsIdempotent },
        { "pause/resume cancels queued moves", pauseResumeInvalidatesQueuedMoves },
        { "publication independent of slow input", publicationDoesNotWaitForSlowInput },
        { "graph output releases button", graphOutputReleasesButton },
        { "disconnecting output releases button", disconnectingOutputReleasesButton },
        { "deleting output releases button", deletingOutputReleasesButton },
        { "bypassing output releases button", bypassingOutputReleasesButton },
        { "layout-only graph edit keeps held output", layoutOnlyEditKeepsHeldButton },
        { "graph coordinates drive movement", graphCoordinatesDriveMovement },
        { "Stabilization graph without Object", StabilizationGraphWorksWithoutObject },
        { "fractional Stabilization movement and feedback", fractionalStabilizationPreservesMovementAndFeedback },
        { "editor capture releases and blocks input", editorCaptureReleasesAndBlocksInput },
        { "drawing samples latest motion while editing", drawingSamplesLatestMotionWhileEditorOwnsInput },
        { "explicit scope node controls Triggering", explicitScopeNodeControlsTriggering },
        { "graph apply keeps expired Object invalid", graphApplyDoesNotResurrectExpiredObject },
        { "prediction nodes keep independent state", predictionNodesKeepIndependentState }
        ,{ "modular prediction preserves original filter", modularPredictionMatchesOriginalFilter }
        ,{ "node profiles ignore global tuning", nodeProfilesIgnoreGlobalTuning }
        ,{ "queue cancel keeps other wind state", cancelingtrackingQueueKeepsOtherWindState }
        ,{ "Trigger prediction survives inactive tracking", predictionInTriggerBranchSurvivesInactivetracking }
        ,{ "selection nodes use filtered streams", selectionNodesUseTheirOwnFilteredStreams }
    };
    try
    {
        for (const auto& test : tests)
        {
            test.second();
            std::cout << "PASS: " << test.first << '\n';
        }
        return 0;
    }
    catch (const std::exception& error)
    {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
}
