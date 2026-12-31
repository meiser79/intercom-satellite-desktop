#include "BabyMonitor.h"

#include <QDateTime>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkReply>
#include <QRegularExpression>
#include <QWebSocketHandshakeOptions>

#include <algorithm>

#include "Config.h"
#include "Log.h"
#include "Tls.h"
#include "Wire.h"

namespace {
constexpr auto CALL = "babymonitor";
constexpr double METER_LOW_DB = -80.0, METER_HIGH_DB = -10.0;
/** How often the arriving room's level tells the window, and when it counts as gone. */
constexpr qint64 HEARD_EVERY_MS = 500, HEARD_STALE_MS = 1000;

QString text(const QJsonObject &o) {
    return QString::fromUtf8(QJsonDocument(o).toJson(QJsonDocument::Compact));
}

qint64 now() { return QDateTime::currentMSecsSinceEpoch(); }
}  // namespace

BabyMonitor::BabyMonitor(Config &config, Wire &wire, Hooks hooks, QObject *parent, quint16 port,
                         int retryMs, int lostAlarmMs)
    : QObject(parent),
      config(config),
      wire(wire),
      hooks(std::move(hooks)),
      port(port),
      retryMs(retryMs),
      lostAlarmMs(lostAlarmMs) {
    retry.setSingleShot(true);
    connect(&retry, &QTimer::timeout, this, [this] {
        if (current && !socket) connectNow();
    });
    lostTimer.setSingleShot(true);
    connect(&lostTimer, &QTimer::timeout, this, [this] {
        moving = false;
        if (current && !isLinked) raise(tr("Baby monitor lost the connection to %1.").arg(name()));
        emit changed();
    });
    connect(&pings, &QTimer::timeout, this, [this] {
        if (!socket || !isLinked) return;
        // A link to an address this computer has left may stay silent for long before it breaks.
        if (lastHeard.elapsed() > SILENT_MS) socket->abort();
        else socket->ping();
    });
    connect(&microphone, &Audio::frame, this, [this](const QByteArray &f) {
        if (socket && isTalking) socket->sendBinaryMessage(encoder ? encoder->encode(f) : f);
    });
    heardAt.invalidate();
}

BabyMonitor::~BabyMonitor() {
    if (socket) {
        socket->disconnect(this);
        socket->abort();
        delete socket;
    }
}

QString BabyMonitor::name() const {
    if (!current) return tr("Kiosk");
    return hooks.display ? hooks.display(*current) : current->name;
}

QString BabyMonitor::base(const Peer &p, bool secure) const {
    QString h = p.host.contains(':') ? "[" + p.host + "]" : p.host;
    return QString(secure ? "https://" : "http://") + h + ":" +
           QString::number(p.monitorPort > 0 ? p.monitorPort : port);
}

QString BabyMonitor::target(const Peer &p) const {
    return base(p, config.tls()) + (p.viaRelay ? " relay" : "");
}

double BabyMonitor::share(double db) {
    return std::clamp((db - METER_LOW_DB) / (METER_HIGH_DB - METER_LOW_DB), 0.0, 1.0);
}

double BabyMonitor::heardShare() const {
    if (!heardAt.isValid() || heardAt.elapsed() > HEARD_STALE_MS) return 0;
    return share(heardDb);
}

// ---- the probe

void BabyMonitor::probe(const Peer &p, std::function<void(Probe)> done) {
    if (p.viaRelay) relayNet.setProxy(hooks.proxy(p));
    QNetworkAccessManager &m = p.viaRelay ? relayNet : net;
    // A plugin set to the other encryption fails the handshake, or lets it hang until the
    // timeout: it is asked the other way at the same time, and shown as such rather than as
    // missing. Only one of the two reaches its HTTP, so its one probe a second allows both.
    struct Answers {
        int left = 2;
        std::optional<Probe> mine;
        bool otherAnswered = false;
        /** Asked again within a second, as right after it was found: the last answer stays. */
        bool busy = false;
        bool decided = false;
    };
    auto answers = std::make_shared<Answers>();
    QString key = Wire::fingerprint(config.key());
    auto finish = [answers, done] {
        if (answers->decided) return;
        if (answers->mine) {
            answers->decided = true;
            return done(*answers->mine);
        }
        if (answers->left > 0) return;
        answers->decided = true;
        if (answers->busy && !answers->otherAnswered) return;
        done(answers->otherAnswered ? Probe::OtherTls : Probe::None);
    };
    for (bool secure : {config.tls(), !config.tls()}) {
        bool mine = secure == config.tls();
        QNetworkRequest request(QUrl(base(p, secure) + "/babymonitor/identity"));
        request.setTransferTimeout(PROBE_MS);
        if (secure) request.setSslConfiguration(Tls::client());
        QNetworkReply *reply = m.get(request);
        connect(reply, &QNetworkReply::finished, this, [reply, answers, mine, key, finish] {
            reply->deleteLater();
            answers->left--;
            int code = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            if (mine && reply->error() == QNetworkReply::NoError && code == 200) {
                QJsonObject j = QJsonDocument::fromJson(reply->readAll()).object();
                answers->mine = j.value("key").toString() == key ? Probe::Available : Probe::OtherKey;
            } else if (mine && code == 429) {
                answers->busy = true;
            } else if (!mine && code > 0) {
                // Any answer over HTTP says it is there that way, also one asked too often.
                answers->otherAnswered = true;
            }
            finish();
        });
    }
}

// ---- listening

void BabyMonitor::start(const Peer &p) {
    if (current) stop();
    current = p;
    startedAt = now();
    wasEverLinked = false;
    alarmReason.clear();
    pausedReason.clear();
    alertCount = 0;
    isAlways = false;
    isGateOpen = false;
    gateChanged = startedAt;
    levelDb = VoxGate::SILENCE_DB;
    floorDb = VoxGate::MIN_FLOOR_DB;
    double saved = config.monitorThreshold(p.id);
    aboveFloorDb = saved > 0 ? saved : VoxGate::DEFAULT_ABOVE_FLOOR_DB;
    if (!player.start(false)) qCWarning(lcMonitor).noquote() << "sound:" << player.problem();
    qCInfo(lcMonitor).noquote() << "listening to" << name();
    connectNow();
    emit changed();
}

void BabyMonitor::stop() {
    if (!current) return;
    Peer p = *current;
    talk(false);
    current.reset();
    generation++;
    retry.stop();
    lostTimer.stop();
    pings.stop();
    moving = false;
    if (socket) {
        socket->disconnect(this);
        socket->close(QWebSocketProtocol::CloseCodeNormal, "stopped");
        socket->deleteLater();
        socket = nullptr;
    }
    isLinked = false;
    alarmReason.clear();
    player.stop();
    qCInfo(lcMonitor).noquote() << "stopped listening";
    config.addHistory({
        {"id", p.id},
        {"name", p.name.isEmpty() ? config.knownName(p.id) : p.name},
        {"host", p.host},
        {"out", true},
        {"monitor", true},
        {"at", startedAt},
        {"seconds", wasEverLinked ? qMax<qint64>(0, (now() - startedAt) / 1000) : 0},
        {"result", tr("Baby monitor stopped")},
    });
    emit historyChanged();
    emit changed();
}

void BabyMonitor::silence() {
    if (alarmReason.isEmpty()) return;
    alarmReason.clear();
    emit changed();
}

void BabyMonitor::levels(bool on) {
    wantLevels = on;
    if (socket && isLinked) socket->sendTextMessage(text({{"type", "levels"}, {"on", on}}));
}

void BabyMonitor::playAlways(bool on) {
    isAlways = on;
    sendGate();
    emit changed();
}

void BabyMonitor::setThresholdShare(double at) {
    double db = METER_LOW_DB + std::clamp(at, 0.0, 1.0) * (METER_HIGH_DB - METER_LOW_DB) - floorDb;
    aboveFloorDb = VoxGate::clampThreshold(db);
    if (current) config.setMonitorThreshold(current->id, aboveFloorDb);
    sendGate();
    emit changed();
}

void BabyMonitor::sendGate() {
    if (socket && isLinked)
        socket->sendTextMessage(
            text({{"type", "gate"}, {"aboveFloorDb", aboveFloorDb}, {"always", isAlways}}));
}

void BabyMonitor::talk(bool on) {
    if (on == isTalking) return;
    if (on && (!socket || !isLinked || (hooks.busy && hooks.busy()))) return;
    isTalking = on;
    if (on) {
        socket->sendTextMessage(text({{"type", "talk"}, {"on", true}}));
        if (!microphone.start(true, false))
            qCWarning(lcMonitor).noquote() << "microphone:" << microphone.problem();
        microphone.setSending(true);
    } else {
        microphone.stop();
        if (socket) socket->sendTextMessage(text({{"type", "talk"}, {"on", false}}));
    }
    emit changed();
}

void BabyMonitor::connectNow() {
    if (!current) return;
    const Peer &p = *current;
    int gen = ++generation;
    triedTo = target(p);
    if (!p.viaRelay && hooks.local && !hooks.local()) {
        // A kiosk at home is not tried over another network; the relay brings it.
        retry.start(retryMs);
        return;
    }
    auto *ws = new QWebSocket(QString(), QWebSocketProtocol::VersionLatest, this);
    socket = ws;
    if (p.viaRelay) ws->setProxy(hooks.proxy(p));
    else ws->setProxy(QNetworkProxy::NoProxy);
    if (config.tls()) ws->setSslConfiguration(Tls::client());
    connect(ws, &QWebSocket::connected, this, [this, gen] { opened(gen); });
    connect(ws, &QWebSocket::textMessageReceived, this,
            [this, gen](const QString &t) { message(gen, t); });
    connect(ws, &QWebSocket::binaryMessageReceived, this,
            [this, gen](const QByteArray &b) { room(gen, b); });
    connect(ws, &QWebSocket::pong, this, [this, gen] {
        if (gen == generation) lastHeard.restart();
    });
    connect(ws, &QWebSocket::disconnected, this, [this, gen, ws] {
        // A close from the plugin on a link that was up says it stopped, as 1001 when it stops;
        // a broken link has no close frame, which Qt leaves as 1000 or 1006.
        QWebSocketProtocol::CloseCode code = ws->closeCode();
        bool byPlugin = gen == generation && isLinked &&
                        code != QWebSocketProtocol::CloseCodeNormal &&
                        code != QWebSocketProtocol::CloseCodeAbnormalDisconnection;
        ws->deleteLater();
        lost(gen, byPlugin);
    });
    // A refused or failed handshake.
    connect(ws, &QWebSocket::errorOccurred, this, [this, gen, ws] {
        if (ws->state() == QAbstractSocket::ConnectedState) return;
        ws->deleteLater();
        lost(gen, false);
    });
    QUrl url(base(p, config.tls()).replace(QRegularExpression("^http"), "ws") +
             "/babymonitor/listen?token=" +
             QString::fromLatin1(QUrl::toPercentEncoding(wire.token(CALL, config.id()))));
    QWebSocketHandshakeOptions options;
    // Through the relay the room comes as G.722, a quarter of the data.
    if (p.viaRelay) options.setSubprotocols({G722::PROTOCOL});
    ws->open(QNetworkRequest(url), options);
}

void BabyMonitor::opened(int gen) {
    if (gen != generation || !current) return;
    bool g722 = socket && socket->subprotocol() == G722::PROTOCOL;
    encoder = g722 ? std::make_unique<G722::Encoder>() : nullptr;
    decoder = g722 ? std::make_unique<G722::Decoder>() : nullptr;
    linkedTo = target(*current);
    isLinked = true;
    wasEverLinked = true;
    lostTimer.stop();
    moving = false;
    lastHeard.start();
    pings.start(PING_MS);
    qCInfo(lcMonitor).noquote() << "linked to" << name() << (current->viaRelay ? "through the relay" : "directly")
                                << (g722 ? "as G.722" : "");
    sendGate();
    socket->sendTextMessage(text({{"type", "levels"}, {"on", wantLevels}}));
    emit changed();
}

void BabyMonitor::message(int gen, const QString &t) {
    if (gen != generation) return;
    lastHeard.restart();
    QJsonObject m = QJsonDocument::fromJson(t.toUtf8()).object();
    QString type = m.value("type").toString();
    if (type == "level") {
        levelDb = m.value("db").toDouble(VoxGate::SILENCE_DB);
        floorDb = m.value("floor").toDouble(VoxGate::MIN_FLOOR_DB);
    } else if (type == "gate") {
        gate(m.value("open").toBool());
    } else if (type == "paused") {
        pausedReason = m.value("reason").toString("paused");
        raise(pausedReason == "muted" ? tr("The microphone of %1 is muted.").arg(name())
                                      : tr("The microphone of %1 does not deliver sound.").arg(name()));
    } else if (type == "resumed") {
        pausedReason.clear();
    } else {
        return;
    }
    emit changed();
}

void BabyMonitor::room(int gen, const QByteArray &bytes) {
    if (gen != generation) return;
    lastHeard.restart();
    // Decoded even during a call, so G.722 keeps its state.
    QByteArray pcm = decoder ? decoder->decode(bytes) : bytes;
    // Not while talking back, like a walkie-talkie.
    if (!isTalking && !(hooks.busy && hooks.busy())) player.play(pcm);
    heardDb = VoxGate::dbfs(pcm);
    heardAt.start();
    // The room's level, no faster than it can follow.
    if (!heardShown.isValid() || heardShown.elapsed() >= HEARD_EVERY_MS) {
        heardShown.start();
        emit changed();
    }
}

void BabyMonitor::gate(bool open) {
    if (open == isGateOpen) return;
    qint64 t = now();
    if (open && t - gateChanged >= QUIET_BEFORE_ALERT_MS) {
        alertCount++;
        emit alert();
    }
    isGateOpen = open;
    gateChanged = t;
}

void BabyMonitor::lost(int gen, bool closedByPlugin) {
    if (gen != generation || !current) return;
    generation++;
    socket = nullptr;
    pings.stop();
    bool was = isLinked;
    isLinked = false;
    if (isTalking) talk(false);
    if (isGateOpen) gate(false);
    if (was)
        qCInfo(lcMonitor).noquote() << (closedByPlugin ? "the sender stopped:" : "lost the link to")
                                    << name();
    if (wasEverLinked) {
        if (closedByPlugin) raise(tr("The baby monitor on %1 stopped.").arg(name()));
        else if (was && !lostTimer.isActive()) lostAlarm(lostAlarmMs);
    }
    retry.start(retryMs);
    emit changed();
}

void BabyMonitor::lostAlarm(int ms) { lostTimer.start(ms); }

void BabyMonitor::raise(const QString &reason) {
    if (!alarmReason.isEmpty()) return;
    alarmReason = reason;
    qCWarning(lcMonitor).noquote() << "alarm:" << reason;
    emit alarmRaised(reason);
}

void BabyMonitor::follow(const std::optional<Peer> &now) {
    if (!current || !now || now->id != current->id) return;
    current = *now;
    QString to = target(*now);
    // Only a new way: a room that cannot be reached is tried again as before.
    if (to == (isLinked ? linkedTo : triedTo)) return;
    if (moving && !isLinked) {
        // A new way after this computer's network changed: the room's time starts now.
        moving = false;
        lostAlarm(lostAlarmMs);
    }
    if (isLinked) {
        qCInfo(lcMonitor).noquote() << name() << "moved, following it";
        if (isTalking) talk(false);
        if (isGateOpen) gate(false);
        // The room's time runs from here, as for a link that broke: the new way may fail too.
        if (!lostTimer.isActive()) lostAlarm(lostAlarmMs);
    }
    reconnectNow();
    emit changed();
}

void BabyMonitor::networkChanged() {
    if (!current) return;
    bool was = isLinked;
    if (was) {
        if (isTalking) talk(false);
        if (isGateOpen) gate(false);
        isLinked = false;
    }
    // Also a link the change broke a moment before.
    if (was || lostTimer.isActive() || moving) {
        moving = true;
        lostAlarm(MOVING_MS);
        emit changed();
    }
    reconnectNow();
}

void BabyMonitor::reconnectNow() {
    if (!current) return;
    generation++;
    pings.stop();
    if (socket) {
        socket->disconnect(this);
        socket->abort();
        socket->deleteLater();
        socket = nullptr;
    }
    isLinked = false;
    retry.stop();
    connectNow();
}
