#ifndef VIRTUAL_CAMERA_H
#define VIRTUAL_CAMERA_H

#include <opencv2/opencv.hpp>

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>

#include "capture.h"
#include "cv_vision_pipeline.h"

class VirtualCameraCapture final : public IScreenCapture
{
public:
    VirtualCameraCapture(
        int width,
        int height,
        const std::string& cameraName,
        int captureFps,
        bool verbose,
        int roiWidth = 0,
        int roiHeight = 0);
    ~VirtualCameraCapture() override;

    cv::Mat GetNextFrameCpu() override;
    int GetSelectedBackend() const { return selectedBackend_.load(); }

    static std::vector<std::string> GetAvailableVirtualCameras(bool forceRescan = false);
    static void ClearCachedCameraList();

private:
    void ReadFrames();
    bool TryFallbackToDirectShow();

    std::unique_ptr<cv::VideoCapture> cap_;
    int captureWidth{ 0 }, captureHeight{ 0 };
    int roiWidth_{ 0 };
    int roiHeight_{ 0 };
    std::string selectedCameraName_;
    std::string selectedDeviceName_;
    std::atomic<int> selectedBackend_{ cv::CAP_ANY };
    std::string negotiatedFourcc_;
    int captureFps_{ 0 };
    bool verbose_{ false };

    std::atomic<bool> stopReader_{ false };
    std::thread readerThread_;
    std::mutex latestFrameMutex_;
    std::condition_variable latestFrameCv_;
    cv::Mat latestRawFrame_;
    std::atomic<uint64_t> frameSeq_{ 0 };
    uint64_t consumedFrameSeq_{ 0 };
    std::atomic<uint64_t> readerFrameCount_{ 0 };
    uint64_t conversionMicrosTotal_{ 0 };
    uint64_t conversionSampleCount_{ 0 };
};

#endif // VIRTUAL_CAMERA_H
