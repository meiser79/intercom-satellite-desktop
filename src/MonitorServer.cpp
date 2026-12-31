#include "MonitorServer.h"

#include <QDateTime>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSslServer>
#include <QTcpServer>
#include <QTcpSocket>
#include <QUrl>
#include <QUrlQuery>
#include <QWebSocket>

#include "Log.h"

namespace {
constexpr auto IDENTITY = "/babymonitor/identity";
constexpr auto LISTEN = "/babymonitor/listen";
constexpr int MAX_HEADER = 16 * 1024;

QString text(const QJsonObject &o) {
    return QString::fromUtf8(QJsonDocument(o).toJson(QJsonDocument::Compact));
}

QString reason(int code) {
    switch (code) {
    case 200: return "OK";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 429: return "Too Many Requests";
    case 503: return "Service Unavailable";
    default: return "Baby Monitor";
    }
}

qint64 now() { return QDateTime::currentMSecsSinceEpoch(); }
}  // namespace

MonitorServer::MonitorServer(Room room, const QSslConfiguration *ssl, QObject *parent)
    : QObject(parent),
      room(std::move(room)),
      isSecure(ssl != nullptr),
      // The TLS server hands over connections already decrypted, so the WebSocket server reads
      // them like plain ones.
      sockets("Intercom Satellite baby monitor", QWebSocketServer::NonSecureMode) {
    if (ssl) {
        auto *secure = new QSslServer;
        secure->setSslConfiguration(*ssl);
        tcp.reset(secure);
    } else {
        tcp = std::make_unique<QTcpServer>();
    }
    connect(tcp.get(), &QTcpServer::pendingConnectionAvailable, this, &MonitorServer::accept);
    connect(&sockets, &QWebSocketServer::newConnection, this, &MonitorServer::upgraded);
    // A listener through the relay asks for G.722, a quarter of the data.
    sockets.setSupportedSubprotocols({G722::PROTOCOL});
    connect(&pings, &QTimer::timeout, this, [this] {
        const QList<Listener *> all = listeners.values();
        for (Listener *l : all) {
            if (l->heard.elapsed() > SILENT_MS) l->socket->abort();
            else l->socket->ping();
        }
    });
}

MonitorServer::~MonitorServer() { stop(); }

bool MonitorServer::listen(quint16 port) {
    if (!tcp->listen(QHostAddress::Any, port)) return false;
    pings.start(PING_MS);
    return true;
}

QString MonitorServer::errorString() const { return tcp->errorString(); }

quint16 MonitorServer::port() const { return tcp->serverPort(); }

void MonitorServer::stop() {
    pings.stop();
    const QList<QWebSocket *> all = listeners.keys();
    for (QWebSocket *s : all) {
        delete listeners.take(s);
        disconnect(s, nullptr, this, nullptr);
        // The listener hears a goodbye, as from a plugin that stops.
        s->close(QWebSocketProtocol::CloseCodeGoingAway, "stopped");
        s->deleteLater();
    }
    if (talker) {
        talker = nullptr;
        emit talking(false);
    }
    if (tcp->isListening()) tcp->close();
    updateSound();
}

void MonitorServer::accept() {
    while (QTcpSocket *socket = tcp->nextPendingConnection()) {
        connect(socket, &QTcpSocket::readyRead, this, [this, socket] { read(socket); });
        connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
        // A request that never completes doesn't hold its connection.
        QTimer::singleShot(10000, socket, [socket] {
            if (socket->property("handled").isNull()) socket->abort();
        });
    }
}

void MonitorServer::read(QTcpSocket *socket) {
    if (!socket->property("handled").isNull()) return;
    // Peeked, not read: a WebSocket handshake goes on to QWebSocketServer untouched.
    QByteArray data = socket->peek(socket->bytesAvailable());
    int end = int(data.indexOf("\r\n\r\n"));
    if (end < 0) {
        if (data.size() > MAX_HEADER) socket->abort();
        return;
    }
    QList<QByteArray> lines = data.left(end).split('\n');
    QList<QByteArray> request = lines.value(0).trimmed().split(' ');
    socket->setProperty("handled", true);
    if (request.size() < 3) {
        socket->read(end + 4);
        return respond(socket, 404, {{"error", "not found"}});
    }
    QUrl url(QString::fromLatin1(request[1]));
    QHash<QString, QString> headers;
    for (int i = 1; i < lines.size(); i++) {
        int colon = int(lines[i].indexOf(':'));
        if (colon > 0)
            headers.insert(QString::fromLatin1(lines[i].left(colon)).trimmed().toLower(),
                           QString::fromUtf8(lines[i].mid(colon + 1)).trimmed());
    }
    QString host = socket->peerAddress().toString();
    if (request[0] != "GET") {
        socket->read(end + 4);
        return respond(socket, 405, {{"error", "method"}});
    }
    if (url.path() == IDENTITY) {
        socket->read(end + 4);
        // Through the relay every listener comes from the app itself: not one probe a second.
        QHostAddress from = socket->peerAddress();
        bool relayed = from.isLoopback() || from.toString() == "::ffff:127.0.0.1";
        if (!relayed && !probe(host)) return respond(socket, 429, {{"error", "too many probes"}});
        return respond(socket, 200,
                       {{"version", VERSION},
                        {"key", room.fingerprint()},
                        {"listeners", listenerCount()},
                        {"tls", isSecure}});
    }
    if (url.path() == LISTEN) {
        QString token = QUrlQuery(url).queryItemValue("token", QUrl::FullyDecoded);
        bool upgrade = headers.value("upgrade").compare("websocket", Qt::CaseInsensitive) == 0;
        QString who = upgrade ? room.verify(token) : QString();
        if (who.isEmpty()) {
            socket->read(end + 4);
            return respond(socket, 403, {{"error", "refused"}});
        }
        if (listenerCount() >= MAX_LISTENERS) {
            socket->read(end + 4);
            return respond(socket, 503, {{"error", "busy"}});
        }
        disconnect(socket, nullptr, this, nullptr);
        disconnect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
        sockets.handleConnection(socket);
        return;
    }
    socket->read(end + 4);
    respond(socket, 404, {{"error", "not found"}});
}

void MonitorServer::respond(QTcpSocket *socket, int code, const QJsonObject &body) {
    QByteArray json = QJsonDocument(body).toJson(QJsonDocument::Compact);
    QByteArray head = "HTTP/1.1 " + QByteArray::number(code) + " " + reason(code).toLatin1() +
                      "\r\nContent-Type: application/json\r\nContent-Length: " +
                      QByteArray::number(json.size()) +
                      "\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n";
    socket->write(head + json);
    socket->disconnectFromHost();
}

bool MonitorServer::probe(const QString &address) {
    qint64 t = now();
    for (auto it = probes.begin(); it != probes.end();)
        it = it.value() < t - 1000 ? probes.erase(it) : std::next(it);
    if (probes.contains(address) || probes.size() > 256) return false;
    probes.insert(address, t);
    return true;
}

void MonitorServer::upgraded() {
    while (QWebSocket *socket = sockets.nextPendingConnection()) {
        if (socket->requestUrl().path() != LISTEN || listenerCount() >= MAX_LISTENERS) {
            socket->close();
            socket->deleteLater();
            continue;
        }
        auto *l = new Listener;
        l->socket = socket;
        l->heard.start();
        bool g722 = socket->subprotocol() == G722::PROTOCOL;
        if (g722) {
            l->encoder = std::make_unique<G722::Encoder>();
            l->decoder = std::make_unique<G722::Decoder>();
        }
        listeners.insert(socket, l);
        connect(socket, &QWebSocket::textMessageReceived, this, [this, socket](const QString &t) {
            if (Listener *l = listeners.value(socket)) {
                l->heard.restart();
                command(l, t);
            }
        });
        connect(socket, &QWebSocket::binaryMessageReceived, this,
                [this, socket](const QByteArray &b) {
                    Listener *l = listeners.value(socket);
                    if (!l) return;
                    l->heard.restart();
                    if (talker == socket) emit talk(l->decoder ? l->decoder->decode(b) : b);
                });
        connect(socket, &QWebSocket::pong, this, [this, socket] {
            if (Listener *l = listeners.value(socket)) l->heard.restart();
        });
        connect(socket, &QWebSocket::disconnected, this, [this, socket] { gone(socket); });
        socket->sendTextMessage(text({{"type", "hello"},
                                      {"version", VERSION},
                                      {"codec", g722 ? "g722" : "pcm16"},
                                      {"aboveFloorDb", l->gate.aboveFloorDb()}}));
        if (!pausedReason.isEmpty())
            socket->sendTextMessage(text({{"type", "paused"}, {"reason", pausedReason}}));
        qCInfo(lcMonitor).noquote() << "listener" << who(socket) << "came," << listenerCount()
                                    << "listening";
        emit listenersChanged(listenerCount());
    }
}

void MonitorServer::command(Listener *l, const QString &message) {
    QJsonObject m = QJsonDocument::fromJson(message.toUtf8()).object();
    QString type = m.value("type").toString();
    if (type == "gate") {
        if (m.contains("aboveFloorDb")) l->gate.setAboveFloorDb(m.value("aboveFloorDb").toDouble());
        if (m.contains("always")) l->always = m.value("always").toBool();
    } else if (type == "levels") {
        l->levels = m.value("on").toBool();
    } else if (type == "talk") {
        bool on = m.value("on").toBool();
        if (on && !talker) {
            talker = l->socket;
            qCInfo(lcMonitor).noquote() << "listener" << who(l->socket) << "talks";
            emit talking(true);
        } else if (!on && talker == l->socket) {
            talker = nullptr;
            qCInfo(lcMonitor).noquote() << "listener" << who(l->socket) << "stopped talking";
            emit talking(false);
        }
    }
}

void MonitorServer::feed(const QByteArray &pcm) {
    // Not while a listener talks back: the room would bring the voice back to it.
    if (talker || listeners.isEmpty()) return;
    for (Listener *l : std::as_const(listeners)) {
        bool open = l->gate.feed(pcm);
        if (open != l->wasOpen) {
            l->wasOpen = open;
            l->socket->sendTextMessage(text({{"type", "gate"}, {"open", open}}));
        }
        if (open || l->always) {
            while (!l->preRoll.isEmpty()) audio(l, l->preRoll.takeFirst());
            audio(l, pcm);
        } else {
            l->preRoll.append(pcm);
            if (l->preRoll.size() > PRE_ROLL_FRAMES) l->preRoll.removeFirst();
        }
        if (l->levels && ++l->frames % LEVEL_EVERY == 0)
            l->socket->sendTextMessage(text({{"type", "level"},
                                             {"db", l->gate.levelDb()},
                                             {"floor", l->gate.floorDb()},
                                             {"threshold", l->gate.thresholdDb()},
                                             {"open", open}}));
    }
    updateSound();
}

void MonitorServer::audio(Listener *l, const QByteArray &pcm) {
    // Coded in order, also when dropped: G.722 keeps its state across frames.
    QByteArray out = l->encoder ? l->encoder->encode(pcm) : pcm;
    // Beyond what a slow listener has waiting new frames drop.
    if (l->socket->bytesToWrite() > QUEUE_BYTES) return;
    l->socket->sendBinaryMessage(out);
}

void MonitorServer::paused(const QString &reason) {
    if (reason == pausedReason) return;
    pausedReason = reason;
    QJsonObject m = reason.isEmpty() ? QJsonObject{{"type", "resumed"}}
                                     : QJsonObject{{"type", "paused"}, {"reason", reason}};
    for (Listener *l : std::as_const(listeners)) l->socket->sendTextMessage(text(m));
}

void MonitorServer::gone(QWebSocket *socket) {
    Listener *l = listeners.take(socket);
    socket->deleteLater();
    if (!l) return;
    delete l;
    if (talker == socket) {
        talker = nullptr;
        emit talking(false);
    }
    qCInfo(lcMonitor).noquote() << "listener" << who(socket) << "left," << listenerCount()
                                << "listening";
    emit listenersChanged(listenerCount());
    updateSound();
}

QString MonitorServer::who(QWebSocket *socket) {
    // Through the relay the stream comes from the app itself, and the room goes as G.722.
    QHostAddress from = socket->peerAddress();
    bool relayed = from.isLoopback() || from == QHostAddress(QHostAddress::LocalHostIPv6) ||
                   from.toString() == "::ffff:127.0.0.1";
    QString at = relayed ? QStringLiteral("through the relay")
                         : from.toString().remove(QStringLiteral("::ffff:"));
    return at + (socket->subprotocol() == G722::PROTOCOL ? QStringLiteral(" (G.722)") : QString());
}

void MonitorServer::updateSound() {
    bool any = false;
    for (Listener *l : std::as_const(listeners)) any |= l->gate.isOpen();
    if (any == isSound) return;
    isSound = any;
    emit soundChanged(any);
}
