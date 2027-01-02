// MO2 parity: a download parked in the queue must show its real name before
// any bytes flow, not the "Mod #<id> - file <id>" placeholder.
#include <catch2/catch_test_macros.hpp>

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QThread>
#include <atomic>

#include "engine/source/interface.h"
#include "engine/source/registry.h"
#include "ui/workers/pipeline_worker.h"

namespace {

class MetaOnlyProvider : public engine::Source::Interface {
public:
  std::string source_type() const override { return "test-queued-name"; }
  bool fetch(const engine::Mod &, engine::PipelineContext &,
             const std::filesystem::path &) override {
    return false;
  }
  engine::Source::SourceDownloadInfo
  resolve_download_info(const engine::Mod &mod) const override {
    return {"Real_Archive-" + mod.download_source_id + ".7z", "Real Mod Name"};
  }
};

// A distinct Nexus-queued source whose fetch() parks downloads one at a
// time, using the same registry lookup as FetchStage.
std::atomic_bool release_first_fetch{false};

class QueuedNexusProvider : public MetaOnlyProvider {
public:
  std::string source_type() const override { return "nexus"; }
  bool fetch(const engine::Mod &, engine::PipelineContext &,
             const std::filesystem::path &) override {
    while (!release_first_fetch.load())
      QThread::msleep(10);
    return false;
  }
};

}  // namespace

TEST_CASE("queued downloads resolve their name before the transfer starts",
          "[ui][downloads]") {
  static int argc     = 1;
  static char argv0[] = "queued_download_name_test";
  static char *argv[] = {argv0, nullptr};
  QCoreApplication app(argc, argv);

  engine::Source::Registry::instance().register_provider(
      std::make_unique<QueuedNexusProvider>());

  ui::PipelineWorker worker;
  worker.set_nexus_queue_downloads(true);
  std::string queued_name;
  std::string queued_archive;
  QObject::connect(&worker, &ui::PipelineWorker::download_meta,
                   [&](const std::string &id, const std::string &archive,
                       const std::string &display) {
                     if (id == "second-2") {
                       queued_name    = display;
                       queued_archive = archive;
                     }
                   });

  engine::Uri::NxmLink link;
  link.nexus_domain = "skyrimspecialedition";
  link.mod_id       = 198;
  link.file_id      = 489053;

  // First download takes the only-in-flight Nexus slot; the second is parked
  // in pending_ and must be named by the enqueue-time metadata probe.
  worker.download_mod_to("first-1", link, "", {});
  worker.download_mod_to("second-2", link, "", {});

  QElapsedTimer timer;
  timer.start();
  while (queued_name.empty() && timer.elapsed() < 1500) {
    QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
  }
  release_first_fetch.store(true);
  REQUIRE(queued_name == "Real Mod Name");
  CHECK(queued_archive == "Real_Archive-198.7z");
}
