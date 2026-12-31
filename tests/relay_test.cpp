// The relay against a fake Home Assistant and gateway: the sign-in, the ingress session, the
// tunnel's hello and welcome, streams both ways and the reasons a tunnel ends.
#include "../src/Relay.h"

#include <QJsonDocument>
#include <QNetworkProxy>
#include <QTcpServer>
#include <QTcpSocket>
#include <QSignalSpy>
#include <QTest>
#include <QWebSocket>
#include <QWebSocketServer>
#include <QtEndian>

namespace {
QString text(const QJsonObject &o) {
    return QString::fromUtf8(QJsonDocument(o).toJson(QJsonDocument::Compact));
}

QJsonObject parse(const QString &t) { return QJsonDocument::fromJson(t.toUtf8()).object(); }

QByteArray frame(quint8 type, quint32 id, const QByteArray &payload = {}) {
    QByteArray f(5, '\0');
    f[0] = char(type);
    qToBigEndian(id, f.data() + 1);
    return f + payload;
}

/** Home Assistant's WebSocket API and the gateway's tunnel behind ingress, on one port. */
class FakeHome : public QObject {
    Q_OBJECT
public:
    QWebSocketServer server{"fake", QWebSocketServer::NonSecureMode};
    QString token = "ha-token", slug = "abc123_intercom_gateway", welcomeError;
    QJsonObject hello;
    QString cookie, closeReason;
    QPointer<QWebSocket> tunnel;
    QList<QByteArray> frames;
    int tunnels = 0;
    /** Whether the gateway answers the keepalive, as it does since it knows it. */
    bool pongs = true;
    /** Closes each tunnel at the hello, as a gateway that restarts. */
    bool closeAtOnce = false;
    /** Every hello; and what the gateway got per stream when it resumes, empty for no resume. */
    QList<QJsonObject> hellos;
    QJsonObject resumeGot;
    /** Refuses the next try to resume with this error, as once only. */
    QString resumeError;
    /** Each tunnel connection's close reason as it ended, empty for one cut without a close. */
    QStringList closeReasons;
    /** The baby monitor messages, in order. */
    QList<QJsonObject> monitors;

    FakeHome() {
        server.listen(QHostAddress::LocalHost, 0);
        connect(&server, &QWebSocketServer::newConnection, this, [this] {
            while (QWebSocket *ws = server.nextPendingConnection()) {
                sockets << ws;
                QString path = ws->requestUrl().path();
                if (path == "/api/websocket") serveHa(ws);
                else if (path == "/api/hassio_ingress/xyz/relay/tunnel") serveTunnel(ws);
                else ws->close();
            }
        });
    }

    /** Every socket it took, closed first on the way out: closing, they still write to the fields. */
    QList<QPointer<QWebSocket>> sockets;

    ~FakeHome() override {
        for (const QPointer<QWebSocket> &ws : std::as_const(sockets))
            if (ws) {
                ws->disconnect();
                delete ws.data();
            }
    }

    QString url() const { return QString("http://127.0.0.1:%1/").arg(server.serverPort()); }

    void serveHa(QWebSocket *ws) {
        connect(ws, &QWebSocket::textMessageReceived, ws, [this, ws](const QString &t) {
            QJsonObject m = parse(t);
            QString type = m.value("type").toString();
            int id = m.value("id").toInt();
            if (type == "auth") {
                ws->sendTextMessage(text({{"type", m.value("access_token").toString() == token
                                                       ? "auth_ok"
                                                       : "auth_invalid"},
                                          {"message", "Invalid access token"}}));
            } else if (type == "supervisor/ingress/info") {
                if (m.value("slug").toString() == slug)
                    ws->sendTextMessage(text({{"id", id}, {"type", "result"}, {"success", true},
                                              {"result", QJsonObject{{"ingress_url",
                                                                      "/api/hassio_ingress/xyz/"}}}}));
                else
                    ws->sendTextMessage(text({{"id", id}, {"type", "result"}, {"success", false},
                                              {"error", QJsonObject{{"code", "unknown_error"},
                                                                    {"message", "no app"}}}}));
            } else if (type == "supervisor/ingress/session") {
                ws->sendTextMessage(text({{"id", id}, {"type", "result"}, {"success", true},
                                          {"result", QJsonObject{{"session", "s3ss10n"}}}}));
            }
        });
        connect(ws, &QWebSocket::disconnected, ws, &QObject::deleteLater);
        ws->sendTextMessage(text({{"type", "auth_required"}}));
    }

    void serveTunnel(QWebSocket *ws) {
        tunnels++;
        cookie = QString::fromLatin1(ws->request().rawHeader("Cookie"));
        tunnel = ws;
        connect(ws, &QWebSocket::textMessageReceived, ws, [this, ws](const QString &t) {
            if (parse(t).value("type").toString() == "ping") {
                if (pongs) ws->sendTextMessage(text({{"type", "pong"}}));
                return;
            }
            if (parse(t).value("type").toString() == "monitor") {
                monitors << parse(t);
                return;
            }
            hello = parse(t);
            hellos << hello;
            if (closeAtOnce) {
                ws->close(QWebSocketProtocol::CloseCodeGoingAway, "restarting");
                return;
            }
            if (!resumeError.isEmpty() && !hello.value("resume").toString().isEmpty()) {
                ws->sendTextMessage(text({{"type", "error"}, {"message", resumeError}}));
                resumeError.clear();
                return;
            }
            if (!welcomeError.isEmpty()) {
                ws->sendTextMessage(text({{"type", "error"}, {"message", welcomeError}}));
                return;
            }
            QJsonObject welcome{{"type", "welcome"},
                                {"port", 2330},
                                {"kiosks", QJsonArray{QJsonObject{{"id", "k1"}, {"name", "Kitchen"},
                                                                  {"address", "10.0.0.5"},
                                                                  {"port", 2324}}}}};
            // Like the gateway since it can resume: a session for who asks, and on resume
            // what it got.
            welcome.insert("session", "geheim");
            if (hello.value("resume").toString() == "geheim" && !resumeGot.isEmpty()) {
                welcome.insert("resumed", true);
                welcome.insert("got", resumeGot);
            }
            ws->sendTextMessage(text(welcome));
        });
        connect(ws, &QWebSocket::binaryMessageReceived, ws,
                [this](const QByteArray &b) { frames << b; });
        connect(ws, &QWebSocket::disconnected, ws, [this, ws] {
            closeReason = ws->closeReason();
            closeReasons << ws->closeReason();
            ws->deleteLater();
        });
    }

    /** The next frame of this type the app sent, removed; empty when none came in 5 seconds. */
    QByteArray take(quint8 type) {
        for (int waited = 0; waited <= 5000; waited += 20) {
            for (int i = 0; i < frames.size(); i++)
                if (quint8(frames[i][0]) == type) return frames.takeAt(i);
            QTest::qWait(20);
        }
        return {};
    }
};

Relay::Settings settings(const FakeHome &home, int localPort = 0) {
    Relay::Settings s;
    s.base = home.url();
    s.haToken = home.token;
    s.slug = home.slug;
    s.id = "desk-1";
    s.name = "Desk";
    s.version = "1.1.0";
    s.localPort = localPort;
    s.helloToken = [] { return QStringLiteral("hello-token"); };
    return s;
}
}  // namespace

class RelayTest : public QObject {
    Q_OBJECT
private slots:
    void connects() {
        FakeHome home;
        Relay relay(settings(home));
        QVERIFY(relay.start());
        QTRY_COMPARE(relay.state(), Relay::State::Connected);
        QCOMPARE(home.cookie, QString("ingress_session=s3ss10n"));
        QCOMPARE(home.hello.value("type").toString(), QString("hello"));
        QCOMPARE(home.hello.value("id").toString(), QString("desk-1"));
        QCOMPARE(home.hello.value("token").toString(), QString("hello-token"));
        QCOMPARE(relay.port(), 2330);
        QCOMPARE(relay.kiosks().size(), 1);
        QCOMPARE(relay.proxy().type(), QNetworkProxy::Socks5Proxy);
    }

    void wrongToken() {
        FakeHome home;
        Relay::Settings s = settings(home);
        s.haToken = "nope";
        Relay relay(s);
        relay.start();
        QTRY_COMPARE(relay.state(), Relay::State::Failed);
        QCOMPARE(relay.problem(), Relay::Problem::Token);
        QCOMPARE(relay.proxy().type(), QNetworkProxy::NoProxy);
    }

    void unknownSlug() {
        FakeHome home;
        Relay::Settings s = settings(home);
        s.slug.clear();
        Relay relay(s);
        relay.start();
        QTRY_COMPARE(relay.problem(), Relay::Problem::NoSlug);
        s.slug = "other";
        Relay other(s);
        other.start();
        QTRY_COMPARE(other.problem(), Relay::Problem::NoGateway);
    }

    void wrongKey() {
        FakeHome home;
        home.welcomeError = "wrong intercom key";
        Relay relay(settings(home));
        relay.start();
        QTRY_COMPARE(relay.problem(), Relay::Problem::Key);
    }

    /** The gateway's reason is kept, also while the relay tries again. */
    void refusedKeepsProblem() {
        FakeHome home;
        home.welcomeError = "no port free";
        Relay relay(settings(home));
        bool keptWhileRetrying = false;
        connect(&relay, &Relay::changed, this, [&] {
            if (relay.state() == Relay::State::Connecting &&
                relay.problem() == Relay::Problem::Refused && relay.detail() == "no port free")
                keptWhileRetrying = true;
        });
        relay.start();
        QTRY_COMPARE(relay.problem(), Relay::Problem::Refused);
        QCOMPARE(relay.state(), Relay::State::Failed);
        QCOMPARE(relay.detail(), QString("no port free"));
        QTRY_VERIFY_WITH_TIMEOUT(keptWhileRetrying, 8000);
    }

    void unreachable() {
        Relay::Settings s;
        s.base = "http://127.0.0.1:1";
        s.haToken = "x";
        s.slug = "x";
        Relay relay(s);
        relay.start();
        QTRY_COMPARE(relay.problem(), Relay::Problem::HaUnreachable);
    }

    /** A kiosk calls in: the gateway's stream reaches the app's own server. */
    void incomingStream() {
        QTcpServer local;
        QVERIFY(local.listen(QHostAddress::LocalHost, 0));
        FakeHome home;
        Relay relay(settings(home, local.serverPort()));
        relay.start();
        QTRY_COMPARE(relay.state(), Relay::State::Connected);

        // Data sent before the local connection is up arrives too.
        home.tunnel->sendBinaryMessage(frame(Relay::OPEN, 2));
        home.tunnel->sendBinaryMessage(frame(Relay::DATA, 2, "GET /"));
        QTRY_VERIFY(local.hasPendingConnections());
        QTcpSocket *app = local.nextPendingConnection();
        QVERIFY(!home.take(Relay::OPENED).isEmpty());
        QByteArray got;
        QTRY_COMPARE(got += app->readAll(), QByteArray("GET /"));

        app->write("200 OK");
        QByteArray back;
        QVERIFY(!(back = home.take(Relay::DATA)).isEmpty());
        QCOMPARE(back, frame(Relay::DATA, 2, "200 OK"));

        app->disconnectFromHost();
        QCOMPARE(home.take(Relay::CLOSE), frame(Relay::CLOSE, 2));

        // The gateway's ids are even; an odd one is refused.
        home.tunnel->sendBinaryMessage(frame(Relay::OPEN, 3));
        QCOMPARE(home.take(Relay::CLOSE), frame(Relay::CLOSE, 3));
    }

    /**
     * This computer sends a room: the gateway hears of it, again on each new tunnel, and a
     * listener's stream goes to the baby monitor server rather than the intercom's.
     */
    void babyMonitorThroughTheRelay() {
        QTcpServer local, monitor;
        QVERIFY(local.listen(QHostAddress::LocalHost, 0));
        QVERIFY(monitor.listen(QHostAddress::LocalHost, 0));
        FakeHome home;
        Relay::Settings s = settings(home, local.serverPort());
        s.monitorPort = monitor.serverPort();
        Relay relay(s);
        relay.monitor(true, false);
        relay.start();
        QTRY_COMPARE(relay.state(), Relay::State::Connected);
        QTRY_COMPARE(home.monitors.size(), 1);
        QCOMPARE(home.monitors[0].value("on").toBool(), true);
        QCOMPARE(home.monitors[0].value("tls").toBool(), false);
        QCOMPARE(home.monitors[0].value("version").toString(), QString("1"));

        home.tunnel->sendBinaryMessage(frame(Relay::OPEN, 2, "10.0.0.7 babymonitor"));
        QTRY_VERIFY(monitor.hasPendingConnections());
        QVERIFY(!local.hasPendingConnections());
        QVERIFY(!home.take(Relay::OPENED).isEmpty());
        // A kiosk's call still reaches the intercom's server.
        home.tunnel->sendBinaryMessage(frame(Relay::OPEN, 4, "10.0.0.5"));
        QTRY_VERIFY(local.hasPendingConnections());

        relay.monitor(true, false);  // nothing new: not sent again
        relay.monitor(false, false);
        QTRY_COMPARE(home.monitors.size(), 2);
        QCOMPARE(home.monitors[1].value("on").toBool(), false);

        // A new tunnel is told while it sends, and not after it stopped.
        relay.monitor(true, true);
        QTRY_COMPARE(home.monitors.size(), 3);
        relay.reconnect("test");
        QTRY_COMPARE(home.tunnels, 2);
        QTRY_COMPARE(relay.state(), Relay::State::Connected);
        QTRY_COMPARE(home.monitors.size(), 4);
        QCOMPARE(home.monitors[3].value("tls").toBool(), true);
    }

    /**
     * A tunnel that breaks keeps its streams: the next one resumes it, says what arrived and
     * sends again what the gateway did not get; the app's own connection stays.
     */
    void resumesABrokenTunnel() {
        QTcpServer local;
        QVERIFY(local.listen(QHostAddress::LocalHost, 0));
        FakeHome home;
        Relay relay(settings(home, local.serverPort()));
        relay.start();
        QTRY_COMPARE(relay.state(), Relay::State::Connected);
        QCOMPARE(home.hello.value("resume").toString(), QString());
        home.tunnel->sendBinaryMessage(frame(Relay::OPEN, 2));
        home.tunnel->sendBinaryMessage(frame(Relay::DATA, 2, "GET /"));
        QTRY_VERIFY(local.hasPendingConnections());
        QTcpSocket *app = local.nextPendingConnection();
        QVERIFY(!home.take(Relay::OPENED).isEmpty());
        app->write("200 OK");
        QCOMPARE(home.take(Relay::DATA), frame(Relay::DATA, 2, "200 OK"));

        // The gateway got none of it: the answer is lost with the tunnel, cut by a new network.
        home.resumeGot = QJsonObject{{"2", 0}};
        relay.reconnect("the network changed");
        QTRY_COMPARE(home.tunnels, 2);
        QTRY_COMPARE(relay.state(), Relay::State::Connected);
        QCOMPARE(home.hello.value("resume").toString(), QString("geheim"));
        QCOMPARE(home.hello.value("got").toObject().value("2").toInt(), 5);
        QCOMPARE(home.take(Relay::DATA), frame(Relay::DATA, 2, "200 OK"));
        home.tunnel->sendBinaryMessage(frame(Relay::DATA, 2, "more"));
        QByteArray got;
        QTRY_COMPARE(got += app->readAll(), QByteArray("GET /more"));
        QCOMPARE(app->state(), QAbstractSocket::ConnectedState);
    }

    /** A gateway that does not resume: the streams of the broken tunnel are closed. */
    void dropsTheStreamsWhenNotResumed() {
        QTcpServer local;
        QVERIFY(local.listen(QHostAddress::LocalHost, 0));
        FakeHome home;
        Relay relay(settings(home, local.serverPort()));
        relay.start();
        QTRY_COMPARE(relay.state(), Relay::State::Connected);
        home.tunnel->sendBinaryMessage(frame(Relay::OPEN, 2));
        QTRY_VERIFY(local.hasPendingConnections());
        QTcpSocket *app = local.nextPendingConnection();
        QVERIFY(!home.take(Relay::OPENED).isEmpty());
        relay.reconnect("the network changed");
        QTRY_COMPARE(home.tunnels, 2);
        QCOMPARE(home.hello.value("resume").toString(), QString("geheim"));
        QTRY_COMPARE(app->state(), QAbstractSocket::UnconnectedState);
    }

    /** A pause closes the tunnel on purpose: the next one is new. */
    void aPauseIsNotResumed() {
        FakeHome home;
        Relay relay(settings(home));
        relay.start();
        QTRY_COMPARE(relay.state(), Relay::State::Connected);
        relay.setPaused(true);
        relay.setPaused(false);
        QTRY_COMPARE(home.tunnels, 2);
        QTRY_COMPARE(relay.state(), Relay::State::Connected);
        QCOMPARE(home.hello.value("resume").toString(), QString());
    }

    /** The app acknowledges what arrived, after 4 KB at the latest. */
    void acknowledges() {
        QTcpServer local;
        QVERIFY(local.listen(QHostAddress::LocalHost, 0));
        FakeHome home;
        Relay relay(settings(home, local.serverPort()));
        relay.start();
        QTRY_COMPARE(relay.state(), Relay::State::Connected);
        home.tunnel->sendBinaryMessage(frame(Relay::OPEN, 2));
        QVERIFY(!home.take(Relay::OPENED).isEmpty());
        for (int i = 0; i < 3; i++)
            home.tunnel->sendBinaryMessage(frame(Relay::DATA, 2, QByteArray(30000, 'x')));
        QByteArray ack = home.take(Relay::ACK);
        QCOMPARE(ack.size(), 13);
        QVERIFY(qFromBigEndian<quint64>(ack.constData() + 5) >= quint64(Relay::ACK_EVERY));
    }

    /** Acks also go out once a second for what came since, below 4 KB. */
    void acknowledgesOnceASecond() {
        QTcpServer local;
        QVERIFY(local.listen(QHostAddress::LocalHost, 0));
        FakeHome home;
        Relay relay(settings(home, local.serverPort()));
        relay.start();
        QTRY_COMPARE(relay.state(), Relay::State::Connected);
        home.tunnel->sendBinaryMessage(frame(Relay::OPEN, 2));
        QVERIFY(!home.take(Relay::OPENED).isEmpty());
        home.tunnel->sendBinaryMessage(frame(Relay::DATA, 2, QByteArray(100, 'x')));
        QByteArray ack = home.take(Relay::ACK);
        QCOMPARE(ack.size(), 13);
        QCOMPARE(qFromBigEndian<quint64>(ack.constData() + 5), quint64(100));
    }

    /**
     * A video socket's data waits while more than 24 KB sent are not yet acknowledged, so the
     * voice goes first; an ack lets it on.
     */
    void videoWaitsForTheGatewaysAcks() {
        FakeHome home;
        Relay relay(settings(home));
        relay.start();
        QTRY_COMPARE(relay.state(), Relay::State::Connected);
        QTcpSocket kiosk;
        kiosk.setProxy(relay.proxy());
        kiosk.connectToHost("10.0.0.5", 2324);
        QByteArray open = home.take(Relay::OPEN);
        QVERIFY(!open.isEmpty());
        quint32 id = qFromBigEndian<quint32>(open.constData() + 1);
        home.tunnel->sendBinaryMessage(frame(Relay::OPENED, id));
        QTRY_COMPARE(kiosk.state(), QAbstractSocket::ConnectedState);
        QByteArray want = "GET /api/intercom/video/call-1 HTTP/1.1\r\n\r\n" + QByteArray(100000, 'v');
        kiosk.write(want);
        auto sent = [&] {
            qint64 n = 0;
            for (int i = home.frames.size() - 1; i >= 0; i--)
                if (quint8(home.frames[i][0]) == Relay::DATA) n += home.frames.takeAt(i).size() - 5;
            return n;
        };
        QTest::qWait(1000);
        qint64 got = sent();
        QVERIFY2(got > 0 && got <= Relay::BACKLOG + 16384, qPrintable(QString::number(got)));
        while (got < want.size()) {
            QByteArray n(8, '\0');
            qToBigEndian(quint64(got), n.data());
            home.tunnel->sendBinaryMessage(frame(Relay::ACK, id, n));
            qint64 before = got;
            for (int waited = 0; waited < 5000 && got == before; waited += 20) {
                QTest::qWait(20);
                got += sent();
            }
            QVERIFY2(got > before, qPrintable(QString("stuck at %1").arg(got)));
        }
        QCOMPARE(got, qint64(want.size()));
    }

    /** A tunnel closed before the welcome failed; the next tries come every 5 seconds. */
    void aTunnelClosedBeforeTheWelcomeFailed() {
        FakeHome home;
        home.closeAtOnce = true;
        Relay relay(settings(home));
        relay.start();
        QTRY_COMPARE_WITH_TIMEOUT(relay.state(), Relay::State::Failed, 5000);
        QCOMPARE(relay.problem(), Relay::Problem::GatewayFailed);
        QCOMPARE(relay.port(), 0);
        for (int n = 2; n <= 3; n++) QTRY_COMPARE_WITH_TIMEOUT(home.hellos.size(), n, 7000);
        home.closeAtOnce = false;
        QTRY_COMPARE_WITH_TIMEOUT(relay.state(), Relay::State::Connected, 7000);
    }

    /** Data the gateway leaves unacknowledged for 5 seconds: a new tunnel resumes the streams. */
    void aTunnelStandingStillIsResumed() {
        FakeHome home;
        Relay relay(settings(home));
        relay.start();
        QTRY_COMPARE(relay.state(), Relay::State::Connected);
        QTcpSocket kiosk;
        kiosk.setProxy(relay.proxy());
        kiosk.connectToHost("10.0.0.5", 2324);
        QByteArray open = home.take(Relay::OPEN);
        QVERIFY(!open.isEmpty());
        quint32 id = qFromBigEndian<quint32>(open.constData() + 1);
        home.tunnel->sendBinaryMessage(frame(Relay::OPENED, id));
        QTRY_COMPARE(kiosk.state(), QAbstractSocket::ConnectedState);
        home.resumeGot = QJsonObject{{QString::number(id), 0}};
        kiosk.write("hello");
        QCOMPARE(home.take(Relay::DATA), frame(Relay::DATA, id, "hello"));
        QTest::qWait(3000);
        QCOMPARE(home.tunnels, 1);
        QTRY_COMPARE_WITH_TIMEOUT(home.tunnels, 2, 5000);
        QCOMPARE(home.hello.value("resume").toString(), QString("geheim"));
        // The unacknowledged bytes go again in the new tunnel, and the connection stays.
        QCOMPARE(home.take(Relay::DATA), frame(Relay::DATA, id, "hello"));
        QCOMPARE(kiosk.state(), QAbstractSocket::ConnectedState);
    }

    /** Acks that keep coming keep the tunnel. */
    void acknowledgedDataKeepsTheTunnel() {
        FakeHome home;
        Relay relay(settings(home));
        relay.start();
        QTRY_COMPARE(relay.state(), Relay::State::Connected);
        QTcpSocket kiosk;
        kiosk.setProxy(relay.proxy());
        kiosk.connectToHost("10.0.0.5", 2324);
        QByteArray open = home.take(Relay::OPEN);
        quint32 id = qFromBigEndian<quint32>(open.constData() + 1);
        home.tunnel->sendBinaryMessage(frame(Relay::OPENED, id));
        QTRY_COMPARE(kiosk.state(), QAbstractSocket::ConnectedState);
        quint64 sent = 0;
        for (int i = 0; i < 8; i++) {
            kiosk.write("tick");
            QVERIFY(!home.take(Relay::DATA).isEmpty());
            sent += 4;
            QByteArray n(8, '\0');
            qToBigEndian(sent, n.data());
            home.tunnel->sendBinaryMessage(frame(Relay::ACK, id, n));
            QTest::qWait(1000);
        }
        QCOMPARE(home.tunnels, 1);
    }

    /** The app reaches a kiosk through the SOCKS proxy. */
    void outgoingStream() {
        FakeHome home;
        Relay relay(settings(home));
        relay.start();
        QTRY_COMPARE(relay.state(), Relay::State::Connected);

        QTcpSocket kiosk;
        kiosk.setProxy(relay.proxy());
        kiosk.connectToHost("10.0.0.5", 2324);
        QByteArray open;
        QVERIFY(!(open = home.take(Relay::OPEN)).isEmpty());
        quint32 id = qFromBigEndian<quint32>(open.constData() + 1);
        QCOMPARE(id % 2, 1u);
        QCOMPARE(open.mid(5), QByteArray("10.0.0.5:2324"));
        QCOMPARE(kiosk.state(), QAbstractSocket::ConnectingState);

        home.tunnel->sendBinaryMessage(frame(Relay::OPENED, id));
        QTRY_COMPARE(kiosk.state(), QAbstractSocket::ConnectedState);
        kiosk.write("hello");
        QCOMPARE(home.take(Relay::DATA), frame(Relay::DATA, id, "hello"));
        home.tunnel->sendBinaryMessage(frame(Relay::DATA, id, "kiosk"));
        QByteArray got;
        QTRY_COMPARE(got += kiosk.readAll(), QByteArray("kiosk"));

        // The kiosk hangs up: what it sent before still arrives, then the connection closes.
        home.tunnel->sendBinaryMessage(frame(Relay::DATA, id, "bye"));
        home.tunnel->sendBinaryMessage(frame(Relay::CLOSE, id));
        QTRY_COMPARE(kiosk.state(), QAbstractSocket::UnconnectedState);
        QCOMPARE(kiosk.readAll(), QByteArray("bye"));
    }

    /** A target the gateway refuses fails the SOCKS request. */
    void refusedStream() {
        FakeHome home;
        Relay relay(settings(home));
        relay.start();
        QTRY_COMPARE(relay.state(), Relay::State::Connected);
        QTcpSocket kiosk;
        kiosk.setProxy(relay.proxy());
        QSignalSpy failed(&kiosk, &QTcpSocket::errorOccurred);
        kiosk.connectToHost("10.0.0.9", 2324);
        QByteArray open;
        QVERIFY(!(open = home.take(Relay::OPEN)).isEmpty());
        home.tunnel->sendBinaryMessage(frame(Relay::CLOSE, qFromBigEndian<quint32>(open.constData() + 1)));
        QTRY_VERIFY(failed.count() > 0);
        QVERIFY(kiosk.state() != QAbstractSocket::ConnectedState);
    }

    /** At home the tunnel closes with a reason the gateway logs, and opens again away. */
    void pauses() {
        FakeHome home;
        Relay relay(settings(home));
        relay.start();
        QTRY_COMPARE(relay.state(), Relay::State::Connected);
        relay.setPaused(true);
        QCOMPARE(relay.state(), Relay::State::Paused);
        QTRY_COMPARE(home.closeReason, QString("paused, kiosks reached directly"));
        QCOMPARE(relay.port(), 0);
        relay.setPaused(false);
        QTRY_COMPARE(relay.state(), Relay::State::Connected);
        QCOMPARE(home.tunnels, 2);
        relay.stop();
        QTRY_COMPARE(home.closeReason, QString("stopped"));
    }

    /** The gateway restarts: the relay comes back by itself. */
    void reconnects() {
        FakeHome home;
        Relay relay(settings(home));
        relay.start();
        QTRY_COMPARE(relay.state(), Relay::State::Connected);
        home.tunnel->close();
        QTRY_COMPARE(home.tunnels, 2);
        QTRY_COMPARE(relay.state(), Relay::State::Connected);
    }

    /** A gateway that does not answer a ping: the tunnel is gone and opens anew. */
    void silentGatewayReconnects() {
        FakeHome home;
        Relay relay(settings(home));
        relay.pongWaitMs = 300;
        relay.start();
        QTRY_COMPARE(relay.state(), Relay::State::Connected);
        relay.ping();
        QTest::qWait(500);
        QCOMPARE(home.tunnels, 1);
        home.pongs = false;
        relay.ping();
        QTRY_COMPARE(home.tunnels, 2);
        QTRY_COMPARE(relay.state(), Relay::State::Connected);
    }

    void reconnectsOnRequest() {
        FakeHome home;
        Relay relay(settings(home));
        relay.start();
        QTRY_COMPARE(relay.state(), Relay::State::Connected);
        relay.reconnect("the network changed");
        QTRY_COMPARE(home.tunnels, 2);
        QTRY_COMPARE(relay.state(), Relay::State::Connected);
        QCOMPARE(home.hello.value("resume").toString(), QString("geheim"));
    }

    // A new network: the relay says so at once, and reconnects only after a moment.
    void networkChangeWaitsThenReconnects() {
        FakeHome home;
        Relay relay(settings(home));
        relay.settleMs = 300;
        relay.start();
        QTRY_COMPARE(relay.state(), Relay::State::Connected);
        QSignalSpy told(&relay, &Relay::networkChanged);
        relay.networkChange("the network changed");
        QCOMPARE(told.count(), 1);
        QTest::qWait(100);
        QCOMPARE(home.tunnels, 1);
        QCOMPARE(relay.state(), Relay::State::Connected);
        QTRY_COMPARE(home.tunnels, 2);
        QTRY_COMPARE(relay.state(), Relay::State::Connected);
    }

    /**
     * The app saw the change itself: the relay reconnects at once, and its own news of the same
     * change, before or after, does not bring a second tunnel.
     */
    void networkReconnectGoesAtOnce() {
        FakeHome home;
        Relay relay(settings(home));
        relay.settleMs = 600;
        relay.start();
        QTRY_COMPARE(relay.state(), Relay::State::Connected);
        relay.networkChange("the network changed");  // Qt's news first
        relay.networkReconnect("the network changed");
        QTRY_COMPARE(home.tunnels, 2);
        QTRY_COMPARE(relay.state(), Relay::State::Connected);
        relay.networkChange("the network is back");  // and after
        QTest::qWait(1000);
        QCOMPARE(home.tunnels, 2);
        QCOMPARE(relay.state(), Relay::State::Connected);
    }

    // Back home: the kiosks answer directly within the moment, the relay pauses and does not
    // bring the tunnel up again.
    void networkChangeAtHomeDoesNotReconnect() {
        FakeHome home;
        Relay relay(settings(home));
        relay.settleMs = 300;
        relay.start();
        QTRY_COMPARE(relay.state(), Relay::State::Connected);
        relay.networkChange("the network changed");
        relay.setPaused(true);
        QTest::qWait(600);
        QCOMPARE(home.tunnels, 1);
        QCOMPARE(relay.state(), Relay::State::Paused);
    }

    // During a call a new network leaves the tunnel alone; after it, the relay catches up.
    void networkChangeDuringACallWaitsForItsEnd() {
        FakeHome home;
        Relay relay(settings(home));
        relay.settleMs = 300;
        bool calling = true;
        relay.busy = [&calling] { return calling; };
        relay.start();
        QTRY_COMPARE(relay.state(), Relay::State::Connected);
        QSignalSpy told(&relay, &Relay::networkChanged);
        relay.networkChange("the network changed");
        QCOMPARE(told.count(), 1);
        QTest::qWait(600);
        QCOMPARE(home.tunnels, 1);
        calling = false;
        relay.catchUp();
        QCOMPARE(told.count(), 2);
        QTRY_COMPARE(home.tunnels, 2);
        QTRY_COMPARE(relay.state(), Relay::State::Connected);
    }

    // A call that starts while the relay waits after a new network keeps the tunnel too.
    void callDuringTheSettleKeepsTheTunnel() {
        FakeHome home;
        Relay relay(settings(home));
        relay.settleMs = 300;
        bool calling = false;
        relay.busy = [&calling] { return calling; };
        relay.start();
        QTRY_COMPARE(relay.state(), Relay::State::Connected);
        relay.networkChange("the network changed");
        calling = true;
        QTest::qWait(600);
        QCOMPARE(home.tunnels, 1);
        calling = false;
        relay.catchUp();
        QTRY_COMPARE(home.tunnels, 2);
    }

    /**
     * A try to resume that fails is cut, not closed: a normal close would make the gateway give
     * up the streams. The next try resumes them.
     */
    void aFailedTryToResumeIsCut() {
        QTcpServer local;
        QVERIFY(local.listen(QHostAddress::LocalHost, 0));
        FakeHome home;
        Relay relay(settings(home, local.serverPort()));
        relay.start();
        QTRY_COMPARE(relay.state(), Relay::State::Connected);
        home.tunnel->sendBinaryMessage(frame(Relay::OPEN, 2));
        QTRY_VERIFY(local.hasPendingConnections());
        QTcpSocket *app = local.nextPendingConnection();
        QVERIFY(!home.take(Relay::OPENED).isEmpty());

        home.resumeGot = QJsonObject{{"2", 0}};
        home.resumeError = "the gateway is busy";
        relay.reconnect("the network changed");
        QTRY_COMPARE(home.tunnels, 2);
        QTRY_COMPARE(home.closeReasons.size(), 2);
        QCOMPARE(home.closeReasons[1], QString());
        QTRY_COMPARE_WITH_TIMEOUT(home.tunnels, 3, 10000);
        QTRY_COMPARE(relay.state(), Relay::State::Connected);
        QCOMPARE(home.hello.value("resume").toString(), QString("geheim"));
        QVERIFY(home.hello.value("got").toObject().contains("2"));
        QCOMPARE(app->state(), QAbstractSocket::ConnectedState);
    }

    /** Only who knows the secret gets through the proxy: other processes reach 127.0.0.1 too. */
    void theProxyWantsTheSecret() {
        FakeHome home;
        Relay relay(settings(home));
        relay.start();
        QTRY_COMPARE(relay.state(), Relay::State::Connected);
        quint16 port = relay.proxy().port();

        QTcpSocket plain;
        plain.connectToHost(QHostAddress::LocalHost, port);
        QVERIFY(plain.waitForConnected(5000));
        plain.write(QByteArray("\x05\x01\x00", 3));
        QByteArray got;
        QTRY_COMPARE(got += plain.readAll(), QByteArray("\x05\xff", 2));

        QTcpSocket guess;
        guess.connectToHost(QHostAddress::LocalHost, port);
        QVERIFY(guess.waitForConnected(5000));
        guess.write(QByteArray("\x05\x01\x02", 3));
        got.clear();
        QTRY_COMPARE(got += guess.readAll(), QByteArray("\x05\x02", 2));
        guess.write(QByteArray("\x01\x05relay\x05guess", 13));
        got.clear();
        QTRY_COMPARE(got += guess.readAll(), QByteArray("\x01\x01", 2));
        QTRY_COMPARE(guess.state(), QAbstractSocket::UnconnectedState);
        QVERIFY(home.take(Relay::OPEN).isEmpty());
    }

    void validates() {
        QVERIFY(Relay::validUrl("https://ha.example.org"));
        QVERIFY(!Relay::validUrl("ha.example.org"));
        // The token would cross the internet in plain text.
        QVERIFY(!Relay::validUrl("http://ha.example.org"));
        QVERIFY(Relay::validSlug("abc123_intercom_gateway"));
        QVERIFY(!Relay::validSlug("a/b"));
        QVERIFY(!Relay::validSlug(""));
    }
};

QTEST_GUILESS_MAIN(RelayTest)
#include "relay_test.moc"
