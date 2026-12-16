#include <QTest>

#include "../src/KioskList.h"

/** The list is computed from its sources; a kiosk leaves it only when no source names it. */
class KioskListTest : public QObject {
    Q_OBJECT

    static constexpr qint64 STALE = 120000;
    const Endpoint home{"10.0.0.5", 2324, false};
    const Sighting atHome{"kitchen", "Kitchen", home};
    std::unique_ptr<KioskList> list;
    QHash<QString, Peer> peers;

    KioskList::Change reconcile() { return list->reconcile(peers); }
    static Endpoint relayed(Endpoint e) {
        e.relay = true;
        return e;
    }

private slots:
    void init() {
        list = std::make_unique<KioskList>([] { return QStringLiteral("desk"); });
        peers.clear();
    }

    void aKioskFoundAndNamedByTheRelayIsListedOnce() {
        list->found(atHome, 0);
        list->setRelay({atHome});
        reconcile();
        QCOMPARE(peers.size(), 1);
        const Peer &p = peers["kitchen"];
        QVERIFY(p.direct == home);
        QVERIFY(p.relayed == relayed(home));
        QVERIFY2(!p.viaRelay, "found on the network, it starts direct");
    }

    void aKioskOnlyTheRelayNamesStartsOnTheRelay() {
        list->setRelay({atHome});
        QCOMPARE(reconcile().added, QStringList{"kitchen"});
        const Peer &p = peers["kitchen"];
        QVERIFY(p.viaRelay);
        QVERIFY2(p.direct == home, "its address at home is tried directly too");
        QCOMPARE(p.key, QString("kitchen"));
    }

    void aKioskSilentOnTheNetworkStaysWhileTheRelayNamesIt() {
        list->found(atHome, 0);
        list->setRelay({atHome});
        reconcile();
        peers["kitchen"].status = Peer::Status::Ready;
        QVERIFY(list->direct(home, false, STALE + 1, STALE));
        reconcile();
        QCOMPARE(peers.size(), 1);
        QCOMPARE(peers["kitchen"].status, Peer::Status::Ready);
    }

    void aKioskSilentOnTheNetworkLeavesWithoutAnotherSource() {
        list->found(atHome, 0);
        reconcile();
        QVERIFY2(!list->direct(home, false, 1000, STALE), "seen recently");
        QVERIFY(list->direct(home, false, STALE + 1, STALE));
        QCOMPARE(reconcile().removed, QStringList{"kitchen"});
        QVERIFY(peers.isEmpty());
    }

    void anAnswerCountsAsSeenOnTheNetwork() {
        list->found(atHome, 0);
        list->direct(home, true, STALE, STALE);
        QVERIFY(!list->direct(home, false, STALE + 1000, STALE));
    }

    void theRelaysListStaysUntilTheGatewaySendsAnother() {
        list->setRelay({atHome});
        reconcile();
        list->setRelay({});
        reconcile();
        QVERIFY(peers.isEmpty());
    }

    void aKioskAtANewAddressIsListedOnceThere() {
        list->found(atHome, 0);
        reconcile();
        peers["kitchen"].version = "1.0";
        Endpoint moved{"10.0.0.9", 2324, false};
        list->found({"kitchen", "Kitchen", moved}, 0);
        reconcile();
        QCOMPARE(peers.size(), 1);
        const Peer &p = peers["kitchen"];
        QCOMPARE(p.version, QString("1.0"));
        QVERIFY(p.direct == moved);
        QCOMPARE(p.host, QString("10.0.0.9"));
    }

    void anAddressAddedByHandJoinsItsKioskOnceItAnswers() {
        Endpoint added{"10.0.0.7", 2324, false};
        list->addManual(added);
        reconcile();
        QString key = QString(KioskList::ADDRESS) + added.key();
        QVERIFY(peers[key].manual);
        peers[key].id = "door";
        peers[key].version = "1.0";
        QVERIFY(list->answered(added, "door"));
        list->setRelay({{"door", "Door", added}});
        KioskList::Change change = reconcile();
        QVERIFY(change.added.isEmpty());
        QVERIFY(change.removed.isEmpty());
        QCOMPARE(peers.size(), 1);
        const Peer &p = peers["door"];
        QVERIFY(p.manual);
        QCOMPARE(p.version, QString("1.0"));
        QVERIFY(!p.relayed.isNull());
    }

    void anAddressAddedByHandStaysWhenSilentAndLeavesWhenRemoved() {
        Endpoint added{"10.0.0.7", 2324, false};
        list->addManual(added);
        reconcile();
        QVERIFY(!list->direct(added, false, STALE * 10, STALE));
        reconcile();
        QCOMPARE(peers.size(), 1);
        list->removeManual(peers.begin().value());
        reconcile();
        QVERIFY(peers.isEmpty());
        QVERIFY(list->manualList().isEmpty());
    }

    void thisAppIsNeverListed() {
        list->found({"desk", "Desk", home}, 0);
        list->setRelay({{"desk", "Desk", home}});
        Endpoint added{"10.0.0.8", 2324, false};
        list->addManual(added);
        list->answered(added, "desk");
        reconcile();
        QVERIFY(peers.isEmpty());
    }

    void aKioskWithoutTheRelayTurnsToItsDirectPath() {
        list->setRelay({atHome});
        reconcile();
        QVERIFY(peers["kitchen"].viaRelay);
        list->found(atHome, 0);
        list->setRelay({});
        reconcile();
        QVERIFY(!peers["kitchen"].viaRelay);
    }

    void theOtherPathIsTheDirectOrTheRelayed() {
        list->found(atHome, 0);
        list->setRelay({atHome});
        reconcile();
        Peer &p = peers["kitchen"];
        QVERIFY(p.other() == relayed(home));
        p.use(p.other());
        QVERIFY(p.viaRelay);
        QVERIFY(p.other() == home);
    }
};

QTEST_GUILESS_MAIN(KioskListTest)
#include "kiosk_list_test.moc"
