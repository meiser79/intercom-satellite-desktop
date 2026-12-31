#pragma once

#include <QByteArray>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QNetworkProxy>
#include <QObject>
#include <QPointer>
#include <QTcpServer>
#include <QElapsedTimer>
#include <QTimer>

#include <functional>
#include <memory>

class QTcpSocket;
class QWebSocket;

/**
 * The tunnel to the Intercom Gateway for Kiosk Satellite through Home Assistant ingress, for calls
 * outside the home network (docs/Relay.md in the gateway's repository). The same protocol as
 * the Android app's RelayClient.
 *
 * It signs in to Home Assistant's WebSocket API with a long-lived access token, asks for the
 * gateway app's ingress path by its slug, takes an ingress session and opens the gateway's
 * tunnel with it. Inside the tunnel every TCP connection is a stream: the gateway's streams
 * (even ids) are kiosks calling this app and go to its own server on 127.0.0.1; this app's (odd
 * ids) come from a local SOCKS5 proxy that reaches the kiosks; it takes only connections that sign
 * in with a secret made at each start, which proxy() carries.
 *
 * A tunnel that breaks keeps its streams for a moment: the next one resumes it with the gateway's
 * secret, and both sides send again what the other has not acknowledged ("Carrying a call over a
 * change of network" in docs/Relay.md).
 */
class Relay : public QObject {
    Q_OBJECT
public:
    static constexpr quint8 OPEN = 1, DATA = 2, CLOSE = 3, OPENED = 4, ACK = 5;
    /**
     * An ack goes out after this many bytes of a stream at the latest, and each ACK_MS for what
     * came since; bytes not yet acknowledged are kept up to RETAIN for resending.
     */
    static constexpr qint64 ACK_EVERY = 4 * 1024, RETAIN = 8 << 20;
    static constexpr int ACK_MS = 1000;
    /**
     * A video socket's data waits while more than this many bytes sent are not yet acknowledged,
     * so the voice goes first: the tunnel is one TCP connection, and behind video in the network's
     * buffers the voice would come late and choppy.
     */
    static constexpr qint64 BACKLOG = 24 * 1024;
    /**
     * Streams' data goes to the tunnel's socket while it holds less than this; the rest waits in
     * order, so acks and control frames, which go at once, never wait behind a stream's data.
     */
    static constexpr qint64 SOCKET_MAX = 16 * 1024;
    /**
     * Data sent and not acknowledged for this long means the tunnel stands still, as a mobile
     * network does at times while its connection seems to stand: the gateway acknowledges once a
     * second, so a new tunnel takes over the streams at once rather than after a ping went
     * unanswered.
     */
    static constexpr qint64 STALL_MS = 5000;
    /** How long a gateway that closes the tunnel before its welcome gets tries every 5 seconds. */
    static constexpr qint64 RESTART_MS = 120000;
    /** How long a broken tunnel's streams wait for the next one; the gateway waits 30 seconds. */
    static constexpr int RESUME_MS = 25000;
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
        /** This app's baby monitor server, where listeners go while this computer sends. */
        int monitorPort = 2360;
        /** A fresh intercom token for the call id "relay". */
        std::function<QString()> helloToken;
    };

    explicit Relay(Settings settings, QObject *parent = nullptr);
    ~Relay() override;

    /** Whether a URL can be Home Assistant's address: https only. */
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
     * The network changed and the app saw it: reconnects at once, without networkChange()'s wait
     * for the kiosks, since the app pauses the tunnel once one answers directly on the new
     * network. A networkChange() for the same change right after leaves the new attempt alone.
     */
    void networkReconnect(const QString &why);
    /**
     * The network changed: reconnects after a moment, unless the kiosks answer directly in the
     * meantime, as at home, and the relay pauses. Says so with networkChanged().
     */
    void networkChange(const QString &why);
    /**
     * Whether a call runs: a change of network then leaves the tunnel alone, as the call may run
     * through it, until catchUp().
     */
    std::function<bool()> busy;
    /** The call is over: a change of network it held back is dealt with now. */
    void catchUp();
    /** How long networkChange() waits; shorter in tests. */
    int settleMs = SETTLE_MS;
    /** Pings Home Assistant and the gateway; without an answer in time, it reconnects. */
    void ping();
    /** How long the answers to a ping may take; shorter in tests. */
    int pongWaitMs = WAIT_MS;
    /** After a call through the relay: three pings through the tunnel, their times to the log. */
    void measure();

    State state() const { return currentState; }
    Problem problem() const { return currentProblem; }
    QString detail() const { return currentDetail; }
    /** The port the gateway announces this app at, 0 for none. */
    int port() const { return currentState == State::Connected ? tunnelPort : 0; }
    /**
     * This computer sends a room as a baby monitor, with TLS or without, or stopped: the gateway
     * opens a port for it and announces it at home (docs/Relay.md in the gateway).
     */
    void monitor(bool on, bool tls);

    /** The kiosks the gateway knows, as its welcome lists them. */
    QJsonArray kiosks() const { return currentState == State::Connected ? kioskList : QJsonArray(); }
    /** The local SOCKS proxy into the tunnel while it is up, with its sign-in, else no proxy. */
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
        /** Bytes of the gateway's data that arrived, and what the last ack said. */
        quint64 got = 0, ackSent = 0;
        /** Data sent and not yet acknowledged, from byte keepFrom on. */
        QList<QByteArray> keep;
        quint64 keepFrom = 0;
        /** A video socket, as its request says; the first bytes each way were looked at. */
        bool video = false, seenIn = false, seenOut = false;
    };

    /** Notes a video socket from the first bytes one way, the request that opens it. */
    static void look(Stream *s, bool &seen, const QByteArray &bytes);

    void set(State s, Problem p, const QString &detail);
    void connectNow();
    void fail(Problem p, const QString &detail);
    void retry(bool wasUp);
    /**
     * Ends the session. With keep, a tunnel that was up is cut without a close, and its streams
     * wait for the next one.
     */
    void closeSession(const QString &why, bool keep = true);
    /** The gateway's welcome: takes over the streams on a resume, else drops old ones. */
    void welcomed(const QJsonObject &m);
    void sendData(Stream *s, const QByteArray &bytes);
    void ack(Stream *s);
    /** Forgets the stream's kept bytes before byte n; returns how many. */
    static qint64 trim(Stream *s, quint64 n);

    void haMessage(const QString &text);
    void openTunnel();
    void tunnelMessage(const QString &text);
    void tunnelFrame(const QByteArray &frame);
    void tunnelEnded(const QString &why);
    void watchNetwork();
    void pongMissing();

    void sendFrame(quint8 type, quint32 id, const QByteArray &payload = {});
    /** opened: the kiosk's address, followed by " babymonitor" for a listener at port M. */
    void incoming(quint32 id, const QByteArray &opened);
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
    QTimer waitTimer, validateTimer, retryTimer, pingTimer, pongTimer, settleTimer, ackTimer;
    /** Since when the gateway closes the tunnel before its welcome, as while it restarts. */
    qint64 restartSince = 0;
    QString settleWhy;
    qint64 networkAt = 0; // when networkReconnect() last reconnected
    qint64 settleAt = 0, heldAt = 0, upAt = 0; // when the network changed, when the tunnel came up
    /** A change of network held back during a call, empty for none. */
    QString heldWhy;
    /** Pings without an answer yet, and whether Home Assistant ever answered one on this connection. */
    bool haPongDue = false, tunnelPongDue = false, haPongs = false;
    /** When the last ping went out, by the wall clock, which also runs during standby. */
    qint64 lastPing = 0;
    /** When this try to connect began, for the log. */
    QElapsedTimer connecting;
    QString took() const { return QString("after %1 ms").arg(connecting.elapsed()); }
    /** The pings measure() still sends, the times so far and since when the one out waits. */
    int measuring = 0;
    QStringList measured;
    QElapsedTimer measureClock;

    int tunnelPort = 0;
    QJsonArray kioskList;
    /** What the gateway is told while this computer sends a room, else empty. */
    QJsonObject monitoring;
    QHash<quint32, Stream *> streams;
    /** The gateway's secret to resume the tunnel with. */
    QString resumeSecret;
    /** When the tunnel broke and kept its streams, 0 when it did not. */
    qint64 lostAt = 0;
    /** Sent bytes kept for resending, all streams. */
    qint64 retained = 0;
    /** Since when kept bytes wait for an ack that frees any, by the wall clock. */
    qint64 ackWaitSince = 0;
    /** Data and close frames waiting for room in the tunnel's socket, in order; data is also kept
     * for resending. */
    QList<QByteArray> dataQueue;
    /** Hands queued data frames to the socket while it has room. */
    void drain();
    QTimer lostTimer;
    quint32 lastId = 0xffffffff;  // the last odd id this side gave out

    QTcpServer socks;
    /** What a connection to the SOCKS proxy signs in with. */
    QString secret;
};
