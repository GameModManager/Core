#include "ui/widgets/main_toolbar.h"

#include "ui/theme/icon_manager.h"

#include <QFrame>
#include <QBoxLayout>
#include <QIcon>
#include <QMenu>
#include <QStyle>

namespace ui {

MainToolbar::MainToolbar(QWidget *parent) : QWidget(parent) {
  setWhatsThis(
      tr("The toolbar. Its buttons apply to the whole instance; the ones on the "
         "right are shortcuts to the executables you have set up."));

  auto *instances_btn = add_gmm_button("Switch Instance", "computer");
  auto *settings_btn  = add_gmm_button("Settings", "preferences-system");

  // Check for Nexus mod updates. This is reachability, not a new feature: the
  // sweep already existed and was proven, reachable only from the mod list
  // context menu (mod_context_menu.cpp add_global_actions). A user who never
  // right-clicks the mod list never sees the feature exists.
  //
  // MO2 does NOT have this on its toolbar, and the code comment must not imply
  // it does: the MO2 toolbar button is actionUpdate, "&Update Mod
  // Organizer", which runs startMOUpdate() - the APPLICATION updater, a
  // different feature gated on settings().checkForUpdates()
  // (references/modorganizer/src/mainwindow.ui:1799-1815, mainwindow.cpp:2964
  // -2968, 2985-2987). MO2's mod-update check is only the mod list context
  // menu (modlistcontextmenu.cpp:95) and the after-install hook
  // (mainwindow.cpp:2473) - both of which we already have. This button is our
  // own fix for our own discoverability gap, not a parity row.
  //
  // It stays a button and not a timer, for the reason the sweep has: the
  // sources meter their requests hard and ban clients that keep exceeding
  // their limits.
  auto *check_updates_btn =
      add_gmm_button("Check every mod for updates", "update-available");

  connect(settings_btn, &QToolButton::clicked, this, &MainToolbar::settings_clicked);
  connect(instances_btn, &QToolButton::clicked, this, &MainToolbar::instances_clicked);
  connect(check_updates_btn, &QToolButton::clicked, this,
          &MainToolbar::check_updates_clicked);

  separator_ = new QFrame();
  separator_->setFrameShape(QFrame::VLine);
  separator_->setFrameShadow(QFrame::Sunken);

  layout_ = new QBoxLayout(QBoxLayout::LeftToRight, this);
  layout_->setContentsMargins(4, 2, 4, 2);
  layout_->setSpacing(2);

  for (auto *btn : gmm_buttons_) {
    btn->setToolButtonStyle(Qt::ToolButtonIconOnly);
    layout_->addWidget(btn);
  }

  layout_->addStretch(1);

  layout_->addWidget(separator_);

  for (auto *btn : exec_buttons_) {
    btn->setToolButtonStyle(Qt::ToolButtonIconOnly);
    layout_->addWidget(btn);
  }
}

void MainToolbar::set_vertical(bool vertical) {
  if (vertical_ == vertical)
    return;
  vertical_ = vertical;

  layout_->setDirection(vertical_ ? QBoxLayout::TopToBottom : QBoxLayout::LeftToRight);
  separator_->setFrameShape(vertical_ ? QFrame::HLine : QFrame::VLine);

  if (vertical_) {
    setMinimumWidth(32);
    setMinimumHeight(0);
  } else {
    setMinimumHeight(32);
    setMinimumWidth(0);
  }
}

void MainToolbar::set_icon_size(int size) {
  current_icon_size_ = size;
  for (auto *btn : gmm_buttons_)
    btn->setIconSize(QSize(size, size));
  for (auto *btn : exec_buttons_)
    btn->setIconSize(QSize(size, size));
}

void MainToolbar::set_tool_button_style(Qt::ToolButtonStyle style) {
  current_tool_button_style_ = style;
  for (auto *btn : gmm_buttons_)
    btn->setToolButtonStyle(style);
  for (auto *btn : exec_buttons_)
    btn->setToolButtonStyle(style);
}

QToolButton *MainToolbar::add_gmm_button(const QString &tooltip,
                                         const QString &icon_name) {
  auto *btn = new QToolButton(this);
  btn->setText(tooltip);
  btn->setToolTip(tooltip);
  btn->setIcon(
      engine::IconManager::instance().resolve_icon(icon_name, QStyle::SP_ComputerIcon));
  btn->setProperty("gmm_icon_name", icon_name);
  btn->setAutoRaise(true);
  btn->setIconSize(QSize(current_icon_size_, current_icon_size_));
  btn->setToolButtonStyle(current_tool_button_style_);
  gmm_buttons_.append(btn);
  return btn;
}

void MainToolbar::reapply_icons() {
  for (auto *btn : gmm_buttons_) {
    if (btn == instance_options_button_)
      continue;
    const QString name = btn->property("gmm_icon_name").toString();
    if (name.isEmpty())
      continue;
    btn->setIcon(
        engine::IconManager::instance().resolve_icon(name, QStyle::SP_ComputerIcon));
  }
  if (instance_options_button_) {
    instance_options_button_->setIcon(engine::IconManager::instance().resolve_icon(
        "proton", QStyle::SP_ComputerIcon));
  }
}

QToolButton *MainToolbar::add_instance_options_button(const QIcon &icon) {
  instance_options_button_ = new QToolButton(this);
  instance_options_button_->setText(tr("Instance Options"));
  instance_options_button_->setToolTip(tr("Instance Options"));
  instance_options_button_->setIcon(icon);
  instance_options_button_->setAutoRaise(true);
  instance_options_button_->setIconSize(QSize(current_icon_size_, current_icon_size_));
  instance_options_button_->setToolButtonStyle(current_tool_button_style_);
  // A split button: the body opens the Instance Options panel, the side arrow
  // opens the dropdown menu. MenuButtonPopup is the only mode that keeps both
  // halves alive - "In this mode the tool button displays a special arrow to
  // indicate that a menu is present. The menu is displayed when the arrow part
  // of the button is pressed" (Qt 6 QToolButton::ToolButtonPopupMode). The two
  // neighbouring modes both lose one half: InstantPopup documents that "the
  // button's own action is NOT triggered" (so a body click stops opening the
  // panel) and DelayedPopup needs a press-and-hold for the menu. Set once, here,
  // and never switched afterwards: the body half has to work before the menu is
  // ever attached too.
  instance_options_button_->setPopupMode(QToolButton::MenuButtonPopup);
  gmm_buttons_.append(instance_options_button_);

  // Belongs with the settings buttons on the left, not the exec shortcuts.
  // Second slot: after Switch Instance, before Settings.
  if (layout_) {
    layout_->insertWidget(1, instance_options_button_);
  }

  connect(instance_options_button_, &QToolButton::clicked, this,
          &MainToolbar::instance_options_clicked);
  return instance_options_button_;
}

void MainToolbar::set_instance_options_menu(QMenu *menu) {
  if (!instance_options_button_)
    return;
  // Attaching the menu does not change the popup mode: the arrow opens the
  // menu, the body still opens the panel. MO2's setupActionMenu
  // (mainwindow.cpp:746-753) does convert four toolbar buttons to InstantPopup,
  // but none of them (Browse Mod Page, Tools, Help, Endorse MO) has a second
  // body action to preserve - their menu IS the button. Ours has both, so
  // InstantPopup would silently kill the panel entry point.
  instance_options_button_->setMenu(menu);
}

QToolButton *MainToolbar::add_exec_button(const QString &tooltip, const QIcon &icon) {
  auto *btn = new QToolButton(this);
  btn->setText(tooltip);
  btn->setToolTip(tooltip);
  btn->setIcon(icon);
  btn->setAutoRaise(true);
  btn->setIconSize(QSize(current_icon_size_, current_icon_size_));
  btn->setToolButtonStyle(current_tool_button_style_);
  exec_buttons_.append(btn);
  layout_->addWidget(btn);

  // Right-click context menu to remove the shortcut. MO2 names the action it
  // is about to remove in the entry itself
  // (MainWindow::toolBar_customContextMenuRequested,
  // mainwindow.cpp:3788-3795: "Remove '%1' from the toolbar"), so a
  // right-click on a toolbar with several pinned executables says which one
  // goes. The bare "Remove shortcut" said nothing.
  btn->setContextMenuPolicy(Qt::CustomContextMenu);
  const QString label = tooltip;
  connect(btn, &QWidget::customContextMenuRequested, this,
          [this, btn, label](const QPoint &pos) {
            Q_UNUSED(pos);
            QMenu menu;
            auto *remove =
                menu.addAction(tr("Remove '%1' from the toolbar").arg(label));
            if (menu.exec(btn->mapToGlobal(QPoint(0, btn->height()))) != remove)
              return;
            QString path = btn->property("exec_path").toString();
            remove_exec_button(btn);
            if (!path.isEmpty()) {
              emit shortcut_removed(path);
            }
          });

  return btn;
}

QList<ExecShortcut> MainToolbar::exec_shortcuts() const {
  QList<ExecShortcut> out;
  out.reserve(exec_buttons_.size());
  for (const auto *btn : exec_buttons_) {
    out.append(ExecShortcut{btn->property("exec_path").toString(), btn->toolTip(),
                            btn->icon()});
  }
  return out;
}

void MainToolbar::remove_exec_button(QToolButton *btn) {
  if (!btn)
    return;
  exec_buttons_.removeOne(btn);
  layout_->removeWidget(btn);
  btn->deleteLater();
}

void MainToolbar::clear_exec_buttons() {
  while (!exec_buttons_.isEmpty()) {
    auto *btn = exec_buttons_.takeFirst();
    layout_->removeWidget(btn);
    btn->deleteLater();
  }
}

}  // namespace ui
