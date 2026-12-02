#include "camera.h"

#include <cstdio>
#include <stdexcept>

namespace smartshelf {

Camera::Camera(int index, Event& stop) : stop_(stop) {
    // same default backend as the python app so CAMERA_INDICES still match
    cap_.open(index, cv::CAP_ANY);
    if (!cap_.isOpened()) {
        cap_.release();
        throw std::runtime_error("Cannot open camera " + std::to_string(index));
    }
    const Config& c = config();
    cap_.set(cv::CAP_PROP_FOURCC, cv::VideoWriter::fourcc('M', 'J', 'P', 'G'));
    cap_.set(cv::CAP_PROP_FRAME_WIDTH, c.cameraWidth);
    cap_.set(cv::CAP_PROP_FRAME_HEIGHT, c.cameraHeight);
    cap_.set(cv::CAP_PROP_FPS, c.cameraFps);
    std::printf("Camera %d: %d x %d, %.1f FPS reported by driver\n", index,
                static_cast<int>(cap_.get(cv::CAP_PROP_FRAME_WIDTH)),
                static_cast<int>(cap_.get(cv::CAP_PROP_FRAME_HEIGHT)), cap_.get(cv::CAP_PROP_FPS));
    std::fflush(stdout);
    thread_ = std::thread([this] { run(); });
}

Camera::~Camera() { join(); }

void Camera::join() {
    if (thread_.joinable()) thread_.join();
}

void Camera::run() {
    while (!stop_.isSet()) {
        cv::Mat frame;  // new buffer each read, readers might still hold the old one
        bool ok = false;
        try {
            ok = cap_.read(frame) && !frame.empty();
        } catch (const cv::Exception&) {
            ok = false;  // same as a dropped frame
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            frame_ = ok ? frame : cv::Mat();
            timestamp_ = ok ? monotonic() : 0.0;
        }
        if (!ok) stop_.wait(0.05);
    }
    cap_.release();
}

FrameSnapshot Camera::snapshot(bool copy) const {
    std::lock_guard<std::mutex> lock(mutex_);
    FrameSnapshot s;
    s.frame = frame_.empty() ? cv::Mat() : (copy ? frame_.clone() : frame_);
    s.timestamp = timestamp_;
    return s;
}

}  // namespace smartshelf
