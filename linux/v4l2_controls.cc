#include "v4l2_controls.h"

#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <cerrno>
#include <thread>

namespace camera_controls {

namespace {

int Ioctl(int fd, unsigned long request, void* arg) {
  int r;
  do {
    r = ioctl(fd, request, arg);
  } while (r == -1 && errno == EINTR);
  return r;
}

class V4l2Device : public Device {
 public:
  explicit V4l2Device(int fd) : fd_(fd) {}
  ~V4l2Device() override { close(fd_); }

  Answer Query(uint32_t id, v4l2_queryctrl* query) override {
    *query = {};
    query->id = id;
    return ToAnswer(Ioctl(fd_, VIDIOC_QUERYCTRL, query));
  }

  Answer HasItem(uint32_t id, int32_t item) override {
    v4l2_querymenu query = {};
    query.id = id;
    query.index = static_cast<uint32_t>(item);
    return ToAnswer(Ioctl(fd_, VIDIOC_QUERYMENU, &query));
  }

  bool Get(uint32_t id, int32_t* value) override {
    v4l2_control control = {};
    control.id = id;
    if (Ioctl(fd_, VIDIOC_G_CTRL, &control) != 0) return false;
    *value = control.value;
    return true;
  }

  bool Set(uint32_t id, int32_t value) override {
    v4l2_control control = {};
    control.id = id;
    control.value = value;
    return Ioctl(fd_, VIDIOC_S_CTRL, &control) == 0;
  }

  // After an unplug, every request on the open device fails like this. The
  // driver answers this one itself, without asking the camera.
  bool IsGone() override {
    v4l2_capability capability = {};
    return Ioctl(fd_, VIDIOC_QUERYCAP, &capability) != 0 && errno == ENODEV;
  }

 private:
  // EINVAL: no such control or item. ENOTTY: a device without any controls.
  static Answer ToAnswer(int result) {
    if (result == 0) return Answer::kYes;
    return errno == EINVAL || errno == ENOTTY ? Answer::kNo : Answer::kError;
  }

  const int fd_;
};

}  // namespace

System V4l2System() {
  System system;
  system.open = [](const std::string& path) -> std::unique_ptr<Device> {
    // A PipeWire camera ("pw:42") has no device node to ask.
    if (path.rfind("/dev/", 0) != 0) return nullptr;
    const int fd = open(path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return nullptr;
    return std::make_unique<V4l2Device>(fd);
  };
  system.pause = [] {
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
  };
  system.now = [] { return std::chrono::steady_clock::now(); };
  return system;
}

}  // namespace camera_controls
