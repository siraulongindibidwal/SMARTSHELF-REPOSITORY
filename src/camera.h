// one capture thread per camera, only keeps the newest frame
#pragma once

#include "common.h"

#include <opencv2/videoio.hpp>

#include <mutex>
#include <thread>

namespace smartshelf {

struct FrameSnapshot {
    cv::Mat frame;           // empty = no frame yet
    double timestamp = 0.0;  // monotonic secs, 0 if no frame
};

class Camera {
public:
    // throws if the device can't be opened
    Camera(int index, Event& stop);
    ~Camera();
    Camera(const Camera&) = delete;
    Camera& operator=(const Camera&) = delete;

    // copy=false is ok, the camera thread swaps in a new Mat instead of writing into the old one
    FrameSnapshot snapshot(bool copy = true) const;
    void join();

private:
    void run();

    Event& stop_;
    cv::VideoCapture cap_;
    mutable std::mutex mutex_;
    cv::Mat frame_;
    double timestamp_ = 0.0;
    std::thread thread_;
};

}  // namespace smartshelf
