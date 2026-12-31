#pragma once

#include <QObject>
#include <QTimer>

#include <functional>
#include <memory>

#include "Audio.h"
#include "MonitorServer.h"

class Config;
class Wire;

/**
 * This computer left in a room as the baby monitor: its microphone is served as a kiosk's plugin
 * serves its own, on MonitorServer::PORT, so the apps and kiosks listen to it; Discovery
 * announces it as "_intercom-bm._tcp" with this computer's name, and the relay tells the gateway,
 * which announces it at home while this computer is away. A listener's voice plays on the
 * speakers. The microphone is open only while anyone listens.
 */
class MonitorSender : public QObject {
    Q_OBJECT
public:
    /** How long the microphone rests before it is tried again after it failed. */
    static constexpr int REOPEN_MS = 2000;

    MonitorSender(Config &config, Wire &wire, quint16 port = MonitorServer::PORT,
                  QObject *parent = nullptr);
    ~MonitorSender() override;

    /** Starts sending; false with a problem when the port could not open. */
    bool start();
    void stop();
    bool running() const { return server != nullptr; }
    quint16 port() const { return server ? server->port() : listenPort; }
    bool secure() const { return server && server->secure(); }
    int listeners() const { return server ? server->listenerCount() : 0; }
    bool sound() const { return server && server->sound(); }
    QString problem() const { return error; }

signals:
    /** Started or stopped, listeners came or went, or the room's sound changed. */
    void changed();

private:
    void listenersChanged(int count);

    Config &config;
    Wire &wire;
    quint16 listenPort;
    std::unique_ptr<MonitorServer> server;
    Audio microphone, speaker;
    /** Tries the microphone again after it failed, while anyone listens. */
    QTimer reopen;
    QString error;
};
