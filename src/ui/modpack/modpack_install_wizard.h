#pragma once

#include <QDialog>
#include <QMap>
#include <QString>
#include <QStringList>

#include <atomic>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "engine/modpack/ini_edits.h"
#include "engine/modpack/model.h"
#include "engine/mod/model/mod.h"

class QCheckBox;
class QListWidget;
class QListWidgetItem;
class QPushButton;
class QStackedWidget;
class QLineEdit;
class QProgressBar;
class QTableWidget;
class QLabel;
class QThread;

namespace ui {

// Modpack install wizard: left sidebar (step list, ~30%) + right
// QStackedWidget content + Cancel/Back/Next navigation.
//
// Steps: Intro (pack info), Paths (new-instance dirs, skipped in append
// mode), Choices (choice groups), INI Tweaks, Downloads, Run Tools,
// Patches (binary-patch consent), Finishing (apply checklist), End
// (author closing message).
//
// Choice selections, INI toggles and patch consent live in the wizard so
// they persist while the user navigates back and forth.
class ModpackInstallWizard : public QDialog {
  Q_OBJECT
public:
  enum class Mode { Append, CreateNew };
  enum class Step {
    Intro,
    Paths,
    Choices,
    IniTweaks,
    Downloads,
    RunTools,
    Patches,
    Finishing,
    End,
  };

  // Call before creating or switching instances for either import path.
  [[nodiscard]] static bool preflight_downloads(const engine::gmmpack::Gmmpack &pack,
                                                QWidget *parent);

  ModpackInstallWizard(engine::gmmpack::Gmmpack pack, Mode mode,
                       QWidget *parent = nullptr);
  ~ModpackInstallWizard() override;

  [[nodiscard]] const engine::gmmpack::Gmmpack &pack() const { return pack_; }
  [[nodiscard]] Mode mode() const { return mode_; }

  // Step state, persisted across navigation.
  [[nodiscard]] QMap<QString, QStringList> choice_selections() const {
    return choice_selections_;
  }
  [[nodiscard]] QMap<QString, bool> ini_enabled() const { return ini_enabled_; }
  [[nodiscard]] QMap<QString, bool> patch_allowed() const { return patch_allowed_; }
  [[nodiscard]] QMap<QString, QString> download_status() const {
    return download_status_;
  }
  [[nodiscard]] QString instance_root() const;
  [[nodiscard]] QString mods_dir() const;
  [[nodiscard]] QString downloads_dir() const;
  [[nodiscard]] QString profile_path() const;

  // Seed the Paths step. Append mode skips that step entirely, so without this
  // an append has no instance to install into and its downloads land in the
  // process's working directory. Empty arguments leave a field alone, so the
  // user can still Browse over whatever was seeded.
  void set_paths(const QString &instance_root, const QString &mods_dir,
                 const QString &downloads_dir, const QString &profile_path);

  // Provided separately by the instance chooser, never by editable path fields.
  void set_ini_profile(const std::filesystem::path &directory);

private:
  struct StepState {
    Step id;
    QString title;
    bool skipped = false;
    bool visited = false;
  };

  void build_steps();
  void build_pages();
  void go_to(int index);
  void on_next();
  void on_back();
  void on_cancel();
  void on_step_clicked(QListWidgetItem *item);
  void refresh_chrome();
  static QString step_title(Step step);

  // Page builders (one per step, in step order).
  QWidget *build_intro_page();
  QWidget *build_paths_page();
  QWidget *build_choices_page();
  QWidget *build_ini_page();
  QWidget *build_downloads_page();
  QWidget *build_run_tools_page();
  QWidget *build_patches_page();
  QWidget *build_finishing_page();
  QWidget *build_end_page();

  // Per-page refresh / enter hooks.
  void on_page_entered(int index);
  void refresh_downloads_ui();
  void refresh_next_enabled();
  [[nodiscard]] QString mod_display_name(const std::string &id) const;
  [[nodiscard]] bool verify_required_downloads();
  [[nodiscard]] bool downloads_complete() const;
  [[nodiscard]] bool choices_complete() const;

private slots:
  void on_browse_path(QLineEdit *edit);
  void on_choice_toggled();
  void on_ini_toggled();
  void on_download_one();
  void on_download_start_all();
  void on_download_open_browser();
  void on_download_verify();
  void on_download_skip_optional();
  void on_download_extract();
  void extract_bundled_mod(const QString &mod_id);
  void on_fetch_progress(const QString &mod_id, int64_t downloaded, int64_t total);
  void on_fetch_meta(const QString &mod_id, const QString &archive_name,
                     const QString &display_name);
  void on_fetch_done(const QString &mod_id, bool ok, const QString &archive_path,
                     const QString &error);
  void on_patch_allow_all();
  void on_patch_deny_all();
  void on_patch_cell_changed(int row, int column);

private:
  engine::gmmpack::Gmmpack pack_;
  Mode mode_ = Mode::Append;
  std::vector<StepState> steps_;
  int current_ = 0;

  QListWidget *sidebar_     = nullptr;
  QStackedWidget *stack_    = nullptr;
  QPushButton *back_button_ = nullptr;
  QPushButton *next_button_ = nullptr;

  // Step 2: paths.
  QLineEdit *instance_root_edit_ = nullptr;
  QLineEdit *mods_dir_edit_      = nullptr;
  QLineEdit *downloads_dir_edit_ = nullptr;
  QLineEdit *profile_path_edit_  = nullptr;

  // Steps 3/4/5/7: persisted user decisions.
  QMap<QString, QStringList> choice_selections_;  // group id -> mod ids
  QMap<QString, bool> ini_enabled_;  // normalized target::tweak id -> enabled
  struct IniRow {
    QCheckBox *save = nullptr;
    QLabel *status = nullptr;
    std::vector<QCheckBox *> tweaks;
    std::optional<engine::modpack::ProfileIni> preview;
  };
  std::vector<IniRow> ini_rows_;  // parallel to pack_.ini_edits
  QPushButton *save_ini_only_ = nullptr;
  bool save_selected_inis();
  QMap<QString, QString>
      download_status_;  // mod id -> pending|downloading|downloaded|failed|skipped
  QMap<QString, bool> patch_allowed_;  // patch key -> allowed

  // Step 5 widgets (refreshed live).
  QProgressBar *downloads_bar_      = nullptr;
  QTableWidget *downloads_table_    = nullptr;
  QPushButton *downloads_start_all_ = nullptr;
  QLabel *downloads_hint_           = nullptr;

  // Step 5 real download pipeline: one in-flight fetch at a time, driven
  // in phase order from download_queue_. The fetch itself runs on
  // fetch_thread_ through the Source::Registry providers (the same
  // Interface the main-window pipeline uses); progress/completion come
  // back via queued invokes into the on_fetch_* slots.
  QThread *fetch_thread_ = nullptr;
  std::deque<QString> download_queue_;
  QString active_download_id_;
  std::atomic_bool fetch_cancel_{false};
  QMap<QString, QString> download_error_;    // mod id -> failure reason
  QMap<QString, double> download_fraction_;  // mod id -> 0..1 live progress
  QMap<QString, QString> download_archive_;  // mod id -> fetched file path

  // Phase-ordered mod ids (phase asc, manifest order within a phase).
  [[nodiscard]] std::vector<QString> ordered_download_ids() const;
  // Route one pack mod through the download router (premium-vs-free and
  // browser/external-client splits). Queued for Auto, browser affordance
  // otherwise.
  void pump_download_queue();
  void start_fetch(const QString &mod_id);

  // Step 6 widgets.
  QTableWidget *tools_table_ = nullptr;
  QLabel *tools_status_      = nullptr;

  // Preview choices are keyed by mod and target path.
  QTableWidget *patches_table_ = nullptr;
  std::vector<engine::gmmpack::PatchChain> patch_chains_;
  QString patch_plan_error_;
  void rebuild_patch_plan();

  // Step 8 widgets.
  QTableWidget *finishing_table_ = nullptr;
};

}  // namespace ui
