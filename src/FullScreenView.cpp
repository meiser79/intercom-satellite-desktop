#include "FullScreenView.h"

#include <QDateTime>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QPushButton>
#include <QScreen>
#include <QTimer>
#include <QWindow>

#include "Engine.h"
#include "Icons.h"

namespace {
/** The controls hide this long after the mouse last moved. */
constexpr int HIDE_MS = 3000;

QPushButton *button(const QString &object, const QString &tip, QWidget *parent) {
    auto *b = new QPushButton(parent);
    b->setObjectName(object);
    b->setFocusPolicy(Qt::NoFocus);
    b->setToolTip(tip);
    b->setAccessibleName(tip);
    b->setIconSize(QSize(24, 24));
    b->setFixedSize(72, 48);
    return b;
}
}  // namespace

QRect Pictures::shown(const QLabel *label) {
    QPixmap p = label->pixmap();
    if (p.isNull()) return label->geometry();
    QSize size = p.deviceIndependentSize().toSize();
    QRect r(QPoint(), size);
    r.moveCenter(label->geometry().center());
    return r;
}

void Pictures::corner(QWidget *self, const QRect &inside, int margin) {
    QWidget *area = self->parentWidget();
    int x = inside.right() + 1 - self->width() - margin;
    int y = inside.bottom() + 1 - self->height() - margin;
    // Never off the area, also beside a picture narrower than the camera's.
    x = qBound(0, x, qMax(0, area->width() - self->width()));
    y = qBound(0, y, qMax(0, area->height() - self->height()));
    self->move(x, y);
}

FullScreenView::FullScreenView(QWidget *parent) : QWidget(parent, Qt::Window) {
    setObjectName("full");
    setAttribute(Qt::WA_StyledBackground);
    // The call screen's buttons in its colors, as round as they are high: pills, and a circle
    // top right. Their height goes here too: a style sheet's min-height, the theme's, outweighs
    // a fixed one.
    setStyleSheet("QWidget#full { background: black; }"
                  "QWidget#full QPushButton { border-radius: 24px; padding: 0;"
                  " min-height: 48px; max-height: 48px; }");
    setWindowTitle(tr("Video call"));
    setFocusPolicy(Qt::StrongFocus);

    far = new QLabel(this);
    far->setAlignment(Qt::AlignCenter);
    far->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Ignored);
    note = new QLabel(this);
    note->setAlignment(Qt::AlignCenter);
    note->setStyleSheet("color: white;");
    QFont big = note->font();
    big.setPointSizeF(big.pointSizeF() * 1.3);
    note->setFont(big);
    self = new QLabel(this);
    self->setStyleSheet("border: 2px solid white; background: black;");
    self->hide();

    // Like the call screen's controls, named alike so they take its style.
    bar = new QWidget(this);
    auto *row = new QHBoxLayout(bar);
    row->setContentsMargins(0, 0, 0, 0);
    row->setSpacing(10);
    // Like the others: on while this side talks.
    talk = button("toggle", tr("Hold to talk"), bar);
    talk->setCheckable(true);
    pushToTalk = button("toggle", tr("Push to talk"), bar);
    pushToTalk->setCheckable(true);
    mute = button("toggle", tr("Mute"), bar);
    mute->setCheckable(true);
    camera = button("toggle", tr("Camera"), bar);
    camera->setCheckable(true);
    end = button("danger", tr("End"), bar);
    for (QPushButton *b : {talk, mute, pushToTalk, camera, end}) row->addWidget(b);
    exit = button("toggle", tr("Leave full screen"), this);
    exit->setFixedSize(48, 48);

    connect(talk, &QPushButton::pressed, this, [this] {
        engine->talk(true);
        showTalking();
    });
    connect(talk, &QPushButton::released, this, [this] {
        if (!engine->handsFree()) engine->talk(false);
    });
    // A tap does not toggle it: it shows whether this side talks.
    connect(talk, &QPushButton::clicked, this, [this] { showTalking(); });
    connect(pushToTalk, &QPushButton::clicked, this,
            [this](bool on) { engine->setHandsFree(!on); });
    connect(mute, &QPushButton::clicked, this, [this](bool on) { engine->talk(!on); });
    connect(camera, &QPushButton::clicked, this, [this](bool on) { engine->camera(on); });
    connect(end, &QPushButton::clicked, this, [this] { engine->hangUp(); });
    connect(exit, &QPushButton::clicked, this, &FullScreenView::leave);
    for (QPushButton *b : {talk, pushToTalk, mute, camera})
        connect(b, &QPushButton::toggled, this, &FullScreenView::tintIcons);

    mouse = new QTimer(this);
    connect(mouse, &QTimer::timeout, this, &FullScreenView::watchMouse);
}

void FullScreenView::setEngine(Engine *e) {
    if (engine) disconnect(engine, nullptr, this, nullptr);
    engine = e;
    if (!e) {
        leave();
        return;
    }
    connect(e, &Engine::farPicture, this, &FullScreenView::showFar);
    connect(e, &Engine::selfPicture, this, &FullScreenView::showSelf);
}

void FullScreenView::setColors(const Theme::Colors &c) {
    colors = c;
    tintIcons();
}

void FullScreenView::tintIcons() {
    // As on the call screen: the text's color on a button that is on, white on one that is off.
    auto ink = [this](const QPushButton *b) {
        return b->isChecked() ? colors.text : colors.onTonal;
    };
    // Crossed out while this side is silent, as the mute button.
    Icons::set(talk, talk->isChecked() ? "mic" : "mic_off", ink(talk));
    Icons::set(pushToTalk, "touch_app", ink(pushToTalk));
    Icons::set(mute, mute->isChecked() ? "mic_off" : "mic", ink(mute));
    Icons::set(camera, "videocam", ink(camera));
    Icons::set(end, "call_end", colors.onDanger);
    Icons::set(exit, "fullscreen_exit", colors.onTonal);
}

void FullScreenView::showTalking() {
    if (engine) talk->setChecked(engine->sending());
}

bool FullScreenView::possible(const Engine *e) {
    return e && e->active() && (e->cameraOn() || e->farCamera());
}

void FullScreenView::enter(QWidget *over) {
    if (isVisible() || !possible(engine)) return;
    if (over && over->window()->windowHandle()) {
        QScreen *screen = over->window()->windowHandle()->screen();
        if (screen) setGeometry(screen->geometry());
    }
    showFullScreen();
    raise();
    activateWindow();
    setFocus();
    lastPointer = QCursor::pos();
    movedAt = QDateTime::currentMSecsSinceEpoch();
    showControls(true);
    mouse->start(200);
    render();
}

void FullScreenView::leave() {
    if (!isVisible()) return;
    mouse->stop();
    unsetCursor();
    if (engine && !engine->handsFree()) engine->talk(false);
    hide();
    farImage = selfImage = QImage();
    far->setPixmap({});
    self->hide();
    if (QWidget *p = parentWidget()) {
        p->window()->activateWindow();
        p->setFocus();
    }
}

void FullScreenView::render() {
    if (!isVisible()) return;
    if (!possible(engine)) {
        leave();
        return;
    }
    const CallState state = engine->state();
    canTalk = state == CallState::InCall && !engine->handsFree() && engine->microphoneAvailable();
    talk->setVisible(canTalk);
    pushToTalk->setVisible(state == CallState::InCall && engine->microphoneAvailable());
    pushToTalk->setChecked(!engine->handsFree());
    mute->setVisible(state == CallState::InCall && engine->handsFree() &&
                     engine->microphoneAvailable());
    mute->setChecked(engine->handsFree() && !engine->sending());
    camera->setVisible(engine->peerVideo());
    camera->setChecked(engine->cameraOn());
    if (!engine->cameraOn()) {
        selfImage = QImage();
        self->hide();
    }
    if (!engine->farCamera()) {
        farImage = QImage();
        far->setPixmap({});
    }
    note->setText(!engine->farCamera() ? tr("Camera off")
                  : farImage.isNull()   ? tr("Waiting for the picture …")
                                        : QString());
    note->setVisible(!note->text().isEmpty());
    place();
}

void FullScreenView::showFar(const QImage &image) {
    if (!isVisible()) return;
    bool first = farImage.isNull();
    farImage = image;
    if (image.isNull()) {
        far->setPixmap({});
    } else {
        // Sharp on screens that scale: drawn in the screen's own pixels.
        qreal ratio = devicePixelRatioF();
        QPixmap p = QPixmap::fromImage(image.scaled(far->size() * ratio, Qt::KeepAspectRatio,
                                                    Qt::SmoothTransformation));
        p.setDevicePixelRatio(ratio);
        far->setPixmap(p);
    }
    if (first != image.isNull()) render();
    else place();
}

void FullScreenView::showSelf(const QImage &image) {
    if (!isVisible()) return;
    selfImage = image;
    if (image.isNull()) {
        self->hide();
        return;
    }
    qreal ratio = devicePixelRatioF();
    QSize box = QSize(240, 240).boundedTo(size() / 4);
    // Mirrored, as people expect to see themselves.
    QImage scaled = image.scaled(box * ratio, Qt::KeepAspectRatio, Qt::SmoothTransformation);
#if QT_VERSION >= QT_VERSION_CHECK(6, 9, 0)
    QPixmap p = QPixmap::fromImage(scaled.flipped(Qt::Horizontal));
#else
    QPixmap p = QPixmap::fromImage(scaled.mirrored(true, false));
#endif
    p.setDevicePixelRatio(ratio);
    self->setPixmap(p);
    self->adjustSize();
    place();
    self->show();
    self->raise();
}

/** The picture fills the screen; the camera sits in its corner, above the controls when shown. */
void FullScreenView::place() {
    far->setGeometry(rect());
    note->setGeometry(rect());
    exit->move(width() - exit->width() - 16, 16);
    // As large as its buttons, after the row counted the ones just shown or hidden.
    bar->layout()->activate();
    bar->resize(bar->layout()->sizeHint());
    bar->move((width() - bar->width()) / 2, height() - bar->height() - 24);
    if (self->isVisible() || !selfImage.isNull()) {
        QRect inside = farImage.isNull() ? rect() : Pictures::shown(far);
        if (bar->isVisible()) inside.setBottom(qMin(inside.bottom(), bar->y() - 1));
        Pictures::corner(self, inside, 16);
    }
    bar->raise();
    exit->raise();
}

void FullScreenView::showControls(bool show) {
    if (show == bar->isVisible() && show == exit->isVisible()) return;
    bar->setVisible(show);
    exit->setVisible(show);
    if (show) unsetCursor();
    else setCursor(Qt::BlankCursor);
    place();
}

/** The mouse moved: the controls show; it rests: they hide, unless held or pointed at. */
void FullScreenView::watchMouse() {
    // Space held down talks too.
    showTalking();
    QPoint now = QCursor::pos();
    qint64 t = QDateTime::currentMSecsSinceEpoch();
    if (now != lastPointer) {
        lastPointer = now;
        movedAt = t;
        showControls(true);
        return;
    }
    bool busy = talk->isDown() || bar->underMouse() || exit->underMouse();
    if (!busy && t - movedAt >= HIDE_MS) showControls(false);
}

void FullScreenView::keyPressEvent(QKeyEvent *event) {
    if (event->key() == Qt::Key_Escape || event->key() == Qt::Key_F11) {
        leave();
        return;
    }
    // Also while the controls are hidden.
    if (event->key() == Qt::Key_Space && !event->isAutoRepeat() && engine && canTalk) {
        engine->talk(true);
        showTalking();
        return;
    }
    QWidget::keyPressEvent(event);
}

void FullScreenView::keyReleaseEvent(QKeyEvent *event) {
    // Also while the controls are hidden.
    if (event->key() == Qt::Key_Space && !event->isAutoRepeat() && engine && canTalk) {
        if (!engine->handsFree()) engine->talk(false);
        showTalking();
        return;
    }
    QWidget::keyReleaseEvent(event);
}

void FullScreenView::mouseDoubleClickEvent(QMouseEvent *) { leave(); }

/** Desktops that keep F11 for themselves take the window out of full screen: back it goes. */
void FullScreenView::changeEvent(QEvent *event) {
    QWidget::changeEvent(event);
    if (event->type() != QEvent::WindowStateChange || !isVisible() || isFullScreen()) return;
    if (static_cast<QWindowStateChangeEvent *>(event)->oldState() & Qt::WindowFullScreen)
        QTimer::singleShot(0, this, &FullScreenView::leave);
}

void FullScreenView::resizeEvent(QResizeEvent *event) {
    QWidget::resizeEvent(event);
    if (!farImage.isNull()) showFar(farImage);
    else place();
}
