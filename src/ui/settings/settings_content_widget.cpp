#include "ui/update/update_controller.h"
#include "ui/settings/settings_content_widget.h"
#include "engine/instance/instance.h"
#include "engine/instance/instance_utils.h"
#include "engine/log/logger.h"
#include "engine/parallel/parallel.h"
#include "engine/plugin_host/plugin_loader.h"
#include "engine/source/interface.h"
#include "engine/source/registry.h"
#include "engine/update/install_method.h"
#include "ui/settings/instance_settings.h"
#include "ui/settings/settings.h"
#include "ui/settings/source_pages.h"
#include "ui/theme/icon_manager.h"
#include "ui/theme/style_manager.h"
#include "ui/widgets/line_edit_clear.h"
#include "ui/widgets/file_dialog_memory.h"
#include "ui/widgets/web_link.h"

#include <QAbstractItemView>
#include <QApplication>
#include <QCheckBox>
#include <QColorDialog>
#include <QComboBox>
#include <QDir>
#include <QFileDialog>
#include <QFormLayout>
#include <QFrame>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QLocale>
#include <QMessageBox>
#include <QPushButton>
#include <QSpinBox>
#include <QSplitter>
#include <QStyle>
#include <QStyleFactory>
#include <QTabWidget>
#include <QTableWidget>
#include <QTextEdit>
#include <QTreeWidget>
#include <QVBoxLayout>

#include <cstdlib>
#include <functional>
#include <memory>
#include <vector>

namespace ui {

SettingsContentWidget::SettingsContentWidget(engine::StyleManager *style_manager,
                                             const QString &native_style_name,
                                             const std::filesystem::path &instance_root,
                                             engine::PluginLoader *plugin_loader,
                                             QWidget *parent)
    : QWidget(parent), style_manager_(style_manager),
      native_style_name_(native_style_name), instance_root_(instance_root),
      plugin_loader_(plugin_loader) {
  auto *layout = new QVBoxLayout(this);
  tabs_        = new QTabWidget(this);
  layout->addWidget(tabs_, 1);  // tab pages fill the whole widget height

  tabs_->addTab(build_general_tab(), tr("General"));
  tabs_->addTab(build_theme_tab(), tr("Theme"));
  tabs_->addTab(build_modlist_tab(), tr("Mod List"));
  tabs_->addTab(build_paths_tab(), tr("Paths"));
  tabs_->addTab(build_sources_tab(), tr("Sources"));
  tabs_->addTab(build_plugins_tab(), tr("Plugins"));
  tabs_->addTab(build_workarounds_tab(), tr("Workarounds"));
  tabs_->addTab(build_experimental_tab(), tr("Experimental"));
  tabs_->addTab(build_diagnostics_tab(), tr("Diagnostics"));
}

// -- General ----------------------------------------------------------------

namespace {
  // The translations repo: where the .qm files the Language combo lists are
  // produced, and where a new language is added. Same project's own address
  // family as the Help menu's documentation and issue links.
  constexpr auto kTranslateUrl = "https://github.com/GameModManager/i18n";
}  // namespace

// The read-only line under the app-update checkbox. It reads the stored
// cadence and the last-checked timestamp, so ticking the checkbox changes what
// the panel says rather than only what it stores - that is what gives the
// setting a reader.
void SettingsContentWidget::refresh_update_cadence() {
  if (!update_cadence_label_)
    return;
  const auto &s        = Settings::instance();
  const QDateTime last = s.last_update_check();
  if (!s.check_for_updates()) {
    update_cadence_label_->setText(tr("Automatic app update check: off."));
    return;
  }
  update_cadence_label_->setText(
      last.isValid()
          ? tr("Automatic app update check: on, at most once every 24 hours. "
               "Last checked: %1.")
                .arg(last.toString(Qt::TextDate))
          : tr("Automatic app update check: on, at most once every 24 hours. "
               "Never checked yet."));
}

QWidget *SettingsContentWidget::build_general_tab() {
  auto &s      = Settings::instance();
  auto *page   = new QWidget(this);
  auto *layout = new QVBoxLayout(page);

  // Language ---------------------------------------------------------------
  auto *lang_group  = new QGroupBox(tr("Language"), page);
  auto *lang_layout = new QVBoxLayout(lang_group);
  auto *lang_combo  = new QComboBox(lang_group);
  QDir i18n_dir(":/i18n");
  for (const auto &info :
       i18n_dir.entryInfoList({"*.qm"}, QDir::Files | QDir::NoDotAndDotDot)) {
    const QString tag = info.completeBaseName();
    const QLocale loc(tag);
    const QString display = loc.language() != QLocale::C
                                ? loc.nativeLanguageName() + " (" + tag + ")"
                                : tag;
    lang_combo->addItem(display, tag);
  }
  int lang_idx = lang_combo->findData(s.language());
  lang_combo->setCurrentIndex(lang_idx >= 0 ? lang_idx : 0);
  auto *lang_hint =
      new QLabel(tr("Restart the application for the language change to take effect."),
                 lang_group);
  lang_hint->setWordWrap(true);
  // "Help translate" (MO2 languageBox LinkLabel): where the .qm files this
  // combo lists come from, and where a new one is added. Opens through the
  // same WebLink the rest of the app uses, so the Custom Browser workaround
  // applies here too.
  auto *translate_link = new QLabel(
      tr("<a href=\"%1\">Help translate</a>").arg(kTranslateUrl), lang_group);
  translate_link->setTextFormat(Qt::RichText);
  translate_link->setOpenExternalLinks(false);
  translate_link->setToolTip(tr("Open the translation repository in a browser."));
  // open() reports false when nothing handled the URL (no desktop handler, or
  // a Custom Browser command that would not start). A link that fails silently
  // is the dead control this whole change exists to avoid, so say so.
  connect(translate_link, &QLabel::linkActivated, this, [this](const QString &url) {
    if (!WebLink::open(url))
      QMessageBox::warning(this, tr("Settings"),
                           tr("Could not open a browser for this link."));
  });
  lang_layout->addWidget(lang_combo);
  lang_layout->addWidget(lang_hint);
  lang_layout->addWidget(translate_link);
  layout->addWidget(lang_group);

  connect(lang_combo, &QComboBox::currentIndexChanged, this,
          [&s, lang_combo](int index) {
            s.set_language(lang_combo->itemData(index).toString());
          });

  // General options ---------------------------------------------------------
  auto *gen_group = new QGroupBox(tr("General"), page);
  auto *gen_grid  = new QGridLayout(gen_group);

  // What this copy of the application is, and therefore which update route
  // could ever apply to it. Detection is read-only, so this is safe to build
  // on every open of the panel. Read-only on purpose: the install method is
  // not a preference, and nothing here can change it.
  {
    namespace upd       = engine::update;
    const auto method   = upd::detect_install_method(upd::probe_install_facts());
    auto *install_label = new QLabel(gen_group);
    install_label->setWordWrap(true);
    install_label->setTextInteractionFlags(Qt::TextSelectableByMouse);
    install_label->setText(
        tr("This install: %1. %2 %3")
            .arg(tr(upd::install_method_name(method)),
                 tr(upd::install_method_route(method)),
                 tr("This build reports the route but does not run it.")));
    gen_grid->addWidget(install_label, 0, 0, 1, 2);
  }

  auto *update_box =
      new QCheckBox(tr("Check for app updates every 24 hours"), gen_group);
  update_box->setChecked(s.check_for_updates());
  update_box->setToolTip(
      tr("Allows a background check for a new application version, at most "
         "once every 24 hours. Off by default: an automatic check is a "
         "network request to a third party on every launch, which discloses "
         "your IP address, this app's version, and the fact that you run it. "
         "No release feed is published yet, so nothing is checked either "
         "way until one is."));
  auto *prerelease_box = new QCheckBox(tr("Use prerelease updates"), gen_group);
  prerelease_box->setChecked(s.use_prereleases());
  // There is no channel concept to choose between: the repository publishes
  // no releases at all, only one non-release tag. Enabled here it would be a
  // control that appears to select something that does not exist.
  prerelease_box->setEnabled(false);
  prerelease_box->setToolTip(
      tr("Unavailable: there are no prerelease builds to choose between. The "
         "repository publishes no GitHub releases and no channel concept, so "
         "this needs at least a second tagged prerelease and a published "
         "release feed before it can select anything."));
  auto *smooth_box = new QCheckBox(tr("Smooth scrolling in lists"), gen_group);
  smooth_box->setChecked(s.smooth_scrolling());
  smooth_box->setToolTip(tr("Animates wheel scrolling in mod/executable lists."));
  auto *dl_notify_box = new QCheckBox(tr("Show download notifications"), gen_group);
  dl_notify_box->setChecked(s.show_download_notifications());
  auto *tray_box =
      new QCheckBox(tr("Close to system tray instead of quitting"), gen_group);
  tray_box->setChecked(s.minimize_to_tray());
  tray_box->setToolTip(
      tr("Keeps GameModManager running in the notification area when the "
         "window is closed, so it stays reachable while a game or an install "
         "is running. Turn it off to make closing the window quit. Has no "
         "effect on a desktop with no system tray, where closing always "
         "quits."));
  auto *full_ui_box = new QCheckBox(tr("Enable full UI tab mode"), gen_group);
  full_ui_box->setChecked(s.full_ui_mode());
  full_ui_box->setToolTip(tr("Opens Settings, Pipeline and other panels as "
                             "tabs inside the main window instead of popup "
                             "dialogs."));
  auto *extract_prio_box =
      new QCheckBox(tr("Lower priority during extraction"), gen_group);
  extract_prio_box->setChecked(s.extraction_low_priority());
  extract_prio_box->setToolTip(
      tr("Uses less CPU while extracting mod archives. May be slightly "
         "slower but keeps your system responsive."));
  auto *multicore_box = new QCheckBox(tr("Enable multi-core processing"), gen_group);
  multicore_box->setChecked(s.performance_multi_core());
  multicore_box->setToolTip(
      tr("Spread CPU-heavy work (mod scanning) across multiple cores for a "
         "snappier launch. Off = single-core sequential fallback for "
         "debugging. Deploy stays parallel either way."));
  auto *previews_box = new QCheckBox(tr("Double-click opens previews"), gen_group);
  previews_box->setChecked(s.double_clicks_open_previews());
  previews_box->setToolTip(
      tr("Preview files built-in on double-click when a preview handler "
         "exists (images, text), else open with the default app. Alt swaps "
         "the behavior. Ctrl reveals the file's folder. Off = double-click "
         "opens, Alt previews."));
  auto *confirm_change_box =
      new QCheckBox(tr("Confirm before switching game instance"), gen_group);
  confirm_change_box->setChecked(s.show_change_game_confirmation());
  confirm_change_box->setToolTip(
      tr("Asks before the app restarts to move to another instance, which it "
         "has to do when the two instances use different theme, style, icon or "
         "plugin settings. Turn it off and the switch always restarts."));
  auto *restart_switch_box =
      new QCheckBox(tr("Restart when switching game instance"), gen_group);
  restart_switch_box->setChecked(s.restart_on_instance_switch());
  restart_switch_box->setToolTip(
      tr("Restarts the app on every instance switch, so each instance opens "
         "with fresh state - the same reset MO2 does. Turn it off to switch "
         "in place without a restart; the warning symbol next to this box "
         "lists what that can leave behind."));
  // The warning is only honest while the risky path is the live one: visible
  // when the setting is OFF, gone when every switch restarts. The problems
  // listed are the ones the live switch actually has (the cross-instance
  // stale-state bug class), not hypothetical ones.
  auto *restart_warning = new QLabel(gen_group);
  restart_warning->setPixmap(
      style()->standardIcon(QStyle::SP_MessageBoxWarning).pixmap(16, 16));
  restart_warning->setToolTip(
      tr("Switching without a restart reuses the running window, and some of "
         "its state carries across instances:\n"
         "- Tabs can show stale data after switching (the stale Data tab bug "
         "this setting fixes)\n"
         "- The mod list can keep the previous instance's rows until the new "
         "scan lands\n"
         "- Pending changes queued for one game can be applied to the other\n"
         "- In-flight downloads are orphaned: the tab is rebuilt but the "
         "transfer keeps running and its completion is lost"));
  restart_warning->setVisible(!s.restart_on_instance_switch());
  // Push the persisted toggle value into the engine so the next scan uses it.
  engine::parallel::set_enabled(s.performance_multi_core());
  update_cadence_label_ = new QLabel(gen_group);
  update_cadence_label_->setWordWrap(true);
  gen_grid->addWidget(update_cadence_label_, 1, 0, 1, 2);
  // A manual check ignores the 24h cadence and any skipped version. The
  // controller hangs off the main window, so look for it rather than thread a
  // pointer through the settings tree.
  auto *check_now_btn = new QPushButton(tr("Check for updates now"), gen_group);
  gen_grid->addWidget(check_now_btn, 1, 2);
  connect(check_now_btn, &QPushButton::clicked, this, [] {
    for (QWidget *top : QApplication::topLevelWidgets())
      if (auto *c = top->findChild<UpdateController *>()) {
        c->check_now();
        return;
      }
  });
  refresh_update_cadence();
  // Eleven toggles in two columns, filled row-major: read left to right, then
  // down. Qt's focus chain follows child order rather than layout order, and
  // the children are constructed in the same order they are added here, so
  // Tab walks them left to right and top to bottom - no setTabOrder needed.
  const QList<QCheckBox *> gen_boxes{
      update_box,   prerelease_box,     smooth_box,        dl_notify_box,
      tray_box,     full_ui_box,        extract_prio_box,  multicore_box,
      previews_box, confirm_change_box, restart_switch_box};
  for (int i = 0; i < gen_boxes.size(); ++i)
    gen_grid->addWidget(gen_boxes.at(i), 2 + i / 2, i % 2);
  // The warning sits beside its checkbox (the 11th box leaves this cell free)
  // and follows it in the focus chain, since it is constructed after it.
  gen_grid->addWidget(restart_warning, 2 + gen_boxes.size() / 2, 1);
  layout->addWidget(gen_group);

  connect(update_box, &QCheckBox::toggled, this, [&s, this](bool on) {
    s.set_check_for_updates(on);
    refresh_update_cadence();
  });
  connect(prerelease_box, &QCheckBox::toggled, this, [&s](bool on) {
    s.set_use_prereleases(on);
  });
  connect(smooth_box, &QCheckBox::toggled, this, [&s](bool on) {
    s.set_smooth_scrolling(on);
  });
  connect(dl_notify_box, &QCheckBox::toggled, this, [&s](bool on) {
    s.set_show_download_notifications(on);
  });
  connect(tray_box, &QCheckBox::toggled, this, [&s](bool on) {
    s.set_minimize_to_tray(on);
  });
  connect(full_ui_box, &QCheckBox::toggled, this, [&s, this](bool on) {
    s.set_full_ui_mode(on);
    emit full_ui_mode_toggled(on);
  });
  connect(extract_prio_box, &QCheckBox::toggled, this, [&s](bool on) {
    s.set_extraction_low_priority(on);
  });
  connect(multicore_box, &QCheckBox::toggled, this, [&s](bool on) {
    s.set_performance_multi_core(on);
    engine::parallel::set_enabled(on);
  });
  connect(previews_box, &QCheckBox::toggled, this, [&s](bool on) {
    s.set_double_clicks_open_previews(on);
  });
  connect(confirm_change_box, &QCheckBox::toggled, this, [&s](bool on) {
    s.set_show_change_game_confirmation(on);
  });
  connect(restart_switch_box, &QCheckBox::toggled, this,
          [&s, restart_warning](bool on) {
            s.set_restart_on_instance_switch(on);
            restart_warning->setVisible(!on);
          });

  // Profile defaults ---------------------------------------------------------
  auto *profile_group  = new QGroupBox(tr("Profile Defaults"), page);
  auto *profile_layout = new QVBoxLayout(profile_group);
  auto *saves_box = new QCheckBox(tr("Store savegames per profile"), profile_group);
  saves_box->setChecked(s.local_saves());
  auto *inis_box = new QCheckBox(tr("Store INI files per profile"), profile_group);
  inis_box->setChecked(s.local_inis());
  auto *archinv_box =
      new QCheckBox(tr("Automatic archive invalidation"), profile_group);
  archinv_box->setChecked(s.archive_invalidation());
  profile_layout->addWidget(saves_box);
  profile_layout->addWidget(inis_box);
  profile_layout->addWidget(archinv_box);
  auto *profile_hint = new QLabel(
      tr("Defaults for newly created profiles. Edit existing profiles in Profile Manager."),
      profile_group);
  profile_hint->setWordWrap(true);
  QPalette hint_pal = profile_hint->palette();
  hint_pal.setColor(QPalette::WindowText,
                    hint_pal.color(QPalette::PlaceholderText));
  profile_hint->setPalette(hint_pal);
  profile_layout->addWidget(profile_hint);
  layout->addWidget(profile_group);

  connect(saves_box, &QCheckBox::toggled, this, [&s](bool on) {
    s.set_local_saves(on);
  });
  connect(inis_box, &QCheckBox::toggled, this, [&s](bool on) {
    s.set_local_inis(on);
  });
  connect(archinv_box, &QCheckBox::toggled, this, [&s](bool on) {
    s.set_archive_invalidation(on);
  });

  // Geometry ------------------------------------------------------------------
  auto *geom_group  = new QGroupBox(tr("Windows"), page);
  auto *geom_layout = new QVBoxLayout(geom_group);
  auto *center_box  = new QCheckBox(tr("Center dialogs on screen"), geom_group);
  center_box->setChecked(s.center_dialogs());
  auto *reset_btn = new QPushButton(tr("Reset dialog sizes and positions"), geom_group);
  auto *reset_choices_btn = new QPushButton(tr("Reset dialog choices"), geom_group);
  reset_choices_btn->setToolTip(
      tr("Clears remembered dialog answers (\"Remember my choice\"). Dialogs "
         "will ask again."));
  geom_layout->addWidget(center_box);
  geom_layout->addWidget(reset_btn);
  geom_layout->addWidget(reset_choices_btn);
  layout->addWidget(geom_group);

  connect(center_box, &QCheckBox::toggled, this, [&s](bool on) {
    s.set_center_dialogs(on);
  });
  connect(reset_btn, &QPushButton::clicked, this, [&s]() {
    s.reset_dialog_geometry();
    QMessageBox::information(
        nullptr, QObject::tr("Settings"),
        QObject::tr("Dialog sizes and positions have been reset."));
  });
  connect(reset_choices_btn, &QPushButton::clicked, this, [&s]() {
    s.reset_dialog_choices();
    QMessageBox::information(nullptr, QObject::tr("Settings"),
                             QObject::tr("Remembered dialog choices have been reset."));
  });

  layout->addStretch(1);
  return page;
}

// -- Theme --------------------------------------------------------------------

QWidget *SettingsContentWidget::build_theme_tab() {
  auto *page   = new QWidget(this);
  auto *layout = new QVBoxLayout(page);

  auto *theme_combo = new QComboBox(page);
  theme_combo->addItem(tr("Default (system)"), "default");
  for (const auto &key : QStyleFactory::keys())
    theme_combo->addItem(key, "qt:" + key);
  if (style_manager_) {
    const auto theme_names = style_manager_->theme_names();
    if (!theme_names.empty()) {
      theme_combo->insertSeparator(theme_combo->count());
      for (const auto &name : theme_names)
        theme_combo->addItem(QString::fromStdString(name),
                             QString::fromStdString(name));
    }
  }

  auto &s = Settings::instance();
  // Per-instance appearance (Workspace-1065): show the effective value and
  // persist changes to instance.toml while an instance is loaded; globals
  // stay the fallback for instances that never customized anything.
  const bool per_instance = !instance_root_.empty();
  const QString current_style =
      per_instance ? effective_style(instance_root_) : s.style();
  const QString current_theme =
      per_instance ? effective_theme(instance_root_) : s.theme();
  int theme_idx = theme_combo->findData("qt:" + current_style);
  if (theme_idx < 0)
    theme_idx = theme_combo->findData(current_theme);
  theme_combo->setCurrentIndex(theme_idx >= 0 ? theme_idx : 0);

  // The old "Style" / "Icon pack" boxes were replaced by a plain two-row form;
  // the hints that used to sit below each combo now hover over the selector.
  theme_combo->setToolTip(
      tr("Editing a theme's .qss or tokens.json on disk live-reloads it. "
         "Qt styles (Fusion, Windows, ...) are the built-in Qt look - no "
         "custom theme files."));

  // -- Icon pack ---------------------------------------------------------
  auto *pack_combo = new QComboBox(page);
  pack_combo->addItem(tr("Default (theme then system)"), "default");
  pack_combo->addItem(tr("System (ignore theme and pack icons)"), "system");
  const auto pack_names = engine::IconManager::instance().pack_names();
  if (!pack_names.empty()) {
    pack_combo->insertSeparator(pack_combo->count());
    for (const auto &name : pack_names)
      pack_combo->addItem(QString::fromStdString(name), QString::fromStdString(name));
  }
  const QString current_pack =
      per_instance ? effective_icon_pack(instance_root_) : s.icon_pack();
  int pack_idx = pack_combo->findData(current_pack);
  pack_combo->setCurrentIndex(pack_idx >= 0 ? pack_idx : 0);
  pack_combo->setToolTip(
      tr("Icons resolve as: theme/pack icons first, then the system icon "
         "theme, then the bundled base pack. \"System\" ignores theme "
         "and pack icons entirely. Menu icons apply immediately; toolbar and "
         "list icons refresh on the next launch."));

  auto *form = new QFormLayout;
  form->setFieldGrowthPolicy(QFormLayout::ExpandingFieldsGrow);
  form->addRow(tr("Style:"), theme_combo);
  form->addRow(tr("Icons:"), pack_combo);
  layout->addLayout(form);

  connect(pack_combo, &QComboBox::currentIndexChanged, this,
          [this, &s, pack_combo](int index) {
            const QString data = pack_combo->itemData(index).toString();
            s.set_icon_pack(data);
            if (!instance_root_.empty())
              set_instance_icon_pack(instance_root_, data);
            engine::IconManager::instance().set_mode(data.toStdString());
            engine::Logger::instance().info("Icon pack: " + data.toStdString());
          });

  connect(theme_combo, &QComboBox::currentIndexChanged, this,
          [this, &s, theme_combo](int index) {
            const QString data  = theme_combo->itemData(index).toString();
            const bool per_inst = !instance_root_.empty();
            if (data.startsWith("qt:")) {
              // Built-in Qt style: no custom QSS, no GMM theme.
              const QString style = data.mid(3);
              s.set_style(style);
              s.clear_theme();
              if (per_inst) {
                set_instance_style(instance_root_, style);
                set_instance_theme(instance_root_, {});
              }
              if (QStyle *st = QStyleFactory::create(style))
                qApp->setStyle(st);
              qApp->setStyleSheet(QString());
              engine::Logger::instance().info("Applied Qt style: " +
                                              style.toStdString());
              return;
            }
            // GMM theme (or Default): restore the native platform style first
            // so the QSS renders on Breeze/etc., then apply the theme.
            s.set_theme(data);
            s.clear_style();
            if (per_inst) {
              set_instance_theme(instance_root_, data);
              set_instance_style(instance_root_, {});
            }
            if (!native_style_name_.isEmpty()) {
              if (QStyle *st = QStyleFactory::create(native_style_name_))
                qApp->setStyle(st);
            }
            if (style_manager_)
              style_manager_->apply_theme(data.toStdString());
          });

  // -- Colors: MO2 ColorTable parity -------------------------------------
  auto *colors_group = new QGroupBox(tr("Colors"), page);
  auto *colors_form  = new QFormLayout(colors_group);
  colors_form->setFieldGrowthPolicy(QFormLayout::ExpandingFieldsGrow);

  auto make_swatch = [this](QColor initial, std::function<void(const QColor &)> commit,
                            QWidget *parent) {
    auto *btn = new QPushButton(parent);
    btn->setFixedSize(56, 22);
    btn->setCursor(Qt::PointingHandCursor);
    auto apply_swatch = [btn](const QColor &c) {
      btn->setStyleSheet(QString("background-color: rgba(%1,%2,%3,%4);")
                             .arg(c.red())
                             .arg(c.green())
                             .arg(c.blue())
                             .arg(c.alpha()));
    };
    apply_swatch(initial);
    QObject::connect(btn, &QPushButton::clicked, btn,
                     [this, btn, commit, apply_swatch]() {
                       QColor result = QColorDialog::getColor(
                           btn->property("current").value<QColor>(), this,
                           tr("Choose color"), QColorDialog::ShowAlphaChannel);
                       if (result.isValid()) {
                         btn->setProperty("current", result);
                         apply_swatch(result);
                         commit(result);
                       }
                     });
    btn->setProperty("current", initial);
    return btn;
  };

  struct ColorRow {
    const char *label;
    // Tooltip shown next to the swatch. Empty means "the usual thing".
    const char *tip;
    QColor current;
    std::function<void(const QColor &)> commit;
  };
  const auto rows = {
      ColorRow{QT_TR_NOOP("Is overwritten (loose files)"), "",
               s.modlist_overwritten_loose(),
               [&s](const QColor &c) {
                 s.set_modlist_overwritten_loose(c);
               }},
      ColorRow{QT_TR_NOOP("Is overwriting (loose files)"), "",
               s.modlist_overwriting_loose(),
               [&s](const QColor &c) {
                 s.set_modlist_overwriting_loose(c);
               }},
      ColorRow{
          QT_TR_NOOP("Is overwritten (archives)"),
          "Not wired to anything yet: every mod is installed by extracting it, so a "
          "conflict is always between two files already on disk and never between "
          "an archive and a loose file.",
          s.modlist_overwritten_archive(),
          [&s](const QColor &c) {
            s.set_modlist_overwritten_archive(c);
          }},
      ColorRow{
          QT_TR_NOOP("Is overwriting (archives)"),
          "Not wired to anything yet: every mod is installed by extracting it, so a "
          "conflict is always between two files already on disk and never between "
          "an archive and a loose file.",
          s.modlist_overwriting_archive(),
          [&s](const QColor &c) {
            s.set_modlist_overwriting_archive(c);
          }},
      ColorRow{QT_TR_NOOP("Mod contains selected file"), "", s.modlist_contains_file(),
               [&s](const QColor &c) {
                 s.set_modlist_contains_file(c);
               }},
      ColorRow{QT_TR_NOOP("Plugin is contained in selected mod"), "",
               s.plugin_list_contained(),
               [&s](const QColor &c) {
                 s.set_plugin_list_contained(c);
               }},
      ColorRow{QT_TR_NOOP("Plugin is master of selected plugin"), "",
               s.plugin_list_master(),
               [&s](const QColor &c) {
                 s.set_plugin_list_master(c);
               }},
  };
  for (const auto &row : rows) {
    auto *swatch = make_swatch(row.current, row.commit, colors_group);
    if (row.tip[0] != '\0')
      swatch->setToolTip(tr(row.tip));
    colors_form->addRow(tr(row.label), swatch);
  }

  auto *reset_colors = new QPushButton(tr("Reset colors"), colors_group);
  reset_colors->setToolTip(tr("Restore the default MO2 colors."));
  connect(reset_colors, &QPushButton::clicked, this, [&s]() {
    s.set_modlist_overwritten_loose(QColor(0, 255, 0, 64));
    s.set_modlist_overwriting_loose(QColor(255, 0, 0, 64));
    s.set_modlist_overwritten_archive(QColor(0, 255, 255, 64));
    s.set_modlist_overwriting_archive(QColor(255, 0, 255, 64));
    s.set_modlist_contains_file(QColor(0, 0, 255, 64));
    s.set_plugin_list_contained(QColor(0, 0, 255, 64));
    s.set_plugin_list_master(QColor(255, 255, 0, 64));
  });
  colors_form->addRow(QString(), reset_colors);
  layout->addWidget(colors_group);

  // -- Design ----------------------------------------------------------
  auto *design_group = new QGroupBox(tr("Design"), page);
  auto *design_form  = new QFormLayout(design_group);
  design_form->setFieldGrowthPolicy(QFormLayout::ExpandingFieldsGrow);
  auto *compact_box =
      new QCheckBox(tr("Compact rows in the Downloads tab"), design_group);
  compact_box->setChecked(s.compact_downloads());
  design_form->addRow(compact_box);
  connect(compact_box, &QCheckBox::toggled, this, [&s](bool on) {
    s.set_compact_downloads(on);
  });
  auto *center_sep_box = new QCheckBox(tr("Center text on separators"), design_group);
  center_sep_box->setChecked(s.center_separator_text());
  design_form->addRow(center_sep_box);
  connect(center_sep_box, &QCheckBox::toggled, this, [&s](bool on) {
    s.set_center_separator_text(on);
  });
  layout->addWidget(design_group);

  // -- Scrollbar Markers -----------------------------------------------
  auto *markers_group = new QGroupBox(tr("Scrollbar Markers"), page);
  markers_group->setToolTip(
      tr("Controls how separator and highlight color bands are painted on the "
         "mod list scrollbar. Toggle separator coloring under Mod List > Color "
         "the scrollbar at separators."));
  auto *markers_form = new QFormLayout(markers_group);
  markers_form->setFieldGrowthPolicy(QFormLayout::ExpandingFieldsGrow);

  auto *order_combo = new QComboBox(markers_group);
  order_combo->addItem(tr("Over scrollbar handle (MO2)"), true);
  order_combo->addItem(tr("Under scrollbar handle"), false);
  order_combo->setCurrentIndex(s.scrollbar_markers_on_top() ? 0 : 1);
  order_combo->setToolTip(
      tr("Choose whether color bands paint on top of the scrollbar thumb (MO2 "
         "behavior) or underneath it."));
  markers_form->addRow(tr("Band order:"), order_combo);
  connect(order_combo, &QComboBox::currentIndexChanged, this,
          [&s, order_combo](int index) {
            s.set_scrollbar_markers_on_top(order_combo->itemData(index).toBool());
          });

  auto *width_combo = new QComboBox(markers_group);
  width_combo->addItem(tr("Full groove"), 0);
  width_combo->addItem(tr("Left edge"), 1);
  width_combo->addItem(tr("Right edge"), 2);
  width_combo->addItem(tr("Centered"), 3);
  width_combo->addItem(tr("MO2 handle width"), 4);
  const int width_idx = width_combo->findData(s.scrollbar_marker_width_mode());
  width_combo->setCurrentIndex(width_idx >= 0 ? width_idx : 0);
  width_combo->setToolTip(
      tr("Controls the horizontal span and alignment of color bands inside the "
         "scrollbar groove."));
  markers_form->addRow(tr("Band width:"), width_combo);
  connect(width_combo, &QComboBox::currentIndexChanged, this,
          [&s, width_combo](int index) {
            s.set_scrollbar_marker_width_mode(width_combo->itemData(index).toInt());
          });

  auto *thickness_spin = new QSpinBox(markers_group);
  thickness_spin->setRange(1, 8);
  thickness_spin->setSuffix(tr(" px"));
  thickness_spin->setValue(s.scrollbar_marker_thickness());
  thickness_spin->setToolTip(
      tr("Height of each color band (default 3 px; MO2's stroked rect renders "
         "4 px tall)."));
  markers_form->addRow(tr("Band thickness:"), thickness_spin);
  connect(thickness_spin, &QSpinBox::valueChanged, this, [&s](int px) {
    s.set_scrollbar_marker_thickness(px);
  });

  auto *opacity_spin = new QSpinBox(markers_group);
  opacity_spin->setRange(15, 100);
  opacity_spin->setSingleStep(5);
  opacity_spin->setSuffix(tr("%"));
  opacity_spin->setValue(s.scrollbar_marker_opacity());
  opacity_spin->setToolTip(
      tr("Opacity multiplier applied to scrollbar color bands (100% matches "
         "MO2). Lower values let the handle show through."));
  markers_form->addRow(tr("Band opacity:"), opacity_spin);
  connect(opacity_spin, &QSpinBox::valueChanged, this, [&s](int pct) {
    s.set_scrollbar_marker_opacity(pct);
  });

  layout->addWidget(markers_group);

  layout->addStretch(1);
  return page;
}

// -- Mod List
// ------------------------------------------------------------------

QWidget *SettingsContentWidget::build_modlist_tab() {
  auto &s      = Settings::instance();
  auto *page   = new QWidget(this);
  auto *layout = new QVBoxLayout(page);

  // Flat options, no group box (MO2 layout)
  auto *foreign_box =
      new QCheckBox(tr("Display foreign mods (DLC, Creation Club)"), page);
  foreign_box->setChecked(s.display_foreign());
  foreign_box->setToolTip(
      tr("Lists the content the game manages itself - its own plugins, stray "
         "plugin files in the game's Data folder, registered unmanaged mod "
         "folders - as mod rows so they can be given a priority. Turn it off to "
         "list only mods you installed; the plugins list is unaffected."));
  auto *save_filters_box = new QCheckBox(tr("Remember filter settings"), page);
  save_filters_box->setChecked(s.save_filters());
  save_filters_box->setToolTip(
      tr("Re-ticks the categories you ticked in the category filter panel the "
         "next time the app starts."));
  auto *hover_box = new QCheckBox(tr("Auto-collapse separators on hover"), page);
  hover_box->setChecked(s.auto_collapse_on_hover());
  hover_box->setToolTip(
      tr("While you drag a mod over a folded separator, its band opens so you "
         "can aim at it, and re-folds when the drag moves away. Nothing is "
         "written to disk for a hover."));
  auto *sep_scrollbar_box =
      new QCheckBox(tr("Color the scrollbar at separators"), page);
  sep_scrollbar_box->setChecked(s.color_separator_scrollbar());
  auto *auto_number_sep_box =
      new QCheckBox(tr("Automatic separator numbering"), page);
  auto_number_sep_box->setChecked(s.auto_number_separators());
  auto_number_sep_box->setToolTip(
      tr("Displays a zero-padded index starting at 0 on the left edge of each "
         "separator, right after the collapse arrow. Padding widens "
         "automatically to match the highest separator number."));
  auto *check_update_box =
      new QCheckBox(tr("Check for mods for updates after install"), page);
  check_update_box->setChecked(s.check_update_after_mod_install());
  check_update_box->setToolTip(
      tr("After a mod finishes installing, asks the mod update database "
         "whether a newer version of that mod has been published. This is a "
         "mod update check, not an application update check; updating "
         "GameModManager itself is on the General tab."));
  auto *enable_on_install_box = new QCheckBox(tr("Enable mods on install"), page);
  enable_on_install_box->setChecked(s.enable_mods_on_install());
  enable_on_install_box->setToolTip(
      tr("Whether a newly installed mod is enabled or disabled. Only affects "
         "new installs; updating or reinstalling a mod keeps its current "
         "state."));

  layout->addWidget(foreign_box);
  layout->addWidget(save_filters_box);
  layout->addWidget(hover_box);
  layout->addWidget(sep_scrollbar_box);
  layout->addWidget(auto_number_sep_box);
  layout->addWidget(check_update_box);
  layout->addWidget(enable_on_install_box);

  connect(foreign_box, &QCheckBox::toggled, this, [&s](bool on) {
    s.set_display_foreign(on);
  });
  connect(save_filters_box, &QCheckBox::toggled, this, [&s](bool on) {
    s.set_save_filters(on);
  });
  connect(hover_box, &QCheckBox::toggled, this, [&s](bool on) {
    s.set_auto_collapse_on_hover(on);
  });
  connect(sep_scrollbar_box, &QCheckBox::toggled, this, [&s](bool on) {
    s.set_color_separator_scrollbar(on);
  });
  connect(auto_number_sep_box, &QCheckBox::toggled, this, [&s](bool on) {
    s.set_auto_number_separators(on);
  });
  connect(check_update_box, &QCheckBox::toggled, this, [&s](bool on) {
    s.set_check_update_after_mod_install(on);
  });
  connect(enable_on_install_box, &QCheckBox::toggled, this, [&s](bool on) {
    s.set_enable_mods_on_install(on);
  });

  // Collapsible Separators box (mirrors MO2 settingsdialog.ui
  // collapsibleSeparatorsWidget)
  auto *sep_group = new QGroupBox(tr("Collapsible Separators"), page);
  auto *sep_grid  = new QGridLayout(sep_group);

  auto *sort_label = new QLabel(tr("Enable when sorting by"), sep_group);
  auto *asc_box    = new QCheckBox(tr("ascending priority"), sep_group);
  asc_box->setChecked(s.collapsible_separators_asc());
  asc_box->setToolTip(tr("Not wired to anything yet: the mod list is always in "
                         "priority order and never sorts by clicking a column, "
                         "so this sort order cannot occur."));
  auto *dsc_box = new QCheckBox(tr("descending priority"), sep_group);
  dsc_box->setChecked(s.collapsible_separators_dsc());
  dsc_box->setToolTip(tr("Not wired to anything yet: the mod list is always in "
                         "priority order and never sorts by clicking a column, "
                         "so this sort order cannot occur."));

  auto *conflicts_label  = new QLabel(tr("Show conflicts and plugins"), sep_group);
  auto *highlight_to_box = new QCheckBox(tr("on separators"), sep_group);
  highlight_to_box->setChecked(s.collapsible_separators_highlight_to());
  highlight_to_box->setToolTip(
      tr("Mark a separator with the conflicts its own band has, so a collapsed "
         "band still shows that something inside it is overwriting something."));
  auto *highlight_from_box = new QCheckBox(tr("from separators"), sep_group);
  highlight_from_box->setChecked(s.collapsible_separators_highlight_from());
  highlight_from_box->setToolTip(
      tr("Select a separator and the mods its band conflicts with are "
         "highlighted, so a collapsed band still shows what it touches."));

  auto *icons_label     = new QLabel(tr("Show icons on separators"), sep_group);
  auto *icons_conflicts = new QCheckBox(tr("conflicts"), sep_group);
  icons_conflicts->setChecked(s.collapsible_separators_icons_conflicts());
  icons_conflicts->setToolTip(
      tr("The Conflicts cell of a separator row shows its band's aggregate "
         "state: overwriting, overwritten, or both."));
  auto *icons_flags = new QCheckBox(tr("flags"), sep_group);
  icons_flags->setChecked(s.collapsible_separators_icons_flags());
  icons_flags->setToolTip(
      tr("The Flags cell of a separator row wears the badges of the mods in "
         "its band, so a folded band still shows what is inside it."));
  auto *icons_content = new QCheckBox(tr("content"), sep_group);
  icons_content->setChecked(s.collapsible_separators_icons_content());
  icons_content->setToolTip(tr("Not wired to anything yet: the mod list has no "
                               "Content column for a separator to summarise."));
  auto *icons_version = new QCheckBox(tr("version"), sep_group);
  icons_version->setChecked(s.collapsible_separators_icons_version());
  icons_version->setToolTip(tr("Not wired to anything yet: a separator row "
                               "shows no version."));

  sep_grid->addWidget(sort_label, 0, 0);
  sep_grid->addWidget(asc_box, 0, 1);
  sep_grid->addWidget(dsc_box, 0, 2);
  sep_grid->addWidget(conflicts_label, 1, 0);
  sep_grid->addWidget(highlight_to_box, 1, 1);
  sep_grid->addWidget(highlight_from_box, 1, 2);
  sep_grid->addWidget(icons_label, 2, 0);
  auto *icons_row = new QHBoxLayout;
  icons_row->addWidget(icons_conflicts);
  icons_row->addWidget(icons_flags);
  icons_row->addWidget(icons_content);
  icons_row->addWidget(icons_version);
  icons_row->addStretch(1);
  sep_grid->addLayout(icons_row, 2, 1, 1, 2);
  layout->addWidget(sep_group);

  auto *per_profile_box = new QCheckBox(tr("Collapsible separators per profile"), page);
  per_profile_box->setChecked(s.collapsible_separators_per_profile());
  per_profile_box->setToolTip(
      tr("Not wired to anything yet: a separator's folded state is stored in "
         "its own meta.ini, which every profile of the instance shares, so "
         "there is no per-profile copy for this to select between."));
  layout->addWidget(per_profile_box);

  // (Nested mod list toggle moved to the Experimental tab.)

  connect(asc_box, &QCheckBox::toggled, this, [&s](bool on) {
    s.set_collapsible_separators_asc(on);
  });
  connect(dsc_box, &QCheckBox::toggled, this, [&s](bool on) {
    s.set_collapsible_separators_dsc(on);
  });
  connect(highlight_to_box, &QCheckBox::toggled, this, [&s](bool on) {
    s.set_collapsible_separators_highlight_to(on);
  });
  connect(highlight_from_box, &QCheckBox::toggled, this, [&s](bool on) {
    s.set_collapsible_separators_highlight_from(on);
  });
  connect(icons_conflicts, &QCheckBox::toggled, this, [&s](bool on) {
    s.set_collapsible_separators_icons_conflicts(on);
  });
  connect(icons_flags, &QCheckBox::toggled, this, [&s](bool on) {
    s.set_collapsible_separators_icons_flags(on);
  });
  connect(icons_content, &QCheckBox::toggled, this, [&s](bool on) {
    s.set_collapsible_separators_icons_content(on);
  });
  connect(icons_version, &QCheckBox::toggled, this, [&s](bool on) {
    s.set_collapsible_separators_icons_version(on);
  });
  connect(per_profile_box, &QCheckBox::toggled, this, [&s](bool on) {
    s.set_collapsible_separators_per_profile(on);
  });

  layout->addStretch(1);
  return page;
}

// -- Paths
// ---------------------------------------------------------------------

namespace {

  // Every path on the Paths tab is typed by hand, so a mistyped or unwritable
  // one used to commit silently and only surface much later as a deploy
  // failure or a missing instance. MO2 creates the directory on commit and
  // refuses to change the stored value when it cannot
  // (settingsdialogpaths.cpp:96-104); the exact wording is kept so the message
  // is recognisable.
  bool create_dir_or_warn(QWidget *parent, const QString &path) {
    if (path.isEmpty() || QFileInfo::exists(path))
      return true;
    if (QDir().mkpath(path))
      return true;
    QMessageBox::warning(
        parent, QObject::tr("Error"),
        QObject::tr("Failed to create \"%1\", you may not have the necessary "
                    "permissions. Path remains unchanged.")
            .arg(path));
    return false;
  }

}  // namespace

QWidget *SettingsContentWidget::build_paths_tab() {
  namespace fs = std::filesystem;
  auto &s      = Settings::instance();
  auto *page   = new QWidget(this);
  auto *layout = new QVBoxLayout(page);

  // Instances Directory - bare row, no group box (MO2 layout)
  auto *inst_label = new QLabel(tr("Instances Directory"), page);
  auto *dir_edit   = new QLineEdit(s.instances_dir(), page);
  dir_edit->setPlaceholderText(
      QString::fromStdString(engine::default_instances_dir().string()));
  auto *inst_browse = new QPushButton(tr("Browse..."), page);
  auto *inst_row    = new QHBoxLayout;
  inst_row->addWidget(inst_label);
  inst_row->addWidget(dir_edit, 1);
  inst_row->addWidget(inst_browse);
  layout->addLayout(inst_row);
  auto *inst_hint = new QLabel(tr("Where new instances are created. Leave "
                                  "empty for the default location."),
                               page);
  inst_hint->setWordWrap(true);
  layout->addWidget(inst_hint);

  connect(dir_edit, &QLineEdit::editingFinished, this, [&s, dir_edit, page]() {
    const QString text = dir_edit->text().trimmed();
    if (!create_dir_or_warn(page, text)) {
      dir_edit->setText(s.instances_dir());
      return;
    }
    s.set_instances_dir(text);
  });
  connect(inst_browse, &QPushButton::clicked, this, [dir_edit]() {
    const QString dir = FileDialogMemory::get_existing_directory(
        "settings-instances-dir", dir_edit, QObject::tr("Choose instances directory"),
        dir_edit->text());
    if (!dir.isEmpty())
      dir_edit->setText(dir);
  });

  auto *hline = new QFrame(page);
  hline->setFrameShape(QFrame::HLine);
  hline->setFrameShadow(QFrame::Sunken);
  layout->addWidget(hline);

  if (!instance_root_.empty()) {
    auto *base_form = new QFormLayout;
    base_form->setFieldGrowthPolicy(QFormLayout::ExpandingFieldsGrow);

    // Base Directory - editable; committing a different path relocates the
    // instance
    auto *base_edit =
        new QLineEdit(QString::fromStdString(instance_root_.string()), page);
    auto *base_browse = new QPushButton(tr("Browse..."), page);
    auto *base_row    = new QHBoxLayout;
    base_row->addWidget(base_edit, 1);
    base_row->addWidget(base_browse);
    base_form->addRow(tr("Base Directory"), base_row);

    // Per-folder overrides. Empty field = default location under the
    // Base Directory. Overrides persist to instance.toml and are honored
    // by the instance wherever it reads/writes each folder.
    struct FolderRow {
      engine::InstanceKind kind;
      QString label;
      QString placeholder;
    };
    const FolderRow folders[] = {
        {engine::InstanceKind::Mods, tr("Mods"), "$BASE_DIRECTORY/mods"},
        {engine::InstanceKind::Downloads, tr("Downloads"), "$BASE_DIRECTORY/downloads"},
        {engine::InstanceKind::Cache, tr("Cache"), "$BASE_DIRECTORY/cache"},
        {engine::InstanceKind::Profiles, tr("Profiles"), "$BASE_DIRECTORY/profiles"},
        {engine::InstanceKind::Overwrite, tr("Overwrite"), "$BASE_DIRECTORY/overwrite"},
    };

    auto load_overrides = [&]() {
      auto inst = engine::Instance::from_root(instance_root_);
      inst.read_toml();
      return inst;
    };

    for (const auto &f : folders) {
      auto *edit = new QLineEdit(page);
      edit->setPlaceholderText(f.placeholder);
      {
        auto inst = load_overrides();
        auto ov   = inst.path_override(f.kind);
        if (!ov.empty())
          edit->setText(QString::fromStdString(ov.string()));
      }
      auto *browse = new QPushButton(tr("Browse..."), page);
      auto *row    = new QHBoxLayout;
      row->addWidget(edit, 1);
      row->addWidget(browse);
      base_form->addRow(f.label, row);

      auto commit = [this, kind = f.kind, edit]() {
        const QString text = edit->text().trimmed();
        if (!create_dir_or_warn(edit, text))
          return;
        auto inst = engine::Instance::from_root(instance_root_);
        inst.read_toml();
        inst.set_path_override(kind, text.isEmpty()
                                         ? std::filesystem::path{}
                                         : std::filesystem::path(text.toStdString()));
        inst.write_toml();
      };
      connect(edit, &QLineEdit::editingFinished, this, commit);
      connect(browse, &QPushButton::clicked, this, [edit, commit]() {
        const QString dir = FileDialogMemory::get_existing_directory(
            "settings-instance-folder", edit, QObject::tr("Choose folder"),
            edit->text());
        if (!dir.isEmpty()) {
          edit->setText(dir);
          commit();
        }
      });
    }
    auto *folders_hint = new QLabel(
        tr("Each folder defaults to a subdirectory of the Base Directory. "
           "Leave a field empty to keep the default location. $BASE_DIRECTORY, "
           "%BASE_DIR%, ~ and $NAME environment variables are expanded, and a "
           "folder may point anywhere on disk."),
        page);
    folders_hint->setWordWrap(true);
    base_form->addRow(QString(), folders_hint);

    auto commit_base = [this, &s, base_edit]() {
      QString new_base = base_edit->text().trimmed();
      if (new_base.isEmpty())
        return;
      while (new_base.size() > 1 && new_base.endsWith('/'))
        new_base.chop(1);
      const fs::path target  = new_base.toStdString();
      const fs::path current = instance_root_;
      if (target == current)
        return;

      const auto resp = QMessageBox::question(
          this, tr("Relocate Instance"),
          tr("Change the Base Directory to:\n%1\n\nThe instance folder will be "
             "moved there. This may take a while for large instances, and a "
             "restart is recommended afterwards.")
              .arg(new_base),
          QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
      if (resp != QMessageBox::Yes) {
        base_edit->setText(QString::fromStdString(current.string()));
        return;
      }
      std::error_code ec;
      if (fs::exists(target)) {
        QMessageBox::warning(
            this, tr("Relocate Instance"),
            tr("The target directory already exists:\n%1").arg(new_base));
        base_edit->setText(QString::fromStdString(current.string()));
        return;
      }
      fs::rename(current, target, ec);
      if (ec) {
        QMessageBox::warning(this, tr("Relocate Instance"),
                             tr("Failed to move the instance: %1")
                                 .arg(QString::fromStdString(ec.message())));
        base_edit->setText(QString::fromStdString(current.string()));
        return;
      }
      instance_root_ = target;
      base_edit->setText(QString::fromStdString(instance_root_.string()));
      engine::write_last_instance(instance_root_.filename().string());
    };
    connect(base_edit, &QLineEdit::editingFinished, this, commit_base);
    connect(base_browse, &QPushButton::clicked, this, [base_edit, commit_base]() {
      const QString dir = FileDialogMemory::get_existing_directory(
          "settings-game-dir", base_edit, QObject::tr("Choose base directory"),
          base_edit->text());
      if (!dir.isEmpty()) {
        base_edit->setText(dir);
        commit_base();
      }
    });

    // Managed Game - writes game_dir back into instance.toml
    auto *game_edit   = new QLineEdit(page);
    auto *game_browse = new QPushButton(tr("Browse..."), page);
    auto *game_row    = new QHBoxLayout;
    game_row->addWidget(game_edit, 1);
    game_row->addWidget(game_browse);
    base_form->addRow(tr("Managed Game"), game_row);
    {
      auto inst = engine::Instance::installed(instance_root_.filename().string(),
                                              instance_root_.parent_path());
      if (inst.read_toml() && !inst.info().game_dir.empty())
        game_edit->setText(QString::fromStdString(inst.info().game_dir.string()));
    }
    auto commit_game = [this, game_edit]() {
      const QString new_dir = game_edit->text().trimmed();
      if (new_dir.isEmpty())
        return;
      auto inst = engine::Instance::installed(instance_root_.filename().string(),
                                              instance_root_.parent_path());
      if (!inst.read_toml())
        return;
      auto reject = [&inst, game_edit](const QString &why) {
        QMessageBox::warning(game_edit, QObject::tr("Error"), why);
        game_edit->setText(QString::fromStdString(inst.info().game_dir.string()));
      };
      if (!create_dir_or_warn(game_edit, new_dir)) {
        game_edit->setText(QString::fromStdString(inst.info().game_dir.string()));
        return;
      }
      // MO2 checks the game's binary is in the folder and says so when it is
      // not (settingsdialogpaths.cpp:235-239). We do not know the binary name
      // for every game, so the portable half of that check is the weaker but
      // still true one: a folder with nothing in it is not an installation.
      if (QDir(new_dir).isEmpty()) {
        reject(QObject::tr("The given path was not recognized as a valid game "
                           "installation: \"%1\" is empty.")
                   .arg(new_dir));
        return;
      }
      // Surgical key write (not write_toml): a full rewrite would drop
      // app-owned sections like [executables] (see b55b411).
      inst.write_key("game_dir", new_dir.toStdString());
    };
    connect(game_edit, &QLineEdit::editingFinished, this, commit_game);
    connect(game_browse, &QPushButton::clicked, this, [game_edit, commit_game]() {
      const QString dir = FileDialogMemory::get_existing_directory(
          "settings-game-dir", game_edit, QObject::tr("Choose game directory"),
          game_edit->text());
      if (!dir.isEmpty()) {
        game_edit->setText(dir);
        commit_game();
      }
    });

    // Game Mods Directory (Workspace-6up) - the deploy target for games
    // whose mod folder lives outside the install dir (Isaac on macOS).
    // Empty = deploy into the game dir via the plugin's deploy_prefix.
    auto *gmods_edit = new QLineEdit(page);
    gmods_edit->setPlaceholderText(tr("Leave empty to use the game directory"));
    gmods_edit->setToolTip(
        tr("Choose where mods should be deployed to (the game's actual mod "
           "folder). Leave empty to use the game directory."));
    auto *gmods_browse = new QPushButton(tr("Browse..."), page);
    auto *gmods_row    = new QHBoxLayout;
    gmods_row->addWidget(gmods_edit, 1);
    gmods_row->addWidget(gmods_browse);
    base_form->addRow(tr("Game Mods Directory"), gmods_row);
    {
      auto inst = engine::Instance::installed(instance_root_.filename().string(),
                                              instance_root_.parent_path());
      if (inst.read_toml() && !inst.info().game_mods_dir.empty())
        gmods_edit->setText(QString::fromStdString(inst.info().game_mods_dir.string()));
    }
    auto commit_gmods = [this, gmods_edit]() {
      // Empty clears the key (write_key contract) -> game-dir fallback.
      auto inst = engine::Instance::installed(instance_root_.filename().string(),
                                              instance_root_.parent_path());
      inst.read_toml();
      const QString text = gmods_edit->text().trimmed();
      if (!create_dir_or_warn(gmods_edit, text)) {
        gmods_edit->setText(QString::fromStdString(inst.info().game_mods_dir.string()));
        return;
      }
      inst.write_key("game_mods_dir", text.toStdString());
    };
    connect(gmods_edit, &QLineEdit::editingFinished, this, commit_gmods);
    connect(gmods_browse, &QPushButton::clicked, this, [gmods_edit, commit_gmods]() {
      const QString dir = FileDialogMemory::get_existing_directory(
          "settings-game-mods-dir", gmods_edit,
          QObject::tr("Choose game mods directory"), gmods_edit->text());
      if (!dir.isEmpty()) {
        gmods_edit->setText(dir);
        commit_gmods();
      }
    });

    layout->addLayout(base_form);
  }

  // Writability footer. Every path on this tab is typed by hand and can point
  // anywhere, and an unwritable one stays silent until a deploy fails or an
  // instance cannot be created - the one failure with a message about some
  // other folder. Report each path that is configured but not writable.
  // QFileInfo::isWritable is the permission-bit check Qt uses for this; it does
  // not attempt a write, so opening this tab never touches the filesystem.
  {
    auto *footer = new QLabel(page);
    footer->setWordWrap(true);
    auto describe = [this](const QString &label, const QString &raw,
                           const QString &fallback) {
      const QString dir = raw.trimmed().isEmpty() ? fallback : raw.trimmed();
      if (dir.isEmpty())
        return QString();
      const QFileInfo info(dir);
      if (!info.exists())
        return tr("%1: not created yet (%2)").arg(label, dir);
      if (!info.isWritable())
        return tr("%1: NOT writable (%2)").arg(label, dir);
      return QString();
    };
    QStringList bad;
    bad << describe(tr("Instances Directory"), s.instances_dir(),
                    QString::fromStdString(engine::default_instances_dir().string()));
    if (!instance_root_.empty()) {
      auto inst = engine::Instance::installed(instance_root_.filename().string(),
                                              instance_root_.parent_path());
      QString game_mods;
      if (inst.read_toml() && !inst.info().game_mods_dir.empty())
        game_mods = QString::fromStdString(inst.info().game_mods_dir.string());
      bad << describe(tr("Base Directory"),
                      QString::fromStdString(instance_root_.string()), QString());
      bad << describe(tr("Game mods Directory"), game_mods, QString());
    }
    bad.removeAll(QString());
    footer->setText(bad.isEmpty() ? tr("All configured paths are writable.")
                                  : tr("Writable check: %1").arg(bad.join(' ')));
    layout->addWidget(footer);
  }

  layout->addStretch(1);
  return page;
}

// -- Sources
// -------------------------------------------------------------------

QWidget *SettingsContentWidget::build_sources_tab() {
  auto *page   = new QWidget(this);
  auto *layout = new QVBoxLayout(page);

  const auto providers = engine::Source::Registry::instance().providers();
  if (providers.empty()) {
    layout->addWidget(new QLabel(tr("No download sources are available."), page));
  } else {
    // One sub-tab per source provider (Nexus Mods, Steam Workshop, ...).
    auto *tabs = new QTabWidget(page);
    for (auto *provider : providers) {
      QWidget *content = ui::build_source_settings_page(provider, tabs);
      if (content == nullptr) {
        auto *lbl = new QLabel(tr("This source has no configurable settings."), tabs);
        lbl->setWordWrap(true);
        content = lbl;
      }
      tabs->addTab(content, QString::fromStdString(provider->display_name()));
      const std::string vendor_key = engine::vendor_icon_key(provider->source_type());
      if (!vendor_key.empty())
        tabs->setTabIcon(tabs->count() - 1,
                         engine::IconManager::instance().resolve_icon(
                             QString::fromStdString(vendor_key)));
    }
    layout->addWidget(tabs, 1);
  }

  layout->addStretch(1);
  return page;
}

// -- Plugins
// -------------------------------------------------------------------

QWidget *SettingsContentWidget::build_plugins_tab() {
  struct Entry {
    QString name;
    bool is_plugin = false;
    // native plugin fields
    QString author, version, description, game, category, abi_version;
    QString enabled_basename;
    bool enabled = true;
    // provider fields
    QString provider_type;
    engine::Source::Interface *provider = nullptr;
    // plugin-declared options (register_settings): key -> effective value
    std::vector<std::pair<QString, QString>> options;
    // P1.5: typed settings declared via register_settings_tab. Their keys
    // are merged into `options` so every plugin setting renders as a
    // key:value row in the info pane's table.
    engine::PluginInfo::SettingTab settings_tab;
  };

  // Heap-owned state so the info-pane lambda outlives this function.
  struct InfoState {
    std::vector<Entry> entries;
    QWidget *content = nullptr;  // current info-pane body, rebuilt on selection
  };
  auto state = std::make_shared<InfoState>();

  if (plugin_loader_) {
    for (const auto &p : plugin_loader_->plugins()) {
      Entry e;
      e.name        = QString::fromStdString(p.game_display_name);
      e.is_plugin   = true;
      e.author      = QString::fromStdString(p.author);
      e.version     = QString::fromStdString(p.version);
      e.description = QString::fromStdString(p.description);
      e.game        = QString::fromStdString(p.game_id);
      e.category    = QString::fromStdString(p.category);
      e.abi_version = p.abi_version > 0 ? QString::number(p.abi_version) : QString();
      e.enabled_basename =
          QString::fromStdString(std::filesystem::path(p.path).filename().string());
      e.enabled = effective_plugin_enabled(instance_root_, e.enabled_basename);
      // P1.5: typed settings declared via register_settings_tab merge
      // into the same key:value rows as register_settings - the table
      // is the only rendering path for plugin settings.
      e.settings_tab     = p.settings_tab;
      const auto tab_key = [&p](const std::string &key) {
        for (const auto &st : p.settings_tab.settings)
          if (st.key == key)
            return true;
        return false;
      };
      for (const auto &[key, def] : p.settings) {
        if (tab_key(key))
          continue;  // avoid duplicates with the tab
        const QString k = QString::fromStdString(key);
        e.options.emplace_back(
            k, effective_plugin_setting(instance_root_, e.enabled_basename, k,
                                        QString::fromStdString(def)));
      }
      for (const auto &st : p.settings_tab.settings) {
        const QString k = QString::fromStdString(st.key);
        e.options.emplace_back(
            k, effective_plugin_setting(instance_root_, e.enabled_basename, k,
                                        QString::fromStdString(st.default_value)));
      }
      state->entries.push_back(std::move(e));
    }
  }
  for (auto *provider : engine::Source::Registry::instance().providers()) {
    Entry e;
    e.name          = QString::fromStdString(provider->display_name());
    e.is_plugin     = false;
    e.provider_type = QString::fromStdString(provider->source_type());
    e.provider      = provider;
    state->entries.push_back(std::move(e));
  }

  auto *page   = new QWidget(this);
  auto *layout = new QVBoxLayout(page);

  auto *splitter = new QSplitter(Qt::Horizontal, page);
  layout->addWidget(splitter, 1);  // columns stretch to the widget bottom

  // -- Left: category-grouped plugin list + bottom filter bar --------------
  auto *left = new QWidget(splitter);
  left->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
  left->setMinimumWidth(kSettingsMinWidth / 2);  // half the min window width
  auto *left_layout = new QVBoxLayout(left);
  left_layout->setContentsMargins(0, 0, 0, 0);
  auto *list = new QTreeWidget(left);
  list->setHeaderHidden(true);
  list->setRootIsDecorated(true);
  auto *filter = new LineEditClear(left);
  filter->setObjectName("pluginFilter");
  filter->setPlaceholderText(tr("Filter..."));
  left_layout->addWidget(list, 1);
  left_layout->addWidget(filter);

  // -- Right: info pane ----------------------------------------------------
  auto *info_pane = new QWidget(splitter);
  info_pane->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
  auto *info_layout = new QVBoxLayout(info_pane);

  // Foldable category headers, MO2 plugin types in display order.
  // Indices 0-8 = plugin categories (matching declared strings), 9 = sources,
  // 10 = uncategorized fallback.
  const std::vector<const char *> group_ids = {
      "Game Support", "Installer",   "Tool",          "Diagnostics",
      "Preview",      "File Mapper", "Mod Page",      "Settings Page",
      "File Support", "Sources",     "Uncategorized",
  };
  constexpr int kSourcesGroup       = 9;
  constexpr int kUncategorizedGroup = 10;

  auto group_for = [&group_ids](const Entry &e) -> int {
    if (!e.is_plugin)
      return kSourcesGroup;
    for (int i = 0; i < kSourcesGroup; ++i) {
      if (QString::compare(e.category, QString::fromUtf8(group_ids[i]),
                           Qt::CaseInsensitive) == 0)
        return i;
    }
    return kUncategorizedGroup;
  };

  // Build the group headers in fixed order, then the leaf items under them.
  std::vector<bool> group_used(group_ids.size(), false);
  for (const auto &e : state->entries)
    group_used[group_for(e)] = true;

  std::vector<QTreeWidgetItem *> group_items(group_ids.size(), nullptr);
  for (size_t g = 0; g < group_ids.size(); ++g) {
    if (!group_used[g])
      continue;
    auto *group = new QTreeWidgetItem(list);
    group->setText(0, tr(group_ids[g]));
    QFont gf = group->font(0);
    gf.setBold(true);
    group->setFont(0, gf);
    group->setFlags(group->flags() & ~Qt::ItemIsSelectable);
    group->setToolTip(0, tr("Click the arrow to collapse/expand this category"));
    group_items[g] = group;
  }
  for (size_t i = 0; i < state->entries.size(); ++i) {
    const Entry &e = state->entries[i];
    auto *item     = new QTreeWidgetItem(group_items[group_for(e)]);
    item->setText(0, e.name);
    item->setData(0, Qt::UserRole, static_cast<int>(i));
    item->setToolTip(0, e.is_plugin ? tr("Plugin: %1").arg(e.name)
                                    : tr("Source provider: %1").arg(e.name));
  }

  std::function<void(int)> rebuild_info = [this, info_pane, info_layout,
                                           state](int index) {
    if (index < 0 || static_cast<size_t>(index) >= state->entries.size())
      return;
    const Entry &e = state->entries[index];

    // Delete the whole previous body (removes it from info_layout too).
    delete state->content;
    state->content = new QWidget(info_pane);
    info_layout->addWidget(state->content);
    auto *content_layout = new QVBoxLayout(state->content);

    auto *title      = new QLabel(e.name, state->content);
    QFont title_font = title->font();
    title_font.setBold(true);
    title_font.setPointSize(title_font.pointSize() + 2);
    title->setFont(title_font);
    content_layout->addWidget(title);
    content_layout->addWidget(new QLabel(
        e.is_plugin ? tr("Plugin") : tr("Source provider (%1)").arg(e.provider_type),
        state->content));

    if (e.is_plugin) {
      auto *form = new QVBoxLayout;
      form->setContentsMargins(0, 0, 0, 0);
      form->setSpacing(4);
      auto add_row = [&](const QString &label, const QString &value) {
        auto *name_lbl = new QLabel(label, state->content);
        QFont nf       = name_lbl->font();
        nf.setBold(true);
        name_lbl->setFont(nf);
        auto *val_lbl =
            new QLabel(value.isEmpty() ? tr("(not set)") : value, state->content);
        val_lbl->setWordWrap(true);
        val_lbl->setTextInteractionFlags(Qt::TextSelectableByMouse);
        QSizePolicy pol(QSizePolicy::Expanding, QSizePolicy::Preferred);
        pol.setHeightForWidth(true);
        val_lbl->setSizePolicy(pol);
        form->addWidget(name_lbl);
        form->addWidget(val_lbl);
        form->addSpacing(4);
      };
      add_row(tr("Author"), e.author);
      add_row(tr("Version"), e.version);
      add_row(tr("Description"), e.description);
      add_row(tr("Game"), e.game);
      add_row(tr("ABI version"), e.abi_version);
      content_layout->addLayout(form);
    }

    auto *enabled_box = new QCheckBox(tr("Enabled"), state->content);
    if (e.is_plugin) {
      enabled_box->setChecked(e.enabled);
      const QString basename           = e.enabled_basename;
      const std::filesystem::path root = instance_root_;
      connect(enabled_box, &QCheckBox::toggled, this, [basename, root](bool on) {
        Settings::instance().set_plugin_enabled(basename, on);
        if (!root.empty())
          set_instance_plugin_enabled(root, basename, on);
      });
      enabled_box->setToolTip(tr("Disabled plugins are not loaded on the next start."));
    } else {
      enabled_box->setChecked(true);
      enabled_box->setEnabled(false);
      enabled_box->setToolTip(tr("Source providers are always enabled."));
    }
    content_layout->addWidget(enabled_box);

    if (e.is_plugin && e.options.empty()) {
      content_layout->addWidget(
          new QLabel(tr("This plugin exposes no settings."), state->content));
      content_layout->addStretch(1);
    } else if (e.is_plugin) {
      // Key | Value table (scrolls internally) as the last item in the
      // info list; it is the only stretch-1 item so it reaches the
      // widget bottom. Bool-looking values ("1"/"0"/"true"/"false"/
      // "yes"/"no"/"on"/"off") get a checkbox in the Value column;
      // everything else is a plaintext cell.
      auto *table = new QTableWidget(0, 2, state->content);
      table->setHorizontalHeaderLabels({tr("Key"), tr("Value")});
      table->verticalHeader()->setVisible(false);
      table->horizontalHeader()->setStretchLastSection(true);
      table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
      table->setSelectionBehavior(QAbstractItemView::SelectItems);
      table->setEditTriggers(QAbstractItemView::DoubleClicked |
                             QAbstractItemView::EditKeyPressed);
      table->setAlternatingRowColors(true);

      auto is_bool = [](const QString &v) {
        const QString t = v.trimmed().toLower();
        return t == "1" || t == "0" || t == "true" || t == "false" || t == "yes" ||
               t == "no" || t == "on" || t == "off";
      };
      auto to_bool = [](const QString &v) {
        const QString t = v.trimmed().toLower();
        return t == "1" || t == "true" || t == "yes" || t == "on";
      };

      const QString basename = e.enabled_basename;
      for (const auto &[key, value] : e.options) {
        const int row = table->rowCount();
        table->insertRow(row);
        auto *key_item = new QTableWidgetItem(key);
        key_item->setFlags(key_item->flags() & ~Qt::ItemIsEditable);
        table->setItem(row, 0, key_item);

        if (is_bool(value)) {
          auto *val_item = new QTableWidgetItem;
          val_item->setCheckState(to_bool(value) ? Qt::Checked : Qt::Unchecked);
          val_item->setFlags(val_item->flags() & ~Qt::ItemIsEditable);
          table->setItem(row, 1, val_item);
        } else {
          // QTableWidgetItem's default flags include
          // ItemIsUserCheckable; clear it so the persistence
          // handler can tell checkboxes from plaintext cells.
          auto *val_item = new QTableWidgetItem(value);
          val_item->setFlags(val_item->flags() & ~Qt::ItemIsUserCheckable);
          table->setItem(row, 1, val_item);
        }
      }

      // Connect after populating so programmatic setItem/setCheckState
      // above do not fire the persistence write.
      const std::filesystem::path opts_root = instance_root_;
      connect(
          table, &QTableWidget::itemChanged, this,
          [basename, table, opts_root](QTableWidgetItem *item) {
            if (!item || item->column() != 1)
              return;
            auto *key_item = table->item(item->row(), 0);
            if (!key_item)
              return;
            const QString value = (item->flags() & Qt::ItemIsUserCheckable)
                                      ? (item->checkState() == Qt::Checked ? "1" : "0")
                                      : item->text();
            Settings::instance().set_plugin_setting(basename, key_item->text(), value);
            if (!opts_root.empty())
              set_instance_plugin_setting(opts_root, basename, key_item->text(), value);
          });

      content_layout->addWidget(table, 1);
    } else {
      // Source providers: their settings live on the Sources tab only.
      auto *hint = new QLabel(tr("Source provider settings live on the Sources tab."),
                              state->content);
      hint->setWordWrap(true);
      content_layout->addWidget(hint);
      content_layout->addStretch(1);
    }
  };

  connect(list, &QTreeWidget::currentItemChanged, this,
          [rebuild_info](QTreeWidgetItem *current, QTreeWidgetItem *) {
            if (!current)
              return;
            const QVariant v = current->data(0, Qt::UserRole);
            if (!v.isValid())
              return;  // group header
            rebuild_info(v.toInt());
          });
  connect(filter, &QLineEdit::textChanged, this, [list](const QString &text) {
    for (int i = 0; i < list->topLevelItemCount(); ++i) {
      auto *group = list->topLevelItem(i);
      int visible = 0;
      for (int j = 0; j < group->childCount(); ++j) {
        auto *child      = group->child(j);
        const bool match = child->text(0).contains(text, Qt::CaseInsensitive);
        child->setHidden(!match);
        if (match)
          ++visible;
      }
      group->setHidden(visible == 0);
    }
  });

  splitter->addWidget(left);
  splitter->addWidget(info_pane);
  splitter->setStretchFactor(0, 1);
  splitter->setStretchFactor(1, 1);
  splitter->setSizes({280, 360});

  list->expandAll();
  bool has_entries = false;
  for (int i = 0; i < list->topLevelItemCount() && !has_entries; ++i) {
    auto *group = list->topLevelItem(i);
    if (group->childCount() > 0) {
      list->setCurrentItem(group->child(0));
      has_entries = true;
    }
  }
  if (!has_entries) {
    auto *none = new QLabel(tr("No plugins or providers loaded."), info_pane);
    none->setWordWrap(true);
    info_layout->addWidget(none);
    info_layout->addStretch(1);
  }

  return page;
}

// -- Workarounds
// ----------------------------------------------------------------

QWidget *SettingsContentWidget::build_workarounds_tab() {
  auto &s      = Settings::instance();
  auto *page   = new QWidget(this);
  auto *layout = new QVBoxLayout(page);

  auto *net_group = new QGroupBox(tr("Network"), page);
  auto *net_form  = new QFormLayout(net_group);
  auto *offline_box =
      new QCheckBox(tr("Offline mode - do not access the internet"), net_group);
  offline_box->setChecked(s.offline_mode());
  auto *proxy_box = new QCheckBox(tr("Use a proxy server"), net_group);
  proxy_box->setChecked(s.use_proxy());
  auto *proxy_host = new QLineEdit(s.proxy_host(), net_group);
  proxy_host->setEnabled(s.use_proxy());
  auto *proxy_port = new QSpinBox(net_group);
  proxy_port->setRange(1, 65535);
  proxy_port->setValue(s.proxy_port());
  proxy_port->setEnabled(s.use_proxy());
  auto *browser_box =
      new QCheckBox(tr("Use a custom browser for web links"), net_group);
  browser_box->setChecked(s.use_custom_browser());
  auto *browser_cmd = new QLineEdit(s.custom_browser_command(), net_group);
  browser_cmd->setEnabled(s.use_custom_browser());
  browser_cmd->setPlaceholderText(tr("e.g. firefox %1"));
  browser_cmd->setToolTip(
      tr("Every link the app opens - a mod's site, a Nexus page, a wiki - is "
         "handed to this command instead of the desktop's default browser. "
         "%1 stands for the URL; without it the URL is appended as the last "
         "argument. Opening a file or folder is unaffected."));

  net_form->addRow(QString(), offline_box);
  net_form->addRow(QString(), proxy_box);
  net_form->addRow(tr("Proxy host"), proxy_host);
  net_form->addRow(tr("Proxy port"), proxy_port);
  net_form->addRow(QString(), browser_box);
  net_form->addRow(tr("Browser command"), browser_cmd);
  layout->addWidget(net_group);

  connect(offline_box, &QCheckBox::toggled, this, [&s](bool on) {
    s.set_offline_mode(on);
  });
  connect(proxy_box, &QCheckBox::toggled, this, [&s, proxy_host, proxy_port](bool on) {
    s.set_use_proxy(on);
    proxy_host->setEnabled(on);
    proxy_port->setEnabled(on);
  });
  connect(proxy_host, &QLineEdit::editingFinished, this, [&s, proxy_host]() {
    s.set_proxy_host(proxy_host->text().trimmed());
  });
  connect(proxy_port, &QSpinBox::valueChanged, this, [&s](int v) {
    s.set_proxy_port(v);
  });
  connect(browser_box, &QCheckBox::toggled, this, [&s, browser_cmd](bool on) {
    s.set_use_custom_browser(on);
    browser_cmd->setEnabled(on);
  });
  connect(browser_cmd, &QLineEdit::editingFinished, this, [&s, browser_cmd]() {
    s.set_custom_browser_command(browser_cmd->text().trimmed());
  });

  auto *misc_group    = new QGroupBox(tr("Miscellaneous"), page);
  auto *misc_form     = new QFormLayout(misc_group);
  auto *skip_suffixes = new QLineEdit(s.skip_file_suffixes().join(", "), misc_group);
  skip_suffixes->setToolTip(
      tr("Extra filename suffixes treated as hidden: never deployed, and shown "
         "as hidden in the Data tab. Comma-separated. The .gmmhidden and "
         ".mohidden markers always apply and do not need listing."));
  auto *skip_dirs = new QLineEdit(s.skip_directories().join(", "), misc_group);
  skip_dirs->setToolTip(
      tr("Directory names never descended into when deploying or scanning for "
         "conflicts, so nothing inside one reaches the game or counts as a "
         "conflict. Comma-separated."));
  auto *exec_blacklist = new QLineEdit(s.executables_blacklist(), misc_group);
  exec_blacklist->setToolTip(
      tr("Names never offered as a launch target - browsers, launchers and "
         "overlay helpers a game directory can also hold. Semicolon-separated, "
         "matched case-insensitively."));
  auto *delay_spin = new QSpinBox(misc_group);
  delay_spin->setRange(0, 30000);
  delay_spin->setSuffix(tr(" ms"));
  delay_spin->setValue(s.overlay_capture_delay_ms());
  delay_spin->setToolTip(tr("Wait before capturing the Overwrite folder after "
                            "the game exits."));

  auto *core_box = new QCheckBox(tr("Force-enable game core files"), misc_group);
  core_box->setChecked(s.force_enable_core_files());
  core_box->setToolTip(
      tr("Keep the base game's own plugins and Creation Club content locked: "
         "they always load, cannot be disabled or moved, and stay pinned above "
         "your mods. Turn this off for a total conversion that replaces those "
         "files - a game that needs one of them and does not get it will "
         "crash."));
  auto *archive_box = new QCheckBox(tr("Experimental archive parsing"), misc_group);
  archive_box->setChecked(s.experimental_archive_parsing());
  archive_box->setToolTip(
      tr("Gates the Data tab's archive listing: with it off, archive contents "
         "are never expanded in the file tree, even with the Archives filter "
         "ticked. Every mod is still installed by extracting it, so this only "
         "affects browsing, not deployment."));
  auto *lock_gui_box =
      new QCheckBox(tr("Lock the interface while it works"), misc_group);
  lock_gui_box->setChecked(s.lock_gui());
  lock_gui_box->setToolTip(
      tr("Grey the mod list, panels and menus out while an operation runs, so "
         "it cannot be interrupted halfway. Install always locks anyway - the "
         "install's own output is what finishes it, and two at once cannot "
         "happen. Game launching uses its own lock, which this does not "
         "change."));

  misc_form->addRow(tr("Skip file suffixes"), skip_suffixes);
  misc_form->addRow(tr("Skip directories"), skip_dirs);
  misc_form->addRow(tr("Executable blacklist"), exec_blacklist);
  misc_form->addRow(tr("Overwrite capture delay"), delay_spin);
  misc_form->addRow(QString(), core_box);
  misc_form->addRow(QString(), archive_box);
  misc_form->addRow(QString(), lock_gui_box);
  layout->addWidget(misc_group);

  connect(skip_suffixes, &QLineEdit::editingFinished, this, [&s, skip_suffixes]() {
    s.set_skip_file_suffixes(skip_suffixes->text().split(',', Qt::SkipEmptyParts));
    s.apply_workarounds();
  });
  connect(skip_dirs, &QLineEdit::editingFinished, this, [&s, skip_dirs]() {
    s.set_skip_directories(skip_dirs->text().split(',', Qt::SkipEmptyParts));
    s.apply_workarounds();
  });
  connect(exec_blacklist, &QLineEdit::editingFinished, this, [&s, exec_blacklist]() {
    s.set_executables_blacklist(exec_blacklist->text().trimmed());
  });
  connect(delay_spin, &QSpinBox::valueChanged, this, [&s](int v) {
    s.set_overlay_capture_delay_ms(v);
  });
  connect(core_box, &QCheckBox::toggled, this, [&s](bool on) {
    s.set_force_enable_core_files(on);
  });
  connect(archive_box, &QCheckBox::toggled, this, [&s](bool on) {
    s.set_experimental_archive_parsing(on);
  });
  connect(lock_gui_box, &QCheckBox::toggled, this, [&s](bool on) {
    s.set_lock_gui(on);
  });

  layout->addStretch(1);
  return page;
}

// -- Experimental
// ----------------------------------------------------------------

QWidget *SettingsContentWidget::build_experimental_tab() {
  auto &s      = Settings::instance();
  auto *page   = new QWidget(this);
  auto *layout = new QVBoxLayout(page);

  auto *group =
      new QGroupBox(tr("Experimental features - may change or be removed"), page);
  auto *g_layout = new QVBoxLayout(group);

  // Per-instance nesting toggle (moved from the Mod List tab). The key is the
  // instance-root folder name, same key namespace as modlist_hidden_columns,
  // so each instance remembers its own value.
  const QString inst_key =
      instance_root_.empty()
          ? QString()
          : QString::fromStdString(instance_root_.filename().string());
  auto *nested_box = new QCheckBox(tr("Nested mod list ⚠️ (Experimental)"), group);
  nested_box->setChecked(!inst_key.isEmpty() && s.modlist_nested(inst_key));
  if (inst_key.isEmpty()) {
    nested_box->setEnabled(false);
  }
  nested_box->setToolTip(
      tr("Allows dragging mods onto other mods to nest them. Experimental: "
         "may change or be removed."));
  g_layout->addWidget(nested_box);

  auto *wizard_box = new QCheckBox(tr("Use guided instance creation wizard"), group);
  wizard_box->setChecked(s.instance_creation_wizard());
  wizard_box->setToolTip(tr("Switches instance creation to the guided wizard."));
  g_layout->addWidget(wizard_box);

  layout->addWidget(group);
  layout->addStretch(1);

  connect(nested_box, &QCheckBox::toggled, this, [&s, inst_key](bool on) {
    if (!inst_key.isEmpty())
      s.set_modlist_nested(inst_key, on);
  });
  connect(wizard_box, &QCheckBox::toggled, this, [&s](bool on) {
    s.set_instance_creation_wizard(on);
  });

  return page;
}

// -- Diagnostics
// ----------------------------------------------------------------

QWidget *SettingsContentWidget::build_diagnostics_tab() {
  auto &s      = Settings::instance();
  auto *page   = new QWidget(this);
  auto *layout = new QVBoxLayout(page);

  auto *group = new QGroupBox(tr("Diagnostics"), page);
  auto *form  = new QFormLayout(group);

  auto *level_combo = new QComboBox(group);
  level_combo->addItem(tr("Debug"), "debug");
  level_combo->addItem(tr("Info"), "info");
  level_combo->addItem(tr("Warning"), "warn");
  level_combo->addItem(tr("Error"), "error");
  int level_idx = level_combo->findData(s.log_level());
  level_combo->setCurrentIndex(level_idx >= 0 ? level_idx : 1);

  auto *dumps_spin = new QSpinBox(group);
  dumps_spin->setRange(0, 500);
  dumps_spin->setValue(s.max_core_dumps());

  auto *level_hint = new QLabel(tr("Applies to new sessions; the GMM_DEBUG "
                                   "environment variable still forces Debug."),
                                group);
  level_hint->setWordWrap(true);
  level_hint->setEnabled(false);

  form->addRow(tr("Log level"), level_combo);
  form->addRow(tr("Maximum crash dumps kept"), dumps_spin);
  form->addRow(QString(), level_hint);

  // DEBUG panel launcher: sits below the log/crash-dump rows. The DEBUG panel
  // is normally reachable via the Konami code easter egg (see
  // SettingsController handle_global_event); this button is the discoverable
  // entry point for support/diagnostics workflows.
  auto *debug_btn = new QPushButton(tr("Show DEBUG Panel"), group);
  debug_btn->setToolTip(
      tr("Open the DEBUG panel (CPU/RAM/disk stats, plugin list, UI reload)."));
  auto *debug_row = new QHBoxLayout;
  debug_row->setContentsMargins(0, 0, 0, 0);
  debug_row->addWidget(debug_btn);
  debug_row->addStretch(1);
  form->addRow(QString(), debug_row);
  layout->addWidget(group);

  connect(debug_btn, &QPushButton::clicked, this,
          &SettingsContentWidget::open_debug_panel_requested);

  connect(level_combo, &QComboBox::currentIndexChanged, this,
          [&s, level_combo](int index) {
            s.set_log_level(level_combo->itemData(index).toString());
          });
  connect(dumps_spin, &QSpinBox::valueChanged, this, [&s](int v) {
    s.set_max_core_dumps(v);
  });

  layout->addStretch(1);
  return page;
}

}  // namespace ui
