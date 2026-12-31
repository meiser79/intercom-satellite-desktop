#include "Engine.h"

#include <QDateTime>
#include <QJsonDocument>
#include <QNetworkInformation>
#include <QNetworkReply>
#include <QUrl>
#include <QUuid>
#include <QWebSocketHandshakeOptions>

#include <algorithm>

#include "Discovery.h"
#include "HttpServer.h"
#include "Log.h"
#include "Tls.h"
#include "VideoLink.h"

namespace {
QString text(const QJsonObject &o) {
    return QString::fromUtf8(QJsonDocument(o).toJson(QJsonDocument::Compact));
}

qint64 now() { return QDateTime::currentMSecsSinceEpoch(); }

QJsonObject parse(const QByteArray &data) { return QJsonDocument::fromJson(data).object(); }

// A reply that ran out of time is closed; reading it would only warn.
QByteArray replyBody(QNetworkReply *reply) { return reply->isOpen() ? reply->readAll() : QByteArray(); }

/** A kiosk's state as the log says it. */
QString statusName(Peer::Status s) {
    switch (s) {
    case Peer::Status::Checking: return "checking";
    case Peer::Status::Ready: return "ready";
    case Peer::Status::Unreachable: return "unreachable";
    case Peer::Status::Off: return "intercom off";
    case Peer::Status::Dnd: return "do not disturb";
    case Peer::Status::KeyMismatch: return "different intercom key";
    case Peer::Status::TlsMismatch: return "different TLS setting";
    }
    return "unknown";
}

/** A kiosk in the log: its name, where it is and whether through the relay. */
QString who(const Peer &p) {
    QString where = p.host + (p.viaRelay ? ", via relay" : "");
    return p.name.isEmpty() ? where : p.name + " (" + where + ")";
}

/** A socket of the call at the peer: ws:// where its requests go to http://. */
QUrl socketUrl(const Peer &p, const QString &path, const QString &token) {
    QUrl url(p.base(false) + path);
    url.setScheme(url.scheme() == "https" ? "wss" : "ws");
    url.setQuery("token=" + QUrl::toPercentEncoding(token));
    return url;
}
}  // namespace

Engine::Engine(Config &config, QObject *parent)
    : QObject(parent), config(config), wire(config.key()) {
    timeout.setSingleShot(true);
    connect(&timeout, &QTimer::timeout, this, [this] { endIf(timeoutCall, timeoutReason, true); });
    connect(&refreshTimer, &QTimer::timeout, this, &Engine::refresh);
    connect(&pingTimer, &QTimer::timeout, this, [this] {
        // The kiosk pings such a call every 5 seconds; this side notices a dead link as soon.
        if (link && isResumable && currentState == CallState::InCall &&
            now() - lastPong > LINK_DEAD_MS)
            return linkLost(callId);
        if (link) link->ping();
        for (const auto &l : std::as_const(announcementLinks))
            if (l) l->ping();
    });
    connect(&audio, &Audio::frame, this, &Engine::sendAudio);
    connect(&cameraSource, &Camera::picture, this, &Engine::picture);
    connect(&cameraSource, &Camera::failed, this, [this](const QString &problem) {
        qCWarning(lcApp).noquote() << "camera unavailable, sending a test pattern:" << problem;
        detailText = tr("Camera unavailable (%1); sending a test pattern").arg(problem);
        emit changed();
    });
    BabyMonitor::Hooks hooks;
    hooks.proxy = [this](const Peer &p) { return proxyFor(p); };
    hooks.local = [] { return !Discovery::localIp().isEmpty(); };
    hooks.busy = [this] { return active(); };
    hooks.display = [this](const Peer &p) { return display(p); };
    monitor = std::make_unique<BabyMonitor>(config, wire, hooks);
    connect(monitor.get(), &BabyMonitor::historyChanged, this, &Engine::historyChanged);
    sender = std::make_unique<MonitorSender>(config, wire);
    connect(sender.get(), &MonitorSender::changed, this, [this] {
        if (relay) relay->monitor(sender->running(), sender->secure());
        if (discovery) discovery->announceMonitor(sender->running() ? sender->port() : 0, sender->secure());
        emit changed();
    });
    // The room listened to may be reached another way now.
    connect(this, &Engine::changed, this, [this] {
        if (monitor->running())
            QTimer::singleShot(0, this, [this] { monitor->follow(monitorPeer()); });
    });
    clock.start();
}

Engine::~Engine() { stop(); }

bool Engine::start(QString *error, bool mdns) {
    if (!startServers(error)) {
        qCWarning(lcApp).noquote() << "not started:" << *error;
        return false;
    }
    running = true;
    qCInfo(lcApp).noquote() << QString("on as %1, port %2%3")
                                   .arg(config.name())
                                   .arg(config.port())
                                   .arg(config.tls() ? QString(", TLS port %1").arg(endpointPort())
                                                     : QString());
    for (const Peer &p : config.manualPeers()) kiosks.addManual(p.path());
    reconcile();
    restartRelay();
    if (mdns) {
        discovery = std::make_unique<Discovery>(config.id(), config.name(), APP_VERSION,
                                                config.port(), config.tls());
        connect(discovery.get(), &Discovery::found, this, &Engine::found);
        connect(discovery.get(), &Discovery::gatewayFound, this, &Engine::gatewayFound);
        connect(discovery.get(), &Discovery::monitorFound, this, &Engine::monitorFound);
        connect(discovery.get(), &Discovery::monitorLost, this, &Engine::monitorLost);
        connect(discovery.get(), &Discovery::linksChanged, this, &Engine::networkChanged);
        if (sender->running()) discovery->announceMonitor(sender->port(), sender->secure());
        if (!discovery->start()) {
            mdnsProblem = discovery->errorString();
            qCWarning(lcApp).noquote() << "mDNS unavailable:" << mdnsProblem;
            discovery.reset();
        }
    }
    refreshTimer.start(20000);
    pingTimer.start(5000);
    // A call reached directly follows the computer to another network.
    if (QNetworkInformation::loadDefaultBackend())
        if (QNetworkInformation *n = QNetworkInformation::instance())
            connect(n, &QNetworkInformation::transportMediumChanged, this, [this] {
                monitor->networkChanged();
                refresh();
                QTimer::singleShot(0, this, &Engine::moveCall);
            });
    refresh();
    emit changed();
    return true;
}

bool Engine::startServers(QString *error) {
    if (config.key().isEmpty()) {
        *error = tr("Enter the intercom key in Settings.");
        return false;
    }
    HttpServer::Handlers h;
    h.identity = [this] { return identity(); };
    h.incoming = [this](const QJsonObject &b, const QString &t, const QString &host) {
        QJsonObject reply = incoming(b, t, host);
        QString status = reply.value("status").toString();
        if (status == "key")
            qCWarning(lcCall).noquote() << "refused a call from" << host << "- different intercom key";
        else if (status != "ringing" && status != "listening")
            qCInfo(lcCall).noquote() << "refused a call from" << host << "-" << status;
        return reply;
    };
    h.signal = [this](const QString &id, const QJsonObject &b, const QString &t,
                      const QString &host) { return signal(id, b, t, host); };
    h.allowAudio = [this](const QString &id, const QString &t, const QString &) {
        return allowAudio(id, t);
    };
    h.allowVideo = [this](const QString &id, const QString &t, const QString &) {
        return allowVideo(id, t);
    };
    h.audio = [this](const QString &id, QWebSocket *s) { attach(id, s); };
    h.video = [this](const QString &id, QWebSocket *s) { attachVideo(id, s); };
    server = std::make_unique<HttpServer>(
        h, config.tls() ? HttpServer::Mode::IdentityOnly : HttpServer::Mode::Plain);
    if (!server->listen(quint16(config.port()))) {
        *error = tr("Port %1 is in use: %2").arg(config.port()).arg(server->errorString());
        server.reset();
        return false;
    }
    if (config.tls()) {
        QSslConfiguration ssl;
        if (!Tls::server(config, &ssl, error)) {
            server.reset();
            return false;
        }
        secureServer = std::make_unique<HttpServer>(h, HttpServer::Mode::Encrypted, ssl);
        if (!secureServer->listen(quint16(endpointPort()))) {
            *error =
                tr("Port %1 is in use: %2").arg(endpointPort()).arg(secureServer->errorString());
            secureServer.reset();
            server.reset();
            return false;
        }
    }
    return true;
}

void Engine::stop() {
    if (!running) return;
    finish(tr("Intercom turned off"), true);
    running = false;
    qCInfo(lcApp) << "off";
    monitor->stop();
    sender->stop();
    relay.reset();
    relayChanged();
    refreshTimer.stop();
    pingTimer.stop();
    discovery.reset();
    server.reset();
    secureServer.reset();
    emit changed();
}

// ---------------------------------------------------------------- identity

QJsonObject Engine::identity() const {
    return {{"id", config.id()},
            {"name", config.name()},
            {"version", APP_VERSION},
            {"enabled", running && !config.key().isEmpty()},
            {"key", Wire::fingerprint(config.key())},
            {"dnd", config.dnd()},
            {"video", config.video()},
            {"endpoint", QJsonObject{{"port", relay && relay->port() > 0 ? relay->port()
                                                                             : endpointPort()},
                                     {"tls", config.tls()}}}};
}

int Engine::endpointPort() const { return config.tls() ? config.port() + 1 : config.port(); }

QJsonObject Engine::self(const Peer &target) const {
    int relayPort = target.viaRelay && relay ? relay->port() : 0;
    return {{"id", config.id()},
            {"name", config.name()},
            {"address", Discovery::localIp()},
            {"port", relayPort > 0 ? relayPort : endpointPort()},
            {"version", APP_VERSION},
            {"tls", config.tls()},
            {"reconnects", target.resume}};
}

// ---------------------------------------------------------------- kiosks

QList<Peer> Engine::peerList() const {
    QList<Peer> list = peers.values();
    std::sort(list.begin(), list.end(), [this](const Peer &a, const Peer &b) {
        if (a.ready != b.ready) return a.ready;
        return display(a).localeAwareCompare(display(b)) < 0;
    });
    return list;
}

QString Engine::display(const Peer &p) const {
    QString alias = config.alias(p.id);
    if (!alias.isEmpty()) return alias;
    if (!p.name.isEmpty()) return p.name;
    QString known = config.knownName(p.id);
    return known.isEmpty() ? tr("Unknown kiosk") : known;
}

void Engine::found(const QString &host, int port, bool tls, const QString &id,
                   const QString &name) {
    if (id == config.id()) return;
    Endpoint at{host, port, tls};
    kiosks.found({id, name, at}, now());
    reconcile();
    QString key = KioskList::keyFor(id, at.key());
    auto it = peers.find(key);
    if (it == peers.end()) return;
    // Found on the network while reached through the relay: home again, if it answers there.
    if (it->viaRelay && it->direct == at) checkDirect(key);
    else probe(key);
}

// ---------------------------------------------------------------- baby monitor

void Engine::monitorFound(const QString &service, const QString &name, const QString &host,
                          int port) {
    monitorRooms.put(service, name, host, port);
    monitorPorts();
    emit changed();
}

void Engine::monitorLost(const QString &service) {
    if (!monitorRooms.lost(service)) return;
    monitorPorts();
    emit changed();
}

void Engine::monitorPorts() {
    for (Peer &p : peers) {
        int port = p.viaRelay ? relayMonitors.value(p.id) : monitorRooms.port(p.name, p.host);
        if (port == p.monitorPort) continue;
        p.monitorPort = port;
        // Whether it has a baby monitor there is asked at once, not with the next check.
        if (!p.viaRelay) probeMonitor(p.key);
    }
}

void Engine::probeMonitor(const QString &key) {
    auto it = peers.find(key);
    if (it == peers.end()) return;
    // The plugin is asked where the kiosk was reached: at home, where a kiosk without it refuses
    // at once, or through the relay when the gateway heard it.
    if (it->id.isEmpty() || it->status == Peer::Status::Unreachable ||
        (it->viaRelay && (it->monitorPort <= 0 || !reachable(*it)))) {
        if (it->monitor != 0) {
            it->monitor = 0;
            emit changed();
        }
        return;
    }
    it->monitorPort = it->viaRelay ? relayMonitors.value(it->id) : monitorRooms.port(it->name, it->host);
    Peer target = *it;
    monitor->probe(target, [this, key, via = target.viaRelay](BabyMonitor::Probe answer) {
        auto p = peers.find(key);
        if (p == peers.end() || p->viaRelay != via || p->monitor == int(answer)) return;
        p->monitor = int(answer);
        emit changed();
    });
}

std::optional<Peer> Engine::monitorPeer() const {
    QString id = monitor->peer().id;
    if (id.isEmpty()) return std::nullopt;
    std::optional<Peer> best;
    for (const Peer &p : peers)
        if (p.id == id && p.status != Peer::Status::Unreachable && (!best || best->viaRelay))
            best = p;
    return best;
}

void Engine::listen(const QString &key) {
    auto it = peers.find(key);
    if (it == peers.end() || it->monitor != int(BabyMonitor::Probe::Available)) return;
    monitor->start(*it);
}

bool Engine::sendRoom(bool on) {
    if (!on) {
        sender->stop();
        return true;
    }
    return sender->start();
}

bool Engine::add(const QString &address, QString *error) {
    QUrl url = QUrl::fromUserInput(address.contains("://") ? address : "http://" + address);
    if (!url.isValid() || url.host().isEmpty() || !url.userInfo().isEmpty() ||
        (url.path() != "" && url.path() != "/") || url.hasQuery()) {
        *error = tr("Enter an address like 192.168.1.50 or kitchen.local, optionally with :port.");
        return false;
    }
    int port = url.port(2324);
    if (port == 80 || port == 443) port = 2324;
    Endpoint at{url.host(), port, url.scheme() == "https"};
    kiosks.addManual(at);
    qCInfo(lcKiosks).noquote() << "added" << at.key();
    savePeers();
    reconcile();
    for (const Peer &p : std::as_const(peers))
        if (p.manual && p.direct == at) probe(p.key);
    emit changed();
    return true;
}

void Engine::remove(const QString &key) {
    auto it = peers.find(key);
    if (it == peers.end() || !it->manual) return;
    config.forget(*it);
    qCInfo(lcKiosks).noquote() << "removed" << who(*it);
    kiosks.removeManual(*it);
    savePeers();
    reconcile();
    emit changed();
}

void Engine::savePeers() {
    QList<Peer> manual;
    for (const Endpoint &at : kiosks.manualList()) manual << Peer(at.host, at.port, at.tls);
    config.setManualPeers(manual);
}

void Engine::reconcile() {
    KioskList::Change change = kiosks.reconcile(peers);
    for (const QString &key : std::as_const(change.removed)) {
        qCInfo(lcKiosks).noquote() << "left the list:" << key;
        loggedStates.remove(key);
    }
    for (const QString &key : std::as_const(change.added)) {
        qCInfo(lcKiosks).noquote() << "listed" << who(peers[key]);
        probe(key);
    }
    if (!change.added.isEmpty() || !change.removed.isEmpty()) emit changed();
}

bool Engine::usable(const Endpoint &at) const {
    if (at.isNull()) return false;
    // Directly only on a local network; through the relay only while its tunnel is up.
    return at.relay ? relay && relay->port() > 0 : !Discovery::localIp().isEmpty();
}

void Engine::refresh() {
    if (!running) return;
    // On a local network kiosks reached through the relay are tried directly now and then.
    bool direct = ++refreshes % 3 == 0 && !Discovery::localIp().isEmpty();
    for (const QString &key : peers.keys()) {
        const Peer &p = peers[key];
        if (direct && p.viaRelay && !p.direct.isNull()) checkDirect(key);
        probe(key);
    }
    // Also with no kiosk listed: started at home, the relay paused before the gateway named any.
    updateRelayMode();
}

void Engine::probe(const QString &key, bool second) {
    auto it = peers.find(key);
    if (it == peers.end() || !running) return;
    if (!second && now() - it->checked < 1500) return;
    it->checked = now();
    // The path in use first, then the other.
    if (!usable(it->path())) {
        Endpoint other = it->other();
        if (!usable(other))
            return settle(key, Peer::Status::Unreachable,
                          it->viaRelay ? tr("Relay not connected") : tr("No local network"));
        it->use(other);
        second = true;
    }
    fetchIdentity(key, false, second);
}

void Engine::failed(const QString &key, const QString &problem, bool second) {
    auto it = peers.find(key);
    if (it == peers.end()) return;
    Endpoint at = it->path();
    // An mDNS address silent for long leaves that source; the kiosk stays if another names it.
    if (!at.relay && kiosks.direct(at, false, now(), STALE_MS)) {
        reconcile();
        it = peers.find(key);
        if (it == peers.end()) return;
    }
    Endpoint other = it->other();
    if (!second && usable(other)) {
        it->use(other);
        return probe(key, true);
    }
    settle(key, Peer::Status::Unreachable, problem);
}

void Engine::fetchIdentity(const QString &key, bool again, bool second) {
    Peer &target = peers[key];
    quint64 seq = target.probe = ++probes;
    QNetworkRequest request(QUrl(target.base(true) + "/api/intercom/identity"));
    request.setTransferTimeout(8000);
    if (target.adminTls) request.setSslConfiguration(Tls::client());
    QNetworkReply *reply = netFor(target).get(request);
    connect(reply, &QNetworkReply::finished, this, [this, reply, key, again, seq, second] {
        reply->deleteLater();
        auto current = peers.find(key);
        if (current == peers.end() || current->probe != seq) return;
        if (reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 429) {
            // Kiosks answer one identity request a second from an address: another check was
            // just before this one. The kiosk keeps what it showed and is asked once more after
            // a moment; after a second 429 the next regular check tells.
            if (!again)
                QTimer::singleShot(BUSY_RETRY_MS, this, [this, key, second] {
                    if (running && peers.contains(key)) fetchIdentity(key, true, second);
                });
            return;
        }
        QJsonObject j = parse(replyBody(reply));
        QString id = j.value("id").toString();
        QString where = tr("Identity at port %1").arg(current->adminPort);
        if (reply->error() != QNetworkReply::NoError)
            return failed(key, where + ": " + reply->errorString(), second);
        if (id.isEmpty()) return failed(key, where + ": " + tr("not an intercom"), second);
        Endpoint at = current->path();
        QString listed = key;
        if (!at.relay) {
            kiosks.direct(at, true, now(), STALE_MS);
            // An address added by hand joins its kiosk's entry, or leaves when it is this app.
            if (current->manual && kiosks.answered(at, id)) {
                reconcile();
                listed = KioskList::keyFor(id, at.key());
                if (!peers.contains(listed)) return;
            }
        }
        Peer &p = peers[listed];
        p.id = id;
        p.seen = now();
        p.name = j.value("name").toString();
        p.version = j.value("version").toString();
        p.video = j.value("video").toBool();
        p.resume = j.value("resume").toBool();
        QJsonObject endpoint = j.value("endpoint").toObject();
        p.port = endpoint.isEmpty() ? p.adminPort : endpoint.value("port").toInt();
        p.tls = endpoint.isEmpty() ? p.adminTls : endpoint.value("tls").toBool();
        if (p.port < 1 || p.port > 65535)
            return settle(listed, Peer::Status::Unreachable, tr("Invalid port %1").arg(p.port));
        if (!j.value("enabled").toBool()) return settle(listed, Peer::Status::Off);
        if (Wire::fingerprint(config.key()) != j.value("key").toString())
            return settle(listed, Peer::Status::KeyMismatch);
        if (p.tls != config.tls()) return settle(listed, Peer::Status::TlsMismatch);
        if (j.value("dnd").toBool()) return settle(listed, Peer::Status::Dnd);
        settle(listed, Peer::Status::Ready);
    });
}

void Engine::settle(const QString &key, Peer::Status status, const QString &problem) {
    auto it = peers.find(key);
    if (it == peers.end()) return;
    it->status = status;
    it->problem = problem;
    it->ready = status == Peer::Status::Ready;
    // Each check settles; the log says only what changed.
    QString state = statusName(status) + (problem.isEmpty() ? QString() : ": " + problem) +
                    (it->viaRelay ? ", via relay" : "");
    if (loggedStates.value(key) != state) {
        loggedStates.insert(key, state);
        qCInfo(lcKiosks).noquote() << who(*it) << "-" << state;
    }
    if (it->ready) config.remember(*it);
    probeMonitor(key);
    updateRelayMode();
    emit changed();
}

QWebSocket *Engine::socketTo(const Peer &p) {
    auto *ws = new QWebSocket(QString(), QWebSocketProtocol::VersionLatest, this);
    if (p.viaRelay) ws->setProxy(proxyFor(p));
    if (p.tls) ws->setSslConfiguration(Tls::client());
    return ws;
}

QNetworkProxy Engine::proxyFor(const Peer &p) const {
    return p.viaRelay && relay ? relay->proxy() : QNetworkProxy(QNetworkProxy::NoProxy);
}

bool Engine::reachable(const Peer &p) const {
    return !p.viaRelay || proxyFor(p).type() != QNetworkProxy::NoProxy;
}

QNetworkAccessManager &Engine::netFor(const Peer &p) { return p.viaRelay ? relayNet : net; }

void Engine::post(const Peer &p, const QString &path, const QJsonObject &body, const QString &id,
                  Reply done) {
    if (p.tls != config.tls()) {
        if (done) done({}, "tls");
        return;
    }
    if (!reachable(p)) {
        if (done) done({}, "relay");
        return;
    }
    QNetworkRequest request(QUrl(p.base(false) + path));
    if (p.tls) request.setSslConfiguration(Tls::client());
    request.setHeader(QNetworkRequest::ContentTypeHeader, "application/json; charset=utf-8");
    request.setRawHeader("Authorization", ("Bearer " + wire.token(id, config.id())).toUtf8());
    request.setTransferTimeout(10000);
    QNetworkReply *reply =
        netFor(p).post(request, QJsonDocument(body).toJson(QJsonDocument::Compact));
    connect(reply, &QNetworkReply::finished, this, [reply, done] {
        reply->deleteLater();
        int code = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        QJsonObject j = parse(replyBody(reply));
        if (!done) return;
        if (code == 403) done({{"status", "key"}}, {});
        else if (code >= 200 && code < 300) done(j, {});
        // Refusals like busy or dnd come with 200; other statuses are failures.
        else done(j, reply->errorString().isEmpty() ? QString("HTTP %1").arg(code)
                                                    : reply->errorString());
    });
}

QString Engine::reason(const QString &status) const {
    if (status == "key") return tr("Different intercom key");
    if (status == "tls") return tr("TLS setting differs");
    if (status == "busy") return tr("Busy");
    if (status == "dnd") return tr("Do not disturb");
    if (status == "off") return tr("Intercom is off");
    if (status == "decline") return tr("Call declined");
    if (status == "missed") return tr("Not answered");
    if (status == "cancel") return tr("Caller hung up");
    if (status == "hangup") return tr("Call ended");
    return tr("Not available");
}

// ---------------------------------------------------------------- outgoing call

void Engine::call(const QString &key, bool withCamera) {
    auto it = peers.find(key);
    if (!running || active() || it == peers.end() || !it->ready) return;
    resetVideo();
    Peer target = *it;
    bool camera = withCamera && target.video && config.video();
    callId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    peer = target;
    isResumable = target.resume;
    isOutgoing = true;
    isBroadcast = false;
    connectedAt = 0;
    startedAt = now();
    isHandsFree = false;
    isSending = false;
    currentState = CallState::Calling;
    detailText.clear();
    QString id = callId;
    arm(65000, tr("No answer"));
    qCInfo(lcCall).noquote() << "calling" + QString(camera ? " with the camera " : " ") + who(target);
    emit changed();
    QJsonObject body{{"call", id}, {"kind", "call"}, {"from", self(target)}};
    if (config.video()) body.insert("video", QJsonObject{{"camera", camera}});
    invite(target, body, camera, false);
}

void Engine::invite(const Peer &target, const QJsonObject &body, bool camera, bool other) {
    QString id = callId;
    post(target, "/api/intercom/call", body, id,
         [this, id, target, body, camera, other](const QJsonObject &r, const QString &error) {
             if (id != callId) return;
             if (!error.isEmpty() && r.value("status").toString().isEmpty()) {
                 qCWarning(lcCall).noquote() << "call to" << who(target) << "failed:" << error;
                 // The path the list had is gone, as after leaving home: the call takes the
                 // other, and waits for the relay's tunnel should it not be up yet. The call's
                 // own timeout bounds the wait.
                 Endpoint path = target.other();
                 if (!other && !path.isNull() && (usable(path) || (path.relay && relay))) {
                     Peer next = target;
                     next.moveTo(path);
                     waitingCall = [this, next, body, camera] {
                         peer = next;
                         QJsonObject b = body;
                         b.insert("from", self(next));
                         invite(next, b, camera, true);
                     };
                     if (usable(path)) {
                         qCInfo(lcCall).noquote() << "trying" << who(next);
                         return sendWaitingCall();
                     }
                     // Paused at home, the relay comes back at once; during the call it does not
                     // pause again.
                     qCInfo(lcCall) << "waiting for the relay";
                     settle(target.key, Peer::Status::Unreachable, error);
                     relay->setPaused(false);
                     refresh();
                     return;
                 }
                 return endIf(id, tr("Kiosk not reachable"), false);
             }
             QString status = r.value("status").toString();
             if (status != "ringing" && status != "auto") {
                 qCInfo(lcCall).noquote() << who(target) << "refused the call:" << status;
                 return endIf(id, reason(status), false);
             }
             qCInfo(lcCall).noquote() << who(target) + (status == "auto" ? " answers" : " rings") +
                                             (r.value("video").toBool() ? " with video" : "");
             // The kiosk rings; when both take video the caller opens the video socket.
             videoAgreed = config.video() && r.value("video").toBool();
             if (!videoAgreed || !videoLive()) return;
             if (camera) this->camera(true);
             connectVideo(target, id);
         });
}

void Engine::sendWaitingCall() {
    if (!waitingCall || currentState != CallState::Calling) return;
    auto send = std::move(waitingCall);
    waitingCall = nullptr;
    send();
}

// ---------------------------------------------------------------- announcements

void Engine::announce(const QStringList &ids) {
    if (!running || active()) return;
    QMap<QString, Peer> available;
    for (const Peer &p : std::as_const(peers))
        if (!p.id.isEmpty() && (ids.isEmpty() || ids.contains(p.id)))
            if (!available.contains(p.id) || (!available[p.id].ready && p.ready))
                available.insert(p.id, p);
    announcementNames.clear();
    announcementStates.clear();
    QList<Peer> targets;
    for (const Peer &p : std::as_const(available)) {
        if (!p.ready || targets.size() >= MAX_ANNOUNCEMENT_TARGETS) {
            if (!ids.isEmpty()) {
                announcementNames.insert(p.id, display(p));
                announcementStates.insert(p.id, tr("Not reachable"));
            }
            continue;
        }
        targets << p;
        announcementNames.insert(p.id, display(p));
        announcementStates.insert(p.id, tr("Connecting …"));
    }
    if (targets.isEmpty()) {
        detailText = tr("No kiosk reachable for an announcement");
        emit changed();
        return;
    }
    callId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    peer = Peer();
    isOutgoing = true;
    isBroadcast = true;
    connectedAt = 0;
    startedAt = now();
    isHandsFree = false;
    isSending = false;
    currentState = CallState::Broadcasting;
    announcementTitle = targets.size() == 1 ? display(targets.first()) : tr("Announcement");
    updateAnnouncementDetail();
    QString id = callId;
    arm(12000, tr("No kiosk connected"));
    qCInfo(lcCall).noquote() << "announcement to" << targets.size() << "kiosk(s)";
    emit changed();
    for (const Peer &target : std::as_const(targets)) {
        post(target, "/api/intercom/call",
             {{"call", id}, {"kind", "broadcast"}, {"from", self(target)}}, id,
             [this, id, target](const QJsonObject &r, const QString &error) {
                 QString status = r.value("status").toString();
                 if (id != callId || currentState != CallState::Broadcasting) {
                     if (status == "listening")
                         post(target, "/api/intercom/call/" + id, {{"action", "hangup"}}, id);
                     return;
                 }
                 if (status == "listening") {
                     announcementPeers.insert(target.id, target);
                     connectAnnouncement(target, id);
                 } else {
                     qCInfo(lcCall).noquote() << "announcement: not to" << who(target) << "-"
                                              << (status.isEmpty() ? error : status);
                     announcementFailed(id, target.id,
                                        error.isEmpty() || !status.isEmpty()
                                            ? reason(status)
                                            : tr("Not reachable"));
                 }
             });
    }
}

void Engine::updateAnnouncementDetail() {
    QStringList lines;
    lines << tr("%1 of %2 connected").arg(announcementLinks.size()).arg(announcementNames.size());
    for (auto it = announcementNames.cbegin(); it != announcementNames.cend(); ++it)
        lines << it.value() + " · " + announcementStates.value(it.key());
    detailText = lines.join('\n');
}

void Engine::announcementFailed(const QString &id, const QString &peerId, const QString &status) {
    if (id != callId || currentState != CallState::Broadcasting) return;
    announcementPeers.remove(peerId);
    announcementStates.insert(peerId, status);
    updateAnnouncementDetail();
    emit changed();
    bool pending = false;
    for (const QString &s : std::as_const(announcementStates))
        pending |= s == tr("Connecting …");
    if (announcementLinks.isEmpty() && !pending) {
        QString recipients = detailText;
        finish(tr("No kiosk is listening any more"), false);
        detailText = recipients;
        emit changed();
    }
}

void Engine::connectAnnouncement(const Peer &target, const QString &id) {
    QWebSocket *ws = socketTo(target);
    QString peerId = target.id;
    connect(ws, &QWebSocket::connected, this, [this, ws, id, peerId] {
        if (id != callId || currentState != CallState::Broadcasting ||
            !announcementPeers.contains(peerId)) {
            ws->close();
            return;
        }
        announcementLinks.insert(peerId, ws);
        agreeAudio(ws);
        if (connectedAt == 0) {
            if (!audio.start(true)) {
                qCWarning(lcApp).noquote() << "sound:" << audio.problem();
                detailText = audio.problem();
            }
            timeout.stop();
            connectedAt = now();
        }
        announcementStates.insert(peerId, tr("Connected"));
        qCInfo(lcCall).noquote() << "announcement: connected to" << announcementNames.value(peerId);
        updateAnnouncementDetail();
        ws->sendTextMessage(text({{"type", "talk"}, {"on", isSending}}));
        emit changed();
    });
    connect(ws, &QWebSocket::textMessageReceived, this, [ws](const QString &t) {
        if (parse(t.toUtf8()).value("type").toString() == "end") ws->close();
    });
    connect(ws, &QWebSocket::disconnected, this, [this, ws, id, peerId] {
        ws->deleteLater();
        if (id != callId || currentState != CallState::Broadcasting) return;
        if (announcementLinks.value(peerId) == ws) announcementLinks.remove(peerId);
        else if (announcementLinks.contains(peerId)) return;
        announcementFailed(id, peerId, tr("Connection ended"));
    });
    openAudio(ws, socketUrl(target, "/api/intercom/audio/" + id, wire.token(id, config.id())));
}

// ---------------------------------------------------------------- incoming call

QJsonObject Engine::incoming(const QJsonObject &body, const QString &token, const QString &host) {
    QString id = body.value("call").toString();
    QJsonObject from = body.value("from").toObject();
    if (!Wire::validCallId(id) || from.isEmpty()) return {{"code", 400}, {"status", "invalid"}};
    QJsonObject claims = wire.verify(token, id);
    if (claims.isEmpty() || claims.value("from").toString() != from.value("id").toString())
        return {{"code", 403}, {"status", "key"}};
    if (!running) return {{"status", "off"}};
    if (from.value("tls").toBool() != config.tls()) return {{"code", 409}, {"status", "tls"}};
    if (config.dnd()) return {{"status", "dnd"}};
    if (active()) return {{"status", "busy"}};
    // The relay hands every stream from the tunnel to this app at 127.0.0.1.
    bool relayed = host == "127.0.0.1" && relay;
    Peer caller = Peer::from(from, relayed ? relayAddress(from) : host);
    caller.viaRelay = relayed;
    if (relayed && (caller.host.isEmpty() || caller.host == "127.0.0.1"))
        return {{"code", 400}, {"status", "invalid"}};
    if (caller.port < 1 || caller.port > 65535) return {{"code", 400}, {"status", "invalid"}};
    QString kind = body.value("kind").toString("call");
    if (kind != "call" && kind != "broadcast") return {{"code", 400}, {"status", "invalid"}};
    if (kind == "broadcast" && !config.acceptAnnouncements()) return {{"status", "dnd"}};
    resetVideo();
    QJsonObject offer = body.value("video").toObject();
    videoAgreed = kind == "call" && config.video() && body.value("video").isObject();
    if (videoAgreed && offer.value("camera").toBool()) farIsOn = true;
    if (caller.name.isEmpty()) caller.name = config.knownName(caller.id);
    qCInfo(lcCall).noquote() << (kind == "broadcast" ? "announcement from " : "call from ") +
                                    who(caller) + (videoAgreed ? " with video" : "");
    peer = caller;
    callId = id;
    isOutgoing = false;
    isBroadcast = kind == "broadcast";
    // A kiosk that takes resume reports it in its identity; the gateway, whose bridges call
    // from no listed peer, says it in the call.
    isResumable = !isBroadcast && (takesResume(caller.id) || from.value("resume").toBool());
    isHandsFree = false;
    isSending = false;
    connectedAt = 0;
    startedAt = now();
    detailText.clear();
    if (isBroadcast) {
        currentState = CallState::Listening;
        arm(12000, tr("The announcement did not connect"));
    } else {
        currentState = CallState::Ringing;
        arm(45000, tr("Missed call"));
        emit incomingCall(peerName(), farIsOn);
    }
    emit changed();
    return {{"status", isBroadcast ? "listening" : "ringing"},
            {"video", config.video()},
            {"reconnects", isResumable}};
}

void Engine::answer(bool withCamera) {
    if (currentState != CallState::Ringing) return;
    QString id = callId;
    currentState = CallState::Connecting;
    arm(12000, tr("The audio connection failed"));
    qCInfo(lcCall) << "answered";
    if (withCamera) camera(true);
    emit changed();
    post(peer, "/api/intercom/call/" + id, {{"action", "answer"}}, id,
         [this, id](const QJsonObject &r, const QString &) {
             if (r.value("ok").toBool()) return;
             qCWarning(lcCall) << "the kiosk did not take the answer";
             endIf(id, tr("The kiosk did not take the answer"), true);
         });
}

void Engine::decline() {
    if (currentState == CallState::Ringing) finish(tr("Call declined"), true);
}

void Engine::hangUp() {
    // Before the kiosk answered, the call was cancelled rather than ended, as the kiosk is told.
    finish(currentState == CallState::Calling ? tr("Call cancelled") : tr("Call ended"), true);
}

QJsonObject Engine::signal(const QString &id, const QJsonObject &body, const QString &token,
                           const QString &) {
    QJsonObject claims = wire.verify(token, id);
    QString action = body.value("action").toString();
    if (id == callId && currentState == CallState::Broadcasting && !claims.isEmpty()) {
        QString member = claims.value("from").toString();
        if (announcementPeers.contains(member) &&
            (action == "hangup" || action == "decline" || action == "cancel")) {
            QPointer<QWebSocket> l = announcementLinks.take(member);
            if (l) {
                l->disconnect(this);
                l->close();
                l->deleteLater();
            }
            announcementFailed(id, member, tr("Closed by the kiosk"));
            return {{"ok", true}};
        }
    }
    if (claims.isEmpty() || id != callId || peer.id.isEmpty() ||
        peer.id != claims.value("from").toString())
        return {{"code", 403}, {"ok", false}};
    if (action == "answer") {
        if (!isOutgoing || currentState != CallState::Calling)
            return {{"code", 409}, {"ok", false}};
        qCInfo(lcCall).noquote() << who(peer) << "answered";
        currentState = CallState::Connecting;
        arm(12000, tr("The audio connection failed"));
        emit changed();
        Peer p = peer;
        QTimer::singleShot(0, this, [this, p, id] { connectAudio(p, id); });
        return {{"ok", true}};
    }
    if (action == "decline" || action == "missed" || action == "cancel" || action == "hangup") {
        // After the reply: finishing closes sockets the request may still share.
        QTimer::singleShot(0, this, [this, id, action] { endIf(id, reason(action), false); });
        return {{"ok", true}};
    }
    return {{"code", 400}, {"ok", false}};
}

// ---------------------------------------------------------------- audio socket

bool Engine::allowAudio(const QString &id, const QString &token) {
    QJsonObject claims = wire.verify(token, id);
    return !claims.isEmpty() && id == callId && !isOutgoing && !peer.id.isEmpty() &&
           peer.id == claims.value("from").toString() &&
           (currentState == CallState::Connecting || currentState == CallState::Listening) && !link;
}

void Engine::connectAudio(const Peer &p, const QString &id) {
    if (id != callId) return;
    QWebSocket *ws = socketTo(p);
    connect(ws, &QWebSocket::connected, this, [this, ws, id] { attach(id, ws); });
    connect(ws, &QWebSocket::errorOccurred, this, [this, ws, id](QAbstractSocket::SocketError) {
        if (link == ws) return;
        qCWarning(lcCall).noquote() << "audio connection failed:" << ws->errorString();
        ws->deleteLater();
        if (isReconnecting && id == callId) return retryResumeLater(id);
        endIf(id, tr("Audio connection failed: %1").arg(ws->errorString()), false);
    });
    openAudio(ws, socketUrl(p, "/api/intercom/audio/" + id, wire.token(id, config.id())));
}

void Engine::attach(const QString &id, QWebSocket *socket) {
    if (!socket->parent()) socket->setParent(this);
    if (isReconnecting && id == callId && currentState == CallState::InCall && !link) {
        link = socket;
        watchLink(id, socket);
        isReconnecting = false;
        timeout.stop();
        detailText.clear();
        qCInfo(lcCall).noquote() << "voice back with" << who(peer);
        socket->sendTextMessage(text({{"type", "talk"}, {"on", isSending}}));
        emit changed();
        return;
    }
    if (id != callId ||
        !(currentState == CallState::Connecting || currentState == CallState::Listening) || link) {
        socket->close();
        socket->deleteLater();
        return;
    }
    link = socket;
    watchLink(id, socket);
    bool sound = audio.start(!isBroadcast);
    if (!sound) {
        qCWarning(lcApp).noquote() << "sound:" << audio.problem();
        detailText = audio.problem();
    }
    timeout.stop();
    connectedAt = now();
    currentState = isBroadcast ? CallState::Listening : CallState::InCall;
    qCInfo(lcCall).noquote() << (isBroadcast ? "announcement plays" : "connected with " + who(peer));
    if (!isBroadcast && !audio.microphoneAvailable()) {
        if (sound) qCWarning(lcApp).noquote() << "listening only, no microphone:" << audio.problem();
        detailText = tr("Listening only: %1").arg(audio.problem());
    }
    if (!isBroadcast && !config.pushToTalk() && audio.microphoneAvailable()) {
        // Push to talk is off in Settings: the microphone opens with the call.
        isHandsFree = true;
        talk(true);
    } else {
        socket->sendTextMessage(text({{"type", "talk"}, {"on", false}}));
    }
    emit changed();
}

void Engine::openAudio(QWebSocket *ws, const QUrl &url) {
    QWebSocketHandshakeOptions options;
    options.setSubprotocols({G722::PROTOCOL});
    ws->open(QNetworkRequest(url), options);
}

void Engine::agreeAudio(QWebSocket *socket) {
    if (socket->subprotocol() != G722::PROTOCOL || coded.contains(socket)) return;
    coded.insert(socket, std::make_shared<Coded>());
    connect(socket, &QObject::destroyed, this, [this, socket] { coded.remove(socket); });
    qCInfo(lcCall) << "audio as G.722 through the relay";
}

void Engine::sendAudioTo(QWebSocket *ws, const QByteArray &pcm) {
    auto c = coded.value(ws);
    QByteArray out = c ? c->encoder.encode(pcm) : pcm;
    if (!out.isEmpty()) ws->sendBinaryMessage(out);
}

void Engine::watchLink(const QString &id, QWebSocket *socket) {
    lastPong = now();
    agreeAudio(socket);
    connect(socket, &QWebSocket::binaryMessageReceived, this, [this, socket](const QByteArray &b) {
        if (socket != link) return;
        audioReceived++;
        auto c = coded.value(socket);
        audio.play(c ? c->decoder.decode(b) : b);
    });
    connect(socket, &QWebSocket::textMessageReceived, this, [this, socket](const QString &t) {
        if (socket == link) message(t);
    });
    connect(socket, &QWebSocket::pong, this, [this, socket] {
        if (socket == link) lastPong = now();
    });
    connect(socket, &QWebSocket::disconnected, this, [this, socket, id] {
        socket->deleteLater();
        if (socket != link) return;
        // Closed without an end: a kiosk that takes the call back holds it meanwhile.
        if (isResumable && id == callId && currentState == CallState::InCall) linkLost(id);
        else endIf(id, tr("Connection ended"), false);
    });
}

// ---------------------------------------------------------------- resume

bool Engine::takesResume(const QString &id) const {
    if (id.isEmpty()) return false;
    for (const Peer &p : std::as_const(peers))
        if (p.id == id && p.resume) return true;
    return false;
}

void Engine::linkLost(const QString &id) {
    if (id != callId || currentState != CallState::InCall) return;
    QPointer<QWebSocket> old = link;
    link = nullptr;
    if (old) {
        old->disconnect(this);
        old->abort();
        old->deleteLater();
    }
    delete videoLink;
    videoLink = nullptr;
    if (!isReconnecting) {
        isReconnecting = true;
        detailText = tr("Reconnecting …");
        qCInfo(lcCall).noquote() << "voice link with" << who(peer) << "lost, resuming the call";
        arm(RESUME_MS, tr("The connection was lost"));
        emit changed();
        // The kiosks reached directly are checked now, so the relay takes over when they are gone.
        refresh();
    }
    startResume(id);
}

void Engine::moveCall() {
    if (!isResumable || peer.viaRelay) return;
    if (currentState == CallState::InCall) linkLost(callId);
    else if (currentState == CallState::Calling || currentState == CallState::Ringing)
        startResume(callId);
}

void Engine::startResume(const QString &id) {
    if (id.isEmpty() || id != callId || id == resuming) return;
    resumeRetry.stop(); // this one goes first
    resuming = id;
    QTimer::singleShot(0, this, [this, id] { resume(id); });
}

void Engine::retryResumeLater(const QString &id) {
    if (resuming == id) resuming.clear();
    resumeRetry.disconnect();
    connect(&resumeRetry, &QTimer::timeout, this, [this, id] { startResume(id); });
    resumeRetry.setSingleShot(true);
    resumeRetry.start(RESUME_RETRY_MS);
}

// The tunnel came up or its kiosk list changed: a call waiting for a path sends resume now, not
// with its next try.
void Engine::resumeThroughRelay() {
    if (isResumable && isReconnecting && currentState == CallState::InCall && relay &&
        relay->port() > 0 && resuming.isEmpty())
        startResume(callId);
}

bool Engine::resumeLive() const {
    return currentState == CallState::Calling || currentState == CallState::Ringing ||
           (currentState == CallState::InCall && isReconnecting);
}

void Engine::resume(const QString &id) {
    if (id != callId || peer.id.isEmpty() || !resumeLive()) {
        if (resuming == id) resuming.clear();
        return;
    }
    std::optional<Peer> path = pathTo(peer);
    if (!path) return retryResumeLater(id);
    Peer target = *path;
    int port = target.viaRelay && relay ? relay->port() : endpointPort();
    QJsonObject body{{"action", "resume"},
                     {"from", QJsonObject{{"port", port}, {"tls", config.tls()}}}};
    post(target, "/api/intercom/call/" + id, body, id,
         [this, id, target](const QJsonObject &r, const QString &error) {
             if (id != callId) return;
             QString status = r.value("status").toString();
             if (status == "resumed") return resumed(id, target);
             if (status == "gone") return endIf(id, tr("Call ended"), false);
             if (status == "tls" || status == "key")
                 return endIf(id, tr("The connection was lost"), false);
             qCInfo(lcCall).noquote() << "resume through" << who(target) << "failed:" << error;
             retryResumeLater(id);
         });
}

std::optional<Peer> Engine::pathTo(const Peer &call) const {
    for (const Peer &p : peers)
        if (p.id == call.id) {
            // A listed kiosk on its path, as the check found it.
            if (p.ready && usable(p.path())) return p;
            return std::nullopt;
        }
    // A caller that is no listed kiosk, such as the gateway calling for a bridge: its address
    // from the call, directly on a local network, else through the relay, which reaches the
    // gateway's own ports.
    if (!Discovery::localIp().isEmpty() && !call.viaRelay) return call;
    if (!relay || relay->port() <= 0) return std::nullopt;
    Peer p = call;
    p.viaRelay = true;
    return p;
}

void Engine::resumed(const QString &id, const Peer &p) {
    if (id != callId || !resumeLive()) return;
    resuming.clear();
    QString name = peer.name;
    peer = p;
    if (peer.name.isEmpty()) peer.name = name;
    qCInfo(lcCall).noquote() << "call resumed with" << who(peer);
    emit changed();
    if (currentState != CallState::InCall) return;
    connectAudio(p, id);
    if (videoAgreed) connectVideo(p, id);
}

void Engine::message(const QString &t) {
    QJsonObject j = parse(t.toUtf8());
    QString type = j.value("type").toString();
    if (type == "end") {
        endIf(callId, tr("Call ended"), false);
    } else if (type == "talk") {
        detailText = j.value("on").toBool() ? tr("%1 is speaking").arg(peerName()) : tr("Connected");
        emit changed();
    }
}

void Engine::talk(bool on) {
    if (currentState != CallState::InCall && currentState != CallState::Broadcasting) return;
    isSending = on && audio.microphoneAvailable();
    audio.setSending(isSending);
    QString m = text({{"type", "talk"}, {"on", isSending}});
    if (currentState == CallState::Broadcasting) {
        for (const auto &l : std::as_const(announcementLinks))
            if (l) l->sendTextMessage(m);
    } else if (link) {
        link->sendTextMessage(m);
    }
    emit changed();
}

void Engine::setHandsFree(bool on) {
    isHandsFree = on;
    talk(on);
}

void Engine::sendAudio(const QByteArray &frame) {
    if (currentState == CallState::Broadcasting) {
        for (const auto &l : std::as_const(announcementLinks))
            if (l) sendAudioTo(l, frame);
    } else if (link && currentState == CallState::InCall) {
        audioSent++;
        sendAudioTo(link, frame);
    }
}

QString Engine::peerName() const {
    if (isBroadcast && isOutgoing) return announcementTitle;
    QString alias = config.alias(peer.id);
    if (!alias.isEmpty()) return alias;
    return peer.name.isEmpty() ? (peer.host.isEmpty() ? tr("Unknown kiosk") : peer.host)
                               : peer.name;
}

// ---------------------------------------------------------------- video

bool Engine::videoLive() const {
    return currentState == CallState::Calling || currentState == CallState::Ringing ||
           currentState == CallState::Connecting || currentState == CallState::InCall;
}

bool Engine::allowVideo(const QString &id, const QString &token) {
    QJsonObject claims = wire.verify(token, id);
    return !claims.isEmpty() && id == callId && !isOutgoing && videoAgreed && videoLive() &&
           peer.id == claims.value("from").toString();
}

void Engine::attachVideo(const QString &id, QWebSocket *socket) {
    if (!socket->parent()) socket->setParent(this);
    if (id != callId || !videoAgreed || !videoLive()) {
        socket->close();
        socket->deleteLater();
        return;
    }
    setVideoLink(socket);
}

void Engine::setVideoLink(QWebSocket *socket) {
    delete videoLink;
    videoLink = new VideoLink(
        socket, peer.viaRelay ? VideoLink::RELAYED_IN_FLIGHT : VideoLink::MAX_IN_FLIGHT, this);
    qCInfo(lcCall) << "video connected";
    QString id = callId;
    connect(videoLink, &VideoLink::frame, this, &Engine::farFrame);
    connect(videoLink, &VideoLink::message, this, [this, id](const QJsonObject &m) {
        if (id != callId) return;
        QString type = m.value("type").toString();
        if (type == "camera") {
            bool on = m.value("on").toBool();
            if (on == farIsOn) return;
            farIsOn = on;
            decoder.reset();
            if (!on) emit farPicture({});
            emit changed();
        } else if (type == "key") {
            encoder.forceKey();
            // Frames were lost on the way: the far side's decoder, or the gateway, which
            // acknowledges an intercom's frames itself on the home network and drops what the
            // tunnel does not carry. As for a drop here, the bitrate comes down.
            if (int r = rate.frame(true, clock.elapsed())) encoder.setBitrate(r);
        }
    });
    VideoLink *current = videoLink;
    connect(videoLink, &VideoLink::closed, this, [this, current, id] {
        if (videoLink != current) return;
        qCInfo(lcCall) << "video closed";
        logVideo();
        videoLink->deleteLater();
        videoLink = nullptr;
        // The voice carries on without video; the caller keeps trying while the call lasts.
        if (id == callId && videoLive() && isOutgoing && videoAgreed) {
            Peer p = peer;
            QTimer::singleShot(2000, this, [this, p, id] {
                if (id == callId && !videoLink) connectVideo(p, id);
            });
        }
    });
    videoLink->send({{"type", "camera"}, {"on", cameraIsOn}});
    if (cameraIsOn) encoder.forceKey();
}

void Engine::connectVideo(const Peer &p, const QString &id) {
    if (id != callId || !videoLive() || videoLink) return;
    QWebSocket *ws = socketTo(p);
    connect(ws, &QWebSocket::connected, this, [this, ws, id] {
        if (id != callId || !videoLive() || videoLink) {
            ws->close();
            ws->deleteLater();
            return;
        }
        setVideoLink(ws);
    });
    connect(ws, &QWebSocket::errorOccurred, this, [this, ws, p, id](QAbstractSocket::SocketError) {
        if (videoLink && videoLink->socket() == ws) return;
        ws->deleteLater();
        QTimer::singleShot(2000, this, [this, p, id] { connectVideo(p, id); });
    });
    ws->open(socketUrl(p, "/api/intercom/video/" + id, wire.token(id, config.id())));
}

bool Engine::camera(bool on) {
    if (on == cameraIsOn) return true;
    if (on) {
        if (isBroadcast || !videoAgreed || !videoLive() || !config.video()) return false;
        cameraIsOn = true;
        VideoQuality q = VideoQuality::of(config.videoQuality());
        encoder.setQuality(q);
        rate = VideoRate(q.bitrate);
        cameraSource.start(config.camera(), q.width, q.height, q.fps);
    } else {
        cameraIsOn = false;
        cameraSource.stop();
        emit selfPicture({});
    }
    if (videoLink) videoLink->send({{"type", "camera"}, {"on", cameraIsOn}});
    emit changed();
    return true;
}

void Engine::picture(const QImage &image) {
    if (!cameraIsOn) return;
    emit selfPicture(image);
    if (!videoLink) return;
    QByteArray frame = encoder.encode(image, quint32(clock.elapsed()));
    if (frame.isEmpty()) return;
    bool sent = videoLink->sendFrame(frame, VideoWire::isKey(frame));
    if (!sent) encoder.forceKey();  // the link waits for one
    if (int r = rate.frame(!sent, clock.elapsed())) encoder.setBitrate(r);
}

void Engine::farFrame(const QByteArray &frame) {
    if (!farIsOn) return;
    QImage image = decoder.decode(frame);
    if (!image.isNull()) {
        emit farPicture(image);
    } else if (!VideoWire::isKey(frame) && videoLink && clock.elapsed() - lastKeyRequest > 1000) {
        // Joined mid-stream or lost a frame: a key frame lets the decoder start again.
        lastKeyRequest = clock.elapsed();
        videoLink->send({{"type", "key"}});
    }
}

void Engine::logVideo() {
    if (!videoLink) return;
    qCInfo(lcCall).noquote() << QString("video: sent %1 frames, dropped %2, received %3, "
                                        "bitrate down to %4 kbit/s, last %5 kbit/s")
                                    .arg(videoLink->framesSent())
                                    .arg(videoLink->framesDropped())
                                    .arg(videoLink->framesReceived())
                                    .arg(rate.low() / 1000)
                                    .arg(rate.rate() / 1000);
}

void Engine::resetVideo() {
    logVideo();
    delete videoLink;
    videoLink = nullptr;
    if (cameraIsOn) cameraSource.stop();
    videoAgreed = cameraIsOn = farIsOn = false;
    decoder.reset();
    emit farPicture({});
    emit selfPicture({});
}

// ---------------------------------------------------------------- ending

void Engine::arm(int ms, const QString &reason) {
    timeoutCall = callId;
    timeoutReason = reason;
    timeout.start(ms);
}

void Engine::endIf(const QString &id, const QString &reason, bool notify) {
    if (!id.isEmpty() && id == callId) finish(reason, notify);
}

void Engine::finish(const QString &reason, bool notify) {
    waitingCall = nullptr;
    if (!active()) return;
    QString id = callId;
    CallState oldState = currentState;
    Peer old = peer;
    // The call history, as the Android app keeps it; an announcement sent is one entry for all,
    // named after its kiosk only when it went to one.
    bool sentAnnouncement = oldState == CallState::Broadcasting && isOutgoing;
    bool toAll = sentAnnouncement && announcementTitle == tr("Announcement");
    // A call that stopped ringing without being taken here is missed, also when the kiosk gave up
    // first, as in the Android app.
    bool missed =
        oldState == CallState::Ringing && !isOutgoing && (!notify || reason == tr("Missed call"));
    qCInfo(lcCall).noquote() << QString("%1 %2 %3 ended after %4 s: %5")
                                    .arg(isBroadcast ? "announcement" : "call",
                                         isOutgoing ? "to" : "from",
                                         sentAnnouncement ? announcementTitle : who(old))
                                    .arg(connectedAt ? (now() - connectedAt) / 1000 : 0)
                                    .arg(missed ? tr("Missed call") : reason);
    if (connectedAt && !isBroadcast)
        qCInfo(lcCall).noquote()
            << QString("audio: received %1 frames, dropped %2, playback gaps %3, sent %4")
                   .arg(audioReceived)
                   .arg(audio.dropped())
                   .arg(audio.gaps())
                   .arg(audioSent);
    audioSent = audioReceived = 0;
    config.addHistory({
        {"id", sentAnnouncement ? QString() : old.id},
        {"name", toAll ? QString() : sentAnnouncement ? announcementTitle
                 : old.name.isEmpty() ? config.knownName(old.id) : old.name},
        {"host", sentAnnouncement ? QString() : old.host},
        {"out", isOutgoing},
        {"announcement", isBroadcast},
        {"video", videoAgreed},
        {"at", startedAt},
        {"seconds", connectedAt ? qMax<qint64>(0, (now() - connectedAt) / 1000) : 0},
        {"result", missed ? tr("Missed call") : reason},
    });
    emit historyChanged();
    if (missed) emit missedCall(peerName());
    if (oldState == CallState::Broadcasting) {
        for (auto it = announcementPeers.cbegin(); it != announcementPeers.cend(); ++it)
            if (notify) post(it.value(), "/api/intercom/call/" + id, {{"action", "hangup"}}, id);
        for (const auto &l : std::as_const(announcementLinks)) {
            if (!l) continue;
            l->disconnect(this);
            if (notify) l->sendTextMessage(text({{"type", "end"}}));
            l->close();
            l->deleteLater();
        }
        announcementLinks.clear();
        announcementPeers.clear();
    }
    QPointer<QWebSocket> oldLink = link;
    currentState = CallState::Idle;
    callId.clear();
    link = nullptr;
    peer = Peer();
    isSending = isHandsFree = false;
    isResumable = isReconnecting = false;
    resuming.clear();
    connectedAt = 0;
    detailText = reason;
    timeout.stop();
    audio.stop();
    resetVideo();
    // After a call through the relay, how the tunnel fares now.
    if (relay && old.viaRelay) relay->measure();
    if (oldLink) {
        oldLink->disconnect(this);
        if (notify) oldLink->sendTextMessage(text({{"type", "end"}}));
        oldLink->close();
        oldLink->deleteLater();
    }
    if (notify && !old.id.isEmpty()) {
        QString action = oldState == CallState::Ringing
                             ? (reason == tr("Missed call") ? "missed" : "decline")
                         : oldState == CallState::Calling ? "cancel"
                                                 : "hangup";
        post(old, "/api/intercom/call/" + id, {{"action", action}}, id);
    }
    // What waited for the end of the call follows once the hangup went out.
    QTimer::singleShot(AFTER_CALL_MS, this, [this] {
        if (active() || !relay) return;
        relay->catchUp();
        updateRelayMode();
    });
    emit changed();
}

// ---------------------------------------------------------------- relay

void Engine::restartRelay() {
    relay.reset();
    if (running && config.relayOn() && Relay::validUrl(config.relayUrl()) &&
        !config.relayToken().isEmpty()) {
        Relay::Settings s;
        s.base = config.relayUrl();
        s.haToken = config.relayToken();
        s.slug = config.relaySlug();
        s.id = config.id();
        s.name = config.name();
        s.version = APP_VERSION;
        s.tls = config.tls();
        s.localPort = endpointPort();
        s.helloToken = [this] { return wire.token("relay", config.id()); };
        s.monitorPort = sender->port();
        relay = std::make_unique<Relay>(s);
        relay->monitor(sender->running(), sender->secure());
        relay->busy = [this] { return active(); };
        // Queued: the relay changes state while the list is being checked.
        connect(relay.get(), &Relay::changed, this, &Engine::relayChanged, Qt::QueuedConnection);
        connect(relay.get(), &Relay::networkChanged, this, [this] {
            for (const Peer &p : std::as_const(peers))
                if (p.viaRelay) checkDirect(p.key);
        });
        if (!relay->start()) relay.reset();
    }
    relayChanged();
}

void Engine::gatewayFound(const QString &slug) {
    if (!Relay::validSlug(slug) || slug == config.relaySlug()) return;
    config.setRelaySlug(slug);
    qCInfo(lcRelay).noquote() << "gateway app" << slug << "found on the network";
    if (relay) restartRelay();
    emit changed();
}

void Engine::relayChanged() {
    relayNet.setProxy(relay ? relay->proxy() : QNetworkProxy(QNetworkProxy::NoProxy));
    relayNet.clearConnectionCache();
    // The gateway's list stays while the tunnel is down or paused: its kiosks show as unreachable
    // rather than gone, until the relay is switched off.
    if (!relay) {
        kiosks.setRelay({});
    } else if (relay->state() == Relay::State::Connected) {
        QList<Sighting> list;
        relayMonitors.clear();
        for (const QJsonValue &v : relay->kiosks()) {
            QJsonObject k = v.toObject();
            if (!k.value("id").toString().isEmpty())
                relayMonitors.insert(k.value("id").toString(), k.value("babymonitor").toInt());
            if (k.value("address").toString().isEmpty()) continue;
            list << Sighting{k.value("id").toString(), k.value("name").toString(),
                             {k.value("address").toString(), k.value("port").toInt(2324),
                              k.value("tls").toBool()}};
        }
        kiosks.setRelay(list);
    }
    reconcile();
    monitorPorts();
    // A new tunnel: kiosks on the relay, or not reached at all, are checked on it, the latter on
    // the relay first, as their direct path just failed.
    if (relay && relay->port() > 0) {
        for (Peer &p : peers) {
            if (!p.ready && !p.viaRelay && !p.relayed.isNull()) p.moveTo(p.relayed);
            if (!p.viaRelay) continue;
            p.checked = 0;  // at once, also right after a check on the direct path
            probe(p.key);
        }
        // A call that waits for the tunnel goes out now.
        if (waitingCall && currentState == CallState::Calling) {
            qCInfo(lcCall) << "relay connected";
            sendWaitingCall();
        }
    }
    updateRelayMode();
    emit changed();
    resumeThroughRelay();
}



void Engine::checkDirect(const QString &key) {
    const Peer &p = peers[key];
    if (p.direct.isNull() || Discovery::localIp().isEmpty()) return;
    Endpoint at = p.direct;
    QNetworkRequest request(QUrl(Peer(at.host, at.port, at.tls).base(true) + "/api/intercom/identity"));
    request.setTransferTimeout(Relay::SETTLE_MS - 500);
    if (at.tls) request.setSslConfiguration(Tls::client());
    QNetworkReply *reply = net.get(request);
    connect(reply, &QNetworkReply::finished, this, [this, reply, key, at, id = p.id] {
        reply->deleteLater();
        auto it = peers.find(key);
        if (it == peers.end() || !it->viaRelay || it->direct != at ||
            reply->error() != QNetworkReply::NoError || id.isEmpty() ||
            parse(replyBody(reply)).value("id").toString() != id)
            return;
        // Home again: the kiosk stays in the list as it was, now reached directly, and the
        // relay pauses before it reconnects. The answer counts as its check: kiosks answer one
        // identity request a second from an address, and a check right after would be refused.
        qCInfo(lcKiosks).noquote() << who(*it) << "answers directly";
        kiosks.direct(at, true, now(), STALE_MS);
        int intercomPort = it->port;
        bool intercomTls = it->tls;
        it->use(at);
        it->port = intercomPort;
        it->tls = intercomTls;
        it->checked = now();
        it->seen = now();
        updateRelayMode();
        emit changed();
    });
}

void Engine::networkChanged() {
    qCInfo(lcApp).noquote() << "the network changed:" << Discovery::describeLinks();
    networkAt = now();
    monitor->networkChanged();
    // During a call the relay keeps the tunnel the call may run through, until it ends.
    if (relay) {
        if (active()) relay->networkChange("the network changed");
        else relay->networkReconnect("the network changed");
    }
    updateRelayMode();
    // Each kiosk is asked at once on the new network, not with the next round.
    for (Peer &p : peers) p.checked = 0;
    refresh();
}

void Engine::updateRelayMode() {
    if (!relay) return;
    // Only kiosks that answered directly since the last change of network: one that answered
    // before may be out of reach now, and the tunnel should not wait for its check to fail.
    bool home = Peer::atHome(std::as_const(peers), networkAt);
    // During a call the pause waits for its end: it would cut the tunnel the call may run through.
    if (home && active() && relay->state() != Relay::State::Paused) return;
    relay->setPaused(home);
}

QString Engine::relayAddress(const QJsonObject &from) const {
    QString id = from.value("id").toString();
    const QJsonArray kiosks = relay ? relay->kiosks() : QJsonArray();
    for (const QJsonValue &v : kiosks)
        if (!id.isEmpty() && v.toObject().value("id").toString() == id)
            return v.toObject().value("address").toString();
    return from.value("address").toString();
}
