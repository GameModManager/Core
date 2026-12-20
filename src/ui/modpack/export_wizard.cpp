#include "ui/modpack/export_wizard.h"

#include <algorithm>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

#include <QCheckBox>
#include <QCloseEvent>
#include <QComboBox>
#include <QFileDialog>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QProgressBar>
#include <QPushButton>
#include <QScrollArea>
#include <QSplitter>
#include <QSettings>
#include "engine/modpack/gmmpack/uuid.h"
#include "engine/modpack/gmmpack/unpacker.h"
#include "engine/modpack/gmmpack/sha256.h"
#include <QStackedWidget>
#include <QStandardPaths>
#include <QStyle>
#include <QTableWidget>
#include <QTextEdit>
#include <QTimer>
#include <QTreeWidget>
#include <QVBoxLayout>

#include "engine/modpack/gmmpack/packer.h"
#include "engine/mod/meta/mod_meta.h"
#include "ui/modpack/export_pack_worker.h"

namespace ui {
namespace {

  QScrollArea *wrap_scroll(QWidget *inner) {
    auto *scroll = new QScrollArea();
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidget(inner);
    return scroll;
  }

  std::string path_key(const std::filesystem::path &path) {
    const auto bytes = path.lexically_normal().generic_u8string();
    return {bytes.begin(), bytes.end()};
  }

}  // namespace

ExportWizard::ExportWizard(const engine::InstanceSnapshot &snapshot,
                           std::filesystem::path mods_dir,
                           std::filesystem::path downloads_dir,
                           std::filesystem::path schema_dir, QWidget *parent)
    : QDialog(parent), snapshot_(snapshot), mods_dir_(std::move(mods_dir)),
      downloads_dir_(std::move(downloads_dir)), schema_dir_(std::move(schema_dir)) {
  // Snapshot paths may be redirected independently. Never infer an instance.toml
  // location from either folder. Keep the export counter local to this installation.
  const auto identity = snapshot_.game_id + '\0' + path_key(mods_dir_) + '\0' +
                        path_key(downloads_dir_);
  lineage_key_ = QStringLiteral("modpackExports/") +
                 QString::fromStdString(engine::gmmpack::sha256_hex(identity));
  QSettings settings(QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation)
                         + QStringLiteral("/pack-exports.ini"), QSettings::IniFormat);
  const auto previous = settings.value(lineage_key_).toStringList();
  if (previous.size() == 2 &&
      (snapshot_.modpack_id.empty() || snapshot_.modpack_id == previous[0].toStdString())) {
    snapshot_.modpack_id = previous[0].toStdString();
    snapshot_.modpack_revision =
        std::max<int64_t>(snapshot_.modpack_revision, previous[1].toLongLong());
  }
  if (snapshot_.modpack_id.empty())
    snapshot_.modpack_id = engine::generate_uuid_v4();
  const QString pack_name = QString::fromStdString(snapshot_.display_name);
  setWindowTitle(pack_name.isEmpty() ? tr("Export Modpack")
                                     : tr("Export Modpack: %1").arg(pack_name));
  resize(900, 600);
  setMinimumSize(720, 480);

  build_steps();
  load_foreign_mods();
  try {
    build_mod_rows();
  } catch (const std::exception &e) {
    scan_error_ = QString::fromUtf8(e.what());
  }
  build_exe_rows();

  auto *layout   = new QHBoxLayout(this);
  auto *splitter = new QSplitter(Qt::Horizontal, this);
  layout->addWidget(splitter);

  sidebar_ = new QListWidget(splitter);
  sidebar_->setMinimumWidth(140);
  sidebar_->setMaximumWidth(220);
  for (const auto &step : steps_) {
    auto *item = new QListWidgetItem(step.title, sidebar_);
    item->setData(Qt::UserRole, static_cast<int>(step.id));
  }
  splitter->addWidget(sidebar_);
  connect(sidebar_, &QListWidget::itemClicked, this, &ExportWizard::on_step_clicked);

  auto *right        = new QWidget(splitter);
  auto *right_layout = new QVBoxLayout(right);
  right_layout->setContentsMargins(0, 0, 0, 0);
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

  connect(back_button_, &QPushButton::clicked, this, &ExportWizard::on_back);
  connect(next_button_, &QPushButton::clicked, this, &ExportWizard::on_next);
  connect(cancel_button, &QPushButton::clicked, this, &ExportWizard::on_cancel);

  // Every control that feeds the pack invalidates the cached build, so the
  // Tree and Review pages never show a preview of stale choices.
  connect(name_edit_, &QLineEdit::textChanged, this,
          &ExportWizard::on_pack_input_changed);
  connect(author_edit_, &QLineEdit::textChanged, this,
          &ExportWizard::on_pack_input_changed);
  connect(homepage_edit_, &QLineEdit::textChanged, this,
          &ExportWizard::on_pack_input_changed);
  connect(desc_edit_, &QTextEdit::textChanged, this,
          &ExportWizard::on_pack_input_changed);
  connect(instructions_edit_, &QTextEdit::textChanged, this,
          &ExportWizard::on_pack_input_changed);
  // output_edit_ is deliberately absent: it names the destination, and reaches
  // neither pack_options() nor filtered_snapshot(). It only labels the tree
  // root, which refresh_tree() reads live, so invalidating the cache on a
  // filename change would pay a full rebuild for an identical pack.

  go_to(0);
  refresh_chrome();
}

ExportWizard::~ExportWizard() {
  // pack_thread_ is a QObject child, so ~QObject would join it after this
  // dialog's own members are gone. Join it here instead, so nothing is still
  // walking the instance's mods folder once the wizard is a corpse.
  if (export_cancel_)
    export_cancel_->raise();
  if (pack_thread_ != nullptr) {
    pack_thread_->cancel();
    delete pack_thread_;
    pack_thread_ = nullptr;
  }
}

QString ExportWizard::step_title(Step step) {
  switch (step) {
  case Step::Info:
    return tr("Info");
  case Step::Mods:
    return tr("Mods");
  case Step::Executables:
    return tr("Executables");
  case Step::Tree:
    return tr("Tree");
  case Step::Review:
    return tr("Review");
  }
  return {};
}

void ExportWizard::build_steps() {
  const std::vector<Step> order = {
      Step::Info, Step::Mods, Step::Executables, Step::Tree, Step::Review,
  };
  for (Step id : order) {
    StepState state;
    state.id    = id;
    state.title = step_title(id);
    steps_.push_back(state);
  }
  steps_.front().visited = true;
}

void ExportWizard::load_foreign_mods() {
  foreign_mods_.clear();
  if (snapshot_.profiles.empty())
    return;
  for (const auto &entry : snapshot_.profiles.front().mods) {
    if (entry.foreign)
      foreign_mods_.insert(entry.mod_id);
  }
}

void ExportWizard::build_mod_rows() {
  // Collect mod folder names.  If mod_state.json exists (new instances)
  // we use the tracked entries; otherwise fall back to scanning the mods/
  // directory on disk so old instances still work.
  struct Row {
    int32_t pos = 0;
    std::string folder;
  };
  std::vector<Row> rows;

  if (!snapshot_.mod_entries.empty()) {
    const auto separators = engine::gmmpack::separator_folders(snapshot_);
    for (const auto &[folder, entry] : snapshot_.mod_entries) {
      if (separators.count(folder))
        continue;
      const int32_t pos = entry.list_position < 0 ? INT32_MAX : entry.list_position;
      rows.push_back({pos, folder});
    }
  } else if (!mods_dir_.empty()) {
    // Fallback: scan mods/ directory for folders that contain a meta.ini
    // or at minimum look like mod folders (skip hidden/system dirs and
    // separators, which are never exported as mods).
    for (const auto &entry : std::filesystem::directory_iterator(mods_dir_)) {
      if (entry.is_symlink())
        throw std::runtime_error("Linked mod folder: " + path_key(entry.path()));
      if (!entry.is_directory())
        continue;
      const std::string name = path_key(entry.path().filename());
      if (name.empty() || name[0] == '.')
        continue;
      if (name.ends_with("_separator")) {
        snapshot_.mod_entries.try_emplace(name);
        continue;
      }
      rows.push_back({INT32_MAX, name});
      // Seed a synthetic tracking entry so filtered_snapshot() hands
      // the packer entries it can work with (old instances have an
      // empty mod_entries map).
      engine::ModTrackingEntry te;
      te.list_position            = static_cast<int32_t>(rows.size());
      snapshot_.mod_entries[name] = te;
    }
  }

  std::sort(rows.begin(), rows.end(), [](const Row &a, const Row &b) {
    return a.pos != b.pos ? a.pos < b.pos : a.folder < b.folder;
  });

  for (const auto &row : rows) {
    ModRow out;
    out.folder     = row.folder;
    const auto it  = snapshot_.mod_entries.find(row.folder);
    out.disabled   = it != snapshot_.mod_entries.end() && it->second.disabled;
    out.is_vanilla = foreign_mods_.count(row.folder) > 0;
    if (!engine::gmmpack::valid_archive_path(row.folder) ||
        row.folder.find('/') != std::string::npos)
      throw std::runtime_error("Invalid mod folder: " + row.folder);
    engine::ModMeta meta;
    if (!mods_dir_.empty())
      meta = engine::ModMeta::load(mods_dir_, row.folder);
    out.source = QString::fromStdString(
        meta.source_type().empty() ? "manual" : meta.source_type());
    out.is_manual = out.source == QStringLiteral("manual") ||
                    !engine::gmmpack::resolve_mod_source(meta, snapshot_.game_id,
                                                         snapshot_.steam_appid)
                         .has_value();
    if (out.is_manual && meta.source_type() == "direct") {
      // A rejected URL must never turn into an offer to bundle local files.
      out.source = tr("Blocked direct URL (check credentials, query or fragment)");
      out.is_manual = false;
      out.resolvable = false;
      out.included = false;
      mods_.push_back(std::move(out));
      continue;
    }
    // A manual/unknown mod has no download identity, so exporting it means
    // bundling its folder: that is only possible when the folder has files.
    std::string error;
    const bool bundleable = out.is_manual &&
        engine::gmmpack::can_embed_folder(mods_dir_, row.folder, &error);
    out.scan_error = QString::fromStdString(error);
    out.resolvable        = !out.is_manual || bundleable;
    // Vanilla masters can never be exported; manual/unknown sources are
    // opt-in (unchecked but selectable - they bundle as-is); disabled mods are
    // unchecked but still exportable if re-checked.
    if (out.is_vanilla) {
      out.included = false;
    } else if (out.is_manual) {
      out.included = false;
    } else {
      out.included = out.resolvable && !out.disabled;
    }
    mods_.push_back(std::move(out));
  }
}

void ExportWizard::build_exe_rows() {
  for (size_t i = 0; i < snapshot_.executables.size(); ++i) {
    const auto &exe = snapshot_.executables[i];
    ExeRow row;
    row.index = static_cast<int>(i);
    row.title = QString::fromStdString(exe.title.empty() ? exe.path : exe.title);
    row.path  = QString::fromStdString(exe.path);
    row.args  = QString::fromStdString(exe.args);
    exes_.push_back(std::move(row));
  }
}

void ExportWizard::build_pages() {
  stack_->addWidget(wrap_scroll(build_info_page()));    // Info
  stack_->addWidget(build_mods_page());                 // Mods
  stack_->addWidget(build_executables_page());          // Executables
  stack_->addWidget(build_tree_page());                 // Tree
  stack_->addWidget(wrap_scroll(build_review_page()));  // Review
}

void ExportWizard::go_to(int index) {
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

void ExportWizard::on_next() {
  if (steps_[current_].id == Step::Info && name_edit_->text().trimmed().isEmpty()) {
    QMessageBox::information(this, tr("Info"), tr("Please give the modpack a name."));
    return;
  }
  if (steps_[current_].id == Step::Mods) {
    const bool any = std::any_of(mods_.begin(), mods_.end(), [](const ModRow &r) {
      return r.included;
    });
    if (!any) {
      QMessageBox::information(this, tr("Mods"),
                               tr("Select at least one mod to export."));
      return;
    }
  }
  if (current_ >= static_cast<int>(steps_.size()) - 1) {
    on_export();
    return;
  }
  int next = current_ + 1;
  while (next < static_cast<int>(steps_.size()) && steps_[next].skipped) {
    ++next;
  }
  if (next >= static_cast<int>(steps_.size())) {
    on_export();
    return;
  }
  go_to(next);
}

void ExportWizard::on_back() {
  int prev = current_ - 1;
  while (prev >= 0 && steps_[prev].skipped)
    --prev;
  if (prev >= 0)
    go_to(prev);
}

void ExportWizard::reject() {
  if (exporting_) {
    on_cancel();
    return;
  }
  QDialog::reject();
}

void ExportWizard::closeEvent(QCloseEvent *event) {
  if (exporting_) {
    export_cancel_->raise();
    event->ignore();
    return;
  }
  if (pack_building_ && pack_thread_ != nullptr)
    pack_thread_->cancel();
  QDialog::closeEvent(event);
}

void ExportWizard::on_cancel() {
  if (exporting_) {
    export_cancel_->raise();
    status_label_->setText(tr("Cancelling export..."));
    return;
  }
  if (pack_building_ && pack_thread_ != nullptr)
    pack_thread_->cancel();
  if (current_ > 0) {
    const auto answer = QMessageBox::question(
        this, tr("Export Modpack"),
        tr("Cancel the modpack export? Your choices will be lost."));
    if (answer != QMessageBox::Yes)
      return;
  }
  reject();
}

void ExportWizard::on_step_clicked(QListWidgetItem *item) {
  const int index = sidebar_->row(item);
  // Only back-navigation to already-visited steps; never forward past
  // the furthest visited step and never onto skipped steps.
  int furthest = current_;
  for (int i = 0; i < static_cast<int>(steps_.size()); ++i) {
    if (steps_[i].visited && !steps_[i].skipped)
      furthest = i;
  }
  if (index <= furthest && !steps_[index].skipped)
    go_to(index);
  refresh_chrome();
}

void ExportWizard::refresh_chrome() {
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
    } else if (steps_[i].visited) {
      font.setBold(false);
      font.setStrikeOut(false);
      label = QStringLiteral("\u2713 ") + label;
    } else {
      font.setBold(false);
      font.setStrikeOut(false);
      label = QStringLiteral("\u25CB ") + label;
    }
    item->setFont(font);
    item->setText(label);
  }
  sidebar_->setCurrentRow(current_);

  // Back hidden on the first step; Next becomes Export on Review.
  back_button_->setVisible(current_ != 0);
  const bool is_last = current_ == static_cast<int>(steps_.size()) - 1;
  next_button_->setText(is_last ? tr("Export") : tr("Next >"));
  // Nothing downstream can be trusted while a run is in flight: the Tree and
  // Review pages are still empty and Export would queue a second run.
  next_button_->setEnabled(!pack_building_);
}

// ---------------------------------------------------------------------------
// Page builders
// ---------------------------------------------------------------------------

QWidget *ExportWizard::build_info_page() {
  auto *page   = new QWidget();
  auto *layout = new QVBoxLayout(page);
  auto *form   = new QFormLayout();

  name_edit_ = new QLineEdit(page);
  name_edit_->setText(QString::fromStdString(snapshot_.display_name));
  form->addRow(tr("Pack name:"), name_edit_);

  author_edit_ = new QLineEdit(page);
  form->addRow(tr("Author:"), author_edit_);

  homepage_edit_ = new QLineEdit(page);
  homepage_edit_->setPlaceholderText(QStringLiteral("https://..."));
  form->addRow(tr("Homepage (optional):"), homepage_edit_);
  layout->addLayout(form);

  layout->addWidget(new QLabel(tr("Description:"), page));
  desc_edit_ = new QTextEdit(page);
  desc_edit_->setPlaceholderText(tr("What does this modpack do?"));
  layout->addWidget(desc_edit_);

  layout->addWidget(new QLabel(tr("Install instructions (optional):"), page));
  instructions_edit_ = new QTextEdit(page);
  layout->addWidget(instructions_edit_);

  layout->addStretch(1);
  return page;
}

QWidget *ExportWizard::build_mods_page() {
  auto *page   = new QWidget();
  auto *layout = new QVBoxLayout(page);

  mods_count_ = new QLabel(page);
  layout->addWidget(mods_count_);

  auto *notice = new QLabel(tr("Selecting a manual or unknown mod shares its files, "
                               "including INIs and executables. Check for private settings "
                               "before bundling. Root manager metadata is excluded."), page);
  notice->setWordWrap(true);
  layout->addWidget(notice);

  auto *actions = new QHBoxLayout();
  actions->addStretch(1);
  auto *exclude = new QPushButton(tr("Exclude All Disabled"), page);
  connect(exclude, &QPushButton::clicked, this, &ExportWizard::on_exclude_disabled);
  actions->addWidget(exclude);
  layout->addLayout(actions);

  mods_table_ = new QTableWidget(page);
  mods_table_->setColumnCount(5);
  mods_table_->setHorizontalHeaderLabels(
      {tr("Include"), tr("Name"), tr("Source"), tr("Category"), tr("Update Policy")});
  mods_table_->horizontalHeader()->setStretchLastSection(false);
  mods_table_->horizontalHeader()->setSectionResizeMode(0,
                                                        QHeaderView::ResizeToContents);
  mods_table_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
  mods_table_->horizontalHeader()->setSectionResizeMode(2,
                                                        QHeaderView::ResizeToContents);
  mods_table_->horizontalHeader()->setSectionResizeMode(3,
                                                        QHeaderView::ResizeToContents);
  mods_table_->horizontalHeader()->setSectionResizeMode(4,
                                                        QHeaderView::ResizeToContents);
  mods_table_->setSelectionBehavior(QAbstractItemView::SelectRows);
  mods_table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
  mods_table_->setRowCount(static_cast<int>(mods_.size()));

  const QPalette palette = this->palette();
  const QColor dim       = palette.color(QPalette::Disabled, QPalette::WindowText);
  for (int row = 0; row < static_cast<int>(mods_.size()); ++row) {
    const ModRow &mod = mods_[row];
    auto *check       = new QCheckBox(mods_table_);
    check->setChecked(mod.included);
    check->setEnabled(mod.resolvable);
    check->setProperty("row", row);
    if (mod.is_vanilla) {
      check->setChecked(false);
      check->setEnabled(false);
      check->setToolTip(tr("Vanilla game master - cannot be exported."));
    } else if (mod.is_manual) {
      check->setChecked(false);
      check->setEnabled(mod.resolvable);
      if (mod.resolvable) {
        check->setToolTip(tr("Manual/unknown source. Checking this will bundle the "
                             "mod files except root manager metadata."));
      } else {
        check->setToolTip(mod.scan_error.isEmpty() ? tr("Nothing to bundle.")
                                                   : mod.scan_error);
      }
    } else if (mod.disabled) {
      check->setToolTip(tr("This mod is disabled in the instance."));
    }
    connect(check, &QCheckBox::toggled, this, &ExportWizard::on_mod_include_toggled);
    // Center the checkbox in its cell.
    auto *cell        = new QWidget(mods_table_);
    auto *cell_layout = new QHBoxLayout(cell);
    cell_layout->setContentsMargins(0, 0, 0, 0);
    cell_layout->setAlignment(Qt::AlignCenter);
    cell_layout->addWidget(check);
    mods_table_->setCellWidget(row, 0, cell);

    auto *name_item = new QTableWidgetItem(QString::fromStdString(mod.folder));
    name_item->setData(Qt::UserRole, row);
    if (mod.is_vanilla) {
      name_item->setForeground(dim);
      name_item->setToolTip(tr("Vanilla game master - cannot be exported."));
    } else if (mod.is_manual) {
      name_item->setToolTip(tr("Manual/unknown source. Checking this will bundle the "
                               "mod files except root manager metadata."));
    } else if (mod.disabled) {
      name_item->setToolTip(tr("This mod is disabled in the instance."));
    }
    if (!mod.scan_error.isEmpty()) {
      name_item->setToolTip(mod.scan_error);
      name_item->setText(name_item->text() + tr(" (scan failed)"));
    }
    mods_table_->setItem(row, 1, name_item);
    auto *source_item = new QTableWidgetItem(mod.source);
    if (mod.is_vanilla || mod.is_manual) {
      source_item->setForeground(dim);
    }
    mods_table_->setItem(row, 2, source_item);
    // Category: drives the pack's mod.category and the install phase (required
    // mods install before optional ones). Required is the first item and so
    // the untouched default - a pack exists to reproduce this instance, so a
    // mod the author never demoted is one the importer has to install. Vanilla
    // masters are never exported.
    auto *category = new QComboBox(mods_table_);
    category->addItem(tr("Required"));
    category->addItem(tr("Recommended"));
    category->addItem(tr("Optional"));
    category->setProperty("row", row);
    if (mod.is_vanilla || !mod.resolvable) {
      category->setEnabled(false);
    }
    connect(category, &QComboBox::currentIndexChanged, this,
            &ExportWizard::on_category_changed);
    mods_table_->setCellWidget(row, 3, category);
    // Per-mod update policy. Vanilla masters and manual mods have no provider
    // to pin against (a manual mod's bytes ship in the pack itself); steam
    // workshop resolution is client-subscription based, so those rows stay
    // "latest".
    auto *policy = new QComboBox(mods_table_);
    policy->addItem(tr("Latest"));
    policy->addItem(tr("Exact Version"));
    policy->setProperty("row", row);
    const bool steam = mod.source == QStringLiteral("steam") ||
                       mod.source == QStringLiteral("steam_workshop");
    if (mod.is_vanilla || !mod.resolvable || mod.is_manual || steam) {
      policy->setEnabled(false);
      policy->setToolTip(mod.is_manual
                             ? tr("A bundled mod carries its own files - there is "
                                  "no separate version to pin.")
                             : tr("This mod can only be exported with update policy "
                                  "Latest."));
    }
    connect(policy, &QComboBox::currentIndexChanged, this,
            &ExportWizard::on_policy_changed);
    mods_table_->setCellWidget(row, 4, policy);
  }
  layout->addWidget(mods_table_, 1);

  refresh_mods_count();
  return page;
}

QWidget *ExportWizard::build_executables_page() {
  auto *page   = new QWidget();
  auto *layout = new QVBoxLayout(page);
  if (exes_.empty()) {
    auto *note = new QLabel(tr("No executables in this instance."), page);
    note->setAlignment(Qt::AlignCenter);
    layout->addStretch(1);
    layout->addWidget(note);
    layout->addStretch(1);
    return page;
  }

  exes_table_ = new QTableWidget(page);
  auto *notice = new QLabel(tr("Only select tools and environment values you want to "
                               "share. Arguments and selected values are public."), page);
  notice->setWordWrap(true);
  layout->addWidget(notice);
  exes_table_->setColumnCount(6);
  exes_table_->setHorizontalHeaderLabels(
      {tr("Include"), tr("Name"), tr("Path"), tr("Args"), tr("Auto-run setup"),
       tr("Share environment")});
  exes_table_->horizontalHeader()->setSectionResizeMode(4, QHeaderView::ResizeToContents);
  exes_table_->horizontalHeader()->setStretchLastSection(true);
  exes_table_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
  exes_table_->setSelectionBehavior(QAbstractItemView::SelectRows);
  exes_table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
  exes_table_->setRowCount(static_cast<int>(exes_.size()));
  for (int row = 0; row < static_cast<int>(exes_.size()); ++row) {
    auto *check = new QCheckBox(exes_table_);
    check->setChecked(exes_[row].included);
    check->setProperty("row", row);
    connect(check, &QCheckBox::toggled, this, &ExportWizard::on_exe_include_toggled);
    auto *cell        = new QWidget(exes_table_);
    auto *cell_layout = new QHBoxLayout(cell);
    cell_layout->setContentsMargins(0, 0, 0, 0);
    cell_layout->setAlignment(Qt::AlignCenter);
    cell_layout->addWidget(check);
    exes_table_->setCellWidget(row, 0, cell);
    exes_table_->setItem(row, 1, new QTableWidgetItem(exes_[row].title));
    exes_table_->setItem(row, 2, new QTableWidgetItem(exes_[row].path));
    exes_table_->setItem(row, 3, new QTableWidgetItem(exes_[row].args));
    auto *setup = new QCheckBox(tr("Run automatically"), exes_table_);
    setup->setEnabled(check->isChecked());
    connect(check, &QCheckBox::toggled, setup, &QCheckBox::setEnabled);
    setup->setToolTip(tr("Run on installation and again when the mod set changes."));
    connect(setup, &QCheckBox::toggled, this, [this, row](bool enabled) {
      exes_[row].setup = enabled;
      mark_pack_dirty();
    });
    exes_table_->setCellWidget(row, 4, setup);
    const auto &exe = snapshot_.executables[exes_[row].index];
    check->setEnabled(!exe.mod.empty() && !exe.path.empty());
    auto *values = new QWidget(exes_table_);
    auto *choices = new QVBoxLayout(values);
    choices->setContentsMargins(0, 0, 0, 0);
    for (size_t i = 0; i < exe.env.size(); ++i) {
      const auto eq = exe.env[i].find('=');
      if (eq == std::string::npos || eq == 0)
        continue;
      auto *share = new QCheckBox(QString::fromStdString(exe.env[i].substr(0, eq)), values);
      share->setEnabled(check->isChecked());
      connect(check, &QCheckBox::toggled, share, &QCheckBox::setEnabled);
      connect(share, &QCheckBox::toggled, this, [this, row, i](bool selected) {
        if (selected)
          exes_[row].selected_env.insert(i);
        else
          exes_[row].selected_env.erase(i);
        mark_pack_dirty();
      });
      choices->addWidget(share);
    }
    exes_table_->setCellWidget(row, 5, values);
  }
  exes_table_->resizeRowsToContents();
  layout->addWidget(exes_table_, 1);
  return page;
}

QWidget *ExportWizard::build_tree_page() {
  auto *page   = new QWidget();
  auto *layout = new QVBoxLayout(page);
  layout->addWidget(
      new QLabel(tr("Preview of the separator/mod layout written to the pack."), page));
  tree_ = new QTreeWidget(page);
  tree_->setHeaderLabel(tr("Archive contents"));
  connect(tree_, &QTreeWidget::itemChanged, this, [this](QTreeWidgetItem *item, int) {
    const auto key = item->data(0, Qt::UserRole).toString().toStdString();
    if (key.empty())
      return;
    if (item->checkState(0) == Qt::Checked)
      selected_ini_.insert(key);
    else
      selected_ini_.erase(key);
    mark_pack_dirty();
  });
  tree_->setEditTriggers(QAbstractItemView::NoEditTriggers);
  layout->addWidget(tree_, 1);
  tree_summary_ = new QLabel(page);
  tree_summary_->setWordWrap(true);
  layout->addWidget(tree_summary_);

  // Below the summary, above the navigation row. Hidden until a build is
  // actually out: the page must look the same as any other when nothing runs.
  tree_progress_label_ = new QLabel(page);
  tree_progress_label_->setWordWrap(true);
  tree_progress_label_->hide();
  layout->addWidget(tree_progress_label_);
  tree_progress_ = new QProgressBar(page);
  tree_progress_->setRange(0, 1000);
  tree_progress_->setValue(0);
  tree_progress_->setTextVisible(true);
  tree_progress_->setFormat(QStringLiteral("%p%"));
  tree_progress_->hide();
  layout->addWidget(tree_progress_);
  return page;
}

QWidget *ExportWizard::build_review_page() {
  auto *page   = new QWidget();
  auto *layout = new QVBoxLayout(page);

  review_summary_ = new QLabel(page);
  review_summary_->setWordWrap(true);
  layout->addWidget(review_summary_);

  auto *form   = new QFormLayout();
  output_edit_ = new QLineEdit(page);
  QString name = QString::fromStdString(snapshot_.display_name).trimmed();
  if (name.isEmpty())
    name = tr("modpack");
  const QString desktop =
      QStandardPaths::writableLocation(QStandardPaths::DesktopLocation);
  const QString base = desktop.isEmpty() ? QStringLiteral("~") : desktop;
  output_edit_->setText(base + QStringLiteral("/") + name + QStringLiteral(".gmmpack"));
  auto *row        = new QWidget(page);
  auto *row_layout = new QHBoxLayout(row);
  row_layout->setContentsMargins(0, 0, 0, 0);
  row_layout->addWidget(output_edit_, 1);
  auto *browse = new QPushButton(tr("Browse..."), row);
  connect(browse, &QPushButton::clicked, this, &ExportWizard::on_browse_output);
  row_layout->addWidget(browse);
  form->addRow(tr("Output file:"), row);
  layout->addLayout(form);

  progress_ = new QProgressBar(page);
  progress_->setMinimum(0);
  progress_->setMaximum(1);
  progress_->setValue(0);
  layout->addWidget(progress_);

  status_label_ = new QLabel(page);
  status_label_->setWordWrap(true);
  layout->addWidget(status_label_);

  layout->addStretch(1);
  return page;
}

// ---------------------------------------------------------------------------
// Page hooks + slots
// ---------------------------------------------------------------------------

void ExportWizard::on_page_entered(int index) {
  if (steps_[index].id != Step::Tree && steps_[index].id != Step::Review)
    return;
  // Tree and Review are two views of one build; the first of them to be
  // reached starts it, the second reuses the cache.
  if (pack_dirty_ && !pack_building_)
    build_pack();
  refresh_tree();
  refresh_review();
}

ExportPackThread *ExportWizard::ensure_pack_thread() {
  if (pack_thread_ == nullptr) {
    pack_thread_ = new ExportPackThread(this);
    connect(pack_thread_->worker(), &ExportPackWorker::finished, this,
            &ExportWizard::on_pack_built);
    pack_progress_timer_ = new QTimer(this);
    pack_progress_timer_->setInterval(100);
    connect(pack_progress_timer_, &QTimer::timeout, this,
            &ExportWizard::update_pack_progress);
  }
  return pack_thread_;
}

void ExportWizard::build_pack() {
  // Snapshot the choices here, on the UI thread: the worker never reads a
  // widget.
  PackBuildRequest request;
  request.snapshot = filtered_snapshot();
  request.mods_dir = mods_dir_;
  request.options  = pack_options();
  pending_report_ = std::make_shared<engine::gmmpack::PackReport>();
  request.options.report = pending_report_;
  pack_dirty_      = false;
  // Thread first: set_pack_busy starts the progress timer, which lives on the
  // thread that was just created.
  ExportPackThread *thread = ensure_pack_thread();
  set_pack_busy(true);
  thread->start(std::move(request));
}

void ExportWizard::set_pack_busy(bool busy) {
  pack_building_ = busy;
  if (tree_progress_ != nullptr && tree_progress_label_ != nullptr) {
    // Visibility is state, not progress: the bar is up exactly while a preview
    // build is out and gone the moment it lands, so the page renders normally
    // after. An archive write is not shown here - create_gmmpack publishes
    // nothing, so a bar reading it would sit at zero.
    const bool show = busy && !exporting_;
    tree_progress_->setVisible(show);
    tree_progress_label_->setVisible(show);
    if (!show)
      tree_progress_->setValue(0);
  }
  if (pack_progress_timer_ != nullptr) {
    if (busy)
      pack_progress_timer_->start();
    else
      pack_progress_timer_->stop();
  }
  if (progress_ != nullptr) {
    // An archive write publishes nothing - create_gmmpack takes no progress
    // sink - so that bar keeps the indeterminate form, which is honest for it.
    // A preview build has real counts, and update_pack_progress() drives both
    // bars from them.
    progress_->setRange(0, exporting_ ? 0 : 1000);
    if (!busy && !exporting_)
      progress_->setValue(0);
  }
  if (status_label_ != nullptr && busy) {
    status_label_->setText(exporting_ ? tr("Writing the archive...")
                                      : tr("Reading the instance's mod folders..."));
  }
  refresh_chrome();
}

void ExportWizard::update_pack_progress() {
  if (!pack_building_ || pack_thread_ == nullptr || exporting_)
    return;
  const std::shared_ptr<engine::gmmpack::PackProgress> progress =
      pack_thread_->progress();
  if (!progress)
    return;
  const int value = static_cast<int>(progress->fraction() * 1000.0);
  if (progress_ != nullptr)
    progress_->setValue(value);
  if (tree_progress_ == nullptr || tree_progress_label_ == nullptr)
    return;
  tree_progress_->setValue(value);
  tree_progress_label_->setText(
      pack_thread_->cancelled() ? tr("Cancelling...") : describe_progress(*progress));
}

QString
ExportWizard::describe_progress(const engine::gmmpack::PackProgress &progress) const {
  using engine::gmmpack::PackStage;
  const int item   = progress.item.load();
  const int total  = progress.total.load();
  const int detail = progress.detail_item.load();
  const int files  = progress.detail_total.load();
  std::string raw_name;
  {
    const std::lock_guard lock(progress.name_mutex);
    raw_name = progress.name;
  }
  const QString name = QString::fromStdString(raw_name);
  // The file counter is the half that answers "is it stuck": it ticks while one
  // multi-megabyte texture is being hashed inside a single stage unit. A unit
  // with nothing to hash has no file count and says so by omitting it.
  const QString files_suffix =
      files > 0 ? tr(" (%1/%2 files)").arg(detail).arg(files) : QString{};
  switch (static_cast<PackStage>(progress.stage.load())) {
  case PackStage::Sources:
    return files > 0 ? tr("Hashing %1%2").arg(name, files_suffix)
                     : tr("Resolving %1 (%2/%3 mods)").arg(name).arg(item).arg(total);
  case PackStage::Executables:
    return tr("Resolving %1 (%2/%3 mods)").arg(name).arg(item).arg(total);
  case PackStage::Ini:
    return tr("Reading mod settings (%1/%2 mods)").arg(item).arg(total);
  case PackStage::Patches:
    return tr("Diffing %1 (%2/%3 files)").arg(name).arg(item).arg(total);
  case PackStage::Tree:
    return tr("Building the mod tree (%1/%2 mods)").arg(item).arg(total);
  case PackStage::Payload:
    return tr("Loading %1 (%2/%3 files)").arg(name).arg(item).arg(total);
  case PackStage::Count:
    break;
  }
  return QString{};
}

void ExportWizard::mark_pack_dirty() {
  pack_dirty_ = true;
}

void ExportWizard::on_pack_input_changed() {
  mark_pack_dirty();
}

void ExportWizard::on_pack_built(PackBuildResult result) {
  if (exporting_) {
    exporting_ = false;
    set_pack_busy(false);
    if (!result.ok) {
      status_label_->setText(
          tr("Export failed: %1").arg(QString::fromStdString(result.error)));
      QMessageBox::warning(
          this, tr("Export Modpack"),
          tr("Export failed: %1").arg(QString::fromStdString(result.error)));
      return;
    }
    QString summary = tr("Exported to %1").arg(output_edit_->text().trimmed());
    ++snapshot_.modpack_revision;
    QSettings settings(QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation)
                           + QStringLiteral("/pack-exports.ini"), QSettings::IniFormat);
    settings.setValue(lineage_key_, QStringList{QString::fromStdString(snapshot_.modpack_id),
                                                QString::number(snapshot_.modpack_revision)});
    settings.sync();
    if (settings.status() != QSettings::NoError)
      summary += tr("\nCould not save export identity and revision.");
    if (!result.error.empty())
      summary += QStringLiteral("\n") + QString::fromStdString(result.error);
    if (result.export_result.embedded_mod_count > 0) {
      summary += tr("\n%1 mods bundled into the archive (%2 files)")
                     .arg(static_cast<int>(result.export_result.embedded_mod_count))
                     .arg(static_cast<int>(result.export_result.embedded_file_count));
    }
    for (const auto &warning : result.export_result.warnings)
      summary += "\n" + QString::fromStdString(warning);
    status_label_->setText(summary);
    if (progress_ != nullptr) {
      progress_->setRange(0, 1);
      progress_->setValue(1);
    }
    QMessageBox::information(this, tr("Export Modpack"), summary);
    accept();
    return;
  }

  if (result.cancelled) {
    // The wizard is going away (or the user asked to stop); leave the cache
    // empty and dirty so a re-entered page starts a fresh run.
    pack_dirty_ = true;
    pack_ready_ = false;
    set_pack_busy(false);
    refresh_tree();
    refresh_review();
    return;
  }
  if (!result.ok || !result.pack.build_error.empty() || !scan_error_.isEmpty()) {
    if (!result.pack.build_error.empty())
      result.error = result.pack.build_error;
    if (!scan_error_.isEmpty())
      result.error = scan_error_.toStdString();
    pack_ready_ = false;
    pack_error_ = QString::fromStdString(result.error);
    set_pack_busy(false);
    refresh_tree();
    refresh_review();
    return;
  }
  report_ = std::move(*pending_report_);
  pending_report_.reset();
  const std::unordered_set<std::string> candidates(report_.ini_candidates.begin(),
                                                   report_.ini_candidates.end());
  std::erase_if(selected_ini_, [&](const auto &key) { return !candidates.count(key); });
  pack_       = std::move(result.pack);
  pack_ready_ = true;
  pack_error_.clear();
  if (progress_ != nullptr)
    progress_->setValue(1000);
  set_pack_busy(false);
  refresh_tree();
  refresh_review();
}

void ExportWizard::refresh_mods_count() {
  if (mods_count_ == nullptr)
    return;
  int selected = 0;
  for (const auto &mod : mods_) {
    if (mod.included)
      ++selected;
  }
  mods_count_->setText(
      tr("%1 of %2 mods selected").arg(selected).arg(static_cast<int>(mods_.size())));
}

void ExportWizard::refresh_tree() {
  if (tree_ == nullptr)
    return;
  tree_->clear();
  const QPalette palette  = this->palette();
  const QColor dim        = palette.color(QPalette::Disabled, QPalette::WindowText);
  const QIcon folder_icon = style()->standardIcon(QStyle::SP_DirIcon);
  const QIcon file_icon   = style()->standardIcon(QStyle::SP_FileIcon);

  if (!pack_ready_) {
    const QString waiting =
        pack_error_.isEmpty()
            ? (pack_building_ ? tr("Reading the instance's mod folders...")
                              : tr("No preview built yet."))
            : tr("Preview failed: %1").arg(pack_error_);
    auto *item = new QTreeWidgetItem({waiting});
    item->setIcon(0, folder_icon);
    tree_->addTopLevelItem(item);
    if (tree_summary_ != nullptr) {
      // Measured, not guessed: on a 199-mod / 5.6 GB instance the stages other
      // than the diffing add up to about 11 seconds, while binary-diffing the
      // 1,061 files two mods ship at the same path took over 40 minutes - one
      // 48 MB file alone took 195 s. Say where the time goes.
      tree_summary_->setText(
          tr("The slow part is binary-diffing every file that two mods ship at the "
             "same path - on a large instance that is thousands of files, and one "
             "big texture can take minutes on its own. Everything else (hashing "
             "bundled mods, parsing their settings) takes seconds."));
    }
    return;
  }

  const engine::gmmpack::PackOptions options                       = pack_options();
  const engine::gmmpack::Gmmpack &pack                             = pack_;
  const engine::gmmpack::Manifest manifest                         = pack.manifest;
  const std::vector<engine::gmmpack::ModEntry> &mod_entries        = pack.mods;
  const std::vector<engine::gmmpack::ExecutableEntry> &exe_entries = pack.executables;
  const engine::gmmpack::TreeRoot layout                           = pack.tree;

  QString archive_name;
  if (output_edit_ != nullptr) {
    const QString out = output_edit_->text().trimmed();
    if (!out.isEmpty())
      archive_name = QString::fromStdString(
          std::filesystem::path(out.toStdString()).filename().string());
  }
  if (archive_name.isEmpty()) {
    QString name = QString::fromStdString(manifest.info.name).trimmed();
    if (name.isEmpty())
      name = tr("modpack");
    archive_name = name + QStringLiteral(".gmmpack");
  }

  auto *root = new QTreeWidgetItem({archive_name});
  root->setIcon(0, file_icon);
  root->setExpanded(true);
  tree_->addTopLevelItem(root);

  const QString manifest_summary =
      tr("%1 by %2 - game %3")
          .arg(QString::fromStdString(manifest.info.name))
          .arg(QString::fromStdString(manifest.info.author).isEmpty()
                   ? tr("Unknown")
                   : QString::fromStdString(manifest.info.author))
          .arg(QString::fromStdString(manifest.info.gmm_game_id));
  auto *manifest_item = new QTreeWidgetItem({QStringLiteral("manifest.json")});
  manifest_item->setIcon(0, file_icon);
  manifest_item->setToolTip(0, manifest_summary);
  manifest_item->addChild(new QTreeWidgetItem({manifest_summary}));
  root->addChild(manifest_item);

  auto mod_source_name = [](const engine::gmmpack::ModEntry &mod) {
    return std::visit(
        [](const auto &s) -> std::string {
          return s.provider;
        },
        mod.source);
  };

  auto *mods_folder = new QTreeWidgetItem({QStringLiteral("mods/")});
  mods_folder->setIcon(0, folder_icon);
  for (const auto &mod : mod_entries) {
    const QString label = QStringLiteral("mods/%1.json - %2 (%3)")
                              .arg(QString::fromStdString(mod.id))
                              .arg(QString::fromStdString(mod.name))
                              .arg(QString::fromStdString(mod_source_name(mod)));
    auto *item          = new QTreeWidgetItem({label});
    item->setIcon(0, file_icon);
    mods_folder->addChild(item);
  }
  root->addChild(mods_folder);

  std::function<void(QTreeWidgetItem *, const std::vector<engine::gmmpack::TreeNode> &)>
      add_nodes = [&](QTreeWidgetItem *parent,
                      const std::vector<engine::gmmpack::TreeNode> &nodes) {
        for (const auto &node : nodes) {
          if (std::holds_alternative<engine::gmmpack::SeparatorNode>(node.data)) {
            const auto &sep = std::get<engine::gmmpack::SeparatorNode>(node.data);
            auto *item      = new QTreeWidgetItem({QString::fromStdString(sep.name)});
            item->setIcon(0, folder_icon);
            item->setExpanded(!sep.collapsed);
            add_nodes(item, sep.children);
            parent->addChild(item);
          } else {
            const auto &mod = std::get<engine::gmmpack::ModNode>(node.data);
            QString label   = QString::fromStdString(mod.id);
            if (!mod.enabled)
              label += tr(" (disabled)");
            auto *item = new QTreeWidgetItem({label});
            item->setIcon(0, file_icon);
            if (!mod.enabled)
              item->setForeground(0, dim);
            parent->addChild(item);
          }
        }
      };
  std::unordered_map<std::string, std::string> exe_titles;
  for (const auto &exe : snapshot_.executables) {
    if (!exe.title.empty())
      exe_titles[exe.path] = exe.title;
  }
  auto *exes_folder = new QTreeWidgetItem({QStringLiteral("executables/")});
  exes_folder->setIcon(0, folder_icon);
  for (const auto &exe : exe_entries) {
    QString title;
    const auto it = exe_titles.find(exe.relative_path);
    if (it != exe_titles.end())
      title = QString::fromStdString(it->second);
    if (title.isEmpty())
      title = QString::fromStdString(exe.relative_path);
    const QString label = QStringLiteral("executables/%1.json - %2")
                              .arg(QString::fromStdString(exe.id))
                              .arg(title);
    auto *item          = new QTreeWidgetItem({label});
    item->setIcon(0, file_icon);
    exes_folder->addChild(item);
  }
  root->addChild(exes_folder);

  // files/ - the payload of bundled manual mods, one subdirectory per mod.
  size_t embedded_mods  = 0;
  size_t embedded_files = 0;
  for (const auto &mod : mod_entries) {
    const auto *src = std::get_if<engine::gmmpack::ModSourceEmbedded>(&mod.source);
    if (src == nullptr)
      continue;
    ++embedded_mods;
    embedded_files += src->files.size();
    auto *mod_files =
        new QTreeWidgetItem({tr("files/%1/ - %2 (%3 files)")
                                 .arg(QString::fromStdString(src->root))
                                 .arg(QString::fromStdString(mod.name))
                                 .arg(static_cast<int>(src->files.size()))});
    mod_files->setIcon(0, folder_icon);
    mod_files->setToolTip(0, tr("Bundled mod payload - import verifies every file's "
                                "size and sha256 before writing it."));
    mods_folder->addChild(mod_files);
  }

  if (!report_.ini_candidates.empty()) {
    auto *folder = new QTreeWidgetItem({tr("Select INI files to share as optional tweaks and binary patches")});
    for (const auto &key : report_.ini_candidates) {
      const auto name = QString::fromStdString(key);
      auto *item = new QTreeWidgetItem({name});
      item->setData(0, Qt::UserRole, name);
      item->setCheckState(0, selected_ini_.count(key) ? Qt::Checked : Qt::Unchecked);
      folder->addChild(item);
    }
    root->addChild(folder);
  }

  if (!pack.patches.empty()) {
    auto *patch_folder = new QTreeWidgetItem({QStringLiteral("patches/")});
    patch_folder->setIcon(0, folder_icon);
    patch_folder->setToolTip(0, tr("Files several mods ship at the same path. Import "
                                   "asks before applying any of them."));
    for (const auto &patch : pack.patches) {
      auto *item = new QTreeWidgetItem(
          {QStringLiteral("%1 - %2")
               .arg(QString::fromStdString(engine::gmmpack::patch_archive_path(patch)))
               .arg(QString::fromStdString(patch.target_path))});
      item->setIcon(0, file_icon);
      patch_folder->addChild(item);
    }
    root->addChild(patch_folder);
  }

  auto *tree_file = new QTreeWidgetItem({QStringLiteral("tree.json")});
  tree_file->setIcon(0, file_icon);
  root->addChild(tree_file);
  add_nodes(tree_file, layout.nodes);

  if (!options.instructions.empty()) {
    auto *instructions = new QTreeWidgetItem({QStringLiteral("instructions.md")});
    instructions->setIcon(0, file_icon);
    root->addChild(instructions);
  }

  if (tree_summary_ != nullptr) {
    QString summary = tr("Archive will contain: %1 mods, %2 executables")
                          .arg(static_cast<int>(mod_entries.size()))
                          .arg(static_cast<int>(exe_entries.size()));
    if (embedded_mods > 0) {
      summary += tr(", %1 bundled mods (%2 files)")
                     .arg(static_cast<int>(embedded_mods))
                     .arg(static_cast<int>(embedded_files));
    }
    if (!pack.patches.empty()) {
      summary += tr(", %1 patches").arg(static_cast<int>(pack.patches.size()));
    }
    tree_summary_->setText(summary);
  }
  tree_->expandAll();
}

void ExportWizard::refresh_review() {
  if (review_summary_ == nullptr)
    return;
  // Count what the engine will actually write, not the checkboxes: a row can
  // be checked and still be unexportable (a manual mod with no folder), and
  // these numbers have to agree with the Tree page. Both pages read the one
  // cached build, so neither re-runs the packer.
  if (!pack_ready_) {
    review_summary_->setText(pack_error_.isEmpty()
                                 ? (pack_building_ ? tr("Building the pack preview...")
                                                   : tr("No pack preview built yet."))
                                 : tr("Pack preview failed: %1").arg(pack_error_));
    return;
  }
  const engine::gmmpack::Gmmpack &pack = pack_;
  int embedded                         = 0;
  for (const auto &mod : pack.mods) {
    if (std::holds_alternative<engine::gmmpack::ModSourceEmbedded>(mod.source))
      ++embedded;
  }
  const QString name = name_edit_ ? name_edit_->text().trimmed()
                                  : QString::fromStdString(snapshot_.display_name);
  QString author     = author_edit_ ? author_edit_->text().trimmed() : QString();
  if (author.isEmpty())
    author = tr("Unknown");
  QString summary = tr("%1 by %2\nGame: %3\n%4 mods, %5 executables, %6 separators")
                        .arg(name.isEmpty() ? tr("modpack") : name)
                        .arg(author)
                        .arg(QString::fromStdString(snapshot_.game_id))
                        .arg(static_cast<int>(pack.mods.size()))
                        .arg(static_cast<int>(pack.executables.size()))
                        .arg(separator_count());
  if (embedded > 0) {
    summary += tr("\n%1 of them bundled into the archive").arg(embedded);
  }
  const auto selected = std::count_if(
      report_.ini_candidates.begin(), report_.ini_candidates.end(),
      [this](const auto &key) { return selected_ini_.count(key); });
  summary += tr("\n%1 optional INI tweaks, %2 patches")
                 .arg(static_cast<int>(selected))
                 .arg(static_cast<int>(pack.patches.size()));
  for (const auto &warning : report_.warnings)
    summary += "\n" + QString::fromStdString(warning);
  review_summary_->setTextFormat(Qt::PlainText);
  review_summary_->setText(summary);
}

engine::gmmpack::PackOptions ExportWizard::pack_options() const {
  engine::gmmpack::PackOptions options;
  options.metadata_only = true;
  size_t index = 0;
  for (const auto &row : exes_) {
    if (!row.included)
      continue;
    if (row.setup)
      options.setup_executables.insert(index);
    options.selected_env[index] = row.selected_env;
    ++index;
  }
  options.conflict_reversed = conflict_reversed_;
  options.schema_dir    = schema_dir_;
  options.downloads_dir = downloads_dir_;
  if (author_edit_ != nullptr)
    options.author = author_edit_->text().toStdString();
  if (desc_edit_ != nullptr)
    options.description = desc_edit_->toPlainText().toStdString();
  if (homepage_edit_ != nullptr)
    options.homepage = homepage_edit_->text().toStdString();
  if (instructions_edit_ != nullptr)
    options.instructions = instructions_edit_->toPlainText().toStdString();
  // Per-mod choices from the mods table (only included rows matter - the rest
  // are erased from the filtered snapshot).
  for (const auto &mod : mods_) {
    if (!mod.included)
      continue;
    options.update_policies[mod.folder] = mod.update_policy;
    options.categories[mod.folder]      = mod.category;
    if (mod.is_manual && mod.resolvable)
      options.embed_folders.insert(mod.folder);
  }
  options.selected_ini = selected_ini_;
  return options;
}

engine::InstanceSnapshot ExportWizard::filtered_snapshot() const {
  engine::InstanceSnapshot out = snapshot_;
  const QString name = name_edit_ != nullptr ? name_edit_->text().trimmed() : QString();
  if (!name.isEmpty())
    out.display_name = name.toStdString();
  for (const auto &row : mods_) {
    if (!row.included)
      out.mod_entries.erase(row.folder);
  }
  std::vector<engine::ExecutableEntry> kept;
  for (const auto &row : exes_) {
    if (row.included && row.index >= 0 &&
        row.index < static_cast<int>(snapshot_.executables.size())) {
      kept.push_back(snapshot_.executables[static_cast<size_t>(row.index)]);
    }
  }
  out.executables = std::move(kept);
  return out;
}

int ExportWizard::separator_count() const {
  return static_cast<int>(engine::gmmpack::separator_folders(filtered_snapshot()).size());
}

void ExportWizard::set_mod_included(ModRow &mod, bool included) {
  mod.included = included;
  if (!included) {
    const auto prefix = mod.folder + "/";
    std::erase_if(selected_ini_, [&](const auto &key) { return key.starts_with(prefix); });
  }
}

void ExportWizard::on_exclude_disabled() {
  for (size_t i = 0; i < mods_.size(); ++i) {
    if (mods_[i].disabled && mods_[i].included) {
      set_mod_included(mods_[i], false);
      if (mods_table_ != nullptr) {
        if (auto *cell = mods_table_->cellWidget(static_cast<int>(i), 0)) {
          if (auto *check = cell->findChild<QCheckBox *>()) {
            const bool blocked = check->blockSignals(true);
            check->setChecked(false);
            check->blockSignals(blocked);
          }
        }
      }
    }
  }
  refresh_mods_count();
  mark_pack_dirty();
}

void ExportWizard::on_mod_include_toggled() {
  const auto *check = qobject_cast<const QCheckBox *>(sender());
  if (check == nullptr)
    return;
  const int row = check->property("row").toInt();
  if (row < 0 || row >= static_cast<int>(mods_.size()))
    return;
  set_mod_included(mods_[static_cast<size_t>(row)], check->isChecked());
  refresh_mods_count();
  mark_pack_dirty();
}

void ExportWizard::on_policy_changed() {
  const auto *combo = qobject_cast<const QComboBox *>(sender());
  if (combo == nullptr)
    return;
  const int row = combo->property("row").toInt();
  if (row < 0 || row >= static_cast<int>(mods_.size()))
    return;
  mods_[static_cast<size_t>(row)].update_policy =
      combo->currentIndex() == 1 ? "exact" : "latest";
  mark_pack_dirty();
}

void ExportWizard::on_category_changed() {
  const auto *combo = qobject_cast<const QComboBox *>(sender());
  if (combo == nullptr)
    return;
  const int row = combo->property("row").toInt();
  if (row < 0 || row >= static_cast<int>(mods_.size()))
    return;
  static const char *kCategories[] = {"required", "recommended", "optional"};
  const int index                  = combo->currentIndex();
  mods_[static_cast<size_t>(row)].category =
      (index >= 0 && index < 3) ? kCategories[index] : "required";
  mark_pack_dirty();
}

void ExportWizard::on_exe_include_toggled() {
  const auto *check = qobject_cast<const QCheckBox *>(sender());
  if (check == nullptr)
    return;
  const int row = check->property("row").toInt();
  if (row < 0 || row >= static_cast<int>(exes_.size()))
    return;
  exes_[static_cast<size_t>(row)].included = check->isChecked();
  mark_pack_dirty();
}

void ExportWizard::on_browse_output() {
  const QString path = QFileDialog::getSaveFileName(
      this, tr("Export Modpack"), output_edit_->text(), tr("Modpack (*.gmmpack)"));
  if (!path.isEmpty())
    output_edit_->setText(path);
}

void ExportWizard::on_export() {
  if (!scan_error_.isEmpty()) {
    QMessageBox::warning(this, tr("Incomplete mod scan"), scan_error_);
    return;
  }
  const QString output =
      output_edit_ != nullptr ? output_edit_->text().trimmed() : QString();
  if (output.isEmpty()) {
    QMessageBox::information(this, tr("Review"), tr("Please choose an output file."));
    return;
  }
  // Snapshot the choices here, on the UI thread: the worker never reads a
  // widget. create_gmmpack rebuilds rather than reusing the cached preview, so
  // the archive's manifest carries this moment's revision and timestamps.
  PackBuildRequest request;
  request.snapshot    = filtered_snapshot();
  request.mods_dir    = mods_dir_;
  request.options     = pack_options();
  export_cancel_ = std::make_shared<engine::gmmpack::PackCancel>();
  request.options.export_cancel = export_cancel_;
  request.export_pack = true;
  request.output_path = std::filesystem::path(output.toStdU16String());

  exporting_               = true;
  ExportPackThread *thread = ensure_pack_thread();
  set_pack_busy(true);
  thread->start(std::move(request));
}

}  // namespace ui
