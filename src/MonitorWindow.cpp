#include "MonitorWindow.h"

#include <QDateTime>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QLocale>
#include <QMouseEvent>
#include <QPainter>
#include <QPushButton>
#include <QTimer>
#include <QVBoxLayout>

#include "BabyMonitor.h"
#include "Engine.h"
#include "Icons.h"
#include "Switch.h"

/**
 * The room's level as a bar, the threshold as a line on it, as in the Android app: a click or a
 * drag sets the threshold there. What arrives of the room shows as a thin bar below.
 */
class LevelMeter : public QWidget {
public:
    explicit LevelMeter(BabyMonitor &monitor) : monitor(monitor) {
        setMinimumHeight(40);
        setCursor(Qt::SizeHorCursor);
        setAccessibleName(MonitorWindow::tr("Sound level and threshold; drag to set the threshold"));
    }
    void setColors(const Theme::Colors &c) {
        colors = c;
        update();
    }

protected:
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        p.setPen(Qt::NoPen);
        QRectF bar(0, 6, width(), 18);
        p.setBrush(colors.tonal);
        p.drawRoundedRect(bar, 9, 9);
        double level = monitor.levelShare(), threshold = monitor.thresholdShare();
        p.setBrush(level >= threshold ? colors.danger : colors.primary);
        if (level > 0) p.drawRoundedRect(QRectF(0, 6, std::max(18.0, width() * level), 18), 9, 9);
        p.setBrush(colors.text);
        p.drawRoundedRect(QRectF(width() * threshold - 2, 0, 4, 30), 2, 2);
        double heard = monitor.heardShare();
        p.setBrush(colors.textVariant);
        if (heard > 0) p.drawRoundedRect(QRectF(0, 32, width() * heard, 4), 2, 2);
    }
    void mousePressEvent(QMouseEvent *e) override { set(e); }
    void mouseMoveEvent(QMouseEvent *e) override {
        if (e->buttons() & Qt::LeftButton) set(e);
    }

private:
    void set(QMouseEvent *e) {
        monitor.setThresholdShare(e->position().x() / std::max(1, width()));
        update();
    }
    BabyMonitor &monitor;
    Theme::Colors colors{};
};

namespace {
QPushButton *button(const QString &object, const QString &text) {
    auto *b = new QPushButton(text);
    b->setObjectName(object);
    b->setFocusPolicy(Qt::NoFocus);
    b->setMinimumHeight(44);
    return b;
}
}  // namespace

MonitorWindow::MonitorWindow(Engine &engine, QWidget *parent)
    : QWidget(parent, Qt::Window), engine(engine), monitor(engine.babyMonitor()) {
    setObjectName("page");
    setAttribute(Qt::WA_StyledBackground);
    setWindowTitle(tr("Baby monitor"));
    resize(420, 520);
    overline = new QLabel(tr("BABY MONITOR"));
    overline->setObjectName("overline");
    name = new QLabel;
    QFont big = name->font();
    big.setPointSizeF(big.pointSizeF() * 1.6);
    name->setFont(big);
    name->setWordWrap(true);
    status = new QLabel;
    QFont medium = status->font();
    medium.setPointSizeF(medium.pointSizeF() * 1.2);
    medium.setWeight(QFont::DemiBold);
    status->setFont(medium);
    status->setWordWrap(true);
    hint = new QLabel;
    hint->setObjectName("variant");
    hint->setWordWrap(true);
    meter = new LevelMeter(monitor);
    always = new Switch;
    always->setAccessibleName(tr("Always play the room"));
    connect(always, &Switch::toggled, this, [this](bool on) {
        if (on != monitor.always()) monitor.playAlways(on);
    });
    auto *alwaysRow = new QHBoxLayout;
    alwaysRow->addWidget(new QLabel(tr("Always play the room")), 1);
    alwaysRow->addWidget(always);
    talk = button("tonal", tr("Hold to talk"));
    connect(talk, &QPushButton::pressed, this, [this] { monitor.talk(true); });
    connect(talk, &QPushButton::released, this, [this] { monitor.talk(false); });
    silence = button("danger", tr("Stop the alarm"));
    connect(silence, &QPushButton::clicked, this, [this] { monitor.silence(); });
    stop = button("outlined", tr("Stop baby monitor"));
    connect(stop, &QPushButton::clicked, this, [this] {
        monitor.stop();
        hide();
    });

    auto *card = new QFrame;
    card->setObjectName("card");
    auto *c = new QVBoxLayout(card);
    c->setContentsMargins(20, 18, 20, 20);
    c->setSpacing(8);
    c->addWidget(overline);
    c->addWidget(name);
    c->addSpacing(6);
    c->addWidget(status);
    c->addWidget(hint);
    c->addSpacing(10);
    c->addWidget(meter);
    c->addSpacing(6);
    c->addLayout(alwaysRow);

    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(16, 16, 16, 16);
    layout->setSpacing(10);
    layout->addWidget(card);
    layout->addStretch();
    layout->addWidget(silence);
    layout->addWidget(talk);
    layout->addWidget(stop);

    // The time since the last change of the gate, and the meter, between the monitor's changes.
    ticker = new QTimer(this);
    ticker->setInterval(500);
    connect(ticker, &QTimer::timeout, this, &MonitorWindow::render);
    connect(&monitor, &BabyMonitor::changed, this, &MonitorWindow::render);
    setColors(Theme::colors(palette()));
}

void MonitorWindow::setColors(const Theme::Colors &c) {
    colors = c;
    setStyleSheet(Theme::styleSheet(c));
    meter->setColors(c);
    always->setColors(c.primary, c.onPrimary, c.card, c.outline);
    Icons::set(talk, "mic", c.onTonal);
    Icons::set(stop, "call_end", c.primary);
}

void MonitorWindow::render() {
    if (!monitor.running()) {
        if (isVisible()) hide();
        return;
    }
    name->setText(monitor.name());
    QString text, more;
    bool busy = engine.active();
    if (!monitor.linked()) {
        text = tr("Not connected");
        more = tr("Connecting again every few seconds.");
    } else if (monitor.paused() == "muted") {
        text = tr("Microphone muted");
    } else if (!monitor.paused().isEmpty()) {
        text = tr("Microphone paused");
    } else if (monitor.gateOpen()) {
        text = tr("Sound in the room");
        more = tr("Playing the room.");
    } else {
        text = tr("Quiet since %1")
                   .arg(QLocale().toString(QDateTime::fromMSecsSinceEpoch(monitor.gateSince()).time(),
                                           QLocale::ShortFormat));
        more = monitor.always() ? tr("Playing the room continuously.")
                                : tr("The computer plays the room as soon as there is sound.");
    }
    if (busy && monitor.linked()) more = tr("An intercom call is on; the room plays again after it.");
    if (!monitor.alarm().isEmpty()) more = monitor.alarm();
    status->setText(text);
    hint->setText(more);
    hint->setVisible(!more.isEmpty());
    always->blockSignals(true);
    always->setChecked(monitor.always());
    always->blockSignals(false);
    always->setEnabled(monitor.linked());
    talk->setEnabled(monitor.linked() && !busy);
    silence->setVisible(!monitor.alarm().isEmpty());
    meter->update();
}

void MonitorWindow::showEvent(QShowEvent *event) {
    QWidget::showEvent(event);
    monitor.levels(true);
    ticker->start();
    render();
}

void MonitorWindow::hideEvent(QHideEvent *event) {
    QWidget::hideEvent(event);
    monitor.levels(false);
    monitor.talk(false);
    ticker->stop();
}

void MonitorWindow::keyPressEvent(QKeyEvent *event) {
    // Space held down talks, as in a call.
    if (event->key() == Qt::Key_Space && !event->isAutoRepeat()) monitor.talk(true);
    else QWidget::keyPressEvent(event);
}

void MonitorWindow::keyReleaseEvent(QKeyEvent *event) {
    if (event->key() == Qt::Key_Space && !event->isAutoRepeat()) monitor.talk(false);
    else QWidget::keyReleaseEvent(event);
}
