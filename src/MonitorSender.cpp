#include "MonitorSender.h"

#include "Config.h"
#include "Log.h"
#include "Tls.h"
#include "Wire.h"

MonitorSender::MonitorSender(Config &config, Wire &wire, quint16 port, QObject *parent)
    : QObject(parent), config(config), wire(wire), listenPort(port) {
    connect(&microphone, &Audio::frame, this, [this](const QByteArray &f) {
        if (server) server->feed(f);
    });
    // The microphone went, e.g. unplugged: the listeners are told, and it is tried again.
    connect(&microphone, &Audio::microphoneFailed, this, [this] {
        qCWarning(lcMonitor) << "the microphone stopped";
        microphone.stop();
        if (server) {
            server->paused("stopped");
            reopen.start();
        }
    });
    reopen.setSingleShot(true);
    reopen.setInterval(REOPEN_MS);
    connect(&reopen, &QTimer::timeout, this, [this] {
        if (server) listenersChanged(server->listenerCount());
    });
}

MonitorSender::~MonitorSender() { stop(); }

bool MonitorSender::start() {
    if (server) return true;
    error.clear();
    QSslConfiguration ssl;
    if (config.tls() && !Tls::server(config, &ssl, &error)) return false;
    MonitorServer::Room room;
    room.fingerprint = [this] { return Wire::fingerprint(this->config.key()); };
    room.verify = [this](const QString &token) {
        return this->wire.verify(token, "babymonitor").value("from").toString();
    };
    auto s = std::make_unique<MonitorServer>(room, config.tls() ? &ssl : nullptr);
    if (!s->listen(listenPort)) {
        error = tr("Port %1 is in use: %2").arg(listenPort).arg(s->errorString());
        return false;
    }
    server = std::move(s);
    connect(server.get(), &MonitorServer::listenersChanged, this, &MonitorSender::listenersChanged);
    connect(server.get(), &MonitorServer::soundChanged, this, &MonitorSender::changed);
    connect(server.get(), &MonitorServer::talking, this, [this](bool on) {
        if (on) {
            if (!speaker.start(false)) qCWarning(lcMonitor).noquote() << "sound:" << speaker.problem();
        } else {
            speaker.stop();
        }
    });
    connect(server.get(), &MonitorServer::talk, this, [this](const QByteArray &pcm) { speaker.play(pcm); });
    qCInfo(lcMonitor).noquote() << "sending the room as a baby monitor on port" << server->port()
                                << (server->secure() ? "with TLS" : "");
    emit changed();
    return true;
}

void MonitorSender::stop() {
    if (!server) return;
    server->stop();
    server.reset();
    reopen.stop();
    microphone.stop();
    speaker.stop();
    qCInfo(lcMonitor) << "stopped sending the room";
    emit changed();
}

void MonitorSender::listenersChanged(int count) {
    // The microphone only from the first listener to the last.
    if (count > 0 && !microphone.microphoneAvailable()) {
        if (microphone.start(true, false)) {
            microphone.setSending(true);
            server->paused({});
            qCInfo(lcMonitor) << "microphone open";
        } else {
            qCWarning(lcMonitor).noquote() << "microphone:" << microphone.problem();
            server->paused("stopped");
            reopen.start();
        }
    } else if (count == 0) {
        microphone.stop();
        qCInfo(lcMonitor) << "nobody listens, microphone closed";
    }
    emit changed();
}
