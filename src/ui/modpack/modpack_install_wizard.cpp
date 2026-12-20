#include "ui/modpack/modpack_install_wizard.h"
#include "ui/widgets/web_link.h"

#include <algorithm>
#include <map>
#include <memory>
#include <variant>

#include <QButtonGroup>
#include <QCheckBox>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QLockFile>
#include <QMessageBox>
#include <QProgressBar>
#include <QPushButton>
#include <QRadioButton>
#include <QScrollArea>
#include <QSplitter>
#include <QStackedWidget>
#include <QTableWidget>
#include <QThread>
#include <QTemporaryDir>
#include <QVBoxLayout>

#include <filesystem>
#include <system_error>

#include "engine/modpack/collection/download_router.h"
#include "engine/modpack/collection/nexus/adapter.h"
#include "engine/modpack/gmmpack/ini_edit_parser.h"
#include "engine/modpack/ini_edits.h"
#include "engine/log/logger.h"
#include "engine/game/detect/game_detector.h"
#include "engine/source/update_policy.h"
#include "engine/modpack/gmmpack/unpacker.h"
#include "engine/mod/model/mod.h"
#include "engine/pipeline/pipeline.h"
#include "engine/pipeline/fetch_stage.h"
#include "engine/source/nexus/provider.h"
#include "platform/platform.h"

namespace ui {
namespace {

  using engine::gmmpack::find_mod;
  using engine::gmmpack::Gmmpack;
  using engine::gmmpack::ModCategory;
  using engine::gmmpack::ModEntry;

  QString source_provider(const ModEntry &mod) {
    return std::visit(
        [](const auto &src) -> QString {
          return QString::fromStdString(src.provider);
        },
        mod.source);
  }

  QString source_detail(const ModEntry &mod) {
    return std::visit(
        [](const auto &src) -> QString {
          using T = std::decay_t<decltype(src)>;
          if constexpr (std::is_same_v<T, engine::gmmpack::ModSourceNexus>) {
            QString s = QString::fromStdString(src.game_domain) +
                        QStringLiteral(" / ") + QString::number(src.mod_id);
            if (src.file_name)
              s += QStringLiteral(" (") + QString::fromStdString(*src.file_name) +
                   QStringLiteral(")");
            return s;
          } else if constexpr (std::is_same_v<T, engine::gmmpack::ModSourceDirect>) {
            return QString::fromStdString(src.url);
          } else if constexpr (std::is_same_v<
                                   T, engine::gmmpack::ModSourceSteamWorkshop>) {
            return QStringLiteral("app ") + QString::number(src.app_id) +
                   QStringLiteral(" item ") + QString::number(src.workshop_item_id);
          } else if constexpr (std::is_same_v<T, engine::gmmpack::ModSourceEmbedded>) {
            return QStringLiteral("%1 bundled files").arg(src.files.size());
          } else {
            return QString::fromStdString(src.resolution);
          }
        },
        mod.source);
  }

  std::optional<int64_t> source_file_size(const ModEntry &mod) {
    return std::visit(
        [](const auto &src) -> std::optional<int64_t> {
          using T = std::decay_t<decltype(src)>;
          if constexpr (std::is_same_v<T, engine::gmmpack::ModSourceNexus>) {
            return src.file_size;
          } else if constexpr (std::is_same_v<T, engine::gmmpack::ModSourceEmbedded>) {
            int64_t total = 0;
            for (const auto &f : src.files)
              total += f.size;
            return total;
          } else {
            return std::nullopt;
          }
        },
        mod.source);
  }

  QString format_size(std::optional<int64_t> bytes) {
    if (!bytes)
      return ModpackInstallWizard::tr("unknown size");
    const double b = static_cast<double>(*bytes);
    if (b < 1024.0)
      return QStringLiteral("%1 B").arg(*bytes);
    if (b < 1024.0 * 1024.0)
      return QStringLiteral("%1 KiB").arg(b / 1024.0, 0, 'f', 1);
    if (b < 1024.0 * 1024.0 * 1024.0)
      return QStringLiteral("%1 MiB").arg(b / (1024.0 * 1024.0), 0, 'f', 1);
    return QStringLiteral("%1 GiB").arg(b / (1024.0 * 1024.0 * 1024.0), 0, 'f', 2);
  }

  QString category_name(ModCategory category) {
    switch (category) {
    case ModCategory::Required:
      return ModpackInstallWizard::tr("Required");
    case ModCategory::Recommended:
      return ModpackInstallWizard::tr("Recommended");
    case ModCategory::Optional:
      return ModpackInstallWizard::tr("Optional");
    }
    return {};
  }

  QString status_icon(const QString &status) {
    if (status == QStringLiteral("downloaded"))
      return QStringLiteral("\u2713");
    if (status == QStringLiteral("downloading"))
      return QStringLiteral("\u25C9");
    if (status == QStringLiteral("failed"))
      return QStringLiteral("\u2717");
    if (status == QStringLiteral("skipped"))
      return QStringLiteral("\u2013");
    return QStringLiteral("\u25CB");
  }

  QWidget *make_empty_note(const QString &text) {
    auto *page   = new QWidget();
    auto *layout = new QVBoxLayout(page);
    layout->addStretch(1);
    auto *label = new QLabel(text, page);
    label->setAlignment(Qt::AlignCenter);
    label->setWordWrap(true);
    layout->addWidget(label);
    layout->addStretch(1);
    return page;
  }

  QScrollArea *wrap_scroll(QWidget *inner) {
    auto *scroll = new QScrollArea();
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidget(inner);
    return scroll;
  }

  // ---------------------------------------------------------------------------
  // Real download pipeline (step 5).
  //
  // Routing reuses engine::Collection's download router: Nexus entries consult
  // the stored account status (API key present = authenticated, premium tier
  // = auto-download), everything else routes on its declared resolution.
  // Auto entries fetch through the Source::Registry providers - the same
  // Interface the main-window pipeline drives. Browser entries open the file
  // page for a manual fetch; external-client entries (Steam Workshop) install
  // outside GMM entirely.
  // ---------------------------------------------------------------------------

  namespace Collection = engine::Collection;

  Collection::SourceResolution declared_resolution(const std::string &raw) {
    if (raw == "browser")
      return Collection::SourceResolution::Browser;
    if (raw == "client-subscription")
      return Collection::SourceResolution::ClientSubscription;
    return Collection::SourceResolution::Api;
  }

  struct DownloadRoute {
    Collection::DownloadPath path = Collection::DownloadPath::Auto;
    QString reason;
    QString open_url;  // set for Browser rows that have a page to open
  };

  QString nexus_file_page(const engine::gmmpack::ModSourceNexus &src) {
    QString url = QStringLiteral("https://www.nexusmods.com/") +
                  QString::fromStdString(src.game_domain) + QStringLiteral("/mods/") +
                  QString::number(src.mod_id) + QStringLiteral("?tab=files");
    return url;
  }

  DownloadRoute route_for(const ModEntry &mod) {
    DownloadRoute route;
    std::visit(
        [&](const auto &src) {
          using T = std::decay_t<decltype(src)>;
          if constexpr (std::is_same_v<T, engine::gmmpack::ModSourceEmbedded>) {
            // Nothing to fetch: the mod's own files are in the pack.
            route.path = Collection::DownloadPath::Embedded;
            route.reason =
                QStringLiteral("bundled in this pack - extracted into the mods folder");
          } else if constexpr (std::is_same_v<T, engine::gmmpack::ModSourceNexus>) {
            const Collection::RouteOutcome outcome = Collection::route_download(
                declared_resolution(src.resolution),
                Collection::Nexus::account_status(),
                Collection::capabilities_for(Collection::SourceNexus::kProvider));
            route.path   = outcome.path;
            route.reason = QString::fromStdString(outcome.reason);
            if (route.path == Collection::DownloadPath::Browser)
              route.open_url = nexus_file_page(src);
          } else if constexpr (std::is_same_v<T, engine::gmmpack::ModSourceDirect>) {
            const Collection::RouteOutcome outcome = Collection::route_download(
                declared_resolution(src.resolution), Collection::AccountStatus{},
                Collection::capabilities_for(Collection::SourceDirect::kProvider));
            route.path   = outcome.path;
            route.reason = QString::fromStdString(outcome.reason);
            if (route.path == Collection::DownloadPath::Browser)
              route.open_url = QString::fromStdString(src.url);
          } else if constexpr (std::is_same_v<T, engine::gmmpack::ModSourceModPub>) {
            const Collection::RouteOutcome outcome = Collection::route_download(
                declared_resolution(src.resolution), Collection::AccountStatus{},
                Collection::capabilities_for(Collection::SourceModPub::kProvider));
            route.path   = outcome.path;
            route.reason = QString::fromStdString(outcome.reason);
          } else if constexpr (std::is_same_v<T, engine::gmmpack::ModSourceLoversLab>) {
            // LoversLab declares browser-only resolution (no public API).
            const Collection::RouteOutcome outcome = Collection::route_download(
                Collection::SourceResolution::Browser, Collection::AccountStatus{},
                Collection::capabilities_for(Collection::SourceLoversLab::kProvider));
            route.path   = outcome.path;
            route.reason = QString::fromStdString(outcome.reason);
            // Numeric file ids map to their canonical file page.
            std::visit(
                [&](const auto &id) {
                  using I = std::decay_t<decltype(id)>;
                  QString num;
                  if constexpr (std::is_same_v<I, int64_t>) {
                    num = QString::number(id);
                  } else {
                    bool numeric = !id.empty();
                    for (char c : id)
                      numeric = numeric && std::isdigit(static_cast<unsigned char>(c));
                    if (numeric)
                      num = QString::fromStdString(id);
                  }
                  if (!num.isEmpty()) {
                    route.open_url =
                        QStringLiteral("https://www.loverslab.com/files/file/") + num +
                        QStringLiteral("/");
                  }
                },
                src.mod_id);
          } else {
            // Steam Workshop: subscription lives in the Steam client.
            route.path   = Collection::DownloadPath::ExternalClient;
            route.reason = QStringLiteral(
                "source downloads through an external client subscription");
          }
        },
        mod.source);
    return route;
  }

  // Map archive sources for automatic fetching and manual pin verification.
  std::optional<engine::Mod> build_engine_mod(const ModEntry &mod) {
    engine::Mod out;
    out.id            = mod.id;
    out.name          = mod.name.empty() ? mod.id : mod.name;
    const bool mapped = std::visit(
        [&](const auto &src) {
          using T = std::decay_t<decltype(src)>;
          if constexpr (std::is_same_v<T, engine::gmmpack::ModSourceNexus>) {
            out.download_source_type       = "nexus";
            out.download_source_id         = std::to_string(src.mod_id);
            out.download_nxm.file_id       = src.file_id.value_or(0);
            out.download_nxm.nexus_domain  = src.game_domain;
            out.download_nxm.update_policy = src.update_policy;
            if (src.version)
              out.version = *src.version;
            if (src.file_name && !src.file_name->empty())
              out.name = *src.file_name;
            // Verify the pack pin before publishing a fetched archive.
            if (src.sha256)
              out.expected_sha256 = *src.sha256;
            if (src.file_size)
              out.expected_file_size = *src.file_size;
            return true;
          } else if constexpr (std::is_same_v<T, engine::gmmpack::ModSourceDirect>) {
            out.download_source_type = "direct";
            out.download_source_id = mod.id;
            out.download_nxm.update_policy = src.update_policy;
            out.download_url         = src.url;
            if (src.version)
              out.version = *src.version;
            if (src.file_name && !src.file_name->empty())
              out.name = *src.file_name;
            if (src.sha256)
              out.expected_sha256 = *src.sha256;
            return true;
          } else if constexpr (std::is_same_v<T, engine::gmmpack::ModSourceModPub>) {
            out.download_source_type = "modpub";
            out.download_nxm.update_policy = src.update_policy;
            std::visit(
                [&](const auto &id) {
                  using I = std::decay_t<decltype(id)>;
                  if constexpr (std::is_same_v<I, int64_t>) {
                    out.download_source_id = std::to_string(id);
                  } else {
                    out.download_source_id = id;
                  }
                },
                src.mod_id);
            if (src.version)
              out.version = *src.version;
            if (src.file_name && !src.file_name->empty())
              out.name = *src.file_name;
            if (src.sha256)
              out.expected_sha256 = *src.sha256;
            return true;
          } else if constexpr (std::is_same_v<T, engine::gmmpack::ModSourceLoversLab>) {
            out.download_source_type = "loverslab";
            out.download_nxm.update_policy = src.update_policy;
            std::visit(
                [&](const auto &id) {
                  using I = std::decay_t<decltype(id)>;
                  if constexpr (std::is_same_v<I, int64_t>) {
                    out.download_source_id = std::to_string(id);
                  } else {
                    out.download_source_id = id;
                  }
                },
                src.mod_id);
            if (src.version)
              out.version = *src.version;
            if (src.file_name && !src.file_name->empty())
              out.name = *src.file_name;
            if (src.sha256)
              out.expected_sha256 = *src.sha256;
            return true;
          }
          return false;
        },
        mod.source);
    if (!mapped)
      return std::nullopt;
    return out;
  }

  namespace fs = std::filesystem;

  bool safe_leaf(const std::string &name) {
    if (name.empty() || name.back() == '.' || name.back() == ' ' ||
        name.find_first_of("/\\:<>|?*\"") != std::string::npos ||
        std::any_of(name.begin(), name.end(), [](unsigned char c) { return c < 32; }))
      return false;
    const auto stem = QString::fromStdString(name).section('.', 0, 0).trimmed().toUpper();
    return stem != "CON" && stem != "PRN" && stem != "AUX" && stem != "NUL" &&
           !(stem.size() == 4 && (stem.startsWith("COM") || stem.startsWith("LPT")) &&
             stem.back().isDigit());
  }

  bool valid_directory(const fs::path &dir) {
    if (!dir.is_absolute() || dir == dir.root_path() ||
        dir.string().find('\0') != std::string::npos)
      return false;
    std::error_code ec;
    fs::path current = dir.root_path();
    for (const auto &part : dir.relative_path()) {
      if (part == "..")
        return false;
      current /= part;
      const auto status = fs::symlink_status(current, ec);
      if (status.type() != fs::file_type::not_found && !fs::is_directory(status))
        return false;
    }
    return true;
  }

  bool missing(const fs::path &path) {
    std::error_code ec;
    return fs::symlink_status(path, ec).type() == fs::file_type::not_found;
  }

  bool archive_matches(const fs::path &path, const engine::Mod &mod) {
    std::error_code ec;
    if (!fs::is_regular_file(fs::symlink_status(path, ec)))
      return false;
    const auto size = fs::file_size(path, ec);
    if (ec || size == 0 || (mod.expected_file_size > 0 &&
                            size != static_cast<uintmax_t>(mod.expected_file_size)))
      return false;
    return mod.expected_sha256.empty() ||
           engine::Source::verify_file_hash(mod.expected_sha256, path.string());
  }

  bool embedded_matches(const fs::path &root,
                        const engine::gmmpack::ModSourceEmbedded &src) {
    if (src.files.empty() || !valid_directory(root))
      return false;
    for (const auto &file : src.files) {
      const auto path = root / file.path;
      std::error_code ec;
      if (!valid_directory(path.parent_path()) ||
          !fs::is_regular_file(fs::symlink_status(path, ec)) ||
          fs::file_size(path, ec) != static_cast<uintmax_t>(file.size) || ec ||
          (!file.sha256.empty() &&
           !engine::Source::verify_file_hash(file.sha256, path.string())))
        return false;
    }
    return true;
  }

  bool workshop_installed(const engine::gmmpack::ModSourceSteamWorkshop &src) {
    if (src.app_id <= 0 || src.app_id > UINT32_MAX || src.workshop_item_id <= 0)
      return false;
    for (const auto &game : engine::GameDetector::detect_steam_games(
             static_cast<uint32_t>(src.app_id), {}, {})) {
      const auto item = game.install_path.parent_path().parent_path() / "workshop" /
                        "content" / std::to_string(src.app_id) /
                        std::to_string(src.workshop_item_id);
      std::error_code ec;
      if (!fs::is_directory(fs::symlink_status(item, ec)))
        continue;
      for (fs::recursive_directory_iterator it(item, ec), end; !ec && it != end;
           it.increment(ec)) {
        if (fs::is_regular_file(it->symlink_status(ec)) && it->file_size(ec) > 0 && !ec)
          return true;
      }
    }
    return false;
  }

  // One fetch on a worker thread: provider lookup, archive-name resolution,
  // staged fetch into dest_dir, then a queued completion callback.
  // No Q_OBJECT needed - results travel back via queued functor invokes.
  class FetchThread : public QThread {
  public:
    using ProgressFn = std::function<void(int64_t, int64_t)>;
    using MetaFn     = std::function<void(const std::string &, const std::string &)>;
    using DoneFn = std::function<void(bool, const std::string &, const std::string &,
                                      const std::string &)>;

    FetchThread(QString id, engine::Mod mod, std::filesystem::path dest_dir,
                std::atomic_bool *cancel, ProgressFn on_progress, MetaFn on_meta,
                DoneFn on_done, bool size_declared, QObject *parent = nullptr)
        : QThread(parent), id_(std::move(id)), mod_(std::move(mod)),
          dest_dir_(std::move(dest_dir)), cancel_(cancel),
          on_progress_(std::move(on_progress)), on_meta_(std::move(on_meta)),
          done_(std::move(on_done)), size_declared_(size_declared) {}

    void run() override {
      const auto &nxm = mod_.download_nxm;
      if (mod_.download_source_type == "nexus" && mod_.download_url.empty() &&
          nxm.file_id <= 0 &&
          !engine::Source::Nexus::Provider::allows_file_selection(nxm.update_policy)) {
        on_done_(false, {}, "Exact Nexus download requires a file ID");
        return;
      }
      if (!valid_directory(dest_dir_)) {
        on_done_(false, {}, "invalid downloads directory");
        return;
      }
      std::error_code ec;
      fs::create_directories(dest_dir_, ec);
      if (ec) {
        on_done_(false, {}, "cannot create downloads dir: " + ec.message());
        return;
      }
      // Providers supply no trusted resume identity. Never append to an
      // existing file based on length alone, or expose a partial as complete.
      QTemporaryDir staging(QString::fromStdString((dest_dir_ / ".gmm-XXXXXX").string()));
      if (!staging.isValid()) {
        on_done_(false, {}, "cannot stage download");
        return;
      }
      const auto staged_dir = QFileInfo(staging.path()).filesystemFilePath();
      engine::PipelineContext ctx;
      ctx.on_download_meta = on_meta_;
      ctx.should_abort = [this]() {
        return cancel_ != nullptr && cancel_->load();
      };
      ctx.on_progress = [this](int64_t downloaded, int64_t total, double /*speed*/) {
        on_progress_(downloaded, total);
      };

      engine::FetchStage stage;
      if (!stage.execute_to(mod_, ctx, staged_dir, size_declared_)) {
        on_done_(false, {}, ctx.download_paused ? "download cancelled" : ctx.error_message);
        return;
      }
      if (!safe_leaf(mod_.archive_filename)) {
        on_done_(false, {}, "missing or unsafe archive filename");
        return;
      }
      const auto partial = staged_dir / mod_.archive_filename;
      const auto dest = dest_dir_ / mod_.archive_filename;
      if (!fs::is_regular_file(fs::symlink_status(partial, ec)) ||
          fs::file_size(partial, ec) == 0 || ec ||
          (digest_ = engine::Source::compute_file_sha256(partial.string())).empty()) {
        on_done_(false, {}, "cannot verify downloaded archive");
        return;
      }
      if (ctx.should_abort()) {
        on_done_(false, {}, "download cancelled");
        return;
      }
      if (!missing(dest)) {
        if (mod_.expected_sha256.empty() || !archive_matches(dest, mod_) ||
            !engine::Source::verify_file_hash(digest_, dest.string())) {
          on_done_(false, {}, "destination exists and cannot be verified");
          return;
        }
      } else if (engine::rename_no_replace(partial, dest)) {
        on_done_(false, {}, "cannot publish downloaded archive");
        return;
      }
      on_done_(true, dest.string(), {});
    }

  private:
    QString id_;
    engine::Mod mod_;
    std::filesystem::path dest_dir_;
    std::atomic_bool *cancel_;
    ProgressFn on_progress_;
    MetaFn on_meta_;
    DoneFn done_;
    std::string digest_;
    void on_done_(bool ok, const std::string &archive, const std::string &error) {
      done_(ok, archive, error, digest_);
    }
    bool size_declared_;
  };

}  // namespace

bool ModpackInstallWizard::preflight_downloads(const engine::gmmpack::Gmmpack &pack,
                                               QWidget *parent) {
  QStringList unsupported;
  for (const auto &mod : pack.mods) {
    if (mod.category != ModCategory::Required ||
        route_for(mod).path != Collection::DownloadPath::Browser)
      continue;

    // verify_file_hash compares the archive's lowercase hex digest verbatim.
    const auto expected = build_engine_mod(mod);
    if (expected && expected->expected_sha256.size() == 64 &&
        expected->expected_sha256.find_first_not_of("0123456789abcdef") ==
            std::string::npos)
      continue;

    const auto id = QString::fromStdString(mod.id);
    const auto label = mod.name.empty()
                           ? id
                           : QStringLiteral("%1 (%2)").arg(QString::fromStdString(mod.name), id);
    unsupported << tr("%1 — %2").arg(label, source_provider(mod));
  }
  if (unsupported.isEmpty())
    return true;

  QMessageBox warning(parent);
  warning.setIcon(QMessageBox::Warning);
  warning.setWindowTitle(tr("Cannot verify required downloads"));
  warning.setTextFormat(Qt::PlainText);
  warning.setText(tr("These required browser downloads lack a usable SHA-256 checksum. "
                     "Ask the pack author to include the trusted SHA-256 for each archive "
                     "as 64 lowercase hexadecimal characters, then import the updated pack."));
  warning.setInformativeText(tr("Show Details to see the affected mods."));
  warning.setDetailedText(unsupported.join(QLatin1Char('\n')));
  warning.exec();
  return false;
}

ModpackInstallWizard::ModpackInstallWizard(engine::gmmpack::Gmmpack pack, Mode mode,
                                           QWidget *parent)
    : QDialog(parent), pack_(std::move(pack)), mode_(mode) {
  const QString pack_name = QString::fromStdString(pack_.manifest.info.name);
  setWindowTitle(pack_name.isEmpty() ? tr("Modpack Preview")
                                     : tr("Modpack Preview: %1").arg(pack_name));
  resize(900, 600);
  setMinimumSize(720, 480);

  build_steps();

  // Seed persisted step state from pack defaults.
  for (const auto &group : pack_.manifest.choice_groups) {
    const QString gid = QString::fromStdString(group.id);
    if (group.mode == "exactly-one" && !group.member_mod_ids.empty()) {
      choice_selections_[gid] =
          QStringList(QString::fromStdString(group.member_mod_ids.front()));
    } else {
      choice_selections_[gid] = QStringList();
    }
  }
  // Programmatically constructed packs can bypass parse_ini_document.
  for (auto &entry : pack_.ini_edits) {
    for (auto &tweak : entry.tweaks) {
      if (tweak.status == "required")
        tweak.enabled = true;
      const auto key = engine::modpack::ini_tweak_key(entry.target_file, tweak.id);
      ini_enabled_[QString::fromStdString(key)] = tweak.enabled;
    }
  }
  for (const auto &mod : pack_.mods) {
    download_status_[QString::fromStdString(mod.id)] = QStringLiteral("pending");
  }
  rebuild_patch_plan();

  auto *layout   = new QHBoxLayout(this);
  auto *splitter = new QSplitter(Qt::Horizontal, this);
  layout->addWidget(splitter);

  sidebar_ = new QListWidget(splitter);
  sidebar_->setMinimumWidth(140);
  sidebar_->setMaximumWidth(220);
  for (const auto &step : steps_) {
    auto *item = new QListWidgetItem(step.title, sidebar_);
    item->setData(Qt::UserRole, static_cast<int>(step.id));
    if (step.skipped) {
      item->setFlags(item->flags() & ~Qt::ItemIsSelectable & ~Qt::ItemIsEnabled);
    }
  }
  splitter->addWidget(sidebar_);
  connect(sidebar_, &QListWidget::itemClicked, this,
          &ModpackInstallWizard::on_step_clicked);

  auto *right        = new QWidget(splitter);
  auto *right_layout = new QVBoxLayout(right);
  right_layout->setContentsMargins(0, 0, 0, 0);
  auto *preview = new QLabel(
      tr("Installation and patches are previews. Downloads and extraction write files "
         "immediately. Profile INI changes require confirmation."), right);
  preview->setWordWrap(true);
  right_layout->addWidget(preview);
  stack_ = new QStackedWidget(right);
  build_pages();
  right_layout->addWidget(stack_, 1);

  auto *nav = new QHBoxLayout();
  nav->addStretch(1);
  auto *cancel_button = new QPushButton(tr("Cancel"), right);
  back_button_        = new QPushButton(tr("< Back"), right);
  next_button_        = new QPushButton(tr("Next >"), right);
  next_button_->setDefault(true);
  nav->addWidget(cancel_button);
  nav->addWidget(back_button_);
  nav->addWidget(next_button_);
  right_layout->addLayout(nav);
  splitter->addWidget(right);
  splitter->setStretchFactor(0, 3);
  splitter->setStretchFactor(1, 7);

  connect(back_button_, &QPushButton::clicked, this, &ModpackInstallWizard::on_back);
  connect(next_button_, &QPushButton::clicked, this, &ModpackInstallWizard::on_next);
  connect(cancel_button, &QPushButton::clicked, this, &ModpackInstallWizard::on_cancel);

  go_to(0);
  refresh_chrome();
}

ModpackInstallWizard::~ModpackInstallWizard() {
  // Providers poll the cancel flag. An embedded install finishes its current
  // transaction before the immutable pack it borrows can be destroyed.
  fetch_cancel_.store(true);
  if (fetch_thread_ != nullptr) {
    fetch_thread_->wait();
    delete fetch_thread_;
    fetch_thread_ = nullptr;
  }
}

void ModpackInstallWizard::rebuild_patch_plan() {
  auto [chains, diagnostics] = engine::gmmpack::build_patch_chains(pack_.patches);
  patch_chains_              = std::move(chains);
  QStringList errors;
  for (const auto &d : diagnostics) {
    if (d.severity == engine::gmmpack::Diagnostic::Severity::Error) {
      errors << QString::fromStdString(d.path + ": " + d.message);
    }
  }
  std::map<std::string, size_t> mod_counts;
  for (const auto &mod : pack_.mods)
    ++mod_counts[mod.id];
  for (const auto &chain : patch_chains_) {
    if (mod_counts[chain.mod_id] != 1)
      errors << tr("Missing or ambiguous patch mod %1").arg(QString::fromStdString(chain.mod_id));
  }
  patch_plan_error_ = errors.join(QStringLiteral("\n"));
}

std::vector<QString> ModpackInstallWizard::ordered_download_ids() const {
  std::vector<const ModEntry *> ordered;
  for (const auto &mod : pack_.mods)
    ordered.push_back(&mod);
  std::stable_sort(ordered.begin(), ordered.end(),
                   [](const ModEntry *a, const ModEntry *b) {
                     return a->phase < b->phase;
                   });
  std::vector<QString> ids;
  ids.reserve(ordered.size());
  for (const ModEntry *mod : ordered)
    ids.push_back(QString::fromStdString(mod->id));
  return ids;
}

void ModpackInstallWizard::pump_download_queue() {
  if (fetch_thread_ != nullptr)
    return;  // one in-flight fetch at a time
  while (!download_queue_.empty()) {
    const QString next = download_queue_.front();
    download_queue_.pop_front();
    const QString status = download_status_.value(next);
    if (status != QStringLiteral("pending") && status != QStringLiteral("failed") &&
        status != QStringLiteral("queued")) {
      continue;  // skipped or finished while queued
    }
    const ModEntry *mod = find_mod(pack_, next.toStdString());
    if (mod == nullptr)
      continue;
    const auto path = route_for(*mod).path;
    if (path == Collection::DownloadPath::Embedded) {
      extract_bundled_mod(next);
      if (fetch_thread_ != nullptr)
        return;
      continue;
    }
    if (path != Collection::DownloadPath::Auto) {
      continue;  // browser/external rows never auto-fetch
    }
    start_fetch(next);
    return;
  }
  refresh_downloads_ui();
}

void ModpackInstallWizard::start_fetch(const QString &mod_id) {
  const ModEntry *mod = find_mod(pack_, mod_id.toStdString());
  if (mod == nullptr)
    return;
  const std::optional<engine::Mod> engine_mod = build_engine_mod(*mod);
  if (!engine_mod.has_value())
    return;

  const QString dest_dir = downloads_dir();
  if (!std::filesystem::path(dest_dir.toStdString()).is_absolute()) {
    download_queue_.clear();
    download_error_[mod_id] = tr("Choose an absolute downloads folder first.");
    download_status_[mod_id] = QStringLiteral("failed");
    refresh_downloads_ui();
    return;
  }

  download_status_[mod_id] = QStringLiteral("downloading");
  download_error_.remove(mod_id);
  download_fraction_[mod_id] = 0.0;
  active_download_id_        = mod_id;
  fetch_cancel_.store(false);
  refresh_downloads_ui();

  // Callbacks marshal back onto this (UI) thread; the fetch runs on its
  // own thread through the Source::Registry provider.
  auto on_progress = [this, mod_id](int64_t downloaded, int64_t total) {
    QMetaObject::invokeMethod(
        this,
        [this, mod_id, downloaded, total]() {
          on_fetch_progress(mod_id, downloaded, total);
        },
        Qt::QueuedConnection);
  };
  auto on_meta = [this, mod_id](const std::string &archive,
                                const std::string &display) {
    QMetaObject::invokeMethod(
        this,
        [this, mod_id, archive, display]() {
          on_fetch_meta(mod_id, QString::fromStdString(archive),
                        QString::fromStdString(display));
        },
        Qt::QueuedConnection);
  };
  auto on_done = [this, mod_id](bool ok, const std::string &archive,
                                const std::string &error, const std::string &digest) {
    QMetaObject::invokeMethod(
        this,
        [this, mod_id, ok, archive, error, digest]() {
          if (ok)
            fetched_sha256_[mod_id] = QString::fromStdString(digest);
          on_fetch_done(mod_id, ok, QString::fromStdString(archive),
                        QString::fromStdString(error));
        },
        Qt::QueuedConnection);
  };
  const auto *nexus = std::get_if<engine::gmmpack::ModSourceNexus>(&mod->source);
  // A declared zero is a constraint even for latest. Legacy exports with an
  // unresolved zero must be regenerated rather than silently relaxing a pin.
  const bool size_declared = nexus && nexus->file_size.has_value();
  auto *thread  = new FetchThread(mod_id, *engine_mod,
                                  std::filesystem::path(dest_dir.toStdString()),
                                  &fetch_cancel_, std::move(on_progress),
                                  std::move(on_meta), std::move(on_done),
                                  size_declared, this);
  fetch_thread_ = thread;
  connect(thread, &QThread::finished, this, [this, thread]() {
    if (fetch_thread_ != thread)
      return;  // torn down in the dtor
    fetch_thread_ = nullptr;
    thread->deleteLater();
    pump_download_queue();
  });
  thread->start();
}

QString ModpackInstallWizard::step_title(Step step) {
  switch (step) {
  case Step::Intro:
    return tr("Intro");
  case Step::Paths:
    return tr("Paths");
  case Step::Choices:
    return tr("Choices");
  case Step::IniTweaks:
    return tr("INI Tweaks");
  case Step::Downloads:
    return tr("Downloads");
  case Step::RunTools:
    return tr("Tool preview");
  case Step::Patches:
    return tr("Patches");
  case Step::Finishing:
    return tr("Planned Actions");
  case Step::End:
    return tr("End");
  }
  return {};
}

void ModpackInstallWizard::build_steps() {
  const std::vector<Step> order = {
      Step::Intro,    Step::Paths,   Step::Choices,   Step::IniTweaks, Step::Downloads,
      Step::RunTools, Step::Patches, Step::Finishing, Step::End,
  };
  for (Step id : order) {
    StepState state;
    state.id    = id;
    state.title = step_title(id);
    // Append mode reuses the existing instance: Paths already exist.
    state.skipped = (id == Step::Paths && mode_ == Mode::Append);
    state.visited = state.skipped;
    steps_.push_back(state);
  }
  // First visible step counts as visited.
  for (auto &step : steps_) {
    if (!step.skipped) {
      step.visited = true;
      break;
    }
  }
}

void ModpackInstallWizard::build_pages() {
  stack_->addWidget(wrap_scroll(build_intro_page()));      // Intro
  stack_->addWidget(wrap_scroll(build_paths_page()));      // Paths
  stack_->addWidget(wrap_scroll(build_choices_page()));    // Choices
  stack_->addWidget(wrap_scroll(build_ini_page()));        // INI Tweaks
  stack_->addWidget(build_downloads_page());               // Downloads
  stack_->addWidget(wrap_scroll(build_run_tools_page()));  // Run Tools
  stack_->addWidget(build_patches_page());                 // Patches
  stack_->addWidget(wrap_scroll(build_finishing_page()));  // Finishing
  stack_->addWidget(wrap_scroll(build_end_page()));        // End
}

void ModpackInstallWizard::go_to(int index) {
  if (index < 0 || index >= static_cast<int>(steps_.size()))
    return;
  if (steps_[index].skipped)
    return;
  current_                 = index;
  steps_[current_].visited = true;
  stack_->setCurrentIndex(current_);
  on_page_entered(current_);
  refresh_chrome();
}

void ModpackInstallWizard::on_next() {
  // Gate: every exactly-one choice group needs a selection.
  if (steps_[current_].id == Step::Choices && !choices_complete()) {
    QMessageBox::information(this, tr("Choices"),
                             tr("Please pick one mod for each required choice group."));
    return;
  }
  // Gate: required downloads must finish first.
  if (steps_[current_].id == Step::Downloads && !verify_required_downloads()) {
    QMessageBox::information(this, tr("Downloads"),
                             tr("Required mods are missing or incomplete. "
                                "Wait for them to finish or fix failures first."));
    return;
  }
  int next = current_ + 1;
  while (next < static_cast<int>(steps_.size()) && steps_[next].skipped) {
    ++next;
  }
  if (next >= static_cast<int>(steps_.size())) {
    if (!verify_required_downloads()) {
      go_to(static_cast<int>(Step::Downloads));
      return;
    }
    if (save_selected_inis())
      accept();
    return;
  }
  go_to(next);
}

void ModpackInstallWizard::on_back() {
  int prev = current_ - 1;
  while (prev >= 0 && steps_[prev].skipped)
    --prev;
  if (prev >= 0)
    go_to(prev);
}

void ModpackInstallWizard::on_cancel() {
  if (current_ > 0) {
    const auto answer =
        QMessageBox::question(this, tr("Modpack Preview"),
                              tr("Close the preview? Unsaved choices will be lost. "
                                 "Downloaded and extracted files will remain."));
    if (answer != QMessageBox::Yes)
      return;
  }
  reject();
}

void ModpackInstallWizard::on_step_clicked(QListWidgetItem *item) {
  const int index = sidebar_->row(item);
  if (index >= 0 && steps_[index].visited && !steps_[index].skipped) {
    if (index > static_cast<int>(Step::Downloads) && index > current_ &&
        !verify_required_downloads())
      go_to(static_cast<int>(Step::Downloads));
    else
      go_to(index);
  }
  refresh_chrome();
}

void ModpackInstallWizard::refresh_chrome() {
  const QPalette palette = this->palette();
  const QColor dim       = palette.color(QPalette::Disabled, QPalette::WindowText);
  for (int i = 0; i < static_cast<int>(steps_.size()); ++i) {
    auto *item    = sidebar_->item(i);
    QString label = steps_[i].title;
    QFont font    = item->font();
    if (steps_[i].skipped) {
      font.setStrikeOut(true);
      font.setBold(false);
      item->setForeground(dim);
    } else if (i == current_) {
      font.setBold(true);
      font.setStrikeOut(false);
      label = QStringLiteral("\u25CF ") + label;
    } else {
      font.setBold(false);
      font.setStrikeOut(false);
      label = QStringLiteral("\u25CB ") + label;
    }
    item->setFont(font);
    item->setText(label);
  }
  sidebar_->setCurrentRow(current_);

  // Back is hidden on the first visible step.
  int first = 0;
  while (first < static_cast<int>(steps_.size()) && steps_[first].skipped) {
    ++first;
  }
  back_button_->setVisible(current_ != first);
  const bool is_last = current_ == static_cast<int>(steps_.size()) - 1;
  const bool can_save = mode_ == Mode::Append && !ini_rows_.empty();
  next_button_->setText(is_last ? (can_save ? tr("Finish") : tr("Close")) : tr("Next >"));
  refresh_next_enabled();
}

void ModpackInstallWizard::refresh_next_enabled() {
  if (steps_[current_].id == Step::Downloads) {
    // Keep the chosen mods path fixed until all requested installs settle.
    const bool busy = embedded_install_pending();
    sidebar_->setEnabled(!busy);
    back_button_->setEnabled(!busy);
    next_button_->setEnabled(downloads_complete());
  } else {
    next_button_->setEnabled(true);
  }
}

bool ModpackInstallWizard::choices_complete() const {
  for (const auto &group : pack_.manifest.choice_groups) {
    if (group.mode != "exactly-one")
      continue;
    const QString gid = QString::fromStdString(group.id);
    if (choice_selections_.value(gid).isEmpty())
      return false;
  }
  return true;
}

bool ModpackInstallWizard::embedded_install_pending() const {
  for (const auto &mod : pack_.mods) {
    if (!std::holds_alternative<engine::gmmpack::ModSourceEmbedded>(mod.source))
      continue;
    const auto status = download_status_.value(QString::fromStdString(mod.id));
    if (status == QStringLiteral("queued") || status == QStringLiteral("downloading"))
      return true;
  }
  return false;
}

// Recheck at navigation time, never hash archives on progress callbacks.
bool ModpackInstallWizard::verify_required_downloads() {
  if (!downloads_complete())
    return false;
  for (const auto &mod : pack_.mods) {
    if (mod.category != ModCategory::Required)
      continue;
    const auto mid = QString::fromStdString(mod.id);
    bool present = false;
    if (const auto *steam =
            std::get_if<engine::gmmpack::ModSourceSteamWorkshop>(&mod.source)) {
      present = workshop_installed(*steam);
    } else if (const auto *embedded =
                   std::get_if<engine::gmmpack::ModSourceEmbedded>(&mod.source)) {
      const auto root = fs::path(mods_dir().toStdString()) / mod.id;
      present = embedded_matches(root, *embedded);
    } else if (auto expected = build_engine_mod(mod)) {
      if (fetched_sha256_.contains(mid)) {
        expected->expected_sha256 = fetched_sha256_.value(mid).toStdString();
        expected->expected_file_size = 0;
      }
      const fs::path file(download_archive_.value(mid).toStdString());
      const fs::path dir(downloads_dir().toStdString());
      std::error_code ec;
      present = valid_directory(dir) && fs::equivalent(file.parent_path(), dir, ec) &&
                archive_matches(file, *expected);
    }
    if (!present) {
      download_status_[mid] = QStringLiteral("failed");
      download_error_[mid] = tr("Required content is missing or no longer matches.");
      refresh_downloads_ui();
      return false;
    }
  }
  return true;
}

bool ModpackInstallWizard::downloads_complete() const {
  if (embedded_install_pending())
    return false;
  for (const auto &mod : pack_.mods) {
    if (mod.category != ModCategory::Required)
      continue;
    const QString status = download_status_.value(QString::fromStdString(mod.id));
    if (status != QStringLiteral("downloaded"))
      return false;
  }
  return true;
}

QString ModpackInstallWizard::mod_display_name(const std::string &id) const {
  const ModEntry *mod = find_mod(pack_, id);
  if (mod != nullptr && !mod->name.empty())
    return QString::fromStdString(mod->name);
  return QString::fromStdString(id);
}

QString ModpackInstallWizard::instance_root() const {
  return instance_root_edit_ ? instance_root_edit_->text() : QString();
}

QString ModpackInstallWizard::mods_dir() const {
  if (mods_dir_edit_ && !mods_dir_edit_->text().isEmpty())
    return mods_dir_edit_->text();
  return instance_root().isEmpty() ? QString() : instance_root() + QStringLiteral("/mods");
}

QString ModpackInstallWizard::downloads_dir() const {
  if (downloads_dir_edit_ && !downloads_dir_edit_->text().isEmpty())
    return downloads_dir_edit_->text();
  if (!instance_root().isEmpty())
    return instance_root() + QStringLiteral("/downloads");
  if (mods_dir().isEmpty() || !valid_directory(QFileInfo(mods_dir()).filesystemFilePath()))
    return {};
  return QDir::cleanPath(mods_dir() + QStringLiteral("/../downloads"));
}

QString ModpackInstallWizard::profile_path() const {
  return profile_path_edit_ ? profile_path_edit_->text() : QString();
}

void ModpackInstallWizard::set_paths(const QString &instance_root,
                                     const QString &mods_dir,
                                     const QString &downloads_dir,
                                     const QString &profile_path) {
  if (instance_root_edit_ != nullptr)
    instance_root_edit_->setText(instance_root);
  if (mods_dir_edit_ != nullptr)
    mods_dir_edit_->setText(mods_dir);
  if (downloads_dir_edit_ != nullptr)
    downloads_dir_edit_->setText(downloads_dir);
  if (profile_path_edit_ != nullptr)
    profile_path_edit_->setText(profile_path);
}

// ---------------------------------------------------------------------------
// Page builders
// ---------------------------------------------------------------------------

QWidget *ModpackInstallWizard::build_intro_page() {
  auto *page       = new QWidget();
  auto *layout     = new QVBoxLayout(page);
  const auto &info = pack_.manifest.info;

  auto *name = new QLabel(
      QString::fromStdString(info.name.empty() ? pack_.manifest.id : info.name), page);
  QFont title_font = name->font();
  title_font.setPointSize(title_font.pointSize() + 6);
  title_font.setBold(true);
  name->setFont(title_font);
  name->setWordWrap(true);
  layout->addWidget(name);

  if (!info.author.empty()) {
    layout->addWidget(
        new QLabel(tr("by %1").arg(QString::fromStdString(info.author)), page));
  }
  if (!info.description.empty()) {
    auto *desc = new QLabel(QString::fromStdString(info.description), page);
    desc->setWordWrap(true);
    layout->addWidget(desc);
  }
  if (!info.homepage.empty()) {
    auto *link =
        new QLabel(QStringLiteral("<a href=\"%1\">%1</a>")
                       .arg(QString::fromStdString(info.homepage).toHtmlEscaped()),
                   page);
    link->setOpenExternalLinks(true);
    link->setWordWrap(true);
    layout->addWidget(link);
  }

  QStringList dates;
  if (!info.created_at.empty())
    dates << tr("Created: %1").arg(QString::fromStdString(info.created_at));
  if (!info.updated_at.empty())
    dates << tr("Updated: %1").arg(QString::fromStdString(info.updated_at));
  if (!dates.isEmpty()) {
    auto *dates_label = new QLabel(dates.join(QStringLiteral("  |  ")), page);
    dates_label->setWordWrap(true);
    layout->addWidget(dates_label);
  }

  layout->addWidget(new QLabel(
      tr("%1 mods, revision %2").arg(pack_.mods.size()).arg(pack_.manifest.revision),
      page));

  if (!pack_.manifest.tools.empty()) {
    auto *tools_box    = new QGroupBox(tr("Required tools"), page);
    auto *tools_layout = new QVBoxLayout(tools_box);
    for (const auto &tool : pack_.manifest.tools) {
      QString entry = QString::fromStdString(tool.name.empty() ? tool.id : tool.name);
      if (!tool.homepage.empty()) {
        entry += QStringLiteral(" (<a href=\"%1\">%1</a>)")
                     .arg(QString::fromStdString(tool.homepage).toHtmlEscaped());
      }
      auto *tool_label = new QLabel(entry, tools_box);
      tool_label->setOpenExternalLinks(true);
      tool_label->setWordWrap(true);
      tools_layout->addWidget(tool_label);
    }
    layout->addWidget(tools_box);
  }

  layout->addStretch(1);
  return page;
}

QWidget *ModpackInstallWizard::build_paths_page() {
  auto *page   = new QWidget();
  auto *layout = new QVBoxLayout(page);
  layout->addWidget(
      new QLabel(tr("Choose paths for downloads and extraction. No instance will be created."), page));

  auto *form          = new QFormLayout();
  instance_root_edit_ = new QLineEdit(page);
  mods_dir_edit_      = new QLineEdit(page);
  downloads_dir_edit_ = new QLineEdit(page);
  profile_path_edit_  = new QLineEdit(page);

  auto add_row = [&](const QString &label, QLineEdit *edit) {
    auto *row        = new QWidget(page);
    auto *row_layout = new QHBoxLayout(row);
    row_layout->setContentsMargins(0, 0, 0, 0);
    row_layout->addWidget(edit, 1);
    auto *browse = new QPushButton(tr("Browse..."), row);
    connect(browse, &QPushButton::clicked, this, [this, edit]() {
      on_browse_path(edit);
    });
    row_layout->addWidget(browse);
    form->addRow(label, row);
  };
  add_row(tr("Instance root:"), instance_root_edit_);
  add_row(tr("Mods directory:"), mods_dir_edit_);
  add_row(tr("Downloads directory:"), downloads_dir_edit_);
  add_row(tr("Profile path:"), profile_path_edit_);
  layout->addLayout(form);
  layout->addStretch(1);
  return page;
}

QWidget *ModpackInstallWizard::build_choices_page() {
  if (pack_.manifest.choice_groups.empty()) {
    return make_empty_note(tr("No choices to make."));
  }
  auto *page   = new QWidget();
  auto *layout = new QVBoxLayout(page);
  for (const auto &group : pack_.manifest.choice_groups) {
    const QString gid = QString::fromStdString(group.id);
    auto *box         = new QGroupBox(
        QString::fromStdString(group.name.empty() ? group.id : group.name) +
            (group.mode == "exactly-one" ? tr(" (pick one)")
                                         : tr(" (pick at most one)")),
        page);
    auto *box_layout          = new QVBoxLayout(box);
    const bool exactly_one    = group.mode == "exactly-one";
    QButtonGroup *radio_group = nullptr;
    if (exactly_one) {
      radio_group = new QButtonGroup(box);
      radio_group->setExclusive(true);
    }
    for (const auto &member_id : group.member_mod_ids) {
      const QString mid   = QString::fromStdString(member_id);
      const QString label = mod_display_name(member_id);
      const bool selected = choice_selections_.value(gid).contains(mid);
      if (exactly_one) {
        auto *radio = new QRadioButton(label, box);
        radio->setChecked(selected);
        radio->setProperty("group_id", gid);
        radio->setProperty("mod_id", mid);
        radio_group->addButton(radio);
        connect(radio, &QRadioButton::toggled, this,
                &ModpackInstallWizard::on_choice_toggled);
        box_layout->addWidget(radio);
      } else {
        auto *check = new QCheckBox(label, box);
        check->setChecked(selected);
        check->setProperty("group_id", gid);
        check->setProperty("mod_id", mid);
        connect(check, &QCheckBox::toggled, this,
                &ModpackInstallWizard::on_choice_toggled);
        box_layout->addWidget(check);
      }
    }
    layout->addWidget(box);
  }
  layout->addStretch(1);
  return page;
}

QWidget *ModpackInstallWizard::build_ini_page() {
  if (pack_.ini_edits.empty()) {
    return make_empty_note(tr("No INI tweaks to configure."));
  }
  auto *page   = new QWidget();
  auto *layout = new QVBoxLayout(page);
  auto *note = new QLabel(
      tr("Preview only until you select a file and confirm. Uncheck a saved tweak to "
         "undo its changes. Keys edited or deleted since applying it are left alone."), page);
  note->setWordWrap(true);
  layout->addWidget(note);
  for (const auto &entry : pack_.ini_edits) {
    // Convert once at the boundary: the typed status and the optional source
    // come from the shared INI engine, never from the pack's raw status string.
    const auto file  = engine::gmmpack::to_edit_file(entry);
    auto *box        = new QGroupBox(QString::fromStdString(file.target_file), page);
    auto *box_layout = new QVBoxLayout(box);
    auto &row = ini_rows_.emplace_back();
    row.status = new QLabel(tr("Preview only. No existing profile selected."), box);
    row.status->setTextFormat(Qt::PlainText);
    row.status->setWordWrap(true);
    box_layout->addWidget(row.status);
    row.save = new QCheckBox(tr("Save this file on Finish"), box);
    row.save->setEnabled(false);
    box_layout->addWidget(row.save);
    row.undo = new QPushButton(tr("Undo all saved tweaks in this file…"), box);
    row.undo->hide();
    connect(row.undo, &QPushButton::clicked, this, [this, index = ini_rows_.size() - 1] {
      save_selected_inis(&ini_rows_[index]);
    });
    box_layout->addWidget(row.undo);
    for (const auto &tweak : file.tweaks) {
      const QString tid = QString::fromStdString(
          engine::modpack::ini_tweak_key(file.target_file, tweak.id));
      const bool required = tweak.status == engine::modpack::TweakStatus::Required;
      QString label       = QString::fromStdString(tweak.name);
      label += required ? tr(" (required)") : tr(" (recommended)");
      if (tweak.source_mod_id && !tweak.source_mod_id->empty()) {
        label += tr(" [from %1]").arg(mod_display_name(*tweak.source_mod_id));
      }
      auto *check = new QCheckBox(label, box);
      row.tweaks.push_back(check);
      check->setToolTip(QStringLiteral("<pre>%1</pre>").arg(
          QString::fromStdString(tweak.content).toHtmlEscaped()));
      check->setProperty("tweak_id", tid);
      if (required) {
        check->setChecked(tweak.enabled);
        check->setEnabled(false);
      } else {
        check->setChecked(ini_enabled_.value(tid, tweak.enabled));
        connect(check, &QCheckBox::toggled, this,
                &ModpackInstallWizard::on_ini_toggled);
      }
      box_layout->addWidget(check);
    }
    layout->addWidget(box);
  }
  // Allow undo on reopening without having to fetch the pack again.
  save_ini_only_ = new QPushButton(tr("Save selected INIs and close"), page);
  save_ini_only_->hide();
  connect(save_ini_only_, &QPushButton::clicked, this, [this] {
    if (std::none_of(ini_rows_.begin(), ini_rows_.end(),
                     [](const IniRow &row) { return row.save->isChecked(); })) {
      QMessageBox::information(this, tr("INI Tweaks"), tr("Select a file to save first."));
      return;
    }
    if (save_selected_inis())
      accept();
  });
  layout->addWidget(save_ini_only_);
  layout->addStretch(1);
  return page;
}

void ModpackInstallWizard::set_ini_profile(const std::filesystem::path &directory) {
  if (mode_ != Mode::Append || !save_ini_only_)
    return;
  std::map<std::string, int> counts;
  for (const auto &entry : pack_.ini_edits)
    ++counts[engine::modpack::normalize_ini_target(entry.target_file)];
  for (size_t i = 0; i < ini_rows_.size(); ++i) {
    auto &row = ini_rows_[i];
    const auto file = engine::gmmpack::to_edit_file(pack_.ini_edits[i]);
    if (counts.at(engine::modpack::normalize_ini_target(file.target_file)) != 1) {
      row.status->setText(tr("Preview only. Duplicate INI target."));
      continue;
    }
    std::string error;
    row.preview = engine::modpack::load_profile_ini(directory, pack_.manifest.id, file, error);
    if (!row.preview) {
      row.status->setText(tr("Preview only. %1").arg(QString::fromStdString(error)));
      continue;
    }
    row.status->setText(QString::fromStdString(row.preview->path.string()));
    row.save->setEnabled(true);
    row.undo->setVisible(row.preview->can_undo);
    if (!row.preview->choices.empty())
      save_ini_only_->show();
    for (size_t j = 0; j < file.tweaks.size(); ++j) {
      const auto &t = file.tweaks[j];
      auto saved = row.preview->choices.find(t.id);
      if (saved != row.preview->choices.end() &&
          t.status != engine::modpack::TweakStatus::Required)
        row.tweaks[j]->setChecked(saved->second);
    }
  }
}

bool ModpackInstallWizard::save_selected_inis(IniRow *undo) {
  // Freeze both the target and the choices shown in the modal confirmation.
  struct Pending {
    size_t index;
    engine::modpack::ProfileIni preview;
    engine::modpack::IniEditFile file;
  };
  std::vector<Pending> pending;
  QStringList files;
  QStringList details;
  for (size_t i = 0; i < ini_rows_.size(); ++i) {
    const auto &row = ini_rows_[i];
    if (!row.preview || (undo ? &row != undo : !row.save->isChecked()))
      continue;
    pending.push_back({i, *row.preview, engine::gmmpack::to_edit_file(pack_.ini_edits[i])});
    files << QString::fromStdString(row.preview->path.string());
    if (undo)
      break;
    details << files.back();
    for (size_t j = 0; j < row.tweaks.size(); ++j) {
      auto &tweak = pending.back().file.tweaks[j];
      tweak.enabled = row.tweaks[j]->isChecked();
      details << (tweak.enabled ? tr("Enable %1") : tr("Disable %1"))
                     .arg(QString::fromStdString(tweak.id))
              << QString::fromStdString(tweak.content);
    }
  }
  if (files.isEmpty())
    return true;
  const auto prompt = undo
      ? tr("Undo all saved changes by this pack in %1, including required tweaks? "
           "Edited or deleted keys will be left alone.").arg(files.front())
      : tr("Apply enabled tweaks and undo disabled tweaks in these files? "
           "Each file is saved separately.\n\n%1").arg(files.join('\n'));
  QMessageBox confirm(QMessageBox::Question, undo ? tr("Undo INI tweaks") : tr("Save profile INIs"),
                      prompt,
                      QMessageBox::Yes | QMessageBox::Cancel, this);
  confirm.setTextFormat(Qt::PlainText);
  confirm.setDetailedText(details.join('\n'));
  confirm.setDefaultButton(QMessageBox::Cancel);
  if (confirm.exec() != QMessageBox::Yes)
    return false;

  QStringList saved;
  const auto update = undo ? engine::modpack::undo_profile_ini : engine::modpack::save_profile_ini;
  for (const auto &[index, preview, file] : pending) {
    auto &row = ini_rows_[index];
    const auto &path = preview.path;
    const auto lock_path = path.parent_path() / ".gmm-pack-ini.lock";
    QLockFile lock(QString::fromStdString(lock_path.string()));
    lock.setStaleLockTime(0);
    size_t skipped = 0;
    std::string error;
    if (!lock.tryLock() ||
        !update(preview, pack_.manifest.id, pack_.manifest.revision, file, skipped, error)) {
      QString message = tr("Save not confirmed for %1.\n%2")
                            .arg(QString::fromStdString(path.string()),
                                 error.empty() ? tr("Profile is busy or locked.")
                                               : QString::fromStdString(error));
      if (!saved.isEmpty())
        message += tr("\nAlready saved:\n%1").arg(saved.join('\n'));
      QMessageBox warning(QMessageBox::Warning, tr("INI Tweaks"), message,
                          QMessageBox::Ok, this);
      warning.setTextFormat(Qt::PlainText);
      warning.exec();
      return false;
    }
    const auto summary = (undo ? tr("%1 — tweaks undone, %2 user changes preserved")
                               : tr("%1 — saved, %2 user changes preserved"))
                             .arg(QString::fromStdString(path.string()))
                             .arg(static_cast<qulonglong>(skipped));
    row.status->setText(summary);
    saved << summary;
    row.save->setChecked(false);
    row.save->setEnabled(false);
    row.undo->hide();
    for (auto *check : row.tweaks) {
      if (undo) {
        check->setChecked(false);
        ini_enabled_[check->property("tweak_id").toString()] = false;
      }
      check->setEnabled(false);
    }
  }
  QMessageBox success(QMessageBox::Information, tr("INI Tweaks"), saved.join('\n'),
                      QMessageBox::Ok, this);
  success.setTextFormat(Qt::PlainText);
  success.exec();
  return true;
}

QWidget *ModpackInstallWizard::build_downloads_page() {
  auto *page   = new QWidget();
  auto *layout = new QVBoxLayout(page);

  downloads_bar_ = new QProgressBar(page);
  downloads_bar_->setMinimum(0);
  downloads_bar_->setMaximum(100);
  layout->addWidget(downloads_bar_);

  auto *actions        = new QHBoxLayout();
  downloads_start_all_ = new QPushButton(tr("Download and Extract All"), page);
  connect(downloads_start_all_, &QPushButton::clicked, this,
          &ModpackInstallWizard::on_download_start_all);
  actions->addWidget(downloads_start_all_);
  actions->addStretch(1);
  layout->addLayout(actions);

  downloads_table_ = new QTableWidget(page);
  downloads_table_->setColumnCount(5);
  downloads_table_->setHorizontalHeaderLabels(
      {tr(""), tr("Mod"), tr("Source"), tr("Size"), tr("")});
  downloads_table_->horizontalHeader()->setStretchLastSection(true);
  downloads_table_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
  downloads_table_->setSelectionBehavior(QAbstractItemView::SelectRows);
  downloads_table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
  layout->addWidget(downloads_table_, 1);

  downloads_hint_ = new QLabel(page);
  downloads_hint_->setWordWrap(true);
  layout->addWidget(downloads_hint_);

  // Populate on entry, once navigation buttons and paths are initialized.
  return page;
}

QWidget *ModpackInstallWizard::build_run_tools_page() {
  std::vector<const engine::gmmpack::ExecutableEntry *> setup;
  for (const auto &exe : pack_.executables) {
    if (exe.role == "setup" && exe.auto_run)
      setup.push_back(&exe);
  }
  if (setup.empty()) {
    return make_empty_note(tr("No setup tools to run."));
  }
  auto *page   = new QWidget();
  auto *layout = new QVBoxLayout(page);

  tools_status_ = new QLabel(page);
  tools_status_->setWordWrap(true);
  layout->addWidget(tools_status_);

  tools_table_ = new QTableWidget(page);
  tools_table_->setColumnCount(3);
  tools_table_->setHorizontalHeaderLabels(
      {tr("Tool"), tr("Source mod"), tr("Status")});
  tools_table_->horizontalHeader()->setStretchLastSection(true);
  tools_table_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
  tools_table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
  tools_table_->setRowCount(static_cast<int>(setup.size()));
  int row = 0;
  for (const auto *exe : setup) {
    tools_table_->setItem(row, 0,
                          new QTableWidgetItem(QString::fromStdString(exe->id)));
    tools_table_->setItem(row, 1,
                          new QTableWidgetItem(mod_display_name(exe->source_mod_id)));
    tools_table_->setItem(row, 2, new QTableWidgetItem(tr("Unsupported")));
    ++row;
  }
  layout->addWidget(tools_table_, 1);

  // Surface output-capture and argument details below the table.
  QStringList notes;
  for (const auto *exe : setup) {
    QString note = QString::fromStdString(exe->id) + QStringLiteral(": ") +
                   QString::fromStdString(exe->relative_path);
    if (!exe->arguments.empty()) {
      QStringList args;
      for (const auto &arg : exe->arguments)
        args << QString::fromStdString(arg);
      note += QStringLiteral(" ") + args.join(QStringLiteral(" "));
    }
    if (exe->output && exe->output->capture == "syntheticMod") {
      note += tr(" (planned output mod %1)")
                  .arg(QString::fromStdString(exe->output->synthetic_mod_id));
    }
    notes << note;
  }
  auto *detail = new QLabel(notes.join(QStringLiteral("\n")), page);
  detail->setTextFormat(Qt::PlainText);
  detail->setWordWrap(true);
  layout->addWidget(detail);
  tools_status_->setText(tr("Preview only. This wizard cannot run setup tools or capture output."));
  return page;
}

QWidget *ModpackInstallWizard::build_patches_page() {
  if (!patch_plan_error_.isEmpty())
    return make_empty_note(tr("Invalid patch plan.\n%1").arg(patch_plan_error_));
  if (patch_chains_.empty()) {
    return make_empty_note(tr("No binary patches."));
  }
  auto *page   = new QWidget();
  auto *layout = new QVBoxLayout(page);
  layout->addWidget(new QLabel(
      tr("Preview only. This wizard cannot apply binary patches."), page));
  patches_table_ = new QTableWidget(page);
  patches_table_->setColumnCount(4);
  patches_table_->setHorizontalHeaderLabels(
      {tr("Mod"), tr("Target file"), tr("Steps"), tr("Status")});
  patches_table_->horizontalHeader()->setStretchLastSection(true);
  patches_table_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
  patches_table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
  patches_table_->setRowCount(static_cast<int>(patch_chains_.size()));
  int row = 0;
  for (const auto &chain : patch_chains_) {
    const QString target = QString::fromStdString(chain.patches.front().target_path);
    patches_table_->setItem(row, 0,
                            new QTableWidgetItem(mod_display_name(chain.mod_id)));
    patches_table_->setItem(row, 1,
                            new QTableWidgetItem(target));
    patches_table_->setItem(
        row, 2,
        new QTableWidgetItem(
            tr("%n step(s)", nullptr, static_cast<int>(chain.patches.size()))));
    patches_table_->setItem(row, 3, new QTableWidgetItem(tr("Unsupported")));
    ++row;
  }
  layout->addWidget(patches_table_, 1);

  return page;
}

QWidget *ModpackInstallWizard::build_finishing_page() {
  auto *page   = new QWidget();
  auto *layout = new QVBoxLayout(page);
  layout->addWidget(new QLabel(
      tr("Preview only. Load order, mod groups and platform settings will remain unchanged."), page));

  finishing_table_ = new QTableWidget(page);
  finishing_table_->setColumnCount(2);
  finishing_table_->setHorizontalHeaderLabels({tr(""), tr("Action")});
  finishing_table_->horizontalHeader()->setStretchLastSection(true);
  finishing_table_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
  finishing_table_->setEditTriggers(QAbstractItemView::NoEditTriggers);

  QStringList actions = {
      tr("Creating separators from tree structure"),
      tr("Parenting mods (nested separators)"),
      tr("Applying load order from tree"),
      tr("Platform setup (proton, Steam overlay, prefix files)"),
  };
  finishing_table_->setRowCount(actions.size());
  for (int i = 0; i < actions.size(); ++i) {
    finishing_table_->setItem(i, 0, new QTableWidgetItem(QStringLiteral("\u25CB")));
    finishing_table_->setItem(i, 1, new QTableWidgetItem(actions[i]));
  }
  layout->addWidget(finishing_table_, 1);
  return page;
}

QWidget *ModpackInstallWizard::build_end_page() {
  auto *page       = new QWidget();
  auto *layout     = new QVBoxLayout(page);
  auto *ready      = new QLabel(tr("Preview complete"), page);
  QFont title_font = ready->font();
  title_font.setPointSize(title_font.pointSize() + 6);
  title_font.setBold(true);
  ready->setFont(title_font);
  ready->setAlignment(Qt::AlignCenter);
  layout->addWidget(ready);
  layout->addWidget(new QLabel(tr("Installation is incomplete. Tools, patches and setup require manual action."), page));

  if (mode_ == Mode::Append && !ini_rows_.empty()) {
    layout->addWidget(new QLabel(
        tr("Selected profile INI changes require confirmation on Finish."), page));
  }

  QString closing;
  if (pack_.instructions && !pack_.instructions->empty()) {
    closing = QString::fromStdString(*pack_.instructions);
  }
  if (closing.isEmpty()) {
    closing = tr("%1 has not been installed. Review downloads and complete setup manually.")
                  .arg(QString::fromStdString(pack_.manifest.info.name.empty()
                                                  ? pack_.manifest.id
                                                  : pack_.manifest.info.name));
  }
  auto *notes = new QLabel(closing, page);
  notes->setWordWrap(true);
  notes->setAlignment(Qt::AlignCenter);
  layout->addWidget(notes);
  layout->addStretch(1);
  return page;
}

// ---------------------------------------------------------------------------
// Page hooks + slots
// ---------------------------------------------------------------------------

void ModpackInstallWizard::on_page_entered(int index) {
  if (steps_[index].id == Step::Downloads) {
    refresh_downloads_ui();
  }
}

void ModpackInstallWizard::refresh_downloads_ui() {
  if (downloads_table_ == nullptr)
    return;
  // Phase-ordered: phase 0 first, then 1, ...
  const std::vector<QString> ids = ordered_download_ids();

  downloads_table_->setRowCount(static_cast<int>(ids.size()));
  int done = 0;
  int row  = 0;
  for (const QString &mid : ids) {
    const ModEntry *mod = find_mod(pack_, mid.toStdString());
    if (mod == nullptr)
      continue;
    const QString status = download_status_.value(mid, QStringLiteral("pending"));
    if (status == QStringLiteral("downloaded"))
      ++done;
    const DownloadRoute route = route_for(*mod);

    QString label = QStringLiteral("%1 %2").arg(
        status_icon(status),
        QString::fromStdString(mod->name.empty() ? mod->id : mod->name));
    if (status == QStringLiteral("downloading") && download_fraction_.contains(mid)) {
      const int pct = static_cast<int>(download_fraction_.value(mid) * 100.0);
      label += tr(" (%1%)").arg(pct);
    }
    downloads_table_->setItem(
        row, 0, new QTableWidgetItem(QStringLiteral("phase %1").arg(mod->phase)));
    auto *name_item = new QTableWidgetItem(label);
    name_item->setData(Qt::UserRole, mid);
    QString tip = category_name(mod->category);
    if (!route.reason.isEmpty())
      tip += QStringLiteral(" - ") + route.reason;
    if (status == QStringLiteral("failed") && download_error_.contains(mid)) {
      tip += QStringLiteral("\n") + download_error_.value(mid);
    }
    name_item->setToolTip(tip);
    downloads_table_->setItem(row, 1, name_item);
    downloads_table_->setItem(row, 2,
                              new QTableWidgetItem(source_provider(*mod) +
                                                   QStringLiteral(" - ") +
                                                   source_detail(*mod)));
    downloads_table_->setItem(
        row, 3, new QTableWidgetItem(format_size(source_file_size(*mod))));

    QWidget *cell          = nullptr;
    const bool is_optional = mod->category == ModCategory::Optional;
    if (status == QStringLiteral("queued")) {
      cell = new QLabel(tr("Queued"), downloads_table_);
    } else if (status == QStringLiteral("downloading")) {
      cell = new QLabel(status_icon(status) + tr(" active..."), downloads_table_);
    } else if (status == QStringLiteral("downloaded") ||
               status == QStringLiteral("skipped")) {
      cell = new QLabel(status_icon(status), downloads_table_);
    } else if (route.path == Collection::DownloadPath::Embedded) {
      // The mod's files are in the pack: write them into the mods folder,
      // verifying every file's size and hash first.
      auto *box        = new QWidget(downloads_table_);
      auto *box_layout = new QHBoxLayout(box);
      box_layout->setContentsMargins(0, 0, 0, 0);
      auto *extract = new QPushButton(
          status == QStringLiteral("failed") ? tr("Retry") : tr("Extract"), box);
      extract->setToolTip(route.reason);
      extract->setProperty("mod_id", mid);
      connect(extract, &QPushButton::clicked, this,
              &ModpackInstallWizard::on_download_extract);
      box_layout->addWidget(extract);
      if (is_optional) {
        auto *skip = new QPushButton(tr("Skip"), box);
        skip->setProperty("mod_id", mid);
        connect(skip, &QPushButton::clicked, this,
                &ModpackInstallWizard::on_download_skip_optional);
        box_layout->addWidget(skip);
      }
      cell = box;
    } else if (route.path == Collection::DownloadPath::ExternalClient) {
      // Steam Workshop: the subscription lives outside GMM.
      auto *box        = new QWidget(downloads_table_);
      auto *box_layout = new QHBoxLayout(box);
      box_layout->setContentsMargins(0, 0, 0, 0);
      auto *note = new QLabel(tr("Steam client"), box);
      note->setToolTip(route.reason);
      box_layout->addWidget(note);
      auto *mark = new QPushButton(tr("Verify"), box);
      mark->setProperty("mod_id", mid);
      connect(mark, &QPushButton::clicked, this,
              &ModpackInstallWizard::on_download_verify);
      box_layout->addWidget(mark);
      if (is_optional) {
        auto *skip = new QPushButton(tr("Skip"), box);
        skip->setProperty("mod_id", mid);
        connect(skip, &QPushButton::clicked, this,
                &ModpackInstallWizard::on_download_skip_optional);
        box_layout->addWidget(skip);
      }
      cell = box;
    } else if (route.path == Collection::DownloadPath::Browser) {
      auto *box        = new QWidget(downloads_table_);
      auto *box_layout = new QHBoxLayout(box);
      box_layout->setContentsMargins(0, 0, 0, 0);
      if (!route.open_url.isEmpty()) {
        auto *open = new QPushButton(tr("Open"), box);
        open->setProperty("mod_id", mid);
        open->setToolTip(route.reason);
        connect(open, &QPushButton::clicked, this,
                &ModpackInstallWizard::on_download_open_browser);
        box_layout->addWidget(open);
      }
      auto *mark = new QPushButton(tr("Verify"), box);
      mark->setToolTip(tr("Select the downloaded archive in the chosen downloads folder."));
      mark->setProperty("mod_id", mid);
      connect(mark, &QPushButton::clicked, this,
              &ModpackInstallWizard::on_download_verify);
      box_layout->addWidget(mark);
      if (is_optional) {
        auto *skip = new QPushButton(tr("Skip"), box);
        skip->setProperty("mod_id", mid);
        connect(skip, &QPushButton::clicked, this,
                &ModpackInstallWizard::on_download_skip_optional);
        box_layout->addWidget(skip);
      }
      cell = box;
    } else if (is_optional) {
      auto *box        = new QWidget(downloads_table_);
      auto *box_layout = new QHBoxLayout(box);
      box_layout->setContentsMargins(0, 0, 0, 0);
      auto *dl = new QPushButton(
          status == QStringLiteral("failed") ? tr("Retry") : tr("Get"), box);
      dl->setProperty("mod_id", mid);
      connect(dl, &QPushButton::clicked, this, &ModpackInstallWizard::on_download_one);
      box_layout->addWidget(dl);
      auto *skip = new QPushButton(tr("Skip"), box);
      skip->setProperty("mod_id", mid);
      connect(skip, &QPushButton::clicked, this,
              &ModpackInstallWizard::on_download_skip_optional);
      box_layout->addWidget(skip);
      cell = box;
    } else {
      auto *dl =
          new QPushButton(status == QStringLiteral("failed") ? tr("Retry") : tr("Get"),
                          downloads_table_);
      dl->setProperty("mod_id", mid);
      connect(dl, &QPushButton::clicked, this, &ModpackInstallWizard::on_download_one);
      cell = dl;
    }
    downloads_table_->setCellWidget(row, 4, cell);
    ++row;
  }

  const int total = static_cast<int>(ids.size());
  downloads_bar_->setMaximum(total == 0 ? 1 : total);
  downloads_bar_->setValue(done);
  if (!active_download_id_.isEmpty() &&
      download_fraction_.contains(active_download_id_)) {
    const int pct =
        static_cast<int>(download_fraction_.value(active_download_id_) * 100.0);
    downloads_bar_->setFormat(
        tr("%1 of %2 downloaded - %3 (%4%)")
            .arg(done)
            .arg(total)
            .arg(mod_display_name(active_download_id_.toStdString()))
            .arg(pct));
  } else {
    downloads_bar_->setFormat(tr("%1 of %2 downloaded").arg(done).arg(total));
  }
  if (downloads_start_all_ != nullptr) {
    downloads_start_all_->setEnabled(fetch_thread_ == nullptr && !downloads_complete());
  }
  refresh_next_enabled();
  if (downloads_hint_ != nullptr) {
    const Collection::AccountStatus nexus = Collection::Nexus::account_status();
    const QString mode = nexus.can_auto_download
                             ? tr("Nexus API auto-download (premium)")
                             : tr("Nexus via browser (free/anonymous)");
    downloads_hint_->setText(tr("%1. Downloads run in phase order, one at a time. "
                                "Verify all required content to continue.")
                                 .arg(mode));
  }
}

void ModpackInstallWizard::on_browse_path(QLineEdit *edit) {
  const QString dir =
      QFileDialog::getExistingDirectory(this, tr("Choose directory"), edit->text());
  if (!dir.isEmpty())
    edit->setText(dir);
}

void ModpackInstallWizard::on_choice_toggled() {
  QObject *sender_obj = sender();
  if (sender_obj == nullptr)
    return;
  const QString gid = sender_obj->property("group_id").toString();
  const QString mid = sender_obj->property("mod_id").toString();
  const auto *radio = qobject_cast<const QRadioButton *>(sender_obj);
  if (radio != nullptr) {
    // exactly-one: radio exclusivity already enforces one selection.
    if (radio->isChecked())
      choice_selections_[gid] = QStringList(mid);
    return;
  }
  // at-most-one: keep zero or one checked.
  const auto *check = qobject_cast<const QCheckBox *>(sender_obj);
  if (check == nullptr)
    return;
  QStringList selected = choice_selections_.value(gid);
  selected.removeAll(mid);
  if (check->isChecked()) {
    selected.clear();  // at most one: new pick replaces the old one.
    selected << mid;
    // Uncheck the sibling boxes without recursing through signals.
    auto *page       = stack_->widget(static_cast<int>(Step::Choices));
    const auto boxes = page->findChildren<QCheckBox *>();
    for (auto *sibling : boxes) {
      if (sibling != check && sibling->property("group_id").toString() == gid) {
        const bool blocked = sibling->blockSignals(true);
        sibling->setChecked(false);
        sibling->blockSignals(blocked);
      }
    }
  }
  choice_selections_[gid] = selected;
}

void ModpackInstallWizard::on_ini_toggled() {
  const auto *check = qobject_cast<const QCheckBox *>(sender());
  if (check == nullptr)
    return;
  ini_enabled_[check->property("tweak_id").toString()] = check->isChecked();
}

void ModpackInstallWizard::on_download_one() {
  const auto *button = qobject_cast<const QPushButton *>(sender());
  if (button == nullptr)
    return;
  const QString mid   = button->property("mod_id").toString();
  const ModEntry *mod = find_mod(pack_, mid.toStdString());
  if (mod == nullptr)
    return;
  // Browser/external rows never fetch: Get opens the page instead.
  if (route_for(*mod).path != Collection::DownloadPath::Auto) {
    on_download_open_browser();
    return;
  }
  download_status_[mid] = QStringLiteral("pending");
  download_error_.remove(mid);
  // Front-of-queue: a manual Get jumps ahead of the batch.
  download_queue_.push_front(mid);
  pump_download_queue();
}

void ModpackInstallWizard::on_download_start_all() {
  for (const QString &mid : ordered_download_ids()) {
    const QString status = download_status_.value(mid);
    if (status != QStringLiteral("pending") && status != QStringLiteral("failed")) {
      continue;
    }
    const ModEntry *mod = find_mod(pack_, mid.toStdString());
    if (mod == nullptr)
      continue;
    if (route_for(*mod).path == Collection::DownloadPath::Embedded)
      download_status_[mid] = QStringLiteral("queued");
    download_queue_.push_back(mid);
  }
  refresh_downloads_ui();
  pump_download_queue();
}

void ModpackInstallWizard::on_download_open_browser() {
  const auto *button = qobject_cast<const QPushButton *>(sender());
  if (button == nullptr)
    return;
  const QString mid   = button->property("mod_id").toString();
  const ModEntry *mod = find_mod(pack_, mid.toStdString());
  if (mod == nullptr)
    return;
  const QString url = route_for(*mod).open_url;
  if (url.isEmpty())
    return;
  WebLink::open(url);
}

void ModpackInstallWizard::on_download_verify() {
  const auto *button = qobject_cast<const QPushButton *>(sender());
  if (button == nullptr)
    return;
  const QString mid = button->property("mod_id").toString();
  const auto *mod = find_mod(pack_, mid.toStdString());
  if (!mod)
    return;

  QString error;
  if (const auto *steam =
          std::get_if<engine::gmmpack::ModSourceSteamWorkshop>(&mod->source)) {
    if (!workshop_installed(*steam))
      error = tr("No installed files found for this Workshop item in the game's Steam library.");
  } else {
    const auto expected = build_engine_mod(*mod);
    const fs::path dir(downloads_dir().toStdString());
    const auto *nexus = std::get_if<engine::gmmpack::ModSourceNexus>(&mod->source);
    if (nexus && nexus->file_size && *nexus->file_size <= 0) {
      error = tr("The pack declares an invalid archive size.");
    } else if (!expected || expected->expected_sha256.empty()) {
      error = tr("This pack has no SHA-256 for the archive. Manual verification is unavailable.");
    } else if (!valid_directory(dir)) {
      error = tr("A valid downloads folder is required.");
    } else {
      const QString selected = QFileDialog::getOpenFileName(
          this, tr("Verify downloaded archive"), downloads_dir());
      if (selected.isEmpty())
        return;
      const fs::path file(selected.toStdString());
      std::error_code ec;
      if (!safe_leaf(file.filename().string()) ||
          !fs::equivalent(file.parent_path(), dir, ec) ||
          !archive_matches(file, *expected)) {
        error = tr("Choose a matching archive in the selected downloads folder.");
      } else {
        fetched_sha256_.remove(mid);
        download_archive_[mid] = selected;
      }
    }
  }
  if (error.isEmpty()) {
    download_status_[mid] = QStringLiteral("downloaded");
    download_error_.remove(mid);
  } else {
    download_status_[mid] = QStringLiteral("failed");
    download_error_[mid] = error;
    QMessageBox::warning(this, tr("Verification failed"), error);
  }
  refresh_downloads_ui();
}

void ModpackInstallWizard::on_fetch_progress(const QString &mod_id, int64_t downloaded,
                                             int64_t total) {
  if (total > 0) {
    download_fraction_[mod_id] =
        static_cast<double>(downloaded) / static_cast<double>(total);
  }
  refresh_downloads_ui();
}

void ModpackInstallWizard::on_fetch_meta(const QString &mod_id,
                                         const QString &archive_name,
                                         const QString &display_name) {
  Q_UNUSED(archive_name);
  if (!display_name.isEmpty()) {
    // Surface the provider-resolved name live (mirrors the main-window
    // download_meta flow). The pack entry itself is left untouched.
    for (int row = 0; row < downloads_table_->rowCount(); ++row) {
      auto *item = downloads_table_->item(row, 1);
      if (item != nullptr && item->data(Qt::UserRole).toString() == mod_id) {
        const QString label = QStringLiteral("%1 %2").arg(
            status_icon(QStringLiteral("downloading")), display_name);
        item->setText(label);
        break;
      }
    }
  }
}

void ModpackInstallWizard::on_fetch_done(const QString &mod_id, bool ok,
                                         const QString &archive_path,
                                         const QString &error) {
  active_download_id_.clear();
  download_fraction_.remove(mod_id);
  if (ok) {
    download_status_[mod_id] = QStringLiteral("downloaded");
    download_error_.remove(mod_id);
    if (!archive_path.isEmpty())
      download_archive_[mod_id] = archive_path;
    engine::Logger::instance().debug(
        "[Modpack] download complete: " + mod_id.toStdString() + " -> " +
        archive_path.toStdString());
  } else {
    download_status_[mod_id] = QStringLiteral("failed");
    download_error_[mod_id]  = error.isEmpty() ? tr("download failed") : error;
    engine::Logger::instance().warn(
        "[Modpack] download failed: " + mod_id.toStdString() + ": " +
        download_error_[mod_id].toStdString());
  }
  refresh_downloads_ui();
  // The finished-thread handler pumps the queue; this only covers the
  // case where the fetch ran while no thread was tracked.
  if (fetch_thread_ == nullptr)
    pump_download_queue();
}

void ModpackInstallWizard::on_download_skip_optional() {
  const auto *button = qobject_cast<const QPushButton *>(sender());
  if (button == nullptr)
    return;
  download_status_[button->property("mod_id").toString()] = QStringLiteral("skipped");
  refresh_downloads_ui();
}

void ModpackInstallWizard::on_download_extract() {
  const auto *button = qobject_cast<const QPushButton *>(sender());
  if (button == nullptr)
    return;
  const auto mid = button->property("mod_id").toString();
  download_status_[mid] = QStringLiteral("queued");
  if (fetch_thread_ != nullptr)
    refresh_downloads_ui();
  std::erase(download_queue_, mid);
  download_queue_.push_front(mid);
  pump_download_queue();
}

void ModpackInstallWizard::extract_bundled_mod(const QString &mid) {
  const ModEntry *mod = find_mod(pack_, mid.toStdString());
  if (mod == nullptr)
    return;
  const fs::path base(mods_dir().toStdString());
  const auto *src = std::get_if<engine::gmmpack::ModSourceEmbedded>(&mod->source);
  if (!src || src->files.empty() || !valid_directory(base) || !safe_leaf(mod->id) ||
      !engine::gmmpack::valid_archive_path(mod->id) || !missing(base / mod->id) ||
      std::any_of(src->files.begin(), src->files.end(), [](const auto &file) {
        const fs::path relative(file.path);
        return file.path.empty() || relative.has_root_path() ||
               file.path.find('\\') != std::string::npos ||
               std::any_of(relative.begin(), relative.end(), [](const auto &part) {
                 return !safe_leaf(part.string());
               });
      })) {
    download_error_[mid] = tr("Choose a valid mods folder with an unused, safe destination.");
    download_status_[mid] = QStringLiteral("failed");
    refresh_downloads_ui();
    return;
  }
  // Share the phase-ordered worker slot with provider downloads. Only the
  // immutable pack is borrowed, and the destructor joins before releasing it.
  struct Result {
    bool ok = false;
    std::string error;
  };
  auto result = std::make_shared<Result>();
  auto *thread = QThread::create([pack = &pack_, id = mod->id, base, src, result] {
    try {
      fs::create_directories(base);
      QTemporaryDir staging(QString::fromStdU16String((base / ".gmm-XXXXXX").u16string()));
      if (!staging.isValid()) {
        result->error = "cannot stage bundled mod";
        return;
      }
      // The unpacker requires an unused leaf and publishes it atomically.
      const auto staged = QFileInfo(staging.path()).filesystemFilePath() / id;
      if (!engine::gmmpack::extract_embedded_mod(*pack, id, staged, result->error))
        return;
      if (!embedded_matches(staged, *src) || engine::rename_no_replace(staged, base / id)) {
        result->error = "cannot verify or publish bundled mod";
        return;
      }
      result->ok = true;
    } catch (const std::exception &e) {
      result->error = e.what();
    }
  });
  thread->setParent(this);
  fetch_thread_ = thread;
  download_status_[mid] = QStringLiteral("downloading");
  download_error_.remove(mid);
  refresh_downloads_ui();
  connect(thread, &QThread::finished, this, [this, thread, mid, result] {
    thread->wait();
    on_fetch_done(mid, result->ok, {}, QString::fromStdString(result->error));
    fetch_thread_ = nullptr;
    thread->deleteLater();
    pump_download_queue();
  }, Qt::QueuedConnection);
  thread->start();
}

}  // namespace ui
