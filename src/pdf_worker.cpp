#include "pdf_worker.h"

#include <glib.h>

namespace veilleuse {

PdfWorker::PdfWorker(Opener opener) : m_thread([this, opener = std::move(opener)] { run(opener); }) {}

PdfWorker::~PdfWorker() {
  {
    const std::scoped_lock lock(m_mutex);
    m_stopping = true;
    m_jobs.clear();
  }
  m_wake.notify_all();
  m_thread.join();
}

void PdfWorker::post(Job job) {
  {
    const std::scoped_lock lock(m_mutex);
    m_jobs.push_back(std::move(job));
  }
  m_wake.notify_one();
}

void PdfWorker::replace(std::vector<Job> jobs) {
  {
    const std::scoped_lock lock(m_mutex);
    m_jobs.clear();
    for (auto& job : jobs) {
      m_jobs.push_back(std::move(job));
    }
  }
  m_wake.notify_one();
}

void PdfWorker::run(Opener opener) {
  const auto document = opener();
  while (true) {
    Job job;
    {
      std::unique_lock lock(m_mutex);
      m_wake.wait(lock, [this] { return m_stopping || !m_jobs.empty(); });
      if (m_stopping) {
        return;
      }
      job = std::move(m_jobs.front());
      m_jobs.pop_front();
    }
    if (document) {
      job(*document);
    }
  }
}

void runOnMain(std::function<void()> work) {
  g_main_context_invoke_full(
      nullptr, G_PRIORITY_DEFAULT,
      +[](gpointer data) -> gboolean {
        (*static_cast<std::function<void()>*>(data))();
        return G_SOURCE_REMOVE;
      },
      new std::function<void()>(std::move(work)), +[](gpointer data) {
        delete static_cast<std::function<void()>*>(data);
      });
}

} // namespace veilleuse
