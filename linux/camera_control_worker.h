#ifndef CAMERA_DESKTOP_LINUX_CAMERA_CONTROL_WORKER_H_
#define CAMERA_DESKTOP_LINUX_CAMERA_CONTROL_WORKER_H_

// The background thread that camera control requests run on, one after
// another: a camera can take long to answer, and the main thread draws the
// app. Plain C++, so it can be tested alone (see
// test/native/linux_camera_control_worker_test.cc).

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace camera_controls {

// The thread starts with the first task, so an app that never uses camera
// controls has none.
//
// The last task, which sets the cameras back, runs when the worker is finished
// or the app exits, whichever is first. A Flutter app on Linux usually exits
// without disposing its plugins: closing the window or SystemNavigator.pop only
// ends GTK's main loop, and then main returns. So the first worker to start
// also registers an exit handler. No code runs when the app is killed, or ends
// with dart:io's exit(), which skips exit handlers (_exit).
class Worker {
 public:
  // |closing| turns true when Finish is called: what is left should be quick.
  using Task = std::function<void(const std::atomic<bool>& closing)>;

  explicit Worker(std::function<void()> last)
      : state_(std::make_shared<State>()) {
    state_->last = std::move(last);
  }

  Worker(const Worker&) = delete;
  Worker& operator=(const Worker&) = delete;

  bool started() const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->started;
  }

  // Queues a task. False, without running it, after Finish.
  bool Post(Task task) {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->closing) return false;
    state_->tasks.push_back(std::move(task));
    if (!state_->started) {
      state_->started = true;
      Register(state_);
      // Detached, as nothing can stop a request to a camera that hangs. It
      // shares the state, which so outlives the worker.
      std::thread(Run, state_).detach();
    }
    state_->changed.notify_all();
    return true;
  }

  // Runs what is queued, then the last task, and waits for that. Gives up
  // after |limit|, and returns false: the thread then goes on by itself.
  bool Finish(std::chrono::milliseconds limit) {
    return Finish(state_, std::chrono::steady_clock::now() + limit);
  }

 private:
  struct State {
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<Task> tasks;
    std::function<void()> last;
    bool started = false;
    bool finished = false;
    std::atomic<bool> closing{false};
  };

  // The workers whose last task has not run yet.
  struct Registry {
    std::mutex mutex;
    std::vector<std::shared_ptr<State>> states;
  };

  // Never deleted: threads can outlive static objects.
  static Registry& TheRegistry() {
    static auto* const registry = new Registry;
    return *registry;
  }

  static void Register(const std::shared_ptr<State>& state) {
    static const int exit_handler = std::atexit(FinishAll);
    (void)exit_handler;
    Registry& registry = TheRegistry();
    std::lock_guard<std::mutex> lock(registry.mutex);
    registry.states.push_back(state);
  }

  static void FinishAll() {
    std::vector<std::shared_ptr<State>> states;
    {
      Registry& registry = TheRegistry();
      std::lock_guard<std::mutex> lock(registry.mutex);
      states = registry.states;
    }
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(5);
    for (const auto& state : states) Finish(state, deadline);
  }

  static bool Finish(const std::shared_ptr<State>& state,
                     std::chrono::steady_clock::time_point deadline) {
    std::unique_lock<std::mutex> lock(state->mutex);
    state->closing = true;
    if (!state->started) return true;
    state->changed.notify_all();
    return state->changed.wait_until(lock, deadline,
                                     [&] { return state->finished; });
  }

  static void Run(const std::shared_ptr<State>& state) {
    for (;;) {
      Task task;
      {
        std::unique_lock<std::mutex> lock(state->mutex);
        state->changed.wait(
            lock, [&] { return !state->tasks.empty() || state->closing; });
        if (state->tasks.empty()) break;
        task = std::move(state->tasks.front());
        state->tasks.pop_front();
      }
      task(state->closing);
    }
    state->last();
    {
      Registry& registry = TheRegistry();
      std::lock_guard<std::mutex> lock(registry.mutex);
      registry.states.erase(std::remove(registry.states.begin(),
                                        registry.states.end(), state),
                            registry.states.end());
    }
    std::lock_guard<std::mutex> lock(state->mutex);
    state->finished = true;
    state->changed.notify_all();
  }

  const std::shared_ptr<State> state_;
};

}  // namespace camera_controls

#endif  // CAMERA_DESKTOP_LINUX_CAMERA_CONTROL_WORKER_H_
