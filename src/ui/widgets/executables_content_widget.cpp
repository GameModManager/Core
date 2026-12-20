#include "ui/widgets/executables_entry.h"

#include "engine/deploy/launch/elevation.h"
#include "engine/log/logger.h"
#include "platform/platform.h"
#include "ui/theme/icon_manager.h"

#include "ui/settings/settings.h"
#include "ui/widgets/smooth_scroll.h"
#include <QAbstractItemModel>
#include <QComboBox>
#include <QStandardItemModel>
#include <QCoreApplication>
#include <QDialogButtonBox>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QMessageBox>
#include <QPixmap>
#include <QPlainTextEdit>
#include <QProcess>
#include <QPushButton>
#include <QRegularExpression>
#include <QRegularExpressionValidator>
#include <QSplitter>
#include <QStandardPaths>
#include <QStyle>
#include <QTemporaryDir>
#include <QToolButton>
#include <QVBoxLayout>

#include <filesystem>

#include <functional>

namespace ui {
namespace Executables {

  // Parses the Environment field into "KEY=VALUE" entries. One per line; blank
  // lines and lines without a '=' (which the launcher would reject anyway) are
  // dropped.
  static QStringList parse_environment_text(const QString &text) {
    QStringList out;
    const auto lines = text.split(QLatin1Char('\n'));
    for (const auto &line : lines) {
      const auto trimmed = line.trimmed();
      if (!trimmed.isEmpty() && trimmed.contains(QLatin1Char('=')))
        out.append(trimmed);
    }
    return out;
  }

  // Name filter for the "Select Executable" pickers. On macOS, .app bundles
  // are directories, so *.app is only offered there (see select_executable_path).
  static QString executable_filter() {
    const auto os = engine::platform_id();
    if (os == "windows")
      return ContentWidget::tr("Executables (*.exe);;All Files (*)");
    if (os == "macos")
      return ContentWidget::tr(
          "Executables (*.app *.exe *.AppImage *.bin *.elf *.sh);;All Files (*)");
    return ContentWidget::tr(
        "Executables (*.exe *.AppImage *.bin *.elf *.sh);;All Files (*)");
  }

  // Shared picker for the two "Select Executable" flows. On macOS, native open
  // panels refuse to return .app bundles (they are directories), so fall back
  // to the Qt widget dialog where a directory matching the name filter is
  // selectable like a file.
  static QString select_executable_path(QWidget *parent, const QString &caption,
                                        const QString &dir, const QString &filter) {
    if (engine::platform_id() == "macos") {
      QFileDialog dlg(parent);
      // Options must be set before other properties (Qt docs).
      dlg.setOption(QFileDialog::DontUseNativeDialog);
      dlg.setWindowTitle(caption);
      dlg.setDirectory(dir);
      dlg.setNameFilter(filter);
      dlg.setFileMode(QFileDialog::ExistingFile);
      if (dlg.exec() != QDialog::Accepted || dlg.selectedFiles().isEmpty())
        return {};
      return dlg.selectedFiles().constFirst();
    }
    return QFileDialog::getOpenFileName(parent, caption, dir, filter);
  }

  // ---------------------------------------------------------------------------
  // Entry
  // ---------------------------------------------------------------------------

  QJsonObject Entry::toJson() const {
    QJsonObject obj;
    obj["path"]  = path;
    obj["title"] = title;
    obj["args"]  = arguments;
    obj["cwd"]   = start_in;
    obj["mod"]   = output_mod;
    obj["icon"]  = icon_path;
    obj["env"]   = QJsonArray::fromStringList(environment);
    obj["elev"]  = elevation;
    obj["steam"] = steam_app_id;
    return obj;
  }

  Entry Entry::fromJson(const QJsonObject &obj) {
    Entry e;
    e.path         = obj["path"].toString();
    e.title        = obj["title"].toString();
    e.arguments    = obj["args"].toString();
    e.start_in     = obj["cwd"].toString();
    e.output_mod   = obj["mod"].toString();
    e.icon_path    = obj["icon"].toString();
    e.elevation    = obj["elev"].toString();
    const auto steam = obj["steam"];
    e.steam_app_id = steam.toString();
    if (steam.isDouble() && steam.toInteger(-1) >= 0)
      e.steam_app_id = QString::number(steam.toInteger());
    e.environment.clear();
    const auto env_arr = obj["env"].toArray();
    e.environment.reserve(env_arr.size());
    for (const auto &v : env_arr)
      e.environment.append(v.toString());
    return e;
  }

  Entry Entry::fromLegacyPath(const QString &relPath) {
    Entry e;
    e.path = relPath;
    return e;
  }

  // ---------------------------------------------------------------------------
  // Helpers
  // ---------------------------------------------------------------------------

  QString exec_entry_display_name(const Entry &e) {
    if (!e.title.isEmpty())
      return e.title;
    if (!e.path.isEmpty()) {
      auto last_slash = e.path.lastIndexOf('/');
      return last_slash >= 0 ? e.path.mid(last_slash + 1) : e.path;
    }
    return QStringLiteral("Untitled");
  }

  // Shared MO2 getByBinary matcher: returns the first entry whose game-relative
  // path equals the launched binary's (exact before case-folded fallback)
  // AND satisfies `pick`. Returns nullptr when nothing matches / inputs are
  // empty. `pick` keeps each consumer's skip-empty semantics (an entry without
  // an output mod, or without env vars, does not shadow a later configured one).
  static const Entry *
  find_entry_for_path(const QVector<Entry> &entries,
                      const std::filesystem::path &game_dir, const QString &full_path,
                      const std::function<bool(const Entry &)> &pick) {
    if (game_dir.empty() || full_path.isEmpty())
      return nullptr;

    // Canonicalize both sides (same rationale as browse_binary): the game dir
    // commonly goes through the ~/.steam symlink, so a raw comparison against
    // the symlinked spelling would dead-end.
    std::error_code ec;
    auto canon_base = std::filesystem::weakly_canonical(game_dir, ec);
    const auto base = ec || canon_base.empty() ? game_dir : canon_base;
    auto canon_full = std::filesystem::weakly_canonical(full_path.toStdString(), ec);
    if (ec || canon_full.empty())
      canon_full = full_path.toStdString();

    auto rel = std::filesystem::relative(canon_full, base, ec);
    if (ec || rel.empty())
      return nullptr;
    // Paths escaping the game dir (e.g. /usr/bin/dolphin) produce a leading
    // ".."; an entry-path match is then impossible.
    if (rel.begin() != rel.end() && rel.begin()->string() == "..")
      return nullptr;
    const QString rel_q = QString::fromStdString(rel.generic_string());
    if (rel_q.isEmpty())
      return nullptr;
    // A case-distinct sibling must never supply missing settings.
    bool exact = false;
    for (const auto &e : entries) {
      if (e.path == rel_q) {
        exact = true;
        if (pick(e))
          return &e;
      }
    }
    if (exact)
      return nullptr;
    const QString rel_lower = rel_q.toLower();

    for (const auto &e : entries) {
      if (!e.path.isEmpty() && e.path.toLower() == rel_lower && pick(e))
        return &e;
    }
    return nullptr;
  }

  QString output_mod_for_path(const QVector<Entry> &entries,
                              const std::filesystem::path &game_dir,
                              const QString &full_path) {
    const Entry *e =
        find_entry_for_path(entries, game_dir, full_path, [](const Entry &en) {
          return !en.output_mod.isEmpty();
        });
    return e ? e->output_mod : QString();
  }

  QStringList environment_for_path(const QVector<Entry> &entries,
                                   const std::filesystem::path &game_dir,
                                   const QString &full_path) {
    const Entry *e =
        find_entry_for_path(entries, game_dir, full_path, [](const Entry &en) {
          return !en.environment.isEmpty();
        });
    return e ? e->environment : QStringList();
  }

  const Entry *entry_for_path(const QVector<Entry> &entries,
                              const std::filesystem::path &game_dir,
                              const QString &full_path) {
    return find_entry_for_path(entries, game_dir, full_path, [](const Entry &) {
      return true;
    });
  }

  uint32_t steam_app_id_for_path(const QVector<Entry> &entries,
                                 const std::filesystem::path &game_dir,
                                 const QString &full_path, uint32_t fallback) {
    const Entry *e =
        find_entry_for_path(entries, game_dir, full_path, [](const Entry &en) {
          return !en.steam_app_id.trimmed().isEmpty();
        });
    if (!e)
      return fallback;
    bool ok           = false;
    const uint32_t id = e->steam_app_id.trimmed().toUInt(&ok);
    if (!ok)
      engine::Logger::instance().warn("Ignoring non-numeric Steam App ID override: " +
                                      e->steam_app_id.toStdString());
    return ok ? id : fallback;
  }

  // ---------------------------------------------------------------------------
  // ContentWidget
  // ---------------------------------------------------------------------------

  ContentWidget::ContentWidget(const std::filesystem::path &game_dir,
                               const QVector<QPair<QString, QString>> &mod_list,
                               const QVector<Entry> &initial_entries,
                               const std::filesystem::path &icon_cache_dir,
                               QWidget *parent)
      : QWidget(parent), game_dir_(game_dir), icon_cache_dir_(icon_cache_dir),
        entries_(initial_entries) {
    setMinimumSize(680, 460);

    auto *main = new QVBoxLayout(this);

    auto *splitter = new QSplitter(Qt::Horizontal, this);

    // -- Left panel: entry list + Add/Remove/Up/Down toolbar --
    auto *left_panel  = new QWidget(this);
    auto *left_layout = new QVBoxLayout(left_panel);
    left_layout->setContentsMargins(0, 0, 0, 0);
    left_layout->setSpacing(3);

    auto *toolbar = new QHBoxLayout;
    toolbar->setSpacing(0);
    toolbar->addWidget(new QLabel(tr("Executables"), left_panel));
    toolbar->addStretch();

    auto make_btn = [this](const QString &tooltip, const QString &theme_icon,
                           QStyle::StandardPixmap fallback) {
      auto *btn = new QToolButton(this);
      btn->setToolTip(tooltip);
      btn->setIcon(engine::IconManager::instance().resolve_icon(theme_icon, fallback));
      btn->setAutoRaise(true);
      btn->setIconSize(QSize(20, 20));
      btn->setToolButtonStyle(Qt::ToolButtonIconOnly);
      return btn;
    };

    add_btn_    = make_btn(tr("Add an executable"), QStringLiteral("list-add"),
                           QStyle::SP_FileDialogNewFolder);
    remove_btn_ = make_btn(tr("Remove the selected executable"),
                           QStringLiteral("list-remove"), QStyle::SP_TrashIcon);
    up_btn_     = make_btn(tr("Move the executable up in the list"),
                           QStringLiteral("go-up"), QStyle::SP_ArrowUp);
    down_btn_   = make_btn(tr("Move the executable down in the list"),
                           QStringLiteral("go-down"), QStyle::SP_ArrowDown);

    auto *add_menu = new QMenu(add_btn_);
    add_menu->addAction(tr("Add from file..."), this, &ContentWidget::on_add_from_file);
    add_menu->addAction(tr("Add empty"), this, &ContentWidget::on_add_empty);
    add_menu->addAction(tr("Clone selected"), this, &ContentWidget::on_clone_selected);
    add_btn_->setMenu(add_menu);
    add_btn_->setPopupMode(QToolButton::InstantPopup);

    toolbar->addWidget(add_btn_);
    toolbar->addWidget(remove_btn_);
    toolbar->addWidget(up_btn_);
    toolbar->addWidget(down_btn_);
    left_layout->addLayout(toolbar);

    entry_list_ = new QListWidget(left_panel);
    entry_list_->setMinimumWidth(180);
    entry_list_->setToolTip(tr("List of configured executables"));
    entry_list_->setDragDropMode(QAbstractItemView::InternalMove);
    entry_list_->setDefaultDropAction(Qt::MoveAction);
    left_layout->addWidget(entry_list_);

    splitter->addWidget(left_panel);

    // -- Right panel: form fields --
    auto *right_panel = new QWidget(this);
    auto *form        = new QFormLayout(right_panel);
    form->setContentsMargins(8, 0, 0, 0);

    title_edit_ = new QLineEdit(right_panel);
    title_edit_->setPlaceholderText(tr("Leave empty to use the executable filename"));
    form->addRow(tr("Title:"), title_edit_);

    auto *binary_row = new QHBoxLayout;
    binary_edit_     = new QLineEdit(right_panel);
    binary_edit_->setPlaceholderText(tr("Relative path from game directory"));
    auto *browse_bin = new QPushButton(tr("Browse..."), right_panel);
    binary_row->addWidget(binary_edit_);
    binary_row->addWidget(browse_bin);
    form->addRow(tr("Binary:"), binary_row);

    args_edit_ = new QLineEdit(right_panel);
    args_edit_->setPlaceholderText(tr("Optional command-line arguments"));
    form->addRow(tr("Arguments:"), args_edit_);

    auto *cwd_row  = new QHBoxLayout;
    start_in_edit_ = new QLineEdit(right_panel);
    start_in_edit_->setPlaceholderText(tr("Leave empty to use the game directory"));
    auto *browse_cwd = new QPushButton(tr("Browse..."), right_panel);
    cwd_row->addWidget(start_in_edit_);
    cwd_row->addWidget(browse_cwd);
    form->addRow(tr("Start in:"), cwd_row);

    output_mod_combo_ = new QComboBox(right_panel);
    output_mod_combo_->setEditable(true);
    output_mod_combo_->setInsertPolicy(QComboBox::NoInsert);
    output_mod_combo_->setToolTip(
        tr("Type a mod name or pick one from the list. A name that is not in the\n"
           "list yet is auto-created as a new mod when the executable runs.\n"
           "Empty (--- None ---) routes output to Overwrite."));
    output_mod_combo_->addItem(tr("--- None ---"), QVariant(""));
    for (const auto &[id, name] : mod_list) {
      output_mod_combo_->addItem(name, QVariant(id));
    }
    form->addRow(tr("Output to mod:"), output_mod_combo_);

    steam_app_id_edit_ = new QLineEdit(right_panel);
    steam_app_id_edit_->setPlaceholderText(
        tr("Leave empty to use the game's own Steam App ID"));
    steam_app_id_edit_->setValidator(new QRegularExpressionValidator(
        QRegularExpression(QStringLiteral("[0-9]*")), steam_app_id_edit_));
    steam_app_id_edit_->setToolTip(
        tr("Launch this binary under a different Steam App ID, which picks a\n"
           "different compatibility prefix. Use it for a build that is not\n"
           "the one this game is registered under."));
    form->addRow(tr("Steam App ID:"), steam_app_id_edit_);

    // Elevation. Same combo idiom as Output to mod: fixed item data, findData()
    // to restore, itemData() to read back.
    //
    // The option set is a property of the machine, not of the selected entry:
    // the privilege helper is chosen per platform and fakeroot is installed per
    // machine, and neither changes when another executable is picked. That is
    // why the items are added once, here. Anything that made the set depend on
    // the selected entry would have to rebuild them in select_entry() too - the
    // findData() there only restores the selection, so every other entry would
    // silently inherit whatever the first one decided.
    elevation_combo_ = new QComboBox(right_panel);
    elevation_combo_->addItem(tr("--- None ---"), QVariant(""));
    // "root" is the persisted value; what it does is the platform's own prompt,
    // so the label names the effect and never the mechanism behind it.
    elevation_combo_->addItem(tr("Run with elevated privileges"), QVariant("root"));

    QString missing_note;
    if (engine::supports_fakeroot()) {
      // fakeroot fakes a Unix uid by interposing libc, which is only meaningful
      // where libc loads the process, so it is not offered elsewhere.
      elevation_combo_->addItem(tr("fakeroot (no password)"), QVariant("fakeroot"));

      // A greyed-out option with no explanation is a support ticket waiting to
      // happen, so the reason is part of the control's tooltip.
      const bool fakeroot_ok = engine::fakeroot_available();
      if (!fakeroot_ok) {
        if (auto *model = qobject_cast<QStandardItemModel *>(elevation_combo_->model())) {
          if (auto *item = model->item(elevation_combo_->findData(QVariant("fakeroot"))))
            item->setEnabled(false);
        }
      }
      missing_note =
          fakeroot_ok ? QString()
                      : QString::fromUtf8(engine::fakeroot_unavailable_tooltip());
    }

    elevation_combo_->setToolTip(
        tr("Elevated launch: your desktop environment asks you to authorise the "
           "launch itself, so the password is never seen by GameModManager.\n\n"
           "Discouraged - the game already runs inside an unprivileged user "
           "namespace and normally cannot damage the rest of the system, and Linux "
           "and macOS rarely need root at all. Files written while running as root "
           "in direct-deploy mode will be root-owned. For a tool that only has to look "
           "like root (installer, package manager, archiver), prefer fakeroot: it "
           "needs no password and raises no prompt.\n\n%1")
            .arg(missing_note));
    form->addRow(tr("Run as:"), elevation_combo_);

    // Icon row: checkbox + preview + button
    auto *icon_row = new QHBoxLayout;
    use_app_icon_check_ =
        new QCheckBox(tr("Use Application's Icon for shortcuts"), right_panel);
    use_app_icon_check_->setChecked(true);
    icon_preview_ = new QLabel(right_panel);
    icon_preview_->setFixedSize(24, 24);
    icon_preview_->hide();
    change_icon_btn_ = new QPushButton(tr("Change icon"), right_panel);
    change_icon_btn_->setEnabled(false);
    icon_row->addWidget(use_app_icon_check_);
    icon_row->addWidget(icon_preview_);
    icon_row->addWidget(change_icon_btn_);
    icon_row->addStretch();
    form->addRow("", icon_row);

    // Environment: the only row that expands vertically. It is added last so it
    // absorbs the dialog's surplus vertical space below the other fields; when
    // no row can expand, QFormLayout spreads the surplus evenly across every
    // row gap, which makes the fields drift apart on resize.
    env_edit_ = new QPlainTextEdit(right_panel);
    env_edit_->setPlaceholderText(tr("NAME=VALUE per line, e.g.\nWINEDEBUG=+file"));
    env_edit_->setMinimumHeight(70);
    env_edit_->setToolTip(
        tr("Environment variables set for the launched process, one NAME=VALUE\n"
           "per line. Leave empty to inherit the parent environment. Useful for\n"
           "debugging (e.g. WINEDEBUG=+file to trace wine file access)."));
    form->addRow(tr("Environment:"), env_edit_);

    right_panel->setMinimumWidth(300);
    splitter->addWidget(right_panel);

    splitter->setStretchFactor(0, 2);
    splitter->setStretchFactor(1, 3);
    main->addWidget(splitter);

    // Bottom buttons: Save/Cancel. The widget never applies anything itself -
    // the host decides what saving means (QDialog::accept() in popup mode,
    // applying to ExecControlsBar + closing the tab in Full UI tab mode).
    buttons_ =
        new QDialogButtonBox(QDialogButtonBox::Save | QDialogButtonBox::Cancel, this);
    connect(buttons_, &QDialogButtonBox::accepted, this, [this]() {
      if (validate())
        emit save_requested();
    });
    connect(buttons_, &QDialogButtonBox::rejected, this,
            &ContentWidget::cancel_requested);
    main->addWidget(buttons_);

    // -- Connections --
    connect(entry_list_, &QListWidget::currentRowChanged, this,
            &ContentWidget::on_list_selection_changed);

    connect(remove_btn_, &QToolButton::clicked, this, &ContentWidget::on_remove_entry);
    connect(up_btn_, &QToolButton::clicked, this, &ContentWidget::on_up_clicked);
    connect(down_btn_, &QToolButton::clicked, this, &ContentWidget::on_down_clicked);

    // Drag-drop reorder: the view already moved the selection before our slot
    // runs, so guard selection changes until we have rebuilt entries_.
    connect(entry_list_->model(), &QAbstractItemModel::rowsAboutToBeMoved, this,
            &ContentWidget::on_rows_about_to_move);
    connect(entry_list_->model(), &QAbstractItemModel::rowsMoved, this,
            &ContentWidget::on_rows_moved);

    connect(title_edit_, &QLineEdit::textChanged, this,
            &ContentWidget::on_field_changed);
    connect(binary_edit_, &QLineEdit::textChanged, this,
            &ContentWidget::on_field_changed);
    connect(args_edit_, &QLineEdit::textChanged, this,
            &ContentWidget::on_field_changed);
    connect(start_in_edit_, &QLineEdit::textChanged, this,
            &ContentWidget::on_field_changed);
    connect(steam_app_id_edit_, &QLineEdit::textChanged, this,
            &ContentWidget::on_field_changed);
    connect(output_mod_combo_, &QComboBox::currentIndexChanged, this,
            &ContentWidget::on_field_changed);
    connect(output_mod_combo_, &QComboBox::editTextChanged, this,
            &ContentWidget::on_field_changed);
    connect(elevation_combo_, &QComboBox::currentIndexChanged, this,
            &ContentWidget::on_field_changed);
    connect(env_edit_, &QPlainTextEdit::textChanged, this,
            &ContentWidget::on_field_changed);

    connect(browse_bin, &QPushButton::clicked, this, &ContentWidget::browse_binary);
    connect(browse_cwd, &QPushButton::clicked, this, &ContentWidget::browse_start_in);
    connect(change_icon_btn_, &QPushButton::clicked, this,
            &ContentWidget::on_change_icon);
    connect(use_app_icon_check_, &QCheckBox::toggled, this,
            &ContentWidget::on_use_app_icon_toggled);

    // Populate list
    rebuild_list();
    if (!entries_.isEmpty())
      select_entry(0);
    update_move_buttons();

    // TODO: gate behind a Settings "Smooth scrolling" checkbox.
    if (Settings::instance().smooth_scrolling())
      ui::enable_smooth_scrolling(this);
  }

  QVector<Entry> ContentWidget::entries() const {
    return entries_;
  }

  QVector<ElevationOption> ContentWidget::elevation_options() const {
    // QComboBox has no item-enabled API, so the enabled flag lives in the
    // default QStandardItemModel - the same place the constructor greys an
    // option out.
    const auto *model =
        qobject_cast<const QStandardItemModel *>(elevation_combo_->model());

    QVector<ElevationOption> options;
    options.reserve(elevation_combo_->count());
    for (int i = 0; i < elevation_combo_->count(); ++i) {
      ElevationOption option;
      option.label   = elevation_combo_->itemText(i);
      option.value   = elevation_combo_->itemData(i).toString();
      option.enabled = !model || model->item(i)->isEnabled();
      options.push_back(option);
    }
    return options;
  }

  void ContentWidget::rebuild_list() {
    QSignalBlocker blocker(entry_list_);
    entry_list_->clear();
    for (int i = 0; i < entries_.size(); ++i) {
      auto *item = new QListWidgetItem(exec_entry_display_name(entries_[i]));
      item->setData(Qt::UserRole, i);
      entry_list_->addItem(item);
    }
  }

  void ContentWidget::restamp_list_indices() {
    for (int r = 0; r < entry_list_->count(); ++r)
      entry_list_->item(r)->setData(Qt::UserRole, r);
  }

  void ContentWidget::select_entry(int index) {
    if (index < 0 || index >= entries_.size()) {
      current_index_ = InvalidIndex;
      update_move_buttons();
      return;
    }

    save_current_entry();

    current_index_ = index;
    const auto &e  = entries_[index];

    updating_fields_ = true;
    title_edit_->setText(e.title);
    binary_edit_->setText(e.path);
    args_edit_->setText(e.arguments);
    start_in_edit_->setText(e.start_in);
    env_edit_->setPlainText(e.environment.join(QLatin1Char('\n')));
    steam_app_id_edit_->setText(e.steam_app_id);
    int combo_idx = output_mod_combo_->findData(e.output_mod);
    if (combo_idx >= 0)
      output_mod_combo_->setCurrentIndex(combo_idx);
    else if (!e.output_mod.isEmpty())
      output_mod_combo_->setEditText(e.output_mod);
    else
      output_mod_combo_->setCurrentIndex(0);

    // Restores the elevation, and only restores it - the combo's items were added
    // once in the constructor. So a change to which options are available has to
    // rebuild them here, otherwise every entry shows whatever the first one
    // decided. An unrecognised value (written by a newer build, or fakeroot on a
    // platform that no longer offers it) falls back to "--- None ---" rather than
    // leaving the combo unset.
    const int elev_idx = elevation_combo_->findData(QVariant(e.elevation));
    elevation_combo_->setCurrentIndex(elev_idx >= 0 ? elev_idx : 0);

    bool has_custom = !e.icon_path.isEmpty();
    use_app_icon_check_->setChecked(!has_custom);
    change_icon_btn_->setEnabled(has_custom);
    if (has_custom) {
      QPixmap pix(e.icon_path);
      if (!pix.isNull()) {
        icon_preview_->setPixmap(
            pix.scaled(24, 24, Qt::KeepAspectRatio, Qt::SmoothTransformation));
        icon_preview_->show();
      } else {
        icon_preview_->hide();
      }
    } else {
      icon_preview_->hide();
    }
    updating_fields_ = false;

    {
      QSignalBlocker blocker(entry_list_);
      entry_list_->setCurrentRow(index);
    }

    update_move_buttons();
  }

  void ContentWidget::save_current_entry() {
    if (current_index_ < 0 || current_index_ >= entries_.size())
      return;

    auto &e       = entries_[current_index_];
    e.title       = title_edit_->text().trimmed();
    e.path        = binary_edit_->text().trimmed();
    e.arguments   = args_edit_->text().trimmed();
    e.start_in    = start_in_edit_->text().trimmed();
    e.output_mod  = current_output_mod_text();
    e.environment = parse_environment_text(env_edit_->toPlainText());
    if (use_app_icon_check_->isChecked())
      e.icon_path.clear();
    // icon_path unchanged when unchecked (already set via on_change_icon)
  }

  QString ContentWidget::current_output_mod_text() const {
    const QString text = output_mod_combo_->currentText().trimmed();
    // Selecting a listed mod returns its stored id; the "--- None ---" sentinel
    // returns its empty data. Anything else is free-typed and routed as-is.
    int idx = output_mod_combo_->findText(text);
    if (idx >= 0)
      return output_mod_combo_->itemData(idx).toString();
    return text;
  }

  void ContentWidget::on_add_from_file() {
    save_current_entry();

    auto start_dir = game_dir_.empty() ? QDir::homePath()
                                       : QString::fromStdString(game_dir_.string());

    auto path = select_executable_path(this, tr("Select Executable"), start_dir,
                                       executable_filter());
    if (path.isEmpty())
      return;

    Entry e;
    // MO2 uses the binary's base name as the initial title.
    e.title = QFileInfo(path).completeBaseName();
    if (!game_dir_.empty()) {
      // Canonicalize both sides: game_dir commonly goes through the ~/.steam
      // symlink, so a raw relativeFilePath() produces a .. count that only
      // matches the realpath spelling and dead-ends at the symlinked one.
      std::error_code ec;
      auto canon_base = std::filesystem::weakly_canonical(game_dir_, ec);
      const auto base = ec || canon_base.empty() ? game_dir_ : canon_base;
      auto canon_path = QFileInfo(path).canonicalFilePath();
      if (canon_path.isEmpty())
        canon_path = path;
      auto game_qdir = QDir(QString::fromStdString(base.string()));
      e.path         = game_qdir.relativeFilePath(canon_path);
    } else {
      e.path = path;
    }
    add_new_entry(e);
  }

  void ContentWidget::on_add_empty() {
    Entry e;
    e.title = tr("New Executable");
    add_new_entry(e);
  }

  void ContentWidget::on_clone_selected() {
    if (current_index_ < 0 || current_index_ >= entries_.size())
      return;
    save_current_entry();
    add_new_entry(entries_[current_index_]);
  }

  void ContentWidget::add_new_entry(const Entry &src) {
    Entry e = src;
    e.title = make_non_conflicting_title(exec_entry_display_name(e));

    entries_.append(e);
    auto *item = new QListWidgetItem(exec_entry_display_name(e), entry_list_);
    item->setData(Qt::UserRole, entries_.size() - 1);
    entry_list_->addItem(item);
    select_entry(entry_list_->count() - 1);
    update_move_buttons();
  }

  QString ContentWidget::make_non_conflicting_title(const QString &base) const {
    auto taken = [this](const QString &candidate) {
      for (const auto &e : entries_) {
        if (exec_entry_display_name(e) == candidate)
          return true;
      }
      return false;
    };

    if (!taken(base))
      return base;
    // MO2 pattern: "Name (1)", "Name (2)", ... bounded like ExecutablesList.
    for (int i = 1; i < 100; ++i) {
      auto candidate = QString("%1 (%2)").arg(base).arg(i);
      if (!taken(candidate))
        return candidate;
    }
    return base;
  }

  void ContentWidget::on_remove_entry() {
    if (current_index_ < 0 || current_index_ >= entries_.size())
      return;

    save_current_entry();
    entries_.removeAt(current_index_);
    {
      QSignalBlocker blocker(entry_list_);
      delete entry_list_->takeItem(current_index_);
      restamp_list_indices();
    }

    if (entries_.isEmpty()) {
      current_index_   = InvalidIndex;
      updating_fields_ = true;
      title_edit_->clear();
      binary_edit_->clear();
      args_edit_->clear();
      start_in_edit_->clear();
      output_mod_combo_->setCurrentIndex(0);
      steam_app_id_edit_->clear();
      env_edit_->clear();
      use_app_icon_check_->setChecked(true);
      change_icon_btn_->setEnabled(false);
      icon_preview_->hide();
      updating_fields_ = false;
    } else {
      int next = std::min<int>(current_index_, entries_.size() - 1);
      // Detach before selecting the replacement row: the implicit save inside
      // select_entry must not write the removed entry's form data into the
      // entry that slid into its slot.
      current_index_ = InvalidIndex;
      select_entry(next);
    }
    update_move_buttons();
  }

  void ContentWidget::on_up_clicked() {
    if (current_index_ <= 0)
      return;
    move_entry(current_index_, current_index_ - 1);
  }

  void ContentWidget::on_down_clicked() {
    if (current_index_ < 0 || current_index_ >= entries_.size() - 1)
      return;
    move_entry(current_index_, current_index_ + 1);
  }

  void ContentWidget::move_entry(int from, int to) {
    if (from < 0 || from >= entries_.size() || to < 0 || to >= entries_.size())
      return;

    save_current_entry();
    entries_.move(from, to);

    {
      QSignalBlocker blocker(entry_list_);
      auto *item = entry_list_->takeItem(from);
      entry_list_->insertItem(to, item);
      restamp_list_indices();
    }

    // Point current_index_ at the moved entry first so the implicit save inside
    // select_entry writes back to the right slot (entries_ has been reordered).
    current_index_ = to;
    select_entry(to);
    update_move_buttons();
  }

  void ContentWidget::on_rows_about_to_move(const QModelIndex &, int, int,
                                            const QModelIndex &, int) {
    // The view updates the selection during the move, before our rowsMoved
    // handler runs. Ignore those intermediate selection changes.
    reordering_ = true;
  }

  void ContentWidget::on_rows_moved(const QModelIndex &, int, int, const QModelIndex &,
                                    int) {
    // Rebuild entries_ in the new list order. Each item still carries its
    // pre-move source index in UserRole.
    QVector<Entry> reordered;
    reordered.reserve(entries_.size());
    bool consistent = (entry_list_->count() == entries_.size());
    for (int r = 0; consistent && r < entry_list_->count(); ++r) {
      int src = entry_list_->item(r)->data(Qt::UserRole).toInt();
      if (src < 0 || src >= entries_.size()) {
        consistent = false;
        break;
      }
      reordered.append(entries_[src]);
    }
    if (!consistent) {
      rebuild_list();
      reordering_ = false;
      update_move_buttons();
      return;
    }
    entries_ = reordered;

    // The dragged (selected) item now sits at the view's current row. Point
    // current_index_ there first so the implicit save in select_entry writes
    // back to the right entry.
    int row = entry_list_->currentRow();
    if (row < 0 || row >= entries_.size())
      row = entries_.isEmpty() ? InvalidIndex : 0;

    {
      QSignalBlocker blocker(entry_list_);
      restamp_list_indices();
    }

    current_index_ = row;
    if (row != InvalidIndex)
      select_entry(row);
    reordering_ = false;
    update_move_buttons();
  }

  void ContentWidget::update_move_buttons() {
    up_btn_->setEnabled(current_index_ > 0);
    down_btn_->setEnabled(current_index_ >= 0 && current_index_ < entries_.size() - 1);
  }

  void ContentWidget::on_change_icon() {
    if (current_index_ < 0 || current_index_ >= entries_.size())
      return;

    QString filter = tr("Icon files (*.ico *.png *.jpg *.jpeg *.svg);;"
                        "Executables (*.exe);;"
                        "All Files (*)");

    auto start_dir = game_dir_.empty() ? QDir::homePath()
                                       : QString::fromStdString(game_dir_.string());

    auto chosen =
        QFileDialog::getOpenFileName(this, tr("Select Icon"), start_dir, filter);
    if (chosen.isEmpty())
      return;

    QString resolved = chosen;

    // For .exe files, try to extract the icon via wrestool
    if (QFileInfo(chosen).suffix().compare("exe", Qt::CaseInsensitive) == 0) {
      // Find wrestool
      auto app_dir = QCoreApplication::applicationDirPath();
      auto bundled = app_dir + "/../tools/linux/wrestool";
      QString wrestool;
      if (QFileInfo::exists(bundled))
        wrestool = bundled;
      else
        wrestool = QStandardPaths::findExecutable("wrestool");

      if (!wrestool.isEmpty()) {
        QTemporaryDir tmpDir;
        if (tmpDir.isValid()) {
          auto outIco = tmpDir.filePath("icon.ico");
          QProcess proc;
          proc.start(wrestool, {"-x", "-t", "14", chosen, "-o", outIco});
          if (proc.waitForFinished(3000) && proc.exitCode() == 0) {
            // Cache the extracted icon (keyed by full filename so the
            // shared extractExeIcon cache lookup finds it)
            if (!icon_cache_dir_.empty()) {
              auto cache_name = QFileInfo(chosen).fileName() + ".ico";
              auto cache_path = icon_cache_dir_ / cache_name.toStdString();
              std::error_code ec;
              std::filesystem::create_directories(icon_cache_dir_, ec);
              if (!ec) {
                std::filesystem::copy_file(
                    outIco.toStdString(), cache_path,
                    std::filesystem::copy_options::overwrite_existing, ec);
                if (!ec)
                  resolved = QString::fromStdString(cache_path.string());
              }
            }
            if (resolved == chosen)
              resolved = outIco;
          }
        }
      }
    }

    auto &e     = entries_[current_index_];
    e.icon_path = resolved;
    use_app_icon_check_->setChecked(false);
    change_icon_btn_->setEnabled(true);

    QPixmap pix(resolved);
    if (!pix.isNull()) {
      icon_preview_->setPixmap(
          pix.scaled(24, 24, Qt::KeepAspectRatio, Qt::SmoothTransformation));
      icon_preview_->show();
    }
  }

  void ContentWidget::on_use_app_icon_toggled(bool checked) {
    if (updating_fields_)
      return;

    change_icon_btn_->setEnabled(!checked);
    if (checked) {
      icon_preview_->hide();
      if (current_index_ >= 0 && current_index_ < entries_.size()) {
        entries_[current_index_].icon_path.clear();
      }
    }
  }

  void ContentWidget::on_list_selection_changed() {
    if (reordering_)
      return;

    int row = entry_list_->currentRow();
    if (row == current_index_ || row < 0)
      return;
    select_entry(row);
  }

  void ContentWidget::on_field_changed() {
    if (updating_fields_)
      return;

    if (current_index_ >= 0 && current_index_ < entries_.size()) {
      auto &e        = entries_[current_index_];
      e.title        = title_edit_->text().trimmed();
      e.path         = binary_edit_->text().trimmed();
      e.arguments    = args_edit_->text().trimmed();
      e.start_in     = start_in_edit_->text().trimmed();
      e.output_mod   = current_output_mod_text();
      e.steam_app_id = steam_app_id_edit_->text().trimmed();
      e.environment  = parse_environment_text(env_edit_->toPlainText());
      e.elevation    = elevation_combo_->currentData().toString();
      if (use_app_icon_check_->isChecked())
        e.icon_path.clear();

      auto *item = entry_list_->item(current_index_);
      if (item) {
        QSignalBlocker blocker(entry_list_);
        item->setText(exec_entry_display_name(e));
      }
    }
  }

  void ContentWidget::browse_binary() {
    save_current_entry();

    auto start_dir = game_dir_.empty() ? QDir::homePath()
                                       : QString::fromStdString(game_dir_.string());

    auto path = select_executable_path(this, tr("Select Executable"), start_dir,
                                       executable_filter());
    if (path.isEmpty())
      return;

    QString rel;
    if (!game_dir_.empty()) {
      // Canonicalize both sides (same rationale as on_add_from_file): the
      // game dir commonly goes through the ~/.steam symlink.
      std::error_code ec;
      auto canon_base = std::filesystem::weakly_canonical(game_dir_, ec);
      const auto base = ec || canon_base.empty() ? game_dir_ : canon_base;
      auto canon_path = QFileInfo(path).canonicalFilePath();
      if (canon_path.isEmpty())
        canon_path = path;
      auto game_qdir = QDir(QString::fromStdString(base.string()));
      rel            = game_qdir.relativeFilePath(canon_path);
    } else {
      rel = path;
    }
    binary_edit_->setText(rel);

    if (title_edit_->text().trimmed().isEmpty())
      title_edit_->setText(QFileInfo(path).fileName());
  }

  void ContentWidget::browse_start_in() {
    auto start_dir =
        start_in_edit_->text().isEmpty()
            ? (game_dir_.empty() ? QDir::homePath()
                                 : QString::fromStdString(game_dir_.string()))
            : start_in_edit_->text();

    auto dir = QFileDialog::getExistingDirectory(this, tr("Select Working Directory"),
                                                 start_dir);
    if (!dir.isEmpty()) {
      start_in_edit_->setText(dir);
    }
  }

  bool ContentWidget::validate() {
    save_current_entry();

    for (int i = 0; i < entries_.size(); ++i) {
      if (entries_[i].path.trimmed().isEmpty()) {
        QMessageBox::warning(this, tr("Modify Executables"),
                             tr("Entry \"%1\" has no binary path set.\n"
                                "Please set a binary path or remove the entry.")
                                 .arg(exec_entry_display_name(entries_[i])));
        select_entry(i);
        return false;
      }
    }
    return true;
  }

}  // namespace Executables
}  // namespace ui
