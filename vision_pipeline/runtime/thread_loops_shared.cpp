#include "runtime/thread_loops.h"
#include "Game_overlay.h"
#include "runtime/input_state.h"

Game_overlay* gameOverlayPtr = nullptr;
std::thread gameOverlayThread;
std::atomic<bool> gameOverlayShouldExit(false);

std::mutex g_trackerDebugMutex;
std::vector<TrackDebugInfo> g_trackerDebugTracks;
int g_trackerLockedId = -1;
std::atomic<double> g_inferenceFps{0.0};
std::atomic<double> g_endToEndLatencyMs{0.0};
std::atomic<double> g_captureStageMs{0.0};
std::atomic<double> g_trackingStageMs{0.0};
std::atomic<int> g_trackingTelemetryState{0};
std::atomic<int> activeConfigProfile{1};
std::atomic<bool> overlayWantTextInput{false};
