#include "SettingsDialog.h"

#include <QAction>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QRegularExpressionValidator>
#include <QResizeEvent>
#include <QScrollArea>
#include <QScrollBar>
#include <QSpinBox>
#include <QVBoxLayout>

#include "Camera.h"
#include "Config.h"
#include "Engine.h"
#include "Relay.h"
#include "Icons.h"
#include "Switch.h"
#include "Theme.h"

namespace {
/** A section: its title above a card, as in the Android app's settings. */
QVBoxLayout *section(QVBoxLayout *page, const QString &title) {
    auto *label = new QLabel(title);
    label->setObjectName("overline");
    QFont font = label->font();
    font.setWeight(QFont::DemiBold);
    label->setFont(font);
    label->setContentsMargins(4, 6, 0, 0);
    page->addWidget(label);
    auto *card = new QFrame;
    card->setObjectName("card");
    auto *layout = new QVBoxLayout(card);
    layout->setContentsMargins(16, 14, 16, 16);
    layout->setSpacing(6);
    page->addWidget(card);
    return layout;
}

QLabel *hint(const QString &text) {
    auto *label = new QLabel(text);
    label->setObjectName("variant");
    label->setWordWrap(true);
    return label;
}

/** A field with its name above it. */
void field(QVBoxLayout *card, const QString &name, QWidget *widget) {
    if (card->count()) card->addSpacing(6);
    card->addWidget(new QLabel(name));
    card->addWidget(widget);
}

/** A switch at the right of its name, and of a hint below the name when given. */
Switch *toggle(QVBoxLayout *card, const QString &name, bool on, const QString &note = {}) {
    if (card->count()) card->addSpacing(6);
    auto *text = new QVBoxLayout;
    text->setSpacing(2);
    auto *label = new QLabel(name);
    label->setWordWrap(true);
    text->addWidget(label);
    if (!note.isEmpty()) text->addWidget(hint(note));
    auto *s = new Switch;
    s->setAccessibleName(name);
    s->setChecked(on);
    auto *row = new QHBoxLayout;
    row->setSpacing(16);
    row->addLayout(text, 1);
    row->addWidget(s, 0, Qt::AlignVCenter);
    card->addLayout(row);
    return s;
}

/**
 * A scroll area whose page is as high as its wrapped texts need at the width it gets;
 * QScrollArea alone sizes it by its size hint, which squeezes texts that wrap to more lines.
 */
class Page : public QScrollArea {
public:
    Page() {
        setWidgetResizable(true);
        setFrameShape(QFrame::NoFrame);
        setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    }
    /** The page's height at this width, scroll bar left out. */
    int contentHeight(int width) const {
        QLayout *l = widget()->layout();
        return l->hasHeightForWidth() ? l->totalHeightForWidth(width) : l->totalSizeHint().height();
    }

    /** Sets the page; its height follows its texts, also when they change. */
    void setPage(QWidget *page) {
        setWidget(page);
        page->installEventFilter(this);
    }

protected:
    void resizeEvent(QResizeEvent *e) override {
        QScrollArea::resizeEvent(e);
        fit();
    }
    bool eventFilter(QObject *o, QEvent *e) override {
        // A text that now wraps to more lines, such as the relay's status, or a new width.
        if (o == widget() && (e->type() == QEvent::LayoutRequest || e->type() == QEvent::Resize))
            fit();
        return QScrollArea::eventFilter(o, e);
    }

private:
    /**
     * At the width the page really has: with styles that lay the scroll bar over the page, such
     * as Kvantum, it differs from the viewport's.
     */
    void fit() {
        QWidget *page = widget();
        if (!page) return;
        int height = contentHeight(page->width());
        if (page->minimumHeight() != height) page->setMinimumHeight(height);
    }
};

/** A fact about the app: its icon and name at the left, its value at the right. */
void info(QVBoxLayout *card, const QString &icon, const QString &name, QWidget *value,
          const QColor &color) {
    if (card->count()) card->addSpacing(4);
    auto *mark = new QLabel;
    mark->setPixmap(
        Icons::tinted(icon, color, color).pixmap(QSize(20, 20), mark->devicePixelRatioF()));
    auto *row = new QHBoxLayout;
    row->setSpacing(12);
    row->addWidget(mark);
    row->addWidget(new QLabel(name), 1);
    row->addWidget(value);
    card->addLayout(row);
}
}  // namespace

SettingsDialog::SettingsDialog(Config &config, const Engine *engine, QWidget *parent)
    : QDialog(parent), config(config), engine(engine) {
    setWindowTitle(tr("Settings"));
    auto *outer = new QVBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 16);
    // The sections scroll on small screens; the buttons stay below them.
    auto *scroll = new Page;
    auto *content = new QWidget;
    content->setObjectName("settingsPage");
    scroll->setPage(content);
    outer->addWidget(scroll, 1);
    auto *page = new QVBoxLayout(content);
    page->setContentsMargins(16, 12, 16, 0);
    page->setSpacing(8);

    QVBoxLayout *connection = section(page, tr("Connection"));
    name = new QLineEdit(config.name());
    name->setMaxLength(48);
    field(connection, tr("Name on the network"), name);

    key = new QLineEdit(config.key());
    key->setEchoMode(QLineEdit::Password);
    QAction *show = key->addAction(
        Icons::tinted("visibility", key->palette().color(QPalette::Active, QPalette::Text),
                      key->palette().color(QPalette::Disabled, QPalette::Text)),
        QLineEdit::TrailingPosition);
    show->setCheckable(true);
    show->setToolTip(tr("Show the key"));
    connect(show, &QAction::toggled, this, [this](bool on) {
        key->setEchoMode(on ? QLineEdit::Normal : QLineEdit::Password);
    });
    field(connection, tr("Intercom key"), key);
    connection->addWidget(hint(tr("The same key as on the kiosks (Kiosk Satellite → Intercom).")));

    port = new QSpinBox;
    port->setRange(1024, 65534);  // the encrypted endpoint takes the next one
    port->setValue(config.port());
    field(connection, tr("Port"), port);

    tls = toggle(connection, tr("TLS encryption"), config.tls(),
                 tr("Must match “Encrypt communications” on the kiosk. Calls then come in on the "
                    "port after the one above."));

    QVBoxLayout *away = section(page, tr("Calls away from home"));
    relay = toggle(away, tr("Calls away from home"), config.relayOn(),
                   tr("Through the “Intercom Gateway for Kiosk Satellite” app in Home Assistant. "
                      "Create the token in Home Assistant under Profile → Security → Long-lived "
                      "access tokens."));
    relayUrl = new QLineEdit(config.relayUrl());
    relayUrl->setPlaceholderText(QStringLiteral("https://ha.example.org"));
    field(away, tr("Home Assistant address"), relayUrl);
    away->addWidget(hint(tr("The address Home Assistant is reached at from outside, with https://.")));
    relayToken = new QLineEdit(config.relayToken());
    relayToken->setEchoMode(QLineEdit::Password);
    field(away, tr("Long-lived access token"), relayToken);
    shownSlug = config.relaySlug();
    relaySlug = new QLineEdit(shownSlug);
    relaySlug->setValidator(
        new QRegularExpressionValidator(QRegularExpression("[a-z0-9_]*"), relaySlug));
    field(away, tr("App slug"), relaySlug);
    away->addWidget(hint(tr("Picked up on the home network by itself; otherwise copy it from the "
                            "gateway's settings page.")));
    away->addSpacing(6);
    relayState = hint({});
    away->addWidget(relayState);
    for (QWidget *w : {static_cast<QWidget *>(relayUrl), static_cast<QWidget *>(relayToken),
                       static_cast<QWidget *>(relaySlug)})
        w->setEnabled(relay->isChecked());
    connect(relay, &Switch::toggled, this, [this](bool on) {
        for (QWidget *w : {static_cast<QWidget *>(relayUrl), static_cast<QWidget *>(relayToken),
                           static_cast<QWidget *>(relaySlug)})
            w->setEnabled(on);
        validate();
    });
    connect(relayUrl, &QLineEdit::textChanged, this, &SettingsDialog::validate);
    connect(relayToken, &QLineEdit::textChanged, this, &SettingsDialog::validate);
    if (engine) connect(engine, &Engine::changed, this, &SettingsDialog::showRelay);
    showRelay();

    QVBoxLayout *calls = section(page, tr("Calls"));
    announcements = toggle(calls, tr("Receive announcements"), config.acceptAnnouncements());
    pushToTalk = toggle(calls, tr("Push to talk"), config.pushToTalk(),
                        tr("Off: the microphone opens when a call connects."));
    video = toggle(calls, tr("Video calls"), config.video());

    camera = new QComboBox;
    camera->addItem(tr("Default camera"), QString());
    for (const auto &[id, description] : Camera::devices()) camera->addItem(description, id);
    camera->setCurrentIndex(std::max(0, camera->findData(config.camera())));
    camera->setEnabled(video->isChecked());
    connect(video, &Switch::toggled, camera, &QWidget::setEnabled);
    field(calls, tr("Camera"), camera);

    quality = new QComboBox;
    quality->addItem(tr("Low (640 × 480, 15 fps)"), QStringLiteral("low"));
    quality->addItem(tr("Medium (640 × 480, 24 fps)"), QStringLiteral("medium"));
    quality->addItem(tr("High (1280 × 720, 30 fps)"), QStringLiteral("high"));
    quality->setCurrentIndex(std::max(0, quality->findData(config.videoQuality())));
    quality->setEnabled(video->isChecked());
    connect(video, &Switch::toggled, quality, &QWidget::setEnabled);
    field(calls, tr("Video quality"), quality);

    QVBoxLayout *desktop = section(page, tr("Desktop"));
    startHidden = toggle(desktop, tr("Start in the system tray"), config.startHidden());

    Theme::Colors colors = Theme::colors(palette());
    QVBoxLayout *about = section(page, tr("Info"));
    info(about, "info", tr("Version"), hint(QStringLiteral(APP_VERSION)), colors.textVariant);
    info(about, "person", tr("Maintainer"), hint(QStringLiteral("Peter Meiser")),
         colors.textVariant);
    // The source and issues, opened in the browser.
    const QString repo = QStringLiteral("github.com/meiser79/intercom-satellite-desktop");
    auto *link = new QLabel(QStringLiteral("<a href=\"https://%1\" style=\"color:%2; "
                                           "text-decoration:none\">%1</a>")
                                .arg(repo, colors.primary.name()));
    link->setOpenExternalLinks(true);
    link->setToolTip(QStringLiteral("https://") + repo);
    info(about, "github", QStringLiteral("GitHub"), link, colors.textVariant);

    buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    connect(name, &QLineEdit::textChanged, this, &SettingsDialog::validate);
    connect(key, &QLineEdit::textChanged, this, &SettingsDialog::validate);
    page->addStretch(1);
    buttons->setContentsMargins(16, 8, 16, 0);
    outer->addWidget(buttons);

    Theme::style(buttons);
    Theme::apply(this);
    for (Switch *s : {tls, announcements, pushToTalk, video, relay, startHidden})
        s->setColors(colors.primary, colors.onPrimary, colors.card, colors.outline);
    // As high as the wrapped hints need at this width.
    setMinimumWidth(530);
    int height = scroll->contentHeight(530 - scroll->verticalScrollBar()->sizeHint().width());
    resize(530, std::min(height + buttons->sizeHint().height() + 32, 720));
    validate();
}

void SettingsDialog::validate() {
    bool ok = !name->text().trimmed().isEmpty() && !key->text().trimmed().isEmpty();
    if (relay->isChecked())
        ok = ok && Relay::validUrl(relayUrl->text()) && !relayToken->text().trimmed().isEmpty();
    buttons->button(QDialogButtonBox::Ok)->setEnabled(ok);
}

void SettingsDialog::showRelay() {
    // A slug the gateway announced meanwhile, unless the user typed one.
    if (relaySlug->text() == shownSlug && config.relaySlug() != shownSlug) {
        shownSlug = config.relaySlug();
        relaySlug->setText(shownSlug);
    }
    const Relay *r = engine ? engine->relayClient() : nullptr;
    relayState->setText(engine || !config.relayOn() ? relayStatus(r, config.relayOn())
                                                    : tr("Connects when the intercom is on."));
}

namespace {
/** A status with the reason Home Assistant or the gateway gave, as they gave it. */
QString withDetail(const QString &status, const QString &detail) {
    return detail.isEmpty() ? status : status + " (" + detail + ")";
}
} // namespace

QString SettingsDialog::relayStatus(const Relay *r, bool on) {
    if (!on) return tr("Off.");
    if (!r) return tr("Connects when the intercom is on.");
    switch (r->state()) {
    case Relay::State::Off: return tr("Off.");
    case Relay::State::Paused: return tr("At home: the kiosks are reached directly.");
    case Relay::State::Connected: {
        int kiosks = r->kiosks().size();
        return r->port() > 0
                   ? tr("Connected: %n kiosk(s), reachable at port %1.", nullptr, kiosks)
                         .arg(r->port())
                   : tr("Connected: %n kiosk(s); kiosks cannot call this app, the gateway has no "
                        "port free.",
                        nullptr, kiosks);
    }
    case Relay::State::Connecting:
        if (r->problem() == Relay::Problem::None) return tr("Connecting …");
        break;
    case Relay::State::Failed:
        break;
    }
    switch (r->problem()) {
    case Relay::Problem::Token: return tr("Home Assistant rejected the token.");
    case Relay::Problem::NoSlug:
        return tr("The gateway app is not known yet. Connect to the home network once or enter "
                  "its slug.");
    case Relay::Problem::NoGateway:
        return tr("The gateway app was not found. Is it installed and started?");
    case Relay::Problem::Key: return tr("The gateway refused this app: the intercom key differs.");
    case Relay::Problem::Refused:
        return withDetail(tr("The gateway refused this app."), r->detail());
    case Relay::Problem::HaUnreachable:
        return tr("Home Assistant cannot be reached. Check the address and the internet "
                  "connection.");
    case Relay::Problem::HaTls:
        return tr("The secure connection to Home Assistant failed. Is the certificate valid?");
    case Relay::Problem::HaSilent: return tr("Home Assistant does not answer.");
    case Relay::Problem::HaClosed: return tr("Home Assistant closed the connection.");
    case Relay::Problem::HaError:
        return withDetail(tr("Home Assistant refused the request."), r->detail());
    case Relay::Problem::GatewaySilent:
        return tr("The gateway does not answer. Is the gateway app started?");
    case Relay::Problem::GatewayFailed:
        return tr("The connection to the gateway failed. Is the gateway app up to date?");
    case Relay::Problem::None: break;
    }
    return tr("Connecting …");
}

bool SettingsDialog::save() {
    QString n = name->text().trimmed(), k = key->text().trimmed();
    bool restart = n != config.name() || k != config.key() || port->value() != config.port() ||
                   tls->isChecked() != config.tls();
    config.setIdentity(n, k);
    config.setPort(port->value());
    config.setTls(tls->isChecked());
    config.setVideo(video->isChecked());
    config.setCamera(camera->currentData().toString());
    config.setVideoQuality(quality->currentData().toString());
    config.setAcceptAnnouncements(announcements->isChecked());
    config.setPushToTalk(pushToTalk->isChecked());
    config.setStartHidden(startHidden->isChecked());
    QString url = relayUrl->text().trimmed(), token = relayToken->text().trimmed(),
            slug = relaySlug->text().trimmed();
    relayEdited = relay->isChecked() != config.relayOn() || url != config.relayUrl() ||
                  token != config.relayToken() || slug != config.relaySlug();
    config.setRelay(relay->isChecked(), url, token, slug);
    return restart;
}
