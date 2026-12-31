#ifndef CAMERA_DESKTOP_WINDOWS_CAMERA_CONTROL_WORKER_H_
#define CAMERA_DESKTOP_WINDOWS_CAMERA_CONTROL_WORKER_H_

// The thread that cameraControls, setCameraControl and setCameraControls run
// on, one request after another, as a camera can take long to answer.
//
// Plain C++, so tests can fake the cameras (see
// test/native/windows_camera_controls_test.cc).

#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

#include "camera_controls.h"

namespace camera_controls {

class Worker {
 public:
  struct System {
    // Opens the camera with this symbolic link for one request. Null when it
    // can't be opened, or has no controls at all.
    std::function<std::unique_ptr<Device>(const std::wstring&)> open;
    // Run on the thread, first and last.
    std::function<void()> start;
    std::function<void()> end;
  };

  // |device| is null for a camera without controls.
  using Work = std::function<void(CameraControls& controls, Device* device)>;

  explicit Worker(System system) : system_(std::move(system)) {}
  ~Worker() { Close(); }
  Worker(const Worker&) = delete;
  Worker& operator=(const Worker&) = delete;

  // Runs |work| on the thread, after everything asked for before. Neither
  // runs nor keeps it after CancelRequests.
  void Run(const std::wstring& link, Work work) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (cancelled_) return;
    if (!thread_.joinable()) thread_ = std::thread([this] { Loop(); });
    tasks_.push_back({true, [this, link, work = std::move(work)] {
                        const std::unique_ptr<Device> device =
                            system_.open(link);
                        work(cameras_[link], device.get());
                      }});
    changed_.notify_all();
  }

  // Sets what was changed on this camera back, after everything asked for
  // before, and waits for it. From any thread but this one. Opens the camera
  // only when there is something to set back, so it can be called again to
  // try once more.
  void Restore(const std::wstring& link) {
    std::unique_lock<std::mutex> lock(mutex_);
    // Without a thread nothing was changed.
    if (!thread_.joinable() || closing_) return;
    bool done = false;
    tasks_.push_back({false, [this, &link, &done] {
                        RestoreNow(link);
                        std::lock_guard<std::mutex> done_lock(mutex_);
                        done = true;
                        changed_.notify_all();
                      }});
    changed_.notify_all();
    changed_.wait(lock, [&done] { return done; });
  }

  // Drops the requests that have not started, and later ones, for when
  // nobody waits for the answers any more. Restore still works.
  void CancelRequests() {
    std::deque<Task> dropped;  // freed without the lock
    std::lock_guard<std::mutex> lock(mutex_);
    cancelled_ = true;
    std::deque<Task> kept;
    for (Task& task : tasks_) {
      (task.is_request ? dropped : kept).push_back(std::move(task));
    }
    tasks_.swap(kept);
  }

  // Finishes what was asked for, sets every camera back, and ends the thread.
  void Close() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      cancelled_ = true;
      closing_ = true;
      changed_.notify_all();
    }
    if (thread_.joinable()) thread_.join();
  }

 private:
  struct Task {
    bool is_request;
    std::function<void()> run;
  };

  void Loop() {
    system_.start();
    std::unique_lock<std::mutex> lock(mutex_);
    while (true) {
      changed_.wait(lock, [this] { return closing_ || !tasks_.empty(); });
      if (tasks_.empty()) break;
      Task task = std::move(tasks_.front());
      tasks_.pop_front();
      lock.unlock();
      task.run();
      task = {};
      lock.lock();
    }
    lock.unlock();
    for (const auto& camera : cameras_) RestoreNow(camera.first);
    system_.end();
  }

  void RestoreNow(const std::wstring& link) {
    const auto camera = cameras_.find(link);
    if (camera == cameras_.end() || !camera->second.changed()) return;
    const std::unique_ptr<Device> device = system_.open(link);
    if (device != nullptr) camera->second.Restore(*device);
  }

  const System system_;
  std::mutex mutex_;
  std::condition_variable changed_;
  std::deque<Task> tasks_;
  bool cancelled_ = false;
  bool closing_ = false;
  std::thread thread_;
  // By symbolic link, so that a camera never gets the values of another one.
  // (Only two of the same model without a serial number, plugged into the
  // same port one after the other, share a link.) Only for the thread.
  std::map<std::wstring, CameraControls> cameras_;
};

}  // namespace camera_controls

#endif  // CAMERA_DESKTOP_WINDOWS_CAMERA_CONTROL_WORKER_H_
