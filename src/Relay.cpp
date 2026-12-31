#include "Relay.h"

#include <QHostAddress>
#include <QDateTime>
#include <QJsonDocument>
#include <QNetworkInformation>
#include <QNetworkRequest>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QTcpSocket>
#include <QUrl>
#include <QWebSocket>
#include <QtEndian>

#include "Log.h"

namespace {
constexpr int MAX_STREAMS = 64;
constexpr qint64 CHUNK = 16384;
/** The SOCKS user name; the password is the secret made at each start. */
constexpr char SOCKS_USER[] = "relay";
/** Where a SOCKS connection is: greeting, sign-in, request, done. */
enum SocksPhase { Greeting, SignIn, Request, Done };

QString text(const QJsonObject &o) {
    return QString::fromUtf8(QJsonDocument(o).toJson(QJsonDocument::Compact));
}

/** ws:// or wss:// for Home Assistant's http:// or https:// address. */
QString socketBase(const QString &base) {
    QString b = base;
    return b.replace(QRegularExpression("^http", QRegularExpression::CaseInsensitiveOption), "ws");
}

/** The problem behind a socket error before anything was up. */
Relay::Problem networkProblem(QAbstractSocket::SocketError e) {
    switch (e) {
    case QAbstractSocket::HostNotFoundError:
    case QAbstractSocket::ConnectionRefusedError:
    case QAbstractSocket::SocketTimeoutError:
    case QAbstractSocket::NetworkError:
        return Relay::Problem::HaUnreachable;
    case QAbstractSocket::SslHandshakeFailedError:
    case QAbstractSocket::SslInternalError:
    case QAbstractSocket::SslInvalidUserDataError:
        return Relay::Problem::HaTls;
    default:
        return Relay::Problem::HaClosed;
    }
}

const char *name(Relay::Problem p) {
    switch (p) {
    case Relay::Problem::None: return "none";
    case Relay::Problem::Token: return "token";
    case Relay::Problem::NoSlug: return "no slug";
    case Relay::Problem::NoGateway: return "no gateway";
    case Relay::Problem::Key: return "key";
    case Relay::Problem::Refused: return "refused";
    case Relay::Problem::HaUnreachable: return "Home Assistant unreachable";
    case Relay::Problem::HaTls: return "Home Assistant TLS";
    case Relay::Problem::HaSilent: return "Home Assistant silent";
    case Relay::Problem::HaClosed: return "Home Assistant closed";
    case Relay::Problem::HaError: return "Home Assistant error";
    case Relay::Problem::GatewaySilent: return "gateway silent";
    case Relay::Problem::GatewayFailed: return "gateway failed";
    }
    return "?";
}

const char *name(Relay::State s) {
    switch (s) {
    case Relay::State::Off: return "OFF";
    case Relay::State::Paused: return "PAUSED";
    case Relay::State::Connecting: return "CONNECTING";
    case Relay::State::Connected: return "CONNECTED";
    case Relay::State::Failed: return "FAILED";
    }
    return "?";
}
}  // namespace

Relay::Relay(Settings s, QObject *parent) : QObject(parent), settings(std::move(s)) {
    settings.base = settings.base.trimmed();
    while (settings.base.endsWith('/')) settings.base.chop(1);
    settings.haToken = settings.haToken.trimmed();
    settings.slug = settings.slug.trimmed();
    waitTimer.setSingleShot(true);
    retryTimer.setSingleShot(true);
    connect(&retryTimer, &QTimer::timeout, this, &Relay::connectNow);
    connect(&ackTimer, &QTimer::timeout, this, [this] {
        for (Stream *s : std::as_const(streams))
            if (s->got > s->ackSent) ack(s);
        if (retained > 0 && QDateTime::currentMSecsSinceEpoch() - ackWaitSince > STALL_MS)
            reconnect(QString("no acknowledgement from the gateway for %1 s").arg(STALL_MS / 1000));
    });
    connect(&waitTimer, &QTimer::timeout, this, [this] {
        if (tunnel) fail(Problem::GatewaySilent, "no answer from the gateway");
        else fail(Problem::HaSilent, "no answer from Home Assistant");
    });
    connect(&validateTimer, &QTimer::timeout, this, [this] {
        if (!ha || !tunnelUp) return;
        int id = ++nextCommand;
        validateId = id;
        ha->sendTextMessage(text({{"id", id},
                                  {"type", "supervisor/ingress/validate_session"},
                                  {"session", session}}));
    });
    connect(&pingTimer, &QTimer::timeout, this, &Relay::ping);
    lostTimer.setSingleShot(true);
    connect(&lostTimer, &QTimer::timeout, this, [this] {
        if (!lostAt) return;
        if (!streams.isEmpty())
            qCInfo(lcRelay) << streams.size() << "stream(s) closed, not resumed in time";
        dropAll();
    });
    settleTimer.setSingleShot(true);
    connect(&settleTimer, &QTimer::timeout, this, [this] {
        if (busy && busy()) {
            heldWhy = settleWhy;
            heldAt = settleAt;
            return;
        }
        reconnect(settleWhy);
    });
    pongTimer.setSingleShot(true);
    connect(&pongTimer, &QTimer::timeout, this, &Relay::pongMissing);
    connect(&socks, &QTcpServer::newConnection, this, &Relay::socksAccept);
    QByteArray r(16, '\0');
    QRandomGenerator::system()->fillRange(reinterpret_cast<quint32 *>(r.data()), 4);
    secret = QString::fromLatin1(r.toHex());
}

Relay::~Relay() { stop(); }

bool Relay::validUrl(const QString &url) {
    // https only: the Home Assistant token goes along and would cross the internet in plain text.
    QString u = url.trimmed().toLower();
    return u.startsWith("https://") && u.size() > 8;
}

bool Relay::validSlug(const QString &slug) {
    static const QRegularExpression re("^[a-z0-9_]+$");
    return re.match(slug).hasMatch();
}

bool Relay::start() {
    if (running) return true;
    if (!socks.listen(QHostAddress::LocalHost, 0)) return false;
    running = true;
    watchNetwork();
    connectNow();
    return true;
}

void Relay::stop() {
    if (!running) return;
    running = false;
    heldWhy.clear();
    retryTimer.stop();
    settleTimer.stop();
    closeSession("stopped", false);
    socks.close();
    set(State::Off, Problem::None, {});
}

void Relay::setPaused(bool p) {
    if (paused == p) return;
    paused = p;
    qCInfo(lcRelay) << (p ? "paused, kiosks reached directly" : "resumed");
    if (!running) return;
    if (p) {
        retryTimer.stop();
        settleTimer.stop();
        closeSession("paused, kiosks reached directly", false);
        set(State::Paused, Problem::None, {});
    } else {
        backoffMs = 5000;
        connectNow();
    }
}

void Relay::catchUp() {
    if (heldWhy.isEmpty()) return;
    QString why = heldWhy;
    heldWhy.clear();
    // A tunnel opened since, e.g. for a call that moved into it, runs on the new network already.
    if (currentState == State::Connected && upAt >= heldAt) {
        qCInfo(lcRelay).noquote() << why + ", the tunnel came up since";
        return;
    }
    networkChange(why);
}

void Relay::reconnect(const QString &why) {
    if (!running || paused) return;
    heldWhy.clear();
    qCInfo(lcRelay).noquote() << why + ", reconnecting";
    retryTimer.stop();
    settleTimer.stop();
    backoffMs = 5000;
    connectNow();
}

void Relay::networkReconnect(const QString &why) {
    if (!running || paused) return;
    networkAt = QDateTime::currentMSecsSinceEpoch();
    reconnect(why);
}

void Relay::networkChange(const QString &why) {
    if (!running || paused) return;
    if (networkAt && QDateTime::currentMSecsSinceEpoch() - networkAt < settleMs) {
        qCInfo(lcRelay).noquote() << why + ", reconnected already";
        return;
    }
    if (busy && busy()) {
        // The call keeps its path, e.g. the tunnel over a mobile hotspot that is still there;
        // the kiosks are asked directly all the same, and the rest follows after the call.
        qCInfo(lcRelay).noquote() << why + ", the tunnel stays until the call ends";
        heldWhy = why;
        heldAt = QDateTime::currentMSecsSinceEpoch();
        emit networkChanged();
        return;
    }
    // Back home the kiosks answer directly and the relay pauses; reconnecting at once would bring
    // the tunnel up only to take it down again, and the window would switch back and forth.
    qCInfo(lcRelay).noquote() << why + ", reconnecting unless the kiosks answer directly";
    settleWhy = why;
    if (!settleTimer.isActive()) {
        settleAt = QDateTime::currentMSecsSinceEpoch();
        settleTimer.start(settleMs);
    }
    emit networkChanged();
}

/**
 * A new network, or one back after it was gone (as after standby): the old tunnel is gone with
 * it, and a retry waiting for minutes should not wait.
 */
void Relay::watchNetwork() {
    if (!QNetworkInformation::loadDefaultBackend()) return;
    QNetworkInformation *net = QNetworkInformation::instance();
    if (!net) return;
    connect(net, &QNetworkInformation::reachabilityChanged, this,
            [this, last = net->reachability()](QNetworkInformation::Reachability now) mutable {
                bool back = now == QNetworkInformation::Reachability::Online &&
                            last != QNetworkInformation::Reachability::Online;
                last = now;
                if (back) networkChange("the network is back");
            });
    connect(net, &QNetworkInformation::transportMediumChanged, this,
            [this] { networkChange("the network changed"); });
}

void Relay::measure() {
    // Not while the keepalive waits for its pong, which would count for the first.
    if (!tunnel || !tunnelUp || tunnelPongDue || measuring > 0) return;
    measuring = 3;
    measured.clear();
    measureClock.start();
    tunnel->sendTextMessage(text({{"type", "ping"}}));
}

void Relay::ping() {
    if (!tunnelUp) return;
    qint64 now = QDateTime::currentMSecsSinceEpoch();
    // Timers stand still during standby, the wall clock does not: a long gap means the computer
    // slept, and the connections are most likely gone.
    if (lastPing && now - lastPing > PING_MS + 30000) {
        lastPing = 0;
        return networkChange("woke from standby");
    }
    lastPing = now;
    if (ha) {
        haPongDue = true;
        ha->ping();
    }
    if (tunnel) {
        tunnelPongDue = true;
        tunnel->sendTextMessage(text({{"type", "ping"}}));
    }
    pongTimer.start(pongWaitMs);
}

/**
 * A gateway that does not answer is gone; so is Home Assistant when it answered before, since a
 * proxy in front of it may keep pings to itself.
 */
void Relay::pongMissing() {
    if (!tunnelUp) return;
    QString who = tunnelPongDue              ? QStringLiteral("the gateway")
                  : haPongDue && haPongs ? QStringLiteral("Home Assistant")
                                         : QString();
    if (!who.isEmpty()) reconnect("no answer to the ping from " + who);
}

QNetworkProxy Relay::proxy() const {
    if (currentState != State::Connected || !socks.isListening())
        return QNetworkProxy(QNetworkProxy::NoProxy);
    // Signed in with the secret: other processes on the computer reach 127.0.0.1 too.
    return QNetworkProxy(QNetworkProxy::Socks5Proxy, "127.0.0.1", socks.serverPort(), SOCKS_USER,
                         secret);
}

void Relay::set(State s, Problem p, const QString &detail) {
    bool change = s != currentState || p != currentProblem || detail != currentDetail;
    if (s != currentState)
        qCInfo(lcRelay).noquote() << QString("%1 -> %2%3").arg(name(currentState), name(s),
                                                               p != Problem::None
                                                                   ? QString(" (%1)").arg(name(p))
                                                                   : QString());
    currentState = s;
    currentProblem = p;
    currentDetail = detail;
    if (change) emit changed();
}

// ---------------------------------------------------------------- session

void Relay::connectNow() {
    if (!running || paused) return;
    closeSession("reconnecting");
    connecting.start();
    // The last problem stays shown while it tries again.
    set(State::Connecting, currentProblem, currentDetail);
    ha = new QWebSocket(QString(), QWebSocketProtocol::VersionLatest, this);
    connect(ha, &QWebSocket::textMessageReceived, this, &Relay::haMessage);
    connect(ha, &QWebSocket::pong, this, [this] {
        haPongDue = false;
        haPongs = true;
    });
    QWebSocket *socket = ha;
    connect(ha, &QWebSocket::errorOccurred, this, [this, socket](QAbstractSocket::SocketError e) {
        if (socket != ha) return;
        if (tunnelUp) {
            qCWarning(lcRelay).noquote() << "Home Assistant:" << socket->errorString();
            closeSession("reconnecting");
            retry(true);
        } else {
            fail(networkProblem(e), socket->errorString());
        }
    });
    connect(ha, &QWebSocket::disconnected, this, [this, socket] {
        if (socket != ha) return;
        if (tunnelUp) {
            qCWarning(lcRelay) << "Home Assistant closed the connection";
            closeSession("reconnecting");
            retry(true);
        } else {
            // Before it was up: why it failed, when the socket says.
            if (socket->error() != QAbstractSocket::UnknownSocketError) {
                fail(networkProblem(socket->error()), socket->errorString());
            } else {
                // Where in the sign-in and with what, for the log: the user cannot see more.
                static const char *steps[] = {"before its sign-in request",
                                              "after the token was sent",
                                              "while asking for the gateway app"};
                QString detail = QString("Home Assistant closed the connection %1, close code %2")
                                     .arg(steps[qBound(0, haStep, 2)])
                                     .arg(int(socket->closeCode()));
                if (!socket->closeReason().isEmpty()) detail += ": " + socket->closeReason();
                fail(Problem::HaClosed, detail);
            }
        }
    });
    haStep = 0;
    waitTimer.start(WAIT_MS);
    ha->open(QUrl(socketBase(settings.base) + "/api/websocket"));
}

void Relay::fail(Problem p, const QString &detail) {
    qCWarning(lcRelay).noquote() << QString("%1: %2").arg(name(p), detail);
    closeSession("reconnecting");
    if (!running) return;
    if (!paused) set(State::Failed, p, detail);
    // A gateway that restarts is back within a minute or so: tries every 5 seconds meanwhile.
    qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (p != Problem::GatewayFailed) restartSince = 0;
    else if (!restartSince) restartSince = now;
    if (restartSince && now - restartSince < RESTART_MS) backoffMs = 5000;
    retry(false);
}

void Relay::retry(bool wasUp) {
    if (!running || paused) return;
    if (wasUp) {
        backoffMs = 5000;
        set(State::Connecting, Problem::None, {});
        retryTimer.start(1000);
    } else {
        qCInfo(lcRelay) << "next try in" << backoffMs / 1000 << "s";
        retryTimer.start(backoffMs);
        backoffMs = std::min(backoffMs * 2, 300000);
    }
}

void Relay::closeSession(const QString &why, bool keep) {
    // What waited goes again from the kept bytes, should the next tunnel resume.
    dataQueue.clear();
    waitTimer.stop();
    ackTimer.stop();
    validateTimer.stop();
    pingTimer.stop();
    pongTimer.stop();
    haPongDue = tunnelPongDue = haPongs = false;
    lastPing = 0;
    bool wasUp = tunnelUp;
    tunnelUp = false;
    // A tunnel that was up is resumed by the next one: its streams wait, and the gateway, cut
    // without a close, waits for it too.
    bool lose = keep && running && wasUp;
    if (lose) {
        lostAt = QDateTime::currentMSecsSinceEpoch();
        lostTimer.start(RESUME_MS);
        qCInfo(lcRelay) << "tunnel lost, keeping" << streams.size() << "stream(s) to resume";
    } else if (!keep || !lostAt) {
        dropAll();
    }
    if (tunnel) {
        QPointer<QWebSocket> t = tunnel;
        tunnel = nullptr;
        t->disconnect(this);
        if (lose || (keep && lostAt)) {
            // Cut, not closed: also a try to resume that failed. A normal close would tell the
            // gateway the tunnel ends on purpose, and should it have taken this connection over
            // already, it would give up the streams that are still to be resumed.
            t->abort();
            t->deleteLater();
        } else {
            // With a reason the gateway logs; a gateway that does not answer is cut.
            t->close(QWebSocketProtocol::CloseCodeNormal, why.left(120));
            QTimer::singleShot(2000, t, [t] {
                if (t) t->abort();
            });
            QTimer::singleShot(2500, t, [t] {
                if (t) t->deleteLater();
            });
        }
    }
    if (ha) {
        QWebSocket *h = ha;
        ha = nullptr;
        h->disconnect(this);
        h->abort();
        h->deleteLater();
    }
    if (wasUp && !lose) qCInfo(lcRelay) << "tunnel closed";
}

void Relay::haMessage(const QString &message) {
    QJsonObject m = QJsonDocument::fromJson(message.toUtf8()).object();
    QString type = m.value("type").toString();
    if (type == "auth_required" && haStep == 0) {
        haStep = 1;
        waitTimer.start(WAIT_MS);
        ha->sendTextMessage(text({{"type", "auth"}, {"access_token", settings.haToken}}));
        return;
    }
    if (type == "auth_invalid") return fail(Problem::Token, m.value("message").toString());
    if (type == "auth_ok" && haStep == 1) {
        // The gateway announces its slug on the home network; without it there is nothing to ask.
        if (settings.slug.isEmpty()) return fail(Problem::NoSlug, {});
        qCInfo(lcRelay).noquote() << "signed in to Home Assistant" << took();
        haStep = 2;
        infoId = ++nextCommand;
        waitTimer.start(WAIT_MS);
        ha->sendTextMessage(text(
            {{"id", infoId}, {"type", "supervisor/ingress/info"}, {"slug", settings.slug}}));
        return;
    }
    if (type != "result") return;
    int id = m.value("id").toInt();
    bool ok = m.value("success").toBool();
    QJsonObject result = m.value("result").toObject();
    QJsonObject error = m.value("error").toObject();
    QString why = error.value("code").toString() + " " + error.value("message").toString();
    if (id == infoId) {
        if (!ok) return fail(Problem::NoGateway, "supervisor/ingress/info: " + why);
        ingressPath = result.value("ingress_url").toString();
        while (ingressPath.endsWith('/')) ingressPath.chop(1);
        if (ingressPath.isEmpty()) return fail(Problem::HaError, "no ingress path for " + settings.slug);
        sessionId = ++nextCommand;
        waitTimer.start(WAIT_MS);
        ha->sendTextMessage(text(
            {{"id", sessionId}, {"type", "supervisor/ingress/session"}, {"slug", settings.slug}}));
    } else if (id == sessionId) {
        if (!ok) return fail(Problem::HaError, "supervisor/ingress/session: " + why);
        session = result.value("session").toString();
        if (session.isEmpty()) return fail(Problem::HaError, "no ingress session");
        qCInfo(lcRelay).noquote() << "ingress session" << took();
        openTunnel();
    } else if (id == validateId && !ok) {
        qCWarning(lcRelay).noquote() << "the ingress session ended:" << why;
        closeSession("reconnecting");
        retry(true);
    }
}

void Relay::openTunnel() {
    if (paused) return;
    QNetworkRequest request(QUrl(socketBase(settings.base) + ingressPath + "/relay/tunnel"));
    request.setRawHeader("Cookie", ("ingress_session=" + session).toUtf8());
    tunnel = new QWebSocket(QString(), QWebSocketProtocol::VersionLatest, this);
    QWebSocket *t = tunnel;
    connect(t, &QWebSocket::bytesWritten, this, [this, t] {
        if (t == tunnel) drain();
    });
    connect(t, &QWebSocket::connected, this, [this, t] {
        if (t != tunnel) return;
        QJsonObject hello{{"type", "hello"},
                          {"id", settings.id},
                          {"name", settings.name},
                          {"version", settings.version},
                          {"tls", settings.tls},
                          {"token", settings.helloToken ? settings.helloToken() : QString()},
                          {"resume", QString()}};
        if (lostAt && QDateTime::currentMSecsSinceEpoch() - lostAt <= RESUME_MS) {
            QJsonObject got;
            for (const Stream *s : std::as_const(streams))
                got.insert(QString::number(s->id), double(s->got));
            hello.insert("resume", resumeSecret);
            hello.insert("got", got);
        }
        t->sendTextMessage(text(hello));
    });
    connect(t, &QWebSocket::textMessageReceived, this, &Relay::tunnelMessage);
    connect(t, &QWebSocket::binaryMessageReceived, this, &Relay::tunnelFrame);
    connect(t, &QWebSocket::errorOccurred, this, [this, t](QAbstractSocket::SocketError) {
        if (t == tunnel) tunnelEnded(t->errorString());
    });
    connect(t, &QWebSocket::disconnected, this, [this, t] {
        if (t != tunnel) return;
        qCInfo(lcRelay).noquote() << "the gateway closes the tunnel:" << int(t->closeCode())
                                  << t->closeReason();
        tunnelEnded(t->closeReason().isEmpty() ? QStringLiteral("the gateway closed the tunnel")
                                               : t->closeReason());
    });
    waitTimer.start(WAIT_MS);
    t->open(request);
}

void Relay::tunnelMessage(const QString &message) {
    QJsonObject m = QJsonDocument::fromJson(message.toUtf8()).object();
    QString type = m.value("type").toString();
    if (type == "welcome") {
        waitTimer.stop();
        tunnelPort = m.value("port").toInt();
        kioskList = m.value("kiosks").toArray();
        tunnelUp = true;
        backoffMs = 5000;
        restartSince = 0;
        ackTimer.start(ACK_MS);
        welcomed(m);
        qCInfo(lcRelay).noquote() << QString("%1 through %2, port %3, %4 kiosk(s), %5")
                                         .arg(m.value("resumed").toBool() ? "resumed" : "connected")
                                         .arg(settings.slug)
                                         .arg(tunnelPort)
                                         .arg(kioskList.size())
                                         .arg(took());
        validateTimer.start(VALIDATE_MS);
        pingTimer.start(PING_MS);
        lastPing = QDateTime::currentMSecsSinceEpoch();
        upAt = lastPing;
        set(State::Connected, Problem::None, {});
        emit changed();
    } else if (type == "pong") {
        tunnelPongDue = false;
        if (measuring > 0) {
            measured << QString("%1 ms").arg(measureClock.elapsed());
            if (--measuring > 0) {
                measureClock.start();
                if (tunnel) tunnel->sendTextMessage(text({{"type", "ping"}}));
            } else {
                qCInfo(lcRelay).noquote() << "ping" << measured.join(" / ");
            }
        }
    } else if (type == "kiosks") {
        kioskList = m.value("kiosks").toArray();
        qCInfo(lcRelay) << "the gateway lists" << kioskList.size() << "kiosk(s)";
        emit changed();
    } else if (type == "error") {
        QString why = m.value("message").toString();
        fail(why == "wrong intercom key" ? Problem::Key : Problem::Refused, why);
    }
}

void Relay::tunnelEnded(const QString &why) {
    if (!tunnelUp) return fail(Problem::GatewayFailed, why);
    qCWarning(lcRelay).noquote() << "tunnel ended:" << why;
    closeSession("reconnecting");
    retry(true);
}

// ---------------------------------------------------------------- streams

void Relay::sendFrame(quint8 type, quint32 id, const QByteArray &payload) {
    // Not before the welcome: the hello comes first.
    if (!tunnel || !tunnelUp) return;
    QByteArray f(5, '\0');
    f[0] = char(type);
    qToBigEndian(id, f.data() + 1);
    // A close stays behind its stream's data; acks and the rest pass.
    bool ordered = type == DATA || type == CLOSE;
    if (ordered && (!dataQueue.isEmpty() || tunnel->bytesToWrite() >= SOCKET_MAX)) {
        dataQueue.append(f + payload);
        return;
    }
    tunnel->sendBinaryMessage(f + payload);
}

void Relay::drain() {
    while (tunnel && tunnelUp && !dataQueue.isEmpty() && tunnel->bytesToWrite() < SOCKET_MAX)
        tunnel->sendBinaryMessage(dataQueue.takeFirst());
}

void Relay::tunnelFrame(const QByteArray &frame) {
    if (frame.size() < 5) {
        if (tunnel) tunnel->close(QWebSocketProtocol::CloseCodeProtocolError, "short frame");
        return;
    }
    quint8 type = quint8(frame[0]);
    quint32 id = qFromBigEndian<quint32>(frame.constData() + 1);
    QByteArray payload = frame.mid(5);
    Stream *s = streams.value(id);
    switch (type) {
    case OPEN:
        incoming(id, payload);
        break;
    case OPENED:
        if (s && !s->opened) {
            s->opened = true;
            if (s->socket) s->socket->write(s->okReply);
            s->okReply.clear();
            s->failReply.clear();
            pump(s);
        }
        break;
    case DATA:
        if (s) {
            look(s, s->seenIn, payload);
            s->got += quint64(payload.size());
            if (s->got - s->ackSent >= quint64(ACK_EVERY)) ack(s);
            deliver(s, payload);
        }
        break;
    case ACK:
        if (s && payload.size() == 8) {
            if (qint64 freed = trim(s, qFromBigEndian<quint64>(payload.constData()))) {
                retained -= freed;
                ackWaitSince = QDateTime::currentMSecsSinceEpoch();
            }
            // Video held back for the voice goes on as the backlog shrinks.
            if (retained <= BACKLOG)
                for (Stream *v : std::as_const(streams))
                    if (v->video) pump(v);
        }
        break;
    case CLOSE:
        if (s) remoteClose(s);
        break;
    default:
        break;
    }
}

void Relay::monitor(bool on, bool tls) {
    QJsonObject m = on ? QJsonObject{{"type", "monitor"}, {"on", true}, {"tls", tls}, {"version", "1"}}
                       : QJsonObject();
    if (m == monitoring) return;
    monitoring = m;
    if (tunnel && tunnelUp)
        tunnel->sendTextMessage(text(on ? m : QJsonObject{{"type", "monitor"}, {"on", false}}));
}

void Relay::incoming(quint32 id, const QByteArray &opened) {
    // "<address> babymonitor" for a listener of this computer's baby monitor, at port M.
    bool monitorStream = opened.endsWith(" babymonitor");
    if (id % 2 != 0 || streams.contains(id) || streams.size() >= MAX_STREAMS) {
        sendFrame(CLOSE, id);
        return;
    }
    auto *s = new Stream;
    s->id = id;
    auto *socket = new QTcpSocket(this);
    s->socket = socket;
    streams.insert(id, s);
    connect(socket, &QTcpSocket::connected, this, [this, id] {
        Stream *s = streams.value(id);
        if (!s) return;
        s->connected = s->opened = true;
        sendFrame(OPENED, id);
        if (!s->pending.isEmpty()) s->socket->write(s->pending);
        s->pending.clear();
        if (s->peerClosed) s->socket->disconnectFromHost();
        else pump(s);
    });
    connect(socket, &QTcpSocket::readyRead, this, [this, id] {
        if (Stream *s = streams.value(id)) pump(s);
    });
    connect(socket, &QTcpSocket::disconnected, this, [this, id] { drop(id, true); });
    connect(socket, &QTcpSocket::errorOccurred, this, [this, id](QAbstractSocket::SocketError e) {
        if (e != QAbstractSocket::RemoteHostClosedError) drop(id, true);
    });
    socket->connectToHost(QHostAddress::LocalHost,
                          quint16(monitorStream ? settings.monitorPort : settings.localPort));
}

void Relay::pump(Stream *s) {
    if (!s->socket || !s->opened) return;
    while (s->socket && s->socket->bytesAvailable() > 0) {
        if (!s->seenOut) look(s, s->seenOut, s->socket->peek(64));
        if (s->video && retained > BACKLOG) return;  // the next ack takes it on
        sendData(s, s->socket->read(CHUNK));
    }
}

void Relay::look(Stream *s, bool &seen, const QByteArray &bytes) {
    if (seen) return;
    seen = true;
    if (bytes.startsWith("GET /api/intercom/video/")) s->video = true;
}

void Relay::sendData(Stream *s, const QByteArray &bytes) {
    if (retained + bytes.size() > RETAIN) {
        qCWarning(lcRelay) << "stream" << s->id << "has more unacknowledged data than it may keep";
        return drop(s->id, true);
    }
    s->keep.append(bytes);
    if (retained == 0) ackWaitSince = QDateTime::currentMSecsSinceEpoch();
    retained += bytes.size();
    sendFrame(DATA, s->id, bytes);
}

void Relay::ack(Stream *s) {
    if (!tunnelUp) return;
    QByteArray n(8, '\0');
    qToBigEndian(s->got, n.data());
    sendFrame(ACK, s->id, n);
    s->ackSent = s->got;
}

qint64 Relay::trim(Stream *s, quint64 n) {
    qint64 freed = 0;
    while (!s->keep.isEmpty()) {
        const QByteArray &k = s->keep.first();
        quint64 end = s->keepFrom + quint64(k.size());
        if (end <= n) {
            freed += k.size();
            s->keepFrom = end;
            s->keep.removeFirst();
            continue;
        }
        if (n > s->keepFrom) {
            qsizetype cut = qsizetype(n - s->keepFrom);
            s->keep.first() = k.mid(cut);
            s->keepFrom = n;
            freed += cut;
        }
        break;
    }
    return freed;
}

void Relay::welcomed(const QJsonObject &m) {
    lostTimer.stop();
    bool resumed = m.value("resumed").toBool() && lostAt;
    QJsonObject got = m.value("got").toObject();
    const QList<quint32> ids = streams.keys();
    int carried = 0;
    for (quint32 id : ids) {
        Stream *s = streams.value(id);
        QString k = QString::number(id);
        if (!resumed || !got.contains(k)) {
            drop(id, false);
            continue;
        }
        retained -= trim(s, quint64(got.value(k).toDouble()));
        s->ackSent = s->got;
        for (const QByteArray &b : std::as_const(s->keep)) sendFrame(DATA, id, b);
        carried++;
    }
    if (resumed) qCInfo(lcRelay) << "tunnel resumed," << carried << "stream(s) carried over";
    resumeSecret = m.value("session").toString();
    lostAt = 0;
    // A new tunnel knows nothing of the baby monitor yet; a resumed one is told again, as it may
    // have changed meanwhile.
    if (!monitoring.isEmpty() && tunnel) tunnel->sendTextMessage(text(monitoring));
    // What waited or went again now waits for this tunnel's acks.
    ackWaitSince = QDateTime::currentMSecsSinceEpoch();
}

void Relay::deliver(Stream *s, const QByteArray &bytes) {
    if (s->socket && s->connected) s->socket->write(bytes);
    else s->pending.append(bytes);
}

void Relay::remoteClose(Stream *s) {
    s->peerClosed = true;
    if (!s->opened) {
        // A SOCKS client still waiting, or a local connection not up yet.
        if (!s->okReply.isEmpty() || !s->connected) {
            if (!s->connected) return;  // closes once connected, after what came
            drop(s->id, false);
        }
        return;
    }
    // What the other side sent before still goes out, then the socket closes.
    if (s->socket) s->socket->disconnectFromHost();
    else drop(s->id, false);
}

void Relay::drop(quint32 id, bool tell) {
    Stream *s = streams.take(id);
    if (!s) return;
    retained -= trim(s, ~quint64(0));
    if (tell && !s->peerClosed && tunnel) sendFrame(CLOSE, id);
    if (QTcpSocket *socket = s->socket) {
        socket->disconnect(this);
        if (!s->failReply.isEmpty() && !s->opened) socket->write(s->failReply);
        socket->disconnectFromHost();
        if (socket->state() != QAbstractSocket::UnconnectedState) {
            QPointer<QTcpSocket> p = socket;
            QTimer::singleShot(1000, socket, [p] {
                if (p) p->abort();
            });
        }
        socket->deleteLater();
    }
    delete s;
}

void Relay::dropAll() {
    lostAt = 0;
    lostTimer.stop();
    const QList<quint32> ids = streams.keys();
    for (quint32 id : ids) drop(id, false);
}

// ---------------------------------------------------------------- SOCKS

void Relay::socksAccept() {
    while (QTcpSocket *c = socks.nextPendingConnection()) {
        c->setProperty("socks", Greeting);
        connect(c, &QTcpSocket::readyRead, this, [this, c] { socksRead(c); });
        connect(c, &QTcpSocket::disconnected, c, &QObject::deleteLater);
        QPointer<QTcpSocket> p = c;
        QTimer::singleShot(10000, c, [p] {
            if (p && p->property("socks").toInt() < Done) p->abort();
        });
    }
}

/**
 * SOCKS5, signed in with user name and secret (RFC 1929), CONNECT to an IPv4 address or a name.
 * Without the secret nothing gets in.
 */
void Relay::socksRead(QTcpSocket *c) {
    auto refuse = [c](char code) {
        c->write(QByteArray::fromRawData("\x05\x00\x00\x01\x00\x00\x00\x00\x00\x00", 10)
                     .replace(1, 1, QByteArray(1, code)));
        c->disconnectFromHost();
    };
    QByteArray d = c->peek(c->bytesAvailable());
    int phase = c->property("socks").toInt();
    if (phase == Greeting) {
        if (d.size() < 2) return;
        if (quint8(d[0]) != 5) return c->abort();
        int n = quint8(d[1]);
        if (d.size() < 2 + n) return;
        bool signIn = d.mid(2, n).contains('\x02');
        c->read(2 + n);
        if (!signIn) {
            c->setProperty("socks", Done);
            c->write(QByteArray("\x05\xff", 2));
            c->disconnectFromHost();
            return;
        }
        c->write(QByteArray("\x05\x02", 2));
        c->setProperty("socks", SignIn);
        d = c->peek(c->bytesAvailable());
        phase = SignIn;
    }
    if (phase == SignIn) {
        if (d.size() < 2) return;
        int ulen = quint8(d[1]);
        if (d.size() < 2 + ulen + 1) return;
        int plen = quint8(d[2 + ulen]);
        if (d.size() < 3 + ulen + plen) return;
        QByteArray user = d.mid(2, ulen), pass = d.mid(3 + ulen, plen);
        c->read(3 + ulen + plen);
        QByteArray want = secret.toLatin1();
        // Compared in full, not stopping at the first difference.
        quint8 diff = quint8(d[0] != 1) | quint8(user != SOCKS_USER) | quint8(pass.size() != want.size());
        for (int i = 0; i < pass.size() && i < want.size(); i++) diff |= quint8(pass[i] ^ want[i]);
        if (diff) {
            c->setProperty("socks", Done);
            qCWarning(lcRelay) << "a local connection to the tunnel's proxy did not sign in";
            c->write(QByteArray("\x01\x01", 2));
            c->disconnectFromHost();
            return;
        }
        c->write(QByteArray("\x01\x00", 2));
        c->setProperty("socks", Request);
        d = c->peek(c->bytesAvailable());
        phase = Request;
    }
    if (phase != Request || d.size() < 5) return;
    quint8 cmd = quint8(d[1]), atyp = quint8(d[3]);
    QString host;
    int at;
    if (atyp == 1) {
        if (d.size() < 10) return;
        host = QHostAddress(qFromBigEndian<quint32>(d.constData() + 4)).toString();
        at = 8;
    } else if (atyp == 3) {
        int len = quint8(d[4]);
        if (d.size() < 5 + len + 2) return;
        host = QString::fromLatin1(d.mid(5, len));
        at = 5 + len;
    } else {
        // IPv6 and anything else: the kiosks speak IPv4 only.
        c->setProperty("socks", Done);
        return refuse(8);
    }
    quint16 port = qFromBigEndian<quint16>(d.constData() + at);
    c->read(at + 2);
    c->setProperty("socks", Done);
    if (quint8(d[0]) != 5 || cmd != 1) return refuse(7);
    if (currentState != State::Connected || !tunnel || streams.size() >= MAX_STREAMS)
        return refuse(5);

    quint32 id = lastId;
    do {
        id += 2;
        if (id % 2 == 0) id = 1;
    } while (streams.contains(id));
    lastId = id;
    auto *s = new Stream;
    s->id = id;
    s->socket = c;
    s->connected = true;
    s->okReply = QByteArray("\x05\x00\x00\x01\x00\x00\x00\x00\x00\x00", 10);
    s->failReply = QByteArray("\x05\x05\x00\x01\x00\x00\x00\x00\x00\x00", 10);
    streams.insert(id, s);
    c->disconnect(this);
    connect(c, &QTcpSocket::readyRead, this, [this, id] {
        if (Stream *s = streams.value(id)) pump(s);
    });
    connect(c, &QTcpSocket::disconnected, this, [this, id] { drop(id, true); });
    QTimer::singleShot(10000, this, [this, id] {
        Stream *s = streams.value(id);
        if (s && !s->opened) drop(id, true);
    });
    sendFrame(OPEN, id, (host + ":" + QString::number(port)).toUtf8());
}
