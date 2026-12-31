#pragma once

#include <QElapsedTimer>
#include <QHash>
#include <QList>
#include <QObject>
#include <QSslConfiguration>
#include <QTimer>
#include <QWebSocketServer>

#include <functional>
#include <memory>

#include "G722.h"
#include "VoxGate.h"

class QTcpServer;
class QTcpSocket;
class QWebSocket;

/**
 * This computer as the sender of a baby monitor, in the protocol of the baby monitor plugin (its
 * README), so the apps and a kiosk's plugin listen to it as to a kiosk:
 * GET /babymonitor/identity and the WebSocket /babymonitor/listen. Each listener has a gate of
 * its own; the room reaches it only while that gate is open, or always if it asks for that. PCM,
 * over TLS with this app's own certificate when it is set to TLS, which listeners take unchecked
 * as kiosks take each other's. A listener that asks for G.722, through the gateway's relay while
 * this computer sends away from home, gets the room and sends its voice that way.
 */
class MonitorServer : public QObject {
    Q_OBJECT
public:
    static constexpr quint16 PORT = 2360;
    static constexpr auto VERSION = "1";
    static constexpr int MAX_LISTENERS = 8;
    /** About a second of room before the gate opens, so the first cry is not cut off. */
    static constexpr int PRE_ROLL_FRAMES = 12;
    /** Levels twice a second: every sixth frame of 80 ms. */
    static constexpr int LEVEL_EVERY = 6;
    /** What a slow listener may have waiting before new frames are dropped. */
    static constexpr qint64 QUEUE_BYTES = 50 * 2560;
    static constexpr int PING_MS = 15000;
    /** Without anything from a listener for this long, its socket is closed. */
    static constexpr qint64 SILENT_MS = 45000;

    struct Room {
        /** The intercom key's fingerprint, as a listener compares it. */
        std::function<QString()> fingerprint;
        /** Who sent a valid, unused baby monitor token, or an empty string. */
        std::function<QString(const QString &token)> verify;
    };

    /** ssl: this app's certificate with TLS on, else null for plain connections. */
    MonitorServer(Room room, const QSslConfiguration *ssl, QObject *parent = nullptr);
    ~MonitorServer() override;

    bool listen(quint16 port);
    QString errorString() const;
    quint16 port() const;
    bool secure() const { return isSecure; }

    /** One frame of the room from the microphone. */
    void feed(const QByteArray &pcm);
    /** The microphone stopped, with a reason for the listeners, or empty once it is back. */
    void paused(const QString &reason);
    int listenerCount() const { return int(listeners.size()); }
    /** Whether any listener's gate is open: the room makes a sound. */
    bool sound() const { return isSound; }
    /** Sends every listener a goodbye, as from a plugin that stops, and closes the port. */
    void stop();

signals:
    void listenersChanged(int count);
    /** A listener started or stopped talking back. */
    void talking(bool on);
    /** A piece of a listener's voice, 16 kHz PCM16. */
    void talk(const QByteArray &pcm);
    void soundChanged(bool on);

private:
    struct Listener {
        QWebSocket *socket = nullptr;
        VoxGate gate;
        bool always = false, levels = false, wasOpen = false;
        int frames = 0;
        QList<QByteArray> preRoll;
        std::unique_ptr<G722::Encoder> encoder;
        std::unique_ptr<G722::Decoder> decoder;
        QElapsedTimer heard;
    };

    void accept();
    void read(QTcpSocket *socket);
    void respond(QTcpSocket *socket, int code, const QJsonObject &body);
    void upgraded();
    void command(Listener *l, const QString &text);
    void audio(Listener *l, const QByteArray &pcm);
    void gone(QWebSocket *socket);
    void updateSound();
    bool probe(const QString &address);
    /** The listener for the log: its address, or the relay. */
    static QString who(QWebSocket *socket);

    Room room;
    bool isSecure;
    std::unique_ptr<QTcpServer> tcp;
    QWebSocketServer sockets;
    QHash<QWebSocket *, Listener *> listeners;
    QWebSocket *talker = nullptr;
    QString pausedReason;
    bool isSound = false;
    QTimer pings;
    /** When each address last asked for the identity: one a second. */
    QHash<QString, qint64> probes;
};
