#pragma once

#include <QHash>
#include <QList>
#include <QMap>
#include <QString>
#include <QStringList>

#include <functional>

#include "Peer.h"

/** A kiosk as a source names it; the id is empty until the kiosk has said it. */
struct Sighting {
    QString id, name;
    Endpoint at;
};

/**
 * Which kiosks there are, from the sources that know: addresses added by hand, mDNS on the network
 * and the gateway's list through the relay, as in the Android app (docs/KioskList.md there). Each
 * source keeps its own view; the list is computed from all of them by reconcile(), one entry per
 * kiosk, and a kiosk leaves it only when no source names it any more. How a kiosk is reached is
 * the check's business, not the list's.
 */
class KioskList {
public:
    /** The prefix of the key of a kiosk that has not said its id yet. */
    static constexpr char ADDRESS = '@';

    explicit KioskList(std::function<QString()> own) : own(std::move(own)) {}

    void addManual(const Endpoint &at);
    QList<Endpoint> manualList() const { return manual.values(); }
    /** Takes out the addresses added by hand that lead to the kiosk. */
    void removeManual(const Peer &p);

    /** mDNS resolved a kiosk; a kiosk at a new address replaces its old one. */
    void found(const Sighting &s, qint64 now);
    /**
     * A direct check of the address answered, or failed. An answer counts as being seen on the
     * network; a failure drops the mDNS entries at that address not seen for staleMs: the kiosk
     * then stays only if another source still names it. Returns whether a source changed.
     */
    bool direct(const Endpoint &at, bool answered, qint64 now, qint64 staleMs);
    /** The id an address added by hand answered with, so its entry joins the kiosk's. */
    bool answered(const Endpoint &at, const QString &id);

    /** The gateway's list, or none once the relay is switched off. */
    void setRelay(const QList<Sighting> &list) { relay = list; }

    struct Change {
        /** Keys of the entries that are new, to be checked, and of those that left. */
        QStringList added, removed;
    };
    /**
     * Brings peers in line with the sources: one entry per kiosk, keyed by its id, or by its
     * address while it has not said its id. Entries that stay keep what they know; their path
     * changes only when it no longer exists.
     */
    Change reconcile(QHash<QString, Peer> &peers) const;

    static QString keyFor(const QString &id, const QString &address) {
        return id.isEmpty() ? QString(ADDRESS) + address : id;
    }

private:
    std::function<QString()> own;
    /** Addresses added by hand, by address, and the id each answered with. */
    QMap<QString, Endpoint> manual;
    QHash<QString, QString> manualIds;
    /** Kiosks mDNS resolved, by id, with when each was last seen there. */
    QHash<QString, Sighting> network;
    QHash<QString, qint64> networkSeen;
    /** The gateway's last list; kept while the tunnel is down, cleared with the relay. */
    QList<Sighting> relay;
};
