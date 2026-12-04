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
            hello = parse(t);
            if (!welcomeError.isEmpty())
                ws->sendTextMessage(text({{"type", "error"}, {"message", welcomeError}}));
            else
                ws->sendTextMessage(text(
                    {{"type", "welcome"},
                     {"port", 2330},
                     {"kiosks", QJsonArray{QJsonObject{{"id", "k1"}, {"name", "Kitchen"},
                                                       {"address", "10.0.0.5"}, {"port", 2324}}}}}));
        });
        connect(ws, &QWebSocket::binaryMessageReceived, ws,
                [this](const QByteArray &b) { frames << b; });
        connect(ws, &QWebSocket::disconnected, ws, [this, ws] {
            closeReason = ws->closeReason();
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

    /** A gateway that answered pings and stops: the tunnel is gone and opens anew. */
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

    /** A gateway from before the keepalive never answers it and keeps its tunnel. */
    void olderGatewayKeepsItsTunnel() {
        FakeHome home;
        home.pongs = false;
        Relay relay(settings(home));
        relay.pongWaitMs = 300;
        relay.start();
        QTRY_COMPARE(relay.state(), Relay::State::Connected);
        relay.ping();
        QTest::qWait(500);
        relay.ping();
        QTest::qWait(500);
        QCOMPARE(home.tunnels, 1);
        QCOMPARE(relay.state(), Relay::State::Connected);
    }

    void reconnectsOnRequest() {
        FakeHome home;
        Relay relay(settings(home));
        relay.start();
        QTRY_COMPARE(relay.state(), Relay::State::Connected);
        relay.reconnect("the network changed");
        QTRY_COMPARE(home.tunnels, 2);
        QTRY_COMPARE(relay.state(), Relay::State::Connected);
        QTRY_COMPARE(home.closeReason, QString("reconnecting"));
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

    void validates() {
        QVERIFY(Relay::validUrl("https://ha.example.org"));
        QVERIFY(!Relay::validUrl("ha.example.org"));
        QVERIFY(Relay::validSlug("abc123_intercom_gateway"));
        QVERIFY(!Relay::validSlug("a/b"));
        QVERIFY(!Relay::validSlug(""));
    }
};

QTEST_GUILESS_MAIN(RelayTest)
#include "relay_test.moc"
