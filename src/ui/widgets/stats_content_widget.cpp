#include "ui/widgets/stats_content_widget.h"

#include "engine/log/crash_handler.h"

#include <QCoreApplication>
#include <QHBoxLayout>
#include <QMetaObject>
#include <QPointer>
#include <QProcess>
#include <QStandardPaths>
#include <QThreadPool>
#include <QVBoxLayout>

#include <cstdio>
#include <fstream>
#include <vector>

namespace ui {

namespace {

  struct StatsResult {
    uint64_t instance_bytes  = 0;
    uint64_t mods_bytes      = 0;
    uint64_t cache_bytes     = 0;
    uint64_t downloads_bytes = 0;
    uint64_t logs_bytes      = 0;
  };

  std::filesystem::path normalize_path(const std::filesystem::path &path) {
    if (path.empty())
      return {};
    std::error_code ec;
    const auto canonical = std::filesystem::weakly_canonical(path, ec);
    if (!ec && !canonical.empty())
      return canonical;
    return path.lexically_normal();
  }

  bool path_starts_with(const std::filesystem::path &path,
                        const std::filesystem::path &prefix) {
    if (prefix.empty())
      return false;
    auto pit = prefix.begin();
    auto it  = path.begin();
    for (; pit != prefix.end(); ++pit, ++it) {
      if (it == path.end() || *it != *pit)
        return false;
    }
    return true;
  }

  bool dir_size_cancellable(const std::filesystem::path &dir,
                            const std::atomic<uint64_t> &generation,
                            uint64_t expected_gen, uint64_t &out_bytes) {
    out_bytes = 0;
    if (dir.empty())
      return true;
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec) || ec)
      return true;
    for (std::filesystem::recursive_directory_iterator it(
             dir, std::filesystem::directory_options::skip_permission_denied, ec),
         end;
         !ec && it != end; it.increment(ec)) {
      if (generation.load(std::memory_order_relaxed) != expected_gen)
        return false;
      std::error_code entry_ec;
      if (it->is_regular_file(entry_ec) && !entry_ec) {
        const auto size = it->file_size(entry_ec);
        if (!entry_ec)
          out_bytes += size;
      }
    }
    return true;
  }

  bool compute_stats(const std::filesystem::path &instance_root,
                     const std::filesystem::path &cache_dir,
                     const std::filesystem::path &logs_dir,
                     const std::atomic<uint64_t> &generation, uint64_t expected_gen,
                     StatsResult &result) {
    const auto norm_root  = normalize_path(instance_root);
    const auto norm_cache = normalize_path(cache_dir);
    const auto norm_logs  = normalize_path(logs_dir);

    const bool cache_in_instance =
        !norm_root.empty() && path_starts_with(norm_cache, norm_root);
    const bool logs_in_instance =
        !norm_root.empty() && path_starts_with(norm_logs, norm_root);

    std::error_code ec;
    if (!norm_root.empty() && std::filesystem::is_directory(norm_root, ec) && !ec) {
      for (std::filesystem::recursive_directory_iterator it(
               norm_root, std::filesystem::directory_options::skip_permission_denied, ec),
           end;
           !ec && it != end; it.increment(ec)) {
        if (generation.load(std::memory_order_relaxed) != expected_gen)
          return false;
        std::error_code entry_ec;
        if (!it->is_regular_file(entry_ec) || entry_ec)
          continue;
        const auto size = it->file_size(entry_ec);
        if (entry_ec)
          continue;

        result.instance_bytes += size;
        const auto entry_path = it->path();
        const auto rel        = entry_path.lexically_relative(norm_root);
        if (!rel.empty()) {
          const auto first = *rel.begin();
          if (first == "mods")
            result.mods_bytes += size;
          else if (first == "downloads")
            result.downloads_bytes += size;
        }
        if (cache_in_instance && path_starts_with(entry_path, norm_cache))
          result.cache_bytes += size;
        if (logs_in_instance && path_starts_with(entry_path, norm_logs))
          result.logs_bytes += size;
      }
    }

    if (!cache_in_instance &&
        !dir_size_cancellable(norm_cache, generation, expected_gen, result.cache_bytes))
      return false;
    if (!logs_in_instance &&
        !dir_size_cancellable(norm_logs, generation, expected_gen, result.logs_bytes))
      return false;
    return generation.load(std::memory_order_relaxed) == expected_gen;
  }

}  // namespace

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

std::string StatsContentWidget::format_size(uint64_t bytes) {
  constexpr const char *units[] = {"B", "KiB", "MiB", "GiB", "TiB"};
  int unit                      = 0;
  double size                   = static_cast<double>(bytes);
  while (size >= 1024.0 && unit < 4) {
    size /= 1024.0;
    ++unit;
  }
  char buf[64];
  if (unit == 0) {
    std::snprintf(buf, sizeof(buf), "%llu %s", static_cast<unsigned long long>(bytes),
                  units[unit]);
  } else {
    std::snprintf(buf, sizeof(buf), "%.2f %s", size, units[unit]);
  }
  return buf;
}

// ---------------------------------------------------------------------------
// Known size-explorer executables (Linux)
// ---------------------------------------------------------------------------

static const std::vector<std::pair<const char *, const char *>> kExplorers = {
    {"filelight", "Filelight from KDE"},
    {"qdirstat", "QDirStat"},
    {"baobab", "Baobab (GNOME Disk Usage Analyzer)"},
    {"ncdu", "NCurses Disk Usage"},
};

// ---------------------------------------------------------------------------
// Constructor
// ---------------------------------------------------------------------------

StatsContentWidget::StatsContentWidget(const std::filesystem::path &instance_root,
                                       const std::filesystem::path &cache_dir,
                                       int total_mods, QWidget *parent)
    : QWidget(parent), instance_root_(instance_root), cache_dir_(cache_dir),
      total_mods_(total_mods),
      generation_(std::make_shared<std::atomic<uint64_t>>(0)) {

  auto *layout = new QVBoxLayout(this);
  layout->setSpacing(8);

  auto fmt = [this](const char *label, QLabel **out) {
    auto *row = new QHBoxLayout;
    auto *lbl = new QLabel(tr(label));
    lbl->setObjectName("statLabel");
    *out = new QLabel;
    (*out)->setAlignment(Qt::AlignRight);
    row->addWidget(lbl);
    row->addWidget(*out, 1);
    return row;
  };

  layout->addLayout(fmt("Instance size:", &instance_size_label_));
  layout->addLayout(fmt("Mods size:", &mods_size_label_));
  layout->addLayout(fmt("Cache size:", &cache_size_label_));
  layout->addLayout(fmt("Downloads size:", &downloads_size_label_));
  layout->addLayout(fmt("Logs size:", &logs_size_label_));

  auto *mods_row = new QHBoxLayout;
  auto *mods_lbl = new QLabel(tr("Total mods:"));
  mods_lbl->setObjectName("statLabel");
  total_mods_label_ = new QLabel;
  total_mods_label_->setAlignment(Qt::AlignRight);
  mods_row->addWidget(mods_lbl);
  mods_row->addWidget(total_mods_label_, 1);
  layout->addLayout(mods_row);

  // --- Size explorer button ---
  layout->addSpacing(12);

  explorer_btn_ = new QPushButton(tr("Open in size explorer..."));
  std::string explorer_path;
  std::string explorer_name;
  for (const auto &[exe, display] : kExplorers) {
    auto found = QStandardPaths::findExecutable(QString::fromUtf8(exe)).toStdString();
    if (!found.empty()) {
      explorer_path = found;
      explorer_name = display;
      break;
    }
  }

  if (explorer_path.empty()) {
    explorer_btn_->setEnabled(false);
    explorer_btn_->setToolTip(
        tr("Install Filelight from KDE for a visual disk usage view"));
  } else {
    explorer_btn_->setToolTip(QString::fromStdString(explorer_name));
    connect(explorer_btn_, &QPushButton::clicked, this,
            [this, path = std::move(explorer_path)]() {
              QProcess::startDetached(
                  QString::fromStdString(path),
                  {QString::fromStdString(instance_root_.string())});
            });
  }

  layout->addWidget(explorer_btn_);

  // Close button
  auto *close_btn = new QPushButton(tr("Close"));
  connect(close_btn, &QPushButton::clicked, this, &StatsContentWidget::close_requested);
  layout->addWidget(close_btn);
}

StatsContentWidget::~StatsContentWidget() {
  generation_->fetch_add(1, std::memory_order_relaxed);
}

// ---------------------------------------------------------------------------
// Refresh
// ---------------------------------------------------------------------------

void StatsContentWidget::refresh() {
  const uint64_t gen = generation_->fetch_add(1, std::memory_order_relaxed) + 1;
  const QString calculating = tr("Calculating...");
  instance_size_label_->setText(calculating);
  mods_size_label_->setText(calculating);
  cache_size_label_->setText(calculating);
  downloads_size_label_->setText(calculating);
  logs_size_label_->setText(calculating);
  total_mods_label_->setText(QString::number(total_mods_));

  const auto instance_root = instance_root_;
  const auto cache_dir     = cache_dir_;
  const auto logs_dir      = std::filesystem::path(engine::CrashHandler::default_dump_dir());
  const int total_mods     = total_mods_;
  auto generation          = generation_;
  QPointer<StatsContentWidget> self(this);

  QThreadPool::globalInstance()->start(
      [self, instance_root, cache_dir, logs_dir, total_mods, generation, gen]() {
        StatsResult result;
        if (!compute_stats(instance_root, cache_dir, logs_dir, *generation, gen, result))
          return;

        if (!cache_dir.empty()) {
          const auto stats_path = cache_dir / "statistics.ini";
          std::ofstream f(stats_path);
          if (f) {
            f << "[Statistics]\n"
              << "instance_bytes = " << result.instance_bytes << "\n"
              << "mods_bytes = " << result.mods_bytes << "\n"
              << "cache_bytes = " << result.cache_bytes << "\n"
              << "downloads_bytes = " << result.downloads_bytes << "\n"
              << "logs_bytes = " << result.logs_bytes << "\n"
              << "total_mods = " << total_mods << "\n";
          }
        }

        if (auto *app = QCoreApplication::instance()) {
          QMetaObject::invokeMethod(
              app,
              [self, gen, result]() {
                if (!self || self->generation_->load(std::memory_order_relaxed) != gen)
                  return;
                self->instance_size_label_->setText(
                    QString::fromStdString(format_size(result.instance_bytes)));
                self->mods_size_label_->setText(
                    QString::fromStdString(format_size(result.mods_bytes)));
                self->cache_size_label_->setText(
                    QString::fromStdString(format_size(result.cache_bytes)));
                self->downloads_size_label_->setText(
                    QString::fromStdString(format_size(result.downloads_bytes)));
                self->logs_size_label_->setText(
                    QString::fromStdString(format_size(result.logs_bytes)));
              },
              Qt::QueuedConnection);
        }
      });
}

void StatsContentWidget::showEvent(QShowEvent *event) {
  QWidget::showEvent(event);
  refresh();
}

}  // namespace ui
