#pragma once

#include <QHash>
#include <QHostAddress>
#include <QNetworkInterface>
#include <QObject>
#include <QSet>
#include <QTimer>
#include <QUdpSocket>

#include <functional>

/**
 * Finding kiosks and phones, and being found: DNS-SD over multicast DNS for
 * "_kiosk-satellite._tcp", announced and browsed without avahi. The service is announced as
 * "ks-<id>" with the id, name, version and port in its TXT record, as the Android app does.
 */
class Discovery : public QObject {
    Q_OBJECT
public:
    /** tls: whether this intercom takes calls with TLS, which the kiosks and the gateway read. */
    Discovery(QString id, QString name, QString version, int port, bool tls,
              QObject *parent = nullptr);
    /** Says goodbye, so others notice at once that this intercom left or restarts elsewhere. */
    ~Discovery() override;
    /** False when the mDNS port can't be used; adding kiosks by address still works. */
    bool start();
    QString errorString() const { return error; }

    /**
     * Announces this computer as a baby monitor sender on port, as "_intercom-bm._tcp" with its
     * name, as the Android app does; port 0 says goodbye.
     */
    void announceMonitor(int port, bool tls);

    /** The networks for the log: each interface's address, and which has the default route. */
    static QString describeLinks();

    /** This computer's address on the network its default route goes to. */
    static QString localIp();

signals:
    void found(const QString &host, int port, bool tls, const QString &id, const QString &name);
    /** The Intercom Gateway app announced itself, with its Home Assistant app slug. */
    void gatewayFound(const QString &slug);
    /**
     * A baby monitor announced itself: a kiosk's plugin, a phone or computer that sends, or the
     * gateway for one away from home; service tells announcements of the same room apart.
     */
    void monitorFound(const QString &service, const QString &name, const QString &host, int port);
    /** It said goodbye, or stopped answering. */
    void monitorLost(const QString &service);
    /**
     * This computer's networks or its addresses on them changed, as from a hotspot to the home
     * Wi-Fi, which Qt does not tell as a change of the transport medium.
     */
    void linksChanged();

private:
    /** A network to be found on, with this computer's address there. */
    struct Link {
        QNetworkInterface interface;
        QHostAddress ip;
    };
    static QList<Link> links();

    struct Service {
        QString target;
        int port = 0;
        QHash<QString, QString> txt;
        bool hasTxt = false;
    };

    /** Joins the mDNS group on networks not joined yet; false when on none. */
    bool join();
    /** The networks with this computer's addresses there, to notice a change. */
    static QString linksKey();
    /**
     * Listens to the kernel's news of addresses and interfaces over netlink, so a new network is
     * noticed at once without asking every second.
     */
    void watchLinks();
    /** The kernel said something changed: joins and announces when the networks differ. */
    void checkLinks();
    /** Records with no time to live are a goodbye. */
    void announce(bool goodbye = false);
    void query();
    void read();
    void handle(const QByteArray &packet);
    void sendQuery(const QList<QPair<QString, quint16>> &questions);
    /** On every network, or the default one when none is known. */
    void send(const std::function<QByteArray(const QHostAddress &ip)> &packet);
    QByteArray records(const QHostAddress &ip, bool goodbye, int *count) const;
    /** The baby monitor announcements that stopped answering go. */
    void expireMonitors();

    QString id, name, version, instance, hostName, error;
    int port;
    bool tls;
    QUdpSocket socket;
    QTimer timer;
    int ticks = 0;
    QHash<QString, Service> services;  // by instance name, lower case
    QHash<QString, QString> addresses; // host name (lower case) to IPv4 address
    QSet<QString> joined;              // interface names
    QString shownLinks;                // linksKey() as last seen
    int netlink = -1;                  // the kernel's routing socket, -1 without
    QTimer linkSettle;                 // a change comes as several messages: one check after them
    QSet<QString> gateways;            // gateway instances whose TXT record came
    int monitorPort = 0;
    bool monitorTls = false;
    QString monitorInstance;
    QHash<QString, qint64> monitorsSeen; // baby monitor instances (lower case), when last heard
};
