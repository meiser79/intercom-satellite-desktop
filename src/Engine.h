#pragma once

#include <optional>
#include <QElapsedTimer>
#include <QHash>
#include <QImage>
#include <QJsonObject>
#include <QMap>
#include <QNetworkAccessManager>
#include <QObject>
#include <QPointer>
#include <QSet>
#include <QTimer>
#include <QWebSocket>

#include <functional>
#include <memory>

#include "Audio.h"
#include "BabyMonitor.h"
#include "CallState.h"
#include "Camera.h"
#include "Config.h"
#include "G722.h"
#include "KioskList.h"
#include "MonitorRooms.h"
#include "MonitorSender.h"
#include "Peer.h"
#include "Relay.h"
#include "VideoCodec.h"
#include "Wire.h"

class Discovery;
class HttpServer;
class VideoLink;

/**
 * The intercom: finds kiosks, places and takes calls and announcements, and runs their sound and
 * pictures. The protocol and its timings follow Kiosk Satellite and the Android app's Engine.
 *
 * States: idle; calling (this side rings a kiosk); ringing (a kiosk rings here); connecting
 * (answered, the audio socket opens); in_call; listening (an announcement plays here);
 * broadcasting (this side makes an announcement).
 */
class Engine : public QObject {
    Q_OBJECT
public:
    static constexpr int MAX_ANNOUNCEMENT_TARGETS = 32;
    /** An mDNS address silent for this long leaves that source (KioskList::direct). */
    static constexpr qint64 STALE_MS = 120000;
    /** How long a kiosk that answered 429 is given before its check comes again. */
    static constexpr int BUSY_RETRY_MS = 1200;

    explicit Engine(Config &config, QObject *parent = nullptr);
    ~Engine() override;

    bool start(QString *error, bool mdns = true);
    void stop();
    QString discoveryProblem() const { return mdnsProblem; }

    // ---- calls away from home
    /** The relay through Home Assistant while it is switched on, else null. */
    const Relay *relayClient() const { return relay.get(); }
    /** Starts the relay with the current settings, in place of one that runs already. */
    void restartRelay();

    // ---- kiosks
    QList<Peer> peerList() const;
    bool add(const QString &address, QString *error);
    /** Removes a kiosk added by hand, by its Peer::key. */
    void remove(const QString &key);
    void refresh();
    QString display(const Peer &p) const;

    // ---- baby monitor
    /** Listening to a kiosk's room, or to a phone or computer that sends. */
    BabyMonitor &babyMonitor() { return *monitor; }
    /** Listens to the room of the kiosk with this key. */
    void listen(const QString &key);
    /** This computer sending its room as a baby monitor. */
    MonitorSender &monitorSender() { return *sender; }
    /** Starts or stops sending; false with the sender's problem when it could not start. */
    bool sendRoom(bool on);

    // ---- calls
    void call(const QString &key, bool withCamera);
    /** To the kiosks with these ids, or to every reachable one when the list is empty. */
    void announce(const QStringList &ids = {});
    void answer(bool withCamera);
    void decline();
    void hangUp();
    void talk(bool on);
    void setHandsFree(bool on);
    bool camera(bool on);

    CallState state() const { return currentState; }
    bool active() const { return currentState != CallState::Idle; }
    /** How long after the end of a call what waited for it follows: the hangup goes first. */
    static constexpr int AFTER_CALL_MS = 2000;
    bool outgoing() const { return isOutgoing; }
    bool broadcast() const { return isBroadcast; }
    bool sending() const { return isSending; }
    bool handsFree() const { return isHandsFree; }
    bool peerVideo() const { return videoAgreed; }
    bool cameraOn() const { return cameraIsOn; }
    bool farCamera() const { return farIsOn; }
    bool microphoneAvailable() const { return audio.microphoneAvailable(); }
    float level() const { return audio.level(); }
    /** The other side's name, or the announcement's title. */
    QString peerName() const;
    /** The other side of the call. */
    const Peer &callPeer() const { return peer; }
    QString detail() const { return detailText; }
    /** When the call connected, 0 before. */
    qint64 since() const { return connectedAt; }
    /** Whether the voice link of the call is gone and the app is bringing it back. */
    bool reconnecting() const { return isReconnecting; }

    /** How long a call waits for its voice link to come back, as the kiosk holds it. */
    static constexpr int RESUME_MS = 30000;
    /** How long after a failed resume the next one is tried. */
    static constexpr int RESUME_RETRY_MS = 2000;
    /** A voice link without a pong for this long is taken for dead, in a call that resumes. */
    static constexpr qint64 LINK_DEAD_MS = 12000;

signals:
    void changed();
    void incomingCall(const QString &name, bool video);
    void missedCall(const QString &name);
    /** A call or announcement ended and went into the history. */
    void historyChanged();
    void farPicture(const QImage &image);
    void selfPicture(const QImage &image);

private:
    /** Sends the call's invitation; other says it already goes the kiosk's other path. */
    void invite(const Peer &target, const QJsonObject &body, bool camera, bool other);
    /** The invitation that waits for the relay's tunnel, sent when it is up. */
    std::function<void()> waitingCall;
    void sendWaitingCall();
    using Reply = std::function<void(const QJsonObject &reply, const QString &error)>;

    /** The servers for calls and the identity; false with the reason when they don't start. */
    bool startServers(QString *error);
    QJsonObject identity() const;
    /** Where calls reach this app: the port after the plain one when encrypted. */
    int endpointPort() const;
    void found(const QString &host, int port, bool tls, const QString &id, const QString &name);
    void monitorFound(const QString &service, const QString &name, const QString &host, int port);
    void monitorLost(const QString &service);
    /** The baby monitors' ports from mDNS and the relay's list; changed ones are asked at once. */
    void monitorPorts();
    /** Asks the kiosk's baby monitor plugin whether one can listen. */
    void probeMonitor(const QString &key);
    /** Where the room listened to is now: its entry reached directly if there is one. */
    std::optional<Peer> monitorPeer() const;
    /** Checks the kiosk on its path, then on the other; second is the try on the other. */
    void probe(const QString &key, bool second = false);
    void fetchIdentity(const QString &key, bool again = false, bool second = false);
    /** The check on the path in use failed: the other path, or unreachable. */
    void failed(const QString &key, const QString &problem, bool second);
    /** Whether a path can be tried now. */
    bool usable(const Endpoint &at) const;
    /** Computes the list from its sources; new kiosks are checked. */
    void reconcile();
    void settle(const QString &key, Peer::Status status, const QString &problem = {});
    QWebSocket *socketTo(const Peer &p);
    /** The relay's proxy for a kiosk reached through it, else no proxy. */
    QNetworkProxy proxyFor(const Peer &p) const;
    /** Whether a kiosk can be reached now: one behind the relay only while it is up. */
    bool reachable(const Peer &p) const;
    QNetworkAccessManager &netFor(const Peer &p);
    /** The gateway announced itself with its app slug; a new one is kept and used. */
    void gatewayFound(const QString &slug);
    void relayChanged();
    /** Asks a kiosk reached through the relay directly, as after a change of network. */
    void checkDirect(const QString &key);
    /** At home, with a kiosk answering directly, the tunnel pauses; away, it comes back. */
    void updateRelayMode();
    /**
     * This computer's network changed: the tunnel comes back at once, and pauses again only once
     * a kiosk answered directly on the new network.
     */
    void networkChanged();
    /** When the network last changed; kiosks that answered before don't keep the relay paused. */
    qint64 networkAt = 0;
    /** Where to reach a kiosk whose call came through the tunnel, from 127.0.0.1. */
    QString relayAddress(const QJsonObject &from) const;
    /** This app as the kiosk should reach it: through the relay, the gateway's port. */
    QJsonObject self(const Peer &target) const;
    void savePeers();
    void post(const Peer &p, const QString &path, const QJsonObject &body, const QString &id,
              Reply done = nullptr);
    QString reason(const QString &status) const;

    QJsonObject incoming(const QJsonObject &body, const QString &token, const QString &host);
    QJsonObject signal(const QString &id, const QJsonObject &body, const QString &token,
                       const QString &host);
    bool allowAudio(const QString &id, const QString &token);
    void connectAudio(const Peer &p, const QString &id);
    void attach(const QString &id, QWebSocket *socket);
    /** Wires the voice link's messages and its end to the call. */
    void watchLink(const QString &id, QWebSocket *socket);
    void message(const QString &text);

    // ---- resume: the call follows this app to another network
    /** Whether the kiosk with this id said it takes resume, as its last check showed. */
    bool takesResume(const QString &id) const;
    /** The voice link dropped without an end, or the network changed: the call is brought back. */
    void linkLost(const QString &id);
    /** The network changed: a call reached directly moves to the path there is now. */
    void moveCall();
    void startResume(const QString &id);
    void retryResumeLater(const QString &id);
    void resumeThroughRelay();
    bool resumeLive() const;
    /** Sends resume over the path to the kiosk there is now; tries again until one works. */
    void resume(const QString &id);
    /** Where the kiosk is reached now: directly on a local network, else through the relay. */
    std::optional<Peer> pathTo(const Peer &call) const;
    /** The kiosk took the new path: signals go there, and a call opens its sockets anew. */
    void resumed(const QString &id, const Peer &p);

    void connectAnnouncement(const Peer &target, const QString &id);
    void announcementFailed(const QString &id, const QString &peerId, const QString &status);
    void updateAnnouncementDetail();

    bool videoLive() const;
    bool allowVideo(const QString &id, const QString &token);
    void attachVideo(const QString &id, QWebSocket *socket);
    void connectVideo(const Peer &p, const QString &id);
    void setVideoLink(QWebSocket *socket);
    /** What the video socket sent, dropped and received, for the log. */
    void logVideo();
    void picture(const QImage &image);
    void farFrame(const QByteArray &frame);
    void resetVideo();

    void arm(int ms, const QString &reason);
    void endIf(const QString &id, const QString &reason, bool notify);
    void finish(const QString &reason, bool notify);
    void sendAudio(const QByteArray &frame);

    Config &config;
    Wire wire;
    QNetworkAccessManager net;
    /** For kiosks behind the relay: through its SOCKS proxy. */
    QNetworkAccessManager relayNet;
    std::unique_ptr<Relay> relay;
    Audio audio;
    Camera cameraSource;
    VideoEncoder encoder;
    /** The bitrate the encoder sends at, fitted to what the link carries. */
    VideoRate rate;
    VideoDecoder decoder;
    std::unique_ptr<HttpServer> server, secureServer;
    std::unique_ptr<Discovery> discovery;
    std::unique_ptr<BabyMonitor> monitor;
    std::unique_ptr<MonitorSender> sender;
    /** The baby monitors announced on the network, which kiosks reached directly have by name. */
    MonitorRooms monitorRooms;
    /** The baby monitor's port by kiosk id, from the gateway's list through the relay. */
    QHash<QString, int> relayMonitors;
    QString mdnsProblem;
    bool running = false;

    /** The sources of the list, and the list computed from them, by Peer::key. */
    KioskList kiosks{[this] { return config.id(); }};
    QHash<QString, Peer> peers;
    quint64 probes = 0;          // numbers each check, see Peer::probe
    int refreshes = 0;           // regular checks so far
    QHash<QString, QString> loggedStates;  // each kiosk's state as last logged, by key
    QTimer refreshTimer, pingTimer, timeout;
    QTimer resumeRetry; // the next try of resume, stopped when one goes out sooner
    QString timeoutCall, timeoutReason;

    CallState currentState = CallState::Idle;
    QString callId, detailText, announcementTitle;
    Peer peer;
    bool isOutgoing = false, isBroadcast = false, isSending = false, isHandsFree = false;
    /** Whether the kiosk takes the call back after a change of network, and whether it is under way. */
    bool isResumable = false, isReconnecting = false;
    /** The call whose resume is under way, so only one runs at a time. */
    QString resuming;
    /** When the voice link last answered a ping. */
    qint64 lastPong = 0;
    qint64 startedAt = 0, connectedAt = 0;
    QPointer<QWebSocket> link;
    /**
     * Audio sockets whose voice goes as G.722, as the gateway offered or took it through the
     * relay, with their codec's state.
     */
    struct Coded {
        G722::Encoder encoder;
        G722::Decoder decoder;
    };
    QHash<QWebSocket *, std::shared_ptr<Coded>> coded;
    /** Notes whether the socket's handshake agreed on G.722. */
    void agreeAudio(QWebSocket *socket);
    /** Opens an audio socket, offering G.722. */
    void openAudio(QWebSocket *ws, const QUrl &url);
    /** A frame of PCM as the socket carries it. */
    void sendAudioTo(QWebSocket *ws, const QByteArray &pcm);
    /** Audio frames of the call sent and received, for the log at its end. */
    int audioSent = 0, audioReceived = 0;

    QHash<QString, Peer> announcementPeers;               // by peer id
    QHash<QString, QPointer<QWebSocket>> announcementLinks;
    QMap<QString, QString> announcementNames, announcementStates;

    bool videoAgreed = false, cameraIsOn = false, farIsOn = false;
    VideoLink *videoLink = nullptr;
    QElapsedTimer clock;
    qint64 lastKeyRequest = -10000;
};
