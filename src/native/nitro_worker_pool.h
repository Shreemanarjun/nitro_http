// nitro_worker_pool.h — a small fixed thread pool the generated C++ bridge
// uses to run `@nitroAsync` implementations off the Dart isolate. The sync
// implementation is unchanged; the bridge copies the arguments, runs it on a
// worker and posts the result (see <lib>_<method>_dispatch in the bridge).
#ifndef NITRO_WORKER_POOL_H_
#define NITRO_WORKER_POOL_H_

#ifdef __cplusplus
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <mutex>
#include <new>
#include <thread>
#include <type_traits>
#include <utility>
#if defined(_MSC_VER)
#include <intrin.h>
#endif

// Move-only type-erased `void()` job with a 64-byte inline buffer and a heap
// fallback. Replaces std::function for pool jobs: a generated async-dispatch
// closure captures the instance id, the args and the port (~40B here), which
// does NOT fit std::function's small-buffer (16B libstdc++ / 24B libc++), so
// every enqueue used to heap-allocate it. 64B inline holds the common closure,
// so enqueue no longer allocates; a larger closure still falls back to the heap
// exactly as before. Jobs are only moved, never copied — move-only drops
// std::function's copy machinery and lets a move-only capture through too.
// kInline is the one knob: bump it if a hot async method's closure spills.
class NitroJob {
 public:
  NitroJob() noexcept = default;

  template <class F, class = std::enable_if_t<
                         !std::is_same<std::decay_t<F>, NitroJob>::value>>
  NitroJob(F&& f) {
    using D = std::decay_t<F>;
    if (sizeof(D) <= kInline && alignof(D) <= alignof(std::max_align_t)) {
      ::new (static_cast<void*>(&storage_.buf)) D(std::forward<F>(f));
      heap_ = false;
      // Inline: object lives in `buf`, so destruct only — never free `buf`.
      destroy_ = [](void* p) { static_cast<D*>(p)->~D(); };
    } else {
      storage_.ptr = new D(std::forward<F>(f));
      heap_ = true;
      // Heap: allocated with `new`, so `delete` to destruct AND free. A bare
      // `->~D()` here destructs but leaks the allocation (LSan caught this).
      destroy_ = [](void* p) { delete static_cast<D*>(p); };
    }
    call_ = [](void* p) { (*static_cast<D*>(p))(); };
    move_ = [](void* d, void* s) {
      ::new (d) D(std::move(*static_cast<D*>(s)));
      static_cast<D*>(s)->~D();
    };
  }

  NitroJob(NitroJob&& o) noexcept { moveFrom(o); }
  NitroJob& operator=(NitroJob&& o) noexcept {
    if (this != &o) {
      reset();
      moveFrom(o);
    }
    return *this;
  }
  NitroJob(const NitroJob&) = delete;
  NitroJob& operator=(const NitroJob&) = delete;
  ~NitroJob() { reset(); }

  void operator()() { call_(target()); }

 private:
  static constexpr std::size_t kInline = 64;
  union Storage {
    void* ptr;
    alignas(std::max_align_t) char buf[kInline];
  } storage_{};
  void (*call_)(void*) = nullptr;
  void (*destroy_)(void*) = nullptr;
  void (*move_)(void*, void*) = nullptr;  // inline move-construct + destroy src
  bool heap_ = false;

  void* target() noexcept {
    return heap_ ? storage_.ptr : static_cast<void*>(&storage_.buf);
  }
  void reset() noexcept {
    if (call_) {
      destroy_(target());
      call_ = nullptr;
    }
  }
  void moveFrom(NitroJob& o) noexcept {
    call_ = o.call_;
    destroy_ = o.destroy_;
    move_ = o.move_;
    heap_ = o.heap_;
    if (!o.call_) return;
    if (heap_) {
      storage_.ptr = o.storage_.ptr;  // steal the pointer
    } else {
      move_(&storage_.buf, &o.storage_.buf);  // move-construct, then destroy src
    }
    o.call_ = nullptr;  // source emptied; its ~NitroJob/reset() becomes a no-op
  }
};

class NitroWorkerPool {
 public:
  // Threads start when queued work finds no idle one, up to the cap; the
  // process exit tears them down.
  void enqueue(NitroJob job) {
    {
      std::lock_guard<std::mutex> lk(mu_);
      queue_.push_back(std::move(job));
      queued_.fetch_add(1, std::memory_order_relaxed);
      growLocked();
    }
    cv_.notify_one();
  }

  // Fire-and-forget bounded enqueue (issue #58; a void @nitroNativeAsync). Caps the
  // backlog at [maxQueued]; when full it either blocks the caller until a worker
  // drains one ([dropOldest]==0) or drops the oldest queued job ([dropOldest]!=0)
  // so the newest wins. [maxQueued]==0 is unbounded. Returns false iff a job was
  // dropped. Unlike enqueue(), the caller does not wait for the work's result —
  // only (optionally) for queue space — so many calls dispatch concurrently.
  bool enqueueBounded(NitroJob job, size_t maxQueued, int dropOldest) {
    bool dropped = false;
    {
      std::unique_lock<std::mutex> lk(mu_);
      NitroJob evicted;  // the dropped job, kept until the new one is placed
      if (maxQueued > 0 && queue_.size() >= maxQueued) {
        if (dropOldest) {
          evicted = std::move(queue_.front());
          queue_.pop_front();
          queued_.fetch_sub(1, std::memory_order_relaxed);
          dropped = true;
        } else {
          space_.wait(lk, [&] { return queue_.size() < maxQueued; });
        }
      }
      queue_.push_back(std::move(job));
      queued_.fetch_add(1, std::memory_order_relaxed);
      try {
        growLocked();
      } catch (...) {
        queued_.fetch_sub(1, std::memory_order_relaxed);
        if (dropped) {
          queue_.push_front(std::move(evicted));  // nothing was dropped after all
          queued_.fetch_add(1, std::memory_order_relaxed);
        }
        throw;
      }
    }
    cv_.notify_one();
    return !dropped;
  }

 private:
  // One more worker when the queue holds more jobs than idle workers can take.
  // Starting all of them on the first call cost a library's first async call
  // ~4 thread creations (and, on Android, as many JVM attaches later).
  // `spinIdle_` counts workers in the brief post-job spin phase: they are
  // about to take a queued job without a condvar wake, so they satisfy demand.
  void growLocked() {
    if (idle_ + spinIdle_.load(std::memory_order_relaxed) >= queue_.size() || started_ >= maxThreads()) return;
    try {
      std::thread([this] { loop(); }).detach();
    } catch (...) {
      if (started_ > 0) return;  // a running worker takes the job later
      queue_.pop_back();         // nothing would ever run it: give it back
      throw;
    }
    started_++;
  }

  // A worker that just finished a job spins briefly before parking on the
  // condition variable. Back-to-back async calls queue their next job within
  // microseconds; without this, every call paid a futex/condvar wake on the
  // worker thread (~10-100 us depending on platform scheduler). The spin is
  // bounded (a few microseconds), then the worker parks as before, so an idle
  // pool still consumes no CPU.
  static void spinPause() noexcept {
#if defined(_MSC_VER)
    _mm_pause();
#elif defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__) || defined(__arm__)
    __asm__ __volatile__("yield" ::: "memory");
#else
    std::atomic_signal_fence(std::memory_order_seq_cst);
#endif
  }

  // ~2048 pauses ≈ 10-40 us of idle-check spinning (one cache-line load per
  // iteration) — enough to bridge a Dart await continuation into the next
  // async call without burning a core when no work follows.
  static constexpr int kSpinPauses = 2048;

  // Computed once: hardware_concurrency() reads /sys on Linux and Android.
  static unsigned maxThreads() {
    static const unsigned n = [] {
      unsigned c = std::thread::hardware_concurrency();
      return c == 0 ? 2u : (c > 4 ? 4u : c);
    }();
    return n;
  }

  bool tryTakeLocked(NitroJob& job) {
    if (queue_.empty()) return false;
    job = std::move(queue_.front());
    queue_.pop_front();
    queued_.fetch_sub(1, std::memory_order_relaxed);
    return true;
  }

  void loop() {
    for (;;) {
      NitroJob job;
      bool got = false;
      // Fast path for back-to-back jobs: spin on the atomic queue depth so we
      // never touch the mutex on an empty check, then take the job if one
      // arrived. Counted as available demand in growLocked().
      spinIdle_.fetch_add(1, std::memory_order_relaxed);
      for (int i = 0; i < kSpinPauses; ++i) {
        if (queued_.load(std::memory_order_acquire) != 0) {
          std::lock_guard<std::mutex> lk(mu_);
          if (tryTakeLocked(job)) got = true;
          break;
        }
        spinPause();
      }
      spinIdle_.fetch_sub(1, std::memory_order_relaxed);
      if (!got) {
        std::unique_lock<std::mutex> lk(mu_);
        idle_++;
        cv_.wait(lk, [this] { return !queue_.empty(); });
        idle_--;
        tryTakeLocked(job);
      }
      space_.notify_one();  // a bounded (fire-and-forget) producer may be waiting for room
      job();
    }
  }

  std::mutex mu_;
  std::condition_variable cv_;
  std::condition_variable space_;  // signals queue space for enqueueBounded(block)
  std::deque<NitroJob> queue_;
  std::atomic<size_t> queued_{0};  // queue_.size() for the lock-free spin check
  std::atomic<size_t> spinIdle_{0};  // workers in the short spin phase
  unsigned started_ = 0;
  size_t idle_ = 0;  // workers parked in cv_.wait
};
#endif  // __cplusplus
#endif  // NITRO_WORKER_POOL_H_
