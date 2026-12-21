#include "ui/game_selection/game_selection_widget.h"

#include <algorithm>

#include <QDialog>
#include <QDialogButtonBox>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QScrollArea>
#include <QVBoxLayout>

#include "engine/instance/instance_utils.h"
#include "engine/util/fs_utils.h"
#include "ui/theme/icon_manager.h"
#include "ui/widgets/game_icon_cache.h"

namespace ui {

// -- Icon resolution --

QIcon GameSelectionWidget::resolve_icon(const GameEntry &entry) {
  // Game icons are a logical key too: a theme can ship themes/<theme>/icons/
  // <game_id>.png, and IconManager falls back to system/base pack before the
  // generated letter avatar here.
  QIcon icon = engine::IconManager::instance().resolve_icon(
      QString::fromStdString(entry.game_id));
  if (!icon.isNull())
    return icon;
  // Declared icon from the global cache (async fetch if missing), else the
  // letter avatar.
  return GameIconCache::instance().icon_for(QString::fromStdString(entry.game_id),
                                            QString::fromStdString(entry.display_name),
                                            64);
}

QIcon GameSelectionWidget::resolve_icon_public(const GameEntry &entry) {
  return resolve_icon(entry);
}

// -- Instance name prompt (Workspace-4fu) --

std::string prompt_instance_name(QWidget *parent, const QString &game_name) {
  const auto existing = engine::scan_instances();

  QDialog dialog(parent);
  dialog.setWindowTitle(QObject::tr("Instance Name"));
  auto *layout = new QVBoxLayout(&dialog);

  layout->addWidget(new QLabel(QObject::tr("Instance name:"), &dialog));

  auto *input = new QLineEdit(
      QString::fromStdString(engine::sanitize_directory_name(game_name.toStdString())),
      &dialog);
  layout->addWidget(input);

  // Live validation message (Workspace-y9c); hidden while the name is valid.
  auto *error = new QLabel(&dialog);
  error->setStyleSheet(QStringLiteral("color: red;"));
  error->setWordWrap(true);
  error->hide();
  layout->addWidget(error);

  auto *buttons =
      new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
  layout->addWidget(buttons);

  const QString bad_chars = QStringLiteral("\\/:*?\"<>|");
  std::string result;

  // Real-time validation (Workspace-y9c): red border + message below the
  // input while the name is illegal, OK disabled until it passes.
  auto validate = [&](const QString &text) {
    QString problem;
    const QString trimmed = text.trimmed();
    if (trimmed.isEmpty()) {
      problem = QObject::tr("Instance name cannot be empty.");
    } else if (trimmed == QLatin1String(".") || trimmed == QLatin1String("..")) {
      problem = QObject::tr("\"%1\" is a reserved name.").arg(trimmed);
    } else {
      QString found;
      bool has_control = false;
      for (const QChar c : trimmed) {
        if (c.unicode() < 32) {
          has_control = true;
        } else if (bad_chars.contains(c) && !found.contains(c)) {
          found += c;
        }
      }
      if (!found.isEmpty()) {
        for (int i = found.size() - 1; i > 0; --i)
          found.insert(i, QLatin1Char(' '));
      }
      if (!found.isEmpty() || has_control) {
        if (has_control) {
          if (!found.isEmpty())
            found += QLatin1Char(' ');
          found += QObject::tr("control characters");
        }
        problem = QObject::tr("You cannot use these characters: %1").arg(found);
      }
    }
    const bool valid = problem.isEmpty();
    input->setStyleSheet(valid ? QString()
                               : QStringLiteral("QLineEdit { border: "
                                                "2px solid red; }"));
    error->setText(problem);
    error->setVisible(!valid);
    buttons->button(QDialogButtonBox::Ok)->setEnabled(valid);
  };
  QObject::connect(input, &QLineEdit::textChanged, &dialog, validate);
  validate(input->text());

  // Same sanitize + uniqueness gate as before, but reported inline instead
  // of via a modal warning box so the dialog stays open.
  QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, [&]() {
    const std::string sanitized =
        engine::sanitize_directory_name(input->text().toStdString());
    if (sanitized.empty()) {
      error->setText(QObject::tr("Please enter a valid name."));
      error->setVisible(true);
      return;
    }
    if (std::find(existing.begin(), existing.end(), sanitized) != existing.end()) {
      error->setText(QObject::tr("An instance named \"%1\" already exists.")
                         .arg(QString::fromStdString(sanitized)));
      error->setVisible(true);
      return;
    }
    result = sanitized;
    dialog.accept();
  });
  QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);

  dialog.exec();
  return result;
}

// -- GameSelectionWidget --

GameSelectionWidget::GameSelectionWidget(QWidget *parent) : QWidget(parent) {
  auto *outer = new QVBoxLayout(this);
  outer->setContentsMargins(40, 30, 40, 30);
  outer->setSpacing(12);

  // -- Header --
  auto *title      = new QLabel(tr("Create an instance"));
  QFont title_font = title->font();
  title_font.setPointSize(18);
  title_font.setBold(true);
  title->setFont(title_font);
  title->setAlignment(Qt::AlignCenter);
  outer->addWidget(title);

  auto *subtitle = new QLabel(tr("Select a game to manage"));
  subtitle->setObjectName("gameSelectionSubtitle");
  QFont sub_font = subtitle->font();
  sub_font.setPointSize(11);
  sub_font.setItalic(true);
  subtitle->setFont(sub_font);
  subtitle->setAlignment(Qt::AlignCenter);
  outer->addWidget(subtitle);

  // Divider between header area and list (Workspace-4fu).
  auto *divider = new QFrame();
  divider->setFrameShape(QFrame::HLine);
  divider->setFrameShadow(QFrame::Sunken);
  outer->addWidget(divider);

  // -- Filter bar --
  filter_ = new LineEditClear(this);
  filter_->setPlaceholderText(tr("Filter..."));
  outer->addWidget(filter_);
  connect(filter_, &QLineEdit::textChanged, this, &GameSelectionWidget::apply_filter);

  // -- Scrollable game list --
  auto *scroll = new QScrollArea(this);
  scroll->setWidgetResizable(true);
  scroll->setFrameShape(QFrame::StyledPanel);
  scroll->setFrameShadow(QFrame::Sunken);
  scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
  scroll->setStyleSheet("QScrollArea { background: palette(base); }");

  list_ = new QWidget();
  scroll->setWidget(list_);

  status_ = new QLabel(this);
  status_->setAlignment(Qt::AlignCenter);
  status_->setObjectName("gameSelectionNoMatch");
  status_->hide();

  outer->addWidget(scroll, 1);
  outer->addWidget(status_);

  // Swap an async-downloaded icon into its matching card(s) when it lands
  connect(&GameIconCache::instance(), &GameIconCache::icon_ready, this,
          &GameSelectionWidget::on_icon_ready);
}

void GameSelectionWidget::on_icon_ready(const QString &game_id) {
  std::string gid = game_id.toStdString();
  for (auto &card : cards_) {
    if (card && card->entry().game_id == gid) {
      card->set_icon(resolve_icon(card->entry()));
    }
  }
}

void GameSelectionWidget::apply_filter(const QString &text) {
  const QString needle = text.trimmed();
  bool any_visible     = false;
  bool available_visible   = false;
  bool unavailable_visible = false;
  for (auto &card : cards_) {
    if (!card)
      continue;
    const bool match =
        needle.isEmpty() || QString::fromStdString(card->entry().display_name)
                                .contains(needle, Qt::CaseInsensitive);
    card->setVisible(match);
    any_visible = any_visible || match;
    if (card->entry().installed)
      available_visible = available_visible || match;
    else
      unavailable_visible = unavailable_visible || match;
  }
  if (list_divider_)
    list_divider_->setVisible(available_visible && unavailable_visible);
  status_->setVisible(!any_visible);
  if (!any_visible) {
    status_->setText(tr("No games match \"%1\"").arg(needle));
  }
}

void GameSelectionWidget::set_games(const std::vector<GameEntry> &installed,
                                    const std::vector<GameEntry> &available) {
  // Cards are rebuilt below; drop the old QPointers and the old rows.
  cards_.clear();
  list_divider_ = nullptr;
  if (auto *old_layout = list_->layout()) {
    while (auto *item = old_layout->takeAt(0)) {
      if (item->widget())
        item->widget()->deleteLater();
      delete item;
    }
    delete old_layout;
  }

  // Detected games and Generic Instance are immediately available, so keep
  // them above the divider. Registered games without a detected install stay
  // below it as the unavailable choices.
  std::vector<GameEntry> available_games = installed;
  std::vector<GameEntry> unavailable_games = available;
  auto by_name = [](const GameEntry &a, const GameEntry &b) {
    return QString::fromStdString(a.display_name)
               .compare(QString::fromStdString(b.display_name), Qt::CaseInsensitive) <
           0;
  };
  std::sort(available_games.begin(), available_games.end(), by_name);
  std::sort(unavailable_games.begin(), unavailable_games.end(), by_name);

  auto *list_layout = new QVBoxLayout(list_);
  list_layout->setContentsMargins(0, 0, 0, 0);
  list_layout->setSpacing(2);
  auto add_card = [&](const GameEntry &entry) {
    auto *card = new GameCard(entry, list_);
    if (entry.game_id == "generic") {
      card->setProperty("isGeneric", true);
    }
    card->set_icon(resolve_icon(entry));
    cards_.push_back(card);
    connect(card, &GameCard::clicked, this, &GameSelectionWidget::game_selected);
    list_layout->addWidget(card);
  };
  for (const auto &entry : available_games)
    add_card(entry);

  GameEntry generic;
  generic.game_id      = "generic";
  generic.installed    = true;  // always shown in the available section
  generic.display_name = "Generic Instance";
  add_card(generic);

  if (!unavailable_games.empty()) {
    list_divider_ = new QFrame(list_);
    list_divider_->setFrameShape(QFrame::HLine);
    list_divider_->setFrameShadow(QFrame::Sunken);
    list_layout->addWidget(list_divider_);
  }
  for (const auto &entry : unavailable_games)
    add_card(entry);
  list_layout->addStretch(1);

  apply_filter(filter_->text());
}

}  // namespace ui
