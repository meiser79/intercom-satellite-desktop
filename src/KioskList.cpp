#include "KioskList.h"

void KioskList::addManual(const Endpoint &at) { manual.insert(at.key(), at); }

void KioskList::removeManual(const Peer &p) {
    for (auto it = manual.begin(); it != manual.end();) {
        if (keyFor(manualIds.value(it.key()), it.key()) == p.key) {
            manualIds.remove(it.key());
            it = manual.erase(it);
        } else {
            ++it;
        }
    }
}

void KioskList::found(const Sighting &s, qint64 now) {
    QString key = s.id.isEmpty() ? s.at.key() : s.id;
    network.insert(key, s);
    networkSeen.insert(key, now);
}

bool KioskList::direct(const Endpoint &at, bool answered, qint64 now, qint64 staleMs) {
    bool changed = false;
    for (auto it = network.begin(); it != network.end();) {
        if (it->at.key() != at.key()) {
            ++it;
        } else if (answered) {
            networkSeen.insert(it.key(), now);
            ++it;
        } else if (now - networkSeen.value(it.key()) > staleMs) {
            networkSeen.remove(it.key());
            it = network.erase(it);
            changed = true;
        } else {
            ++it;
        }
    }
    return changed;
}

bool KioskList::answered(const Endpoint &at, const QString &id) {
    QString key = at.key();
    if (!manual.contains(key) || manualIds.value(key) == id) return false;
    manualIds.insert(key, id);
    return true;
}

namespace {
/** What the sources say of one kiosk. */
struct Want {
    QString id, name;
    bool manual = false;
    /** Its address from mDNS, or added by hand. */
    Endpoint direct;
    /** Its address at home as the gateway names it, to try directly on a local network. */
    Endpoint home;
    /** The same address through the relay's tunnel. */
    Endpoint relayed;
};
}  // namespace

KioskList::Change KioskList::reconcile(QHash<QString, Peer> &peers) const {
    QString self = own();
    QMap<QString, Want> wants;
    auto want = [&](const QString &id, const Endpoint &at) -> Want * {
        if (!id.isEmpty() && id == self) return nullptr;
        Want &w = wants[keyFor(id, at.key())];
        w.id = id;
        return &w;
    };
    for (auto it = manual.cbegin(); it != manual.cend(); ++it)
        if (Want *w = want(manualIds.value(it.key()), *it)) {
            w->manual = true;
            if (w->direct.isNull()) w->direct = *it;
        }
    for (const Sighting &s : network)
        if (Want *w = want(s.id, s.at)) {
            w->direct = s.at;
            if (w->name.isEmpty()) w->name = s.name;
        }
    for (const Sighting &s : relay)
        if (Want *w = want(s.id, s.at)) {
            w->relayed = s.at;
            w->relayed.relay = true;
            w->home = s.at;
            w->home.relay = false;
            if (w->name.isEmpty()) w->name = s.name;
        }

    Change change;
    // An address added by hand whose kiosk said its id moves to the id's entry.
    QHash<QString, Peer> byAddress;
    for (auto it = peers.begin(); it != peers.end();) {
        if (wants.contains(it.key())) {
            ++it;
            continue;
        }
        if (it.key().startsWith(ADDRESS)) byAddress.insert(it.key(), *it);
        else change.removed << it.key();
        it = peers.erase(it);
    }
    for (auto it = wants.cbegin(); it != wants.cend(); ++it) {
        const Want &w = *it;
        bool added = false;
        if (!peers.contains(it.key())) {
            QString moved = w.direct.isNull() ? QString() : QString(ADDRESS) + w.direct.key();
            if (byAddress.contains(moved)) {
                peers.insert(it.key(), byAddress.take(moved));
            } else {
                const Endpoint &first = w.direct.isNull() ? w.relayed : w.direct;
                Peer p(first.host, first.port, first.tls);
                p.viaRelay = first.relay;
                peers.insert(it.key(), p);
                change.added << it.key();
                added = true;
            }
        }
        Peer &p = peers[it.key()];
        p.key = it.key();
        if (!w.id.isEmpty()) p.id = w.id;
        if (p.name.isEmpty()) p.name = w.name;
        p.manual = w.manual;
        p.direct = w.direct.isNull() ? w.home : w.direct;
        p.relayed = w.relayed;
        // A new kiosk starts on the path its sources suggest; one whose path no longer exists,
        // such as after a new address or without the relay, takes the other.
        Endpoint path = p.path();
        if (added || (path != p.direct && path != p.relayed))
            p.use(!w.direct.isNull() ? w.direct : !p.relayed.isNull() ? p.relayed : p.direct);
    }
    // Addresses added by hand whose entries went: their kiosk is listed no more.
    for (auto it = byAddress.cbegin(); it != byAddress.cend(); ++it) change.removed << it.key();
    return change;
}
