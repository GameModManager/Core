#include "engine/profile/delayed_file_writer.h"

#include "engine/log/logger.h"

namespace engine::profile {

DelayedFileWriter::DelayedFileWriter(WriteFn fn, std::chrono::milliseconds delay)
    : fn_(std::move(fn)), delay_(delay), thread_([this] {
        run();
      }) {}

DelayedFileWriter::~DelayedFileWriter() {
  {
    std::lock_guard lock(mutex_);
    stop_ = true;
  }
  cv_.notify_all();
  if (thread_.joinable()) {
    thread_.join();
  }

  // Skip the debounce on shutdown, including requests queued by a callback.
  std::unique_lock lock(mutex_);
  cv_.wait(lock, [this] {
    return active_writer_ == std::thread::id{};
  });
  while (pending_) {
    flush_pending(lock);
  }
}

void DelayedFileWriter::write() {
  {
    std::lock_guard lock(mutex_);
    pending_ = true;
    ++generation_;
  }
  cv_.notify_all();
}

void DelayedFileWriter::write_immediately() {
  std::unique_lock lock(mutex_);
  if (active_writer_ == std::this_thread::get_id()) {
    return;  // A callback cannot wait for itself. Leave new requests queued.
  }
  cv_.wait(lock, [this] {
    return active_writer_ == std::thread::id{};
  });
  if (pending_) {
    flush_pending(lock);
  }
}

void DelayedFileWriter::cancel() {
  std::unique_lock lock(mutex_);
  pending_ = false;
  cv_.notify_all();
  if (active_writer_ != std::this_thread::get_id()) {
    cv_.wait(lock, [this] {
      return active_writer_ == std::thread::id{};
    });
  }
}

void DelayedFileWriter::flush_pending(std::unique_lock<std::mutex> &lock) {
  // Claim the request before unlocking. A write() during fn_ schedules the next one.
  pending_       = false;
  active_writer_ = std::this_thread::get_id();
  lock.unlock();
  try {
    fn_();
  } catch (const std::exception &e) {
    Logger::instance().error(std::string("DelayedFileWriter callback failed: ") +
                             e.what());
  } catch (...) {
    Logger::instance().error("DelayedFileWriter callback failed: unknown exception");
  }
  lock.lock();
  active_writer_ = {};
  cv_.notify_all();
}

void DelayedFileWriter::run() {
  std::unique_lock lock(mutex_);
  while (!stop_) {
    // Wait until a write is scheduled (or shutdown).
    cv_.wait(lock, [this] {
      return stop_ || pending_;
    });
    if (stop_) {
      break;
    }

    // Debounce: wait out the delay, but restart it if a new write() lands
    // while we wait (generation changes).
    const uint64_t gen = generation_;
    const auto interrupted = [this, gen] {
      return stop_ || !pending_ || generation_ != gen;
    };
    if (cv_.wait_for(lock, delay_, interrupted)) {
      continue;
    }
    // An immediate write may still be running when the delay expires.
    cv_.wait(lock, [&] {
      return interrupted() || active_writer_ == std::thread::id{};
    });
    if (!interrupted()) {
      flush_pending(lock);
    }
  }
}

}  // namespace engine::profile