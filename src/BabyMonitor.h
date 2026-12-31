#pragma once

#include <QElapsedTimer>
#include <QNetworkAccessManager>
#include <QNetworkProxy>
#include <QObject>
#include <QPointer>
#include <QTimer>
#include <QWebSocket>

#include <functional>
#include <memory>
#include <optional>

#include "Audio.h"
#include "G722.h"
#include "Peer.h"
#include "VoxGate.h"

class Config;
class Wire;

/**
 * Listening to a room as a baby monitor (docs/BabyMonitor.md in the Android app): the WebSocket
 * to the baby monitor plugin of a kiosk, or to a phone or computer that sends, with a token as for
 * a call naming "babymonitor". PCM at home, G.722 through the relay's tunnel. The plugin's gate
 * decides when the room comes; the room plays here, the level meter shows its level while the
 * window is open, and holding the talk button sends this computer's microphone into the room.
 *
 * The link comes back on its own every few seconds. The alarm sounds when the plugin closes the
 * link or says its microphone stopped, or when a link that was up stays lost for 20 seconds; it
 * sounds until the user stops it.
 */
class BabyMonitor : public QObject {
    Q_OBJECT
public:
    static constexpr quint16 PORT = 2360;
    /** How long a kiosk's plugin may take to answer the probe. */
    static constexpr int PROBE_MS = 3000;
    static constexpr int LOST_ALARM_MS = 20000;
    /** How long this computer's own network change may leave the room without a new way. */
    static constexpr int MOVING_MS = 60000;
    static constexpr int RETRY_MS = 5000;
    /** How long the room must have been quiet for a sound to alert. */
    static constexpr qint64 QUIET_BEFORE_ALERT_MS = 30000;
    static constexpr int PING_MS = 15000;
    /** A link without a pong or a message for this long is taken for dead. */
    static constexpr qint64 SILENT_MS = 45000;

    /** What a kiosk's plugin answered: listening works, or why not. */
    enum class Probe { None, Available, OtherKey, OtherTls };

    struct Hooks {
        /** The relay's proxy for a kiosk reached through it, else no proxy. */
        std::function<QNetworkProxy(const Peer &)> proxy;
        /** Whether this computer is on a local network: a kiosk at home is not tried without. */
        std::function<bool()> local;
        /** Whether an intercom call runs: it pauses the room's sound. */
        std::function<bool()> busy;
        /** The room's name as the list shows it. */
        std::function<QString(const Peer &)> display;
    };

    BabyMonitor(Config &config, Wire &wire, Hooks hooks, QObject *parent = nullptr,
                quint16 port = PORT, int retryMs = RETRY_MS, int lostAlarmMs = LOST_ALARM_MS);
    ~BabyMonitor() override;

    /**
     * Asks the kiosk's plugin, with both TLS settings at once; done gets the answer, or is not
     * called when the plugin was asked too often and the last answer stays.
     */
    void probe(const Peer &p, std::function<void(Probe)> done);

    void start(const Peer &p);
    /** Stops listening, as the user asked; nothing sounds. */
    void stop();
    bool running() const { return current.has_value(); }
    /** The room listened to; only while running. */
    Peer peer() const { return current.value_or(Peer()); }
    QString name() const;

    bool linked() const { return isLinked; }
    bool everLinked() const { return wasEverLinked; }
    bool gateOpen() const { return isGateOpen; }
    /** Since when the gate is open or closed. */
    qint64 gateSince() const { return gateChanged; }
    qint64 started() const { return startedAt; }
    bool always() const { return isAlways; }
    bool talking() const { return isTalking; }
    /** Why the kiosk's microphone does not deliver, as the plugin says; empty while it does. */
    QString paused() const { return pausedReason; }
    /** Why the alarm sounds; empty while it does not. */
    QString alarm() const { return alarmReason; }
    /** How many times the gate opened after a long quiet. */
    int alerts() const { return alertCount; }

    /** The user heard the alarm. */
    void silence();
    /** Levels only while the baby monitor's window shows. */
    void levels(bool on);
    void playAlways(bool on);
    /** Sets the threshold from a point on the meter, 0 to 1, and keeps it for this kiosk. */
    void setThresholdShare(double at);
    double levelShare() const { return share(levelDb); }
    double thresholdShare() const { return share(floorDb + aboveFloorDb); }
    /** The room's level as it arrives, 0 to 1; 0 while nothing arrives. */
    double heardShare() const;
    /** Talking back while the button is held; the plugin does not send the room meanwhile. */
    void talk(bool on);

    /**
     * The room listened to is reached another way now, or by another entry of the list: the link
     * goes there at once rather than wait for the old one to break; nothing sounds.
     */
    void follow(const std::optional<Peer> &now);
    /** This computer's network changed: a link up goes at once, without a sound. */
    void networkChanged();

signals:
    void changed();
    /** The room made a sound after a long quiet. */
    void alert();
    /** The alarm started, with its reason. */
    void alarmRaised(const QString &reason);
    /** Listening stopped and went into the history. */
    void historyChanged();

private:
    QString base(const Peer &p, bool secure) const;
    QString target(const Peer &p) const;
    void connectNow();
    void opened(int gen);
    void message(int gen, const QString &text);
    void room(int gen, const QByteArray &bytes);
    void lost(int gen, bool closedByPlugin);
    void gate(bool open);
    void raise(const QString &reason);
    void lostAlarm(int ms);
    void sendGate();
    void reconnectNow();
    static double share(double db);

    Config &config;
    Wire &wire;
    Hooks hooks;
    quint16 port;
    int retryMs, lostAlarmMs;
    /** Directly, and through the relay's proxy. */
    QNetworkAccessManager net, relayNet;

    std::optional<Peer> current;
    QPointer<QWebSocket> socket;
    int generation = 0;
    bool isLinked = false, wasEverLinked = false, isGateOpen = false, isAlways = false;
    bool isTalking = false, wantLevels = false, moving = false;
    qint64 startedAt = 0, gateChanged = 0;
    double levelDb = VoxGate::SILENCE_DB, floorDb = VoxGate::MIN_FLOOR_DB;
    double aboveFloorDb = VoxGate::DEFAULT_ABOVE_FLOOR_DB;
    double heardDb = VoxGate::SILENCE_DB;
    QElapsedTimer heardAt, heardShown, lastHeard;
    QString pausedReason, alarmReason;
    int alertCount = 0;
    /** Where the link goes while it is up, and where the last try went. */
    QString linkedTo, triedTo;
    std::unique_ptr<G722::Encoder> encoder;
    std::unique_ptr<G722::Decoder> decoder;
    QTimer retry, lostTimer, pings;
    Audio player, microphone;
};
