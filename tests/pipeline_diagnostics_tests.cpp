#include "capture/capture_backoff.h"
#include "capture/capture_mode_policy.h"

#include <array>
#include <iostream>
#include <stdexcept>
#include <utility>
#include <vector>

int main()
{
    CaptureRetryBackoff backoff;
    constexpr std::array<int, 5> expected{250, 500, 1000, 2000, 4000};
    for (const int delay : expected)
        if (backoff.recordFailure() != delay)
            throw std::runtime_error("Capture retry backoff progression is incorrect");
    if (backoff.recordFailure() != 4000)
        throw std::runtime_error("Capture retry backoff exceeded its maximum");
    backoff.reset();
    if (backoff.currentDelayMs() != 0 || backoff.recordFailure() != 250)
        throw std::runtime_error("Capture retry backoff did not reset after success");

    std::vector<std::pair<int, int>> indices;
    const bool opened = TryCaptureIndices(1, 2, [&](int backend, int index)
    {
        indices.emplace_back(backend, index);
        return backend == 2 && index == 2;
    });
    if (!opened || indices.size() != 9 || indices.front() != std::make_pair(1, 0) ||
        indices[5] != std::make_pair(1, 5) || indices.back() != std::make_pair(2, 2))
        throw std::runtime_error("Capture index fallback order is incorrect");
    indices.clear();
    if (TryCaptureIndices(1, 2, [&](int backend, int index)
        { indices.emplace_back(backend, index); return false; }) || indices.size() != 12)
        throw std::runtime_error("Capture index fallback did not exhaust both backends");

    std::vector<CaptureMode> attempts;
    const std::array<int, 3> formats{1, 2, 3};
    if (!TryCaptureModes(1920, 1080, 120, false, formats, [&](CaptureMode mode)
        {
            attempts.push_back(mode);
            return mode.fps == 60 && mode.fourcc == 1;
        }) || attempts.size() != 7 || attempts[3].width != 1280 ||
        attempts.back().width != 1920 || attempts.back().fps != 60)
        throw std::runtime_error("Capture mode fallback order is incorrect");
    attempts.clear();
    if (TryCaptureModes(1280, 720, 30, false, formats, [&](CaptureMode mode)
        { attempts.push_back(mode); return false; }) || attempts.size() != 3)
        throw std::runtime_error("Capture mode fallback changed a low FPS request");
    attempts.clear();
    if (!TryCaptureModes(1280, 720, 120, false, formats, [&](CaptureMode mode)
        { attempts.push_back(mode); return mode.fourcc == 2; }) ||
        attempts.size() != 2 || attempts.back().fps != 120)
        throw std::runtime_error("Capture format fallback did not preserve the requested FPS");
    std::cout << "Pipeline diagnostics tests passed\n";
    return 0;
}
