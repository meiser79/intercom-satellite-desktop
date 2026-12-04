#pragma once

#include <QByteArray>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QNetworkProxy>
#include <QObject>
#include <QPointer>
#include <QTcpServer>
#include <QTimer>

#include <functional>
#include <memory>

class QTcpSocket;
class QWebSocket;

/**
 * The tunnel to the Kiosk Satellite Intercom Gateway through Home Assistant ingress, for calls
 * outside the home network (docs/Relay.md in the gateway's repository). The same protocol as
 * the Android app's RelayClient.
 *
 * It signs in to Home Assistant's WebSocket API with a long-lived access token, asks for the
 * gateway app's ingress path by its slug, takes an ingress session and opens the gateway's
 * tunnel with it. Inside the tunnel every TCP connection is a stream: the gateway's streams
 * (even ids) are kiosks calling this app and go to its own server on 127.0.0.1; this app's (odd
 * ids) come from a local SOCKS5 proxy that reaches the kiosks.
 */
class Relay : public QObject {
    Q_OBJECT
public:
    static constexpr quint8 OPEN = 1, DATA = 2, CLOSE = 3, OPENED = 4;
    /** How long Home Assistant and the gateway get for each answer. */
    static constexpr int WAIT_MS = 15000;
    /** The ingress session is checked this often, which keeps it valid. */
    static constexpr int VALIDATE_MS = 60000;
    /**
     * Pings keep proxies in front of Home Assistant from closing quiet connections, and their
     * answers show that the connections still stand: Home Assistant answers a WebSocket ping,
     * the gateway its own {"type":"ping"} in the tunnel with a pong.
     */
    static constexpr int PING_MS = 30000;
    /** How long after a change of network the kiosks get to answer directly. */
    static constexpr int SETTLE_MS = 4000;

    enum class State { Off, Paused, Connecting, Connected, Failed };
    enum class Problem {
        None,
        /** Home Assistant refused the token. */
        Token,
        /** The gateway app's slug is not known yet. */
        NoSlug,
        /** Home Assistant knows no gateway app by that slug. */
        NoGateway,
        /** The gateway refused the intercom key. */
        Key,
        /** The gateway refused for another reason; the detail, in the log, says why. */
        Refused,
        /** Home Assistant's address does not resolve or does not take connections. */
        HaUnreachable,
        /** The secure connection to Home Assistant failed, e.g. an untrusted certificate. */
        HaTls,
        /** Home Assistant did not answer in time. */
        HaSilent,
        /** Home Assistant closed the connection. */
        HaClosed,
        /** Home Assistant answered a request with an error. */
        HaError,
        /** The gateway did not answer the tunnel's hello in time. */
        GatewaySilent,
        /** The tunnel to the gateway failed before it was up. */
        GatewayFailed,
    };

    struct Settings {
        QString base;      // Home Assistant's external URL, e.g. https://ha.example.org
        QString haToken;   // a long-lived access token
        QString slug;      // the gateway app's slug
        QString id, name, version;
        bool tls = false;  // whether this app's intercom server uses TLS
        int localPort = 0; // this app's intercom server, where the kiosks' calls go
        /** A fresh intercom token for the call id "relay". */
        std::function<QString()> helloToken;
    };

    explicit Relay(Settings settings, QObject *parent = nullptr);
    ~Relay() override;

    /** Whether a URL can be Home Assistant's address. */
    static bool validUrl(const QString &url);
    /** Whether a slug can be an app's slug. */
    static bool validSlug(const QString &slug);

    /** Opens the SOCKS proxy and connects; false when no local port is free. */
    bool start();
    void stop();
    /**
     * Holds the tunnel while the kiosks are reached directly, so the gateway's announcement of
     * this app does not compete with the app's own on the home network.
     */
    void setPaused(bool paused);
    /**
     * Gives up the tunnel and connects again at once, e.g. when the network changed or the
     * computer woke from standby; the reason goes to the log.
     */
    void reconnect(const QString &why);
    /**
     * The network changed: reconnects after a moment, unless the kiosks answer directly in the
     * meantime, as at home, and the relay pauses. Says so with networkChanged().
     */
    void networkChange(const QString &why);
    /** How long networkChange() waits; shorter in tests. */
    int settleMs = SETTLE_MS;
    /** Pings Home Assistant and the gateway; without an answer in time, it reconnects. */
    void ping();
    /** How long the answers to a ping may take; shorter in tests. */
    int pongWaitMs = WAIT_MS;

    State state() const { return currentState; }
    Problem problem() const { return currentProblem; }
    QString detail() const { return currentDetail; }
    /** The port the gateway announces this app at, 0 for none. */
    int port() const { return currentState == State::Connected ? tunnelPort : 0; }
    /** The kiosks the gateway knows, as its welcome lists them. */
    QJsonArray kiosks() const { return currentState == State::Connected ? kioskList : QJsonArray(); }
    /** The local SOCKS proxy into the tunnel while it is up, else no proxy. */
    QNetworkProxy proxy() const;

signals:
    /** The state, the problem or the kiosk list changed. */
    void changed();
    /** A new network: time to see whether the kiosks answer directly. */
    void networkChanged();

private:
    struct Stream {
        quint32 id = 0;
        QPointer<QTcpSocket> socket;
        /** Bytes from the tunnel waiting for the local connection. */
        QByteArray pending;
        bool opened = false, peerClosed = false, connected = false;
        /** A SOCKS client waiting for the gateway's answer; it gets ok or fail. */
        QByteArray okReply, failReply;
    };

    void set(State s, Problem p, const QString &detail);
    void connectNow();
    void fail(Problem p, const QString &detail);
    void retry(bool wasUp);
    void closeSession(const QString &why);

    void haMessage(const QString &text);
    void openTunnel();
    void tunnelMessage(const QString &text);
    void tunnelFrame(const QByteArray &frame);
    void tunnelEnded(const QString &why);
    void watchNetwork();
    void pongMissing();

    void sendFrame(quint8 type, quint32 id, const QByteArray &payload = {});
    void incoming(quint32 id);
    void pump(Stream *s);
    void deliver(Stream *s, const QByteArray &bytes);
    void remoteClose(Stream *s);
    void drop(quint32 id, bool tell);
    void dropAll();

    void socksAccept();
    void socksRead(QTcpSocket *c);

    Settings settings;
    State currentState = State::Off;
    Problem currentProblem = Problem::None;
    QString currentDetail;
    bool running = false, paused = false, tunnelUp = false;
    int backoffMs = 5000;

    QPointer<QWebSocket> ha, tunnel;
    int haStep = 0;  // 0 waits for auth_required, 1 for auth_ok, 2 for the commands' results
    int nextCommand = 0;
    int infoId = 0, sessionId = 0, validateId = 0;
    QString ingressPath, session;
    QTimer waitTimer, validateTimer, retryTimer, pingTimer, pongTimer, settleTimer;
    QString settleWhy;
    /** Pings without an answer yet, and whether each side ever answered one on this connection. */
    bool haPongDue = false, tunnelPongDue = false, haPongs = false, gatewayPongs = false;
    /** When the last ping went out, by the wall clock, which also runs during standby. */
    qint64 lastPing = 0;

    int tunnelPort = 0;
    QJsonArray kioskList;
    QHash<quint32, Stream *> streams;
    quint32 lastId = 0xffffffff;  // the last odd id this side gave out

    QTcpServer socks;
};
