#include "Relay.h"

#include <QHostAddress>
#include <QDateTime>
#include <QJsonDocument>
#include <QNetworkInformation>
#include <QNetworkRequest>
#include <QRegularExpression>
#include <QTcpSocket>
#include <QUrl>
#include <QWebSocket>
#include <QtEndian>

#include "Log.h"

namespace {
constexpr int MAX_STREAMS = 64;
constexpr qint64 CHUNK = 16384;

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
}  // namespace

Relay::Relay(Settings s, QObject *parent) : QObject(parent), settings(std::move(s)) {
    settings.base = settings.base.trimmed();
    while (settings.base.endsWith('/')) settings.base.chop(1);
    settings.haToken = settings.haToken.trimmed();
    settings.slug = settings.slug.trimmed();
    waitTimer.setSingleShot(true);
    retryTimer.setSingleShot(true);
    connect(&retryTimer, &QTimer::timeout, this, &Relay::connectNow);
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
    settleTimer.setSingleShot(true);
    connect(&settleTimer, &QTimer::timeout, this, [this] { reconnect(settleWhy); });
    pongTimer.setSingleShot(true);
    connect(&pongTimer, &QTimer::timeout, this, &Relay::pongMissing);
    connect(&socks, &QTcpServer::newConnection, this, &Relay::socksAccept);
}

Relay::~Relay() { stop(); }

bool Relay::validUrl(const QString &url) {
    QString u = url.trimmed().toLower();
    return (u.startsWith("https://") || u.startsWith("http://")) && u.size() > 8;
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
    retryTimer.stop();
    settleTimer.stop();
    closeSession("stopped");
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
        closeSession("paused, kiosks reached directly");
        set(State::Paused, Problem::None, {});
    } else {
        backoffMs = 5000;
        connectNow();
    }
}

void Relay::reconnect(const QString &why) {
    if (!running || paused) return;
    qCInfo(lcRelay).noquote() << why + ", reconnecting";
    retryTimer.stop();
    settleTimer.stop();
    backoffMs = 5000;
    connectNow();
}

void Relay::networkChange(const QString &why) {
    if (!running || paused) return;
    // Back home the kiosks answer directly and the relay pauses; reconnecting at once would bring
    // the tunnel up only to take it down again, and the window would switch back and forth.
    qCInfo(lcRelay).noquote() << why + ", reconnecting unless the kiosks answer directly";
    settleWhy = why;
    if (!settleTimer.isActive()) settleTimer.start(settleMs);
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
 * A side that answered pings before and now does not is gone. One that never answered is not
 * judged by it: a gateway from before the keepalive, or a proxy that keeps pings to itself.
 */
void Relay::pongMissing() {
    if (!tunnelUp) return;
    QString who = haPongDue && haPongs           ? QStringLiteral("Home Assistant")
                  : tunnelPongDue && gatewayPongs ? QStringLiteral("the gateway")
                                                  : QString();
    if (!who.isEmpty()) reconnect("no answer to the ping from " + who);
}

QNetworkProxy Relay::proxy() const {
    if (currentState != State::Connected || !socks.isListening())
        return QNetworkProxy(QNetworkProxy::NoProxy);
    return QNetworkProxy(QNetworkProxy::Socks5Proxy, "127.0.0.1", socks.serverPort());
}

void Relay::set(State s, Problem p, const QString &detail) {
    bool change = s != currentState || p != currentProblem || detail != currentDetail;
    currentState = s;
    currentProblem = p;
    currentDetail = detail;
    if (change) emit changed();
}

// ---------------------------------------------------------------- session

void Relay::connectNow() {
    if (!running || paused) return;
    closeSession("reconnecting");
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
    retry(false);
}

void Relay::retry(bool wasUp) {
    if (!running || paused) return;
    if (wasUp) {
        backoffMs = 5000;
        set(State::Connecting, Problem::None, {});
        retryTimer.start(1000);
    } else {
        retryTimer.start(backoffMs);
        backoffMs = std::min(backoffMs * 2, 300000);
    }
}

void Relay::closeSession(const QString &why) {
    waitTimer.stop();
    validateTimer.stop();
    pingTimer.stop();
    pongTimer.stop();
    haPongDue = tunnelPongDue = haPongs = gatewayPongs = false;
    lastPing = 0;
    bool wasUp = tunnelUp;
    tunnelUp = false;
    dropAll();
    if (tunnel) {
        QPointer<QWebSocket> t = tunnel;
        tunnel = nullptr;
        t->disconnect(this);
        // With a reason the gateway logs; a gateway that does not answer is cut.
        t->close(QWebSocketProtocol::CloseCodeNormal, why.left(120));
        QTimer::singleShot(2000, t, [t] {
            if (t) t->abort();
        });
        QTimer::singleShot(2500, t, [t] {
            if (t) t->deleteLater();
        });
    }
    if (ha) {
        QWebSocket *h = ha;
        ha = nullptr;
        h->disconnect(this);
        h->abort();
        h->deleteLater();
    }
    if (wasUp) qCInfo(lcRelay) << "tunnel closed";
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
    connect(t, &QWebSocket::connected, this, [this, t] {
        if (t != tunnel) return;
        t->sendTextMessage(text({{"type", "hello"},
                                 {"id", settings.id},
                                 {"name", settings.name},
                                 {"version", settings.version},
                                 {"tls", settings.tls},
                                 {"token", settings.helloToken ? settings.helloToken() : QString()}}));
    });
    connect(t, &QWebSocket::textMessageReceived, this, &Relay::tunnelMessage);
    connect(t, &QWebSocket::binaryMessageReceived, this, &Relay::tunnelFrame);
    connect(t, &QWebSocket::errorOccurred, this, [this, t](QAbstractSocket::SocketError) {
        if (t == tunnel) tunnelEnded(t->errorString());
    });
    connect(t, &QWebSocket::disconnected, this, [this, t] {
        if (t == tunnel)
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
        qCInfo(lcRelay).noquote() << QString("connected through %1, port %2, %3 kiosk(s)")
                                         .arg(settings.slug)
                                         .arg(tunnelPort)
                                         .arg(kioskList.size());
        validateTimer.start(VALIDATE_MS);
        pingTimer.start(PING_MS);
        lastPing = QDateTime::currentMSecsSinceEpoch();
        set(State::Connected, Problem::None, {});
        emit changed();
    } else if (type == "pong") {
        tunnelPongDue = false;
        gatewayPongs = true;
    } else if (type == "kiosks") {
        kioskList = m.value("kiosks").toArray();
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
    if (!tunnel) return;
    QByteArray f(5, '\0');
    f[0] = char(type);
    qToBigEndian(id, f.data() + 1);
    tunnel->sendBinaryMessage(f + payload);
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
        incoming(id);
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
        if (s) deliver(s, payload);
        break;
    case CLOSE:
        if (s) remoteClose(s);
        break;
    default:
        break;
    }
}

void Relay::incoming(quint32 id) {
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
    socket->connectToHost(QHostAddress::LocalHost, quint16(settings.localPort));
}

void Relay::pump(Stream *s) {
    if (!s->socket || !s->opened) return;
    while (s->socket->bytesAvailable() > 0) sendFrame(DATA, s->id, s->socket->read(CHUNK));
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
    const QList<quint32> ids = streams.keys();
    for (quint32 id : ids) drop(id, false);
}

// ---------------------------------------------------------------- SOCKS

void Relay::socksAccept() {
    while (QTcpSocket *c = socks.nextPendingConnection()) {
        c->setProperty("socks", 0);
        connect(c, &QTcpSocket::readyRead, this, [this, c] { socksRead(c); });
        connect(c, &QTcpSocket::disconnected, c, &QObject::deleteLater);
        QPointer<QTcpSocket> p = c;
        QTimer::singleShot(10000, c, [p] {
            if (p && p->property("socks").toInt() < 2) p->abort();
        });
    }
}

/** SOCKS5, CONNECT to an IPv4 address or a name, no authentication. */
void Relay::socksRead(QTcpSocket *c) {
    auto refuse = [c](char code) {
        c->write(QByteArray::fromRawData("\x05\x00\x00\x01\x00\x00\x00\x00\x00\x00", 10)
                     .replace(1, 1, QByteArray(1, code)));
        c->disconnectFromHost();
    };
    QByteArray d = c->peek(c->bytesAvailable());
    int phase = c->property("socks").toInt();
    if (phase == 0) {
        if (d.size() < 2) return;
        if (quint8(d[0]) != 5) return c->abort();
        int n = quint8(d[1]);
        if (d.size() < 2 + n) return;
        c->read(2 + n);
        c->write(QByteArray("\x05\x00", 2));
        c->setProperty("socks", 1);
        d = c->peek(c->bytesAvailable());
        phase = 1;
    }
    if (phase != 1 || d.size() < 5) return;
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
        c->setProperty("socks", 2);
        return refuse(8);
    }
    quint16 port = qFromBigEndian<quint16>(d.constData() + at);
    c->read(at + 2);
    c->setProperty("socks", 2);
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
