#pragma once

#include <array>
#include <initializer_list>

struct CaptureMode
{
    int width;
    int height;
    int fps;
    int fourcc;
};

template <typename TryIndex>
bool TryCaptureIndices(int directShow, int mediaFoundation, TryIndex tryIndex)
{
    for (const int backend : {directShow, mediaFoundation})
        for (int index = 0; index <= 5; ++index)
            if (tryIndex(backend, index))
                return true;
    return false;
}

template <typename TryMode>
bool TryCaptureModes(int width, int height, int fps, bool autoResolution,
                     const std::array<int, 3>& formats, TryMode tryMode)
{
    const auto tryResolution = [&](int w, int h, int rate)
    {
        for (const int format : formats)
            if (tryMode(CaptureMode{w, h, rate, format}))
                return true;
        return false;
    };

    if (tryResolution(width, height, fps))
        return true;

    const bool try720p = fps >= 100 && (width >= 1920 || autoResolution);
    if (try720p && tryResolution(1280, 720, fps))
        return true;

    if (fps >= 100)
    {
        if (tryResolution(width, height, 60))
            return true;
        if (try720p && tryResolution(1280, 720, 60))
            return true;
    }
    return false;
}
