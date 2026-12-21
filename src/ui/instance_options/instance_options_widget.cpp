#include "engine/instance/instance_lock.h"
#include "ui/instance_options/instance_options_widget.h"

#include "engine/deploy/deploy_utils.h"
#include "engine/instance/instance.h"
#include "engine/deploy/launch/overlay_launcher.h"
#include "engine/plugin_host/plugin_loader.h"
#include "engine/deploy/launch/proton_tools.h"
#include "engine/proton/proton_tweaks.h"
#include "platform/platform.h"
#include "runtime/runtime.h"

#include <QCheckBox>
#include <QComboBox>
#include <QApplication>
#include <QAbstractItemView>
#include <QClipboard>
#include <QDialogButtonBox>
#include <QFileInfo>
#include <QHash>
#include <QHeaderView>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QMetaObject>
#include <QPointer>
#include <QProcess>
#include <QProcessEnvironment>
#include <QProgressBar>
#include <QPushButton>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <QTabWidget>
#include <QSpinBox>
#include <QStandardPaths>
#include <QGroupBox>
#include <QThread>
#include <QVBoxLayout>

#include <cstdint>
#include <set>
#include <utility>

namespace ui {

InstanceOptionsWidget::InstanceOptionsWidget(
    engine::Platform *platform, engine::PluginLoader *plugin_loader,
    const std::string &game_id, const std::string &game_display_name,
    const std::filesystem::path &game_dir, uint32_t steam_appid,
    const std::filesystem::path &instance_root, const std::string &current_runner,
    const std::string &current_deploy_strategy,
    const engine::DeployConfig &deploy_config, bool selected_executable_is_windows,
    const std::vector<std::string> &executable_environment, QWidget *parent)
    : QWidget(parent), platform_(platform), plugin_loader_(plugin_loader),
      game_id_(game_id), game_display_name_(game_display_name), game_dir_(game_dir),
      steam_appid_(steam_appid), instance_root_(instance_root),
      current_deploy_strategy_(current_deploy_strategy), deploy_config_(deploy_config),
      selected_executable_is_windows_(selected_executable_is_windows),
      executable_environment_(executable_environment) {
  setMinimumWidth(420);

  auto *root         = new QVBoxLayout(this);
  tabs_              = new QTabWidget(this);
  auto *options_page = new QWidget(tabs_);
  options_layout_    = new QVBoxLayout(options_page);
  tabs_->addTab(options_page, tr("Options"));
  root->addWidget(tabs_, 1);

  // --- Runtime Environment: runner selector (boxed) ---
  auto *runtime_group  = new QGroupBox(tr("Runtime Environment"), options_page);
  auto *runtime_layout = new QVBoxLayout(runtime_group);
  auto *runner_row     = new QHBoxLayout;
  runner_row->addWidget(new QLabel(tr("Runner:"), runtime_group));
  runner_combo_ = new QComboBox(runtime_group);
  runner_row->addWidget(runner_combo_, 1);
  runtime_layout->addLayout(runner_row);

  runner_detail_ = new QLabel(runtime_group);
  runner_detail_->setWordWrap(true);
  runner_detail_->setTextFormat(Qt::PlainText);
  runtime_layout->addWidget(runner_detail_);
  options_layout_->addWidget(runtime_group);

  connect(runner_combo_, &QComboBox::currentIndexChanged, this,
          &InstanceOptionsWidget::update_runner_detail);

  // --- Recommended packages (wine.json shipped with the game plugin) ---
  auto *packages_group  = new QGroupBox(tr("Recommended Wine Packages"), options_page);
  auto *packages_layout = new QVBoxLayout(packages_group);
  packages_layout_      = packages_layout;
  options_layout_->addWidget(packages_group);

  // Non-Steam games (steam_appid == 0) have no Proton prefix to configure:
  // the runner selector, the recommended packages and the Proton tweaks are
  // irrelevant, so hide them. The deploy management section below still
  // applies to every game.
  build_proton_tweaks();
  if (steam_appid_ == 0) {
    runtime_group->hide();
    packages_group->hide();
    if (tweaks_group_)
      tweaks_group_->hide();
  }

  // --- Deploy management (symlink-deploy games only) ---
  build_deploy_management();
  build_environment_tab();

  // --- Inline deploy-task progress (hidden while idle) ---
  // Replaces the modal QProgressDialog the popup used: the same widget works
  // embedded in a tab, where a modal progress dialog would be wrong.
  auto *progress_row = new QHBoxLayout;
  deploy_progress_   = new QProgressBar(this);
  deploy_progress_->setRange(0, 0);  // indeterminate until the first step
  deploy_progress_->setTextVisible(false);
  deploy_progress_->hide();
  progress_row->addWidget(deploy_progress_, 1);
  deploy_status_ = new QLabel(this);
  deploy_status_->setWordWrap(true);
  deploy_status_->hide();
  progress_row->addWidget(deploy_status_);
  root->addLayout(progress_row);

  // --- Buttons ---
  auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close, this);
  auto *save    = buttons->addButton(tr("Save"), QDialogButtonBox::AcceptRole);
  connect(buttons, &QDialogButtonBox::rejected, this,
          &InstanceOptionsWidget::cancel_requested);
  connect(save, &QPushButton::clicked, this, &InstanceOptionsWidget::save_requested);
  root->addWidget(buttons);

  refresh_runners(current_runner);
  initial_runner_ = selected_runner();
  load_recommended_packages();
  refresh_environment_view();
}

InstanceOptionsWidget::~InstanceOptionsWidget() {
  // A deploy/remove task may still be running when the widget is destroyed
  // (tab closed mid-task). We deliberately do NOT quit()+wait() here: that
  // would block the UI thread until the deploy finishes (potentially minutes
  // for a large instance) and, worse, queued QMetaObject::invokeMethod events
  // posted by the worker could still be dispatched to this object afterwards.
  // Instead run_deploy_task() captures a QPointer to this widget: once the
  // widget is destroyed the pointer goes null, the worker stops posting
  // progress/finish callbacks, and the thread's finished->deleteLater
  // connection releases the QThread object. The engine deploy calls run to
  // completion in the background, which is also safer for file consistency
  // than aborting a deploy mid-way.
}

void InstanceOptionsWidget::set_flush_deferred_disable_queue(
    std::function<void()> flush) {
  flush_deferred_disable_queue_ = std::move(flush);
}

std::string InstanceOptionsWidget::selected_runner() const {
  if (!runner_combo_)
    return {};
  // Item 0 is "Automatic"; everything else is a discovered runner name.
  int idx = runner_combo_->currentIndex();
  if (idx <= 0)
    return {};
  return runner_combo_->itemText(idx).toStdString();
}

void InstanceOptionsWidget::refresh_runners(const std::string &current_runner) {
  runner_combo_->clear();
  runner_combo_->addItem(tr("Automatic (Steam default)"));

  if (platform_) {
    for (const auto &version : platform_->enumerate_proton_versions()) {
      runner_combo_->addItem(QString::fromStdString(version.name));
    }
  }

  const QString current = QString::fromStdString(current_runner);
  if (!current.isEmpty()) {
    int idx = runner_combo_->findText(current);
    if (idx >= 0) {
      runner_combo_->setCurrentIndex(idx);
    } else {
      // Keep undiscovered names and absolute paths until explicitly changed.
      runner_combo_->addItem(current);
      runner_combo_->setCurrentIndex(runner_combo_->count() - 1);
    }
  }
  update_runner_detail();
}

void InstanceOptionsWidget::update_runner_detail() {
  if (!runner_detail_ || !platform_)
    return;

  QString resolved;
  int idx = runner_combo_->currentIndex();
  if (idx <= 0) {
    auto proton = engine::ProtonRuntime::find_proton_binary(platform_, steam_appid_);
    if (proton.empty())
      resolved = tr("no Proton runner found - falls back to standalone Wine");
    else
      resolved = QString::fromStdString(proton.string());
  } else {
    auto name  = runner_combo_->itemText(idx).toStdString();
    auto found = platform_->find_proton_named(name);
    if (found.empty())
      resolved = tr("runner not found on disk");
    else
      resolved = QString::fromStdString(found.string());
  }
  runner_detail_->setText(tr("Resolves to: %1").arg(resolved));
}

void InstanceOptionsWidget::build_environment_tab() {
  auto *page    = new QWidget(tabs_);
  auto *layout  = new QVBoxLayout(page);
  auto *details = new QLabel(
      tr("Effective environment inherited by child processes, including the "
         "selected executable's overrides and Proton defaults when applicable. "
         "All values are shown in full and are not written to the log."),
      page);
  details->setWordWrap(true);
  layout->addWidget(details);

  auto *toolbar       = new QHBoxLayout;
  environment_filter_ = new QLineEdit(page);
  environment_filter_->setObjectName(QStringLiteral("instanceEnvironmentFilter"));
  environment_filter_->setPlaceholderText(tr("Filter variables..."));
  toolbar->addWidget(environment_filter_, 1);
  auto *refresh = new QPushButton(tr("Refresh"), page);
  auto *copy    = new QPushButton(tr("Copy all"), page);
  toolbar->addWidget(refresh);
  toolbar->addWidget(copy);
  layout->addLayout(toolbar);

  environment_table_ = new QTableWidget(page);
  environment_table_->setObjectName(QStringLiteral("instanceEnvironmentTable"));
  environment_table_->setColumnCount(3);
  environment_table_->setHorizontalHeaderLabels(
      {tr("Variable"), tr("Value"), tr("Source")});
  environment_table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
  environment_table_->setSelectionBehavior(QAbstractItemView::SelectRows);
  environment_table_->setSelectionMode(QAbstractItemView::ExtendedSelection);
  environment_table_->setAlternatingRowColors(true);
  environment_table_->verticalHeader()->hide();
  environment_table_->horizontalHeader()->setSectionResizeMode(
      0, QHeaderView::ResizeToContents);
  environment_table_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
  environment_table_->horizontalHeader()->setSectionResizeMode(
      2, QHeaderView::ResizeToContents);
  layout->addWidget(environment_table_, 1);
  tabs_->addTab(page, tr("Environment"));

  connect(environment_filter_, &QLineEdit::textChanged, this,
          &InstanceOptionsWidget::filter_environment_rows);
  connect(refresh, &QPushButton::clicked, this,
          &InstanceOptionsWidget::refresh_environment_view);
  connect(copy, &QPushButton::clicked, this, [this]() {
    QStringList lines{QStringLiteral("Variable\tValue\tSource")};
    for (int row = 0; row < environment_table_->rowCount(); ++row) {
      lines << QStringLiteral("%1\t%2\t%3")
                   .arg(environment_table_->item(row, 0)->text(),
                        environment_table_->item(row, 1)->text(),
                        environment_table_->item(row, 2)->text());
    }
    QApplication::clipboard()->setText(lines.join(QLatin1Char('\n')));
  });
}

void InstanceOptionsWidget::refresh_environment_view() {
  if (!environment_table_)
    return;

  QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
  QHash<QString, QString> sources;
  QHash<QString, QString> filtered_appimage_values;
  for (const auto &[key, value] : engine::process_environment_overrides()) {
    const QString name = QString::fromStdString(key);
    if (value) {
      environment.insert(name, QString::fromStdString(*value));
      sources.insert(name, tr("Inherited"));
    } else {
      environment.remove(name);
      sources.remove(name);
    }
  }

  const bool appimage = environment.contains(QStringLiteral("APPIMAGE")) ||
                        environment.contains(QStringLiteral("APPDIR"));
  if (appimage) {
    for (const auto &key : engine::appimage_environment_keys()) {
      const QString name = QString::fromStdString(key);
      if (environment.contains(name))
        filtered_appimage_values.insert(name, environment.value(name));
      environment.remove(name);
      sources.remove(name);
    }
  }

  std::set<std::string> executable_keys;
  for (const auto &entry : executable_environment_) {
    const auto eq = entry.find('=');
    if (eq == std::string::npos || eq == 0)
      continue;
    const std::string key = entry.substr(0, eq);
    executable_keys.insert(key);
    const QString name = QString::fromStdString(key);
    environment.insert(name, QString::fromStdString(entry.substr(eq + 1)));
    sources.insert(name, tr("Executable override"));
  }

  if (selected_executable_is_windows_ && platform_ && steam_appid_ != 0) {
    for (const auto &[key, value] : engine::ProtonRuntime::proton_environment_defaults(
             platform_, game_dir_, steam_appid_)) {
      if (executable_keys.find(key) != executable_keys.end())
        continue;
      const QString name = QString::fromStdString(key);
      environment.insert(name, QString::fromStdString(value));
      sources.insert(name, tr("Proton default"));
    }
  }

  QStringList keys = environment.keys();
  for (auto it = filtered_appimage_values.cbegin();
       it != filtered_appimage_values.cend(); ++it) {
    if (!environment.contains(it.key()))
      keys.push_back(it.key());
  }
  keys.sort(Qt::CaseSensitive);
  environment_table_->setRowCount(keys.size());
  for (int row = 0; row < keys.size(); ++row) {
    const QString &key = keys[row];
    const bool filtered =
        filtered_appimage_values.contains(key) && !environment.contains(key);
    const QString value =
        filtered ? filtered_appimage_values.value(key) : environment.value(key);
    auto *name_item  = new QTableWidgetItem(key);
    auto *value_item = new QTableWidgetItem(value);
    auto *source_item =
        new QTableWidgetItem(filtered ? tr("Removed by GMM (AppImage runtime)")
                                      : sources.value(key, tr("Inherited")));
    environment_table_->setItem(row, 0, name_item);
    environment_table_->setItem(row, 1, value_item);
    environment_table_->setItem(row, 2, source_item);
  }
  filter_environment_rows(environment_filter_ ? environment_filter_->text()
                                              : QString());
}

void InstanceOptionsWidget::filter_environment_rows(const QString &filter) {
  if (!environment_table_)
    return;
  const QString needle = filter.trimmed();
  for (int row = 0; row < environment_table_->rowCount(); ++row) {
    bool match = needle.isEmpty();
    for (int col = 0; col < environment_table_->columnCount() && !match; ++col) {
      const auto *item = environment_table_->item(row, col);
      match            = item && item->text().contains(needle, Qt::CaseInsensitive);
    }
    environment_table_->setRowHidden(row, !match);
  }
}

std::filesystem::path InstanceOptionsWidget::recommended_packages_path() const {
  if (!plugin_loader_ || game_id_.empty())
    return {};
  for (const auto &p : plugin_loader_->plugins()) {
    if (p.game_id == game_id_) {
      // wine.json is shipped next to the plugin as <plugin_dir>/<game_id>/wine.json.
      auto dir       = std::filesystem::path(p.path).parent_path() / game_id_;
      auto candidate = dir / "wine.json";
      if (std::filesystem::exists(candidate))
        return candidate;
      return {};
    }
  }
  return {};
}

void InstanceOptionsWidget::load_recommended_packages() {
  if (!packages_layout_)
    return;
  pkg_install_btns_.clear();

  auto path = recommended_packages_path();
  if (path.empty()) {
    auto *missing =
        new QLabel(tr("No recommended packages defined for this game."), this);
    packages_layout_->addWidget(missing);
    return;
  }

  QFile file(QString::fromStdString(path.string()));
  if (!file.open(QIODevice::ReadOnly)) {
    auto *missing = new QLabel(tr("Could not read wine.json."), this);
    packages_layout_->addWidget(missing);
    return;
  }

  QJsonParseError err;
  auto doc = QJsonDocument::fromJson(file.readAll(), &err);
  if (err.error != QJsonParseError::NoError || !doc.isObject()) {
    auto *missing = new QLabel(tr("wine.json is not valid JSON."), this);
    packages_layout_->addWidget(missing);
    return;
  }

  QStringList verbs;
  const auto arr = doc.object().value("packages").toArray();
  for (const auto &v : arr) {
    auto verb = v.toString();
    if (verb.isEmpty())
      continue;
    verbs << verb;

    auto *row = new QHBoxLayout;
    row->addWidget(new QLabel(verb, this), 1);
    auto *install = new QPushButton(tr("Install"), this);
    pkg_install_btns_.append(install);
    connect(install, &QPushButton::clicked, this, [this, verb]() {
      install_packages({verb});
    });
    row->addWidget(install);
    packages_layout_->addLayout(row);
  }

  if (verbs.isEmpty()) {
    auto *missing =
        new QLabel(tr("No recommended packages defined for this game."), this);
    packages_layout_->addWidget(missing);
    return;
  }

  auto *all_row = new QHBoxLayout;
  all_row->addStretch(1);
  install_all_btn_ = new QPushButton(tr("Install all recommended packages"), this);
  connect(install_all_btn_, &QPushButton::clicked, this, [this, verbs]() {
    install_packages(verbs);
  });
  all_row->addWidget(install_all_btn_);
  packages_layout_->addLayout(all_row);

  packages_progress_ = new QProgressBar(this);
  packages_progress_->setRange(0, 0);
  packages_progress_->setTextVisible(false);
  packages_progress_->hide();
  packages_layout_->addWidget(packages_progress_);

  packages_status_ = new QLabel(this);
  packages_status_->setWordWrap(true);
  packages_layout_->addWidget(packages_status_);

  // Warn up front when nothing can actually install these.
  engine::ProtonToolRequest request;
  request.platform    = platform_;
  request.steam_appid = steam_appid_;
  request.game_dir    = game_dir_;
  if (!engine::proton_tooling_available(request)) {
    packages_status_->setText(tr(
        "protontricks is not installed - recommended packages cannot be installed."));
  }
}

void InstanceOptionsWidget::install_packages(const QStringList &verbs) {
  if (verbs.isEmpty() || packages_thread_)
    return;

  // Prefer plain winetricks (we resolve the prefix ourselves, avoiding
  // protontricks' scan of ALL Steam appmanifest files); fall back to
  // protontricks when winetricks is missing.
  QString tool = QStandardPaths::findExecutable(QStringLiteral("winetricks"));
  const bool use_winetricks = !tool.isEmpty();
  if (tool.isEmpty())
    tool = QStandardPaths::findExecutable(QStringLiteral("protontricks"));
  if (tool.isEmpty()) {
    QMessageBox::warning(
        this, tr("Instance Options"),
        tr("No protontricks / winetricks available to install packages.\n"
           "Install protontricks to manage Proton prefixes."));
    return;
  }

  // Resolve the wine prefix the same way run_proton_tweaks does:
  // <compatdata>/<appid>/pfx when present, otherwise the compatdata dir.
  std::filesystem::path prefix;
  if (platform_ && steam_appid_ != 0) {
    if (auto compat = platform_->resolve_proton_prefix(steam_appid_); !compat.empty()) {
      std::error_code ec;
      auto pfx = compat / "pfx";
      prefix   = std::filesystem::is_directory(pfx, ec) ? pfx : compat;
    }
  }
  if (use_winetricks) {
    std::error_code ec;
    if (prefix.empty() || !std::filesystem::exists(prefix, ec)) {
      if (packages_status_)
        packages_status_->setText(
            tr("Proton prefix not found - launch the game once first."));
      return;
    }
  }

  QStringList tool_args;
  if (use_winetricks) {
    tool_args << QStringLiteral("-q") << verbs;
  } else {
    tool_args << QStringLiteral("--no-term") << QString::number(steam_appid_) << verbs;
  }
  const QString prefix_str =
      prefix.empty() ? QString() : QString::fromStdString(prefix.string());
  QString steam_root_str;
  if (!use_winetricks && platform_) {
    const auto steam_root = platform_->find_steam_root();
    if (!steam_root.empty())
      steam_root_str = QString::fromStdString(steam_root.string());
  }
  const QString runner_override = QString::fromStdString(selected_runner());

  if (packages_status_)
    packages_status_->setText(tr("Installing: %1...").arg(verbs.join(", ")));
  if (packages_progress_) {
    packages_progress_->setRange(0, 0);
    packages_progress_->show();
  }
  if (install_all_btn_)
    install_all_btn_->setEnabled(false);
  for (auto *btn : pkg_install_btns_) {
    if (btn)
      btn->setEnabled(false);
  }

  // winetricks blocks (downloads, wineserver spin-up), so it runs on a
  // worker: same QPointer-guarded pattern as run_proton_tweaks(), safe if
  // the tab closes mid-run.
  QPointer<InstanceOptionsWidget> self(this);
  auto *thread = QThread::create([self, tool, tool_args, prefix_str, steam_root_str,
                                  runner_override, verbs, use_winetricks]() {
    QProcess proc;
    proc.setProgram(tool);
    proc.setArguments(tool_args);
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    for (const auto &[key, value] : engine::process_environment_overrides()) {
      const QString name = QString::fromStdString(key);
      if (value)
        env.insert(name, QString::fromStdString(*value));
      else
        env.remove(name);
    }
    if (env.contains(QStringLiteral("APPIMAGE")) ||
        env.contains(QStringLiteral("APPDIR"))) {
      for (const auto &key : engine::appimage_environment_keys())
        env.remove(QString::fromStdString(key));
    }
    if (!prefix_str.isEmpty())
      env.insert(QStringLiteral("WINEPREFIX"), prefix_str);
    if (!use_winetricks) {
      if (!steam_root_str.isEmpty())
        env.insert(QStringLiteral("STEAM_DIR"), steam_root_str);
      if (!runner_override.isEmpty() && !runner_override.contains('/'))
        env.insert(QStringLiteral("PROTON_VERSION"), runner_override);
    }
    proc.setProcessEnvironment(env);
    proc.start();
    QString error;
    bool ok = false;
    if (!proc.waitForStarted()) {
      error = proc.errorString();
    } else if (!proc.waitForFinished(-1)) {
      error = proc.errorString();
    } else {
      error = QString::fromLocal8Bit(proc.readAllStandardError()).trimmed();
      if (error.isEmpty())
        error = QString::fromLocal8Bit(proc.readAllStandardOutput()).trimmed();
      ok = (proc.exitStatus() == QProcess::NormalExit && proc.exitCode() == 0);
    }
    if (!self)
      return;  // widget destroyed while the task was running
    QMetaObject::invokeMethod(
        self,
        [self, verbs, ok, error]() {
          if (!self)
            return;
          self->finish_install_packages(verbs, ok, error);
        },
        Qt::QueuedConnection);
  });
  thread->setObjectName(QStringLiteral("gmm-install-packages"));
  packages_thread_ = thread;
  connect(thread, &QThread::finished, thread, &QObject::deleteLater);
  thread->start();
}

void InstanceOptionsWidget::finish_install_packages(const QStringList &verbs, bool ok,
                                                    const QString &error) {
  packages_thread_ = nullptr;
  if (packages_progress_)
    packages_progress_->hide();
  if (install_all_btn_)
    install_all_btn_->setEnabled(true);
  for (auto *btn : pkg_install_btns_) {
    if (btn)
      btn->setEnabled(true);
  }
  if (!packages_status_)
    return;
  if (ok) {
    packages_status_->setText(tr("Successfully installed: %1").arg(verbs.join(", ")));
  } else {
    packages_status_->setText(
        tr("Installation failed: %1\n%2").arg(verbs.join(", "), error));
  }
}

void InstanceOptionsWidget::build_proton_tweaks() {
  if (!options_layout_)
    return;

  tweaks_group_ = new QGroupBox(tr("Proton Tweaks"), this);
  auto *layout  = new QVBoxLayout(tweaks_group_);

  smoothing_check_ = new QCheckBox(tr("Font smoothing (RGB ClearType)"), tweaks_group_);
  smoothing_check_->setChecked(true);
  layout->addWidget(smoothing_check_);

  auto *dpi_row  = new QHBoxLayout;
  autodpi_check_ = new QCheckBox(tr("Auto-detect DPI"), tweaks_group_);
  autodpi_check_->setChecked(true);
  dpi_row->addWidget(autodpi_check_);
  dpi_spin_ = new QSpinBox(tweaks_group_);
  dpi_spin_->setRange(96, 192);
  dpi_spin_->setValue(96);
  dpi_spin_->hide();
  dpi_row->addWidget(dpi_spin_);
  dpi_row->addStretch(1);
  layout->addLayout(dpi_row);
  connect(autodpi_check_, &QCheckBox::toggled, this, [this](bool checked) {
    if (dpi_spin_)
      dpi_spin_->setVisible(!checked);
  });

  auto *btn_row     = new QHBoxLayout;
  apply_tweaks_btn_ = new QPushButton(tr("Apply Proton Tweaks"), this);
  connect(apply_tweaks_btn_, &QPushButton::clicked, this,
          &InstanceOptionsWidget::run_proton_tweaks);
  btn_row->addWidget(apply_tweaks_btn_);
  btn_row->addStretch(1);
  layout->addLayout(btn_row);

  tweaks_status_ = new QLabel(tweaks_group_);
  tweaks_status_->setWordWrap(true);
  layout->addWidget(tweaks_status_);

  options_layout_->addWidget(tweaks_group_);
}

void InstanceOptionsWidget::run_proton_tweaks() {
  if (tweaks_thread_)
    return;  // a run is already in progress
  if (!platform_ || steam_appid_ == 0) {
    if (tweaks_status_)
      tweaks_status_->setText(tr("Proton tweaks need a Steam game."));
    return;
  }

  // Resolve the wine prefix: <compatdata>/<appid>/pfx when present,
  // otherwise the compatdata dir itself.
  std::filesystem::path prefix;
  if (auto compat = platform_->resolve_proton_prefix(steam_appid_); !compat.empty()) {
    std::error_code ec;
    auto pfx = compat / "pfx";
    prefix   = std::filesystem::is_directory(pfx, ec) ? pfx : compat;
  }
  {
    std::error_code ec;
    if (prefix.empty() || !std::filesystem::exists(prefix, ec)) {
      if (tweaks_status_)
        tweaks_status_->setText(
            tr("Proton prefix not found - launch the game once first."));
      return;
    }
  }

  const bool smoothing = !smoothing_check_ || smoothing_check_->isChecked();
  const bool auto_dpi  = !autodpi_check_ || autodpi_check_->isChecked();
  // Detect on the GUI thread (QScreen belongs there); the worker then uses
  // the detected value as force_dpi so it never touches QScreen itself.
  const int dpi_arg = auto_dpi ? engine::proton::detect_system_dpi()
                               : (dpi_spin_ ? dpi_spin_->value() : 96);

  if (tweaks_status_)
    tweaks_status_->setText(
        tr("Applying Proton tweaks (corefonts may take a few minutes)..."));
  if (apply_tweaks_btn_)
    apply_tweaks_btn_->setEnabled(false);

  // Registry writes + corefonts install block (wineserver spin-up,
  // downloads), so they run on a worker: same QPointer-guarded pattern as
  // run_deploy_task(), safe if the tab closes mid-run.
  QPointer<InstanceOptionsWidget> self(this);
  const uint32_t appid = steam_appid_;
  auto *thread         = QThread::create([self, prefix, appid, smoothing, dpi_arg]() {
    const bool core = engine::proton::ensure_corefonts(prefix, appid);
    const bool smooth =
        !smoothing || engine::proton::ensure_font_smoothing(prefix, appid);
    const bool dpi = engine::proton::ensure_dpi(prefix, appid, dpi_arg);
    if (!self)
      return;  // widget destroyed while the task was running
    QMetaObject::invokeMethod(
        self,
        [self, core, smooth, dpi, dpi_arg]() {
          if (!self)
            return;
          self->finish_proton_tweaks(core, smooth, dpi, dpi_arg);
        },
        Qt::QueuedConnection);
  });
  thread->setObjectName(QStringLiteral("gmm-proton-tweaks"));
  tweaks_thread_ = thread;
  connect(thread, &QThread::finished, thread, &QObject::deleteLater);
  thread->start();
}

void InstanceOptionsWidget::finish_proton_tweaks(bool core, bool smooth, bool dpi,
                                                 int dpi_value) {
  tweaks_thread_ = nullptr;
  if (apply_tweaks_btn_)
    apply_tweaks_btn_->setEnabled(true);
  if (!tweaks_status_)
    return;
  const auto part = [this](bool v) {
    return v ? tr("ok") : tr("failed");
  };
  tweaks_status_->setText(tr("Corefonts: %1, font smoothing: %2, DPI %3: %4")
                              .arg(part(core), part(smooth))
                              .arg(dpi_value)
                              .arg(part(dpi)));
}

void InstanceOptionsWidget::build_deploy_management() {
  if (!options_layout_)
    return;

  auto *group  = new QGroupBox(tr("Deploy Management"), this);
  auto *layout = new QVBoxLayout(group);

  // Deployment strategy selector. Only the strategies this build actually
  // supports are listed: Symlink (direct links into the game folder) is
  // always available; OverlayFS (staging + sandboxed launch) only when the
  // host supports the overlay launcher. Hardlink is not wired into any
  // deploy path, so it is intentionally not offered.
  auto *strategy_row = new QHBoxLayout;
  strategy_row->addWidget(new QLabel(tr("Deployment strategy:"), group));
  deploy_strategy_combo_ = new QComboBox(group);
  deploy_strategy_combo_->addItem(tr("Symlink"),
                                  QString::fromLatin1(engine::kDefaultDeployStrategy));
  deploy_strategy_combo_->addItem(tr("Direct"),
                                  QString::fromLatin1(engine::kDeployStrategyDirect));
#ifdef GMM_PLATFORM_LINUX
  if (engine::OverlayFsLauncher::is_supported(instance_root_ / "overwrite")) {
    deploy_strategy_combo_->addItem(
        tr("OverlayFS"), QString::fromLatin1(engine::kDeployStrategyOverlayFs));
  }
#endif
  int idx = deploy_strategy_combo_->findData(
      QString::fromStdString(current_deploy_strategy_));
  deploy_strategy_combo_->setCurrentIndex(idx >= 0 ? idx : 0);
  current_deploy_strategy_ =
      deploy_strategy_combo_->currentData().toString().toStdString();
  connect(deploy_strategy_combo_, &QComboBox::currentIndexChanged, this, [this](int) {
    const std::string value =
        deploy_strategy_combo_->currentData().toString().toStdString();
    engine::Instance inst = engine::Instance::from_root(instance_root_);
    inst.read_toml();
    inst.write_key("deploy_strategy", value);
    current_deploy_strategy_ = value;
    update_deploy_actions_enabled();
  });
  strategy_row->addWidget(deploy_strategy_combo_, 1);
  layout->addLayout(strategy_row);

  auto *row     = new QHBoxLayout;
  redeploy_btn_ = new QPushButton(tr("Force re-deploy links"), this);
  remove_btn_   = new QPushButton(tr("Remove deployed files"), this);
  connect(redeploy_btn_, &QPushButton::clicked, this, [this]() {
    run_deploy_task(DeployTaskKind::Redeploy);
  });
  connect(remove_btn_, &QPushButton::clicked, this, [this]() {
    run_deploy_task(DeployTaskKind::Remove);
  });
  row->addWidget(redeploy_btn_);
  row->addWidget(remove_btn_);
  layout->addLayout(row);

  options_layout_->addWidget(group);

  update_deploy_actions_enabled();
}

void InstanceOptionsWidget::update_deploy_actions_enabled() {
  // The direct-deploy actions (re-deploy / remove links) only make sense for
  // strategies that touch game_dir: Symlink and Direct. OverlayFS never
  // touches game_dir. While a task runs, the whole deploy section is locked
  // (the popup's modal progress dialog used to block interaction the same
  // way).
  const bool direct  = (current_deploy_strategy_ == engine::kDefaultDeployStrategy) ||
                       (current_deploy_strategy_ == engine::kDeployStrategyDirect);
  const bool enabled = !deploy_task_running_ && direct;
  if (redeploy_btn_)
    redeploy_btn_->setEnabled(enabled);
  if (remove_btn_)
    remove_btn_->setEnabled(enabled);
  if (deploy_strategy_combo_)
    deploy_strategy_combo_->setEnabled(!deploy_task_running_);
}

void InstanceOptionsWidget::run_deploy_task(DeployTaskKind kind) {
  if (deploy_thread_)
    return;  // a task is already running

  // Game-less instance (Workspace-wk8): the engine would resolve paths
  // against the CWD. The host prompts before this panel is even shown;
  // this bail is the safety net for any host that skips that.
  if (deploy_config_.game_dir.empty()) {
    QMessageBox::warning(this, tr("Deploy Management"),
                         tr("No game directory is set for this instance."));
    return;
  }

  const bool remove_only = (kind == DeployTaskKind::Remove);
  const QString confirm =
      remove_only
          ? tr("Remove all deployed files and restore the original game files?\n\n"
               "Every deployed link/copy is deleted and any original file parked "
               "in Original_Files is moved back. The game returns to its pristine, "
               "unmodded state.")
          : tr("Force re-deploy of all mod links?\n\n"
               "The current deploy is first removed (original game files are "
               "restored), then every enabled mod is re-deployed from scratch.");
  if (QMessageBox::question(this, tr("Deploy Management"), confirm) !=
      QMessageBox::Yes) {
    return;
  }

  deploy_task_running_ = true;
  update_deploy_actions_enabled();

  // Inline progress (tab-friendly replacement for the modal QProgressDialog).
  deploy_progress_->setRange(0, 0);
  deploy_progress_->setValue(0);
  deploy_status_->setText(remove_only ? tr("Removing deployed files...")
                                      : tr("Re-deploying mod links..."));
  deploy_progress_->show();
  deploy_status_->show();

  const engine::DeployConfig config = deploy_config_;
  const std::filesystem::path root = instance_root_;
  // Guard against the widget being destroyed while the task runs (tab closed
  // mid-deploy): the worker captures a QPointer instead of a raw `this`, so
  // once the widget is gone the pointer is null and every queued callback is
  // a no-op instead of a use-after-free.
  QPointer<InstanceOptionsWidget> self(this);
  auto *thread = QThread::create([self, kind, config, remove_only, root]() {
    const auto on_progress = [self](int done, int total) {
      if (!self)
        return;  // widget destroyed while the task was running
      QMetaObject::invokeMethod(
          self,
          [self, done, total]() {
            if (!self)
              return;
            if (!self->deploy_progress_)
              return;
            if (total > 0) {
              self->deploy_progress_->setRange(0, total);
              self->deploy_progress_->setValue(done);
            }
          },
          Qt::QueuedConnection);
    };
    // Another process (a headless launch, a second GUI) may be deploying the
    // same instance; never interleave with it.
    std::string busy_reason;
    auto instance_lock = engine::InstanceLock::acquire(root, 5000, &busy_reason);
    bool ok = false;
    if (!instance_lock) {
      QMetaObject::invokeMethod(
          self,
          [self, busy_reason]() {
            if (self)
              QMessageBox::warning(self, tr("Deploy Management"),
                                   QString::fromStdString(busy_reason));
          },
          Qt::QueuedConnection);
    } else if (remove_only) {
      ok = engine::remove_deployed_files(config.deploy_target(), config.backup_root,
                                         config.ledger_file, 0, on_progress);
    } else {
      ok = engine::remove_deployed_files(config.deploy_target(), config.backup_root,
                                         config.ledger_file, 0, on_progress);
      if (ok) {
        ok = engine::deploy_all_enabled_mods_direct(
            config.mods_dir, config.deploy_target(), config.deploy_prefix,
            config.deploy_include_mod_id, config.disable_mechanism,
            config.case_sensitive, config.ledger_file, config.backup_root, 0,
            on_progress, config.conflict_reversed, config.game_id);
      }
    }
    if (!self)
      return;  // widget destroyed while the task was running
    QMetaObject::invokeMethod(
        self,
        [self, kind, ok]() {
          if (!self)
            return;
          self->finish_deploy_task(kind, ok);
        },
        Qt::QueuedConnection);
  });
  thread->setObjectName(QStringLiteral("gmm-deploy-management"));
  deploy_thread_ = thread;
  connect(thread, &QThread::finished, thread, &QObject::deleteLater);

  // Delayed disable (plugin-declared capability): apply any deferred
  // disable/enable operations to disk NOW, synchronously on the UI thread,
  // before the deploy worker starts. The deploy reads on-disk sentinels, so it
  // must see the reconciled state; the flush completing before the worker
  // starts means there is no concurrency issue (same contract as the launch
  // path in launch_with_executable).
  if (flush_deferred_disable_queue_)
    flush_deferred_disable_queue_();

  thread->start();
}

void InstanceOptionsWidget::finish_deploy_task(DeployTaskKind kind, bool ok) {
  deploy_thread_       = nullptr;
  deploy_task_running_ = false;
  deploy_progress_->hide();
  deploy_status_->hide();
  deploy_progress_->setRange(0, 0);
  update_deploy_actions_enabled();

  const QString text =
      ok ? (kind == DeployTaskKind::Remove
                ? tr("Deployed files removed and original game files restored.")
                : tr("All enabled mods re-deployed."))
         : (kind == DeployTaskKind::Remove
                ? tr("Removal finished with errors - see the log.")
                : tr("Re-deploy finished with errors - see the log."));
  // Heap-allocate a notification dialog and parent it to `this` so Qt's
  // parent-child ownership is correct: ~QObject() -> deleteChildren()
  // safely deletes the heap-allocated QMessageBox when the widget is
  // destroyed.  open() (not exec()) keeps the event loop unblocked so
  // the UI stays responsive.  The old QMessageBox::information(this, ...)
  // static helper was stack-allocated and parented to `this`; if the
  // widget was destroyed during its nested event loop, deleteChildren()
  // would call `delete` on a stack address, causing
  // "munmap_chunk(): invalid pointer" in Release builds.
  auto *box = new QMessageBox(QMessageBox::Information, tr("Deploy Management"), text,
                              QMessageBox::Ok, this);
  box->setAttribute(Qt::WA_DeleteOnClose);
  box->open();
}

}  // namespace ui
