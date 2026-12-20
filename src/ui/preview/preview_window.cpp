#include "ui/preview/preview_window.h"
#include "engine/log/logger.h"
#include "engine/plugin_host/python_loader.h"
#include "ui/preview/preview_registry.h"
#include "ui/preview/preview_widget.h"
#include "ui/settings/settings.h"

#include <QApplication>
#include <QColor>
#include <QFile>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QImage>
#include <QKeyEvent>
#include <QListWidget>
#include <QPainter>
#include <QPainterPath>
#include <QPalette>
#include <QPushButton>
#include <QResizeEvent>
#include <QScrollArea>
#include <QShowEvent>
#include <QSlider>
#include <QStackedWidget>
#include <QTextBrowser>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>
#include <filesystem>

#include "engine/game/registry/game_features/game_feature.h"
#include "engine/game/registry/game_features/game_feature_registry.h"

namespace ui::preview {

// ---------------------------------------------------------------------------
// SpeedSlider + SpeedTickStrip - slider with snap values and a tick strip
// below it that draws vertical sticks and labels aligned to the groove.
// ---------------------------------------------------------------------------

static constexpr int kSnapValues[]  = {25, 50, 75, 100, 150, 200, 300, 400};
static constexpr int kSnapThreshold = 5;

SpeedSlider::SpeedSlider(QWidget *parent) : QSlider(Qt::Horizontal, parent) {
  setRange(25, 400);
  setValue(100);
  setToolTip(tr("Playback speed: 0.25x to 4.0x (drag near a tick to snap)"));
}

// ---------------------------------------------------------------------------
// SpeedTickStrip
// ---------------------------------------------------------------------------

SpeedTickStrip::SpeedTickStrip(QWidget *parent) : QWidget(parent) {
  setFixedHeight(22);
  setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
}

QSize SpeedTickStrip::sizeHint() const {
  return QSize(100, 22);
}

int SpeedTickStrip::valueToPixel(int val) const {
  double ratio = static_cast<double>(val - 25) / static_cast<double>(400 - 25);
  int margin   = 6;
  int w        = width() - margin * 2;
  if (w <= 0)
    return margin;
  return margin + static_cast<int>(ratio * w);
}

QString SpeedTickStrip::labelForValue(int val) const {
  switch (val) {
  case 25:
    return QStringLiteral("0.25x");
  case 50:
    return QStringLiteral("0.5x");
  case 75:
    return QStringLiteral("0.75x");
  case 100:
    return QStringLiteral("1x");
  case 150:
    return QStringLiteral("1.5x");
  case 200:
    return QStringLiteral("2x");
  case 300:
    return QStringLiteral("3x");
  case 400:
    return QStringLiteral("4x");
  default:
    return QString::number(val / 100.0, 'g', 3) + QStringLiteral("x");
  }
}

void SpeedTickStrip::paintEvent(QPaintEvent * /*event*/) {
  QPainter p(this);
  p.setRenderHint(QPainter::Antialiasing, true);

  QFont f = p.font();
  f.setPointSizeF(f.pointSizeF() * 0.72);
  p.setFont(f);
  QFontMetrics fm(f);

  const QColor tick_color = palette().color(QPalette::Mid);
  const QColor text_color = palette().color(QPalette::Text);

  const int tick_top = 0;
  const int tick_bot = 7;
  const int label_y  = tick_bot + 1;
  const int label_h  = height() - label_y;

  for (int val : kSnapValues) {
    int x = valueToPixel(val);

    p.setPen(QPen(tick_color, 1));
    p.drawLine(x, tick_top, x, tick_bot);

    // Only label key values: 0.25x (left), 1x (middle), 4x (right).
    // Intermediate snap positions still have ticks for snapping but no text.
    if (val == 25 || val == 100 || val == 400) {
      QString label = labelForValue(val);
      int tw        = fm.horizontalAdvance(label);
      int lx        = x - tw / 2;
      lx            = std::clamp(lx, 0, std::max(0, width() - tw));
      p.setPen(text_color);
      p.drawText(QRect(lx, label_y, tw, label_h), Qt::AlignHCenter | Qt::AlignTop,
                 label);
    }
  }
}

// ---------------------------------------------------------------------------
// DebugImageLabel - QLabel subclass that draws bounding-box overlays for ANM2
// sprite diagnostics.  The three boxes show:
//   Red   = actual pixmap bounds (what's being painted)
//   Green = logical ANM2 canvas size (from the parser)
// Toggle with F12 (handled in PreviewWindow::keyPressEvent).
// ---------------------------------------------------------------------------

class DebugImageLabel : public QLabel {
public:
  using QLabel::QLabel;

  void set_canvas_size(const QSize &s) { canvas_size_ = s; }

  void set_overlay_enabled(bool enabled) {
    overlay_enabled_ = enabled;
    update();
  }

  [[nodiscard]] bool overlay_enabled() const { return overlay_enabled_; }

  // Transparency checkerboard tile painted behind the pixmap. A null pixmap
  // disables the grid. Painted here (before QLabel draws the pixmap) so the
  // grid cannot be covered by an opaque label background.
  void set_checker_tile(const QPixmap &tile) {
    checker_tile_ = tile;
    update();
  }

protected:
  void paintEvent(QPaintEvent *event) override {
    if (!checker_tile_.isNull()) {
      QPainter p(this);
      p.fillRect(rect(), QBrush(checker_tile_));
    }
    QLabel::paintEvent(event);
    if (!overlay_enabled_)
      return;

    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, false);

    // Red dashed box around the pixmap
    if (!pixmap().isNull()) {
      QRect pixmap_rect = pixmap().rect();
      p.setPen(QPen(Qt::red, 2, Qt::DashLine));
      p.drawRect(pixmap_rect);
    }

    // Green dashed box around the logical ANM2 canvas size
    if (canvas_size_.isValid()) {
      p.setPen(QPen(Qt::green, 2, Qt::DashLine));
      p.drawRect(QRect(QPoint(0, 0), canvas_size_));
    }
  }

private:
  QSize canvas_size_;
  bool overlay_enabled_ = false;
  QPixmap checker_tile_;
};

namespace {

  bool has_extension(const QString &path, const QStringList &exts) {
    return exts.contains(QFileInfo(path).suffix().toLower());
  }

  const QStringList &image_extensions() {
    static const QStringList exts = {"png", "jpg", "jpeg", "webp", "bmp", "gif"};
    return exts;
  }

  const QStringList &animation_extensions() {
    static const QStringList exts = {"anm2"};
    return exts;
  }

  const QStringList &text_extensions() {
    static const QStringList exts = {"txt",  "ini", "cfg",  "log",
                                     "json", "xml", "meta", "md"};
    return exts;
  }

}  // namespace

bool PreviewWindow::supports(const QString &file_path) {
  return has_extension(file_path, image_extensions()) ||
         has_extension(file_path, animation_extensions()) ||
         has_extension(file_path, text_extensions()) ||
         ui::preview::Registry::instance().has_preview(file_path.toStdString());
}

void PreviewWindow::set_checkerboard_style(int style) {
  checkerboard_style_ = std::clamp(style, 0, 3);
  update_checkerboard_background();
}

void PreviewWindow::update_checkerboard_background() {
  if (checkerboard_style_ == 0) {
    // Off: solid flat color from the palette instead of transparent. The
    // solid tile paints behind the pixmap in DebugImageLabel::paintEvent;
    // the palette brushes below cover the viewport area around the label.
    const QColor solid = QApplication::palette().color(QPalette::Window);
    image_label_->set_checker_tile(checker_pixmap_for_style(CheckerboardStyle::Off));
    auto pal = default_label_palette_;
    pal.setBrush(QPalette::Base, QBrush(solid));
    pal.setBrush(QPalette::Window, QBrush(solid));
    image_label_->setPalette(pal);
    auto vpal = default_viewport_palette_;
    vpal.setBrush(QPalette::Base, QBrush(solid));
    vpal.setBrush(QPalette::Window, QBrush(solid));
    scroll_->viewport()->setPalette(vpal);
    return;
  }
  const bool show = image_has_alpha_;
  if (!show) {
    image_label_->set_checker_tile(QPixmap());
    image_label_->setPalette(default_label_palette_);
    scroll_->viewport()->setPalette(default_viewport_palette_);
    return;
  }
  const QPixmap tile =
      checker_pixmap_for_style(static_cast<CheckerboardStyle>(checkerboard_style_));
  // Painted by DebugImageLabel::paintEvent before the pixmap so transparent
  // pixels reveal the grid. The palette brushes below cover the viewport
  // area around the label; both widgets need autoFillBackground (enabled
  // once in the constructor) for palette brushes to paint.
  image_label_->set_checker_tile(tile);
  auto pal = default_label_palette_;
  pal.setBrush(QPalette::Base, QBrush(tile));
  pal.setBrush(QPalette::Window, QBrush(tile));
  image_label_->setPalette(pal);
  auto vpal = default_viewport_palette_;
  vpal.setBrush(QPalette::Base, QBrush(tile));
  vpal.setBrush(QPalette::Window, QBrush(tile));
  scroll_->viewport()->setPalette(vpal);
}

PreviewWindow::PreviewWindow(QWidget *parent) : QDialog(parent) {
  setWindowTitle(tr("Preview"));
  setMinimumSize(440, 380);
  resize(680, 520);

  auto *main_layout = new QVBoxLayout(this);

  // Filename label
  name_label_ = new QLabel(this);
  name_label_->setTextInteractionFlags(Qt::TextSelectableByMouse);
  main_layout->addWidget(name_label_);

  // Previous / Next variant buttons
  auto *nav_row = new QHBoxLayout;
  prev_button_  = new QPushButton(tr("Previous"), this);
  next_button_  = new QPushButton(tr("Next"), this);
  nav_row->addWidget(prev_button_);
  nav_row->addWidget(next_button_);
  nav_row->addStretch(1);
  main_layout->addLayout(nav_row);

  // Source / variant info
  source_label_ = new QLabel(this);
  source_label_->setTextInteractionFlags(Qt::TextSelectableByMouse);
  source_label_->setEnabled(false);
  main_layout->addWidget(source_label_);

  // Two-column content area: image/animation preview (left) + ANM2 controls
  // (right).  The controls widget is hidden for non-ANM2 files so the stack
  // gets the full width.
  auto *content_row = new QHBoxLayout;

  stack_ = new QStackedWidget(this);

  // Image page: scrollable image on a checkerboard background + zoom bar.
  image_page_        = new QWidget(this);
  auto *image_layout = new QVBoxLayout(image_page_);
  image_layout->setContentsMargins(0, 0, 0, 0);
  scroll_ = new QScrollArea(image_page_);
  scroll_->setWidgetResizable(true);
  scroll_->setAlignment(Qt::AlignCenter);
  image_label_ = new DebugImageLabel(scroll_);
  image_label_->setAlignment(Qt::AlignCenter);
  // Palette brushes only paint when autoFillBackground is set; without this
  // the checkerboard brush assigned in update_checkerboard_background() is
  // silently ignored and the background stays plain gray.
  image_label_->setAutoFillBackground(true);
  scroll_->viewport()->setAutoFillBackground(true);
  checkerboard_style_       = Settings::instance().checkerboard_style();
  default_label_palette_    = image_label_->palette();
  default_viewport_palette_ = scroll_->viewport()->palette();
  update_checkerboard_background();
  scroll_->setWidget(image_label_);
  image_layout->addWidget(scroll_);

  auto *zoom_bar        = new QHBoxLayout;
  auto *fit_button      = new QPushButton(tr("Fit"), image_page_);
  auto *zoom_out_button = new QPushButton("-", image_page_);
  auto *zoom_in_button  = new QPushButton("+", image_page_);
  zoom_label_           = new QLabel("100%", image_page_);
  zoom_bar->addWidget(fit_button);
  zoom_bar->addWidget(zoom_out_button);
  zoom_bar->addWidget(zoom_in_button);
  zoom_bar->addStretch(1);
  zoom_bar->addWidget(zoom_label_);
  image_layout->addLayout(zoom_bar);

  stack_->addWidget(image_page_);

  // Text page: read-only monospace view.
  text_view_ = new QTextBrowser(this);
  text_view_->setReadOnly(true);
  QFont mono = text_view_->font();
  mono.setFamily(QStringLiteral("monospace"));
  text_view_->setFont(mono);
  stack_->addWidget(text_view_);

  // Unsupported page.
  unsupported_label_ = new QLabel(tr("No preview available for this file type."), this);
  unsupported_label_->setAlignment(Qt::AlignCenter);
  unsupported_label_->setEnabled(false);
  stack_->addWidget(unsupported_label_);

  // Plugin-provided preview page (v2 IPluginPreview). A plugin returns a
  // QWidget* for a registered extension; we embed it here. Created empty and
  // populated on demand by load_plugin_preview().
  plugin_page_   = new QWidget(this);
  plugin_layout_ = new QVBoxLayout(plugin_page_);
  plugin_layout_->setContentsMargins(0, 0, 0, 0);
  stack_->addWidget(plugin_page_);

  content_row->addWidget(stack_, 2);

  // ANM2 controls panel (right column). Hidden for non-ANM2 files.
  build_anm2_controls();
  anm2_controls_->setVisible(false);
  content_row->addWidget(anm2_controls_, 1);

  main_layout->addLayout(content_row, 1);

  connect(fit_button, &QPushButton::clicked, this, &PreviewWindow::set_fit);
  connect(zoom_in_button, &QPushButton::clicked, this, [this]() {
    zoom_by(1.25);
  });
  connect(zoom_out_button, &QPushButton::clicked, this, [this]() {
    zoom_by(0.8);
  });
  connect(prev_button_, &QPushButton::clicked, this, [this]() {
    if (variant_ > 0)
      --variant_;
    reload();
  });
  connect(next_button_, &QPushButton::clicked, this, [this]() {
    if (variant_ + 1 < paths_.size())
      ++variant_;
    reload();
  });
  connect(&anm2_timer_, &QTimer::timeout, this, &PreviewWindow::on_anm2_frame_timeout);
}

void PreviewWindow::show_file(const QString &file_path,
                              const QStringList &provider_paths,
                              const QStringList &provider_names) {
  engine::Logger::instance().debug(
      "[PreviewWindow] show_file: file=" + file_path.toStdString() +
      " providers=" + std::to_string(provider_paths.size()));
  paths_.clear();
  names_.clear();
  paths_ << file_path;
  names_ << QString();
  // The primary copy is one of the providers, so its mod id is already in the
  // provider lists - recover it here, otherwise the first variant (the one
  // shown on open) is the one variant with no name in the label.
  for (int i = 0; i < provider_paths.size() && i < provider_names.size(); ++i) {
    if (provider_paths[i] == file_path) {
      names_[0] = provider_names[i];
      break;
    }
  }

  // Append any provider variants (skipping the primary, already first, and
  // entries without a resolvable on-disk copy).
  for (int i = 0; i < provider_paths.size(); ++i) {
    const auto &p = provider_paths[i];
    if (p.isEmpty() || p == file_path)
      continue;
    paths_ << p;
    names_ << (i < provider_names.size() ? provider_names[i] : QString());
  }

  variant_ = 0;
  zoom_    = 1.0;
  fit_     = true;
  // One preview session, one reference side: cleared here so the first
  // animation loaded fixes it for every variant (see parse_anm2_data).
  anm2_ref_side_ = 0;
  reload();
  show();
  raise();
  activateWindow();
}

void PreviewWindow::reload() {
  const int count = static_cast<int>(paths_.size());
  prev_button_->setEnabled(variant_ > 0);
  next_button_->setEnabled(variant_ + 1 < count);

  const QString &path = paths_[variant_];
  name_label_->setText(QFileInfo(path).fileName());
  // Every variant carries a mod name, the first one included, so the guard is
  // on an unknown name only - never on the variant index.
  const QString mod_name = variant_ < names_.size() ? names_[variant_] : QString();
  if (count > 1 && !mod_name.isEmpty()) {
    source_label_->setText(
        tr("Variant %1/%2 - %3").arg(variant_ + 1).arg(count).arg(mod_name));
    source_label_->setEnabled(true);
  } else if (count > 1) {
    source_label_->setText(tr("Variant %1/%2").arg(variant_ + 1).arg(count));
    source_label_->setEnabled(true);
  } else {
    source_label_->clear();
    source_label_->setEnabled(false);
  }

  zoom_label_->setText(QStringLiteral("100%"));
  anm2_timer_.stop();
  anm2_frames_.clear();
  anm2_delays_.clear();
  anm2_index_ = 0;
  anm2_states_.clear();
  anm2_state_renders_.clear();
  anm2_current_state_         = 0;
  anm2_playing_               = false;
  anm2_render_fn_             = nullptr;
  anm2_on_demand_canvas_w_    = 0;
  anm2_on_demand_canvas_h_    = 0;
  anm2_on_demand_fps_         = 0;
  anm2_on_demand_frame_count_ = 0;
  anm2_time_                  = 0.0f;
  if (anm2_play_btn_)
    anm2_play_btn_->setText(tr("Play"));
  // Hide ANM2 controls by default; load_anm2() will re-show them.
  if (anm2_controls_)
    anm2_controls_->setVisible(false);
  stack_->setVisible(true);
  engine::Logger::instance().debug("[PreviewWindow] reload: path=" +
                                   path.toStdString());
  engine::Logger::instance().debug(
      "[PreviewWindow] reload: trying load_plugin_preview...");
  // ANM2 files must use the host's load_anm2() path so the controls panel
  // (speed slider, play/pause, scrubber) drives the visible image_label_
  // animation. Plugin previews for ANM2 show their own internal widget which
  // is not connected to the host controls.
  if (!has_extension(path, animation_extensions()) && load_plugin_preview(path)) {
    engine::Logger::instance().debug(
        "[PreviewWindow] reload: load_plugin_preview SUCCEEDED");
    return;
  }
  engine::Logger::instance().debug("[PreviewWindow] reload: trying load_image...");
  if (load_image(path)) {
    engine::Logger::instance().debug("[PreviewWindow] reload: load_image SUCCEEDED");
    return;
  }
  engine::Logger::instance().debug("[PreviewWindow] reload: trying load_anm2...");
  if (load_anm2(path)) {
    engine::Logger::instance().debug("[PreviewWindow] reload: load_anm2 SUCCEEDED");
    return;
  }
  engine::Logger::instance().debug("[PreviewWindow] reload: trying load_text...");
  if (load_text(path)) {
    engine::Logger::instance().debug("[PreviewWindow] reload: load_text SUCCEEDED");
    return;
  }
  engine::Logger::instance().debug(
      "[PreviewWindow] reload: NO preview found, showing unsupported");
  show_unsupported();
}

bool PreviewWindow::load_image(const QString &path) {
  if (!has_extension(path, image_extensions()))
    return false;
  QImage img(path);
  if (img.isNull())
    return false;
  current_pixmap_  = QPixmap::fromImage(img);
  image_has_alpha_ = path_supports_transparency(path) && image_has_transparency(img);
  update_checkerboard_background();
  anm2_timer_.stop();
  anm2_frames_.clear();
  anm2_delays_.clear();
  anm2_index_ = 0;
  anm2_states_.clear();
  anm2_state_renders_.clear();
  anm2_ref_side_      = 0;
  anm2_current_state_ = 0;
  anm2_playing_       = false;
  if (anm2_play_btn_)
    anm2_play_btn_->setText(tr("Play"));
  if (anm2_controls_)
    anm2_controls_->setVisible(false);
  stack_->setVisible(true);
  stack_->setCurrentWidget(image_page_);
  apply_zoom();
  return true;
}

bool PreviewWindow::parse_anm2_data(const QString &path) {
  if (!has_extension(path, animation_extensions()))
    return false;

  auto feature = ::engine::Game::Features::Registry::instance()
                     .resolve_feature<::engine::AnimationParserFeature>(game_id_);
  if (!feature)
    return false;

  std::string base_dir =
      std::filesystem::path(path.toStdString()).parent_path().string();
  auto data = feature->parse(path.toStdString(), base_dir);
  if (!data || data->frames.empty())
    return false;

  anm2_states_.clear();

  // Helper lambda to convert a list of raw frames into QPixmaps.
  auto convert_frames =
      [&](const std::vector<::engine::AnimationParserFeature::Frame> &src, int cw,
          int ch) {
        AnimationState state;
        state.fps = data->fps;
        for (const auto &frame : src) {
          QImage canvas(cw, ch, QImage::Format_ARGB32_Premultiplied);
          canvas.fill(Qt::transparent);
          QPainter painter(&canvas);
          for (const auto &layer : frame.layers) {
            if (!valid_rgba_layer(layer.width, layer.height, layer.rgba_pixels.size()))
              continue;
            QImage sprite(layer.rgba_pixels.data(), layer.width, layer.height,
                          QImage::Format_RGBA8888);
            painter.drawImage(
                QPoint(static_cast<int>(layer.x), static_cast<int>(layer.y)), sprite);
          }
          painter.end();
          state.frames.push_back(QPixmap::fromImage(canvas));
          state.delays.push_back(frame.delay_ms);
        }
        return state;
      };

  // If the file provides named animation states, use them.
  if (!data->states.empty()) {
    for (const auto &s : data->states) {
      auto state = convert_frames(s.frames, s.canvas_width, s.canvas_height);
      state.name = QString::fromStdString(s.name);
      anm2_states_.push_back(std::move(state));
    }
  } else {
    // Fallback: single unnamed state from top-level frames.
    auto state = convert_frames(data->frames, data->canvas_width, data->canvas_height);
    state.name = tr("Default");
    anm2_states_.push_back(std::move(state));
  }

  // Store per-state on-demand render callbacks. Each state carries its own
  // render_frame closure that captures the state's raw_animation pointer.
  anm2_state_renders_.clear();
  for (const auto &s : data->states) {
    StateRenderData rd;
    rd.render_frame = s.render_frame;
    rd.canvas_w     = s.on_demand_canvas_width;
    rd.canvas_h     = s.on_demand_canvas_height;
    rd.fps          = s.on_demand_fps;
    rd.frame_count  = s.on_demand_frame_count;
    anm2_state_renders_.push_back(std::move(rd));
  }

  // Store on-demand render callback from the top-level data.
  // When available, the host uses this for smooth interpolated playback
  // instead of pre-baked frames.
  bool has_on_demand =
      data->raw_animation && data->render_frame && data->on_demand_frame_count > 0;

  // Reference side for the preview box: the largest frame in the file, across
  // every state, so the locked box cannot follow the frame on screen. Taken
  // from the first animation of the preview session and then held, because a
  // variant switch reloads a different file whose largest frame may differ -
  // recomputing per variant resizes the box on every switch, which is the
  // jitter this removes. Held for the session, not per file: the loaders for
  // everything that is not an animation (image, text, plugin, unsupported) zero
  // it again, and show_file() zeroes it for a new preview.
  if (anm2_ref_side_ == 0) {
    for (const auto &s : anm2_states_) {
      for (const auto &f : s.frames)
        anm2_ref_side_ = std::max(anm2_ref_side_, std::max(f.width(), f.height()));
    }
  }

  // Set the debug overlay canvas size from the first state's dimensions.
  if (image_label_ && !anm2_states_.empty()) {
    int cw = 0;
    int ch = 0;
    if (has_on_demand) {
      cw = data->on_demand_canvas_width;
      ch = data->on_demand_canvas_height;
    } else if (!data->states.empty()) {
      cw = data->states.front().canvas_width;
      ch = data->states.front().canvas_height;
    } else {
      cw = data->canvas_width;
      ch = data->canvas_height;
    }
    image_label_->set_canvas_size(QSize(cw, ch));
  }

  // Populate the animation list widget.
  if (anm2_anim_list_) {
    anm2_anim_list_->blockSignals(true);
    anm2_anim_list_->clear();
    for (const auto &s : anm2_states_) {
      int frame_count = static_cast<int>(s.frames.size());
      anm2_anim_list_->addItem(tr("%1 (%2 frames)").arg(s.name).arg(frame_count));
    }
    anm2_anim_list_->setCurrentRow(0);
    anm2_anim_list_->blockSignals(false);
  }

  // Show ANM2 controls panel.
  build_anm2_controls();
  anm2_controls_->setVisible(true);

  // Switch to the first animation state.
  anm2_current_state_ = 0;
  anm2_frames_        = anm2_states_.front().frames;
  anm2_delays_        = anm2_states_.front().delays;
  anm2_index_         = 0;
  anm2_playing_       = true;
  if (anm2_play_btn_)
    anm2_play_btn_->setText(tr("Pause"));

  // Store on-demand render callback for smooth interpolated playback.
  // Prefer the per-state callback (which captures the state's own
  // raw_animation) over the top-level one (which captures the first state's
  // pointer).
  if (!anm2_state_renders_.empty() && anm2_state_renders_[0].render_frame) {
    const auto &rd              = anm2_state_renders_[0];
    anm2_render_fn_             = rd.render_frame;
    anm2_on_demand_canvas_w_    = rd.canvas_w;
    anm2_on_demand_canvas_h_    = rd.canvas_h;
    anm2_on_demand_fps_         = rd.fps;
    anm2_on_demand_frame_count_ = rd.frame_count;
  } else {
    anm2_render_fn_             = data->render_frame;
    anm2_on_demand_canvas_w_    = data->on_demand_canvas_width;
    anm2_on_demand_canvas_h_    = data->on_demand_canvas_height;
    anm2_on_demand_fps_         = data->on_demand_fps;
    anm2_on_demand_frame_count_ = data->on_demand_frame_count;
  }
  anm2_time_ = 0.0f;

  // Start playback immediately.
  if (has_on_demand && anm2_on_demand_fps_ > 0) {
    // On-demand mode: use the plugin's FPS for consistent timing
    double speed = anm2_speed_slider_ ? anm2_speed_slider_->value() / 100.0 : 1.0;
    int interval = static_cast<int>(1000.0 / (anm2_on_demand_fps_ * speed));
    anm2_timer_.start(std::max(interval, 1));
  } else if (!anm2_frames_.empty()) {
    double speed = anm2_speed_slider_ ? anm2_speed_slider_->value() / 100.0 : 1.0;
    int interval = static_cast<int>(anm2_delays_.front() / speed);
    anm2_timer_.start(std::max(interval, 1));
  }

  // Update info label: "name, X frames, Y fps"
  if (anm2_info_label_) {
    const auto &state  = anm2_states_.front();
    int display_frames = has_on_demand ? anm2_on_demand_frame_count_
                                       : static_cast<int>(state.frames.size());
    int display_fps    = has_on_demand ? anm2_on_demand_fps_ : state.fps;
    anm2_info_label_->setText(tr("%1 - %2 frames, %3 fps")
                                  .arg(state.name)
                                  .arg(display_frames)
                                  .arg(display_fps));
  }

  if (has_on_demand && anm2_on_demand_canvas_w_ > 0) {
    // On-demand mode: render the first frame using the callback
    auto result = anm2_render_fn_(0.0f);
    if (result.width > 0 && result.height > 0 && !result.pixels.empty()) {
      QImage img(result.pixels.data(), result.width, result.height,
                 QImage::Format_RGBA8888);
      current_pixmap_ = QPixmap::fromImage(img.copy());
    }
  } else if (!anm2_frames_.empty()) {
    current_pixmap_ = anm2_frames_.front();
  }

  // ANM2 frames render on a transparent RGBA canvas; show the checkerboard
  // only when the first frame actually has transparent pixels.
  image_has_alpha_ =
      !current_pixmap_.isNull() && image_has_transparency(current_pixmap_.toImage());
  update_checkerboard_background();

  update_anm2_ui();
  return true;
}

bool PreviewWindow::load_anm2(const QString &path) {
  if (!parse_anm2_data(path))
    return false;

  // Switch the stack to the image page for the animation preview.
  stack_->setVisible(true);
  stack_->setCurrentWidget(image_page_);
  apply_zoom();
  return true;
}

void PreviewWindow::on_anm2_frame_timeout() {
  if (anm2_frames_.empty() && !anm2_render_fn_)
    return;

  // On-demand rendering: use the plugin's render callback for smooth
  // interpolated playback with fixed canvas size.
  if (anm2_render_fn_ && anm2_on_demand_fps_ > 0 && anm2_on_demand_frame_count_ > 0) {
    anm2_time_ += 1.0f;  // advance by 1 frame
    if (anm2_time_ >= static_cast<float>(anm2_on_demand_frame_count_))
      anm2_time_ = 0.0f;

    auto result = anm2_render_fn_(anm2_time_);
    if (result.width > 0 && result.height > 0 && !result.pixels.empty()) {
      QImage img(result.pixels.data(), result.width, result.height,
                 QImage::Format_RGBA8888);
      current_pixmap_ = QPixmap::fromImage(img.copy());
      apply_zoom();
    }

    double speed = anm2_speed_slider_ ? anm2_speed_slider_->value() / 100.0 : 1.0;
    int interval = static_cast<int>(1000.0 / (anm2_on_demand_fps_ * speed));
    anm2_timer_.start(std::max(interval, 1));
    update_anm2_ui();
    return;
  }

  // Fallback: pre-baked frame playback
  anm2_index_     = (anm2_index_ + 1) % anm2_frames_.size();
  current_pixmap_ = anm2_frames_[anm2_index_];
  apply_zoom();

  double speed = anm2_speed_slider_ ? anm2_speed_slider_->value() / 100.0 : 1.0;
  int interval = static_cast<int>(anm2_delays_[anm2_index_] / speed);
  anm2_timer_.start(std::max(interval, 1));

  update_anm2_ui();
}

bool PreviewWindow::load_text(const QString &path) {
  if (!has_extension(path, text_extensions()))
    return false;
  QFile file(path);
  if (!file.open(QIODevice::ReadOnly | QIODevice::Text))
    return false;
  // Cap at 8 MiB so a stray huge log can't stall the UI.
  const qint64 limit = 8 * 1024 * 1024;
  QByteArray data    = file.read(limit + 1);
  if (data.size() > limit)
    data = data.left(limit);
  text_view_->setPlainText(QString::fromUtf8(data));
  // Hide ANM2 controls; show the stack for the text page.
  if (anm2_controls_)
    anm2_controls_->setVisible(false);
  anm2_ref_side_   = 0;
  image_has_alpha_ = false;
  update_checkerboard_background();
  stack_->setVisible(true);
  stack_->setCurrentWidget(text_view_);
  return true;
}

bool PreviewWindow::load_plugin_preview(const QString &path) {
  engine::Logger::instance().debug("[PreviewWindow] load_plugin_preview: path=" +
                                   path.toStdString());
  // Drop any previously embedded plugin widget before resolving the new file so
  // a fallback to a built-in preview doesn't leave a stale widget behind.
  if (plugin_widget_) {
    plugin_layout_->removeWidget(plugin_widget_);
    delete plugin_widget_;
    plugin_widget_ = nullptr;
  }

  // Ask the v2 IPluginPreview registry for this file's extension. A plugin that
  // claimed the extension returns a QWidget* (as opaque void*); we embed it.
  engine::Logger::instance().debug(
      "[PreviewWindow] load_plugin_preview: calling Registry::create_preview");
  const auto existing = QApplication::allWidgets();
  void *w = ui::preview::Registry::instance().create_preview(path.toStdString());
  engine::Logger::instance().debug(
      "[PreviewWindow] load_plugin_preview: create_preview returned w=" +
      std::to_string(reinterpret_cast<uintptr_t>(w)));
  if (!w) {
    engine::Logger::instance().debug("[PreviewWindow] load_plugin_preview: no "
                                     "plugin preview, returning false");
    return false;
  }

  // Compare addresses before dereferencing plugin data. Only a fresh,
  // unparented widget may transfer ownership to this preview page.
  auto *widget = static_cast<QWidget *>(w);
  if (!QApplication::allWidgets().contains(widget) || existing.contains(widget) ||
      widget->parent() || widget->thread() != thread()) {
    engine::Logger::instance().warn("Preview callback returned an invalid or "
                                    "already owned QWidget");
    engine::release_python_preview(w);
    return false;
  }
  connect(widget, &QObject::destroyed, [w] { engine::release_python_preview(w); });
  plugin_widget_ = widget;
  plugin_layout_->addWidget(plugin_widget_);
  anm2_ref_side_   = 0;
  image_has_alpha_ = false;
  update_checkerboard_background();
  stack_->setVisible(true);
  stack_->setCurrentWidget(plugin_page_);
  return true;
}

void PreviewWindow::show_unsupported() {
  engine::Logger::instance().debug(
      "[PreviewWindow] show_unsupported: displaying unsupported message");
  anm2_timer_.stop();
  anm2_frames_.clear();
  anm2_delays_.clear();
  anm2_index_ = 0;
  anm2_states_.clear();
  anm2_state_renders_.clear();
  anm2_ref_side_      = 0;
  anm2_current_state_ = 0;
  anm2_playing_       = false;
  if (anm2_play_btn_)
    anm2_play_btn_->setText(tr("Play"));
  if (anm2_controls_)
    anm2_controls_->setVisible(false);
  stack_->setVisible(true);
  current_pixmap_  = QPixmap();
  image_has_alpha_ = false;
  update_checkerboard_background();
  if (plugin_widget_) {
    plugin_layout_->removeWidget(plugin_widget_);
    delete plugin_widget_;
    plugin_widget_ = nullptr;
  }
  stack_->setCurrentWidget(unsupported_label_);
}

void PreviewWindow::set_fit() {
  fit_  = true;
  zoom_ = 1.0;
  apply_zoom();
}

void PreviewWindow::zoom_by(double factor) {
  if (current_pixmap_.isNull())
    return;
  if (fit_) {
    // Leave fit mode from natural size.
    fit_  = false;
    zoom_ = 1.0;
  }
  zoom_ *= factor;
  zoom_ = std::clamp(zoom_, 0.05, 64.0);
  apply_zoom();
}

void PreviewWindow::set_preview_box(int side) {
  if (preview_box_side_ == side)
    return;
  preview_box_side_ = side;
  if (side > 0) {
    image_label_->setFixedSize(side, side);
    return;
  }
  image_label_->setMinimumSize(0, 0);
  image_label_->setMaximumSize(QWIDGETSIZE_MAX, QWIDGETSIZE_MAX);
}

void PreviewWindow::apply_zoom() {
  if (current_pixmap_.isNull()) {
    image_label_->clear();
    return;
  }
  QSize target;
  if (fit_) {
    // Scale the whole image to fit inside the viewport (aspect preserved).
    // The factor min(viewport_w / image_w, viewport_h / image_h) is
    // deliberately uncapped in both directions: small images scale UP to
    // fill the window instead of rendering tiny, large images scale DOWN
    // so they are not cropped.
    const QSize img = current_pixmap_.size();
    const QSize vp  = scroll_->viewport()->size();
    if (vp.isEmpty() || img.isEmpty()) {
      // No viewport geometry yet (first open while still hidden): show the
      // raw pixmap; showEvent re-fits once the real size exists.
      image_label_->setPixmap(current_pixmap_);
      zoom_label_->setText(QStringLiteral("100%"));
      return;
    }
    if (anm2_ref_side_ > 0) {
      // Animation: the box is a fixed square. Its side is the shorter
      // viewport edge, so it follows the window but not the frame, and
      // being no larger than the viewport it can never bring a scrollbar
      // into existence (which would shrink the viewport and feed back into
      // the next frame - the jitter this replaces).
      const int side = std::min(vp.width(), vp.height());
      set_preview_box(side);
      target = QSize(side, side);
    } else {
      set_preview_box(0);
      const qreal scale = qMin(vp.width() / static_cast<qreal>(img.width()),
                               vp.height() / static_cast<qreal>(img.height()));
      target            = QSize(static_cast<int>(img.width() * scale),
                                static_cast<int>(img.height() * scale));
    }
  } else if (anm2_ref_side_ > 0) {
    // Zoom scales the square box itself; frames scale into it, so the box
    // stays 1:1 at every zoom level.
    const int side = std::max(1, static_cast<int>(std::lround(anm2_ref_side_ * zoom_)));
    set_preview_box(side);
    target = QSize(side, side);
  } else {
    set_preview_box(0);
    target = current_pixmap_.size() * zoom_;
  }
  target = target.expandedTo(QSize(1, 1));
  // Nearest-neighbour: the frames are pixel art. Re-run on every frame (see
  // on_anm2_frame_timeout), so no frame escapes the flag.
  image_label_->setPixmap(
      current_pixmap_.scaled(target, Qt::KeepAspectRatio, Qt::FastTransformation));
  if (!fit_)
    zoom_label_->setText(QString::number(qRound(zoom_ * 100.0)) + "%");
  else
    zoom_label_->setText(QStringLiteral("100%"));
}

void PreviewWindow::resizeEvent(QResizeEvent *event) {
  QDialog::resizeEvent(event);
  if (fit_ && !anm2_frames_.empty()) {
    apply_zoom();
  } else if (fit_ && stack_ && stack_->isVisible() &&
             stack_->currentWidget() == image_page_) {
    apply_zoom();
  }
}

void PreviewWindow::showEvent(QShowEvent *event) {
  QDialog::showEvent(event);
  // show_file() fits against a hidden (possibly empty) viewport on the
  // first open, so the initial pixmap may be unfitted; re-fit now that the
  // real geometry exists so the first visible frame already fills the
  // window (small images scaled up, large images scaled down).
  if (fit_ && stack_ && stack_->isVisible() && stack_->currentWidget() == image_page_) {
    apply_zoom();
  }
}

QSize PreviewWindow::displayed_pixmap_size() const {
  if (!image_label_ || image_label_->pixmap().isNull())
    return QSize();
  return image_label_->pixmap().size();
}

void PreviewWindow::keyPressEvent(QKeyEvent *event) {
  if (event->key() == Qt::Key_F12) {
    debug_overlay_enabled_ = !debug_overlay_enabled_;
    if (image_label_)
      image_label_->set_overlay_enabled(debug_overlay_enabled_);
    engine::Logger::instance().debug(
        "[PreviewWindow] Debug bounding-box overlay: " +
        std::string(debug_overlay_enabled_ ? "ON" : "OFF"));
    return;
  }
  QDialog::keyPressEvent(event);
}

void PreviewWindow::build_anm2_controls() {
  if (anm2_controls_)
    return;

  anm2_controls_ = new QWidget(this);
  auto *ctrl     = new QVBoxLayout(anm2_controls_);
  ctrl->setContentsMargins(0, 0, 0, 0);

  // Info label: "name, X frames, Y fps"
  anm2_info_label_ = new QLabel(anm2_controls_);
  ctrl->addWidget(anm2_info_label_);

  // Scrollable animation list
  anm2_anim_list_ = new QListWidget(anm2_controls_);
  anm2_anim_list_->setMaximumHeight(120);
  ctrl->addWidget(anm2_anim_list_);

  // Speed slider + tick strip. The slider and the strip share the same
  // width via a vertical container so the "|" ticks align with the groove.
  auto *speed_row = new QHBoxLayout;
  speed_row->addWidget(new QLabel(tr("Speed:"), anm2_controls_));
  auto *speed_col = new QVBoxLayout;
  speed_col->setContentsMargins(0, 0, 0, 0);
  speed_col->setSpacing(1);
  anm2_speed_slider_ = new SpeedSlider(anm2_controls_);
  speed_col->addWidget(anm2_speed_slider_);
  auto *speed_ticks = new SpeedTickStrip(anm2_controls_);
  speed_col->addWidget(speed_ticks);
  speed_row->addLayout(speed_col, 1);
  ctrl->addLayout(speed_row);

  // Play/Pause + frame counter + step buttons row
  auto *transport_row = new QHBoxLayout;
  anm2_play_btn_      = new QPushButton(tr("Play"), anm2_controls_);
  anm2_play_btn_->setCheckable(true);
  transport_row->addWidget(anm2_play_btn_);
  anm2_frame_label_ = new QLabel(tr("0/0"), anm2_controls_);
  anm2_frame_label_->setAlignment(Qt::AlignCenter);
  transport_row->addWidget(anm2_frame_label_);
  anm2_step_back_ = new QPushButton(tr("<"), anm2_controls_);
  anm2_step_back_->setToolTip(tr("Step back 1 frame"));
  transport_row->addWidget(anm2_step_back_);
  anm2_step_fwd_ = new QPushButton(tr(">"), anm2_controls_);
  anm2_step_fwd_->setToolTip(tr("Step forward 1 frame"));
  transport_row->addWidget(anm2_step_fwd_);
  ctrl->addLayout(transport_row);

  // Progress scrubber
  anm2_progress_ = new QSlider(Qt::Horizontal, anm2_controls_);
  anm2_progress_->setRange(0, 1000);
  anm2_progress_->setValue(0);
  anm2_progress_->setToolTip(tr("Drag to scrub through frames"));
  ctrl->addWidget(anm2_progress_);

  // Experimental notice
  auto *anm2_notice = new QLabel(tr("ANM2 preview is experimental - may not "
                                    "render all animations correctly"),
                                 anm2_controls_);
  anm2_notice->setAlignment(Qt::AlignCenter);
  anm2_notice->setStyleSheet("color: gray; font-style: italic;");
  anm2_notice->setWordWrap(true);
  ctrl->addWidget(anm2_notice);

  ctrl->addStretch(1);

  // Wire up signals
  connect(anm2_anim_list_, &QListWidget::currentRowChanged, this, [this](int row) {
    if (row >= 0 && row < static_cast<int>(anm2_states_.size()))
      switch_anm2_state(row);
  });

  connect(anm2_speed_slider_, &QSlider::valueChanged, this, [this](int val) {
    if (anm2_playing_) {
      double speed = val / 100.0;
      if (anm2_render_fn_ && anm2_on_demand_fps_ > 0) {
        int interval = static_cast<int>(1000.0 / (anm2_on_demand_fps_ * speed));
        anm2_timer_.start(std::max(interval, 1));
      } else if (!anm2_frames_.empty()) {
        int interval = static_cast<int>(anm2_delays_[anm2_index_] / speed);
        anm2_timer_.start(std::max(interval, 1));
      }
    }
  });

  // Magnetic snapping: when the user drags near a key speed, snap to it.
  connect(anm2_speed_slider_, &QSlider::sliderMoved, this, [this](int pos) {
    for (int snap : kSnapValues) {
      if (std::abs(pos - snap) <= kSnapThreshold) {
        QSignalBlocker blocker(anm2_speed_slider_);
        anm2_speed_slider_->setValue(snap);
        if (anm2_playing_) {
          double speed = snap / 100.0;
          if (anm2_render_fn_ && anm2_on_demand_fps_ > 0) {
            int interval = static_cast<int>(1000.0 / (anm2_on_demand_fps_ * speed));
            anm2_timer_.start(std::max(interval, 1));
          } else if (!anm2_frames_.empty()) {
            int interval = static_cast<int>(anm2_delays_[anm2_index_] / speed);
            anm2_timer_.start(std::max(interval, 1));
          }
        }
        break;
      }
    }
  });

  connect(anm2_play_btn_, &QPushButton::clicked, this, [this]() {
    anm2_playing_ = !anm2_playing_;
    anm2_play_btn_->setText(anm2_playing_ ? tr("Pause") : tr("Play"));
    if (anm2_playing_) {
      double speed = anm2_speed_slider_->value() / 100.0;
      if (anm2_render_fn_ && anm2_on_demand_fps_ > 0) {
        int interval = static_cast<int>(1000.0 / (anm2_on_demand_fps_ * speed));
        anm2_timer_.start(std::max(interval, 1));
      } else if (!anm2_frames_.empty()) {
        int interval = static_cast<int>(anm2_delays_[anm2_index_] / speed);
        anm2_timer_.start(std::max(interval, 1));
      }
    } else {
      anm2_timer_.stop();
    }
  });

  connect(anm2_step_back_, &QPushButton::clicked, this, [this]() {
    if (anm2_render_fn_ && anm2_on_demand_frame_count_ > 0) {
      anm2_time_ -= 1.0f;
      if (anm2_time_ < 0.0f)
        anm2_time_ = static_cast<float>(anm2_on_demand_frame_count_ - 1);
      auto result = anm2_render_fn_(anm2_time_);
      if (result.width > 0 && result.height > 0 && !result.pixels.empty()) {
        QImage img(result.pixels.data(), result.width, result.height,
                   QImage::Format_RGBA8888);
        current_pixmap_ = QPixmap::fromImage(img.copy());
        apply_zoom();
      }
    } else if (!anm2_frames_.empty()) {
      anm2_index_     = (anm2_index_ + anm2_frames_.size() - 1) % anm2_frames_.size();
      current_pixmap_ = anm2_frames_[anm2_index_];
      apply_zoom();
    }
    update_anm2_ui();
  });

  connect(anm2_step_fwd_, &QPushButton::clicked, this, [this]() {
    if (anm2_render_fn_ && anm2_on_demand_frame_count_ > 0) {
      anm2_time_ += 1.0f;
      if (anm2_time_ >= static_cast<float>(anm2_on_demand_frame_count_))
        anm2_time_ = 0.0f;
      auto result = anm2_render_fn_(anm2_time_);
      if (result.width > 0 && result.height > 0 && !result.pixels.empty()) {
        QImage img(result.pixels.data(), result.width, result.height,
                   QImage::Format_RGBA8888);
        current_pixmap_ = QPixmap::fromImage(img.copy());
        apply_zoom();
      }
    } else if (!anm2_frames_.empty()) {
      anm2_index_     = (anm2_index_ + 1) % anm2_frames_.size();
      current_pixmap_ = anm2_frames_[anm2_index_];
      apply_zoom();
    }
    update_anm2_ui();
  });

  // Use valueChanged so clicking the scrubber also seeks (not just dragging).
  // update_anm2_ui() blocks signals on the slider to prevent feedback loops.
  connect(anm2_progress_, &QSlider::valueChanged, this, [this](int value) {
    if (anm2_render_fn_ && anm2_on_demand_frame_count_ > 0) {
      anm2_time_  = value * (anm2_on_demand_frame_count_ - 1) / 1000.0f;
      auto result = anm2_render_fn_(anm2_time_);
      if (result.width > 0 && result.height > 0 && !result.pixels.empty()) {
        QImage img(result.pixels.data(), result.width, result.height,
                   QImage::Format_RGBA8888);
        current_pixmap_ = QPixmap::fromImage(img.copy());
        apply_zoom();
      }
    } else if (!anm2_frames_.empty()) {
      int frame       = static_cast<int>(value * (anm2_frames_.size() - 1) / 1000.0);
      anm2_index_     = static_cast<std::size_t>(frame);
      current_pixmap_ = anm2_frames_[anm2_index_];
      apply_zoom();
    }
    update_anm2_ui();
  });

  // Prevent timer-driven updates while user drags the scrubber
  connect(anm2_progress_, &QSlider::sliderPressed, this, [this]() {
    anm2_timer_.stop();
  });
  connect(anm2_progress_, &QSlider::sliderReleased, this, [this]() {
    if (anm2_playing_) {
      double speed = anm2_speed_slider_->value() / 100.0;
      if (anm2_render_fn_ && anm2_on_demand_fps_ > 0) {
        int interval = static_cast<int>(1000.0 / (anm2_on_demand_fps_ * speed));
        anm2_timer_.start(std::max(interval, 1));
      } else if (!anm2_frames_.empty()) {
        int interval = static_cast<int>(anm2_delays_[anm2_index_] / speed);
        anm2_timer_.start(std::max(interval, 1));
      }
    }
  });
}

void PreviewWindow::switch_anm2_state(int index) {
  if (index < 0 || index >= static_cast<int>(anm2_states_.size()))
    return;

  anm2_current_state_ = index;
  anm2_timer_.stop();
  anm2_playing_ = false;
  if (anm2_play_btn_)
    anm2_play_btn_->setText(tr("Play"));

  const auto &state = anm2_states_[index];
  anm2_frames_      = state.frames;
  anm2_delays_      = state.delays;
  anm2_index_       = 0;
  anm2_time_        = 0.0f;

  // Swap the on-demand render callback to the selected state's callback.
  // Each state has its own closure capturing the state's raw_animation pointer.
  if (index >= 0 && index < static_cast<int>(anm2_state_renders_.size())) {
    const auto &rd              = anm2_state_renders_[index];
    anm2_render_fn_             = rd.render_frame;
    anm2_on_demand_canvas_w_    = rd.canvas_w;
    anm2_on_demand_canvas_h_    = rd.canvas_h;
    anm2_on_demand_fps_         = rd.fps;
    anm2_on_demand_frame_count_ = rd.frame_count;

    // Render the first frame of the new state to show immediately.
    if (anm2_render_fn_ && anm2_on_demand_canvas_w_ > 0) {
      auto result = anm2_render_fn_(0.0f);
      if (result.width > 0 && result.height > 0 && !result.pixels.empty()) {
        QImage img(result.pixels.data(), result.width, result.height,
                   QImage::Format_RGBA8888);
        current_pixmap_ = QPixmap::fromImage(img.copy());
        apply_zoom();
      }
    }
  } else {
    // Fallback: no per-state on-demand data available, clear the callback.
    anm2_render_fn_             = nullptr;
    anm2_on_demand_canvas_w_    = 0;
    anm2_on_demand_canvas_h_    = 0;
    anm2_on_demand_fps_         = 0;
    anm2_on_demand_frame_count_ = 0;
    if (!anm2_frames_.empty()) {
      current_pixmap_ = anm2_frames_.front();
      apply_zoom();
    }
  }

  // Update the info label with the selected state's details.
  if (anm2_info_label_) {
    int display_frames = anm2_render_fn_ ? anm2_on_demand_frame_count_
                                         : static_cast<int>(state.frames.size());
    int display_fps    = anm2_render_fn_ ? anm2_on_demand_fps_ : state.fps;
    anm2_info_label_->setText(tr("%1 - %2 frames, %3 fps")
                                  .arg(state.name)
                                  .arg(display_frames)
                                  .arg(display_fps));
  }

  update_anm2_ui();
}

void PreviewWindow::update_anm2_ui() {
  // On-demand rendering mode
  if (anm2_render_fn_ && anm2_on_demand_frame_count_ > 0) {
    int cur_frame = static_cast<int>(anm2_time_) + 1;
    if (anm2_frame_label_) {
      anm2_frame_label_->setText(
          tr("%1/%2").arg(cur_frame).arg(anm2_on_demand_frame_count_));
    }
    if (anm2_progress_ && !anm2_progress_->isSliderDown()) {
      int pos =
          anm2_on_demand_frame_count_ > 1
              ? static_cast<int>(anm2_time_ * 1000 / (anm2_on_demand_frame_count_ - 1))
              : 0;
      anm2_progress_->blockSignals(true);
      anm2_progress_->setValue(pos);
      anm2_progress_->blockSignals(false);
    }
    return;
  }

  // Pre-baked frame playback mode
  if (anm2_frames_.empty())
    return;

  if (anm2_frame_label_) {
    anm2_frame_label_->setText(tr("%1/%2")
                                   .arg(static_cast<int>(anm2_index_) + 1)
                                   .arg(static_cast<int>(anm2_frames_.size())));
  }

  if (anm2_progress_ && !anm2_progress_->isSliderDown()) {
    int pos = anm2_frames_.size() > 1
                  ? static_cast<int>(anm2_index_ * 1000 / (anm2_frames_.size() - 1))
                  : 0;
    anm2_progress_->blockSignals(true);
    anm2_progress_->setValue(pos);
    anm2_progress_->blockSignals(false);
  }
}

}  // namespace ui::preview
