// The baby monitor: the gate, the rooms by announcement, and listening to a room served by this
// app's own server over loopback, as to a kiosk's plugin: the probe, the room, talking back, the
// alarms and following a room that moved.
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QSignalSpy>
#include <QSslConfiguration>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTest>
#include <QWebSocket>

#include <cmath>
#include <memory>

#include "../src/BabyMonitor.h"
#include "../src/Config.h"
#include "../src/MonitorRooms.h"
#include "../src/MonitorServer.h"
#include "../src/Tls.h"
#include "../src/VoxGate.h"
#include "../src/Wire.h"

namespace {
/** 80 ms of a 440 Hz tone at this share of full scale. */
QByteArray tone(double amplitude) {
    QByteArray f(Wire::FRAME_BYTES, '\0');
    auto *s = reinterpret_cast<qint16 *>(f.data());
    for (int i = 0; i < Wire::FRAME_BYTES / 2; i++)
        s[i] = qint16(amplitude * 32767 * std::sin(2 * M_PI * 440 * i / 16000.0));
    return f;
}

/** Forwards connections to a server; cut() breaks them without a close, as a lost network. */
class Proxy : public QObject {
public:
    explicit Proxy(quint16 to) : to(to) {
        server.listen(QHostAddress::LocalHost, 0);
        connect(&server, &QTcpServer::newConnection, this, [this] {
            while (QTcpSocket *in = server.nextPendingConnection()) {
                auto *out = new QTcpSocket(this);
                pairs << in << out;
                connect(in, &QTcpSocket::readyRead, out, [in, out] { out->write(in->readAll()); });
                connect(out, &QTcpSocket::readyRead, in, [in, out] { in->write(out->readAll()); });
                connect(out, &QTcpSocket::connected, out, [in, out] { out->write(in->readAll()); });
                out->connectToHost(QHostAddress::LocalHost, this->to);
            }
        });
    }
    quint16 port() const { return server.serverPort(); }
    /** Drops every connection, and takes no new ones. */
    void cut() {
        server.close();
        for (const QPointer<QTcpSocket> &s : std::as_const(pairs))
            if (s) s->abort();
    }

private:
    QTcpServer server;
    quint16 to;
    QList<QPointer<QTcpSocket>> pairs;
};
}  // namespace

class MonitorTest : public QObject {
    Q_OBJECT

    QTemporaryDir dir;
    std::unique_ptr<Config> config, sender;
    std::unique_ptr<Wire> listenerWire, senderWire;

    std::unique_ptr<MonitorServer> server(const QSslConfiguration *ssl = nullptr,
                                          const QString &key = "intercom-key") {
        MonitorServer::Room room;
        room.fingerprint = [key] { return Wire::fingerprint(key); };
        room.verify = [this](const QString &token) {
            return senderWire->verify(token, "babymonitor").value("from").toString();
        };
        auto s = std::make_unique<MonitorServer>(room, ssl);
        s->listen(0);
        return s;
    }

    std::unique_ptr<BabyMonitor> listener(int lostAlarmMs = 400) {
        return std::make_unique<BabyMonitor>(*config, *listenerWire, BabyMonitor::Hooks{}, nullptr,
                                             BabyMonitor::PORT, 100, lostAlarmMs);
    }

    static Peer room(quint16 port, const QString &name = "Nursery") {
        Peer p("127.0.0.1", 2324, false);
        p.id = "kiosk-1";
        p.name = name;
        p.monitorPort = port;
        return p;
    }

    static BabyMonitor::Probe probe(BabyMonitor &m, const Peer &p) {
        std::optional<BabyMonitor::Probe> got;
        m.probe(p, [&got](BabyMonitor::Probe answer) { got = answer; });
        for (int waited = 0; !got && waited < 8000; waited += 20) QTest::qWait(20);
        return got.value_or(BabyMonitor::Probe(-1));
    }

private slots:
    void initTestCase() {
        config = std::make_unique<Config>(dir.filePath("listener.conf"));
        config->setIdentity("Phone", "intercom-key");
        config->setTls(false);
        sender = std::make_unique<Config>(dir.filePath("sender.conf"));
        sender->setIdentity("Nursery", "intercom-key");
        listenerWire = std::make_unique<Wire>(config->key());
        senderWire = std::make_unique<Wire>(sender->key());
    }

    void gateStaysClosedInQuiet() {
        VoxGate g;
        for (int i = 0; i < 100; i++) QVERIFY(!g.feed(tone(0.001)));
        QVERIFY(g.levelDb() < -55);
    }

    void gateOpensOnASoundAndCloses() {
        VoxGate g(12, 400);
        for (int i = 0; i < 50; i++) g.feed(tone(0.001));
        // A click does not open it, a sound of three frames does.
        QVERIFY(!g.feed(tone(0.3)));
        QVERIFY(!g.feed(tone(0.3)));
        QVERIFY(g.feed(tone(0.3)));
        int frames = 0;
        while (g.feed(tone(0.001)) && frames < 200) frames++;
        QVERIFY(frames > 5);
        QVERIFY(frames < 100);
    }

    void thresholdIsClamped() {
        QCOMPARE(VoxGate::clampThreshold(1), VoxGate::MIN_ABOVE_FLOOR_DB);
        QCOMPARE(VoxGate::clampThreshold(100), VoxGate::MAX_ABOVE_FLOOR_DB);
        QCOMPARE(VoxGate::clampThreshold(std::nan("")), VoxGate::DEFAULT_ABOVE_FLOOR_DB);
    }

    /** A kiosk has its room by name: the announcement at its address first, else the latest. */
    void roomsByName() {
        MonitorRooms rooms;
        rooms.put("a", "Kitchen", "10.0.0.5", 2360);
        rooms.put("b", "kitchen", "10.0.0.9", 40000);
        QCOMPARE(rooms.port("Kitchen", "10.0.0.5"), 2360);
        QCOMPARE(rooms.port("Kitchen", "10.0.0.7"), 40000);
        QVERIFY(rooms.lost("b"));
        QVERIFY(!rooms.lost("b"));
        QCOMPARE(rooms.port("Kitchen", "10.0.0.7"), 2360);
        QCOMPARE(rooms.port("Bath", "10.0.0.5"), 0);
        QCOMPARE(rooms.port("", "10.0.0.5"), 0);
    }

    void probeTellsWhetherOneCanListen() {
        auto m = listener();
        auto same = server();
        QCOMPARE(probe(*m, room(same->port())), BabyMonitor::Probe::Available);
        auto other = server(nullptr, "another-key");
        QCOMPARE(probe(*m, room(other->port())), BabyMonitor::Probe::OtherKey);
        quint16 dead = 0;
        {
            QTcpServer gone;
            gone.listen(QHostAddress::LocalHost, 0);
            dead = gone.serverPort();
        }
        QCOMPARE(probe(*m, room(dead)), BabyMonitor::Probe::None);
    }

    /** A plugin with TLS, asked without, shows as such rather than as missing. */
    void probeTellsTheOtherTlsSetting() {
        Config tls(dir.filePath("tls.conf"));
        tls.setIdentity("Nursery", "intercom-key");
        tls.setTls(true);
        QSslConfiguration ssl;
        QString error;
        QVERIFY2(Tls::server(tls, &ssl, &error), qPrintable(error));
        auto s = server(&ssl);
        QVERIFY(s->secure());
        auto m = listener();
        QCOMPARE(probe(*m, room(s->port())), BabyMonitor::Probe::OtherTls);
    }

    void listensToTheRoom() {
        auto s = server();
        auto m = listener();
        m->start(room(s->port()));
        QTRY_VERIFY(m->linked());
        QCOMPARE(s->listenerCount(), 1);
        m->levels(true);
        QTest::qWait(100);
        for (int i = 0; i < 30; i++) s->feed(tone(0.001));
        QVERIFY(!m->gateOpen());
        for (int i = 0; i < 6; i++) s->feed(tone(0.3));
        QTRY_VERIFY(m->gateOpen());
        QTRY_VERIFY(m->heardShare() > 0);
        QTRY_VERIFY(m->levelShare() > 0.5);
        QVERIFY(m->alarm().isEmpty());
        m->stop();
        QVERIFY(!m->running());
        QTRY_COMPARE(s->listenerCount(), 0);
        QVERIFY(m->alarm().isEmpty());
    }

    /** Talking back, the sender takes the listener's voice and holds the room meanwhile. */
    void talksBack() {
        auto s = server();
        QSignalSpy talking(s.get(), &MonitorServer::talking);
        auto m = listener();
        m->start(room(s->port()));
        QTRY_VERIFY(m->linked());
        m->talk(true);
        QVERIFY(m->talking());
        QTRY_COMPARE(talking.size(), 1);
        QCOMPARE(talking[0][0].toBool(), true);
        m->talk(false);
        QTRY_COMPARE(talking.size(), 2);
        QCOMPARE(talking[1][0].toBool(), false);
    }

    void aStoppedSenderRaisesTheAlarm() {
        auto s = server();
        auto m = listener();
        QSignalSpy alarms(m.get(), &BabyMonitor::alarmRaised);
        m->start(room(s->port()));
        QTRY_VERIFY(m->linked());
        s->stop();
        QTRY_COMPARE(alarms.size(), 1);
        QVERIFY(m->alarm().contains("stopped"));
        m->silence();
        QVERIFY(m->alarm().isEmpty());
    }

    /** A link that breaks comes back on its own; the alarm sounds only when it stays lost. */
    void aLostLinkRaisesTheAlarmLater() {
        auto s = server();
        Proxy proxy(s->port());
        auto m = listener(600);
        QSignalSpy alarms(m.get(), &BabyMonitor::alarmRaised);
        m->start(room(proxy.port()));
        QTRY_VERIFY(m->linked());
        proxy.cut();
        QTRY_VERIFY(!m->linked());
        QTest::qWait(300);
        QCOMPARE(alarms.size(), 0);
        QTRY_COMPARE(alarms.size(), 1);
        QVERIFY(m->alarm().contains("lost"));
    }

    /** This computer's own change of network drops the link quietly, and it comes back. */
    void ownNetworkChangeSoundsNoAlarm() {
        auto s = server();
        auto m = listener(300);
        QSignalSpy alarms(m.get(), &BabyMonitor::alarmRaised);
        m->start(room(s->port()));
        QTRY_VERIFY(m->linked());
        m->networkChanged();
        QVERIFY(!m->linked());
        QTRY_VERIFY(m->linked());
        // With no way to the room after the change, it waits for one longer than for a lost link.
        Proxy proxy(s->port());
        m->follow(room(proxy.port()));
        QTRY_VERIFY(m->linked());
        proxy.cut();
        m->networkChanged();
        QTest::qWait(1000);
        QCOMPARE(alarms.size(), 0);
        m->stop();
        QCOMPARE(alarms.size(), 0);
    }

    /** The room reached another way: the link goes there at once, without an alarm. */
    void followsARoomThatMoved() {
        auto a = server(), b = server();
        auto m = listener();
        QSignalSpy alarms(m.get(), &BabyMonitor::alarmRaised);
        m->start(room(a->port()));
        QTRY_VERIFY(m->linked());
        m->follow(room(a->port()));  // the same way: nothing happens
        QVERIFY(m->linked());
        m->follow(room(b->port()));
        QTRY_COMPARE(b->listenerCount(), 1);
        QTRY_COMPARE(a->listenerCount(), 0);
        QTRY_VERIFY(m->linked());
        Peer other = room(a->port());
        other.id = "kiosk-2";
        m->follow(other);  // another kiosk: not this room
        QTest::qWait(200);
        QCOMPARE(b->listenerCount(), 1);
        QCOMPARE(alarms.size(), 0);
    }

    /** The room moves to a way that does not answer: the alarm sounds as for a link that broke. */
    void aMoveToAWayThatFailsRaisesTheAlarm() {
        auto s = server();
        auto m = listener(400);
        QSignalSpy alarms(m.get(), &BabyMonitor::alarmRaised);
        m->start(room(s->port()));
        QTRY_VERIFY(m->linked());
        QTcpServer closed;
        QVERIFY(closed.listen(QHostAddress::LocalHost));
        quint16 nowhere = closed.serverPort();
        closed.close();
        m->follow(room(nowhere));
        QTRY_COMPARE(alarms.size(), 1);
        QVERIFY(m->alarm().contains("lost"));
    }

    /** Through the relay every listener comes from 127.0.0.1: probes are not limited there. */
    void probesFromTheRelayAreNotLimited() {
        auto s = server();
        for (int i = 0; i < 3; i++) {
            QNetworkAccessManager nam;
            QNetworkReply *r = nam.get(QNetworkRequest(QUrl(QString("http://127.0.0.1:%1/babymonitor/identity").arg(s->port()))));
            QTRY_VERIFY(r->isFinished());
            QCOMPARE(r->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt(), 200);
            r->deleteLater();
        }
    }

    /** A token for something else, or none, gets no room. */
    void refusesWithoutAValidToken() {
        auto s = server();
        QWebSocket ws;
        ws.open(QUrl(QString("ws://127.0.0.1:%1/babymonitor/listen?token=%2")
                         .arg(s->port())
                         .arg(listenerWire->token("call-1", "x"))));
        QTest::qWait(500);
        QVERIFY(ws.state() != QAbstractSocket::ConnectedState);
        QCOMPARE(s->listenerCount(), 0);
    }
};

QTEST_MAIN(MonitorTest)
#include "monitor_test.moc"
