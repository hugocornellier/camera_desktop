// Unit tests for linux/camera_control_worker.h: the background thread camera
// control requests run on, how it finishes, and that the cameras are also set
// back when the app exits without disposing its plugins. From the repo root,
// on Linux (CI does this in the test-native-linux job, also with
// -fsanitize=thread):
//   g++ -std=c++17 -Wall -Wextra -Werror -Wconversion -pthread -Ilinux
//       -Itest/native test/native/linux_camera_control_worker_test.cc

#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <future>
#include <memory>
#include <thread>
#include <vector>

#include "camera_control_worker.h"
#include "check.h"

using camera_controls::Worker;
using std::chrono::milliseconds;
using std::chrono::seconds;

namespace {

// Everything runs in order, on another thread, and the last task last.
void RunsInOrder() {
  std::vector<int> ran;  // Only used on the worker's thread, until it is done.
  std::thread::id thread;
  Worker worker([&ran] { ran.push_back(-1); });
  CHECK(!worker.started());
  for (int i = 0; i < 100; ++i) {
    CHECK(worker.Post([&ran, &thread, i](const std::atomic<bool>&) {
      thread = std::this_thread::get_id();
      ran.push_back(i);
    }));
  }
  CHECK(worker.started());
  CHECK(worker.Finish(seconds(60)));
  CHECK(ran.size() == 101);
  for (int i = 0; i < 100; ++i) CHECK(ran[static_cast<size_t>(i)] == i);
  CHECK(ran.back() == -1);
  CHECK(thread != std::this_thread::get_id());
  // Finished: nothing runs any more, and finishing again is harmless.
  CHECK(!worker.Post([&ran](const std::atomic<bool>&) { ran.push_back(0); }));
  CHECK(worker.Finish(seconds(60)));
  CHECK(ran.size() == 101);
}

// Without a task there is no thread, and nothing to set back.
void DoesNothingUnused() {
  bool last = false;
  Worker worker([&last] { last = true; });
  CHECK(worker.Finish(seconds(0)));
  CHECK(!last);
  CHECK(!worker.Post([](const std::atomic<bool>&) {}));
  CHECK(!worker.started());
}

// Finish with a request in flight and others queued: they learn that the app
// is closing, and all of them still run (each has a call to answer).
void TellsTasksThatItIsClosing() {
  std::promise<void> running;
  std::atomic<int> closing_seen{0};
  Worker worker([] {});
  worker.Post([&](const std::atomic<bool>& closing) {
    running.set_value();
    while (!closing) std::this_thread::sleep_for(milliseconds(1));
    ++closing_seen;
  });
  for (int i = 0; i < 10; ++i) {
    worker.Post([&](const std::atomic<bool>& closing) {
      if (closing) ++closing_seen;
    });
  }
  running.get_future().wait();
  CHECK(worker.Finish(seconds(60)));
  CHECK(closing_seen == 11);
}

// A camera that never answers: Finish gives up, and the thread keeps what it
// uses although the worker is deleted.
void GivesUpOnARequestThatHangs() {
  struct Camera {
    std::promise<void> answer;
    std::promise<void> set_back;
  };
  auto camera = std::make_shared<Camera>();
  auto worker = std::make_unique<Worker>(
      [camera] { camera->set_back.set_value(); });
  worker->Post([camera](const std::atomic<bool>&) {
    camera->answer.get_future().wait();
  });
  CHECK(!worker->Finish(milliseconds(20)));
  worker.reset();
  auto set_back = camera->set_back.get_future();
  CHECK(set_back.wait_for(seconds(0)) == std::future_status::timeout);
  camera->answer.set_value();
  // It answers in the end, and is set back then.
  CHECK(set_back.wait_for(seconds(60)) == std::future_status::ready);
}

// The plugin is disposed while the app exits, on two threads.
void FinishesOnTwoThreads() {
  for (int i = 0; i < 100; ++i) {
    std::atomic<int> last{0};
    Worker worker([&last] { ++last; });
    worker.Post([](const std::atomic<bool>&) {});
    bool other_finished = false;
    std::thread other(
        [&] { other_finished = worker.Finish(seconds(60)) && last == 1; });
    const bool finished = worker.Finish(seconds(60));
    const int seen = last;
    other.join();
    CHECK(finished && seen == 1);
    CHECK(other_finished);
  }
}

// The app exits without finishing its worker, on the main thread or on another
// one. What was changed is set back all the same.
void SetsBackWhenTheAppExits() {
  for (const bool on_main_thread : {true, false}) {
    int fds[2];
    CHECK(pipe(fds) == 0);
    const pid_t child = fork();
    if (child == 0) {
      const int out = fds[1];
      auto* worker = new Worker([out] {
        std::this_thread::sleep_for(milliseconds(50));
        if (write(out, "back", 4) != 4) std::abort();
      });
      worker->Post([](const std::atomic<bool>&) {});
      if (on_main_thread) std::exit(7);
      std::thread([] { std::exit(7); }).detach();
      for (;;) pause();
    }
    close(fds[1]);
    char text[8] = {};
    size_t length = 0;
    ssize_t count = 0;
    while (length < sizeof(text) &&
           (count = read(fds[0], text + length, sizeof(text) - length)) > 0) {
      length += static_cast<size_t>(count);
    }
    close(fds[0]);
    int status = 0;
    CHECK(waitpid(child, &status, 0) == child);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 7);
    CHECK(length == 4);
  }
}

}  // namespace

int main() {
  // First, while there is no other thread to fork away from.
  SetsBackWhenTheAppExits();
  RunsInOrder();
  DoesNothingUnused();
  TellsTasksThatItIsClosing();
  GivesUpOnARequestThatHangs();
  FinishesOnTwoThreads();
  return FinishTests("linux_camera_control_worker_test");
}
