#pragma once

#include <atomic>
#include <mutex>
#include <thread>
#include <vector>

#include "trackerTarget.h"

class MouseThread;
class Game_overlay;

extern Game_overlay* gameOverlayPtr;
extern std::thread gameOverlayThread;
extern std::atomic<bool> gameOverlayShouldExit;

extern std::mutex g_trackerDebugMutex;
extern std::vector<TrackDebugInfo> g_trackerDebugTracks;
extern int g_trackerLockedId;
extern std::atomic<double> g_inferenceFps;
extern std::atomic<double> g_endToEndLatencyMs;
extern std::atomic<double> g_captureStageMs;
extern std::atomic<double> g_trackingStageMs;
extern std::atomic<int> g_trackingTelemetryState;

void mouseThreadFunction(MouseThread& mouseThread);
void gameOverlayRenderLoop();
