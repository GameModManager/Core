#include "plugin_v3_dialog.h"

#include <QCheckBox>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QScrollArea>
#include <QSplitter>
#include <QStackedWidget>
#include <QVBoxLayout>

#include <uibase/iplugin.h>
#include <uibase/pluginsetting.h>

namespace ui {

namespace {

QLabel *wrapped(const QString &text, QWidget *parent) {
  auto *label = new QLabel(text, parent);
  label->setWordWrap(true);
  label->setTextFormat(Qt::PlainText);  // plugin-supplied
  return label;
}

QWidget *page(plugin_v3::Host &host, MOBase::IPlugin *plugin, QWidget *parent) {
  auto *content = new QWidget(parent);
  auto *form    = new QFormLayout(content);
  form->addRow(wrapped(QObject::tr("%1 %2 by %3")
                           .arg(plugin->localizedName(),
                                plugin->version().canonicalString(), plugin->author()),
                       content));
  form->addRow(wrapped(plugin->description(), content));

  auto *enabled = new QCheckBox(QObject::tr("Enabled"), content);
  enabled->setChecked(host.organizer.enabled(*plugin));
  auto *problems = wrapped(host.problems(*plugin).join(u'\n'), content);
  QObject::connect(enabled, &QCheckBox::toggled, content,
                   [&host, plugin, problems](bool on) {
                     host.organizer.setEnabled(*plugin, on);
                     problems->setText(host.problems(*plugin).join(u'\n'));
                   });
  form->addRow(enabled);
  form->addRow(problems);

  const QString name = plugin->name();
  for (const auto &setting : plugin->settings()) {
    const QString key    = setting.key;
    const QVariant value = host.organizer.pluginSetting(name, key);
    QWidget *editor      = nullptr;
    if (setting.defaultValue.metaType().id() == QMetaType::Bool) {
      auto *box = new QCheckBox(content);
      box->setChecked(value.toBool());
      QObject::connect(box, &QCheckBox::toggled, content, [&host, name, key](bool on) {
        host.organizer.setPluginSetting(name, key, on);
      });
      editor = box;
    } else {
      auto *edit = new QLineEdit(value.toString(), content);
      const auto type = setting.defaultValue.metaType();
      QObject::connect(edit, &QLineEdit::editingFinished, content,
                       [&host, name, key, edit, type]() {
                         QVariant typed(edit->text());
                         if (type.isValid() && !typed.convert(type)) {
                           // Not a number where one belongs: keep the old value.
                           edit->setText(host.organizer.pluginSetting(name, key).toString());
                           return;
                         }
                         host.organizer.setPluginSetting(name, key, typed);
                       });
      editor = edit;
    }
    editor->setToolTip(setting.description);
    form->addRow(key, editor);
  }

  auto *scroll = new QScrollArea(parent);
  scroll->setWidgetResizable(true);
  scroll->setWidget(content);
  return scroll;
}

}  // namespace

PluginV3Dialog::PluginV3Dialog(plugin_v3::Host &host, QWidget *parent)
    : QDialog(parent) {
  setWindowTitle(tr("Plugins"));
  resize(720, 480);
  auto *layout = new QVBoxLayout(this);
  auto *split  = new QSplitter(this);
  auto *list   = new QListWidget(split);
  auto *pages  = new QStackedWidget(split);
  split->setStretchFactor(1, 1);
  for (auto *plugin : host.plugins()) {
    list->addItem(plugin->localizedName());
    pages->addWidget(page(host, plugin, pages));
  }
  connect(list, &QListWidget::currentRowChanged, pages, &QStackedWidget::setCurrentIndex);
  list->setCurrentRow(0);
  layout->addWidget(split);
  auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close, this);
  connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
  layout->addWidget(buttons);
}

}  // namespace ui
