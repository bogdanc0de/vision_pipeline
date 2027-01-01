#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define _WINSOCKAPI_
#include <winsock2.h>
#include <Windows.h>
#include <dshow.h>
#include <mfapi.h>
#include <mfidl.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <iostream>
#include <iterator>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>

#include "virtual_camera.h"
#include "capture_mode_policy.h"
#include "other_tools.h"

#pragma comment(lib, "strmiids.lib")
#pragma comment(lib, "mf.lib")
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfuuid.lib")

namespace
{
inline int even(int v) { return (v % 2 == 0) ? v : v + 1; }

struct CameraCandidate
{
    std::string displayName;
    std::string deviceName;
    int index = -1;
    int backend = cv::CAP_ANY;
};

std::mutex& CameraCacheMutex()
{
    static std::mutex m;
    return m;
}

std::vector<CameraCandidate>& CameraCandidateCache()
{
    static std::vector<CameraCandidate> cache;
    return cache;
}

std::vector<std::string>& CameraNameCache()
{
    static std::vector<std::string> cache;
    return cache;
}

std::string BackendToString(int backend)
{
    if (backend == cv::CAP_DSHOW)
        return "DSHOW";
    if (backend == cv::CAP_MSMF)
        return "MSMF";
    return "ANY";
}

std::vector<CameraCandidate> EnumerateMediaFoundationCandidates()
{
    std::vector<CameraCandidate> out;
    if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_FULL)))
        return out;

    IMFAttributes* attributes = nullptr;
    IMFActivate** devices = nullptr;
    UINT32 deviceCount = 0;
    HRESULT hr = MFCreateAttributes(&attributes, 1);
    if (SUCCEEDED(hr))
    {
        hr = attributes->SetGUID(
            MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
            MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
    }
    if (SUCCEEDED(hr))
        hr = MFEnumDeviceSources(attributes, &devices, &deviceCount);

    if (SUCCEEDED(hr))
    {
        out.reserve(deviceCount);
        for (UINT32 i = 0; i < deviceCount; ++i)
        {
            WCHAR* friendlyName = nullptr;
            UINT32 nameLength = 0;
            std::string name = "MSMF Camera " + std::to_string(i);
            if (SUCCEEDED(devices[i]->GetAllocatedString(
                    MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME,
                    &friendlyName,
                    &nameLength)) &&
                friendlyName)
            {
                const std::string converted = WideToUtf8(friendlyName);
                if (!converted.empty())
                    name = converted;
                CoTaskMemFree(friendlyName);
            }

            CameraCandidate candidate;
            candidate.displayName = OtherTools::TrimAscii(name);
            candidate.index = static_cast<int>(i);
            candidate.backend = cv::CAP_MSMF;
            out.push_back(std::move(candidate));
        }
    }

    if (devices)
    {
        for (UINT32 i = 0; i < deviceCount; ++i)
            devices[i]->Release();
        CoTaskMemFree(devices);
    }
    if (attributes)
        attributes->Release();
    MFShutdown();
    return out;
}

std::vector<CameraCandidate> EnumerateDirectShowCandidates()
{
    std::vector<CameraCandidate> out;

    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool shouldUninit = SUCCEEDED(hrCo);
    if (FAILED(hrCo) && hrCo != RPC_E_CHANGED_MODE)
        return out;

    ICreateDevEnum* devEnum = nullptr;
    IEnumMoniker* enumMoniker = nullptr;

    HRESULT hr = CoCreateInstance(
        CLSID_SystemDeviceEnum,
        nullptr,
        CLSCTX_INPROC_SERVER,
        IID_ICreateDevEnum,
        reinterpret_cast<void**>(&devEnum)
    );

    if (SUCCEEDED(hr) && devEnum)
        hr = devEnum->CreateClassEnumerator(CLSID_VideoInputDeviceCategory, &enumMoniker, 0);

    if (hr == S_OK && enumMoniker)
    {
        IMoniker* moniker = nullptr;
        ULONG fetched = 0;
        int index = 0;

        while (enumMoniker->Next(1, &moniker, &fetched) == S_OK)
        {
            std::string name = "Camera " + std::to_string(index);

            IPropertyBag* propBag = nullptr;
            if (SUCCEEDED(moniker->BindToStorage(0, 0, IID_IPropertyBag, reinterpret_cast<void**>(&propBag))) && propBag)
            {
                VARIANT varName;
                VariantInit(&varName);

                bool gotName = false;
                if (SUCCEEDED(propBag->Read(L"FriendlyName", &varName, 0)) && varName.vt == VT_BSTR && varName.bstrVal)
                {
                    name = WideToUtf8(varName.bstrVal);
                    gotName = !name.empty();
                }
                VariantClear(&varName);

                if (!gotName)
                {
                    VARIANT varDesc;
                    VariantInit(&varDesc);
                    if (SUCCEEDED(propBag->Read(L"Description", &varDesc, 0)) && varDesc.vt == VT_BSTR && varDesc.bstrVal)
                    {
                        std::string desc = WideToUtf8(varDesc.bstrVal);
                        if (!desc.empty())
                            name = std::move(desc);
                    }
                    VariantClear(&varDesc);
                }

                propBag->Release();
            }

            moniker->Release();
            moniker = nullptr;

            name = OtherTools::TrimAscii(name);
            if (name.empty())
                name = "Camera " + std::to_string(index);

            CameraCandidate c;
            c.displayName = std::move(name);
            c.index = index;
            c.backend = cv::CAP_DSHOW;
            out.push_back(std::move(c));
            ++index;
        }
    }

    if (enumMoniker)
        enumMoniker->Release();
    if (devEnum)
        devEnum->Release();

    if (shouldUninit)
        CoUninitialize();

    return out;
}

std::vector<CameraCandidate> EnumerateCameraCandidates()
{
    std::vector<CameraCandidate> out = EnumerateDirectShowCandidates();
    auto mediaFoundationCandidates = EnumerateMediaFoundationCandidates();
    out.insert(
        out.end(),
        std::make_move_iterator(mediaFoundationCandidates.begin()),
        std::make_move_iterator(mediaFoundationCandidates.end()));

    for (auto& candidate : out)
    {
        candidate.deviceName = candidate.displayName;
        candidate.displayName += " [" + BackendToString(candidate.backend) +
            " #" + std::to_string(candidate.index) + "]";
    }
    return out;
}

std::vector<CameraCandidate> GetCameraCandidates(bool forceRescan)
{
    std::lock_guard<std::mutex> lock(CameraCacheMutex());

    auto& candidateCache = CameraCandidateCache();
    auto& nameCache = CameraNameCache();
    if (forceRescan || candidateCache.empty())
    {
        candidateCache = EnumerateCameraCandidates();
        nameCache.clear();
        nameCache.reserve(candidateCache.size());
        for (const auto& c : candidateCache)
            nameCache.push_back(c.displayName);
    }

    return candidateCache;
}

int ScoreAutoCameraChoice(const CameraCandidate& c)
{
    const std::string n = OtherTools::ToLowerAscii(c.displayName);
    int score = 0;

    if (n.find("obs virtual camera") != std::string::npos)
        score += 300;
    else if (n.find("obs-camera") != std::string::npos)
        score += 260;
    else if (n.find("obs") != std::string::npos)
        score += 180;

    if (n.find("virtual") != std::string::npos)
        score += 80;

    if (c.backend == cv::CAP_DSHOW)
        score += 500;

    return score;
}

int FindExactNameMatch(const std::vector<CameraCandidate>& candidates, const std::string& requestedName)
{
    const std::string key = OtherTools::ToLowerAscii(OtherTools::TrimAscii(requestedName));
    if (key.empty())
        return -1;

    for (size_t i = 0; i < candidates.size(); ++i)
    {
        if (OtherTools::ToLowerAscii(candidates[i].displayName) == key)
            return static_cast<int>(i);
    }
    return -1;
}

int FindPartialNameMatch(const std::vector<CameraCandidate>& candidates, const std::string& requestedName)
{
    const std::string key = OtherTools::ToLowerAscii(OtherTools::TrimAscii(requestedName));
    if (key.empty())
        return -1;

    for (size_t i = 0; i < candidates.size(); ++i)
    {
        if (OtherTools::ContainsCaseInsensitive(candidates[i].displayName, key))
            return static_cast<int>(i);
    }
    return -1;
}

std::vector<int> BuildOpenOrder(const std::vector<CameraCandidate>& candidates, const std::string& requestedName)
{
    std::vector<int> order;
    order.reserve(candidates.size());

    auto addUnique = [&](int idx)
    {
        if (idx < 0 || idx >= static_cast<int>(candidates.size()))
            return;
        if (std::find(order.begin(), order.end(), idx) == order.end())
            order.push_back(idx);
    };

    const std::string trimmedRequest = OtherTools::TrimAscii(requestedName);
    const std::string lowerRequest = OtherTools::ToLowerAscii(trimmedRequest);
    const bool autoSelect = trimmedRequest.empty() || lowerRequest == "none" || lowerRequest == "auto";

    if (!autoSelect)
    {
        int exact = FindExactNameMatch(candidates, trimmedRequest);
        if (exact >= 0)
            addUnique(exact);
        else
        {
            int partial = FindPartialNameMatch(candidates, trimmedRequest);
            if (partial >= 0)
                addUnique(partial);
        }
    }

    int bestAutoIdx = -1;
    int bestScore = -1;
    for (int i = 0; i < static_cast<int>(candidates.size()); ++i)
    {
        const int score = ScoreAutoCameraChoice(candidates[i]);
        if (score > bestScore)
        {
            bestScore = score;
            bestAutoIdx = i;
        }
    }
    addUnique(bestAutoIdx);

    for (int i = 0; i < static_cast<int>(candidates.size()); ++i)
        addUnique(i);

    return order;
}

bool TryOpenCandidate(
    const CameraCandidate& candidate,
    cv::VideoCapture& cap)
{
    cap.release();
    try
    {
        cap.open(candidate.index, candidate.backend);
        if (!cap.isOpened())
        {
            std::cerr << "[VirtualCamera] " << BackendToString(candidate.backend)
                      << " index=" << candidate.index << " failed to open" << std::endl;
            return false;
        }
    }
    catch (const cv::Exception& e)
    {
        std::cerr << "[VirtualCamera] " << BackendToString(candidate.backend)
                  << " index=" << candidate.index << " open error: " << e.what() << std::endl;
        cap.release();
        return false;
    }
    std::cout << "[VirtualCamera] Opened '" << candidate.displayName
              << "' using " << BackendToString(candidate.backend)
              << " index=" << candidate.index << std::endl;
    return true;
}

int Fourcc(char a, char b, char c, char d)
{
    return cv::VideoWriter::fourcc(a, b, c, d);
}

std::string FourccToString(int fourcc)
{
    if (fourcc <= 0)
        return "unknown";
    std::string value(4, '\0');
    for (int i = 0; i < 4; ++i)
        value[i] = static_cast<char>((fourcc >> (8 * i)) & 0xff);
    return value;
}
} // namespace

VirtualCameraCapture::VirtualCameraCapture(
    int w,
    int h,
    const std::string& cameraName,
    int captureFps,
    bool verbose,
    int roiWidth,
    int roiHeight)
    : roiWidth_(roiWidth)
    , roiHeight_(roiHeight)
    , selectedCameraName_(cameraName)
    , captureFps_(captureFps)
    , verbose_(verbose)
{
    auto candidates = GetCameraCandidates(false);
    if (candidates.empty())
        candidates = GetCameraCandidates(true);

    const std::string requestedName = selectedCameraName_;
    if (!requestedName.empty() && OtherTools::ToLowerAscii(OtherTools::TrimAscii(requestedName)) != "none")
    {
        int exact = FindExactNameMatch(candidates, requestedName);
        int partial = (exact >= 0) ? exact : FindPartialNameMatch(candidates, requestedName);
        if (exact < 0 && partial < 0)
        {
            std::cerr << "[VirtualCamera] Requested camera not found: " << requestedName
                      << ". Will use fallback search." << std::endl;
        }
    }

    cap_ = std::make_unique<cv::VideoCapture>();
    bool opened = false;

    auto openByOrder = [&](const std::vector<CameraCandidate>& list) -> bool
    {
        const auto order = BuildOpenOrder(list, requestedName);
        for (int idx : order)
        {
            if (idx < 0 || idx >= static_cast<int>(list.size()))
                continue;

            if (TryOpenCandidate(list[idx], *cap_))
            {
                selectedCameraName_ = list[idx].displayName;
                selectedDeviceName_ = list[idx].deviceName;
                selectedBackend_ = list[idx].backend;
                if (!requestedName.empty() &&
                    OtherTools::ToLowerAscii(OtherTools::TrimAscii(requestedName)) != "none" &&
                    OtherTools::ToLowerAscii(OtherTools::TrimAscii(requestedName)) != "auto" &&
                    !OtherTools::ContainsCaseInsensitive(list[idx].displayName, requestedName))
                    std::cerr << "[VirtualCamera] Warning: selected device differs from requested '"
                              << requestedName << "'" << std::endl;
                return true;
            }
        }
        return false;
    };

    if (FindExactNameMatch(candidates, requestedName) < 0)
    {
        const auto suffix = requestedName.rfind(" [");
        if (suffix != std::string::npos && requestedName.back() == ']')
        {
            const auto hash = requestedName.find(" #", suffix);
            if (hash != std::string::npos)
            {
                const std::string backendName = requestedName.substr(suffix + 2, hash - suffix - 2);
                const int backend = backendName == "DSHOW" ? cv::CAP_DSHOW :
                    backendName == "MSMF" ? cv::CAP_MSMF : cv::CAP_ANY;
                int index = -1;
                const char* first = requestedName.data() + hash + 2;
                const char* last = requestedName.data() + requestedName.size() - 1;
                const auto parsed = std::from_chars(first, last, index);
                if (backend != cv::CAP_ANY && parsed.ec == std::errc{} &&
                    parsed.ptr == last && index >= 0)
                {
                    CameraCandidate candidate{requestedName, "", index, backend};
                    if (TryOpenCandidate(candidate, *cap_))
                    {
                        selectedCameraName_ = candidate.displayName;
                        selectedDeviceName_.clear();
                        selectedBackend_ = backend;
                        opened = true;
                        std::cerr << "[VirtualCamera] Warning: device identity could not be verified; "
                                     "confirm that it is the requested camera." << std::endl;
                    }
                }
            }
        }
    }

    if (!opened)
        opened = openByOrder(candidates);
    if (!opened)
    {
        candidates = GetCameraCandidates(true);
        opened = openByOrder(candidates);
    }

    if (!opened)
    {
        opened = TryCaptureIndices(cv::CAP_DSHOW, cv::CAP_MSMF, [&](int backend, int index)
        {
            CameraCandidate candidate;
            candidate.index = index;
            candidate.backend = backend;
            candidate.displayName = "unidentified [" + BackendToString(backend) +
                " #" + std::to_string(index) + "]";
            if (TryOpenCandidate(candidate, *cap_))
            {
                selectedCameraName_ = candidate.displayName;
                selectedDeviceName_.clear();
                selectedBackend_ = backend;
                std::cerr << "[VirtualCamera] Warning: opened an unidentified device; "
                             "verify that it is the requested camera." << std::endl;
                return true;
            }
            return false;
        });
    }

    if (!opened || !cap_ || !cap_->isOpened())
        throw std::runtime_error("[VirtualCamera] Unable to open any capture device");

    const bool autoMode = (w <= 0 || h <= 0);
    if (autoMode)
    {
        w = static_cast<int>(cap_->get(cv::CAP_PROP_FRAME_WIDTH));
        h = static_cast<int>(cap_->get(cv::CAP_PROP_FRAME_HEIGHT));
        if (w <= 0)
            w = 1280;
        if (h <= 0)
            h = 720;
    }
    else
    {
        const int requestedWidth = even(w);
        const int requestedHeight = even(h);
        w = requestedWidth;
        h = requestedHeight;
    }

    const std::array<int, 3> preferredFormats{
        Fourcc('M', 'J', 'P', 'G'),
        Fourcc('N', 'V', '1', '2'),
        Fourcc('Y', 'U', 'Y', '2')
    };
    const auto tryMode = [&](const CaptureMode& mode)
    {
        try
        {
            cap_->set(cv::CAP_PROP_FOURCC, mode.fourcc);
            cap_->set(cv::CAP_PROP_FRAME_WIDTH, even(mode.width));
            cap_->set(cv::CAP_PROP_FRAME_HEIGHT, even(mode.height));
            if (mode.fps > 0)
                cap_->set(cv::CAP_PROP_FPS, mode.fps);
            if (!cap_->set(cv::CAP_PROP_BUFFERSIZE, 1))
                std::cerr << "[VirtualCamera] Warning: buffer size could not be set to 1" << std::endl;
            const int actualFormat = static_cast<int>(cap_->get(cv::CAP_PROP_FOURCC));
            const double actualFps = cap_->get(cv::CAP_PROP_FPS);
            const bool fpsMismatch = mode.fps > 0 &&
                (actualFps <= 0 || actualFps < mode.fps * 0.95);
            if (actualFormat != mode.fourcc || (fpsMismatch && mode.fps >= 100))
            {
                std::cerr << "[VirtualCamera] Warning: requested " << FourccToString(mode.fourcc)
                          << " " << mode.width << "x" << mode.height << " @ " << mode.fps
                          << " FPS, reported " << FourccToString(actualFormat) << " @ "
                          << actualFps << " FPS; trying another mode" << std::endl;
                return false;
            }
            if (fpsMismatch)
                std::cerr << "[VirtualCamera] Warning: requested " << mode.fps
                          << " FPS; backend reports " << actualFps
                          << " FPS (zero means unavailable)" << std::endl;
            negotiatedFourcc_ = FourccToString(actualFormat);
            captureFps_ = mode.fps;
            return true;
        }
        catch (const cv::Exception& e)
        {
            std::cerr << "[VirtualCamera] Warning: mode " << FourccToString(mode.fourcc)
                      << " @ " << mode.fps << " FPS failed: " << e.what() << std::endl;
            return false;
        }
    };
    if (!TryCaptureModes(w, h, captureFps_, autoMode, preferredFormats, tryMode))
        throw std::runtime_error("[VirtualCamera] Unable to negotiate a preferred capture format and frame rate");
    cap_->set(cv::CAP_PROP_CONVERT_RGB, negotiatedFourcc_ == "NV12" ? 0 : 1);
    cap_->set(cv::CAP_PROP_READ_TIMEOUT_MSEC, 500);
    const int actualWidth = static_cast<int>(cap_->get(cv::CAP_PROP_FRAME_WIDTH));
    const int actualHeight = static_cast<int>(cap_->get(cv::CAP_PROP_FRAME_HEIGHT));
    if (actualWidth <= 0 || actualHeight <= 0)
        throw std::runtime_error("[VirtualCamera] Capture dimensions are unavailable");
    w = actualWidth;
    h = actualHeight;

    captureWidth = std::max(2, w);
    captureHeight = std::max(2, h);
    if (roiWidth_ <= 0 || roiHeight_ <= 0)
    {
        roiWidth_ = std::min(captureWidth, captureHeight);
        roiHeight_ = roiWidth_;
    }
    SetSourceDimensions(captureWidth, captureHeight);

    std::cout << "[VirtualCamera] Actual capture: " << selectedCameraName_
              << " backend=" << cap_->getBackendName() << ' '
              << captureWidth << 'x' << captureHeight << " @ "
              << cap_->get(cv::CAP_PROP_FPS) << " FPS, FOURCC="
              << negotiatedFourcc_ << std::endl;

    stopReader_.store(false, std::memory_order_relaxed);
    readerThread_ = std::thread(&VirtualCameraCapture::ReadFrames, this);
}

VirtualCameraCapture::~VirtualCameraCapture()
{
    stopReader_.store(true, std::memory_order_relaxed);
    latestFrameCv_.notify_all();
    if (readerThread_.joinable())
        readerThread_.join();

    if (cap_)
    {
        if (cap_->isOpened())
            cap_->release();
        cap_.reset();
    }
}

void VirtualCameraCapture::ReadFrames()
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    auto fpsStart = std::chrono::steady_clock::now();
    const auto readerStartedAt = fpsStart;
    uint64_t fpsFrameStart = 0;
    bool fallbackAttempted = false;
    cv::Mat frame;

    while (!stopReader_.load(std::memory_order_relaxed))
    {
        bool readSucceeded = false;
        try
        {
            readSucceeded = cap_ && cap_->read(frame) && !frame.empty();
        }
        catch (const cv::Exception& e)
        {
            if (verbose_)
                std::cerr << "[VirtualCamera] Reader failed: " << e.what() << std::endl;
            if (!fallbackAttempted &&
                readerFrameCount_.load(std::memory_order_relaxed) == 0)
            {
                if (std::chrono::steady_clock::now() - readerStartedAt >= std::chrono::seconds(2))
                {
                    fallbackAttempted = true;
                    if (TryFallbackToDirectShow())
                        continue;
                }
                else
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                    continue;
                }
            }
            break;
        }
        if (!readSucceeded)
        {
            if (!fallbackAttempted &&
                readerFrameCount_.load(std::memory_order_relaxed) == 0 &&
                std::chrono::steady_clock::now() - readerStartedAt >= std::chrono::seconds(2))
            {
                fallbackAttempted = true;
                if (!TryFallbackToDirectShow())
                    break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            continue;
        }

        {
            std::lock_guard<std::mutex> lock(latestFrameMutex_);
            latestRawFrame_ = std::move(frame);
            frameSeq_.fetch_add(1, std::memory_order_release);
        }
        latestFrameCv_.notify_one();
        const uint64_t count = readerFrameCount_.fetch_add(1, std::memory_order_relaxed) + 1;

        const auto now = std::chrono::steady_clock::now();
        const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(now - fpsStart);
        if (verbose_ && elapsed.count() >= 1)
        {
            const double seconds = std::chrono::duration<double>(now - fpsStart).count();
            std::cout << "[VirtualCamera] Reader FPS: "
                      << (count - fpsFrameStart) / seconds
                      << ", FOURCC=" << negotiatedFourcc_ << std::endl;
            fpsStart = now;
            fpsFrameStart = count;
        }
    }
}

bool VirtualCameraCapture::TryFallbackToDirectShow()
{
    const auto candidates = GetCameraCandidates(false);
    for (const auto& candidate : candidates)
    {
        if (selectedDeviceName_.empty() || candidate.backend != cv::CAP_DSHOW ||
            !OtherTools::ContainsCaseInsensitive(candidate.deviceName, selectedDeviceName_))
            continue;

        cap_->release();
        if (!TryOpenCandidate(candidate, *cap_))
            continue;
        cap_->set(cv::CAP_PROP_FOURCC, Fourcc('M', 'J', 'P', 'G'));
        cap_->set(cv::CAP_PROP_FRAME_WIDTH, even(captureWidth));
        cap_->set(cv::CAP_PROP_FRAME_HEIGHT, even(captureHeight));
        if (captureFps_ > 0)
            cap_->set(cv::CAP_PROP_FPS, captureFps_);
        cap_->set(cv::CAP_PROP_BUFFERSIZE, 1);
        negotiatedFourcc_ = FourccToString(static_cast<int>(cap_->get(cv::CAP_PROP_FOURCC)));
        if (negotiatedFourcc_ != "MJPG")
        {
            cap_->release();
            continue;
        }
        cap_->set(cv::CAP_PROP_CONVERT_RGB, negotiatedFourcc_ == "NV12" ? 0 : 1);
        selectedBackend_ = candidate.backend;
        selectedCameraName_ = candidate.displayName;
        {
            std::lock_guard<std::mutex> lock(captureDiagnosticsMutex);
            activeCaptureBackend = "VirtualCam-DSHOW";
        }
        std::cout << "[VirtualCamera] Actual capture: " << candidate.displayName
                  << " backend=" << cap_->getBackendName()
                  << ' ' << cap_->get(cv::CAP_PROP_FRAME_WIDTH) << 'x'
                  << cap_->get(cv::CAP_PROP_FRAME_HEIGHT) << " @ "
                  << cap_->get(cv::CAP_PROP_FPS) << " FPS, FOURCC="
                  << negotiatedFourcc_ << std::endl;
        if (verbose_)
            std::cout << "[VirtualCamera] Reader stalled; switched to DSHOW MJPG" << std::endl;
        return true;
    }
    if (verbose_)
        std::cerr << "[VirtualCamera] MSMF reader stalled; DSHOW fallback unavailable" << std::endl;
    return false;
}

cv::Mat VirtualCameraCapture::GetNextFrameCpu()
{
    cv::Mat frame;
    {
        std::unique_lock<std::mutex> lock(latestFrameMutex_);
        latestFrameCv_.wait_for(lock, std::chrono::milliseconds(8), [&]
        {
            return frameSeq_.load(std::memory_order_acquire) > consumedFrameSeq_ ||
                stopReader_.load(std::memory_order_relaxed);
        });
        const uint64_t frameSequence = frameSeq_.load(std::memory_order_acquire);
        if (frameSequence <= consumedFrameSeq_ || latestRawFrame_.empty())
            return cv::Mat();
        consumedFrameSeq_ = frameSequence;
        frame = latestRawFrame_;
    }
    const auto conversionStart = std::chrono::steady_clock::now();

    const bool nv12 = negotiatedFourcc_ == "NV12" &&
        frame.type() == CV_8UC1 && frame.cols == captureWidth &&
        frame.rows >= captureHeight + captureHeight / 2;
    const int availableWidth = std::min(captureWidth, frame.cols);
    const int availableHeight = nv12 ? captureHeight : std::min(captureHeight, frame.rows);
    int roiWidth = std::min(roiWidth_, availableWidth);
    int roiHeight = std::min(roiHeight_, availableHeight);
    if (nv12)
    {
        roiWidth &= ~1;
        roiHeight &= ~1;
    }
    if (roiWidth <= 0 || roiHeight <= 0)
        return cv::Mat();

    int x = std::max(0, (availableWidth - roiWidth) / 2);
    int y = std::max(0, (availableHeight - roiHeight) / 2);
    if (nv12)
    {
        x &= ~1;
        y &= ~1;
    }

    cv::Mat output;
    const cv::Rect roi(x, y, roiWidth, roiHeight);
    if (nv12)
    {
        cv::Mat yPlane(captureHeight, captureWidth, CV_8UC1, frame.data, frame.step);
        cv::Mat uvPlane(
            captureHeight / 2,
            captureWidth / 2,
            CV_8UC2,
            frame.data + frame.step * captureHeight,
            frame.step);
        cv::cvtColorTwoPlane(
            yPlane(roi),
            uvPlane(cv::Rect(x / 2, y / 2, roiWidth / 2, roiHeight / 2)),
            output,
            cv::COLOR_YUV2BGR_NV12);
    }
    else
    {
        const cv::Mat cropped = frame(roi);
        switch (frame.channels())
        {
        case 1:
            cv::cvtColor(cropped, output, cv::COLOR_GRAY2BGR);
            break;
        case 4:
            cv::cvtColor(cropped, output, cv::COLOR_BGRA2BGR);
            break;
        case 3:
            output = cropped;
            break;
        default:
            std::cerr << "[VirtualCamera] Unexpected channel count: " << frame.channels() << std::endl;
            return cv::Mat();
        }
    }

    if (verbose_)
    {
        conversionMicrosTotal_ += static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - conversionStart).count());
        if (++conversionSampleCount_ == 120)
        {
            std::cout << "[VirtualCamera] Average ROI crop/conversion: "
                      << conversionMicrosTotal_ / conversionSampleCount_ << " us" << std::endl;
            conversionMicrosTotal_ = 0;
            conversionSampleCount_ = 0;
        }
    }

    return output;
}

std::vector<std::string> VirtualCameraCapture::GetAvailableVirtualCameras(bool forceRescan)
{
    auto candidates = GetCameraCandidates(forceRescan);
    std::vector<std::string> names;
    names.reserve(candidates.size());
    for (const auto& c : candidates)
        names.push_back(c.displayName);
    return names;
}

void VirtualCameraCapture::ClearCachedCameraList()
{
    std::lock_guard<std::mutex> lock(CameraCacheMutex());
    CameraCandidateCache().clear();
    CameraNameCache().clear();
}
