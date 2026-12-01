// SPDX-License-Identifier: AGPL-3.0-only
// mux.app.workers: work off the UI's thread -- decoding pictures, reading the
// disk -- on a few threads of its own. A job runs on one of them; what it
// made comes back as a callable that the UI's thread runs when the window
// next wakes, for the model and the window are the UI thread's alone.
export module mux.app.workers;

import std;
import mux.app.network;

export namespace mux::app {

class workers {
 public:
  // What a job leaves for the UI's thread to do with what it made.
  using done_t = std::function<void()>;
  using job_t = std::function<done_t()>;

  // One thread fewer than the machine has, one at least: the UI's keeps a
  // core of its own, and every other core works. Held to three, a board of
  // four cores left one idle, and one of eight five.
  explicit workers(std::size_t count = default_count()) {
    for (std::size_t i = 0; i < count; ++i)
      threads_.emplace_back([this](std::stop_token stop) { this->work(stop); });
  }
  workers(const workers&) = delete;
  workers& operator=(const workers&) = delete;
  ~workers() {
    for (std::jthread& each : threads_)
      each.request_stop();
    ready_.notify_all();
  }

  // What wakes the window when a job is done: its event's kind, as main
  // registered it -- given once the program is wired.
  void wake_with(std::uint32_t kind) { kind_.store(kind); }

  // A job, to be run on a worker.
  void run(job_t job) {
    {
      std::lock_guard held(lock_);
      jobs_.push_back(std::move(job));
    }
    ready_.notify_one();
  }
  // f(i) for each i of [0, n), shared out among the workers and this
  // thread, returned once every one is done: work the UI's thread would do
  // alone, done on every core. f only reads what the UI's thread holds -- it
  // waits meanwhile -- and writes only what is its i's own.
  // Workers busy with a long job (a picture decoding) are not waited for:
  // this thread takes what is left itself, and a helper that starts after
  // all is taken does nothing -- it never calls f, which may be gone.
  template <class F>
  void each(std::size_t n, F&& f) {
    if (n < 2 || threads_.empty()) {
      for (std::size_t i = 0; i < n; ++i)
        f(i);
      return;
    }
    auto shared = std::make_shared<sharing>();
    shared->n = n;
    shared->f = [&f](std::size_t i) { f(i); };
    const std::size_t helpers = std::min(n - 1, threads_.size());
    {
      std::lock_guard held(lock_);
      for (std::size_t k = 0; k < helpers; ++k)
        urgent_.emplace_back([shared] { take(*shared); });
    }
    ready_.notify_all();
    take(*shared);
    std::unique_lock held(shared->lock);
    shared->idle.wait(held, [&] { return shared->active == 0; });
  }
  // What the jobs done since left, done now: on the UI's thread.
  void finish() {
    std::vector<done_t> now;
    {
      std::lock_guard held(lock_);
      now = std::exchange(done_, {});
    }
    for (done_t& one : now)
      if (one)
        one();
  }

 private:
  [[nodiscard]] static std::size_t default_count() {
    const unsigned there = std::thread::hardware_concurrency();
    return there > 1 ? there - 1 : 1;
  }
  // A share-out of each(): the next i to take, how many, and how many are
  // taking now -- kept by every helper, so that one that starts late finds
  // it all taken.
  struct sharing {
    std::mutex lock;
    std::condition_variable idle;
    std::size_t next = 0, n = 0, active = 0;
    std::function<void(std::size_t)> f;
  };
  static void take(sharing& shared) {
    std::unique_lock held(shared.lock);
    ++shared.active;
    while (shared.next < shared.n) {
      const std::size_t i = shared.next++;
      held.unlock();
      shared.f(i);
      held.lock();
    }
    if (--shared.active == 0)
      shared.idle.notify_all();
  }
  void work(std::stop_token stop) {
    while (true) {
      job_t job;
      std::function<void()> urgent;
      {
        std::unique_lock held(lock_);
        ready_.wait(held, stop, [&] { return !urgent_.empty() || !jobs_.empty(); });
        if (!urgent_.empty()) {
          urgent = std::move(urgent_.front());
          urgent_.pop_front();
        } else if (jobs_.empty()) {
          return;  // asked to stop, and nothing left
        } else {
          job = std::move(jobs_.front());
          jobs_.pop_front();
        }
      }
      // A share of each(): before any job, and nothing left for the UI.
      if (urgent) {
        urgent();
        continue;
      }
      done_t done = job();
      {
        std::lock_guard held(lock_);
        done_.push_back(std::move(done));
      }
      // The window woken by the kind main registered: a default one is kind
      // 0, no event the window looks at -- what the job made then waited
      // until something else woke it (a picture decoded and not shown
      // until the network said something).
      wake_window{kind_.load()}();
    }
  }

  std::atomic<std::uint32_t> kind_{0};
  std::mutex lock_;
  std::condition_variable_any ready_;
  std::deque<job_t> jobs_;
  std::deque<std::function<void()>> urgent_;
  std::vector<done_t> done_;
  // Last: stopped and joined before what they use goes.
  std::vector<std::jthread> threads_;
};

}  // namespace mux::app
