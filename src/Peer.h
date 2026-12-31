#pragma once

#include <QJsonObject>
#include <QString>

/** Where a kiosk answers: its address and admin port, with TLS, directly or through the relay. */
struct Endpoint {
    QString host;
    int port = 2324;
    bool tls = false, relay = false;

    bool isNull() const { return host.isEmpty(); }
    QString key() const { return host + ":" + QString::number(port); }
    bool operator==(const Endpoint &o) const {
        return host == o.host && port == o.port && tls == o.tls && relay == o.relay;
    }
    bool operator!=(const Endpoint &o) const { return !(*this == o); }
};

/** A kiosk, or another Intercom Satellite, as this app knows it. */
struct Peer {
    enum class Status { Checking, Ready, Unreachable, Off, Dnd, KeyMismatch, TlsMismatch };

    QString host;
    int adminPort = 2324;  // where it was found or added; its identity answers there
    int port = 2324;       // where its intercom answers, from the identity
    bool adminTls = false, tls = false;
    QString id, name, version;
    /** Why the last check failed, for the user; empty when it didn't. */
    QString problem;
    Status status = Status::Checking;
    bool ready = false;
    bool manual = false;
    bool video = false;
    /** Whether the kiosk takes a call back after this app's network changed (resume). */
    bool resume = false;
    /** Reached through the relay's tunnel, from away from home: the path in use. */
    bool viaRelay = false;
    /** Its key in the list (KioskList): its id, or its address while it has not said it. */
    QString key;
    /** Its address directly and through the relay, as its sources give them; null for none. */
    Endpoint direct, relayed;
    qint64 checked = 0;
    /**
     * The check under way. An answer to an older one, or to an entry that was at this address
     * before, e.g. through a tunnel that has since closed, counts for nothing.
     */
    quint64 probe = 0;
    /** When it last answered, or was found; found devices that stop answering are dropped. */
    qint64 seen = 0;
    /** Where its baby monitor answers, from mDNS or the relay's list; 0 for the default. */
    int monitorPort = 0;
    /** What its baby monitor answered at the last check: 0 none, 1 available, 2 another key,
     * 3 another TLS setting (BabyMonitor::Probe). */
    int monitor = 0;

    Peer() = default;
    Peer(QString host, int port, bool tls)
        : host(std::move(host)), adminPort(port), port(port), adminTls(tls), tls(tls) {}

    QString addressKey() const { return host + ":" + QString::number(adminPort); }

    /** The path in use. */
    Endpoint path() const { return {host, adminPort, adminTls, viaRelay}; }
    /** Takes another path; the intercom's own port comes with the next identity. */
    void use(const Endpoint &e) {
        host = e.host;
        adminPort = port = e.port;
        adminTls = tls = e.tls;
        viaRelay = e.relay;
    }
    /** Moves to another path of the same kiosk; its intercom port and TLS stay as they were. */
    void moveTo(const Endpoint &e) {
        int intercomPort = port;
        bool intercomTls = tls;
        use(e);
        port = intercomPort;
        tls = intercomTls;
    }
    /** The path not in use, null when there is none. */
    Endpoint other() const {
        Endpoint now = path();
        if (now == direct) return relayed;
        if (now == relayed) return direct;
        return {};
    }

    QString base(bool admin) const {
        bool secure = admin ? adminTls : tls;
        QString h = host.contains(':') ? "[" + host + "]" : host;
        return QString(secure ? "https://" : "http://") + h + ":" +
               QString::number(admin ? adminPort : port);
    }

    /**
     * Whether the computer is home: a kiosk answers directly where the gateway says it is at home.
     * Elsewhere on a network, such as a kiosk that came along to a friend's Wi-Fi, it answers at
     * another address, and the relay stays for the kiosks at home. Until the gateway named its
     * kiosks, the relay connects to learn them: a kiosk that answers proves nothing yet. Only
     * kiosks seen directly since [since] count.
     */
    template <typename Peers> static bool atHome(const Peers &peers, qint64 since = 0) {
        for (const Peer &p : peers)
            if (!p.viaRelay && p.ready && p.seen >= since && !p.relayed.isNull() &&
                p.relayed.host == p.host)
                return true;
        return false;
    }

    /** The caller of a request, at the address the request really came from. */
    static Peer from(const QJsonObject &j, const QString &actualHost) {
        Peer p(actualHost, j.value("port").toInt(2324), j.value("tls").toBool());
        p.id = j.value("id").toString();
        p.name = j.value("name").toString();
        p.version = j.value("version").toString();
        return p;
    }
};
