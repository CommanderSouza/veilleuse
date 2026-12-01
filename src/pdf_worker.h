#pragma once

#include "pdf_document.h"

#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

namespace veilleuse {

// A thread with its own poppler document. Jobs run in order; replace() drops the
// jobs that have not started, so rendering follows the latest viewport.
class PdfWorker {
public:
  using Opener = std::function<std::optional<PdfDocument>()>;
  using Job = std::function<void(const PdfDocument&)>;

  explicit PdfWorker(Opener opener);
  ~PdfWorker();
  PdfWorker(const PdfWorker&) = delete;
  PdfWorker& operator=(const PdfWorker&) = delete;

  void post(Job job);
  void replace(std::vector<Job> jobs);

private:
  void run(Opener opener);

  std::mutex m_mutex;
  std::condition_variable m_wake;
  std::deque<Job> m_jobs;
  bool m_stopping = false;
  std::thread m_thread;
};

// Runs work on the thread that owns the default GLib main context.
void runOnMain(std::function<void()> work);

} // namespace veilleuse
